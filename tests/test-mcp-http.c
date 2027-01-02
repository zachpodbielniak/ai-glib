/*
 * test-mcp-http.c - MCP servers over HTTP
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A loopback MCP server on a thread of its own: streamable HTTP with JSON
 * and with event-stream answers, sessions, and the older HTTP+SSE
 * transport.  What it does is chosen per test.
 */

#include <string.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>

#include "ai-glib.h"
#include "test-last-ref.h"

typedef enum
{
	MODE_JSON = 0,
	MODE_EVENTS,
	MODE_BAD_ID,        /* its event ids would be two header lines */
	MODE_LEGACY,
	MODE_LEGACY_ELSEWHERE,
	MODE_LOGIN,
	MODE_REDIRECT,
	MODE_NOT_JSON,
	MODE_HUGE,
	MODE_CUT,           /* an event stream that ends without the answer */
	MODE_EMPTY,         /* 202 for a request */
	MODE_RPC_ERROR      /* HTTP 400 with a JSON-RPC error in it */
} Mode;

typedef struct
{
	GThread           *thread;
	GMainContext      *context;
	GMainLoop         *loop;
	SoupServer        *server;
	SoupServerMessage *stream;     /* legacy: the open GET */
	gchar             *url;

	/* under the lock */
	GMutex             lock;
	GCond              ready;
	Mode               mode;
	gboolean           drop_session;
	guint              initializes;
	guint              calls;
	gchar             *authorization;
	gchar             *custom;
	gchar             *session;
	gchar             *version;
	guint              streams;
	gchar             *last_id;
} Peer;

static gchar *
peer_answer(Peer *peer, JsonObject *message)
{
	const gchar *method = json_object_get_string_member_with_default(message, "method", "");
	gint64 id = json_object_get_int_member_with_default(message, "id", 0);
	const gchar *result = "{}";
	g_autofree gchar *echo = NULL;

	if (id == 0)
		return NULL;
	if (g_str_equal(method, "initialize"))
	{
		peer->initializes++;
		result = "{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"web\",\"version\":\"3\"}}";
	}
	else if (g_str_equal(method, "tools/list"))
		result = "{\"tools\":[{\"name\":\"echo\"},{\"name\":\"odd\"}]}";
	else if (g_str_equal(method, "tools/call"))
	{
		peer->calls++;
		if (peer->mode == MODE_RPC_ERROR)
			return g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%" G_GINT64_FORMAT
				",\"error\":{\"code\":-32602,\"message\":\"no such island\"}}", id);
		echo = g_strdup_printf("{\"content\":[{\"type\":\"text\",\"text\":\"call %u\"}]}", peer->calls);
		result = echo;
	}
	return g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%" G_GINT64_FORMAT ",\"result\":%s}", id, result);
}

static void
respond(SoupServerMessage *msg, guint status, const gchar *type, const gchar *body)
{
	soup_server_message_set_status(msg, status, NULL);
	if (body != NULL)
		soup_server_message_set_response(msg, type, SOUP_MEMORY_COPY, body, strlen(body));
}

static void
push_event(Peer *peer, const gchar *event, const gchar *data)
{
	g_autofree gchar *text = g_strdup_printf("%s%s%sdata: %s\r\n\r\n", event != NULL ? "event: " : "",
	                                         event != NULL ? event : "", event != NULL ? "\r\n" : "", data);

	soup_message_body_append(soup_server_message_get_response_body(peer->stream), SOUP_MEMORY_COPY, text, strlen(text));
}

static void
on_request(SoupServer *server, SoupServerMessage *msg, const char *path, GHashTable *query, gpointer data)
{
	Peer *peer = data;
	SoupMessageHeaders *headers = soup_server_message_get_request_headers(msg);
	SoupMessageBody *body = soup_server_message_get_request_body(msg);
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *answer = NULL;
	g_autofree gchar *text = NULL;
	gboolean is_call;

	(void)server;
	(void)path;
	(void)query;

	g_mutex_lock(&peer->lock);
	g_free(peer->authorization);
	peer->authorization = g_strdup(soup_message_headers_get_one(headers, "Authorization"));
	g_free(peer->custom);
	peer->custom = g_strdup(soup_message_headers_get_one(headers, "X-Team"));

	if (g_str_equal(soup_server_message_get_method(msg), "GET"))
	{
		if (peer->mode == MODE_LEGACY || peer->mode == MODE_LEGACY_ELSEWHERE)
		{
			g_set_object(&peer->stream, msg);
			soup_server_message_set_status(msg, 200, NULL);
			soup_message_headers_set_encoding(soup_server_message_get_response_headers(msg), SOUP_ENCODING_CHUNKED);
			soup_message_headers_replace(soup_server_message_get_response_headers(msg), "Content-Type", "text/event-stream");
			push_event(peer, "endpoint", peer->mode == MODE_LEGACY ? "/post?s=1" : "http://127.0.0.2:9/post");
		}
		else if (peer->mode == MODE_BAD_ID)
		{
			peer->streams++;
			g_free(peer->last_id);
			peer->last_id = g_strdup(soup_message_headers_get_one(headers, "Last-Event-ID"));
			respond(msg, 200, "text/event-stream",
				"id: good\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\"}\n\n"
				"id: 5\rX-Evil: 1\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\"}\n\n");
		}
		else
		{
			respond(msg, 405, NULL, NULL);
		}
		g_mutex_unlock(&peer->lock);
		return;
	}

	if (peer->mode == MODE_LOGIN)
	{
		respond(msg, 401, NULL, NULL);
		g_mutex_unlock(&peer->lock);
		return;
	}
	if (peer->mode == MODE_REDIRECT)
	{
		soup_server_message_set_redirect(msg, 307, "http://127.0.0.1:1/elsewhere");
		g_mutex_unlock(&peer->lock);
		return;
	}

	text = g_strndup(body->data, body->length);
	node = json_from_string(text, NULL);
	g_assert_nonnull(node);
	is_call = strstr(text, "tools/call") != NULL;

	if (strstr(text, "\"initialize\"") == NULL && peer->mode != MODE_LEGACY)
	{
		g_free(peer->session);
		peer->session = g_strdup(soup_message_headers_get_one(headers, "Mcp-Session-Id"));
		if (peer->drop_session)
		{
			peer->drop_session = FALSE;
			respond(msg, 404, NULL, NULL);
			g_mutex_unlock(&peer->lock);
			return;
		}
	}
	else
	{
		soup_message_headers_replace(soup_server_message_get_response_headers(msg), "Mcp-Session-Id", "sess-1");
	}
	if (is_call)
	{
		g_free(peer->version);
		peer->version = g_strdup(soup_message_headers_get_one(headers, "MCP-Protocol-Version"));
	}

	answer = peer_answer(peer, json_node_get_object(node));
	if (answer == NULL || (is_call && peer->mode == MODE_EMPTY))
	{
		respond(msg, 202, NULL, NULL);
	}
	else if (peer->mode == MODE_LEGACY)
	{
		push_event(peer, NULL, answer);
		soup_server_message_unpause(peer->stream);
		respond(msg, 202, NULL, NULL);
	}
	else if (is_call && peer->mode == MODE_NOT_JSON)
	{
		respond(msg, 200, "application/json", "<html>");
	}
	else if (is_call && peer->mode == MODE_RPC_ERROR)
	{
		respond(msg, 400, "application/json", answer);
	}
	else if (is_call && peer->mode == MODE_CUT)
	{
		respond(msg, 200, "text/event-stream", ": hello\n\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}\n\n");
	}
	else if (is_call && peer->mode == MODE_HUGE)
	{
		g_autofree gchar *huge = g_strnfill(9 * 1024 * 1024, ' ');

		respond(msg, 200, "application/json", huge);
	}
	else if (peer->mode == MODE_EVENTS)
	{
		/* Split over two data lines, which join with a line break. */
		gchar *comma = strchr(answer, ',');
		g_autofree gchar *first = g_strndup(answer, (gsize)(comma + 1 - answer));
		g_autofree gchar *events = g_strdup_printf(
			": ping\r\n\r\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\"}\r\n\r\n"
			"event: message\r\nid: 4\r\ndata: %s\r\ndata: %s\r\n\r\n", first, comma + 1);

		respond(msg, 200, "text/event-stream", events);
	}
	else
	{
		respond(msg, 200, "application/json", answer);
	}
	g_mutex_unlock(&peer->lock);
}

static gpointer
peer_thread(gpointer data)
{
	Peer *peer = data;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	g_main_context_push_thread_default(peer->context);
	peer->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(peer->server, NULL, on_request, peer, NULL);
	soup_server_listen_local(peer->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error);
	g_assert_no_error(error);
	uris = soup_server_get_uris(peer->server);
	g_mutex_lock(&peer->lock);
	peer->url = g_uri_to_string(uris->data);
	g_cond_signal(&peer->ready);
	g_mutex_unlock(&peer->lock);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	g_main_loop_run(peer->loop);
	g_clear_object(&peer->stream);
	soup_server_disconnect(peer->server);
	g_clear_object(&peer->server);
	while (g_main_context_iteration(peer->context, FALSE))
		;
	g_main_context_pop_thread_default(peer->context);
	return NULL;
}

/* ------------------------------------------------------------------ */

typedef struct
{
	Peer            peer;
	AiMcpTools     *tools;
	AiToolExecutor *executor;
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	Peer *peer = &f->peer;

	g_mutex_init(&peer->lock);
	g_cond_init(&peer->ready);
	peer->mode = GPOINTER_TO_INT(data);
	peer->context = g_main_context_new();
	peer->loop = g_main_loop_new(peer->context, FALSE);
	peer->thread = g_thread_new("mcp-peer", peer_thread, peer);
	g_mutex_lock(&peer->lock);
	while (peer->url == NULL)
		g_cond_wait(&peer->ready, &peer->lock);
	g_mutex_unlock(&peer->lock);

	f->tools = ai_mcp_tools_new(NULL);
	f->executor = ai_tool_executor_new_empty();
	ai_mcp_tools_set_executor(f->tools, f->executor);
	g_object_set(f->tools, "start-timeout-ms", 5000u, "call-timeout-ms", 5000u, NULL);
}

static void
configure(Fixture *f, const gchar *type, const gchar *url)
{
	g_autofree gchar *path = g_build_filename(g_get_user_config_dir(), "ai-glib", "mcp.json", NULL);
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autofree gchar *json = g_strdup_printf(
		"{\"mcpServers\":{\"web\":{\"type\":\"%s\",\"url\":\"%s?key=s3cret\","
		"\"headers\":{\"Authorization\":\"Bearer ${WEB_TOKEN}\",\"X-Team\":\"blue\"}}}}",
		type, url != NULL ? url : f->peer.url);

	g_mkdir_with_parents(dir, 0700);
	g_assert_true(g_file_set_contents(path, json, -1, NULL));
}

static void
on_done(GObject *source, GAsyncResult *result, gpointer data)
{
	(void)source;
	*(GAsyncResult **)data = g_object_ref(result);
}

static void
start(Fixture *f)
{
	g_autoptr(GAsyncResult) result = NULL;

	ai_mcp_tools_start_async(f->tools, NULL, on_done, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(ai_mcp_tools_start_finish(f->tools, result, NULL));
}

static void
teardown(Fixture *f, gconstpointer data)
{
	g_autoptr(GAsyncResult) result = NULL;
	Peer *peer = &f->peer;
	(void)data;

	ai_mcp_tools_shutdown_async(f->tools, NULL, on_done, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_clear_object(&result);
	test_finalize_object(f->tools);
	g_clear_object(&f->executor);

	g_main_loop_quit(peer->loop);
	g_thread_join(peer->thread);
	g_main_loop_unref(peer->loop);
	g_main_context_unref(peer->context);
	g_free(peer->url);
	g_free(peer->authorization);
	g_free(peer->custom);
	g_free(peer->session);
	g_free(peer->version);
	g_free(peer->last_id);
	g_mutex_clear(&peer->lock);
	g_cond_clear(&peer->ready);
}

static gchar *
call(Fixture *f, GError **error)
{
	g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string("c1", "web__echo", "{}");

	return ai_tool_executor_execute(f->executor, use, NULL, error);
}

static AiMcpServer *
the_server(Fixture *f)
{
	GList *list = ai_mcp_tools_list_servers(f->tools);
	AiMcpServer *server;

	g_assert_cmpuint(g_list_length(list), ==, 1);
	server = list->data;
	g_list_free(list);
	return server;
}

static void
assert_works(Fixture *f)
{
	g_autoptr(AiMcpServer) server = the_server(f);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	g_assert_cmpstr(ai_mcp_server_get_error(server), ==, NULL);
	g_assert_cmpint(ai_mcp_server_get_state(server), ==, AI_MCP_SERVER_READY);
	first = call(f, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(first, ==, "call 1");
	second = call(f, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(second, ==, "call 2");

	g_mutex_lock(&f->peer.lock);
	g_assert_cmpstr(f->peer.authorization, ==, "Bearer t0k");
	g_assert_cmpstr(f->peer.custom, ==, "blue");
	g_mutex_unlock(&f->peer.lock);
}

static void
test_streamable(Fixture *f, gconstpointer data)
{
	(void)data;

	configure(f, "http", NULL);
	start(f);
	assert_works(f);
	g_mutex_lock(&f->peer.lock);
	g_assert_cmpstr(f->peer.session, ==, "sess-1");
	g_assert_cmpstr(f->peer.version, ==, "2025-06-18");
	g_mutex_unlock(&f->peer.lock);
}

/* An event's id goes back in a header: one that is no header value is not
 * kept, and is not a critical of ours either. */
static void
test_bad_id(Fixture *f, gconstpointer data)
{
	gint64 until = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
	guint streams = 0;

	(void)data;
	configure(f, "http", NULL);
	start(f);
	while (streams < 2 && g_get_monotonic_time() < until)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(5000);
		g_mutex_lock(&f->peer.lock);
		streams = f->peer.streams;
		g_mutex_unlock(&f->peer.lock);
	}
	g_assert_cmpuint(streams, >=, 2);
	g_mutex_lock(&f->peer.lock);
	g_assert_cmpstr(f->peer.last_id, ==, "good");
	g_mutex_unlock(&f->peer.lock);
}

static void
test_legacy(Fixture *f, gconstpointer data)
{
	(void)data;

	configure(f, "sse", NULL);
	start(f);
	assert_works(f);
}

static void
assert_refused(Fixture *f, const gchar *type, const gchar *url, const gchar *words)
{
	g_autoptr(AiMcpServer) server = NULL;

	configure(f, type, url);
	start(f);
	server = the_server(f);
	g_assert_cmpint(ai_mcp_server_get_state(server), ==, AI_MCP_SERVER_FAILED);
	if (strstr(ai_mcp_server_get_error(server), words) == NULL)
		g_error("'%s' is not in: %s", words, ai_mcp_server_get_error(server));
	/* Neither the token nor the key in the query is in the message. */
	g_assert_null(strstr(ai_mcp_server_get_error(server), "t0k"));
	g_assert_null(strstr(ai_mcp_server_get_error(server), "s3cret"));
	g_assert_null(ai_tool_executor_get_tools(f->executor));
}

static void
test_login(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_refused(f, "http", NULL, "OAuth sign-in is not supported");
}

static void
test_redirect(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_refused(f, "http", NULL, "Redirect refused");
}

static void
test_endpoint_elsewhere(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_refused(f, "sse", NULL, "another host");
}

/* Nobody there: an error and no warning, though warnings are fatal. */
static void
test_unreachable(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_refused(f, "http", "http://127.0.0.1:1/", "http://127.0.0.1/");
}

static void
assert_call_error(Fixture *f, gint code, const gchar *words)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	gint64 before = g_get_monotonic_time();

	configure(f, "http", NULL);
	start(f);
	text = call(f, &error);
	g_assert_null(text);
	g_assert_nonnull(error);
	if (strstr(error->message, words) == NULL)
		g_error("'%s' is not in: %s", words, error->message);
	if (code >= 0)
		g_assert_error(error, AI_ERROR, code);
	/* Reported, rather than waited for until the call times out. */
	g_assert_cmpint(g_get_monotonic_time() - before, <, 4 * G_USEC_PER_SEC);
}

static void
test_not_json(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_call_error(f, AI_ERROR_INVALID_RESPONSE, "did not answer");
}

static void
test_empty(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_call_error(f, AI_ERROR_INVALID_RESPONSE, "did not answer");
}

static void
test_cut(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_call_error(f, AI_ERROR_TOOL_ERROR, "closed before the answer");
}

static void
test_huge(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_call_error(f, AI_ERROR_INVALID_RESPONSE, "sent more than");
}

static void
test_rpc_error(Fixture *f, gconstpointer data)
{
	(void)data;
	assert_call_error(f, AI_ERROR_TOOL_ERROR, "no such island");
}

/* A session the server forgot is opened anew; the call that found out
 * fails and the next one works. */
static void
test_session_lost(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	(void)data;

	configure(f, "http", NULL);
	start(f);
	g_mutex_lock(&f->peer.lock);
	f->peer.drop_session = TRUE;
	g_mutex_unlock(&f->peer.lock);
	first = call(f, &error);
	g_assert_null(first);
	g_assert_nonnull(strstr(error->message, "ended the session"));
	g_clear_error(&error);
	second = call(f, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(second, ==, "call 1");
	g_mutex_lock(&f->peer.lock);
	g_assert_cmpuint(f->peer.initializes, ==, 2);
	g_mutex_unlock(&f->peer.lock);
}

#define ADD(path, mode, func) \
	g_test_add("/mcp-http/" path, Fixture, GINT_TO_POINTER(mode), setup, func, teardown)

int
main(int argc, char *argv[])
{
	g_autofree gchar *sandbox = g_dir_make_tmp("mcp-http-XXXXXX", NULL);
	g_autofree gchar *state = g_build_filename(sandbox, "state", NULL);
	g_autofree gchar *config = g_build_filename(sandbox, "ai-glib", "mcp.json", NULL);
	g_autofree gchar *config_dir = g_path_get_dirname(config);
	gint status;

	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_CONFIG_HOME", sandbox, TRUE);
	g_setenv("XDG_STATE_HOME", state, TRUE);
	g_setenv("WEB_TOKEN", "t0k", TRUE);
	g_unsetenv("http_proxy");
	g_test_init(&argc, &argv, NULL);

	ADD("streamable/json", MODE_JSON, test_streamable);
	ADD("streamable/bad-event-id", MODE_BAD_ID, test_bad_id);
	ADD("streamable/events", MODE_EVENTS, test_streamable);
	ADD("streamable/session-lost", MODE_JSON, test_session_lost);
	ADD("legacy", MODE_LEGACY, test_legacy);
	ADD("legacy/endpoint-elsewhere", MODE_LEGACY_ELSEWHERE, test_endpoint_elsewhere);
	ADD("login", MODE_LOGIN, test_login);
	ADD("redirect", MODE_REDIRECT, test_redirect);
	ADD("unreachable", MODE_JSON, test_unreachable);
	ADD("not-json", MODE_NOT_JSON, test_not_json);
	ADD("huge", MODE_HUGE, test_huge);
	ADD("cut", MODE_CUT, test_cut);
	ADD("empty", MODE_EMPTY, test_empty);
	ADD("rpc-error", MODE_RPC_ERROR, test_rpc_error);

	status = g_test_run();
	g_unlink(config);
	g_rmdir(config_dir);
	g_rmdir(sandbox);
	return status;
}
