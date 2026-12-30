/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A realtime voice, against a scripted server on loopback. */
#include <ai-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#define KEY "sk-test-0123456789abcdef"

/* A transport whose sound is heard when the test says so. */
typedef struct {
	GObject parent;
	GQueue held; /* GTask, one per write */
	guint flushes, rate, writes, bytes;
} Speaker;
typedef GObjectClass SpeakerClass;
static GType
speaker_get_type(void);
static void
speaker_iface(AiAudioTransportInterface *iface);
G_DEFINE_TYPE_WITH_CODE(Speaker, speaker, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_AUDIO_TRANSPORT, speaker_iface))
static void
speaker_class_init(SpeakerClass *c)
{
}
static void
speaker_init(Speaker *s)
{
	g_queue_init(&s->held);
}
static void
speaker_write(AiAudioTransport *t, GBytes *pcm, guint rate, GCancellable *cancel,
			  GAsyncReadyCallback cb, gpointer data)
{
	Speaker *s = (Speaker *)t;
	s->rate = rate;
	s->writes++;
	s->bytes += (guint)g_bytes_get_size(pcm);
	g_queue_push_tail(&s->held, g_task_new(t, NULL, cb, data));
}
static gboolean
speaker_finish(AiAudioTransport *t, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean(G_TASK(result), error);
}
static void
speaker_flush(AiAudioTransport *t)
{
	Speaker *s = (Speaker *)t;
	GTask *task;
	s->flushes++;
	while ((task = g_queue_pop_head(&s->held)) != NULL) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "flushed");
		g_object_unref(task);
	}
}
static void
speaker_iface(AiAudioTransportInterface *iface)
{
	iface->write_pcm_async = speaker_write;
	iface->write_pcm_finish = speaker_finish;
	iface->flush = speaker_flush;
}

typedef struct {
	SoupServer *server;
	gchar *url;
	Speaker *speaker;
	AiRealtimeVoice *voice;
	SoupWebsocketConnection *ws; /* the server's end */
	GPtrArray *got;				 /* JsonNode, what the client sent, sound apart */
	GByteArray *sound;
	gchar *auth, *query;
	gboolean mute; /* the server says nothing by itself */
	GString *log;  /* what the client's signals said */
	guint errors, connections;
	GError *error;
} Call;

static void
on_ws_message(SoupWebsocketConnection *ws, gint type, GBytes *bytes, gpointer data)
{
	Call *c = data;
	JsonNode *node = json_from_string(g_bytes_get_data(bytes, NULL), NULL);
	JsonObject *o = json_node_get_object(node);
	const gchar *name = json_object_get_string_member(o, "type");
	if (g_str_equal(name, "input_audio_buffer.append")) {
		gsize n;
		g_autofree guint8 *raw =
			g_base64_decode(json_object_get_string_member(o, "audio"), &n);
		g_byte_array_append(c->sound, raw, n);
		json_node_unref(node);
		return;
	}
	g_ptr_array_add(c->got, node);
	if (g_str_equal(name, "session.update") && !c->mute)
		soup_websocket_connection_send_text(ws, "{\"type\":\"session.updated\"}");
}
static void
on_ws(SoupServer *server, SoupServerMessage *msg, const gchar *path,
	  SoupWebsocketConnection *ws, gpointer data)
{
	Call *c = data;
	SoupMessageHeaders *h = soup_server_message_get_request_headers(msg);
	c->connections++;
	g_free(c->auth);
	g_free(c->query);
	c->auth = g_strdup(soup_message_headers_get_one(h, "Authorization"));
	c->query = g_strdup(g_uri_get_query(soup_server_message_get_uri(msg)));
	g_set_object(&c->ws, ws);
	g_signal_connect(ws, "message", G_CALLBACK(on_ws_message), c);
	soup_websocket_connection_send_text(ws, "{\"type\":\"session.created\"}");
}
static void
on_refuse(SoupServer *server, SoupServerMessage *msg, const gchar *path, GHashTable *query,
		  gpointer data)
{
	soup_server_message_set_status(msg, 401, NULL);
}
static void
on_transcript(AiRealtimeVoice *v, const gchar *text, gboolean final, gpointer data)
{
	g_string_append_printf(((Call *)data)->log, "%s:%s|", final ? "said" : "saying", text);
}
static void
on_reply(AiRealtimeVoice *v, const gchar *text, gboolean interrupted, gpointer data)
{
	g_string_append_printf(((Call *)data)->log, "%s:%s|", interrupted ? "cut" : "reply", text);
}
static void
on_tool(AiRealtimeVoice *v, const gchar *id, const gchar *name, const gchar *arguments,
		gpointer data)
{
	g_string_append_printf(((Call *)data)->log, "tool:%s:%s:%s|", id, name, arguments);
}
static void
on_usage(AiRealtimeVoice *v, AiUsage *usage, gpointer data)
{
	g_string_append_printf(((Call *)data)->log, "usage:%d/%d|",
						   ai_usage_get_input_tokens(usage), ai_usage_get_output_tokens(usage));
}
static void
on_error(AiRealtimeVoice *v, GError *error, gpointer data)
{
	Call *c = data;
	c->errors++;
	g_clear_error(&c->error);
	c->error = g_error_copy(error);
	g_assert_null(strstr(error->message, KEY));
}
static void
setup(Call *c, gconstpointer data)
{
	GSList *uris;
	g_autofree gchar *base = NULL;
	AiSpeechProtocol protocol =
		data != NULL ? AI_SPEECH_PROTOCOL_XAI : AI_SPEECH_PROTOCOL_OPENAI;
	memset(c, 0, sizeof *c);
	c->got = g_ptr_array_new_with_free_func((GDestroyNotify)json_node_unref);
	c->sound = g_byte_array_new();
	c->log = g_string_new(NULL);
	c->server = soup_server_new(NULL, NULL);
	g_assert_true(soup_server_listen_local(c->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
	uris = soup_server_get_uris(c->server);
	c->url = g_strdup_printf("ws://127.0.0.1:%d/voice", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	soup_server_add_websocket_handler(c->server, "/voice", NULL, NULL, on_ws, c, NULL);
	soup_server_add_handler(c->server, "/refuse", on_refuse, c, NULL);
	c->speaker = g_object_new(speaker_get_type(), NULL);
	c->voice = ai_realtime_voice_new(AI_AUDIO_TRANSPORT(c->speaker), protocol);
	g_object_set(c->voice, "url", c->url, "api-key", KEY "\n", "voice", "marin", "instructions",
				 "Be brief.", NULL);
	g_signal_connect(c->voice, "transcript", G_CALLBACK(on_transcript), c);
	g_signal_connect(c->voice, "reply", G_CALLBACK(on_reply), c);
	g_signal_connect(c->voice, "tool-call", G_CALLBACK(on_tool), c);
	g_signal_connect(c->voice, "usage", G_CALLBACK(on_usage), c);
	g_signal_connect(c->voice, "error", G_CALLBACK(on_error), c);
}
static void
teardown(Call *c, gconstpointer data)
{
	gpointer watch = c->voice;
	g_object_add_weak_pointer(G_OBJECT(c->voice), &watch);
	g_object_unref(c->voice);
	speaker_flush(AI_AUDIO_TRANSPORT(c->speaker));
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_null(watch); /* nothing in flight kept it */
	g_clear_object(&c->ws);
	soup_server_disconnect(c->server);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_object_unref(c->server);
	g_object_unref(c->speaker);
	g_ptr_array_unref(c->got);
	g_byte_array_unref(c->sound);
	g_string_free(c->log, TRUE);
	g_clear_error(&c->error);
	g_free(c->url);
	g_free(c->auth);
	g_free(c->query);
}
#define WAIT(condition) \
	G_STMT_START \
	{ \
		gint64 limit_ = g_get_monotonic_time() + 30 * G_USEC_PER_SEC; \
		while (!(condition)) { \
			if (g_get_monotonic_time() > limit_) \
				g_error("never came: %s", #condition); \
			if (!g_main_context_iteration(NULL, FALSE)) \
				g_usleep(200); \
		} \
	} \
	G_STMT_END
static gboolean
last_is_mark(Call *c)
{
	g_autofree gchar *last = NULL;
	if (c->got->len == 0)
		return FALSE;
	last = json_to_string(g_ptr_array_index(c->got, c->got->len - 1), FALSE);
	return strstr(last, "\"text\":\"mark\"") != NULL;
}
/* Everything sent so far has arrived, both ways: the server's errors after
 * it are counted. */
static void
settle(Call *c)
{
	guint before = c->errors;
	soup_websocket_connection_send_text(c->ws, "{\"type\":\"error\",\"error\":{\"message\":\"mark\"}}");
	WAIT(c->errors > before && g_str_equal(c->error->message, "Realtime voice: mark"));
	c->errors--;
	while (g_main_context_iteration(NULL, FALSE))
		; /* what was put off to the main loop */
	ai_realtime_voice_add_text(c->voice, "user", "mark");
	WAIT(last_is_mark(c));
	g_ptr_array_set_size(c->got, c->got->len - 1);
}
static void
start(Call *c)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(ai_realtime_voice_start(c->voice, &error));
	g_assert_no_error(error);
	WAIT(ai_realtime_voice_is_connected(c->voice));
	g_ptr_array_set_size(c->got, 0);
}
static void
tell(Call *c, const gchar *text)
{
	soup_websocket_connection_send_text(c->ws, text);
}
/* MS of sound of ITEM. */
static void
speak(Call *c, const gchar *item, const gchar *words, guint ms)
{
	g_autofree guint8 *raw = g_malloc0(ms * 48);
	g_autofree gchar *base64 = g_base64_encode(raw, ms * 48);
	g_autofree gchar *audio = g_strdup_printf(
		"{\"type\":\"response.output_audio.delta\",\"item_id\":\"%s\",\"content_index\":0,"
		"\"delta\":\"%s\"}",
		item, base64);
	g_autofree gchar *text = g_strdup_printf(
		"{\"type\":\"response.output_audio_transcript.delta\",\"item_id\":\"%s\","
		"\"delta\":\"%s\"}",
		item, words);
	tell(c, text);
	if (ms > 0)
		tell(c, audio);
}
static void
hear(Call *c, guint pieces)
{
	while (pieces-- > 0) {
		GTask *task;
		WAIT(!g_queue_is_empty(&c->speaker->held));
		task = g_queue_pop_head(&c->speaker->held);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		while (g_main_context_iteration(NULL, FALSE))
			;
	}
}
/* What the client sent, whole, as "a|b|". */
static gchar *
sent(Call *c)
{
	GString *all = g_string_new(NULL);
	guint i;
	for (i = 0; i < c->got->len; i++) {
		g_autofree gchar *one = json_to_string(g_ptr_array_index(c->got, i), FALSE);
		g_string_append_printf(all, "%s|", one);
	}
	return g_string_free(all, FALSE);
}
static void
assert_sent(Call *c, const gchar *expected)
{
	g_autofree gchar *all = sent(c);
	g_assert_cmpstr(all, ==, expected);
	g_ptr_array_set_size(c->got, 0);
}
static void
assert_log(Call *c, const gchar *expected)
{
	g_assert_cmpstr(c->log->str, ==, expected);
	g_string_truncate(c->log, 0);
}
static void
say(Call *c, const gchar *who, gint16 level, guint samples)
{
	g_autofree gint16 *raw = g_new(gint16, samples);
	g_autoptr(GBytes) pcm = NULL;
	guint i;
	for (i = 0; i < samples; i++)
		raw[i] = GINT16_TO_LE(level);
	pcm = g_bytes_new(raw, samples * 2);
	g_signal_emit_by_name(c->speaker, "audio", who, pcm);
}
#define CREATE "{\"type\":\"response.create\"}|"
#define DONE "{\"type\":\"response.done\",\"response\":{\"status\":\"completed\"}}"
#define CREATED "{\"type\":\"response.created\"}"

/* ---- */

static void
test_openai_session(Call *c, gconstpointer data)
{
	g_autoptr(AiTool) tool = ai_tool_new("ask", "Ask the agent");
	g_autofree gchar *all = NULL;
	ai_tool_add_parameter(tool, "question", "string", "What to ask", TRUE);
	ai_realtime_voice_add_tool(c->voice, tool);
	g_assert_true(ai_realtime_voice_start(c->voice, NULL));
	g_assert_false(ai_realtime_voice_start(c->voice, &c->error));
	g_assert_error(c->error, G_IO_ERROR, G_IO_ERROR_PENDING);
	WAIT(ai_realtime_voice_is_connected(c->voice));
	g_assert_cmpstr(c->auth, ==, "Bearer " KEY);
	g_assert_cmpstr(c->query, ==, "model=gpt-realtime-2.1");
	all = sent(c);
	g_assert_cmpstr(
		all, ==,
		"{\"type\":\"session.update\",\"session\":{\"type\":\"realtime\","
		"\"output_modalities\":[\"audio\"],\"instructions\":\"Be brief.\",\"audio\":{\"input\":{"
		"\"format\":{\"type\":\"audio/pcm\",\"rate\":24000},"
		"\"transcription\":{\"model\":\"gpt-live-transcribe\"},"
		"\"turn_detection\":{\"type\":\"semantic_vad\"}},"
		"\"output\":{\"format\":{\"type\":\"audio/pcm\",\"rate\":24000},\"voice\":\"marin\"}},"
		"\"tools\":[{\"type\":\"function\",\"name\":\"ask\",\"description\":\"Ask the agent\","
		"\"parameters\":{\"type\":\"object\",\"properties\":{\"question\":{\"type\":\"string\","
		"\"description\":\"What to ask\"}},\"required\":[\"question\"]}}]}}|");
}
static void
test_xai_session(Call *c, gconstpointer data)
{
	g_autofree gchar *all = NULL;
	g_autoptr(GBytes) image = g_bytes_new("x", 1);
	g_object_set(c->voice, "model", "a b&c", "transcription-model", "", NULL);
	g_assert_true(ai_realtime_voice_start(c->voice, NULL));
	WAIT(ai_realtime_voice_is_connected(c->voice));
	g_assert_cmpstr(c->query, ==, "model=a%20b%26c");
	all = sent(c);
	g_assert_cmpstr(all, ==,
					"{\"type\":\"session.update\",\"session\":{\"voice\":\"marin\","
					"\"instructions\":\"Be brief.\",\"turn_detection\":{\"type\":\"server_vad\"},"
					"\"audio\":{\"input\":{\"format\":{\"type\":\"audio/pcm\",\"rate\":24000}},"
					"\"output\":{\"format\":{\"type\":\"audio/pcm\",\"rate\":24000}}}}}|");
	g_assert_false(ai_realtime_voice_add_image(c->voice, "image/png", image, &c->error));
	g_assert_error(c->error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}
/* A caller speaks before it is ready, and is heard, once and in order. */
static void
test_early(Call *c, gconstpointer data)
{
	guint i;
	c->mute = TRUE;
	g_assert_true(ai_realtime_voice_start(c->voice, NULL));
	for (i = 0; i < 12; i++)
		say(c, "me", 300, 16000);
	ai_realtime_voice_add_text(c->voice, "assistant", "Earlier");
	ai_realtime_voice_respond(c->voice, "Greet them");
	WAIT(c->got->len == 1);
	g_assert_cmpuint(c->sound->len, ==, 0);
	g_ptr_array_set_size(c->got, 0);
	tell(c, "{\"type\":\"session.updated\"}");
	WAIT(c->got->len == 2);
	g_assert_cmpuint(c->sound->len, ==, 10 * 48000); /* ten seconds, not twelve */
	assert_sent(c, "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"message\","
				   "\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\","
				   "\"text\":\"Earlier\"}]}}|"
				   "{\"type\":\"response.create\",\"response\":{\"instructions\":"
				   "\"Greet them\"}}|");
}
/* 16 kHz becomes 24, whatever the pieces; one person is heard; mute is
 * silence of the same length. */
static void
test_sound(Call *c, gconstpointer data)
{
	const gint16 *out;
	start(c);
	say(c, "me", 3000, 1);
	say(c, "other", -3000, 100);
	say(c, "me", 3000, 2);
	say(c, "me", 3000, 3);
	settle(c);
	g_assert_cmpuint(c->sound->len, ==, 18); /* 6 samples in, 9 out */
	out = (const gint16 *)(gconstpointer)c->sound->data;
	g_assert_cmpint(GINT16_FROM_LE(out[0]), ==, 0);
	g_assert_cmpint(GINT16_FROM_LE(out[1]), ==, 2000);
	g_assert_cmpint(GINT16_FROM_LE(out[2]), ==, 3000);
	g_assert_cmpint(GINT16_FROM_LE(out[8]), ==, 3000);
	g_byte_array_set_size(c->sound, 0);
	g_object_set(c->voice, "muted", TRUE, NULL);
	say(c, "me", 3000, 4);
	settle(c);
	g_assert_cmpuint(c->sound->len, ==, 12);
	g_assert_cmpmem(c->sound->data, 12, "\0\0\0\0\0\0\0\0\0\0\0\0", 12);
	g_object_set(c->voice, "muted", FALSE, NULL);
	g_byte_array_set_size(c->sound, 0);
	g_signal_emit_by_name(c->speaker, "participant-left", "me");
	say(c, "other", 3000, 4);
	settle(c);
	g_assert_cmpuint(c->sound->len, ==, 12);
	g_object_set(c->voice, "participant", "me", NULL);
	say(c, "other", 3000, 4);
	settle(c);
	g_assert_cmpuint(c->sound->len, ==, 12);
}
static void
test_turn(Call *c, gconstpointer data)
{
	start(c);
	g_assert_cmpint(ai_realtime_voice_get_state(c->voice), ==, AI_VOICE_LISTENING);
	tell(c, "{\"type\":\"input_audio_buffer.speech_started\",\"item_id\":\"u1\"}");
	WAIT(ai_realtime_voice_get_state(c->voice) == AI_VOICE_TRANSCRIBING);
	tell(c, "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"u1\","
			"\"delta\":\"What \"}");
	tell(c, "{\"type\":\"conversation.item.input_audio_transcription.delta\",\"item_id\":\"u1\","
			"\"delta\":\"time\"}");
	tell(c, "{\"type\":\"input_audio_buffer.speech_stopped\",\"item_id\":\"u1\"}");
	WAIT(ai_realtime_voice_get_state(c->voice) == AI_VOICE_THINKING);
	tell(c, CREATED);
	speak(c, "r1", "Half ", 250);
	speak(c, "r1", "past.", 500);
	WAIT(ai_realtime_voice_get_state(c->voice) == AI_VOICE_SPEAKING);
	settle(c);
	g_assert_cmpuint(c->speaker->writes, ==, 4); /* and the rest waits here */
	g_assert_cmpuint(c->speaker->rate, ==, 24000);
	/* what the caller said, known only now */
	tell(c, "{\"type\":\"conversation.item.input_audio_transcription.completed\","
			"\"item_id\":\"u1\",\"transcript\":\" What time is it? \"}");
	tell(c, "{\"type\":\"response.done\",\"response\":{\"status\":\"completed\","
			"\"usage\":{\"input_tokens\":12,\"output_tokens\":34}}}");
	settle(c);
	assert_log(c, "saying:What |saying:What time|said:What time is it?|usage:12/34|");
	hear(c, 7);
	assert_log(c, ""); /* 750 ms in eight pieces, one to go */
	g_assert_cmpint(ai_realtime_voice_get_state(c->voice), ==, AI_VOICE_SPEAKING);
	hear(c, 1);
	assert_log(c, "reply:Half past.|");
	g_assert_cmpuint(c->speaker->bytes, ==, 750 * 48);
	g_assert_cmpint(ai_realtime_voice_get_state(c->voice), ==, AI_VOICE_LISTENING);
	g_assert_cmpuint(c->speaker->flushes, ==, 0);
	assert_sent(c, "");
}
/* Talked over: silence at once, the server hears how much was heard, and
 * what it still sends of that reply is not spoken. */
static void
test_barge_in(Call *c, gconstpointer data)
{
	start(c);
	tell(c, CREATED);
	speak(c, "r1", "One two three.", 1000);
	hear(c, 3);
	tell(c, "{\"type\":\"input_audio_buffer.speech_started\",\"item_id\":\"u1\"}");
	speak(c, "r1", "Four.", 500);
	settle(c);
	g_assert_cmpuint(c->speaker->flushes, ==, 1);
	g_assert_cmpuint(g_queue_get_length(&c->speaker->held), ==, 0);
	g_assert_cmpuint(c->speaker->writes, ==, 7);
	assert_log(c, "cut:One two three.|");
	assert_sent(c, "{\"type\":\"conversation.item.truncate\",\"item_id\":\"r1\","
				   "\"content_index\":0,\"audio_end_ms\":300}|");
	g_assert_cmpint(ai_realtime_voice_get_state(c->voice), ==, AI_VOICE_TRANSCRIBING);
	tell(c, "{\"type\":\"response.done\",\"response\":{\"status\":\"cancelled\"}}");
	tell(c, "{\"type\":\"input_audio_buffer.speech_stopped\"}");
	tell(c, CREATED);
	speak(c, "r2", "Sorry.", 100);
	tell(c, DONE);
	hear(c, 1);
	assert_log(c, "reply:Sorry.|");
}
/* All of it made already, and talked over while it was being spoken: the
 * next reply is not the one to drop. */
static void
test_barge_in_late(Call *c, gconstpointer data)
{
	start(c);
	tell(c, CREATED);
	speak(c, "r1", "One.", 1000);
	tell(c, DONE);
	hear(c, 1);
	tell(c, "{\"type\":\"input_audio_buffer.speech_started\",\"item_id\":\"u1\"}");
	/* a server that forgets to say so */
	speak(c, "r2", "Two.", 100);
	tell(c, DONE);
	settle(c);
	hear(c, 1);
	assert_log(c, "cut:One.|reply:Two.|");
}
static void
test_interrupt(Call *c, gconstpointer data)
{
	start(c);
	ai_realtime_voice_interrupt(c->voice); /* nothing to stop */
	tell(c, CREATED);
	speak(c, "r1", "One.", 1000);
	hear(c, 1);
	ai_realtime_voice_interrupt(c->voice);
	ai_realtime_voice_interrupt(c->voice);
	tell(c, "{\"type\":\"error\",\"error\":{\"code\":\"response_cancel_not_active\","
			"\"message\":\"no\"}}");
	settle(c);
	g_assert_cmpuint(c->errors, ==, 0);
	assert_log(c, "cut:One.|");
	if (data == NULL)
		assert_sent(c, "{\"type\":\"response.cancel\"}|"
					   "{\"type\":\"conversation.item.truncate\",\"item_id\":\"r1\","
					   "\"content_index\":0,\"audio_end_ms\":100}|");
	else
		assert_sent(c, ""); /* xAI documents neither */
}
/* xAI says what it has heard so far, and nothing when somebody starts. */
static void
test_xai_words(Call *c, gconstpointer data)
{
#define HEARD(item, text) \
	"{\"type\":\"conversation.item.input_audio_transcription.updated\",\"item_id\":\"" item \
	"\",\"transcript\":\"" text "\"}"
	start(c);
	tell(c, HEARD("u1", "What"));
	tell(c, HEARD("u1", "What time"));
	tell(c, CREATED);
	speak(c, "r1", "Half past.", 1000);
	hear(c, 1);
	tell(c, HEARD("u1", "What time?")); /* late, and no interruption */
	settle(c);
	g_assert_cmpuint(c->speaker->flushes, ==, 0);
	tell(c, HEARD("u2", "Stop"));
	settle(c);
	g_assert_cmpuint(c->speaker->flushes, ==, 1);
	assert_log(c, "saying:What|saying:What time|said:What time|saying:What time?|"
				  "cut:Half past.|saying:Stop|");
	assert_sent(c, "");
}
#define ASK(id) \
	"{\"type\":\"response.function_call_arguments.done\",\"call_id\":\"" id \
	"\",\"name\":\"ask\",\"arguments\":\"{}\"}"
#define ANSWER(id, text) \
	"{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"function_call_output\"," \
	"\"call_id\":\"" id "\",\"output\":\"" text "\"}}|"
static void
test_tools(Call *c, gconstpointer data)
{
	start(c);
	tell(c, CREATED);
	tell(c, ASK("c1"));
	tell(c, ASK("c2"));
	tell(c, ASK("c2")); /* said twice is asked once */
	settle(c);
	assert_log(c, "tool:c1:ask:{}|tool:c2:ask:{}|");
	/* while that response is still open nothing may be asked for */
	g_assert_true(ai_realtime_voice_answer_tool(c->voice, "c1", "one"));
	settle(c);
	assert_sent(c, ANSWER("c1", "one"));
	tell(c, DONE);
	WAIT(c->got->len == 1);
	assert_sent(c, CREATE);
	tell(c, CREATED);
	tell(c, DONE);
	settle(c);
	g_assert_cmpint(ai_realtime_voice_get_state(c->voice), ==, AI_VOICE_THINKING);
	g_assert_true(ai_realtime_voice_answer_tool(c->voice, "c2", "two"));
	g_assert_false(ai_realtime_voice_answer_tool(c->voice, "c2", "again"));
	g_assert_false(ai_realtime_voice_answer_tool(c->voice, "c9", "never asked"));
	settle(c);
	assert_sent(c, ANSWER("c2", "two") CREATE);
}
/* Two answers together are one thing to say. */
static void
test_tools_together(Call *c, gconstpointer data)
{
	start(c);
	tell(c, CREATED);
	tell(c, ASK("c1"));
	tell(c, ASK("c2"));
	tell(c, DONE);
	settle(c);
	ai_realtime_voice_answer_tool(c->voice, "c1", "one");
	ai_realtime_voice_answer_tool(c->voice, "c2", "two");
	WAIT(c->got->len == 3);
	settle(c);
	assert_sent(c, ANSWER("c1", "one") ANSWER("c2", "two") CREATE);
}
/* An answer that arrives while the caller speaks waits, and is in what the
 * server says to them anyway. */
static void
test_tool_while_speaking(Call *c, gconstpointer data)
{
	start(c);
	tell(c, CREATED);
	tell(c, ASK("c1"));
	tell(c, DONE);
	tell(c, "{\"type\":\"input_audio_buffer.speech_started\",\"item_id\":\"u1\"}");
	settle(c);
	ai_realtime_voice_answer_tool(c->voice, "c1", "one");
	settle(c);
	assert_sent(c, ANSWER("c1", "one"));
	tell(c, "{\"type\":\"input_audio_buffer.speech_stopped\"}");
	tell(c, CREATED);
	tell(c, DONE);
	settle(c);
	assert_sent(c, "");
}
static void
test_image(Call *c, gconstpointer data)
{
	g_autoptr(GBytes) image = g_bytes_new("abc", 3);
	g_assert_false(ai_realtime_voice_add_image(c->voice, "image/jpeg", image, &c->error));
	g_assert_error(c->error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
	start(c);
	g_assert_true(ai_realtime_voice_add_image(c->voice, "image/jpeg", image, NULL));
	WAIT(c->got->len == 1);
	{
		g_autofree gchar *all = sent(c);
		g_assert_nonnull(strstr(all, "\"type\":\"input_image\""));
		g_assert_nonnull(strstr(all, "YWJj"));
	}
}
static void
assert_over(Call *c, gint code, const gchar *says)
{
	WAIT(c->errors == 1);
	g_assert_error(c->error, G_IO_ERROR, code);
	if (strstr(c->error->message, says) == NULL)
		g_error("'%s' does not say '%s'", c->error->message, says);
	g_assert_false(ai_realtime_voice_is_connected(c->voice));
	g_assert_cmpint(ai_realtime_voice_get_state(c->voice), ==, AI_VOICE_LISTENING);
}
/* The line drops in the middle of a word: silence, one error, and it can be
 * called again with nothing left from before. */
static void
test_dropped(Call *c, gconstpointer data)
{
	start(c);
	tell(c, CREATED);
	tell(c, ASK("c1"));
	speak(c, "r1", "One two.", 1000);
	hear(c, 1);
	soup_websocket_connection_close(c->ws, 1011, "gone " KEY);
	assert_over(c, G_IO_ERROR_CONNECTION_CLOSED, "hung up: gone");
	g_assert_cmpuint(c->speaker->flushes, ==, 1);
	assert_log(c, "tool:c1:ask:{}|cut:One two.|");
	g_assert_false(ai_realtime_voice_answer_tool(c->voice, "c1", "late"));
	say(c, "me", 1, 10);
	c->errors = 0;
	g_ptr_array_set_size(c->got, 0);
	g_clear_object(&c->ws);
	start(c);
	g_assert_cmpuint(c->connections, ==, 2);
	settle(c);
	assert_sent(c, "");
	speak(c, "r2", "Hello.", 100);
	tell(c, DONE);
	hear(c, 1);
	assert_log(c, "reply:Hello.|");
}
static void
test_stop(Call *c, gconstpointer data)
{
	start(c);
	speak(c, "r1", "One two.", 1000);
	hear(c, 1);
	ai_realtime_voice_stop(c->voice);
	ai_realtime_voice_stop(c->voice);
	g_assert_false(ai_realtime_voice_is_connected(c->voice));
	assert_log(c, "cut:One two.|");
	WAIT(soup_websocket_connection_get_state(c->ws) == SOUP_WEBSOCKET_STATE_CLOSED);
	g_assert_cmpuint(c->errors, ==, 0);
	/* stopped before it connected */
	g_assert_true(ai_realtime_voice_start(c->voice, NULL));
	ai_realtime_voice_stop(c->voice);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_cmpuint(c->errors, ==, 0);
}
static void
test_refused(Call *c, gconstpointer data)
{
	g_autofree gchar *base = g_strndup(c->url, strlen(c->url) - strlen("voice"));
	g_autofree gchar *url = g_strconcat(base, "refuse", NULL);
	g_object_set(c->voice, "url", url, NULL);
	g_assert_true(ai_realtime_voice_start(c->voice, NULL));
	assert_over(c, G_IO_ERROR_PERMISSION_DENIED, "401");
}
static void
test_never_ready(Call *c, gconstpointer data)
{
	c->mute = TRUE;
	g_object_set(c->voice, "timeout-ms", 50, NULL);
	g_assert_true(ai_realtime_voice_start(c->voice, NULL));
	assert_over(c, G_IO_ERROR_TIMED_OUT, "ready in time");
}
/* Settings it will not have are the end of it before it is ready, and an
 * error in the conversation is not. */
static void
test_errors(Call *c, gconstpointer data)
{
#define BAD "{\"type\":\"error\",\"error\":{\"code\":\"x\",\"message\":\"no such voice " KEY "\"}}"
	c->mute = TRUE;
	g_assert_true(ai_realtime_voice_start(c->voice, NULL));
	WAIT(c->got->len == 1);
	tell(c, BAD);
	assert_over(c, G_IO_ERROR_FAILED, "no such voice");
	c->mute = FALSE;
	c->errors = 0;
	start(c);
	tell(c, BAD);
	WAIT(c->errors == 1);
	g_assert_true(ai_realtime_voice_is_connected(c->voice));
	tell(c, "{\"type\":\"response.done\",\"response\":{\"status\":\"failed\",\"status_details\":"
			"{\"error\":{\"message\":\"quota " KEY "\"}}}}");
	WAIT(c->errors == 2);
	g_assert_nonnull(strstr(c->error->message, "could not answer: quota"));
	tell(c, "{\"type\":\"something.new\"}");
	c->errors = 0;
	tell(c, "not json");
	assert_over(c, G_IO_ERROR_INVALID_DATA, "not a message");
}
static void
test_bad_settings(Call *c, gconstpointer data)
{
	g_autoptr(AiRealtimeVoice) native = ai_realtime_voice_new(
		AI_AUDIO_TRANSPORT(c->speaker), AI_SPEECH_PROTOCOL_NATIVE);
	g_assert_false(ai_realtime_voice_start(native, &c->error));
	g_assert_error(c->error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
	g_clear_error(&c->error);
	g_object_set(c->voice, "api-key", "two words", NULL);
	g_assert_false(ai_realtime_voice_start(c->voice, &c->error));
	g_assert_error(c->error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_clear_error(&c->error);
	/* and is not left half started */
	g_object_set(c->voice, "api-key", NULL, NULL);
	start(c);
	g_assert_null(c->auth);
}
/* Unreferenced from inside its own signal. */
static void
drop_voice(AiRealtimeVoice *v, const gchar *text, gboolean final, gpointer data)
{
	Call *c = data;
	g_object_unref(c->voice);
	c->voice = NULL;
}
static void
test_dropped_by_handler(Call *c, gconstpointer data)
{
	start(c);
	g_signal_connect(c->voice, "transcript", G_CALLBACK(drop_voice), c);
	tell(c, "{\"type\":\"conversation.item.input_audio_transcription.completed\","
			"\"item_id\":\"u1\",\"transcript\":\"bye\"}");
	WAIT(c->voice == NULL);
	WAIT(soup_websocket_connection_get_state(c->ws) == SOUP_WEBSOCKET_STATE_CLOSED);
	c->voice = ai_realtime_voice_new(AI_AUDIO_TRANSPORT(c->speaker), AI_SPEECH_PROTOCOL_OPENAI);
}

#define CASE(path, func, data) \
	g_test_add("/voice/realtime/" path, Call, data, setup, func, teardown)
int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	CASE("openai/session", test_openai_session, NULL);
	CASE("openai/turn", test_turn, NULL);
	CASE("openai/barge-in", test_barge_in, NULL);
	CASE("openai/barge-in-late", test_barge_in_late, NULL);
	CASE("openai/interrupt", test_interrupt, NULL);
	CASE("openai/image", test_image, NULL);
	CASE("xai/session", test_xai_session, "xai");
	CASE("xai/words", test_xai_words, "xai");
	CASE("xai/interrupt", test_interrupt, "xai");
	CASE("early", test_early, NULL);
	CASE("sound", test_sound, NULL);
	CASE("tools", test_tools, NULL);
	CASE("tools-together", test_tools_together, NULL);
	CASE("tool-while-speaking", test_tool_while_speaking, NULL);
	CASE("dropped", test_dropped, NULL);
	CASE("stop", test_stop, NULL);
	CASE("refused", test_refused, NULL);
	CASE("never-ready", test_never_ready, NULL);
	CASE("errors", test_errors, NULL);
	CASE("bad-settings", test_bad_settings, NULL);
	CASE("dropped-by-handler", test_dropped_by_handler, NULL);
	return g_test_run();
}
