/*
 * test-cli-tools-off.c - #AiCliClient:tools-disabled for every CLI agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A host that feeds untrusted text (chat messages) to a CLI agent sets
 * tools-disabled and offers only the agents for which
 * ai_cli_client_can_disable_tools() is TRUE.  These tests pin, without a
 * network or a real CLI:
 *
 *   - which classes can disable tools;
 *   - for each that can, the exact tools-off argv, settings and
 *     environment, and that nothing changes when tools-disabled is off;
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
	deny = json_object_get_array_member(permissions, "deny");
	for (i = 0; i < json_array_get_length(deny); i++)
	{
		if (g_strcmp0(json_array_get_string_element(deny, i), rule) == 0)
			return TRUE;
	}
	return FALSE;
}

/* ---- which classes can --------------------------------------------- */

static void
test_can_disable_tools(void)
{
	struct {
		GType    type;
		gboolean can;
	} table[] = {
		{ AI_TYPE_CLAUDE_CODE_CLIENT, TRUE },
		{ AI_TYPE_CLAUDE_TMUX_CLIENT, TRUE },
		{ AI_TYPE_OPENCODE_CLIENT,    TRUE },
		{ AI_TYPE_GROK_BUILD_CLIENT,  TRUE },
		{ AI_TYPE_CODEX_CLI_CLIENT,   TRUE },
		{ AI_TYPE_CURSOR_CLIENT,      FALSE },
		{ AI_TYPE_ANTIGRAVITY_CLIENT, TRUE },
		{ AI_TYPE_ACP_CLIENT,         FALSE },
		{ AI_TYPE_PI_CLIENT,          TRUE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(table); i++)
	{
		g_autoptr(GObject) client = g_object_new(table[i].type, NULL);

		g_test_message("%s", g_type_name(table[i].type));
		g_assert_cmpint(ai_cli_client_can_disable_tools(AI_CLI_CLIENT(client)), ==,
		                table[i].can);
	}
}

/* ---- the classes that cannot are refused ---------------------------- */

static void
test_refused(void)
{
	GType types[] = {
		AI_TYPE_CURSOR_CLIENT,
		AI_TYPE_ACP_CLIENT,
	};
	const gchar *argv[] = { "/bin/true", NULL };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(types); i++)
	{
		g_autoptr(GObject) client = g_object_new(types[i], NULL);
		g_autoptr(GSubprocess) process = NULL;
		g_autoptr(GError) error = NULL;

		g_test_message("%s", g_type_name(types[i]));
		ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
		process = ai_cli_client_spawn(AI_CLI_CLIENT(client), argv,
		                              G_SUBPROCESS_FLAGS_NONE, &error);
		g_assert_null(process);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_assert_nonnull(strstr(error->message, "tools turned off"));
	}
}

/* ---- claude: the settings merge ------------------------------------- */

static void
test_claude_no_tools_settings(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *empty = NULL;
	g_autofree gchar *merged = NULL;
	g_autofree gchar *from_file = NULL;
	g_autofree gchar *bad = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *root;
	JsonArray *deny;
	guint i;

	/* Nothing to start from: every rule. */
	empty = ai_claude_no_tools_settings(NULL, &error);
	g_assert_no_error(error);
	for (i = 0; AI_CLAUDE_NO_TOOLS_DENY[i] != NULL; i++)
		g_assert_true(deny_has(empty, AI_CLAUDE_NO_TOOLS_DENY[i]));
	g_assert_true(deny_has(empty, "Read"));

	/* The caller's settings survive; a rule already there is not doubled. */
	merged = ai_claude_no_tools_settings(
		"{\"env\":{\"X\":\"1\"},\"permissions\":{\"allow\":[\"Read\"],\"deny\":[\"Read\",\"Bash(rm:*)\"]}}",
		&error);
	g_assert_no_error(error);
	g_assert_true(json_parser_load_from_data(parser, merged, -1, NULL));
	root = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(root, "env"), "X"), ==, "1");
	deny = json_object_get_array_member(
		json_object_get_object_member(root, "permissions"), "deny");
	g_assert_cmpuint(json_array_get_length(deny), ==,
	                 g_strv_length((gchar **)AI_CLAUDE_NO_TOOLS_DENY) + 1);
	g_assert_true(deny_has(merged, "Bash(rm:*)"));
	g_assert_true(deny_has(merged, "WebFetch"));

	/* A path is read. */
	dir = g_dir_make_tmp("ai-tools-off-XXXXXX", &error);
	g_assert_no_error(error);
	path = g_build_filename(dir, "settings.json", NULL);
	g_assert_true(g_file_set_contents(path, "{\"model\":\"m\"}", -1, NULL));
	from_file = ai_claude_no_tools_settings(path, &error);
	g_assert_no_error(error);
	g_assert_true(deny_has(from_file, "Read"));
	g_assert_nonnull(strstr(from_file, "\"model\""));
	g_remove(path);
	g_rmdir(dir);

	/* A deny that is not a list is refused, not overwritten. */
	bad = ai_claude_no_tools_settings("{\"permissions\":{\"deny\":\"Read\"}}", &error);
	g_assert_null(bad);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

/* ---- claude-code ----------------------------------------------------- */

static void
test_claude_code(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	const gchar *caller = "{\"env\":{\"X\":\"1\"}}";
	g_auto(GStrv) on = NULL;
	g_auto(GStrv) off = NULL;
	const gchar *settings;

	g_object_set(client, "skip-permissions", TRUE, "settings", caller, NULL);

	/* Off: the caller's settings verbatim and no tools-off flag. */
	off = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpint(argv_index(off, "--tools"), <, 0);
	g_assert_cmpint(argv_index(off, "--disable-slash-commands"), <, 0);
	g_assert_cmpstr(argv_value(off, "--settings"), ==, caller);
	g_assert_cmpint(argv_index(off, "--dangerously-skip-permissions"), >=, 0);

	/* On. */
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpstr(argv_value(on, "--tools"), ==, "");
	g_assert_cmpint(argv_index(on, "--strict-mcp-config"), >=, 0);
	g_assert_cmpuint(argv_count(on, "--disable-slash-commands"), ==, 1);
	g_assert_cmpint(argv_index(on, "--dangerously-skip-permissions"), <, 0);
	g_assert_cmpint(argv_index(on, "--mcp-config"), <, 0);
	g_assert_cmpuint(argv_count(on, "--settings"), ==, 1);
	settings = argv_value(on, "--settings");
	g_assert_true(deny_has(settings, "Read"));
	g_assert_true(deny_has(settings, "Bash"));
	g_assert_nonnull(strstr(settings, "\"X\""));
}

/* ---- claude-tmux ---------------------------------------------------- */

static void
test_claude_tmux_argv(void)
{
	g_autoptr(GPtrArray) plain = NULL;
	g_autoptr(GPtrArray) full_off = NULL;
	g_autoptr(GPtrArray) on = NULL;
	gchar **argv;
	guint i;

	plain = ai_claude_tmux_client_build_session_argv(
		"tmux", "sock", "sess", "/w", "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan");
	full_off = ai_claude_tmux_client_build_session_argv_full(
		"tmux", "sock", "sess", "/w", "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan", FALSE, FALSE, NULL);

	/* tools-disabled FALSE builds exactly what it always did. */
	g_assert_cmpuint(plain->len, ==, full_off->len);
	for (i = 0; i < plain->len; i++)
		g_assert_cmpstr(g_ptr_array_index(plain, i), ==, g_ptr_array_index(full_off, i));
	g_assert_cmpint(argv_index((gchar **)plain->pdata, "--dangerously-skip-permissions"), >=, 0);
	g_assert_cmpint(argv_index((gchar **)plain->pdata, "--tools"), <, 0);

	/* TRUE: the tools-off flags, and nothing that grants a tool. */
	on = ai_claude_tmux_client_build_session_argv_full(
		"tmux", "sock", "sess", "/w", "/usr/bin/claude", FALSE, "sid",
		"/s.json", "sonnet", NULL, TRUE, "/mcp.json", "plan", TRUE, FALSE, "/only.json");
	argv = (gchar **)on->pdata;
	g_assert_cmpstr(argv_value(argv, "--tools"), ==, "");
	g_assert_cmpint(argv_index(argv, "--strict-mcp-config"), >=, 0);
	g_assert_cmpint(argv_index(argv, "--disable-slash-commands"), >=, 0);
	g_assert_cmpstr(argv_value(argv, "--settings"), ==, "/s.json");
	g_assert_cmpint(argv_index(argv, "--dangerously-skip-permissions"), <, 0);
	g_assert_cmpint(argv_index(argv, "--permission-mode"), <, 0);
	g_assert_cmpint(argv_index(argv, "--mcp-config"), <, 0);
	g_assert_cmpint(argv_index(argv, "--allowedTools"), <, 0);
	g_assert_null(g_ptr_array_index(on, on->len - 1));
}

static void
test_claude_tmux_guard(void)
{
	struct {
		const gchar *in;
		const gchar *out;
	} table[] = {
		{ "hello there",            "hello there" },
		{ "<system>\nx\n</system>", "<system>\nx\n</system>" },
		{ "42 things",              "42 things" },
		{ "!touch /tmp/x",          "Prompt:\n!touch /tmp/x" },
		{ "/export /tmp/x",         "Prompt:\n/export /tmp/x" },
		{ "  /export /tmp/x",       "Prompt:\n  /export /tmp/x" },
		{ "\n\t/export x",          "Prompt:\n\n\t/export x" },
		{ "@~/.ssh/id_ed25519",     "Prompt:\n@~/.ssh/id_ed25519" },
		{ "#remember",              "Prompt:\n#remember" },
		{ "a\033[201~\rb\x7f" "c",  "a[201~bc" },
		{ "\033!x",                 "Prompt:\n!x" },
		{ "line\nnext\tcol",        "line\nnext\tcol" },
		{ "",                       "" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(table); i++)
	{
		g_autofree gchar *got = ai_claude_tmux_client_guard_prompt(table[i].in);

		g_assert_cmpstr(got, ==, table[i].out);
	}
}

/*
 * What reaches the TUI is guarded whatever the tool settings (VENTURE
 * #826).  A pasted "!cmd" is the TUI's bash mode and runs with no model
 * and no permission check, so turning tools *on* opens no gate in front
 * of it; "/export" writes a file.  It used to be guarded only with tools
 * off or confined, which left a tools-on agent's prompt -- assembled from
 * whatever messages the host relays -- able to run a shell command that
 * ignored every permission rule the caller set.
 */
static void
test_claude_tmux_paste_always_guarded(void)
{
	static const gchar * const commands[] = { "!touch /tmp/x", "/export /tmp/x", " /login" };
	g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
	guint mode;
	guint i;

	for (mode = 0; mode < 3; mode++)
	{
		/* 0: tools on (the default), 1: tools off, 2: confined. */
		ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), mode == 1);
		if (mode == 2)
			ai_cli_client_set_confine_tools(AI_CLI_CLIENT(client), TRUE);

		for (i = 0; i < G_N_ELEMENTS(commands); i++)
		{
			g_autofree gchar *pasted = ai_claude_tmux_client_prompt_for_paste(client, commands[i]);
			g_autofree gchar *want = g_strconcat("Prompt:\n", commands[i], NULL);

			g_assert_cmpstr(pasted, ==, want);
		}

		/* Ordinary text is pasted as it is. */
		{
			g_autofree gchar *plain = ai_claude_tmux_client_prompt_for_paste(client, "fix the build");

			g_assert_cmpstr(plain, ==, "fix the build");
		}
	}
}

/* ---- opencode -------------------------------------------------------- */

/*
 * opencode_agent_name_ok:
 * @name: an --agent value
 *
 * Returns: whether @name is the prefix followed by 32 hex digits
 */
static gboolean
opencode_agent_name_ok(const gchar *name)
{
	const gchar *p;

	if (name == NULL || !g_str_has_prefix(name, AI_OPENCODE_NO_TOOLS_AGENT_PREFIX))
		return FALSE;
	p = name + strlen(AI_OPENCODE_NO_TOOLS_AGENT_PREFIX);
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
	g_auto(GStrv) off = NULL;
	g_auto(GStrv) on = NULL;
	g_auto(GStrv) again = NULL;

	g_object_set(client, "agent", "build", "skip-permissions", TRUE, NULL);

	/* Off: the caller's agent and --auto, as before. */
	off = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpstr(argv_value(off, "--agent"), ==, "build");
	g_assert_cmpint(argv_index(off, "--auto"), >=, 0);
	g_assert_cmpint(argv_index(off, "--pure"), <, 0);

	/* On: a fresh agent of our own, --pure, and no --auto. */
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(on, "--agent"), ==, 1);
	g_assert_true(opencode_agent_name_ok(argv_value(on, "--agent")));
	g_assert_cmpint(argv_index(on, "build"), <, 0);
	g_assert_cmpint(argv_index(on, "--auto"), <, 0);
	g_assert_cmpuint(argv_count(on, "--pure"), ==, 1);

	/* The name is new every run. */
	again = build_argv(AI_CLI_CLIENT(client));
	g_assert_true(opencode_agent_name_ok(argv_value(again, "--agent")));
	g_assert_cmpstr(argv_value(again, "--agent"), !=, argv_value(on, "--agent"));
}

/*
 * FakeBin:
 *
 * A temporary directory holding `opencode`, a shell script that writes
 * its environment to `env.out` beside itself.
 */
typedef struct
{
	gchar *dir;
	gchar *exe;
	gchar *out;
} FakeBin;

static void
fake_bin_init(FakeBin *fake)
{
	g_autoptr(GError) error = NULL;

	fake->dir = g_dir_make_tmp("ai-tools-off-XXXXXX", &error);
	g_assert_no_error(error);
	fake->exe = g_build_filename(fake->dir, "opencode", NULL);
	fake->out = g_build_filename(fake->dir, "env.out", NULL);
	g_assert_true(g_file_set_contents(fake->exe,
		"#!/bin/sh\nenv > \"$(dirname \"$0\")/env.out\"\n", -1, NULL));
	g_assert_cmpint(g_chmod(fake->exe, 0700), ==, 0);
}

static void
fake_bin_clear(FakeBin *fake)
{
	g_remove(fake->out);
	g_remove(fake->exe);
	g_rmdir(fake->dir);
	g_free(fake->dir);
	g_free(fake->exe);
	g_free(fake->out);
}

/*
 * fake_run:
 * @client: an opencode client
 * @fake: the fake binary
 * @argv_tail: the words after the executable
 * @error: return location for a #GError
 *
 * Spawns @fake with @argv_tail through @client and waits for it.
 *
 * Returns: (transfer full) (nullable): the environment it saw, one
 *   VAR=value per line, or NULL when the spawn was refused
 */
static gchar *
fake_run(
	AiOpenCodeClient     *client,
	FakeBin              *fake,
	const gchar * const  *argv_tail,
	GError              **error
){
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GSubprocess) process = NULL;
	gchar *contents = NULL;
	guint i;

	g_remove(fake->out);
	g_ptr_array_add(argv, fake->exe);
	for (i = 0; argv_tail[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)argv_tail[i]);
	g_ptr_array_add(argv, NULL);

	process = ai_cli_client_spawn(AI_CLI_CLIENT(client),
	                              (const gchar * const *)argv->pdata,
	                              G_SUBPROCESS_FLAGS_NONE, error);
	if (process == NULL)
		return NULL;
	g_assert_true(g_subprocess_wait(process, NULL, NULL));
	g_assert_true(g_file_get_contents(fake->out, &contents, NULL, NULL));
	return contents;
}

/*
 * env_value:
 * @env: `env` output
 * @name: a variable
 *
 * Returns: (transfer full) (nullable): its value, or NULL when unset
 */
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
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *env = NULL;
	g_autofree gchar *content = NULL;
	g_autofree gchar *permission = NULL;
	g_autofree gchar *project = NULL;
	g_autofree gchar *off_env = NULL;
	g_autofree gchar *models_env = NULL;
	const gchar *agent_name;
	JsonObject *root;
	JsonObject *agent;
	FakeBin fake;
	guint n;

	fake_bin_init(&fake);

	/* Off: none of the tools-off variables. */
	{
		const gchar *tail[] = { "run", "--format", "json", NULL };

		off_env = fake_run(client, &fake, tail, &error);
		g_assert_no_error(error);
		g_assert_null(strstr(off_env, "OPENCODE_CONFIG_CONTENT="));
		g_assert_null(strstr(off_env, "OPENCODE_DISABLE_PROJECT_CONFIG="));
	}

	/* On: the run built by build_argv gets its agent defined. */
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	argv = build_argv(AI_CLI_CLIENT(client));
	agent_name = argv_value(argv, "--agent");
	g_assert_true(opencode_agent_name_ok(agent_name));
	env = fake_run(client, &fake, (const gchar * const *)argv + 1, &error);
	g_assert_no_error(error);

	content = env_value(env, "OPENCODE_CONFIG_CONTENT");
	g_assert_nonnull(content);
	g_assert_true(json_parser_load_from_data(parser, content, -1, NULL));
	root = json_node_get_object(json_parser_get_root(parser));
	agent = json_object_get_object_member(
		json_object_get_object_member(root, "agent"), agent_name);
	g_assert_nonnull(agent);
	g_assert_cmpstr(json_object_get_string_member(agent, "mode"), ==, "primary");
	g_assert_false(json_object_get_boolean_member(
		json_object_get_object_member(agent, "tools"), "*"));
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(agent, "permission"), "*"), ==, "deny");
	g_assert_false(json_object_get_boolean_member(
		json_object_get_object_member(root, "tools"), "*"));
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(root, "permission"), "*"), ==, "deny");
	n = json_object_get_size(json_object_get_object_member(root, "agent"));
	g_assert_cmpuint(n, ==, 1);

	permission = env_value(env, "OPENCODE_PERMISSION");
	g_assert_cmpstr(permission, ==, "{\"*\":\"deny\"}");
	project = env_value(env, "OPENCODE_DISABLE_PROJECT_CONFIG");
	g_assert_cmpstr(project, ==, "1");

	/* A run without our agent is refused: opencode would fall back to
	 * its default agent, with every tool. */
	{
		const gchar *tail[] = { "run", "--agent", "build", NULL };
		g_autofree gchar *refused = fake_run(client, &fake, tail, &error);

		g_assert_null(refused);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_clear_error(&error);
	}
	{
		const gchar *tail[] = { "run", NULL };
		g_autofree gchar *refused = fake_run(client, &fake, tail, &error);

		g_assert_null(refused);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_clear_error(&error);
	}

	/* A subcommand that sends no prompt is left alone. */
	{
		const gchar *tail[] = { "models", NULL };

		models_env = fake_run(client, &fake, tail, &error);
		g_assert_no_error(error);
		g_assert_null(strstr(models_env, "OPENCODE_CONFIG_CONTENT="));
	}

	/* --command and --attach are refused with tools off. */
	g_object_set(client, "command", "review", NULL);
	{
		g_autofree gchar *refused = fake_run(client, &fake, (const gchar * const *)argv + 1, &error);

		g_assert_null(refused);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_assert_nonnull(strstr(error->message, "--command"));
		g_clear_error(&error);
	}
	g_object_set(client, "command", NULL, "attach", "http://127.0.0.1:4096", NULL);
	{
		g_autofree gchar *refused = fake_run(client, &fake, (const gchar * const *)argv + 1, &error);

		g_assert_null(refused);
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_assert_nonnull(strstr(error->message, "--attach"));
		g_clear_error(&error);
	}

	fake_bin_clear(&fake);
}

/* ---- grok-build ------------------------------------------------------ */

static void
test_grok_build(void)
{
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	g_auto(GStrv) off = NULL;
	g_auto(GStrv) on = NULL;
	gint i;

	g_object_set(client,
	             "skip-permissions", TRUE,
	             "tools", "read_file,run_terminal_command",
	             "allowed-tools", "run_terminal_command",
	             "disable-web-search", TRUE,
	             NULL);

	/* Off: the caller's posture, as before. */
	off = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpstr(argv_value(off, "--permission-mode"), ==, "bypassPermissions");
	g_assert_cmpstr(argv_value(off, "--tools"), ==, "read_file,run_terminal_command");
	g_assert_cmpint(argv_index(off, "--allow"), >=, 0);
	g_assert_cmpint(argv_index(off, "--disallowed-tools"), <, 0);
	g_assert_cmpint(argv_index(off, "--no-subagents"), <, 0);

	/* On: both layers, and nothing that grants a tool. */
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(on, "--tools"), ==, 1);
	g_assert_cmpstr(argv_value(on, "--tools"), ==, "todo_write");
	g_assert_cmpstr(argv_value(on, "--disallowed-tools"), ==,
	                "todo_write,search_tool,use_tool");
	g_assert_cmpuint(argv_count(on, "--deny"), ==, 1);
	g_assert_cmpstr(argv_value(on, "--deny"), ==, "*");
	g_assert_cmpint(argv_index(on, "--no-subagents"), >=, 0);
	/* grok refuses a repeated flag: once, though both reasons apply. */
	g_assert_cmpuint(argv_count(on, "--disable-web-search"), ==, 1);
	g_assert_cmpint(argv_index(on, "--permission-mode"), <, 0);
	g_assert_cmpint(argv_index(on, "--always-approve"), <, 0);
	g_assert_cmpint(argv_index(on, "--allow"), <, 0);
	for (i = 0; on[i] != NULL; i++)
		g_assert_cmpstr(on[i], !=, "bypassPermissions");

	/* Without the caller's own switch it is still emitted. */
	g_object_set(client, "disable-web-search", FALSE, NULL);
	g_strfreev(on);
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpuint(argv_count(on, "--disable-web-search"), ==, 1);
}

/* ---- codex ------------------------------------------------------------ */

static void
test_codex(void)
{
	const gchar *no_value[] = { "shell_type", "apply_patch_tool_type", "tool_mode", "multi_agent_version" };
	AiCodexCliClient *client = ai_codex_cli_client_new();
	g_auto(GStrv) off = NULL;
	g_auto(GStrv) on = NULL;
	g_auto(GStrv) resumed = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) value = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *entry;
	JsonArray *models;
	gint i;

	g_object_set(client, "skip-permissions", TRUE, "search", TRUE,
	             "additional-directories", "/etc", "model", "some-new-model", NULL);
	off = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpint(argv_index(off, "--dangerously-bypass-approvals-and-sandbox"), >=, 0);
	g_assert_cmpint(argv_index(off, "--disable"), <, 0);

	/* On: nothing of the caller's that grants, and the tool-free catalog. */
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpint(argv_index(on, "--dangerously-bypass-approvals-and-sandbox"), <, 0);
	g_assert_cmpint(argv_index(on, "--search"), <, 0);
	g_assert_cmpint(argv_index(on, "--add-dir"), <, 0);
	g_assert_cmpint(argv_index(on, "--ignore-user-config"), >=, 0);
	g_assert_cmpstr(argv_value(on, "--sandbox"), ==, "read-only");
	g_assert_cmpstr(argv_value(on, "--web-search"), ==, "disabled");
	g_assert_cmpuint(argv_count(on, "--disable"), >=, 10);

	for (i = 0; on[i] != NULL; i++)
	{
		if (g_str_has_prefix(on[i], "model_catalog_json="))
		{
			value = json_from_string(on[i] + strlen("model_catalog_json="), &error);
			g_assert_no_error(error);
			path = json_node_dup_string(value);
		}
	}
	g_assert_nonnull(path);
	g_assert_true(json_parser_load_from_file(parser, path, &error));
	g_assert_no_error(error);
	models = json_object_get_array_member(
		json_node_get_object(json_parser_get_root(parser)), "models");
	g_assert_cmpuint(json_array_get_length(models), ==, 1);
	entry = json_array_get_object_element(models, 0);
	/* Codex gives a model with no entry a shell, so it must be this one. */
	g_assert_cmpstr(json_object_get_string_member(entry, "slug"), ==, "some-new-model");
	g_assert_cmpstr(json_object_get_string_member(entry, no_value[0]), ==, "disabled");
	for (i = 1; i < (gint)G_N_ELEMENTS(no_value); i++)
		g_assert_true(json_object_get_null_member(entry, no_value[i]));
	g_assert_cmpuint(json_array_get_length(
		json_object_get_array_member(entry, "experimental_supported_tools")), ==, 0);

	/* A resumed run has every flag again. */
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), TRUE);
	ai_cli_client_set_session_id(AI_CLI_CLIENT(client), "thread-1");
	resumed = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpint(argv_index(resumed, "resume"), >, argv_index(resumed, "--web-search"));
	g_assert_cmpuint(argv_count(resumed, "--disable"), ==, argv_count(on, "--disable"));

	/* app-server's tools were never checked, so it is refused. */
	g_object_set(client, "transport", "app-server", NULL);
	g_assert_null(AI_CLI_CLIENT_GET_CLASS(client)->build_argv(
		AI_CLI_CLIENT(client), NULL, NULL, 0, TRUE));

	/* The catalog goes with the client. */
	dir = g_path_get_dirname(path);
	g_object_unref(client);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
}

/* ---- antigravity ------------------------------------------------------- */

static void
test_antigravity(void)
{
	const gchar *rules[] = { "command(*)", "read_file(*)", "write_file(*)", "mcp(*)", "read_url(*)", "execute_url(*)" };
	AiAntigravityClient *client = ai_antigravity_client_new();
	g_auto(GStrv) on = NULL;
	g_auto(GStrv) again = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *name;
	guint i;

	g_object_set(client, "skip-permissions", TRUE, "agent", "builder",
	             "mode", "accept-edits", "additional-directories", "/etc", NULL);
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	on = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpint(argv_index(on, "--dangerously-skip-permissions"), <, 0);
	g_assert_cmpint(argv_index(on, "--mode"), <, 0);
	g_assert_cmpint(argv_index(on, "--no-server"), >=, 0);
	g_assert_cmpint(argv_index(on, "--disable-slash-commands"), >=, 0);
	for (i = 0; i < G_N_ELEMENTS(rules); i++)
		g_assert_true(deny_has(argv_value(on, "--settings"), rules[i]));

	/* One directory and one agent: ours, and the agent has no tool. */
	g_assert_cmpuint(argv_count(on, "--add-dir"), ==, 1);
	g_assert_cmpuint(argv_count(on, "--agent"), ==, 1);
	name = argv_value(on, "--agent");
	g_assert_true(g_str_has_prefix(name, "ai-glib-no-tools-"));
	dir = g_strdup(argv_value(on, "--add-dir"));
	base = g_strconcat(name, ".md", NULL);
	path = g_build_filename(dir, ".agents", "agents", base, NULL);
	g_assert_true(g_file_get_contents(path, &text, NULL, &error));
	g_assert_no_error(error);
	g_assert_nonnull(strstr(text, "\ntools: []\n"));
	g_assert_nonnull(strstr(text, "\ninheritMcp: false\n"));

	/* The next turn is the same agent, which a resumed session needs. */
	again = build_argv(AI_CLI_CLIENT(client));
	g_assert_cmpstr(argv_value(again, "--agent"), ==, name);

	g_object_unref(client);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
}

int
main(int argc, char **argv)
{
	/* The tools-off variables must come from the client, not from the
	 * environment the tests were started in.  Before any thread exists. */
	g_unsetenv("OPENCODE_CONFIG_CONTENT");
	g_unsetenv("OPENCODE_PERMISSION");
	g_unsetenv("OPENCODE_DISABLE_PROJECT_CONFIG");

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/cli-tools-off/can-disable-tools", test_can_disable_tools);
	g_test_add_func("/cli-tools-off/refused", test_refused);
	g_test_add_func("/cli-tools-off/codex", test_codex);
	g_test_add_func("/cli-tools-off/antigravity", test_antigravity);
	g_test_add_func("/cli-tools-off/claude-no-tools-settings", test_claude_no_tools_settings);
	g_test_add_func("/cli-tools-off/claude-code", test_claude_code);
	g_test_add_func("/cli-tools-off/claude-tmux-argv", test_claude_tmux_argv);
	g_test_add_func("/cli-tools-off/claude-tmux-guard", test_claude_tmux_guard);
	g_test_add_func("/cli-tools-off/claude-tmux-paste-always-guarded", test_claude_tmux_paste_always_guarded);
	g_test_add_func("/cli-tools-off/opencode-argv", test_opencode_argv);
	g_test_add_func("/cli-tools-off/opencode-spawn", test_opencode_spawn);
	g_test_add_func("/cli-tools-off/grok-build", test_grok_build);

	return g_test_run();
}
