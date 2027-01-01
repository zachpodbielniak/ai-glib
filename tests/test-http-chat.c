/*
 * test-http-chat.c - The HTTP providers' async chat and streaming paths
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * These paths had no test at all until now, and that is exactly why every
 * one of them leaked a GTask -- and, through it, the client, its AiConfig
 * and their strings -- for as long as they did.  test-image-generator.c was
 * the only test that ran a provider against a real server, so only the
 * image-generation leaks were ever caught.
 *
 * The assertions here are deliberately modest.  What earns its keep is that
 * the code *executes* inside a leak-checked binary: `make test ASAN=1` now
 * walks a real request and a real SSE stream through each provider, and any
 * reference dropped on the floor along the way shows up as a failure rather
 * than surviving another year.
 *
 * All five HTTP providers are covered, because their wire formats are
 * genuinely different code rather than one parser with five URLs:
 *
 *   openai, grok   choices[] JSON; SSE with bare `data:` frames
 *   claude         content[]; SSE with named `event:` frames
 *   gemini         candidates[].content.parts[]; camelCase usageMetadata
 *   ollama         a single message object; NDJSON, no `data:` prefix at all
 */

#include <glib.h>
#include <libsoup/soup.h>

#include "ai-glib.h"
#include "core/ai-error.h"

#include "test-server.h"

/* ------------------------------------------------------------------ */
/* Fixtures                                                            */
/* ------------------------------------------------------------------ */

static const gchar *openai_ok_body =
	"{\"id\":\"chatcmpl-1\",\"model\":\"gpt-4o\",\"choices\":[{\"index\":0,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"the reply\"},"
	"\"finish_reason\":\"stop\"}],"
	"\"usage\":{\"prompt_tokens\":11,\"completion_tokens\":7}}";

static const gchar *claude_ok_body =
	"{\"id\":\"msg_1\",\"type\":\"message\",\"role\":\"assistant\","
	"\"model\":\"claude-sonnet-5\","
	"\"content\":[{\"type\":\"text\",\"text\":\"the reply\"}],"
	"\"stop_reason\":\"end_turn\","
	"\"usage\":{\"input_tokens\":11,\"output_tokens\":7}}";

static const gchar *grok_ok_body =
	"{\"id\":\"grok-1\",\"model\":\"grok-4\",\"choices\":[{\"index\":0,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"the reply\"},"
	"\"finish_reason\":\"stop\"}],"
	"\"usage\":{\"prompt_tokens\":11,\"completion_tokens\":7}}";

/* Gemini answers in candidates[].content.parts[], counts in camelCase. */
static const gchar *gemini_ok_body =
	"{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"the reply\"}]},"
	"\"finishReason\":\"STOP\"}],"
	"\"usageMetadata\":{\"promptTokenCount\":11,\"candidatesTokenCount\":7}}";

/* Ollama answers with one message object and its own token counts. */
static const gchar *ollama_ok_body =
	"{\"model\":\"llama3.2\",\"done\":true,\"done_reason\":\"stop\","
	"\"message\":{\"role\":\"assistant\",\"content\":\"the reply\"},"
	"\"prompt_eval_count\":11,\"eval_count\":7}";

/* SSE, as each provider actually receives it. */
static const gchar *openai_sse_body =
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"role\":\"assistant\"}}]}\n\n"
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"strea\"}}]}\n\n"
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"ming\"}}]}\n\n"
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
	"data: [DONE]\n\n";

static const gchar *claude_sse_body =
	"event: message_start\n"
	"data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\","
	"\"model\":\"claude-sonnet-5\",\"usage\":{\"input_tokens\":11}}}\n\n"
	"event: content_block_start\n"
	"data: {\"type\":\"content_block_start\",\"index\":0,"
	"\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
	"event: content_block_delta\n"
	"data: {\"type\":\"content_block_delta\",\"index\":0,"
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"strea\"}}\n\n"
	"event: content_block_delta\n"
	"data: {\"type\":\"content_block_delta\",\"index\":0,"
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"ming\"}}\n\n"
	"event: content_block_stop\n"
	"data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
	"event: message_delta\n"
	"data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
	"\"usage\":{\"output_tokens\":7}}\n\n"
	"event: message_stop\n"
	"data: {\"type\":\"message_stop\"}\n\n";

/* grok speaks OpenAI's SSE dialect. */
static const gchar *grok_sse_body =
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"strea\"}}]}\n\n"
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"ming\"}}]}\n\n"
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
	"data: [DONE]\n\n";

/* Gemini streams whole candidate objects behind `data:`, not deltas. */
static const gchar *gemini_sse_body =
	"data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"strea\"}]}}]}\n\n"
	"data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"ming\"}]}}]}\n\n"
	"data: {\"candidates\":[{\"content\":{\"parts\":[]},\"finishReason\":\"STOP\"}],"
	"\"usageMetadata\":{\"promptTokenCount\":11,\"candidatesTokenCount\":7}}\n\n";

/*
 * Ollama is NDJSON, not SSE: one complete JSON object per line, no `data:`
 * prefix at all.  A different reader, so it needs its own pass.
 */
static const gchar *ollama_ndjson_body =
	"{\"model\":\"llama3.2\",\"done\":false,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"strea\"}}\n"
	"{\"model\":\"llama3.2\",\"done\":false,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"ming\"}}\n"
	"{\"model\":\"llama3.2\",\"done\":true,\"done_reason\":\"stop\","
	"\"message\":{\"role\":\"assistant\",\"content\":\"\"},"
	"\"prompt_eval_count\":11,\"eval_count\":7}\n";

/* ------------------------------------------------------------------ */
/* Clients                                                             */
/* ------------------------------------------------------------------ */

static AiOpenAIClient *
make_openai(TServer *ts)
{
	g_autoptr(AiConfig) config = ai_config_new();

	ai_config_set_base_url(config, AI_PROVIDER_OPENAI, ts->base_url);
	ai_config_set_api_key(config, AI_PROVIDER_OPENAI, "test-key");
	ai_config_set_max_retries(config, 0);

	return ai_openai_client_new_with_config(config);
}

static AiClaudeClient *
make_claude(TServer *ts)
{
	g_autoptr(AiConfig) config = ai_config_new();

	ai_config_set_base_url(config, AI_PROVIDER_CLAUDE, ts->base_url);
	ai_config_set_api_key(config, AI_PROVIDER_CLAUDE, "test-key");
	ai_config_set_max_retries(config, 0);

	return ai_claude_client_new_with_config(config);
}

static AiGrokClient *
make_grok(TServer *ts)
{
	g_autoptr(AiConfig) config = ai_config_new();

	ai_config_set_base_url(config, AI_PROVIDER_GROK, ts->base_url);
	ai_config_set_api_key(config, AI_PROVIDER_GROK, "test-key");
	ai_config_set_max_retries(config, 0);

	return ai_grok_client_new_with_config(config);
}

static AiGeminiClient *
make_gemini(TServer *ts)
{
	g_autoptr(AiConfig) config = ai_config_new();

	ai_config_set_base_url(config, AI_PROVIDER_GEMINI, ts->base_url);
	ai_config_set_api_key(config, AI_PROVIDER_GEMINI, "test-key");
	ai_config_set_max_retries(config, 0);

	return ai_gemini_client_new_with_config(config);
}

/* Ollama is local and unauthenticated by default; no key to set. */
static AiOllamaClient *
make_ollama(TServer *ts)
{
	g_autoptr(AiConfig) config = ai_config_new();

	ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, ts->base_url);
	ai_config_set_max_retries(config, 0);

	return ai_ollama_client_new_with_config(config);
}

/* ------------------------------------------------------------------ */
/* Driving one turn                                                    */
/* ------------------------------------------------------------------ */

typedef struct
{
	GMainLoop  *loop;
	AiResponse *response;
	GError     *error;

	GString    *deltas;       /* every ::delta concatenated */
	guint       starts;
	guint       ends;
	gboolean    done;
} Turn;

static Turn *
turn_new(void)
{
	Turn *turn = g_new0(Turn, 1);

	turn->loop = g_main_loop_new(NULL, FALSE);
	turn->deltas = g_string_new(NULL);

	return turn;
}

static void
turn_free(Turn *turn)
{
	g_main_loop_unref(turn->loop);
	g_string_free(turn->deltas, TRUE);
	g_clear_object(&turn->response);
	g_clear_error(&turn->error);
	g_free(turn);
}

static void
on_chat_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Turn *turn = user_data;

	turn->response = ai_provider_chat_finish(AI_PROVIDER(source), result,
	                                         &turn->error);
	turn->done = TRUE;
	g_main_loop_quit(turn->loop);
}

static void
on_stream_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Turn *turn = user_data;

	turn->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
	                                                  result, &turn->error);
	turn->done = TRUE;
	g_main_loop_quit(turn->loop);
}

static void on_delta(GObject *s, const gchar *text, gpointer d)
{ (void)s; g_string_append(((Turn *)d)->deltas, text); }

static void on_stream_start(GObject *s, gpointer d)
{ (void)s; ((Turn *)d)->starts++; }

static void on_stream_end(GObject *s, GObject *r, gpointer d)
{ (void)s; (void)r; ((Turn *)d)->ends++; }

/* One non-streaming turn, run to completion. */
static Turn *
chat_once(gpointer client, GCancellable *cancellable)
{
	Turn *turn = turn_new();
	g_autoptr(AiMessage) msg = ai_message_new_user("hello");
	GList *messages = g_list_append(NULL, msg);

	ai_provider_chat_async(AI_PROVIDER(client), messages, "be brief", 64,
	                       NULL, cancellable, on_chat_done, turn);
	g_main_loop_run(turn->loop);

	g_list_free(messages);

	return turn;
}

/* One streaming turn, with the signals collected. */
static Turn *
stream_once(gpointer client, GCancellable *cancellable)
{
	Turn *turn = turn_new();
	g_autoptr(AiMessage) msg = ai_message_new_user("hello");
	GList *messages = g_list_append(NULL, msg);

	g_signal_connect(client, "delta", G_CALLBACK(on_delta), turn);
	g_signal_connect(client, "stream-start", G_CALLBACK(on_stream_start), turn);
	g_signal_connect(client, "stream-end", G_CALLBACK(on_stream_end), turn);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages,
	                                "be brief", 64, NULL, cancellable,
	                                on_stream_done, turn);
	g_main_loop_run(turn->loop);

	g_signal_handlers_disconnect_by_data(client, turn);
	g_list_free(messages);

	return turn;
}

/* ------------------------------------------------------------------ */
/* OpenAI                                                              */
/* ------------------------------------------------------------------ */

static void
test_openai_chat_round_trip(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *auth = NULL;

	tserver_set_response(ts, SOUP_STATUS_OK, openai_ok_body);
	client = make_openai(ts);

	turn = chat_once(client, NULL);

	g_assert_no_error(turn->error);
	g_assert_nonnull(turn->response);

	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "the reply");

	/* The request really went on the wire, to the right place. */
	g_assert_cmpuint(tserver_hits(ts), ==, 1);
	path = tserver_dup_last_path(ts);
	g_assert_cmpstr(path, ==, "/v1/chat/completions");

	auth = tserver_dup_header(ts, "Authorization");
	g_assert_cmpstr(auth, ==, "Bearer test-key");

	turn_free(turn);
	tserver_free(ts);
}

static void
test_openai_chat_sends_the_prompt(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;
	g_autofree gchar *body = NULL;

	tserver_set_response(ts, SOUP_STATUS_OK, openai_ok_body);
	client = make_openai(ts);

	turn = chat_once(client, NULL);
	g_assert_no_error(turn->error);

	body = tserver_dup_last_body(ts);
	g_assert_nonnull(body);
	g_assert_nonnull(strstr(body, "hello"));
	g_assert_nonnull(strstr(body, "be brief"));

	turn_free(turn);
	tserver_free(ts);
}

static void
test_openai_chat_usage(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;
	AiUsage *usage;

	tserver_set_response(ts, SOUP_STATUS_OK, openai_ok_body);
	client = make_openai(ts);

	turn = chat_once(client, NULL);
	g_assert_no_error(turn->error);

	usage = ai_response_get_usage(turn->response);
	g_assert_nonnull(usage);
	g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, 11);
	g_assert_cmpint(ai_usage_get_output_tokens(usage), ==, 7);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_openai_stream_deltas(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          openai_sse_body);
	client = make_openai(ts);

	turn = stream_once(client, NULL);

	g_assert_no_error(turn->error);
	g_assert_nonnull(turn->response);

	/* The deltas arrived in order and assembled into the answer. */
	g_assert_cmpstr(turn->deltas->str, ==, "streaming");
	g_assert_cmpuint(turn->starts, ==, 1);
	g_assert_cmpuint(turn->ends, ==, 1);

	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "streaming");

	turn_free(turn);
	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Claude                                                              */
/* ------------------------------------------------------------------ */

static void
test_claude_chat_round_trip(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *key = NULL;

	tserver_set_response(ts, SOUP_STATUS_OK, claude_ok_body);
	client = make_claude(ts);

	turn = chat_once(client, NULL);

	g_assert_no_error(turn->error);
	g_assert_nonnull(turn->response);

	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "the reply");

	path = tserver_dup_last_path(ts);
	g_assert_cmpstr(path, ==, "/v1/messages");

	/* Anthropic authenticates by x-api-key, not Authorization. */
	key = tserver_dup_header(ts, "x-api-key");
	g_assert_cmpstr(key, ==, "test-key");

	turn_free(turn);
	tserver_free(ts);
}

static void
test_claude_chat_stop_reason(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	Turn *turn;

	tserver_set_response(ts, SOUP_STATUS_OK, claude_ok_body);
	client = make_claude(ts);

	turn = chat_once(client, NULL);
	g_assert_no_error(turn->error);

	g_assert_cmpint(ai_response_get_stop_reason(turn->response), ==,
	                AI_STOP_REASON_END_TURN);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_claude_stream_deltas(void)
{
	/*
	 * Anthropic's SSE is a different shape from OpenAI's -- named event:
	 * frames rather than bare data: lines -- and a different decoder, so it
	 * needs its own pass.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          claude_sse_body);
	client = make_claude(ts);

	turn = stream_once(client, NULL);

	g_assert_no_error(turn->error);
	g_assert_nonnull(turn->response);

	g_assert_cmpstr(turn->deltas->str, ==, "streaming");
	g_assert_cmpuint(turn->starts, ==, 1);
	g_assert_cmpuint(turn->ends, ==, 1);

	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "streaming");

	turn_free(turn);
	tserver_free(ts);
}

/*
 * SSE as the spec allows it rather than as Anthropic happens to send it
 * (VENTURE #913): `event:` and `data:` with no space after the colon, a
 * content block started again before its stop (the unstopped ones are
 * dropped, and under ASAN=1 must not leak), and an event whose data spans lines.
 */
static const gchar *claude_sse_loose_body =
	"event:message_start\n"
	"data:{\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\","
	"\"model\":\"claude-sonnet-5\",\"usage\":{\"input_tokens\":11}}}\n\n"
	"event: content_block_start\n"
	"data: {\"type\":\"content_block_start\",\"index\":0,"
	"\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
	"event: content_block_delta\n"
	"data: {\"type\":\"content_block_delta\",\"index\":0,"
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"lost\"}}\n\n"
	"event: content_block_start\n"
	"data: {\"type\":\"content_block_start\",\"index\":1,"
	"\"content_block\":{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"x\"}}\n\n"
	"event: content_block_start\n"
	"data: {\"type\":\"content_block_start\",\"index\":2,"
	"\"content_block\":{\"type\":\"tool_use\",\"id\":\"t2\",\"name\":\"y\"}}\n\n"
	"event: content_block_start\n"
	"data: {\"type\":\"content_block_start\",\"index\":3,"
	"\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
	"event: content_block_delta\n"
	"data: {\"type\":\"content_block_delta\",\"index\":3,"
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"kept\"}}\n\n"
	"event: content_block_stop\n"
	"data: {\"type\":\"content_block_stop\",\"index\":3}\n\n"
	"event: message_delta\n"
	"data: {\"type\":\"message_delta\",\n"
	"data:  \"delta\":{\"stop_reason\":\"end_turn\"},\n"
	"data:  \"usage\":{\"output_tokens\":7}}\n\n"
	"event: message_stop\n"
	"data: {\"type\":\"message_stop\"}\n\n";

/*
 * Data lines join with a newline, so a value split across two lines is
 * not run together into another value: `1` and `2` are not `12`.
 */
static const gchar *claude_sse_split_body =
	"event: message_start\n"
	"data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\","
	"\"model\":\"claude-sonnet-5\",\"usage\":{\"input_tokens\":11}}}\n\n"
	"event: content_block_start\n"
	"data: {\"type\":\"content_block_start\",\"index\":0,"
	"\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
	"event: content_block_delta\n"
	"data: {\"type\":\"content_block_delta\",\"index\":0,"
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
	"event: content_block_stop\n"
	"data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
	"event: message_delta\n"
	"data: {\"type\":\"message_delta\",\"usage\":{\"output_tokens\":1\n"
	"data: 2}}\n\n"
	"event: message_stop\n"
	"data: {\"type\":\"message_stop\"}\n\n";

static void
test_claude_stream_loose_sse(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;
	AiUsage *usage;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          claude_sse_loose_body);
	client = make_claude(ts);
	turn = stream_once(client, NULL);
	g_assert_no_error(turn->error);
	g_assert_nonnull(turn->response);

	/* message_start was read, so the model is known */
	g_assert_cmpstr(ai_response_get_model(turn->response), ==,
	                "claude-sonnet-5");
	/* the unstopped blocks are dropped; the stopped one is kept */
	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "kept");
	g_assert_false(ai_response_has_tool_use(turn->response));
	/* the three-line message_delta was read */
	usage = ai_response_get_usage(turn->response);
	g_assert_nonnull(usage);
	g_assert_cmpint(ai_usage_get_output_tokens(usage), ==, 7);
	turn_free(turn);
	tserver_free(ts);
}

static void
test_claude_stream_split_data(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	Turn *turn;
	AiUsage *usage;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          claude_sse_split_body);
	client = make_claude(ts);
	turn = stream_once(client, NULL);
	g_assert_no_error(turn->error);
	g_assert_nonnull(turn->response);

	/* "1\n2}}" is not JSON, so the event is dropped rather than misread */
	usage = ai_response_get_usage(turn->response);
	if (usage != NULL)
		g_assert_cmpint(ai_usage_get_output_tokens(usage), !=, 12);
	turn_free(turn);
	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Grok                                                                */
/* ------------------------------------------------------------------ */

static void
test_grok_chat_round_trip(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiGrokClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *auth = NULL;
	g_autofree gchar *body = NULL;

	tserver_set_response(ts, SOUP_STATUS_OK, grok_ok_body);
	client = make_grok(ts);

	turn = chat_once(client, NULL);

	g_assert_no_error(turn->error);
	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "the reply");

	path = tserver_dup_last_path(ts);
	g_assert_cmpstr(path, ==, "/v1/chat/completions");

	auth = tserver_dup_header(ts, "Authorization");
	g_assert_cmpstr(auth, ==, "Bearer test-key");

	/* The unset model is the flagship, not a leftover 4.3/4.6 id. */
	body = tserver_dup_last_body(ts);
	g_assert_nonnull(body);
	g_assert_nonnull(strstr(body, "grok-4.7"));

	turn_free(turn);
	tserver_free(ts);
}

static void
test_grok_stream_deltas(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiGrokClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          grok_sse_body);
	client = make_grok(ts);

	turn = stream_once(client, NULL);

	g_assert_no_error(turn->error);
	g_assert_cmpstr(turn->deltas->str, ==, "streaming");
	g_assert_cmpuint(turn->ends, ==, 1);

	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "streaming");

	turn_free(turn);
	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Gemini                                                              */
/* ------------------------------------------------------------------ */

static void
test_gemini_chat_round_trip(void)
{
	/*
	 * Gemini's shape shares nothing with the other four: the answer is in
	 * candidates[].content.parts[] and the token counts are camelCase under
	 * usageMetadata.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiGeminiClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	AiUsage *usage;

	tserver_set_response(ts, SOUP_STATUS_OK, gemini_ok_body);
	client = make_gemini(ts);

	turn = chat_once(client, NULL);

	g_assert_no_error(turn->error);
	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "the reply");

	/* The model name is part of the path, not the body. */
	path = tserver_dup_last_path(ts);
	g_assert_nonnull(path);
	g_assert_nonnull(strstr(path, "/v1beta/models/"));
	g_assert_nonnull(strstr(path, ":generateContent"));

	usage = ai_response_get_usage(turn->response);
	g_assert_nonnull(usage);
	g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, 11);
	g_assert_cmpint(ai_usage_get_output_tokens(usage), ==, 7);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_gemini_key_in_header_not_url(void)
{
	/*
	 * A URL-embedded credential leaks into proxy logs, browser history and
	 * crash reports.  The image path was moved to x-goog-api-key for that
	 * reason and carries the same assertion; chat and streaming were missed
	 * at the time and put the key in ?key= right up until this test.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiGeminiClient) client = NULL;
	Turn *turn;
	g_autofree gchar *key = NULL;
	g_autofree gchar *path = NULL;

	tserver_set_response(ts, SOUP_STATUS_OK, gemini_ok_body);
	client = make_gemini(ts);

	turn = chat_once(client, NULL);
	g_assert_no_error(turn->error);

	key = tserver_dup_header(ts, "x-goog-api-key");
	g_assert_cmpstr(key, ==, "test-key");

	path = tserver_dup_last_path(ts);
	g_assert_null(strstr(path, "test-key"));

	g_mutex_lock(&ts->lock);
	if (ts->last_query != NULL)
	{
		g_assert_null(strstr(ts->last_query, "test-key"));
	}
	g_mutex_unlock(&ts->lock);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_gemini_stream_deltas(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiGeminiClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          gemini_sse_body);
	client = make_gemini(ts);

	turn = stream_once(client, NULL);

	g_assert_no_error(turn->error);
	g_assert_cmpstr(turn->deltas->str, ==, "streaming");

	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "streaming");

	turn_free(turn);
	tserver_free(ts);
}

static void
test_gemini_stream_key_in_header(void)
{
	/*
	 * The streaming path builds its own SoupMessage rather than going
	 * through AiClient's, so it authenticates separately -- and would have
	 * been left behind by a fix that only touched the shared path.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiGeminiClient) client = NULL;
	Turn *turn;
	g_autofree gchar *key = NULL;
	g_autofree gchar *path = NULL;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          gemini_sse_body);
	client = make_gemini(ts);

	turn = stream_once(client, NULL);
	g_assert_no_error(turn->error);

	key = tserver_dup_header(ts, "x-goog-api-key");
	g_assert_cmpstr(key, ==, "test-key");

	path = tserver_dup_last_path(ts);
	g_assert_null(strstr(path, "test-key"));

	turn_free(turn);
	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Ollama                                                              */
/* ------------------------------------------------------------------ */

static void
test_ollama_chat_round_trip(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOllamaClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;

	tserver_set_response(ts, SOUP_STATUS_OK, ollama_ok_body);
	client = make_ollama(ts);

	turn = chat_once(client, NULL);

	g_assert_no_error(turn->error);
	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "the reply");

	path = tserver_dup_last_path(ts);
	g_assert_cmpstr(path, ==, "/api/chat");

	turn_free(turn);
	tserver_free(ts);
}

static void
test_ollama_chat_usage(void)
{
	/* Ollama names its counts prompt_eval_count / eval_count. */
	TServer *ts = tserver_new();
	g_autoptr(AiOllamaClient) client = NULL;
	Turn *turn;
	AiUsage *usage;

	tserver_set_response(ts, SOUP_STATUS_OK, ollama_ok_body);
	client = make_ollama(ts);

	turn = chat_once(client, NULL);
	g_assert_no_error(turn->error);

	usage = ai_response_get_usage(turn->response);
	g_assert_nonnull(usage);
	g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, 11);
	g_assert_cmpint(ai_usage_get_output_tokens(usage), ==, 7);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_ollama_stream_ndjson(void)
{
	/*
	 * NDJSON rather than SSE -- one complete object per line and no `data:`
	 * prefix -- so this exercises a genuinely different reader from the
	 * other four.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiOllamaClient) client = NULL;
	Turn *turn;
	g_autofree gchar *text = NULL;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "application/x-ndjson",
	                          ollama_ndjson_body);
	client = make_ollama(ts);

	turn = stream_once(client, NULL);

	g_assert_no_error(turn->error);
	g_assert_cmpstr(turn->deltas->str, ==, "streaming");

	text = ai_response_get_text(turn->response);
	g_assert_cmpstr(text, ==, "streaming");

	turn_free(turn);
	tserver_free(ts);
}

/*
 * Tool calls can arrive in any chunk. Current Ollama sends them in a chunk
 * of their own and ends with an empty `done` message -- this is the exact
 * shape a live call received -- and a reader that looked only at the final
 * message lost the call, ending the turn with nothing to say. Older builds
 * put them on the final message; that must keep working.
 */
static const gchar *ollama_tool_early_body =
	"{\"model\":\"gemma4\",\"done\":false,\"message\":{\"role\":\"assistant\","
	"\"content\":\"\",\"tool_calls\":[{\"id\":\"call_kbvrtu6b\",\"function\":"
	"{\"index\":0,\"name\":\"grep\",\"arguments\":{\"pattern\":\"garden\"}}}]}}\n"
	"{\"model\":\"gemma4\",\"done\":false,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"\"}}\n"
	"{\"model\":\"gemma4\",\"done\":true,\"done_reason\":\"stop\","
	"\"message\":{\"role\":\"assistant\",\"content\":\"\"},"
	"\"prompt_eval_count\":138,\"eval_count\":13}\n";
static const gchar *ollama_tool_final_body =
	"{\"model\":\"llama3.2\",\"done\":true,\"done_reason\":\"stop\","
	"\"message\":{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":"
	"[{\"function\":{\"name\":\"grep\",\"arguments\":{\"pattern\":\"garden\"}}}]},"
	"\"prompt_eval_count\":11,\"eval_count\":7}\n";

static void
test_ollama_stream_tool_calls(gconstpointer data)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOllamaClient) client = NULL;
	Turn *turn;
	GList *l;
	guint tools = 0;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "application/x-ndjson", data);
	client = make_ollama(ts);
	turn = stream_once(client, NULL);

	g_assert_no_error(turn->error);
	g_assert_nonnull(turn->response);
	for (l = ai_response_get_content_blocks(turn->response); l != NULL; l = l->next) {
		if (!AI_IS_TOOL_USE(l->data))
			continue;
		tools++;
		g_assert_cmpstr(ai_tool_use_get_name(l->data), ==, "grep");
		g_assert_cmpstr(json_object_get_string_member(
			json_node_get_object(ai_tool_use_get_input(l->data)), "pattern"), ==, "garden");
	}
	g_assert_cmpuint(tools, ==, 1);
	g_assert_cmpint(ai_response_get_stop_reason(turn->response), ==,
	                AI_STOP_REASON_TOOL_USE);

	turn_free(turn);
	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Failure paths                                                       */
/* ------------------------------------------------------------------ */

static void
test_chat_http_error(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;

	tserver_set_response(ts, 500, "{\"error\":{\"message\":\"boom\"}}");
	client = make_openai(ts);

	turn = chat_once(client, NULL);

	g_assert_null(turn->response);
	g_assert_nonnull(turn->error);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_chat_unauthorized(void)
{
	/* 401 has its own mapping, and a caller branches on the code. */
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	Turn *turn;

	tserver_set_response(ts, 401,
	                     "{\"type\":\"error\",\"error\":"
	                     "{\"type\":\"authentication_error\",\"message\":\"nope\"}}");
	client = make_claude(ts);

	turn = chat_once(client, NULL);

	g_assert_null(turn->response);
	g_assert_error(turn->error, AI_ERROR, AI_ERROR_INVALID_API_KEY);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_chat_rate_limited(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	Turn *turn;

	tserver_set_response(ts, 429,
	                     "{\"type\":\"error\",\"error\":"
	                     "{\"type\":\"rate_limit_error\",\"message\":\"slow\"}}");
	client = make_claude(ts);

	turn = chat_once(client, NULL);

	g_assert_null(turn->response);
	g_assert_error(turn->error, AI_ERROR, AI_ERROR_RATE_LIMITED);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_chat_malformed_json(void)
{
	/*
	 * A 200 whose body is not JSON at all. The parser has to fail rather
	 * than crash -- server output is untrusted even when the status is not.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;

	tserver_set_response(ts, SOUP_STATUS_OK, "not json {{{");
	client = make_openai(ts);

	turn = chat_once(client, NULL);

	g_assert_null(turn->response);
	g_assert_nonnull(turn->error);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_chat_empty_body(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;

	tserver_set_response(ts, SOUP_STATUS_OK, "");
	client = make_openai(ts);

	turn = chat_once(client, NULL);

	g_assert_null(turn->response);
	g_assert_nonnull(turn->error);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_chat_null_json_body(void)
{
	/*
	 * A bare `null` parses fine and yields a NULL root, which every parser
	 * used to hand straight to JSON_NODE_HOLDS_OBJECT() -- a critical, and
	 * fatal under GTest. Kept here as a live regression check.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;

	tserver_set_response(ts, SOUP_STATUS_OK, "null");
	client = make_openai(ts);

	turn = chat_once(client, NULL);

	g_assert_null(turn->response);
	g_assert_nonnull(turn->error);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_stream_http_error(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	Turn *turn;

	tserver_set_response(ts, 500, "{\"error\":{\"message\":\"boom\"}}");
	client = make_openai(ts);

	turn = stream_once(client, NULL);

	g_assert_null(turn->response);
	g_assert_nonnull(turn->error);

	/* Nothing was streamed, so no end was claimed either. */
	g_assert_cmpuint(turn->ends, ==, 0);

	turn_free(turn);
	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Cancellation                                                        */
/* ------------------------------------------------------------------ */

static gboolean
cancel_now(gpointer user_data)
{
	g_cancellable_cancel(G_CANCELLABLE(user_data));

	return G_SOURCE_REMOVE;
}

static void
test_chat_cancelled_mid_request(void)
{
	/*
	 * The server stalls, the caller gives up. This is the path where a
	 * leaked task is easiest to introduce, because the completion handler
	 * takes an early return.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	Turn *turn;

	tserver_set_response(ts, SOUP_STATUS_OK, openai_ok_body);
	tserver_set_delay(ts, 400);
	client = make_openai(ts);

	g_timeout_add(60, cancel_now, cancellable);

	turn = chat_once(client, cancellable);

	g_assert_null(turn->response);
	g_assert_nonnull(turn->error);

	turn_free(turn);
	tserver_free(ts);
}

static void
test_stream_cancelled_mid_request(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	Turn *turn;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          claude_sse_body);
	tserver_set_delay(ts, 400);
	client = make_claude(ts);

	g_timeout_add(60, cancel_now, cancellable);

	turn = stream_once(client, cancellable);

	g_assert_null(turn->response);
	g_assert_nonnull(turn->error);

	turn_free(turn);
	tserver_free(ts);
}

/*
 * Cancelling *after the body has started flowing* is a different code path
 * from cancelling during the request, and until this test existed nothing
 * covered it.
 *
 * test_stream_cancelled_mid_request above cannot reach it: tserver stalls
 * before soup_server_message_set_status, so its cancel always lands inside
 * soup_session_send_async and is handled by on_*_stream_ready, which does
 * complete the task.  The read loop is only entered once headers and body
 * are on the wire, and only there can g_data_input_stream_read_line_finish
 * fail with G_IO_ERROR_CANCELLED.
 *
 * Cancelling from the first ::delta is what makes that deterministic: the
 * signal is emitted from inside the read loop, so the very next read is
 * guaranteed to be the cancelled one.  A timeout would be a race.
 *
 * The failure this guards against is a hang, not a wrong value: the
 * handlers used to return without completing the GTask, so on_stream_done
 * never ran and g_main_loop_run never returned.  Hence the watchdog and
 * the assertion on `done` -- the point is that the callback happened at
 * all, and what it reports is secondary.
 */

typedef struct
{
	Turn         *turn;
	GCancellable *cancellable;
} CancelOnDelta;

static void
on_delta_cancel(GObject *s, const gchar *text, gpointer d)
{
	CancelOnDelta *c = d;

	(void)s;
	g_string_append(c->turn->deltas, text);
	g_cancellable_cancel(c->cancellable);
}

typedef struct
{
	GMainLoop *loop;
	gboolean   fired;
} Watchdog;

static gboolean
watchdog_quit(gpointer user_data)
{
	Watchdog *w = user_data;

	w->fired = TRUE;
	g_main_loop_quit(w->loop);

	return G_SOURCE_REMOVE;
}

static void
stream_cancel_on_first_delta(gpointer client, const gchar *content_type,
                             const gchar *body, TServer *ts)
{
	Turn *turn = turn_new();
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(AiMessage) msg = ai_message_new_user("hello");
	GList *messages = g_list_append(NULL, msg);
	CancelOnDelta ctx = { turn, cancellable };
	Watchdog watchdog = { turn->loop, FALSE };
	guint watchdog_id;

	tserver_set_response_full(ts, SOUP_STATUS_OK, content_type, body);
	tserver_set_delay(ts, 0);

	g_signal_connect(client, "delta", G_CALLBACK(on_delta_cancel), &ctx);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages,
	                                "be brief", 64, NULL, cancellable,
	                                on_stream_done, turn);

	/* Bounds the failure: without the fix the loop would never quit.
	 * Removing an already-fired source is itself a CRITICAL, which would
	 * bury the assertion below under an unrelated message. */
	watchdog_id = g_timeout_add(4000, watchdog_quit, &watchdog);
	g_main_loop_run(turn->loop);
	if (!watchdog.fired)
	{
		g_source_remove(watchdog_id);
	}

	g_signal_handlers_disconnect_by_data(client, &ctx);
	g_list_free(messages);

	/* The completion callback ran: the task was returned, not abandoned.
	 * This is the whole assertion -- what the task returned matters less
	 * than that it returned at all. */
	g_assert_false(watchdog.fired);
	g_assert_true(turn->done);

	turn_free(turn);
}

static void
test_stream_cancelled_after_first_delta(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) openai = NULL;
	g_autoptr(AiClaudeClient) claude = NULL;
	g_autoptr(AiGrokClient) grok = NULL;
	g_autoptr(AiGeminiClient) gemini = NULL;
	g_autoptr(AiOllamaClient) ollama = NULL;

	openai = make_openai(ts);
	claude = make_claude(ts);
	grok = make_grok(ts);
	gemini = make_gemini(ts);
	ollama = make_ollama(ts);

	/* Every streaming provider carries its own copy of the same handler,
	 * so every one of them needs its own pass. */
	stream_cancel_on_first_delta(openai, "text/event-stream",
	                             openai_sse_body, ts);
	stream_cancel_on_first_delta(claude, "text/event-stream",
	                             claude_sse_body, ts);
	stream_cancel_on_first_delta(grok, "text/event-stream",
	                             grok_sse_body, ts);
	stream_cancel_on_first_delta(gemini, "text/event-stream",
	                             gemini_sse_body, ts);
	stream_cancel_on_first_delta(ollama, "application/x-ndjson",
	                             ollama_ndjson_body, ts);

	tserver_free(ts);
}

static void
test_chat_cancelled_before_start(void)
{
	/* Already cancelled: the request should not reach the server at all. */
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	Turn *turn;

	tserver_set_response(ts, SOUP_STATUS_OK, openai_ok_body);
	client = make_openai(ts);

	g_cancellable_cancel(cancellable);
	turn = chat_once(client, cancellable);

	g_assert_null(turn->response);
	g_assert_nonnull(turn->error);
	g_assert_cmpuint(tserver_hits(ts), ==, 0);

	turn_free(turn);
	tserver_free(ts);
}

/*
 * Every provider, one failing turn each.
 *
 * The error paths take an early return before the completion handler is
 * finished with the task, which is where a leaked reference is easiest to
 * introduce -- so each provider gets a pass through one.
 */
static void
test_every_provider_reports_a_failure(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) openai = NULL;
	g_autoptr(AiClaudeClient) claude = NULL;
	g_autoptr(AiGrokClient) grok = NULL;
	g_autoptr(AiGeminiClient) gemini = NULL;
	g_autoptr(AiOllamaClient) ollama = NULL;
	gpointer clients[5];
	gsize i;

	tserver_set_response(ts, 500, "{\"error\":{\"message\":\"boom\"}}");

	openai = make_openai(ts);
	claude = make_claude(ts);
	grok = make_grok(ts);
	gemini = make_gemini(ts);
	ollama = make_ollama(ts);

	clients[0] = openai;
	clients[1] = claude;
	clients[2] = grok;
	clients[3] = gemini;
	clients[4] = ollama;

	for (i = 0; i < G_N_ELEMENTS(clients); i++)
	{
		Turn *turn = chat_once(clients[i], NULL);

		g_assert_null(turn->response);
		g_assert_nonnull(turn->error);

		turn_free(turn);
	}

	tserver_free(ts);
}

static void
test_every_provider_survives_a_null_body(void)
{
	/*
	 * A bare `null` parses to a NULL root, which every parse_response()
	 * once handed straight to JSON_NODE_HOLDS_OBJECT().  All five at once,
	 * because the guard was added to all five at once.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) openai = NULL;
	g_autoptr(AiClaudeClient) claude = NULL;
	g_autoptr(AiGrokClient) grok = NULL;
	g_autoptr(AiGeminiClient) gemini = NULL;
	g_autoptr(AiOllamaClient) ollama = NULL;
	gpointer clients[5];
	gsize i;

	tserver_set_response(ts, SOUP_STATUS_OK, "null");

	openai = make_openai(ts);
	claude = make_claude(ts);
	grok = make_grok(ts);
	gemini = make_gemini(ts);
	ollama = make_ollama(ts);

	clients[0] = openai;
	clients[1] = claude;
	clients[2] = grok;
	clients[3] = gemini;
	clients[4] = ollama;

	for (i = 0; i < G_N_ELEMENTS(clients); i++)
	{
		Turn *turn = chat_once(clients[i], NULL);

		g_assert_null(turn->response);
		g_assert_nonnull(turn->error);

		turn_free(turn);
	}

	tserver_free(ts);
}

static void
test_every_provider_survives_an_empty_body(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) openai = NULL;
	g_autoptr(AiClaudeClient) claude = NULL;
	g_autoptr(AiGrokClient) grok = NULL;
	g_autoptr(AiGeminiClient) gemini = NULL;
	g_autoptr(AiOllamaClient) ollama = NULL;
	gpointer clients[5];
	gsize i;

	tserver_set_response(ts, SOUP_STATUS_OK, "");

	openai = make_openai(ts);
	claude = make_claude(ts);
	grok = make_grok(ts);
	gemini = make_gemini(ts);
	ollama = make_ollama(ts);

	clients[0] = openai;
	clients[1] = claude;
	clients[2] = grok;
	clients[3] = gemini;
	clients[4] = ollama;

	for (i = 0; i < G_N_ELEMENTS(clients); i++)
	{
		Turn *turn = chat_once(clients[i], NULL);

		g_assert_null(turn->response);
		g_assert_nonnull(turn->error);

		turn_free(turn);
	}

	tserver_free(ts);
}

static void
test_every_provider_cancels(void)
{
	/* The cancellation path, once per provider, for the same reason. */
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) openai = NULL;
	g_autoptr(AiClaudeClient) claude = NULL;
	g_autoptr(AiGrokClient) grok = NULL;
	g_autoptr(AiGeminiClient) gemini = NULL;
	g_autoptr(AiOllamaClient) ollama = NULL;
	gpointer clients[5];
	gsize i;

	tserver_set_response(ts, SOUP_STATUS_OK, openai_ok_body);
	tserver_set_delay(ts, 300);

	openai = make_openai(ts);
	claude = make_claude(ts);
	grok = make_grok(ts);
	gemini = make_gemini(ts);
	ollama = make_ollama(ts);

	clients[0] = openai;
	clients[1] = claude;
	clients[2] = grok;
	clients[3] = gemini;
	clients[4] = ollama;

	for (i = 0; i < G_N_ELEMENTS(clients); i++)
	{
		g_autoptr(GCancellable) cancellable = g_cancellable_new();
		Turn *turn;

		g_timeout_add(50, cancel_now, cancellable);
		turn = chat_once(clients[i], cancellable);

		g_assert_null(turn->response);
		g_assert_nonnull(turn->error);

		turn_free(turn);
	}

	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Repetition                                                          */
/* ------------------------------------------------------------------ */

static void
test_many_turns_on_one_client(void)
{
	/*
	 * A per-turn leak is easy to miss when a test does one turn: 184 bytes
	 * reads like noise. Ten on one client makes it unmistakable, and also
	 * covers reusing a client rather than building a fresh one each time.
	 */
	TServer *ts = tserver_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	guint i;

	tserver_set_response(ts, SOUP_STATUS_OK, openai_ok_body);
	client = make_openai(ts);

	for (i = 0; i < 10; i++)
	{
		Turn *turn = chat_once(client, NULL);
		g_autofree gchar *text = NULL;

		g_assert_no_error(turn->error);
		text = ai_response_get_text(turn->response);
		g_assert_cmpstr(text, ==, "the reply");

		turn_free(turn);
	}

	g_assert_cmpuint(tserver_hits(ts), ==, 10);

	tserver_free(ts);
}

static void
test_many_streams_on_one_client(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = NULL;
	guint i;

	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream",
	                          claude_sse_body);
	client = make_claude(ts);

	for (i = 0; i < 5; i++)
	{
		Turn *turn = stream_once(client, NULL);

		g_assert_no_error(turn->error);
		g_assert_cmpstr(turn->deltas->str, ==, "streaming");

		turn_free(turn);
	}

	tserver_free(ts);
}

/* Exercise image-bearing conversation input through each actual HTTP sender,
 * in streaming and ordinary mode. Capture the wire request on loopback. */
static void
image_turn_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Turn *turn = data;

	g_assert_true(ai_conversation_send_input_finish(AI_CONVERSATION(source), result, NULL, &turn->error));
	g_assert_no_error(turn->error);
	g_main_loop_quit(turn->loop);
}

static void
test_conversation_images(gconstpointer data)
{
	guint variant = GPOINTER_TO_UINT(data);
	guint kind = variant / 2;
	gboolean streaming = variant % 2;
	TServer *server = tserver_new();
	g_autoptr(GObject) client = NULL;
	g_autoptr(AiConversation) conversation = NULL;
	g_autoptr(GBytes) bytes = g_bytes_new_static("\211PNG\r\n\032\n\0binary", 15);
	g_autoptr(AiImageContent) image = ai_image_content_new_from_bytes(bytes, "image/png");
	g_autoptr(GList) images = g_list_append(NULL, image);
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *expected = g_base64_encode(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
	g_autofree gchar *transcript = NULL;
	JsonObject *request;
	JsonObject *message;
	JsonObject *part;
	JsonArray *content;
	const gchar *encoded;
	const gchar *responses[] = { openai_ok_body, grok_ok_body, claude_ok_body, gemini_ok_body, ollama_ok_body };
	const gchar *streams[] = { openai_sse_body, grok_sse_body, claude_sse_body, gemini_sse_body, ollama_ndjson_body };
	Turn *turn = turn_new();

	switch (kind)
	{
		case 0: client = G_OBJECT(make_openai(server)); break;
		case 1: client = G_OBJECT(make_grok(server)); break;
		case 2: client = G_OBJECT(make_claude(server)); break;
		case 3: client = G_OBJECT(make_gemini(server)); break;
		default: client = G_OBJECT(make_ollama(server)); break;
	}
	if (streaming)
		tserver_set_response_full(server, SOUP_STATUS_OK,
			kind == 4 ? "application/x-ndjson" : "text/event-stream", streams[kind]);
	else
		tserver_set_response(server, SOUP_STATUS_OK, responses[kind]);
	conversation = ai_conversation_new(client);
	ai_conversation_set_stream(conversation, streaming);
	ai_conversation_send_input_images_async(conversation, "Describe the pixel", images, NULL, image_turn_done, turn);
	/* The call takes refs before returning, rather than borrowing UI state. */
	g_clear_object(&image);
	g_clear_pointer(&images, g_list_free);
	g_main_loop_run(turn->loop);
	g_assert_cmpuint(tserver_hits(server), ==, 1);
	request = tserver_last_json(server, &parser);
	if (kind == 3)
	{
		message = json_array_get_object_element(json_object_get_array_member(request, "contents"), 0);
		content = json_object_get_array_member(message, "parts");
		g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(content, 0), "text"), ==, "Describe the pixel");
		part = json_object_get_object_member(json_array_get_object_element(content, 1), "inlineData");
		g_assert_cmpstr(json_object_get_string_member(part, "mimeType"), ==, "image/png");
		encoded = json_object_get_string_member(part, "data");
	}
	else
	{
		message = json_array_get_object_element(json_object_get_array_member(request, "messages"), 0);
		if (kind == 4)
		{
			g_assert_cmpstr(json_object_get_string_member(message, "content"), ==, "Describe the pixel");
			encoded = json_array_get_string_element(json_object_get_array_member(message, "images"), 0);
		}
		else
		{
			content = json_object_get_array_member(message, "content");
			g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(content, 0), "text"), ==, "Describe the pixel");
			part = json_array_get_object_element(content, 1);
			if (kind == 2)
			{
				part = json_object_get_object_member(part, "source");
				g_assert_cmpstr(json_object_get_string_member(part, "media_type"), ==, "image/png");
				encoded = json_object_get_string_member(part, "data");
			}
			else
			{
				encoded = json_object_get_string_member(json_object_get_object_member(part, "image_url"), "url");
				g_assert_true(g_str_has_prefix(encoded, "data:image/png;base64,"));
				encoded += strlen("data:image/png;base64,");
			}
		}
	}
	g_assert_cmpstr(encoded, ==, expected);
	transcript = ai_transcript_to_text(ai_conversation_get_transcript(conversation), 0);
	g_assert_nonnull(strstr(transcript, "Images attached"));
	g_assert_null(strstr(transcript, expected));
	turn_free(turn);
	tserver_free(server);
}

/*
 * A conversation that began with a provider that reads documents, sent to
 * each of the others: what has a place for a PDF gets it, and the rest are
 * told there was one.  The words of a text file reach everybody.
 */
static void
test_documents_in_the_history(void)
{
	static const gchar pdf[] = "%PDF-1.4 x";
	struct {
		const gchar *label;
		GObject     *client;
		const gchar *reply;
		const gchar *part;      /* how a PDF is sent; NULL: not at all */
	} cases[6];
	TServer *ts = tserver_new();
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(GBytes) pdf_bytes = g_bytes_new_static(pdf, sizeof pdf - 1);
	g_autoptr(GBytes) words = g_bytes_new_static("plain words", 11);
	g_autofree gchar *encoded = g_base64_encode((const guchar *)pdf, sizeof pdf - 1);
	g_autoptr(AiMessage) first = ai_message_new_user("Read it.");
	g_autoptr(AiMessage) alone = ai_message_new(AI_ROLE_USER);
	g_autoptr(AiMessage) reply = ai_message_new_assistant("I did.");
	g_autoptr(AiMessage) last = ai_message_new_user("And now?");
	g_autoptr(GList) messages = NULL;
	guint i;

	ai_config_set_base_url(config, AI_PROVIDER_OPENAI_COMPATIBLE, ts->base_url);
	ai_config_set_api_key(config, AI_PROVIDER_OPENAI_COMPATIBLE, "test-key");
	ai_config_set_max_retries(config, 0);

	cases[0].label = "claude"; cases[0].client = G_OBJECT(make_claude(ts));
	cases[0].reply = claude_ok_body; cases[0].part = "\"type\":\"document\"";
	cases[1].label = "openai"; cases[1].client = G_OBJECT(make_openai(ts));
	cases[1].reply = openai_ok_body; cases[1].part = "\"file_data\":\"data:application/pdf;base64,";
	cases[2].label = "gemini"; cases[2].client = G_OBJECT(make_gemini(ts));
	cases[2].reply = gemini_ok_body; cases[2].part = "\"mimeType\":\"application/pdf\"";
	cases[3].label = "grok"; cases[3].client = G_OBJECT(make_grok(ts));
	cases[3].reply = grok_ok_body; cases[3].part = NULL;
	cases[4].label = "ollama"; cases[4].client = G_OBJECT(make_ollama(ts));
	cases[4].reply = ollama_ok_body; cases[4].part = NULL;
	cases[5].label = "compatible";
	cases[5].client = G_OBJECT(ai_openai_compatible_client_new_with_config(config));
	cases[5].reply = openai_ok_body; cases[5].part = NULL;

	{
		g_autoptr(AiDocumentContent) a =
			ai_document_content_new(pdf_bytes, "application/pdf", "plan.pdf");
		g_autoptr(AiDocumentContent) b =
			ai_document_content_new(words, "text/plain", "notes.txt");

		ai_message_add_content_block(first, (AiContentBlock *)g_steal_pointer(&a));
		ai_message_add_content_block(first, (AiContentBlock *)g_steal_pointer(&b));
	}
	{
		/* A message that is a document and nothing else. */
		g_autoptr(AiDocumentContent) a =
			ai_document_content_new(pdf_bytes, "application/pdf", "alone.pdf");

		ai_message_add_content_block(alone, (AiContentBlock *)g_steal_pointer(&a));
	}
	messages = g_list_append(messages, first);
	messages = g_list_append(messages, alone);
	messages = g_list_append(messages, reply);
	messages = g_list_append(messages, last);

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		guint stream;

		for (stream = 0; stream < 2; stream++)
		{
			Turn *turn = turn_new();
			g_autofree gchar *body = NULL;
			g_autoptr(JsonParser) parser = json_parser_new();

			g_test_message("%s, %s", cases[i].label, stream ? "streamed" : "chat");
			tserver_set_response(ts, SOUP_STATUS_OK, cases[i].reply);
			if (stream)
				ai_streamable_chat_stream_async(AI_STREAMABLE(cases[i].client), messages,
					NULL, 64, NULL, NULL, on_stream_done, turn);
			else
				ai_provider_chat_async(AI_PROVIDER(cases[i].client), messages,
					NULL, 64, NULL, NULL, on_chat_done, turn);
			g_main_loop_run(turn->loop);

			body = tserver_dup_last_body(ts);
			g_assert_true(json_parser_load_from_data(parser, body, -1, NULL));
			g_assert_nonnull(strstr(body, "plain words"));
			g_assert_nonnull(strstr(body, "Read it."));
			if (cases[i].part != NULL)
			{
				g_assert_nonnull(strstr(body, cases[i].part));
				g_assert_nonnull(strstr(body, encoded));
				g_assert_null(strstr(body, "cannot be shown"));
			}
			else
			{
				g_assert_null(strstr(body, encoded));
				g_assert_nonnull(strstr(body, "plan.pdf"));
				g_assert_nonnull(strstr(body, "alone.pdf"));
				g_assert_nonnull(strstr(body, "cannot be shown"));
			}
			turn_free(turn);
		}
		g_object_unref(cases[i].client);
	}
	tserver_free(ts);
}

int
main(int argc, char *argv[])
{
	guint image_variant;
	g_test_init(&argc, &argv, NULL);
	for (image_variant = 0; image_variant < 10; image_variant++)
	{
		g_autofree gchar *path = g_strdup_printf("/ai-glib/http-chat/images/%u", image_variant);
		g_test_add_data_func(path, GUINT_TO_POINTER(image_variant), test_conversation_images);
	}

	g_test_add_func("/ai-glib/http-chat/all/documents", test_documents_in_the_history);
	g_test_add_func("/ai-glib/http-chat/openai/round-trip",
	                test_openai_chat_round_trip);
	g_test_add_func("/ai-glib/http-chat/openai/sends-prompt",
	                test_openai_chat_sends_the_prompt);
	g_test_add_func("/ai-glib/http-chat/openai/usage", test_openai_chat_usage);
	g_test_add_func("/ai-glib/http-chat/openai/stream", test_openai_stream_deltas);

	g_test_add_func("/ai-glib/http-chat/claude/round-trip",
	                test_claude_chat_round_trip);
	g_test_add_func("/ai-glib/http-chat/claude/stop-reason",
	                test_claude_chat_stop_reason);
	g_test_add_func("/ai-glib/http-chat/claude/stream", test_claude_stream_deltas);
	g_test_add_func("/ai-glib/http-chat/claude/stream-loose-sse",
	                test_claude_stream_loose_sse);
	g_test_add_func("/ai-glib/http-chat/claude/stream-split-data",
	                test_claude_stream_split_data);

	g_test_add_func("/ai-glib/http-chat/grok/round-trip", test_grok_chat_round_trip);
	g_test_add_func("/ai-glib/http-chat/grok/stream", test_grok_stream_deltas);

	g_test_add_func("/ai-glib/http-chat/gemini/round-trip",
	                test_gemini_chat_round_trip);
	g_test_add_func("/ai-glib/http-chat/gemini/key-in-header",
	                test_gemini_key_in_header_not_url);
	g_test_add_func("/ai-glib/http-chat/gemini/stream", test_gemini_stream_deltas);
	g_test_add_func("/ai-glib/http-chat/gemini/stream-key-in-header",
	                test_gemini_stream_key_in_header);

	g_test_add_func("/ai-glib/http-chat/ollama/round-trip",
	                test_ollama_chat_round_trip);
	g_test_add_func("/ai-glib/http-chat/ollama/usage", test_ollama_chat_usage);
	g_test_add_func("/ai-glib/http-chat/ollama/stream", test_ollama_stream_ndjson);
	g_test_add_data_func("/ai-glib/http-chat/ollama/stream-tool-early", ollama_tool_early_body,
	                     test_ollama_stream_tool_calls);
	g_test_add_data_func("/ai-glib/http-chat/ollama/stream-tool-final", ollama_tool_final_body,
	                     test_ollama_stream_tool_calls);

	g_test_add_func("/ai-glib/http-chat/error/http-500", test_chat_http_error);
	g_test_add_func("/ai-glib/http-chat/error/unauthorized", test_chat_unauthorized);
	g_test_add_func("/ai-glib/http-chat/error/rate-limited", test_chat_rate_limited);
	g_test_add_func("/ai-glib/http-chat/error/malformed-json",
	                test_chat_malformed_json);
	g_test_add_func("/ai-glib/http-chat/error/empty-body", test_chat_empty_body);
	g_test_add_func("/ai-glib/http-chat/error/null-body", test_chat_null_json_body);
	g_test_add_func("/ai-glib/http-chat/error/stream-http-500",
	                test_stream_http_error);

	g_test_add_func("/ai-glib/http-chat/cancel/chat",
	                test_chat_cancelled_mid_request);
	g_test_add_func("/ai-glib/http-chat/cancel/stream",
	                test_stream_cancelled_mid_request);
	g_test_add_func("/ai-glib/http-chat/cancel/stream-after-delta",
	                test_stream_cancelled_after_first_delta);
	g_test_add_func("/ai-glib/http-chat/cancel/before-start",
	                test_chat_cancelled_before_start);

	g_test_add_func("/ai-glib/http-chat/all/failure",
	                test_every_provider_reports_a_failure);
	g_test_add_func("/ai-glib/http-chat/all/null-body",
	                test_every_provider_survives_a_null_body);
	g_test_add_func("/ai-glib/http-chat/all/empty-body",
	                test_every_provider_survives_an_empty_body);
	g_test_add_func("/ai-glib/http-chat/all/cancel", test_every_provider_cancels);

	g_test_add_func("/ai-glib/http-chat/repeat/chat", test_many_turns_on_one_client);
	g_test_add_func("/ai-glib/http-chat/repeat/stream",
	                test_many_streams_on_one_client);

	return g_test_run();
}
