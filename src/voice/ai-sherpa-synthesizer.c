/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-sherpa-synthesizer.h"
#include "voice/ai-sherpa-private.h"
#include <string.h>

/**
 * SECTION:ai-sherpa-synthesizer
 * @title: AiSherpaSynthesizer
 * @short_description: Text to speech in this process, with no service
 *
 * Runs a sherpa-onnx voice from a directory: Kokoro, Kitten, or a VITS voice,
 * which every Piper voice is.  One thread does the work and each sentence is
 * played as soon as it is made.  sherpa-onnx cannot be stopped inside a
 * sentence: cancelled, a line is over for the caller at once, and what is said
 * next waits for the thread.  A voice without a lexicon needs espeak-ng
 * installed as well, and the espeak-ng-data its download comes with.
 */
typedef enum { VOICE_KOKORO, VOICE_KITTEN, VOICE_VITS } VoiceFamily;
struct _AiSherpaSynthesizer {
	GObject parent_instance;
	const AiSherpaApi *api;
	gchar *model_dir, *language;
	gchar *model, *voices, *tokens, *lexicon, *data_dir;
	VoiceFamily family;
	guint threads, speaker;
	gdouble speed;
	GThreadPool *worker; /* one thread */
	/* the worker's */
	gboolean tried;
	const SherpaOnnxOfflineTts *tts;
};
/* One line to say.  The task holds the synthesizer, and is only ever let go
 * of on the caller's thread. */
typedef struct {
	GTask *task;
	gchar *text;
	guint speaker;
	gdouble speed;
	guint rate;
	gboolean sounded;
	GError *error;
	/* the caller's thread's */
	GSource *cancelled;
	gboolean returned;
} Line;
typedef struct {
	Line *line; /* set on the last one, which owns it */
	GTask *task;
	GBytes *pcm;
	guint rate;
} Piece;
enum {
	PROP_0,
	PROP_MODEL_DIR,
	PROP_SPEAKER,
	PROP_SPEED,
	PROP_LANGUAGE,
	PROP_THREADS
};
static void
synthesizer_iface(AiSpeechSynthesizerInterface *iface);
static void
initable_iface(GInitableIface *iface);
G_DEFINE_TYPE_WITH_CODE(AiSherpaSynthesizer, ai_sherpa_synthesizer, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_SYNTHESIZER, synthesizer_iface)
							G_IMPLEMENT_INTERFACE(G_TYPE_INITABLE, initable_iface))

/* Not when the sentence is made, which can take many seconds: whoever waits
 * for the end of this line has something else to do. */
static gboolean
on_cancelled(GCancellable *cancellable, gpointer data)
{
	Line *line = data;
	line->returned = TRUE;
	g_task_return_error_if_cancelled(line->task);
	return G_SOURCE_REMOVE;
}
static gboolean
deliver(gpointer data)
{
	Piece *piece = data;
	Line *line = piece->line;
	if (piece->pcm != NULL &&
		!g_cancellable_is_cancelled(g_task_get_cancellable(piece->task)))
		g_signal_emit_by_name(g_task_get_source_object(piece->task), "audio", piece->pcm,
							  piece->rate);
	if (line != NULL && !line->returned) {
		line->returned = TRUE;
		if (!g_task_return_error_if_cancelled(line->task)) {
			if (line->error != NULL)
				g_task_return_error(line->task, g_steal_pointer(&line->error));
			else
				g_task_return_boolean(line->task, TRUE);
		}
	}
	return G_SOURCE_REMOVE;
}
static void
piece_free(gpointer data)
{
	Piece *piece = data;
	if (piece->line != NULL) {
		if (piece->line->cancelled != NULL) {
			g_source_destroy(piece->line->cancelled);
			g_source_unref(piece->line->cancelled);
		}
		g_object_unref(piece->line->task);
		g_free(piece->line->text);
		g_clear_error(&piece->line->error);
		g_free(piece->line);
	}
	g_clear_pointer(&piece->pcm, g_bytes_unref);
	g_free(piece);
}
static void
post(Line *line, GBytes *pcm, gboolean last)
{
	Piece *piece = g_new0(Piece, 1);
	GSource *source = g_idle_source_new();
	GMainContext *context = g_task_get_context(line->task);
	piece->task = line->task; /* the line outlives every piece before its last */
	piece->line = last ? line : NULL;
	piece->pcm = pcm;
	piece->rate = line->rate;
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, deliver, piece, piece_free);
	g_source_attach(source, context);
	g_source_unref(source);
}

static void
load(AiSherpaSynthesizer *self)
{
	SherpaOnnxOfflineTtsConfig c;
	if (self->tried)
		return;
	self->tried = TRUE;
	memset(&c, 0, sizeof c);
	c.model.num_threads = ai_sherpa_threads(self->threads);
	c.model.provider = "cpu";
	c.max_num_sentences = 1; /* the first sentence is heard while the next is made */
	c.silence_scale = 0.2f;
	switch (self->family) {
	case VOICE_KOKORO:
		c.model.kokoro.model = self->model;
		c.model.kokoro.voices = self->voices;
		c.model.kokoro.tokens = self->tokens;
		c.model.kokoro.lexicon = self->lexicon;
		c.model.kokoro.length_scale = 1.0f;
		break;
	case VOICE_KITTEN:
		c.model.kitten.model = self->model;
		c.model.kitten.voices = self->voices;
		c.model.kitten.tokens = self->tokens;
		c.model.kitten.lexicon = self->lexicon;
		c.model.kitten.length_scale = 1.0f;
		break;
	case VOICE_VITS:
		c.model.vits.model = self->model;
		c.model.vits.tokens = self->tokens;
		c.model.vits.lexicon = self->lexicon;
		c.model.vits.noise_scale = 0.667f;
		c.model.vits.noise_scale_w = 0.8f;
		c.model.vits.length_scale = 1.0f;
		break;
	}
	self->tts = self->api->SherpaOnnxCreateOfflineTts(&c);
}
/* From inside sherpa-onnx, a sentence at a time; 0 stops it. */
static int32_t
on_samples(const float *samples, int32_t n, float progress, void *data)
{
	Line *line = data;
	guint8 *pcm;
	int32_t i;
	if (g_cancellable_is_cancelled(g_task_get_cancellable(line->task)))
		return 0;
	if (samples == NULL || n <= 0)
		return 1;
	pcm = g_malloc((gsize)n * 2);
	for (i = 0; i < n; i++) {
		gint v = (gint)(CLAMP(samples[i], -1.0f, 1.0f) * 32767.0f);
		pcm[2 * i] = (guint8)(v & 255);
		pcm[2 * i + 1] = (guint8)((v >> 8) & 255);
	}
	line->sounded = TRUE;
	post(line, g_bytes_new_take(pcm, (gsize)n * 2), FALSE);
	return 1;
}
static void
say(AiSherpaSynthesizer *self, Line *line)
{
	const AiSherpaApi *api = self->api;
	const SherpaOnnxGeneratedAudio *audio;
	SherpaOnnxGenerationConfig g;
	g_autoptr(GArray) codepoints = g_array_new(FALSE, FALSE, sizeof(gint32));
	g_autoptr(GArray) lengths = g_array_new(FALSE, FALSE, sizeof(gint32));
	gint speakers;
	if (self->tts == NULL) {
		g_set_error_literal(&line->error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
							"sherpa-onnx could not read the voice model");
		return;
	}
	speakers = api->SherpaOnnxOfflineTtsNumSpeakers(self->tts);
	if (line->speaker > 0 && line->speaker >= (guint)MAX(speakers, 1)) {
		g_set_error(&line->error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
					"There is no speaker %u: this voice model has %d, counted from 0",
					line->speaker, MAX(speakers, 1));
		return;
	}
	line->rate = (guint)api->SherpaOnnxOfflineTtsSampleRate(self->tts);
	memset(&g, 0, sizeof g);
	g.silence_scale = 0.2f;
	g.speed = (gfloat)line->speed;
	g.sid = (gint)line->speaker;
	if (self->lexicon == NULL) {
		const gchar *own = api->SherpaOnnxOfflineTtsLang(self->tts);
		g_autofree gchar *voice = g_strdup(self->language != NULL && *self->language != '\0'
											   ? self->language
											   : (own != NULL && *own != '\0' ? own : "en-us"));
		if (own != NULL)
			api->SherpaOnnxDestroyOfflineTtsLang(own);
		if (!ai_sherpa_phonemize(self->data_dir, voice, line->text, codepoints, lengths,
								 &line->error))
			return;
		if (lengths->len == 0)
			return; /* nothing in it that can be said */
		g.phoneme_codepoints = (const int32_t *)(void *)codepoints->data;
		g.phoneme_codepoints_lens = (const int32_t *)(void *)lengths->data;
		g.phoneme_codepoints_num_sentences = (int32_t)lengths->len;
	}
	audio = api->SherpaOnnxOfflineTtsGenerateWithConfig(self->tts, line->text, &g, on_samples,
														line);
	if (audio != NULL)
		api->SherpaOnnxDestroyOfflineTtsGeneratedAudio(audio);
	else if (!line->sounded)
		g_set_error_literal(&line->error, G_IO_ERROR, G_IO_ERROR_FAILED,
							"sherpa-onnx could not say that");
}
static void
work(gpointer data, gpointer user_data)
{
	Line *line = data;
	AiSherpaSynthesizer *self = user_data;
	load(self);
	if (line->text == NULL) { /* only reading the model; see initialize() */
		post(line, NULL, TRUE);
		return;
	}
	if (!g_cancellable_is_cancelled(g_task_get_cancellable(line->task)))
		say(self, line);
	post(line, NULL, TRUE);
}
static void
submit(AiSherpaSynthesizer *self, GTask *task, const gchar *text)
{
	Line *line = g_new0(Line, 1);
	line->task = task;
	line->text = g_strdup(text);
	line->speaker = self->speaker;
	line->speed = self->speed;
	if (g_task_get_cancellable(task) != NULL) {
		line->cancelled = g_cancellable_source_new(g_task_get_cancellable(task));
		g_source_set_callback(line->cancelled, G_SOURCE_FUNC(on_cancelled), line, NULL);
		g_source_attach(line->cancelled, g_task_get_context(task));
	}
	g_thread_pool_push(self->worker, line, NULL);
}
static void
synthesize(AiSpeechSynthesizer *synth, const gchar *text, GCancellable *cancellable,
		   GAsyncReadyCallback callback, gpointer user_data)
{
	submit(AI_SHERPA_SYNTHESIZER(synth), g_task_new(synth, cancellable, callback, user_data),
		   text != NULL ? text : "");
}
static gboolean
synthesize_finish(AiSpeechSynthesizer *synth, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean(G_TASK(result), error);
}
static void
synthesizer_iface(AiSpeechSynthesizerInterface *iface)
{
	iface->synthesize_async = synthesize;
	iface->synthesize_finish = synthesize_finish;
}

/* Kokoro takes several lexicons: English as it is spoken where LANGUAGE says,
 * and every other language's. */
static gchar *
find_lexicon(const gchar *dir, const gchar *language)
{
	g_autofree gchar *plain = g_build_filename(dir, "lexicon.txt", NULL);
	g_autofree gchar *us = ai_sherpa_find(dir, "lexicon-us-en", ".txt");
	g_autofree gchar *gb = ai_sherpa_find(dir, "lexicon-gb-en", ".txt");
	g_autofree gchar *zh = ai_sherpa_find(dir, "lexicon-zh", ".txt");
	g_autofree gchar *lower = g_ascii_strdown(language != NULL ? language : "", -1);
	const gchar *english = gb != NULL && (us == NULL || g_str_has_prefix(lower, "en-gb")) ? gb : us;
	if (g_file_test(plain, G_FILE_TEST_IS_REGULAR))
		return g_steal_pointer(&plain);
	if (english != NULL && zh != NULL)
		return g_strconcat(english, ",", zh, NULL);
	return g_strdup(english != NULL ? english : zh);
}
static gboolean
initialize(GInitable *initable, GCancellable *cancellable, GError **error)
{
	AiSherpaSynthesizer *self = AI_SHERPA_SYNTHESIZER(initable);
	const gchar *dir = self->model_dir;
	g_autofree gchar *data = NULL;
	if (dir == NULL || !g_file_test(dir, G_FILE_TEST_IS_DIR)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no voice model in %s",
					dir != NULL ? dir : "(unset)");
		return FALSE;
	}
	self->api = ai_sherpa_api(error);
	if (self->api == NULL)
		return FALSE;
	self->model = ai_sherpa_find(dir, "", ".onnx");
	self->voices = ai_sherpa_find(dir, "voices", ".bin");
	self->tokens = ai_sherpa_find(dir, "tokens", ".txt");
	self->lexicon = find_lexicon(dir, self->language);
	data = g_build_filename(dir, "espeak-ng-data", NULL);
	if (g_file_test(data, G_FILE_TEST_IS_DIR))
		self->data_dir = g_steal_pointer(&data);
	self->family = self->voices == NULL ? VOICE_VITS
				   : ai_sherpa_dir_says(dir, "kitten") ? VOICE_KITTEN
													   : VOICE_KOKORO;
	if (self->model == NULL || self->tokens == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
					"%s is no voice this can run: a Kokoro, Kitten, VITS or Piper voice for "
					"sherpa-onnx, with its tokens.txt",
					dir);
		return FALSE;
	}
	if (self->lexicon == NULL && self->data_dir == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
					"%s has neither a lexicon nor espeak-ng-data to pronounce words with", dir);
		return FALSE;
	}
	/* Read the model now, not when there is something to say. */
	submit(self, g_task_new(self, NULL, NULL, NULL), NULL);
	return TRUE;
}
static void
initable_iface(GInitableIface *iface)
{
	iface->init = initialize;
}
static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiSherpaSynthesizer *self = AI_SHERPA_SYNTHESIZER(object);
	switch (id) {
	case PROP_MODEL_DIR:
		g_value_set_string(value, self->model_dir);
		break;
	case PROP_SPEAKER:
		g_value_set_uint(value, self->speaker);
		break;
	case PROP_SPEED:
		g_value_set_double(value, self->speed);
		break;
	case PROP_LANGUAGE:
		g_value_set_string(value, self->language);
		break;
	case PROP_THREADS:
		g_value_set_uint(value, self->threads);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}
static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiSherpaSynthesizer *self = AI_SHERPA_SYNTHESIZER(object);
	switch (id) {
	case PROP_MODEL_DIR:
		self->model_dir = g_value_dup_string(value);
		break;
	case PROP_SPEAKER:
		self->speaker = g_value_get_uint(value);
		break;
	case PROP_SPEED:
		self->speed = g_value_get_double(value);
		break;
	case PROP_LANGUAGE:
		self->language = g_value_dup_string(value);
		break;
	case PROP_THREADS:
		self->threads = g_value_get_uint(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}
/* Every line holds a reference, so by now the worker has nothing to do. */
static void
finalize(GObject *object)
{
	AiSherpaSynthesizer *self = AI_SHERPA_SYNTHESIZER(object);
	g_thread_pool_free(self->worker, FALSE, TRUE);
	if (self->tts != NULL)
		self->api->SherpaOnnxDestroyOfflineTts(self->tts);
	g_free(self->model_dir);
	g_free(self->language);
	g_free(self->model);
	g_free(self->voices);
	g_free(self->tokens);
	g_free(self->lexicon);
	g_free(self->data_dir);
	G_OBJECT_CLASS(ai_sherpa_synthesizer_parent_class)->finalize(object);
}
static void
ai_sherpa_synthesizer_class_init(AiSherpaSynthesizerClass *klass)
{
	GObjectClass *oc = G_OBJECT_CLASS(klass);
	oc->finalize = finalize;
	oc->get_property = get_property;
	oc->set_property = set_property;
	/**
	 * AiSherpaSynthesizer:model-dir:
	 *
	 * The voice's directory, under the name it was published with.
	 */
	g_object_class_install_property(
		oc, PROP_MODEL_DIR,
		g_param_spec_string("model-dir", "Model directory", "Where the voice model is", NULL,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
								G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_SPEAKER,
		g_param_spec_uint("speaker", "Speaker", "Which of the model's voices, from 0", 0,
						  G_MAXINT, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_SPEED,
		g_param_spec_double("speed", "Speed", "How fast to speak; 1 is as recorded", 0.25, 4.0,
							1.0,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
	/**
	 * AiSherpaSynthesizer:language:
	 *
	 * How to pronounce the text, as espeak-ng names it ("en-us", "en-gb",
	 * "sv"); unset takes the model's word for it.
	 */
	g_object_class_install_property(
		oc, PROP_LANGUAGE,
		g_param_spec_string("language", "Language", "How to pronounce the text", NULL,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
								G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_THREADS,
		g_param_spec_uint("threads", "Threads", "Threads to run the model with; 0 to choose", 0,
						  64, 0,
						  G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
}
static void
ai_sherpa_synthesizer_init(AiSherpaSynthesizer *self)
{
	self->worker = g_thread_pool_new(work, self, 1, FALSE, NULL);
}
/**
 * ai_sherpa_synthesizer_new:
 * @model_dir: a sherpa-onnx voice's directory
 * @error: return location for a #GError
 *
 * Fails with %G_IO_ERROR_NOT_SUPPORTED when sherpa-onnx is not installed or
 * the voice is of no kind this runs.
 *
 * Returns: (transfer full) (nullable): a synthesizer that runs in this process
 */
AiSherpaSynthesizer *
ai_sherpa_synthesizer_new(const gchar *model_dir, GError **error)
{
	return g_initable_new(AI_TYPE_SHERPA_SYNTHESIZER, NULL, error, "model-dir", model_dir, NULL);
}
