/*
 * test-trace.c - Spans: what opens and closes them, and where they go
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-json-util.h"
#include "core/ai-wire-log-private.h"
#include "test-server.h"

#define PROMPT "the words of the prompt"
#define REPLY  "the words of the reply"

static gchar *home;

/* ── Helpers ──────────────────────────────────────────────────────── */

static gboolean
on_late(gpointer user_data)
{
	(void)user_data;
	g_error("nothing happened for 20 s");
	return G_SOURCE_REMOVE;
}

static void
wait_for(gboolean *flag)
{
	guint late = g_timeout_add_seconds(20, on_late, NULL);

	while (!*flag)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(late);
}

static void
on_streamed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;

	response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result, &error);
	g_object_set_data(source, "failed", GINT_TO_POINTER(response == NULL));
	*(gboolean *)user_data = TRUE;
}

static void
on_chatted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;

	response = ai_provider_chat_finish(AI_PROVIDER(source), result, &error);
	*(gboolean *)user_data = TRUE;
}

static void
ask(GObject *client, gboolean stream)
{
	g_autoptr(AiMessage) message = ai_message_new_user(PROMPT);
	GList *messages = g_list_append(NULL, message);
	gboolean done = FALSE;

	if (stream)
		ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL, 100,
		                                NULL, NULL, on_streamed, &done);
	else
		ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 100, NULL, NULL,
		                       on_chatted, &done);
	wait_for(&done);
	g_list_free(messages);
}

/* A new default trace writing to @name; the spans come from read_spans(). */
static AiTrace *
start_trace(const gchar *name)
{
	g_autofree gchar *path = g_build_filename(home, name, NULL);
	AiTrace *trace = ai_trace_new(path);

	ai_trace_set_default(trace);
	return trace;
}

typedef struct
{
	gchar  *name;
	gchar  *id;
	gchar  *parent;
	gchar  *trace;
	gchar  *error;
	gchar  *attrs;
	gint64  length;
} Span;

static void
span_free(gpointer data)
{
	Span *span = data;

	g_free(span->name);
	g_free(span->id);
	g_free(span->parent);
	g_free(span->trace);
	g_free(span->error);
	g_free(span->attrs);
	g_free(span);
}

/* Every span in the file, and a check that no content is among them. */
static GPtrArray *
read_spans(AiTrace *trace)
{
	GPtrArray *spans = g_ptr_array_new_with_free_func(span_free);
	g_autofree gchar *data = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	g_assert_true(ai_trace_flush(trace, 5000));
	if (!g_file_get_contents(ai_trace_get_path(trace), &data, NULL, NULL))
		return spans;
	g_assert_null(strstr(data, PROMPT));
	g_assert_null(strstr(data, REPLY));
	g_assert_null(strstr(data, "rm -rf"));

	lines = g_strsplit(data, "\n", -1);
	for (i = 0; lines[i] != NULL && lines[i][0] != '\0'; i++)
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *object;
		JsonNode *attrs;
		Span *span = g_new0(Span, 1);

		g_assert_true(json_parser_load_from_data(parser, lines[i], -1, NULL));
		object = ai_json_root_object(parser);
		span->name = g_strdup(ai_json_get_string(object, "name", NULL));
		span->id = g_strdup(ai_json_get_string(object, "span", NULL));
		span->parent = g_strdup(ai_json_get_string(object, "parent", NULL));
		span->trace = g_strdup(ai_json_get_string(object, "trace", NULL));
		span->error = g_strdup(ai_json_get_string(object, "error", NULL));
		span->length = ai_json_get_int(object, "dur", -1);
		attrs = ai_json_get_node(object, "attrs");
		span->attrs = attrs != NULL ? json_to_string(attrs, FALSE) : g_strdup("{}");
		g_assert_cmpint(span->length, >=, 0);
		g_assert_cmpuint(strlen(span->trace), ==, 32);
		g_assert_cmpuint(strlen(span->id), ==, 16);
		g_ptr_array_add(spans, span);
	}

	return spans;
}

static guint
count_spans(GPtrArray *spans, const gchar *name)
{
	guint n = 0;
	guint i;

	for (i = 0; i < spans->len; i++)
		n += g_str_equal(((Span *)g_ptr_array_index(spans, i))->name, name);

	return n;
}

/* The only span called @name. */
static Span *
the_span(GPtrArray *spans, const gchar *name)
{
	guint i;

	g_assert_cmpuint(count_spans(spans, name), ==, 1);
	for (i = 0; i < spans->len; i++)
	{
		Span *span = g_ptr_array_index(spans, i);

		if (g_str_equal(span->name, name))
			return span;
	}
	g_assert_not_reached();
	return NULL;
}

static gchar *
write_script(const gchar *name, const gchar *body)
{
	gchar *path = g_build_filename(home, name, NULL);

	g_assert_true(g_file_set_contents_full(path, body, -1, G_FILE_SET_CONTENTS_NONE,
	                                       0700, NULL));
	return path;
}

#define TOOL_TURN \
	"#!/bin/sh\ncat > /dev/null\n" \
	"echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\"," \
	"\"id\":\"t1\",\"name\":\"Bash\",\"input\":{\"command\":\"rm -rf x\"}}]}}'\n" \
	"sleep 0.05\n" \
	"echo '{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"tool_result\"," \
	"\"tool_use_id\":\"t1\",\"content\":\"gone\",\"is_error\":true}]}}'\n" \
	"echo '{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\"," \
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"" REPLY "\"}}}'\n" \
	"echo '{\"type\":\"result\",\"is_error\":false,\"result\":\"" REPLY "\"," \
	"\"session_id\":\"s\",\"usage\":{\"input_tokens\":3,\"output_tokens\":4}}'\n"

static AiGrokBuildClient *
tool_client(void)
{
	AiGrokBuildClient *client = ai_grok_build_client_new();
	g_autofree gchar *cli = write_script("tool-cli", TOOL_TURN);

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	return client;
}

/* ── What the library reports ─────────────────────────────────────── */

static void
test_cli_request(void)
{
	g_autoptr(AiTrace) trace = start_trace("cli.jsonl");
	g_autoptr(AiGrokBuildClient) client = tool_client();
	g_autoptr(GPtrArray) spans = NULL;
	Span *request;
	Span *tool;

	ask(G_OBJECT(client), TRUE);
	spans = read_spans(trace);

	g_assert_cmpuint(spans->len, ==, 5);
	request = the_span(spans, "request");
	g_assert_null(request->parent);
	g_assert_null(request->error);
	g_assert_nonnull(strstr(request->attrs, "\"provider\":\"grok-build\""));
	g_assert_nonnull(strstr(request->attrs, "\"input_tokens\":3"));
	g_assert_cmpstr(the_span(spans, "spawn")->parent, ==, request->id);
	g_assert_cmpstr(the_span(spans, "process")->parent, ==, request->id);
	g_assert_cmpstr(the_span(spans, "first token")->parent, ==, request->id);
	tool = the_span(spans, "tool");
	g_assert_cmpstr(tool->parent, ==, request->id);
	g_assert_cmpstr(tool->attrs, ==, "{\"tool\":\"Bash\"}");
	g_assert_cmpstr(tool->error, ==, "tool-error");
	g_assert_cmpint(tool->length, >=, 40000);
	ai_trace_set_default(NULL);
}

/* Not streamed: no event ends the request, so the process does. */
static void
test_cli_chat(void)
{
	g_autoptr(AiTrace) trace = start_trace("cli-chat.jsonl");
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	g_autofree gchar *cli = write_script("fails", "#!/bin/sh\ncat > /dev/null\nexit 3\n");
	g_autoptr(GPtrArray) spans = NULL;

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ask(G_OBJECT(client), FALSE);
	spans = read_spans(trace);
	g_assert_cmpstr(the_span(spans, "process")->error, ==, "exit:3");
	g_assert_cmpstr(the_span(spans, "request")->error, ==, "exit:3");
	ai_trace_set_default(NULL);
}

static void
test_http_request(void)
{
	g_autoptr(AiTrace) trace = start_trace("http.jsonl");
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(AiOpenAIClient) client = NULL;
	g_autoptr(GPtrArray) spans = NULL;
	TServer *server = tserver_new();
	Span *request;

	ai_config_set_api_key(config, AI_PROVIDER_OPENAI, "k");
	ai_config_set_base_url(config, AI_PROVIDER_OPENAI, server->base_url);
	client = ai_openai_client_new_with_config(config);
	tserver_set_response_full(server, 200, "text/event-stream",
		"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"" REPLY "\"}}]}\n\n"
		"data: {\"id\":\"1\",\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
		"data: [DONE]\n\n");
	tserver_set_delay(server, 30);
	ask(G_OBJECT(client), TRUE);
	spans = read_spans(trace);
	request = the_span(spans, "request");
	g_assert_null(request->error);
	g_assert_nonnull(strstr(request->attrs, "\"status\":200"));
	g_assert_cmpint(the_span(spans, "first token")->length, >=, 25000);
	g_ptr_array_unref(spans);

	/* A refusal: the status, and not the server's sentence. */
	tserver_set_response(server, 401, "{\"error\":{\"message\":\"" REPLY "\"}}");
	g_unlink(ai_trace_get_path(trace));
	ask(G_OBJECT(client), FALSE);
	spans = read_spans(trace);
	g_assert_cmpstr(the_span(spans, "request")->error, ==, "http:401");
	tserver_free(server);
	ai_trace_set_default(NULL);
}

static void
on_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	ai_conversation_send_finish(AI_CONVERSATION(source), result, &error);
	*(gboolean *)user_data = TRUE;
}

/* A conversation's turn holds everything its provider did. */
static void
test_turn(void)
{
	g_autoptr(AiTrace) trace = start_trace("turn.jsonl");
	g_autoptr(AiGrokBuildClient) client = tool_client();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(client));
	g_autoptr(GPtrArray) spans = NULL;
	gboolean done = FALSE;
	Span *turn;
	guint i;

	ai_conversation_send_async(conversation, PROMPT, NULL, on_sent, &done);
	wait_for(&done);
	spans = read_spans(trace);
	turn = the_span(spans, "turn");
	g_assert_null(turn->parent);
	g_assert_null(turn->error);
	g_assert_cmpstr(the_span(spans, "request")->parent, ==, turn->id);
	g_assert_cmpstr(the_span(spans, "tool")->parent, ==, turn->id);
	for (i = 0; i < spans->len; i++)
		g_assert_cmpstr(((Span *)g_ptr_array_index(spans, i))->trace, ==, turn->trace);
	ai_trace_set_default(NULL);
}

static gint
on_approval(AiToolExecutor *executor, AiToolUse *tool, gpointer user_data)
{
	(void)executor;
	(void)tool;
	g_usleep(30000);
	/* Denied once, the model gives up. */
	tserver_set_response(user_data, 200,
		"{\"id\":\"m2\",\"stop_reason\":\"end_turn\",\"content\":"
		"[{\"type\":\"text\",\"text\":\"" REPLY "\"}]}");
	return AI_TOOL_APPROVAL_DENY;
}

/* The time a person took is its own span. */
static void
test_approval(void)
{
	g_autoptr(AiTrace) trace = start_trace("approval.jsonl");
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(AiClaudeClient) client = NULL;
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new();
	g_autoptr(AiMessage) message = ai_message_new_user(PROMPT);
	g_autoptr(GPtrArray) spans = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *answer = NULL;
	GList *messages = g_list_append(NULL, message);
	TServer *server = tserver_new();
	Span *approval;

	ai_config_set_api_key(config, AI_PROVIDER_CLAUDE, "k");
	ai_config_set_base_url(config, AI_PROVIDER_CLAUDE, server->base_url);
	client = ai_claude_client_new_with_config(config);
	tserver_set_response(server, 200,
		"{\"id\":\"m\",\"stop_reason\":\"tool_use\",\"content\":[{\"type\":\"tool_use\","
		"\"id\":\"t1\",\"name\":\"bash\",\"input\":{\"command\":\"rm -rf x\"}}]}");
	g_signal_connect(executor, "approval-requested", G_CALLBACK(on_approval), server);
	answer = ai_tool_executor_run(executor, AI_PROVIDER(client), messages, NULL, 100,
	                              NULL, &error);
	g_list_free(messages);

	spans = read_spans(trace);
	g_assert_no_error(error);
	approval = the_span(spans, "approval");
	g_assert_cmpint(approval->length, >=, 25000);
	g_assert_nonnull(strstr(approval->attrs, "\"tool\":\"bash\""));
	tserver_free(server);
	ai_trace_set_default(NULL);
}

static gboolean
on_block(gpointer user_data)
{
	g_usleep(200000);
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

static gboolean
on_beat(gpointer user_data)
{
	(*(guint *)user_data)++;
	return G_SOURCE_CONTINUE;
}

/* A loop that was not looking, and one that was. */
static void
test_stall(void)
{
	g_autofree gchar *path = g_build_filename(home, "stall.jsonl", NULL);
	g_autoptr(AiTrace) trace = g_object_new(AI_TYPE_TRACE, "path", path,
	                                        "stall-threshold-ms", 100, NULL);
	g_autoptr(GPtrArray) spans = NULL;
	gboolean blocked = FALSE;
	guint beats = 0;
	guint beat;
	guint watch;

	watch = ai_trace_watch_loop(trace, NULL);
	g_assert_cmpuint(watch, >, 0);
	beat = g_timeout_add(5, on_beat, &beats);
	while (beats < 30)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(beat);
	g_idle_add(on_block, &blocked);
	wait_for(&blocked);
	beats = 0;
	beat = g_timeout_add(5, on_beat, &beats);
	while (beats < 10)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(beat);
	ai_trace_unwatch_loop(trace, watch);
	ai_trace_unwatch_loop(trace, watch);

	spans = read_spans(trace);
	/* A busy machine can add stalls of its own; ours is among them. */
	g_assert_cmpuint(count_spans(spans, "stall"), >=, 1);
	{
		gint64 longest = 0;
		guint i;

		for (i = 0; i < spans->len; i++)
			longest = MAX(longest, ((Span *)g_ptr_array_index(spans, i))->length);
		g_assert_cmpint(longest, >=, 150000);
	}
	g_assert_cmpint(G_OBJECT(trace)->ref_count, ==, 1);
}

/* ── A client and a trace that go away ────────────────────────────── */

/* Cancelled and dropped mid-turn: nothing stays open, nobody is kept. */
static void
test_dropped(void)
{
	g_autoptr(AiTrace) trace = start_trace("dropped.jsonl");
	AiGrokBuildClient *client = ai_grok_build_client_new();
	g_autofree gchar *cli = write_script("hangs",
		"#!/bin/sh\necho '{\"type\":\"assistant\",\"message\":{\"content\":"
		"[{\"type\":\"tool_use\",\"id\":\"t9\",\"name\":\"Bash\",\"input\":{}}]}}'\n"
		"exec sleep 30\n");
	g_autoptr(AiMessage) message = ai_message_new_user(PROMPT);
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GPtrArray) spans = NULL;
	GList *messages = g_list_append(NULL, message);
	gboolean done = FALSE;
	guint beats = 0;
	guint beat;
	gpointer weak = client;

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL, 100, NULL,
	                                cancellable, on_streamed, &done);
	beat = g_timeout_add(10, on_beat, &beats);
	while (beats < 20)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(beat);
	g_cancellable_cancel(cancellable);
	wait_for(&done);
	g_list_free(messages);
	g_object_add_weak_pointer(G_OBJECT(client), &weak);
	g_object_unref(client);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_null(weak);

	spans = read_spans(trace);
	g_assert_nonnull(the_span(spans, "request")->error);
	ai_trace_set_default(NULL);
}

/* ── Files ────────────────────────────────────────────────────────── */

static void
test_ring(void)
{
	g_autofree gchar *path = g_build_filename(home, "deep", "ring.jsonl", NULL);
	g_autofree gchar *older = g_strconcat(path, ".1", NULL);
	g_autofree gchar *drawn = NULL;
	g_autoptr(AiTrace) trace = g_object_new(AI_TYPE_TRACE, "path", path,
	                                        "max-bytes", (gint64)4096, NULL);
	g_autoptr(AiTrace) other = g_object_new(AI_TYPE_TRACE, "path", path,
	                                        "max-bytes", (gint64)4096, NULL);
	GStatBuf info;
	GStatBuf info_older;
	guint i;

	/* Two writers of one file, as two processes would be. */
	for (i = 0; i < 200; i++)
	{
		AiTrace *writer = i % 2 == 0 ? trace : other;

		ai_trace_end(writer, ai_trace_begin(writer, "step", 0), NULL);
	}
	g_assert_true(ai_trace_flush(trace, 5000));
	g_assert_cmpint(g_stat(path, &info), ==, 0);
	g_assert_cmpint(g_stat(older, &info_older), ==, 0);
	g_assert_cmpint(info.st_size + info_older.st_size, <=, 4096 + 512);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);

	drawn = ai_trace_dup_waterfall(path, 3, 20, NULL);
	g_assert_nonnull(drawn);
	/* Three roots, each under a line with its time. */
	{
		g_auto(GStrv) lines = g_strsplit(drawn, "\n", -1);

		g_assert_cmpuint(g_strv_length(lines), ==, 9);
	}
}

static void
test_waterfall(void)
{
	g_autofree gchar *path = g_build_filename(home, "drawn.jsonl", NULL);
	g_autofree gchar *drawn = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *turn;
	const gchar *request;
	const gchar *tool;

	/* Children first, as they are written; a stray line; a loop. */
	g_assert_true(g_file_set_contents(path,
		"{\"trace\":\"aa\",\"span\":\"3\",\"parent\":\"1\",\"name\":\"tool\",\"start\":1500000,"
		"\"dur\":500000,\"attrs\":{\"tool\":\"Bash\"}}\n"
		"{\"trace\":\"aa\",\"span\":\"2\",\"parent\":\"1\",\"name\":\"request\",\"start\":1000000,"
		"\"dur\":500000,\"attrs\":{\"input_tokens\":3},\"error\":\"http:500\"}\n"
		"half a li\n"
		"{\"trace\":\"aa\",\"span\":\"1\",\"name\":\"turn\",\"start\":1000000,\"dur\":1000000}\n"
		"{\"trace\":\"bb\",\"span\":\"9\",\"parent\":\"9\",\"name\":\"odd\",\"start\":5,\"dur\":\"x\"}\n"
		"{\"trace\":7}\nnull\n", -1, NULL));
	drawn = ai_trace_dup_waterfall(path, 0, 10, &error);
	g_assert_no_error(error);
	turn = strstr(drawn, "  turn               |##########|   1000.0 ms  \n");
	request = strstr(drawn, "    request          |#####     |    500.0 ms  input_tokens=3 [http:500]\n");
	tool = strstr(drawn, "    tool             |     #####|    500.0 ms  tool=Bash\n");
	g_assert_nonnull(turn);
	g_assert_nonnull(request);
	g_assert_nonnull(tool);
	g_assert_true(turn < request && request < tool);

	g_unlink(path);
	g_assert_null(ai_trace_dup_waterfall(path, 0, 0, &error));
	g_assert_nonnull(error);
}

/* ── OTLP ─────────────────────────────────────────────────────────── */

static void
test_otlp(void)
{
	TServer *server = tserver_new();
	g_autofree gchar *path = g_build_filename(home, "otlp.jsonl", NULL);
	g_autoptr(AiTrace) trace = g_object_new(AI_TYPE_TRACE, "path", path,
		"otlp-endpoint", server->base_url, "service-name", "test", NULL);
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *asked = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *auth = NULL;
	JsonObject *root;
	JsonObject *resource;
	JsonObject *scope;
	JsonObject *span;
	guint64 id;

	id = ai_trace_begin(trace, "turn", 0);
	ai_trace_set_number(trace, id, "n", 5);
	ai_trace_set_text(trace, id, "model", "m");
	ai_trace_end(trace, id, "x:1");
	ai_trace_end(trace, id, NULL);
	g_assert_true(ai_trace_flush(trace, 10000));

	asked = tserver_dup_last_path(server);
	g_assert_cmpstr(asked, ==, "/v1/traces");
	auth = tserver_dup_header(server, "authorization");
	g_assert_null(auth);
	g_assert_cmpuint(tserver_hits(server), ==, 1);
	root = tserver_last_json(server, &parser);
	resource = ai_json_array_get_object(ai_json_get_array(root, "resourceSpans"), 0);
	scope = ai_json_array_get_object(ai_json_get_array(resource, "scopeSpans"), 0);
	span = ai_json_array_get_object(ai_json_get_array(scope, "spans"), 0);
	g_assert_cmpstr(ai_json_get_string(span, "name", NULL), ==, "turn");
	g_assert_cmpuint(strlen(ai_json_get_string(span, "traceId", "")), ==, 32);
	g_assert_cmpuint(strlen(ai_json_get_string(span, "spanId", "")), ==, 16);
	g_assert_null(ai_json_get_node(span, "parentSpanId"));
	/* Nanoseconds and 64-bit numbers are strings in OTLP's JSON. */
	g_assert_cmpuint(strlen(ai_json_get_string(span, "startTimeUnixNano", "")), ==, 19);
	g_assert_cmpint(ai_json_get_int(ai_json_get_object(span, "status"), "code", 0), ==, 2);
	body = tserver_dup_last_body(server);
	g_assert_nonnull(strstr(body, "{\"key\":\"n\",\"value\":{\"intValue\":\"5\"}}"));
	g_assert_nonnull(strstr(body, "{\"key\":\"model\",\"value\":{\"stringValue\":\"m\"}}"));
	g_assert_nonnull(strstr(body, "{\"key\":\"service.name\",\"value\":{\"stringValue\":\"test\"}}"));
	tserver_free(server);
}

/* A collector that is away costs the spans' export, and never the loop. */
static void
test_otlp_away(void)
{
	TServer *server = tserver_new();
	g_autofree gchar *path = g_build_filename(home, "away.jsonl", NULL);
	g_autoptr(AiTrace) trace = g_object_new(AI_TYPE_TRACE, "path", path,
		"otlp-endpoint", server->base_url, NULL);
	g_autoptr(GPtrArray) spans = NULL;
	gint64 began = g_get_monotonic_time();
	guint beats = 0;
	guint beat;

	tserver_set_delay(server, 500);
	tserver_set_response(server, 503, "{}");
	ai_trace_end(trace, ai_trace_begin(trace, "turn", 0), NULL);
	beat = g_timeout_add(5, on_beat, &beats);
	while (g_get_monotonic_time() - began < 300000)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(beat);
	g_assert_cmpuint(beats, >=, 10);

	spans = read_spans(trace);
	g_assert_cmpuint(spans->len, ==, 1);
	tserver_free(server);
}

static void
test_off(void)
{
	g_autoptr(AiGrokBuildClient) client = tool_client();

	g_assert_null(ai_trace_get_default());
	g_assert_cmpint(ai_wire_state(), ==, 0);
	ask(G_OBJECT(client), TRUE);
	g_assert_null(g_object_get_qdata(G_OBJECT(client),
	                                 g_quark_from_static_string("ai-trace-state")));
}

int
main(int argc, char *argv[])
{
	gint status;

	home = g_dir_make_tmp("ai-trace-XXXXXX", NULL);
	g_assert_nonnull(home);
	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_unsetenv("AI_GLIB_TRACE");
	g_unsetenv("AI_GLIB_OTLP_ENDPOINT");
	g_unsetenv("AI_GLIB_WIRE_LOG");
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/trace/off", test_off);
	g_test_add_func("/trace/cli-request", test_cli_request);
	g_test_add_func("/trace/cli-chat", test_cli_chat);
	g_test_add_func("/trace/http-request", test_http_request);
	g_test_add_func("/trace/turn", test_turn);
	g_test_add_func("/trace/approval", test_approval);
	g_test_add_func("/trace/stall", test_stall);
	g_test_add_func("/trace/dropped", test_dropped);
	g_test_add_func("/trace/ring", test_ring);
	g_test_add_func("/trace/waterfall", test_waterfall);
	g_test_add_func("/trace/otlp", test_otlp);
	g_test_add_func("/trace/otlp-away", test_otlp_away);

	status = g_test_run();
	{
		g_autofree gchar *quoted = g_shell_quote(home);
		g_autofree gchar *command = g_strdup_printf("rm -rf -- %s", quoted);

		if (system(command) != 0)
			g_printerr("could not remove %s\n", home);
	}
	g_free(home);

	return status;
}
