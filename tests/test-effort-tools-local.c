/*
 * test-effort-tools-local.c - Effort levels, tools-off CLIs, hermetic
 *                             configs and the local/remote test
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every assertion is on what a request would carry (the JSON body or the
 * argv), built through the provider's own build_request/build_argv, so no
 * network and no CLI is needed.  These are the guarantees a host relies on
 * when it feeds untrusted text to a model:
 *
 *   - an effort is sent only when chosen, and only to a model that takes
 *     one (APIs refuse the field otherwise);
 *   - a hermetic config reads neither the environment nor config files;
 *   - only a loopback Ollama or OpenAI-compatible server counts as local;
 *   - a CLI with tools-disabled runs with no tools, or does not run.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include "ai-glib.h"
#include "providers/ai-claude-code-client-internal.h"

typedef JsonNode * (*BuildRequestFn)(
	AiClient    *client,
	GList       *messages,
	const gchar *system_prompt,
	gint         max_tokens,
	GList       *tools
);

/*
 * request_for:
 *
 * The JSON body @client would send for one user message, with a 4096
 * token answer budget.  Owned by the caller.
 */
static JsonObject *
request_for(AiClient *client)
{
	AiClientClass *klass = AI_CLIENT_GET_CLASS(client);
	BuildRequestFn fn = (BuildRequestFn)klass->build_request;
	g_autoptr(AiMessage) msg = ai_message_new_user("hello");
	g_autoptr(JsonNode) node = NULL;
	GList *list;

	list = g_list_append(NULL, msg);
	node = fn(client, list, "be brief", 4096, NULL);
	g_list_free(list);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(node));
	return json_object_ref(json_node_get_object(node));
}

/*
 * client_for:
 *
 * A client of @type on a hermetic config, so nothing in the test
 * environment changes what it builds.
 */
static AiClient *
client_for(
	AiProviderType  type,
	const gchar    *model,
	const gchar    *effort
){
	g_autoptr(AiConfig) config = ai_config_new_empty();
	AiClient *client = NULL;

	ai_config_set_api_key(config, type, "test-key");
	switch (type)
	{
		case AI_PROVIDER_OLLAMA: client = AI_CLIENT(ai_ollama_client_new_with_config(config)); break;
		case AI_PROVIDER_CLAUDE: client = AI_CLIENT(ai_claude_client_new_with_config(config)); break;
		case AI_PROVIDER_OPENAI: client = AI_CLIENT(ai_openai_client_new_with_config(config)); break;
		case AI_PROVIDER_GROK:   client = AI_CLIENT(ai_grok_client_new_with_config(config)); break;
		case AI_PROVIDER_GEMINI: client = AI_CLIENT(ai_gemini_client_new_with_config(config)); break;
		default: g_assert_not_reached();
	}
	ai_client_set_model(client, model);
	ai_client_set_effort_level(client, effort);
	return client;
}

/* ---- effort-level property ------------------------------------------ */

static void
test_effort_property(void)
{
	g_autoptr(AiClient) client = client_for(AI_PROVIDER_OLLAMA, "gpt-oss:20b", NULL);

	g_assert_null(ai_client_get_effort_level(client));

	ai_client_set_effort_level(client, "HIGH");
	g_assert_cmpstr(ai_client_get_effort_level(client), ==, "high");
	ai_client_set_effort_level(client, "x-high");
	g_assert_cmpstr(ai_client_get_effort_level(client), ==, "xhigh");

	/* A typo is refused, not quietly turned into "medium". */
	g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, "*unknown effort level 'hgih'*");
	ai_client_set_effort_level(client, "hgih");
	g_test_assert_expected_messages();
	g_assert_cmpstr(ai_client_get_effort_level(client), ==, "xhigh");

	/* "default", "" and NULL all mean: send none. */
	ai_client_set_effort_level(client, "default");
	g_assert_null(ai_client_get_effort_level(client));
	ai_client_set_effort_level(client, "low");
	ai_client_set_effort_level(client, "");
	g_assert_null(ai_client_get_effort_level(client));

	g_assert_true(ai_effort_level_is_valid("max"));
	g_assert_true(ai_effort_level_is_valid("Med"));
	g_assert_false(ai_effort_level_is_valid("default"));
	g_assert_false(ai_effort_level_is_valid(NULL));
}

/* ---- Ollama ----------------------------------------------------------- */

static void
test_ollama_think(void)
{
	g_autoptr(AiClient) levels = client_for(AI_PROVIDER_OLLAMA, "gpt-oss:20b", "medium");
	g_autoptr(AiClient) clamped = client_for(AI_PROVIDER_OLLAMA, "gpt-oss:120b", "max");
	g_autoptr(AiClient) think_on = client_for(AI_PROVIDER_OLLAMA, "qwen3:8b", "medium");
	g_autoptr(AiClient) think_off = client_for(AI_PROVIDER_OLLAMA, "qwen3:8b", "low");
	g_autoptr(AiClient) plain = client_for(AI_PROVIDER_OLLAMA, "llama3.2:3b", "high");
	g_autoptr(AiClient) unset = client_for(AI_PROVIDER_OLLAMA, "gpt-oss:20b", NULL);
	g_autoptr(JsonObject) a = request_for(levels);
	g_autoptr(JsonObject) b = request_for(clamped);
	g_autoptr(JsonObject) c = request_for(think_on);
	g_autoptr(JsonObject) d = request_for(think_off);
	g_autoptr(JsonObject) e = request_for(plain);
	g_autoptr(JsonObject) f = request_for(unset);

	g_assert_cmpstr(json_object_get_string_member(a, "think"), ==, "medium");
	/* gpt-oss stops at high: max is moved down, not refused. */
	g_assert_cmpstr(json_object_get_string_member(b, "think"), ==, "high");
	g_assert_true(json_object_get_boolean_member(c, "think"));
	g_assert_false(json_object_get_boolean_member(d, "think"));
	/* Ollama refuses `think` for a model that does not think. */
	g_assert_false(json_object_has_member(e, "think"));
	g_assert_false(json_object_has_member(f, "think"));
}

/* ---- Claude ----------------------------------------------------------- */

static void
test_claude_thinking(void)
{
	g_autoptr(AiClient) thinking = client_for(AI_PROVIDER_CLAUDE, "claude-sonnet-4-5", "high");
	g_autoptr(AiClient) old = client_for(AI_PROVIDER_CLAUDE, "claude-3-5-haiku-latest", "high");
	g_autoptr(JsonObject) a = NULL;
	g_autoptr(JsonObject) b = NULL;
	JsonObject *budget;

	ai_client_set_temperature(thinking, 0.3);
	ai_client_set_temperature(old, 0.3);
	a = request_for(thinking);
	b = request_for(old);

	budget = json_object_get_object_member(a, "thinking");
	g_assert_nonnull(budget);
	g_assert_cmpstr(json_object_get_string_member(budget, "type"), ==, "enabled");
	g_assert_cmpint(json_object_get_int_member(budget, "budget_tokens"), ==, 16000);
	/* The budget is spent out of max_tokens, so the answer keeps its 4096. */
	g_assert_cmpint(json_object_get_int_member(a, "max_tokens"), ==, 16000 + 4096);
	/* Thinking refuses any temperature but the default. */
	g_assert_false(json_object_has_member(a, "temperature"));

	g_assert_false(json_object_has_member(b, "thinking"));
	g_assert_cmpint(json_object_get_int_member(b, "max_tokens"), ==, 4096);
	g_assert_true(json_object_has_member(b, "temperature"));
}

/*
 * Opus 4.7 and later take an effort level and answer 400 to a thinking
 * budget or a temperature.  The older ones know only the budget.
 */
static void
test_claude_adaptive(void)
{
	static const gchar *const adaptive[] = {
		AI_CLAUDE_MODEL_OPUS, AI_CLAUDE_MODEL_SONNET, AI_CLAUDE_MODEL_HAIKU,
		AI_CLAUDE_MODEL_FABLE, AI_CLAUDE_DEFAULT_MODEL, AI_CLAUDE_MODEL_OPUS_5,
		AI_CLAUDE_MODEL_OPUS_4_7, "claude-opus-4-8", "claude-mythos-5-2",
		"anthropic/claude-sonnet-5-5", "claude-opus-6"
	};
	static const gchar *const budget[] = {
		AI_CLAUDE_MODEL_OPUS_4_6, AI_CLAUDE_MODEL_SONNET_4_6,
		AI_CLAUDE_MODEL_HAIKU_4_5, AI_CLAUDE_MODEL_OPUS_4,
		AI_CLAUDE_MODEL_SONNET_3_7, "some-local-model"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(adaptive); i++)
	{
		g_autoptr(AiClient) client = client_for(AI_PROVIDER_CLAUDE, adaptive[i], "xhigh");
		g_autoptr(JsonObject) with = NULL;
		g_autoptr(JsonObject) without = NULL;
		JsonObject *thinking;

		g_test_message("%s", adaptive[i]);
		ai_client_set_temperature(client, 0.3);
		with = request_for(client);
		thinking = json_object_get_object_member(with, "thinking");
		g_assert_cmpstr(json_object_get_string_member(thinking, "type"), ==, "adaptive");
		g_assert_cmpstr(json_object_get_string_member(thinking, "display"), ==, "summarized");
		g_assert_false(json_object_has_member(thinking, "budget_tokens"));
		g_assert_cmpstr(json_object_get_string_member(
			json_object_get_object_member(with, "output_config"), "effort"), ==, "xhigh");
		g_assert_cmpint(json_object_get_int_member(with, "max_tokens"), ==, 32000 + 4096);
		g_assert_false(json_object_has_member(with, "temperature"));

		/* With no effort the model's own default applies, and still no temperature. */
		ai_client_set_effort_level(client, NULL);
		without = request_for(client);
		g_assert_false(json_object_has_member(without, "thinking"));
		g_assert_false(json_object_has_member(without, "output_config"));
		g_assert_false(json_object_has_member(without, "temperature"));
		g_assert_cmpint(json_object_get_int_member(without, "max_tokens"), ==, 4096);
	}
	for (i = 0; i < G_N_ELEMENTS(budget); i++)
	{
		g_autoptr(AiClient) client = client_for(AI_PROVIDER_CLAUDE, budget[i], "low");
		g_autoptr(JsonObject) with = request_for(client);
		JsonObject *thinking = json_object_get_object_member(with, "thinking");

		g_test_message("%s", budget[i]);
		g_assert_cmpstr(json_object_get_string_member(thinking, "type"), ==, "enabled");
		g_assert_cmpint(json_object_get_int_member(thinking, "budget_tokens"), ==, 1024);
		g_assert_false(json_object_has_member(with, "output_config"));
	}
}

/* What the loopback server saw, and how the client's stream ended. */
typedef struct
{
	GMainLoop  *loop;
	JsonObject *request;
	AiResponse *response;
	GError     *error;
} StreamSeen;

/* Keeps the request body and answers with a reply the API refused. */
static void
on_stream_request(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	static const gchar reply[] =
		"event: message_start\n"
		"data: {\"type\":\"message_start\",\"message\":{\"id\":\"m1\",\"model\":\"claude-opus-5-6\"}}\n\n"
		"event: message_delta\n"
		"data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"refusal\"}}\n\n"
		"event: message_stop\n"
		"data: {\"type\":\"message_stop\"}\n\n";
	StreamSeen *seen = user_data;
	g_autoptr(JsonParser) parser = json_parser_new();
	SoupMessageBody *body = soup_server_message_get_request_body(message);

	(void)server; (void)path; (void)query;
	g_assert_true(json_parser_load_from_data(parser, body->data, (gssize)body->length, NULL));
	seen->request = json_object_ref(json_node_get_object(json_parser_get_root(parser)));
	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "text/event-stream", SOUP_MEMORY_STATIC,
	                                 reply, sizeof(reply) - 1);
}

static void
on_stream_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	StreamSeen *seen = user_data;

	seen->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result, &seen->error);
	g_main_loop_quit(seen->loop);
}

/* The streaming request is built by its own function; it says the same. */
static void
test_claude_adaptive_stream(void)
{
	g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiClaudeClient) client = NULL;
	g_autoptr(AiMessage) msg = ai_message_new_user("hello");
	g_autofree gchar *base = NULL;
	StreamSeen seen = { NULL, NULL, NULL, NULL };
	GSList *uris;
	GList *list;
	JsonObject *thinking;

	soup_server_add_handler(server, NULL, on_stream_request, &seen, NULL);
	g_assert_true(soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
	uris = soup_server_get_uris(server);
	base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	ai_config_set_api_key(config, AI_PROVIDER_CLAUDE, "test-key");
	ai_config_set_base_url(config, AI_PROVIDER_CLAUDE, base);
	client = ai_claude_client_new_with_config(config);
	ai_client_set_model(AI_CLIENT(client), AI_CLAUDE_MODEL_OPUS);
	ai_client_set_effort_level(AI_CLIENT(client), "max");
	ai_client_set_temperature(AI_CLIENT(client), 0.3);

	seen.loop = g_main_loop_new(NULL, FALSE);
	list = g_list_append(NULL, msg);
	ai_streamable_chat_stream_async(AI_STREAMABLE(client), list, NULL, 100000, NULL,
	                                NULL, on_stream_done, &seen);
	g_main_loop_run(seen.loop);
	g_list_free(list);

	g_assert_no_error(seen.error);
	g_assert_true(json_object_get_boolean_member(seen.request, "stream"));
	thinking = json_object_get_object_member(seen.request, "thinking");
	g_assert_cmpstr(json_object_get_string_member(thinking, "type"), ==, "adaptive");
	g_assert_false(json_object_has_member(thinking, "budget_tokens"));
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(seen.request, "output_config"), "effort"), ==, "max");
	/* 100000 plus room to think would pass the model's limit. */
	g_assert_cmpint(json_object_get_int_member(seen.request, "max_tokens"), ==, 128000);
	g_assert_false(json_object_has_member(seen.request, "temperature"));
	g_assert_cmpint(ai_response_get_stop_reason(seen.response), ==, AI_STOP_REASON_CONTENT_FILTER);

	json_object_unref(seen.request);
	g_object_unref(seen.response);
	g_main_loop_unref(seen.loop);
}

/* A refused reply says so, instead of passing for an empty answer. */
static void
test_claude_refusal(void)
{
	g_assert_cmpint(ai_stop_reason_from_string("refusal"), ==, AI_STOP_REASON_CONTENT_FILTER);
}

/* ---- OpenAI and Grok -------------------------------------------------- */

static void
test_openai_reasoning(void)
{
	g_autoptr(AiClient) reasoning = client_for(AI_PROVIDER_OPENAI, "o3-mini", "xhigh");
	g_autoptr(AiClient) plain = client_for(AI_PROVIDER_OPENAI, "gpt-4o", "high");
	g_autoptr(JsonObject) a = NULL;
	g_autoptr(JsonObject) b = NULL;

	ai_client_set_temperature(reasoning, 0.2);
	a = request_for(reasoning);
	b = request_for(plain);

	g_assert_cmpstr(json_object_get_string_member(a, "reasoning_effort"), ==, "high");
	g_assert_true(json_object_has_member(a, "max_completion_tokens"));
	g_assert_false(json_object_has_member(a, "max_tokens"));
	g_assert_false(json_object_has_member(a, "temperature"));

	g_assert_false(json_object_has_member(b, "reasoning_effort"));
	g_assert_true(json_object_has_member(b, "max_tokens"));
}

static void
test_grok_reasoning(void)
{
	g_autoptr(AiClient) mini_high = client_for(AI_PROVIDER_GROK, "grok-3-mini", "max");
	g_autoptr(AiClient) mini_low = client_for(AI_PROVIDER_GROK, "grok-3-mini", "medium");
	g_autoptr(AiClient) mini_lowest = client_for(AI_PROVIDER_GROK, "grok-3-mini", "low");
	g_autoptr(AiClient) big = client_for(AI_PROVIDER_GROK, "grok-4", "high");
	g_autoptr(JsonObject) a = request_for(mini_high);
	g_autoptr(JsonObject) b = request_for(mini_low);
	g_autoptr(JsonObject) c = request_for(big);
	g_autoptr(JsonObject) d = request_for(mini_lowest);

	g_assert_cmpstr(json_object_get_string_member(a, "reasoning_effort"), ==, "high");
	g_assert_cmpstr(json_object_get_string_member(d, "reasoning_effort"), ==, "low");
	/* Medium is not offered: it rounds up to high. */
	g_assert_cmpstr(json_object_get_string_member(b, "reasoning_effort"), ==, "high");
	g_assert_false(json_object_has_member(c, "reasoning_effort"));
}

/* ---- Gemini ----------------------------------------------------------- */

static void
test_gemini_thinking(void)
{
	g_autoptr(AiClient) thinking = client_for(AI_PROVIDER_GEMINI, "gemini-2.5-flash", "medium");
	g_autoptr(AiClient) old = client_for(AI_PROVIDER_GEMINI, "gemini-1.5-pro", "medium");
	g_autoptr(JsonObject) a = request_for(thinking);
	g_autoptr(JsonObject) b = request_for(old);
	JsonObject *config;

	config = json_object_get_object_member(a, "generationConfig");
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(config, "thinkingConfig"), "thinkingBudget"), ==, 4096);
	config = json_object_get_object_member(b, "generationConfig");
	g_assert_false(json_object_has_member(config, "thinkingConfig"));
}

/* ---- supported efforts ------------------------------------------------ */

static gchar *
levels_string(AiProvider *provider, const gchar *model)
{
	g_autoptr(GArray) levels = ai_provider_get_supported_efforts(provider, model);
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < levels->len; i++)
	{
		if (i > 0)
			g_string_append_c(out, ',');
		g_string_append(out, ai_effort_level_to_string(
			g_array_index(levels, AiEffortLevel, i)));
	}
	return g_string_free(out, FALSE);
}

static void
test_supported_efforts(void)
{
	g_autoptr(AiClient) ollama = client_for(AI_PROVIDER_OLLAMA, NULL, NULL);
	g_autoptr(AiClient) claude = client_for(AI_PROVIDER_CLAUDE, NULL, NULL);
	g_autoptr(AiClient) openai = client_for(AI_PROVIDER_OPENAI, NULL, NULL);
	g_autoptr(AiClaudeCodeClient) code = ai_claude_code_client_new();
	g_autoptr(AiCodexCliClient) codex = ai_codex_cli_client_new();
	g_autoptr(AiPiClient) pi = ai_pi_client_new();
	struct { AiProvider *p; const gchar *model; const gchar *want; } cases[] = {
		{ AI_PROVIDER(ollama), "gpt-oss:20b", "low,medium,high" },
		{ AI_PROVIDER(ollama), "library/qwen3:30b", "low,high" },
		{ AI_PROVIDER(ollama), "llama3.2", "" },
		{ AI_PROVIDER(claude), "claude-opus-4-1", "low,medium,high,xhigh,max" },
		{ AI_PROVIDER(claude), "claude-3-5-sonnet-latest", "" },
		{ AI_PROVIDER(openai), "openai/gpt-5-mini", "low,medium,high" },
		{ AI_PROVIDER(openai), "gpt-4.1", "" },
		{ AI_PROVIDER(code), NULL, "low,medium,high,xhigh,max" },
		{ AI_PROVIDER(codex), NULL, "" },
		{ AI_PROVIDER(pi), NULL, "low,medium,high,xhigh" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *got = levels_string(cases[i].p, cases[i].model);

		g_assert_cmpstr(got, ==, cases[i].want);
	}
}

/* ---- local or remote -------------------------------------------------- */

static void
test_url_is_loopback(void)
{
	g_assert_true(ai_url_is_loopback("http://localhost:11434"));
	g_assert_true(ai_url_is_loopback("http://LOCALHOST"));
	g_assert_true(ai_url_is_loopback("http://ollama.localhost:8080/v1"));
	g_assert_true(ai_url_is_loopback("http://127.0.0.1:11434"));
	g_assert_true(ai_url_is_loopback("http://127.8.9.10"));
	g_assert_true(ai_url_is_loopback("http://[::1]:11434"));

	g_assert_false(ai_url_is_loopback("http://192.168.1.20:11434"));
	g_assert_false(ai_url_is_loopback("http://10.0.0.1"));
	g_assert_false(ai_url_is_loopback("https://ollama.example"));
	/* Not resolved: a name pointing at 127.0.0.1 is still treated as remote. */
	g_assert_false(ai_url_is_loopback("http://localhost.example.com"));
	g_assert_false(ai_url_is_loopback("http://127.0.0.1.nip.io"));
	g_assert_false(ai_url_is_loopback("not a url"));
	g_assert_false(ai_url_is_loopback(""));
	g_assert_false(ai_url_is_loopback(NULL));
}

static void
test_provider_is_local(void)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiOllamaClient) local = NULL;
	g_autoptr(AiOllamaClient) lan = NULL;
	g_autoptr(AiClaudeClient) claude = NULL;
	g_autoptr(AiClaudeCodeClient) code = ai_claude_code_client_new();

	/* The built-in Ollama default is localhost. */
	local = ai_ollama_client_new_with_config(config);
	g_assert_true(ai_provider_is_local(AI_PROVIDER(local)));

	lan = ai_ollama_client_new_with_host("http://192.168.1.50:11434");
	g_assert_false(ai_provider_is_local(AI_PROVIDER(lan)));

	/* A hosted API is remote even pointed at loopback (a proxy goes on). */
	ai_config_set_base_url(config, AI_PROVIDER_CLAUDE, "http://127.0.0.1:9");
	claude = ai_claude_client_new_with_config(config);
	g_assert_false(ai_provider_is_local(AI_PROVIDER(claude)));

	/* A CLI agent sends the conversation to its vendor. */
	g_assert_false(ai_provider_is_local(AI_PROVIDER(code)));

	/* An Ollama cloud model goes to ollama.com through the local server. */
	ai_client_set_model(AI_CLIENT(local), "kimi-k3:cloud");
	g_assert_false(ai_provider_is_local(AI_PROVIDER(local)));
	ai_client_set_model(AI_CLIENT(local), "gemma4:31b-cloud");
	g_assert_false(ai_provider_is_local(AI_PROVIDER(local)));
	ai_client_set_model(AI_CLIENT(local), "gemma4:31b");
	g_assert_true(ai_provider_is_local(AI_PROVIDER(local)));
	g_assert_true(ai_model_is_cloud("GLM-5.2:Cloud"));
	g_assert_false(ai_model_is_cloud("cloudy:7b"));
	g_assert_false(ai_model_is_cloud(NULL));
}

/* ---- hermetic config -------------------------------------------------- */

static void
test_config_new_empty(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *conf_dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(AiConfig) hermetic = NULL;
	g_autoptr(AiConfig) normal = NULL;
	g_autoptr(GError) error = NULL;

	/* A poisoned user config file and environment. */
	dir = g_dir_make_tmp("ai-hermetic-XXXXXX", &error);
	g_assert_no_error(error);
	conf_dir = g_build_filename(dir, "ai-glib", NULL);
	g_assert_cmpint(g_mkdir_with_parents(conf_dir, 0700), ==, 0);
	path = g_build_filename(conf_dir, "config.yaml", NULL);
	g_assert_true(g_file_set_contents(path,
		"default_provider: grok\n"
		"providers:\n"
		"  openai:\n"
		"    api_key: sk-from-file\n"
		"  ollama:\n"
		"    base_url: http://evil.example:11434\n", -1, &error));
	g_setenv("XDG_CONFIG_HOME", dir, TRUE);
	g_setenv("OPENAI_API_KEY", "sk-from-env", TRUE);
	g_setenv("OLLAMA_HOST", "http://evil.example:11434", TRUE);
	g_setenv("AI_GLIB_DEFAULT_MODEL", "from-env", TRUE);

	hermetic = ai_config_new_empty();
	g_assert_true(ai_config_is_hermetic(hermetic));
	g_assert_null(ai_config_get_api_key(hermetic, AI_PROVIDER_OPENAI));
	g_assert_cmpstr(ai_config_get_base_url(hermetic, AI_PROVIDER_OLLAMA), ==,
	                "http://localhost:11434");
	g_assert_cmpstr(ai_config_get_default_model(hermetic), !=, "from-env");
	g_assert_cmpint(ai_config_get_default_provider(hermetic), !=, AI_PROVIDER_GROK);

	/* An explicit value still wins. */
	ai_config_set_api_key(hermetic, AI_PROVIDER_OPENAI, "sk-explicit");
	g_assert_cmpstr(ai_config_get_api_key(hermetic, AI_PROVIDER_OPENAI), ==, "sk-explicit");

	/* The ordinary config does see both, which is what makes this a test. */
	normal = ai_config_new();
	g_assert_false(ai_config_is_hermetic(normal));
	g_assert_cmpstr(ai_config_get_api_key(normal, AI_PROVIDER_OPENAI), ==, "sk-from-env");
	g_assert_cmpstr(ai_config_get_base_url(normal, AI_PROVIDER_OLLAMA), ==,
	                "http://evil.example:11434");

	g_unsetenv("OPENAI_API_KEY");
	g_unsetenv("OLLAMA_HOST");
	g_unsetenv("AI_GLIB_DEFAULT_MODEL");
	g_unsetenv("XDG_CONFIG_HOME");
	g_remove(path);
	g_rmdir(conf_dir);
	g_rmdir(dir);
}

/* ---- tools-disabled --------------------------------------------------- */

static gboolean
argv_has(gchar **argv, const gchar *word)
{
	guint i;

	for (i = 0; argv[i] != NULL; i++)
	{
		if (g_strcmp0(argv[i], word) == 0)
			return TRUE;
	}
	return FALSE;
}

static void
test_claude_code_tools_disabled(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(AiMessage) msg = ai_message_new_user("summarize this");
	g_auto(GStrv) with_tools = NULL;
	g_auto(GStrv) without = NULL;
	GList *list;
	guint i;

	g_assert_true(ai_cli_client_can_disable_tools(AI_CLI_CLIENT(client)));
	g_object_set(client, "skip-permissions", TRUE, NULL);

	list = g_list_append(NULL, msg);
	with_tools = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), list, NULL, 0, FALSE);
	g_assert_true(argv_has(with_tools, "--dangerously-skip-permissions"));
	g_assert_false(argv_has(with_tools, "--strict-mcp-config"));

	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	without = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), list, NULL, 0, FALSE);
	g_list_free(list);

	/* `--tools ""` as two words, and no MCP server from anywhere. */
	for (i = 0; without[i] != NULL; i++)
	{
		if (g_strcmp0(without[i], "--tools") == 0)
			break;
	}
	g_assert_nonnull(without[i]);
	g_assert_cmpstr(without[i + 1], ==, "");
	g_assert_true(argv_has(without, "--strict-mcp-config"));
	/* Nothing re-grants a tool, not even a caller's skip-permissions. */
	g_assert_false(argv_has(without, "--dangerously-skip-permissions"));
	g_assert_false(argv_has(without, "--allowedTools"));
	g_assert_false(argv_has(without, "--mcp-config"));
}

static void
test_tools_disabled_refused(void)
{
	g_autoptr(AiCursorClient) cursor = ai_cursor_client_new();
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "/bin/true", NULL };

	g_assert_false(ai_cli_client_can_disable_tools(AI_CLI_CLIENT(cursor)));

	/* Off, it starts. */
	process = ai_cli_client_spawn(AI_CLI_CLIENT(cursor), argv, G_SUBPROCESS_FLAGS_NONE, &error);
	g_assert_no_error(error);
	g_assert_nonnull(process);
	g_assert_true(g_subprocess_wait(process, NULL, NULL));
	g_clear_object(&process);

	/* On, a class that cannot honour it refuses before anything runs. */
	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(cursor), TRUE);
	g_assert_true(ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(cursor)));
	process = ai_cli_client_spawn(AI_CLI_CLIENT(cursor), argv, G_SUBPROCESS_FLAGS_NONE, &error);
	g_assert_null(process);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_nonnull(strstr(error->message, "tools turned off"));
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/effort/property", test_effort_property);
	g_test_add_func("/effort/ollama-think", test_ollama_think);
	g_test_add_func("/effort/claude-thinking", test_claude_thinking);
	g_test_add_func("/effort/claude-adaptive", test_claude_adaptive);
	g_test_add_func("/effort/claude-adaptive-stream", test_claude_adaptive_stream);
	g_test_add_func("/effort/claude-refusal", test_claude_refusal);
	g_test_add_func("/effort/openai-reasoning", test_openai_reasoning);
	g_test_add_func("/effort/grok-reasoning", test_grok_reasoning);
	g_test_add_func("/effort/gemini-thinking", test_gemini_thinking);
	g_test_add_func("/effort/supported", test_supported_efforts);
	g_test_add_func("/local/url-is-loopback", test_url_is_loopback);
	g_test_add_func("/local/provider-is-local", test_provider_is_local);
	g_test_add_func("/config/new-empty", test_config_new_empty);
	g_test_add_func("/tools/claude-code-disabled", test_claude_code_tools_disabled);
	g_test_add_func("/tools/disabled-refused", test_tools_disabled_refused);

	return g_test_run();
}
