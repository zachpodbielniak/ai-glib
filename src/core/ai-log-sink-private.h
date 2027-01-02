/*
 * ai-log-sink-private.h - Work for a log file, done off the main loop
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 *
 * AiWireLog and AiTrace both turn something that happened on a main loop
 * into a line of a file.  The loop may not open, write or redact, so it
 * queues a job and goes on; one thread per sink runs the jobs in order.
 *
 * The queue is bounded by the bytes it holds.  A full queue refuses the
 * job: a diagnostic that fell behind loses lines rather than growing
 * without limit in the process it is meant to observe.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-log-sink-private.h is an internal header"
#endif

#include <glib.h>

G_BEGIN_DECLS

typedef struct _AiLogSink AiLogSink;

/* Runs on the sink's thread and owns @data. */
typedef void (*AiLogSinkJob) (gpointer data);

typedef enum
{
	AI_LOG_SINK_FILE,       /* both logs' files */
	AI_LOG_SINK_NETWORK,    /* the OTLP export, so a slow collector
	                         * never delays a file */
	AI_LOG_SINK_N
} AiLogSinkKind;

/*
 * The process's sink of that kind, started on first use and never freed.
 * What is queued when the process exits is written by an atexit handler
 * that waits at most two seconds.
 */
AiLogSink *
ai_log_sink_get(AiLogSinkKind kind);

/*
 * Queues @run with @data.  @cost is about how many bytes @data holds.
 * %FALSE when the queue is full; @drop is then called with @data here.
 */
gboolean
ai_log_sink_push(
	AiLogSink      *sink,
	AiLogSinkJob    run,
	gpointer        data,
	GDestroyNotify  drop,
	gsize           cost
);

/*
 * Blocks until everything queued before the call has run, or for
 * @timeout_ms.  For a program about to exit and for tests; never for a
 * main loop.
 */
gboolean
ai_log_sink_flush(
	AiLogSink *sink,
	guint      timeout_ms
);

G_END_DECLS
