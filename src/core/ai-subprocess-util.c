/*
 * ai-subprocess-util.c - bounded synchronous subprocess communication
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-subprocess-util.h"
#include "ai-error.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

/*
 * How long after killing the child we keep waiting for its pipes to
 * drain before abandoning them.  The kill closes the child's own fd
 * copies, but a grandchild that inherited a pipe (tmux forks its
 * server from the client, shells background jobs, ...) keeps the
 * write end open and EOF never comes.  After this grace period we
 * cancel the pending reads outright so the caller is guaranteed to
 * get control back.
 */
#define AI_SUBPROCESS_KILL_GRACE_MS 2000

typedef struct
{
    GSubprocess  *subprocess;       /* borrowed */
    GMainContext *context;          /* borrowed */
    GCancellable *read_cancellable; /* borrowed; cancels the pipe reads */
    GAsyncResult *result;           /* owned; set when communicate returns */
    gboolean      done;
    gboolean      timed_out;
    gboolean      cancelled;
    guint         grace_armed;
} BoundedCommState;

static void
on_bounded_comm_finished(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    BoundedCommState *state = user_data;

    (void)source;

    state->result = g_object_ref(result);
    state->done   = TRUE;
    g_main_context_wakeup(state->context);
}

/*
 * Second-stage escalation: the child was killed but the pipes still
 * have not drained (a grandchild holds them open).  Cancel the reads
 * so g_subprocess_communicate_utf8_async() completes now.
 */
static gboolean
on_bounded_comm_grace_expired(gpointer user_data)
{
    BoundedCommState *state = user_data;

    if (!state->done)
        g_cancellable_cancel(state->read_cancellable);

    return G_SOURCE_REMOVE;
}

/*
 * First-stage escalation shared by the deadline and the caller's
 * cancellable: kill the child, then give the pipes a short grace
 * period to drain before abandoning them.
 */
static void
bounded_comm_escalate(BoundedCommState *state)
{
    GSource *grace;

    if (state->done || state->grace_armed)
        return;

    g_subprocess_force_exit(state->subprocess);

    grace = g_timeout_source_new(AI_SUBPROCESS_KILL_GRACE_MS);
    g_source_set_callback(grace, on_bounded_comm_grace_expired,
                          state, NULL);
    g_source_attach(grace, state->context);
    g_source_unref(grace);
    state->grace_armed = 1;
}

static gboolean
on_bounded_comm_deadline(gpointer user_data)
{
    BoundedCommState *state = user_data;

    if (!state->done)
    {
        state->timed_out = TRUE;
        bounded_comm_escalate(state);
    }

    return G_SOURCE_REMOVE;
}

static gboolean
on_bounded_comm_cancelled(
    GCancellable *cancellable,
    gpointer      user_data
){
    BoundedCommState *state = user_data;

    (void)cancellable;

    if (!state->done)
    {
        state->cancelled = TRUE;
        bounded_comm_escalate(state);
    }

    return G_SOURCE_REMOVE;
}

static gboolean
subprocess_communicate_bounded(
    GSubprocess  *subprocess,
    gconstpointer stdin_data,
    gboolean      utf8,
    gint          timeout_ms,
    GCancellable *cancellable,
    gchar       **stdout_data,
    gchar       **stderr_data,
    GBytes      **stdout_bytes,
    GBytes      **stderr_bytes,
    GError      **error
){
    g_autoptr(GMainContext)  context = NULL;
    g_autoptr(GCancellable)  read_cancellable = NULL;
    g_autoptr(GError)        comm_error = NULL;
    g_autofree gchar        *out_buf = NULL;
    g_autofree gchar        *err_buf = NULL;
    g_autoptr(GBytes)        out_bytes = NULL;
    g_autoptr(GBytes)        err_bytes = NULL;
    GSource                 *deadline_source = NULL;
    GSource                 *cancel_source = NULL;
    BoundedCommState         state = { NULL, };
    gboolean                 ok;

    g_return_val_if_fail(G_IS_SUBPROCESS(subprocess), FALSE);

    context          = g_main_context_new();
    read_cancellable = g_cancellable_new();

    state.subprocess       = subprocess;
    state.context          = context;
    state.read_cancellable = read_cancellable;

    g_main_context_push_thread_default(context);

    if (utf8)
        g_subprocess_communicate_utf8_async(subprocess,
                                        stdin_data,
                                        read_cancellable,
                                        on_bounded_comm_finished,
                                        &state);
    else
        g_subprocess_communicate_async(subprocess, (GBytes *)stdin_data,
                                       read_cancellable,
                                       on_bounded_comm_finished, &state);

    if (timeout_ms > 0)
    {
        deadline_source = g_timeout_source_new((guint)timeout_ms);
        g_source_set_callback(deadline_source, on_bounded_comm_deadline,
                              &state, NULL);
        g_source_attach(deadline_source, context);
    }

    if (cancellable != NULL)
    {
        cancel_source = g_cancellable_source_new(cancellable);
        g_source_set_callback(cancel_source,
                              G_SOURCE_FUNC(on_bounded_comm_cancelled),
                              &state, NULL);
        g_source_attach(cancel_source, context);
    }

    while (!state.done)
        g_main_context_iteration(context, TRUE);

    if (deadline_source != NULL)
    {
        g_source_destroy(deadline_source);
        g_source_unref(deadline_source);
    }
    if (cancel_source != NULL)
    {
        g_source_destroy(cancel_source);
        g_source_unref(cancel_source);
    }

    if (utf8)
        ok = g_subprocess_communicate_utf8_finish(subprocess, state.result,
                                              &out_buf, &err_buf,
                                              &comm_error);
    else
        ok = g_subprocess_communicate_finish(subprocess, state.result,
                                             &out_bytes, &err_bytes, &comm_error);
    g_clear_object(&state.result);

    g_main_context_pop_thread_default(context);

    if (state.timed_out)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_TIMEOUT,
                    "Subprocess did not complete within %d ms "
                    "(killed)", timeout_ms);
        return FALSE;
    }

    if (state.cancelled)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_CANCELLED,
                    "Subprocess communication cancelled (killed)");
        return FALSE;
    }

    if (!ok)
    {
        g_propagate_error(error, g_steal_pointer(&comm_error));
        return FALSE;
    }

    if (stdout_data != NULL)
        *stdout_data = g_steal_pointer(&out_buf);
    if (stderr_data != NULL)
        *stderr_data = g_steal_pointer(&err_buf);

    if (stdout_bytes != NULL)
        *stdout_bytes = g_steal_pointer(&out_bytes);
    if (stderr_bytes != NULL)
        *stderr_bytes = g_steal_pointer(&err_bytes);

    return TRUE;
}

/**
 * ai_subprocess_communicate_utf8_bounded: (skip)
 * @subprocess: the spawned #GSubprocess to communicate with
 * @stdin_data: (nullable): UTF-8 data to pipe to the child's stdin
 * @timeout_ms: wall-clock deadline in milliseconds; <= 0 means no
 *   deadline (the caller's @cancellable is then the only bound)
 * @cancellable: (nullable): a #GCancellable
 * @stdout_data: (out) (optional): captured stdout
 * @stderr_data: (out) (optional): captured stderr
 * @error: (out) (optional): return location for a #GError
 *
 * Like g_subprocess_communicate_utf8(), but guaranteed to return.
 * When the deadline expires or @cancellable fires, the child is
 * killed with g_subprocess_force_exit(); if its pipes still have not
 * reached EOF after a short grace period (a grandchild inherited
 * them), the pending reads are cancelled outright.
 *
 * On timeout the error is %AI_ERROR_TIMEOUT; on cancellation it is
 * %AI_ERROR_CANCELLED.  In both cases the output locations are left
 * unset.  Otherwise behaves exactly like the GLib original: %TRUE
 * means communication completed (the caller still checks the exit
 * status).
 *
 * Runs a private #GMainContext, so it is safe on any worker thread
 * regardless of what the default main loop is doing.
 *
 * Returns: %TRUE on successful communication, %FALSE on error
 */
gboolean
ai_subprocess_communicate_utf8_bounded(
    GSubprocess *subprocess, const gchar *stdin_data, gint timeout_ms,
    GCancellable *cancellable, gchar **stdout_data, gchar **stderr_data,
    GError **error)
{
    return subprocess_communicate_bounded(subprocess, stdin_data, TRUE,
        timeout_ms, cancellable, stdout_data, stderr_data, NULL, NULL, error);
}

/**
 * ai_subprocess_communicate_bounded: (skip)
 *
 * Byte-preserving counterpart of ai_subprocess_communicate_utf8_bounded(),
 * with the same cancellation, deadline and pipe-draining guarantees.
 */
gboolean
ai_subprocess_communicate_bounded(
    GSubprocess *subprocess, GBytes *stdin_data, gint timeout_ms,
    GCancellable *cancellable, GBytes **stdout_data, GBytes **stderr_data,
    GError **error)
{
    return subprocess_communicate_bounded(subprocess, stdin_data, FALSE,
        timeout_ms, cancellable, NULL, NULL, stdout_data, stderr_data, error);
}

/* ── Killing a CLI and everything it started ─────────────────────── */

/**
 * ai_subprocess_child_setup_own_group: (skip)
 * @user_data: unused
 *
 * A #GSpawnChildSetupFunc: put the child in a process group of its own,
 * so ai_subprocess_kill_tree() can signal everything that stays in it.
 *
 * Not when the child shares a terminal with its caller.  The terminal
 * signals its foreground group, so a child moved out of it would miss
 * the user's Ctrl-C, and would be stopped by SIGTTIN the first time it
 * read the terminal.  Such a child is the caller's own job, and job
 * control already treats the two as one.  ai_subprocess_kill_tree()
 * still finds whatever it started by walking the process tree.
 *
 * The check is here, not in the parent.  GLib runs a child setup after
 * the child's descriptors are in place, so a caller whose own stdin is
 * a terminal still puts a piped CLI in its own group.  isatty() is an
 * ioctl; setpgid() is async-signal-safe.  Both run between fork and exec.
 */
void
ai_subprocess_child_setup_own_group(gpointer user_data)
{
    (void)user_data;

    if (isatty(STDIN_FILENO) || isatty(STDOUT_FILENO) ||
        isatty(STDERR_FILENO))
        return;

    (void)setpgid(0, 0);
}

typedef struct
{
    pid_t   pid;
    pid_t   ppid;
    pid_t   pgrp;
    guint64 start;   /* clock ticks after boot: tells a reused pid apart */
} ProcEntry;

/*
 * One /proc/PID/stat.  The command name is in parentheses and may hold
 * anything, spaces and parentheses included, so the fields are counted
 * from the last ')'.  After it: state, ppid, pgrp, session, and
 * starttime as the 19th field on.
 */
static gboolean
proc_entry_read(pid_t pid, ProcEntry *entry)
{
    gchar path[64];
    g_autofree gchar *contents = NULL;
    gchar *p;
    gchar *end;
    guint field;

    g_snprintf(path, sizeof(path), "/proc/%d/stat", (gint)pid);

    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return FALSE;

    p = strrchr(contents, ')');
    if (p == NULL)
        return FALSE;
    p++;

    entry->pid = pid;

    for (field = 3; field <= 22; field++)
    {
        guint64 value;

        while (*p == ' ')
            p++;

        if (field == 3)
        {
            /* state: one character */
            if (*p == '\0')
                return FALSE;
            p++;
            continue;
        }

        value = g_ascii_strtoull(p, &end, 10);
        if (end == p)
            return FALSE;
        p = end;

        if (field == 4)
            entry->ppid = (pid_t)value;
        else if (field == 5)
            entry->pgrp = (pid_t)value;
        else if (field == 22)
            entry->start = value;
    }

    return TRUE;
}

/* Every process on the machine.  Empty where there is no /proc. */
static GArray *
proc_table_read(void)
{
    GArray *table = g_array_new(FALSE, FALSE, sizeof(ProcEntry));
    GDir *dir = g_dir_open("/proc", 0, NULL);
    const gchar *name;

    if (dir == NULL)
        return table;

    while ((name = g_dir_read_name(dir)) != NULL)
    {
        ProcEntry entry;
        gchar *end;
        guint64 pid = g_ascii_strtoull(name, &end, 10);

        if (*end != '\0' || pid == 0)
            continue;

        if (proc_entry_read((pid_t)pid, &entry))
            g_array_append_val(table, entry);
    }

    g_dir_close(dir);
    return table;
}

/*
 * A process group as it was when the tree was first read.
 *
 * @leader_known / @leader_start: the process whose pid was @pgid then.
 * The kernel does not reuse that pid while the group still has a member,
 * and does reuse it once the group is empty.  The second signal trusts
 * the group only when that leader is still the same process, or a member
 * recorded the first time is still in it.
 */
typedef struct
{
    pid_t    pgid;
    guint64  leader_start;
    gboolean leader_known;
} GroupEntry;

/*
 * What a kill reaches.
 *
 * @groups: process groups, never the caller's own
 * @members: processes by pid and start time, so a pid the kernel has
 *           since handed to somebody else is left alone
 * @leader_*: the CLI itself, for the same reason, on the final
 *            force-exit
 */
typedef struct
{
    GSubprocess *subprocess;
    GArray      *groups;    /* GroupEntry */
    GArray      *members;   /* ProcEntry */
    pid_t        leader_pid;
    guint64      leader_start;
    gboolean     leader_known;
    guint        grace_ms;
} KillTree;

static void
kill_tree_free(KillTree *tree)
{
    g_clear_object(&tree->subprocess);
    g_array_unref(tree->groups);
    g_array_unref(tree->members);
    g_free(tree);
}

static const ProcEntry *
proc_table_find(GArray *table, pid_t pid)
{
    guint i;

    for (i = 0; i < table->len; i++)
    {
        const ProcEntry *entry = &g_array_index(table, ProcEntry, i);

        if (entry->pid == pid)
            return entry;
    }

    return NULL;
}

static gboolean
proc_list_has(GArray *list, const ProcEntry *entry)
{
    guint i;

    for (i = 0; i < list->len; i++)
    {
        const ProcEntry *m = &g_array_index(list, ProcEntry, i);

        if (m->pid == entry->pid && m->start == entry->start)
            return TRUE;
    }

    return FALSE;
}

static gboolean
kill_tree_is_member(KillTree *tree, const ProcEntry *entry)
{
    return proc_list_has(tree->members, entry);
}

/*
 * Remember @pgrp, with the start time of whoever leads it in @table.
 * The caller's group is never remembered: signalling it would reach the
 * caller.
 */
static void
kill_tree_add_group(KillTree *tree, GArray *table, pid_t pgrp)
{
    GroupEntry group;
    const ProcEntry *leader;
    guint i;

    if (pgrp <= 1 || pgrp == getpgrp())
        return;

    for (i = 0; i < tree->groups->len; i++)
        if (g_array_index(tree->groups, GroupEntry, i).pgid == pgrp)
            return;

    memset(&group, 0, sizeof(group));
    group.pgid = pgrp;

    leader = proc_table_find(table, pgrp);
    if (leader != NULL)
    {
        group.leader_known = TRUE;
        group.leader_start = leader->start;
    }

    g_array_append_val(tree->groups, group);
}

/*
 * Whether @group is still the group that was recorded.
 *
 * A leader that is still the same process (its start time matches) owns
 * it, new children included.  A leader that has exited leaves the group
 * in place until its last member exits; a recorded member still in it is
 * that proof.  A leader pid with a different start time has been reused
 * and is somebody else's group.
 */
static gboolean
group_still_ours(const GroupEntry *group, GArray *table, GArray *verified)
{
    const ProcEntry *leader;
    guint i;

    if (group->pgid <= 1 || group->pgid == getpgrp())
        return FALSE;

    if (group->leader_known)
    {
        leader = proc_table_find(table, group->pgid);

        if (leader != NULL && leader->start == group->leader_start)
            return TRUE;

        if (leader != NULL)
            return FALSE;
    }

    for (i = 0; i < verified->len; i++)
    {
        const ProcEntry *recorded = &g_array_index(verified, ProcEntry, i);
        const ProcEntry *now = proc_table_find(table, recorded->pid);

        if (now != NULL && now->start == recorded->start &&
            now->pgrp == group->pgid)
            return TRUE;
    }

    return FALSE;
}

/*
 * Add to @tree everything in @table that descends from a member, and the
 * group of each, until nothing new turns up.  The snapshot is current:
 * a parent pid in it has not been reused yet.
 */
static void
kill_tree_collect(KillTree *tree, GArray *table)
{
    gboolean grew = TRUE;
    guint i;

    while (grew)
    {
        grew = FALSE;

        for (i = 0; i < table->len; i++)
        {
            const ProcEntry *entry = &g_array_index(table, ProcEntry, i);
            gboolean wanted = FALSE;
            guint j;

            if (entry->pid == getpid() || kill_tree_is_member(tree, entry))
                continue;

            for (j = 0; !wanted && j < tree->groups->len; j++)
                if (g_array_index(tree->groups, GroupEntry, j).pgid ==
                    entry->pgrp)
                    wanted = TRUE;

            for (j = 0; !wanted && j < tree->members->len; j++)
                if (g_array_index(tree->members, ProcEntry, j).pid ==
                    entry->ppid)
                    wanted = TRUE;

            if (!wanted)
                continue;

            g_array_append_val(tree->members, *entry);
            kill_tree_add_group(tree, table, entry->pgrp);
            grew = TRUE;
        }
    }
}

static void
kill_tree_signal(KillTree *tree, gint signum)
{
    guint i;

    for (i = 0; i < tree->groups->len; i++)
        (void)killpg(g_array_index(tree->groups, GroupEntry, i).pgid, signum);

    for (i = 0; i < tree->members->len; i++)
        (void)kill(g_array_index(tree->members, ProcEntry, i).pid, signum);
}

/*
 * The second signal.  The tree is read again first.
 *
 * A job may have started something during the grace period: a child of
 * a process that is still the one first recorded, or a process still in
 * a group that is still that group.  A member that has exited may have
 * had its pid reused.  That pid is not signalled, and neither is a group
 * whose leader pid now belongs to a different process -- collecting by
 * process-group id alone would adopt the new group and kill it.
 */
static void
kill_tree_finish(KillTree *tree)
{
    g_autoptr(GArray) table = proc_table_read();
    g_autoptr(GArray) verified = g_array_new(FALSE, FALSE, sizeof(ProcEntry));
    g_autoptr(GArray) killset = g_array_new(FALSE, FALSE, sizeof(ProcEntry));
    gboolean grew = TRUE;
    guint i;

    for (i = 0; i < tree->members->len; i++)
    {
        const ProcEntry *recorded = &g_array_index(tree->members, ProcEntry, i);
        const ProcEntry *now = proc_table_find(table, recorded->pid);

        if (now != NULL && now->start == recorded->start)
            g_array_append_val(verified, *now);
    }

    g_array_append_vals(killset, verified->data, verified->len);

    while (grew)
    {
        grew = FALSE;

        for (i = 0; i < table->len; i++)
        {
            const ProcEntry *entry = &g_array_index(table, ProcEntry, i);
            gboolean wanted = FALSE;
            guint j;

            if (entry->pid == getpid() || proc_list_has(killset, entry))
                continue;

            for (j = 0; !wanted && j < killset->len; j++)
                if (g_array_index(killset, ProcEntry, j).pid == entry->ppid)
                    wanted = TRUE;

            for (j = 0; !wanted && j < tree->groups->len; j++)
            {
                const GroupEntry *group =
                    &g_array_index(tree->groups, GroupEntry, j);

                if (entry->pgrp == group->pgid &&
                    group_still_ours(group, table, verified))
                    wanted = TRUE;
            }

            if (!wanted)
                continue;

            g_array_append_val(killset, *entry);
            grew = TRUE;
        }
    }

    for (i = 0; i < tree->groups->len; i++)
    {
        const GroupEntry *group = &g_array_index(tree->groups, GroupEntry, i);

        if (group_still_ours(group, table, verified))
            (void)killpg(group->pgid, SIGKILL);
    }

    /*
     * A session created during the grace period.  Its leader was read
     * in this snapshot and is already in the kill set, so the group is
     * not one the process merely joined.
     */
    for (i = 0; i < killset->len; i++)
    {
        const ProcEntry *entry = &g_array_index(killset, ProcEntry, i);
        const ProcEntry *leader;
        gboolean known = FALSE;
        guint j;

        if (entry->pgrp <= 1 || entry->pgrp == getpgrp())
            continue;

        for (j = 0; j < tree->groups->len; j++)
            if (g_array_index(tree->groups, GroupEntry, j).pgid == entry->pgrp)
                known = TRUE;

        if (known)
            continue;

        leader = proc_table_find(table, entry->pgrp);
        if (leader != NULL && proc_list_has(killset, leader))
            (void)killpg(entry->pgrp, SIGKILL);
    }

    for (i = 0; i < killset->len; i++)
        (void)kill(g_array_index(killset, ProcEntry, i).pid, SIGKILL);

    if (!tree->leader_known)
    {
        g_subprocess_force_exit(tree->subprocess);
        return;
    }

    {
        const ProcEntry *now = proc_table_find(table, tree->leader_pid);

        if (now != NULL && now->start == tree->leader_start)
            g_subprocess_force_exit(tree->subprocess);
    }
}

static gpointer
kill_tree_thread(gpointer data)
{
    KillTree *tree = data;

    g_usleep((gulong)tree->grace_ms * 1000);
    kill_tree_finish(tree);
    kill_tree_free(tree);

    return NULL;
}

/**
 * ai_subprocess_kill_tree: (skip)
 * @subprocess: a CLI child
 * @grace_ms: how long everything has between SIGTERM and SIGKILL; 0
 *   sends SIGKILL at once
 *
 * End @subprocess and everything it started.
 *
 * g_subprocess_force_exit() is SIGKILL to one pid.  A CLI's background
 * jobs outlive it: reparented to init, they run on with nobody to read
 * their output, and keep whatever lock they hold.  Claude Code starts
 * every Bash command in a session of its own, so not even the CLI's
 * process group reaches them.
 *
 * So this sends SIGTERM to the CLI's group (when it leads one: see
 * ai_subprocess_child_setup_own_group()), to every process descending
 * from it, and to the group of each, which reaches what those started
 * too.  @grace_ms later it reads the tree again and sends SIGKILL to
 * whatever of it is left, then force-exits @subprocess.  The second
 * signal comes from a thread of its own, so it arrives whether or not
 * anybody still iterates the caller's main context.  The call itself
 * returns at once.
 *
 * Never signals the caller's own process group.  Where there is no
 * /proc only the CLI's group is signalled.  A child that has exited is
 * left alone: what it started can no longer be found.  On the second
 * signal a process group is included only when its leader is still the
 * process that led it, or a member recorded the first time is still in
 * it; a recycled pid is left alone.  The thread that sends that signal
 * runs only while this process does: a caller that exits during the
 * grace has already sent SIGTERM and does not send SIGKILL.
 */
void
ai_subprocess_kill_tree(
    GSubprocess *subprocess,
    guint        grace_ms
){
    const gchar *identifier;
    g_autoptr(GArray) table = NULL;
    KillTree *tree;
    ProcEntry leader;
    pid_t pid;

    g_return_if_fail(G_IS_SUBPROCESS(subprocess));

    identifier = g_subprocess_get_identifier(subprocess);
    if (identifier == NULL)
        return;

    pid = (pid_t)g_ascii_strtoll(identifier, NULL, 10);
    if (pid <= 1)
        return;

    tree = g_new0(KillTree, 1);
    tree->subprocess = g_object_ref(subprocess);
    tree->groups = g_array_new(FALSE, FALSE, sizeof(GroupEntry));
    tree->members = g_array_new(FALSE, FALSE, sizeof(ProcEntry));
    tree->grace_ms = grace_ms;

    memset(&leader, 0, sizeof(leader));
    if (proc_entry_read(pid, &leader))
    {
        tree->leader_known = TRUE;
        tree->leader_pid = leader.pid;
        tree->leader_start = leader.start;
        g_array_append_val(tree->members, leader);
        table = proc_table_read();

        /* The CLI's own group, when it leads one. */
        if (leader.pgrp == leader.pid)
            kill_tree_add_group(tree, table, leader.pgrp);

        kill_tree_collect(tree, table);
    }
    else if (getpgid(pid) == pid)
    {
        GroupEntry group;

        memset(&group, 0, sizeof(group));
        group.pgid = pid;

        if (pid != getpgrp())
            g_array_append_val(tree->groups, group);
    }

    if (grace_ms == 0)
    {
        kill_tree_signal(tree, SIGKILL);
        g_subprocess_force_exit(subprocess);
        kill_tree_free(tree);
        return;
    }

    kill_tree_signal(tree, SIGTERM);

    /* Where there is no /proc, the leader was not read: it gets one too. */
    if (tree->members->len == 0)
        (void)kill(pid, SIGTERM);

    {
        GError *thread_error = NULL;
        GThread *thread = g_thread_try_new("ai-kill-tree", kill_tree_thread,
                                           tree, &thread_error);

        if (thread == NULL)
        {
            g_message("ai-cli: could not schedule the SIGKILL pass: %s",
                      thread_error->message);
            g_clear_error(&thread_error);
            kill_tree_signal(tree, SIGKILL);
            g_subprocess_force_exit(subprocess);
            kill_tree_free(tree);
            return;
        }

        g_thread_unref(thread);
    }
}
