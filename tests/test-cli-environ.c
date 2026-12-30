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
	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(claude), environ_, NULL));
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
	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(claude), environ_, NULL));
	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(claude), NULL, NULL));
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
	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(claude), environ_, NULL));
	ai_cli_client_set_env(AI_CLI_CLIENT(claude), "BAD=NAME", "x");
	ai_cli_client_set_env(AI_CLI_CLIENT(claude), "AI_GLIB_TEST_GONE", NULL);
	ai_cli_client_set_env(AI_CLI_CLIENT(claude), "AI_GLIB_TEST_ADDED", "on-top");
	recorded = spawn_and_record(AI_CLI_CLIENT(claude), dir);

	g_assert_cmpstr(recorded, ==, "leak= kept=yes added=on-top\n");

	g_rmdir(dir);
}

static void
count_notify(GObject *object, GParamSpec *pspec, gpointer data)
{
	(void)object;
	(void)pspec;
	(*(guint *)data)++;
}

/* A client is copied by its properties, so the environment has to be one. */
static void
test_property_round_trip(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	AiCliClient *cli = AI_CLI_CLIENT(claude);
	const gchar *envp[] = { "PATH=/bin", "A=1", NULL };
	g_auto(GStrv) read = NULL;
	guint notified = 0;

	g_assert_null(ai_cli_client_get_base_environ(cli));
	g_signal_connect(cli, "notify::base-environ", G_CALLBACK(count_notify),
	                 &notified);
	g_object_set(cli, "base-environ", envp, NULL);
	g_object_get(cli, "base-environ", &read, NULL);
	g_assert_cmpstrv(read, envp);

	/* What the getter returned may be handed straight back. */
	g_assert_true(ai_cli_client_set_base_environ(cli,
		ai_cli_client_get_base_environ(cli), NULL));
	g_assert_cmpstrv(ai_cli_client_get_base_environ(cli), envp);
	g_assert_cmpuint(notified, ==, 2);
}

/* Its claude is the tmux server's child: say no rather than leak. */
static void
test_claude_tmux_refuses(void)
{
	g_autoptr(AiClaudeTmuxClient) tmux = ai_claude_tmux_client_new();
	AiCliClient *cli = AI_CLI_CLIENT(tmux);
	const gchar *envp[] = { "PATH=/bin", NULL };
	g_autoptr(GError) error = NULL;

	g_assert_false(ai_cli_client_set_base_environ(cli, envp, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED);
	g_assert_null(ai_cli_client_get_base_environ(cli));
	g_object_set(cli, "base-environ", envp, NULL);
	g_assert_null(ai_cli_client_get_base_environ(cli));

	g_clear_error(&error);
	g_assert_true(ai_cli_client_set_base_environ(cli, NULL, &error));
	g_assert_no_error(error);
}

/* The lookup answers what the child sees, in the order a launch uses. */
static void
test_lookup(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	AiCliClient *cli = AI_CLI_CLIENT(claude);
	const gchar *envp[] = { "AI_GLIB_TEST_KEPT=base", NULL };

	g_assert_cmpstr(ai_cli_client_lookup_env(cli, "AI_GLIB_TEST_LEAK"), ==, "parent");
	g_assert_true(ai_cli_client_set_base_environ(cli, envp, NULL));
	g_assert_null(ai_cli_client_lookup_env(cli, "AI_GLIB_TEST_LEAK"));
	g_assert_cmpstr(ai_cli_client_lookup_env(cli, "AI_GLIB_TEST_KEPT"), ==, "base");
	ai_cli_client_set_env(cli, "AI_GLIB_TEST_KEPT", "set");
	g_assert_cmpstr(ai_cli_client_lookup_env(cli, "AI_GLIB_TEST_KEPT"), ==, "set");
	/* A refused NULL value never reaches the child. */
	ai_cli_client_set_env(cli, "AI_GLIB_TEST_KEPT", NULL);
	g_assert_cmpstr(ai_cli_client_lookup_env(cli, "AI_GLIB_TEST_KEPT"), ==, "base");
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

	g_test_add_func("/cli/environ/property-round-trip", test_property_round_trip);
	g_test_add_func("/cli/environ/claude-tmux-refuses", test_claude_tmux_refuses);
	g_test_add_func("/cli/environ/lookup", test_lookup);

	return g_test_run();
}
