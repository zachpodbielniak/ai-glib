/*
 * ai-mcp-http.c - MCP over HTTP
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * An McpTransport for the streamable HTTP transport (one URL, each
 * message a POST whose answer is JSON or an event stream, and an optional
 * GET stream for what the server says unasked) and for the HTTP+SSE one
 * it replaced (a GET stream that names the URL to POST to).
 *
 * mcp-glib has a transport of its own.  Four things rule it out here: it
 * warns when a server cannot be reached, which aborts under
 * fatal-warnings; its reconnect timer sits on the global default context,
 * not the thread the transport lives on; it carries a bearer token and no
 * other header; and a POST whose answer never comes is not reported.
 *
 * A server is configured with an exact address, so nothing here follows a
 * redirect, and no message leaves for another origin.
 */

#include "config.h"

#include <string.h>

#include "ai-glib.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"
#include "mcp/ai-mcp-link-private.h"

#define HTTP_CHUNK       (16384)
#define HTTP_RETRY_MAX   (60000)
#define HTTP_RETRY_TRIES (8)

struct _AiMcpHttp
{
	GObject            parent_instance;

	gchar             *url;
	gchar             *shown;           /* without query and userinfo */
	GUri              *uri;
	gchar            **headers;
	gboolean           legacy;
	gsize              max_bytes;

	/* Two, because libsoup opens two connections to a host: a stream that
	 * never ends would leave one for every call and its cancellation. */
	SoupSession       *session;
	SoupSession       *stream_session;
	GCancellable      *cancellable;     /* everything in flight */
	McpTransportState  state;
	gchar             *session_id;
	gchar             *protocol_version;
	gchar             *last_event_id;
	gchar             *post_url;        /* legacy: what the server named */
	GTask             *connect_task;    /* legacy: until it did */
	GSource           *retry;
	guint              retry_ms;
	guint              retries;
};

static void http_transport_init(McpTransportInterface *iface);
static void http_open_stream(AiMcpHttp *self);

G_DEFINE_TYPE_WITH_CODE(AiMcpHttp, ai_mcp_http, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(MCP_TYPE_TRANSPORT, http_transport_init))

static void
http_set_state(
	AiMcpHttp         *self,
	McpTransportState  state
){
	McpTransportState old = self->state;

	if (old == state)
		return;
	self->state = state;
	mcp_transport_emit_state_changed(MCP_TRANSPORT(self), old, state);
}

/* The connection is no use any more. */
static void
http_break(
	AiMcpHttp    *self,
	const GError *error
){
	if (self->connect_task != NULL)
	{
		g_autoptr(GTask) task = (GTask *)g_steal_pointer(&self->connect_task);

		g_task_return_error(task, g_error_copy(error));
		return;
	}
	if (self->state != MCP_TRANSPORT_STATE_CONNECTED)
		return;
	mcp_transport_emit_error(MCP_TRANSPORT(self), (GError *)error);
	http_set_state(self, MCP_TRANSPORT_STATE_ERROR);
}

static gint
uri_port(GUri *uri)
{
	gint port = g_uri_get_port(uri);

	if (port > 0)
		return port;
	return g_ascii_strcasecmp(g_uri_get_scheme(uri), "https") == 0 ? 443 : 80;
}

static gboolean
same_origin(
	GUri *a,
	GUri *b
){
	return g_ascii_strcasecmp(g_uri_get_scheme(a), g_uri_get_scheme(b)) == 0 &&
	       g_ascii_strcasecmp(g_uri_get_host(a) != NULL ? g_uri_get_host(a) : "",
	                          g_uri_get_host(b) != NULL ? g_uri_get_host(b) : "") == 0 &&
	       uri_port(a) == uri_port(b);
}

/*
 * Always declared as credentialed: the headers usually are, and the
 * session id always is.
 */
static SoupMessage *
http_message(
	AiMcpHttp   *self,
	const gchar *method,
	const gchar *url
){
	SoupMessage        *message = ai_http_message_new(method, url, AI_HTTP_CARRIES_CREDENTIALS);
	SoupMessageHeaders *headers;
	guint               i;

	if (message == NULL)
		return NULL;

	headers = soup_message_get_request_headers(message);
	for (i = 0; self->headers != NULL && self->headers[i] != NULL && self->headers[i + 1] != NULL; i += 2)
		soup_message_headers_replace(headers, self->headers[i], self->headers[i + 1]);
	if (self->session_id != NULL)
		soup_message_headers_replace(headers, "Mcp-Session-Id", self->session_id);
	if (self->protocol_version != NULL)
		soup_message_headers_replace(headers, "MCP-Protocol-Version", self->protocol_version);

	return message;
}

/* Why a status other than 2xx is the end of it, or NULL for 2xx. */
static GError *
http_status_error(
	AiMcpHttp   *self,
	SoupMessage *message
){
	guint   status = soup_message_get_status(message);
	GError *error = NULL;

	if (SOUP_STATUS_IS_SUCCESSFUL(status))
		return NULL;
	if (ai_http_redirect_refused(message, &error))
		return error;
	if (status == SOUP_STATUS_UNAUTHORIZED || status == SOUP_STATUS_FORBIDDEN)
		return g_error_new(AI_ERROR, AI_ERROR_INVALID_API_KEY,
			"%s answered HTTP %u: it wants a login. Put its token in the server's `headers` "
			"(for example \"Authorization\": \"Bearer ${TOKEN}\"); OAuth sign-in is not supported",
			self->shown, status);
	if (status == SOUP_STATUS_NOT_FOUND && self->session_id != NULL)
		return g_error_new(AI_ERROR, AI_ERROR_SESSION_NOT_FOUND, "%s has ended the session", self->shown);
	return g_error_new(AI_ERROR, AI_ERROR_NETWORK_ERROR, "%s answered HTTP %u %s", self->shown, status,
	                   soup_message_get_reason_phrase(message) != NULL ? soup_message_get_reason_phrase(message) : "");
}

/* ------------------------------------------------------------------
 * Reading an answer, whole or as events
 * ------------------------------------------------------------------ */

typedef struct
{
	AiMcpHttp    *self;
	SoupMessage  *message;
	GCancellable *cancellable; /* its own: follows the transport and the caller */
	GCancellable *parents[2];
	gulong        handlers[2];
	GInputStream *stream;
	GTask        *task;        /* the POST's, until it is delivered */
	gint64        expects;     /* the request id it should answer, or 0 */
	gboolean      listening;   /* the GET stream */
	gboolean      events;
	GError       *refused;     /* an HTTP error whose body is being read */
	GString      *line;
	GString      *event;
	GString      *data;
	GString      *id;
	gchar         buffer[HTTP_CHUNK];
} Answer;

static void
answer_free(Answer *answer)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(answer->parents); i++)
	{
		if (answer->parents[i] != NULL)
			g_cancellable_disconnect(answer->parents[i], answer->handlers[i]);
		g_clear_object(&answer->parents[i]);
	}
	g_clear_object(&answer->message);
	g_clear_object(&answer->stream);
	g_clear_object(&answer->task);
	g_clear_error(&answer->refused);
	g_object_unref(answer->cancellable);
	g_string_free(answer->line, TRUE);
	g_string_free(answer->event, TRUE);
	g_string_free(answer->data, TRUE);
	g_string_free(answer->id, TRUE);
	g_object_unref(answer->self);
	g_free(answer);
}

static void
on_parent_cancelled(
	GCancellable *parent,
	gpointer      data
){
	(void)parent;

	g_cancellable_cancel(G_CANCELLABLE(data));
}

/* Takes @message. */
static Answer *
answer_new(
	AiMcpHttp    *self,
	SoupMessage  *message,
	GCancellable *caller,
	gboolean      listening
){
	Answer *answer = g_new0(Answer, 1);
	guint   i;

	answer->self = g_object_ref(self);
	answer->message = message;
	answer->cancellable = g_cancellable_new();
	answer->parents[0] = g_object_ref(self->cancellable);
	answer->parents[1] = caller != NULL ? g_object_ref(caller) : NULL;
	for (i = 0; i < G_N_ELEMENTS(answer->parents); i++)
		if (answer->parents[i] != NULL)
			answer->handlers[i] = g_cancellable_connect(answer->parents[i],
				G_CALLBACK(on_parent_cancelled), g_object_ref(answer->cancellable), g_object_unref);
	answer->listening = listening;
	answer->line = g_string_new(NULL);
	answer->event = g_string_new(NULL);
	answer->data = g_string_new(NULL);
	answer->id = g_string_new(NULL);

	return answer;
}

/* Whether nobody wants it any more. */
static gboolean
answer_stale(Answer *answer)
{
	return g_cancellable_is_cancelled(answer->cancellable);
}

static gboolean
answers(
	JsonNode *node,
	gint64    id
){
	JsonObject *object = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
	JsonArray  *array = JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
	guint       i;

	if (object != NULL)
		return ai_json_get_int(object, "id", 0) == id && !json_object_has_member(object, "method");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *item = ai_json_array_get_object(array, i);

		if (item != NULL && ai_json_get_int(item, "id", 0) == id)
			return TRUE;
	}
	return FALSE;
}

/* One JSON text from the server. FALSE when it is not JSON. */
static gboolean
answer_json(
	Answer      *answer,
	const gchar *text,
	gsize        length
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError)     error = NULL;
	JsonNode             *root;

	if (!json_parser_load_from_data(parser, text, (gssize)length, &error) ||
	    (root = json_parser_get_root(parser)) == NULL)
	{
		g_autoptr(GError) parse = g_error_new(MCP_ERROR, MCP_ERROR_PARSE_ERROR, "not JSON: %s",
			error != NULL ? error->message : "empty");

		mcp_transport_emit_error(MCP_TRANSPORT(answer->self), parse);
		return FALSE;
	}

	if (answer->expects != 0 && answers(root, answer->expects))
		answer->expects = 0;
	mcp_transport_emit_message_received(MCP_TRANSPORT(answer->self), root);
	return TRUE;
}

static void
http_take_endpoint(
	AiMcpHttp   *self,
	const gchar *where
){
	g_autoptr(GUri)   target = g_uri_parse_relative(self->uri, where, G_URI_FLAGS_ENCODED, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(GTask)  task = NULL;

	/* The headers go wherever the POSTs go. */
	if (target == NULL || !same_origin(self->uri, target))
	{
		error = g_error_new(AI_ERROR, AI_ERROR_INVALID_RESPONSE,
			"%s names an address on another host to send to", self->shown);
		http_break(self, error);
		return;
	}

	g_free(self->post_url);
	self->post_url = g_uri_to_string(target);
	task = (GTask *)g_steal_pointer(&self->connect_task);
	if (task != NULL)
	{
		http_set_state(self, MCP_TRANSPORT_STATE_CONNECTED);
		g_task_return_boolean(task, TRUE);
	}
}

/* Whether what a server said can be sent back to it in a header. */
static gboolean
header_safe(const gchar *value)
{
	const gchar *p;

	for (p = value; *p >= 0x20 && *p < 0x7f; p++)
		;
	return *p == '\0' && p - value <= 1024;
}

/* A whole line of an event stream. */
static void
answer_line(Answer *answer)
{
	AiMcpHttp *self = answer->self;
	gchar     *value;

	if (answer->line->len == 0)
	{
		if (answer->data->len > 0)
		{
			if (answer->listening && answer->id->len > 0)
			{
				g_free(self->last_event_id);
				self->last_event_id = g_strdup(answer->id->str);
			}
			if (answer->listening && g_str_equal(answer->event->str, "endpoint"))
			{
				if (self->legacy)
					http_take_endpoint(self, answer->data->str);
			}
			else if (answer->event->len == 0 || g_str_equal(answer->event->str, "message"))
			{
				answer_json(answer, answer->data->str, answer->data->len);
			}
		}
		g_string_truncate(answer->event, 0);
		g_string_truncate(answer->data, 0);
		g_string_truncate(answer->id, 0);
		return;
	}

	value = strchr(answer->line->str, ':');
	if (value == answer->line->str)
		return;   /* a comment, the usual keepalive */
	if (value != NULL)
	{
		*value++ = '\0';
		if (*value == ' ')
			value++;
	}
	else
	{
		value = answer->line->str + answer->line->len;
	}

	if (g_str_equal(answer->line->str, "data"))
	{
		if (answer->data->len > 0)
			g_string_append_c(answer->data, '\n');
		g_string_append(answer->data, value);
	}
	else if (g_str_equal(answer->line->str, "event"))
	{
		g_string_assign(answer->event, value);
	}
	else if (g_str_equal(answer->line->str, "id") && header_safe(value))
	{
		g_string_assign(answer->id, value);
	}
}

/* FALSE once the answer is larger than allowed or nobody wants it. */
static gboolean
answer_feed(
	Answer  *answer,
	gsize    length
){
	const gchar *p = answer->buffer;
	const gchar *end = p + length;

	if (!answer->events)
	{
		g_string_append_len(answer->data, p, (gssize)length);
		return answer->data->len <= answer->self->max_bytes;
	}

	while (p < end)
	{
		const gchar *newline = memchr(p, '\n', (gsize)(end - p));
		const gchar *stop = newline != NULL ? newline : end;

		g_string_append_len(answer->line, p, stop - p);
		if (answer->line->len + answer->data->len > answer->self->max_bytes)
			return FALSE;
		if (newline == NULL)
			break;
		if (answer->line->len > 0 && answer->line->str[answer->line->len - 1] == '\r')
			g_string_truncate(answer->line, answer->line->len - 1);
		answer_line(answer);
		g_string_truncate(answer->line, 0);
		if (answer_stale(answer))
			return TRUE;
		p = newline + 1;
	}
	return TRUE;
}

static void
answer_delivered(
	Answer *answer,
	GError *error
){
	g_autoptr(GTask) task = (GTask *)g_steal_pointer(&answer->task);

	if (task == NULL)
		g_clear_error(&error);
	else if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

static gboolean
on_reopen(gpointer data)
{
	AiMcpHttp *self = AI_MCP_HTTP(data);

	g_clear_pointer(&self->retry, g_source_unref);
	http_open_stream(self);
	return G_SOURCE_REMOVE;
}

/* The GET stream ended. It carries only what the server says unasked, so
 * losing it costs list changes and never the session. */
static void
http_reopen_later(AiMcpHttp *self)
{
	if (self->state != MCP_TRANSPORT_STATE_CONNECTED || self->retry != NULL ||
	    ++self->retries > HTTP_RETRY_TRIES)
		return;
	self->retry = g_timeout_source_new(self->retry_ms);
	self->retry_ms = MIN(self->retry_ms * 2, HTTP_RETRY_MAX);
	g_source_set_callback(self->retry, on_reopen, self, NULL);
	g_source_attach(self->retry, g_main_context_get_thread_default());
}

/* Ends @answer.  A request that got no answer gets one from us, or the
 * caller would wait out its whole timeout for a closed stream. */
static void
answer_end(
	Answer *answer,
	GError *error
){
	AiMcpHttp *self = answer->self;

	if (answer->listening)
	{
		if (self->legacy)
		{
			g_autoptr(GError) reason = error != NULL ? g_error_copy(error) :
				g_error_new(AI_ERROR, AI_ERROR_NETWORK_ERROR, "%s closed its event stream", self->shown);

			http_break(self, reason);
		}
		else
		{
			http_reopen_later(self);
		}
		g_clear_error(&error);
	}
	else
	{
		gboolean gone = g_error_matches(answer->refused, AI_ERROR, AI_ERROR_SESSION_NOT_FOUND);

		if (error == NULL && answer->refused != NULL)
			error = g_error_copy(answer->refused);
		if (error == NULL && answer->expects != 0)
			error = g_error_new(AI_ERROR, AI_ERROR_INVALID_RESPONSE, "%s did not answer the request", self->shown);

		if (answer->task == NULL && error != NULL && answer->expects != 0)
		{
			g_autofree gchar *text = g_strdup_printf(
				"{\"jsonrpc\":\"2.0\",\"id\":%" G_GINT64_FORMAT ",\"error\":"
				"{\"code\":-32000,\"message\":\"the connection closed before the answer came\"}}",
				answer->expects);

			answer_json(answer, text, strlen(text));
		}
		answer_delivered(answer, error);
		if (gone)
			http_break(self, answer->refused);
	}
	answer_free(answer);
}

static void
on_answer_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Answer *answer = (Answer *)data;
	GError *error = NULL;
	gssize  got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);

	if (answer_stale(answer))
	{
		if (error == NULL)
			error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "disconnected");
		answer_delivered(answer, error);
		answer_free(answer);
		return;
	}
	if (got < 0)
	{
		answer_end(answer, error);
		return;
	}
	if (got > 0)
	{
		if (!answer_feed(answer, (gsize)got))
		{
			answer_end(answer, g_error_new(AI_ERROR, AI_ERROR_INVALID_RESPONSE,
				"%s sent more than %" G_GSIZE_FORMAT " bytes in one message",
				answer->self->shown, answer->self->max_bytes));
			return;
		}
		g_input_stream_read_async(answer->stream, answer->buffer, sizeof answer->buffer,
		                          G_PRIORITY_DEFAULT, answer->cancellable, on_answer_read, answer);
		return;
	}

	/* The end. An error status may still carry the JSON-RPC error that
	 * explains it, which says more than the status does. */
	if (!answer->events && answer->data->len > 0)
	{
		gint64 expected = answer->expects;

		if (answer_json(answer, answer->data->str, answer->data->len))
		{
			if (answer->refused != NULL && expected != 0 && answer->expects == 0 &&
			    !g_error_matches(answer->refused, AI_ERROR, AI_ERROR_SESSION_NOT_FOUND))
				g_clear_error(&answer->refused);
		}
		if (answer_stale(answer))
		{
			answer_delivered(answer, NULL);
			answer_free(answer);
			return;
		}
	}
	answer_end(answer, NULL);
}

static void
on_answer_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Answer      *answer = (Answer *)data;
	AiMcpHttp   *self = answer->self;
	GError      *error = NULL;
	const gchar *type;
	const gchar *session;
	guint        status;

	answer->stream = soup_session_send_finish(SOUP_SESSION(source), result, &error);
	if (answer_stale(answer))
	{
		if (error == NULL)
			error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "disconnected");
		answer_delivered(answer, error);
		answer_free(answer);
		return;
	}
	if (answer->stream == NULL)
	{
		GError *shown = g_error_new(AI_ERROR, AI_ERROR_NETWORK_ERROR, "%s: %s", self->shown, error->message);

		g_error_free(error);
		answer_end(answer, shown);
		return;
	}

	status = soup_message_get_status(answer->message);
	type = soup_message_headers_get_content_type(soup_message_get_response_headers(answer->message), NULL);
	session = soup_message_headers_get_one(soup_message_get_response_headers(answer->message), "Mcp-Session-Id");

	/* Visible ASCII, as the protocol has it: it is sent back in a header. */
	if (self->session_id == NULL && !self->legacy && SOUP_STATUS_IS_SUCCESSFUL(status) &&
	    session != NULL && *session != '\0' && strlen(session) <= 1024)
	{
		const gchar *p;

		for (p = session; *p > 0x20 && *p < 0x7f; p++)
			;
		if (*p == '\0')
			self->session_id = g_strdup(session);
	}

	answer->refused = http_status_error(self, answer->message);
	answer->events = answer->refused == NULL && type != NULL &&
	                 g_ascii_strcasecmp(type, "text/event-stream") == 0;

	if (answer->listening)
	{
		if (!answer->events)
		{
			/* 405 is how a server says it has no such stream. */
			if (self->legacy)
				answer_end(answer, answer->refused != NULL ? g_error_copy(answer->refused) :
					g_error_new(AI_ERROR, AI_ERROR_INVALID_RESPONSE, "%s is not an event stream", self->shown));
			else
				answer_free(answer);
			return;
		}
		self->retries = 0;
		self->retry_ms = 1000;
	}
	else if (answer->events)
	{
		/* Delivered; what it carries arrives as messages. */
		answer_delivered(answer, NULL);
	}
	else if (type == NULL || g_ascii_strcasecmp(type, "application/json") != 0)
	{
		answer_end(answer, NULL);
		return;
	}

	g_input_stream_read_async(answer->stream, answer->buffer, sizeof answer->buffer,
	                          G_PRIORITY_DEFAULT, answer->cancellable, on_answer_read, answer);
}

static void
http_open_stream(AiMcpHttp *self)
{
	SoupMessage        *message = http_message(self, "GET", self->url);
	SoupMessageHeaders *headers;
	Answer             *answer;

	if (message == NULL)
		return;
	headers = soup_message_get_request_headers(message);
	soup_message_headers_replace(headers, "Accept", "text/event-stream");
	if (self->last_event_id != NULL)
		soup_message_headers_replace(headers, "Last-Event-ID", self->last_event_id);
	answer = answer_new(self, message, NULL, TRUE);
	soup_session_send_async(self->stream_session, message, G_PRIORITY_DEFAULT, answer->cancellable,
	                        on_answer_sent, answer);
}

/* ------------------------------------------------------------------
 * McpTransport
 * ------------------------------------------------------------------ */

static McpTransportState
http_get_state(McpTransport *transport)
{
	return AI_MCP_HTTP(transport)->state;
}

static void
http_connect_async(
	McpTransport        *transport,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiMcpHttp *self = AI_MCP_HTTP(transport);
	GTask     *task = g_task_new(self, cancellable, callback, user_data);

	if (self->uri == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		                        "'%s' is not an http or https address", self->shown);
		g_object_unref(task);
		return;
	}

	/* Made here, so it belongs to the context this is called on. */
	self->session = ai_http_session_new();
	g_object_set(self->session, "timeout", 0u, NULL);
	self->stream_session = ai_http_session_new();
	g_object_set(self->stream_session, "timeout", 0u, NULL);
	self->cancellable = g_cancellable_new();

	if (self->legacy)
	{
		self->connect_task = task;
		http_set_state(self, MCP_TRANSPORT_STATE_CONNECTING);
		http_open_stream(self);
		return;
	}
	http_set_state(self, MCP_TRANSPORT_STATE_CONNECTED);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static gboolean
http_task_finish(
	McpTransport  *transport,
	GAsyncResult  *result,
	GError       **error
){
	(void)transport;

	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
http_shut(AiMcpHttp *self)
{
	if (self->retry != NULL)
	{
		g_source_destroy(self->retry);
		g_clear_pointer(&self->retry, g_source_unref);
	}
	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->cancellable);
	if (self->connect_task != NULL)
	{
		g_autoptr(GTask) task = (GTask *)g_steal_pointer(&self->connect_task);

		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "disconnected");
	}
}

static void
http_disconnect_async(
	McpTransport        *transport,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiMcpHttp        *self = AI_MCP_HTTP(transport);
	g_autoptr(GTask)  task = g_task_new(self, cancellable, callback, user_data);

	http_shut(self);
	http_set_state(self, MCP_TRANSPORT_STATE_DISCONNECTED);
	g_task_return_boolean(task, TRUE);
}

static void
http_send_async(
	McpTransport        *transport,
	JsonNode            *node,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiMcpHttp         *self = AI_MCP_HTTP(transport);
	GTask             *task = g_task_new(self, cancellable, callback, user_data);
	g_autoptr(GBytes)  body = NULL;
	SoupMessage       *message;
	JsonObject        *object = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
	Answer            *answer;
	gchar             *text;

	message = self->state == MCP_TRANSPORT_STATE_CONNECTED
		? http_message(self, "POST", self->post_url != NULL ? self->post_url : self->url) : NULL;
	if (message == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_NETWORK_ERROR, "not connected to %s", self->shown);
		g_object_unref(task);
		return;
	}

	soup_message_headers_replace(soup_message_get_request_headers(message), "Accept",
	                             "application/json, text/event-stream");
	text = json_to_string(node, FALSE);
	body = g_bytes_new_take(text, strlen(text));
	soup_message_set_request_body_from_bytes(message, "application/json", body);

	answer = answer_new(self, message, cancellable, FALSE);
	answer->task = task;
	/* The old transport answers on the GET stream instead. */
	if (!self->legacy && ai_json_get_string(object, "method", NULL) != NULL)
		answer->expects = ai_json_get_int(object, "id", 0);
	soup_session_send_async(self->session, message, G_PRIORITY_DEFAULT, answer->cancellable,
	                        on_answer_sent, answer);
}

static void
http_transport_init(McpTransportInterface *iface)
{
	iface->get_state = http_get_state;
	iface->connect_async = http_connect_async;
	iface->connect_finish = http_task_finish;
	iface->disconnect_async = http_disconnect_async;
	iface->disconnect_finish = http_task_finish;
	iface->send_message_async = http_send_async;
	iface->send_message_finish = http_task_finish;
}

static void
ai_mcp_http_dispose(GObject *object)
{
	http_shut(AI_MCP_HTTP(object));
	g_clear_object(&AI_MCP_HTTP(object)->session);
	g_clear_object(&AI_MCP_HTTP(object)->stream_session);
	G_OBJECT_CLASS(ai_mcp_http_parent_class)->dispose(object);
}

static void
ai_mcp_http_finalize(GObject *object)
{
	AiMcpHttp *self = AI_MCP_HTTP(object);

	g_clear_pointer(&self->uri, g_uri_unref);
	g_strfreev(self->headers);
	g_free(self->url);
	g_free(self->shown);
	g_free(self->session_id);
	g_free(self->protocol_version);
	g_free(self->last_event_id);
	g_free(self->post_url);
	G_OBJECT_CLASS(ai_mcp_http_parent_class)->finalize(object);
}

static void
ai_mcp_http_class_init(AiMcpHttpClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = ai_mcp_http_dispose;
	G_OBJECT_CLASS(klass)->finalize = ai_mcp_http_finalize;
}

static void
ai_mcp_http_init(AiMcpHttp *self)
{
	self->state = MCP_TRANSPORT_STATE_DISCONNECTED;
	self->retry_ms = 1000;
}

AiMcpHttp *
ai_mcp_http_new(
	const gchar         *url,
	const gchar * const *headers,
	gboolean             legacy_sse,
	gsize                max_bytes
){
	AiMcpHttp   *self = (AiMcpHttp *)g_object_new(AI_TYPE_MCP_HTTP, NULL);
	const gchar *scheme;

	self->url = g_strdup(url);
	self->headers = g_strdupv((gchar **)headers);
	self->legacy = legacy_sse;
	self->max_bytes = max_bytes;
	self->uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	scheme = self->uri != NULL ? g_uri_get_scheme(self->uri) : NULL;
	if (scheme == NULL || g_uri_get_host(self->uri) == NULL ||
	    (g_ascii_strcasecmp(scheme, "http") != 0 && g_ascii_strcasecmp(scheme, "https") != 0))
		g_clear_pointer(&self->uri, g_uri_unref);
	/* A token is often in the query, and these texts reach the model. */
	self->shown = self->uri != NULL
		? g_strdup_printf("%s://%s%s", scheme, g_uri_get_host(self->uri), g_uri_get_path(self->uri))
		: g_strdup("the configured url");

	return self;
}

void
ai_mcp_http_ready(
	AiMcpHttp   *self,
	const gchar *protocol_version
){
	g_free(self->protocol_version);
	self->protocol_version = g_strdup(protocol_version);
	if (!self->legacy && self->state == MCP_TRANSPORT_STATE_CONNECTED)
		http_open_stream(self);
}
