/*
 * test-cli-confine-tools.c - #AiCliClient:confine-tools for every CLI
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A host that gives an agent a computer of its own and serves file and
 * shell tools that run there sets confine-tools, so the CLI's own shell
 * and file tools -- which run on this machine -- are taken away while
 * the host's MCP tools stay.  These tests pin, without a network or a
 * real CLI:
 *
 *   - which classes can confine, and that every other one says why;
 *   - for each that can, the exact confined argv, settings and
 *     environment, and that nothing changes when the switch is off;
 *   - that tools-disabled, being stricter, wins over confine-tools;
 *   - that every class that cannot is refused before anything runs.
 *
 * The only process started is a fake binary on a temporary path, which
 * writes out the environment it was given.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>

#include "ai-glib.h"
#include "providers/ai-claude-code-client-internal.h"
#include "providers/ai-claude-tmux-client-internal.h"
#include "providers/ai-opencode-client-internal.h"
#include "providers/ai-claude-sandbox-private.h"
#include "core/ai-config-text-private.h"

/* ---- helpers ------------------------------------------------------- */

/*
 * argv_index:
 * @argv: a NULL-terminated argv
 * @word: the word to find
 *
 * Returns: the index of the first @word in @argv, or -1
 */
static gint
argv_index(gchar **argv, const gchar *word)
{
	gint i;

	for (i = 0; argv[i] != NULL; i++)
	{
		if (g_strcmp0(argv[i], word) == 0)
			return i;
	}
	return -1;
}

/* argv_count: how many times @word appears in @argv. */
static guint
argv_count(gchar **argv, const gchar *word)
{
	guint i;
	guint n;

	n = 0;
	for (i = 0; argv[i] != NULL; i++)
	{
		if (g_strcmp0(argv[i], word) == 0)
			n++;
	}
	return n;
}

/*
 * argv_value:
 * @argv: a NULL-terminated argv
 * @flag: a flag that takes a value
 *
 * Returns: (nullable): the word after the first @flag, or NULL
 */
static const gchar *
argv_value(gchar **argv, const gchar *flag)
{
	gint i = argv_index(argv, flag);

	if (i < 0)
		return NULL;
	return argv[i + 1];
}

/*
 * argv_has_pair:
 * @argv: a NULL-terminated argv
 * @flag: a flag
 * @value: the value it should carry once
 *
 * Returns: whether some @flag in @argv is followed by @value
 */
static gboolean
argv_has_pair(gchar **argv, const gchar *flag, const gchar *value)
{
	guint i;

	for (i = 0; argv[i] != NULL && argv[i + 1] != NULL; i++)
	{
		if (g_strcmp0(argv[i], flag) == 0 && g_strcmp0(argv[i + 1], value) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * list_has:
 * @argv: a NULL-terminated argv
 * @flag: a flag followed by one word per item (--disallowedTools a b c)
 * @word: an item
 *
 * Returns: whether @word is among the words after @flag, up to the next
 *   flag
 */
static gboolean
list_has(gchar **argv, const gchar *flag, const gchar *word)
{
	gint i = argv_index(argv, flag);

	if (i < 0)
		return FALSE;
	for (i++; argv[i] != NULL && !g_str_has_prefix(argv[i], "--"); i++)
	{
		if (g_strcmp0(argv[i], word) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * build_argv:
 * @client: a CLI client
 *
 * The argv @client builds for one user message, through its own
 * build_argv vfunc, not streaming.
 *
 * Returns: (transfer full): the argv
 */
static gchar **
build_argv(AiCliClient *client)
{
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiMessage) msg = ai_message_new_user("summarize this");
	gchar **argv;
	GList *list;

	list = g_list_append(NULL, msg);
	argv = klass->build_argv(client, list, NULL, 0, FALSE);
	g_list_free(list);
	g_assert_nonnull(argv);
	return argv;
}

/*
 * deny_has:
 * @settings_json: claude --settings JSON
 * @rule: a permission rule
 *
 * Returns: whether permissions.deny of @settings_json holds @rule
 */
static gboolean
deny_has(const gchar *settings_json, const gchar *rule)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *root;
	JsonObject *permissions;
	JsonArray *deny;
	guint i;

	g_assert_true(json_parser_load_from_data(parser, settings_json, -1, NULL));
	root = json_node_get_object(json_parser_get_root(parser));
	permissions = json_object_get_object_member(root, "permissions");
	if (permissions == NULL)
		return FALSE;
	deny = json_object_get_array_member(permissions, "deny");
	for (i = 0; i < json_array_get_length(deny); i++)
	{
		if (g_strcmp0(json_array_get_string_element(deny, i), rule) == 0)
			return TRUE;
	}
	return FALSE;
}

/* A temporary directory, removed with everything in it at the end. */
static gchar *
make_dir(void)
{
	g_autoptr(GError) error = NULL;
	gchar *dir = g_dir_make_tmp("ai-confine-XXXXXX", &error);

	g_assert_no_error(error);
	return dir;
}

static void
remove_dir(const gchar *dir)
{
	g_autoptr(GDir) handle = g_dir_open(dir, 0, NULL);
	const gchar *name;

	while (handle != NULL && (name = g_dir_read_name(handle)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(dir, name, NULL);

		g_remove(path);
	}
	g_rmdir(dir);
}

/* ---- which classes can, and why the others cannot ------------------ */

static void
test_can_confine_tools(void)
{
	struct {
		GType    type;
		gboolean can;
	} table[] = {
		{ AI_TYPE_CLAUDE_CODE_CLIENT, TRUE },
		{ AI_TYPE_CLAUDE_TMUX_CLIENT, TRUE },
		{ AI_TYPE_OPENCODE_CLIENT,    TRUE },
		{ AI_TYPE_GROK_BUILD_CLIENT,  TRUE },
		{ AI_TYPE_CODEX_CLI_CLIENT,   FALSE },
		{ AI_TYPE_CURSOR_CLIENT,      FALSE },
		{ AI_TYPE_ANTIGRAVITY_CLIENT, FALSE },
		{ AI_TYPE_ACP_CLIENT,         FALSE },
		{ AI_TYPE_PI_CLIENT,          FALSE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(table); i++)
	{
		g_autoptr(GObject) client = g_object_new(table[i].type, NULL);
		const gchar *why;

		g_test_message("%s", g_type_name(table[i].type));
		g_assert_cmpint(ai_cli_client_can_confine_tools(AI_CLI_CLIENT(client)), ==,
		                table[i].can);
		why = ai_cli_client_get_confine_tools_refusal(AI_CLI_CLIENT(client));
		if (table[i].can)
			g_assert_null(why);
		else
			g_assert_true(why != NULL && strlen(why) > 20);
	}
}

/* The property round-trips and notifies once per change. */
static void
on_notify(GObject *object, GParamSpec *pspec, gpointer data)
{
	(void)object;
	(void)pspec;
	(*(guint *)data)++;
}

static void
test_property(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	gboolean value = TRUE;
	guint notified = 0;

	g_object_get(client, "confine-tools", &value, NULL);
	g_assert_false(value);
	g_signal_connect(client, "notify::confine-tools", G_CALLBACK(on_notify),
	                 &notified);
	g_object_set(client, "confine-tools", TRUE, NULL);
	g_object_set(client, "confine-tools", TRUE, NULL);
	g_assert_true(ai_cli_client_get_confine_tools(AI_CLI_CLIENT(client)));
	g_assert_cmpuint(notified, ==, 1);
	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), FALSE);
	g_assert_cmpuint(notified, ==, 2);
}

/* ---- the classes that cannot are refused ---------------------------- */

static void
test_refused(void)
{
	GType types[] = {
		AI_TYPE_CODEX_CLI_CLIENT,
		AI_TYPE_CURSOR_CLIENT,
		AI_TYPE_ANTIGRAVITY_CLIENT,
		AI_TYPE_ACP_CLIENT,
		AI_TYPE_PI_CLIENT,
	};
	const gchar *argv[] = { "/bin/true", NULL };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(types); i++)
	{
		g_autoptr(GObject) client = g_object_new(types[i], NULL);
		g_autoptr(GSubprocess) process = NULL;
		g_autoptr(GError) error = NULL;
		const gchar *why;

		g_test_message("%s", g_type_name(types[i]));
		ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
		process = ai_cli_client_spawn(AI_CLI_CLIENT(client), argv,
		                              G_SUBPROCESS_FLAGS_NONE, &error);
		g_assert_null(process);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_assert_nonnull(strstr(error->message, "cannot confine"));
		/* The class's own reason is in the message, not a generic one. */
		why = ai_cli_client_get_confine_tools_refusal(AI_CLI_CLIENT(client));
		g_assert_nonnull(strstr(error->message, why));
	}
}

/* Unset again, the same client runs: the refusal is the switch's. */
static void
test_refused_only_when_set(void)
{
	g_autoptr(GObject) client = g_object_new(AI_TYPE_CODEX_CLI_CLIENT, NULL);
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "/bin/true", NULL };

	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), FALSE);
	process = ai_cli_client_spawn(AI_CLI_CLIENT(client), argv,
	                              G_SUBPROCESS_FLAGS_NONE, &error);
	g_assert_no_error(error);
	g_assert_nonnull(process);
	g_assert_true(g_subprocess_wait(process, NULL, NULL));
}

/* ---- claude: the settings merge ------------------------------------- */

static void
test_claude_confine_settings(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *merged = NULL;
	guint i;

	merged = ai_claude_deny_settings(
		"{\"hooks\":{\"PreToolUse\":[{\"matcher\":\"*\"}]},"
		"\"permissions\":{\"deny\":[\"Bash\",\"Bash(rm:*)\"]}}",
		AI_CLAUDE_CONFINE_DENY, &error);
	g_assert_no_error(error);
	for (i = 0; AI_CLAUDE_CONFINE_DENY[i] != NULL; i++)
		g_assert_true(deny_has(merged, AI_CLAUDE_CONFINE_DENY[i]));
	g_assert_true(deny_has(merged, "Bash(rm:*)"));
	/* The caller's hook -- a host's policy hook -- survives the merge. */
	g_assert_nonnull(strstr(merged, "PreToolUse"));
	/* Bash was already there: not doubled. */
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonArray *deny;

		g_assert_true(json_parser_load_from_data(parser, merged, -1, NULL));
		deny = json_object_get_array_member(json_object_get_object_member(
			json_node_get_object(json_parser_get_root(parser)), "permissions"),
			"deny");
		g_assert_cmpuint(json_array_get_length(deny), ==,
		                 g_strv_length((gchar **)AI_CLAUDE_CONFINE_DENY) + 1);
	}
}

/* ---- claude-code ----------------------------------------------------- */

static void
test_claude_code(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	const gchar *caller = "{\"env\":{\"X\":\"1\"}}";
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *workspace_mcp = g_build_filename(dir, ".mcp.json", NULL);
	g_auto(GStrv) on = NULL;
	g_auto(GStrv) off = NULL;
	g_auto(GStrv) only = NULL;
	const gchar *settings;
	const gchar *disallowed;

	g_assert_true(g_file_set_contents(workspace_mcp, "{\"mcpServers\":{}}", -1, NULL));
	g_object_set(client, "skip-permissions", TRUE, "settings", caller,
	             "tools", "Bash,Read", "disallowed-tools", "Foo",
	             "mcp-config-path", "/session-mcp.json", NULL);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);

	/* Off: the caller's tools, settings and MCP config, as before. */
	off = build_argv(AI_CLI_CLIENT(client));
	g_assert_true(list_has(off, "--tools", "Bash"));
	g_assert_cmpstr(argv_value(off, "--settings"), ==, caller);
	g_assert_cmpint(argv_index(off, "--strict-mcp-config"), <, 0);
	g_assert_cmpuint(argv_count(off, "--mcp-config"), ==, 1);

	/* On. */
	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));

	/* The built-ins are ours, the caller's Bash is not handed back. */
	g_assert_cmpuint(argv_count(on, "--tools"), ==, 1);
	g_assert_cmpstr(argv_value(on, "--tools"), ==, AI_CLAUDE_CONFINE_TOOLS);
	g_assert_false(list_has(on, "--tools", "Bash"));
	g_assert_false(list_has(on, "--tools", "Read"));

	/* The caller's disallowed list and ours. */
	disallowed = argv_value(on, "--disallowedTools");
	g_assert_nonnull(disallowed);
	g_assert_true(list_has(on, "--disallowedTools", "Foo"));
	g_assert_true(list_has(on, "--disallowedTools", "Bash"));
	g_assert_true(list_has(on, "--disallowedTools", "Read"));
	g_assert_true(list_has(on, "--disallowedTools", "Write"));
	g_assert_true(list_has(on, "--disallowedTools", "Edit"));
	g_assert_true(list_has(on, "--disallowedTools", "WebFetch"));
	g_assert_true(list_has(on, "--disallowedTools", "Task"));

	/* Only the session's own servers: the agent writes the workspace's
	 * .mcp.json from its computer, and claude would run it here. */
	g_assert_cmpuint(argv_count(on, "--strict-mcp-config"), ==, 1);
	g_assert_cmpuint(argv_count(on, "--mcp-config"), ==, 1);
	g_assert_false(argv_has_pair(on, "--mcp-config", workspace_mcp));
	g_assert_true(argv_has_pair(on, "--mcp-config", "/session-mcp.json"));
	g_assert_cmpstr(argv_value(on, "--setting-sources"), ==, "user");

	/* The permission mode stays: MCP calls must not wait on a prompt. */
	g_assert_cmpint(argv_index(on, "--dangerously-skip-permissions"), >=, 0);

	/* The deny rules ride the caller's settings, in one --settings. */
	g_assert_cmpuint(argv_count(on, "--settings"), ==, 1);
	settings = argv_value(on, "--settings");
	g_assert_true(deny_has(settings, "Bash"));
	g_assert_true(deny_has(settings, "Read"));
	g_assert_true(deny_has(settings, "Write"));
	g_assert_nonnull(strstr(settings, "\"X\""));

	/* The host's one file, named beside the session's. */
	ai_cli_client_set_exclusive_mcp_config(AI_CLI_CLIENT(client), "/only.json");
	only = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(only, "--strict-mcp-config"), ==, 1);
	g_assert_cmpuint(argv_count(only, "--mcp-config"), ==, 2);
	g_assert_false(argv_has_pair(only, "--mcp-config", workspace_mcp));
	g_assert_true(argv_has_pair(only, "--mcp-config", "/only.json"));
	g_assert_true(argv_has_pair(only, "--mcp-config", "/session-mcp.json"));

	remove_dir(dir);
}

/* The strict-mcp-config property does not double the flag when confined. */
static void
test_claude_code_strict_once(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) on = NULL;

	g_object_set(client, "strict-mcp-config", TRUE, NULL);
	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(on, "--strict-mcp-config"), ==, 1);
}

/*
 * What the caller asked of --setting-sources, less the two that are files
 * in the working directory.  An empty value is emitted, not left out:
 * without the flag claude loads every source.
 */
static void
test_claude_code_setting_sources(void)
{
	static const struct {
		const gchar *wanted;
		const gchar *confined;
	} table[] = {
		{ NULL,                 "user" },
		{ "user",               "user" },
		{ "project, user,local", "user" },
		{ "project,local",      "" },
		{ "project",            "" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(table); i++)
	{
		g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
		g_auto(GStrv) off = NULL;
		g_auto(GStrv) on = NULL;

		g_object_set(client, "setting-sources", table[i].wanted, NULL);
		off = build_argv(AI_CLI_CLIENT(client));
		g_assert_cmpstr(argv_value(off, "--setting-sources"), ==, table[i].wanted);
		ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
		on = build_argv(AI_CLI_CLIENT(client));
		g_assert_cmpuint(argv_count(on, "--setting-sources"), ==, 1);
		g_assert_cmpstr(argv_value(on, "--setting-sources"), ==, table[i].confined);
	}
}

/*
 * The host's policy hook is a settings file of its own (--settings), not
 * one of the sources confinement drops: hook and deny rules both arrive.
 */
static void
test_claude_code_host_settings(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *path = g_build_filename(dir, "claude-settings.json", NULL);
	g_auto(GStrv) on = NULL;

	g_assert_true(g_file_set_contents(path,
		"{\"hooks\":{\"PreToolUse\":[{\"matcher\":\"*\",\"hooks\":[{\"type\":"
		"\"command\",\"command\":\"host-policy-hook\"}]}]},"
		"\"permissions\":{\"deny\":[\"Skill\"]}}", -1, NULL));
	g_object_set(client, "settings", path, NULL);
	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
	ai_cli_client_set_exclusive_mcp_config(AI_CLI_CLIENT(client), "/only.json");
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(on, "--settings"), ==, 1);
	g_assert_nonnull(strstr(argv_value(on, "--settings"), "host-policy-hook"));
	g_assert_true(deny_has(argv_value(on, "--settings"), "Skill"));
	g_assert_true(deny_has(argv_value(on, "--settings"), "Bash"));
	remove_dir(dir);
}

/* Not confined, the exclusive file is still the only one, and the
 * workspace's settings are left as they were. */
static void
test_exclusive_unconfined(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;
	g_autoptr(GPtrArray) tmux = NULL;

	g_object_set(client, "exclusive-mcp-config", "/only.json",
	             "strict-mcp-config", TRUE, NULL);
	argv = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(argv, "--strict-mcp-config"), ==, 1);
	g_assert_cmpuint(argv_count(argv, "--mcp-config"), ==, 1);
	g_assert_cmpstr(argv_value(argv, "--mcp-config"), ==, "/only.json");
	g_assert_cmpint(argv_index(argv, "--setting-sources"), <, 0);
	g_assert_cmpint(argv_index(argv, "--tools"), <, 0);

	tmux = ai_claude_tmux_client_build_session_argv_full(
		"tmux", "sock", "sess", "/ws", "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, NULL, NULL, FALSE, FALSE, "/only.json");
	g_assert_cmpuint(argv_count((gchar **)tmux->pdata, "--strict-mcp-config"), ==, 1);
	g_assert_cmpstr(argv_value((gchar **)tmux->pdata, "--mcp-config"), ==, "/only.json");
	g_assert_cmpint(argv_index((gchar **)tmux->pdata, "--setting-sources"), <, 0);
}

/* A relative path would be a file of the working directory: refused, by
 * every class, before anything runs.  An empty one is none. */
static void
test_exclusive_relative(void)
{
	GType types[] = {
		AI_TYPE_CLAUDE_CODE_CLIENT, AI_TYPE_CLAUDE_TMUX_CLIENT,
		AI_TYPE_OPENCODE_CLIENT, AI_TYPE_GROK_BUILD_CLIENT,
		AI_TYPE_CODEX_CLI_CLIENT,
	};
	const gchar *argv[] = { "/bin/true", NULL };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(types); i++)
	{
		g_autoptr(GObject) client = g_object_new(types[i], NULL);
		g_autoptr(GSubprocess) process = NULL;
		g_autoptr(GError) error = NULL;

		ai_cli_client_set_exclusive_mcp_config(AI_CLI_CLIENT(client), ".mcp.json");
		process = ai_cli_client_spawn(AI_CLI_CLIENT(client), argv,
		                              G_SUBPROCESS_FLAGS_NONE, &error);
		g_assert_null(process);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_assert_nonnull(strstr(error->message, "absolute"));
		ai_cli_client_set_exclusive_mcp_config(AI_CLI_CLIENT(client), "");
		g_assert_null(ai_cli_client_get_exclusive_mcp_config(AI_CLI_CLIENT(client)));
	}
}

/* tools-disabled is stricter and wins: no MCP, no permission flags. */
static void
test_claude_code_tools_disabled_wins(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client, "skip-permissions", TRUE,
	             "mcp-config-path", "/session-mcp.json", NULL);
	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	argv = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpstr(argv_value(argv, "--tools"), ==, "");
	g_assert_cmpint(argv_index(argv, "--mcp-config"), <, 0);
	g_assert_cmpint(argv_index(argv, "--dangerously-skip-permissions"), <, 0);
	g_assert_cmpint(argv_index(argv, "--disallowedTools"), <, 0);
}

/* ---- claude-tmux ---------------------------------------------------- */

static void
test_claude_tmux_argv(void)
{
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *workspace_mcp = g_build_filename(dir, ".mcp.json", NULL);
	g_autoptr(GPtrArray) plain = NULL;
	g_autoptr(GPtrArray) on = NULL;
	g_autoptr(GPtrArray) both = NULL;
	gchar **argv;

	g_assert_true(g_file_set_contents(workspace_mcp, "{\"mcpServers\":{}}", -1, NULL));

	plain = ai_claude_tmux_client_build_session_argv_full(
		"tmux", "sock", "sess", dir, "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan", FALSE, FALSE, NULL);
	argv = (gchar **)plain->pdata;
	g_assert_cmpint(argv_index(argv, "--tools"), <, 0);
	g_assert_cmpint(argv_index(argv, "--strict-mcp-config"), <, 0);

	on = ai_claude_tmux_client_build_session_argv_full(
		"tmux", "sock", "sess", dir, "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan", FALSE, TRUE, "/only.json");
	argv = (gchar **)on->pdata;
	g_assert_cmpstr(argv_value(argv, "--tools"), ==, AI_CLAUDE_CONFINE_TOOLS);
	g_assert_cmpstr(argv_value(argv, "--disallowedTools"), ==,
	                AI_CLAUDE_CONFINE_DISALLOWED);
	g_assert_cmpuint(argv_count(argv, "--strict-mcp-config"), ==, 1);
	/* The host's file and the session's own, never the workspace's. */
	g_assert_false(argv_has_pair(argv, "--mcp-config", workspace_mcp));
	g_assert_true(argv_has_pair(argv, "--mcp-config", "/only.json"));
	g_assert_true(argv_has_pair(argv, "--mcp-config", "/mcp.json"));
	g_assert_cmpuint(argv_count(argv, "--mcp-config"), ==, 2);
	/* No project or local settings: the agent writes those files. */
	g_assert_cmpstr(argv_value(argv, "--setting-sources"), ==, "user");
	g_assert_cmpint(argv_index(argv, "--dangerously-skip-permissions"), >=, 0);
	g_assert_cmpstr(argv_value(argv, "--settings"), ==, "/s.json");

	/* Both set: tools off decides. */
	both = ai_claude_tmux_client_build_session_argv_full(
		"tmux", "sock", "sess", dir, "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan", TRUE, TRUE, "/only.json");
	argv = (gchar **)both->pdata;
	g_assert_cmpstr(argv_value(argv, "--tools"), ==, "");
	g_assert_cmpint(argv_index(argv, "--mcp-config"), <, 0);

	remove_dir(dir);
}

/* ---- grok-build ------------------------------------------------------ */

static void
test_grok_build(void)
{
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	g_auto(GStrv) off = NULL;
	g_auto(GStrv) on = NULL;
	g_auto(GStrv) both = NULL;

	g_object_set(client, "skip-permissions", TRUE, "tools", "bash,read_file",
	             "disallowed-tools", "Foo", NULL);

	off = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpstr(argv_value(off, "--tools"), ==, "bash,read_file");
	g_assert_cmpint(argv_index(off, "--no-subagents"), <, 0);

	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));
	/* One built-in, and the caller's bash is not handed back. */
	g_assert_cmpuint(argv_count(on, "--tools"), ==, 1);
	g_assert_cmpstr(argv_value(on, "--tools"), ==, "todo_write");
	/* The MCP gateways must not be removed, or the host's tools go too. */
	g_assert_cmpint(argv_index(on, "--disallowed-tools"), <, 0);
	/* The deny rules, path-scoped where an unscoped one blocks search. */
	g_assert_true(argv_has_pair(on, "--deny", "Bash"));
	g_assert_true(argv_has_pair(on, "--deny", "Read(/**)"));
	g_assert_true(argv_has_pair(on, "--deny", "Edit(/**)"));
	g_assert_true(argv_has_pair(on, "--deny", "Grep(/**)"));
	g_assert_true(argv_has_pair(on, "--deny", "WebFetch"));
	g_assert_false(argv_has_pair(on, "--deny", "Read"));
	g_assert_true(argv_has_pair(on, "--deny", "Foo"));
	g_assert_cmpuint(argv_count(on, "--no-subagents"), ==, 1);
	/* bypassPermissions stays: deny rules hold under it. */
	g_assert_true(argv_has_pair(on, "--permission-mode", "bypassPermissions"));

	/* Both set: tools off decides (every tool denied). */
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	both = build_argv(AI_CLI_CLIENT(client));
	g_assert_true(argv_has_pair(both, "--deny", "*"));
	g_assert_cmpint(argv_index(both, "--permission-mode"), <, 0);
}

/* ---- opencode -------------------------------------------------------- */

/*
 * agent_name_ok:
 * @name: an --agent value
 * @prefix: the expected prefix
 *
 * Returns: whether @name is @prefix followed by 32 hex digits
 */
static gboolean
agent_name_ok(const gchar *name, const gchar *prefix)
{
	const gchar *p;

	if (name == NULL || !g_str_has_prefix(name, prefix))
		return FALSE;
	p = name + strlen(prefix);
	if (strlen(p) != 32)
		return FALSE;
	for (; *p != '\0'; p++)
	{
		if (!g_ascii_isxdigit(*p))
			return FALSE;
	}
	return TRUE;
}

static void
test_opencode_argv(void)
{
	g_autoptr(AiOpenCodeClient) client = ai_opencode_client_new();
	g_auto(GStrv) on = NULL;

	g_object_set(client, "agent", "build", "skip-permissions", TRUE, NULL);
	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(on, "--agent"), ==, 1);
	g_assert_true(agent_name_ok(argv_value(on, "--agent"),
	                            AI_OPENCODE_CONFINED_AGENT_PREFIX));
	g_assert_cmpint(argv_index(on, "build"), <, 0);
	/* --auto stays, so MCP calls are approved; --pure keeps plugins out. */
	g_assert_cmpint(argv_index(on, "--auto"), >=, 0);
	g_assert_cmpuint(argv_count(on, "--pure"), ==, 1);
}

/*
 * A fake `opencode` that writes its environment beside itself, so the
 * spawn's variables can be read back.
 */
static gchar *
fake_run(AiOpenCodeClient *client, const gchar *exe, const gchar *out,
         const gchar * const *tail, GError **error)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GSubprocess) process = NULL;
	gchar *contents = NULL;
	guint i;

	g_remove(out);
	g_ptr_array_add(argv, (gpointer)exe);
	for (i = 0; tail[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)tail[i]);
	g_ptr_array_add(argv, NULL);
	process = ai_cli_client_spawn(AI_CLI_CLIENT(client),
	                              (const gchar * const *)argv->pdata,
	                              G_SUBPROCESS_FLAGS_NONE, error);
	if (process == NULL)
		return NULL;
	g_assert_true(g_subprocess_wait(process, NULL, NULL));
	g_assert_true(g_file_get_contents(out, &contents, NULL, NULL));
	return contents;
}

static gchar *
env_value(const gchar *env, const gchar *name)
{
	g_auto(GStrv) lines = g_strsplit(env, "\n", -1);
	g_autofree gchar *prefix = g_strconcat(name, "=", NULL);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		if (g_str_has_prefix(lines[i], prefix))
			return g_strdup(lines[i] + strlen(prefix));
	}
	return NULL;
}

static void
test_opencode_spawn(void)
{
	g_autoptr(AiOpenCodeClient) client = ai_opencode_client_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonParser) perm_parser = json_parser_new();
	g_autofree gchar *dir = make_dir();
	g_autofree gchar *exe = g_build_filename(dir, "opencode", NULL);
	g_autofree gchar *out = g_build_filename(dir, "env.out", NULL);
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *env = NULL;
	g_autofree gchar *content = NULL;
	g_autofree gchar *permission = NULL;
	g_autofree gchar *project = NULL;
	const gchar *agent_name;
	const gchar *denied[] = { "bash", "edit", "read", "glob", "grep",
	                          "webfetch", "external_directory", NULL };
	const gchar *off_tools[] = { "bash", "edit", "write", "read", "glob",
	                             "grep", "webfetch", NULL };
	JsonObject *root;
	JsonObject *agent;
	JsonObject *perm;
	guint i;

	g_assert_true(g_file_set_contents(exe,
		"#!/bin/sh\nenv > \"$(dirname \"$0\")/env.out\"\n", -1, NULL));
	g_assert_cmpint(g_chmod(exe, 0700), ==, 0);
	g_object_set(client, "skip-permissions", TRUE, NULL);
	ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);

	argv = build_argv(AI_CLI_CLIENT(client));
	agent_name = argv_value(argv, "--agent");
	env = fake_run(client, exe, out, (const gchar * const *)argv + 1, &error);
	g_assert_no_error(error);

	/* The confined agent is defined, with lists rather than "*". */
	content = env_value(env, "OPENCODE_CONFIG_CONTENT");
	g_assert_nonnull(content);
	g_assert_true(json_parser_load_from_data(parser, content, -1, NULL));
	root = json_node_get_object(json_parser_get_root(parser));
	agent = json_object_get_object_member(
		json_object_get_object_member(root, "agent"), agent_name);
	g_assert_nonnull(agent);
	for (i = 0; off_tools[i] != NULL; i++)
	{
		g_assert_false(json_object_get_boolean_member(
			json_object_get_object_member(agent, "tools"), off_tools[i]));
		g_assert_false(json_object_get_boolean_member(
			json_object_get_object_member(root, "tools"), off_tools[i]));
	}
	for (i = 0; denied[i] != NULL; i++)
		g_assert_cmpstr(json_object_get_string_member(
			json_object_get_object_member(agent, "permission"), denied[i]),
			==, "deny");
	/* MCP tools are left alone: no wildcard anywhere. */
	g_assert_false(json_object_has_member(
		json_object_get_object_member(agent, "tools"), "*"));
	g_assert_false(json_object_has_member(
		json_object_get_object_member(agent, "permission"), "*"));

	permission = env_value(env, "OPENCODE_PERMISSION");
	g_assert_nonnull(permission);
	g_assert_true(json_parser_load_from_data(perm_parser, permission, -1, NULL));
	perm = json_node_get_object(json_parser_get_root(perm_parser));
	g_assert_cmpstr(json_object_get_string_member(perm, "bash"), ==, "deny");
	g_assert_false(json_object_has_member(perm, "*"));
	project = env_value(env, "OPENCODE_DISABLE_PROJECT_CONFIG");
	g_assert_cmpstr(project, ==, "1");

	/* A run without our agent is refused. */
	{
		const gchar *tail[] = { "run", "--agent", "build", NULL };
		g_autofree gchar *refused = fake_run(client, exe, out, tail, &error);

		g_assert_null(refused);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_clear_error(&error);
	}

	/* --attach is refused: a running server never reads this config. */
	g_object_set(client, "attach", "http://127.0.0.1:1", NULL);
	{
		g_autofree gchar *refused = fake_run(client, exe, out,
			(const gchar * const *)argv + 1, &error);

		g_assert_null(refused);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_clear_error(&error);
	}

	remove_dir(dir);
}

/*
 * run_env:
 * @client: the client to launch
 * @dir: a directory for the fake CLI
 * @script: what the fake CLI does; $OUT is the file read back
 * @tail: its arguments, from argv[1]
 *
 * Returns: (transfer full): what the script wrote to $OUT
 */
static gchar *
run_env(AiCliClient *client, const gchar *dir, const gchar *script,
        const gchar * const *tail)
{
	g_autofree gchar *exe = g_build_filename(dir, "fake-cli", NULL);
	g_autofree gchar *out = g_build_filename(dir, "fake.out", NULL);
	g_autofree gchar *text = g_strdup_printf("#!/bin/sh\nOUT='%s'\n%s\n", out, script);
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	gchar *contents = NULL;
	guint i;

	g_assert_true(g_file_set_contents(exe, text, -1, NULL));
	g_assert_cmpint(g_chmod(exe, 0700), ==, 0);
	g_ptr_array_add(argv, exe);
	for (i = 0; tail != NULL && tail[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)tail[i]);
	g_ptr_array_add(argv, NULL);
	process = ai_cli_client_spawn(client, (const gchar * const *)argv->pdata,
	                              G_SUBPROCESS_FLAGS_NONE, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_wait(process, NULL, NULL));
	g_assert_true(g_file_get_contents(out, &contents, NULL, NULL));
	g_remove(exe);
	g_remove(out);
	return contents;
}

static void
write_in(const gchar *dir, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/*
 * grok reads its home, the user's Claude and Cursor files and the folder
 * it runs in.  Isolated, it is started on a home with none of the user's
 * servers and no trusted folder, with the endpoint's servers in it.
 */
static void
test_grok_isolated(void)
{
	static const gchar script[] =
		"{ cat \"$GROK_HOME/config.toml\"; ls \"$GROK_HOME\"; "
		"echo \"trust=$GROK_FOLDER_TRUST claude=$GROK_CLAUDE_MCPS_ENABLED "
		"cursor=$GROK_CURSOR_MCPS_ENABLED\"; } > \"$OUT\"";
	g_autofree gchar *home = make_dir();
	g_autofree gchar *other = make_dir();
	g_autofree gchar *work = make_dir();
	g_autofree gchar *fragment = g_build_filename(work, "ours.toml", NULL);
	g_autoptr(AiGrokBuildClient) grok = ai_grok_build_client_new();
	AiCliClient *client = AI_CLI_CLIENT(grok);
	g_autoptr(AiAgentEndpoint) endpoint = NULL;
	g_autoptr(GError) error = NULL;
	guint round;

	write_in(home, "config.toml",
		"[models]\ndefault = \"m1\"\n[mcp_servers.theirs]\ncommand = \"/bin/x\"\n"
		"[folder_trust]\nenabled = false\n[ui]\ntheme = \"auto\"\n");
	write_in(home, "trusted_folders.toml", "[folders.\"/\"]\ntrusted = true\n");
	write_in(home, "auth.json", "{}");
	write_in(other, "config.toml", "[mcp_servers.second]\ncommand = \"/bin/y\"\n");
	write_in(work, "ours.toml", "[mcp_servers.ours]\ncommand = \"/bin/ours\"\n");
	ai_cli_client_set_env(client, "GROK_HOME", home);

	/* Plain: the user's home as it is, no switch set. */
	{
		g_autofree gchar *seen = run_env(client, work, script, NULL);

		g_assert_nonnull(strstr(seen, "theirs"));
		g_assert_nonnull(strstr(seen, "trust= claude= cursor=\n"));
	}

	for (round = 0; round < 2; round++)
	{
		g_autofree gchar *none = NULL;
		g_autofree gchar *with = NULL;

		/* Confined, then given an exclusive file: the same isolation. */
		ai_cli_client_set_confine_tools(client, round == 0);
		ai_cli_client_set_exclusive_mcp_config(client,
			round == 0 ? NULL : "/only.json");
		g_assert_true(ai_tool_endpoint_consumer_clear(
			AI_TOOL_ENDPOINT_CONSUMER(client), &error));

		/* No endpoint at all still gets the isolated home. */
		none = run_env(client, work, script, NULL);
		g_assert_null(strstr(none, "mcp_servers"));
		g_assert_null(strstr(none, "folder_trust"));
		g_assert_null(strstr(none, "trusted_folders"));
		g_assert_nonnull(strstr(none, "default = \"m1\""));
		g_assert_nonnull(strstr(none, "theme = \"auto\""));
		g_assert_nonnull(strstr(none, "auth.json"));
		g_assert_nonnull(strstr(none, "trust=1 claude=0 cursor=0\n"));

		g_clear_pointer(&endpoint, ai_agent_endpoint_free);
		endpoint = ai_agent_endpoint_new(AI_ENDPOINT_KIND_MCP_CONFIG_GROK, fragment);
		g_assert_true(ai_tool_endpoint_consumer_apply(
			AI_TOOL_ENDPOINT_CONSUMER(client), endpoint, &error));
		g_assert_no_error(error);
		with = run_env(client, work, script, NULL);
		g_assert_nonnull(strstr(with, "[mcp_servers.ours]"));
		g_assert_null(strstr(with, "theirs"));
	}

	/* The switch is set after the endpoint was applied, and the account
	 * after that: the launch is what decides, not the order. */
	ai_cli_client_set_exclusive_mcp_config(client, NULL);
	{
		g_autofree gchar *off = run_env(client, work, script, NULL);

		g_assert_nonnull(strstr(off, "theirs"));
		g_assert_nonnull(strstr(off, "[mcp_servers.ours]"));
	}
	ai_cli_client_set_confine_tools(client, TRUE);
	ai_cli_client_set_env(client, "GROK_HOME", other);
	{
		g_autofree gchar *moved = run_env(client, work, script, NULL);

		g_assert_null(strstr(moved, "second"));
		g_assert_null(strstr(moved, "theirs"));
		g_assert_nonnull(strstr(moved, "[mcp_servers.ours]"));
	}

	/* A config whose servers cannot be found is not run with them. */
	write_in(other, "config.toml", "[mcp_servers.second\ncommand = 1\n");
	ai_cli_client_set_confine_tools(client, FALSE);
	ai_cli_client_set_confine_tools(client, TRUE);
	ai_cli_client_set_env(client, "GROK_HOME", other);
	{
		const gchar *argv[] = { "/bin/true", NULL };
		g_autoptr(GSubprocess) process = ai_cli_client_spawn(client, argv,
			G_SUBPROCESS_FLAGS_NONE, &error);

		g_assert_null(process);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	}
	g_clear_object(&grok);
	{
		g_autofree gchar *a = g_build_filename(home, "sessions", NULL);
		g_autofree gchar *b = g_build_filename(other, "sessions", NULL);

		g_rmdir(a);
		g_rmdir(b);
	}
	remove_dir(home);
	remove_dir(other);
	remove_dir(work);
}

/*
 * opencode merges its config files, so each of the user's servers is
 * switched off by name, and the endpoint's are not.
 */
static void
test_opencode_isolated(void)
{
	static const gchar script[] =
		"{ echo \"$OPENCODE_CONFIG_CONTENT\"; echo \"$OPENCODE_DISABLE_PROJECT_CONFIG\"; } > \"$OUT\"";
	const gchar *tail[] = { "run", NULL };
	g_autofree gchar *work = make_dir();
	g_autofree gchar *home = make_dir();
	g_autofree gchar *config = g_build_filename(home, "opencode", NULL);
	g_autofree gchar *endpoint_file = g_build_filename(work, "ours.json", NULL);
	g_autoptr(AiOpenCodeClient) opencode = ai_opencode_client_new();
	AiCliClient *client = AI_CLI_CLIENT(opencode);
	g_autoptr(AiAgentEndpoint) endpoint = NULL;
	guint round;

	g_assert_cmpint(g_mkdir(config, 0700), ==, 0);
	write_in(config, "opencode.jsonc",
		"{ // mine, \"not\": this\n \"mcp\": {\"theirs\": {\"type\": \"local\", "
		"\"command\": [\"x // y\",],}, \"both\": {\"type\":\"local\",\"command\":[\"x\"]},},\n"
		" /* } */ \"share\": \"manual\", }");
	write_in(work, "ours.json", "{\"mcp\":{\"both\":{\"type\":\"local\",\"command\":[\"o\"]}}}");
	ai_cli_client_set_env(client, "XDG_CONFIG_HOME", home);
	ai_cli_client_set_env(client, "HOME", home);
	endpoint = ai_agent_endpoint_new(AI_ENDPOINT_KIND_MCP_CONFIG_OPENCODE, endpoint_file);
	g_assert_true(ai_tool_endpoint_consumer_apply(
		AI_TOOL_ENDPOINT_CONSUMER(client), endpoint, NULL));

	for (round = 0; round < 3; round++)
	{
		g_auto(GStrv) argv = NULL;
		g_autofree gchar *seen = NULL;
		g_auto(GStrv) lines = NULL;

		ai_cli_client_set_confine_tools(client, round == 1);
		ai_cli_client_set_exclusive_mcp_config(client, round == 2 ? "/only.json" : NULL);
		argv = build_argv(client);
		seen = run_env(client, work, script,
		               round == 1 ? (const gchar * const *)argv + 1 : tail);
		lines = g_strsplit(seen, "\n", -1);
		if (round == 0)
		{
			g_assert_cmpstr(lines[0], ==, "");
			g_assert_cmpstr(lines[1], ==, "");
			continue;
		}
		g_assert_cmpstr(lines[1], ==, "1");
		g_assert_nonnull(strstr(lines[0], "\"mcp\":{\"theirs\":{\"enabled\":false}}"));
		g_assert_cmpint(strstr(lines[0], AI_OPENCODE_CONFINED_AGENT_PREFIX) != NULL,
		                ==, round == 1);
	}

	{
		g_autofree gchar *path = g_build_filename(config, "opencode.jsonc", NULL);

		g_remove(path);
	}
	remove_dir(config);
	remove_dir(home);
	remove_dir(work);
}

/*
 * codex merges a -c table over its files, so the user's servers go off by
 * name; the folder is untrusted, which keeps its .codex/config.toml out.
 */
static void
test_codex_exclusive(void)
{
	g_autofree gchar *home = make_dir();
	g_autofree gchar *work = make_dir();
	g_autofree gchar *grant = g_build_filename(work, "grant.conf", NULL);
	g_autofree gchar *untrusted = g_strdup_printf(
		"projects={\"%s\"={trust_level=\"untrusted\"}}", work);
	static const gchar servers[] =
		"mcp_servers={\"theirs\"={enabled=false},\"a \\\"b\"={enabled=false},"
		"\"both\"={enabled=true}}";
	const gchar *transports[] = { AI_CODEX_CLI_TRANSPORT_EXEC,
	                              AI_CODEX_CLI_TRANSPORT_APP_SERVER };
	g_autoptr(AiAgentEndpoint) endpoint = NULL;
	guint i;

	write_in(home, "config.toml",
		"[mcp_servers.theirs]\ncommand=\"x\"\n[mcp_servers.theirs.env]\nA=\"1\"\n"
		"[mcp_servers.'a \"b']\ncommand=\"x\"\n[mcp_servers.both]\ncommand=\"x\"\n");
	write_in(work, "grant.conf", "mcp_servers.both.command=\"/bin/ours\"\n");
	endpoint = ai_agent_endpoint_new(AI_ENDPOINT_KIND_MCP_CONFIG_CODEX, grant);

	for (i = 0; i < G_N_ELEMENTS(transports); i++)
	{
		g_autoptr(AiCodexCliClient) codex = ai_codex_cli_client_new();
		AiCliClient *client = AI_CLI_CLIENT(codex);
		g_auto(GStrv) off = NULL;
		g_auto(GStrv) on = NULL;

		ai_codex_cli_client_set_transport(codex, transports[i]);
		ai_cli_client_set_env(client, "CODEX_HOME", home);
		ai_cli_client_set_working_directory(client, work);
		g_assert_true(ai_tool_endpoint_consumer_apply(
			AI_TOOL_ENDPOINT_CONSUMER(client), endpoint, NULL));
		off = build_argv(client);
		g_assert_false(argv_has_pair(off, "-c", servers));
		g_assert_false(argv_has_pair(off, "-c", untrusted));
		ai_cli_client_set_exclusive_mcp_config(client, "/only.json");
		on = build_argv(client);
		g_assert_true(argv_has_pair(on, "-c", servers));
		g_assert_true(argv_has_pair(on, "-c", untrusted));
		/* The grant follows the switches, or they would undo it. */
		g_assert_cmpint(argv_index(on, "mcp_servers.both.command=\"/bin/ours\""), >,
		                argv_index(on, servers));
	}
	remove_dir(home);
	remove_dir(work);
}

/*
 * The servers to switch off are the ones in the config the child will
 * read.  With a base environment that is not where this process looks.
 */
static void
test_exclusive_follows_base_environ(void)
{
	g_autofree gchar *home = make_dir();
	g_autofree gchar *work = make_dir();
	g_autofree gchar *codex_home = g_build_filename(home, ".codex", NULL);
	g_autofree gchar *config = g_build_filename(home, ".config", NULL);
	g_autofree gchar *open_home = g_build_filename(config, "opencode", NULL);
	g_autofree gchar *home_var = g_strconcat("HOME=", home, NULL);
	g_autofree gchar *codex_var = g_strconcat("CODEX_HOME=", codex_home, NULL);
	const gchar *by_home[] = { "PATH=/usr/bin:/bin", home_var, NULL };
	const gchar *by_name[] = { "PATH=/usr/bin:/bin", codex_var, NULL };
	const gchar *tail[] = { "run", NULL };
	guint i;

	g_assert_cmpint(g_mkdir_with_parents(codex_home, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(open_home, 0700), ==, 0);
	write_in(codex_home, "config.toml", "[mcp_servers.theirs]\ncommand=\"x\"\n");
	write_in(open_home, "opencode.json",
		"{\"mcp\":{\"theirs\":{\"type\":\"local\",\"command\":[\"x\"]}}}");

	for (i = 0; i < 2; i++)
	{
		g_autoptr(AiCodexCliClient) codex = ai_codex_cli_client_new();
		AiCliClient *client = AI_CLI_CLIENT(codex);
		g_auto(GStrv) argv = NULL;

		g_assert_true(ai_cli_client_set_base_environ(client,
			i == 0 ? by_name : by_home, NULL));
		ai_cli_client_set_working_directory(client, work);
		ai_cli_client_set_exclusive_mcp_config(client, "/only.json");
		argv = build_argv(client);
		g_assert_true(argv_has_pair(argv, "-c",
			"mcp_servers={\"theirs\"={enabled=false}}"));
	}
	{
		g_autoptr(AiOpenCodeClient) opencode = ai_opencode_client_new();
		AiCliClient *client = AI_CLI_CLIENT(opencode);
		g_autofree gchar *seen = NULL;

		g_assert_true(ai_cli_client_set_base_environ(client, by_home, NULL));
		ai_cli_client_set_exclusive_mcp_config(client, "/only.json");
		seen = run_env(client, work,
			"echo \"$OPENCODE_CONFIG_CONTENT\" > \"$OUT\"", tail);
		g_assert_nonnull(strstr(seen, "\"theirs\":{\"enabled\":false}"));
	}
	remove_dir(open_home);
	remove_dir(config);
	remove_dir(codex_home);
	remove_dir(home);
	remove_dir(work);
}

/*
 * The overlay is of the home the child would have used.  This process's
 * would hand grok another account's login, and a base environment changed
 * after the overlay was made has to move it.
 */
static void
test_grok_overlay_follows_base_environ(void)
{
	static const gchar script[] = "cat \"$GROK_HOME/config.toml\" > \"$OUT\"";
	g_autofree gchar *work = make_dir();
	g_autofree gchar *first = make_dir();
	g_autofree gchar *user = make_dir();
	g_autofree gchar *second = g_build_filename(user, ".grok", NULL);
	g_autofree gchar *first_var = g_strconcat("GROK_HOME=", first, NULL);
	g_autofree gchar *user_var = g_strconcat("HOME=", user, NULL);
	const gchar *one[] = { "PATH=/usr/bin:/bin", first_var, NULL };
	const gchar *two[] = { "PATH=/usr/bin:/bin", user_var, NULL };
	g_autoptr(AiGrokBuildClient) grok = ai_grok_build_client_new();
	AiCliClient *client = AI_CLI_CLIENT(grok);
	g_autofree gchar *seen = NULL;
	g_autofree gchar *moved = NULL;
	g_autofree gchar *plain = NULL;

	g_assert_cmpint(g_mkdir(second, 0700), ==, 0);
	write_in(first, "config.toml", "[ui]\ntheme = \"first\"\n");
	write_in(second, "config.toml", "[ui]\ntheme = \"second\"\n");

	ai_cli_client_set_confine_tools(client, TRUE);
	g_assert_true(ai_cli_client_set_base_environ(client, one, NULL));
	seen = run_env(client, work, script, NULL);
	g_assert_nonnull(strstr(seen, "theme = \"first\""));

	g_assert_true(ai_cli_client_set_base_environ(client, two, NULL));
	moved = run_env(client, work, script, NULL);
	g_assert_nonnull(strstr(moved, "theme = \"second\""));
	g_assert_null(strstr(moved, "first"));

	/* Taking the overlay away leaves no GROK_HOME the caller never set. */
	ai_cli_client_set_confine_tools(client, FALSE);
	plain = run_env(client, work, "echo \"home=$GROK_HOME\" > \"$OUT\"", NULL);
	g_assert_cmpstr(plain, ==, "home=\n");
	g_assert_null(ai_cli_client_get_env(client, "GROK_HOME"));

	g_clear_object(&grok);
	{
		g_autofree gchar *a = g_build_filename(first, "sessions", NULL);
		g_autofree gchar *b = g_build_filename(second, "sessions", NULL);

		g_rmdir(a);
		g_rmdir(b);
	}
	remove_dir(second);
	remove_dir(first);
	remove_dir(user);
	remove_dir(work);
}

/* Table headers and keys, told from the same text in strings, arrays and
 * comments. */
static void
test_toml(void)
{
	static const gchar text[] =
		"top = 1 # [mcp_servers.no]\n"
		"mcp_servers.dotted.command = \"x\"\n"
		"list = [\n  \"[mcp_servers.no]\", # ]\n  [1, 2],\n]\n"
		"doc = \"\"\"\n[mcp_servers.no]\n\\\"\"\"\"\"\n"
		"raw = '''\n[mcp_servers.no]\n'''\n"
		"[ \"mcp_servers\" . 'a.b' ]\ncommand = \"x\"\nargs = [\n\"[keep]\",\n]\n"
		"[mcp_servers.a_b.env]\nK = 1\n"
		"[[keep]]\nmcp_servers = 2\n"
		"[mcp_servers_not]\nx = 3";
	const gchar *roots[] = { "mcp_servers", NULL };
	const gchar *bad[] = { "[mcp_servers.x\n", "a = \"open\n", "a = [1,\n",
	                       "just words\n", "a = ]\n", "= 1\n", NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) names = NULL;
	g_autoptr(GPtrArray) inlined = NULL;
	g_autoptr(GPtrArray) scalar = NULL;
	g_autofree gchar *kept = NULL;
	guint i;

	names = ai_config_toml_names(text, "mcp_servers", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(names->len, ==, 3);
	g_assert_cmpstr(g_ptr_array_index(names, 0), ==, "dotted");
	g_assert_cmpstr(g_ptr_array_index(names, 1), ==, "a.b");
	g_assert_cmpstr(g_ptr_array_index(names, 2), ==, "a_b");

	kept = ai_config_toml_drop(text, roots, &error);
	g_assert_no_error(error);
	g_assert_null(strstr(kept, "dotted"));
	g_assert_null(strstr(kept, "a.b"));
	g_assert_null(strstr(kept, "[keep]\","));
	g_assert_null(strstr(kept, "K = 1"));
	g_assert_nonnull(strstr(kept, "[1, 2],\n]\n"));
	g_assert_nonnull(strstr(kept, "[[keep]]\nmcp_servers = 2\n"));
	g_assert_nonnull(strstr(kept, "[mcp_servers_not]\nx = 3"));
	g_assert_nonnull(strstr(kept, "raw = '''\n[mcp_servers.no]\n'''\n"));

	inlined = ai_config_toml_names(
		"mcp_servers = { one = { command = \"},\" }, \"t w\".command = \"x\" }\n",
		"mcp_servers", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(inlined->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(inlined, 0), ==, "one");
	g_assert_cmpstr(g_ptr_array_index(inlined, 1), ==, "t w");

	for (i = 0; bad[i] != NULL; i++)
	{
		g_test_message("%s", bad[i]);
		g_assert_null(ai_config_toml_drop(bad[i], roots, &error));
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_clear_error(&error);
	}
	scalar = ai_config_toml_names("mcp_servers = 3\n", "mcp_servers", &error);
	g_assert_null(scalar);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

int
main(int argc, char **argv)
{
	/* A parent whose own config home must not be the one that is read. */
	g_setenv("XDG_CONFIG_HOME", "/nonexistent/parent-config", TRUE);
	g_setenv("CODEX_HOME", "/nonexistent/parent-codex", TRUE);
	g_setenv("GROK_HOME", "/nonexistent/parent-grok", TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/cli-confine-tools/can-confine", test_can_confine_tools);
	g_test_add_func("/cli-confine-tools/property", test_property);
	g_test_add_func("/cli-confine-tools/refused", test_refused);
	g_test_add_func("/cli-confine-tools/refused-only-when-set",
	                test_refused_only_when_set);
	g_test_add_func("/cli-confine-tools/claude/settings",
	                test_claude_confine_settings);
	g_test_add_func("/cli-confine-tools/claude-code/argv", test_claude_code);
	g_test_add_func("/cli-confine-tools/claude-code/strict-once",
	                test_claude_code_strict_once);
	g_test_add_func("/cli-confine-tools/claude-code/tools-disabled-wins",
	                test_claude_code_tools_disabled_wins);
	g_test_add_func("/cli-confine-tools/claude-tmux/argv", test_claude_tmux_argv);
	g_test_add_func("/cli-confine-tools/grok-build/argv", test_grok_build);
	g_test_add_func("/cli-confine-tools/opencode/argv", test_opencode_argv);
	g_test_add_func("/cli-confine-tools/opencode/spawn", test_opencode_spawn);

	g_test_add_func("/cli-confine-tools/claude-code/setting-sources",
	                test_claude_code_setting_sources);
	g_test_add_func("/cli-confine-tools/claude-code/host-settings",
	                test_claude_code_host_settings);
	g_test_add_func("/cli-confine-tools/exclusive/unconfined",
	                test_exclusive_unconfined);
	g_test_add_func("/cli-confine-tools/exclusive/relative",
	                test_exclusive_relative);
	g_test_add_func("/cli-confine-tools/grok-build/isolated", test_grok_isolated);
	g_test_add_func("/cli-confine-tools/opencode/isolated", test_opencode_isolated);
	g_test_add_func("/cli-confine-tools/codex/exclusive", test_codex_exclusive);
	g_test_add_func("/cli-confine-tools/exclusive/base-environ",
	                test_exclusive_follows_base_environ);
	g_test_add_func("/cli-confine-tools/grok-build/overlay-base-environ",
	                test_grok_overlay_follows_base_environ);
	g_test_add_func("/cli-confine-tools/toml", test_toml);

	return g_test_run();
}
