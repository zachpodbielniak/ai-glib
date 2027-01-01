/*
 * ai-probe-private.h - Asking a program one bounded question
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 *
 * For a worker thread: `--version`, a sign-in status, a model list.  The
 * program is somebody else's and may be the wrong one, so everything about
 * it is bounded -- how long it runs, how much it may print, and that it is
 * gone afterwards with whatever it started.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-probe-private.h is an internal header"
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/* The most of each stream that is kept; more than any answer needs. */
#define AI_PROBE_MAX_BYTES (1024 * 1024)

/*
 * Looks at what has been printed so far.  TRUE means the answer is there
 * and the program may be stopped: a server never exits by itself.
 */
typedef gboolean (*AiProbeComplete) (const GString *out, gpointer user_data);

typedef struct
{
	gchar    *out;        /* valid UTF-8 */
	gchar    *err;        /* valid UTF-8 */
	gint      status;     /* exit status; -1 when it did not exit by itself */
	gboolean  complete;   /* the AiProbeComplete said so */
	gboolean  timed_out;
	gboolean  truncated;  /* it printed more than AI_PROBE_MAX_BYTES */
} AiProbeResult;

void
ai_probe_result_clear(AiProbeResult *result);

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(AiProbeResult, ai_probe_result_clear)

/*
 * Runs @argv from @launcher (made with stdout, stderr and -- for @input --
 * stdin pipes) and collects what it prints.  Blocks, for at most
 * @timeout_ms and a little: worker threads only.  With @input, stdin stays
 * open until the program is done with.  FALSE only when it could not be
 * started or @cancellable fired; a program that hangs, floods or fails is a
 * result.
 */
gboolean
ai_probe_run(
	GSubprocessLauncher  *launcher,
	const gchar * const  *argv,
	const gchar          *input,
	AiProbeComplete       complete,
	gpointer              user_data,
	guint                 timeout_ms,
	GCancellable         *cancellable,
	AiProbeResult        *result,
	GError              **error
);

/*
 * The first dotted version number in @text ("2.1.358 (Claude Code)",
 * "codex-cli 0.163.0", "opencode v2.4.4"), or NULL.  (transfer full)
 */
gchar *
ai_probe_find_version(const gchar *text);

/*
 * Compares dotted version numbers by their numbers: <0, 0 or >0.  A part
 * one of them lacks is 0.
 */
gint
ai_probe_compare_versions(const gchar *a, const gchar *b);

G_END_DECLS
