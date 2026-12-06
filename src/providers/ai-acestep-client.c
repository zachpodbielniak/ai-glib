/*
 * ai-acestep-client.c - Local music generation on acestep.cpp's ace-server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * acestep.cpp (https://github.com/ServeurpersoCom/acestep.cpp) runs the
 * ACE-Step 1.5 music model locally, and its `ace-server` puts it behind a
 * small HTTP queue:
 *
 *   POST /lm                     a caption (and lyrics, duration, language)
 *                                -> {"id": "N"}; the language model plans
 *                                the song: caption, lyrics, bpm, key, and
 *                                the audio codes the synthesiser renders
 *   POST /synth                  a plan passed back as is, or a bare
 *                                {"caption", "duration"} -> {"id": "N"}
 *   GET  /job?id=N               {"status": "queued" | "running" | "done"
 *                                | "failed" | "cancelled"}
 *   GET  /job?id=N&result=1      an /lm job: a JSON array of plans; a
 *                                /synth job: a multipart body whose first
 *                                part is the audio (audio/mpeg)
 *   POST /job?id=N&cancel=1      cancels
 *   GET  /props                  health, models and defaults
 *
 * with an optional `Authorization: Bearer <key>`.  docs/providers/acestep.org
 * records the protocol and where it was checked.
 *
 * The client is the media job interface over that queue -- the request's
 * `operation` parameter picks the endpoint and every other parameter is
 * the body -- plus compose, render and probe, built on the interface's own
 * submit, wait and download so there is one polling loop, not two.
 *
 * The rules are ComfyUI's (ai-comfyui-client.c), for the same reasons:
 * every request goes to the base URL and nowhere else, a download must be
 * under it, responses are read in chunks against a ceiling, and the key is
 * never logged and is redacted from every error.
 */

#include "config.h"

#include <string.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>

#include "providers/ai-acestep-client.h"
#include "core/ai-error.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"

/* Seconds of I/O inactivity any one request may take. */
#define AS_REQUEST_TIMEOUT (60)

/* The most a JSON answer may hold; a plan carries the audio codes. */
#define AS_MAX_JSON_BYTES ((gsize)16 * 1024 * 1024)

/* The most one downloaded result may hold. */
#define AS_MAX_DOWNLOAD_BYTES ((gsize)512 * 1024 * 1024)

/* One read from a response stream. */
#define AS_READ_CHUNK (64 * 1024)

/* What a 4xx/5xx body is quoted to, at most, when it is not JSON. */
#define AS_ERROR_EXCERPT (400)

/* ace-server's job ids are small numbers; anything longer is not one. */
#define AS_MAX_JOB_NUMBER (64)

/* RFC 2046 caps a boundary at 70 characters; allow some slack. */
#define AS_MAX_BOUNDARY (200)

struct _AiAcestepClient
{
	GObject parent_instance;

	gchar        *base_url;         /* no trailing slash, no "/v1" */
	gchar        *api_key;
	guint         timeout_seconds;  /* per job, for compose and render */

	/*
	 * A SoupSession belongs to the context that was thread-default when it
	 * was made; a request sent from another context is answered into a loop
	 * nobody runs.  The cached session serves its own context only.
	 */
	SoupSession  *session;
	GMainContext *session_context;
};

static void media_generator_iface_init(AiMediaGeneratorInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(AiAcestepClient, ai_acestep_client, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(AI_TYPE_MEDIA_GENERATOR,
                                                    media_generator_iface_init))

enum
{
	PROP_0,
	PROP_BASE_URL,
	PROP_API_KEY,
	PROP_TIMEOUT_SECONDS,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

/* ---------------------------------------------------------------------- */
/* Secrets                                                                */
/* ---------------------------------------------------------------------- */

/* Overwrites a string before freeing it, so a freed key is not left in the heap. */
static void
as_wipe_free(gchar *text)
{
	if (text != NULL)
	{
		memset(text, 0, strlen(text));
		g_free(text);
	}
}

/*
 * Takes @text and returns it with the API key replaced.  A proxy's 401
 * page may well quote the header it refused; nothing here repeats it.
 */
static gchar *
as_redact(
	AiAcestepClient *self,
	gchar           *text
){
	GString *out;
	const gchar *cursor;
	const gchar *hit;
	gsize needle_len;

	if (text == NULL || self->api_key == NULL || strlen(self->api_key) < 4 ||
	    strstr(text, self->api_key) == NULL)
	{
		return text;
	}

	needle_len = strlen(self->api_key);
	out = g_string_new(NULL);
	cursor = text;
	while ((hit = strstr(cursor, self->api_key)) != NULL)
	{
		g_string_append_len(out, cursor, hit - cursor);
		g_string_append(out, "[REDACTED]");
		cursor = hit + needle_len;
	}
	g_string_append(out, cursor);
	as_wipe_free(text);

	return g_string_free(out, FALSE);
}

/* An AI_ERROR from @message (taken), redacted on the way out. */
static GError *
as_error_new(
	AiAcestepClient *self,
	gint             code,
	gchar           *message
){
	GError *error;

	message = as_redact(self, message);
	error = g_error_new_literal(AI_ERROR, code, message);
	g_free(message);

	return error;
}

/* ---------------------------------------------------------------------- */
/* Job ids and URLs                                                       */
/* ---------------------------------------------------------------------- */

/* ace-server's own id: it is spliced into a query, so only safe characters. */
static gboolean
as_job_number_is_valid(const gchar *number)
{
	const gchar *p;

	if (number == NULL || number[0] == '\0' || strlen(number) > AS_MAX_JOB_NUMBER)
	{
		return FALSE;
	}
	for (p = number; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
		{
			return FALSE;
		}
	}
	return TRUE;
}

/* The static operation name matching @text, or NULL. */
static const gchar *
as_operation_lookup(const gchar *text)
{
	if (g_strcmp0(text, AI_ACESTEP_OPERATION_LM) == 0)
	{
		return AI_ACESTEP_OPERATION_LM;
	}
	if (g_strcmp0(text, AI_ACESTEP_OPERATION_SYNTH) == 0)
	{
		return AI_ACESTEP_OPERATION_SYNTH;
	}
	return NULL;
}

/*
 * Splits a job id "<operation>:<N>".  The operation is kept in the id so a
 * poll -- in this process or a fresh one -- knows which named result a
 * finished job has.
 */
static gboolean
as_parse_job_id(
	const gchar  *job_id,
	const gchar **operation,
	gchar       **number
){
	const gchar *colon;
	g_autofree gchar *head = NULL;

	if (job_id == NULL || (colon = strchr(job_id, ':')) == NULL)
	{
		return FALSE;
	}
	head = g_strndup(job_id, colon - job_id);
	*operation = as_operation_lookup(head);
	if (*operation == NULL || !as_job_number_is_valid(colon + 1))
	{
		return FALSE;
	}
	*number = g_strdup(colon + 1);
	return TRUE;
}

/* Parses an http(s) URL with a host, refusing file:, data: and the rest. */
static GUri *
as_parse_http_uri(const gchar *url)
{
	GUri *uri;
	const gchar *scheme;

	if (url == NULL)
	{
		return NULL;
	}
	uri = g_uri_parse(url, SOUP_HTTP_URI_FLAGS, NULL);
	if (uri == NULL)
	{
		return NULL;
	}
	scheme = g_uri_get_scheme(uri);
	if (g_uri_get_host(uri) == NULL || g_uri_get_host(uri)[0] == '\0' ||
	    (g_ascii_strcasecmp(scheme, "https") != 0 && g_ascii_strcasecmp(scheme, "http") != 0))
	{
		g_uri_unref(uri);
		return NULL;
	}
	return uri;
}

/* The port a URI reaches, filling in the scheme's default. */
static gint
as_effective_port(GUri *uri)
{
	gint port = g_uri_get_port(uri);

	if (port > 0)
	{
		return port;
	}
	return (g_ascii_strcasecmp(g_uri_get_scheme(uri), "https") == 0) ? 443 : 80;
}

/*
 * Whether @url is under the configured base: same scheme, host and port,
 * no userinfo, and a path inside the base's path.  Any dot segment, plain
 * or percent-encoded, is refused outright rather than normalised -- the
 * server or a proxy in front of it may decode it differently from GUri.
 * The same check AiComfyuiClient makes, for the same reason: a result URL
 * is the caller's or the server's, and the request carries the key.
 */
static gboolean
as_url_is_under_base(
	AiAcestepClient *self,
	const gchar     *url
){
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GUri) base = NULL;
	g_autofree gchar *lower_path = NULL;
	g_autofree gchar *base_path = NULL;
	const gchar *path;
	gsize base_len;

	uri = as_parse_http_uri(url);
	base = as_parse_http_uri(self->base_url);
	if (uri == NULL || base == NULL || g_uri_get_userinfo(uri) != NULL)
	{
		return FALSE;
	}
	if (g_ascii_strcasecmp(g_uri_get_scheme(uri), g_uri_get_scheme(base)) != 0 ||
	    g_ascii_strcasecmp(g_uri_get_host(uri), g_uri_get_host(base)) != 0 ||
	    as_effective_port(uri) != as_effective_port(base))
	{
		return FALSE;
	}

	path = g_uri_get_path(uri);
	lower_path = g_ascii_strdown(path, -1);
	if (strstr(path, "..") != NULL || strstr(lower_path, "%2e") != NULL ||
	    strstr(path, "/./") != NULL || strstr(path, "//") != NULL)
	{
		return FALSE;
	}

	base_path = g_strdup(g_uri_get_path(base));
	base_len = strlen(base_path);
	while (base_len > 0 && base_path[base_len - 1] == '/')
	{
		base_path[--base_len] = '\0';
	}
	return strncmp(path, base_path, base_len) == 0 && path[base_len] == '/';
}

/* ---------------------------------------------------------------------- */
/* Request bodies                                                         */
/* ---------------------------------------------------------------------- */

/*
 * Builds the JSON body of a POST /lm or /synth and says which.
 *
 * The request's `operation` parameter (default "synth") picks the
 * endpoint and is stripped; every other parameter goes to ace-server
 * untouched, so a plan returned by /lm -- audio codes, fields this client
 * has never heard of -- reaches /synth as the server wrote it.  The
 * request's prompt, when set, is the `caption` unless a `caption`
 * parameter is set too; it is never sent as `prompt`, which ace-server
 * does not read.  The model is not sent: ace-server runs the models it
 * was started with.
 */
static GBytes *
as_build_body(
	AiAcestepClient  *self,
	AiMediaRequest   *request,
	const gchar     **operation,
	GError          **error
){
	g_autofree gchar *request_json = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *body;
	JsonNode *node;
	const gchar *prompt;
	gchar *json;

	(void)self;

	/* The request, as its own serialiser sees it: parameters plus prompt. */
	request_json = ai_media_request_to_json(request);
	if (!json_parser_load_from_data(parser, request_json, -1, NULL) ||
	    (body = ai_json_root_object(parser)) == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "ace-server request could not be serialised");
		return NULL;
	}

	/* The endpoint, then out of the body. */
	*operation = AI_ACESTEP_OPERATION_SYNTH;
	node = ai_json_get_node(body, "operation");
	if (node != NULL)
	{
		const gchar *text = ai_json_get_string(body, "operation", NULL);

		*operation = as_operation_lookup(text);
		if (*operation == NULL)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "ace-server request parameter 'operation' must be \"%s\" or \"%s\"",
			            AI_ACESTEP_OPERATION_LM, AI_ACESTEP_OPERATION_SYNTH);
			return NULL;
		}
		json_object_remove_member(body, "operation");
	}

	/* The prompt is the caption, unless a caption was given. */
	prompt = ai_media_request_get_prompt(request);
	if (prompt != NULL)
	{
		json_object_remove_member(body, "prompt");
		if (ai_json_get_node(body, "caption") == NULL)
		{
			json_object_set_string_member(body, "caption", prompt);
		}
	}

	json = json_to_string(json_parser_get_root(parser), FALSE);
	return g_bytes_new_take(json, strlen(json));
}

/* ---------------------------------------------------------------------- */
/* Errors from the wire                                                   */
/* ---------------------------------------------------------------------- */

/*
 * The useful text of an error body: {"error": "..."}, {"error":
 * {"message": "..."}} or {"message": "..."}; anything else (a proxy's
 * page) becomes a bounded excerpt.
 */
static gchar *
as_error_detail(GBytes *body)
{
	gconstpointer data;
	gsize length = 0;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *root;

	if (body == NULL)
	{
		return NULL;
	}
	data = g_bytes_get_data(body, &length);
	if (length == 0)
	{
		return NULL;
	}

	parser = json_parser_new();
	if (json_parser_load_from_data(parser, data, (gssize)length, NULL) &&
	    (root = ai_json_root_object(parser)) != NULL)
	{
		JsonObject *object = ai_json_get_object(root, "error");
		const gchar *text = ai_json_get_string(root, "error", NULL);

		if (text == NULL && object != NULL)
		{
			text = ai_json_get_string(object, "message", NULL);
		}
		if (text == NULL)
		{
			text = ai_json_get_string(root, "message", NULL);
		}
		if (text != NULL && text[0] != '\0')
		{
			return g_strdup(text);
		}
	}

	{
		g_autofree gchar *raw = g_strndup(data, MIN(length, (gsize)AS_ERROR_EXCERPT));
		gchar *valid = g_utf8_make_valid(raw, -1);

		return g_strstrip(valid);
	}
}

/* Maps a non-2xx status onto an AiError. */
static GError *
as_status_error(
	AiAcestepClient *self,
	const gchar     *what,
	guint            status,
	GBytes          *body
){
	g_autofree gchar *detail = as_error_detail(body);
	const gchar *hint = "";
	gint code;

	if (SOUP_STATUS_IS_REDIRECTION(status))
	{
		return as_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                    g_strdup_printf("ace-server %s answered with a redirect (HTTP %u), "
		                                    "which is not followed: point the base URL at "
		                                    "where ace-server actually answers", what, status));
	}

	switch (status)
	{
		case 400:
		case 413:
		case 422:
			code = AI_ERROR_INVALID_REQUEST;
			break;
		case 401:
			code = AI_ERROR_INVALID_API_KEY;
			hint = " (ace-server or a proxy in front of it wants a key: set it with "
			       "ai_acestep_client_set_api_key())";
			break;
		case 403:
			code = AI_ERROR_PERMISSION_DENIED;
			break;
		case 404:
			code = AI_ERROR_INVALID_REQUEST;
			hint = " (an unknown job, or the base URL does not point at ace-server)";
			break;
		case 429:
			code = AI_ERROR_RATE_LIMITED;
			break;
		case 502:
		case 503:
		case 504:
			code = AI_ERROR_SERVICE_UNAVAILABLE;
			break;
		default:
			code = (status >= 500) ? AI_ERROR_SERVER_ERROR : AI_ERROR_UNKNOWN;
			break;
	}

	return as_error_new(self, code,
	                    g_strdup_printf("ace-server %s failed (HTTP %u)%s%s%s", what, status,
	                                    (detail != NULL) ? ": " : "",
	                                    (detail != NULL) ? detail : "", hint));
}

/* Parses a 2xx body that must be a JSON object. */
static JsonParser *
as_parse_object(
	AiAcestepClient  *self,
	const gchar      *what,
	GBytes           *body,
	GError          **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) parse_error = NULL;
	gconstpointer data;
	gsize length = 0;

	data = (body != NULL) ? g_bytes_get_data(body, &length) : NULL;
	if (length == 0 ||
	    !json_parser_load_from_data(parser, data, (gssize)length, &parse_error) ||
	    ai_json_root_object(parser) == NULL)
	{
		g_propagate_error(error,
		                  as_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                               g_strdup_printf("ace-server %s returned a body that is "
		                                               "not a JSON object%s%s", what,
		                                               (parse_error != NULL) ? ": " : "",
		                                               (parse_error != NULL) ? parse_error->message : "")));
		return NULL;
	}
	return (JsonParser *)g_steal_pointer(&parser);
}

/* ---------------------------------------------------------------------- */
/* Multipart results                                                      */
/* ---------------------------------------------------------------------- */

/* memmem() without _GNU_SOURCE: the first @needle in @haystack, or NULL. */
static const guint8 *
as_find(
	const guint8 *haystack,
	gsize         haystack_len,
	const gchar  *needle,
	gsize         needle_len
){
	gsize i;

	if (needle_len == 0 || needle_len > haystack_len)
	{
		return NULL;
	}
	for (i = 0; i + needle_len <= haystack_len; i++)
	{
		if (haystack[i] == (guint8)needle[0] && memcmp(haystack + i, needle, needle_len) == 0)
		{
			return haystack + i;
		}
	}
	return NULL;
}

/* A boundary is printable ASCII without spaces at its ends; nothing else is one. */
static gboolean
as_boundary_is_valid(const gchar *boundary)
{
	const gchar *p;

	if (boundary == NULL || boundary[0] == '\0' || strlen(boundary) > AS_MAX_BOUNDARY)
	{
		return FALSE;
	}
	for (p = boundary; *p != '\0'; p++)
	{
		if ((guchar)*p <= 0x20 || (guchar)*p >= 0x7f)
		{
			return FALSE;
		}
	}
	return TRUE;
}

/*
 * The boundary named by a body's first line ("--<boundary>\r\n"), which is
 * how flowtunes reads ace-server's answer: no header needed.
 */
static gchar *
as_boundary_from_body(GBytes *body)
{
	const guint8 *data;
	const guint8 *eol;
	gsize length = 0;
	gchar *boundary;

	data = g_bytes_get_data(body, &length);
	if (length < 4 || data[0] != '-' || data[1] != '-')
	{
		return NULL;
	}
	eol = as_find(data, MIN(length, (gsize)AS_MAX_BOUNDARY + 4), "\r\n", 2);
	if (eol == NULL)
	{
		return NULL;
	}
	boundary = g_strndup((const gchar *)data + 2, (gsize)(eol - data) - 2);
	if (!as_boundary_is_valid(boundary))
	{
		g_free(boundary);
		return NULL;
	}
	return boundary;
}

/*
 * The first part of a multipart body: its bytes, and its Content-Type
 * (media type only, parameters dropped) when it has one.
 *
 * A part runs from the blank line after its headers to the CRLF before the
 * next delimiter line.  The audio is binary and may hold "--" and CRLF of
 * its own, so the end is the full "\r\n--<boundary>" and nothing shorter.
 * A body without a closing delimiter was cut off and is refused rather
 * than returned as a truncated song.
 */
static GBytes *
as_first_part(
	GBytes       *body,
	const gchar  *boundary,
	gchar       **part_type,
	GError      **error
){
	const guint8 *data;
	const guint8 *end;
	const guint8 *cursor;
	const guint8 *headers_end;
	const guint8 *part_end;
	g_autofree gchar *opening = g_strdup_printf("--%s", boundary);
	g_autofree gchar *closing = g_strdup_printf("\r\n--%s", boundary);
	g_autofree gchar *headers = NULL;
	gchar **lines;
	gsize length = 0;
	guint i;

	*part_type = NULL;
	data = g_bytes_get_data(body, &length);
	end = data + length;

	/* The first delimiter: at the very start, or after a preamble's CRLF. */
	if (length >= strlen(opening) && memcmp(data, opening, strlen(opening)) == 0)
	{
		cursor = data + strlen(opening);
	}
	else if ((cursor = as_find(data, length, closing, strlen(closing))) != NULL)
	{
		cursor += strlen(closing);
	}
	else
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		            "ace-server result is not multipart with boundary '%s'", boundary);
		return NULL;
	}

	/* The delimiter line ends in CRLF (transport padding allowed). */
	while (cursor < end && (*cursor == ' ' || *cursor == '\t'))
	{
		cursor++;
	}
	if (end - cursor < 2 || cursor[0] != '\r' || cursor[1] != '\n')
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                    "ace-server result has no parts");
		return NULL;
	}
	cursor += 2;

	/* Headers, then a blank line; a part may have no headers at all. */
	if (end - cursor >= 2 && cursor[0] == '\r' && cursor[1] == '\n')
	{
		headers_end = cursor;
		cursor += 2;
	}
	else
	{
		headers_end = as_find(cursor, (gsize)(end - cursor), "\r\n\r\n", 4);
		if (headers_end == NULL)
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
			                    "ace-server result part has no end to its headers");
			return NULL;
		}
		headers = g_strndup((const gchar *)cursor, (gsize)(headers_end - cursor));
		cursor = headers_end + 4;
	}

	part_end = as_find(cursor, (gsize)(end - cursor), closing, strlen(closing));
	if (part_end == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                    "ace-server result was cut off: its first part has no closing "
		                    "boundary");
		return NULL;
	}

	/* The part's Content-Type, if it says. */
	if (headers != NULL)
	{
		lines = g_strsplit(headers, "\r\n", -1);
		for (i = 0; lines[i] != NULL; i++)
		{
			if (g_ascii_strncasecmp(lines[i], "content-type:", 13) == 0)
			{
				gchar *value = g_strstrip(g_strdup(lines[i] + 13));
				gchar *semi = strchr(value, ';');

				if (semi != NULL)
				{
					*semi = '\0';
					g_strstrip(value);
				}
				g_free(*part_type);
				*part_type = (value[0] != '\0') ? value : NULL;
				if (*part_type == NULL)
				{
					g_free(value);
				}
			}
		}
		g_strfreev(lines);
	}

	return g_bytes_new_from_bytes(body, (gsize)(cursor - data), (gsize)(part_end - cursor));
}

/* ---------------------------------------------------------------------- */
/* Sending and bounded reading                                            */
/* ---------------------------------------------------------------------- */

typedef void (*AsReply)(GTask *task, guint status, GBytes *body);

typedef struct
{
	SoupSession  *session;
	SoupMessage  *message;
	GInputStream *stream;
	GByteArray   *buffer;
	gsize         limit;
	AsReply       reply;
	const gchar  *what;         /* static: names the call in messages */
	const gchar  *operation;    /* static: lm or synth */
	gchar        *number;       /* ace-server's id */
	gchar        *content_type; /* a download's, media type only */
} AsOp;

static void
as_op_free(gpointer data)
{
	AsOp *op = data;

	g_clear_object(&op->session);
	g_clear_object(&op->message);
	g_clear_object(&op->stream);
	if (op->buffer != NULL)
	{
		g_byte_array_unref(op->buffer);
	}
	g_free(op->number);
	g_free(op->content_type);
	g_free(op);
}

/*
 * The session for an operation that started on @context.  Called with
 * @context thread-default (the caller has just made its GTask, which
 * captured the same one), so a new session binds to it.
 */
static SoupSession *
as_session_for(
	AiAcestepClient *self,
	GMainContext    *context
){
	SoupSession *session;

	if (self->session != NULL && self->session_context == context)
	{
		return g_object_ref(self->session);
	}

	session = ai_http_session_new();
	g_object_set(session,
	             "timeout", AS_REQUEST_TIMEOUT,
	             "user-agent", "ai-glib/" AI_GLIB_PACKAGE_VERSION,
	             NULL);
	if (self->session == NULL)
	{
		self->session = g_object_ref(session);
		self->session_context = g_main_context_ref(context);
	}
	return session;
}

static GTask *
as_task_new(
	AiAcestepClient     *self,
	gpointer             tag,
	const gchar         *what,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	AsOp *op;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	g_task_set_static_name(task, what);

	op = g_new0(AsOp, 1);
	op->what = what;
	op->session = as_session_for(self, g_task_get_context(task));
	g_task_set_task_data(task, op, as_op_free);

	return task;
}

/*
 * A request to an absolute URL already checked to be under the base.  It
 * is declared as carrying a credential whether or not a key is set: the
 * body is the song's lyrics, and a request to the operator's own server
 * has no business following a redirect anywhere.
 */
static SoupMessage *
as_message_for_uri(
	AiAcestepClient *self,
	const gchar     *method,
	GUri            *uri
){
	SoupMessage *message;
	SoupMessageHeaders *headers;

	message = ai_http_message_new_from_uri(method, uri, AI_HTTP_CARRIES_CREDENTIALS);
	soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	headers = soup_message_get_request_headers(message);
	if (self->api_key != NULL)
	{
		gchar *authorization = g_strdup_printf("Bearer %s", self->api_key);

		soup_message_headers_replace(headers, "Authorization", authorization);
		as_wipe_free(authorization);
	}
	return message;
}

/* A request to `<base-url>/<path>[?query]`. */
static SoupMessage *
as_api_message(
	AiAcestepClient  *self,
	const gchar      *method,
	const gchar      *path,
	const gchar      *query,
	GError          **error
){
	g_autofree gchar *url = NULL;
	g_autoptr(GUri) uri = NULL;

	url = g_strdup_printf("%s/%s%s%s", self->base_url, path,
	                      (query != NULL) ? "?" : "", (query != NULL) ? query : "");
	uri = as_parse_http_uri(url);
	if (uri == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "ace-server base URL '%s' is not an http or https URL", self->base_url);
		return NULL;
	}
	return as_message_for_uri(self, method, uri);
}

/* A transport failure, named with where the server was expected. */
static void
as_return_transport_error(
	GTask  *task,
	GError *error
){
	AiAcestepClient *self = g_task_get_source_object(task);
	AsOp *op = g_task_get_task_data(task);

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_task_return_error(task, g_error_copy(error));
		return;
	}
	g_task_return_error(task,
	                    as_error_new(self,
	                                 g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)
	                                     ? AI_ERROR_TIMEOUT : AI_ERROR_NETWORK_ERROR,
	                                 g_strdup_printf("ace-server %s failed: %s (is ace-server "
	                                                 "running at %s?)", op->what,
	                                                 error->message, self->base_url)));
}

static void as_read_cb(GObject *source, GAsyncResult *result, gpointer user_data);

/*
 * Asks for the next chunk.  The task's context is pushed explicitly so the
 * read's own GTask lands where this operation started, however this was
 * reached.
 */
static void
as_read_next(GTask *task)
{
	AsOp *op = g_task_get_task_data(task);
	GMainContext *context = g_task_get_context(task);

	g_main_context_push_thread_default(context);
	g_input_stream_read_bytes_async(op->stream, AS_READ_CHUNK, G_PRIORITY_DEFAULT,
	                                g_task_get_cancellable(task), as_read_cb,
	                                g_object_ref(task));
	g_main_context_pop_thread_default(context);
}

static void
as_read_cb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	AiAcestepClient *self = g_task_get_source_object(task);
	AsOp *op = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) chunk = NULL;
	g_autoptr(GBytes) body = NULL;
	gsize size;

	chunk = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
	if (chunk == NULL)
	{
		as_return_transport_error(task, error);
		return;
	}

	size = g_bytes_get_size(chunk);
	if (size == 0)
	{
		body = g_byte_array_free_to_bytes(op->buffer);
		op->buffer = NULL;
		g_clear_object(&op->stream);
		op->reply(task, soup_message_get_status(op->message), body);
		return;
	}

	/* The ceiling is checked before the chunk is kept, not after. */
	if (size > op->limit - op->buffer->len)
	{
		g_task_return_error(task,
		                    as_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                                 g_strdup_printf("ace-server %s answer is larger than %"
		                                                 G_GSIZE_FORMAT " bytes; refused",
		                                                 op->what, op->limit)));
		return;
	}
	g_byte_array_append(op->buffer, g_bytes_get_data(chunk, NULL), (guint)size);
	as_read_next(task);
}

static void
as_sent_cb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	AiAcestepClient *self = g_task_get_source_object(task);
	AsOp *op = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	SoupMessageHeaders *headers;
	GInputStream *stream;

	stream = soup_session_send_finish(SOUP_SESSION(source), result, &error);
	if (stream == NULL)
	{
		as_return_transport_error(task, error);
		return;
	}
	op->stream = stream;

	/* A declared length past the ceiling is refused before a byte is read. */
	headers = soup_message_get_response_headers(op->message);
	if (soup_message_headers_get_encoding(headers) == SOUP_ENCODING_CONTENT_LENGTH &&
	    (guint64)soup_message_headers_get_content_length(headers) > (guint64)op->limit)
	{
		g_task_return_error(task,
		                    as_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                                 g_strdup_printf("ace-server %s answer declares %"
		                                                 G_GINT64_FORMAT " bytes, more than the %"
		                                                 G_GSIZE_FORMAT " allowed; refused",
		                                                 op->what,
		                                                 soup_message_headers_get_content_length(headers),
		                                                 op->limit)));
		return;
	}

	if (op->buffer != NULL)
	{
		g_byte_array_unref(op->buffer);
	}
	op->buffer = g_byte_array_new();
	as_read_next(task);
}

/* Sends @message (transfer full) for @task; @reply gets the bounded answer. */
static void
as_send(
	GTask       *task,
	SoupMessage *message,
	gsize        limit,
	AsReply      reply
){
	AsOp *op = g_task_get_task_data(task);
	GMainContext *context = g_task_get_context(task);

	g_set_object(&op->message, message);
	g_object_unref(message);
	op->reply = reply;
	op->limit = limit;

	g_debug("acestep: %s %s", soup_message_get_method(message), op->what);
	g_main_context_push_thread_default(context);
	soup_session_send_async(op->session, op->message, G_PRIORITY_DEFAULT,
	                        g_task_get_cancellable(task), as_sent_cb, g_object_ref(task));
	g_main_context_pop_thread_default(context);
}

/* ---------------------------------------------------------------------- */
/* Submit                                                                 */
/* ---------------------------------------------------------------------- */

static void
as_submit_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiAcestepClient *self = g_task_get_source_object(task);
	AsOp *op = g_task_get_task_data(task);
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *number = NULL;
	GError *error = NULL;
	JsonObject *object;
	JsonNode *node;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, as_status_error(self, op->what, status, body));
		return;
	}

	parser = as_parse_object(self, op->what, body, &error);
	if (parser == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	object = ai_json_root_object(parser);

	/* ace-server writes the id as a string; a number is taken too. */
	node = ai_json_get_node(object, "id");
	if (ai_json_get_string(object, "id", NULL) != NULL)
	{
		number = g_strdup(ai_json_get_string(object, "id", NULL));
	}
	else if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	         json_node_get_value_type(node) == G_TYPE_INT64)
	{
		number = g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
	}
	if (!as_job_number_is_valid(number))
	{
		g_task_return_error(task,
		                    as_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                                 g_strdup_printf("ace-server %s returned no usable job id",
		                                                 op->what)));
		return;
	}

	g_task_return_pointer(task, g_strdup_printf("%s:%s", op->operation, number), g_free);
}

static void
as_submit_async(
	AiMediaGenerator    *generator,
	AiMediaRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiAcestepClient *self = AI_ACESTEP_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	SoupMessage *message;
	AsOp *op;

	task = as_task_new(self, as_submit_async, "submit", cancellable, callback, user_data);
	op = g_task_get_task_data(task);

	body = as_build_body(self, request, &op->operation, &error);
	if (body == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}
	op->what = (g_strcmp0(op->operation, AI_ACESTEP_OPERATION_LM) == 0) ? "lm" : "synth";

	message = as_api_message(self, "POST", op->operation, NULL, &error);
	if (message == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}
	soup_message_headers_replace(soup_message_get_request_headers(message),
	                             "Accept", "application/json");
	soup_message_set_request_body_from_bytes(message, "application/json", body);
	as_send(task, message, AS_MAX_JSON_BYTES, as_submit_reply);
}

static gchar *
as_submit_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* Poll                                                                   */
/* ---------------------------------------------------------------------- */

/*
 * ace-server's status word as a job state.  The words it is known to use
 * are mapped exactly; an unknown word that is not one of the endings is a
 * job still in progress (a "loading" stage, say), and the word itself is
 * kept as the provider status.
 */
static AiMediaJobState
as_state_from_status(const gchar *status)
{
	if (g_ascii_strcasecmp(status, "queued") == 0 || g_ascii_strcasecmp(status, "pending") == 0 ||
	    g_ascii_strcasecmp(status, "waiting") == 0)
	{
		return AI_MEDIA_JOB_STATE_QUEUED;
	}
	if (g_ascii_strcasecmp(status, "done") == 0 || g_ascii_strcasecmp(status, "completed") == 0 ||
	    g_ascii_strcasecmp(status, "finished") == 0 || g_ascii_strcasecmp(status, "success") == 0)
	{
		return AI_MEDIA_JOB_STATE_DONE;
	}
	if (g_ascii_strcasecmp(status, "failed") == 0 || g_ascii_strcasecmp(status, "error") == 0)
	{
		return AI_MEDIA_JOB_STATE_FAILED;
	}
	if (g_ascii_strcasecmp(status, "cancelled") == 0 || g_ascii_strcasecmp(status, "canceled") == 0)
	{
		return AI_MEDIA_JOB_STATE_CANCELLED;
	}
	return AI_MEDIA_JOB_STATE_RUNNING;
}

static void
as_poll_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiAcestepClient *self = g_task_get_source_object(task);
	AsOp *op = g_task_get_task_data(task);
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(AiMediaJob) job = NULL;
	g_autofree gchar *job_id = NULL;
	GError *error = NULL;
	JsonObject *object;
	const gchar *word;
	AiMediaJobState state;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, as_status_error(self, op->what, status, body));
		return;
	}

	parser = as_parse_object(self, op->what, body, &error);
	if (parser == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	object = ai_json_root_object(parser);

	word = ai_json_get_string(object, "status", NULL);
	if (word == NULL || word[0] == '\0')
	{
		g_task_return_error(task,
		                    as_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                                 g_strdup_printf("ace-server answered a poll of job %s "
		                                                 "with no status", op->number)));
		return;
	}

	job_id = g_strdup_printf("%s:%s", op->operation, op->number);
	state = as_state_from_status(word);
	job = ai_media_job_new(job_id, state);
	ai_media_job_set_provider_status(job, word);

	if (state == AI_MEDIA_JOB_STATE_DONE)
	{
		g_autofree gchar *url = g_strdup_printf("%s/job?id=%s&result=1",
		                                        self->base_url, op->number);

		ai_media_job_add_named_result(job,
		                              (g_strcmp0(op->operation, AI_ACESTEP_OPERATION_LM) == 0)
		                                  ? AI_ACESTEP_RESULT_PLAN : AI_ACESTEP_RESULT_AUDIO,
		                              url);
	}
	else if (state == AI_MEDIA_JOB_STATE_FAILED || state == AI_MEDIA_JOB_STATE_CANCELLED)
	{
		const gchar *why = ai_json_get_string(object, "error", NULL);
		gchar *text;

		if (why == NULL)
		{
			why = ai_json_get_string(object, "message", NULL);
		}
		if (why != NULL && why[0] != '\0')
		{
			text = as_redact(self, g_strdup(why));
			ai_media_job_set_error_message(job, text);
			g_free(text);
		}
		else
		{
			ai_media_job_set_error_message(job, (state == AI_MEDIA_JOB_STATE_FAILED)
			                               ? "ace-server reported the job failed"
			                               : "Cancelled on the ace-server");
		}
	}

	/* A local server charges nothing: zero, not unknown. */
	ai_media_job_set_cost_micro_usd(job, 0);
	g_task_return_pointer(task, g_steal_pointer(&job), g_object_unref);
}

static void
as_poll_async(
	AiMediaGenerator    *generator,
	const gchar         *job_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiAcestepClient *self = AI_ACESTEP_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *query = NULL;
	SoupMessage *message;
	AsOp *op;

	task = as_task_new(self, as_poll_async, "poll", cancellable, callback, user_data);
	op = g_task_get_task_data(task);

	if (!as_parse_job_id(job_id, &op->operation, &op->number))
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                        "'%s' is not an ace-server job id (\"lm:<n>\" or \"synth:<n>\")",
		                        (job_id != NULL) ? job_id : "(null)");
		return;
	}

	query = g_strdup_printf("id=%s", op->number);
	message = as_api_message(self, "GET", "job", query, &error);
	if (message == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}
	soup_message_headers_replace(soup_message_get_request_headers(message),
	                             "Accept", "application/json");
	as_send(task, message, AS_MAX_JSON_BYTES, as_poll_reply);
}

static AiMediaJob *
as_poll_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* Download                                                               */
/* ---------------------------------------------------------------------- */

/*
 * A result: a multipart body gives its first part (the audio), anything
 * else is returned as it came (an /lm job's JSON).  A multipart body is
 * recognised by its Content-Type, with the boundary from its parameter or,
 * failing that, from the body's first line; or, with no multipart type at
 * all, by a body that opens with a delimiter line.
 */
static void
as_download_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiAcestepClient *self = g_task_get_source_object(task);
	AsOp *op = g_task_get_task_data(task);
	g_autoptr(GHashTable) params = NULL;
	g_autofree gchar *boundary = NULL;
	g_autofree gchar *part_type = NULL;
	g_autoptr(GBytes) part = NULL;
	GError *error = NULL;
	const gchar *mime;
	gboolean multipart;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, as_status_error(self, op->what, status, body));
		return;
	}

	mime = soup_message_headers_get_content_type(soup_message_get_response_headers(op->message),
	                                             &params);
	multipart = (mime != NULL && g_ascii_strncasecmp(mime, "multipart/", 10) == 0);
	if (multipart && params != NULL)
	{
		const gchar *named = g_hash_table_lookup(params, "boundary");

		if (as_boundary_is_valid(named))
		{
			boundary = g_strdup(named);
		}
	}
	if (boundary == NULL &&
	    (multipart || mime == NULL || g_ascii_strcasecmp(mime, "application/json") != 0))
	{
		boundary = as_boundary_from_body(body);
	}

	if (boundary == NULL)
	{
		if (multipart)
		{
			g_task_return_error(task,
			                    as_error_new(self, AI_ERROR_INVALID_RESPONSE,
			                                 g_strdup("ace-server result is multipart with no "
			                                          "boundary")));
			return;
		}
		op->content_type = g_strdup(mime);
		g_task_return_pointer(task, g_bytes_ref(body), (GDestroyNotify)g_bytes_unref);
		return;
	}

	part = as_first_part(body, boundary, &part_type, &error);
	if (part == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	op->content_type = g_steal_pointer(&part_type);
	g_task_return_pointer(task, g_steal_pointer(&part), (GDestroyNotify)g_bytes_unref);
}

static void
as_download_async(
	AiMediaGenerator    *generator,
	const gchar         *url,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiAcestepClient *self = AI_ACESTEP_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GUri) uri = NULL;

	task = as_task_new(self, as_download_async, "download", cancellable, callback, user_data);

	/* Only the configured server: the request carries the key. */
	if (!as_url_is_under_base(self, url) || (uri = as_parse_http_uri(url)) == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                        "Refusing to download '%s': not under the ace-server base URL %s",
		                        (url != NULL) ? url : "(null)", self->base_url);
		return;
	}

	as_send(task, as_message_for_uri(self, "GET", uri), AS_MAX_DOWNLOAD_BYTES, as_download_reply);
}

static GBytes *
as_download_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* Cancel                                                                 */
/* ---------------------------------------------------------------------- */

static void
as_cancel_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiAcestepClient *self = g_task_get_source_object(task);
	AsOp *op = g_task_get_task_data(task);

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, as_status_error(self, op->what, status, body));
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/* POST /job?id=N&cancel=1, with an empty JSON object as flowtunes sends. */
static void
as_cancel_async(
	AiMediaGenerator    *generator,
	const gchar         *job_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiAcestepClient *self = AI_ACESTEP_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autofree gchar *query = NULL;
	SoupMessage *message;
	AsOp *op;

	task = as_task_new(self, as_cancel_async, "cancel", cancellable, callback, user_data);
	op = g_task_get_task_data(task);

	if (!as_parse_job_id(job_id, &op->operation, &op->number))
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                        "'%s' is not an ace-server job id (\"lm:<n>\" or \"synth:<n>\")",
		                        (job_id != NULL) ? job_id : "(null)");
		return;
	}

	query = g_strdup_printf("id=%s&cancel=1", op->number);
	message = as_api_message(self, "POST", "job", query, &error);
	if (message == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}
	body = g_bytes_new_static("{}", 2);
	soup_message_set_request_body_from_bytes(message, "application/json", body);
	as_send(task, message, AS_MAX_JSON_BYTES, as_cancel_reply);
}

static gboolean
as_cancel_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* Estimate                                                               */
/* ---------------------------------------------------------------------- */

/*
 * A local server charges nothing, so the estimate is zero -- and zero
 * means "no charge", never "unknown" (that is AI_MEDIA_COST_UNKNOWN).  The
 * body is still built, so an estimate refuses what a submit would.
 */
static void
as_estimate_async(
	AiMediaGenerator    *generator,
	AiMediaRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiAcestepClient *self = AI_ACESTEP_CLIENT(generator);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *operation = NULL;

	task = as_task_new(self, as_estimate_async, "estimate", cancellable, callback, user_data);

	body = as_build_body(self, request, &operation, &error);
	if (body == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}
	g_task_return_boolean(task, TRUE);
}

static gboolean
as_estimate_finish(
	AiMediaGenerator  *generator,
	GAsyncResult      *result,
	gint64            *micro_usd,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, generator), FALSE);

	if (!g_task_propagate_boolean(G_TASK(result), error))
	{
		return FALSE;
	}
	*micro_usd = 0;
	return TRUE;
}

static void
media_generator_iface_init(AiMediaGeneratorInterface *iface)
{
	iface->submit_async    = as_submit_async;
	iface->submit_finish   = as_submit_finish;
	iface->poll_async      = as_poll_async;
	iface->poll_finish     = as_poll_finish;
	iface->download_async  = as_download_async;
	iface->download_finish = as_download_finish;
	iface->estimate_async  = as_estimate_async;
	iface->estimate_finish = as_estimate_finish;
	iface->cancel_async    = as_cancel_async;
	iface->cancel_finish   = as_cancel_finish;
}

/* ---------------------------------------------------------------------- */
/* Compose and render                                                     */
/* ---------------------------------------------------------------------- */

/*
 * One compose or render: submit, wait, download, each through the
 * AiMediaGenerator wrappers, so the polling loop is
 * ai_media_generator_wait_async() and nothing here.  When the caller's
 * GCancellable fires (or the deadline passes) after the job was accepted,
 * the job is cancelled on the server before the error is returned: a song
 * nobody will collect should not keep the GPU busy.
 */
typedef struct
{
	const gchar *operation;     /* static */
	gchar       *job_id;
	gchar       *content_type;  /* render: the audio's */
	GError      *pending;       /* held while the server cancel runs */
} AsRun;

static void
as_run_free(gpointer data)
{
	AsRun *run = data;

	g_free(run->job_id);
	g_free(run->content_type);
	g_clear_error(&run->pending);
	g_free(run);
}

/*
 * A copy of @request with `operation` set; the caller's request is never
 * changed.  The prompt travels as the prompt (as_build_body() makes it the
 * caption), so it is left out of the copied parameters.
 */
static AiMediaRequest *
as_request_with_operation(
	AiMediaRequest *request,
	const gchar    *operation
){
	g_autoptr(AiMediaRequest) copy = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *params;
	GList *members;
	GList *iter;

	copy = ai_media_request_new(ai_media_request_get_model(request),
	                            ai_media_request_get_prompt(request));
	json = ai_media_request_to_json(request);
	if (json_parser_load_from_data(parser, json, -1, NULL) &&
	    (params = ai_json_root_object(parser)) != NULL)
	{
		members = json_object_get_members(params);
		for (iter = members; iter != NULL; iter = iter->next)
		{
			const gchar *name = iter->data;

			if (ai_media_request_get_prompt(request) != NULL && strcmp(name, "prompt") == 0)
			{
				continue;
			}
			ai_media_request_set_param_json(copy, name, json_object_get_member(params, name));
		}
		g_list_free(members);
	}
	ai_media_request_set_param_string(copy, "operation", operation);

	return (AiMediaRequest *)g_steal_pointer(&copy);
}

/*
 * The plan from an /lm result: a JSON array whose first element is the
 * plan (an object on its own is taken too), as a request ready for /synth.
 * Every member is copied as it is, unknown ones included.
 */
static AiMediaRequest *
as_plan_to_request(
	AiAcestepClient  *self,
	GBytes           *bytes,
	GError          **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(AiMediaRequest) plan = NULL;
	gconstpointer data;
	gsize length = 0;
	JsonNode *root;
	JsonObject *object = NULL;
	GList *members;
	GList *iter;

	data = g_bytes_get_data(bytes, &length);
	if (length > 0 && json_parser_load_from_data(parser, data, (gssize)length, NULL))
	{
		root = json_parser_get_root(parser);
		if (root != NULL && JSON_NODE_HOLDS_ARRAY(root) &&
		    json_array_get_length(json_node_get_array(root)) > 0)
		{
			object = ai_json_array_get_object(json_node_get_array(root), 0);
		}
		else if (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
		{
			object = json_node_get_object(root);
		}
	}
	if (object == NULL || json_object_get_size(object) == 0)
	{
		g_propagate_error(error,
		                  as_error_new(self, AI_ERROR_INVALID_RESPONSE,
		                               g_strdup("ace-server lm result holds no plan (expected "
		                                        "a JSON array of objects)")));
		return NULL;
	}

	plan = ai_media_request_new(NULL, NULL);
	members = json_object_get_members(object);
	for (iter = members; iter != NULL; iter = iter->next)
	{
		const gchar *name = iter->data;

		if (name[0] == '\0' || strcmp(name, "operation") == 0)
		{
			continue;
		}
		ai_media_request_set_param_json(plan, name, json_object_get_member(object, name));
	}
	g_list_free(members);
	ai_media_request_set_param_string(plan, "operation", AI_ACESTEP_OPERATION_SYNTH);

	return (AiMediaRequest *)g_steal_pointer(&plan);
}

static void
as_run_abandoned_cb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	AsRun *run = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;

	if (!ai_media_generator_cancel_finish(AI_MEDIA_GENERATOR(source), result, &error))
	{
		g_debug("acestep: cancelling job %s on the server failed: %s",
		        run->job_id, error->message);
	}
	g_task_return_error(task, (GError *)g_steal_pointer(&run->pending));
}

/* Cancels the accepted job on the server, then returns @error (taken). */
static void
as_run_abandon(
	GTask  *task,
	GError *error
){
	AsRun *run = g_task_get_task_data(task);
	GMainContext *context = g_task_get_context(task);

	run->pending = error;
	g_debug("acestep: abandoning job %s, cancelling it on the server", run->job_id);

	/* No cancellable: the caller's has fired, and this must still go out. */
	g_main_context_push_thread_default(context);
	ai_media_generator_cancel_async(AI_MEDIA_GENERATOR(g_task_get_source_object(task)),
	                                run->job_id, NULL, as_run_abandoned_cb,
	                                g_object_ref(task));
	g_main_context_pop_thread_default(context);
}

static void
as_run_downloaded_cb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	AiAcestepClient *self = AI_ACESTEP_CLIENT(source);
	AsRun *run = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = NULL;
	AiMediaRequest *plan;

	/* The content type rides on the download's own task. */
	if (g_async_result_is_tagged(result, as_download_async))
	{
		AsOp *op = g_task_get_task_data(G_TASK(result));

		g_free(run->content_type);
		run->content_type = g_strdup(op->content_type);
	}

	bytes = ai_media_generator_download_finish(AI_MEDIA_GENERATOR(source), result, &error);
	if (bytes == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}

	if (g_strcmp0(run->operation, AI_ACESTEP_OPERATION_LM) == 0)
	{
		plan = as_plan_to_request(self, bytes, &error);
		if (plan == NULL)
		{
			g_task_return_error(task, (GError *)g_steal_pointer(&error));
			return;
		}
		g_task_return_pointer(task, plan, g_object_unref);
		return;
	}

	if (g_bytes_get_size(bytes) == 0)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                        "ace-server job %s finished with empty audio", run->job_id);
		return;
	}
	g_task_return_pointer(task, g_steal_pointer(&bytes), (GDestroyNotify)g_bytes_unref);
}

static void
as_run_waited_cb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	AiAcestepClient *self = AI_ACESTEP_CLIENT(source);
	AsRun *run = g_task_get_task_data(task);
	GMainContext *context = g_task_get_context(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMediaJob) job = NULL;
	const gchar *url;
	const gchar *why;

	job = ai_media_generator_wait_finish(AI_MEDIA_GENERATOR(source), result, &error);
	if (job == NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
		    g_error_matches(error, AI_ERROR, AI_ERROR_TIMEOUT))
		{
			as_run_abandon(task, (GError *)g_steal_pointer(&error));
			return;
		}
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}

	/* A finished job that did not succeed is this call's failure. */
	why = ai_media_job_get_error_message(job);
	switch (ai_media_job_get_state(job))
	{
		case AI_MEDIA_JOB_STATE_FAILED:
			g_task_return_error(task,
			                    as_error_new(self, AI_ERROR_SERVER_ERROR,
			                                 g_strdup_printf("ace-server %s job %s failed: %s",
			                                                 run->operation, run->job_id,
			                                                 (why != NULL) ? why : "no reason given")));
			return;
		case AI_MEDIA_JOB_STATE_CANCELLED:
			g_task_return_error(task,
			                    as_error_new(self, AI_ERROR_CANCELLED,
			                                 g_strdup_printf("ace-server %s job %s was cancelled "
			                                                 "on the server", run->operation,
			                                                 run->job_id)));
			return;
		default:
			break;
	}

	url = ai_media_job_get_result_url(job, (g_strcmp0(run->operation, AI_ACESTEP_OPERATION_LM) == 0)
	                                       ? AI_ACESTEP_RESULT_PLAN : AI_ACESTEP_RESULT_AUDIO);
	if (url == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                        "ace-server job %s finished with no result", run->job_id);
		return;
	}

	g_main_context_push_thread_default(context);
	ai_media_generator_download_async(AI_MEDIA_GENERATOR(self), url,
	                                  g_task_get_cancellable(task),
	                                  as_run_downloaded_cb, g_object_ref(task));
	g_main_context_pop_thread_default(context);
}

static void
as_run_submitted_cb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	AiAcestepClient *self = AI_ACESTEP_CLIENT(source);
	AsRun *run = g_task_get_task_data(task);
	GMainContext *context = g_task_get_context(task);
	g_autoptr(GError) error = NULL;

	run->job_id = ai_media_generator_submit_finish(AI_MEDIA_GENERATOR(source), result, &error);
	if (run->job_id == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}

	/* Accepted after the caller gave up: cancel it on the server too. */
	if (g_task_get_cancellable(task) != NULL &&
	    g_cancellable_is_cancelled(g_task_get_cancellable(task)))
	{
		as_run_abandon(task, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED,
		                                         "Operation was cancelled"));
		return;
	}

	g_main_context_push_thread_default(context);
	ai_media_generator_wait_async(AI_MEDIA_GENERATOR(self), run->job_id, 0, 0,
	                              self->timeout_seconds * 1000u,
	                              g_task_get_cancellable(task),
	                              as_run_waited_cb, g_object_ref(task));
	g_main_context_pop_thread_default(context);
}

/* Starts a compose or render of @request through the /@operation endpoint. */
static void
as_run_start(
	AiAcestepClient     *self,
	AiMediaRequest      *request,
	const gchar         *operation,
	gpointer             tag,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(AiMediaRequest) copy = NULL;
	AsRun *run;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	g_task_set_static_name(task, (g_strcmp0(operation, AI_ACESTEP_OPERATION_LM) == 0) ? "acestep compose"
	                                                                    : "acestep render");
	run = g_new0(AsRun, 1);
	run->operation = operation;
	g_task_set_task_data(task, run, as_run_free);

	copy = as_request_with_operation(request, operation);
	ai_media_generator_submit_async(AI_MEDIA_GENERATOR(self), copy, cancellable,
	                                as_run_submitted_cb, g_object_ref(task));
}

/**
 * ai_acestep_client_compose_async:
 * @self: an #AiAcestepClient
 * @request: the song to plan: `caption` (or the prompt), `lyrics` ("" for
 *   the model to write them, "[Instrumental]" for none), `duration` in
 *   seconds, `vocal_language`, and anything else ace-server's /lm takes
 * @cancellable: (nullable): a #GCancellable; cancelling it after the job
 *   was accepted also cancels the job on the server
 * @callback: (scope async): called with the plan
 * @user_data: data for @callback
 *
 * Plans a song with ACE-Step's language model: submits @request to `/lm`
 * (whatever its `operation` says; @request itself is not changed), waits
 * for the job with ai_media_generator_wait_async() up to
 * #AiAcestepClient:timeout-seconds, and downloads the plan.  Finish with
 * ai_acestep_client_compose_finish(), and hand what it returns to
 * ai_acestep_client_render_async().
 */
void
ai_acestep_client_compose_async(
	AiAcestepClient     *self,
	AiMediaRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(AI_IS_ACESTEP_CLIENT(self));
	g_return_if_fail(AI_IS_MEDIA_REQUEST(request));

	as_run_start(self, request, AI_ACESTEP_OPERATION_LM, ai_acestep_client_compose_async,
	             cancellable, callback, user_data);
}

/**
 * ai_acestep_client_compose_finish:
 * @self: an #AiAcestepClient
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns the plan as a new request: every field of the plan ace-server
 * wrote -- `caption`, `lyrics`, `bpm`, `keyscale`, `duration`,
 * `audio_codes`, and any it adds that this library does not know -- as a
 * parameter, untouched, plus `operation` "synth".  Read them with
 * ai_media_request_get_param_string() and
 * ai_media_request_get_param_int().  A job that failed or was cancelled
 * on the server is an %AI_ERROR_SERVER_ERROR or %AI_ERROR_CANCELLED; a
 * cancelled @cancellable is %G_IO_ERROR_CANCELLED.
 *
 * Returns: (transfer full) (nullable): the plan, or %NULL with @error set
 */
AiMediaRequest *
ai_acestep_client_compose_finish(
	AiAcestepClient  *self,
	GAsyncResult     *result,
	GError          **error
){
	g_return_val_if_fail(AI_IS_ACESTEP_CLIENT(self), NULL);
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	g_return_val_if_fail(g_async_result_is_tagged(result, ai_acestep_client_compose_async), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * ai_acestep_client_render_async:
 * @self: an #AiAcestepClient
 * @request: a plan from ai_acestep_client_compose_finish(), or for an
 *   instrumental-only model a bare `caption` (or prompt) and `duration`
 * @cancellable: (nullable): a #GCancellable; cancelling it after the job
 *   was accepted also cancels the job on the server
 * @callback: (scope async): called with the audio
 * @user_data: data for @callback
 *
 * Renders a song: submits @request to `/synth` (whatever its `operation`
 * says; @request itself is not changed), waits for the job up to
 * #AiAcestepClient:timeout-seconds, and downloads the first part of the
 * result.  Finish with ai_acestep_client_render_finish().
 */
void
ai_acestep_client_render_async(
	AiAcestepClient     *self,
	AiMediaRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(AI_IS_ACESTEP_CLIENT(self));
	g_return_if_fail(AI_IS_MEDIA_REQUEST(request));

	as_run_start(self, request, AI_ACESTEP_OPERATION_SYNTH, ai_acestep_client_render_async,
	             cancellable, callback, user_data);
}

/**
 * ai_acestep_client_render_finish:
 * @self: an #AiAcestepClient
 * @result: the #GAsyncResult
 * @content_type: (out) (optional) (nullable) (transfer full): the audio's
 *   media type as the server labelled it ("audio/mpeg"), or %NULL when it
 *   did not say
 * @error: return location for a #GError
 *
 * Errors are those of ai_acestep_client_compose_finish().
 *
 * Returns: (transfer full) (nullable): the audio's bytes, or %NULL with
 *   @error set
 */
GBytes *
ai_acestep_client_render_finish(
	AiAcestepClient  *self,
	GAsyncResult     *result,
	gchar           **content_type,
	GError          **error
){
	AsRun *run;
	GBytes *bytes;

	g_return_val_if_fail(AI_IS_ACESTEP_CLIENT(self), NULL);
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	g_return_val_if_fail(g_async_result_is_tagged(result, ai_acestep_client_render_async), NULL);

	if (content_type != NULL)
	{
		*content_type = NULL;
	}
	bytes = g_task_propagate_pointer(G_TASK(result), error);
	if (bytes != NULL && content_type != NULL)
	{
		run = g_task_get_task_data(G_TASK(result));
		*content_type = g_strdup(run->content_type);
	}
	return bytes;
}

/* ---------------------------------------------------------------------- */
/* Probe                                                                  */
/* ---------------------------------------------------------------------- */

static void
as_probe_reply(
	GTask  *task,
	guint   status,
	GBytes *body
){
	AiAcestepClient *self = g_task_get_source_object(task);
	AsOp *op = g_task_get_task_data(task);

	if (!SOUP_STATUS_IS_SUCCESSFUL(status))
	{
		g_task_return_error(task, as_status_error(self, op->what, status, body));
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/**
 * ai_acestep_client_probe_async:
 * @self: an #AiAcestepClient
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the answer
 * @user_data: data for @callback
 *
 * Asks whether ace-server is up: `GET /props`.  Finish with
 * ai_acestep_client_probe_finish().
 */
void
ai_acestep_client_probe_async(
	AiAcestepClient     *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	SoupMessage *message;

	g_return_if_fail(AI_IS_ACESTEP_CLIENT(self));

	task = as_task_new(self, ai_acestep_client_probe_async, "props", cancellable,
	                   callback, user_data);

	message = as_api_message(self, "GET", "props", NULL, &error);
	if (message == NULL)
	{
		g_task_return_error(task, (GError *)g_steal_pointer(&error));
		return;
	}
	soup_message_headers_replace(soup_message_get_request_headers(message),
	                             "Accept", "application/json");
	as_send(task, message, AS_MAX_JSON_BYTES, as_probe_reply);
}

/**
 * ai_acestep_client_probe_finish:
 * @self: an #AiAcestepClient
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * An unreachable server is %AI_ERROR_NETWORK_ERROR with a message naming
 * the base URL; a server that answers with an error status is the error
 * that status maps to (%AI_ERROR_INVALID_API_KEY for a 401, ...).
 *
 * Returns: %TRUE when the server answered 2xx
 */
gboolean
ai_acestep_client_probe_finish(
	AiAcestepClient  *self,
	GAsyncResult     *result,
	GError          **error
){
	g_return_val_if_fail(AI_IS_ACESTEP_CLIENT(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ---------------------------------------------------------------------- */
/* GObject                                                                */
/* ---------------------------------------------------------------------- */

static void
ai_acestep_client_finalize(GObject *object)
{
	AiAcestepClient *self = AI_ACESTEP_CLIENT(object);

	g_clear_object(&self->session);
	g_clear_pointer(&self->session_context, g_main_context_unref);
	g_free(self->base_url);
	as_wipe_free(self->api_key);

	G_OBJECT_CLASS(ai_acestep_client_parent_class)->finalize(object);
}

static void
ai_acestep_client_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiAcestepClient *self = AI_ACESTEP_CLIENT(object);

	switch (prop_id)
	{
		case PROP_BASE_URL:
			g_value_set_string(value, self->base_url);
			break;
		case PROP_TIMEOUT_SECONDS:
			g_value_set_uint(value, self->timeout_seconds);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
ai_acestep_client_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiAcestepClient *self = AI_ACESTEP_CLIENT(object);

	switch (prop_id)
	{
		case PROP_BASE_URL:
			ai_acestep_client_set_base_url(self, g_value_get_string(value));
			break;
		case PROP_API_KEY:
			ai_acestep_client_set_api_key(self, g_value_get_string(value));
			break;
		case PROP_TIMEOUT_SECONDS:
			ai_acestep_client_set_timeout_seconds(self, g_value_get_uint(value));
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
ai_acestep_client_class_init(AiAcestepClientClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize     = ai_acestep_client_finalize;
	object_class->get_property = ai_acestep_client_get_property;
	object_class->set_property = ai_acestep_client_set_property;

	/**
	 * AiAcestepClient:base-url:
	 *
	 * Where ace-server answers, with any path prefix a proxy adds.  %NULL
	 * restores %AI_ACESTEP_DEFAULT_BASE_URL.  A trailing "/v1" is dropped,
	 * because local-AI engines advertise the OpenAI-style base and
	 * ace-server's endpoints sit at its root.  Every request, downloads
	 * included, goes to this origin and under this path, and nowhere else.
	 */
	properties[PROP_BASE_URL] =
		g_param_spec_string("base-url", NULL, NULL, AI_ACESTEP_DEFAULT_BASE_URL,
		                    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
		                    G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * AiAcestepClient:api-key:
	 *
	 * A key sent as `Authorization: Bearer <key>` on every request, or
	 * %NULL for none.  Write-only: nothing holding the object can read it
	 * back.  It is never logged, is redacted from every error, and goes
	 * only to the base URL.
	 */
	properties[PROP_API_KEY] =
		g_param_spec_string("api-key", NULL, NULL, NULL,
		                    G_PARAM_WRITABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAcestepClient:timeout-seconds:
	 *
	 * How long compose and render wait for one job, queueing included,
	 * before giving up and cancelling it on the server; 0 for no limit.
	 * Each single request has its own I/O timeout besides.
	 */
	properties[PROP_TIMEOUT_SECONDS] =
		g_param_spec_uint("timeout-seconds", NULL, NULL, 0, G_MAXUINT / 1000u,
		                  AI_ACESTEP_DEFAULT_TIMEOUT_SECONDS,
		                  G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
		                  G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_acestep_client_init(AiAcestepClient *self)
{
	self->base_url = g_strdup(AI_ACESTEP_DEFAULT_BASE_URL);
	self->timeout_seconds = AI_ACESTEP_DEFAULT_TIMEOUT_SECONDS;
}

/**
 * ai_acestep_client_new:
 *
 * Creates a client for ace-server at %AI_ACESTEP_DEFAULT_BASE_URL.
 * Nothing is read from the environment.
 *
 * Returns: (transfer full): a new #AiAcestepClient
 */
AiAcestepClient *
ai_acestep_client_new(void)
{
	return g_object_new(AI_TYPE_ACESTEP_CLIENT, NULL);
}

/**
 * ai_acestep_client_new_with_url:
 * @base_url: (nullable): where ace-server answers, or %NULL for
 *   %AI_ACESTEP_DEFAULT_BASE_URL
 *
 * Creates a client for ace-server at @base_url; see
 * #AiAcestepClient:base-url.
 *
 * Returns: (transfer full): a new #AiAcestepClient
 */
AiAcestepClient *
ai_acestep_client_new_with_url(const gchar *base_url)
{
	g_autoptr(AiAcestepClient) self = ai_acestep_client_new();

	ai_acestep_client_set_base_url(self, base_url);
	return (AiAcestepClient *)g_steal_pointer(&self);
}

/**
 * ai_acestep_client_get_base_url:
 * @self: an #AiAcestepClient
 *
 * Returns: (transfer none): the base URL, without a trailing slash or "/v1"
 */
const gchar *
ai_acestep_client_get_base_url(AiAcestepClient *self)
{
	g_return_val_if_fail(AI_IS_ACESTEP_CLIENT(self), NULL);

	return self->base_url;
}

/* Drops trailing slashes from @text in place. */
static void
as_strip_slashes(gchar *text)
{
	gsize length = strlen(text);

	while (length > 1 && text[length - 1] == '/')
	{
		text[--length] = '\0';
	}
}

/**
 * ai_acestep_client_set_base_url:
 * @self: an #AiAcestepClient
 * @base_url: (nullable): where ace-server answers, or %NULL for the default
 *
 * Points the client at a server.  Trailing slashes and one trailing "/v1"
 * are dropped.  A URL that is not http or https is accepted here and
 * refused, with its text, by the first request.
 */
void
ai_acestep_client_set_base_url(
	AiAcestepClient *self,
	const gchar     *base_url
){
	g_autofree gchar *clean = NULL;
	gsize length;

	g_return_if_fail(AI_IS_ACESTEP_CLIENT(self));

	if (base_url == NULL || base_url[0] == '\0')
	{
		base_url = AI_ACESTEP_DEFAULT_BASE_URL;
	}
	clean = g_strdup(base_url);
	as_strip_slashes(clean);
	length = strlen(clean);
	if (length > 3 && g_ascii_strcasecmp(clean + length - 3, "/v1") == 0)
	{
		clean[length - 3] = '\0';
		as_strip_slashes(clean);
	}
	if (g_set_str(&self->base_url, clean))
	{
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_BASE_URL]);
	}
}

/**
 * ai_acestep_client_get_timeout_seconds:
 * @self: an #AiAcestepClient
 *
 * Returns: the per-job deadline in seconds, 0 for none
 */
guint
ai_acestep_client_get_timeout_seconds(AiAcestepClient *self)
{
	g_return_val_if_fail(AI_IS_ACESTEP_CLIENT(self), 0);

	return self->timeout_seconds;
}

/**
 * ai_acestep_client_set_timeout_seconds:
 * @self: an #AiAcestepClient
 * @seconds: the per-job deadline, 0 for none
 *
 * Sets how long compose and render wait for one job; see
 * #AiAcestepClient:timeout-seconds.
 */
void
ai_acestep_client_set_timeout_seconds(
	AiAcestepClient *self,
	guint            seconds
){
	g_return_if_fail(AI_IS_ACESTEP_CLIENT(self));

	/* The wait takes milliseconds in a guint. */
	seconds = MIN(seconds, G_MAXUINT / 1000u);
	if (self->timeout_seconds == seconds)
	{
		return;
	}
	self->timeout_seconds = seconds;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TIMEOUT_SECONDS]);
}

/**
 * ai_acestep_client_set_api_key:
 * @self: an #AiAcestepClient
 * @api_key: (nullable): the key, or %NULL to clear it
 *
 * Sets the key sent as `Authorization: Bearer <key>`; the same as setting
 * #AiAcestepClient:api-key.  There is no getter.  A key containing a line
 * break is refused (and the old one still cleared).
 */
void
ai_acestep_client_set_api_key(
	AiAcestepClient *self,
	const gchar     *api_key
){
	g_return_if_fail(AI_IS_ACESTEP_CLIENT(self));

	as_wipe_free(self->api_key);
	self->api_key = NULL;

	if (api_key == NULL || api_key[0] == '\0')
	{
		return;
	}
	if (strpbrk(api_key, "\r\n") != NULL)
	{
		g_message("ai-glib: refusing an ace-server API key containing a line break");
		return;
	}
	self->api_key = g_strdup(api_key);
}

/**
 * ai_acestep_client_has_api_key:
 * @self: an #AiAcestepClient
 *
 * Returns: whether a key is set
 */
gboolean
ai_acestep_client_has_api_key(AiAcestepClient *self)
{
	g_return_val_if_fail(AI_IS_ACESTEP_CLIENT(self), FALSE);

	return self->api_key != NULL;
}
