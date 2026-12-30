/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-websocket-recognizer.h"
#include "core/ai-json-util.h"
#include <libsoup/soup.h>
#include "core/ai-http-redirect-private.h"
#include "voice/ai-speech-service-private.h"
#include <string.h>

/* One independently cancellable connection per utterance/participant. */
typedef struct {
	grefcount refs;
	GWeakRef owner;
	gchar *speaker;
	GCancellable *cancel;
	GSource *deadline;
	SoupWebsocketConnection *ws;
	SoupMessage *message; /* the handshake */
	GQueue queued;
	gsize queued_bytes;
	GString *committed; /* finals the server sent before EOS */
	GString *locked;	/* xAI: settled words of an utterance still going on */
	GByteArray *pending; /* audio short of one frame-ms message; NULL: as fed */
	gsize frame_bytes;
	gboolean ready, ended, active;
} Recognition;

struct _AiWebsocketRecognizer {
	GObject parent_instance;
	gchar *url;
	SoupSession *http;
	GHashTable *streams;
	guint timeout_ms;
	guint frame_ms;
	AiSpeechProtocol protocol;
	gchar *api_key, *language;
};
enum {
	PROP_0,
	PROP_URL,
	PROP_TIMEOUT,
	PROP_FRAME,
	PROP_PROTOCOL,
	PROP_API_KEY,
	PROP_LANGUAGE
};
static void
recognizer_iface(AiSpeechRecognizerInterface *iface);
G_DEFINE_TYPE_WITH_CODE(AiWebsocketRecognizer, ai_websocket_recognizer, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_RECOGNIZER,
											  recognizer_iface))

static void
recognition_unref(Recognition *r)
{
	if (!g_ref_count_dec(&r->refs))
		return;
	g_weak_ref_clear(&r->owner);
	g_clear_object(&r->cancel);
	g_clear_object(&r->ws);
	g_clear_object(&r->message);
	g_queue_clear_full(&r->queued, (GDestroyNotify)g_bytes_unref);
	if (r->committed != NULL)
		g_string_free(r->committed, TRUE);
	if (r->locked != NULL)
		g_string_free(r->locked, TRUE);
	if (r->pending != NULL)
		g_byte_array_unref(r->pending);
	g_free(r->speaker);
	g_free(r);
}

static void
recognition_stop(gpointer data)
{
	Recognition *r = data;
	r->active = FALSE;
	if (r->deadline != NULL) {
		g_source_destroy(r->deadline);
		g_clear_pointer(&r->deadline, g_source_unref);
	}
	g_cancellable_cancel(r->cancel);
	if (r->ws != NULL) {
		g_signal_handlers_disconnect_by_data(r->ws, r);
		if (soup_websocket_connection_get_state(r->ws) == SOUP_WEBSOCKET_STATE_OPEN)
			soup_websocket_connection_close(r->ws, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
	}
	recognition_unref(r);
}

static void
recognition_error(Recognition *r, const GError *error)
{
	g_autoptr(AiWebsocketRecognizer) self = g_weak_ref_get(&r->owner);
	g_autofree gchar *speaker = g_strdup(r->speaker);
	if (!r->active || self == NULL)
		return;
	g_hash_table_remove(self->streams, speaker);
	g_signal_emit_by_name(self, "error", speaker, error);
}

static gboolean
recognition_timeout(gpointer data)
{
	Recognition *r = data;
	g_autoptr(GError) error =
		g_error_new_literal(G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
							"STT timed out waiting for ready or final transcript");
	recognition_error(r, error);
	return G_SOURCE_REMOVE;
}
static void
arm_deadline(Recognition *r, guint milliseconds)
{
	if (r->deadline != NULL) {
		g_source_destroy(r->deadline);
		g_clear_pointer(&r->deadline, g_source_unref);
	}
	r->deadline = g_timeout_source_new(milliseconds);
	g_ref_count_inc(&r->refs);
	g_source_set_callback(r->deadline, recognition_timeout, r,
						  (GDestroyNotify)recognition_unref);
	g_source_attach(r->deadline, g_main_context_get_thread_default());
}
/* The one final for this utterance: everything committed early, then TEXT. */
static void
recognition_finish(Recognition *r, AiWebsocketRecognizer *self, const gchar *text)
{
	g_autofree gchar *speaker = g_strdup(r->speaker);
	g_autoptr(GString) full = g_string_new(r->committed != NULL ? r->committed->str : "");
	g_autofree gchar *tail = g_strstrip(g_strdup(text != NULL ? text : ""));
	if (full->len != 0 && *tail != '\0')
		g_string_append_c(full, ' ');
	g_string_append(full, tail);
	g_hash_table_remove(self->streams, speaker);
	g_signal_emit_by_name(self, "transcript", speaker, full->str, TRUE);
}
static void
on_closed(SoupWebsocketConnection *ws, gpointer data)
{
	Recognition *r = data;
	g_autoptr(AiWebsocketRecognizer) self = g_weak_ref_get(&r->owner);
	g_autoptr(GError) error = NULL;
	/* After EOS, a server that found no speech may send nothing and close.
	 * That is silence -- a sniff, a footstep -- not a failure to report to
	 * the caller as "could not transcribe". Before EOS it is a failure. */
	/* EOS is only sent once the server said ready: a close before ready means
	 * the words never reached it, even if the caller had finished. */
	if (self != NULL && r->active && r->ended && r->ready) {
		recognition_finish(r, self, "");
		return;
	}
	error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CONNECTION_CLOSED,
								"STT closed before a final transcript");
	recognition_error(r, error);
}

static void
on_ws_error(SoupWebsocketConnection *ws, GError *error, gpointer data)
{
	recognition_error(data, error);
}

static void
string_free(GString *string)
{
	g_string_free(string, TRUE);
}
/* Tells the server there is no more audio. */
static void
send_end(Recognition *r, AiWebsocketRecognizer *self)
{
	soup_websocket_connection_send_text(
		r->ws, self->protocol == AI_SPEECH_PROTOCOL_XAI ? "{\"type\":\"audio.done\"}" : "EOS");
}
static void
server_ready(Recognition *r, AiWebsocketRecognizer *self)
{
	GBytes *frame;
	r->ready = TRUE;
	if (r->deadline != NULL) {
		g_source_destroy(r->deadline);
		g_clear_pointer(&r->deadline, g_source_unref);
	}
	if (r->ended)
		arm_deadline(r, self->timeout_ms);
	while ((frame = g_queue_pop_head(&r->queued)) != NULL) {
		soup_websocket_connection_send_message(r->ws, SOUP_WEBSOCKET_DATA_BINARY, frame);
		g_bytes_unref(frame);
	}
	r->queued_bytes = 0;
	if (r->ended)
		send_end(r, self);
}
/* WORDS after what is already there.  When they repeat it from the start they
 * are the longer telling of the same thing, and take its place: xAI does not
 * say whether a settled piece is its own words or everything so far. */
static void
settle(GString **into, const gchar *words)
{
	if (*into == NULL)
		*into = g_string_new(NULL);
	if ((*into)->len != 0 && g_str_has_prefix(words, (*into)->str))
		g_string_truncate(*into, 0);
	if (*words != '\0' && (*into)->len != 0)
		g_string_append_c(*into, ' ');
	g_string_append(*into, words);
}
static gchar *
joined(const GString *a, const GString *b, const gchar *c)
{
	g_autoptr(GString) out = g_string_new(a != NULL ? a->str : "");
	if (b != NULL && b->len != 0) {
		if (out->len != 0)
			g_string_append_c(out, ' ');
		g_string_append(out, b->str);
	}
	if (*c != '\0') {
		if (out->len != 0)
			g_string_append_c(out, ' ');
		g_string_append(out, c);
	}
	return g_strdup(out->str);
}
/* FALSE when it is not one of xAI's messages. */
static gboolean
on_xai_message(Recognition *r, AiWebsocketRecognizer *self, JsonObject *obj,
			   const gchar *type)
{
	g_autofree gchar *words = NULL, *all = NULL;
	if (g_strcmp0(type, "transcript.created") == 0) {
		if (!r->ready)
			server_ready(r, self);
		return TRUE;
	}
	if (!g_str_has_prefix(type != NULL ? type : "", "transcript."))
		return type != NULL; /* one this version has not heard of */
	words = g_strstrip(g_strdup(ai_json_get_string(obj, "text", "")));
	if (!g_utf8_validate(words, -1, NULL))
		return FALSE;
	if (g_str_equal(type, "transcript.done")) {
		/* The whole stream's words, when it gives them; what settled along the
		 * way, when it only marks the end. */
		all = joined(r->committed, r->locked, "");
		g_clear_pointer(&r->committed, string_free);
		recognition_finish(r, self, *words != '\0' ? words : all);
		return TRUE;
	}
	if (!g_str_equal(type, "transcript.partial"))
		return TRUE;
	if (ai_json_get_boolean(obj, "speech_final", FALSE)) {
		/* An utterance, stitched: it stands for the pieces before it. */
		if (*words == '\0' && r->locked != NULL)
			settle(&r->committed, r->locked->str);
		else
			settle(&r->committed, words);
		if (r->locked != NULL)
			g_string_truncate(r->locked, 0);
		*words = '\0';
	} else if (ai_json_get_boolean(obj, "is_final", FALSE)) {
		settle(&r->locked, words);
		*words = '\0';
	} else if (r->locked != NULL && r->locked->len != 0 &&
			   g_str_has_prefix(words, r->locked->str))
		memmove(words, words + r->locked->len, strlen(words + r->locked->len) + 1);
	all = joined(r->committed, r->locked, g_strstrip(words));
	if (*all != '\0')
		g_signal_emit_by_name(self, "transcript", r->speaker, all, FALSE);
	return TRUE;
}

static void
on_message(SoupWebsocketConnection *ws, gint kind, GBytes *bytes, gpointer data)
{
	Recognition *r = data;
	g_autoptr(AiWebsocketRecognizer) self = g_weak_ref_get(&r->owner);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	JsonObject *obj;
	const gchar *type, *text;
	gsize len;
	const gchar *raw = g_bytes_get_data(bytes, &len);
	if (self == NULL || !r->active)
		return;
	if (kind != SOUP_WEBSOCKET_DATA_TEXT || len > 65536 ||
		!json_parser_load_from_data(parser, raw, len, NULL) ||
		(obj = ai_json_root_object(parser)) == NULL)
		goto malformed;
	type = ai_json_get_string(obj, "type", NULL);
	if (self->protocol == AI_SPEECH_PROTOCOL_NATIVE && g_strcmp0(type, "ready") == 0 &&
		!r->ready) {
		server_ready(r, self);
		return;
	}
	if (g_strcmp0(type, "error") == 0) {
		g_autofree gchar *detail = ai_speech_error_detail(raw, len, self->api_key);
		error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
									detail != NULL ? detail : "Speech recognition failed");
		recognition_error(r, error);
		return;
	}
	if (self->protocol == AI_SPEECH_PROTOCOL_XAI) {
		if (!on_xai_message(r, self, obj, type))
			goto malformed;
		return;
	}
	text = ai_json_get_string(obj, "text", NULL);
	if (text == NULL || !r->ready || !g_utf8_validate(text, -1, NULL))
		goto malformed;
	if (g_strcmp0(type, "partial") == 0) {
		g_signal_emit_by_name(self, "transcript", r->speaker, text, FALSE);
		return;
	}
	if (g_strcmp0(type, "final") == 0 && r->ended) {
		recognition_finish(r, self, text);
		return;
	}
	/* A server with its own endpointing may close an utterance while audio
	 * is still arriving. Those words belong to this turn: keep them, and
	 * report them as a partial so a barge-in can still be confirmed. */
	if (g_strcmp0(type, "final") == 0) {
		g_autofree gchar *piece = g_strstrip(g_strdup(text));
		if (*piece != '\0') {
			if (r->committed == NULL)
				r->committed = g_string_new(NULL);
			if (r->committed->len != 0)
				g_string_append_c(r->committed, ' ');
			g_string_append(r->committed, piece);
			g_signal_emit_by_name(self, "transcript", r->speaker, r->committed->str, FALSE);
		}
		return;
	}
malformed:
	error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
								"Invalid STT protocol message");
	recognition_error(r, error);
}

/* The handshake failed.  "The server did not accept the WebSocket handshake"
 * is what a wrong key looks like, so say which it was. */
static void
refused(Recognition *r, const GError *error)
{
	guint status = r->message != NULL ? soup_message_get_status(r->message) : 0;
	g_autoptr(GError) reason = NULL;
	if (status >= 400)
		reason = ai_speech_http_error("STT", status, NULL, 0, NULL);
	recognition_error(r, reason != NULL ? reason : error);
}

static void
on_connected(GObject *source, GAsyncResult *result, gpointer data)
{
	Recognition *r = data;
	g_autoptr(GError) error = NULL;
	r->ws = soup_session_websocket_connect_finish(SOUP_SESSION(source), result, &error);
	if (r->active && r->ws != NULL) {
		soup_websocket_connection_set_max_incoming_payload_size(r->ws, 65536);
		g_signal_connect(r->ws, "message", G_CALLBACK(on_message), r);
		g_signal_connect(r->ws, "closed", G_CALLBACK(on_closed), r);
		g_signal_connect(r->ws, "error", G_CALLBACK(on_ws_error), r);
	} else if (r->active)
		refused(r, error);
	else if (r->ws != NULL)
		soup_websocket_connection_close(r->ws, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
	recognition_unref(r);
}

/* The endpoint, with what xAI is told in the query added to whatever is
 * there already. */
static gchar *
stream_url(AiWebsocketRecognizer *self)
{
	g_autoptr(GString) url = NULL;
	if (self->protocol != AI_SPEECH_PROTOCOL_XAI || self->url == NULL)
		return g_strdup(self->url);
	url = g_string_new(self->url);
	g_string_append_c(url, strchr(self->url, '?') != NULL ? '&' : '?');
	g_string_append(url, "sample_rate=16000&encoding=pcm&interim_results=true");
	if (self->language != NULL && *self->language != '\0') {
		g_string_append(url, "&language=");
		g_string_append_uri_escaped(url, self->language, NULL, FALSE);
	}
	return g_strdup(url->str);
}

static gboolean
begin(AiSpeechRecognizer *recognizer, const gchar *speaker, GError **error)
{
	AiWebsocketRecognizer *self = AI_WEBSOCKET_RECOGNIZER(recognizer);
	g_autoptr(SoupMessage) msg = NULL;
	g_autofree gchar *url = NULL;
	guint frame_ms = self->frame_ms;
	Recognition *r;
	if (self->protocol == AI_SPEECH_PROTOCOL_OPENAI) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
							"OpenAI transcription is not a websocket; use AiHttpRecognizer");
		return FALSE;
	}
	if (speaker == NULL || speaker[0] == '\0' ||
		g_hash_table_contains(self->streams, speaker)) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING,
							"STT stream already active or invalid id");
		return FALSE;
	}
	url = stream_url(self);
	msg = ai_speech_message_new("GET", url, self->api_key, "STT", error);
	if (msg == NULL)
		return FALSE;
	r = g_new0(Recognition, 1);
	g_ref_count_init(&r->refs);
	g_weak_ref_init(&r->owner, self);
	r->speaker = g_strdup(speaker);
	r->cancel = g_cancellable_new();
	r->active = TRUE;
	r->message = g_object_ref(msg);
	if (frame_ms == 0 && self->protocol == AI_SPEECH_PROTOCOL_XAI)
		frame_ms = 100; /* what xAI asks for */
	if (frame_ms > 0) {
		r->frame_bytes = (gsize)frame_ms * 32; /* 16 kHz, 16-bit mono */
		r->pending = g_byte_array_sized_new(r->frame_bytes);
	}
	g_hash_table_insert(self->streams, g_strdup(speaker), r);
	arm_deadline(r, self->timeout_ms);
	g_ref_count_inc(&r->refs);
	soup_session_websocket_connect_async(self->http, msg, NULL, NULL, G_PRIORITY_DEFAULT,
										 r->cancel, on_connected, r);
	return TRUE;
}

static void
transmit(Recognition *r, GBytes *pcm)
{
	if (r->ready)
		soup_websocket_connection_send_message(r->ws, SOUP_WEBSOCKET_DATA_BINARY, pcm);
	else {
		g_queue_push_tail(&r->queued, g_bytes_ref(pcm));
		r->queued_bytes += g_bytes_get_size(pcm);
	}
}

static void
transmit_pending(Recognition *r, gsize at_least)
{
	while (r->pending != NULL && r->pending->len > 0 && r->pending->len >= at_least) {
		gsize n = MIN(r->pending->len, r->frame_bytes);
		g_autoptr(GBytes) chunk = g_bytes_new(r->pending->data, n);
		g_byte_array_remove_range(r->pending, 0, n);
		transmit(r, chunk);
	}
}

static gboolean
feed(AiSpeechRecognizer *recognizer, const gchar *speaker, GBytes *pcm, GError **error)
{
	AiWebsocketRecognizer *self = AI_WEBSOCKET_RECOGNIZER(recognizer);
	Recognition *r = g_hash_table_lookup(self->streams, speaker);
	gsize n = g_bytes_get_size(pcm);
	if (r == NULL || r->ended || n % 2 != 0 || n > 32000 ||
		r->queued_bytes + n > 320000) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
							"Invalid PCM, closed STT stream, or STT queue full");
		return FALSE;
	}
	if (r->pending == NULL)
		transmit(r, pcm);
	else {
		g_byte_array_append(r->pending, g_bytes_get_data(pcm, NULL), n);
		transmit_pending(r, r->frame_bytes);
	}
	return TRUE;
}

static void
end(AiSpeechRecognizer *recognizer, const gchar *speaker)
{
	Recognition *r =
		g_hash_table_lookup(AI_WEBSOCKET_RECOGNIZER(recognizer)->streams, speaker);
	if (r == NULL || r->ended)
		return;
	transmit_pending(r, 1); /* the short remainder, ahead of EOS */
	r->ended = TRUE;
	arm_deadline(r, AI_WEBSOCKET_RECOGNIZER(recognizer)->timeout_ms);
	if (r->ready)
		send_end(r, AI_WEBSOCKET_RECOGNIZER(recognizer));
}

static void
cancel(AiSpeechRecognizer *recognizer, const gchar *speaker)
{
	g_hash_table_remove(AI_WEBSOCKET_RECOGNIZER(recognizer)->streams, speaker);
}

static void
recognizer_iface(AiSpeechRecognizerInterface *iface)
{
	iface->begin = begin;
	iface->feed = feed;
	iface->end = end;
	iface->cancel = cancel;
}

static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	if (id == PROP_URL)
		g_value_set_string(value, AI_WEBSOCKET_RECOGNIZER(object)->url);
	else if (id == PROP_TIMEOUT)
		g_value_set_uint(value, AI_WEBSOCKET_RECOGNIZER(object)->timeout_ms);
	else if (id == PROP_FRAME)
		g_value_set_uint(value, AI_WEBSOCKET_RECOGNIZER(object)->frame_ms);
	else if (id == PROP_PROTOCOL)
		g_value_set_enum(value, AI_WEBSOCKET_RECOGNIZER(object)->protocol);
	else if (id == PROP_LANGUAGE)
		g_value_set_string(value, AI_WEBSOCKET_RECOGNIZER(object)->language);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	if (id == PROP_URL)
		AI_WEBSOCKET_RECOGNIZER(object)->url = g_value_dup_string(value);
	else if (id == PROP_TIMEOUT)
		AI_WEBSOCKET_RECOGNIZER(object)->timeout_ms = g_value_get_uint(value);
	else if (id == PROP_FRAME)
		AI_WEBSOCKET_RECOGNIZER(object)->frame_ms = g_value_get_uint(value);
	else if (id == PROP_PROTOCOL)
		AI_WEBSOCKET_RECOGNIZER(object)->protocol = g_value_get_enum(value);
	else if (id == PROP_API_KEY) {
		g_free(AI_WEBSOCKET_RECOGNIZER(object)->api_key);
		AI_WEBSOCKET_RECOGNIZER(object)->api_key = ai_speech_dup_key(g_value_get_string(value));
	} else if (id == PROP_LANGUAGE) {
		g_free(AI_WEBSOCKET_RECOGNIZER(object)->language);
		AI_WEBSOCKET_RECOGNIZER(object)->language = g_value_dup_string(value);
	}
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
dispose(GObject *object)
{
	AiWebsocketRecognizer *self = AI_WEBSOCKET_RECOGNIZER(object);
	g_hash_table_remove_all(self->streams);
	g_clear_object(&self->http);
	G_OBJECT_CLASS(ai_websocket_recognizer_parent_class)->dispose(object);
}

static void
finalize(GObject *object)
{
	AiWebsocketRecognizer *self = AI_WEBSOCKET_RECOGNIZER(object);
	g_hash_table_unref(self->streams);
	g_free(self->url);
	g_free(self->api_key);
	g_free(self->language);
	G_OBJECT_CLASS(ai_websocket_recognizer_parent_class)->finalize(object);
}

static void
ai_websocket_recognizer_class_init(AiWebsocketRecognizerClass *klass)
{
	GObjectClass *oc = G_OBJECT_CLASS(klass);
	oc->dispose = dispose;
	oc->finalize = finalize;
	oc->get_property = get_property;
	oc->set_property = set_property;
	g_object_class_install_property(
		oc, PROP_TIMEOUT,
		g_param_spec_uint("timeout-ms", "Timeout", "Ready/final response deadline", 1,
						  300000, 30000, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	/**
	 * AiWebsocketRecognizer:frame-ms:
	 *
	 * Send audio in messages of this many milliseconds rather than as fed; 0
	 * sends each fed buffer as its own message. A server that runs voice
	 * activity detection per message can fall behind on 10 ms messages, which
	 * the caller hears as a slow reply after a long sentence. Takes effect
	 * from the next utterance.
	 */
	g_object_class_install_property(
		oc, PROP_FRAME,
		g_param_spec_uint("frame-ms", "Frame", "Milliseconds of audio per message; 0: as fed",
						  0, 1000, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	/**
	 * AiWebsocketRecognizer:protocol:
	 *
	 * What the endpoint speaks: this library's own format or xAI's.  OpenAI's
	 * transcription is #AiHttpRecognizer.  Takes effect from the next
	 * utterance.
	 */
	g_object_class_install_property(
		oc, PROP_PROTOCOL,
		g_param_spec_enum("protocol", "Protocol", "What the endpoint speaks",
						  AI_TYPE_SPEECH_PROTOCOL, AI_SPEECH_PROTOCOL_NATIVE,
						  G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	/**
	 * AiWebsocketRecognizer:api-key:
	 *
	 * Sent as a bearer token.  It can be set and not read back, and is taken
	 * out of any error the service words around it.
	 */
	g_object_class_install_property(
		oc, PROP_API_KEY,
		g_param_spec_string("api-key", "API key", "Bearer token for the endpoint", NULL,
							G_PARAM_WRITABLE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_LANGUAGE,
		g_param_spec_string("language", "Language",
							"Language being spoken (xAI protocol); unset lets it decide", NULL,
							G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_URL,
		g_param_spec_string("url", "URL", "STT websocket endpoint", NULL,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
								G_PARAM_STATIC_STRINGS));
}

static void
ai_websocket_recognizer_init(AiWebsocketRecognizer *self)
{
	self->timeout_ms = 30000;
	self->http = ai_http_session_new();
	g_object_set(self->http, "timeout", 30, NULL);
	self->streams =
		g_hash_table_new_full(g_str_hash, g_str_equal, g_free, recognition_stop);
}

/**
 * ai_websocket_recognizer_new:
 * @url: websocket endpoint
 *
 * Returns: (transfer full): a streaming recognizer
 */
AiWebsocketRecognizer *
ai_websocket_recognizer_new(const gchar *url)
{
	g_autoptr(AiWebsocketRecognizer) self =
		g_object_new(AI_TYPE_WEBSOCKET_RECOGNIZER, "url", url, NULL);
	return g_steal_pointer(&self);
}
