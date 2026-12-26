/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-http-synthesizer.h"
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"
#include "voice/ai-speech-service-private.h"
#include <string.h>

struct _AiHttpSynthesizer {
	GObject parent_instance;
	gchar *url;
	SoupSession *http;
	gboolean busy;
	guint timeout_ms;
	AiSpeechProtocol protocol;
	gchar *api_key, *model, *voice, *language, *instructions, *format;
	guint sample_rate; /* asked for, and what raw PCM is taken to be */
	gdouble speed;
};
enum {
	PROP_0,
	PROP_URL,
	PROP_TIMEOUT,
	PROP_PROTOCOL,
	PROP_API_KEY,
	PROP_MODEL,
	PROP_VOICE,
	PROP_LANGUAGE,
	PROP_INSTRUCTIONS,
	PROP_RESPONSE_FORMAT,
	PROP_SAMPLE_RATE,
	PROP_SPEED
};
/* What the response turned out to be.  Only the native framing is known in
 * advance; the others are told apart by how they begin. */
typedef enum {
	BODY_NATIVE,
	BODY_UNKNOWN,
	BODY_PCM,
	BODY_WAV,
	BODY_WAV_DATA,
	BODY_JSON,
	BODY_REFUSED
} BodyKind;
/* A whole reply held as base64 in JSON: four minutes at 48 kHz. */
#define JSON_BYTES (32 * 1024 * 1024)
#define WAV_HEADER_BYTES 65536

typedef struct {
	SoupMessage *message;
	GInputStream *input;
	GByteArray *pending;
	guint rate;
	guint32 frame_size;
	gboolean header, length;
	BodyKind body;
	guint32 wav_left; /* of the data chunk; G_MAXUINT32: until it ends */
	gboolean sounded; /* some audio was emitted */
	GCancellable *io_cancel, *caller_cancel;
	gulong cancel_handler;
	GSource *deadline;
	gboolean timed_out;
} Synthesis;

static void
synth_iface(AiSpeechSynthesizerInterface *iface);
G_DEFINE_TYPE_WITH_CODE(AiHttpSynthesizer, ai_http_synthesizer, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_SYNTHESIZER, synth_iface))

static void
synthesis_free(gpointer data)
{
	Synthesis *s = data;
	if (s->deadline) {
		g_source_destroy(s->deadline);
		g_clear_pointer(&s->deadline, g_source_unref);
	}
	if (s->cancel_handler)
		g_cancellable_disconnect(s->caller_cancel, s->cancel_handler);
	g_clear_object(&s->caller_cancel);
	g_clear_object(&s->io_cancel);
	g_clear_object(&s->input);
	g_clear_object(&s->message);
	g_byte_array_unref(s->pending);
	g_free(s);
}

static void
complete(GTask *task, GError *error)
{
	Synthesis *s = g_task_get_task_data(task);
	AI_HTTP_SYNTHESIZER(g_task_get_source_object(task))->busy = FALSE;
	if (s->deadline) {
		g_source_destroy(s->deadline);
		g_clear_pointer(&s->deadline, g_source_unref);
	}
	if (s->timed_out) {
		g_clear_error(&error);
		error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
									"TTS stream inactivity timeout");
	}
	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
cancel_io(GCancellable *caller, gpointer data)
{
	g_cancellable_cancel(G_CANCELLABLE(data));
}
static gboolean
inactivity(gpointer data)
{
	GTask *task = data;
	Synthesis *s = g_task_get_task_data(task);
	g_clear_pointer(&s->deadline, g_source_unref);
	s->timed_out = TRUE;
	g_cancellable_cancel(s->io_cancel);
	return G_SOURCE_REMOVE;
}
static void
progress(GTask *task)
{
	Synthesis *s = g_task_get_task_data(task);
	AiHttpSynthesizer *self = g_task_get_source_object(task);
	if (s->deadline)
		g_source_set_ready_time(s->deadline,
								g_get_monotonic_time() + (gint64)self->timeout_ms * 1000);
}

/* Preserve native PCM; transport backends own filtered output conversion. */
static void
emit_pcm(GTask *task, const guint8 *data, guint len)
{
	Synthesis *s = g_task_get_task_data(task);
	g_autoptr(GBytes) pcm = g_bytes_new(data, len);
	s->sounded = TRUE;
	if (!g_cancellable_is_cancelled(s->io_cancel))
		g_signal_emit_by_name(g_task_get_source_object(task), "audio", pcm, s->rate);
}

/* 1 = sentinel, 0 = need bytes, -1 = malformed. */
static gint
parse(GTask *task)
{
	Synthesis *s = g_task_get_task_data(task);
	GByteArray *b = s->pending;
	if (!s->header) {
		guint i;
		for (i = 0; i < b->len && b->data[i] != '\n'; i++)
			;
		if (i == b->len)
			return i > 16 ? -1 : 0;
		if (i < 4 || i > 16 || memcmp(b->data, "SR=", 3) != 0)
			return -1;
		{
			guint j;
			guint64 rate = 0;
			for (j = 3; j < i; j++) {
				if (!g_ascii_isdigit(b->data[j]))
					return -1;
				rate = rate * 10 + b->data[j] - '0';
				if (rate > 192000)
					return -1;
			}
			if (rate < 8000)
				return -1;
			s->rate = rate;
		}
		g_byte_array_remove_range(b, 0, i + 1);
		s->header = TRUE;
	}
	for (;;) {
		if (!s->length) {
			if (b->len < 4)
				return 0;
			s->frame_size = ((guint32)b->data[0] << 24) | ((guint32)b->data[1] << 16) |
							((guint32)b->data[2] << 8) | b->data[3];
			g_byte_array_remove_range(b, 0, 4);
			if (s->frame_size == 0)
				return b->len == 0 ? 1 : -1;
			if (s->frame_size > 1024 * 1024 || s->frame_size % 2 != 0)
				return -1;
			s->length = TRUE;
		}
		if (b->len < s->frame_size)
			return 0;
		emit_pcm(task, b->data, s->frame_size);
		g_byte_array_remove_range(b, 0, s->frame_size);
		s->length = FALSE;
	}
}

static guint32
le32(const guint8 *p)
{
	return (guint32)p[0] | ((guint32)p[1] << 8) | ((guint32)p[2] << 16) | ((guint32)p[3] << 24);
}
/* Everything whole that is waiting, leaving an odd byte for the next read. */
static void
emit_waiting(GTask *task)
{
	Synthesis *s = g_task_get_task_data(task);
	guint n = s->pending->len;
	if (s->body == BODY_WAV_DATA && s->wav_left != G_MAXUINT32)
		n = MIN(n, s->wav_left);
	n &= ~(guint)1;
	if (n == 0)
		return;
	emit_pcm(task, s->pending->data, n);
	g_byte_array_remove_range(s->pending, 0, n);
	if (s->body == BODY_WAV_DATA && s->wav_left != G_MAXUINT32)
		s->wav_left -= n;
}
/* 1: at the samples, 0: need bytes, -1: not a WAV this can play. */
static gint
parse_wav(Synthesis *s, GError **error)
{
	GByteArray *b = s->pending;
	guint at = 12;
	gboolean format = FALSE;
	if (b->len < 12)
		return 0;
	if (memcmp(b->data + 8, "WAVE", 4) != 0)
		goto bad;
	while (at + 8 <= b->len) {
		const guint8 *chunk = b->data + at;
		guint32 size = le32(chunk + 4);
		if (memcmp(chunk, "data", 4) == 0) {
			if (!format)
				goto bad;
			/* A server that streams cannot know the length: it writes zero or
			 * the largest number there is. */
			s->wav_left = size == 0 || size >= 0x7fffff00u ? G_MAXUINT32 : size;
			g_byte_array_remove_range(b, 0, at + 8);
			return 1;
		}
		if (size > WAV_HEADER_BYTES || at + 8 + size > WAV_HEADER_BYTES)
			goto bad;
		if (memcmp(chunk, "fmt ", 4) == 0) {
			if (size < 16)
				goto bad;
			if (at + 8 + 16 > b->len)
				return 0;
			s->rate = le32(chunk + 12);
			if (chunk[10] != 1 || chunk[11] != 0 || chunk[22] != 16 || chunk[23] != 0 ||
				s->rate < 8000 || s->rate > 192000) {
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
							"TTS sent %u-bit audio on %u channels at %u Hz; it must be "
							"16-bit mono",
							chunk[22], chunk[10], s->rate);
				return -1;
			}
			format = TRUE;
		}
		at += 8 + size + (size & 1);
	}
	return 0;
bad:
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
						"TTS sent a malformed WAV");
	return -1;
}
/* {"audio": "<base64>"}: swap the document for the sound inside it. */
static gboolean
unwrap_json(GTask *task, GError **error)
{
	Synthesis *s = g_task_get_task_data(task);
	AiHttpSynthesizer *self = g_task_get_source_object(task);
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *object = NULL;
	const gchar *audio = NULL;
	g_autofree guchar *raw = NULL;
	gsize n = 0;
	if (json_parser_load_from_data(parser, (const gchar *)s->pending->data, s->pending->len,
								   NULL) &&
		(object = ai_json_root_object(parser)) != NULL)
		audio = ai_json_get_string(object, "audio", NULL);
	if (audio == NULL) {
		g_autofree gchar *detail = ai_speech_error_detail(
			(const gchar *)s->pending->data, s->pending->len, self->api_key);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "TTS sent no audio: %s",
					object != NULL && detail != NULL ? detail : "malformed JSON");
		return FALSE;
	}
	raw = g_base64_decode(audio, &n);
	g_byte_array_set_size(s->pending, 0);
	g_byte_array_append(s->pending, raw, (guint)n);
	s->body = BODY_UNKNOWN;
	return TRUE;
}
static gboolean
has_prefix(GByteArray *b, const gchar *magic)
{
	return b->len >= 4 && memcmp(b->data, magic, 4) == 0;
}
/* Takes what has arrived.  FALSE with @error set when it cannot be played;
 * *@done once there is nothing more to wait for. */
static gboolean
consume(GTask *task, gboolean eof, gboolean *done, GError **error)
{
	Synthesis *s = g_task_get_task_data(task);
	AiHttpSynthesizer *self = g_task_get_source_object(task);
	gint status;
	*done = eof;
	if (s->body == BODY_NATIVE) {
		if (eof) {
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT,
								"TTS ended without a zero sentinel");
			return FALSE;
		}
		status = parse(task);
		if (status < 0) {
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
								"Invalid TTS frame or sample rate");
			return FALSE;
		}
		*done = status > 0;
		return TRUE;
	}
	if (s->body == BODY_JSON) {
		if (s->pending->len > JSON_BYTES) {
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
								"TTS sent more audio at once than can be held");
			return FALSE;
		}
		if (!eof)
			return TRUE;
		if (!unwrap_json(task, error))
			return FALSE;
	}
	if (s->body == BODY_UNKNOWN) {
		if (s->pending->len < 4 && !eof)
			return TRUE;
		if (has_prefix(s->pending, "OggS") || has_prefix(s->pending, "fLaC") ||
			(s->pending->len >= 3 && memcmp(s->pending->data, "ID3", 3) == 0)) {
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
								"TTS sent compressed audio; set response-format to pcm or wav");
			return FALSE;
		}
		s->body = has_prefix(s->pending, "RIFF") ? BODY_WAV : BODY_PCM;
		s->rate = self->sample_rate;
	}
	if (s->body == BODY_WAV) {
		status = parse_wav(s, error);
		if (status < 0)
			return FALSE;
		if (status > 0)
			s->body = BODY_WAV_DATA;
		else if (eof) {
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT,
								"TTS ended before its audio began");
			return FALSE;
		} else
			return TRUE;
	}
	emit_waiting(task);
	if (s->body == BODY_WAV_DATA && s->wav_left < 2)
		*done = TRUE; /* anything after the samples is not sound */
	if (*done && !s->sounded) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "TTS sent no audio");
		return FALSE;
	}
	return TRUE;
}

static void
read_next(GTask *task);

static void
read_done(GObject *source, GAsyncResult *result, gpointer data)
{
	GTask *task = data;
	Synthesis *s = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes =
		g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
	gsize n;
	const guint8 *p;
	gboolean done = FALSE;
	AiHttpSynthesizer *self = g_task_get_source_object(task);
	if (bytes == NULL && s->body == BODY_REFUSED) {
		/* Its reason never came; that it refused is still known. */
		complete(task, ai_speech_http_error("TTS", soup_message_get_status(s->message), NULL, 0,
											NULL));
		return;
	}
	if (bytes == NULL) {
		complete(task, g_steal_pointer(&error));
		return;
	}
	p = g_bytes_get_data(bytes, &n);
	if (s->body == BODY_REFUSED) {
		complete(task, ai_speech_http_error("TTS", soup_message_get_status(s->message),
											(const gchar *)p, n, self->api_key));
		return;
	}
	if (n != 0) {
		progress(task);
		g_byte_array_append(s->pending, p, n);
	}
	if (!consume(task, n == 0, &done, &error) || done) {
		complete(task, g_steal_pointer(&error));
		return;
	}
	read_next(task);
}

static void
read_next(GTask *task)
{
	Synthesis *s = g_task_get_task_data(task);
	g_input_stream_read_bytes_async(s->input, 4096, G_PRIORITY_DEFAULT, s->io_cancel,
									read_done, task);
}

static void
sent(GObject *source, GAsyncResult *result, gpointer data)
{
	GTask *task = data;
	Synthesis *s = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	s->input = soup_session_send_finish(SOUP_SESSION(source), result, &error);
	if (s->input == NULL) {
		complete(task, g_steal_pointer(&error));
		return;
	}
	if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(s->message))) {
		s->body = BODY_REFUSED; /* read why, then fail with it */
	} else if (AI_HTTP_SYNTHESIZER(g_task_get_source_object(task))->protocol !=
			   AI_SPEECH_PROTOCOL_NATIVE) {
		const gchar *type = soup_message_headers_get_content_type(
			soup_message_get_response_headers(s->message), NULL);
		s->body = g_strcmp0(type, "application/json") == 0 ? BODY_JSON : BODY_UNKNOWN;
	}
	progress(task);
	read_next(task);
}

static void
add_string(JsonBuilder *builder, const gchar *name, const gchar *value)
{
	if (value == NULL || *value == '\0')
		return;
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
}
static gchar *
request_body(AiHttpSynthesizer *self, const gchar *text)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	json_builder_begin_object(builder);
	switch (self->protocol) {
	case AI_SPEECH_PROTOCOL_NATIVE:
		add_string(builder, "text", text);
		break;
	case AI_SPEECH_PROTOCOL_OPENAI:
		add_string(builder, "input", text);
		add_string(builder, "model", self->model);
		add_string(builder, "voice", self->voice);
		add_string(builder, "instructions", self->instructions);
		add_string(builder, "response_format", self->format);
		break;
	case AI_SPEECH_PROTOCOL_XAI:
		add_string(builder, "text", text);
		/* Required there, so never left out. */
		add_string(builder, "language", self->language != NULL && *self->language != '\0'
											? self->language
											: "en");
		add_string(builder, "voice_id", self->voice);
		json_builder_set_member_name(builder, "output_format");
		json_builder_begin_object(builder);
		add_string(builder, "codec", self->format);
		json_builder_set_member_name(builder, "sample_rate");
		json_builder_add_int_value(builder, self->sample_rate);
		json_builder_end_object(builder);
		break;
	}
	if (self->protocol != AI_SPEECH_PROTOCOL_NATIVE && self->speed != 1.0) {
		json_builder_set_member_name(builder, "speed");
		json_builder_add_double_value(builder, self->speed);
	}
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	return json_to_string(root, FALSE);
}

static void
synthesize(AiSpeechSynthesizer *synth, const gchar *text, GCancellable *cancel,
		   GAsyncReadyCallback callback, gpointer user_data)
{
	AiHttpSynthesizer *self = AI_HTTP_SYNTHESIZER(synth);
	GTask *task = g_task_new(self, cancel, callback, user_data);
	g_autoptr(GBytes) body = NULL;
	GError *error = NULL;
	g_autofree gchar *json = NULL;
	Synthesis *s;
	if (self->busy || text == NULL || !g_utf8_validate(text, -1, NULL)) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING,
								"Synthesizer busy or invalid text");
		g_object_unref(task);
		return;
	}
	self->busy = TRUE;
	s = g_new0(Synthesis, 1);
	s->pending = g_byte_array_new();
	s->io_cancel = g_cancellable_new();
	if (cancel) {
		s->caller_cancel = g_object_ref(cancel);
		s->cancel_handler = g_cancellable_connect(
			cancel, G_CALLBACK(cancel_io), g_object_ref(s->io_cancel), g_object_unref);
	}
	s->message = ai_speech_message_new("POST", self->url, self->api_key, "TTS", &error);
	g_task_set_task_data(task, s, synthesis_free);
	if (s->message == NULL) {
		complete(task, error);
		return;
	}
	json = request_body(self, text);
	body = g_bytes_new(json, strlen(json));
	soup_message_set_request_body_from_bytes(s->message, "application/json", body);
	s->deadline = g_timeout_source_new(self->timeout_ms);
	g_source_set_callback(s->deadline, inactivity, task, NULL);
	g_source_attach(s->deadline, g_task_get_context(task));
	soup_session_send_async(self->http, s->message, G_PRIORITY_DEFAULT, s->io_cancel,
							sent, task);
}

static gboolean
synthesize_finish(AiSpeechSynthesizer *self, GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
synth_iface(AiSpeechSynthesizerInterface *iface)
{
	iface->synthesize_async = synthesize;
	iface->synthesize_finish = synthesize_finish;
}

static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiHttpSynthesizer *self = AI_HTTP_SYNTHESIZER(object);
	switch (id) {
	case PROP_URL:
		g_value_set_string(value, self->url);
		break;
	case PROP_TIMEOUT:
		g_value_set_uint(value, self->timeout_ms);
		break;
	case PROP_PROTOCOL:
		g_value_set_enum(value, self->protocol);
		break;
	case PROP_MODEL:
		g_value_set_string(value, self->model);
		break;
	case PROP_VOICE:
		g_value_set_string(value, self->voice);
		break;
	case PROP_LANGUAGE:
		g_value_set_string(value, self->language);
		break;
	case PROP_INSTRUCTIONS:
		g_value_set_string(value, self->instructions);
		break;
	case PROP_RESPONSE_FORMAT:
		g_value_set_string(value, self->format);
		break;
	case PROP_SAMPLE_RATE:
		g_value_set_uint(value, self->sample_rate);
		break;
	case PROP_SPEED:
		g_value_set_double(value, self->speed);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
take_string(gchar **field, const GValue *value)
{
	g_free(*field);
	*field = g_value_dup_string(value);
}

static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiHttpSynthesizer *self = AI_HTTP_SYNTHESIZER(object);
	switch (id) {
	case PROP_URL:
		take_string(&self->url, value);
		break;
	case PROP_TIMEOUT:
		self->timeout_ms = g_value_get_uint(value);
		break;
	case PROP_PROTOCOL:
		self->protocol = g_value_get_enum(value);
		break;
	case PROP_API_KEY:
		g_free(self->api_key);
		self->api_key = ai_speech_dup_key(g_value_get_string(value));
		break;
	case PROP_MODEL:
		take_string(&self->model, value);
		break;
	case PROP_VOICE:
		take_string(&self->voice, value);
		break;
	case PROP_LANGUAGE:
		take_string(&self->language, value);
		break;
	case PROP_INSTRUCTIONS:
		take_string(&self->instructions, value);
		break;
	case PROP_RESPONSE_FORMAT:
		take_string(&self->format, value);
		break;
	case PROP_SAMPLE_RATE:
		self->sample_rate = g_value_get_uint(value);
		break;
	case PROP_SPEED:
		self->speed = g_value_get_double(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
finalize(GObject *object)
{
	AiHttpSynthesizer *self = AI_HTTP_SYNTHESIZER(object);
	g_clear_object(&self->http);
	g_free(self->url);
	g_free(self->api_key);
	g_free(self->model);
	g_free(self->voice);
	g_free(self->language);
	g_free(self->instructions);
	g_free(self->format);
	G_OBJECT_CLASS(ai_http_synthesizer_parent_class)->finalize(object);
}

static void
ai_http_synthesizer_class_init(AiHttpSynthesizerClass *klass)
{
	GObjectClass *oc = G_OBJECT_CLASS(klass);
	oc->finalize = finalize;
	oc->get_property = get_property;
	oc->set_property = set_property;
	g_object_class_install_property(
		oc, PROP_TIMEOUT,
		g_param_spec_uint(
			"timeout-ms", "Timeout", "Streaming inactivity timeout in milliseconds", 1,
			600000, 10000,
			G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_URL,
		g_param_spec_string("url", "URL", "Streaming TTS endpoint", NULL,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
								G_PARAM_STATIC_STRINGS));
	/**
	 * AiHttpSynthesizer:protocol:
	 *
	 * What the endpoint speaks.  With OpenAI's or xAI's the reply may be raw
	 * samples, a WAV, or either as base64 in JSON; it is played as it
	 * arrives, except from JSON.
	 */
	g_object_class_install_property(
		oc, PROP_PROTOCOL,
		g_param_spec_enum("protocol", "Protocol", "What the endpoint speaks",
						  AI_TYPE_SPEECH_PROTOCOL, AI_SPEECH_PROTOCOL_NATIVE,
						  G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	/**
	 * AiHttpSynthesizer:api-key:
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
		g_param_spec_string("model", "Model", "Model to speak with (OpenAI protocol)", NULL,
							G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_VOICE,
		g_param_spec_string("voice", "Voice", "Voice to speak with, as the service names it",
							NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_LANGUAGE,
		g_param_spec_string("language", "Language",
							"Language of the text (xAI protocol); en when unset", NULL,
							G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_INSTRUCTIONS,
		g_param_spec_string("instructions", "Instructions",
							"How to say it, for models that take that (OpenAI protocol)", NULL,
							G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	/**
	 * AiHttpSynthesizer:response-format:
	 *
	 * "pcm" or "wav".  A server that does not know "pcm" usually knows "wav",
	 * which also says its own sample rate.
	 */
	g_object_class_install_property(
		oc, PROP_RESPONSE_FORMAT,
		g_param_spec_string("response-format", "Response format", "pcm or wav", "pcm",
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
	/**
	 * AiHttpSynthesizer:sample-rate:
	 *
	 * The rate asked of xAI, and the rate raw samples are taken to be.  The
	 * wrong one is heard as a voice too fast or too slow.
	 */
	g_object_class_install_property(
		oc, PROP_SAMPLE_RATE,
		g_param_spec_uint("sample-rate", "Sample rate", "Rate of raw samples in Hz", 8000,
						  192000, 24000, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_SPEED,
		g_param_spec_double("speed", "Speed", "How fast to speak; 1 is as recorded", 0.25, 4.0,
							1.0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
}

static void
ai_http_synthesizer_init(AiHttpSynthesizer *self)
{
	/* The request-owned inactivity source is the single timeout authority. */
	self->http = ai_http_session_new();
	self->sample_rate = 24000;
	self->speed = 1.0;
}

/**
 * ai_http_synthesizer_new:
 * @url: HTTP streaming synthesis endpoint
 *
 * Returns: (transfer full): a synthesizer emitting native-rate S16LE PCM
 */
AiHttpSynthesizer *
ai_http_synthesizer_new(const gchar *url)
{
	g_autoptr(AiHttpSynthesizer) self =
		g_object_new(AI_TYPE_HTTP_SYNTHESIZER, "url", url, NULL);
	return g_steal_pointer(&self);
}
