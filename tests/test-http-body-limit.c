/*
 * test-http-body-limit.c - One HTTP answer cannot grow without a cap
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Table-driven over the five chat providers.  Each row is one condition:
 * a body at the cap, one byte over, gzip that unpacks past it, an
 * endless body, chunked under and over, a 302 and a 401 with a body
 * that does not end, an ordinary answer, an ordinary error, cancel
 * mid-request, and the same cap on a stream and on the model list.
 */

#include <string.h>

#include <glib.h>
#include <libsoup/soup.h>

#include "ai-glib.h"

typedef enum
{
	CASE_AT_LIMIT,
	CASE_ONE_OVER,
	CASE_GZIP_OVER,
	CASE_ENDLESS,
	CASE_CHUNKED,
	CASE_CHUNKED_OVER,
	CASE_REDIRECT,
	CASE_AUTH_LARGE,
	CASE_AUTH_SMALL,
	CASE_ORDINARY,
	CASE_ORDINARY_ERROR,
	CASE_CANCEL,
	CASE_STREAM_OK,
	CASE_STREAM_OVER,
	CASE_MODELS_OK,
	CASE_MODELS_OVER,
	CASE_SYNC_ORDINARY,
	CASE_SYNC_OVER,
	CASE_LIMIT_MOST,
	CASE_LIMIT_NONE,
	CASE_LONG_ERROR
} CaseKind;

typedef struct
{
	const gchar    *name;
	AiProviderType  type;
	GType         (*get_type) (void);
	const gchar    *ok;
	const gchar    *sse;
	const gchar    *sse_type;
	const gchar    *models;
	const gchar    *model_id;
} Prov;

typedef struct
{
	const Prov *prov;
	CaseKind    kind;
} Case;

static const gchar openai_ok[] =
	"{\"id\":\"chatcmpl-1\",\"model\":\"gpt-4o\",\"choices\":[{\"index\":0,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"the reply\"},"
	"\"finish_reason\":\"stop\"}],"
	"\"usage\":{\"prompt_tokens\":11,\"completion_tokens\":7}}";

static const gchar claude_ok[] =
	"{\"id\":\"msg_1\",\"type\":\"message\",\"role\":\"assistant\","
	"\"model\":\"claude-sonnet-5\","
	"\"content\":[{\"type\":\"text\",\"text\":\"the reply\"}],"
	"\"stop_reason\":\"end_turn\","
	"\"usage\":{\"input_tokens\":11,\"output_tokens\":7}}";

static const gchar grok_ok[] =
	"{\"id\":\"grok-1\",\"model\":\"grok-4\",\"choices\":[{\"index\":0,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"the reply\"},"
	"\"finish_reason\":\"stop\"}],"
	"\"usage\":{\"prompt_tokens\":11,\"completion_tokens\":7}}";

static const gchar gemini_ok[] =
	"{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"the reply\"}]},"
	"\"finishReason\":\"STOP\"}],"
	"\"usageMetadata\":{\"promptTokenCount\":11,\"candidatesTokenCount\":7}}";

static const gchar ollama_ok[] =
	"{\"model\":\"llama3.2\",\"done\":true,\"done_reason\":\"stop\","
	"\"message\":{\"role\":\"assistant\",\"content\":\"the reply\"},"
	"\"prompt_eval_count\":11,\"eval_count\":7}";

static const gchar openai_sse[] =
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"role\":\"assistant\"}}]}\n\n"
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"strea\"}}]}\n\n"
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{\"content\":\"ming\"}}]}\n\n"
	"data: {\"id\":\"1\",\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
	"data: [DONE]\n\n";

static const gchar claude_sse[] =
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

static const gchar gemini_sse[] =
	"data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"strea\"}]}}]}\n\n"
	"data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"ming\"}]}}]}\n\n"
	"data: {\"candidates\":[{\"content\":{\"parts\":[]},\"finishReason\":\"STOP\"}],"
	"\"usageMetadata\":{\"promptTokenCount\":11,\"candidatesTokenCount\":7}}\n\n";

static const gchar ollama_sse[] =
	"{\"model\":\"llama3.2\",\"done\":false,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"strea\"}}\n"
	"{\"model\":\"llama3.2\",\"done\":false,"
	"\"message\":{\"role\":\"assistant\",\"content\":\"ming\"}}\n"
	"{\"model\":\"llama3.2\",\"done\":true,\"done_reason\":\"stop\","
	"\"message\":{\"role\":\"assistant\",\"content\":\"\"},"
	"\"prompt_eval_count\":11,\"eval_count\":7}\n";

static const Prov providers[] = {
	{ "openai", AI_PROVIDER_OPENAI, ai_openai_client_get_type,
	  openai_ok, openai_sse, "text/event-stream",
	  "{\"object\":\"list\",\"data\":[{\"id\":\"gpt-test\"}]}", "gpt-test" },
	{ "claude", AI_PROVIDER_CLAUDE, ai_claude_client_get_type,
	  claude_ok, claude_sse, "text/event-stream",
	  "{\"data\":[{\"id\":\"claude-test\"}]}", "claude-test" },
	{ "grok", AI_PROVIDER_GROK, ai_grok_client_get_type,
	  grok_ok, openai_sse, "text/event-stream",
	  "{\"object\":\"list\",\"data\":[{\"id\":\"grok-test\"}]}", "grok-test" },
	{ "gemini", AI_PROVIDER_GEMINI, ai_gemini_client_get_type,
	  gemini_ok, gemini_sse, "text/event-stream",
	  "{\"models\":[{\"name\":\"models/gemini-test\","
	  "\"supportedGenerationMethods\":[\"generateContent\"]}]}",
	  "gemini-test" },
	{ "ollama", AI_PROVIDER_OLLAMA, ai_ollama_client_get_type,
	  ollama_ok, ollama_sse, "application/x-ndjson",
	  "{\"models\":[{\"name\":\"llama3.2\"}]}", "llama3.2" },
};

/* ------------------------------------------------------------------ */
/* Server                                                              */
/* ------------------------------------------------------------------ */

typedef enum
{
	REPLY_BYTES,
	REPLY_CHUNKED,
	REPLY_ENDLESS
} ReplyMode;

typedef struct
{
	SoupServer   *server;
	GMainContext *context;
	GMainLoop    *loop;
	GThread      *thread;
	gchar        *base_url;
	GMutex        lock;

	guint         status;
	gchar        *content_type;
	gchar        *location;
	gchar        *encoding;
	guint8       *body;
	gsize         body_len;
	gchar        *prefix;
	ReplyMode     mode;
	guint         delay_ms;
	volatile gint stop;
} BServer;

typedef struct
{
	BServer *bs;
	gsize    off;
} ChunkState;

static void
chunk_wrote (SoupServerMessage *msg,
             gpointer           user_data)
{
	ChunkState *st = user_data;
	BServer *bs = st->bs;
	SoupMessageBody *body = soup_server_message_get_response_body (msg);
	const gchar block[128] = {
		'x','x','x','x','x','x','x','x','x','x','x','x','x','x','x','x'
	};
	gsize n;

	if (g_atomic_int_get (&bs->stop))
	{
		soup_message_body_complete (body);
		return;
	}

	if (bs->mode == REPLY_ENDLESS)
	{
		if (bs->prefix != NULL && st->off == 0)
		{
			soup_message_body_append (body, SOUP_MEMORY_COPY,
			                          bs->prefix, strlen (bs->prefix));
			st->off = 1;
		}
		else
		{
			soup_message_body_append (body, SOUP_MEMORY_COPY, block, sizeof block);
		}
		soup_server_message_unpause (msg);
		return;
	}

	if (st->off >= bs->body_len)
	{
		soup_message_body_complete (body);
		return;
	}

	n = bs->body_len - st->off;
	if (n > 8)
		n = 8;
	soup_message_body_append (body, SOUP_MEMORY_COPY, bs->body + st->off, n);
	st->off += n;
	soup_server_message_unpause (msg);
}

typedef struct
{
	BServer           *bs;
	SoupServerMessage *msg;
} DelayKick;

static void bserver_handler (SoupServer        *server,
                             SoupServerMessage *msg,
                             const char        *path,
                             GHashTable        *query,
                             gpointer           user_data);

static void
delay_kick_free (gpointer user_data)
{
	DelayKick *kick = user_data;

	g_clear_object (&kick->msg);
	g_free (kick);
}

static gboolean
delay_kick (gpointer user_data)
{
	DelayKick *kick = user_data;

	/*
	 * The handler returned after pausing.  A cancel unblocks the
	 * client without this firing; if the loop is still up, write the
	 * answer now.  Stopping the server drops the source instead.
	 */
	if (!g_atomic_int_get (&kick->bs->stop))
		bserver_handler (NULL, kick->msg, NULL, NULL, kick->bs);
	soup_server_message_unpause (kick->msg);
	return G_SOURCE_REMOVE;
}

static void
bserver_handler (SoupServer        *server,
                 SoupServerMessage *msg,
                 const char        *path,
                 GHashTable        *query,
                 gpointer           user_data)
{
	BServer *bs = user_data;
	SoupMessageHeaders *hdrs;
	SoupMessageBody *body;
	guint delay_ms;
	guint status;
	ReplyMode mode;
	g_autofree gchar *content_type = NULL;
	g_autofree gchar *location = NULL;
	g_autofree gchar *encoding = NULL;

	(void) server;
	(void) path;
	(void) query;

	g_mutex_lock (&bs->lock);
	delay_ms = bs->delay_ms;
	status = bs->status;
	mode = bs->mode;
	content_type = g_strdup (bs->content_type);
	location = g_strdup (bs->location);
	encoding = g_strdup (bs->encoding);
	g_mutex_unlock (&bs->lock);

	/*
	 * Pause and leave the server thread in its loop.  Sleeping here
	 * would block that loop, and tearing the server down would wait
	 * out the sleep even after the client had already cancelled.
	 * delay_ms is cleared before the delayed call so it writes once.
	 */
	if (delay_ms > 0)
	{
		DelayKick *kick = g_new0 (DelayKick, 1);

		kick->bs = bs;
		kick->msg = g_object_ref (msg);
		g_mutex_lock (&bs->lock);
		bs->delay_ms = 0;
		g_mutex_unlock (&bs->lock);
		soup_server_message_pause (msg);
		g_timeout_add_full (G_PRIORITY_DEFAULT, delay_ms,
		                    delay_kick, kick, delay_kick_free);
		return;
	}

	hdrs = soup_server_message_get_response_headers (msg);
	body = soup_server_message_get_response_body (msg);
	soup_server_message_set_status (msg, status, NULL);
	if (content_type != NULL)
		soup_message_headers_set_content_type (hdrs, content_type, NULL);
	if (location != NULL)
		soup_message_headers_replace (hdrs, "Location", location);
	if (encoding != NULL)
		soup_message_headers_replace (hdrs, "Content-Encoding", encoding);
	soup_message_body_set_accumulate (body, FALSE);

	if (mode == REPLY_BYTES)
	{
		g_mutex_lock (&bs->lock);
		soup_message_body_append (body, SOUP_MEMORY_COPY, bs->body, bs->body_len);
		g_mutex_unlock (&bs->lock);
		soup_message_body_complete (body);
		return;
	}

	{
		ChunkState *st = g_new0 (ChunkState, 1);

		st->bs = bs;
		soup_message_headers_set_encoding (hdrs, SOUP_ENCODING_CHUNKED);
		g_object_set_data_full (G_OBJECT (msg), "chunk-state", st, g_free);
		g_signal_connect (msg, "wrote-headers", G_CALLBACK (chunk_wrote), st);
		g_signal_connect (msg, "wrote-chunk", G_CALLBACK (chunk_wrote), st);
	}
}

static gpointer
bserver_thread (gpointer user_data)
{
	BServer *bs = user_data;

	g_main_context_push_thread_default (bs->context);
	g_main_loop_run (bs->loop);
	g_main_context_pop_thread_default (bs->context);
	return NULL;
}

static gboolean
bserver_started (gpointer user_data)
{
	BServer *bs = user_data;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	soup_server_listen_local (bs->server, 0, 0, &error);
	g_assert_no_error (error);
	uris = soup_server_get_uris (bs->server);
	g_assert_nonnull (uris);
	{
		g_autofree gchar *full = g_uri_to_string ((GUri *) uris->data);
		gsize len = strlen (full);

		if (len > 0 && full[len - 1] == '/')
			full[len - 1] = '\0';
		g_mutex_lock (&bs->lock);
		bs->base_url = g_strdup (full);
		g_mutex_unlock (&bs->lock);
	}
	g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
	return G_SOURCE_REMOVE;
}

static BServer *
bserver_new (void)
{
	BServer *bs = g_new0 (BServer, 1);
	guint waited = 0;

	g_mutex_init (&bs->lock);
	bs->status = SOUP_STATUS_OK;
	bs->content_type = g_strdup ("application/json");
	bs->context = g_main_context_new ();
	bs->loop = g_main_loop_new (bs->context, FALSE);
	g_main_context_push_thread_default (bs->context);
	bs->server = soup_server_new (NULL, NULL);
	soup_server_add_handler (bs->server, NULL, bserver_handler, bs, NULL);
	g_main_context_pop_thread_default (bs->context);
	g_main_context_invoke (bs->context, bserver_started, bs);
	bs->thread = g_thread_new ("body-limit-server", bserver_thread, bs);

	while (TRUE)
	{
		g_mutex_lock (&bs->lock);
		if (bs->base_url != NULL)
		{
			g_mutex_unlock (&bs->lock);
			break;
		}
		g_mutex_unlock (&bs->lock);
		g_assert_cmpuint (waited++, <, 5000);
		g_usleep (1000);
	}

	return bs;
}

/* Connections close in steps, some of them on workers. What is under way when
 * a server stops would otherwise never end, and be reported as a leak. */
static inline void
bserver_drain(GMainContext *context)
{
	guint quiet = 0;

	g_main_context_push_thread_default(context);
	while (quiet < 5)
	{
		if (g_main_context_iteration(context, FALSE))
			quiet = 0;
		else
		{
			quiet++;
			g_usleep(1000);
		}
	}
	g_main_context_pop_thread_default(context);
}

static void
bserver_free (BServer *bs)
{
	g_atomic_int_set (&bs->stop, 1);
	g_main_loop_quit (bs->loop);
	g_thread_join (bs->thread);
	soup_server_disconnect (bs->server);
	bserver_drain (bs->context);
	g_object_unref (bs->server);
	g_main_loop_unref (bs->loop);
	g_main_context_unref (bs->context);
	g_free (bs->base_url);
	g_free (bs->content_type);
	g_free (bs->location);
	g_free (bs->encoding);
	g_free (bs->body);
	g_free (bs->prefix);
	g_mutex_clear (&bs->lock);
	g_free (bs);
}

static void
bserver_set (BServer     *bs,
             guint        status,
             const gchar *content_type,
             const guint8 *body,
             gsize         body_len,
             ReplyMode     mode)
{
	g_mutex_lock (&bs->lock);
	bs->status = status;
	g_free (bs->content_type);
	bs->content_type = g_strdup (content_type);
	g_free (bs->body);
	bs->body = g_memdup2 (body, body_len);
	bs->body_len = body_len;
	bs->mode = mode;
	g_mutex_unlock (&bs->lock);
}

static guint8 *
gzip_of (const guint8 *in,
         gsize         in_len,
         gsize        *out_len)
{
	GZlibCompressor *z = g_zlib_compressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP, -1);
	g_autofree guint8 *out = NULL;
	gsize cap;
	gsize read_n = 0;
	gsize wrote = 0;
	gsize total = 0;
	GConverterResult r;
	g_autoptr(GError) error = NULL;

	cap = in_len + 128;
	out = g_malloc (cap);
	r = g_converter_convert (G_CONVERTER (z), in, in_len, out, cap,
	                         G_CONVERTER_INPUT_AT_END, &read_n, &wrote, &error);
	g_assert_no_error (error);
	total = wrote;
	if (r != G_CONVERTER_FINISHED)
	{
		r = g_converter_convert (G_CONVERTER (z), NULL, 0,
		                         out + total, cap - total,
		                         G_CONVERTER_FLUSH | G_CONVERTER_INPUT_AT_END,
		                         &read_n, &wrote, &error);
		g_assert_no_error (error);
		g_assert_cmpint (r, ==, G_CONVERTER_FINISHED);
		total += wrote;
	}
	g_object_unref (z);
	*out_len = total;
	return g_steal_pointer (&out);
}

/* ------------------------------------------------------------------ */
/* Drive one call                                                      */
/* ------------------------------------------------------------------ */

typedef struct
{
	gboolean    done;
	gboolean    timed_out;
	AiResponse *response;
	GList      *models;
	GError     *error;
} Done;

static gboolean
on_timeout (gpointer user_data)
{
	Done *done = user_data;

	done->timed_out = TRUE;
	done->done = TRUE;
	return G_SOURCE_REMOVE;
}

static void
on_chat (GObject *source, GAsyncResult *result, gpointer user_data)
{
	Done *done = user_data;

	done->response = ai_provider_chat_finish (AI_PROVIDER (source), result, &done->error);
	done->done = TRUE;
}

static void
on_stream (GObject *source, GAsyncResult *result, gpointer user_data)
{
	Done *done = user_data;

	done->response = ai_streamable_chat_stream_finish (AI_STREAMABLE (source),
	                                                   result, &done->error);
	done->done = TRUE;
}

static void
on_models (GObject *source, GAsyncResult *result, gpointer user_data)
{
	Done *done = user_data;

	done->models = ai_provider_list_models_finish (AI_PROVIDER (source),
	                                               result, &done->error);
	done->done = TRUE;
}

static gboolean
cancel_soon (gpointer user_data)
{
	g_cancellable_cancel (user_data);
	return G_SOURCE_REMOVE;
}

static void
pump (Done *done)
{
	guint id = g_timeout_add_seconds (5, on_timeout, done);

	while (!done->done)
		g_main_context_iteration (NULL, TRUE);
	if (!done->timed_out)
		g_source_remove (id);
}

static AiClient *
make_client (const Prov *prov, const gchar *base, guint64 limit)
{
	g_autoptr(AiConfig) config = ai_config_new ();
	AiClient *client;

	ai_config_set_base_url (config, prov->type, base);
	ai_config_set_api_key (config, prov->type, "test-key");
	ai_config_set_max_retries (config, 0);
	client = g_object_new (prov->get_type (), "config", config, NULL);
	ai_client_set_max_response_bytes (client, limit);
	return client;
}

static void
assert_too_large (const GError *error)
{
	g_assert_error (error, AI_ERROR, AI_ERROR_RESPONSE_TOO_LARGE);
	g_assert_nonnull (strstr (error->message, "max-response-bytes"));
}

static void
run_case (const Case *c)
{
	BServer *bs = bserver_new ();
	g_autoptr(AiClient) client = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user ("hello");
	GList messages = { message, NULL, NULL };
	Done done = { FALSE, FALSE, NULL, NULL, NULL };
	const gchar *payload = c->prov->ok;
	gsize payload_len = strlen (payload);
	guint64 limit = payload_len;
	gboolean stream = FALSE;
	gboolean models = FALSE;
	gboolean sync = FALSE;

	switch (c->kind)
	{
	case CASE_AT_LIMIT:
	case CASE_CHUNKED:
	case CASE_ORDINARY:
	case CASE_SYNC_ORDINARY:
		limit = payload_len;
		break;
	case CASE_ONE_OVER:
	case CASE_CHUNKED_OVER:
	case CASE_SYNC_OVER:
		limit = payload_len - 1;
		break;
	case CASE_GZIP_OVER:
		payload = NULL;
		break;
	case CASE_ENDLESS:
	case CASE_REDIRECT:
	case CASE_AUTH_LARGE:
	case CASE_CANCEL:
		limit = 64;
		break;
	case CASE_AUTH_SMALL:
	case CASE_ORDINARY_ERROR:
	case CASE_LONG_ERROR:
		limit = 64 * 1024;
		break;
	case CASE_LIMIT_MOST:
		limit = G_MAXUINT64;
		break;
	case CASE_LIMIT_NONE:
		limit = 0;
		break;
	case CASE_STREAM_OK:
		payload = c->prov->sse;
		payload_len = strlen (payload);
		limit = payload_len;
		stream = TRUE;
		break;
	case CASE_STREAM_OVER:
		payload = c->prov->sse;
		payload_len = strlen (payload);
		limit = 16;
		stream = TRUE;
		break;
	case CASE_MODELS_OK:
		payload = c->prov->models;
		payload_len = strlen (payload);
		limit = payload_len;
		models = TRUE;
		break;
	case CASE_MODELS_OVER:
		payload = c->prov->models;
		payload_len = strlen (payload);
		limit = payload_len - 1;
		models = TRUE;
		break;
	}

	if (c->kind == CASE_SYNC_ORDINARY || c->kind == CASE_SYNC_OVER)
		sync = TRUE;

	g_mutex_lock (&bs->lock);
	bs->delay_ms = (c->kind == CASE_CANCEL) ? 2000 : 0;
	if (c->kind == CASE_REDIRECT)
	{
		bs->status = SOUP_STATUS_FOUND;
		bs->location = g_strdup ("http://127.0.0.1:9/next?key=supersecretquery");
		bs->mode = REPLY_ENDLESS;
		bs->prefix = g_strdup ("zzzz");
	}
	else if (c->kind == CASE_AUTH_LARGE)
	{
		bs->status = SOUP_STATUS_UNAUTHORIZED;
		bs->mode = REPLY_ENDLESS;
		bs->prefix = g_strdup ("{\"error\":{\"message\":\"token has expired\"}}");
	}
	else if (c->kind == CASE_ENDLESS)
	{
		bs->status = SOUP_STATUS_OK;
		bs->mode = REPLY_ENDLESS;
		bs->prefix = g_strdup ("xxxxxxxx");
	}
	else if (c->kind == CASE_AUTH_SMALL)
	{
		const gchar *auth = "{\"error\":{\"message\":\"token has expired\"}}";

		g_mutex_unlock (&bs->lock);
		bserver_set (bs, SOUP_STATUS_UNAUTHORIZED, "application/json",
		             (const guint8 *) auth, strlen (auth), REPLY_BYTES);
		g_mutex_lock (&bs->lock);
	}
	else if (c->kind == CASE_ORDINARY_ERROR)
	{
		const gchar *err = "{\"error\":{\"message\":\"nope\"}}";

		g_mutex_unlock (&bs->lock);
		bserver_set (bs, 400, "application/json",
		             (const guint8 *) err, strlen (err), REPLY_BYTES);
		g_mutex_lock (&bs->lock);
	}
	else if (c->kind == CASE_LONG_ERROR)
	{
		/* The message stands behind some kilobytes of details. */
		g_autofree gchar *details = g_strnfill (6000, 'd');
		g_autofree gchar *err = g_strdup_printf (
			"{\"error\":{\"details\":\"%s\",\"message\":\"slow down\"}}",
			details);

		g_mutex_unlock (&bs->lock);
		bserver_set (bs, 429, "application/json",
		             (const guint8 *) err, strlen (err), REPLY_BYTES);
		g_mutex_lock (&bs->lock);
	}
	else if (c->kind == CASE_GZIP_OVER)
	{
		gsize raw_len = 4000;
		g_autofree guint8 *raw = g_malloc (raw_len);
		gsize gz_len = 0;
		g_autofree guint8 *gz = NULL;

		memset (raw, 'x', raw_len);
		gz = gzip_of (raw, raw_len, &gz_len);
		g_assert_cmpuint (gz_len, <, 100);
		g_mutex_unlock (&bs->lock);
		bserver_set (bs, SOUP_STATUS_OK, "application/json", gz, gz_len, REPLY_BYTES);
		g_mutex_lock (&bs->lock);
		g_free (bs->encoding);
		bs->encoding = g_strdup ("gzip");
		limit = 100;
	}
	else if (c->kind == CASE_CHUNKED || c->kind == CASE_CHUNKED_OVER)
	{
		g_mutex_unlock (&bs->lock);
		bserver_set (bs, SOUP_STATUS_OK,
		             stream ? c->prov->sse_type : "application/json",
		             (const guint8 *) payload, payload_len, REPLY_CHUNKED);
		g_mutex_lock (&bs->lock);
	}
	else if (c->kind != CASE_CANCEL)
	{
		ReplyMode mode = REPLY_BYTES;
		const gchar *type = "application/json";

		if (stream)
			type = c->prov->sse_type;
		g_mutex_unlock (&bs->lock);
		bserver_set (bs, SOUP_STATUS_OK, type,
		             (const guint8 *) payload, payload_len, mode);
		g_mutex_lock (&bs->lock);
	}
	else
	{
		g_mutex_unlock (&bs->lock);
		bserver_set (bs, SOUP_STATUS_OK, "application/json",
		             (const guint8 *) c->prov->ok, strlen (c->prov->ok),
		             REPLY_BYTES);
		g_mutex_lock (&bs->lock);
	}
	g_mutex_unlock (&bs->lock);

	client = make_client (c->prov, bs->base_url, limit);

	if (sync)
	{
		done.response = ai_client_chat_sync (client, &messages, NULL, &done.error);
	}
	else if (models)
	{
		ai_provider_list_models_async (AI_PROVIDER (client), NULL, on_models, &done);
		pump (&done);
	}
	else if (stream)
	{
		ai_streamable_chat_stream_async (AI_STREAMABLE (client), &messages,
		                                 NULL, 64, NULL, NULL, on_stream, &done);
		pump (&done);
	}
	else if (c->kind == CASE_CANCEL)
	{
		g_autoptr(GCancellable) cancel = g_cancellable_new ();
		gint64 started = g_get_monotonic_time ();

		ai_provider_chat_async (AI_PROVIDER (client), &messages, NULL, 64,
		                        NULL, cancel, on_chat, &done);
		g_timeout_add (50, cancel_soon, cancel);
		pump (&done);
		/*
		 * The server holds the answer for 2s.  Cancel has to win
		 * before that answer is written, not after it arrives.
		 */
		g_assert_cmpint (g_get_monotonic_time () - started, <,
		                 (gint64) 800 * 1000);
		g_assert_false (done.timed_out);
		g_assert_null (done.response);
		g_assert_error (done.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
		g_clear_error (&done.error);
		bserver_free (bs);
		return;
	}
	else
	{
		ai_provider_chat_async (AI_PROVIDER (client), &messages, NULL, 64,
		                        NULL, NULL, on_chat, &done);
		pump (&done);
	}

	g_assert_false (done.timed_out);

	switch (c->kind)
	{
	case CASE_AT_LIMIT:
	case CASE_CHUNKED:
	case CASE_ORDINARY:
	case CASE_SYNC_ORDINARY:
	case CASE_STREAM_OK:
	case CASE_LIMIT_MOST:
	case CASE_LIMIT_NONE:
		g_assert_no_error (done.error);
		g_assert_nonnull (done.response);
		{
			g_autofree gchar *text = ai_response_get_text (done.response);

			g_assert_nonnull (text);
			if (stream)
				g_assert_nonnull (strstr (text, "streaming"));
			else
				g_assert_cmpstr (text, ==, "the reply");
		}
		break;
	case CASE_ONE_OVER:
	case CASE_CHUNKED_OVER:
	case CASE_GZIP_OVER:
	case CASE_ENDLESS:
	case CASE_STREAM_OVER:
	case CASE_MODELS_OVER:
	case CASE_SYNC_OVER:
		g_assert_null (done.response);
		g_assert_null (done.models);
		assert_too_large (done.error);
		break;
	case CASE_REDIRECT:
		g_assert_null (done.response);
		g_assert_error (done.error, AI_ERROR, AI_ERROR_NETWORK_ERROR);
		g_assert_nonnull (strstr (done.error->message, "HTTP 302"));
		g_assert_nonnull (strstr (done.error->message, "Redirect refused"));
		g_assert_null (strstr (done.error->message, "supersecretquery"));
		g_assert_cmpint (done.error->code, !=, AI_ERROR_RESPONSE_TOO_LARGE);
		break;
	case CASE_AUTH_LARGE:
		g_assert_null (done.response);
		g_assert_error (done.error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
		g_assert_nonnull (strstr (done.error->message, "Authentication failed (HTTP 401)"));
		g_assert_nonnull (strstr (done.error->message, "token has expired"));
		g_assert_cmpint (done.error->code, !=, AI_ERROR_RESPONSE_TOO_LARGE);
		break;
	case CASE_AUTH_SMALL:
		g_assert_null (done.response);
		g_assert_error (done.error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
		g_assert_cmpstr (done.error->message, ==,
		                 "Authentication failed (HTTP 401): token has expired");
		break;
	case CASE_ORDINARY_ERROR:
		g_assert_null (done.response);
		g_assert_error (done.error, AI_ERROR, AI_ERROR_NETWORK_ERROR);
		g_assert_nonnull (strstr (done.error->message, "HTTP 400"));
		g_assert_nonnull (strstr (done.error->message, "nope"));
		break;
	case CASE_LONG_ERROR:
		g_assert_null (done.response);
		g_assert_error (done.error, AI_ERROR, AI_ERROR_RATE_LIMITED);
		g_assert_cmpstr (done.error->message, ==,
		                 "Rate limited (HTTP 429): slow down");
		break;
	case CASE_MODELS_OK:
		g_assert_no_error (done.error);
		g_assert_nonnull (done.models);
		g_assert_cmpstr (done.models->data, ==, c->prov->model_id);
		break;
	case CASE_CANCEL:
		break;
	}

	g_clear_object (&done.response);
	g_list_free_full (done.models, g_free);
	g_clear_error (&done.error);
	bserver_free (bs);
}

static void
test_case (gconstpointer data)
{
	run_case (data);
}

static void
test_property_default (void)
{
	g_autoptr(AiOpenAIClient) client = ai_openai_client_new ();
	guint64 got = 0;

	g_assert_cmpuint (ai_client_get_max_response_bytes (AI_CLIENT (client)), ==,
	                  (guint64) 64 * 1024 * 1024);
	g_object_get (client, "max-response-bytes", &got, NULL);
	g_assert_cmpuint (got, ==, (guint64) 64 * 1024 * 1024);
	ai_client_set_max_response_bytes (AI_CLIENT (client), 0);
	g_assert_cmpuint (ai_client_get_max_response_bytes (AI_CLIENT (client)), ==, 0);
}

int
main (int argc, char *argv[])
{
	guint i;
	static const CaseKind kinds[] = {
		CASE_AT_LIMIT, CASE_ONE_OVER, CASE_GZIP_OVER, CASE_ENDLESS,
		CASE_CHUNKED, CASE_CHUNKED_OVER, CASE_REDIRECT, CASE_AUTH_LARGE,
		CASE_AUTH_SMALL, CASE_ORDINARY, CASE_ORDINARY_ERROR, CASE_CANCEL,
		CASE_STREAM_OK, CASE_STREAM_OVER, CASE_MODELS_OK, CASE_MODELS_OVER,
		CASE_SYNC_ORDINARY, CASE_SYNC_OVER, CASE_LIMIT_MOST,
		CASE_LIMIT_NONE, CASE_LONG_ERROR
	};
	static const gchar *kind_names[] = {
		"at-limit", "one-over", "gzip-over", "endless",
		"chunked", "chunked-over", "redirect", "auth-large",
		"auth-small", "ordinary", "ordinary-error", "cancel",
		"stream-ok", "stream-over", "models-ok", "models-over",
		"sync-ordinary", "sync-over", "limit-most",
		"limit-none", "long-error"
	};

	g_test_init (&argc, &argv, NULL);
	g_test_add_func ("/ai-glib/http-body/property", test_property_default);

	for (i = 0; i < G_N_ELEMENTS (providers); i++)
	{
		guint k;

		for (k = 0; k < G_N_ELEMENTS (kinds); k++)
		{
			Case *c = g_new0 (Case, 1);
			gchar *path;

			c->prov = &providers[i];
			c->kind = kinds[k];
			path = g_strdup_printf ("/ai-glib/http-body/%s/%s",
			                        providers[i].name, kind_names[k]);
			g_test_add_data_func_full (path, c, test_case, g_free);
			g_free (path);
		}
	}

	return g_test_run ();
}
