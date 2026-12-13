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
	g_auto(GStrv) missing = NULL;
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

	/* Only the workspace's servers and the session's own. */
	g_assert_cmpuint(argv_count(on, "--strict-mcp-config"), ==, 1);
	g_assert_cmpuint(argv_count(on, "--mcp-config"), ==, 2);
	g_assert_true(argv_has_pair(on, "--mcp-config", workspace_mcp));
	g_assert_true(argv_has_pair(on, "--mcp-config", "/session-mcp.json"));

	/* The permission mode stays: MCP calls must not wait on a prompt. */
	g_assert_cmpint(argv_index(on, "--dangerously-skip-permissions"), >=, 0);

	/* The deny rules ride the caller's settings, in one --settings. */
	g_assert_cmpuint(argv_count(on, "--settings"), ==, 1);
	settings = argv_value(on, "--settings");
	g_assert_true(deny_has(settings, "Bash"));
	g_assert_true(deny_has(settings, "Read"));
	g_assert_true(deny_has(settings, "Write"));
	g_assert_nonnull(strstr(settings, "\"X\""));

	/* No workspace file: only the session's config, still strict. */
	g_remove(workspace_mcp);
	missing = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(missing, "--strict-mcp-config"), ==, 1);
	g_assert_cmpuint(argv_count(missing, "--mcp-config"), ==, 1);
	g_assert_true(argv_has_pair(missing, "--mcp-config", "/session-mcp.json"));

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
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan", FALSE, FALSE);
	argv = (gchar **)plain->pdata;
	g_assert_cmpint(argv_index(argv, "--tools"), <, 0);
	g_assert_cmpint(argv_index(argv, "--strict-mcp-config"), <, 0);

	on = ai_claude_tmux_client_build_session_argv_full(
		"tmux", "sock", "sess", dir, "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan", FALSE, TRUE);
	argv = (gchar **)on->pdata;
	g_assert_cmpstr(argv_value(argv, "--tools"), ==, AI_CLAUDE_CONFINE_TOOLS);
	g_assert_cmpstr(argv_value(argv, "--disallowedTools"), ==,
	                AI_CLAUDE_CONFINE_DISALLOWED);
	g_assert_cmpuint(argv_count(argv, "--strict-mcp-config"), ==, 1);
	g_assert_true(argv_has_pair(argv, "--mcp-config", workspace_mcp));
	g_assert_true(argv_has_pair(argv, "--mcp-config", "/mcp.json"));
	g_assert_cmpint(argv_index(argv, "--dangerously-skip-permissions"), >=, 0);
	g_assert_cmpstr(argv_value(argv, "--settings"), ==, "/s.json");

	/* Both set: tools off decides. */
	both = ai_claude_tmux_client_build_session_argv_full(
		"tmux", "sock", "sess", dir, "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan", TRUE, TRUE);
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

int
main(int argc, char **argv)
{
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

	return g_test_run();
}
