/*
 * ai-cli-kept-private.h - A CLI process kept between two turns
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A CLI that takes its prompts as lines on stdin can run the next turn in
 * the process that ran the last one, which saves starting it: loading the
 * program, the session and every MCP server, for each thing somebody says.
 * This is that process while no turn is running in it.
 *
 * Threads.  Two sides want an idle process: the next turn, and the idle
 * limit.  ai_cli_kept_claim() is how one of them gets it, and only one
 * can.  Nothing is being read or written while it is idle, so whichever
 * thread claims it may use its streams; a turn may run on another main
 * context than the turn before it (libreclaw's do).
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/*
 * How long a process that was let go has to exit once its stdin closed,
 * before it and what it started are killed.
 */
#define AI_CLI_KEPT_LINGER_MS (5000)

typedef struct _AiCliKept AiCliKept;

/*
 * Whether a process can be kept at all: the idle limit needs a thread of
 * its own, since the context a turn ran on may be gone when it is due.
 */
gboolean
ai_cli_kept_available(void);

/*
 * @key says what the process was started with and @session_id which
 * conversation it holds.  @idle_ms lets it go when no turn has claimed it
 * by then; 0 is no limit.
 */
AiCliKept *
ai_cli_kept_new(
    GSubprocess      *subprocess,
    GDataInputStream *output,
    const gchar      *key,
    const gchar      *session_id,
    guint             idle_ms
);

/* Drops a reference.  Does nothing to the process: claim and let go first. */
void
ai_cli_kept_unref(AiCliKept *kept);

/* Take it for good.  FALSE when somebody already has. */
gboolean
ai_cli_kept_claim(AiCliKept *kept);

/* Whether it is unclaimed and its process is still running. */
gboolean
ai_cli_kept_is_idle(AiCliKept *kept);

/* Whether a turn started with @key, resuming @session_id, may use it. */
gboolean
ai_cli_kept_matches(
    AiCliKept   *kept,
    const gchar *key,
    const gchar *session_id
);

GSubprocess *
ai_cli_kept_get_subprocess(AiCliKept *kept);

GDataInputStream *
ai_cli_kept_get_output(AiCliKept *kept);

/*
 * Ends a claimed process: closes its stdin, which is how it is told the
 * conversation is over, and kills it and what it started if it is still
 * there AI_CLI_KEPT_LINGER_MS later.  Returns at once.
 */
void
ai_cli_kept_let_go(AiCliKept *kept);

/* Tests only: 0 restores AI_CLI_KEPT_LINGER_MS. */
void
ai_cli_kept_set_linger_ms(guint linger_ms);

G_END_DECLS
