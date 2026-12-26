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
#include <sys/types.h>

G_BEGIN_DECLS

/*
 * The most stderr a CLI call keeps: its last 4 KiB.  Enough for the
 * reason a CLI gives when it fails; a child that writes megabytes of
 * diagnostics costs the caller no more than this.
 */
#define AI_SUBPROCESS_STDERR_TAIL_MAX (4096)

/*
 * How long the pipes of a CLI that has exited are still read when a
 * process it started holds them open.  What the CLI wrote is in the pipe
 * already, so this only has to cover reading it.
 */
#define AI_SUBPROCESS_DRAIN_GRACE_MS (2000)

gchar *
ai_subprocess_utf8_tail(
    const gchar *data,
    gssize       length,
    gsize        max_bytes
);

void
ai_subprocess_tail_append(
    GString     *tail,
    const gchar *data,
    gsize        length,
    gsize        max_bytes
);

/*
 * g_subprocess_communicate_utf8_async() keeping only the tail of stderr.
 * It also stops reading AI_SUBPROCESS_DRAIN_GRACE_MS after the child has
 * exited, where the GLib one waits for EOF.
 * The finish function's signature matches the GLib one, and the result's
 * source object is the subprocess, so a callback can swap one for the
 * other.
 */
void
ai_subprocess_communicate_tail_async(
    GSubprocess         *subprocess,
    const gchar         *stdin_data,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

gboolean
ai_subprocess_communicate_tail_finish(
    GSubprocess   *subprocess,
    GAsyncResult  *result,
    gchar        **stdout_data,
    gchar        **stderr_data,
    GError       **error
);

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
 * For anything that writes to a child at a moment the child may choose to
 * exit: the write becomes SIGPIPE, whose default action kills the *caller*.
 * Ignores it, once, and only when nobody has installed a handler of their
 * own.  The one-shot prompt write does not need this.
 */
void
ai_subprocess_ignore_sigpipe(void);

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

/*
 * The same kill for a caller on a main loop: SIGSTOP to the child and
 * its group now (system calls only), the /proc walk, SIGTERM, SIGCONT
 * and the SIGKILL pass on a worker.
 */
void
ai_subprocess_kill_tree_async(
    GSubprocess *subprocess,
    guint        grace_ms
);

/* Tests only: runs on the thread that walks /proc, before the walk. */
typedef void (*AiSubprocessWalkHook)(void);

void
ai_subprocess_set_walk_hook(AiSubprocessWalkHook hook);

/*
 * Tests only: runs on the walking thread after the child's pid was read
 * and before /proc is, with that pid (0 for a child already reaped).
 */
typedef void (*AiSubprocessReadHook)(GSubprocess *subprocess, pid_t pid);

void
ai_subprocess_set_read_hook(AiSubprocessReadHook hook);

/*
 * Recorded at spawn: the group the child leads and a pidfd for it, so a
 * kill still reaches that group after GLib has reaped the child.  Takes
 * @pidfd (or -1).
 */
void
ai_subprocess_set_origin(
    GSubprocess *subprocess,
    pid_t        pgid,
    gint         pidfd
);

/* Whether the child, or anything left in its group, may still run. */
gboolean
ai_subprocess_tree_alive(GSubprocess *subprocess);

G_END_DECLS
