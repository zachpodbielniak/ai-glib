/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Local speech, on the stand-in engine in fake-sherpa.c. */
#include <ai-glib.h>
#include <dlfcn.h>
#include <glib/gstdio.h>
#include <string.h>

typedef struct {
	gchar *root;
	GPtrArray *words;
	GByteArray *pcm;
	guint rate, pieces;
	GError *error;
	gboolean done;
	GThread *main;
} Local;
static gchar *fake;
static gint *fake_live, *fake_whole_decodes, *fake_held;

static void
setup(Local *l, gconstpointer data)
{
	memset(l, 0, sizeof *l);
	l->root = g_dir_make_tmp("ai-sherpa-XXXXXX", NULL);
	l->words = g_ptr_array_new_with_free_func(g_free);
	l->pcm = g_byte_array_new();
	l->main = g_thread_self();
	*fake_whole_decodes = 0;
}
static void
remove_tree(const gchar *path)
{
	g_autoptr(GDir) d = g_dir_open(path, 0, NULL);
	const gchar *name;
	while (d != NULL && (name = g_dir_read_name(d)) != NULL) {
		g_autofree gchar *child = g_build_filename(path, name, NULL);
		remove_tree(child);
	}
	g_remove(path);
}
static void
teardown(Local *l, gconstpointer data)
{
	gint64 limit = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	/* Whatever was being decoded ends by itself; nothing is left of it. */
	while (g_atomic_int_get(fake_live) != 0 && g_get_monotonic_time() < limit)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	g_assert_cmpint(g_atomic_int_get(fake_live), ==, 0);
	while (g_main_context_iteration(NULL, FALSE))
		;
	remove_tree(l->root);
	g_free(l->root);
	g_ptr_array_unref(l->words);
	g_byte_array_unref(l->pcm);
	g_clear_error(&l->error);
}
/* A model directory NAME with FILES, "a b c"; a trailing slash makes a
 * directory, and each file holds TEXT. */
static gchar *
model(Local *l, const gchar *name, const gchar *files, const gchar *text)
{
	gchar *dir = g_build_filename(l->root, name, NULL);
	g_auto(GStrv) each = g_strsplit(files, " ", -1);
	guint i;
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	for (i = 0; each[i] != NULL; i++) {
		g_autofree gchar *path = g_build_filename(dir, each[i], NULL);
		if (g_str_has_suffix(each[i], "/"))
			g_assert_cmpint(g_mkdir(path, 0700), ==, 0);
		else
			g_assert_true(g_file_set_contents(path, text, -1, NULL));
	}
	return dir;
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
assert_error(Local *l, gint code, const gchar *part)
{
	g_assert_error(l->error, G_IO_ERROR, code);
	if (strstr(l->error->message, part) == NULL)
		g_error("'%s' does not say '%s'", l->error->message, part);
	g_clear_error(&l->error);
}

/* ---- hearing ---- */
static void
on_transcript(AiSpeechRecognizer *stt, const gchar *speaker, const gchar *text, gboolean final,
			  gpointer data)
{
	Local *l = data;
	g_assert_true(g_thread_self() == l->main);
	g_ptr_array_add(l->words,
					g_strdup_printf("%s:%s:%s", speaker, final ? "final" : "partial", text));
	l->done |= final;
}
static void
on_stt_error(AiSpeechRecognizer *stt, const gchar *speaker, GError *error, gpointer data)
{
	Local *l = data;
	g_assert_null(l->error);
	l->error = g_error_copy(error);
	l->done = TRUE;
}
static AiSpeechRecognizer *
listen(Local *l, AiSherpaRecognizer *stt)
{
	g_assert_no_error(l->error);
	g_signal_connect(stt, "transcript", G_CALLBACK(on_transcript), l);
	g_signal_connect(stt, "error", G_CALLBACK(on_stt_error), l);
	return AI_SPEECH_RECOGNIZER(stt);
}
static gboolean
say(AiSpeechRecognizer *stt, const gchar *speaker, guint ms, GError **error)
{
	gsize n = ms * 32, i;
	guint8 *raw = g_malloc(MAX(n, 1));
	g_autoptr(GBytes) pcm = NULL;
	for (i = 0; i < n; i += 2) {
		raw[i] = 0;
		raw[i + 1] = 0x40;
	}
	pcm = g_bytes_new_take(raw, n);
	return ai_speech_recognizer_feed(stt, speaker, pcm, error);
}
static void
settle(void)
{
	gint64 until = g_get_monotonic_time() + 30000;
	while (g_get_monotonic_time() < until)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
}
static void
assert_words(Local *l, const gchar *expected)
{
	g_autofree gchar *got = NULL;
	g_ptr_array_add(l->words, NULL);
	got = g_strjoinv("|", (gchar **)l->words->pdata);
	g_ptr_array_set_size(l->words, l->words->len - 1);
	g_assert_cmpstr(got, ==, expected);
}
#define STREAMING "encoder-a.onnx decoder-a.onnx joiner-a.onnx tokens.txt"
static void
test_streaming(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "sherpa-onnx-streaming-zipformer-en", STREAMING, "");
	g_autoptr(AiSherpaRecognizer) sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_false(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_true(say(stt, "a", 90, NULL));
	settle();
	assert_words(l, ""); /* nothing to say yet, so nothing said */
	g_assert_true(say(stt, "a", 10, NULL));
	g_assert_true(say(stt, "a", 10, NULL)); /* the same words are not news */
	settle();
	assert_words(l, "a:partial:hello"); /* a model that only shouts */
	g_assert_true(say(stt, "a", 90, NULL));
	ai_speech_recognizer_end(stt, "a");
	g_assert_false(say(stt, "a", 10, NULL));
	wait_for(&l->done);
	/* the silence after the end brings out the last word */
	assert_words(l, "a:partial:hello|a:partial:hello there|a:final:hello there friend");
	g_assert_no_error(l->error);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
}
/* Two people at once: neither hears the other's words. */
static void
test_two_speakers(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "streaming-x", STREAMING, "");
	g_autoptr(AiSherpaRecognizer) sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_true(ai_speech_recognizer_begin(stt, "b", NULL));
	g_assert_true(say(stt, "a", 100, NULL));
	g_assert_true(say(stt, "b", 200, NULL));
	settle();
	assert_words(l, "a:partial:hello|b:partial:hello there");
	ai_speech_recognizer_cancel(stt, "a");
	ai_speech_recognizer_end(stt, "b");
	wait_for(&l->done);
	settle();
	assert_words(l, "a:partial:hello|b:partial:hello there|b:final:hello there friend");
}
typedef struct {
	const gchar *name, *files, *language, *expected;
	AiSherpaMode mode;
} Kind;
static const Kind kinds[] = {
	{"sherpa-onnx-nemo-parakeet-tdt-0.6b-v3", "encoder.int8.onnx decoder.onnx joiner.onnx tokens.txt",
	 NULL, "transducer 100 ms", AI_SHERPA_MODE_AUTO},
	{"sherpa-onnx-whisper-tiny.en",
	 "tiny.en-encoder.onnx tiny.en-decoder.onnx tiny.en-tokens.txt", "en", "whisper en 100 ms",
	 AI_SHERPA_MODE_AUTO},
	{"sherpa-onnx-whisper-tiny", "encoder.onnx decoder.onnx tokens.txt", NULL, "whisper  100 ms",
	 AI_SHERPA_MODE_AUTO},
	{"sherpa-onnx-sense-voice-zh-en", "model.int8.onnx tokens.txt", "en", "sense en 100 ms",
	 AI_SHERPA_MODE_AUTO},
	{"sherpa-onnx-nemo-ctc-en", "model.onnx tokens.txt", NULL, "ctc 100 ms", AI_SHERPA_MODE_AUTO},
	{"streaming-named-wrong", STREAMING, NULL, "transducer 100 ms", AI_SHERPA_MODE_WHOLE}};
static void
test_kind(Local *l, gconstpointer data)
{
	const Kind *kind = data;
	g_autofree gchar *dir = model(l, kind->name, kind->files, "");
	g_autofree gchar *want = g_strconcat("a:final:", kind->expected, NULL);
	g_autoptr(AiSherpaRecognizer) sherpa =
		g_initable_new(AI_TYPE_SHERPA_RECOGNIZER, NULL, &l->error, "model-dir", dir, "language",
					   kind->language, "mode", kind->mode, NULL);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_true(say(stt, "a", 100, NULL));
	ai_speech_recognizer_end(stt, "a");
	wait_for(&l->done);
	g_assert_no_error(l->error);
	assert_words(l, want);
}
#define WHOLE "encoder.onnx decoder.onnx tokens.txt"
static void
test_whole_partials(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "whisper", WHOLE, "");
	g_autoptr(AiSherpaRecognizer) sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_true(say(stt, "a", 490, NULL));
	settle();
	assert_words(l, "");
	g_assert_true(say(stt, "a", 10, NULL));
	settle();
	g_assert_true(say(stt, "a", 100, NULL)); /* not another 500 ms yet */
	settle();
	assert_words(l, "a:partial:whisper  500 ms");
	ai_speech_recognizer_end(stt, "a");
	wait_for(&l->done);
	assert_words(l, "a:partial:whisper  500 ms|a:final:whisper  600 ms");
}
/* A machine that cannot keep up skips partials rather than falling behind. */
static void
test_whole_behind(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "whisper", WHOLE, "slow");
	g_autoptr(AiSherpaRecognizer) sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	guint i;
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	for (i = 0; i < 20; i++)
		g_assert_true(say(stt, "a", 500, NULL));
	ai_speech_recognizer_end(stt, "a");
	wait_for(&l->done);
	/* 20 were due: the first may start before the rest arrive, and the last
	 * is when it has caught up */
	g_assert_cmpint(*fake_whole_decodes, <=, 4);
	g_assert_cmpstr(g_ptr_array_index(l->words, l->words->len - 1), ==,
					"a:final:whisper  10000 ms");
}
static void
test_nothing_said(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "whisper", WHOLE, "");
	g_autoptr(AiSherpaRecognizer) sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	ai_speech_recognizer_end(stt, "a");
	wait_for(&l->done);
	assert_words(l, "a:final:");
	g_assert_cmpint(*fake_whole_decodes, ==, 0);
}
/* Cancelled, and the same speaker again: the first is never heard from. */
static void
test_cancel(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "whisper", WHOLE, "slow");
	g_autoptr(AiSherpaRecognizer) sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_true(say(stt, "a", 700, NULL));
	ai_speech_recognizer_end(stt, "a");
	g_usleep(10000);
	ai_speech_recognizer_cancel(stt, "a");
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_true(say(stt, "a", 100, NULL));
	ai_speech_recognizer_end(stt, "a");
	wait_for(&l->done);
	settle();
	assert_words(l, "a:final:whisper  100 ms");
}
/* Gone in the middle of a decode: nothing is delivered and nothing is left,
 * which teardown checks. */
static void
test_dropped(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "whisper", WHOLE, "slow");
	AiSherpaRecognizer *sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	gpointer watch = sherpa;
	g_object_add_weak_pointer(G_OBJECT(sherpa), &watch);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_true(say(stt, "a", 700, NULL));
	ai_speech_recognizer_end(stt, "a");
	while (*(volatile gint *)fake_whole_decodes == 0)
		g_usleep(500);
	g_object_unref(sherpa);
	g_assert_null(watch);
	g_usleep(60000);
	settle();
	assert_words(l, "");
}
static void
test_too_much(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "whisper", WHOLE, "slow");
	g_autoptr(AiSherpaRecognizer) sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_false(say(stt, "a", 60010, &l->error));
	assert_error(l, G_IO_ERROR_NO_SPACE, "too slow");
	g_assert_true(say(stt, "a", 10, NULL)); /* and it goes on */
}
static void
test_broken_model(Local *l, gconstpointer data)
{
	g_autofree gchar *dir = model(l, "whisper", WHOLE, "broken");
	g_autoptr(AiSherpaRecognizer) sherpa = ai_sherpa_recognizer_new(dir, &l->error);
	AiSpeechRecognizer *stt = listen(l, sherpa);
	g_assert_true(ai_speech_recognizer_begin(stt, "a", NULL));
	g_assert_true(say(stt, "a", 100, NULL));
	g_assert_true(say(stt, "a", 100, NULL)); /* one error, not one each */
	wait_for(&l->done);
	settle();
	assert_error(l, G_IO_ERROR_INVALID_DATA, "could not read the speech model");
	assert_words(l, "");
}
static void
test_not_a_model(Local *l, gconstpointer data)
{
	static const struct {
		const gchar *name, *files, *says;
	} bad[] = {{"empty", "readme.txt", "is no speech model"},
			   {"some-model", "model.onnx tokens.txt", "with its own name"},
			   {"whisper", "encoder.onnx decoder.onnx", "no tokens.txt"},
			   /* there is no streaming Whisper */
			   {"whisper-streaming", WHOLE, "is no speech model"}};
	guint i;
	for (i = 0; i < G_N_ELEMENTS(bad); i++) {
		g_autofree gchar *dir = model(l, bad[i].name, bad[i].files, "");
		g_assert_null(ai_sherpa_recognizer_new(dir, &l->error));
		assert_error(l, i == 2 ? G_IO_ERROR_INVALID_DATA : G_IO_ERROR_NOT_SUPPORTED,
					 bad[i].says);
		remove_tree(dir);
	}
	g_assert_null(ai_sherpa_recognizer_new("/nonexistent", &l->error));
	assert_error(l, G_IO_ERROR_NOT_FOUND, "/nonexistent");
	g_assert_null(ai_sherpa_synthesizer_new("/nonexistent", &l->error));
	assert_error(l, G_IO_ERROR_NOT_FOUND, "/nonexistent");
}

/* ---- speaking ---- */
static void
on_audio(AiSpeechSynthesizer *tts, GBytes *pcm, guint rate, gpointer data)
{
	Local *l = data;
	g_assert_true(g_thread_self() == l->main);
	g_assert_false(l->done);
	l->rate = rate;
	l->pieces++;
	g_byte_array_append(l->pcm, g_bytes_get_data(pcm, NULL), g_bytes_get_size(pcm));
}
static void
on_said(GObject *source, GAsyncResult *result, gpointer data)
{
	Local *l = data;
	ai_speech_synthesizer_synthesize_finish(AI_SPEECH_SYNTHESIZER(source), result, &l->error);
	l->done = TRUE;
}
static void
speak(Local *l, AiSherpaSynthesizer *tts, const gchar *text)
{
	l->done = FALSE;
	l->pieces = 0;
	g_byte_array_set_size(l->pcm, 0);
	ai_speech_synthesizer_synthesize_async(AI_SPEECH_SYNTHESIZER(tts), text, NULL, on_said, l);
	wait_for(&l->done);
}
static AiSherpaSynthesizer *
voice(Local *l, const gchar *name, const gchar *files, const gchar *language)
{
	g_autofree gchar *dir = model(l, name, files, strstr(name, "broken") != NULL ? "broken" : "");
	AiSherpaSynthesizer *tts = g_initable_new(AI_TYPE_SHERPA_SYNTHESIZER, NULL, &l->error,
											  "model-dir", dir, "language", language, NULL);
	g_assert_no_error(l->error);
	g_signal_connect(tts, "audio", G_CALLBACK(on_audio), l);
	return tts;
}
static gint
sample(Local *l, guint i)
{
	g_assert_cmpuint(2 * i + 1, <, l->pcm->len);
	return (gint16)(l->pcm->data[2 * i] | (l->pcm->data[2 * i + 1] << 8));
}
static void
test_speak(Local *l, gconstpointer data)
{
	g_autoptr(AiSherpaSynthesizer) tts =
		voice(l, "kokoro-multi-lang-v1_0",
			  "model.onnx voices.bin tokens.txt lexicon-us-en.txt lexicon-zh.txt", NULL);
	g_object_set(tts, "speaker", 2, "speed", 1.5, NULL);
	speak(l, tts, "One. Two.");
	g_assert_no_error(l->error);
	g_assert_cmpuint(l->pieces, ==, 2);
	g_assert_cmpuint(l->rate, ==, 22050);
	g_assert_cmpint(sample(l, 0), ==, 32767); /* clipped, not wrapped around */
	g_assert_cmpint(sample(l, 1), ==, -32767);
	g_assert_cmpint(sample(l, 2), ==, 2);
	g_assert_cmpint(sample(l, 3), ==, 150);
	/* no such speaker */
	g_object_set(tts, "speaker", 3, NULL);
	speak(l, tts, "One.");
	assert_error(l, G_IO_ERROR_INVALID_ARGUMENT, "has 3, counted from 0");
	g_object_set(tts, "speaker", 0, NULL);
	speak(l, tts, "fail");
	assert_error(l, G_IO_ERROR_FAILED, "could not say");
	speak(l, tts, "One.");
	g_assert_no_error(l->error);
}
typedef struct {
	const gchar *name, *files, *language, *how;
} Voice;
static const Voice voices[] = {
	{"kokoro-multi-lang-v1_0",
	 "model.fp16.onnx model.int8.onnx model.onnx voices.bin tokens.txt lexicon-us-en.txt lexicon-gb-en.txt "
	 "lexicon-zh.txt",
	 NULL, "kokoro model.int8.onnx lexicon-us-en.txt lexicon-zh.txt"},
	{"kokoro-gb", "model.onnx voices.bin tokens.txt lexicon-us-en.txt lexicon-gb-en.txt", "en-GB",
	 "kokoro model.onnx lexicon-gb-en.txt"},
	{"kitten-nano-en", "model.fp16.onnx voices.bin tokens.txt espeak-ng-data/", NULL,
	 "kitten model.fp16.onnx"},
	{"vits-ljs", "vits-ljs.onnx tokens.txt lexicon.txt espeak-ng-data/", NULL,
	 "vits vits-ljs.onnx lexicon.txt"}};
static void
test_voice(Local *l, gconstpointer data)
{
	const Voice *v = data;
	g_autoptr(AiSherpaSynthesizer) tts = voice(l, v->name, v->files, v->language);
	g_autoptr(GString) how = g_string_new(NULL);
	guint i;
	speak(l, tts, "how?");
	g_assert_no_error(l->error);
	for (i = 0; i < l->pcm->len / 2; i++)
		g_string_append_c(how, (gchar)sample(l, i));
	g_assert_cmpstr(how->str, ==, v->how);
}
#define PIPER "en_US-amy-low.onnx tokens.txt espeak-ng-data/"
static void
test_phonemes(Local *l, gconstpointer data)
{
	g_autoptr(AiSherpaSynthesizer) tts = voice(l, "vits-piper-amy", PIPER, NULL);
	speak(l, tts, "Ah, b\303\245. No?");
	g_assert_no_error(l->error);
	g_assert_cmpuint(l->pieces, ==, 2);
	/* "Ah, " " b\u00e5." is 8 characters, not bytes; " No?" is 4 */
	g_assert_cmpint(sample(l, 2), ==, 8);
	g_assert_cmpint(sample(l, 6), ==, 4);
	speak(l, tts, ""); /* nothing to say is said */
	g_assert_no_error(l->error);
	g_assert_cmpuint(l->pieces, ==, 0);
}
static void
test_phonemes_unknown(Local *l, gconstpointer data)
{
	g_autoptr(AiSherpaSynthesizer) tts = voice(l, "vits-piper-amy", PIPER, "xx");
	speak(l, tts, "One.");
	assert_error(l, G_IO_ERROR_NOT_FOUND, "no voice 'xx'");
}
static void
test_not_a_voice(Local *l, gconstpointer data)
{
	g_autofree gchar *silent = model(l, "kokoro", "model.onnx voices.bin tokens.txt", "");
	g_autofree gchar *nothing = model(l, "nothing", "tokens.txt", "");
	g_autoptr(AiSherpaSynthesizer) broken =
		voice(l, "broken", "model.onnx voices.bin tokens.txt lexicon.txt", NULL);
	g_assert_null(ai_sherpa_synthesizer_new(silent, &l->error));
	assert_error(l, G_IO_ERROR_INVALID_DATA, "neither a lexicon nor espeak-ng-data");
	g_assert_null(ai_sherpa_synthesizer_new(nothing, &l->error));
	assert_error(l, G_IO_ERROR_NOT_SUPPORTED, "is no voice");
	speak(l, broken, "One.");
	assert_error(l, G_IO_ERROR_INVALID_DATA, "could not read the voice model");
}
/* Interrupted: it stops at the sentence it is on, and says nothing more. */
static void
test_speak_cancel(Local *l, gconstpointer data)
{
	g_autoptr(AiSherpaSynthesizer) tts =
		voice(l, "kokoro", "model.onnx voices.bin tokens.txt lexicon.txt", NULL);
	g_autoptr(GCancellable) stop = g_cancellable_new();
	g_autoptr(GString) text = g_string_new("slow");
	guint i, heard;
	gint64 began;
	for (i = 0; i < 400; i++) /* eight seconds of it */
		g_string_append_c(text, '.');
	ai_speech_synthesizer_synthesize_async(AI_SPEECH_SYNTHESIZER(tts), text->str, stop, on_said,
										   l);
	while (l->pieces < 2) /* the first is heard before the last is made */
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(l->done);
	g_usleep(100000); /* some are made, and wait to be heard */
	heard = l->pieces;
	began = g_get_monotonic_time();
	g_cancellable_cancel(stop);
	wait_for(&l->done);
	g_assert_error(l->error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_cmpuint(l->pieces, ==, heard);
	g_assert_cmpint(g_get_monotonic_time() - began, <, 4 * G_USEC_PER_SEC);
	g_clear_error(&l->error);
	speak(l, tts, "One.");
	g_assert_no_error(l->error);
	g_assert_cmpuint(l->pieces, ==, 1);
}
/* A sentence nobody waits for any more does not keep them until it is made,
 * however slow the machine, and what is said next is heard. */
static void
test_speak_cancel_at_once(Local *l, gconstpointer data)
{
	g_autoptr(AiSherpaSynthesizer) tts =
		voice(l, "kokoro", "model.onnx voices.bin tokens.txt lexicon.txt", NULL);
	g_autoptr(GCancellable) stop = g_cancellable_new();
	ai_speech_synthesizer_synthesize_async(AI_SPEECH_SYNTHESIZER(tts), "held.", stop, on_said,
										   l);
	while (g_atomic_int_get(fake_held) == 0) /* the thread is in the sentence */
		g_usleep(500);
	g_cancellable_cancel(stop);
	wait_for(&l->done);
	g_assert_cmpint(g_atomic_int_get(fake_held), ==, 1); /* and still is */
	g_assert_error(l->error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&l->error);
	g_atomic_int_set(fake_held, 0);
	speak(l, tts, "One.");
	g_assert_no_error(l->error);
	g_assert_cmpuint(l->pieces, ==, 1);
}

/* What is said when an engine is missing or another version.  Opened once
 * for good, so each is a process of its own. */
static void
test_engine_child(gconstpointer data)
{
	const gchar *says = g_getenv("EXPECT_SAYS");
	g_autoptr(GError) error = NULL;
	if (says == NULL) {
		g_test_skip("run by the engine tests");
		return;
	}
	g_assert_false(ai_sherpa_is_available(&error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
	if (strstr(error->message, says) == NULL)
		g_error("'%s' does not say '%s'", error->message, says);
}
static void
engine_trap(const gchar *library, const gchar *version, const gchar *says)
{
	g_setenv("AI_SHERPA_LIBRARY", library, TRUE);
	if (version != NULL)
		g_setenv("FAKE_SHERPA_VERSION", version, TRUE);
	g_setenv("EXPECT_SAYS", says, TRUE);
	g_test_trap_subprocess("/voice/sherpa/subprocess/engine", 0, 0);
	g_test_trap_assert_passed();
	g_unsetenv("EXPECT_SAYS");
	g_unsetenv("FAKE_SHERPA_VERSION");
	g_setenv("AI_SHERPA_LIBRARY", fake, TRUE);
}
static void
test_engine_missing(void)
{
	engine_trap("/nonexistent/libsherpa.so", NULL, "tools/build-sherpa.sh");
}
static void
test_engine_version(void)
{
	engine_trap(fake, "1.12.0", "the one installed is 1.12.0");
}
static void
test_engine_other_library(void)
{
	engine_trap("libm.so.6", NULL, "of no known version");
}

#define CASE(path, func, data) \
	g_test_add("/voice/sherpa/" path, Local, data, setup, func, teardown)
int
main(int argc, char **argv)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *here = g_path_get_dirname(self);
	void *library;
	guint i;
	gint status;
	fake = g_build_filename(here, "libfake-sherpa.so", NULL);
	if (g_getenv("AI_SHERPA_LIBRARY") == NULL || g_getenv("EXPECT_SAYS") == NULL)
		g_setenv("AI_SHERPA_LIBRARY", fake, TRUE);
	g_setenv("AI_ESPEAK_LIBRARY", fake, TRUE);
	library = dlopen(fake, RTLD_NOW | RTLD_LOCAL);
	if (library == NULL)
		g_error("%s", dlerror());
	fake_live = dlsym(library, "fake_live");
	fake_whole_decodes = dlsym(library, "fake_whole_decodes");
	fake_held = dlsym(library, "fake_held");
	g_test_init(&argc, &argv, NULL);
	CASE("streaming", test_streaming, NULL);
	CASE("two-speakers", test_two_speakers, NULL);
	for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
		g_autofree gchar *path = g_strconcat("/voice/sherpa/kind/", kinds[i].name, NULL);
		g_test_add(path, Local, &kinds[i], setup, test_kind, teardown);
	}
	CASE("whole-partials", test_whole_partials, NULL);
	CASE("whole-behind", test_whole_behind, NULL);
	CASE("nothing-said", test_nothing_said, NULL);
	CASE("cancel", test_cancel, NULL);
	CASE("dropped", test_dropped, NULL);
	CASE("too-much", test_too_much, NULL);
	CASE("broken-model", test_broken_model, NULL);
	CASE("not-a-model", test_not_a_model, NULL);
	CASE("speak", test_speak, NULL);
	for (i = 0; i < G_N_ELEMENTS(voices); i++) {
		g_autofree gchar *path = g_strconcat("/voice/sherpa/voice/", voices[i].name, NULL);
		g_test_add(path, Local, &voices[i], setup, test_voice, teardown);
	}
	CASE("phonemes", test_phonemes, NULL);
	CASE("phonemes-unknown", test_phonemes_unknown, NULL);
	CASE("not-a-voice", test_not_a_voice, NULL);
	CASE("speak-cancel", test_speak_cancel, NULL);
	CASE("speak-cancel-at-once", test_speak_cancel_at_once, NULL);
	g_test_add_data_func("/voice/sherpa/subprocess/engine", NULL, test_engine_child);
	g_test_add_func("/voice/sherpa/engine-missing", test_engine_missing);
	g_test_add_func("/voice/sherpa/engine-version", test_engine_version);
	g_test_add_func("/voice/sherpa/engine-other-library", test_engine_other_library);
	status = g_test_run();
	dlclose(library);
	g_free(fake);
	return status;
}
