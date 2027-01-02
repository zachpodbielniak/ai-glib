/*
 * ai-trace-private.h - What the library tells AiTrace
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 *
 * ai_trace_note_*() are called from ai-wire-log.c's hooks and from three
 * places of their own: ai_event_source_emit(), AiConversation where a
 * turn starts and ends, and AiToolExecutor around an approval.  Each
 * returns at once when tracing is off.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-trace-private.h is an internal header"
#endif

#include "core/ai-event.h"
#include "core/ai-trace.h"
#include "core/ai-wire-log-private.h"

G_BEGIN_DECLS

/* Reads AI_GLIB_TRACE and AI_GLIB_OTLP_ENDPOINT: called once. */
gboolean
ai_trace_init_from_environment(void);

/* A turn of @conversation began, run by @provider and @executor (nullable). */
void
ai_trace_note_turn_started(
	GObject *conversation,
	GObject *provider,
	GObject *executor
);

/* It ended; @error is NULL for an answer. */
void
ai_trace_note_turn_ended(
	GObject      *conversation,
	const GError *error
);

/* @source published @event. */
void
ai_trace_note_event(
	GObject *source,
	AiEvent *event
);

/* Somebody is being asked about a call; 0 when tracing is off. */
guint64
ai_trace_note_approval_asked(
	GObject     *executor,
	const gchar *tool
);

void
ai_trace_note_approval_answered(
	guint64      span,
	const gchar *answer
);

/* From the wire hooks. */
/* @client begins a request in a process it kept from the last one. */
void
ai_trace_note_reused(GObject *client);

void
ai_trace_note_spawned(
	GObject     *client,
	GSubprocess *process,
	const gchar *program,
	gint64       began
);

/* @collected: nobody is reading a stream of it, so its request is over too. */
void
ai_trace_note_exited(
	GSubprocess *process,
	gboolean     collected
);

void
ai_trace_note_stream_over(
	GObject      *client,
	const GError *error
);

void
ai_trace_note_request(
	GObject     *client,
	SoupMessage *message
);

/* The headers of a streamed response are in. */
void
ai_trace_note_status(SoupMessage *message);

void
ai_trace_note_response(
	SoupMessage *message,
	gboolean     complete
);

G_END_DECLS
