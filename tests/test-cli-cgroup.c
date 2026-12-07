/*
 * test-cli-cgroup.c - ai_cli_client_set_cgroup() puts the CLI in a cgroup
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <errno.h>
#include <string.h>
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

	own_dir = g_build_filename("/sys/fs/cgroup", own, NULL);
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
	child = g_subprocess_launcher_spawn(launcher, &error,
	                                    "cat", "/proc/self/cgroup", NULL);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out,
	                                            NULL, &error));
	g_assert_no_error(error);
	g_assert_true(g_subprocess_get_successful(child));

	want = g_strdup_printf("0::%s\n", relpath);
	g_assert_cmpstr(out, ==, want);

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
	g_test_add_func("/ai-glib/cli-cgroup/claude-tmux-refuses",
	                test_claude_tmux_refuses_a_cgroup);

	return g_test_run();
}
