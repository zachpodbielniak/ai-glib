/*
 * ai-log-sink.c - Work for a log file, done off the main loop
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <stdlib.h>

#include "core/ai-log-sink-private.h"

/* The most a sink holds before it refuses a job. */
#define SINK_MAX_BYTES (32 * 1024 * 1024)

/* How long an exiting process waits for what is still queued. */
#define SINK_EXIT_MS (2000)

typedef struct
{
	AiLogSinkJob  run;
	gpointer      data;
	gsize         cost;
} SinkJob;

struct _AiLogSink
{
	GMutex   lock;
	GCond    changed;
	GQueue   jobs;
	gsize    bytes;
	guint64  pushed;     /* jobs ever queued */
	guint64  done;       /* jobs finished, in order */
	GThread *thread;
};

static AiLogSink sinks[AI_LOG_SINK_N];

static gpointer
sink_thread(gpointer data)
{
	AiLogSink *sink = data;

	for (;;)
	{
		SinkJob *job;

		g_mutex_lock(&sink->lock);
		while (g_queue_is_empty(&sink->jobs))
			g_cond_wait(&sink->changed, &sink->lock);
		job = g_queue_pop_head(&sink->jobs);
		sink->bytes -= job->cost;
		g_mutex_unlock(&sink->lock);

		job->run(job->data);
		g_free(job);

		g_mutex_lock(&sink->lock);
		sink->done++;
		g_cond_broadcast(&sink->changed);
		g_mutex_unlock(&sink->lock);
	}

	return NULL;
}

/* Whatever is queued is written before the process goes, within reason. */
static void
sinks_at_exit(void)
{
	guint i;

	for (i = 0; i < AI_LOG_SINK_N; i++)
		ai_log_sink_flush(&sinks[i], SINK_EXIT_MS);
}

AiLogSink *
ai_log_sink_get(AiLogSinkKind kind)
{
	static gsize once = 0;

	g_return_val_if_fail(kind < AI_LOG_SINK_N, NULL);

	if (g_once_init_enter(&once))
	{
		guint i;

		for (i = 0; i < AI_LOG_SINK_N; i++)
		{
			g_mutex_init(&sinks[i].lock);
			g_cond_init(&sinks[i].changed);
			g_queue_init(&sinks[i].jobs);
		}
		atexit(sinks_at_exit);
		g_once_init_leave(&once, 1);
	}

	return &sinks[kind];
}

gboolean
ai_log_sink_push(
	AiLogSink      *sink,
	AiLogSinkJob    run,
	gpointer        data,
	GDestroyNotify  drop,
	gsize           cost
){
	SinkJob *job;

	g_mutex_lock(&sink->lock);

	if (sink->bytes > 0 && sink->bytes + cost > SINK_MAX_BYTES)
	{
		g_mutex_unlock(&sink->lock);
		if (drop != NULL)
			drop(data);
		return FALSE;
	}

	job = g_new0(SinkJob, 1);
	job->run = run;
	job->data = data;
	job->cost = cost;
	g_queue_push_tail(&sink->jobs, job);
	sink->bytes += cost;
	sink->pushed++;

	if (sink->thread == NULL)
		sink->thread = g_thread_new("ai-glib-log", sink_thread, sink);

	g_cond_broadcast(&sink->changed);
	g_mutex_unlock(&sink->lock);

	return TRUE;
}

gboolean
ai_log_sink_flush(
	AiLogSink *sink,
	guint      timeout_ms
){
	gint64 until = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
	guint64 target;
	gboolean ok = TRUE;

	g_mutex_lock(&sink->lock);
	target = sink->pushed;
	while (sink->done < target && ok)
		ok = g_cond_wait_until(&sink->changed, &sink->lock, until);
	ok = sink->done >= target;
	g_mutex_unlock(&sink->lock);

	return ok;
}
