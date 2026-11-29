/*
 * ai-subprocess-util.h - bounded synchronous subprocess communication
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 *
 * g_subprocess_communicate_utf8() has no deadline and only unblocks
 * when the child has exited AND every captured pipe has hit EOF.  A
 * wedged child — or a grandchild that inherited a pipe fd and never
 * closes it — therefore blocks the calling thread forever.  That is
 * exactly the failure that froze a libreclaw session for hours: one
 * hung `tmux` invocation pinned the session worker with no timeout
 * and no cancellable anywhere in the stack.
 *
 * ai_subprocess_communicate_utf8_bounded() is the drop-in cure used
 * by every synchronous CLI call path in ai-glib.
 *
 * ai_subprocess_kill_tree() ends a CLI and everything it started, which
 * g_subprocess_force_exit() does not: see there.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-subprocess-util.h is an internal header"
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/* Byte-preserving variant for arbitrary command output. */
gboolean
ai_subprocess_communicate_bounded(
    GSubprocess  *subprocess,
    GBytes       *stdin_data,
    gint          timeout_ms,
    GCancellable *cancellable,
    GBytes      **stdout_data,
    GBytes      **stderr_data,
    GError      **error
);

gboolean
ai_subprocess_communicate_utf8_bounded(
    GSubprocess  *subprocess,
    const gchar  *stdin_data,
    gint          timeout_ms,
    GCancellable *cancellable,
    gchar       **stdout_data,
    gchar       **stderr_data,
    GError      **error
);

/*
 * How long a killed tree has between SIGTERM and SIGKILL.
 */
#define AI_SUBPROCESS_TREE_GRACE_MS 5000

void
ai_subprocess_child_setup_own_group(gpointer user_data);

void
ai_subprocess_kill_tree(
    GSubprocess *subprocess,
    guint        grace_ms
);

G_END_DECLS
