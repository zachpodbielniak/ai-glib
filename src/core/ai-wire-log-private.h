/*
 * ai-wire-log-private.h - The hooks a send path calls
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 *
 * Every hook is one line at its call site, feeds both AiWireLog and
 * AiTrace, never blocks, never fails and never changes what the caller
 * goes on to do.  With both off each is one atomic load.
 *
 * What belongs together is keyed on the object it happens to: a hook
 * names the GSubprocess (or its stdin pipe) or the SoupMessage, and only
 * the first hook of an exchange names the client.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-wire-log-private.h is an internal header"
#endif

#include <gio/gio.h>
#include <libsoup/soup.h>

G_BEGIN_DECLS

enum
{
	AI_WIRE_LOGGING   = 1 << 0,
	AI_WIRE_TRACING   = 1 << 1,
	AI_WIRE_UNDECIDED = 1 << 2    /* the environment has not been read */
};

/* Which of the two is on.  Read through ai_wire_state(). */
extern gint ai_wire_state_flags;

/* Reads the environment once; returns the flags without UNDECIDED. */
gint
ai_wire_state_decide(void);

/* Turns one of the two on or off. */
void
ai_wire_state_set(
	gint     flag,
	gboolean on
);

static inline gint
ai_wire_state(void)
{
	gint state = g_atomic_int_get(&ai_wire_state_flags);

	if (G_LIKELY(state == 0))
		return 0;

	return (state & AI_WIRE_UNDECIDED) != 0 ? ai_wire_state_decide() : state;
}

/* ── A CLI ─────────────────────────────────────────────────────────── */

/* The time a spawn began, for ai_wire_spawned(); 0 when nothing is on. */
static inline gint64
ai_wire_clock(void)
{
	return ai_wire_state() != 0 ? g_get_monotonic_time() : 0;
}

/* @client started @process (NULL: the spawn failed) at @began. */
void
ai_wire_spawned(
	GObject             *client,
	GSubprocess         *process,
	const gchar * const *argv,
	gint64               began
);

/* @client begins another turn in a process it has kept. */
void
ai_wire_reused(GObject *client);

/* The whole of stdin, which is then closed. */
void
ai_wire_prompt(
	GSubprocess *process,
	const gchar *text
);

/* More of a stdin that stays open.  @pipe is the process's stdin pipe. */
void
ai_wire_stdin(
	GOutputStream *pipe,
	const gchar   *text
);

/* That stdin was closed. */
void
ai_wire_stdin_eof(GOutputStream *pipe);

/*
 * The stream to read @process's stdout from: @stream itself when nothing
 * is recording, else one that reads it and copies what goes past.  The
 * result belongs to @process.
 */
GInputStream *
ai_wire_stdout(
	GSubprocess  *process,
	GInputStream *stream
);

/* Bytes of stderr as they were read. */
void
ai_wire_stderr(
	GSubprocess *process,
	const gchar *data,
	gsize        length
);

/* @process is done: both outputs, when they were collected, and its exit. */
void
ai_wire_exited(
	GSubprocess *process,
	const gchar *stdout_text,
	const gchar *stderr_text
);

/* @client's streamed run has its answer, or @error (nullable). */
void
ai_wire_stream_over(
	GObject      *client,
	const GError *error
);

/* ── HTTP ──────────────────────────────────────────────────────────── */

/* @client is about to send @message with @body (nullable). */
void
ai_wire_http_request(
	GObject     *client,
	SoupMessage *message,
	GBytes      *body
);

/* The whole response.  @body is NULL when the request failed. */
void
ai_wire_http_response(
	SoupMessage *message,
	GBytes      *body
);

/*
 * A streamed response has begun: *@stream, which the caller owns, is
 * replaced by one that copies what is read.  NULL: the request failed.
 */
void
ai_wire_http_stream(
	SoupMessage   *message,
	GInputStream **stream
);

G_END_DECLS
