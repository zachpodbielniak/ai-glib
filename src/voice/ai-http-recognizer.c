/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-http-recognizer.h"
#include "voice/ai-speech-service-private.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"
#include <string.h>

/**
 * SECTION:ai-http-recognizer
 * @title: AiHttpRecognizer
 * @short_description: Speech to text by uploading each utterance
 *
 * Speaks OpenAI's transcription request, which whisper.cpp's server and most
 * self-hosted ones answer too.  The utterance is sent whole once the caller
 * stops, so words arrive a little later than from a streaming recognizer;
 * #AiHttpRecognizer:partial-interval-ms sends what there is along the way.
 */
#define BYTES_PER_MS 32				   /* 16 kHz, 16-bit mono */
#define UTTERANCE_BYTES (300 * 1000 * BYTES_PER_MS) /* five minutes */
#define REPLY_BYTES (1024 * 1024)

struct _AiHttpRecognizer {
	GObject parent_instance;
	gchar *url, *api_key, *model, *language, *prompt;
	SoupSession *http;
	GHashTable *utterances;
	guint timeout_ms, partial_ms;
};
typedef struct {
	GByteArray *pcm;
	GCancellable *cancel;		  /* the utterance's own request */
	GCancellable *partial_cancel; /* the one partial in flight */
	guint sent;					  /* bytes the last partial covered */
	gboolean ended;
} Utterance;
/* One upload.  It holds the recognizer; the utterance may be gone when it
 * comes back, which its cancellable says. */
typedef struct {
	AiHttpRecognizer *self;
	SoupMessage *message;
	GCancellable *cancel;
	GSource *deadline;
	gchar *speaker;
	gboolean final, timed_out;
} Upload;
enum {
	PROP_0,
	PROP_URL,
	PROP_API_KEY,
	PROP_MODEL,
	PROP_LANGUAGE,
	PROP_PROMPT,
	PROP_TIMEOUT,
	PROP_PARTIAL_INTERVAL
};
static void
recognizer_iface(AiSpeechRecognizerInterface *iface);
G_DEFINE_TYPE_WITH_CODE(AiHttpRecognizer, ai_http_recognizer, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_RECOGNIZER,
											  recognizer_iface))

static void
utterance_free(gpointer data)
{
	Utterance *u = data;
	if (u->cancel != NULL)
		g_cancellable_cancel(u->cancel);
	if (u->partial_cancel != NULL)
		g_cancellable_cancel(u->partial_cancel);
	g_clear_object(&u->cancel);
	g_clear_object(&u->partial_cancel);
	g_byte_array_unref(u->pcm);
	g_free(u);
}
static void
upload_free(Upload *up)
{
	if (up->deadline != NULL) {
		g_source_destroy(up->deadline);
		g_source_unref(up->deadline);
	}
	g_object_unref(up->message);
	g_object_unref(up->cancel);
	g_object_unref(up->self);
	g_free(up->speaker);
	g_free(up);
}
static gboolean
upload_expired(gpointer data)
{
	Upload *up = data;
	g_clear_pointer(&up->deadline, g_source_unref);
	up->timed_out = TRUE;
	g_cancellable_cancel(up->cancel);
	return G_SOURCE_REMOVE;
}
static void
put16(GByteArray *b, guint v)
{
	guint8 raw[2] = {v & 255, (v >> 8) & 255};
	g_byte_array_append(b, raw, 2);
}
static void
put32(GByteArray *b, guint32 v)
{
	put16(b, v & 0xffff);
	put16(b, v >> 16);
}
static GBytes *
wav_from(const guint8 *pcm, guint size)
{
	GByteArray *b = g_byte_array_sized_new(size + 44);
	g_byte_array_append(b, (const guint8 *)"RIFF", 4);
	put32(b, size + 36);
	g_byte_array_append(b, (const guint8 *)"WAVEfmt ", 8);
	put32(b, 16);
	put16(b, 1);		 /* PCM */
	put16(b, 1);		 /* mono */
	put32(b, 16000);	 /* samples a second */
	put32(b, 16000 * 2); /* bytes a second */
	put16(b, 2);		 /* bytes a sample */
	put16(b, 16);		 /* bits a sample */
	g_byte_array_append(b, (const guint8 *)"data", 4);
	put32(b, size);
	g_byte_array_append(b, pcm, size);
	return g_byte_array_free_to_bytes(b);
}
/* The words in a reply, or NULL with @error set. */
static gchar *
read_reply(Upload *up, GBytes *bytes, GError **error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	guint status = soup_message_get_status(up->message);
	gsize n;
	const gchar *raw = g_bytes_get_data(bytes, &n);
	JsonObject *object;
	const gchar *text = NULL;
	if (!SOUP_STATUS_IS_SUCCESSFUL(status)) {
		g_propagate_error(error,
						  ai_speech_http_error("STT", status, raw, n, up->self->api_key));
		return NULL;
	}
	if (n > 0 && n <= REPLY_BYTES && json_parser_load_from_data(parser, raw, (gssize)n, NULL) &&
		(object = ai_json_root_object(parser)) != NULL)
		text = ai_json_get_string(object, "text", NULL);
	if (text == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
							"STT sent no transcript");
		return NULL;
	}
	return g_strstrip(g_utf8_make_valid(text, -1));
}
static void
uploaded(GObject *source, GAsyncResult *result, gpointer data)
{
	Upload *up = data;
	AiHttpRecognizer *self = up->self;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes =
		soup_session_send_and_read_finish(SOUP_SESSION(source), result, &error);
	g_autofree gchar *text = NULL;
	Utterance *u = g_hash_table_lookup(self->utterances, up->speaker);
	/* The same speaker may be on their next utterance by now. */
	gboolean ours =
		u != NULL && (up->final ? u->cancel == up->cancel : u->partial_cancel == up->cancel);
	if (!up->final && ours)
		g_clear_object(&u->partial_cancel);
	if (!ours || (g_cancellable_is_cancelled(up->cancel) && !up->timed_out)) {
		upload_free(up);
		return;
	}
	if (up->timed_out) {
		g_clear_error(&error);
		error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
									"STT timed out waiting for the transcript");
	} else if (bytes != NULL)
		text = read_reply(up, bytes, &error);
	if (!up->final) {
		/* A partial is a courtesy: the utterance itself says what is wrong. */
		if (error != NULL)
			g_debug("voice: no partial transcript: %s", error->message);
		else if (*text != '\0')
			g_signal_emit_by_name(self, "transcript", up->speaker, text, FALSE);
		upload_free(up);
		return;
	}
	g_hash_table_remove(self->utterances, up->speaker);
	if (error != NULL)
		g_signal_emit_by_name(self, "error", up->speaker, error);
	else
		g_signal_emit_by_name(self, "transcript", up->speaker, text, TRUE);
	upload_free(up);
}
static void
add_field(SoupMultipart *form, const gchar *name, const gchar *value)
{
	if (value != NULL && *value != '\0')
		soup_multipart_append_form_string(form, name, value);
}
static void
upload(AiHttpRecognizer *self, const gchar *speaker, Utterance *u, gboolean final)
{
	g_autoptr(SoupMultipart) form = soup_multipart_new("multipart/form-data");
	g_autoptr(GBytes) wav = wav_from(u->pcm->data, u->pcm->len);
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(SoupMessage) message =
		ai_speech_message_new("POST", self->url, self->api_key, "STT", &error);
	Upload *up;
	if (message == NULL) {
		if (final) {
			g_autofree gchar *name = g_strdup(speaker);
			g_hash_table_remove(self->utterances, name);
			g_signal_emit_by_name(self, "error", name, error);
		}
		return;
	}
	add_field(form, "model", self->model);
	add_field(form, "language", self->language);
	add_field(form, "prompt", self->prompt);
	add_field(form, "response_format", "json");
	/* Last: xAI reads the fields before the file, and ignores later ones. */
	soup_multipart_append_form_file(form, "file", "speech.wav", "audio/wav", wav);
	soup_multipart_to_message(form, soup_message_get_request_headers(message), &body);
	/* No type: the form has just set one, with its boundary in it. */
	soup_message_set_request_body_from_bytes(message, NULL, body);
	up = g_new0(Upload, 1);
	up->self = g_object_ref(self);
	up->message = g_object_ref(message);
	up->cancel = g_cancellable_new();
	up->speaker = g_strdup(speaker);
	up->final = final;
	g_set_object(final ? &u->cancel : &u->partial_cancel, up->cancel);
	up->deadline = g_timeout_source_new(self->timeout_ms);
	g_source_set_callback(up->deadline, upload_expired, up, NULL);
	g_source_attach(up->deadline, g_main_context_get_thread_default());
	soup_session_send_and_read_async(self->http, message, G_PRIORITY_DEFAULT, up->cancel,
									 uploaded, up);
}

static gboolean
begin(AiSpeechRecognizer *recognizer, const gchar *speaker, GError **error)
{
	AiHttpRecognizer *self = AI_HTTP_RECOGNIZER(recognizer);
	g_autoptr(SoupMessage) probe = NULL;
	Utterance *u;
	if (speaker == NULL || *speaker == '\0' ||
		g_hash_table_contains(self->utterances, speaker)) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING,
							"STT stream already active or invalid id");
		return FALSE;
	}
	/* Refuse a bad URL or key now, not after the caller has said it all. */
	probe = ai_speech_message_new("POST", self->url, self->api_key, "STT", error);
	if (probe == NULL)
		return FALSE;
	u = g_new0(Utterance, 1);
	u->pcm = g_byte_array_new();
	g_hash_table_insert(self->utterances, g_strdup(speaker), u);
	return TRUE;
}
static gboolean
feed(AiSpeechRecognizer *recognizer, const gchar *speaker, GBytes *pcm, GError **error)
{
	AiHttpRecognizer *self = AI_HTTP_RECOGNIZER(recognizer);
	Utterance *u = g_hash_table_lookup(self->utterances, speaker);
	gsize n;
	const guint8 *raw = g_bytes_get_data(pcm, &n);
	if (u == NULL || u->ended || n % 2 != 0 || n > UTTERANCE_BYTES - u->pcm->len) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
							"Invalid PCM, closed STT stream, or an utterance too long");
		return FALSE;
	}
	g_byte_array_append(u->pcm, raw, n);
	if (self->partial_ms > 0 && u->partial_cancel == NULL &&
		u->pcm->len - u->sent >= self->partial_ms * BYTES_PER_MS) {
		u->sent = u->pcm->len;
		upload(self, speaker, u, FALSE);
	}
	return TRUE;
}
static void
end(AiSpeechRecognizer *recognizer, const gchar *speaker)
{
	AiHttpRecognizer *self = AI_HTTP_RECOGNIZER(recognizer);
	Utterance *u = g_hash_table_lookup(self->utterances, speaker);
	if (u == NULL || u->ended)
		return;
	u->ended = TRUE;
	/* The server may take one request at a time; do not queue behind it. */
	if (u->partial_cancel != NULL) {
		g_cancellable_cancel(u->partial_cancel);
		g_clear_object(&u->partial_cancel);
	}
	upload(self, speaker, u, TRUE);
}
static void
cancel(AiSpeechRecognizer *recognizer, const gchar *speaker)
{
	g_hash_table_remove(AI_HTTP_RECOGNIZER(recognizer)->utterances, speaker);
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
	AiHttpRecognizer *self = AI_HTTP_RECOGNIZER(object);
	switch (id) {
	case PROP_URL:
		g_value_set_string(value, self->url);
		break;
	case PROP_MODEL:
		g_value_set_string(value, self->model);
		break;
	case PROP_LANGUAGE:
		g_value_set_string(value, self->language);
		break;
	case PROP_PROMPT:
		g_value_set_string(value, self->prompt);
		break;
	case PROP_TIMEOUT:
		g_value_set_uint(value, self->timeout_ms);
		break;
	case PROP_PARTIAL_INTERVAL:
		g_value_set_uint(value, self->partial_ms);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}
static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiHttpRecognizer *self = AI_HTTP_RECOGNIZER(object);
	switch (id) {
	case PROP_URL:
		self->url = g_value_dup_string(value);
		break;
	case PROP_API_KEY:
		g_free(self->api_key);
		self->api_key = ai_speech_dup_key(g_value_get_string(value));
		break;
	case PROP_MODEL:
		g_free(self->model);
		self->model = g_value_dup_string(value);
		break;
	case PROP_LANGUAGE:
		g_free(self->language);
		self->language = g_value_dup_string(value);
		break;
	case PROP_PROMPT:
		g_free(self->prompt);
		self->prompt = g_value_dup_string(value);
		break;
	case PROP_TIMEOUT:
		self->timeout_ms = g_value_get_uint(value);
		break;
	case PROP_PARTIAL_INTERVAL:
		self->partial_ms = g_value_get_uint(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}
static void
dispose(GObject *object)
{
	AiHttpRecognizer *self = AI_HTTP_RECOGNIZER(object);
	g_hash_table_remove_all(self->utterances);
	g_clear_object(&self->http);
	G_OBJECT_CLASS(ai_http_recognizer_parent_class)->dispose(object);
}
static void
finalize(GObject *object)
{
	AiHttpRecognizer *self = AI_HTTP_RECOGNIZER(object);
	g_hash_table_unref(self->utterances);
	g_free(self->url);
	g_free(self->api_key);
	g_free(self->model);
	g_free(self->language);
	g_free(self->prompt);
	G_OBJECT_CLASS(ai_http_recognizer_parent_class)->finalize(object);
}
static void
ai_http_recognizer_class_init(AiHttpRecognizerClass *klass)
{
	GObjectClass *oc = G_OBJECT_CLASS(klass);
	oc->dispose = dispose;
	oc->finalize = finalize;
	oc->get_property = get_property;
	oc->set_property = set_property;
	g_object_class_install_property(
		oc, PROP_URL,
		g_param_spec_string("url", "URL", "Transcription endpoint", NULL,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
								G_PARAM_STATIC_STRINGS));
	/**
	 * AiHttpRecognizer:api-key:
	 *
	 * Sent as a bearer token.  It can be set and not read back, and is taken
	 * out of any error the service words around it.
	 */
	g_object_class_install_property(
		oc, PROP_API_KEY,
		g_param_spec_string("api-key", "API key", "Bearer token for the endpoint", NULL,
							G_PARAM_WRITABLE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_MODEL,
		g_param_spec_string("model", "Model", "Model to transcribe with", NULL,
							G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_LANGUAGE,
		g_param_spec_string("language", "Language",
							"Language being spoken; unset lets the service decide", NULL,
							G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_PROMPT,
		g_param_spec_string("prompt", "Prompt", "Names and words to expect", NULL,
							G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_TIMEOUT,
		g_param_spec_uint("timeout-ms", "Timeout", "Longest wait for a transcript", 1, 300000,
						  30000, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	/**
	 * AiHttpRecognizer:partial-interval-ms:
	 *
	 * Also transcribe what has been said so far each time this much more has
	 * been, one request at a time; 0 only transcribes whole utterances.  An
	 * interruption is confirmed by words, so without partials the caller has
	 * to finish a sentence to stop a reply.  Each one is another request for
	 * the same audio: fine for a server of your own, billed by a paid one.
	 */
	g_object_class_install_property(
		oc, PROP_PARTIAL_INTERVAL,
		g_param_spec_uint("partial-interval-ms", "Partial interval",
						  "Milliseconds of speech between partial transcripts; 0: none", 0,
						  60000, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
}
static void
ai_http_recognizer_init(AiHttpRecognizer *self)
{
	self->timeout_ms = 30000;
	self->http = ai_http_session_new();
	self->utterances =
		g_hash_table_new_full(g_str_hash, g_str_equal, g_free, utterance_free);
}
/**
 * ai_http_recognizer_new:
 * @url: transcription endpoint, such as
 *   "http://127.0.0.1:8080/v1/audio/transcriptions"
 *
 * Returns: (transfer full): a recognizer that uploads each utterance
 */
AiHttpRecognizer *
ai_http_recognizer_new(const gchar *url)
{
	return g_object_new(AI_TYPE_HTTP_RECOGNIZER, "url", url, NULL);
}
