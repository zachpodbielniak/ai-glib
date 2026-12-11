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

#define LIFE_FILE_BOUND_MS 5000
#define LIFE_GONE_BOUND_MS 8000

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

static int
pdeath_helper(const gchar *pid_path)
{
	g_autoptr(AiCliClient) client = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *script = NULL;
	const gchar *argv[] = { "sh", "-c", NULL, NULL };

	quoted = g_shell_quote(pid_path);
	script = g_strdup_printf("echo $$ > %s; exec sleep 300", quoted);
	argv[2] = script;

	client = g_object_new(AI_TYPE_CLI_CLIENT, NULL);
	proc = ai_cli_client_spawn(client, argv,
	                           G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                           G_SUBPROCESS_FLAGS_STDERR_SILENCE,
	                           &error);
	if (proc == NULL)
	{
		g_printerr("pdeath-helper: %s\n", error->message);
		return 1;
	}

	for (;;)
		pause();

	return 0;
}

/*
 * SIGKILL of the process that owns the client skips every destructor.
 * The child still has to die, because the kernel delivers PDEATHSIG.
 */
static void
test_pdeathsig_kills_child(void)
{
	g_autoptr(GSubprocess) helper = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *exe = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *pid_path = NULL;
	const gchar *argv[] = { NULL, "--pdeath-helper", NULL, NULL };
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

int
main(int argc, char *argv[])
{
	if (argc >= 3 && g_strcmp0(argv[1], "--pdeath-helper") == 0)
		return pdeath_helper(argv[2]);

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/cli-lifetime/cancel-kills-child-and-grandchild",
	                test_cancel_kills_child_and_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/unref-kills-grandchild",
	                test_unref_kills_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/unref-in-cgroup-kills-grandchild",
	                test_unref_in_cgroup_kills_grandchild);
	g_test_add_func("/ai-glib/cli-lifetime/pdeathsig-kills-child",
	                test_pdeathsig_kills_child);

	return g_test_run();
}
