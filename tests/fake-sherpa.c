/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A stand-in for libsherpa-onnx-c-api.so and libespeak-ng.so.1, so what is
 * built on them can be tested with no model and no installed engine.  It
 * hears "HELLO THERE FRIEND" one word per 100 ms, says how much it was given,
 * and "speaks" one block of samples per sentence. */
#include <gmodule.h>
#include <stdlib.h>
#include <string.h>
#include "../deps/sherpa-onnx-c-api/c-api.h"

struct SherpaOnnxOnlineStream { gint samples, decoded; gboolean finished; };
struct SherpaOnnxOnlineRecognizer { gint unused; };
struct SherpaOnnxOfflineStream { gint samples; gchar *text; gboolean slow; };
struct SherpaOnnxOfflineRecognizer { gchar *how; gboolean slow; };
struct SherpaOnnxOfflineTts { gchar *how; gboolean phonemes; };

G_MODULE_EXPORT gint fake_live; /* objects made and not destroyed */
G_MODULE_EXPORT gint fake_whole_decodes;
G_MODULE_EXPORT gint fake_held; /* 1 inside "held", which stays until it is 0 */

/* What the real one does to a program that exits with a sentence in hand: its
 * runtime is taken down under the thread that is using it. */
__attribute__((destructor)) static void
torn_down(void)
{
	if (g_atomic_int_get(&fake_held) != 0)
		abort();
}
static gboolean
file_says(const char *path, const gchar *word)
{
	g_autofree gchar *text = NULL;
	return path != NULL && g_file_get_contents(path, &text, NULL, NULL) &&
		   strstr(text, word) != NULL;
}
static gchar *
base(const char *path)
{
	return path != NULL ? g_path_get_basename(path) : g_strdup("-");
}
G_MODULE_EXPORT const char *
SherpaOnnxGetVersionStr(void)
{
	return g_getenv("FAKE_SHERPA_VERSION") != NULL ? g_getenv("FAKE_SHERPA_VERSION") : "2.0.1";
}

/* streaming */
G_MODULE_EXPORT const SherpaOnnxOnlineRecognizer *
SherpaOnnxCreateOnlineRecognizer(const SherpaOnnxOnlineRecognizerConfig *c)
{
	const char *model = c->model_config.transducer.encoder != NULL
							? c->model_config.transducer.encoder
							: c->model_config.nemo_ctc.model;
	g_assert(c->feat_config.sample_rate == 16000 && c->model_config.tokens != NULL &&
			 c->model_config.num_threads > 0);
	if (file_says(model, "broken"))
		return NULL;
	g_atomic_int_inc(&fake_live);
	return g_new0(SherpaOnnxOnlineRecognizer, 1);
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOnlineRecognizer(const SherpaOnnxOnlineRecognizer *r)
{
	g_free((gpointer)r);
	g_atomic_int_add(&fake_live, -1);
}
G_MODULE_EXPORT const SherpaOnnxOnlineStream *
SherpaOnnxCreateOnlineStream(const SherpaOnnxOnlineRecognizer *r)
{
	g_atomic_int_inc(&fake_live);
	return g_new0(SherpaOnnxOnlineStream, 1);
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOnlineStream(const SherpaOnnxOnlineStream *s)
{
	g_free((gpointer)s);
	g_atomic_int_add(&fake_live, -1);
}
G_MODULE_EXPORT void
SherpaOnnxOnlineStreamAcceptWaveform(const SherpaOnnxOnlineStream *s, int32_t rate,
									 const float *samples, int32_t n)
{
	((SherpaOnnxOnlineStream *)s)->samples += n;
}
G_MODULE_EXPORT void
SherpaOnnxOnlineStreamInputFinished(const SherpaOnnxOnlineStream *s)
{
	((SherpaOnnxOnlineStream *)s)->finished = TRUE;
}
G_MODULE_EXPORT int32_t
SherpaOnnxIsOnlineStreamReady(const SherpaOnnxOnlineRecognizer *r,
							  const SherpaOnnxOnlineStream *s)
{
	return s->samples - s->decoded >= 1600;
}
G_MODULE_EXPORT void
SherpaOnnxDecodeOnlineStream(const SherpaOnnxOnlineRecognizer *r, const SherpaOnnxOnlineStream *s)
{
	((SherpaOnnxOnlineStream *)s)->decoded += 1600;
}
G_MODULE_EXPORT const SherpaOnnxOnlineRecognizerResult *
SherpaOnnxGetOnlineStreamResult(const SherpaOnnxOnlineRecognizer *r,
								const SherpaOnnxOnlineStream *s)
{
	SherpaOnnxOnlineRecognizerResult *out = g_new0(SherpaOnnxOnlineRecognizerResult, 1);
	gint words = s->decoded / 1600;
	/* the last word only once told that there is no more */
	out->text = words == 0				? ""
				: words == 1			? " HELLO"
				: s->finished == FALSE ? " HELLO THERE"
										: " HELLO THERE FRIEND";
	return out;
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOnlineRecognizerResult(const SherpaOnnxOnlineRecognizerResult *r)
{
	g_free((gpointer)r);
}

/* whole utterances */
G_MODULE_EXPORT const SherpaOnnxOfflineRecognizer *
SherpaOnnxCreateOfflineRecognizer(const SherpaOnnxOfflineRecognizerConfig *c)
{
	SherpaOnnxOfflineRecognizer *r;
	const SherpaOnnxOfflineModelConfig *m = &c->model_config;
	const char *model = m->transducer.encoder;
	if (model == NULL)
		model = m->whisper.encoder;
	if (model == NULL)
		model = m->sense_voice.model;
	if (model == NULL)
		model = m->nemo_ctc.model;
	g_assert(c->feat_config.sample_rate == 16000 && m->tokens != NULL);
	if (file_says(model, "broken"))
		return NULL;
	r = g_new0(SherpaOnnxOfflineRecognizer, 1);
	r->slow = file_says(model, "slow");
	r->how = m->transducer.encoder != NULL	 ? g_strdup("transducer")
			 : m->whisper.encoder != NULL	 ? g_strdup_printf("whisper %s", m->whisper.language)
			 : m->sense_voice.model != NULL ? g_strdup_printf("sense %s", m->sense_voice.language)
											 : g_strdup("ctc");
	g_atomic_int_inc(&fake_live);
	return r;
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOfflineRecognizer(const SherpaOnnxOfflineRecognizer *r)
{
	g_free(r->how);
	g_free((gpointer)r);
	g_atomic_int_add(&fake_live, -1);
}
G_MODULE_EXPORT const SherpaOnnxOfflineStream *
SherpaOnnxCreateOfflineStream(const SherpaOnnxOfflineRecognizer *r)
{
	g_atomic_int_inc(&fake_live);
	return g_new0(SherpaOnnxOfflineStream, 1);
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOfflineStream(const SherpaOnnxOfflineStream *s)
{
	g_free(s->text);
	g_free((gpointer)s);
	g_atomic_int_add(&fake_live, -1);
}
G_MODULE_EXPORT void
SherpaOnnxAcceptWaveformOffline(const SherpaOnnxOfflineStream *s, int32_t rate,
								const float *samples, int32_t n)
{
	((SherpaOnnxOfflineStream *)s)->samples = n;
	/* half of full scale, from little-endian 0x4000 */
	g_assert(n == 0 || samples[n - 1] == 0.5f);
}
G_MODULE_EXPORT void
SherpaOnnxDecodeOfflineStream(const SherpaOnnxOfflineRecognizer *r,
							  const SherpaOnnxOfflineStream *s)
{
	g_atomic_int_inc(&fake_whole_decodes);
	if (r->slow)
		g_usleep(50000);
	((SherpaOnnxOfflineStream *)s)->text = g_strdup_printf("%s %d ms", r->how, s->samples / 16);
}
G_MODULE_EXPORT const SherpaOnnxOfflineRecognizerResult *
SherpaOnnxGetOfflineStreamResult(const SherpaOnnxOfflineStream *s)
{
	SherpaOnnxOfflineRecognizerResult *out = g_new0(SherpaOnnxOfflineRecognizerResult, 1);
	out->text = s->text;
	return out;
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOfflineRecognizerResult(const SherpaOnnxOfflineRecognizerResult *r)
{
	g_free((gpointer)r);
}

/* speaking */
G_MODULE_EXPORT const SherpaOnnxOfflineTts *
SherpaOnnxCreateOfflineTts(const SherpaOnnxOfflineTtsConfig *c)
{
	SherpaOnnxOfflineTts *t;
	const SherpaOnnxOfflineTtsModelConfig *m = &c->model;
	const char *model = m->kokoro.model != NULL	? m->kokoro.model
						: m->kitten.model != NULL ? m->kitten.model
												  : m->vits.model;
	const char *lexicon = m->kokoro.model != NULL	 ? m->kokoro.lexicon
						  : m->kitten.model != NULL ? m->kitten.lexicon
													 : m->vits.lexicon;
	g_autofree gchar *name = base(model);
	g_auto(GStrv) parts = g_strsplit(lexicon != NULL ? lexicon : "", ",", -1);
	g_autoptr(GString) how = g_string_new(m->kokoro.model != NULL	 ? "kokoro"
										  : m->kitten.model != NULL ? "kitten"
																	 : "vits");
	guint i;
	g_assert(c->max_num_sentences == 1 && m->num_threads > 0);
	if (file_says(model, "broken"))
		return NULL;
	g_string_append_printf(how, " %s", name);
	for (i = 0; parts[i] != NULL; i++) {
		g_autofree gchar *b = g_path_get_basename(parts[i]);
		g_string_append_printf(how, " %s", b);
	}
	t = g_new0(SherpaOnnxOfflineTts, 1);
	t->how = g_strdup(how->str);
	t->phonemes = lexicon == NULL;
	g_atomic_int_inc(&fake_live);
	return t;
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOfflineTts(const SherpaOnnxOfflineTts *t)
{
	g_free(t->how);
	g_free((gpointer)t);
	g_atomic_int_add(&fake_live, -1);
}
G_MODULE_EXPORT int32_t
SherpaOnnxOfflineTtsSampleRate(const SherpaOnnxOfflineTts *t)
{
	return 22050;
}
G_MODULE_EXPORT int32_t
SherpaOnnxOfflineTtsNumSpeakers(const SherpaOnnxOfflineTts *t)
{
	return 3;
}
G_MODULE_EXPORT const char *
SherpaOnnxOfflineTtsLang(const SherpaOnnxOfflineTts *t)
{
	g_atomic_int_inc(&fake_live);
	return g_strdup("sv");
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOfflineTtsLang(const char *s)
{
	g_free((gpointer)s);
	g_atomic_int_add(&fake_live, -1);
}
/* "how?" gives the bytes of what it was made from instead of a voice. */
G_MODULE_EXPORT const SherpaOnnxGeneratedAudio *
SherpaOnnxOfflineTtsGenerateWithConfig(const SherpaOnnxOfflineTts *t, const char *text,
									   const SherpaOnnxGenerationConfig *g,
									   SherpaOnnxGeneratedAudioProgressCallbackWithArg callback,
									   void *arg)
{
	guint sentences = 0, i, k;
	gboolean slow = strstr(text, "slow") != NULL;
	g_assert(t->phonemes == (g->phoneme_codepoints_num_sentences > 0));
	if (strstr(text, "fail") != NULL)
		return NULL;
	if (strstr(text, "held") != NULL) {
		g_atomic_int_set(&fake_held, 1);
		while (g_atomic_int_get(&fake_held) != 0)
			g_usleep(500);
	}
	if (g_str_equal(text, "how?")) {
		gfloat *samples = g_new(gfloat, strlen(t->how));
		for (i = 0; t->how[i] != '\0'; i++)
			samples[i] = ((gfloat)t->how[i] + 0.5f) / 32767.0f;
		callback(samples, (int32_t)i, 1.0f, arg);
		g_free(samples);
	} else {
		if (t->phonemes)
			sentences = (guint)g->phoneme_codepoints_num_sentences;
		else
			for (i = 0; text[i] != '\0'; i++)
				sentences += text[i] == '.';
		for (k = 0; k < sentences; k++) {
			gfloat samples[4];
			samples[0] = 2.0f; /* louder than there is */
			samples[1] = -2.0f;
			samples[2] = ((gfloat)(t->phonemes ? g->phoneme_codepoints_lens[k] : g->sid) + 0.5f) /
						 32767.0f;
			samples[3] = (g->speed * 100.0f + 0.5f) / 32767.0f;
			if (slow)
				g_usleep(20000);
			if (!callback(samples, 4, (gfloat)(k + 1) / (gfloat)sentences, arg))
				break;
		}
	}
	g_atomic_int_inc(&fake_live);
	return g_new0(SherpaOnnxGeneratedAudio, 1);
}
G_MODULE_EXPORT void
SherpaOnnxDestroyOfflineTtsGeneratedAudio(const SherpaOnnxGeneratedAudio *a)
{
	g_free((gpointer)a);
	g_atomic_int_add(&fake_live, -1);
}

/* espeak-ng */
int espeak_Initialize(int output, int buffer, const char *path, int options);
int espeak_SetVoiceByName(const char *name);
const char *espeak_TextToPhonemesWithTerminator(const void **text, int text_mode,
												int phoneme_mode, int *terminator);
G_MODULE_EXPORT int
espeak_Initialize(int output, int buffer, const char *path, int options)
{
	g_autofree gchar *data = g_build_filename(path, "espeak-ng-data", NULL);
	return g_file_test(data, G_FILE_TEST_IS_DIR) ? 22050 : -1;
}
G_MODULE_EXPORT int
espeak_SetVoiceByName(const char *name)
{
	return g_str_equal(name, "sv") || g_str_equal(name, "en-us") ? 0 : 2;
}
/* The text itself, a clause at a time. */
G_MODULE_EXPORT const char *
espeak_TextToPhonemesWithTerminator(const void **text, int text_mode, int phoneme_mode,
									int *terminator)
{
	static gchar clause[256];
	const gchar *p = *text;
	gsize n = strcspn(p, ".,?");
	g_assert(text_mode == 1);
	g_strlcpy(clause, p, MIN(n + 1, sizeof clause));
	*terminator = p[n] == '.'	? (40 | 0x80000)
				  : p[n] == '?' ? (40 | 0x2000 | 0x80000)
				  : p[n] == ',' ? (20 | 0x1000 | 0x40000)
								: 0;
	*text = p[n] == '\0' || p[n + 1] == '\0' ? NULL : p + n + 1;
	return clause;
}
