/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * local-speech.c - Say something in this process, then listen to it
 *
 *   local-speech VOICE_DIR SPEECH_DIR [TEXT]
 *
 * Checks a local speech setup end to end with no sound card: the voice in
 * VOICE_DIR says TEXT, the recognizer in SPEECH_DIR hears it, and how long
 * each took is printed.  See docs/voice.org, "Local speech".
 */
#include <ai-glib.h>

typedef struct {
	GMainLoop *loop;
	AiSpeechRecognizer *stt;
	GByteArray *pcm; /* at 16 kHz, what recognizers take */
	gint64 began;
	gboolean heard_first;
	gint status;
} Demo;

static gdouble
since(gint64 began)
{
	return (gdouble)(g_get_monotonic_time() - began) / 1000.0;
}
/* The nearest sample is good enough to listen to a demonstration. */
static void
on_audio(AiSpeechSynthesizer *tts, GBytes *pcm, guint rate, gpointer data)
{
	Demo *d = data;
	gsize n, i, out;
	const gint16 *in = g_bytes_get_data(pcm, &n);
	if (!d->heard_first)
		g_print("first sound after %.0f ms\n", since(d->began));
	d->heard_first = TRUE;
	n /= 2;
	out = n * 16000 / rate;
	for (i = 0; i < out; i++)
		g_byte_array_append(d->pcm, (const guint8 *)&in[i * rate / 16000], 2);
}
static void
on_transcript(AiSpeechRecognizer *stt, const gchar *speaker, const gchar *text, gboolean final,
			  gpointer data)
{
	Demo *d = data;
	g_print("%6.0f ms  %s%s\n", since(d->began), final ? "heard: " : "... ", text);
	if (final)
		g_main_loop_quit(d->loop);
}
static void
on_error(AiSpeechRecognizer *stt, const gchar *speaker, GError *error, gpointer data)
{
	Demo *d = data;
	g_printerr("%s\n", error->message);
	d->status = 1;
	g_main_loop_quit(d->loop);
}
static void
on_said(GObject *source, GAsyncResult *result, gpointer data)
{
	Demo *d = data;
	g_autoptr(GError) error = NULL;
	guint at;
	if (!ai_speech_synthesizer_synthesize_finish(AI_SPEECH_SYNTHESIZER(source), result, &error)) {
		on_error(NULL, NULL, error, d);
		return;
	}
	g_print("%.1f s of speech made in %.0f ms\n", (gdouble)d->pcm->len / 32000.0,
			since(d->began));
	d->began = g_get_monotonic_time();
	if (!ai_speech_recognizer_begin(d->stt, "me", &error)) {
		on_error(NULL, NULL, error, d);
		return;
	}
	for (at = 0; at < d->pcm->len; at += 3200) { /* 100 ms at a time */
		g_autoptr(GBytes) piece = g_bytes_new(d->pcm->data + at, MIN(3200, d->pcm->len - at));
		if (!ai_speech_recognizer_feed(d->stt, "me", piece, &error)) {
			on_error(NULL, NULL, error, d);
			return;
		}
	}
	ai_speech_recognizer_end(d->stt, "me");
}

int
main(int argc, char **argv)
{
	g_autoptr(AiSherpaSynthesizer) tts = NULL;
	g_autoptr(AiSherpaRecognizer) stt = NULL;
	g_autoptr(GError) error = NULL;
	Demo d = {0};
	if (argc < 3) {
		g_printerr("usage: %s VOICE_DIR SPEECH_DIR [TEXT]\n", argv[0]);
		return 2;
	}
	tts = ai_sherpa_synthesizer_new(argv[1], &error);
	if (tts != NULL)
		stt = ai_sherpa_recognizer_new(argv[2], &error);
	if (stt == NULL) {
		g_printerr("%s\n", error->message);
		return 1;
	}
	d.loop = g_main_loop_new(NULL, FALSE);
	d.stt = AI_SPEECH_RECOGNIZER(stt);
	d.pcm = g_byte_array_new();
	g_signal_connect(tts, "audio", G_CALLBACK(on_audio), &d);
	g_signal_connect(stt, "transcript", G_CALLBACK(on_transcript), &d);
	g_signal_connect(stt, "error", G_CALLBACK(on_error), &d);
	d.began = g_get_monotonic_time();
	ai_speech_synthesizer_synthesize_async(
		AI_SPEECH_SYNTHESIZER(tts),
		argc > 3 ? argv[3] : "Good morning. The build finished, and all of the tests passed.",
		NULL, on_said, &d);
	g_main_loop_run(d.loop);
	g_main_loop_unref(d.loop);
	g_byte_array_unref(d.pcm);
	return d.status;
}
