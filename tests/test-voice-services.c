/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* OpenAI-style and xAI speech services, against a server on loopback. */
#include <ai-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#define KEY "sk-test-0123456789abcdef"

typedef struct {
	SoupServer *server;
	gchar *base; /* http://127.0.0.1:PORT */
	/* what it answers with */
	guint status;
	const gchar *type, *redirect;
	GPtrArray *chunks; /* GBytes, sent one at a time */
	guint next;
	gboolean stall;
	/* what it was asked */
	guint requests;
	gchar *auth, *content_type, *query;
	GBytes *body;
	/* what came out */
	GByteArray *pcm;
	guint rate;
	GPtrArray *words; /* "partial:x" or "final:x" */
	GError *error;
	gboolean done;
	/* the websocket */
	SoupWebsocketConnection *ws;
	const gchar *const *script; /* sent once audio.done arrives */
	guint binary, last_binary;
	gboolean no_greeting;
} Svc;

static void
send_next(SoupServerMessage *msg, gpointer data)
{
	Svc *s = data;
	SoupMessageBody *body = soup_server_message_get_response_body(msg);
	if (s->stall)
		return;
	if (s->next < s->chunks->len)
		soup_message_body_append_bytes(body, g_ptr_array_index(s->chunks, s->next++));
	else
		soup_message_body_complete(body);
	soup_server_message_unpause(msg);
}
static void
keep_request(Svc *s, SoupServerMessage *msg)
{
	SoupMessageHeaders *h = soup_server_message_get_request_headers(msg);
	s->requests++;
	g_free(s->auth);
	g_free(s->content_type);
	g_free(s->query);
	s->auth = g_strdup(soup_message_headers_get_one(h, "Authorization"));
	s->content_type = g_strdup(soup_message_headers_get_one(h, "Content-Type"));
	s->query = g_strdup(g_uri_get_query(soup_server_message_get_uri(msg)));
	g_clear_pointer(&s->body, g_bytes_unref);
	s->body = soup_message_body_flatten(soup_server_message_get_request_body(msg));
}
static void
on_http(SoupServer *server, SoupServerMessage *msg, const gchar *path, GHashTable *query,
		gpointer data)
{
	Svc *s = data;
	SoupMessageHeaders *h = soup_server_message_get_response_headers(msg);
	keep_request(s, msg);
	if (s->redirect != NULL) {
		/* 303 is the one libsoup follows for a POST. */
		soup_server_message_set_redirect(msg, 303, s->redirect);
		return;
	}
	soup_server_message_set_status(msg, s->status, NULL);
	if (s->type != NULL)
		soup_message_headers_replace(h, "Content-Type", s->type);
	soup_message_headers_set_encoding(h, SOUP_ENCODING_CHUNKED);
	s->next = 0;
	g_signal_connect(msg, "wrote-headers", G_CALLBACK(send_next), s);
	g_signal_connect(msg, "wrote-chunk", G_CALLBACK(send_next), s);
}
static void
on_ws_message(SoupWebsocketConnection *ws, gint type, GBytes *bytes, gpointer data)
{
	Svc *s = data;
	gsize n;
	const gchar *raw = g_bytes_get_data(bytes, &n);
	guint i;
	if (type == SOUP_WEBSOCKET_DATA_BINARY) {
		s->binary++;
		s->last_binary = (guint)n;
		return;
	}
	g_assert_cmpmem(raw, n, "{\"type\":\"audio.done\"}", 21);
	for (i = 0; s->script != NULL && s->script[i] != NULL; i++)
		soup_websocket_connection_send_text(ws, s->script[i]);
}
static void
on_ws(SoupServer *server, SoupServerMessage *msg, const gchar *path,
	  SoupWebsocketConnection *ws, gpointer data)
{
	Svc *s = data;
	keep_request(s, msg);
	g_set_object(&s->ws, ws);
	g_signal_connect(ws, "message", G_CALLBACK(on_ws_message), s);
	if (!s->no_greeting)
		soup_websocket_connection_send_text(ws, "{\"type\":\"transcript.created\"}");
}
static void
on_ws_refuse(SoupServer *server, SoupServerMessage *msg, const gchar *path,
			 GHashTable *query, gpointer data)
{
	keep_request(data, msg);
	soup_server_message_set_status(msg, 401, NULL);
}
static void
setup(Svc *s, gconstpointer data)
{
	GSList *uris;
	memset(s, 0, sizeof *s);
	s->server = soup_server_new(NULL, NULL);
	g_assert_true(soup_server_listen_local(s->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
	uris = soup_server_get_uris(s->server);
	s->base = g_uri_to_string(uris->data);
	s->base[strlen(s->base) - 1] = '\0';
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	s->status = 200;
	s->chunks = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
	s->words = g_ptr_array_new_with_free_func(g_free);
	s->pcm = g_byte_array_new();
	soup_server_add_handler(s->server, "/speech", on_http, s, NULL);
	soup_server_add_websocket_handler(s->server, "/stt", NULL, NULL, on_ws, s, NULL);
	soup_server_add_handler(s->server, "/refuse", on_ws_refuse, s, NULL);
}
static void
teardown(Svc *s, gconstpointer data)
{
	g_clear_object(&s->ws);
	soup_server_disconnect(s->server);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_object_unref(s->server);
	g_ptr_array_unref(s->chunks);
	g_ptr_array_unref(s->words);
	g_byte_array_unref(s->pcm);
	g_clear_pointer(&s->body, g_bytes_unref);
	g_clear_error(&s->error);
	g_free(s->base);
	g_free(s->auth);
	g_free(s->content_type);
	g_free(s->query);
}
static void
wait_for(gboolean *flag)
{
	gint64 limit = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (!*flag) {
		if (g_get_monotonic_time() > limit)
			g_error("nothing happened in 30 s");
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	}
}
static void
chunk(Svc *s, gconstpointer data, gsize n)
{
	g_ptr_array_add(s->chunks, g_bytes_new(data, n));
}
/* No secret in anything a person or a log could see. */
static void
assert_error(Svc *s, gint code, const gchar *part)
{
	g_assert_error(s->error, G_IO_ERROR, code);
	if (strstr(s->error->message, part) == NULL)
		g_error("'%s' does not say '%s'", s->error->message, part);
	g_assert_null(strstr(s->error->message, KEY));
}

/* ---- text to speech ---- */
static void
on_audio(AiSpeechSynthesizer *tts, GBytes *pcm, guint rate, gpointer data)
{
	Svc *s = data;
	g_assert_cmpuint(g_bytes_get_size(pcm) % 2, ==, 0);
	s->rate = rate;
	g_byte_array_append(s->pcm, g_bytes_get_data(pcm, NULL), g_bytes_get_size(pcm));
}
static void
on_synthesized(GObject *source, GAsyncResult *result, gpointer data)
{
	Svc *s = data;
	gboolean ok =
		ai_speech_synthesizer_synthesize_finish(AI_SPEECH_SYNTHESIZER(source), result, &s->error);
	g_assert_cmpint(ok, ==, s->error == NULL);
	s->done = TRUE;
}
static AiHttpSynthesizer *
tts_new(Svc *s, AiSpeechProtocol protocol)
{
	g_autofree gchar *url = g_strconcat(s->base, "/speech", NULL);
	AiHttpSynthesizer *tts = ai_http_synthesizer_new(url);
	g_object_set(tts, "protocol", protocol, "api-key", KEY "\n", "voice", "ara", NULL);
	g_signal_connect(tts, "audio", G_CALLBACK(on_audio), s);
	return tts;
}
static void
speak(Svc *s, AiHttpSynthesizer *tts, GCancellable *cancel)
{
	s->done = FALSE;
	ai_speech_synthesizer_synthesize_async(AI_SPEECH_SYNTHESIZER(tts), "Say \"hi\"", cancel,
										   on_synthesized, s);
}
static void
assert_body(Svc *s, const gchar *expected)
{
	g_autoptr(JsonNode) want = json_from_string(expected, NULL);
	gsize n;
	const gchar *raw = g_bytes_get_data(s->body, &n);
	g_autofree gchar *text = g_strndup(raw, n);
	g_autoptr(JsonNode) got = json_from_string(text, NULL);
	g_assert_nonnull(want);
	if (got == NULL || !json_node_equal(want, got))
		g_error("asked %s, expected %s", text, expected);
}
/* Samples cut at an odd byte are put back together and played on the way. */
static void
test_tts_pcm(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_OPENAI);
	g_autofree gchar *key = NULL, *bearer = g_strdup("Bearer " KEY);
	GParamSpec *spec = g_object_class_find_property(G_OBJECT_GET_CLASS(tts), "api-key");
	g_object_set(tts, "model", "kokoro", "speed", 1.5, "instructions", "Softly.", NULL);
	chunk(s, "\1\2\3", 3);
	chunk(s, "\4", 1);
	chunk(s, "\5\6\7\10\11", 5); /* and one byte that is half a sample */
	speak(s, tts, NULL);
	wait_for(&s->done);
	g_assert_no_error(s->error);
	g_assert_cmpmem(s->pcm->data, s->pcm->len, "\1\2\3\4\5\6\7\10", 8);
	g_assert_cmpuint(s->rate, ==, 24000);
	g_assert_cmpstr(s->auth, ==, bearer);
	g_assert_false(spec->flags & G_PARAM_READABLE);
	assert_body(s, "{\"input\":\"Say \\\"hi\\\"\",\"model\":\"kokoro\",\"voice\":\"ara\","
				   "\"instructions\":\"Softly.\",\"response_format\":\"pcm\",\"speed\":1.5}");
}
static void
test_tts_xai(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_XAI);
	const gchar *json = "{\"audio\":\"AQIDBA==\",\"content_type\":\"audio/pcm\"}";
	if (data != NULL) { /* the form its reference documents, not its examples */
		s->type = "application/json";
		chunk(s, json, 20);
		chunk(s, json + 20, strlen(json) - 20);
	} else
		chunk(s, "\1\2\3\4", 4);
	g_object_set(tts, "language", data != NULL ? "sv" : NULL, "sample-rate", 16000, NULL);
	speak(s, tts, NULL);
	wait_for(&s->done);
	g_assert_no_error(s->error);
	g_assert_cmpmem(s->pcm->data, s->pcm->len, "\1\2\3\4", 4);
	g_assert_cmpuint(s->rate, ==, 16000);
	assert_body(s, data != NULL
					   ? "{\"text\":\"Say \\\"hi\\\"\",\"language\":\"sv\",\"voice_id\":\"ara\","
						 "\"output_format\":{\"codec\":\"pcm\",\"sample_rate\":16000}}"
					   : "{\"text\":\"Say \\\"hi\\\"\",\"language\":\"en\",\"voice_id\":\"ara\","
						 "\"output_format\":{\"codec\":\"pcm\",\"sample_rate\":16000}}");
}
/* RIFF, a LIST chunk of odd length to step over, fmt, data. */
static GByteArray *
wav(guint channels, guint bits, guint32 data_size)
{
	GByteArray *b = g_byte_array_new();
	guint8 fmt[24] = {'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 0, 0, 0x22, 0x56, 0, 0};
	guint8 head[8] = {'d', 'a', 't', 'a'};
	fmt[10] = (guint8)channels;
	fmt[22] = (guint8)bits;
	head[4] = data_size & 255;
	head[5] = (data_size >> 8) & 255;
	head[6] = (data_size >> 16) & 255;
	head[7] = (data_size >> 24) & 255;
	g_byte_array_append(b, (const guint8 *)"RIFF\0\0\0\0WAVELIST\3\0\0\0abc\0", 24);
	g_byte_array_append(b, fmt, 24);
	g_byte_array_append(b, head, 8);
	return b;
}
static void
test_tts_wav(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_OPENAI);
	gboolean streamed = data != NULL; /* the server does not know the length */
	g_autoptr(GByteArray) b = wav(1, 16, streamed ? 0xffffffffu : 4);
	guint i;
	g_byte_array_append(b, (const guint8 *)"\1\2\3\4", 4);
	if (!streamed) /* a trailer is not sound */
		g_byte_array_append(b, (const guint8 *)"LIST", 4);
	if (streamed) /* a header can arrive in any number of pieces */
		for (i = 0; i < b->len; i++)
			chunk(s, b->data + i, 1);
	else
		chunk(s, b->data, b->len);
	g_object_set(tts, "response-format", "wav", NULL);
	speak(s, tts, NULL);
	wait_for(&s->done);
	g_assert_no_error(s->error);
	g_assert_cmpmem(s->pcm->data, s->pcm->len, "\1\2\3\4", 4);
	g_assert_cmpuint(s->rate, ==, 22050);
}
typedef struct {
	const gchar *name, *type, *body, *says;
	gint length; /* -1: a string */
	guint status;
	gint code;
} Bad;
static const Bad bad_tts[] = {
	{"refused", "application/json", "{\"error\":{\"message\":\"Bad key " KEY " given\"}}",
	 "401: Bad key [key] given", -1, 401, G_IO_ERROR_PERMISSION_DENIED},
	{"refused-text", "text/plain", "no such\nvoice", "404: no such voice", -1, 404,
	 G_IO_ERROR_FAILED},
	{"refused-page", "text/html", "<html>oops</html>", "status 502", -1, 502, G_IO_ERROR_FAILED},
	{"empty", NULL, "", "no audio", 0, 200, G_IO_ERROR_INVALID_DATA},
	{"compressed", "audio/mpeg", "ID3\4\0\0", "response-format", 6, 200, G_IO_ERROR_NOT_SUPPORTED},
	{"json-error", "application/json", "{\"error\":\"out of credit\"}", "out of credit", -1, 200,
	 G_IO_ERROR_INVALID_DATA},
	{"json-garbage", "application/json", "{", "malformed JSON", -1, 200, G_IO_ERROR_INVALID_DATA},
	{"wav-cut-short", NULL, "RIFF\0\0\0\0WAVEfmt ", "before its audio", 16, 200,
	 G_IO_ERROR_PARTIAL_INPUT},
	{"wav-not-one", NULL, "RIFF\0\0\0\0AVI LIST", "malformed WAV", 16, 200,
	 G_IO_ERROR_INVALID_DATA},
	{"wav-huge-chunk", NULL, "RIFF\0\0\0\0WAVELIST\377\377\377\377", "malformed WAV", 20, 200,
	 G_IO_ERROR_INVALID_DATA}};
static void
test_tts_bad(Svc *s, gconstpointer data)
{
	const Bad *bad = data;
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_OPENAI);
	s->status = bad->status;
	s->type = bad->type;
	if (*bad->body != '\0')
		chunk(s, bad->body, bad->length < 0 ? strlen(bad->body) : (gsize)bad->length);
	speak(s, tts, NULL);
	wait_for(&s->done);
	assert_error(s, bad->code, bad->says);
	g_assert_cmpuint(s->pcm->len, ==, 0);
}
static void
test_tts_wav_stereo(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_OPENAI);
	g_autoptr(GByteArray) b = wav(2, 16, 4);
	chunk(s, b->data, b->len);
	speak(s, tts, NULL);
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_NOT_SUPPORTED, "2 channels at 22050 Hz");
}
/* A key is not carried off to wherever the server points. */
static void
test_tts_redirect(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_OPENAI);
	s->redirect = "/speech";
	speak(s, tts, NULL);
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_FAILED, "303");
	g_assert_cmpuint(s->requests, ==, 1);
}
static void
test_tts_timeout(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_OPENAI);
	s->stall = TRUE;
	g_object_set(tts, "timeout-ms", 30, NULL);
	speak(s, tts, NULL);
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_TIMED_OUT, "TTS");
}
static void
test_tts_cancel(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_OPENAI);
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	s->stall = TRUE;
	speak(s, tts, cancel);
	while (s->requests == 0)
		g_main_context_iteration(NULL, TRUE);
	g_cancellable_cancel(cancel);
	wait_for(&s->done);
	g_assert_error(s->error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	/* and is ready for the next line */
	g_clear_error(&s->error);
	s->stall = FALSE;
	chunk(s, "\1\2", 2);
	speak(s, tts, NULL);
	wait_for(&s->done);
	g_assert_no_error(s->error);
	g_assert_cmpuint(s->pcm->len, ==, 2);
}
/* A key that would start a header of its own is never sent. */
static void
test_bad_key(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpSynthesizer) tts = tts_new(s, AI_SPEECH_PROTOCOL_OPENAI);
	g_autoptr(AiHttpRecognizer) stt = ai_http_recognizer_new(s->base);
	g_object_set(tts, "api-key", "abc\r\nX-Evil: 1", NULL);
	g_object_set(stt, "api-key", "abc def", NULL);
	speak(s, tts, NULL);
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_INVALID_ARGUMENT, "no key can have");
	g_assert_null(strstr(s->error->message, "abc"));
	g_clear_error(&s->error);
	g_assert_false(ai_speech_recognizer_begin(AI_SPEECH_RECOGNIZER(stt), "a", &s->error));
	assert_error(s, G_IO_ERROR_INVALID_ARGUMENT, "no key can have");
	g_assert_cmpuint(s->requests, ==, 0);
}

/* ---- speech to text ---- */
static void
on_transcript(AiSpeechRecognizer *stt, const gchar *speaker, const gchar *text,
			  gboolean final, gpointer data)
{
	Svc *s = data;
	g_ptr_array_add(s->words, g_strdup_printf("%s%s:%s", g_str_equal(speaker, "a") ? "" : speaker,
											  final ? "final" : "partial", text));
	s->done |= final;
}
static void
on_stt_error(AiSpeechRecognizer *stt, const gchar *speaker, GError *error, gpointer data)
{
	Svc *s = data;
	g_assert_null(s->error);
	s->error = g_error_copy(error);
	s->done = TRUE;
}
static void
listen(Svc *s, gpointer stt)
{
	g_signal_connect(stt, "transcript", G_CALLBACK(on_transcript), s);
	g_signal_connect(stt, "error", G_CALLBACK(on_stt_error), s);
	g_object_set(stt, "api-key", KEY, NULL);
}
/* MS milliseconds of sound from SPEAKER, 10 at a time. */
static void
say(gpointer stt, const gchar *speaker, guint ms)
{
	guint8 raw[320];
	g_autoptr(GBytes) pcm = NULL;
	memset(raw, 7, sizeof raw);
	pcm = g_bytes_new(raw, sizeof raw);
	for (; ms > 0; ms -= 10)
		g_assert_true(ai_speech_recognizer_feed(AI_SPEECH_RECOGNIZER(stt), speaker, pcm, NULL));
}
static void
begin(gpointer stt, const gchar *speaker)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(ai_speech_recognizer_begin(AI_SPEECH_RECOGNIZER(stt), speaker, &error));
	g_assert_no_error(error);
}
static void
assert_words(Svc *s, const gchar *expected)
{
	g_autofree gchar *got = NULL;
	g_ptr_array_add(s->words, NULL);
	got = g_strjoinv("|", (gchar **)s->words->pdata);
	g_ptr_array_set_size(s->words, s->words->len - 1);
	g_assert_cmpstr(got, ==, expected);
}
static AiHttpRecognizer *
upload_stt(Svc *s)
{
	g_autofree gchar *url = g_strconcat(s->base, "/speech", NULL);
	AiHttpRecognizer *stt = ai_http_recognizer_new(url);
	listen(s, stt);
	s->type = "application/json";
	return stt;
}
static void
test_stt_upload(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpRecognizer) stt = upload_stt(s);
	g_autoptr(SoupMessageHeaders) h = soup_message_headers_new(SOUP_MESSAGE_HEADERS_REQUEST);
	g_autoptr(SoupMultipart) form = NULL;
	g_autoptr(GString) names = g_string_new(NULL);
	SoupMessageHeaders *part;
	GBytes *body = NULL;
	gint i;
	g_object_set(stt, "model", "whisper-1", "language", "en", "prompt", "Clawtilla", NULL);
	chunk(s, "{\"text\":\" Hello \\u00e5sa\\n\"}", 28);
	begin(stt, "a");
	g_assert_false(ai_speech_recognizer_begin(AI_SPEECH_RECOGNIZER(stt), "a", NULL));
	say(stt, "a", 50);
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	wait_for(&s->done);
	g_assert_no_error(s->error);
	assert_words(s, "final:Hello \303\245sa");
	g_assert_cmpstr(s->auth, ==, "Bearer " KEY);
	soup_message_headers_replace(h, "Content-Type", s->content_type);
	form = soup_multipart_new_from_message(h, s->body);
	g_assert_nonnull(form);
	for (i = 0; i < soup_multipart_get_length(form); i++) {
		g_autoptr(GHashTable) params = NULL;
		g_assert_true(soup_multipart_get_part(form, i, &part, &body));
		g_assert_true(soup_message_headers_get_content_disposition(part, NULL, &params));
		g_string_append_printf(names, "%s ", (gchar *)g_hash_table_lookup(params, "name"));
	}
	g_assert_cmpstr(names->str, ==, "model language prompt response_format file ");
	/* 50 ms at 16 kHz behind a header that says so */
	g_assert_cmpuint(g_bytes_get_size(body), ==, 44 + 1600);
	g_assert_cmpmem((const guint8 *)g_bytes_get_data(body, NULL) + 24, 4, "\200\076\0\0", 4);
	g_assert_cmpmem((const guint8 *)g_bytes_get_data(body, NULL) + 40, 4, "\100\006\0\0", 4);
	/* the same speaker can go again */
	begin(stt, "a");
}
static void
test_stt_upload_partial(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpRecognizer) stt = upload_stt(s);
	g_object_set(stt, "partial-interval-ms", 100, NULL);
	chunk(s, "{\"text\":\"so far\"}", 17);
	begin(stt, "a");
	say(stt, "a", 90);
	g_assert_cmpuint(s->requests, ==, 0);
	say(stt, "a", 300); /* one in flight at a time */
	while (s->words->len == 0)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(s->requests, ==, 1);
	assert_words(s, "partial:so far");
	/* a partial still out when the caller stops is not waited for */
	say(stt, "a", 100);
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	wait_for(&s->done);
	assert_words(s, "partial:so far|final:so far");
	g_assert_no_error(s->error);
}
/* A partial that fails says nothing; the utterance does. */
static void
test_stt_upload_partial_fails(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpRecognizer) stt = upload_stt(s);
	gint64 limit = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	g_object_set(stt, "partial-interval-ms", 10, NULL);
	s->status = 500;
	begin(stt, "a");
	say(stt, "a", 10);
	/* the second one goes out only once the first has failed */
	while (s->requests < 2 && g_get_monotonic_time() < limit) {
		say(stt, "a", 10);
		g_main_context_iteration(NULL, TRUE);
	}
	g_assert_cmpuint(s->requests, ==, 2);
	g_assert_null(s->error);
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_FAILED, "STT HTTP status 500");
	assert_words(s, "");
}
static const Bad bad_stt[] = {
	{"refused", "application/json", "{\"message\":\"key " KEY " expired\"}", "key [key] expired",
	 -1, 403, G_IO_ERROR_PERMISSION_DENIED},
	{"no-text", "application/json", "{\"words\":[]}", "no transcript", -1, 200,
	 G_IO_ERROR_INVALID_DATA},
	{"garbage", "text/plain", "hello", "no transcript", -1, 200, G_IO_ERROR_INVALID_DATA}};
static void
test_stt_upload_bad(Svc *s, gconstpointer data)
{
	const Bad *bad = data;
	g_autoptr(AiHttpRecognizer) stt = upload_stt(s);
	s->status = bad->status;
	s->type = bad->type;
	chunk(s, bad->body, strlen(bad->body));
	begin(stt, "a");
	say(stt, "a", 10);
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	wait_for(&s->done);
	assert_error(s, bad->code, bad->says);
	assert_words(s, "");
}
static void
test_stt_upload_timeout(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpRecognizer) stt = upload_stt(s);
	s->stall = TRUE;
	g_object_set(stt, "timeout-ms", 30, NULL);
	begin(stt, "a");
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_TIMED_OUT, "STT");
}
/* Cancelled, then the same speaker again: only the second is heard. */
static void
test_stt_upload_cancel(Svc *s, gconstpointer data)
{
	g_autoptr(AiHttpRecognizer) stt = upload_stt(s);
	chunk(s, "{\"text\":\"second\"}", 17);
	s->stall = TRUE;
	begin(stt, "a");
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	while (s->requests == 0)
		g_main_context_iteration(NULL, TRUE);
	ai_speech_recognizer_cancel(AI_SPEECH_RECOGNIZER(stt), "a");
	s->stall = FALSE;
	begin(stt, "a");
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	wait_for(&s->done);
	g_assert_no_error(s->error);
	assert_words(s, "final:second");
}
static AiWebsocketRecognizer *
xai_stt(Svc *s, const gchar *path)
{
	g_autofree gchar *url = g_strconcat("ws", s->base + 4, path, NULL);
	AiWebsocketRecognizer *stt = ai_websocket_recognizer_new(url);
	g_object_set(stt, "protocol", AI_SPEECH_PROTOCOL_XAI, "language", "pt-BR", NULL);
	listen(s, stt);
	return stt;
}
typedef struct {
	const gchar *name, *expected;
	const gchar *script[8];
} Stream;
static const Stream streams[] = {
	/* pieces that carry only their own words */
	{"pieces", "partial:hel|partial:hello|partial:hello there|partial:Hello there.|final:Hello there.",
	 {"{\"type\":\"transcript.partial\",\"text\":\"hel\",\"is_final\":false}",
	  "{\"type\":\"transcript.partial\",\"text\":\"hello\",\"is_final\":true}",
	  "{\"type\":\"transcript.partial\",\"text\":\"there\",\"is_final\":false}",
	  "{\"type\":\"transcript.partial\",\"text\":\"Hello there.\",\"is_final\":true,"
	  "\"speech_final\":true}",
	  "{\"type\":\"transcript.done\",\"duration\":1.5}", NULL}},
	/* pieces that repeat what came before */
	{"cumulative", "partial:one|partial:one two|partial:one two|final:one two",
	 {"{\"type\":\"transcript.partial\",\"text\":\"one\",\"is_final\":true}",
	  "{\"type\":\"transcript.partial\",\"text\":\"one two\",\"is_final\":false}",
	  "{\"type\":\"transcript.partial\",\"text\":\"one two\",\"is_final\":true}",
	  "{\"type\":\"transcript.done\",\"text\":\"\",\"duration\":1}", NULL}},
	/* two utterances in one breath, and a closing text that has both */
	{"two-utterances", "partial:Wait.|partial:Wait. No.|final:Wait. No, stop.",
	 {"{\"type\":\"transcript.partial\",\"text\":\"Wait.\",\"speech_final\":true}",
	  "{\"type\":\"session.note\"}",
	  "{\"type\":\"transcript.partial\",\"text\":\"No.\",\"speech_final\":true}",
	  "{\"type\":\"transcript.done\",\"text\":\"Wait. No, stop.\"}", NULL}},
	/* a sniff */
	{"nothing", "final:", {"{\"type\":\"transcript.done\",\"duration\":0.2}", NULL}}};
static void
test_xai_stream(Svc *s, gconstpointer data)
{
	const Stream *stream = data;
	g_autoptr(AiWebsocketRecognizer) stt = xai_stt(s, "/stt");
	s->script = stream->script;
	begin(stt, "a");
	say(stt, "a", 250);
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	wait_for(&s->done);
	g_assert_no_error(s->error);
	assert_words(s, stream->expected);
	g_assert_cmpstr(s->auth, ==, "Bearer " KEY);
	g_assert_cmpstr(s->query, ==,
					"sample_rate=16000&encoding=pcm&interim_results=true&language=pt-BR");
	/* 100 ms at a time, then what was left */
	g_assert_cmpuint(s->binary, ==, 3);
	g_assert_cmpuint(s->last_binary, ==, 1600);
}
static void
test_xai_error(Svc *s, gconstpointer data)
{
	static const gchar *const script[] = {
		"{\"type\":\"error\",\"message\":\"no credit for " KEY "\"}", NULL};
	g_autoptr(AiWebsocketRecognizer) stt = xai_stt(s, "/stt");
	s->script = script;
	begin(stt, "a");
	ai_speech_recognizer_end(AI_SPEECH_RECOGNIZER(stt), "a");
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_FAILED, "no credit for [key]");
}
static void
test_xai_refused(Svc *s, gconstpointer data)
{
	g_autoptr(AiWebsocketRecognizer) stt = xai_stt(s, "/refuse");
	begin(stt, "a");
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_PERMISSION_DENIED, "STT HTTP status 401");
}
static void
test_xai_never_ready(Svc *s, gconstpointer data)
{
	g_autoptr(AiWebsocketRecognizer) stt = xai_stt(s, "/stt");
	s->no_greeting = TRUE;
	g_object_set(stt, "timeout-ms", 60, NULL);
	begin(stt, "a");
	say(stt, "a", 100);
	wait_for(&s->done);
	assert_error(s, G_IO_ERROR_TIMED_OUT, "STT");
	g_assert_cmpuint(s->binary, ==, 0); /* nothing is sent before it is ready */
}
static void
test_openai_is_not_a_socket(Svc *s, gconstpointer data)
{
	g_autoptr(AiWebsocketRecognizer) stt = xai_stt(s, "/stt");
	g_object_set(stt, "protocol", AI_SPEECH_PROTOCOL_OPENAI, NULL);
	g_assert_false(ai_speech_recognizer_begin(AI_SPEECH_RECOGNIZER(stt), "a", &s->error));
	assert_error(s, G_IO_ERROR_NOT_SUPPORTED, "AiHttpRecognizer");
}

#define CASE(path, func, data) \
	g_test_add("/voice/services/" path, Svc, data, setup, func, teardown)
int
main(int argc, char **argv)
{
	guint i;
	g_test_init(&argc, &argv, NULL);
	CASE("tts-pcm", test_tts_pcm, NULL);
	CASE("tts-xai", test_tts_xai, NULL);
	CASE("tts-xai-json", test_tts_xai, "json");
	CASE("tts-wav", test_tts_wav, NULL);
	CASE("tts-wav-streamed", test_tts_wav, "streamed");
	CASE("tts-wav-stereo", test_tts_wav_stereo, NULL);
	for (i = 0; i < G_N_ELEMENTS(bad_tts); i++) {
		g_autofree gchar *path = g_strconcat("/voice/services/tts-", bad_tts[i].name, NULL);
		g_test_add(path, Svc, &bad_tts[i], setup, test_tts_bad, teardown);
	}
	CASE("tts-redirect", test_tts_redirect, NULL);
	CASE("tts-timeout", test_tts_timeout, NULL);
	CASE("tts-cancel", test_tts_cancel, NULL);
	CASE("bad-key", test_bad_key, NULL);
	CASE("stt-upload", test_stt_upload, NULL);
	CASE("stt-upload-partial", test_stt_upload_partial, NULL);
	CASE("stt-upload-partial-fails", test_stt_upload_partial_fails, NULL);
	for (i = 0; i < G_N_ELEMENTS(bad_stt); i++) {
		g_autofree gchar *path = g_strconcat("/voice/services/stt-upload-", bad_stt[i].name, NULL);
		g_test_add(path, Svc, &bad_stt[i], setup, test_stt_upload_bad, teardown);
	}
	CASE("stt-upload-timeout", test_stt_upload_timeout, NULL);
	CASE("stt-upload-cancel", test_stt_upload_cancel, NULL);
	for (i = 0; i < G_N_ELEMENTS(streams); i++) {
		g_autofree gchar *path = g_strconcat("/voice/services/xai-", streams[i].name, NULL);
		g_test_add(path, Svc, &streams[i], setup, test_xai_stream, teardown);
	}
	CASE("xai-error", test_xai_error, NULL);
	CASE("xai-refused", test_xai_refused, NULL);
	CASE("xai-never-ready", test_xai_never_ready, NULL);
	CASE("openai-is-not-a-socket", test_openai_is_not_a_socket, NULL);
	return g_test_run();
}
