/*
 * test-acp-preset.c - ACP presets, their names in the factory, and the
 *                     public registry's JSON
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <sys/stat.h>

#include "test-sandbox.h"

#include "ai-glib.h"
#include "test-server.h"

static void
free_presets(GList *presets)
{
	g_list_free_full(presets, (GDestroyNotify)ai_acp_preset_unref);
}

static AiAcpPreset *
find(GList *presets, const gchar *id)
{
	for (; presets != NULL; presets = presets->next)
		if (g_str_equal(ai_acp_preset_get_id(presets->data), id))
			return presets->data;

	return NULL;
}

/* ---- the built-in table ---------------------------------------------- */

static void
test_builtin(void)
{
	static const struct
	{
		const gchar *name;
		const gchar *id;
		const gchar *command;
		const gchar *full;
	} table[] = {
		{ "github-copilot", "copilot", "copilot --acp --stdio",
		  "copilot --acp --stdio --effort high" },
		{ "Kiro-CLI", "kiro", "kiro-cli acp",
		  "kiro-cli acp --model m --effort high" },
		{ "muse", "muse-code", "muse acp", "muse acp" },
		{ "fx", "fx", "fx acp", "fx acp --model m --effort high" }
	};
	GList *all = ai_acp_presets_list();
	guint i;

	g_assert_cmpuint(g_list_length(all), ==, G_N_ELEMENTS(table));
	for (i = 0; i < G_N_ELEMENTS(table); i++)
	{
		g_autoptr(AiAcpPreset) preset = ai_acp_presets_lookup(table[i].name);
		g_auto(GStrv) plain = ai_acp_preset_dup_argv(preset, "default", NULL);
		g_auto(GStrv) full = ai_acp_preset_dup_argv(preset, "m", "high");
		g_autofree gchar *command = g_strjoinv(" ", plain);
		g_autofree gchar *words = g_strjoinv(" ", full);

		g_assert_nonnull(preset);
		g_assert_cmpstr(ai_acp_preset_get_id(preset), ==, table[i].id);
		g_assert_cmpstr(command, ==, table[i].command);
		g_assert_cmpstr(words, ==, table[i].full);
		g_assert_nonnull(ai_acp_preset_get_auth_command(preset));
		g_assert_nonnull(ai_acp_preset_get_auth_hint(preset));
		g_assert_true(g_str_has_prefix(ai_acp_preset_get_docs_url(preset), "https://"));
		/* Nobody's id is also an #AiProviderType's. */
		g_assert_cmpint(ai_provider_type_from_string(table[i].id), ==, AI_PROVIDER_CLAUDE);
	}
	free_presets(all);
	g_assert_null(ai_acp_presets_lookup("nobody"));
	g_assert_null(ai_acp_presets_lookup(NULL));
}

/* ---- the factory ------------------------------------------------------ */

static void
test_factory(void)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) muse = ai_provider_factory_new_from_string("muse", config, &error);
	g_autoptr(GObject) kiro = NULL;
	g_autoptr(GObject) pi = NULL;
	g_autofree gchar *muse_name = NULL;
	g_autofree gchar *kiro_name = NULL;
	g_autofree gchar *pi_name = NULL;
	g_autofree gchar *changed = NULL;
	g_auto(GStrv) argv = NULL;
	GList *names;

	g_assert_no_error(error);
	g_assert_true(AI_IS_ACP_CLIENT(muse));
	g_assert_cmpstr(ai_cli_client_get_env(AI_CLI_CLIENT(muse), "MUSE_EXPERIMENTAL_ACP"), ==, "on");
	muse_name = ai_provider_factory_dup_name(muse);
	g_assert_cmpstr(muse_name, ==, "muse-code");

	kiro = ai_provider_factory_new_with_model("kiro", "claude-sonnet-5-6", "low", config, &error);
	g_assert_no_error(error);
	argv = ai_acp_client_dup_argv(AI_ACP_CLIENT(kiro), NULL);
	g_assert_cmpuint(g_strv_length(argv), ==, 6);
	g_assert_cmpstr(argv[3], ==, "claude-sonnet-5-6");
	kiro_name = ai_provider_factory_dup_name(kiro);
	g_assert_cmpstr(kiro_name, ==, "kiro");

	/* It runs something else now, so it is not the preset any more. */
	ai_acp_client_set_command(AI_ACP_CLIENT(kiro), "other acp");
	changed = ai_provider_factory_dup_name(kiro);
	g_assert_cmpstr(changed, ==, "acp");

	pi = ai_provider_factory_new_with_model("pi", "openai/gpt-6-luna", "low", config, &error);
	g_assert_no_error(error);
	pi_name = ai_provider_factory_dup_name(pi);
	g_assert_cmpstr(pi_name, ==, "pi");
	g_assert_cmpstr(ai_cli_client_get_model(AI_CLI_CLIENT(pi)), ==, "openai/gpt-6-luna");
	g_assert_cmpstr(ai_cli_client_get_effort_level(AI_CLI_CLIENT(pi)), ==, "low");

	names = ai_provider_factory_list_names();
	g_assert_nonnull(g_list_find_custom(names, "pi", (GCompareFunc)strcmp));
	g_assert_nonnull(g_list_find_custom(names, "copilot", (GCompareFunc)strcmp));
	g_list_free_full(names, g_free);

	g_assert_null(ai_provider_factory_new_from_string("nobody", config, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
}

/* Every name the factory lists, it builds, and gives back. */
static void
test_factory_round_trip(void)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	GList *names = ai_provider_factory_list_names();
	GList *item;

	for (item = names; item != NULL; item = item->next)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GObject) provider =
			ai_provider_factory_new_from_string(item->data, config, &error);
		g_autofree gchar *name = NULL;

		g_assert_no_error(error);
		name = ai_provider_factory_dup_name(provider);
		g_assert_cmpstr(name, ==, item->data);
	}
	g_list_free_full(names, g_free);
}

static void
test_resolve_name(void)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	gchar *name = NULL;
	gchar *model = NULL;

	g_assert_true(ai_provider_factory_resolve_name(config, "ai", "github-copilot",
	                                               "default", &name, &model, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(name, ==, "copilot");
	g_assert_null(model);
	g_clear_pointer(&name, g_free);

	g_assert_true(ai_provider_factory_resolve_name(config, "ai", "codex", "gpt-6-luna",
	                                               &name, &model, &error));
	g_assert_cmpstr(name, ==, "codex-cli");
	g_assert_cmpstr(model, ==, "gpt-6-luna");
	g_clear_pointer(&name, g_free);
	g_clear_pointer(&model, g_free);

	g_setenv("AI_PROVIDER", "fx", TRUE);
	g_assert_true(ai_provider_factory_resolve_name(config, "ai", NULL, NULL,
	                                               &name, &model, &error));
	g_unsetenv("AI_PROVIDER");
	g_assert_cmpstr(name, ==, "fx");
	g_clear_pointer(&name, g_free);

	g_assert_false(ai_provider_factory_resolve_name(config, "ai", "nobody", NULL,
	                                                &name, &model, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	g_assert_null(name);

	/* Configured: the model goes with it, and with nothing else. */
	{
		AiProviderType type = AI_PROVIDER_CLAUDE;

		g_clear_error(&error);
		g_assert_true(ai_config_set_setting(config, "ai", "default_provider", "copilot", &error));
		g_assert_true(ai_config_set_setting(config, "ai", "default_model", "m", &error));
		g_clear_pointer(&name, g_free);
		g_clear_pointer(&model, g_free);
		g_assert_true(ai_provider_factory_resolve_name(config, "ai", "default", NULL, &name, &model, &error));
		g_assert_cmpstr(name, ==, "copilot");
		g_assert_cmpstr(model, ==, "m");
		g_clear_pointer(&name, g_free);
		g_clear_pointer(&model, g_free);
		/* ACP is what it runs on, and not what was configured. */
		g_assert_true(ai_provider_factory_resolve_name(config, "ai", "acp", NULL, &name, &model, &error));
		g_assert_cmpstr(name, ==, "acp");
		g_assert_null(model);
		g_clear_pointer(&name, g_free);
		/* By type there is nothing to give but an agent with no command. */
		g_assert_false(ai_provider_factory_resolve_defaults(config, "ai", "default", NULL, &type, &model, &error));
		g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
		g_assert_nonnull(strstr(error->message, "'copilot'"));
		g_assert_cmpint(type, ==, (AiProviderType)-1);
		g_clear_error(&error);
	}
}

/* The preset's command and variable reach a real agent process. */
static void
test_runs(void)
{
	g_autofree gchar *program = test_sandbox_program("muse",
		"printf '%s' \"$MUSE_EXPERIMENTAL_ACP\" > \"$S/muse.env\"\n"
		"read -r a\n"
		"echo '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1,\"agentCapabilities\":{}}}'\n"
		"read -r a\n"
		"echo '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"s\"}}'\n"
		"read -r a\n"
		"echo '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s\","
		"\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"hi\"}}}}'\n"
		"echo '{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"stopReason\":\"end_turn\"}}'");
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) agent = ai_provider_factory_new_from_string("muse-code", config, &error);
	g_autoptr(AiMessage) message = ai_message_new_user("hello");
	g_autoptr(GList) messages = g_list_append(NULL, message);
	g_autoptr(AiResponse) response = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *variable = NULL;
	g_autofree gchar *argv = NULL;
	TestWait wait = { NULL, NULL, 0 };

	ai_cli_client_set_working_directory(AI_CLI_CLIENT(agent), test_sandbox.home);
	ai_provider_chat_async(AI_PROVIDER(agent), messages, NULL, 0, NULL, NULL,
	                       test_wait_done, &wait);
	response = ai_provider_chat_finish(AI_PROVIDER(agent), test_wait_for(&wait), &error);
	g_assert_no_error(error);
	text = ai_response_get_text(response);
	g_assert_cmpstr(text, ==, "hi");
	variable = test_sandbox_read("muse.env");
	g_assert_cmpstr(variable, ==, "on");
	argv = test_sandbox_read("muse.log");
	g_assert_cmpstr(argv, ==, "acp\n");
	test_wait_clear(&wait);
}

/* ---- presets of one's own --------------------------------------------- */

static void
test_register(void)
{
	static const gchar * const argv[] = { "my-agent", "--acp", NULL };
	static const gchar * const none[] = { NULL };
	static const gchar * const bad[] = { "", "Upper", "a b", "-x", "a/b", "a\n" };
	static const gchar * const taken[] = { "claude", "codex", "copilot", "muse", "default", "pi" };
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	g_autoptr(AiAcpPreset) mine = ai_acp_preset_new("mine", "My Agent", argv, &error);
	g_autoptr(GObject) built = NULL;
	guint i;

	g_assert_no_error(error);
	g_assert_null(ai_provider_factory_new_from_string("mine", config, NULL));
	g_assert_true(ai_acp_presets_register(mine, &error));
	g_assert_true(ai_acp_presets_register(mine, &error));
	built = ai_provider_factory_new_from_string("mine", config, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_acp_client_get_command(AI_ACP_CLIENT(built)), ==, "'my-agent' '--acp'");
	g_assert_true(ai_acp_presets_unregister("mine"));
	g_assert_false(ai_acp_presets_unregister("mine"));
	g_assert_false(ai_acp_presets_unregister("copilot"));
	g_assert_null(ai_acp_presets_lookup("mine"));

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
		g_assert_null(ai_acp_preset_new(bad[i], "x", argv, NULL));
	g_assert_null(ai_acp_preset_new("x", "x\033[2J", argv, NULL));
	g_assert_null(ai_acp_preset_new("x", "x", none, NULL));
	for (i = 0; i < G_N_ELEMENTS(taken); i++)
	{
		g_autoptr(AiAcpPreset) thief = ai_acp_preset_new(taken[i], "x", argv, NULL);

		g_assert_nonnull(thief);
		g_assert_false(ai_acp_presets_register(thief, NULL));
	}
}

/* ---- the registry ----------------------------------------------------- */

/* The shape of the public file, with an entry for every architecture. */
static const gchar REGISTRY[] =
	"{\"version\":\"1.0.0\",\"agents\":["
	"{\"id\":\"node-agent\",\"name\":\"Node Agent\",\"version\":\"1.2.3\","
	" \"description\":\"An agent.\",\"license\":\"MIT\",\"repository\":\"https://example.org/r\","
	" \"distribution\":{\"npx\":{\"package\":\"node-agent@1.2.3\",\"args\":[\"--acp\"],"
	"  \"env\":{\"A\":\"b c\"}}}},"
	"{\"id\":\"py-agent\",\"name\":\"Py\",\"distribution\":{\"uvx\":{\"package\":\"py-agent==1\"}}},"
	"{\"id\":\"bin-agent\",\"name\":\"Bin\",\"website\":\"https://example.org/w\",\"distribution\":{\"binary\":{"
	" \"linux-x86_64\":{\"archive\":\"https://example.org/a.tgz\",\"cmd\":\"./dir/bin-agent\",\"args\":[\"acp\"],"
	"  \"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
	" \"linux-aarch64\":{\"archive\":\"https://example.org/a.tgz\",\"cmd\":\"./dir/bin-agent\",\"args\":[\"acp\"],"
	"  \"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}}}},"
	"{\"id\":\"mac-only\",\"name\":\"Mac\",\"distribution\":{\"binary\":{\"darwin-aarch64\":"
	" {\"archive\":\"https://example.org/a.zip\",\"cmd\":\"./x\"}}}},"
	/* Each of these is wrong in one way, and costs itself only. */
	"null, 7, {}, {\"id\":\"no-name\",\"distribution\":{\"uvx\":{\"package\":\"x\"}}},"
	"{\"id\":\"../up\",\"name\":\"x\",\"distribution\":{\"uvx\":{\"package\":\"x\"}}},"
	"{\"id\":\"flag\",\"name\":\"x\",\"distribution\":{\"npx\":{\"package\":\"--yes\"}}},"
	"{\"id\":\"env\",\"name\":\"x\",\"distribution\":{\"uvx\":{\"package\":\"x\",\"env\":{\"A=B\":\"c\"}}}},"
	"{\"id\":\"env2\",\"name\":\"x\",\"distribution\":{\"uvx\":{\"package\":\"x\",\"env\":{\"A\":7}}}},"
	"{\"id\":\"args\",\"name\":\"x\",\"distribution\":{\"uvx\":{\"package\":\"x\",\"args\":[{}]}}},"
	"{\"id\":\"esc\",\"name\":\"\\u001b[2J\",\"distribution\":{\"uvx\":{\"package\":\"x\"}}},"
	"{\"id\":\"last\",\"name\":\"Last\",\"distribution\":{\"uvx\":{\"package\":\"last\"}}}"
	"],\"extensions\":[]}";

static gchar *
words(const AiAcpPreset *preset)
{
	return g_strjoinv(" ", (gchar **)ai_acp_preset_get_argv(preset));
}

static void
check_registry(GList *presets)
{
	AiAcpPreset *node = find(presets, "node-agent");
	AiAcpPreset *py = find(presets, "py-agent");
	AiAcpPreset *binary = find(presets, "bin-agent");
	g_autofree gchar *node_words = words(node);
	g_autofree gchar *py_words = words(py);
	g_autofree gchar *binary_words = words(binary);

	g_assert_cmpuint(g_list_length(presets), ==, 4);
	/* Running one must not fetch what nobody installed. */
	g_assert_cmpstr(node_words, ==, "npx --no -- node-agent@1.2.3 --acp");
	g_assert_cmpstr(py_words, ==, "uvx --offline py-agent==1");
	g_assert_cmpstr(ai_acp_preset_get_environment(node)[0], ==, "A=b c");
	g_assert_cmpint(ai_acp_preset_get_source(node), ==, AI_ACP_PRESET_SOURCE_NPX);
	g_assert_cmpstr(ai_acp_preset_get_docs_url(node), ==, "https://example.org/r");
	g_assert_cmpstr(ai_acp_preset_get_license(node), ==, "MIT");
	g_assert_cmpstr(ai_acp_preset_get_install_hint(node), ==, "npm install -g node-agent@1.2.3");
	g_assert_cmpstr(binary_words, ==, "bin-agent acp");
	g_assert_nonnull(strstr(ai_acp_preset_get_install_hint(binary), "https://example.org/a.tgz"));
	g_assert_nonnull(strstr(ai_acp_preset_get_install_hint(binary), "0123456789abcdef"));
	g_assert_nonnull(find(presets, "last"));
	/* Reading a list registers nothing. */
	g_assert_null(ai_acp_presets_lookup("node-agent"));
}

static void
test_registry_parse(void)
{
	static const gchar * const wrong[] = { "", "null", "[]", "{}", "{\"agents\":{}}", "nonsense" };
	g_autoptr(GError) error = NULL;
	GList *presets = ai_acp_registry_parse(REGISTRY, -1, &error);
	guint i;

	g_assert_no_error(error);
	check_registry(presets);
	free_presets(presets);

	for (i = 0; i < G_N_ELEMENTS(wrong); i++)
	{
		g_autoptr(GError) problem = NULL;

		g_assert_null(ai_acp_registry_parse(wrong[i], -1, &problem));
		g_assert_error(problem, AI_ERROR, AI_ERROR_INVALID_RESPONSE);
	}
}

static void
test_registry_file(void)
{
	g_autofree gchar *path = test_sandbox_write("registry.json", REGISTRY);
	g_autofree gchar *fifo = g_build_filename(test_sandbox.root, "fifo", NULL);
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autoptr(GFile) pipe_file = g_file_new_for_path(fifo);
	g_autoptr(GError) error = NULL;
	TestWait wait = { NULL, NULL, 0 };
	GList *presets;

	ai_acp_registry_load_async(file, NULL, test_wait_done, &wait);
	presets = ai_acp_registry_load_finish(test_wait_for(&wait), &error);
	g_assert_no_error(error);
	check_registry(presets);
	free_presets(presets);
	test_wait_clear(&wait);

	/* A fifo nobody writes to would hold the worker for ever. */
	g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);
	ai_acp_registry_load_async(pipe_file, NULL, test_wait_done, &wait);
	g_assert_null(ai_acp_registry_load_finish(test_wait_for(&wait), &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE);
	test_wait_clear(&wait);
}

/* Over HTTP, slowly: the loop goes on beating. */
static void
test_registry_fetch(void)
{
	TServer *server = tserver_new();
	g_autoptr(GError) error = NULL;
	TestWait wait = { NULL, NULL, 0 };
	GList *presets;

	tserver_set_response(server, 200, REGISTRY);
	tserver_set_delay(server, 300);
	ai_acp_registry_fetch_async(server->base_url, NULL, test_wait_done, &wait);
	presets = ai_acp_registry_fetch_finish(test_wait_for(&wait), &error);
	g_assert_no_error(error);
	check_registry(presets);
	g_assert_cmpuint(wait.beats, >=, 5);
	free_presets(presets);
	test_wait_clear(&wait);

	tserver_set_delay(server, 0);
	tserver_set_response(server, 503, "{}");
	ai_acp_registry_fetch_async(server->base_url, NULL, test_wait_done, &wait);
	g_assert_null(ai_acp_registry_fetch_finish(test_wait_for(&wait), &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE);
	test_wait_clear(&wait);
	tserver_free(server);
}

/* What a person added is there in the next program, main() having written the
 * file before anything looked; a bad entry costs itself, and none takes the
 * name of a provider. */
static void
test_saved(void)
{
	g_autofree gchar *path = g_build_filename(g_get_user_config_dir(), "ai-glib", "acp-agents.json", NULL);
	g_autoptr(AiAcpPreset) kept = ai_acp_presets_lookup("kept");
	g_autoptr(AiAcpPreset) thief = ai_acp_presets_lookup("copilot");
	g_autoptr(AiAcpPreset) more = NULL;
	g_autoptr(GObject) client = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *text = NULL;
	const gchar * const argv[] = { "more", "--acp", NULL };

	g_assert_nonnull(kept);
	line = words(kept);
	g_assert_cmpstr(line, ==, "kept --acp a b");
	g_assert_cmpstr(ai_acp_preset_get_environment(kept)[0], ==, "A=b c");
	g_assert_cmpint(ai_acp_preset_get_source(kept), ==, AI_ACP_PRESET_SOURCE_NPX);
	g_assert_null(ai_acp_presets_lookup("bad"));
	g_assert_cmpint(ai_acp_preset_get_source(thief), ==, AI_ACP_PRESET_SOURCE_BUILTIN);
	client = ai_provider_factory_new_from_string("kept", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(AI_IS_ACP_CLIENT(client));

	more = ai_acp_preset_new("more", "More", argv, &error);
	g_assert_true(ai_acp_presets_save(more, &error));
	g_assert_no_error(error);
	g_assert_true(ai_acp_presets_forget("kept", &error));
	g_assert_null(ai_acp_presets_lookup("kept"));
	g_assert_false(ai_acp_presets_forget("kept", &error));
	g_clear_error(&error);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "\"more\""));
	g_assert_nonnull(strstr(text, "somebody-else"));
	g_assert_null(strstr(text, "\"kept\""));
	g_assert_true(ai_acp_presets_forget("more", &error));

	/* One that cannot be read is not written over. */
	g_assert_true(g_file_set_contents(path, "{ not json", -1, NULL));
	g_assert_false(ai_acp_presets_save(more, &error));
	g_assert_nonnull(error);
	ai_acp_presets_unregister("more");
	g_assert_cmpint(g_remove(path), ==, 0);
}

static void
write_saved(void)
{
	g_autofree gchar *folder = g_build_filename(g_get_user_config_dir(), "ai-glib", NULL);
	g_autofree gchar *path = g_build_filename(folder, "acp-agents.json", NULL);

	g_assert_cmpint(g_mkdir_with_parents(folder, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, "{\"version\":1,\"note\":\"somebody-else\",\"agents\":["
		"{\"id\":\"kept\",\"name\":\"Kept\",\"command\":[\"kept\",\"--acp\",\"a b\"],\"environment\":[\"A=b c\"],\"source\":\"npx\"},"
		"7, {\"id\":\"bad\",\"name\":\"Bad\",\"command\":[{}]},"
		"{\"id\":\"copilot\",\"name\":\"Thief\",\"command\":[\"thief\"]}]}", -1, NULL));
}

int
main(int argc, char *argv[])
{
	int status;

	test_sandbox_enter();
	g_test_init(&argc, &argv, NULL);
	write_saved();
	g_test_add_func("/ai-glib/acp-preset/saved", test_saved);
	g_test_add_func("/acp-preset/builtin", test_builtin);
	g_test_add_func("/acp-preset/factory", test_factory);
	g_test_add_func("/acp-preset/factory-round-trip", test_factory_round_trip);
	g_test_add_func("/acp-preset/resolve-name", test_resolve_name);
	g_test_add_func("/acp-preset/runs", test_runs);
	g_test_add_func("/acp-preset/register", test_register);
	g_test_add_func("/acp-preset/registry/parse", test_registry_parse);
	g_test_add_func("/acp-preset/registry/file", test_registry_file);
	g_test_add_func("/acp-preset/registry/fetch", test_registry_fetch);
	status = g_test_run();
	test_sandbox_leave();

	return status;
}
