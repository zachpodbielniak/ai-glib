/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-realtime-voice.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"
#include "voice/ai-speech-service-private.h"
#include <libsoup/soup.h>
#include <string.h>

/**
 * AiRealtimeVoice:
 *
 * A caller talking to a voice model that hears and speaks by itself, over a
 * websocket: OpenAI's Realtime API, or xAI's, which follows it.
 *
 * It takes the place of an #AiVoiceSession and its recognizer, synthesizer
 * and responder: there is one model here, and it decides when the caller has
 * finished.  What it cannot do itself it asks for through tools.
 *
 * One participant is heard, #AiRealtimeVoice:participant or the first to
 * make a sound: two people's audio in one stream would be neither's.
 */

/* Every sound to and from the server.  Both offer it, and OpenAI nothing
 * else but telephone quality. */
#define RATE 24000
#define BYTES_PER_MS (RATE * 2 / 1000)
/* A write to the transport, and how many are out at once: enough that a busy
 * main loop is not heard, little enough that what was heard is known well
 * when the caller talks over it. */
#define PIECE_BYTES (100 * BYTES_PER_MS)
#define PIECES_OUT 4
/* The server sends a reply far faster than it is spoken; this is ten
 * minutes of one. */
#define QUEUE_BYTES (10 * 60 * 1000 * BYTES_PER_MS)
/* What the caller says while still connecting. */
#define EARLY_MS 10000

/* One thing the model says. */
typedef struct {
	grefcount refs;
	gchar *item; /* the server's id */
	gint64 content;
	GString *text;
	guint64 played; /* bytes the caller has heard */
	guint queued;	/* pieces, waiting or out */
	gboolean complete, has_audio;
} Reply;
typedef struct {
	Reply *reply;
	GBytes *pcm;
} Piece;
typedef struct {
	AiRealtimeVoice *self;
	Reply *reply;
	gsize size;
} Write;

struct _AiRealtimeVoice {
	GObject parent_instance;
	AiAudioTransport *transport;
	AiSpeechProtocol protocol;
	gchar *url, *api_key, *model, *voice, *instructions, *transcription_model, *participant;
	guint timeout_ms;
	gboolean muted;
	GPtrArray *tools;

	SoupSession *http;
	GMainContext *context;
	/* one connection */
	SoupMessage *message;
	SoupWebsocketConnection *ws;
	GCancellable *connecting;
	GSource *deadline, *ask;
	gboolean running, ready;
	GQueue early; /* gchar *, sent once the server is ready */
	guint early_ms;
	gint16 last, half; /* resampling, from one feed to the next */
	gboolean has_half;
	gchar *hearing; /* who, when no participant is named */
	/* the model's side */
	gboolean responding;  /* a response is being made */
	gboolean discarding;  /* and the caller has talked over it */
	gboolean want_response;
	gchar *want_instructions;
	GHashTable *calls; /* tool calls not answered yet */
	GQueue replies;	   /* Reply *, the first being spoken */
	GQueue pieces;	   /* Piece *, not written yet */
	gsize piece_bytes;
	guint out;
	GCancellable *playing;
	/* the caller's side */
	gboolean speaking, awaiting;
	gchar *said_item;
	GString *said;
	gboolean said_cumulative;
	AiVoiceState state;
};
enum {
	PROP_0,
	PROP_TRANSPORT,
	PROP_PROTOCOL,
	PROP_URL,
	PROP_API_KEY,
	PROP_MODEL,
	PROP_VOICE,
	PROP_INSTRUCTIONS,
	PROP_TRANSCRIPTION_MODEL,
	PROP_PARTICIPANT,
	PROP_TIMEOUT,
	PROP_MUTED,
	PROP_CONNECTED,
	PROP_STATE,
	N_PROPS
};
static GParamSpec *props[N_PROPS];
enum { TRANSCRIPT, REPLY_DELTA, REPLY, TOOL_CALL, USAGE, ERROR_SIGNAL, N_SIGNALS };
static guint signals[N_SIGNALS];
G_DEFINE_TYPE(AiRealtimeVoice, ai_realtime_voice, G_TYPE_OBJECT)

static Reply *
reply_ref(Reply *r)
{
	g_ref_count_inc(&r->refs);
	return r;
}
static void
reply_unref(Reply *r)
{
	if (!g_ref_count_dec(&r->refs))
		return;
	g_free(r->item);
	g_string_free(r->text, TRUE);
	g_free(r);
}
static void
piece_free(Piece *p)
{
	reply_unref(p->reply);
	g_bytes_unref(p->pcm);
	g_free(p);
}
static void
drop_source(GSource **source)
{
	if (*source == NULL)
		return;
	g_source_destroy(*source);
	g_clear_pointer(source, g_source_unref);
}

static void
update_state(AiRealtimeVoice *self)
{
	AiVoiceState state = AI_VOICE_LISTENING;
	if (self->speaking)
		state = AI_VOICE_TRANSCRIBING;
	else if (self->out > 0 || !g_queue_is_empty(&self->pieces))
		state = AI_VOICE_SPEAKING;
	else if (self->responding || self->awaiting || self->want_response ||
			 g_hash_table_size(self->calls) > 0)
		state = AI_VOICE_THINKING;
	if (state == self->state)
		return;
	self->state = state;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
}

/* ---- sending ---- */

static void
send_json(AiRealtimeVoice *self, JsonBuilder *b)
{
	g_autoptr(JsonNode) root = json_builder_get_root(b);
	g_autofree gchar *text = json_to_string(root, FALSE);
	if (self->ready)
		soup_websocket_connection_send_text(self->ws, text);
	else
		g_queue_push_tail(&self->early, g_steal_pointer(&text));
}
static JsonBuilder *
event_new(const gchar *type)
{
	JsonBuilder *b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "type");
	json_builder_add_string_value(b, type);
	return b;
}
static void
add_string(JsonBuilder *b, const gchar *name, const gchar *value)
{
	if (value == NULL)
		return;
	json_builder_set_member_name(b, name);
	json_builder_add_string_value(b, value);
}
static void
begin_member(JsonBuilder *b, const gchar *name)
{
	json_builder_set_member_name(b, name);
	json_builder_begin_object(b);
}
static void
add_format(JsonBuilder *b)
{
	begin_member(b, "format");
	add_string(b, "type", "audio/pcm");
	json_builder_set_member_name(b, "rate");
	json_builder_add_int_value(b, RATE);
	json_builder_end_object(b);
}
/* The first thing said on a connection: who the model is and how it speaks. */
static gchar *
session_update(AiRealtimeVoice *self)
{
	gboolean openai = self->protocol == AI_SPEECH_PROTOCOL_OPENAI;
	const gchar *transcriber = self->transcription_model;
	g_autoptr(JsonBuilder) b = event_new("session.update");
	g_autoptr(JsonNode) root = NULL;
	guint i;
	if (transcriber == NULL)
		transcriber = openai ? "gpt-live-transcribe" : "grok-transcribe";
	begin_member(b, "session");
	if (openai) {
		add_string(b, "type", "realtime");
		json_builder_set_member_name(b, "output_modalities");
		json_builder_begin_array(b);
		json_builder_add_string_value(b, "audio");
		json_builder_end_array(b);
	} else
		add_string(b, "voice", self->voice);
	add_string(b, "instructions", self->instructions);
	if (!openai) {
		begin_member(b, "turn_detection");
		add_string(b, "type", "server_vad");
		json_builder_end_object(b);
	}
	begin_member(b, "audio");
	begin_member(b, "input");
	add_format(b);
	if (*transcriber != '\0') {
		begin_member(b, "transcription");
		add_string(b, "model", transcriber);
		json_builder_end_object(b);
	}
	if (openai) {
		begin_member(b, "turn_detection");
		add_string(b, "type", "semantic_vad");
		json_builder_end_object(b);
	}
	json_builder_end_object(b);
	begin_member(b, "output");
	add_format(b);
	if (openai)
		add_string(b, "voice", self->voice);
	json_builder_end_object(b);
	json_builder_end_object(b);
	if (self->tools->len > 0) {
		json_builder_set_member_name(b, "tools");
		json_builder_begin_array(b);
		for (i = 0; i < self->tools->len; i++) {
			AiTool *tool = g_ptr_array_index(self->tools, i);
			json_builder_begin_object(b);
			add_string(b, "type", "function");
			add_string(b, "name", ai_tool_get_name(tool));
			add_string(b, "description", ai_tool_get_description(tool));
			json_builder_set_member_name(b, "parameters");
			json_builder_add_value(b, ai_tool_get_parameters_json(tool));
			json_builder_end_object(b);
		}
		json_builder_end_array(b);
	}
	json_builder_end_object(b);
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	return json_to_string(root, FALSE);
}

/* Asks for a response once nothing stands in its way.  The server refuses a
 * second at a time, and one asked for while the caller is speaking would
 * talk over them; what they are saying gets one anyway. */
static gboolean
ask_now(gpointer data)
{
	AiRealtimeVoice *self = data;
	g_autoptr(JsonBuilder) b = NULL;
	drop_source(&self->ask);
	if (!self->want_response || self->responding || self->speaking || !self->ready)
		return G_SOURCE_REMOVE;
	b = event_new("response.create");
	if (self->want_instructions != NULL) {
		begin_member(b, "response");
		add_string(b, "instructions", self->want_instructions);
		json_builder_end_object(b);
	}
	json_builder_end_object(b);
	self->want_response = FALSE;
	g_clear_pointer(&self->want_instructions, g_free);
	self->responding = TRUE;
	send_json(self, b);
	update_state(self);
	return G_SOURCE_REMOVE;
}
/* From the main loop, so that several tools answered together are one
 * response and not one each. */
static void
ask_soon(AiRealtimeVoice *self)
{
	if (!self->want_response || self->ask != NULL)
		return;
	self->ask = g_idle_source_new();
	g_source_set_priority(self->ask, G_PRIORITY_DEFAULT);
	g_source_set_callback(self->ask, ask_now, self, NULL);
	g_source_attach(self->ask, self->context);
}

/* ---- speaking ---- */

static void
play_more(AiRealtimeVoice *self);

/* Tells what was said, once it has been heard or cut off. */
static void
reply_over(AiRealtimeVoice *self, Reply *r, gboolean interrupted)
{
	g_autofree gchar *text = g_strstrip(g_strdup(r->text->str));
	if (*text != '\0')
		g_signal_emit(self, signals[REPLY], 0, text, interrupted);
}
static void
finish_replies(AiRealtimeVoice *self)
{
	Reply *r;
	while ((r = g_queue_peek_head(&self->replies)) != NULL && r->complete && r->queued == 0) {
		g_queue_pop_head(&self->replies);
		reply_over(self, r, FALSE);
		reply_unref(r);
	}
}
static void
on_played(GObject *source, GAsyncResult *result, gpointer data)
{
	Write *w = data;
	AiRealtimeVoice *self = w->self;
	g_autoptr(GError) error = NULL;
	gboolean ok = ai_audio_transport_write_pcm_finish(AI_AUDIO_TRANSPORT(source), result, &error);
	gboolean current = g_queue_find(&self->replies, w->reply) != NULL;
	w->reply->queued--;
	if (ok)
		w->reply->played += w->size;
	/* One that was cut off has been accounted for already. */
	if (current) {
		self->out--;
		if (!ok && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_signal_emit(self, signals[ERROR_SIGNAL], 0, error);
		if (self->running) {
			finish_replies(self);
			play_more(self);
			update_state(self);
		}
	}
	reply_unref(w->reply);
	g_free(w);
	g_object_unref(self);
}
static void
play_more(AiRealtimeVoice *self)
{
	Piece *p;
	while (self->out < PIECES_OUT && (p = g_queue_pop_head(&self->pieces)) != NULL) {
		Write *w = g_new0(Write, 1);
		w->self = g_object_ref(self);
		w->reply = reply_ref(p->reply);
		w->size = g_bytes_get_size(p->pcm);
		self->piece_bytes -= w->size;
		self->out++;
		ai_audio_transport_write_pcm_async(self->transport, p->pcm, RATE, self->playing,
										   on_played, w);
		piece_free(p);
	}
}
/* The caller talked over it, or somebody stopped it: silence now, and the
 * server is told how much was heard, so the model does not believe that it
 * said the rest. */
static void
cut_off(AiRealtimeVoice *self)
{
	GQueue cut = self->replies;
	Reply *r;
	g_autoptr(GCancellable) playing = self->playing;
	self->playing = g_cancellable_new();
	g_queue_init(&self->replies);
	g_queue_clear_full(&self->pieces, (GDestroyNotify)piece_free);
	self->piece_bytes = 0;
	self->discarding = self->responding;
	if (self->out > 0) {
		self->out = 0;
		ai_audio_transport_flush(self->transport);
		g_cancellable_cancel(playing);
	}
	while ((r = g_queue_pop_head(&cut)) != NULL) {
		if (self->ready && r->has_audio && self->protocol == AI_SPEECH_PROTOCOL_OPENAI) {
			g_autoptr(JsonBuilder) b = event_new("conversation.item.truncate");
			add_string(b, "item_id", r->item);
			json_builder_set_member_name(b, "content_index");
			json_builder_add_int_value(b, r->content);
			json_builder_set_member_name(b, "audio_end_ms");
			json_builder_add_int_value(b, (gint64)(r->played / BYTES_PER_MS));
			json_builder_end_object(b);
			send_json(self, b);
		}
		reply_over(self, r, TRUE);
		reply_unref(r);
	}
}

/* ---- the connection ---- */

/* Everything of one connection; the settings and the tools stay. */
static void
disconnect(AiRealtimeVoice *self)
{
	gboolean was = self->ready;
	drop_source(&self->deadline);
	drop_source(&self->ask);
	if (self->connecting != NULL)
		g_cancellable_cancel(self->connecting);
	g_clear_object(&self->connecting);
	self->running = self->ready = FALSE;
	if (self->ws != NULL) {
		g_autoptr(SoupWebsocketConnection) ws = g_steal_pointer(&self->ws);
		g_signal_handlers_disconnect_by_data(ws, self);
		if (soup_websocket_connection_get_state(ws) == SOUP_WEBSOCKET_STATE_OPEN)
			soup_websocket_connection_close(ws, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
	}
	g_clear_object(&self->message);
	cut_off(self);
	g_queue_clear_full(&self->early, g_free);
	self->early_ms = 0;
	self->last = 0;
	self->has_half = FALSE;
	self->responding = self->discarding = self->want_response = FALSE;
	self->speaking = self->awaiting = self->said_cumulative = FALSE;
	g_clear_pointer(&self->want_instructions, g_free);
	g_clear_pointer(&self->said_item, g_free);
	g_clear_pointer(&self->hearing, g_free);
	g_string_truncate(self->said, 0);
	g_hash_table_remove_all(self->calls);
	if (was)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CONNECTED]);
	update_state(self);
}
static void
fail(AiRealtimeVoice *self, const GError *error)
{
	g_autoptr(AiRealtimeVoice) hold = g_object_ref(self);
	if (!self->running)
		return;
	disconnect(self);
	g_signal_emit(self, signals[ERROR_SIGNAL], 0, error);
}
static gboolean
on_deadline(gpointer data)
{
	g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
												  "The realtime voice did not get ready in time");
	fail(data, error);
	return G_SOURCE_REMOVE;
}
static void
on_closed(SoupWebsocketConnection *ws, gpointer data)
{
	const gchar *why = soup_websocket_connection_get_close_data(ws);
	AiRealtimeVoice *self = data;
	g_autofree gchar *said = ai_speech_redact(why != NULL ? why : "", self->api_key);
	g_autoptr(GError) error =
		g_error_new(G_IO_ERROR, G_IO_ERROR_CONNECTION_CLOSED,
					"The realtime voice hung up%s%.200s", *said != '\0' ? ": " : "", said);
	fail(self, error);
}
static void
on_ws_error(SoupWebsocketConnection *ws, GError *error, gpointer data)
{
	fail(data, error);
}

/* ---- what the server says ---- */

static void
server_ready(AiRealtimeVoice *self)
{
	gchar *text;
	if (self->ready)
		return;
	self->ready = TRUE;
	drop_source(&self->deadline);
	while ((text = g_queue_pop_head(&self->early)) != NULL) {
		soup_websocket_connection_send_text(self->ws, text);
		g_free(text);
	}
	ask_soon(self);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CONNECTED]);
}
static Reply *
reply_for(AiRealtimeVoice *self, JsonObject *obj)
{
	const gchar *item = ai_json_get_string(obj, "item_id", "");
	Reply *r = g_queue_peek_tail(&self->replies);
	if (r != NULL && !r->complete && g_str_equal(r->item, item))
		return r;
	r = g_new0(Reply, 1);
	g_ref_count_init(&r->refs);
	r->item = g_strdup(item);
	r->content = ai_json_get_int(obj, "content_index", 0);
	r->text = g_string_new(NULL);
	g_queue_push_tail(&self->replies, r);
	return r;
}
static void
on_audio_delta(AiRealtimeVoice *self, JsonObject *obj)
{
	const gchar *base64 = ai_json_get_string(obj, "delta", "");
	g_autofree guint8 *raw = NULL;
	g_autoptr(GBytes) all = NULL;
	Reply *r;
	gsize n = 0, at;
	if (self->discarding || *base64 == '\0')
		return;
	raw = g_base64_decode(base64, &n);
	n &= ~(gsize)1;
	if (n == 0)
		return;
	if (self->piece_bytes + n > QUEUE_BYTES) {
		g_autoptr(GError) error =
			g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NO_SPACE,
								"The realtime voice sent more than can be spoken");
		fail(self, error);
		return;
	}
	self->responding = TRUE;
	r = reply_for(self, obj);
	r->has_audio = TRUE;
	all = g_bytes_new_take(g_steal_pointer(&raw), n);
	for (at = 0; at < n; at += PIECE_BYTES) {
		Piece *p = g_new0(Piece, 1);
		p->reply = reply_ref(r);
		p->pcm = g_bytes_new_from_bytes(all, at, MIN(PIECE_BYTES, n - at));
		r->queued++;
		g_queue_push_tail(&self->pieces, p);
	}
	self->piece_bytes += n;
	play_more(self);
}
static void
on_text_delta(AiRealtimeVoice *self, JsonObject *obj)
{
	const gchar *delta = ai_json_get_string(obj, "delta", "");
	if (self->discarding || *delta == '\0')
		return;
	g_string_append(reply_for(self, obj)->text, delta);
	g_signal_emit(self, signals[REPLY_DELTA], 0, delta);
}
/* The caller has begun to speak, ITEM being what they will have said. */
static void
caller_began(AiRealtimeVoice *self, const gchar *item)
{
	g_set_str(&self->said_item, item);
	g_string_truncate(self->said, 0);
	self->said_cumulative = FALSE;
	if (!g_queue_is_empty(&self->replies))
		cut_off(self);
	else
		self->discarding = self->responding;
}
/* What the caller said, as far as it is known. */
static void
heard(AiRealtimeVoice *self, JsonObject *obj, const gchar *kind)
{
	const gchar *item = ai_json_get_string(obj, "item_id", "");
	if (g_str_equal(kind, "completed")) {
		/* Often later than the reply it was an answer to. */
		g_autofree gchar *text =
			g_strstrip(g_strdup(ai_json_get_string(obj, "transcript", "")));
		if (g_strcmp0(item, self->said_item) == 0) {
			if (*text == '\0' && self->said->len > 0) {
				g_free(text);
				text = g_strstrip(g_strdup(self->said->str));
			}
			g_string_truncate(self->said, 0);
			self->said_cumulative = FALSE;
		}
		if (*text != '\0')
			g_signal_emit(self, signals[TRANSCRIPT], 0, text, TRUE);
		return;
	}
	if (g_str_equal(kind, "updated")) {
		/* xAI does not document an event for the start of speech, so words of
		 * something new are it.  More of the same are not: the last of them
		 * can arrive after the reply began. */
		if (g_strcmp0(item, self->said_item) != 0)
			caller_began(self, item);
		g_string_assign(self->said, ai_json_get_string(obj, "transcript", ""));
		self->said_cumulative = TRUE;
	} else if (g_str_equal(kind, "delta") && g_strcmp0(item, self->said_item) == 0)
		g_string_append(self->said, ai_json_get_string(obj, "delta", ""));
	else
		return;
	if (self->said->len > 0)
		g_signal_emit(self, signals[TRANSCRIPT], 0, self->said->str, FALSE);
}
static void
on_response_done(AiRealtimeVoice *self, JsonObject *obj)
{
	JsonObject *response = ai_json_get_object(obj, "response");
	JsonObject *usage = response != NULL ? ai_json_get_object(response, "usage") : NULL;
	const gchar *status =
		response != NULL ? ai_json_get_string(response, "status", NULL) : NULL;
	GList *l;
	self->responding = self->discarding = FALSE;
	for (l = self->replies.head; l != NULL; l = l->next)
		((Reply *)l->data)->complete = TRUE;
	finish_replies(self);
	if (usage != NULL) {
		g_autoptr(AiUsage) spent =
			ai_usage_new((gint)ai_json_get_int(usage, "input_tokens", 0),
						 (gint)ai_json_get_int(usage, "output_tokens", 0));
		g_signal_emit(self, signals[USAGE], 0, spent);
	}
	if (g_strcmp0(status, "failed") == 0) {
		JsonObject *details = ai_json_get_object(response, "status_details");
		JsonObject *reason = details != NULL ? ai_json_get_object(details, "error") : NULL;
		g_autofree gchar *said = ai_speech_redact(
			reason != NULL ? ai_json_get_string(reason, "message", "") : "", self->api_key);
		g_autoptr(GError) error =
			g_error_new(G_IO_ERROR, G_IO_ERROR_FAILED, "The realtime voice could not answer%s%.300s",
						*said != '\0' ? ": " : "", said);
		g_signal_emit(self, signals[ERROR_SIGNAL], 0, error);
	}
	ask_soon(self);
}
static void
on_tool_call(AiRealtimeVoice *self, JsonObject *obj)
{
	const gchar *id = ai_json_get_string(obj, "call_id", NULL);
	const gchar *name = ai_json_get_string(obj, "name", NULL);
	if (id == NULL || name == NULL || !g_hash_table_add(self->calls, g_strdup(id)))
		return;
	g_signal_emit(self, signals[TOOL_CALL], 0, id, name,
				  ai_json_get_string(obj, "arguments", "{}"));
}
/* An error leaves the session as it was, unless it never got ready. */
static void
on_error_event(AiRealtimeVoice *self, JsonObject *obj, const gchar *raw, gsize n)
{
	JsonObject *inner = ai_json_get_object(obj, "error");
	const gchar *code = inner != NULL ? ai_json_get_string(inner, "code", "") : "";
	g_autofree gchar *detail = NULL;
	g_autoptr(GError) error = NULL;
	/* It finished while it was being stopped. */
	if (g_str_equal(code, "response_cancel_not_active"))
		return;
	detail = ai_speech_error_detail(raw, n, self->api_key);
	error = g_error_new(G_IO_ERROR, G_IO_ERROR_FAILED, "Realtime voice: %s",
						detail != NULL ? detail : "an error it did not explain");
	if (!self->ready)
		fail(self, error);
	else
		g_signal_emit(self, signals[ERROR_SIGNAL], 0, error);
}
static void
on_message(SoupWebsocketConnection *ws, gint kind, GBytes *bytes, gpointer data)
{
	g_autoptr(AiRealtimeVoice) self = g_object_ref(data);
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *type, *raw;
	JsonObject *obj;
	gsize n;
	raw = g_bytes_get_data(bytes, &n);
	if (kind != SOUP_WEBSOCKET_DATA_TEXT || !json_parser_load_from_data(parser, raw, n, NULL) ||
		(obj = ai_json_root_object(parser)) == NULL ||
		(type = ai_json_get_string(obj, "type", NULL)) == NULL) {
		g_autoptr(GError) error =
			g_error_new_literal(G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
								"The realtime voice sent something that is not a message");
		fail(self, error);
		return;
	}
	if (g_str_equal(type, "error"))
		on_error_event(self, obj, raw, n);
	else if (g_str_equal(type, "session.updated"))
		server_ready(self);
	else if (!self->ready)
		return;
	else if (g_str_equal(type, "response.created")) {
		if (self->said_cumulative && self->said->len > 0) {
			/* No event says that these were the last words; an answer does. */
			self->said_cumulative = FALSE;
			g_signal_emit(self, signals[TRANSCRIPT], 0, self->said->str, TRUE);
		}
		self->responding = TRUE;
		self->discarding = self->speaking = self->awaiting = FALSE;
	} else if (g_str_equal(type, "response.done"))
		on_response_done(self, obj);
	else if (g_str_equal(type, "response.output_audio.delta") ||
			 g_str_equal(type, "response.audio.delta"))
		on_audio_delta(self, obj);
	else if (g_str_equal(type, "response.output_audio_transcript.delta") ||
			 g_str_equal(type, "response.audio_transcript.delta"))
		on_text_delta(self, obj);
	else if (g_str_equal(type, "response.function_call_arguments.done"))
		on_tool_call(self, obj);
	else if (g_str_equal(type, "input_audio_buffer.speech_started")) {
		self->speaking = TRUE;
		caller_began(self, ai_json_get_string(obj, "item_id", ""));
	} else if (g_str_equal(type, "input_audio_buffer.speech_stopped")) {
		self->speaking = FALSE;
		self->awaiting = TRUE;
		/* The server answers this by itself, tool results included. */
		if (self->want_instructions == NULL)
			self->want_response = FALSE;
	} else if (g_str_has_prefix(type, "conversation.item.input_audio_transcription."))
		heard(self, obj, strrchr(type, '.') + 1);
	/* Anything else is one this version has no use for. */
	if (self->running)
		update_state(self);
}

/* ---- the caller's sound ---- */

/* 16 kHz to 24: three samples for every two, on the line between them. */
static GByteArray *
resample(AiRealtimeVoice *self, const guint8 *raw, gsize n)
{
	GByteArray *out = g_byte_array_sized_new((guint)(n * 3 / 2 + 6));
	gsize i;
	for (i = 0; i + 1 < n; i += 2) {
		gint16 s = (gint16)((guint16)raw[i] | ((guint16)raw[i + 1] << 8));
		gint three[3];
		guint k;
		if (!self->has_half) {
			self->half = s;
			self->has_half = TRUE;
			continue;
		}
		self->has_half = FALSE;
		three[0] = self->last;
		three[1] = (self->last + 2 * self->half) / 3;
		three[2] = (2 * self->half + s) / 3;
		self->last = s;
		for (k = 0; k < 3; k++) {
			guint8 two[2];
			two[0] = (guint8)(three[k] & 0xff);
			two[1] = (guint8)((three[k] >> 8) & 0xff);
			g_byte_array_append(out, two, 2);
		}
	}
	return out;
}
static void
on_audio(AiAudioTransport *transport, const gchar *speaker, GBytes *pcm, gpointer data)
{
	AiRealtimeVoice *self = data;
	g_autoptr(GByteArray) out = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	g_autofree gchar *base64 = NULL;
	const guint8 *raw;
	gsize n;
	if (!self->running)
		return;
	if (self->participant == NULL && self->hearing == NULL)
		self->hearing = g_strdup(speaker);
	if (g_strcmp0(speaker, self->participant != NULL ? self->participant : self->hearing) != 0)
		return;
	raw = g_bytes_get_data(pcm, &n);
	if (!self->ready) {
		if (self->early_ms + n / 32 > EARLY_MS)
			return;
		self->early_ms += (guint)(n / 32);
	}
	out = resample(self, raw, n);
	if (out->len == 0)
		return;
	/* Silence and not nothing: the server waits for a pause to know that the
	 * caller had finished when they pressed mute. */
	if (self->muted)
		memset(out->data, 0, out->len);
	base64 = g_base64_encode(out->data, out->len);
	b = event_new("input_audio_buffer.append");
	add_string(b, "audio", base64);
	json_builder_end_object(b);
	send_json(self, b);
}
static void
on_left(AiAudioTransport *transport, const gchar *speaker, gpointer data)
{
	AiRealtimeVoice *self = data;
	if (g_strcmp0(speaker, self->hearing) == 0)
		g_clear_pointer(&self->hearing, g_free);
}

/* ---- what the program asks for ---- */

/**
 * ai_realtime_voice_new:
 * @transport: how the caller is heard and spoken to
 * @protocol: %AI_SPEECH_PROTOCOL_OPENAI or %AI_SPEECH_PROTOCOL_XAI
 *
 * A voice that is not connected yet.  Set the key, the model, the voice and
 * the instructions, then call ai_realtime_voice_start().
 *
 * Returns: (transfer full): a new #AiRealtimeVoice
 */
AiRealtimeVoice *
ai_realtime_voice_new(AiAudioTransport *transport, AiSpeechProtocol protocol)
{
	return g_object_new(AI_TYPE_REALTIME_VOICE, "transport", transport, "protocol", protocol,
						NULL);
}
/**
 * ai_realtime_voice_add_tool:
 * @self: an #AiRealtimeVoice
 * @tool: something the model may ask for
 *
 * Offers @tool from the next ai_realtime_voice_start() on.  A call to it is
 * #AiRealtimeVoice::tool-call.
 */
void
ai_realtime_voice_add_tool(AiRealtimeVoice *self, AiTool *tool)
{
	g_return_if_fail(AI_IS_REALTIME_VOICE(self));
	g_return_if_fail(AI_IS_TOOL(tool));
	g_ptr_array_add(self->tools, g_object_ref(tool));
}
static void
on_connected(GObject *source, GAsyncResult *result, gpointer data)
{
	g_autoptr(AiRealtimeVoice) self = data;
	g_autoptr(GError) error = NULL, reason = NULL;
	g_autoptr(SoupWebsocketConnection) ws =
		soup_session_websocket_connect_finish(SOUP_SESSION(source), result, &error);
	g_autofree gchar *update = NULL;
	guint status;
	/* Stopped, and perhaps started again, meanwhile. */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (ws == NULL) {
		status = self->message != NULL ? soup_message_get_status(self->message) : 0;
		if (status >= 400)
			reason = ai_speech_http_error("Realtime voice", status, NULL, 0, NULL);
		fail(self, reason != NULL ? reason : error);
		return;
	}
	if (!self->running || self->ws != NULL) {
		soup_websocket_connection_close(ws, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
		return;
	}
	self->ws = g_steal_pointer(&ws);
	/* Seconds of sound come in one message. */
	soup_websocket_connection_set_max_incoming_payload_size(self->ws, 8 * 1024 * 1024);
	soup_websocket_connection_set_keepalive_interval(self->ws, 20);
#if SOUP_CHECK_VERSION(3, 6, 0)
	/* A network that went away says nothing; without this the caller would
	 * wait for minutes in silence. */
	soup_websocket_connection_set_keepalive_pong_timeout(self->ws, 10);
#endif
	g_signal_connect(self->ws, "message", G_CALLBACK(on_message), self);
	g_signal_connect(self->ws, "closed", G_CALLBACK(on_closed), self);
	g_signal_connect(self->ws, "error", G_CALLBACK(on_ws_error), self);
	update = session_update(self);
	soup_websocket_connection_send_text(self->ws, update);
}
/**
 * ai_realtime_voice_start:
 * @self: an #AiRealtimeVoice
 * @error: return location for an error
 *
 * Connects.  #AiRealtimeVoice:connected turns %TRUE once the model listens;
 * what the caller says until then is kept, up to ten seconds of it.  After
 * the connection is lost it can be started again: the model then remembers
 * nothing but what ai_realtime_voice_add_text() tells it.
 *
 * Returns: %FALSE when it is running already or its settings cannot work
 */
gboolean
ai_realtime_voice_start(AiRealtimeVoice *self, GError **error)
{
	g_autoptr(GString) url = NULL;
	const gchar *model;
	gboolean openai;
	g_return_val_if_fail(AI_IS_REALTIME_VOICE(self), FALSE);
	g_return_val_if_fail(self->transport != NULL, FALSE);
	openai = self->protocol == AI_SPEECH_PROTOCOL_OPENAI;
	if (self->running) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING,
							"The realtime voice is already running");
		return FALSE;
	}
	if (!openai && self->protocol != AI_SPEECH_PROTOCOL_XAI) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
							"A realtime voice speaks OpenAI's protocol or xAI's");
		return FALSE;
	}
	url = g_string_new(self->url);
	if (self->url == NULL)
		g_string_assign(url, openai ? AI_OPENAI_REALTIME_URL : AI_XAI_REALTIME_URL);
	model = self->model;
	if (model == NULL)
		model = openai ? "gpt-realtime-2.1" : "grok-voice-latest";
	g_string_append(url, strchr(url->str, '?') != NULL ? "&model=" : "?model=");
	g_string_append_uri_escaped(url, model, NULL, FALSE);
	g_clear_object(&self->message);
	self->message =
		ai_speech_message_new("GET", url->str, self->api_key, "Realtime voice", error);
	if (self->message == NULL)
		return FALSE;
	g_clear_pointer(&self->context, g_main_context_unref);
	self->context = g_main_context_ref_thread_default();
	self->running = TRUE;
	self->connecting = g_cancellable_new();
	self->deadline = g_timeout_source_new(self->timeout_ms);
	g_source_set_callback(self->deadline, on_deadline, self, NULL);
	g_source_attach(self->deadline, self->context);
	soup_session_websocket_connect_async(self->http, self->message, NULL, NULL,
										 G_PRIORITY_DEFAULT, self->connecting, on_connected,
										 g_object_ref(self));
	return TRUE;
}
/**
 * ai_realtime_voice_stop:
 * @self: an #AiRealtimeVoice
 *
 * Hangs up, in the middle of a word if need be.  It is not an error.
 */
void
ai_realtime_voice_stop(AiRealtimeVoice *self)
{
	g_autoptr(AiRealtimeVoice) hold = NULL;
	g_return_if_fail(AI_IS_REALTIME_VOICE(self));
	hold = g_object_ref(self);
	if (self->running)
		disconnect(self);
}
static JsonBuilder *
message_item(const gchar *role)
{
	JsonBuilder *b = event_new("conversation.item.create");
	begin_member(b, "item");
	add_string(b, "type", "message");
	add_string(b, "role", role);
	json_builder_set_member_name(b, "content");
	json_builder_begin_array(b);
	json_builder_begin_object(b);
	return b;
}
static void
send_message_item(AiRealtimeVoice *self, JsonBuilder *b)
{
	json_builder_end_object(b);
	json_builder_end_array(b);
	json_builder_end_object(b);
	json_builder_end_object(b);
	send_json(self, b);
}
/**
 * ai_realtime_voice_add_text:
 * @self: a started #AiRealtimeVoice
 * @role: "user", "assistant" or "system"
 * @text: what was said
 *
 * Adds to what the model knows without asking it to answer: an earlier
 * conversation, or something that happened.
 */
void
ai_realtime_voice_add_text(AiRealtimeVoice *self, const gchar *role, const gchar *text)
{
	g_autoptr(JsonBuilder) b = NULL;
	g_return_if_fail(AI_IS_REALTIME_VOICE(self));
	g_return_if_fail(role != NULL && text != NULL);
	if (!self->running)
		return;
	b = message_item(role);
	add_string(b, "type", g_str_equal(role, "assistant") ? "output_text" : "input_text");
	add_string(b, "text", text);
	send_message_item(self, b);
}
/**
 * ai_realtime_voice_add_image:
 * @self: a started #AiRealtimeVoice
 * @mime_type: "image/jpeg" or "image/png"
 * @image: the file's contents
 * @error: return location for an error
 *
 * Shows the model a picture, without asking it to answer.
 *
 * Returns: %FALSE when it is not running or this model cannot see:
 *   %G_IO_ERROR_NOT_SUPPORTED for xAI's
 */
gboolean
ai_realtime_voice_add_image(AiRealtimeVoice *self, const gchar *mime_type, GBytes *image,
							GError **error)
{
	g_autoptr(JsonBuilder) b = NULL;
	g_autofree gchar *base64 = NULL, *url = NULL;
	const guint8 *raw;
	gsize n;
	g_return_val_if_fail(AI_IS_REALTIME_VOICE(self), FALSE);
	g_return_val_if_fail(mime_type != NULL && image != NULL, FALSE);
	if (self->protocol != AI_SPEECH_PROTOCOL_OPENAI) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
							"This realtime voice takes no pictures");
		return FALSE;
	}
	if (!self->running) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
							"The realtime voice is not running");
		return FALSE;
	}
	raw = g_bytes_get_data(image, &n);
	base64 = g_base64_encode(raw, n);
	url = g_strdup_printf("data:%s;base64,%s", mime_type, base64);
	b = message_item("user");
	add_string(b, "type", "input_image");
	add_string(b, "image_url", url);
	send_message_item(self, b);
	return TRUE;
}
/**
 * ai_realtime_voice_respond:
 * @self: a started #AiRealtimeVoice
 * @instructions: (nullable): what to say, or how, this once
 *
 * Has the model speak without being spoken to: a greeting, or news.  It waits
 * for the caller, or what is being said, to finish.
 */
void
ai_realtime_voice_respond(AiRealtimeVoice *self, const gchar *instructions)
{
	g_return_if_fail(AI_IS_REALTIME_VOICE(self));
	if (!self->running)
		return;
	self->want_response = TRUE;
	if (instructions != NULL)
		g_set_str(&self->want_instructions, instructions);
	ask_soon(self);
	update_state(self);
}
/**
 * ai_realtime_voice_answer_tool:
 * @self: an #AiRealtimeVoice
 * @call_id: from #AiRealtimeVoice::tool-call
 * @output: what came of it
 *
 * Gives the model a tool's result, and has it say something about it once
 * nobody is speaking.  It can take as long as it takes: the conversation goes
 * on meanwhile.
 *
 * Returns: %FALSE when that call is not waiting for an answer, such as one
 *   from before the connection was lost
 */
gboolean
ai_realtime_voice_answer_tool(AiRealtimeVoice *self, const gchar *call_id,
							  const gchar *output)
{
	g_autoptr(JsonBuilder) b = NULL;
	g_return_val_if_fail(AI_IS_REALTIME_VOICE(self), FALSE);
	g_return_val_if_fail(call_id != NULL && output != NULL, FALSE);
	if (!g_hash_table_contains(self->calls, call_id))
		return FALSE;
	b = event_new("conversation.item.create");
	begin_member(b, "item");
	add_string(b, "type", "function_call_output");
	add_string(b, "call_id", call_id);
	add_string(b, "output", output);
	json_builder_end_object(b);
	json_builder_end_object(b);
	send_json(self, b);
	/* Last: CALL_ID may be the table's own string. */
	g_hash_table_remove(self->calls, call_id);
	self->want_response = TRUE;
	ask_soon(self);
	update_state(self);
	return TRUE;
}
/**
 * ai_realtime_voice_interrupt:
 * @self: an #AiRealtimeVoice
 *
 * Stops what is being said, as the caller talking over it does.
 */
void
ai_realtime_voice_interrupt(AiRealtimeVoice *self)
{
	g_autoptr(AiRealtimeVoice) hold = NULL;
	g_return_if_fail(AI_IS_REALTIME_VOICE(self));
	hold = g_object_ref(self);
	if (!self->ready)
		return;
	/* xAI documents no way to stop it; what still comes is not spoken. */
	if (self->responding && !self->discarding &&
		self->protocol == AI_SPEECH_PROTOCOL_OPENAI) {
		g_autoptr(JsonBuilder) b = event_new("response.cancel");
		json_builder_end_object(b);
		send_json(self, b);
	}
	cut_off(self);
	if (self->running)
		update_state(self);
}
/**
 * ai_realtime_voice_is_connected:
 * @self: an #AiRealtimeVoice
 *
 * Returns: whether the model is listening
 */
gboolean
ai_realtime_voice_is_connected(AiRealtimeVoice *self)
{
	g_return_val_if_fail(AI_IS_REALTIME_VOICE(self), FALSE);
	return self->ready;
}
/**
 * ai_realtime_voice_get_state:
 * @self: an #AiRealtimeVoice
 *
 * Returns: who is speaking, or what is being waited for
 */
AiVoiceState
ai_realtime_voice_get_state(AiRealtimeVoice *self)
{
	g_return_val_if_fail(AI_IS_REALTIME_VOICE(self), AI_VOICE_LISTENING);
	return self->state;
}

/* ---- the object ---- */

static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
	AiRealtimeVoice *self = AI_REALTIME_VOICE(object);
	switch (id) {
	case PROP_TRANSPORT:
		self->transport = g_value_dup_object(value);
		if (self->transport != NULL) {
			g_signal_connect_object(self->transport, "audio", G_CALLBACK(on_audio), self, 0);
			g_signal_connect_object(self->transport, "participant-left", G_CALLBACK(on_left),
									self, 0);
		}
		break;
	case PROP_PROTOCOL:
		self->protocol = g_value_get_enum(value);
		break;
	case PROP_URL:
		g_set_str(&self->url, g_value_get_string(value));
		break;
	case PROP_API_KEY:
		g_free(self->api_key);
		self->api_key = ai_speech_dup_key(g_value_get_string(value));
		break;
	case PROP_MODEL:
		g_set_str(&self->model, g_value_get_string(value));
		break;
	case PROP_VOICE:
		g_set_str(&self->voice, g_value_get_string(value));
		break;
	case PROP_INSTRUCTIONS:
		g_set_str(&self->instructions, g_value_get_string(value));
		break;
	case PROP_TRANSCRIPTION_MODEL:
		g_set_str(&self->transcription_model, g_value_get_string(value));
		break;
	case PROP_PARTICIPANT:
		g_set_str(&self->participant, g_value_get_string(value));
		break;
	case PROP_TIMEOUT:
		self->timeout_ms = g_value_get_uint(value);
		break;
	case PROP_MUTED:
		self->muted = g_value_get_boolean(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
	}
}
static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	AiRealtimeVoice *self = AI_REALTIME_VOICE(object);
	switch (id) {
	case PROP_TRANSPORT:
		g_value_set_object(value, self->transport);
		break;
	case PROP_PROTOCOL:
		g_value_set_enum(value, self->protocol);
		break;
	case PROP_URL:
		g_value_set_string(value, self->url);
		break;
	case PROP_MODEL:
		g_value_set_string(value, self->model);
		break;
	case PROP_VOICE:
		g_value_set_string(value, self->voice);
		break;
	case PROP_INSTRUCTIONS:
		g_value_set_string(value, self->instructions);
		break;
	case PROP_TRANSCRIPTION_MODEL:
		g_value_set_string(value, self->transcription_model);
		break;
	case PROP_PARTICIPANT:
		g_value_set_string(value, self->participant);
		break;
	case PROP_TIMEOUT:
		g_value_set_uint(value, self->timeout_ms);
		break;
	case PROP_MUTED:
		g_value_set_boolean(value, self->muted);
		break;
	case PROP_CONNECTED:
		g_value_set_boolean(value, self->ready);
		break;
	case PROP_STATE:
		g_value_set_enum(value, self->state);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
	}
}
static void
dispose(GObject *object)
{
	AiRealtimeVoice *self = AI_REALTIME_VOICE(object);
	if (self->running)
		disconnect(self);
	g_clear_object(&self->transport);
	G_OBJECT_CLASS(ai_realtime_voice_parent_class)->dispose(object);
}
static void
finalize(GObject *object)
{
	AiRealtimeVoice *self = AI_REALTIME_VOICE(object);
	g_clear_object(&self->http);
	g_clear_object(&self->message);
	g_clear_object(&self->playing);
	g_clear_pointer(&self->context, g_main_context_unref);
	g_ptr_array_unref(self->tools);
	g_hash_table_unref(self->calls);
	g_string_free(self->said, TRUE);
	g_free(self->url);
	g_free(self->api_key);
	g_free(self->model);
	g_free(self->voice);
	g_free(self->instructions);
	g_free(self->transcription_model);
	g_free(self->participant);
	G_OBJECT_CLASS(ai_realtime_voice_parent_class)->finalize(object);
}
static void
ai_realtime_voice_init(AiRealtimeVoice *self)
{
	self->http = ai_http_session_new();
	self->playing = g_cancellable_new();
	self->tools = g_ptr_array_new_with_free_func(g_object_unref);
	self->calls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->said = g_string_new(NULL);
	g_queue_init(&self->early);
	g_queue_init(&self->replies);
	g_queue_init(&self->pieces);
}
#define RW (G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)
#define RO (G_PARAM_READABLE | G_PARAM_STATIC_STRINGS)
static void
ai_realtime_voice_class_init(AiRealtimeVoiceClass *klass)
{
	GObjectClass *object = G_OBJECT_CLASS(klass);
	object->set_property = set_property;
	object->get_property = get_property;
	object->dispose = dispose;
	object->finalize = finalize;
	/**
	 * AiRealtimeVoice:transport:
	 *
	 * How the caller is heard and spoken to.
	 */
	props[PROP_TRANSPORT] =
		g_param_spec_object("transport", "Transport", "How the caller is heard and spoken to",
							AI_TYPE_AUDIO_TRANSPORT, RW | G_PARAM_CONSTRUCT_ONLY);
	/**
	 * AiRealtimeVoice:protocol:
	 *
	 * Whose API it is: OpenAI's or xAI's.
	 */
	props[PROP_PROTOCOL] = g_param_spec_enum(
		"protocol", "Protocol", "Whose API it is", AI_TYPE_SPEECH_PROTOCOL,
		AI_SPEECH_PROTOCOL_OPENAI, RW | G_PARAM_CONSTRUCT_ONLY);
	/**
	 * AiRealtimeVoice:url:
	 *
	 * The websocket, without the model; %NULL is the protocol's own.
	 */
	props[PROP_URL] =
		g_param_spec_string("url", "URL", "The websocket, without the model", NULL, RW);
	/**
	 * AiRealtimeVoice:api-key:
	 *
	 * The bearer token.  It cannot be read back, and no error repeats it.
	 */
	props[PROP_API_KEY] =
		g_param_spec_string("api-key", "API key", "The bearer token", NULL,
							G_PARAM_WRITABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiRealtimeVoice:model:
	 *
	 * %NULL is the protocol's current one.
	 */
	props[PROP_MODEL] = g_param_spec_string("model", "Model", "The voice model", NULL, RW);
	/**
	 * AiRealtimeVoice:voice:
	 *
	 * One of the model's voices; %NULL is its own choice.
	 */
	props[PROP_VOICE] = g_param_spec_string("voice", "Voice", "The voice's name", NULL, RW);
	/**
	 * AiRealtimeVoice:instructions:
	 *
	 * Who it is and how it should speak.  Read when it starts.
	 */
	props[PROP_INSTRUCTIONS] = g_param_spec_string(
		"instructions", "Instructions", "Who it is and how it should speak", NULL, RW);
	/**
	 * AiRealtimeVoice:transcription-model:
	 *
	 * What writes down the caller's words; %NULL is the protocol's current
	 * one, and an empty string is nothing.
	 */
	props[PROP_TRANSCRIPTION_MODEL] =
		g_param_spec_string("transcription-model", "Transcription model",
							"What writes down the caller's words", NULL, RW);
	/**
	 * AiRealtimeVoice:participant:
	 *
	 * Who is heard; %NULL is the first to make a sound, until they leave.
	 */
	props[PROP_PARTICIPANT] =
		g_param_spec_string("participant", "Participant", "Who is heard", NULL, RW);
	/**
	 * AiRealtimeVoice:timeout-ms:
	 *
	 * How long it may take to get ready.
	 */
	props[PROP_TIMEOUT] =
		g_param_spec_uint("timeout-ms", "Timeout", "How long it may take to get ready", 1,
						  G_MAXUINT, 15000, RW | G_PARAM_CONSTRUCT);
	/**
	 * AiRealtimeVoice:muted:
	 *
	 * Whether the model hears silence instead of the caller.
	 */
	props[PROP_MUTED] = g_param_spec_boolean(
		"muted", "Muted", "Whether the model hears silence instead", FALSE, RW);
	/**
	 * AiRealtimeVoice:connected:
	 *
	 * Whether the model is listening.
	 */
	props[PROP_CONNECTED] = g_param_spec_boolean(
		"connected", "Connected", "Whether the model is listening", FALSE, RO);
	/**
	 * AiRealtimeVoice:state:
	 *
	 * Who is speaking, or what is being waited for.
	 */
	props[PROP_STATE] =
		g_param_spec_enum("state", "State", "Who is speaking, or what is waited for",
						  AI_TYPE_VOICE_STATE, AI_VOICE_LISTENING, RO);
	g_object_class_install_properties(object, N_PROPS, props);
	/**
	 * AiRealtimeVoice::transcript:
	 * @self: the emitter
	 * @text: everything known of what the caller is saying
	 * @final: whether that is all of it
	 *
	 * The last words can come later than the reply to them.
	 */
	signals[TRANSCRIPT] =
		g_signal_new("transcript", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
					 NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_BOOLEAN);
	/**
	 * AiRealtimeVoice::reply-delta:
	 * @self: the emitter
	 * @text: more of what the model is saying
	 *
	 * It comes ahead of the sound.
	 */
	signals[REPLY_DELTA] =
		g_signal_new("reply-delta", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
					 NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * AiRealtimeVoice::reply:
	 * @self: the emitter
	 * @text: what the model said
	 * @interrupted: whether it was cut off, and @text is more than was heard
	 *
	 * Something has been said to its end, or stopped.
	 */
	signals[REPLY] =
		g_signal_new("reply", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
					 G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_BOOLEAN);
	/**
	 * AiRealtimeVoice::tool-call:
	 * @self: the emitter
	 * @call_id: for ai_realtime_voice_answer_tool()
	 * @name: the tool
	 * @arguments: its arguments, a JSON object as the model wrote it
	 *
	 * The model asks for something.  Every call has to be answered, a refusal
	 * included.
	 */
	signals[TOOL_CALL] =
		g_signal_new("tool-call", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
					 NULL, G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
	/**
	 * AiRealtimeVoice::usage:
	 * @self: the emitter
	 * @usage: the tokens of one response
	 *
	 * What a response cost, for a service that says.
	 */
	signals[USAGE] =
		g_signal_new("usage", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
					 G_TYPE_NONE, 1, AI_TYPE_USAGE | G_SIGNAL_TYPE_STATIC_SCOPE);
	/**
	 * AiRealtimeVoice::error:
	 * @self: the emitter
	 * @error: what went wrong
	 *
	 * The conversation goes on if #AiRealtimeVoice:connected is still %TRUE;
	 * otherwise it is over, and can be started again.
	 */
	signals[ERROR_SIGNAL] =
		g_signal_new("error", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
					 G_TYPE_NONE, 1, G_TYPE_ERROR | G_SIGNAL_TYPE_STATIC_SCOPE);
}
