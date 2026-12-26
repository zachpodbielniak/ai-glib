/*
 * test-http-stream-end.c - What an HTTP provider's stream has to say before
 * its answer is one
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every provider sends its status line first, so a request that fails halfway
 * fails inside a 200: with an event that says so, or with the connection just
 * ending.  Both used to come back as an ordinary answer holding whatever had
 * arrived.  A stream is also the only place a tool call comes in pieces, and
 * the pieces have to end up as the calls the model made.
 */

#include <string.h>

#include <glib.h>
#include <libsoup/soup.h>

#include "ai-glib.h"
#include "core/ai-error.h"
#include "providers/ai-gemini-client.h"

#include "test-server.h"

/* ------------------------------------------------------------------ */
/* One streamed turn                                                   */
/* ------------------------------------------------------------------ */

typedef struct
{
	GMainLoop  *loop;
	AiResponse *response;
	GError     *error;
	guint       ends;
} Turn;

static void
on_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Turn *turn = user_data;

	turn->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
	                                                  result, &turn->error);
	g_main_loop_quit(turn->loop);
}

static void
on_end(GObject *source, GObject *response, gpointer user_data)
{
	(void)source;
	(void)response;
	((Turn *)user_data)->ends++;
}

static void
turn_run(Turn *turn, gpointer client)
{
	g_autoptr(AiMessage) message = ai_message_new_user("hello");
	GList messages = { message, NULL, NULL };

	memset(turn, 0, sizeof *turn);
	turn->loop = g_main_loop_new(NULL, FALSE);
	g_signal_connect(client, "stream-end", G_CALLBACK(on_end), turn);
	ai_streamable_chat_stream_async(AI_STREAMABLE(client), &messages, NULL, 64,
	                                NULL, NULL, on_done, turn);
	g_main_loop_run(turn->loop);
	g_signal_handlers_disconnect_by_data(client, turn);

	g_assert_true((turn->response == NULL) != (turn->error == NULL));
}

static void
turn_clear(Turn *turn)
{
	g_main_loop_unref(turn->loop);
	g_clear_object(&turn->response);
	g_clear_error(&turn->error);
}

/* ------------------------------------------------------------------ */
/* The providers and what they send                                    */
/* ------------------------------------------------------------------ */

#define CHUNK(text) "data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"" text "\"}}]}\n\n"
#define CLAUDE_HEAD \
	"event: message_start\n" \
	"data: {\"type\":\"message_start\",\"message\":{\"id\":\"m1\",\"model\":\"claude\"}}\n\n" \
	"event: content_block_start\n" \
	"data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n" \
	"event: content_block_delta\n" \
	"data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"half\"}}\n\n"

typedef struct
{
	const gchar    *name;
	AiProviderType  type;
	const gchar    *cut;      /* the connection ends mid-answer */
	const gchar    *failed;   /* the provider reports a failure mid-answer */
	const gchar    *whole;    /* the shortest ending that counts, no more */
	gint            code;     /* what @failed becomes */
} Provider;

static const Provider PROVIDERS[] = {
	{ "openai", AI_PROVIDER_OPENAI, CHUNK("half"),
	  CHUNK("half") "data: {\"error\":{\"message\":\"at capacity\",\"code\":429}}\n\n",
	  /* Compatible servers that never send [DONE] do say why they stopped,
	   * and SSE does not require the space. */
	  "data:{\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"half\"},\"finish_reason\":\"stop\"}]}\n\n",
	  AI_ERROR_RATE_LIMITED },
	{ "grok", AI_PROVIDER_GROK, CHUNK("half"),
	  CHUNK("half") "data: {\"error\":{\"message\":\"at capacity\",\"code\":429}}\n\n",
	  "data:{\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"half\"},\"finish_reason\":\"stop\"}]}\n\n",
	  AI_ERROR_RATE_LIMITED },
	{ "claude", AI_PROVIDER_CLAUDE, CLAUDE_HEAD,
	  CLAUDE_HEAD "event: error\ndata: {\"type\":\"error\",\"error\":"
	  "{\"type\":\"overloaded_error\",\"message\":\"at capacity\"}}\n\n",
	  CLAUDE_HEAD "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
	  "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
	  AI_ERROR_SERVER_ERROR },
	{ "gemini", AI_PROVIDER_GEMINI,
	  "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"half\"}]}}]}\n\n",
	  "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"half\"}]}}]}\n\n"
	  "data: {\"error\":{\"code\":503,\"message\":\"at capacity\",\"status\":\"UNAVAILABLE\"}}\n\n",
	  "data:{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"half\"}]},\"finishReason\":\"STOP\"}]}\n\n",
	  AI_ERROR_SERVER_ERROR },
	{ "ollama", AI_PROVIDER_OLLAMA,
	  "{\"message\":{\"content\":\"half\"},\"done\":false}\n",
	  "{\"message\":{\"content\":\"half\"},\"done\":false}\n{\"error\":\"at capacity\"}\n",
	  "{\"message\":{\"content\":\"half\"},\"done\":true}\n",
	  AI_ERROR_SERVER_ERROR },
};

static gpointer
make_client(AiProviderType type, TServer *ts)
{
	g_autoptr(AiConfig) config = ai_config_new();

	ai_config_set_base_url(config, type, ts->base_url);
	if (type != AI_PROVIDER_OLLAMA)
		ai_config_set_api_key(config, type, "test-key");
	ai_config_set_max_retries(config, 0);

	switch (type)
	{
	case AI_PROVIDER_OPENAI: return ai_openai_client_new_with_config(config);
	case AI_PROVIDER_GROK:   return ai_grok_client_new_with_config(config);
	case AI_PROVIDER_CLAUDE: return ai_claude_client_new_with_config(config);
	case AI_PROVIDER_GEMINI: return ai_gemini_client_new_with_config(config);
	default:                 return ai_ollama_client_new_with_config(config);
	}
}

/* A client whose next stream is @body. */
static gpointer
serve(const Provider *provider, TServer *ts, const gchar *body)
{
	tserver_set_response_full(ts, SOUP_STATUS_OK, "text/event-stream", body);
	return make_client(provider->type, ts);
}

static void
test_cut(gconstpointer data)
{
	const Provider *provider = data;
	TServer *ts = tserver_new();
	g_autoptr(GObject) client = serve(provider, ts, provider->cut);
	Turn turn;

	turn_run(&turn, client);
	g_assert_error(turn.error, AI_ERROR, AI_ERROR_INVALID_RESPONSE);
	g_assert_cmpuint(turn.ends, ==, 0);

	turn_clear(&turn);
	tserver_free(ts);
}

static void
test_failed(gconstpointer data)
{
	const Provider *provider = data;
	TServer *ts = tserver_new();
	g_autoptr(GObject) client = serve(provider, ts, provider->failed);
	Turn turn;

	turn_run(&turn, client);
	g_assert_error(turn.error, AI_ERROR, provider->code);
	g_assert_nonnull(strstr(turn.error->message, "at capacity"));

	turn_clear(&turn);
	tserver_free(ts);
}

static void
test_whole(gconstpointer data)
{
	const Provider *provider = data;
	TServer *ts = tserver_new();
	g_autoptr(GObject) client = serve(provider, ts, provider->whole);
	g_autofree gchar *text = NULL;
	Turn turn;

	turn_run(&turn, client);
	g_assert_no_error(turn.error);
	text = ai_response_get_text(turn.response);
	g_assert_cmpstr(text, ==, "half");
	g_assert_cmpuint(turn.ends, ==, 1);

	turn_clear(&turn);
	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Tool calls in pieces                                                */
/* ------------------------------------------------------------------ */

#define CALL(json) "data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"tool_calls\":[" json "]}}]}\n\n"

/*
 * Three calls, their arguments split and interleaved: the first chunk of a
 * call has its id and name, the rest only its index.  They come back whole,
 * under the ids the server gave, in the order it began them.
 */
static void
test_tool_calls(gconstpointer data)
{
	static const gchar *body =
		CALL("{\"index\":0,\"id\":\"call_z\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"\"}}")
		CALL("{\"index\":0,\"function\":{\"arguments\":\"{\\\"path\\\":\"}}")
		CALL("{\"index\":1,\"id\":\"call_a\",\"type\":\"function\",\"function\":{\"name\":\"grep\",\"arguments\":\"{\\\"path\\\":\"}}")
		CALL("{\"index\":0,\"id\":\"\",\"function\":{\"name\":\"\",\"arguments\":\"\\\"one\\\"}\"}},"
		     "{\"index\":1,\"function\":{\"arguments\":\"\\\"two\\\"}\"}}")
		CALL("{\"index\":2,\"id\":\"call_m\",\"type\":\"function\",\"function\":{\"name\":\"glob\",\"arguments\":\"{\\\"path\\\":\\\"three\\\"}\"}}")
		"data: {\"id\":\"1\",\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
		"data: [DONE]\n\n";
	static const gchar *expected[][3] = {
		{ "call_z", "read", "one" }, { "call_a", "grep", "two" }, { "call_m", "glob", "three" },
	};
	const Provider *provider = data;
	TServer *ts = tserver_new();
	g_autoptr(GObject) client = serve(provider, ts, body);
	GList *uses;
	GList *l;
	Turn turn;
	guint i;

	turn_run(&turn, client);
	g_assert_no_error(turn.error);
	g_assert_cmpint(ai_response_get_stop_reason(turn.response), ==, AI_STOP_REASON_TOOL_USE);

	uses = ai_response_get_tool_uses(turn.response);
	g_assert_cmpuint(g_list_length(uses), ==, G_N_ELEMENTS(expected));
	for (l = uses, i = 0; l != NULL; l = l->next, i++)
	{
		g_assert_cmpstr(ai_tool_use_get_id(l->data), ==, expected[i][0]);
		g_assert_cmpstr(ai_tool_use_get_name(l->data), ==, expected[i][1]);
		g_assert_cmpstr(ai_tool_use_get_input_string(l->data, "path"), ==, expected[i][2]);
	}
	g_list_free(uses);

	turn_clear(&turn);
	tserver_free(ts);
}

/* A server that sends whole calls and no index: a new id is a new call. */
static void
test_tool_calls_no_index(gconstpointer data)
{
	static const gchar *body =
		CALL("{\"id\":\"a\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"one\\\"}\"}}")
		CALL("{\"id\":\"b\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"two\\\"}\"}}")
		"data: [DONE]\n\n";
	const Provider *provider = data;
	TServer *ts = tserver_new();
	g_autoptr(GObject) client = serve(provider, ts, body);
	GList *uses;
	Turn turn;

	turn_run(&turn, client);
	g_assert_no_error(turn.error);
	uses = ai_response_get_tool_uses(turn.response);
	g_assert_cmpuint(g_list_length(uses), ==, 2);
	g_assert_cmpstr(ai_tool_use_get_input_string(uses->data, "path"), ==, "one");
	g_assert_cmpstr(ai_tool_use_get_input_string(uses->next->data, "path"), ==, "two");
	g_list_free(uses);

	turn_clear(&turn);
	tserver_free(ts);
}

/* ------------------------------------------------------------------ */
/* Gemini's token on a tool call                                       */
/* ------------------------------------------------------------------ */

static void
on_chat(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Turn *turn = user_data;

	turn->response = ai_provider_chat_finish(AI_PROVIDER(source), result, &turn->error);
	g_main_loop_quit(turn->loop);
}

/* The one tool call part of the request body the server got last. */
static void
assert_signature_sent(TServer *ts)
{
	g_autofree gchar *body = tserver_dup_last_body(ts);
	g_autoptr(JsonNode) root = json_from_string(body, NULL);
	JsonArray *contents = json_object_get_array_member(json_node_get_object(root), "contents");
	JsonObject *content = json_array_get_object_element(contents, 0);
	JsonArray *parts = json_object_get_array_member(content, "parts");
	JsonObject *part = json_array_get_object_element(parts, 0);

	g_assert_cmpuint(json_array_get_length(parts), ==, 2);
	g_assert_true(json_object_has_member(part, "functionCall"));
	g_assert_cmpstr(json_object_get_string_member(part, "thoughtSignature"), ==, "c2lnbmVk+/=");

	/* The second call came without one and goes back without one. */
	part = json_array_get_object_element(parts, 1);
	g_assert_true(json_object_has_member(part, "functionCall"));
	g_assert_false(json_object_has_member(part, "thoughtSignature"));
}

static void
gemini_signature(gboolean stream)
{
	static const gchar *answer =
		"{\"candidates\":[{\"content\":{\"parts\":["
		"{\"functionCall\":{\"name\":\"read\",\"args\":{\"path\":\"a\"}},\"thoughtSignature\":\"c2lnbmVk+/=\"},"
		"{\"functionCall\":{\"name\":\"read\",\"args\":{\"path\":\"b\"}}}"
		"]},\"finishReason\":\"STOP\"}]}";
	TServer *ts = tserver_new();
	g_autofree gchar *body = stream ? g_strdup_printf("data: %s\n\n", answer) : g_strdup(answer);
	g_autoptr(GObject) client = NULL;
	g_autoptr(AiMessage) assistant = NULL;
	GList messages = { NULL, NULL, NULL };
	GList *l;
	Turn turn;

	tserver_set_response_full(ts, SOUP_STATUS_OK,
	                          stream ? "text/event-stream" : "application/json", body);
	client = make_client(AI_PROVIDER_GEMINI, ts);

	if (stream)
	{
		turn_run(&turn, client);
	}
	else
	{
		g_autoptr(AiMessage) question = ai_message_new_user("hello");

		memset(&turn, 0, sizeof turn);
		turn.loop = g_main_loop_new(NULL, FALSE);
		messages.data = question;
		ai_provider_chat_async(AI_PROVIDER(client), &messages, NULL, 64, NULL, NULL, on_chat, &turn);
		g_main_loop_run(turn.loop);
	}
	g_assert_no_error(turn.error);

	/* The answer goes back as the assistant's turn, as an executor sends it. */
	assistant = ai_message_new(AI_ROLE_ASSISTANT);
	for (l = ai_response_get_content_blocks(turn.response); l != NULL; l = l->next)
		ai_message_add_content_block(assistant, g_object_ref(l->data));
	turn_clear(&turn);

	tserver_set_response(ts, SOUP_STATUS_OK, answer);
	memset(&turn, 0, sizeof turn);
	turn.loop = g_main_loop_new(NULL, FALSE);
	messages.data = assistant;
	ai_provider_chat_async(AI_PROVIDER(client), &messages, NULL, 64, NULL, NULL, on_chat, &turn);
	g_main_loop_run(turn.loop);
	g_assert_no_error(turn.error);
	assert_signature_sent(ts);

	turn_clear(&turn);
	tserver_free(ts);
}

static void test_gemini_signature_chat(void) { gemini_signature(FALSE); }
static void test_gemini_signature_stream(void) { gemini_signature(TRUE); }

/* ------------------------------------------------------------------ */
/* A failure whose body does not come                                  */
/* ------------------------------------------------------------------ */

typedef struct
{
	GSocketConnection *peer;       /* held open, silent */
	gchar              request[16384];
	GCancellable      *cancellable;
	gboolean           replied;
	guint              beats;      /* since the headers went out */
} Stalled;

/* The headers of a failure and a body that is announced and never sent. */
static void
on_stalled_request(GObject *source, GAsyncResult *result, gpointer user_data)
{
	static const gchar reply[] =
		"HTTP/1.1 500 Internal Server Error\r\n"
		"Content-Type: application/json\r\nContent-Length: 100\r\n\r\n";
	Stalled *stalled = user_data;
	gssize   got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);

	g_assert_cmpint(got, >, 0);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(stalled->peer)),
		reply, sizeof reply - 1, NULL, NULL, NULL));
	stalled->replied = TRUE;
}

static gboolean
on_stalled_incoming(GSocketService *service, GSocketConnection *connection,
                    GObject *source, gpointer user_data)
{
	Stalled *stalled = user_data;

	(void)service;
	(void)source;
	g_assert_null(stalled->peer);
	stalled->peer = g_object_ref(connection);
	g_input_stream_read_async(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)),
		stalled->request, sizeof stalled->request, G_PRIORITY_DEFAULT, NULL,
		on_stalled_request, stalled);
	return TRUE;
}

static gboolean
on_beat(gpointer user_data)
{
	Stalled *stalled = user_data;

	if (stalled->replied && ++stalled->beats == 10)
		g_cancellable_cancel(stalled->cancellable);
	return G_SOURCE_CONTINUE;
}

/*
 * The server is on this same loop, so it is the heartbeat as well as the
 * peer: a request that waited for the body in a blocking read stopped both,
 * and no cancel could reach it.
 */
static void
test_failure_body_stalls(gconstpointer data)
{
	const Provider *provider = data;
	Stalled stalled = { NULL, { 0 }, NULL, FALSE, 0 };
	g_autoptr(GSocketService) service = g_socket_service_new();
	g_autoptr(GSocketAddress) address = g_inet_socket_address_new_from_string("127.0.0.1", 0);
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GObject) client = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("hello");
	GList messages = { message, NULL, NULL };
	TServer where = { 0 };   /* only its base_url, for make_client() */
	Turn turn = { 0 };
	guint beat;

	g_socket_listener_add_address(G_SOCKET_LISTENER(service), address,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, &bound, &error);
	g_assert_no_error(error);
	g_signal_connect(service, "incoming", G_CALLBACK(on_stalled_incoming), &stalled);
	where.base_url = g_strdup_printf("http://127.0.0.1:%u",
		g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound)));
	client = make_client(provider->type, &where);

	stalled.cancellable = cancellable;
	turn.loop = g_main_loop_new(NULL, FALSE);
	beat = g_timeout_add(20, on_beat, &stalled);
	ai_streamable_chat_stream_async(AI_STREAMABLE(client), &messages, NULL, 64,
	                                NULL, cancellable, on_done, &turn);
	g_main_loop_run(turn.loop);
	g_source_remove(beat);

	g_assert_cmpuint(stalled.beats, >=, 10);
	g_assert_error(turn.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

	turn_clear(&turn);
	g_socket_service_stop(service);
	g_object_unref(stalled.peer);
	g_free(where.base_url);
}

int
main(int argc, char *argv[])
{
	static const struct
	{
		const gchar  *name;
		GTestDataFunc func;
	} tests[] = {
		{ "cut", test_cut }, { "failed", test_failed }, { "whole", test_whole },
		{ "failure-body-stalls", test_failure_body_stalls },
	};
	guint i;
	guint t;

	g_test_init(&argc, &argv, NULL);

	for (i = 0; i < G_N_ELEMENTS(PROVIDERS); i++)
	{
		for (t = 0; t < G_N_ELEMENTS(tests); t++)
		{
			g_autofree gchar *path = g_strdup_printf("/ai-glib/http-stream/%s/%s",
			                                         PROVIDERS[i].name, tests[t].name);

			g_test_add_data_func(path, &PROVIDERS[i], tests[t].func);
		}
	}
	g_test_add_data_func("/ai-glib/http-stream/openai/tool-calls", &PROVIDERS[0], test_tool_calls);
	g_test_add_data_func("/ai-glib/http-stream/grok/tool-calls", &PROVIDERS[1], test_tool_calls);
	g_test_add_data_func("/ai-glib/http-stream/openai/tool-calls-no-index", &PROVIDERS[0], test_tool_calls_no_index);
	g_test_add_data_func("/ai-glib/http-stream/grok/tool-calls-no-index", &PROVIDERS[1], test_tool_calls_no_index);
	g_test_add_func("/ai-glib/http-stream/gemini/signature-chat", test_gemini_signature_chat);
	g_test_add_func("/ai-glib/http-stream/gemini/signature-stream", test_gemini_signature_stream);

	return g_test_run();
}
