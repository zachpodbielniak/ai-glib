/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-sherpa-recognizer.h"
#include "voice/ai-sherpa-private.h"
#include <string.h>

/**
 * SECTION:ai-sherpa-recognizer
 * @title: AiSherpaRecognizer
 * @short_description: Speech to text in this process, with no service
 *
 * Runs a sherpa-onnx speech model from a directory, as unpacked from that
 * project's releases: a streaming or whole-utterance transducer (Zipformer,
 * Parakeet TDT), Whisper, SenseVoice or a NeMo CTC model.  Nothing leaves
 * the machine.  One thread does all the work, so the main loop never waits;
 * the model is read there too, starting when the recognizer is made.
 */
#define RATE 16000
#define BACKLOG_BYTES (60 * RATE * 2)	 /* fed and not yet decoded */
#define UTTERANCE_BYTES (300 * RATE * 2) /* five minutes */

typedef enum {
	FAMILY_TRANSDUCER,
	FAMILY_WHISPER,
	FAMILY_SENSE_VOICE,
	FAMILY_NEMO_CTC
} Family;
/* The model and what it was made from; shared with the worker, so it
 * outlives a recognizer that goes while an utterance is being decoded. */
typedef struct {
	gatomicrefcount refs;
	const AiSherpaApi *api;
	gchar *encoder, *decoder, *joiner, *model, *tokens, *language;
	Family family;
	gboolean streaming;
	guint threads;
	gint closed; /* atomic: the recognizer is gone */
	/* the worker's */
	gboolean tried;
	const SherpaOnnxOnlineRecognizer *online;
	const SherpaOnnxOfflineRecognizer *offline;
} Engine;
struct _AiSherpaRecognizer {
	GObject parent_instance;
	gchar *model_dir, *language;
	guint threads, partial_ms;
	AiSherpaMode mode;
	Engine *engine;
	GThreadPool *worker; /* one thread: an utterance is heard in order */
	GHashTable *utterances;
};
typedef struct {
	gatomicrefcount refs;
	Engine *engine;
	GWeakRef owner;
	GMainContext *context;
	gchar *speaker;
	guint partial_samples;
	gint cancelled; /* atomic */
	gint backlog;	/* atomic: bytes fed and not decoded */
	/* the main thread's */
	gsize fed;
	gboolean ended;
	/* the worker's */
	const SherpaOnnxOnlineStream *stream;
	GArray *samples;
	guint decoded;
	gchar *said;
} Utterance;
typedef struct {
	Utterance *utterance; /* NULL: only read the model */
	Engine *engine;
	GBytes *pcm;
	gboolean end;
} Job;
typedef struct {
	Utterance *utterance;
	gchar *text;
	GError *error;
	gboolean final;
} Result;
enum {
	PROP_0,
	PROP_MODEL_DIR,
	PROP_MODE,
	PROP_LANGUAGE,
	PROP_THREADS,
	PROP_PARTIAL_INTERVAL
};
static void
recognizer_iface(AiSpeechRecognizerInterface *iface);
static void
initable_iface(GInitableIface *iface);
G_DEFINE_TYPE_WITH_CODE(AiSherpaRecognizer, ai_sherpa_recognizer, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_RECOGNIZER, recognizer_iface)
							G_IMPLEMENT_INTERFACE(G_TYPE_INITABLE, initable_iface))

/**
 * ai_sherpa_mode_get_type:
 *
 * Returns: the registered #AiSherpaMode type
 */
GType
ai_sherpa_mode_get_type(void)
{
	static gsize type_id;
	if (g_once_init_enter(&type_id)) {
		static const GEnumValue values[] = {
			{AI_SHERPA_MODE_AUTO, "AI_SHERPA_MODE_AUTO", "auto"},
			{AI_SHERPA_MODE_STREAMING, "AI_SHERPA_MODE_STREAMING", "streaming"},
			{AI_SHERPA_MODE_WHOLE, "AI_SHERPA_MODE_WHOLE", "whole"},
			{0, NULL, NULL}};
		GType registered = g_enum_register_static("AiSherpaMode", values);
		g_once_init_leave(&type_id, registered);
	}
	return type_id;
}

static Engine *
engine_ref(Engine *e)
{
	g_atomic_ref_count_inc(&e->refs);
	return e;
}
static void
engine_unref(Engine *e)
{
	if (!g_atomic_ref_count_dec(&e->refs))
		return;
	if (e->online != NULL)
		e->api->SherpaOnnxDestroyOnlineRecognizer(e->online);
	if (e->offline != NULL)
		e->api->SherpaOnnxDestroyOfflineRecognizer(e->offline);
	g_free(e->encoder);
	g_free(e->decoder);
	g_free(e->joiner);
	g_free(e->model);
	g_free(e->tokens);
	g_free(e->language);
	g_free(e);
}
static Utterance *
utterance_ref(Utterance *u)
{
	g_atomic_ref_count_inc(&u->refs);
	return u;
}
static void
utterance_unref(Utterance *u)
{
	if (!g_atomic_ref_count_dec(&u->refs))
		return;
	if (u->stream != NULL)
		u->engine->api->SherpaOnnxDestroyOnlineStream(u->stream);
	g_array_unref(u->samples);
	g_free(u->said);
	g_free(u->speaker);
	g_main_context_unref(u->context);
	g_weak_ref_clear(&u->owner);
	engine_unref(u->engine);
	g_free(u);
}
/* Leaving the table is what stops an utterance, however it leaves. */
static void
utterance_drop(gpointer data)
{
	Utterance *u = data;
	g_atomic_int_set(&u->cancelled, TRUE);
	utterance_unref(u);
}
static void
job_free(gpointer data)
{
	Job *job = data;
	g_clear_pointer(&job->utterance, utterance_unref);
	g_clear_pointer(&job->pcm, g_bytes_unref);
	engine_unref(job->engine);
	g_free(job);
}

/* ---- the worker ---- */

static void
result_free(gpointer data)
{
	Result *r = data;
	utterance_unref(r->utterance);
	g_free(r->text);
	g_clear_error(&r->error);
	g_free(r);
}
static gboolean
deliver(gpointer data)
{
	Result *r = data;
	Utterance *u = r->utterance;
	g_autoptr(AiSherpaRecognizer) self = g_weak_ref_get(&u->owner);
	if (self == NULL || g_hash_table_lookup(self->utterances, u->speaker) != u)
		return G_SOURCE_REMOVE;
	if (r->final || r->error != NULL)
		g_hash_table_remove(self->utterances, u->speaker);
	if (r->error != NULL)
		g_signal_emit_by_name(self, "error", u->speaker, r->error);
	else
		g_signal_emit_by_name(self, "transcript", u->speaker, r->text, r->final);
	return G_SOURCE_REMOVE;
}
static void
post(Utterance *u, gchar *text, GError *error, gboolean final)
{
	Result *r = g_new0(Result, 1);
	GSource *source = g_idle_source_new();
	r->utterance = utterance_ref(u);
	r->text = text;
	r->error = error;
	r->final = final;
	/* One priority for all of them, so they arrive in order. */
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, deliver, r, result_free);
	g_source_attach(source, u->context);
	g_source_unref(source);
}
static void
load(Engine *e)
{
	if (e->tried)
		return;
	e->tried = TRUE;
	if (e->streaming) {
		SherpaOnnxOnlineRecognizerConfig c;
		memset(&c, 0, sizeof c);
		c.feat_config.sample_rate = RATE;
		c.feat_config.feature_dim = 80;
		c.model_config.tokens = e->tokens;
		c.model_config.num_threads = ai_sherpa_threads(e->threads);
		c.model_config.provider = "cpu";
		c.decoding_method = "greedy_search";
		if (e->family == FAMILY_NEMO_CTC)
			c.model_config.nemo_ctc.model = e->model;
		else {
			c.model_config.transducer.encoder = e->encoder;
			c.model_config.transducer.decoder = e->decoder;
			c.model_config.transducer.joiner = e->joiner;
		}
		e->online = e->api->SherpaOnnxCreateOnlineRecognizer(&c);
	} else {
		SherpaOnnxOfflineRecognizerConfig c;
		memset(&c, 0, sizeof c);
		c.feat_config.sample_rate = RATE;
		c.feat_config.feature_dim = 80;
		c.model_config.tokens = e->tokens;
		c.model_config.num_threads = ai_sherpa_threads(e->threads);
		c.model_config.provider = "cpu";
		c.decoding_method = "greedy_search";
		switch (e->family) {
		case FAMILY_TRANSDUCER:
			c.model_config.transducer.encoder = e->encoder;
			c.model_config.transducer.decoder = e->decoder;
			c.model_config.transducer.joiner = e->joiner;
			break;
		case FAMILY_WHISPER:
			c.model_config.whisper.encoder = e->encoder;
			c.model_config.whisper.decoder = e->decoder;
			c.model_config.whisper.language = e->language;
			c.model_config.whisper.task = "transcribe";
			c.model_config.whisper.tail_paddings = -1;
			break;
		case FAMILY_SENSE_VOICE:
			c.model_config.sense_voice.model = e->model;
			c.model_config.sense_voice.language = e->language;
			c.model_config.sense_voice.use_itn = 1;
			break;
		case FAMILY_NEMO_CTC:
			c.model_config.nemo_ctc.model = e->model;
			break;
		}
		e->offline = e->api->SherpaOnnxCreateOfflineRecognizer(&c);
	}
}
/* Several models only know capitals; read aloud or shown, that is shouting. */
static gchar *
tidy(const gchar *text)
{
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	const gchar *p;
	guint capitals = 0;
	g_strstrip(valid);
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p)) {
		gunichar c = g_utf8_get_char(p);
		if (g_unichar_islower(c))
			return g_steal_pointer(&valid);
		capitals += g_unichar_isupper(c) ? 1 : 0;
	}
	return capitals > 1 ? g_utf8_strdown(valid, -1) : g_steal_pointer(&valid);
}
/* Decodes what the stream has; what it makes of it so far. */
static gchar *
decode_stream(Utterance *u)
{
	const AiSherpaApi *api = u->engine->api;
	const SherpaOnnxOnlineRecognizerResult *result;
	gchar *text;
	while (!g_atomic_int_get(&u->cancelled) &&
		   api->SherpaOnnxIsOnlineStreamReady(u->engine->online, u->stream))
		api->SherpaOnnxDecodeOnlineStream(u->engine->online, u->stream);
	result = api->SherpaOnnxGetOnlineStreamResult(u->engine->online, u->stream);
	text = tidy(result != NULL ? result->text : NULL);
	if (result != NULL)
		api->SherpaOnnxDestroyOnlineRecognizerResult(result);
	return text;
}
static gchar *
decode_whole(Utterance *u)
{
	const AiSherpaApi *api = u->engine->api;
	const SherpaOnnxOfflineStream *stream;
	const SherpaOnnxOfflineRecognizerResult *result;
	gchar *text;
	if (u->samples->len == 0)
		return g_strdup("");
	stream = api->SherpaOnnxCreateOfflineStream(u->engine->offline);
	if (stream == NULL)
		return g_strdup("");
	api->SherpaOnnxAcceptWaveformOffline(stream, RATE, (const float *)(void *)u->samples->data,
										 (gint)u->samples->len);
	api->SherpaOnnxDecodeOfflineStream(u->engine->offline, stream);
	result = api->SherpaOnnxGetOfflineStreamResult(stream);
	text = tidy(result != NULL ? result->text : NULL);
	if (result != NULL)
		api->SherpaOnnxDestroyOfflineRecognizerResult(result);
	api->SherpaOnnxDestroyOfflineStream(stream);
	return text;
}
/* Takes TEXT; says it when it is news. */
static void
partial(Utterance *u, gchar *text)
{
	if (*text == '\0' || g_strcmp0(text, u->said) == 0) {
		g_free(text);
		return;
	}
	g_free(u->said);
	u->said = g_strdup(text);
	post(u, text, NULL, FALSE);
}
static void
hear(Utterance *u, GBytes *pcm)
{
	Engine *e = u->engine;
	gsize n, i;
	const guint8 *raw = g_bytes_get_data(pcm, &n);
	guint from = u->samples->len;
	gint left;
	g_array_set_size(u->samples, from + (guint)(n / 2));
	for (i = 0; i < n / 2; i++)
		g_array_index(u->samples, gfloat, from + i) =
			(gfloat)(gint16)(raw[2 * i] | (raw[2 * i + 1] << 8)) / 32768.0f;
	left = g_atomic_int_add(&u->backlog, -(gint)n) - (gint)n;
	if (e->online != NULL) {
		e->api->SherpaOnnxOnlineStreamAcceptWaveform(
			u->stream, RATE, (const float *)(void *)u->samples->data, (gint)u->samples->len);
		g_array_set_size(u->samples, 0);
		partial(u, decode_stream(u));
	} else if (u->partial_samples > 0 && left == 0 &&
			   u->samples->len - u->decoded >= u->partial_samples) {
		/* Only when caught up: a machine too slow for partials gives the
		 * whole utterance sooner without them. */
		u->decoded = u->samples->len;
		partial(u, decode_whole(u));
	}
}
static void
finish(Utterance *u)
{
	Engine *e = u->engine;
	gchar *text;
	if (e->online != NULL) {
		/* The last word is held back until what follows it is heard. */
		g_autofree gfloat *quiet = g_new0(gfloat, RATE * 2 / 3);
		e->api->SherpaOnnxOnlineStreamAcceptWaveform(u->stream, RATE, quiet, RATE * 2 / 3);
		e->api->SherpaOnnxOnlineStreamInputFinished(u->stream);
		text = decode_stream(u);
	} else
		text = decode_whole(u);
	post(u, text, NULL, TRUE);
}
static void
work(gpointer data, gpointer unused)
{
	Job *job = data;
	Utterance *u = job->utterance;
	Engine *e = job->engine;
	if (g_atomic_int_get(&e->closed) || (u != NULL && g_atomic_int_get(&u->cancelled))) {
		job_free(job);
		return;
	}
	load(e);
	if (u != NULL && e->online == NULL && e->offline == NULL) {
		g_atomic_int_set(&u->cancelled, TRUE); /* say it once */
		post(u, NULL,
			 g_error_new_literal(G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
								 "sherpa-onnx could not read the speech model"),
			 FALSE);
	} else if (u != NULL) {
		if (e->online != NULL && u->stream == NULL)
			u->stream = e->api->SherpaOnnxCreateOnlineStream(e->online);
		if (job->pcm != NULL)
			hear(u, job->pcm);
		if (job->end)
			finish(u);
	}
	job_free(job);
}
static void
submit(AiSherpaRecognizer *self, Utterance *u, GBytes *pcm, gboolean end)
{
	Job *job = g_new0(Job, 1);
	job->engine = engine_ref(self->engine);
	job->utterance = u != NULL ? utterance_ref(u) : NULL;
	job->pcm = pcm != NULL ? g_bytes_ref(pcm) : NULL;
	job->end = end;
	g_thread_pool_push(self->worker, job, NULL);
}

/* ---- the recognizer ---- */

static gboolean
begin(AiSpeechRecognizer *recognizer, const gchar *speaker, GError **error)
{
	AiSherpaRecognizer *self = AI_SHERPA_RECOGNIZER(recognizer);
	Utterance *u;
	if (self->engine == NULL || speaker == NULL || *speaker == '\0' ||
		g_hash_table_contains(self->utterances, speaker)) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING,
							"STT stream already active or invalid id");
		return FALSE;
	}
	u = g_new0(Utterance, 1);
	g_atomic_ref_count_init(&u->refs);
	u->engine = engine_ref(self->engine);
	u->context = g_main_context_ref_thread_default();
	u->speaker = g_strdup(speaker);
	u->samples = g_array_new(FALSE, FALSE, sizeof(gfloat));
	u->partial_samples = self->partial_ms * (RATE / 1000);
	g_weak_ref_init(&u->owner, self);
	g_hash_table_insert(self->utterances, g_strdup(speaker), u);
	return TRUE;
}
static gboolean
feed(AiSpeechRecognizer *recognizer, const gchar *speaker, GBytes *pcm, GError **error)
{
	AiSherpaRecognizer *self = AI_SHERPA_RECOGNIZER(recognizer);
	Utterance *u = g_hash_table_lookup(self->utterances, speaker);
	gsize n = g_bytes_get_size(pcm);
	if (u == NULL || u->ended || n % 2 != 0) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
							"Invalid PCM or closed STT stream");
		return FALSE;
	}
	if (n > UTTERANCE_BYTES - u->fed ||
		n > BACKLOG_BYTES - (gsize)g_atomic_int_get(&u->backlog)) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
							"The utterance is too long, or this machine is too slow for the "
							"speech model");
		return FALSE;
	}
	if (n == 0)
		return TRUE;
	u->fed += n;
	g_atomic_int_add(&u->backlog, (gint)n);
	submit(self, u, pcm, FALSE);
	return TRUE;
}
static void
end(AiSpeechRecognizer *recognizer, const gchar *speaker)
{
	AiSherpaRecognizer *self = AI_SHERPA_RECOGNIZER(recognizer);
	Utterance *u = g_hash_table_lookup(self->utterances, speaker);
	if (u == NULL || u->ended)
		return;
	u->ended = TRUE;
	submit(self, u, NULL, TRUE);
}
static void
cancel(AiSpeechRecognizer *recognizer, const gchar *speaker)
{
	g_hash_table_remove(AI_SHERPA_RECOGNIZER(recognizer)->utterances, speaker);
}
static void
recognizer_iface(AiSpeechRecognizerInterface *iface)
{
	iface->begin = begin;
	iface->feed = feed;
	iface->end = end;
	iface->cancel = cancel;
}

/* Works out what is in the directory.  sherpa-onnx ends the process when it
 * is handed a model of another kind, so nothing is guessed at. */
static gboolean
initialize(GInitable *initable, GCancellable *cancellable, GError **error)
{
	AiSherpaRecognizer *self = AI_SHERPA_RECOGNIZER(initable);
	const AiSherpaApi *api;
	const gchar *dir = self->model_dir;
	Engine *e;
	gboolean says_streaming, understood = TRUE;
	if (dir == NULL || !g_file_test(dir, G_FILE_TEST_IS_DIR)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no speech model in %s",
					dir != NULL ? dir : "(unset)");
		return FALSE;
	}
	api = ai_sherpa_api(error);
	if (api == NULL)
		return FALSE;
	e = g_new0(Engine, 1);
	g_atomic_ref_count_init(&e->refs);
	e->api = api;
	e->threads = self->threads;
	e->language = g_strdup(self->language != NULL ? self->language : "");
	e->encoder = ai_sherpa_find(dir, "encoder", ".onnx");
	e->decoder = ai_sherpa_find(dir, "decoder", ".onnx");
	e->joiner = ai_sherpa_find(dir, "joiner", ".onnx");
	e->model = ai_sherpa_find(dir, "model", ".onnx");
	e->tokens = ai_sherpa_find(dir, "tokens", ".txt");
	says_streaming = ai_sherpa_dir_says(dir, "streaming") ||
					 (e->encoder != NULL && strstr(e->encoder + strlen(dir), "chunk") != NULL);
	e->streaming = self->mode == AI_SHERPA_MODE_STREAMING ||
				   (self->mode == AI_SHERPA_MODE_AUTO && says_streaming);
	if (e->encoder != NULL && e->decoder != NULL && e->joiner != NULL)
		e->family = FAMILY_TRANSDUCER;
	else if (e->encoder != NULL && e->decoder != NULL && !e->streaming)
		e->family = FAMILY_WHISPER;
	else if (e->model != NULL && ai_sherpa_dir_says(dir, "sense-voice") && !e->streaming)
		e->family = FAMILY_SENSE_VOICE;
	else if (e->model != NULL &&
			 (ai_sherpa_dir_says(dir, "nemo") || ai_sherpa_dir_says(dir, "parakeet")))
		e->family = FAMILY_NEMO_CTC;
	else
		understood = FALSE;
	if (!understood || e->tokens == NULL) {
		if (understood)
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s has no tokens.txt", dir);
		else
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
						"%s is no speech model this can run: a transducer, Whisper, SenseVoice "
						"or NeMo CTC model for sherpa-onnx, in a directory with its own name",
						dir);
		engine_unref(e);
		return FALSE;
	}
	self->engine = e;
	/* Now, not when somebody is waiting to be heard. */
	submit(self, NULL, NULL, FALSE);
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
	AiSherpaRecognizer *self = AI_SHERPA_RECOGNIZER(object);
	switch (id) {
	case PROP_MODEL_DIR:
		g_value_set_string(value, self->model_dir);
		break;
	case PROP_MODE:
		g_value_set_enum(value, self->mode);
		break;
	case PROP_LANGUAGE:
		g_value_set_string(value, self->language);
		break;
	case PROP_THREADS:
		g_value_set_uint(value, self->threads);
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
	AiSherpaRecognizer *self = AI_SHERPA_RECOGNIZER(object);
	switch (id) {
	case PROP_MODEL_DIR:
		self->model_dir = g_value_dup_string(value);
		break;
	case PROP_MODE:
		self->mode = g_value_get_enum(value);
		break;
	case PROP_LANGUAGE:
		self->language = g_value_dup_string(value);
		break;
	case PROP_THREADS:
		self->threads = g_value_get_uint(value);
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
	AiSherpaRecognizer *self = AI_SHERPA_RECOGNIZER(object);
	g_hash_table_remove_all(self->utterances);
	/* What is being decoded now finishes on its own time, and what is queued
	 * behind it is let go of unheard.  Not the pool's own "immediate", which
	 * can leave a queued job, and with it the model, behind for good. */
	if (self->engine != NULL)
		g_atomic_int_set(&self->engine->closed, TRUE);
	if (self->worker != NULL)
		g_thread_pool_free(g_steal_pointer(&self->worker), FALSE, FALSE);
	g_clear_pointer(&self->engine, engine_unref);
	G_OBJECT_CLASS(ai_sherpa_recognizer_parent_class)->dispose(object);
}
static void
finalize(GObject *object)
{
	AiSherpaRecognizer *self = AI_SHERPA_RECOGNIZER(object);
	g_hash_table_unref(self->utterances);
	g_free(self->model_dir);
	g_free(self->language);
	G_OBJECT_CLASS(ai_sherpa_recognizer_parent_class)->finalize(object);
}
static void
ai_sherpa_recognizer_class_init(AiSherpaRecognizerClass *klass)
{
	GObjectClass *oc = G_OBJECT_CLASS(klass);
	oc->dispose = dispose;
	oc->finalize = finalize;
	oc->get_property = get_property;
	oc->set_property = set_property;
	/**
	 * AiSherpaRecognizer:model-dir:
	 *
	 * The model's directory, under the name it was published with: the name
	 * says things its files do not.
	 */
	g_object_class_install_property(
		oc, PROP_MODEL_DIR,
		g_param_spec_string("model-dir", "Model directory", "Where the speech model is", NULL,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
								G_PARAM_STATIC_STRINGS));
	/**
	 * AiSherpaRecognizer:mode:
	 *
	 * Whether the model is a streaming one, for a directory whose name does
	 * not say.  sherpa-onnx ends the process when told wrong.
	 */
	g_object_class_install_property(
		oc, PROP_MODE,
		g_param_spec_enum("mode", "Mode", "Whether the model is a streaming one",
						  AI_TYPE_SHERPA_MODE, AI_SHERPA_MODE_AUTO,
						  G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_LANGUAGE,
		g_param_spec_string("language", "Language",
							"Language being spoken (Whisper, SenseVoice); unset to work it out",
							NULL,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
								G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(
		oc, PROP_THREADS,
		g_param_spec_uint("threads", "Threads", "Threads to run the model with; 0 to choose", 0,
						  64, 0,
						  G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
	/**
	 * AiSherpaRecognizer:partial-interval-ms:
	 *
	 * For a model that takes whole utterances: also transcribe what has been
	 * said so far each time this much more has been, when the machine keeps
	 * up; 0 waits for the end.  An interruption is confirmed by words, so
	 * without this the caller has to finish a sentence to stop a reply.  A
	 * streaming model gives words as they come.
	 */
	g_object_class_install_property(
		oc, PROP_PARTIAL_INTERVAL,
		g_param_spec_uint("partial-interval-ms", "Partial interval",
						  "Milliseconds of speech between partial transcripts; 0: none", 0,
						  60000, 500,
						  G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS));
}
static void
ai_sherpa_recognizer_init(AiSherpaRecognizer *self)
{
	self->utterances =
		g_hash_table_new_full(g_str_hash, g_str_equal, g_free, utterance_drop);
	self->worker = g_thread_pool_new(work, NULL, 1, FALSE, NULL);
}
/**
 * ai_sherpa_recognizer_new:
 * @model_dir: a sherpa-onnx speech model's directory
 * @error: return location for a #GError
 *
 * Fails with %G_IO_ERROR_NOT_SUPPORTED when sherpa-onnx is not installed or
 * the model is of no kind this runs.  The model itself is read afterwards, on
 * the worker; one that cannot be is the first utterance's error.
 *
 * Returns: (transfer full) (nullable): a recognizer that runs in this process
 */
AiSherpaRecognizer *
ai_sherpa_recognizer_new(const gchar *model_dir, GError **error)
{
	return g_initable_new(AI_TYPE_SHERPA_RECOGNIZER, NULL, error, "model-dir", model_dir, NULL);
}
/**
 * ai_sherpa_is_available:
 * @error: return location for a #GError saying what to install
 *
 * Returns: whether speech can be heard and spoken in this process
 */
gboolean
ai_sherpa_is_available(GError **error)
{
	return ai_sherpa_api(error) != NULL;
}
