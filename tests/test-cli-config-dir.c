/*
 * test-cli-config-dir.c - Running a CLI under a separate account
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * ai_cli_client_set_config_dir() points each CLI's own configuration
 * variable at an account directory.  These tests pin which variable each
 * CLI gets, that a CLI with no such variable refuses instead of silently
 * using the default login, that an endpoint built from the same variable
 * follows the account, and that claude-tmux's pane -- whose parent is the
 * shared tmux server, not this process -- receives the variables at all.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include "ai-glib.h"
#include "core/ai-cli-client-private.h"
#include "providers/ai-claude-tmux-client-internal.h"

/* Each CLI's account variables, as the class declares them. */
static void
test_env_per_provider(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(AiClaudeTmuxClient) tmux = ai_claude_tmux_client_new();
	g_autoptr(AiCodexCliClient) codex = ai_codex_cli_client_new();
	g_autoptr(AiGrokBuildClient) grok = ai_grok_build_client_new();
	g_autoptr(AiOpenCodeClient) opencode = ai_opencode_client_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(claude), "/acct/a", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(claude), "CLAUDE_CONFIG_DIR"), ==, "/acct/a");
	g_assert_cmpstr(ai_cli_client_get_config_dir(AI_CLI_CLIENT(claude)), ==, "/acct/a");

	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(tmux), "/acct/a", &error));
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(tmux), "CLAUDE_CONFIG_DIR"), ==, "/acct/a");

	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(codex), "/acct/c", &error));
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(codex), "CODEX_HOME"), ==, "/acct/c");

	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(grok), "/acct/g", &error));
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(grok), "GROK_HOME"), ==, "/acct/g");

	/* opencode has no single home: all three XDG roots move. */
	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(opencode), "/acct/o", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(opencode), "XDG_CONFIG_HOME"), ==, "/acct/o/config");
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(opencode), "XDG_DATA_HOME"), ==, "/acct/o/data");
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(opencode), "XDG_STATE_HOME"), ==, "/acct/o/state");
}

/* Clearing the account removes exactly what setting it added. */
static void
test_clear_restores_default(void)
{
	g_autoptr(AiOpenCodeClient) opencode = ai_opencode_client_new();
	g_autoptr(GError) error = NULL;

	ai_cli_client_set_env(AI_CLI_CLIENT(opencode), "OPENCODE_CONFIG", "/caller/kept.json");
	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(opencode), "/acct/o", &error));
	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(opencode), NULL, &error));
	g_assert_no_error(error);
	g_assert_null(ai_cli_client_get_env(AI_CLI_CLIENT(opencode), "XDG_CONFIG_HOME"));
	g_assert_null(ai_cli_client_get_env(AI_CLI_CLIENT(opencode), "XDG_DATA_HOME"));
	g_assert_null(ai_cli_client_get_config_dir(AI_CLI_CLIENT(opencode)));
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(opencode), "OPENCODE_CONFIG"), ==, "/caller/kept.json");
}

/*
 * cursor-agent and antigravity keep their login under $HOME.  Accepting a
 * directory and running the default account anyway would be a lie about
 * whose allowance is being spent.
 */
static void
test_home_keyed_cli_refuses(void)
{
	g_autoptr(AiCursorClient) cursor = ai_cursor_client_new();
	g_autoptr(AiAntigravityClient) agy = ai_antigravity_client_new();
	g_autoptr(GError) error = NULL;

	g_assert_false(ai_cli_client_supports_config_dir(AI_CLI_CLIENT(cursor)));
	g_assert_false(ai_cli_client_set_config_dir(AI_CLI_CLIENT(cursor), "/acct/x", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED);
	g_assert_nonnull(strstr(error->message, "$HOME"));
	g_clear_error(&error);

	g_assert_false(ai_cli_client_set_config_dir(AI_CLI_CLIENT(agy), "/acct/x", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	/* Clearing is always fine: it asks for the default account. */
	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(cursor), NULL, &error));
	g_assert_no_error(error);
}

/*
 * grok's MCP overlay is built from GROK_HOME.  Moving the account while an
 * endpoint is in force must rebuild the overlay from the new account, not
 * leave the old one in place or overwrite the overlay with the bare
 * account directory.
 */
static void
test_grok_endpoint_follows_account(void)
{
	g_autoptr(AiGrokBuildClient) grok = ai_grok_build_client_new();
	AiCliClient *client = AI_CLI_CLIENT(grok);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first = g_dir_make_tmp("ai-acct-first-XXXXXX", &error);
	g_autofree gchar *second = g_dir_make_tmp("ai-acct-second-XXXXXX", NULL);
	g_autofree gchar *fragment = NULL;
	g_autofree gchar *second_config = g_build_filename(second, "config.toml", NULL);
	g_autofree gchar *overlay_config = NULL;
	g_autofree gchar *contents = NULL;
	g_autoptr(AiAgentEndpoint) endpoint = NULL;
	const gchar *overlay;
	gint fd;

	g_assert_no_error(error);
	fd = g_file_open_tmp("ai-acct-frag-XXXXXX.toml", &fragment, &error);
	g_assert_no_error(error);
	close(fd);
	g_assert_true(g_file_set_contents(fragment, "[mcp_servers.ai_host]\ncommand=\"ai\"\n", -1, NULL));
	g_assert_true(g_file_set_contents(second_config, "model=\"second\"\n", -1, NULL));

	endpoint = ai_agent_endpoint_new(AI_ENDPOINT_KIND_MCP_CONFIG_GROK, fragment);
	g_assert_true(ai_cli_client_set_config_dir(client, first, &error));
	g_assert_true(ai_tool_endpoint_consumer_apply(AI_TOOL_ENDPOINT_CONSUMER(grok), endpoint, &error));
	g_assert_no_error(error);

	g_assert_true(ai_cli_client_set_config_dir(client, second, &error));
	g_assert_no_error(error);
	overlay = ai_cli_client_get_env(client, "GROK_HOME");
	g_assert_cmpstr(overlay, !=, second);
	g_assert_cmpstr(overlay, !=, first);
	overlay_config = g_build_filename(overlay, "config.toml", NULL);
	g_assert_true(g_file_get_contents(overlay_config, &contents, NULL, &error));
	g_assert_nonnull(strstr(contents, "model=\"second\""));
	g_assert_nonnull(strstr(contents, "[mcp_servers.ai_host]"));

	/* Revoking lands on the account, not on the first one. */
	g_assert_true(ai_tool_endpoint_consumer_clear(AI_TOOL_ENDPOINT_CONSUMER(grok), &error));
	g_assert_cmpstr(ai_cli_client_get_env(client, "GROK_HOME"), ==, second);

	g_assert_cmpint(g_unlink(second_config), ==, 0);
	{
		/* An overlay makes sessions/ in its home, to have it to link. */
		g_autofree gchar *one = g_build_filename(first, "sessions", NULL);
		g_autofree gchar *two = g_build_filename(second, "sessions", NULL);

		g_assert_cmpint(g_rmdir(one), ==, 0);
		g_assert_cmpint(g_rmdir(two), ==, 0);
	}
	g_assert_cmpint(g_rmdir(second), ==, 0);
	g_assert_cmpint(g_rmdir(first), ==, 0);
	g_assert_cmpint(g_unlink(fragment), ==, 0);
}

/*
 * A CLI whose endpoint cannot be applied under one account: it refuses
 * an endpoint while its account variable names "/acct/broken".  Stands in
 * for a real failure such as grok's overlay not being buildable from the
 * new GROK_HOME.
 */
typedef struct { AiCliClient parent_instance; guint applied; } AccountCli;
typedef struct { AiCliClientClass parent_class; } AccountCliClass;
GType account_cli_get_type(void);
G_DEFINE_TYPE_WITH_CODE(AccountCli, account_cli, AI_TYPE_CLI_CLIENT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER, NULL))

static gboolean
account_cli_endpoint_applied(AiCliClient *client, const AiAgentEndpoint *endpoint, GError **error)
{
	if (endpoint == NULL)
		return TRUE;
	if (g_strcmp0(ai_cli_client_get_env(client, "FAKE_ACCOUNT"), "/acct/broken") == 0)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "no overlay for this account");
		return FALSE;
	}
	((AccountCli *)client)->applied++;
	return TRUE;
}

static void
account_cli_class_init(AccountCliClass *klass)
{
	static const gchar * const kinds[] = { AI_ENDPOINT_KIND_ENV, AI_ENDPOINT_KIND_MCP_CONFIG_CODEX, NULL };
	static const gchar * const env[] = { "FAKE_ACCOUNT", NULL };

	AI_CLI_CLIENT_CLASS(klass)->endpoint_kinds = kinds;
	AI_CLI_CLIENT_CLASS(klass)->endpoint_applied = account_cli_endpoint_applied;
	AI_CLI_CLIENT_CLASS(klass)->config_dir_env = env;
}

static void
account_cli_init(AccountCli *self)
{
	(void)self;
}

/*
 * A switch whose endpoint cannot follow it is undone (VENTURE #833).  It
 * used to leave the client on the new account with its endpoint gone and
 * report FALSE, so the caller believed nothing had changed while the next
 * run went out under the other login with no tools.
 */
static void
test_failed_switch_is_undone(void)
{
	AccountCli *cli = g_object_new(account_cli_get_type(), NULL);
	AiCliClient *client = AI_CLI_CLIENT(cli);
	g_autoptr(AiAgentEndpoint) endpoint =
		ai_agent_endpoint_new(AI_ENDPOINT_KIND_MCP_CONFIG_CODEX, "/frag.toml");
	g_autoptr(GError) error = NULL;
	const AiAgentEndpoint *now;

	g_assert_true(ai_cli_client_set_config_dir(client, "/acct/good", &error));
	g_assert_no_error(error);
	g_assert_true(ai_tool_endpoint_consumer_apply(AI_TOOL_ENDPOINT_CONSUMER(cli), endpoint, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(cli->applied, ==, 1);

	g_assert_false(ai_cli_client_set_config_dir(client, "/acct/broken", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);

	/* Still the old account, with its endpoint back on it. */
	g_assert_cmpstr(ai_cli_client_get_config_dir(client), ==, "/acct/good");
	g_assert_cmpstr(ai_cli_client_get_env(client, "FAKE_ACCOUNT"), ==, "/acct/good");
	now = ai_cli_client_get_tool_endpoint(client);
	g_assert_nonnull(now);
	g_assert_cmpstr(now->kind, ==, AI_ENDPOINT_KIND_MCP_CONFIG_CODEX);
	g_assert_cmpstr(now->value, ==, "/frag.toml");
	g_assert_cmpuint(cli->applied, ==, 2);

	/* The error says both what failed and that nothing changed. */
	g_assert_nonnull(strstr(error->message, "the account was not changed"));
	g_assert_nonnull(strstr(error->message, "no overlay for this account"));
	g_clear_error(&error);

	/* And a switch that can follow still does. */
	g_assert_true(ai_cli_client_set_config_dir(client, "/acct/other", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(ai_cli_client_get_env(client, "FAKE_ACCOUNT"), ==, "/acct/other");
	g_assert_nonnull(ai_cli_client_get_tool_endpoint(client));
	g_object_unref(cli);
}

/* A tmux whose panes, like the real one's, are not this process's children:
 * it logs its argv, notes who may read the file of variables, and runs the
 * command with an environment of its own. */
#define FAKE_TMUX \
	"#!/bin/sh\n" \
	"d='%s'\n" \
	"for a in \"$@\"; do printf '<%%s>' \"$a\"; done >> \"$d/argv\"\n" \
	"env | grep -a ^GIT_ >> \"$d/server\"\n" \
	"[ \"$3\" = has-session ] && exit 1\n" \
	"[ \"$3\" = new-session ] || exit 0\n" \
	"while [ \"$1\" != -- ]; do shift; done; shift\n" \
	"stat -c %%a \"$5\" > \"$d/mode\"; printf %%s \"$5\" > \"$d/file\"\n" \
	"[ -e \"$d/fails\" ] && exit 1\n" \
	"env -i PATH=\"$PATH\" LANG=C.UTF-8 GIT_DIR=/theirs GIT_WORK_TREE=/theirs \\\n" \
	"  GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.hooksPath \\\n" \
	"  GIT_CONFIG_VALUE_0=/theirs GIT_ODD=\"$(printf 'a\\377\\nb=c')\" \"$@\"\n" \
	"exit 0\n"

static gchar *
read_in(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);
	return text;
}

static void
write_in(const gchar *dir, const gchar *name, const gchar *text, gint mode)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents_full(path, text, -1,
	                                       G_FILE_SET_CONTENTS_NONE, mode, NULL));
}

/*
 * The pane's claude has the client's variables and the endpoint's, whatever
 * is in them, and no argv has: any user of the machine can read those.  They
 * go through a file that is its owner's alone and is gone afterwards, also
 * when no session comes of it.
 *
 * No tmux command has a GIT_* of this process, since any may start the
 * server that every agent's pane inherits from; and of what the server has,
 * as one that an older version started, claude has none but this process's.
 */
static void
test_tmux_session_env(gconstpointer data)
{
	gboolean fails = GPOINTER_TO_INT(data);
	static const gchar odd[] = "it's \"$HOME\" `id`\nand a line";
	g_autofree gchar *dir = g_dir_make_tmp("ai-tmux-env-XXXXXX", NULL);
	g_autofree gchar *tmux = g_build_filename(dir, "tmux", NULL);
	g_autofree gchar *claude = g_build_filename(dir, "claude", NULL);
	g_autofree gchar *script = g_strdup_printf(FAKE_TMUX, dir);
	g_autofree gchar *reporter = g_strdup_printf(
		"#!/bin/sh\nprintf %%s \"$CLAUDE_CONFIG_DIR\" > '%s/account'\n"
		"printf %%s \"$ANTHROPIC_API_KEY\" > '%s/key'\n"
		"printf %%s \"$CALLBACK_TOKEN\" > '%s/token'\n"
		"printf %%s \"$ODD\" > '%s/odd'\n"
		"env | grep -a ^GIT_ > '%s/git'\n"
		"for a in \"$@\"; do printf '<%%s>' \"$a\"; done > '%s/words'\n",
		dir, dir, dir, dir, dir, dir);
	g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
	AiCliClient *cli = AI_CLI_CLIENT(client);
	g_autoptr(AiAgentEndpoint) tools = NULL;
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *argv = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *mode = NULL;
	g_autofree gchar *server = NULL;
	GList *messages = g_list_append(NULL, ai_message_new_user("hi"));
	static const struct { const gchar *file; const gchar *value; } got[] = {
		{ "account", "/acct/a" }, { "key", "planted-key" },
		{ "token", "planted-token" }, { "odd", odd },
		{ "git", "GIT_DIR=/ours\n" }
	};
	static const gchar *const left[] = {
		"tmux", "claude", "argv", "mode", "file", "fails", "account", "key",
		"token", "odd", "words", "mcp.json", "git", "server"
	};
	guint i;

	write_in(dir, "tmux", script, 0755);
	write_in(dir, "claude", reporter, 0755);
	write_in(dir, "mcp.json", "{\"mcpServers\":{}}", 0600);
	if (fails)
		write_in(dir, "fails", "", 0600);

	g_object_set(client, "tmux-path", tmux, "startup-timeout-ms", 300, NULL);
	ai_cli_client_set_executable_path(cli, claude);
	ai_cli_client_set_working_directory(cli, dir);
	g_assert_true(ai_cli_client_set_config_dir(cli, "/acct/a", NULL));
	ai_cli_client_set_env(cli, "ANTHROPIC_API_KEY", "planted-key");
	ai_cli_client_set_env(cli, "ODD", odd);
	/* What a shell will not set costs nothing else. */
	ai_cli_client_set_env(cli, "UID", "7");
	ai_cli_client_set_env(cli, "NO.NAME", "x");
	{
		g_autofree gchar *config = g_build_filename(dir, "mcp.json", NULL);

		tools = ai_agent_endpoint_new(AI_ENDPOINT_KIND_MCP_CONFIG, config);
		ai_agent_endpoint_set_env(tools, "CALLBACK_TOKEN", "planted-token");
		g_assert_true(ai_tool_endpoint_consumer_apply(
			AI_TOOL_ENDPOINT_CONSUMER(cli), tools, &error));
		g_assert_no_error(error);
	}

	response = ai_cli_client_chat_sync(cli, messages, NULL, &error);
	g_assert_null(response);
	g_assert_nonnull(error);
	g_list_free_full(messages, g_object_unref);

	argv = read_in(dir, "argv");
	g_assert_nonnull(strstr(argv, "<new-session>"));
	g_assert_null(strstr(argv, "planted"));
	server = read_in(dir, "server");
	g_assert_cmpstr(server, ==, "");
	mode = read_in(dir, "mode");
	g_assert_cmpstr(mode, ==, "600\n");
	file = read_in(dir, "file");
	g_assert_true(g_path_is_absolute(file));
	g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));

	for (i = 0; !fails && i < G_N_ELEMENTS(got); i++)
	{
		g_autofree gchar *value = read_in(dir, got[i].file);

		g_assert_cmpstr(value, ==, got[i].value);
	}
	if (!fails)
	{
		g_autofree gchar *words = read_in(dir, "words");

		g_assert_true(g_str_has_prefix(words, "<--session-id="));
	}
	for (i = 0; i < G_N_ELEMENTS(left); i++)
	{
		g_autofree gchar *path = g_build_filename(dir, left[i], NULL);

		g_unlink(path);
	}
	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

/* A host hook joins the client's readiness hooks instead of replacing them. */
static void
test_tmux_settings_merge(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *merged = ai_claude_tmux_client_merge_settings(
		"{\"hooks\":{\"Stop\":[{\"hooks\":[{\"type\":\"command\",\"command\":\"done\"}]}]}}",
		"{\"hooks\":{\"Stop\":[{\"hooks\":[{\"type\":\"command\",\"command\":\"mine\"}]}],"
		"\"PreToolUse\":[{\"matcher\":\"*\",\"hooks\":[{\"type\":\"command\",\"command\":\"gate\"}]}]},"
		"\"model\":\"x\"}", &error);
	g_autoptr(JsonNode) root = NULL;
	JsonObject *hooks;

	g_assert_no_error(error);
	root = json_from_string(merged, NULL);
	hooks = json_object_get_object_member(json_node_get_object(root), "hooks");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(hooks, "Stop")), ==, 2);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(hooks, "PreToolUse")), ==, 1);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(root), "model"), ==, "x");

	g_free(ai_claude_tmux_client_merge_settings("{}", "[]", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);
	/* Before any thread. */
	g_setenv("GIT_DIR", "/ours", TRUE);
	g_setenv("GIT_SSH_COMMAND", "/ours", TRUE);

	g_test_add_func("/cli/config-dir/env-per-provider", test_env_per_provider);
	g_test_add_func("/cli/config-dir/clear", test_clear_restores_default);
	g_test_add_func("/cli/config-dir/home-keyed-refuses", test_home_keyed_cli_refuses);
	g_test_add_func("/cli/config-dir/grok-endpoint-follows", test_grok_endpoint_follows_account);
	g_test_add_func("/cli/config-dir/failed-switch-undone", test_failed_switch_is_undone);
	g_test_add_data_func("/cli/config-dir/tmux-session-env",
	                     GINT_TO_POINTER(FALSE), test_tmux_session_env);
	g_test_add_data_func("/cli/config-dir/tmux-session-env/no-session",
	                     GINT_TO_POINTER(TRUE), test_tmux_session_env);
	g_test_add_func("/cli/config-dir/tmux-settings-merge", test_tmux_settings_merge);

	return g_test_run();
}
