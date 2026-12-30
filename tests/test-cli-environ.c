/*
 * test-cli-environ.c - Handing a CLI client its whole environment
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include "ai-glib.h"

static gchar *
spawn_and_record(AiCliClient *cli, const gchar *dir)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *stub = g_build_filename(dir, "stub.sh", NULL);
	g_autofree gchar *out = g_build_filename(dir, "recorded", NULL);
	g_autofree gchar *script = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	gchar *recorded = NULL;
	const gchar *argv[] = { stub, NULL };

	script = g_strdup_printf(
		"#!/bin/sh\n"
		"echo \"leak=$AI_GLIB_TEST_LEAK kept=$AI_GLIB_TEST_KEPT added=$AI_GLIB_TEST_ADDED\" > %s\n",
		out);
	g_assert_true(g_file_set_contents(stub, script, -1, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(stub, 0700), ==, 0);

	proc = ai_cli_client_spawn(cli, argv, G_SUBPROCESS_FLAGS_NONE, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_wait_check(proc, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(out, &recorded, NULL, &error));
	g_assert_no_error(error);

	g_unlink(out);
	g_unlink(stub);
	return recorded;
}

static void
test_whole_environ_drops_the_parents(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-environ-XXXXXX", &error);
	g_autofree gchar *recorded = NULL;
	g_autofree gchar *path = g_strdup_printf("PATH=%s", g_getenv("PATH"));
	const gchar *environ_[] = { path, "AI_GLIB_TEST_KEPT=yes", NULL };

	g_assert_no_error(error);
	ai_cli_client_set_base_environ(AI_CLI_CLIENT(claude), environ_);
	ai_cli_client_set_env(AI_CLI_CLIENT(claude), "AI_GLIB_TEST_ADDED", "on-top");
	recorded = spawn_and_record(AI_CLI_CLIENT(claude), dir);

	g_assert_cmpstr(recorded, ==, "leak= kept=yes added=on-top\n");

	g_rmdir(dir);
}

static void
test_no_environ_inherits_the_parents(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-environ-XXXXXX", &error);
	g_autofree gchar *recorded = NULL;
	g_autofree gchar *path = g_strdup_printf("PATH=%s", g_getenv("PATH"));
	const gchar *environ_[] = { path, NULL };

	g_assert_no_error(error);
	ai_cli_client_set_base_environ(AI_CLI_CLIENT(claude), environ_);
	ai_cli_client_set_base_environ(AI_CLI_CLIENT(claude), NULL);
	recorded = spawn_and_record(AI_CLI_CLIENT(claude), dir);

	g_assert_cmpstr(recorded, ==, "leak=parent kept= added=\n");

	g_rmdir(dir);
}

/* A name with '=' and a NULL value are refused by g_environ_setenv(),
 * which returns NULL.  The launcher must not take that as its environment:
 * a NULL environment is this process's, so the refusal would hand the
 * child the variables the base environment had removed. */
static void
test_refused_overlay_keeps_the_base(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-environ-XXXXXX", &error);
	g_autofree gchar *recorded = NULL;
	g_autofree gchar *path = g_strdup_printf("PATH=%s", g_getenv("PATH"));
	const gchar *environ_[] = { path, "AI_GLIB_TEST_KEPT=yes", NULL };

	g_assert_no_error(error);
	ai_cli_client_set_base_environ(AI_CLI_CLIENT(claude), environ_);
	ai_cli_client_set_env(AI_CLI_CLIENT(claude), "BAD=NAME", "x");
	ai_cli_client_set_env(AI_CLI_CLIENT(claude), "AI_GLIB_TEST_GONE", NULL);
	ai_cli_client_set_env(AI_CLI_CLIENT(claude), "AI_GLIB_TEST_ADDED", "on-top");
	recorded = spawn_and_record(AI_CLI_CLIENT(claude), dir);

	g_assert_cmpstr(recorded, ==, "leak= kept=yes added=on-top\n");

	g_rmdir(dir);
}

int
main(int argc, char *argv[])
{
	g_setenv("AI_GLIB_TEST_LEAK", "parent", TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/cli/environ/whole-environ-drops-the-parents",
	                test_whole_environ_drops_the_parents);
	g_test_add_func("/cli/environ/no-environ-inherits-the-parents",
	                test_no_environ_inherits_the_parents);
	g_test_add_func("/cli/environ/refused-overlay-keeps-the-base",
	                test_refused_overlay_keeps_the_base);

	return g_test_run();
}
