/*
 * test-model-catalog.c - AiModelCatalog: the shipped table, files over it,
 *                        and the providers' own lists
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <sys/stat.h>

#include "test-sandbox.h"

#include "ai-glib.h"
#include "core/ai-model-info-private.h"
#include "test-server.h"

static guint changes;

static void
on_changed(AiModelCatalog *catalog, gpointer user_data)
{
	(void)catalog;
	(void)user_data;
	changes++;
}

static void
free_models(GList *models)
{
	g_list_free_full(models, (GDestroyNotify)ai_model_info_unref);
}

static gboolean
refresh(AiModelCatalog *catalog, gpointer provider, guint max_age, GError **error)
{
	TestWait wait = { NULL, NULL, 0 };
	gboolean done;

	ai_model_catalog_refresh_async(catalog, AI_PROVIDER(provider), max_age, NULL,
	                               test_wait_done, &wait);
	done = ai_model_catalog_refresh_finish(catalog, test_wait_for(&wait), error);
	test_wait_clear(&wait);

	return done;
}

static gboolean
load(AiModelCatalog *catalog, GError **error)
{
	TestWait wait = { NULL, NULL, 0 };
	gboolean done;

	ai_model_catalog_load_async(catalog, NULL, test_wait_done, &wait);
	done = ai_model_catalog_load_finish(catalog, test_wait_for(&wait), error);
	test_wait_clear(&wait);

	return done;
}

/* A catalog that reads and writes only inside the sandbox. */
static AiModelCatalog *
quiet_catalog(void)
{
	return g_object_new(AI_TYPE_MODEL_CATALOG, "installed-file", NULL,
	                    "admin-file", NULL, NULL);
}

/* ---- the shipped table ------------------------------------------------ */

/* Every entry is whole: a provider there is, a source, a known status. */
static void
test_shipped(void)
{
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	GList *all = ai_model_catalog_list(catalog, NULL, TRUE);
	GList *item;

	g_assert_cmpuint(strlen(ai_model_catalog_get_updated(catalog)), ==, 10);
	g_assert_cmpuint(g_list_length(all), >, 100);
	for (item = all; item != NULL; item = item->next)
	{
		AiModelInfo *info = item->data;
		const gchar *provider = ai_model_info_get_provider(info);
		const gchar *effort = ai_model_info_get_default_effort(info);
		const gchar *other = ai_model_info_get_replacement(info);
		gchar *key = g_strconcat(provider, "/", ai_model_info_get_id(info), NULL);
		g_autoptr(GObject) built = NULL;

		g_test_message("%s", key);
		g_assert_true(g_hash_table_add(seen, key));
		built = ai_provider_factory_new_from_string(provider, config, NULL);
		g_assert_nonnull(built);
		g_assert_nonnull(ai_model_info_get_source(info));
		g_assert_cmpint(ai_model_info_get_status(info), !=, AI_MODEL_STATUS_UNKNOWN);
		g_assert_cmpint(ai_model_info_get_listed(info), ==, AI_TRI_UNSET);
		g_assert_cmpint(ai_model_info_get_origin(info), ==, AI_MODEL_ORIGIN_SHIPPED);
		if (effort != NULL)
			g_assert_true(g_strv_contains(ai_model_info_get_efforts(info), effort));
		if (ai_model_info_get_max_output(info) > 0 &&
		    ai_model_info_get_context_window(info) > 0)
			g_assert_cmpint(ai_model_info_get_max_output(info), <,
			                ai_model_info_get_context_window(info));
		if (other != NULL)
			g_assert_cmpstr(other, !=, ai_model_info_get_id(info));
		/* The table's default is the one the client really starts on. */
		if (ai_model_info_get_is_default(info))
		{
			g_autoptr(AiModelInfo) native = ai_model_catalog_lookup(catalog, provider,
				ai_provider_get_default_model(AI_PROVIDER(built)));

			g_assert_true(native == info);
		}
	}
	free_models(all);
}

static void
test_lookup(void)
{
	static const struct
	{
		const gchar *provider;
		const gchar *model;
		const gchar *id;       /* NULL: not known */
		gint64       window;
	} table[] = {
		{ "claude", "claude-sonnet-5-6", "claude-sonnet-5-6", 1000000 },
		{ "claude-code", "opus", "claude-opus-5-6", 1000000 },
		{ "claude", "opus", NULL, 0 },                      /* not an API id */
		{ "claude", "claude-haiku-4-5", "claude-haiku-4-5-20251001", 200000 },
		{ "claude", "claude-sonnet-4-6-20260217", "claude-sonnet-4-6", 1000000 },
		{ "claude-code", "claude-haiku-4-5[1m]", "claude-haiku-4-5-20251001", 1000000 },
		{ "claude-code", "sonnet[1m]", "claude-sonnet-5-6", 1000000 },
		{ "openai", "gpt-6-luna", "gpt-6-luna", 1050000 },
		{ "codex-cli", "gpt-6-luna", "gpt-6-luna", 272000 },   /* codex's own */
		{ "opencode", "anthropic/claude-haiku-4-5", "claude-haiku-4-5-20251001", 200000 },
		{ "pi", "openai/gpt-5.4-mini", "gpt-5.4-mini", 400000 },
		{ "pi", "github-copilot/claude-opus-4.6", NULL, 0 },  /* a reseller */
		{ "grok-build", "grok-4.7", "grok-4.7", 0 },          /* not stated */
		{ "claude", "default", "claude-sonnet-5-6", 1000000 },
		{ "claude", NULL, "claude-sonnet-5-6", 1000000 },
		{ NULL, "gpt-5.5", "gpt-5.5", 1050000 },
		{ NULL, NULL, NULL, 0 },
		{ "claude", "claude-sonnet-9", NULL, 0 },
		{ "claude", "gpt-5.5", NULL, 0 },
		{ "nobody", "x", NULL, 0 },
		{ "claude", "[1m]", NULL, 0 }
	};
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	guint i;

	for (i = 0; i < G_N_ELEMENTS(table); i++)
	{
		g_autoptr(AiModelInfo) info =
			ai_model_catalog_lookup(catalog, table[i].provider, table[i].model);

		g_test_message("%s %s", table[i].provider, table[i].model);
		if (table[i].id == NULL)
			g_assert_null(info);
		else
			g_assert_cmpstr(ai_model_info_get_id(info), ==, table[i].id);
		g_assert_cmpint(ai_model_catalog_get_context_window(catalog,
			table[i].provider, table[i].model), ==, table[i].window);
	}
}

static void
test_list(void)
{
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	GList *usable = ai_model_catalog_list(catalog, "openai", FALSE);
	GList *all = ai_model_catalog_list(catalog, "openai", TRUE);
	GList *providers = ai_model_catalog_list_providers(catalog);
	GList *item;

	g_assert_cmpuint(g_list_length(usable), <, g_list_length(all));
	for (item = usable; item != NULL; item = item->next)
		g_assert_cmpint(ai_model_info_get_status(item->data), !=, AI_MODEL_STATUS_RETIRED);
	g_assert_cmpstr(providers->data, ==, "claude");
	g_assert_cmpint(ai_model_info_takes_input(usable->data, "image"), ==, AI_TRI_TRUE);
	g_assert_cmpint(ai_model_info_takes_input(usable->data, "audio"), ==, AI_TRI_FALSE);
	free_models(usable);
	free_models(all);
	g_list_free_full(providers, g_free);
}

/* ---- documents over it ------------------------------------------------ */

static void
test_add_data(void)
{
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(GError) error = NULL;
	g_autoptr(AiModelInfo) fixed = NULL;
	g_autoptr(AiModelInfo) own = NULL;
	g_autoptr(AiModelInfo) versioned = NULL;

	changes = 0;
	g_signal_connect(catalog, "changed", G_CALLBACK(on_changed), NULL);
	g_assert_true(ai_model_catalog_add_data(catalog,
		"models:\n"
		"  - id: gpt-5.5\n    providers: [openai]\n    context-window: 64000\n"
		"  - id: my-model\n    providers: [ollama, openai-compatible]\n"
		"    aliases: [mine]\n    context-window: 8192\n    status: current\n"
		"  - id: 1.5\n    providers: [ollama]\n    name: no\n", -1, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(changes, ==, 1);

	/* Only the field it states changed. */
	fixed = ai_model_catalog_lookup(catalog, "openai", "gpt-5.5");
	g_assert_cmpint(ai_model_info_get_context_window(fixed), ==, 64000);
	g_assert_cmpint(ai_model_info_get_max_output(fixed), ==, 128000);
	g_assert_cmpstr(ai_model_info_get_name(fixed), ==, "GPT-5.5");

	own = ai_model_catalog_lookup(catalog, "openai-compatible", "mine");
	g_assert_cmpstr(ai_model_info_get_id(own), ==, "my-model");
	g_assert_cmpint(ai_model_info_get_origin(own), ==, AI_MODEL_ORIGIN_USER);

	/* A scalar is its text, whatever YAML would make of it. */
	versioned = ai_model_catalog_lookup(catalog, "ollama", "1.5");
	g_assert_cmpstr(ai_model_info_get_name(versioned), ==, "no");
}

static void
test_malformed(void)
{
	static const gchar * const refused[] = {
		"[]", "7", "models: 7", "models: {}", "other: []", "models:\n  - [", "\tx: :",
		"models: []\n\xff"
	};
	static const gchar * const harmless[] = { "", "# nothing\n", "models: []" };
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiModelInfo) good = NULL;
	g_autoptr(GError) error = NULL;
	guint before;
	guint i;
	GList *all = ai_model_catalog_list(catalog, NULL, TRUE);

	before = g_list_length(all);
	free_models(all);
	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_autoptr(GError) problem = NULL;

		g_test_message("%s", refused[i]);
		g_assert_false(ai_model_catalog_add_data(catalog, refused[i], -1, &problem));
		g_assert_error(problem, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	}
	g_assert_false(ai_model_catalog_add_data(catalog, "models: []\0x", 12, NULL));
	for (i = 0; i < G_N_ELEMENTS(harmless); i++)
		g_assert_true(ai_model_catalog_add_data(catalog, harmless[i], -1, &error));
	all = ai_model_catalog_list(catalog, NULL, TRUE);
	g_assert_cmpuint(g_list_length(all), ==, before);
	free_models(all);

	/* One bad entry costs itself, and is said. */
	g_assert_true(ai_model_catalog_add_data(catalog,
		"models:\n  - 7\n  - {}\n  - null\n  - id: x\n  - id: y\n    providers: z\n"
		"  - id: good\n    providers: [ollama]\n    context-window: lots\n"
		"    status: odd\n    colour: red\n    efforts: {}\n", -1, &error));
	g_assert_no_error(error);
	good = ai_model_catalog_lookup(catalog, "ollama", "good");
	g_assert_nonnull(good);
	g_assert_cmpint(ai_model_info_get_context_window(good), ==, 0);
	g_assert_cmpint(ai_model_info_get_status(good), ==, AI_MODEL_STATUS_UNKNOWN);
}

static void
test_files(void)
{
	g_autofree gchar *user = test_sandbox_write("home/.config/ai-glib/models.yaml",
		"models:\n  - id: both\n    providers: [ollama]\n    context-window: 2\n");
	g_autofree gchar *admin = test_sandbox_write("admin.yaml",
		"models:\n  - id: both\n    providers: [ollama]\n    context-window: 1\n    name: Admin\n");
	g_autofree gchar *newer = test_sandbox_write("newer.yaml",
		"updated: \"2999-01-01\"\nmodels:\n  - id: future\n    providers: [claude]\n");
	g_autofree gchar *older = test_sandbox_write("older.yaml",
		"updated: \"2001-01-01\"\nmodels:\n  - id: past\n    providers: [claude]\n");
	g_autofree gchar *fifo = g_build_filename(test_sandbox.root, "models.fifo", NULL);
	g_autoptr(AiModelCatalog) catalog = g_object_new(AI_TYPE_MODEL_CATALOG,
		"installed-file", older, "admin-file", admin, NULL);
	g_autoptr(AiModelInfo) both = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(load(catalog, &error));
	g_assert_no_error(error);
	both = ai_model_catalog_lookup(catalog, "ollama", "both");
	g_assert_cmpint(ai_model_info_get_context_window(both), ==, 2);
	g_assert_cmpstr(ai_model_info_get_name(both), ==, "Admin");
	g_assert_null(ai_model_catalog_lookup(catalog, "claude", "past"));

	g_object_set(catalog, "installed-file", newer, NULL);
	g_assert_true(load(catalog, &error));
	g_assert_cmpstr(ai_model_catalog_get_updated(catalog), ==, "2999-01-01");
	g_assert_null(ai_model_catalog_lookup(catalog, "claude", "claude-sonnet-5-6"));

	/* A file that cannot be used is named, and the rest applies. */
	g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);
	g_object_set(catalog, "admin-file", fifo, NULL);
	g_assert_false(load(catalog, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	g_assert_nonnull(strstr(error->message, fifo));
	g_assert_cmpint(ai_model_catalog_get_context_window(catalog, "ollama", "both"), ==, 2);
	test_sandbox_forget("home/.config/ai-glib/models.yaml");
}

/* ---- the providers' own lists ----------------------------------------- */

static void
test_http_list(void)
{
	TServer *server = tserver_new();
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiOpenAIClient) client = NULL;
	g_autoptr(AiModelInfo) known = NULL;
	g_autoptr(AiModelInfo) fresh = NULL;
	g_autoptr(AiModelInfo) gone = NULL;
	g_autoptr(AiModelInfo) other = NULL;
	g_autoptr(AiModelCatalog) next = quiet_catalog();
	g_autoptr(GError) error = NULL;
	guint hits;

	ai_config_set_base_url(config, AI_PROVIDER_OPENAI, server->base_url);
	ai_config_set_api_key(config, AI_PROVIDER_OPENAI, "k");
	client = ai_openai_client_new_with_config(config);
	tserver_set_response(server, 200,
		"{\"data\":[{\"id\":\"gpt-5.5\"},{\"id\":\"gpt-9\"},{\"id\":7},null]}");

	g_assert_cmpint(ai_model_catalog_get_age(catalog, "openai"), ==, -1);
	changes = 0;
	g_signal_connect(catalog, "changed", G_CALLBACK(on_changed), NULL);
	g_assert_true(refresh(catalog, client, 60, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(changes, ==, 1);
	g_assert_cmpint(ai_model_catalog_get_age(catalog, "openai"), <, 30);

	known = ai_model_catalog_lookup(catalog, "openai", "gpt-5.5");
	g_assert_cmpint(ai_model_info_get_listed(known), ==, AI_TRI_TRUE);
	g_assert_cmpint(ai_model_info_get_context_window(known), ==, 1050000);
	g_assert_cmpint(ai_model_info_get_origin(known), ==, AI_MODEL_ORIGIN_SHIPPED);
	fresh = ai_model_catalog_lookup(catalog, "openai", "gpt-9");
	g_assert_cmpint(ai_model_info_get_origin(fresh), ==, AI_MODEL_ORIGIN_LIVE);
	g_assert_cmpint(ai_model_info_get_context_window(fresh), ==, 0);
	gone = ai_model_catalog_lookup(catalog, "openai", "gpt-5.4");
	g_assert_cmpint(ai_model_info_get_listed(gone), ==, AI_TRI_FALSE);
	other = ai_model_catalog_lookup(catalog, "claude", "claude-opus-5-6");
	g_assert_cmpint(ai_model_info_get_listed(other), ==, AI_TRI_UNSET);

	/* Young enough: nobody is asked. */
	hits = tserver_hits(server);
	g_assert_true(refresh(catalog, client, 60, &error));
	g_assert_cmpuint(tserver_hits(server), ==, hits);
	g_assert_true(refresh(catalog, client, 0, &error));
	g_assert_cmpuint(tserver_hits(server), ==, hits + 1);

	/* Another server's list is not this one's. */
	{
		TServer *second = tserver_new();
		g_autoptr(AiOpenAIClient) elsewhere = NULL;

		ai_config_set_base_url(config, AI_PROVIDER_OPENAI, second->base_url);
		elsewhere = ai_openai_client_new_with_config(config);
		tserver_set_response(second, 500, "{}");
		ai_config_set_max_retries(config, 0);
		g_assert_false(refresh(catalog, elsewhere, 60, &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
		g_assert_cmpuint(tserver_hits(second), >=, 1);
		tserver_free(second);
	}
	/* A failed refresh leaves what was there. */
	g_assert_cmpint(ai_model_catalog_get_age(catalog, "openai"), >=, 0);

	/* The list is there again in another process's catalog. */
	{
		g_autofree gchar *cache = NULL;
		gint64 limit = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
		g_autoptr(AiModelInfo) again = NULL;

		g_object_get(next, "cache-file", &cache, NULL);
		while (!g_file_test(cache, G_FILE_TEST_EXISTS) &&
		       g_get_monotonic_time() < limit)
			g_usleep(10000);
		g_assert_true(load(next, &error));
		again = ai_model_catalog_lookup(next, "openai", "gpt-9");
		g_assert_nonnull(again);
		g_assert_cmpint(ai_model_info_get_listed(again), ==, AI_TRI_TRUE);
	}
	tserver_free(server);
}

/* A cache anybody could have written over. */
static void
test_cache_malformed(void)
{
	static const gchar * const texts[] = {
		"", "null", "[]", "{\"providers\":[]}", "{\"providers\":{\"a\":7}}",
		"{\"providers\":{\"a\":{\"models\":{}}}}",
		"{\"providers\":{\"a\":{\"identity\":7,\"read-at\":\"x\",\"models\":[null,7,{\"id\":7},"
		"{\"id\":\"m\",\"efforts\":7,\"input\":[7]}]}}}"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(texts); i++)
	{
		g_autofree gchar *path = test_sandbox_write("cache.json", texts[i]);
		g_autoptr(AiModelCatalog) catalog = quiet_catalog();
		g_autoptr(GError) error = NULL;

		g_object_set(catalog, "cache-file", path, NULL);
		g_assert_true(load(catalog, &error));
		g_assert_no_error(error);
	}
}

static void
test_codex_list(void)
{
	/* It never exits by itself, and talks about other things too. */
	g_autofree gchar *program = test_sandbox_program("codex",
		"read -r a; echo '{\"id\":1,\"result\":{}}'\n"
		"echo '{\"method\":\"remoteControl/status/changed\",\"params\":{}}'\n"
		"echo 'not json'\n"
		"read -r a; read -r a\n"
		"echo '{\"id\":2,\"result\":{\"data\":["
		"{\"id\":\"gpt-7\",\"displayName\":\"GPT-7\",\"hidden\":false,\"isDefault\":true,"
		"\"defaultReasoningEffort\":\"low\",\"inputModalities\":[\"text\",\"image\"],"
		"\"supportedReasoningEfforts\":[{\"reasoningEffort\":\"low\"},{\"reasoningEffort\":\"ultra\"}]},"
		"{\"id\":\"gpt-6-luna\",\"displayName\":\"Luna\",\"hidden\":false},"
		"{\"id\":\"secret\",\"hidden\":true},7]}}'\n"
		"pwd > \"$S/codex.cwd\"\n"
		"sleep 60");
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiCodexCliClient) client = ai_codex_cli_client_new();
	g_autoptr(AiModelInfo) info = NULL;
	g_autoptr(AiModelInfo) luna = NULL;
	g_autoptr(AiModelInfo) standard = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *argv = NULL;
	gint64 start = g_get_monotonic_time();

	g_assert_true(refresh(catalog, client, 0, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_get_monotonic_time() - start, <, 20 * G_USEC_PER_SEC);
	argv = test_sandbox_read("codex.log");
	g_assert_cmpstr(argv, ==, "app-server\n");

	info = ai_model_catalog_lookup(catalog, "codex-cli", "gpt-7");
	g_assert_cmpstr(ai_model_info_get_name(info), ==, "GPT-7");
	g_assert_true(g_strv_contains(ai_model_info_get_efforts(info), "ultra"));
	g_assert_cmpint(ai_model_info_takes_input(info, "image"), ==, AI_TRI_TRUE);
	g_assert_null(ai_model_catalog_lookup(catalog, "codex-cli", "secret"));
	standard = ai_model_catalog_get_default(catalog, "codex-cli");
	g_assert_cmpstr(ai_model_info_get_id(standard), ==, "gpt-7");
	/* The table's facts stay where codex states none. */
	luna = ai_model_catalog_lookup(catalog, "codex-cli", "gpt-6-luna");
	g_assert_cmpint(ai_model_info_get_context_window(luna), ==, 272000);
}

static void
test_codex_refuses(void)
{
	g_autofree gchar *program = test_sandbox_program("codex",
		"read -r a; read -r a; read -r a\n"
		"echo '{\"id\":2,\"error\":{\"code\":-32601,\"message\":\"no such method\"}}'");
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiCodexCliClient) client = ai_codex_cli_client_new();
	g_autoptr(GError) error = NULL;

	g_assert_false(refresh(catalog, client, 0, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR);
	g_assert_nonnull(strstr(error->message, "no such method"));
	g_assert_cmpint(ai_model_catalog_get_age(catalog, "codex-cli"), ==, -1);
}

static void
test_grok_list(void)
{
	g_autofree gchar *program = test_sandbox_program("grok",
		"echo 'You are using XAI_API_KEY.'\necho\necho 'Default model: grok-8'\necho\n"
		"echo 'Available models:'\necho '  * grok-8 (default)'\necho '  - grok-4.7'\n"
		"echo '  - grok-imagine-image'");
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	g_autoptr(AiModelInfo) gone = NULL;
	g_autoptr(AiModelInfo) fresh = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(refresh(catalog, client, 0, &error));
	g_assert_no_error(error);
	fresh = ai_model_catalog_lookup(catalog, "grok-build", "grok-8");
	g_assert_nonnull(fresh);
	g_assert_null(ai_model_catalog_lookup(catalog, "grok-build", "grok-imagine-image"));
	gone = ai_model_catalog_lookup(catalog, "grok-build", "grok-4.5");
	g_assert_cmpint(ai_model_info_get_listed(gone), ==, AI_TRI_FALSE);
}

/* Pi states sizes, and a reseller's are its own. */
static void
test_pi_list(void)
{
	g_autofree gchar *program = test_sandbox_program("pi",
		"{ echo 'Warning: provider model'\n"
		"echo 'provider        model            context  max-out  thinking  images'\n"
		"echo 'github-copilot  claude-opus-4.7  144K     64K      yes       yes   '\n"
		"echo 'openai          gpt-6-luna       1.05M    128K     yes       no'\n"
		"echo 'odd             x                lots     -3K      no        no'; } >&2");
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autoptr(AiModelInfo) info = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(refresh(catalog, client, 0, &error));
	g_assert_no_error(error);
	info = ai_model_catalog_lookup(catalog, "pi", "github-copilot/claude-opus-4.7");
	g_assert_cmpint(ai_model_info_get_context_window(info), ==, 144000);
	g_assert_cmpint(ai_model_info_get_max_output(info), ==, 64000);
	g_assert_cmpint(ai_model_info_takes_input(info, "image"), ==, AI_TRI_TRUE);
	g_assert_cmpint(ai_model_catalog_get_context_window(catalog, "pi", "openai/gpt-6-luna"),
	                ==, 1050000);
	g_assert_cmpint(ai_model_catalog_get_context_window(catalog, "pi", "odd/x"), ==, 0);
}

/* A list written into a client cannot say that a model is gone. */
static void
test_static_list(void)
{
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiCursorClient) client = ai_cursor_client_new();
	g_autoptr(AiModelInfo) fast = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(ai_model_catalog_add_data(catalog,
		"models:\n  - id: unlisted\n    providers: [cursor]\n", -1, NULL));
	g_assert_true(refresh(catalog, client, 0, &error));
	fast = ai_model_catalog_lookup(catalog, "cursor", "composer-2.5-fast");
	g_assert_cmpint(ai_model_info_get_listed(fast), ==, AI_TRI_TRUE);
	g_clear_pointer(&fast, ai_model_info_unref);
	fast = ai_model_catalog_lookup(catalog, "cursor", "unlisted");
	g_assert_cmpint(ai_model_info_get_listed(fast), ==, AI_TRI_UNSET);
}

static void
test_cancel(void)
{
	g_autofree gchar *program = test_sandbox_program("codex", "sleep 60");
	g_autoptr(AiModelCatalog) catalog = quiet_catalog();
	g_autoptr(AiCodexCliClient) client = ai_codex_cli_client_new();
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	TestWait wait = { NULL, NULL, 0 };
	gint64 start = g_get_monotonic_time();

	ai_model_catalog_refresh_async(catalog, AI_PROVIDER(client), 0, cancellable,
	                               test_wait_done, &wait);
	while (g_get_monotonic_time() - start < 200000)
		g_main_context_iteration(NULL, FALSE);
	g_cancellable_cancel(cancellable);
	g_assert_false(ai_model_catalog_refresh_finish(catalog, test_wait_for(&wait), &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_cmpint(g_get_monotonic_time() - start, <, 10 * G_USEC_PER_SEC);
	test_wait_clear(&wait);
}

int
main(int argc, char *argv[])
{
	int status;

	test_sandbox_enter();
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/model-catalog/shipped", test_shipped);
	g_test_add_func("/model-catalog/lookup", test_lookup);
	g_test_add_func("/model-catalog/list", test_list);
	g_test_add_func("/model-catalog/add-data", test_add_data);
	g_test_add_func("/model-catalog/malformed", test_malformed);
	g_test_add_func("/model-catalog/files", test_files);
	g_test_add_func("/model-catalog/live/http", test_http_list);
	g_test_add_func("/model-catalog/live/cache-malformed", test_cache_malformed);
	g_test_add_func("/model-catalog/live/codex", test_codex_list);
	g_test_add_func("/model-catalog/live/codex-refuses", test_codex_refuses);
	g_test_add_func("/model-catalog/live/grok", test_grok_list);
	g_test_add_func("/model-catalog/live/pi", test_pi_list);
	g_test_add_func("/model-catalog/live/static", test_static_list);
	g_test_add_func("/model-catalog/live/cancel", test_cancel);
	status = g_test_run();
	test_sandbox_leave();

	return status;
}
