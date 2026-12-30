/*
 * test-cli-launch-words.c - what a launch may carry in its command line
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A session id, a model and an effort level can all come from a stored
 * conversation or a message.  None of them may be read as an option by the
 * CLI, whichever CLI it is.  What the host set for git reaches every CLI.
 */

#include "ai-glib.h"
#include "providers/ai-claude-tmux-client-internal.h"
#include <glib/gstdio.h>
#include <string.h>

static AiCliClient *new_claude_code(void) { return AI_CLI_CLIENT(ai_claude_code_client_new()); }
static AiCliClient *new_claude_tmux(void) { return AI_CLI_CLIENT(ai_claude_tmux_client_new()); }
static AiCliClient *new_opencode(void) { return AI_CLI_CLIENT(ai_opencode_client_new()); }
static AiCliClient *new_grok(void) { return AI_CLI_CLIENT(ai_grok_build_client_new()); }
static AiCliClient *new_cursor(void) { return AI_CLI_CLIENT(ai_cursor_client_new()); }
static AiCliClient *new_antigravity(void) { return AI_CLI_CLIENT(ai_antigravity_client_new()); }
static AiCliClient *new_codex(void) { return AI_CLI_CLIENT(ai_codex_cli_client_new()); }

static const struct
{
	const gchar *name;
	AiCliClient *(*create)(void);
	const gchar *words;	/* how a good id appears, or NULL */
} clis[] = {
	{ "claude-code", new_claude_code, "--resume=good_Id-1" },
	{ "claude-tmux", new_claude_tmux, NULL },
	{ "opencode", new_opencode, "--session=good_Id-1" },
	{ "grok-build", new_grok, "--resume=good_Id-1" },
	{ "cursor", new_cursor, "--resume=good_Id-1" },
	{ "antigravity", new_antigravity, "--conversation=good_Id-1" },
	{ "codex-cli", new_codex, "good_Id-1" }
};

static const gchar *const bad_ids[] = {
	"--planted=x", "-x", "../../elsewhere", "a/b", "a b", "a\nb", "a.b",
	"a=b", "\xc3\xa9", " a", NULL
};

/* The one rule itself. */
static void
test_valid(void)
{
	g_autofree gchar *longest = g_strnfill(AI_CLI_SESSION_ID_MAX, 'a');
	g_autofree gchar *over = g_strnfill(AI_CLI_SESSION_ID_MAX + 1, 'a');
	guint i;

	g_assert_true(ai_cli_session_id_is_valid("11111111-1111-4111-8111-111111111111"));
	g_assert_true(ai_cli_session_id_is_valid("ses_0aB"));
	g_assert_true(ai_cli_session_id_is_valid("_x"));
	g_assert_true(ai_cli_session_id_is_valid(longest));
	g_assert_false(ai_cli_session_id_is_valid(over));
	g_assert_false(ai_cli_session_id_is_valid(NULL));
	g_assert_false(ai_cli_session_id_is_valid(""));
	for (i = 0; bad_ids[i] != NULL; i++)
		g_assert_false(ai_cli_session_id_is_valid(bad_ids[i]));
}

/*
 * Every CLI: a bad id is dropped whichever door it comes in by, nothing of
 * it reaches the command line, and a good one is one word of it.
 */
static void
test_session_id(void)
{
	guint c;
	guint i;

	for (c = 0; c < G_N_ELEMENTS(clis); c++)
	{
		g_autoptr(AiCliClient) client = clis[c].create();
		AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
		GList *messages = g_list_append(NULL, ai_message_new_user("hi"));

		g_test_message("%s", clis[c].name);
		for (i = 0; bad_ids[i] != NULL; i++)
		{
			g_auto(GStrv) argv = NULL;
			guint w;

			ai_cli_client_set_session_id(client, "good_Id-1");
			if (i % 2 == 0)
				ai_cli_client_set_session_id(client, bad_ids[i]);
			else
				g_object_set(client, "session-id", bad_ids[i], NULL);
			g_assert_null(ai_cli_client_get_session_id(client));
			if (clis[c].words == NULL)
				continue;
			argv = klass->build_argv(client, messages, NULL, 100, FALSE);
			g_assert_nonnull(argv);
			for (w = 0; argv[w] != NULL; w++)
				g_assert_null(strstr(argv[w], bad_ids[i]));
		}
		ai_cli_client_set_session_id(client, "good_Id-1");
		g_assert_cmpstr(ai_cli_client_get_session_id(client), ==, "good_Id-1");
		if (clis[c].words != NULL)
		{
			g_auto(GStrv) argv =
				klass->build_argv(client, messages, NULL, 100, FALSE);

			g_assert_true(g_strv_contains((const gchar * const *)argv,
			                              clis[c].words));
		}
		g_list_free_full(messages, g_object_unref);
	}
}

/* An ACP agent's id is a JSON string of its own choosing, not a word of a
 * command line: only what no text is made of is refused. */
static void
test_acp_session_id(void)
{
	static const gchar * const good[] = {
		"a/b:c.d", "--x", "two words", "\"quoted\" \\", "s\303\251ance" };
	static const gchar * const bad[] = { "a\nb", "a\x1b[2J", "\xff", "\177" };
	g_autoptr(AiCliClient) client = AI_CLI_CLIENT(ai_acp_client_new());
	g_autofree gchar *longest = g_strnfill(AI_CLI_SESSION_ID_TEXT_MAX, 'x');
	g_autofree gchar *over = g_strnfill(AI_CLI_SESSION_ID_TEXT_MAX + 1, 'x');
	guint i;

	for (i = 0; i < G_N_ELEMENTS(good); i++)
	{
		ai_cli_client_set_session_id(client, good[i]);
		g_assert_cmpstr(ai_cli_client_get_session_id(client), ==, good[i]);
	}
	ai_cli_client_set_session_id(client, longest);
	g_assert_cmpstr(ai_cli_client_get_session_id(client), ==, longest);
	ai_cli_client_set_session_id(client, over);
	g_assert_null(ai_cli_client_get_session_id(client));
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		ai_cli_client_set_session_id(client, "good");
		ai_cli_client_set_session_id(client, bad[i]);
		g_assert_null(ai_cli_client_get_session_id(client));
	}
	g_assert_false(ai_cli_session_id_is_text(NULL));
	g_assert_false(ai_cli_session_id_is_text(""));
}

/* A model or an effort that is no name refuses the turn; nothing runs. */
static void
test_model_and_effort(void)
{
	static const struct { const gchar *model; const gchar *effort; } bad[] = {
		{ "--planted=x", "high" }, { "ollama/--planted", "high" },
		{ "a\nb", "high" }, { "fine", "--planted" },
		{ "fine", "high\"\nx=\"y" }
	};
	g_autofree gchar *dir = g_dir_make_tmp("ai-launch-words-XXXXXX", NULL);
	g_autofree gchar *cli = g_build_filename(dir, "cli", NULL);
	g_autofree gchar *ran = g_build_filename(dir, "ran", NULL);
	g_autofree gchar *script = g_strdup_printf("#!/bin/sh\n: > '%s'\nexit 1\n", ran);
	guint c;
	guint i;

	g_assert_true(g_file_set_contents_full(cli, script, -1,
	                                       G_FILE_SET_CONTENTS_NONE, 0755, NULL));
	for (c = 0; c < G_N_ELEMENTS(clis); c++)
	{
		for (i = 0; i < G_N_ELEMENTS(bad); i++)
		{
			g_autoptr(AiCliClient) client = clis[c].create();
			g_autoptr(AiResponse) response = NULL;
			g_autoptr(GError) error = NULL;
			GList *messages = g_list_append(NULL, ai_message_new_user("hi"));

			g_test_message("%s %u", clis[c].name, i);
			ai_cli_client_set_executable_path(client, cli);
			ai_cli_client_set_working_directory(client, dir);
			ai_cli_client_set_model(client, bad[i].model);
			ai_cli_client_set_effort_level(client, bad[i].effort);
			response = ai_cli_client_chat_sync(client, messages, NULL, &error);
			g_assert_null(response);
			g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
			g_assert_nonnull(strstr(error->message, "is not a valid name"));
			g_assert_null(strstr(error->message, "planted"));
			g_assert_false(g_file_test(ran, G_FILE_TEST_EXISTS));
			g_list_free_full(messages, g_object_unref);
		}
	}
	g_unlink(cli);
	g_rmdir(dir);
}

/* What a host sets so that git, whoever runs it, does not take a repository
 * in the working directory for its own.  Set before any thread starts. */
static const struct { const gchar *name; const gchar *value; } git_env[] = {
	{ "GIT_DIR", "/nowhere/empty.git" }, { "GIT_CONFIG_GLOBAL", "/dev/null" },
	{ "GIT_CONFIG_NOSYSTEM", "1" }, { "GIT_CONFIG_COUNT", "3" },
	{ "GIT_CONFIG_KEY_0", "http.extraHeader" },
	{ "GIT_CONFIG_VALUE_0", "Authorization: planted" },
	{ "GIT_CONFIG_KEY_1", "core.fsmonitor" }, { "GIT_CONFIG_VALUE_1", "false" },
	{ "GIT_CONFIG_KEY_2", "core.hookspath" }, { "GIT_CONFIG_VALUE_2", "/dev/null" },
	{ "GIT_TERMINAL_PROMPT", "0" }, { "GIT_OPTIONAL_LOCKS", "0" }
};

/* All of it that claude-tmux passes on, which cannot inherit it: only what is
 * on its list, and nothing that can be a credential. */
static const gchar *const tmux_git[] = {
	"GIT_DIR=/nowhere/empty.git", "GIT_TERMINAL_PROMPT=0", "GIT_OPTIONAL_LOCKS=0",
	"GIT_CONFIG_KEY_0=core.fsmonitor", "GIT_CONFIG_VALUE_0=false",
	"GIT_CONFIG_KEY_1=core.hookspath", "GIT_CONFIG_VALUE_1=/dev/null",
	"GIT_CONFIG_COUNT=2"
};

static void
test_git_environment_tmux(void)
{
	g_autofree gchar *text = ai_claude_tmux_client_build_session_env(NULL, NULL);
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint i;

	g_assert_cmpuint(g_strv_length(lines), ==, G_N_ELEMENTS(tmux_git) + 2);
	g_assert_true(g_str_has_prefix(lines[0], "unset "));
	for (i = 0; i < G_N_ELEMENTS(tmux_git); i++)
	{
		g_auto(GStrv) words = NULL;

		g_assert_true(g_shell_parse_argv(lines[i + 1], NULL, &words, NULL));
		g_assert_cmpuint(g_strv_length(words), ==, 3);
		g_assert_cmpstr(words[2], ==, tmux_git[i]);
	}
	g_assert_cmpstr(lines[i + 1], ==, "");
}

/* Every other CLI gets the host's GIT_* as they are, confined or not. */
static void
test_git_environment(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-launch-words-XXXXXX", NULL);
	g_autofree gchar *cli = g_build_filename(dir, "cli", NULL);
	g_autofree gchar *seen = g_build_filename(dir, "seen", NULL);
	g_autofree gchar *mcp = g_build_filename(dir, "mcp.json", NULL);
	g_autofree gchar *script = g_strdup_printf(
		"#!/bin/sh\n/usr/bin/env > '%s'\nexit 1\n", seen);
	guint c;
	guint i;
	gint confined;

	g_assert_true(g_file_set_contents_full(cli, script, -1,
	                                       G_FILE_SET_CONTENTS_NONE, 0755, NULL));
	g_assert_true(g_file_set_contents(mcp, "{\"mcpServers\":{}}", -1, NULL));
	for (c = 0; c < G_N_ELEMENTS(clis); c++)
	{
		for (confined = 0; confined < 2; confined++)
		{
			g_autoptr(AiCliClient) client = clis[c].create();
			g_autofree gchar *text = NULL;
			g_auto(GStrv) lines = NULL;

			if ((confined && !ai_cli_client_can_confine_tools(client)) ||
			    AI_IS_CLAUDE_TMUX_CLIENT(client))
				continue;
			g_test_message("%s confined=%d", clis[c].name, confined);
			{
				g_autoptr(AiResponse) response = NULL;
				g_autoptr(GError) error = NULL;
				GList *messages = g_list_append(NULL, ai_message_new_user("hi"));

				ai_cli_client_set_executable_path(client, cli);
				ai_cli_client_set_working_directory(client, dir);
				if (confined)
				{
					ai_cli_client_set_exclusive_mcp_config(client, mcp);
					ai_cli_client_set_confine_tools(client, TRUE);
				}
				response = ai_cli_client_chat_sync(client, messages, NULL, &error);
				g_assert_null(response);
				g_list_free_full(messages, g_object_unref);
				g_assert_true(g_file_get_contents(seen, &text, NULL, NULL));
				lines = g_strsplit(text, "\n", -1);
				g_unlink(seen);
			}
			for (i = 0; i < G_N_ELEMENTS(git_env); i++)
			{
				g_autofree gchar *line = g_strdup_printf("%s=%s",
					git_env[i].name, git_env[i].value);

				g_assert_true(g_strv_contains((const gchar * const *)lines, line));
			}
		}
	}
	g_unlink(cli);
	g_unlink(mcp);
	g_rmdir(dir);
}

gint
main(gint argc, gchar *argv[])
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(git_env); i++)
		g_setenv(git_env[i].name, git_env[i].value, TRUE);
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
	/* Every dropped id warns, on purpose. */
	g_log_set_always_fatal((GLogLevelFlags)(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL));
	g_test_add_func("/cli-launch-words/valid", test_valid);
	g_test_add_func("/cli-launch-words/session-id", test_session_id);
	g_test_add_func("/cli-launch-words/acp-session-id", test_acp_session_id);
	g_test_add_func("/cli-launch-words/model-and-effort", test_model_and_effort);
	g_test_add_func("/cli-launch-words/git-environment", test_git_environment);
	g_test_add_func("/cli-launch-words/git-environment-tmux",
	                test_git_environment_tmux);
	return g_test_run();
}
