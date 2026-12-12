/*
 * test-cli-lifetime.c - a CLI child and its grandchild die with the client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The fake CLI is a shell that records its pid, starts one background
 * sleep (the grandchild) and then waits. Job control is off, so that
 * sleep stays in the shell's process group. Killing the shell's pid
 * leaves the sleep running. Killing the group does not.
 *
 * The polls are timeout sources on a main loop owned by the test.
 * Nothing here sleeps on that loop.
 */

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-error.h"
#include "core/ai-subprocess-util.h"

/* Hang guards, not expectations: each wait ends as soon as its event does. */
#define LIFE_FILE_BOUND_MS 30000
#define LIFE_GONE_BOUND_MS 30000
/* The read hook waits twice (the stop, then the reap) before it reports. */
#define LIFE_HOOK_BOUND_MS 90000

typedef struct
{
	gchar     *parent_path;
	gchar     *grand_path;
	pid_t      parent_pid;
	pid_t      grand_pid;
	gboolean   parent_gone;
	gboolean   grand_gone;
	GMainLoop *loop;
} LifeWait;

static gboolean
pid_is_gone(pid_t pid)
{
	if (pid <= 1)
		return FALSE;
	if (kill(pid, 0) == 0)
		return FALSE;
	return errno == ESRCH;
}

static pid_t
read_pid_file(const gchar *path)
{
	g_autofree gchar *text = NULL;
	gchar *end = NULL;
	gint64 value;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return 0;

	value = g_ascii_strtoll(g_strstrip(text), &end, 10);
	if (end == g_strstrip(text) || value <= 1)
		return 0;

	return (pid_t)value;
}

/*
 * The shell is gone once force_exit has run, so the group has to be
 * reached through whichever member is still alive.
 */
static void
kill_pid_and_group(pid_t pid)
{
	pid_t pgid;

	if (pid <= 1)
		return;

	pgid = getpgid(pid);
	if (pgid > 1 && pgid != getpgrp())
		(void)killpg(pgid, SIGKILL);
	(void)kill(pid, SIGKILL);
}

static gboolean
on_files_ready(gpointer data)
{
	LifeWait *wait = data;

	if (wait->parent_pid <= 1)
		wait->parent_pid = read_pid_file(wait->parent_path);
	if (wait->grand_pid <= 1)
		wait->grand_pid = read_pid_file(wait->grand_path);

	if (wait->parent_pid > 1 && wait->grand_pid > 1)
	{
		g_main_loop_quit(wait->loop);
		return G_SOURCE_REMOVE;
	}

	return G_SOURCE_CONTINUE;
}

static gboolean
on_pids_gone(gpointer data)
{
	LifeWait *wait = data;

	wait->parent_gone = pid_is_gone(wait->parent_pid);
	wait->grand_gone = pid_is_gone(wait->grand_pid);

	if (wait->parent_gone && wait->grand_gone)
	{
		g_main_loop_quit(wait->loop);
		return G_SOURCE_REMOVE;
	}

	return G_SOURCE_CONTINUE;
}

static gboolean
on_wait_deadline(gpointer data)
{
	LifeWait *wait = data;

	g_main_loop_quit(wait->loop);
	return G_SOURCE_REMOVE;
}

static void
run_bounded(LifeWait *wait, GSourceFunc tick, guint bound_ms)
{
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GMainLoop) loop = NULL;
	GSource *poll = NULL;
	GSource *deadline = NULL;

	context = g_main_context_new();
	loop = g_main_loop_new(context, FALSE);
	wait->loop = loop;

	poll = g_timeout_source_new(50);
	g_source_set_callback(poll, tick, wait, NULL);
	g_source_attach(poll, context);
	g_source_unref(poll);

	deadline = g_timeout_source_new(bound_ms);
	g_source_set_callback(deadline, on_wait_deadline, wait, NULL);
	g_source_attach(deadline, context);
	g_source_unref(deadline);

	g_main_loop_run(loop);
	wait->loop = NULL;
}

static gboolean
wait_for_pid_files(LifeWait *wait)
{
	run_bounded(wait, on_files_ready, LIFE_FILE_BOUND_MS);
	return wait->parent_pid > 1 && wait->grand_pid > 1;
}

static void
wait_until_both_gone(LifeWait *wait)
{
	wait->parent_gone = pid_is_gone(wait->parent_pid);
	wait->grand_gone = pid_is_gone(wait->grand_pid);
	if (wait->parent_gone && wait->grand_gone)
		return;

	run_bounded(wait, on_pids_gone, LIFE_GONE_BOUND_MS);
	wait->parent_gone = pid_is_gone(wait->parent_pid);
	wait->grand_gone = pid_is_gone(wait->grand_pid);
}

static gchar *
hang_script(const gchar *parent_path, const gchar *grand_path)
{
	g_autofree gchar *parent_q = NULL;
	g_autofree gchar *grand_q = NULL;

	parent_q = g_shell_quote(parent_path);
	grand_q = g_shell_quote(grand_path);

	/*
	 * wait, not a second sleep: the only processes are the shell and
	 * the one background sleep. The sleep inherits the shell's group.
	 */
	return g_strdup_printf("echo $$ > %s; sleep 300 & echo $! > %s; wait",
	                       parent_q, grand_q);
}

static void
life_wait_clear(LifeWait *wait, const gchar *dir)
{
	kill_pid_and_group(wait->parent_pid);
	kill_pid_and_group(wait->grand_pid);

	if (wait->parent_path != NULL)
		(void)g_unlink(wait->parent_path);
	if (wait->grand_path != NULL)
		(void)g_unlink(wait->grand_path);
	if (dir != NULL)
		(void)g_rmdir(dir);

	g_free(wait->parent_path);
	g_free(wait->grand_path);
	wait->parent_path = NULL;
	wait->grand_path = NULL;
}

static GSubprocess *
spawn_hang(AiCliClient *client, const gchar *script, GError **error)
{
	const gchar *argv[] = { "sh", "-c", NULL, NULL };

	argv[2] = script;
	return ai_cli_client_spawn(client, argv,
	                           G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                           G_SUBPROCESS_FLAGS_STDERR_PIPE,
	                           error);
}

static gpointer
cancel_after_200ms(gpointer data)
{
	g_usleep(200 * 1000);
	g_cancellable_cancel(G_CANCELLABLE(data));
	return NULL;
}

/*
 * Cancelling the synchronous communicate must end the shell and the
 * sleep. force_exit of the shell's pid does not.
 */
static void
test_cancel_kills_child_and_grandchild(void)
{
	g_autoptr(AiCliClient) client = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *script = NULL;
	LifeWait wait;
	GThread *thread = NULL;
	gboolean ok;
	gboolean parent_gone;
	gboolean grand_gone;

	memset(&wait, 0, sizeof(wait));
	dir = g_dir_make_tmp("ai-glib-life-XXXXXX", &error);
	g_assert_no_error(error);
	wait.parent_path = g_build_filename(dir, "parent", NULL);
	wait.grand_path = g_build_filename(dir, "grand", NULL);
	script = hang_script(wait.parent_path, wait.grand_path);

	client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	proc = spawn_hang(client, script, &error);
	g_assert_no_error(error);
	g_assert_nonnull(proc);

	if (!wait_for_pid_files(&wait))
	{
		life_wait_clear(&wait, dir);
		g_test_message("pid files never appeared");
		g_assert_true(wait.parent_pid > 1 && wait.grand_pid > 1);
		return;
	}

	cancellable = g_cancellable_new();
	thread = g_thread_new("life-cancel", cancel_after_200ms, cancellable);
	ok = ai_subprocess_communicate_utf8_bounded(proc, NULL, 8000,
	                                            cancellable,
	                                            NULL, NULL, &error);
	g_thread_join(thread);

	g_assert_false(ok);
	g_assert_error(error, AI_ERROR, AI_ERROR_CANCELLED);

	wait_until_both_gone(&wait);
	parent_gone = wait.parent_gone;
	grand_gone = wait.grand_gone;
	if (!parent_gone || !grand_gone)
		g_test_message("after cancel parent %d gone=%d grand %d gone=%d",
		               (gint)wait.parent_pid, parent_gone,
		               (gint)wait.grand_pid, grand_gone);

	life_wait_clear(&wait, dir);
	g_assert_true(parent_gone);
	g_assert_true(grand_gone);
}

/*
 * Dropping the client must end a child the caller has already unref'd.
 * GSubprocess finalize does not signal it, and neither did the client's.
 */
static void
test_unref_kills_grandchild(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *script = NULL;
	AiCliClient *client = NULL;
	GSubprocess *proc = NULL;
	LifeWait wait;
	gboolean parent_gone;
	gboolean grand_gone;

	memset(&wait, 0, sizeof(wait));
	dir = g_dir_make_tmp("ai-glib-life-XXXXXX", &error);
	g_assert_no_error(error);
	wait.parent_path = g_build_filename(dir, "parent", NULL);
	wait.grand_path = g_build_filename(dir, "grand", NULL);
	script = hang_script(wait.parent_path, wait.grand_path);

	client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	proc = spawn_hang(client, script, &error);
	g_assert_no_error(error);
	g_assert_nonnull(proc);

	if (!wait_for_pid_files(&wait))
	{
		g_object_unref(proc);
		g_object_unref(client);
		life_wait_clear(&wait, dir);
		g_test_message("pid files never appeared");
		g_assert_true(FALSE);
		return;
	}

	g_object_unref(proc);
	g_object_unref(client);
	proc = NULL;
	client = NULL;

	wait_until_both_gone(&wait);
	parent_gone = wait.parent_gone;
	grand_gone = wait.grand_gone;
	if (!parent_gone || !grand_gone)
		g_test_message("after unref parent %d gone=%d grand %d gone=%d",
		               (gint)wait.parent_pid, parent_gone,
		               (gint)wait.grand_pid, grand_gone);

	life_wait_clear(&wait, dir);
	g_assert_true(parent_gone);
	g_assert_true(grand_gone);
}

static gchar *
own_cgroup_relpath(void)
{
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;
	gsize i;

	if (!g_file_get_contents("/proc/self/cgroup", &contents, NULL, NULL))
		return NULL;

	lines = g_strsplit(contents, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		if (g_str_has_prefix(lines[i], "0::"))
			return g_strdup(lines[i] + 3);
	}

	return NULL;
}

static gchar *
cgroup_fs_dir(const gchar *proc_path)
{
	while (*proc_path == '/')
		proc_path++;
	if (*proc_path == '\0')
		return g_strdup("/sys/fs/cgroup");
	return g_build_filename("/sys/fs/cgroup", proc_path, NULL);
}

static gchar *
make_child_cgroup(void)
{
	g_autofree gchar *own = NULL;
	g_autofree gchar *own_dir = NULL;
	g_autofree gchar *subtree_path = NULL;
	g_autofree gchar *subtree = NULL;
	g_autofree gchar *name = NULL;
	gchar *dir;

	own = own_cgroup_relpath();
	if (own == NULL)
	{
		g_test_skip("no cgroup v2 hierarchy");
		return NULL;
	}

	own_dir = cgroup_fs_dir(own);
	subtree_path = g_build_filename(own_dir, "cgroup.subtree_control", NULL);
	if (!g_file_get_contents(subtree_path, &subtree, NULL, NULL))
	{
		g_test_skip("this cgroup has no readable subtree_control");
		return NULL;
	}
	if (g_strstrip(subtree)[0] != '\0')
	{
		g_test_skip("this cgroup enables controllers for its children");
		return NULL;
	}

	name = g_strdup_printf("ai-glib-life-%d-%u",
	                       (gint)getpid(), g_random_int());
	dir = g_build_filename(own_dir, name, NULL);
	if (g_mkdir(dir, 0755) != 0)
	{
		g_autofree gchar *why = NULL;

		why = g_strdup_printf("cannot make a child cgroup: %s",
		                      g_strerror(errno));
		g_test_skip(why);
		g_free(dir);
		return NULL;
	}

	return dir;
}

/*
 * The cgroup path and the group kill have to agree. Unref still ends
 * the grandchild, and the empty cgroup can then be removed.
 */
static void
test_unref_in_cgroup_kills_grandchild(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cgroup_dir = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *script = NULL;
	AiCliClient *client = NULL;
	GSubprocess *proc = NULL;
	LifeWait wait;
	gboolean parent_gone;
	gboolean grand_gone;
	gint removed;

	cgroup_dir = make_child_cgroup();
	if (cgroup_dir == NULL)
		return;

	memset(&wait, 0, sizeof(wait));
	dir = g_dir_make_tmp("ai-glib-life-XXXXXX", &error);
	g_assert_no_error(error);
	wait.parent_path = g_build_filename(dir, "parent", NULL);
	wait.grand_path = g_build_filename(dir, "grand", NULL);
	script = hang_script(wait.parent_path, wait.grand_path);

	client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	g_assert_true(ai_cli_client_set_cgroup(client, cgroup_dir, &error));
	g_assert_no_error(error);
	proc = spawn_hang(client, script, &error);
	g_assert_no_error(error);
	g_assert_nonnull(proc);

	if (!wait_for_pid_files(&wait))
	{
		g_object_unref(proc);
		g_object_unref(client);
		life_wait_clear(&wait, dir);
		(void)g_rmdir(cgroup_dir);
		g_assert_true(FALSE);
		return;
	}

	g_object_unref(proc);
	g_object_unref(client);

	wait_until_both_gone(&wait);
	parent_gone = wait.parent_gone;
	grand_gone = wait.grand_gone;
	if (!parent_gone || !grand_gone)
		g_test_message("cgroup unref parent %d gone=%d grand %d gone=%d",
		               (gint)wait.parent_pid, parent_gone,
		               (gint)wait.grand_pid, grand_gone);

	life_wait_clear(&wait, dir);
	removed = g_rmdir(cgroup_dir);
	g_assert_true(parent_gone);
	g_assert_true(grand_gone);
	g_assert_cmpint(removed, ==, 0);
}

static gpointer
pdeath_spawn_thread(gpointer data)
{
	const gchar *const *argv = data;
	AiCliClient *client;
	GSubprocess *proc;
	GError *error = NULL;

	/* Both leak on purpose: the helper is SIGKILLed with them alive. */
	client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	proc = ai_cli_client_spawn(client, argv,
	                           G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                           G_SUBPROCESS_FLAGS_STDERR_SILENCE,
	                           &error);
	if (proc == NULL)
	{
		g_printerr("pdeath-helper: %s\n", error->message);
		g_error_free(error);
		return GINT_TO_POINTER(1);
	}

	return NULL;
}

/*
 * Spawn a child that records its pid and sleeps, then wait to be
 * SIGKILLed. With @on_thread the spawn runs on a GThread that has
 * returned by the time the pid is written.
 */
static int
pdeath_helper(const gchar *pid_path, gboolean on_thread)
{
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *script = NULL;
	const gchar *argv[] = { "sh", "-c", NULL, NULL };
	gpointer failed;

	quoted = g_shell_quote(pid_path);
	script = g_strdup_printf("echo $$ > %s; exec sleep 300", quoted);
	argv[2] = script;

	if (on_thread)
		failed = g_thread_join(g_thread_new("pdeath-spawn",
		                                    pdeath_spawn_thread, argv));
	else
		failed = pdeath_spawn_thread(argv);
	if (failed != NULL)
		return 1;

	for (;;)
		pause();

	return 0;
}

/*
 * SIGKILL of the process that owns the client skips every destructor.
 * The child still has to die, because the kernel delivers PDEATHSIG.
 */
static void
pdeathsig_kills_child(const gchar *mode)
{
	g_autoptr(GSubprocess) helper = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *exe = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *pid_path = NULL;
	const gchar *argv[] = { NULL, NULL, NULL, NULL };
	pid_t child = 0;
	pid_t helper_pid = 0;
	gboolean child_gone;

#ifndef PR_SET_PDEATHSIG
	g_test_skip("PR_SET_PDEATHSIG is not available");
	return;
#else
	if (prctl(PR_SET_PDEATHSIG, 0) != 0)
	{
		g_test_skip("prctl(PR_SET_PDEATHSIG) is not available");
		return;
	}
#endif

	exe = g_file_read_link("/proc/self/exe", &error);
	g_assert_no_error(error);

	dir = g_dir_make_tmp("ai-glib-life-XXXXXX", &error);
	g_assert_no_error(error);
	pid_path = g_build_filename(dir, "child", NULL);

	argv[0] = exe;
	argv[1] = mode;
	argv[2] = pid_path;
	helper = g_subprocess_newv(argv,
	                           G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                           G_SUBPROCESS_FLAGS_STDERR_SILENCE,
	                           &error);
	g_assert_no_error(error);

	helper_pid = (pid_t)g_ascii_strtoll(
		g_subprocess_get_identifier(helper), NULL, 10);

	{
		LifeWait wait;

		memset(&wait, 0, sizeof(wait));
		wait.parent_path = g_strdup(pid_path);
		wait.grand_path = g_strdup(pid_path);
		if (!wait_for_pid_files(&wait))
		{
			(void)kill(helper_pid, SIGKILL);
			g_free(wait.parent_path);
			g_free(wait.grand_path);
			(void)g_unlink(pid_path);
			(void)g_rmdir(dir);
			g_test_message("helper never wrote the child pid");
			g_assert_true(FALSE);
			return;
		}
		child = wait.parent_pid;
		g_free(wait.parent_path);
		g_free(wait.grand_path);
	}

	g_assert_cmpint((gint)kill(helper_pid, SIGKILL), ==, 0);

	{
		LifeWait wait;

		memset(&wait, 0, sizeof(wait));
		wait.parent_pid = child;
		wait.grand_pid = child;
		wait_until_both_gone(&wait);
		child_gone = wait.parent_gone;
	}

	if (!child_gone)
		g_test_message("after helper SIGKILL child %d still alive",
		               (gint)child);

	(void)kill(child, SIGKILL);
	(void)g_unlink(pid_path);
	(void)g_rmdir(dir);
	g_assert_true(child_gone);
}

static gboolean
on_quit_loop(gpointer data)
{
	g_main_loop_quit(data);
	return G_SOURCE_REMOVE;
}

static void
test_pdeathsig_kills_child(void)
{
	pdeathsig_kills_child("--pdeath-helper");
}

/*
 * The same from a worker thread that has returned: the guarantee does
 * not depend on which thread spawned.
 */
static void
test_pdeathsig_kills_child_of_exited_thread(void)
{
	pdeathsig_kills_child("--pdeath-helper-thread");
}

/* ── The CLI exits first: VENTURE #301 ─────────────────────────────── */

/*
 * A non-interactive shell that starts a background sleep and exits at
 * once. The sleep keeps the shell's process group and the stdout pipe,
 * so a reader never sees EOF. GLib reaps the shell on its own worker,
 * after which the GSubprocess has no pid left to signal.
 */
static gchar *
orphan_script(const gchar *parent_path, const gchar *grand_path)
{
	g_autofree gchar *parent_q = NULL;
	g_autofree gchar *grand_q = NULL;

	parent_q = g_shell_quote(parent_path);
	grand_q = g_shell_quote(grand_path);

	/* The grandchild's pid first: once the parent's is there, the
	 * shell is a statement away from exiting. */
	return g_strdup_printf("sleep 40 & echo $! > %s; echo $$ > %s; exit 0",
	                       grand_q, parent_q);
}

typedef struct
{
	GSubprocess *proc;
	GMainLoop   *loop;
} ReapWait;

static gboolean
on_identifier_gone(gpointer data)
{
	ReapWait *reap = data;

	if (g_subprocess_get_identifier(reap->proc) != NULL)
		return G_SOURCE_CONTINUE;

	g_main_loop_quit(reap->loop);
	return G_SOURCE_REMOVE;
}

/*
 * Wait, bounded, until GLib has reaped @proc. The reap is the GLib
 * worker's, so a loop of the test's own is enough to wait on.
 */
static gboolean
wait_until_reaped(GSubprocess *proc)
{
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GMainLoop) loop = NULL;
	GSource *poll = NULL;
	GSource *deadline = NULL;
	ReapWait reap;

	if (g_subprocess_get_identifier(proc) == NULL)
		return TRUE;

	context = g_main_context_new();
	loop = g_main_loop_new(context, FALSE);
	reap.proc = proc;
	reap.loop = loop;

	poll = g_timeout_source_new(20);
	g_source_set_callback(poll, on_identifier_gone, &reap, NULL);
	g_source_attach(poll, context);

	deadline = g_timeout_source_new(LIFE_FILE_BOUND_MS);
	g_source_set_callback(deadline, on_quit_loop, loop, NULL);
	g_source_attach(deadline, context);

	g_main_loop_run(loop);

	g_source_destroy(poll);
	g_source_destroy(deadline);
	g_source_unref(poll);
	g_source_unref(deadline);

	return g_subprocess_get_identifier(proc) == NULL;
}

static void
orphan_setup(LifeWait *wait, gchar **dir, gchar **script)
{
	g_autoptr(GError) error = NULL;

	memset(wait, 0, sizeof(*wait));
	*dir = g_dir_make_tmp("ai-glib-life-XXXXXX", &error);
	g_assert_no_error(error);
	wait->parent_path = g_build_filename(*dir, "parent", NULL);
	wait->grand_path = g_build_filename(*dir, "grand", NULL);
	*script = orphan_script(wait->parent_path, wait->grand_path);
}

/*
 * Cancel after the shell is reaped. The sleep is still in the shell's
 * group, and the group id is still the shell's pid: killpg reaches it.
 */
static void
test_cancel_after_reap_kills_grandchild(void)
{
	g_autoptr(AiCliClient) client = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *script = NULL;
	LifeWait wait;
	GThread *thread = NULL;
	gboolean ok;
	gboolean grand_gone;

	orphan_setup(&wait, &dir, &script);

	client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	proc = spawn_hang(client, script, &error);
	g_assert_no_error(error);
	g_assert_nonnull(proc);

	if (!wait_for_pid_files(&wait) || !wait_until_reaped(proc))
	{
		life_wait_clear(&wait, dir);
		g_test_message("the shell never wrote its pids or was not reaped");
		g_assert_true(FALSE);
		return;
	}

	cancellable = g_cancellable_new();
	thread = g_thread_new("life-cancel", cancel_after_200ms, cancellable);
	ok = ai_subprocess_communicate_utf8_bounded(proc, NULL, 8000,
	                                            cancellable,
	                                            NULL, NULL, &error);
	g_thread_join(thread);

	g_assert_false(ok);
	g_assert_error(error, AI_ERROR, AI_ERROR_CANCELLED);

	wait_until_both_gone(&wait);
	grand_gone = wait.grand_gone;
	if (!grand_gone)
		g_test_message("after cancel the grandchild %d is alive",
		               (gint)wait.grand_pid);

	life_wait_clear(&wait, dir);
	g_assert_true(grand_gone);
}

/* Unref after the shell is reaped: dispose must still reach the group. */
static void
test_unref_after_reap_kills_grandchild(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *script = NULL;
	AiCliClient *client = NULL;
	GSubprocess *proc = NULL;
	LifeWait wait;
	gboolean grand_gone;

	orphan_setup(&wait, &dir, &script);

	client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	proc = spawn_hang(client, script, &error);
	g_assert_no_error(error);
	g_assert_nonnull(proc);

	if (!wait_for_pid_files(&wait) || !wait_until_reaped(proc))
	{
		g_object_unref(proc);
		g_object_unref(client);
		life_wait_clear(&wait, dir);
		g_test_message("the shell never wrote its pids or was not reaped");
		g_assert_true(FALSE);
		return;
	}

	g_object_unref(proc);
	g_object_unref(client);

	wait_until_both_gone(&wait);
	grand_gone = wait.grand_gone;
	if (!grand_gone)
		g_test_message("after unref the grandchild %d is alive",
		               (gint)wait.grand_pid);

	life_wait_clear(&wait, dir);
	g_assert_true(grand_gone);
}

/*
 * A one-turn fake `claude` for the streamed path. Both modes record the
 * shell's pid and a background sleep's, and the sleep holds stdout, so
 * the stream never reaches EOF.
 *
 *   orphan  the shell exits at once and is reaped
 *   hang    the shell waits for the sleep
 */
#define LIFE_FAKE_CLAUDE                                                       \
	"#!/bin/sh\n"                                                              \
	"d='%s'\n"                                                                 \
	"IFS= read -r first || true\n"                                             \
	"echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s-life\"}'\n" \
	"sleep 40 &\n"                                                             \
	"echo $! > \"$d/grand\"\n"                                                 \
	"echo $$ > \"$d/parent\"\n"                                                \
	"[ \"$(cat \"$d/mode\")\" = hang ] && wait\n"                              \
	"exit 0\n"

typedef struct
{
	gchar        *dir;
	AiCliClient  *client;
	GCancellable *cancellable;
	gboolean      done;
	GError       *error;
	LifeWait      wait;
} StreamLife;

static void
stream_life_setup(StreamLife *life, const gchar *mode)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cli = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *mode_path = NULL;

	memset(life, 0, sizeof(*life));
	life->dir = g_dir_make_tmp("ai-glib-life-XXXXXX", &error);
	g_assert_no_error(error);

	cli = g_build_filename(life->dir, "claude", NULL);
	script = g_strdup_printf(LIFE_FAKE_CLAUDE, life->dir);
	g_file_set_contents(cli, script, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

	mode_path = g_build_filename(life->dir, "mode", NULL);
	g_file_set_contents(mode_path, mode, -1, &error);
	g_assert_no_error(error);

	life->wait.parent_path = g_build_filename(life->dir, "parent", NULL);
	life->wait.grand_path = g_build_filename(life->dir, "grand", NULL);

	life->client = AI_CLI_CLIENT(ai_claude_code_client_new());
	ai_cli_client_set_executable_path(life->client, cli);
	ai_cli_client_set_session_persistence(life->client, FALSE);
	ai_cli_client_set_process_timeout_ms(life->client, 20000);
	life->cancellable = g_cancellable_new();
}

static void
stream_life_teardown(StreamLife *life)
{
	const gchar *names[] = { "claude", "mode", NULL };
	guint i;

	g_clear_object(&life->client);
	g_clear_object(&life->cancellable);
	g_clear_error(&life->error);

	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(life->dir, names[i], NULL);

		(void)g_unlink(path);
	}
	life_wait_clear(&life->wait, life->dir);
	g_free(life->dir);
}

static void
on_stream_life_done(GObject *source, GAsyncResult *result, gpointer data)
{
	StreamLife *life = data;
	AiResponse *response;

	response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
	                                            result, &life->error);
	g_clear_object(&response);
	life->done = TRUE;
}

static gboolean
on_life_deadline(gpointer data)
{
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

/* Iterate the default context until @flag is set or @bound_ms passed. */
static gboolean
iterate_default_until(gboolean *flag, guint bound_ms)
{
	gboolean expired = FALSE;
	guint id;

	id = g_timeout_add(bound_ms, on_life_deadline, &expired);
	while (!*flag && !expired)
		(void)g_main_context_iteration(NULL, TRUE);
	if (!expired)
		g_source_remove(id);

	return *flag;
}

static void
stream_life_start(StreamLife *life)
{
	g_autoptr(AiMessage) message = ai_message_new_user("go");
	GList *messages = g_list_append(NULL, message);

	ai_streamable_chat_stream_async(AI_STREAMABLE(life->client), messages,
	                                NULL, 0, NULL, life->cancellable,
	                                on_stream_life_done, life);
	g_list_free(messages);
}

static gboolean
on_pid_files_default(gpointer data)
{
	LifeWait *wait = data;

	if (wait->parent_pid <= 1)
		wait->parent_pid = read_pid_file(wait->parent_path);
	if (wait->grand_pid <= 1)
		wait->grand_pid = read_pid_file(wait->grand_path);

	return G_SOURCE_CONTINUE;
}

/*
 * Wait on the default context, which the stream needs iterated, for the
 * pid files and then, when @reaped, for the shell to be reaped.
 */
static gboolean
stream_life_wait_files(StreamLife *life, gboolean reaped)
{
	gint64 deadline;
	guint id;

	id = g_timeout_add(20, on_pid_files_default, &life->wait);
	deadline = g_get_monotonic_time() + LIFE_FILE_BOUND_MS * 1000;
	while (g_get_monotonic_time() < deadline && !life->done)
	{
		if (life->wait.parent_pid > 1 && life->wait.grand_pid > 1 &&
		    (!reaped || pid_is_gone(life->wait.parent_pid)))
			break;
		(void)g_main_context_iteration(NULL, TRUE);
	}
	g_source_remove(id);

	return life->wait.parent_pid > 1 && life->wait.grand_pid > 1 &&
	       (!reaped || pid_is_gone(life->wait.parent_pid));
}

/*
 * Stop a streamed run whose CLI has exited and been reaped, while its
 * background sleep holds stdout. The run's kill must still reach the
 * sleep through the group.
 */
static void
test_stream_stop_after_reap_kills_grandchild(void)
{
	StreamLife life;
	gboolean grand_gone;

	stream_life_setup(&life, "orphan");
	stream_life_start(&life);

	if (!stream_life_wait_files(&life, TRUE))
	{
		g_test_message("the fake CLI never exited or never wrote its pids");
		g_cancellable_cancel(life.cancellable);
		(void)iterate_default_until(&life.done, 10000);
		stream_life_teardown(&life);
		g_assert_true(FALSE);
		return;
	}

	g_cancellable_cancel(life.cancellable);
	g_assert_true(iterate_default_until(&life.done, 10000));
	g_assert_nonnull(life.error);

	wait_until_both_gone(&life.wait);
	grand_gone = life.wait.grand_gone;
	if (!grand_gone)
		g_test_message("after stream stop the grandchild %d is alive",
		               (gint)life.wait.grand_pid);

	stream_life_teardown(&life);
	g_assert_true(grand_gone);
}

/* ── The stream's tree kill runs off the caller's loop: #295 ─────── */

static GThread *walk_thread;
static gint     walk_started;
static gint     walk_finished;
static guint    ticks_during_walk;

/* Stands in for a slow /proc: holds the walking thread for 1.5 s. */
static void
slow_walk_hook(void)
{
	walk_thread = g_thread_self();
	g_atomic_int_set(&walk_started, 1);
	g_usleep(1500 * 1000);
	g_atomic_int_set(&walk_finished, 1);
}

static gboolean
on_walk_tick(gpointer data)
{
	(void)data;

	if (g_atomic_int_get(&walk_started) && !g_atomic_int_get(&walk_finished))
		ticks_during_walk++;

	return G_SOURCE_CONTINUE;
}

static gboolean
walk_is_finished(gpointer data)
{
	gboolean *flag = data;

	*flag = g_atomic_int_get(&walk_finished) != 0;
	return *flag ? G_SOURCE_REMOVE : G_SOURCE_CONTINUE;
}

/*
 * Stopping a streamed run walks /proc for the CLI's tree. That walk,
 * and the wait for it, must not run on the caller's context: a timeout
 * on that context keeps firing the whole time, and the run's callback
 * arrives before the walk ends. The tree still dies.
 */
static void
test_stream_stop_walks_off_the_caller(void)
{
	StreamLife life;
	gboolean finished = FALSE;
	gboolean done_before_walk_ended;
	gboolean grand_gone;
	guint tick_id;
	guint poll_id;

	walk_thread = NULL;
	g_atomic_int_set(&walk_started, 0);
	g_atomic_int_set(&walk_finished, 0);
	ticks_during_walk = 0;

	stream_life_setup(&life, "hang");
	stream_life_start(&life);

	if (!stream_life_wait_files(&life, FALSE))
	{
		g_test_message("the fake CLI never wrote its pids");
		g_cancellable_cancel(life.cancellable);
		(void)iterate_default_until(&life.done, 10000);
		stream_life_teardown(&life);
		g_assert_true(FALSE);
		return;
	}

	ai_subprocess_set_walk_hook(slow_walk_hook);
	tick_id = g_timeout_add(20, on_walk_tick, NULL);

	g_cancellable_cancel(life.cancellable);
	g_assert_true(iterate_default_until(&life.done, 10000));
	done_before_walk_ended = !g_atomic_int_get(&walk_finished);

	poll_id = g_timeout_add(20, walk_is_finished, &finished);
	(void)iterate_default_until(&finished, 10000);
	if (!finished)
		g_source_remove(poll_id);
	g_source_remove(tick_id);
	ai_subprocess_set_walk_hook(NULL);

	g_test_message("ticks during the 1.5 s walk: %u", ticks_during_walk);

	wait_until_both_gone(&life.wait);
	grand_gone = life.wait.grand_gone;
	stream_life_teardown(&life);

	g_assert_true(finished);
	g_assert_true(walk_thread != NULL && walk_thread != g_thread_self());
	g_assert_true(done_before_walk_ended);
	g_assert_cmpuint(ticks_during_walk, >=, 20);
	g_assert_true(grand_gone);
}

/* ── Reaped between the freeze and the walk: #295 follow-up ───────── */

static pid_t    reap_grand_pid;
static gint     reap_hook_ran;
static gboolean reap_grand_was_stopped;
static gboolean reap_leader_reaped;

/* The state letter of @pid from /proc/<pid>/stat, or 0. */
static gchar
proc_state_of(pid_t pid)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	const gchar *close_paren;

	path = g_strdup_printf("/proc/%d/stat", (gint)pid);
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return 0;

	close_paren = strrchr(text, ')');
	if (close_paren == NULL || close_paren[1] != ' ')
		return 0;

	return close_paren[2];
}

/*
 * Runs on the kill's worker, after it read the CLI's pid and before it
 * reads /proc.  The freeze has already stopped the CLI's group.  Kill
 * the CLI and wait until GLib has reaped it: the walk then finds neither
 * the pid in /proc nor a group for it with getpgid(), exactly as when
 * GLib reaps a zombie CLI in that window.
 */
static void
reap_between_hook(GSubprocess *subprocess, pid_t pid)
{
	gint64 deadline;
	gchar state;

	/*
	 * The freeze has sent SIGSTOP by now, but a process only enters T
	 * once the scheduler runs it, so wait for the state itself.
	 */
	deadline = g_get_monotonic_time() + LIFE_FILE_BOUND_MS * 1000;
	while ((state = proc_state_of(reap_grand_pid)) != 'T' && state != 0 &&
	       g_get_monotonic_time() < deadline)
		g_usleep(1000);

	reap_grand_was_stopped = state == 'T';
	if (!reap_grand_was_stopped)
		g_test_message("the grandchild %d never stopped, state %c",
		               (gint)reap_grand_pid, state != 0 ? state : '?');

	if (pid <= 1)
	{
		g_atomic_int_set(&reap_hook_ran, 1);
		return;
	}

	(void)kill(pid, SIGKILL);

	deadline = g_get_monotonic_time() + LIFE_FILE_BOUND_MS * 1000;
	while (g_subprocess_get_identifier(subprocess) != NULL &&
	       g_get_monotonic_time() < deadline)
		g_usleep(10 * 1000);

	reap_leader_reaped = g_subprocess_get_identifier(subprocess) == NULL &&
	                     pid_is_gone(pid);
	g_atomic_int_set(&reap_hook_ran, 1);
}

static gboolean
on_reap_hook_ran(gpointer data)
{
	gboolean *flag = data;

	*flag = g_atomic_int_get(&reap_hook_ran) != 0;
	return *flag ? G_SOURCE_REMOVE : G_SOURCE_CONTINUE;
}

/*
 * ai_subprocess_kill_tree_async() stops the CLI's group on the caller,
 * then the CLI is reaped before the worker reads /proc.  The worker
 * must still find the group through the origin recorded at spawn: the
 * grandchild gets SIGTERM, SIGCONT and the SIGKILL pass, and is never
 * left stopped.
 *
 * The grandchild ignores SIGHUP and SIGTERM.  SIGHUP because the CLI's
 * death orphans the group while a member is stopped, and the kernel then
 * sends it SIGHUP and SIGCONT; when the CLI was already a zombie at the
 * freeze (the case mongoose found) the group was orphaned earlier and the
 * kernel sends nothing, which a test cannot hold open deterministically.
 * SIGTERM so only the SIGKILL pass, which needs the group recorded, can
 * end it.  At 8eef705 the group is lost and the grandchild lives on.
 */
static void
test_reaped_between_freeze_and_walk(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *parent_q = NULL;
	g_autofree gchar *grand_q = NULL;
	AiCliClient *client = NULL;
	GSubprocess *proc = NULL;
	LifeWait wait;
	gboolean ran = FALSE;
	gboolean grand_gone;
	gchar last_state;
	guint poll_id;

	memset(&wait, 0, sizeof(wait));
	dir = g_dir_make_tmp("ai-glib-life-XXXXXX", &error);
	g_assert_no_error(error);
	wait.parent_path = g_build_filename(dir, "parent", NULL);
	wait.grand_path = g_build_filename(dir, "grand", NULL);
	parent_q = g_shell_quote(wait.parent_path);
	grand_q = g_shell_quote(wait.grand_path);
	script = g_strdup_printf("trap '' HUP TERM; sleep 40 & echo $! > %s; "
	                         "echo $$ > %s; wait", grand_q, parent_q);

	client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	proc = spawn_hang(client, script, &error);
	g_assert_no_error(error);
	g_assert_nonnull(proc);

	if (!wait_for_pid_files(&wait))
	{
		g_object_unref(proc);
		g_object_unref(client);
		life_wait_clear(&wait, dir);
		g_test_message("the shell never wrote its pids");
		g_assert_true(FALSE);
		return;
	}

	reap_grand_pid = wait.grand_pid;
	g_atomic_int_set(&reap_hook_ran, 0);
	reap_grand_was_stopped = FALSE;
	reap_leader_reaped = FALSE;
	ai_subprocess_set_read_hook(reap_between_hook);

	ai_subprocess_kill_tree_async(proc, 300);

	poll_id = g_timeout_add(20, on_reap_hook_ran, &ran);
	(void)iterate_default_until(&ran, LIFE_HOOK_BOUND_MS);
	if (!ran)
	{
		g_source_remove(poll_id);
		g_test_message("the kill's read hook did not finish within %d ms",
		               LIFE_HOOK_BOUND_MS);
	}
	ai_subprocess_set_read_hook(NULL);

	wait_until_both_gone(&wait);
	grand_gone = wait.grand_gone;
	last_state = grand_gone ? 0 : proc_state_of(wait.grand_pid);
	if (!grand_gone)
		g_test_message("the grandchild %d is alive, state %c",
		               (gint)wait.grand_pid,
		               last_state != 0 ? last_state : '?');

	g_object_unref(proc);
	g_object_unref(client);
	life_wait_clear(&wait, dir);

	g_assert_true(ran);
	g_assert_true(reap_grand_was_stopped);
	g_assert_true(reap_leader_reaped);
	g_assert_true(grand_gone);
}

/* ── Spawned from a thread that exits ─────────────────────────────── */

typedef struct
{
	AiCliClient *client;
	GSubprocess *proc;
	GError      *error;
	const gchar *script;
} ThreadSpawn;

static gpointer
spawn_on_thread(gpointer data)
{
	ThreadSpawn *job = data;
	const gchar *argv[] = { "sh", "-c", NULL, NULL };

	argv[2] = job->script;
	job->proc = ai_cli_client_spawn(job->client, argv,
	                                G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                                G_SUBPROCESS_FLAGS_STDERR_SILENCE,
	                                &job->error);
	return NULL;
}

/*
 * PR_SET_PDEATHSIG fires when the thread that forked exits, not the
 * process. A CLI spawned from a worker that then returns must live on.
 */
static void
test_spawn_from_exiting_thread_survives(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *pid_path = NULL;
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *script = NULL;
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GMainLoop) loop = NULL;
	ThreadSpawn job;
	GThread *thread;
	GSource *source;
	LifeWait wait;
	gboolean alive;

	dir = g_dir_make_tmp("ai-glib-life-XXXXXX", &error);
	g_assert_no_error(error);
	pid_path = g_build_filename(dir, "child", NULL);
	quoted = g_shell_quote(pid_path);
	script = g_strdup_printf("echo $$ > %s; exec sleep 30", quoted);

	memset(&job, 0, sizeof(job));
	job.client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	job.script = script;

	thread = g_thread_new("life-spawner", spawn_on_thread, &job);
	g_thread_join(thread);
	g_assert_no_error(job.error);
	g_assert_nonnull(job.proc);

	memset(&wait, 0, sizeof(wait));
	wait.parent_path = g_strdup(pid_path);
	wait.grand_path = g_strdup(pid_path);
	g_assert_true(wait_for_pid_files(&wait));

	/* Well past the half second mongoose saw the child die in. */
	context = g_main_context_new();
	loop = g_main_loop_new(context, FALSE);
	source = g_timeout_source_new(1500);
	g_source_set_callback(source, on_quit_loop, loop, NULL);
	g_source_attach(source, context);
	g_source_unref(source);
	g_main_loop_run(loop);

	alive = g_subprocess_get_identifier(job.proc) != NULL &&
	        kill(wait.parent_pid, 0) == 0;
	if (!alive)
		g_test_message("the child %d of an exited thread died",
		               (gint)wait.parent_pid);

	(void)kill(wait.parent_pid, SIGKILL);
	g_clear_object(&job.proc);
	g_clear_object(&job.client);
	g_free(wait.parent_path);
	g_free(wait.grand_path);
	(void)g_unlink(pid_path);
	(void)g_rmdir(dir);
	g_assert_true(alive);
}

int
main(int argc, char *argv[])
{
	if (argc >= 3 && g_strcmp0(argv[1], "--pdeath-helper") == 0)
		return pdeath_helper(argv[2], FALSE);
	if (argc >= 3 && g_strcmp0(argv[1], "--pdeath-helper-thread") == 0)
		return pdeath_helper(argv[2], TRUE);

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/cli-lifetime/cancel-kills-child-and-grandchild",
	                test_cancel_kills_child_and_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/unref-kills-grandchild",
	                test_unref_kills_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/unref-in-cgroup-kills-grandchild",
	                test_unref_in_cgroup_kills_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/pdeathsig-kills-child",
	                test_pdeathsig_kills_child);
	g_test_add_func("/ai-glib/cli-lifetime/cancel-after-reap-kills-grandchild",
	                test_cancel_after_reap_kills_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/unref-after-reap-kills-grandchild",
	                test_unref_after_reap_kills_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/stream-stop-after-reap-kills-grandchild",
	                test_stream_stop_after_reap_kills_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/stream-stop-walks-off-the-caller",
	                test_stream_stop_walks_off_the_caller);
	g_test_add_func("/ai-glib/cli-lifetime/reaped-between-freeze-and-walk",
	                test_reaped_between_freeze_and_walk);
	g_test_add_func("/ai-glib/cli-lifetime/spawn-from-exiting-thread-survives",
	                test_spawn_from_exiting_thread_survives);
	g_test_add_func("/ai-glib/cli-lifetime/pdeathsig-kills-child-of-exited-thread",
	                test_pdeathsig_kills_child_of_exited_thread);

	return g_test_run();
}
