/*
 * test-cli-cgroup.c - ai_cli_client_set_cgroup() puts the CLI in a cgroup
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-error.h"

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

/*
 * /proc/self/cgroup's path is absolute from the hierarchy root
 * ("/user.slice/..."). g_build_filename() drops every element before an
 * absolute one, so joining "/sys/fs/cgroup" with that path yields the
 * path itself and the test looks for a directory that is not there,
 * then skips, and the join is never observed.
 */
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
make_child_cgroup(gchar **relpath_out)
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
	g_assert_true(g_str_has_prefix(own_dir, "/sys/fs/cgroup"));
	subtree_path = g_build_filename(own_dir, "cgroup.subtree_control", NULL);
	if (!g_file_get_contents(subtree_path, &subtree, NULL, NULL))
	{
		g_test_skip("this cgroup has no readable subtree_control");
		return NULL;
	}
	if (g_strstrip(subtree)[0] != '\0')
	{
		g_test_skip("this cgroup enables controllers for its children, "
		            "so a process cannot move below it");
		return NULL;
	}

	name = g_strdup_printf("ai-glib-test-%d", (gint)getpid());
	dir = g_build_filename(own_dir, name, NULL);
	if (g_mkdir(dir, 0755) != 0)
	{
		g_autofree gchar *why = g_strdup_printf(
			"cannot make a child cgroup: %s", g_strerror(errno));

		g_test_skip(why);
		g_free(dir);
		return NULL;
	}

	*relpath_out = g_build_filename(own, name, NULL);
	return dir;
}

static void
test_cli_spawns_inside_the_cgroup(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *relpath = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *want = NULL;

	dir = make_child_cgroup(&relpath);
	if (dir == NULL)
		return;

	g_assert_true(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), dir,
	                                       &error));
	g_assert_no_error(error);

	launcher = ai_cli_client_create_launcher(AI_CLI_CLIENT(claude),
	                                         G_SUBPROCESS_FLAGS_STDOUT_PIPE);
	/* The cgroup line, then every fd the CLI actually inherited. The
	 * cgroup.procs fd is O_CLOEXEC and must not survive exec: with it,
	 * the CLI could write another pid and leave the group. readlink
	 * on a raced fd is not this test, so the script ends true. */
	child = g_subprocess_launcher_spawn(launcher, &error,
	                                    "sh", "-c",
	                                    "cat /proc/self/cgroup; echo ---; "
	                                    "for f in /proc/self/fd/*; do "
	                                    "readlink \"$f\"; done; true",
	                                    NULL);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out,
	                                            NULL, &error));
	g_assert_no_error(error);
	g_assert_true(g_subprocess_get_successful(child));

	want = g_strdup_printf("0::%s\n", relpath);
	g_assert_true(g_str_has_prefix(out, want));
	g_assert_null(strstr(out, "cgroup.procs"));

	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
test_clearing_the_cgroup_spawns_in_place(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *relpath = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *own = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *want = NULL;

	dir = make_child_cgroup(&relpath);
	if (dir == NULL)
		return;

	g_assert_true(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), dir,
	                                       &error));
	g_assert_true(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), NULL,
	                                       &error));
	g_assert_no_error(error);

	launcher = ai_cli_client_create_launcher(AI_CLI_CLIENT(claude),
	                                         G_SUBPROCESS_FLAGS_STDOUT_PIPE);
	child = g_subprocess_launcher_spawn(launcher, &error,
	                                    "cat", "/proc/self/cgroup", NULL);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out,
	                                            NULL, &error));
	g_assert_no_error(error);

	own = own_cgroup_relpath();
	want = g_strdup_printf("0::%s\n", own);
	g_assert_cmpstr(out, ==, want);

	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
test_launcher_outlives_a_later_set_cgroup(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *relpath = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *want = NULL;

	dir = make_child_cgroup(&relpath);
	if (dir == NULL)
		return;

	g_assert_true(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), dir,
	                                       &error));
	launcher = ai_cli_client_create_launcher(AI_CLI_CLIENT(claude),
	                                         G_SUBPROCESS_FLAGS_STDOUT_PIPE);
	g_assert_true(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), NULL,
	                                       &error));
	g_clear_object(&claude);

	child = g_subprocess_launcher_spawn(launcher, &error,
	                                    "cat", "/proc/self/cgroup", NULL);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out,
	                                            NULL, &error));
	g_assert_no_error(error);

	want = g_strdup_printf("0::%s\n", relpath);
	g_assert_cmpstr(out, ==, want);

	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
test_missing_cgroup_is_an_error(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmp = NULL;
	g_autofree gchar *missing = NULL;

	tmp = g_dir_make_tmp("ai-glib-cgroup-XXXXXX", &error);
	g_assert_no_error(error);
	missing = g_build_filename(tmp, "absent", NULL);

	g_assert_false(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), missing,
	                                        &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_assert_nonnull(strstr(error->message, missing));

	g_assert_cmpint(g_rmdir(tmp), ==, 0);
}

static void
test_regular_file_is_not_a_cgroup(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmp = NULL;
	g_autofree gchar *procs = NULL;

	tmp = g_dir_make_tmp("ai-glib-cgroup-XXXXXX", &error);
	g_assert_no_error(error);
	procs = g_build_filename(tmp, "cgroup.procs", NULL);
	g_assert_true(g_file_set_contents(procs, "", 0, &error));
	g_assert_no_error(error);

	g_assert_false(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), tmp,
	                                        &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY);
	g_assert_nonnull(strstr(error->message, tmp));

	g_assert_cmpint(g_unlink(procs), ==, 0);
	g_assert_cmpint(g_rmdir(tmp), ==, 0);
}

static void
test_fifo_does_not_block(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmp = NULL;
	g_autofree gchar *procs = NULL;

	tmp = g_dir_make_tmp("ai-glib-cgroup-XXXXXX", &error);
	g_assert_no_error(error);
	procs = g_build_filename(tmp, "cgroup.procs", NULL);
	g_assert_cmpint(mkfifo(procs, 0600), ==, 0);

	/* O_WRONLY on a fifo with no reader blocks. This must come back. */
	g_assert_false(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), tmp,
	                                        &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE);
	g_assert_nonnull(strstr(error->message, tmp));

	g_assert_cmpint(g_unlink(procs), ==, 0);
	g_assert_cmpint(g_rmdir(tmp), ==, 0);
}

static void
test_symlink_is_not_a_cgroup(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmp = NULL;
	g_autofree gchar *procs = NULL;

	tmp = g_dir_make_tmp("ai-glib-cgroup-XXXXXX", &error);
	g_assert_no_error(error);
	procs = g_build_filename(tmp, "cgroup.procs", NULL);
	g_assert_cmpint(symlink("/dev/null", procs), ==, 0);

	g_assert_false(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), tmp,
	                                        &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_TOO_MANY_LINKS);
	g_assert_nonnull(strstr(error->message, tmp));

	g_assert_cmpint(g_unlink(procs), ==, 0);
	g_assert_cmpint(g_rmdir(tmp), ==, 0);
}

static void
test_rejected_cgroup_keeps_the_previous_one(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *relpath = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *tmp = NULL;
	g_autofree gchar *procs = NULL;
	g_autofree gchar *missing = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *want = NULL;

	dir = make_child_cgroup(&relpath);
	if (dir == NULL)
		return;

	g_assert_true(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), dir,
	                                       &error));
	g_assert_no_error(error);

	tmp = g_dir_make_tmp("ai-glib-cgroup-XXXXXX", &error);
	g_assert_no_error(error);
	procs = g_build_filename(tmp, "cgroup.procs", NULL);
	g_assert_true(g_file_set_contents(procs, "", 0, &error));
	g_assert_false(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), tmp,
	                                        &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY);
	g_clear_error(&error);

	missing = g_build_filename(tmp, "absent", NULL);
	g_assert_false(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), missing,
	                                        &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);

	launcher = ai_cli_client_create_launcher(AI_CLI_CLIENT(claude),
	                                         G_SUBPROCESS_FLAGS_STDOUT_PIPE);
	child = g_subprocess_launcher_spawn(launcher, &error,
	                                    "cat", "/proc/self/cgroup", NULL);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out,
	                                            NULL, &error));
	g_assert_no_error(error);
	g_assert_true(g_subprocess_get_successful(child));

	want = g_strdup_printf("0::%s\n", relpath);
	g_assert_cmpstr(out, ==, want);

	g_assert_cmpint(g_unlink(procs), ==, 0);
	g_assert_cmpint(g_rmdir(tmp), ==, 0);
	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
test_removed_cgroup_does_not_run_the_cli(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *relpath = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *tmp = NULL;
	g_autofree gchar *marker = NULL;
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *err_out = NULL;

	dir = make_child_cgroup(&relpath);
	if (dir == NULL)
		return;

	g_assert_true(ai_cli_client_set_cgroup(AI_CLI_CLIENT(claude), dir,
	                                       &error));
	g_assert_no_error(error);
	/* The open fd does not pin the directory. Once it is gone the
	 * write in the child fails and the command must not run. */
	g_assert_cmpint(g_rmdir(dir), ==, 0);

	tmp = g_dir_make_tmp("ai-glib-cgroup-XXXXXX", &error);
	g_assert_no_error(error);
	marker = g_build_filename(tmp, "ran", NULL);
	quoted = g_shell_quote(marker);
	script = g_strdup_printf("touch %s", quoted);

	launcher = ai_cli_client_create_launcher(
		AI_CLI_CLIENT(claude),
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	child = g_subprocess_launcher_spawn(launcher, &error,
	                                    "sh", "-c", script, NULL);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, NULL,
	                                            &err_out, &error));
	g_assert_no_error(error);
	g_assert_true(g_subprocess_get_if_exited(child));
	g_assert_cmpint(g_subprocess_get_exit_status(child), ==, 127);
	g_assert_nonnull(strstr(err_out,
	                        "ai-glib: cannot join the CLI's cgroup"));
	g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));

	g_assert_cmpint(g_rmdir(tmp), ==, 0);
}

static void
test_claude_tmux_refuses_a_cgroup(void)
{
	g_autoptr(AiClaudeTmuxClient) tmux = ai_claude_tmux_client_new();
	g_autoptr(GError) error = NULL;

	g_assert_false(ai_cli_client_set_cgroup(AI_CLI_CLIENT(tmux), "/sys/fs/cgroup",
	                                        &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED);

	g_clear_error(&error);
	g_assert_true(ai_cli_client_set_cgroup(AI_CLI_CLIENT(tmux), NULL,
	                                       &error));
	g_assert_no_error(error);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/cli-cgroup/spawns-inside",
	                test_cli_spawns_inside_the_cgroup);
	g_test_add_func("/ai-glib/cli-cgroup/clear-spawns-in-place",
	                test_clearing_the_cgroup_spawns_in_place);
	g_test_add_func("/ai-glib/cli-cgroup/launcher-outlives-set",
	                test_launcher_outlives_a_later_set_cgroup);
	g_test_add_func("/ai-glib/cli-cgroup/missing-is-an-error",
	                test_missing_cgroup_is_an_error);
	g_test_add_func("/ai-glib/cli-cgroup/regular-file-is-not-a-cgroup",
	                test_regular_file_is_not_a_cgroup);
	g_test_add_func("/ai-glib/cli-cgroup/fifo-does-not-block",
	                test_fifo_does_not_block);
	g_test_add_func("/ai-glib/cli-cgroup/symlink-is-not-a-cgroup",
	                test_symlink_is_not_a_cgroup);
	g_test_add_func("/ai-glib/cli-cgroup/rejected-keeps-previous",
	                test_rejected_cgroup_keeps_the_previous_one);
	g_test_add_func("/ai-glib/cli-cgroup/removed-cgroup-does-not-run",
	                test_removed_cgroup_does_not_run_the_cli);
	g_test_add_func("/ai-glib/cli-cgroup/claude-tmux-refuses",
	                test_claude_tmux_refuses_a_cgroup);

	return g_test_run();
}
