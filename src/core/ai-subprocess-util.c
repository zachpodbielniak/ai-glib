/*
 * ai-subprocess-util.c - bounded subprocess communication
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-subprocess-util.h"
#include "ai-error.h"
#include "core/ai-wire-log-private.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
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

typedef struct _SubprocessOrigin SubprocessOrigin;

/*
 * What kill_tree_freeze() stopped, and how it reached it.  The release
 * (kill_tree_release()) signals the same target the same way, so a stop
 * sent by identity is undone by identity.
 *
 * KILL_FREEZE_ORIGIN_GROUP:   the group recorded at spawn, through the
 *                             child's pidfd (PIDFD_SIGNAL_PROCESS_GROUP)
 * KILL_FREEZE_ORIGIN_PROCESS: the child alone, through its pidfd: it
 *                             leads no group of its own
 * KILL_FREEZE_GROUP_NUMBER:   killpg() by number: no pidfd, or a kernel
 *                             before 6.9 that cannot signal a group
 *                             through one
 * KILL_FREEZE_PID_NUMBER:     kill() by number: no pidfd at all
 */
typedef enum
{
    KILL_FREEZE_NONE,
    KILL_FREEZE_ORIGIN_GROUP,
    KILL_FREEZE_ORIGIN_PROCESS,
    KILL_FREEZE_GROUP_NUMBER,
    KILL_FREEZE_PID_NUMBER
} KillFreezeKind;

typedef struct
{
    KillFreezeKind kind;
    pid_t          number;  /* the group or pid, for the *_NUMBER kinds */
} KillFreeze;

typedef enum
{
    GROUP_SIGNAL_NONE,          /* no group of its own to signal */
    GROUP_SIGNAL_SENT,
    GROUP_SIGNAL_EMPTY,         /* the group has no member left */
    GROUP_SIGNAL_UNSUPPORTED    /* no pidfd, or a kernel before 6.9 */
} GroupSignal;

static SubprocessOrigin *origin_get(GSubprocess *subprocess);
static GroupSignal origin_signal_group(const SubprocessOrigin *origin,
                                       gint                    signum);
static GroupSignal origin_signal_process(const SubprocessOrigin *origin,
                                         gint                    signum);
static gboolean origin_has_group(const SubprocessOrigin *origin);
static gboolean origin_has_pidfd(const SubprocessOrigin *origin);

/*
 * SIGSTOP to the child and its group, now, on the caller, without
 * walking /proc: system calls only, safe on a main loop.  The
 * ai_subprocess_kill_tree_async() worker walks the tree, sends SIGTERM
 * and then SIGCONT, so the stopped processes take the SIGTERM.
 *
 * Why stop and not SIGTERM at once: a CLI that dies before the walk
 * reads /proc orphans what it started -- Claude Code's Bash commands sit
 * in sessions of their own, reparented to init the moment the CLI
 * exits, and the walk can no longer find them.  A stopped CLI can
 * neither exit nor start anything else, so the walk sees the tree as it
 * was when the caller asked.
 *
 * Where the spawn recorded a pidfd (ai_subprocess_set_origin()) the stop
 * goes through it: the group the child leads, or the child alone when it
 * leads none.  A pidfd names the process, so the stop reaches the same
 * group whether the child is alive, a zombie, or already reaped, and
 * never a process that was handed the number since.  The release in
 * kill_tree_release() goes the same way.
 *
 * Only without a pidfd (or before Linux 6.9, which cannot signal a group
 * through one) is the number used, as it was read a moment ago: killpg
 * when the child leads a group that is not the caller's, else kill() of
 * the pid.  A child that shares the caller's group is never killpg'd:
 * that would include the caller.
 *
 * @frozen records what was stopped; every path out of kill_tree_run()
 * sends that target SIGCONT.
 */
static void
kill_tree_freeze(
    GSubprocess *subprocess,
    KillFreeze  *frozen
){
    SubprocessOrigin *origin;
    const gchar *identifier;
    pid_t pid;
    pid_t pgid;

    memset(frozen, 0, sizeof(*frozen));
    origin = origin_get(subprocess);

    /* By identity first: the pidfd taken by the child itself at spawn. */
    if (origin_has_group(origin))
    {
        switch (origin_signal_group(origin, SIGSTOP))
        {
            case GROUP_SIGNAL_SENT:
                frozen->kind = KILL_FREEZE_ORIGIN_GROUP;
                return;
            case GROUP_SIGNAL_EMPTY:
                /* Nobody left in the group, the child included. */
                return;
            case GROUP_SIGNAL_NONE:
            case GROUP_SIGNAL_UNSUPPORTED:
            default:
                break;
        }
    }
    else if (origin_has_pidfd(origin))
    {
        switch (origin_signal_process(origin, SIGSTOP))
        {
            case GROUP_SIGNAL_SENT:
                frozen->kind = KILL_FREEZE_ORIGIN_PROCESS;
                return;
            case GROUP_SIGNAL_EMPTY:
                return;
            case GROUP_SIGNAL_NONE:
            case GROUP_SIGNAL_UNSUPPORTED:
            default:
                break;
        }
    }

    /* By number: no pidfd, or no kernel support for what it needs. */
    identifier = g_subprocess_get_identifier(subprocess);
    if (identifier == NULL)
        return;

    pid = (pid_t)g_ascii_strtoll(identifier, NULL, 10);
    if (pid <= 1)
        return;

    pgid = getpgid(pid);
    if (pgid > 1 && pgid == pid && pgid != getpgrp())
    {
        if (killpg(pgid, SIGSTOP) == 0)
        {
            frozen->kind = KILL_FREEZE_GROUP_NUMBER;
            frozen->number = pgid;
        }
    }
    else if (kill(pid, SIGSTOP) == 0)
    {
        frozen->kind = KILL_FREEZE_PID_NUMBER;
        frozen->number = pid;
    }
}

/*
 * Send @signum to what kill_tree_freeze() stopped, the way it reached
 * it.  A target reached by pidfd takes any signal.  One reached by
 * number takes SIGCONT only: by the time this runs the number may name
 * an unrelated process, and a stray SIGCONT is harmless where a SIGTERM
 * or SIGKILL is not.  That target is also in the walked tree whenever
 * the walk could still see it, and the tree's signals reach it there.
 */
static void
kill_tree_thaw_signal(
    GSubprocess      *subprocess,
    const KillFreeze *frozen,
    gint              signum
){
    if (frozen == NULL)
        return;

    switch (frozen->kind)
    {
        case KILL_FREEZE_ORIGIN_GROUP:
            (void)origin_signal_group(origin_get(subprocess), signum);
            break;
        case KILL_FREEZE_ORIGIN_PROCESS:
            (void)origin_signal_process(origin_get(subprocess), signum);
            break;
        case KILL_FREEZE_GROUP_NUMBER:
            if (signum == SIGCONT)
                (void)killpg(frozen->number, SIGCONT);
            break;
        case KILL_FREEZE_PID_NUMBER:
            if (signum == SIGCONT)
                (void)kill(frozen->number, SIGCONT);
            break;
        case KILL_FREEZE_NONE:
        default:
            break;
    }
}

/*
 * The end of every path out of kill_tree_run() for a frozen kill:
 * @signum (SIGTERM, or SIGKILL for a kill with no grace) to the frozen
 * target, then SIGCONT, so a stopped process takes the signal pending
 * on it rather than staying stopped.
 */
static void
kill_tree_release(
    GSubprocess      *subprocess,
    const KillFreeze *frozen,
    gint              signum
){
    kill_tree_thaw_signal(subprocess, frozen, signum);
    kill_tree_thaw_signal(subprocess, frozen, SIGCONT);
}

/*
 * First-stage escalation shared by the deadline and the caller's
 * cancellable: stop the child and its group now, then SIGTERM the
 * whole tree from a worker (ai_subprocess_kill_tree_async()). The
 * pipes get a short grace period to drain before the reads are
 * abandoned.
 *
 * The /proc walk is not done here. This callback runs on the private
 * context that communicate is iterating, which a caller may drive from
 * the main loop.
 */
static void
bounded_comm_escalate(BoundedCommState *state)
{
    GSource *grace;

    if (state->done || state->grace_armed)
        return;

    ai_subprocess_kill_tree_async(state->subprocess,
                                  AI_SUBPROCESS_TREE_GRACE_MS);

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

    /* Only a tail of stderr is kept: see ai_subprocess_communicate_tail_async(). */
    if (utf8)
        ai_subprocess_communicate_tail_async(subprocess,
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
        ok = ai_subprocess_communicate_tail_finish(subprocess, state.result,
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

void
ai_subprocess_ignore_sigpipe(void)
{
    static gsize once = 0;

    if (g_once_init_enter(&once))
    {
        struct sigaction current;

        if (sigaction(SIGPIPE, NULL, &current) == 0 &&
            current.sa_handler == SIG_DFL)
            signal(SIGPIPE, SIG_IGN);

        g_once_init_leave(&once, 1);
    }
}

/**
 * ai_subprocess_communicate_utf8_bounded: (skip)
 * @subprocess: the spawned #GSubprocess to communicate with
 * @stdin_data: (nullable): UTF-8 data to pipe to the child's stdin
 * @timeout_ms: wall-clock deadline in milliseconds; <= 0 means no
 *   deadline (the caller's @cancellable is then the only bound)
 * @cancellable: (nullable): a #GCancellable
 * @stdout_data: (out) (optional): captured stdout
 * @stderr_data: (out) (optional): the last %AI_SUBPROCESS_STDERR_TAIL_MAX
 *   bytes of stderr, cut on a character boundary and made valid UTF-8
 * @error: (out) (optional): return location for a #GError
 *
 * Like g_subprocess_communicate_utf8(), but guaranteed to return, and
 * holding only a bounded tail of stderr (see
 * ai_subprocess_communicate_tail_async()).
 * When the deadline expires or @cancellable fires, the child is sent
 * SIGTERM (its process group too, when it leads one) and
 * ai_subprocess_kill_tree() runs on a worker. If its pipes still have
 * not reached EOF after a short grace period (a grandchild inherited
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

/* ── Communicating with a bounded stderr tail ────────────────────── */

/**
 * ai_subprocess_utf8_tail: (skip)
 * @data: (nullable): the bytes to take the tail of
 * @length: length of @data in bytes, or -1 if it is NUL-terminated
 * @max_bytes: the most bytes the result may hold, not counting its NUL
 *
 * Returns the end of @data as a newly allocated, valid UTF-8 string of at
 * most @max_bytes bytes.
 *
 * The cut never splits a character.  A cut that lands inside a multibyte
 * sequence steps forward past its continuation bytes (there are at most
 * three, and the step never passes the end of @data).  Bytes that are not
 * UTF-8 at all become U+FFFD; since a replacement can be wider than the
 * byte it replaces, the result is trimmed again, a whole character at a
 * time from the front, until it fits.
 *
 * Returns: (transfer full) (nullable): the tail, or %NULL if @data is %NULL
 */
gchar *
ai_subprocess_utf8_tail(
	const gchar *data,
	gssize       length,
	gsize        max_bytes
){
	const gchar *start;
	const gchar *end;
	const gchar *p;
	gchar *valid;
	gsize valid_len;
	guint skipped;

	if (data == NULL)
		return NULL;

	if (length < 0)
		length = (gssize)strlen(data);

	end   = data + length;
	start = data;
	if ((gsize)length > max_bytes)
		start = end - max_bytes;

	/* Step off the middle of a character the cut split in two. */
	for (skipped = 0;
	     skipped < 3 && start < end && ((guchar)*start & 0xC0) == 0x80;
	     skipped++)
		start++;

	valid     = g_utf8_make_valid(start, (gssize)(end - start));
	valid_len = strlen(valid);

	/* Replacement characters may have grown it: trim whole characters. */
	p = valid;
	while (valid_len - (gsize)(p - valid) > max_bytes)
		p = g_utf8_next_char(p);

	if (p != valid)
		memmove(valid, p, valid_len - (gsize)(p - valid) + 1);

	return valid;
}

/**
 * ai_subprocess_tail_append: (skip)
 * @tail: the rolling buffer
 * @data: bytes just read
 * @length: how many
 * @max_bytes: the most bytes @tail keeps
 *
 * Appends @data to @tail and drops whatever falls off the front, so the
 * buffer never holds more than @max_bytes however much the child writes.
 * The bytes are kept raw: ai_subprocess_utf8_tail() makes the final cut
 * on a character boundary.
 */
void
ai_subprocess_tail_append(
	GString     *tail,
	const gchar *data,
	gsize        length,
	gsize        max_bytes
){
	if (length >= max_bytes)
	{
		g_string_truncate(tail, 0);
		g_string_append_len(tail, data + (length - max_bytes),
		                    (gssize)max_bytes);
		return;
	}

	g_string_append_len(tail, data, (gssize)length);
	if (tail->len > max_bytes)
		g_string_erase(tail, 0, (gssize)(tail->len - max_bytes));
}

/*
 * One communication.  Owned by its GTask (task data); every pipe
 * operation holds a reference to the task, so this outlives all of them.
 */
typedef struct
{
	GSubprocess   *subprocess;      /* owned */
	GCancellable  *cancellable;     /* owned; cancels every operation */
	GSource       *cancel_source;   /* owned; the caller's cancellable */
	GOutputStream *stdout_buffer;   /* owned; NULL without a stdout pipe */
	GString       *stderr_tail;     /* owned; NULL without a stderr pipe */
	guint          outstanding;     /* pipe operations still running */
	GSource       *drain_source;    /* owned; armed once the child exits */
	gboolean       drain_over;      /* the pipes were given up on */
	GError        *error;           /* the first failure, if any */
} TailComm;

static void
tail_comm_free(gpointer data)
{
	TailComm *comm = data;

	if (comm->cancel_source != NULL)
	{
		g_source_destroy(comm->cancel_source);
		g_source_unref(comm->cancel_source);
	}
	if (comm->drain_source != NULL)
	{
		g_source_destroy(comm->drain_source);
		g_source_unref(comm->drain_source);
	}
	g_clear_object(&comm->subprocess);
	g_clear_object(&comm->cancellable);
	g_clear_object(&comm->stdout_buffer);
	if (comm->stderr_tail != NULL)
		g_string_free(comm->stderr_tail, TRUE);
	g_clear_error(&comm->error);
	g_free(comm);
}

/*
 * One operation is done.  The first failure stops the rest -- as
 * g_subprocess_communicate() does -- and the task is answered once the
 * last of them has come back, so no callback can outlive it.
 *
 * A pipe given up on because the child had exited is not a failure: what
 * was read from it is all the child wrote.
 */
static void
tail_comm_settle(
	GTask  *task,
	GError *error
){
	TailComm *comm = g_task_get_task_data(task);

	if (comm->drain_over &&
	    g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_clear_error(&error);

	if (error != NULL)
	{
		if (comm->error == NULL)
		{
			comm->error = error;
			g_cancellable_cancel(comm->cancellable);
		}
		else
			g_error_free(error);
	}

	comm->outstanding--;
	if (comm->outstanding > 0)
	{
		g_object_unref(task);
		return;
	}

	if (comm->error != NULL)
		g_task_return_error(task, g_steal_pointer(&comm->error));
	else
		g_task_return_boolean(task, TRUE);

	g_object_unref(task);
}

/*
 * A child that exits without reading its stdin breaks the pipe.  That is
 * the child's business, not a failed communication: its exit status and
 * output still say what happened.
 */
static void
on_tail_comm_stdin_spliced(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;

	g_output_stream_splice_finish(G_OUTPUT_STREAM(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BROKEN_PIPE))
		g_clear_error(&error);

	tail_comm_settle(G_TASK(user_data), error);
}

static void
on_tail_comm_stdin_closed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;

	g_output_stream_close_finish(G_OUTPUT_STREAM(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BROKEN_PIPE))
		g_clear_error(&error);

	tail_comm_settle(G_TASK(user_data), error);
}

static void
on_tail_comm_stdout(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;

	g_output_stream_splice_finish(G_OUTPUT_STREAM(source), result, &error);
	tail_comm_settle(G_TASK(user_data), error);
}

static void tail_comm_read_stderr(GTask *task);

/*
 * One chunk of stderr: keep its tail and ask for the next, until EOF.
 * Only AI_SUBPROCESS_STDERR_TAIL_MAX bytes are ever held, so a child
 * that writes megabytes of diagnostics costs that much and no more.
 */
static void
on_tail_comm_stderr(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	TailComm *comm = g_task_get_task_data(task);
	GError *error = NULL;
	GBytes *bytes;
	gsize size = 0;
	const gchar *chunk;

	bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result,
	                                         &error);
	if (bytes == NULL)
	{
		tail_comm_settle(task, error);
		return;
	}

	chunk = g_bytes_get_data(bytes, &size);
	if (size == 0)
	{
		/* EOF.  The pipe is the subprocess's, closed when it goes. */
		g_bytes_unref(bytes);
		tail_comm_settle(task, NULL);
		return;
	}

	ai_subprocess_tail_append(comm->stderr_tail, chunk, size,
	                          AI_SUBPROCESS_STDERR_TAIL_MAX);
	g_bytes_unref(bytes);

	/*
	 * The same operation goes on, so it keeps this callback's task
	 * reference.  A cancellation shows up as the next read's error.
	 */
	tail_comm_read_stderr(task);
}

/* Takes over a reference to @task, released when the read completes. */
static void
tail_comm_read_stderr(GTask *task)
{
	TailComm *comm = g_task_get_task_data(task);

	g_input_stream_read_bytes_async(
		g_subprocess_get_stderr_pipe(comm->subprocess),
		AI_SUBPROCESS_STDERR_TAIL_MAX, G_PRIORITY_DEFAULT,
		comm->cancellable, on_tail_comm_stderr, task);
}

/*
 * The child exited a while ago and a pipe is still open: a process it
 * started inherited it.  See on_stream_drain_timeout() in ai-cli-client.c.
 */
static gboolean
on_tail_comm_drain_timeout(gpointer user_data)
{
	TailComm *comm = user_data;

	/* A failure already recorded, the caller's cancel included, stands. */
	if (comm->error == NULL && !g_cancellable_is_cancelled(comm->cancellable))
	{
		comm->drain_over = TRUE;
		g_cancellable_cancel(comm->cancellable);
	}

	return G_SOURCE_REMOVE;
}

static void
on_tail_comm_wait(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	TailComm *comm = g_task_get_task_data(G_TASK(user_data));
	GError *error = NULL;

	/* Low priority: a read that has data is always dispatched first. */
	if (g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error) &&
	    comm->outstanding > 1)
	{
		comm->drain_source = g_timeout_source_new(AI_SUBPROCESS_DRAIN_GRACE_MS);
		g_source_set_priority(comm->drain_source, G_PRIORITY_LOW);
		g_source_set_callback(comm->drain_source,
		                      on_tail_comm_drain_timeout, comm, NULL);
		g_source_attach(comm->drain_source,
		                g_main_context_get_thread_default());
	}
	tail_comm_settle(G_TASK(user_data), error);
}

/* The caller's cancellable fired: stop every pipe operation. */
static gboolean
on_tail_comm_cancelled(
	GCancellable *cancellable,
	gpointer      user_data
){
	TailComm *comm = user_data;

	(void)cancellable;
	g_cancellable_cancel(comm->cancellable);

	return G_SOURCE_REMOVE;
}

/**
 * ai_subprocess_communicate_tail_async: (skip)
 * @subprocess: a #GSubprocess
 * @stdin_data: (nullable): UTF-8 text for the child's stdin
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when the child has exited and its pipes are drained
 * @user_data: data for @callback
 *
 * g_subprocess_communicate_utf8_async() with two differences.  A pipe that
 * a descendant still holds once the child has exited is read for another
 * %AI_SUBPROCESS_DRAIN_GRACE_MS and no longer: waiting for its EOF would
 * hold a finished answer for as long as that process runs.  And stderr is
 * not kept whole.  Only its last %AI_SUBPROCESS_STDERR_TAIL_MAX bytes are
 * held while the child runs, so the memory a chatty or runaway child can
 * cost the caller is bounded.  stdout is kept whole, as before -- it is
 * the answer.
 *
 * Every read and write is asynchronous on the thread-default main
 * context, as with the GLib original: nothing here blocks it.
 *
 * As with the original, cancelling stops the communication and does not
 * terminate the child; the caller decides that.  The source object of
 * the result is @subprocess, so the two finish functions are
 * interchangeable in a callback.
 */
void
ai_subprocess_communicate_tail_async(
	GSubprocess         *subprocess,
	const gchar         *stdin_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	TailComm *comm;
	GOutputStream *stdin_pipe;
	GInputStream *stdout_pipe;
	GInputStream *stderr_pipe;

	g_return_if_fail(G_IS_SUBPROCESS(subprocess));

	task = g_task_new(subprocess, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_subprocess_communicate_tail_async);

	comm = g_new0(TailComm, 1);
	comm->subprocess  = g_object_ref(subprocess);
	comm->cancellable = g_cancellable_new();
	g_task_set_task_data(task, comm, tail_comm_free);

	if (cancellable != NULL)
	{
		comm->cancel_source = g_cancellable_source_new(cancellable);
		g_source_set_callback(comm->cancel_source,
		                      G_SOURCE_FUNC(on_tail_comm_cancelled),
		                      comm, NULL);
		g_source_attach(comm->cancel_source,
		                g_main_context_get_thread_default());
	}

	stdin_pipe  = g_subprocess_get_stdin_pipe(subprocess);
	stdout_pipe = g_subprocess_get_stdout_pipe(subprocess);
	stderr_pipe = g_subprocess_get_stderr_pipe(subprocess);

	/*
	 * Count every operation before starting any, so one that completes
	 * at once cannot answer the task while the others are still to go.
	 * The wait is one; each pipe is one more.
	 */
	ai_wire_prompt(subprocess, stdin_data);
	comm->outstanding = 1;
	if (stdin_pipe != NULL)
		comm->outstanding++;
	if (stdout_pipe != NULL)
		comm->outstanding++;
	if (stderr_pipe != NULL)
		comm->outstanding++;

	if (stdin_pipe != NULL)
	{
		if (stdin_data != NULL && stdin_data[0] != '\0')
		{
			g_autoptr(GBytes) bytes = NULL;
			g_autoptr(GInputStream) prompt = NULL;

			bytes  = g_bytes_new(stdin_data, strlen(stdin_data));
			prompt = g_memory_input_stream_new_from_bytes(bytes);
			g_output_stream_splice_async(stdin_pipe, prompt,
				G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
				G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
				G_PRIORITY_DEFAULT, comm->cancellable,
				on_tail_comm_stdin_spliced, g_object_ref(task));
		}
		else
		{
			g_output_stream_close_async(stdin_pipe, G_PRIORITY_DEFAULT,
				comm->cancellable, on_tail_comm_stdin_closed,
				g_object_ref(task));
		}
	}

	if (stdout_pipe != NULL)
	{
		comm->stdout_buffer = g_memory_output_stream_new_resizable();
		g_output_stream_splice_async(comm->stdout_buffer, stdout_pipe,
			G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
			G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
			G_PRIORITY_DEFAULT, comm->cancellable,
			on_tail_comm_stdout, g_object_ref(task));
	}

	if (stderr_pipe != NULL)
	{
		comm->stderr_tail = g_string_new(NULL);
		tail_comm_read_stderr(g_object_ref(task));
	}

	g_subprocess_wait_async(subprocess, comm->cancellable,
	                        on_tail_comm_wait, task);
}

/**
 * ai_subprocess_communicate_tail_finish: (skip)
 * @subprocess: the #GSubprocess passed to the async call
 * @result: the #GAsyncResult
 * @stdout_data: (out) (optional) (nullable): the child's whole stdout
 * @stderr_data: (out) (optional) (nullable): the last
 *   %AI_SUBPROCESS_STDERR_TAIL_MAX bytes of its stderr, valid UTF-8
 * @error: return location for a #GError
 *
 * Completes ai_subprocess_communicate_tail_async().  stdout must be
 * valid UTF-8, as g_subprocess_communicate_utf8_finish() requires; the
 * stderr tail is made valid instead, since it is a diagnostic and a
 * child's stray byte must not cost the caller the reason it failed.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_subprocess_communicate_tail_finish(
	GSubprocess   *subprocess,
	GAsyncResult  *result,
	gchar        **stdout_data,
	gchar        **stderr_data,
	GError       **error
){
	TailComm *comm;
	g_autofree gchar *out = NULL;

	g_return_val_if_fail(g_task_is_valid(result, subprocess), FALSE);

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;

	comm = g_task_get_task_data(G_TASK(result));

	if (comm->stdout_buffer != NULL)
	{
		GMemoryOutputStream *mem;
		gsize size;

		/* A splice given up on may have left it open; else a no-op. */
		g_output_stream_close(comm->stdout_buffer, NULL, NULL);
		mem  = G_MEMORY_OUTPUT_STREAM(comm->stdout_buffer);
		size = g_memory_output_stream_get_data_size(mem);
		out  = g_memory_output_stream_steal_data(mem);
		out  = g_realloc(out, size + 1);
		out[size] = '\0';
		ai_wire_exited(subprocess, out,
		               comm->stderr_tail != NULL ? comm->stderr_tail->str : NULL);

		if (!g_utf8_validate(out, (gssize)size, NULL))
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
			                    "Invalid UTF-8 in child process stdout");
			return FALSE;
		}
	}

	if (stdout_data != NULL)
		*stdout_data = g_steal_pointer(&out);

	if (stderr_data != NULL)
		*stderr_data = comm->stderr_tail != NULL
			? ai_subprocess_utf8_tail(comm->stderr_tail->str,
			                          (gssize)comm->stderr_tail->len,
			                          AI_SUBPROCESS_STDERR_TAIL_MAX)
			: NULL;

	return TRUE;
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

/* ── Where a child started, for after it is reaped (VENTURE #301) ── */

#ifndef PIDFD_SIGNAL_PROCESS_GROUP
#define PIDFD_SIGNAL_PROCESS_GROUP (1U << 2)
#endif

#define AI_SUBPROCESS_ORIGIN_KEY "ai-subprocess-origin"

/*
 * What a kill needs once GLib has reaped the child and zeroed its pid.
 *
 * @pid:   the child, as it was at spawn
 * @pgid:  the process group it leads, or 0 when it leads none (it shares
 *         the caller's group, or never got one)
 * @pidfd: a pidfd for the child, or -1.  It pins the kernel's struct pid,
 *         which is also the group's: a pidfd_send_signal() with
 *         PIDFD_SIGNAL_PROCESS_GROUP reaches the members of exactly this
 *         group after the leader is gone, and never a later group that
 *         happens to get the same number
 * @start: the child's start time, read only where the kernel cannot
 *         signal a group through a pidfd (before 6.9); the /proc
 *         fallback uses it to tell this group from a recycled number
 */
struct _SubprocessOrigin
{
    pid_t    pid;
    pid_t    pgid;
    gint     pidfd;
    guint64  start;
    gboolean start_known;
};

/* -1 not yet known, 0 no, 1 yes.  Learned from the first answer. */
static gint pidfd_group_signal_works = -1;

static void
origin_free(gpointer data)
{
    SubprocessOrigin *origin = data;

    if (origin->pidfd >= 0)
        (void)close(origin->pidfd);
    g_free(origin);
}

static SubprocessOrigin *
origin_get(GSubprocess *subprocess)
{
    return g_object_get_data(G_OBJECT(subprocess), AI_SUBPROCESS_ORIGIN_KEY);
}

/*
 * Signal the group the child led, through its pidfd.  One system call:
 * no /proc, no allocation, so any thread may call it.
 */
static GroupSignal
origin_signal_group(const SubprocessOrigin *origin, gint signum)
{
    if (origin == NULL || origin->pgid <= 1 || origin->pgid == getpgrp())
        return GROUP_SIGNAL_NONE;

    if (origin->pidfd < 0 || g_atomic_int_get(&pidfd_group_signal_works) == 0)
        return GROUP_SIGNAL_UNSUPPORTED;

#ifdef SYS_pidfd_send_signal
    if (syscall(SYS_pidfd_send_signal, origin->pidfd, signum, NULL,
                PIDFD_SIGNAL_PROCESS_GROUP) == 0)
    {
        g_atomic_int_set(&pidfd_group_signal_works, 1);
        return GROUP_SIGNAL_SENT;
    }

    if (errno == ESRCH || errno == EPERM)
    {
        g_atomic_int_set(&pidfd_group_signal_works, 1);
        return GROUP_SIGNAL_EMPTY;
    }

    if (errno == EINVAL || errno == ENOSYS)
        g_atomic_int_set(&pidfd_group_signal_works, 0);
#endif

    return GROUP_SIGNAL_UNSUPPORTED;
}

/*
 * Signal the child alone through its pidfd, by identity: a reaped child
 * answers ESRCH (EMPTY), never a process that got its number since.
 */
static GroupSignal
origin_signal_process(const SubprocessOrigin *origin, gint signum)
{
    if (origin == NULL || origin->pidfd < 0)
        return GROUP_SIGNAL_UNSUPPORTED;

#ifdef SYS_pidfd_send_signal
    if (syscall(SYS_pidfd_send_signal, origin->pidfd, signum, NULL, 0) == 0)
        return GROUP_SIGNAL_SENT;

    if (errno == ESRCH)
        return GROUP_SIGNAL_EMPTY;
#else
    (void)signum;
#endif

    return GROUP_SIGNAL_UNSUPPORTED;
}

/* Whether the spawn recorded a group of the child's own. */
static gboolean
origin_has_group(const SubprocessOrigin *origin)
{
    return origin != NULL && origin->pgid > 1 && origin->pgid != getpgrp();
}

static gboolean
origin_has_pidfd(const SubprocessOrigin *origin)
{
    return origin != NULL && origin->pidfd >= 0;
}

/**
 * ai_subprocess_set_origin: (skip)
 * @subprocess: a child spawned a moment ago
 * @pgid: the process group the child reported from its child setup, or 0
 * @pidfd: a pidfd for the child, or -1; taken over
 *
 * Record what ai_subprocess_kill_tree() needs after GLib reaps
 * @subprocess.  GLib zeroes the pid of a reaped #GSubprocess, and the
 * number may then be anybody's, but a background job the child left in
 * its group lives on, holding its pipes.  The group id stays the dead
 * leader's pid, and only the pidfd says which group that is.
 *
 * The pidfd should come from the child itself (see
 * ai_cli_client_create_launcher()): one opened here, after the spawn
 * returned, could already name a recycled pid.  A @pgid that is not the
 * child's own pid, or is the caller's group, records no group.
 *
 * Where the kernel cannot signal a group through a pidfd, the child's
 * start time is read from /proc now, for the fallback that checks a
 * group against it.  That read happens only there.
 */
void
ai_subprocess_set_origin(
    GSubprocess *subprocess,
    pid_t        pgid,
    gint         pidfd
){
    SubprocessOrigin *origin;
    const gchar *identifier;

    g_return_if_fail(G_IS_SUBPROCESS(subprocess));

    origin = g_new0(SubprocessOrigin, 1);
    origin->pidfd = pidfd;

    identifier = g_subprocess_get_identifier(subprocess);
    if (identifier != NULL)
        origin->pid = (pid_t)g_ascii_strtoll(identifier, NULL, 10);

    if (pgid > 1 && pgid != getpgrp() &&
        (origin->pid <= 1 || pgid == origin->pid))
        origin->pgid = pgid;

    /* Learn once whether the group can be signalled through the pidfd. */
    if (origin->pgid > 1 && origin->pidfd >= 0 &&
        g_atomic_int_get(&pidfd_group_signal_works) < 0)
        (void)origin_signal_group(origin, 0);

    if (origin->pgid > 1 && origin->pid > 1 &&
        (origin->pidfd < 0 ||
         g_atomic_int_get(&pidfd_group_signal_works) == 0))
    {
        ProcEntry entry;

        if (proc_entry_read(origin->pid, &entry) &&
            entry.pgrp == origin->pgid)
        {
            origin->start = entry.start;
            origin->start_known = TRUE;
        }
    }

    g_object_set_data_full(G_OBJECT(subprocess), AI_SUBPROCESS_ORIGIN_KEY,
                           origin, origin_free);
}

/**
 * ai_subprocess_tree_alive: (skip)
 * @subprocess: a CLI child
 *
 * Whether @subprocess, or anything it left in its process group, may
 * still be running.  System calls only, no /proc: safe on a main loop.
 * Where only a group number is known (no pidfd), a live group of that
 * number counts, so the answer errs towards alive.
 *
 * Returns: %FALSE once there is nothing left a kill could reach
 */
gboolean
ai_subprocess_tree_alive(GSubprocess *subprocess)
{
    const gchar *identifier;
    SubprocessOrigin *origin;
    pid_t pid = 0;

    g_return_val_if_fail(G_IS_SUBPROCESS(subprocess), FALSE);

    identifier = g_subprocess_get_identifier(subprocess);
    if (identifier != NULL)
        pid = (pid_t)g_ascii_strtoll(identifier, NULL, 10);
    if (pid > 1 && (kill(pid, 0) == 0 || errno != ESRCH))
        return TRUE;

    origin = origin_get(subprocess);
    switch (origin_signal_group(origin, 0))
    {
        case GROUP_SIGNAL_SENT:
            return TRUE;
        case GROUP_SIGNAL_UNSUPPORTED:
            return killpg(origin->pgid, 0) == 0 || errno == EPERM;
        case GROUP_SIGNAL_NONE:
        case GROUP_SIGNAL_EMPTY:
        default:
            return FALSE;
    }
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
    GSubprocess      *subprocess;
    GArray           *groups;    /* GroupEntry */
    GArray           *members;   /* ProcEntry */
    SubprocessOrigin *origin;    /* borrowed from @subprocess, or NULL */
    pid_t             leader_pid;
    guint64           leader_start;
    gboolean          leader_known;
    guint             grace_ms;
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

/*
 * Signal one recorded group.  The child's own group goes through its
 * pidfd where the kernel can do that: exactly that group, members only,
 * even with the leader gone.  Returns whether the pidfd answered, sent
 * or empty; otherwise the caller falls back to the number.
 */
static gboolean
kill_tree_signal_origin_group(KillTree *tree, pid_t pgid, gint signum)
{
    if (tree->origin == NULL || pgid != tree->origin->pgid)
        return FALSE;

    switch (origin_signal_group(tree->origin, signum))
    {
        case GROUP_SIGNAL_SENT:
        case GROUP_SIGNAL_EMPTY:
            return TRUE;
        case GROUP_SIGNAL_NONE:
        case GROUP_SIGNAL_UNSUPPORTED:
        default:
            return FALSE;
    }
}

static void
kill_tree_signal(KillTree *tree, gint signum)
{
    guint i;

    for (i = 0; i < tree->groups->len; i++)
    {
        pid_t pgid = g_array_index(tree->groups, GroupEntry, i).pgid;

        if (!kill_tree_signal_origin_group(tree, pgid, signum))
            (void)killpg(pgid, signum);
    }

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

        if (kill_tree_signal_origin_group(tree, group->pgid, SIGKILL))
            continue;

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

typedef struct
{
    KillTree  *tree;
    GMainLoop *loop;
} KillGrace;

/*
 * The grace wait runs on the killer thread's own context. A timeout
 * source, not a sleep: the caller's loop can stop and this one still
 * fires. The thread itself dies with this process, so a caller that
 * exits during the grace has already sent SIGTERM and does not send
 * SIGKILL. PDEATHSIG on the direct child covers that exit.
 */
static gboolean
kill_tree_grace_fired(gpointer data)
{
    KillGrace *grace = data;

    kill_tree_finish(grace->tree);
    g_main_loop_quit(grace->loop);
    return G_SOURCE_REMOVE;
}

static gpointer
kill_tree_thread(gpointer data)
{
    KillTree *tree = data;
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GMainLoop) loop = NULL;
    GSource *source = NULL;
    KillGrace grace;

    context = g_main_context_new();
    loop = g_main_loop_new(context, FALSE);
    grace.tree = tree;
    grace.loop = loop;

    source = g_timeout_source_new(tree->grace_ms);
    g_source_set_callback(source, kill_tree_grace_fired, &grace, NULL);
    g_source_attach(source, context);
    g_source_unref(source);

    g_main_loop_run(loop);
    kill_tree_free(tree);

    return NULL;
}

/*
 * One kill owns the subprocess. Cancel and dispose both call in, and
 * the second must not start another SIGKILL thread.
 */
static GMutex kill_tree_once_lock;

static void
kill_tree_once_ensure(void)
{
    static gsize ready = 0;

    if (g_once_init_enter(&ready))
    {
        g_mutex_init(&kill_tree_once_lock);
        g_once_init_leave(&ready, 1);
    }
}

static gboolean
kill_tree_claim(GSubprocess *subprocess)
{
    gboolean first;

    kill_tree_once_ensure();
    g_mutex_lock(&kill_tree_once_lock);
    first = g_object_get_data(G_OBJECT(subprocess),
                              "ai-subprocess-kill-tree") == NULL;
    if (first)
        g_object_set_data(G_OBJECT(subprocess),
                          "ai-subprocess-kill-tree",
                          GINT_TO_POINTER(1));
    g_mutex_unlock(&kill_tree_once_lock);

    return first;
}

/*
 * The child is reaped: its pid says nothing any more.  Seed @tree with
 * what is left in the group it led, read from /proc, then collect what
 * those started as for a live child.
 *
 * The group is trusted only when it can be told from a recycled number.
 * With a pidfd the kernel answers that directly: a signal 0 that reaches
 * the group before and after the read means the number is still that
 * group's, since a number cannot belong to two groups at once.  Without
 * one, the leader's start time stands in: a process now holding the
 * leader's pid with another start time leads a different group, and a
 * member that started before the leader cannot have joined its group.
 * With neither, nothing is signalled.
 *
 * Returns: %FALSE when there is nothing to kill
 */
static gboolean
kill_tree_seed_orphan(KillTree *tree)
{
    const SubprocessOrigin *origin = tree->origin;
    g_autoptr(GArray) table = NULL;
    GroupSignal before;
    const ProcEntry *holder;
    guint i;

    if (origin == NULL || origin->pgid <= 1 || origin->pgid == getpgrp())
        return FALSE;

    before = origin_signal_group(origin, 0);
    if (before == GROUP_SIGNAL_EMPTY || before == GROUP_SIGNAL_NONE)
        return FALSE;
    if (before == GROUP_SIGNAL_UNSUPPORTED && !origin->start_known)
        return FALSE;

    table = proc_table_read();

    if (before == GROUP_SIGNAL_SENT)
    {
        if (origin_signal_group(origin, 0) != GROUP_SIGNAL_SENT)
            return FALSE;
    }
    else
    {
        holder = proc_table_find(table, origin->pgid);
        if (holder != NULL && holder->start != origin->start)
            return FALSE;
    }

    kill_tree_add_group(tree, table, origin->pgid);

    for (i = 0; i < table->len; i++)
    {
        const ProcEntry *entry = &g_array_index(table, ProcEntry, i);

        if (entry->pgrp != origin->pgid || entry->pid == getpid())
            continue;
        if (before != GROUP_SIGNAL_SENT && entry->start < origin->start)
            continue;

        g_array_append_val(tree->members, *entry);
    }

    kill_tree_collect(tree, table);

    return tree->members->len > 0 || before == GROUP_SIGNAL_SENT;
}

static void kill_tree_run(GSubprocess *subprocess, guint grace_ms,
                          const KillFreeze *frozen);

/*
 * Whether there is anything a kill could reach: a pid, or a group the
 * spawn recorded.  Without either a kill is not claimed, so a later one
 * with more to go on is not refused.
 */
static gboolean
kill_tree_worth_claiming(GSubprocess *subprocess)
{
    const gchar *identifier;

    identifier = g_subprocess_get_identifier(subprocess);
    if (identifier != NULL)
        return g_ascii_strtoll(identifier, NULL, 10) > 1;

    return origin_get(subprocess) != NULL;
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
 * signal comes from a thread of its own, after a timeout source on
 * that thread's private main context, so it arrives whether or not
 * anybody still iterates the caller's main context.  The call itself
 * returns at once.  A second call for the same @subprocess does
 * nothing: the first already owns both signals.
 *
 * Never signals the caller's own process group.  Where there is no
 * /proc only the CLI's group is signalled.  A child that has exited is
 * left alone: what it started can no longer be found.  On the second
 * signal a process group is included only when its leader is still the
 * process that led it, or a member recorded the first time is still in
 * it; a recycled pid is left alone.  The thread that sends that signal
 * runs only while this process does: a caller that exits during the
 * grace has already sent SIGTERM and does not send SIGKILL.
 *
 * A child GLib has already reaped has no pid left, but whatever it left
 * in its process group may still run, holding its pipes.  When the
 * spawn recorded the group (ai_subprocess_set_origin()), that group and
 * what descends from its members get the same two signals, through the
 * child's pidfd where the kernel allows it.  A recycled group number is
 * never signalled.
 */
void
ai_subprocess_kill_tree(
    GSubprocess *subprocess,
    guint        grace_ms
){
    g_return_if_fail(G_IS_SUBPROCESS(subprocess));

    if (!kill_tree_worth_claiming(subprocess))
        return;

    if (!kill_tree_claim(subprocess))
        return;

    kill_tree_run(subprocess, grace_ms, NULL);
}

/*
 * Tests only: called on the thread that walks /proc, before it does.
 * A hook that sleeps shows whether that thread is the caller's.
 */
static gpointer kill_tree_walk_hook;

void
ai_subprocess_set_walk_hook(AiSubprocessWalkHook hook)
{
    g_atomic_pointer_set(&kill_tree_walk_hook, (gpointer)hook);
}

/*
 * Tests only: called on the walking thread after the child's pid has
 * been read and before /proc is, so a test can have GLib reap the child
 * in between (VENTURE #295 follow-up).
 */
static gpointer kill_tree_read_hook;

void
ai_subprocess_set_read_hook(AiSubprocessReadHook hook)
{
    g_atomic_pointer_set(&kill_tree_read_hook, (gpointer)hook);
}

/*
 * The CLI itself, by pid, where the walk did not read it (no /proc, or
 * it was reaped in between).  Through its pidfd when the spawn recorded
 * one for this pid: a reaped child answers ESRCH and nothing is sent,
 * where kill() of the number could reach whoever was handed it since.
 */
static void
kill_tree_signal_leader(KillTree *tree, pid_t pid, gint signum)
{
    if (pid <= 1)
        return;

    if (tree->origin != NULL && tree->origin->pid == pid &&
        origin_signal_process(tree->origin, signum) != GROUP_SIGNAL_UNSUPPORTED)
        return;

    (void)kill(pid, signum);
}

/*
 * The walk, both signals and the SIGKILL thread, for a claimed kill.
 *
 * @frozen is what ai_subprocess_kill_tree_async() stopped on the caller,
 * or %NULL for a kill that stopped nothing.  Invariant: every process
 * kill_tree_freeze() stopped is sent SIGCONT, after the SIGTERM (or
 * SIGKILL), on every path out of here -- a child with no pid left, a
 * walk that found nothing, a kill with no grace, and a SIGKILL thread
 * that could not start -- and that SIGCONT reaches the frozen target the
 * way the stop did (kill_tree_release()), not only through what the walk
 * found.  A stopped process the walk misses would otherwise stay in
 * state T for good: its group may already be orphaned, so the kernel
 * sends it no SIGCONT, and every later kill of this subprocess is
 * refused by kill_tree_claim().  ai_subprocess_kill_tree_async() runs
 * this on the caller when no worker can start, so that path holds too.
 */
static void
kill_tree_run(
    GSubprocess      *subprocess,
    guint             grace_ms,
    const KillFreeze *frozen
){
    const gchar *identifier;
    g_autoptr(GArray) table = NULL;
    AiSubprocessWalkHook hook;
    AiSubprocessReadHook read_hook;
    KillTree *tree;
    ProcEntry leader;
    pid_t pid;

    hook = (AiSubprocessWalkHook)g_atomic_pointer_get(&kill_tree_walk_hook);
    if (hook != NULL)
        hook();

    identifier = g_subprocess_get_identifier(subprocess);
    pid = identifier != NULL ?
          (pid_t)g_ascii_strtoll(identifier, NULL, 10) : 0;
    if (identifier != NULL && pid <= 1)
    {
        kill_tree_release(subprocess, frozen, grace_ms == 0 ?
                          SIGKILL : SIGTERM);
        return;
    }

    read_hook = (AiSubprocessReadHook)g_atomic_pointer_get(&kill_tree_read_hook);
    if (read_hook != NULL)
        read_hook(subprocess, pid);

    tree = g_new0(KillTree, 1);
    tree->subprocess = g_object_ref(subprocess);
    tree->groups = g_array_new(FALSE, FALSE, sizeof(GroupEntry));
    tree->members = g_array_new(FALSE, FALSE, sizeof(ProcEntry));
    tree->origin = origin_get(subprocess);
    tree->grace_ms = grace_ms;

    memset(&leader, 0, sizeof(leader));
    if (pid <= 1)
    {
        if (!kill_tree_seed_orphan(tree))
        {
            kill_tree_release(subprocess, frozen, grace_ms == 0 ?
                              SIGKILL : SIGTERM);
            kill_tree_free(tree);
            return;
        }
    }
    else if (proc_entry_read(pid, &leader))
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
    else if (origin_has_group(tree->origin) && kill_tree_seed_orphan(tree))
    {
        /*
         * The pid was read, but the child is gone from /proc now: GLib
         * reaped it in between, and getpgid() of its number fails too.
         * Its group may still hold what it started -- stopped, if
         * kill_tree_freeze() got there first -- so seed from the group
         * recorded at spawn exactly as for a child reaped before the
         * kill, and the group gets SIGTERM, SIGCONT and the SIGKILL pass.
         * Without /proc the seed is the group alone, through the pidfd.
         */
    }
    else
    {
        /* Whatever a failed seed left is not trusted. */
        g_array_set_size(tree->groups, 0);
        g_array_set_size(tree->members, 0);

        if (getpgid(pid) == pid && pid != getpgrp())
        {
            GroupEntry group;

            memset(&group, 0, sizeof(group));
            group.pgid = pid;
            g_array_append_val(tree->groups, group);
        }
    }

    if (grace_ms == 0)
    {
        kill_tree_signal(tree, SIGKILL);
        g_subprocess_force_exit(subprocess);
        kill_tree_release(subprocess, frozen, SIGKILL);
        kill_tree_free(tree);
        return;
    }

    kill_tree_signal(tree, SIGTERM);

    /* Where there is no /proc, the leader was not read: it gets one too. */
    if (tree->members->len == 0)
        kill_tree_signal_leader(tree, pid, SIGTERM);

    /*
     * Stopped by kill_tree_freeze(): the SIGTERM is pending until the
     * processes run again.  SIGCONT goes to the walked set after it,
     * and both go to the frozen target by the way it was stopped, in
     * case the walk did not find it.
     */
    if (frozen != NULL)
    {
        kill_tree_thaw_signal(subprocess, frozen, SIGTERM);
        kill_tree_signal(tree, SIGCONT);
        if (tree->members->len == 0)
            kill_tree_signal_leader(tree, pid, SIGCONT);
        kill_tree_thaw_signal(subprocess, frozen, SIGCONT);
    }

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
            kill_tree_thaw_signal(subprocess, frozen, SIGKILL);
            g_subprocess_force_exit(subprocess);
            kill_tree_free(tree);
            return;
        }

        g_thread_unref(thread);
    }
}

typedef struct
{
    GSubprocess *subprocess;
    guint        grace_ms;
    KillFreeze   frozen;
} KillAsync;

static gpointer
kill_tree_async_thread(gpointer data)
{
    KillAsync *job = data;

    kill_tree_run(job->subprocess, job->grace_ms, &job->frozen);
    g_object_unref(job->subprocess);
    g_free(job);

    return NULL;
}

/**
 * ai_subprocess_kill_tree_async: (skip)
 * @subprocess: a CLI child
 * @grace_ms: as for ai_subprocess_kill_tree()
 *
 * ai_subprocess_kill_tree() for a caller on a main loop (VENTURE #295).
 *
 * On the caller: SIGSTOP to the child and its process group, through the
 * pidfd recorded at spawn wherever there is one (so by identity, even
 * for a child already reaped), and nothing else --
 * system calls, no /proc, no allocation beyond the job.  The child can
 * no longer exit and orphan what it started, so the tree stays where
 * the walk will look.
 *
 * On a worker: the /proc walk, SIGTERM to the tree, SIGCONT to the same
 * set so the stopped processes take it, and the SIGKILL pass @grace_ms
 * later, exactly as ai_subprocess_kill_tree().
 *
 * Returns at once.  A second call, of either function, for the same
 * @subprocess does nothing.  If no thread can be started the walk runs
 * on the caller: leaving the tree stopped would be worse.
 */
void
ai_subprocess_kill_tree_async(
    GSubprocess *subprocess,
    guint        grace_ms
){
    KillAsync *job;
    GError *error = NULL;
    GThread *thread;

    g_return_if_fail(G_IS_SUBPROCESS(subprocess));

    if (!kill_tree_worth_claiming(subprocess))
        return;

    if (!kill_tree_claim(subprocess))
        return;

    job = g_new0(KillAsync, 1);
    job->subprocess = g_object_ref(subprocess);
    job->grace_ms = grace_ms;
    kill_tree_freeze(subprocess, &job->frozen);

    thread = g_thread_try_new("ai-kill-async", kill_tree_async_thread,
                              job, &error);
    if (thread == NULL)
    {
        g_message("ai-cli: could not schedule the tree kill: %s",
                  error->message);
        g_clear_error(&error);
        kill_tree_async_thread(job);
        return;
    }

    g_thread_unref(thread);
}
