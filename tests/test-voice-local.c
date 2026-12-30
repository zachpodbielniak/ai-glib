/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <ai-glib.h>
#include <gst/gst.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

/* The local transport runs a voice session on this machine's microphone and
 * speaker: a small device next to someone, rather than a call. These tests
 * use test sources and a file sink, so they need no sound card. */

typedef struct {
	gsize bytes;
	gboolean loud;
	gchar *speaker;
	GError *error;
	gboolean done;
	gint64 at; /* monotonic time the join was answered */
} Heard;

static gboolean
available(void)
{
	gst_init(NULL, NULL);
	return gst_element_factory_find("audiotestsrc") != NULL &&
		   gst_element_factory_find("filesink") != NULL;
}
static void
wait_for(gboolean *flag, guint ms)
{
	gint64 limit = g_get_monotonic_time() + (gint64)ms * 1000;
	while (!*flag && g_get_monotonic_time() < limit) {
		while (g_main_context_iteration(NULL, FALSE))
			;
		g_usleep(1000);
	}
}
static void
pump(guint ms)
{
	gboolean never = FALSE;
	wait_for(&never, ms);
}
static void
joined(GObject *source, GAsyncResult *result, gpointer data)
{
	Heard *h = data;
	ai_audio_transport_join_finish(AI_AUDIO_TRANSPORT(source), result, &h->error);
	h->at = g_get_monotonic_time();
	h->done = TRUE;
}
static void
left(GObject *source, GAsyncResult *result, gpointer data)
{
	ai_audio_transport_leave_finish(AI_AUDIO_TRANSPORT(source), result, NULL);
	*(gboolean *)data = TRUE;
}
static void
on_joined(AiAudioTransport *t, const gchar *speaker, const gchar *name, gpointer data)
{
	Heard *h = data;
	g_free(h->speaker);
	h->speaker = g_strdup(speaker);
}
static void
on_audio(AiAudioTransport *t, const gchar *speaker, GBytes *pcm, gpointer data)
{
	Heard *h = data;
	gsize size, i;
	const gint16 *s = g_bytes_get_data(pcm, &size);
	g_assert_cmpstr(speaker, ==, "local");
	g_assert_cmpuint(size % 2, ==, 0);
	h->bytes += size;
	for (i = 0; i < size / 2; i++)
		if (ABS(s[i]) > 1000)
			h->loud = TRUE;
}
static AiLocalAudioTransport *
start(const gchar *input, const gchar *output, gboolean echo_cancel, Heard *h)
{
	AiLocalAudioTransport *t = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT, "input", input,
											"output", output, "echo-cancel", echo_cancel,
											NULL);
	g_signal_connect(t, "participant-joined", G_CALLBACK(on_joined), h);
	g_signal_connect(t, "audio", G_CALLBACK(on_audio), h);
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), NULL, NULL, NULL, joined, h);
	wait_for(&h->done, 5000);
	g_assert_true(h->done);
	g_assert_no_error(h->error);
	return t;
}
static void
stop(AiLocalAudioTransport *t)
{
	gboolean done = FALSE;
	ai_audio_transport_leave_async(AI_AUDIO_TRANSPORT(t), NULL, left, &done);
	wait_for(&done, 5000);
	g_assert_true(done);
	g_object_unref(t);
}
#if !defined(__SANITIZE_ADDRESS__)
static void
on_device_error(AiAudioTransport *t, GError *error, gpointer data)
{
	GError **seen = data;
	if (*seen == NULL)
		*seen = g_error_copy(error);
}
#endif
/*
 * The second call in one program cancels echo as the first did.
 *
 * webrtcdsp looks its probe up by name, "webrtcechoprobe0" unless told, and
 * GStreamer numbers unnamed elements for the life of the process.  So only
 * the first pipeline ever matched: the next call opened, and ended at once
 * with "No echo probe with name webrtcechoprobe0 found".  Two at a time are
 * here because each must have a probe of its own.
 *
 * Not under ASan, for the plugin's own leak: see test_capture().
 */
static void
test_echo_cancel_again(void)
{
#if defined(__SANITIZE_ADDRESS__)
	g_test_skip("GStreamer's webrtcechoprobe leaks a latency query (plugin bug)");
#else
	AiLocalAudioTransport *t[3];
	Heard h[3] = {{0}};
	GError *error = NULL;
	guint i;
	if (!available() || gst_element_factory_find("webrtcdsp") == NULL) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(t); i++) {
		t[i] = start("audiotestsrc is-live=true wave=sine freq=440 volume=0.5", "fakesink",
					 TRUE, &h[i]);
		g_signal_connect(t[i], "error", G_CALLBACK(on_device_error), &error);
		pump(400);
		g_assert_no_error(error);
		g_assert_cmpuint(h[i].bytes, >, 4000);
		/* The first is over before the second; the last two overlap. */
		if (i == 0)
			stop(t[i]);
	}
	stop(t[1]);
	stop(t[2]);
	for (i = 0; i < G_N_ELEMENTS(h); i++)
		g_free(h[i].speaker);
#endif
}
/* The microphone reaches the session as 16 kHz mono from one local speaker. */
static void
test_capture(gconstpointer data)
{
	gboolean echo_cancel = GPOINTER_TO_INT(data);
	Heard h = {0};
	AiLocalAudioTransport *t;
	if (!available() || (echo_cancel && gst_element_factory_find("webrtcdsp") == NULL)) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
#if defined(__SANITIZE_ADDRESS__)
	/*
	 * Not under ASan (VENTURE #837).  GStreamer's own webrtcechoprobe leaks
	 * a latency query every time the pipeline's latency is set:
	 * gst_webrtc_echo_probe_src_event() calls gst_query_new_latency() and
	 * gst_pad_query() and never unrefs the query -- the function has no
	 * call to gst_mini_object_unref() in libgstwebrtcdsp.so from
	 * gstreamer1-plugins-bad-free 1.28.9.  That is 456 bytes in two
	 * allocations made and owned inside the plugin, which ai-glib never
	 * sees and cannot free, so LeakSanitizer fails the binary at exit.
	 * The release build still runs this case; the plain capture case
	 * above still runs under ASan.
	 */
	if (echo_cancel) {
		g_test_skip("GStreamer's webrtcechoprobe leaks a latency query (plugin bug, "
					"not ai-glib memory); echo cancel is tested in the release build");
		return;
	}
#endif
	t = start("audiotestsrc is-live=true wave=sine freq=440 volume=0.5", "fakesink",
			  echo_cancel, &h);
	g_assert_cmpstr(h.speaker, ==, "local");
	pump(600);
	/* Roughly 0.6 s at 32000 bytes per second; generous either way. */
	g_assert_cmpuint(h.bytes, >, 8000);
	g_assert_cmpuint(h.bytes, <, 40000);
	g_assert_true(h.loud);
	stop(t);
	g_free(h.speaker);
}
typedef struct {
	gboolean done;
	GError *error;
	gint64 at;
} Write;
static void
written(GObject *source, GAsyncResult *result, gpointer data)
{
	Write *w = data;
	ai_audio_transport_write_pcm_finish(AI_AUDIO_TRANSPORT(source), result, &w->error);
	w->at = g_get_monotonic_time();
	w->done = TRUE;
}
static GBytes *
tone(guint rate, guint ms)
{
	gsize n = (gsize)rate * ms / 1000, i;
	gint16 *s = g_new(gint16, n);
	for (i = 0; i < n; i++)
		s[i] = (gint16)(8000 * sin(2 * G_PI * 440 * i / rate));
	return g_bytes_new_take(s, n * 2);
}
/* Samples in the file louder than silence: the speaker path runs continuously,
 * so its size says how long the test ran, not how much was spoken. */
static gsize
loud_samples(const gchar *path)
{
	g_autofree gchar *raw = NULL;
	gsize size = 0, i, n = 0;
	if (!g_file_get_contents(path, &raw, &size, NULL))
		return 0;
	for (i = 0; i + 1 < size; i += 2) {
		gint16 v = (gint16)((guint8)raw[i] | ((guint8)raw[i + 1] << 8));
		if (ABS(v) > 200)
			n++;
	}
	return n;
}
/* Speech plays at the speed it was spoken, and a write completes when it has
 * been played, not when it was queued: the session relies on that for what
 * the caller heard. */
static void
test_playback(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("voice-local-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "out.raw", NULL);
	g_autofree gchar *output = g_strdup_printf(
		"audio/x-raw,format=S16LE,rate=16000,channels=1 ! filesink location=%s", path);
	g_autoptr(GBytes) pcm = tone(24000, 1000);
	Heard h = {0};
	Write w = {0};
	AiLocalAudioTransport *t;
	gint64 begin;
	if (!available()) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	t = start("audiotestsrc is-live=true wave=silence", output, FALSE, &h);
	begin = g_get_monotonic_time();
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(t), pcm, 24000, NULL, written, &w);
	wait_for(&w.done, 5000);
	g_assert_true(w.done);
	g_assert_no_error(w.error);
	g_assert_cmpint(w.at - begin, >=, 800000);
	stop(t);
	/* One second at 16 kHz, resampled from 24 kHz, give or take a buffer. */
	g_assert_cmpuint(loud_samples(path), >, 14000);
	g_assert_cmpuint(loud_samples(path), <, 18000);
	g_remove(path);
	g_rmdir(dir);
	g_free(h.speaker);
}
/* A flush is how an interruption stops speech: the write is cancelled at
 * once, and the rest of it is never played. */
static void
test_flush(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("voice-local-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "out.raw", NULL);
	g_autofree gchar *output = g_strdup_printf(
		"audio/x-raw,format=S16LE,rate=16000,channels=1 ! filesink location=%s", path);
	g_autoptr(GBytes) pcm = tone(16000, 3000);
	Heard h = {0};
	Write w = {0};
	AiLocalAudioTransport *t;
	gint64 flushed;
	if (!available()) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	t = start("audiotestsrc is-live=true wave=silence", output, FALSE, &h);
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(t), pcm, 16000, NULL, written, &w);
	pump(300);
	g_assert_false(w.done);
	flushed = g_get_monotonic_time();
	ai_audio_transport_flush(AI_AUDIO_TRANSPORT(t));
	wait_for(&w.done, 1000);
	g_assert_true(w.done);
	g_assert_error(w.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_cmpint(w.at - flushed, <, 200000);
	pump(300);
	stop(t);
	/* About 0.3 s of the 3 s reached the speaker. */
	g_assert_cmpuint(loud_samples(path), <, 16000);
	g_clear_error(&w.error);
	g_remove(path);
	g_rmdir(dir);
	g_free(h.speaker);
}
/* A program with no other GStreamer user must not have to initialise it:
 * ai-call --local crashed parsing the first caps for want of gst_init(). */
static void
test_initialises_gstreamer(void)
{
	Heard h = {0};
	AiLocalAudioTransport *t;
	g_assert_false(gst_is_initialized());
	t = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT, "input",
					 "audiotestsrc is-live=true wave=silence", "output", "fakesink", NULL);
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), NULL, NULL, NULL, joined, &h);
	wait_for(&h.done, 5000);
	g_assert_true(h.done);
	if (h.error != NULL && g_error_matches(h.error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)) {
		g_test_skip("GStreamer test elements unavailable");
		g_clear_error(&h.error);
	} else {
		g_assert_no_error(h.error);
		stop(t);
		t = NULL;
	}
	g_clear_object(&t);
}
typedef struct {
	GstClockTime next;
	guint buffers, breaks;
} Continuity;
static gboolean
on_handoff(GSignalInvocationHint *hint, guint n, const GValue *values, gpointer data)
{
	Continuity *c = data;
	GstBuffer *buffer = g_value_get_boxed(&values[1]);
	GstClockTime pts = GST_BUFFER_PTS(buffer), duration = GST_BUFFER_DURATION(buffer);
	if (c->buffers > 0 && GST_CLOCK_TIME_IS_VALID(c->next) &&
		(pts > c->next + GST_MSECOND || pts + GST_MSECOND < c->next))
		c->breaks++;
	c->buffers++;
	c->next = GST_CLOCK_TIME_IS_VALID(duration) ? pts + duration : GST_CLOCK_TIME_NONE;
	return TRUE;
}
/* Speech reaches the speaker as one unbroken stream. Stamped with the time
 * each piece was pushed, scheduling jitter became gaps and overlaps, and every
 * one reset the resampler: on a small board that was choppy, quiet speech. */
static void
test_continuous(void)
{
	g_autoptr(GBytes) pcm = tone(24000, 1000);
	GstElement *probe;
	Continuity c = {GST_CLOCK_TIME_NONE, 0, 0};
	Heard h = {0};
	Write w = {0};
	AiLocalAudioTransport *t;
	guint signal;
	gulong hook;
	if (!available()) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	probe = gst_element_factory_make("fakesink", NULL);
	signal = g_signal_lookup("handoff", G_OBJECT_TYPE(probe));
	gst_object_unref(probe);
	hook = g_signal_add_emission_hook(signal, 0, on_handoff, &c, NULL);
	t = start("audiotestsrc is-live=true wave=silence",
			  "audio/x-raw,format=S16LE,rate=16000,channels=1 ! fakesink "
			  "signal-handoffs=true sync=true",
			  FALSE, &h);
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(t), pcm, 24000, NULL, written, &w);
	wait_for(&w.done, 5000);
	pump(300);
	stop(t);
	g_signal_remove_emission_hook(signal, hook);
	g_assert_no_error(w.error);
	g_assert_cmpuint(c.buffers, >, 20);
	g_assert_cmpuint(c.breaks, ==, 0);
	g_free(h.speaker);
}
static void
leave_when_written(GObject *source, GAsyncResult *result, gpointer data)
{
	Write *w = data;
	ai_audio_transport_write_pcm_finish(AI_AUDIO_TRANSPORT(source), result, &w->error);
	/* What ai-call does when its goodbye finishes playing. */
	ai_audio_transport_leave_async(AI_AUDIO_TRANSPORT(source), NULL, NULL, NULL);
	w->done = TRUE;
}
/* The last write's completion is where a program hangs up. The pipeline is
 * gone when the callback returns, and the playback tick that completed the
 * write must not go on pushing into it. */
static void
test_leave_from_completion(void)
{
	g_autoptr(GBytes) pcm = tone(16000, 200);
	Heard h = {0};
	Write w = {0};
	AiLocalAudioTransport *t;
	if (!available()) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	t = start("audiotestsrc is-live=true wave=silence", "fakesink sync=true", FALSE, &h);
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(t), pcm, 16000, NULL,
									   leave_when_written, &w);
	wait_for(&w.done, 5000);
	g_assert_true(w.done);
	g_assert_no_error(w.error);
	pump(200);
	g_object_unref(t);
	g_free(h.speaker);
}
/* A description that does not parse is a join error, not a crash. */
static void
test_bad_device(void)
{
	gst_init(NULL, NULL);
	AiLocalAudioTransport *t = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT, "input",
											"no-such-element-here", NULL);
	Heard h = {0};
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), NULL, NULL, NULL, joined, &h);
	wait_for(&h.done, 5000);
	g_assert_true(h.done);
	g_assert_nonnull(h.error);
	g_clear_error(&h.error);
	g_object_unref(t);
}
static void
count_joined(AiAudioTransport *t, const gchar *speaker, const gchar *name, gpointer data)
{
	(*(guint *)data)++;
}
/* Hanging up while the devices are still opening: the stop can run before the
 * start, which must then not leave a pipeline playing into a freed transport. */
static void
test_leave_while_opening(void)
{
	guint i;
	if (!available()) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	for (i = 0; i < 50; i++) {
		AiLocalAudioTransport *t = g_object_new(
			AI_TYPE_LOCAL_AUDIO_TRANSPORT, "input", "audiotestsrc is-live=true", "output",
			"fakesink sync=true", NULL);
		Heard h = {0};
		gboolean done = FALSE;
		ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), NULL, NULL, NULL, joined, &h);
		ai_audio_transport_leave_async(AI_AUDIO_TRANSPORT(t), NULL, left, &done);
		g_object_unref(t);
		wait_for(&h.done, 5000);
		wait_for(&done, 5000);
		g_assert_true(h.done && done);
		if (h.error != NULL)
			g_assert_error(h.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
		g_clear_error(&h.error);
	}
	pump(100);
}
/* Opened, closed and opened again before the first open finished: one join
 * each, and the first is not reported as the second's success. */
static void
test_rejoin_while_opening(void)
{
	AiLocalAudioTransport *t;
	Heard a = {0}, b = {0};
	gboolean done = FALSE;
	guint joins = 0;
	if (!available()) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	t = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT, "input", "audiotestsrc is-live=true",
					 "output", "fakesink sync=true", NULL);
	g_signal_connect(t, "participant-joined", G_CALLBACK(count_joined), &joins);
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), NULL, NULL, NULL, joined, &a);
	ai_audio_transport_leave_async(AI_AUDIO_TRANSPORT(t), NULL, left, &done);
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), NULL, NULL, NULL, joined, &b);
	wait_for(&a.done, 5000);
	wait_for(&b.done, 5000);
	wait_for(&done, 5000);
	g_assert_error(a.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_no_error(b.error);
	g_assert_cmpuint(joins, ==, 1);
	g_clear_error(&a.error);
	stop(t);
}
/* ---- The pipeline is built off the main loop (VENTURE #338) ---- */

/* A stand-in microphone: audiotestsrc, registered again as "aitestslowsrc"
 * with an instance init that takes slow_build_ms to run, like a plugin
 * loaded from disk the first time. It records the thread it was made on and
 * whether that thread owned the main context, and slow_alive counts those
 * not yet finalised: a pipeline that leaks keeps its source. */
static gint slow_build_ms, slow_alive;
static GThread *slow_made_on;
static gboolean slow_made_owning_main;
static GObjectClass *slow_parent_class;

static void
slow_src_finalize(GObject *object)
{
	g_atomic_int_add(&slow_alive, -1);
	slow_parent_class->finalize(object);
}
static void
slow_src_class_init(gpointer klass, gpointer data)
{
	slow_parent_class = g_type_class_peek_parent(klass);
	G_OBJECT_CLASS(klass)->finalize = slow_src_finalize;
}
static void
slow_src_init(GTypeInstance *instance, gpointer klass)
{
	g_atomic_int_inc(&slow_alive);
	slow_made_on = g_thread_self();
	slow_made_owning_main = g_main_context_is_owner(g_main_context_default());
	if (g_atomic_int_get(&slow_build_ms) > 0)
		g_usleep((gulong)g_atomic_int_get(&slow_build_ms) * 1000);
}
/* Registers the stand-in once; FALSE when audiotestsrc is not installed. */
static gboolean
slow_src_available(void)
{
	static GType type;
	GstElementFactory *factory;
	GstPluginFeature *loaded;
	GTypeQuery query;
	GTypeInfo info;
	GType parent;
	if (type != 0)
		return TRUE;
	if (!available())
		return FALSE;
	factory = gst_element_factory_find("audiotestsrc");
	loaded = gst_plugin_feature_load(GST_PLUGIN_FEATURE(factory));
	gst_object_unref(factory);
	if (loaded == NULL)
		return FALSE;
	parent = gst_element_factory_get_element_type(GST_ELEMENT_FACTORY(loaded));
	gst_object_unref(loaded);
	g_type_query(parent, &query);
	memset(&info, 0, sizeof(info));
	info.class_size = (guint16)query.class_size;
	info.class_init = slow_src_class_init;
	info.instance_size = (guint16)query.instance_size;
	info.instance_init = slow_src_init;
	type = g_type_register_static(parent, "AiTestSlowSrc", &info, 0);
	return gst_element_register(NULL, "aitestslowsrc", GST_RANK_NONE, type);
}

/* A 10 ms timeout on the main context: the longest it went without running
 * is how long the main loop was blocked. */
typedef struct {
	gint64 last, longest;
	guint ticks;
} Heartbeat;

static gboolean
heartbeat(gpointer data)
{
	Heartbeat *h = data;
	gint64 now = g_get_monotonic_time();
	h->longest = MAX(h->longest, now - h->last);
	h->last = now;
	h->ticks++;
	return G_SOURCE_CONTINUE;
}

/* Parsing the description loads each element's plugin from disk. With the
 * stand-in microphone taking 600 ms to make, join_async() returns at once,
 * the main loop keeps running throughout, and the microphone is made on a
 * thread that is not the main context's owner. */
static void
test_build_off_main_loop(void)
{
	GMainContext *main_context = g_main_context_default();
	Heartbeat beat_state = {0};
	GSource *beat;
	AiLocalAudioTransport *t;
	Heard h = {0};
	gint64 called, returned;
	if (!slow_src_available()) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	/* The test thread owns the main context throughout, as a running
	 * GMainLoop's thread does, so "is owner" means "on the main loop". */
	g_assert_true(g_main_context_acquire(main_context));
	t = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT, "input",
					 "aitestslowsrc is-live=true wave=silence", "output", "fakesink", NULL);
	beat = g_timeout_source_new(10);
	g_source_set_callback(beat, heartbeat, &beat_state, NULL);
	g_source_attach(beat, main_context);
	slow_made_on = NULL;
	g_atomic_int_set(&slow_build_ms, 600);
	called = beat_state.last = g_get_monotonic_time();
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), NULL, NULL, NULL, joined, &h);
	returned = g_get_monotonic_time();
	/* Bounded: a join that never finishes fails here, not by hanging. */
	wait_for(&h.done, 5000);
	g_atomic_int_set(&slow_build_ms, 0);
	g_source_destroy(beat);
	g_source_unref(beat);
	g_test_message("join_async returned after %" G_GINT64_FORMAT " us; joined after %" G_GINT64_FORMAT
				   " us; longest main-loop gap %" G_GINT64_FORMAT " us over %u ticks",
				   returned - called, h.at - called, beat_state.longest, beat_state.ticks);
	g_assert_true(h.done);
	g_assert_no_error(h.error);
	g_assert_nonnull(slow_made_on);
	g_assert_true(slow_made_on != g_thread_self());
	g_assert_false(slow_made_owning_main);
	g_assert_cmpint(returned - called, <, 100000);
	/* The build took 600 ms; the main loop never stopped for more than a
	 * fraction of it. */
	g_assert_cmpint(h.at - called, >=, 600000);
	g_assert_cmpint(beat_state.longest, <, 300000);
	g_assert_cmpuint(beat_state.ticks, >=, 20);
	stop(t);
	g_main_context_release(main_context);
}

typedef enum {
	STOP_BY_CANCEL,
	STOP_BY_LEAVE,
	STOP_BY_DISPOSE,
} StopHow;

/* A join stopped while its pipeline is still being built -- by its
 * cancellable, a leave, or dispose -- is answered CANCELLED once, and the
 * half-built pipeline is released: no stand-in microphone is left alive. */
static void
test_stopped_while_building(gconstpointer data)
{
	StopHow how = (StopHow)GPOINTER_TO_INT(data);
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	AiLocalAudioTransport *t;
	Heard h = {0};
	gboolean left_done = FALSE;
	gint before;
	gint64 called, returned, limit;
	if (!slow_src_available()) {
		g_test_skip("GStreamer test elements unavailable");
		return;
	}
	pump(100); /* earlier tests' pipelines let go */
	before = g_atomic_int_get(&slow_alive);
	t = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT, "input",
					 "aitestslowsrc is-live=true wave=silence", "output", "fakesink", NULL);
	g_atomic_int_set(&slow_build_ms, 300);
	called = g_get_monotonic_time();
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), NULL, NULL, cancel, joined, &h);
	returned = g_get_monotonic_time();
	/* Still building: the join must not have waited for the parse. */
	g_assert_cmpint(returned - called, <, 100000);
	pump(50);
	g_assert_false(h.done);
	if (how == STOP_BY_CANCEL)
		g_cancellable_cancel(cancel);
	else if (how == STOP_BY_LEAVE) {
		ai_audio_transport_leave_async(AI_AUDIO_TRANSPORT(t), NULL, left, &left_done);
		wait_for(&left_done, 2000);
		g_assert_true(left_done);
	} else
		g_object_run_dispose(G_OBJECT(t));
	wait_for(&h.done, 2000);
	g_assert_true(h.done);
	g_assert_error(h.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&h.error);
	/* The build finishing afterwards does not answer the join again. */
	h.done = FALSE;
	pump(400);
	g_assert_false(h.done);
	g_object_unref(t);
	/* The worker finishes its build, then the pipeline is released on
	 * another worker. Wait for that, bounded. */
	limit = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
	while (g_atomic_int_get(&slow_alive) != before && g_get_monotonic_time() < limit)
		pump(10);
	g_atomic_int_set(&slow_build_ms, 0);
	g_assert_cmpint(g_atomic_int_get(&slow_alive), ==, before);
	g_free(h.speaker);
}
int
main(int argc, char **argv)
{
	/* No gst_init() here: the first test proves the transport does it. */
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/voice/local/initialises-gstreamer", test_initialises_gstreamer);
	g_test_add_data_func("/voice/local/capture", GINT_TO_POINTER(FALSE), test_capture);
	g_test_add_data_func("/voice/local/capture-echo-cancel", GINT_TO_POINTER(TRUE),
						 test_capture);
	g_test_add_func("/voice/local/echo-cancel-again", test_echo_cancel_again);
	g_test_add_func("/voice/local/playback-paced", test_playback);
	g_test_add_func("/voice/local/flush", test_flush);
	g_test_add_func("/voice/local/continuous", test_continuous);
	g_test_add_func("/voice/local/leave-from-completion", test_leave_from_completion);
	g_test_add_func("/voice/local/bad-device", test_bad_device);
	g_test_add_func("/voice/local/leave-while-opening", test_leave_while_opening);
	g_test_add_func("/voice/local/rejoin-while-opening", test_rejoin_while_opening);
	g_test_add_func("/voice/local/build-off-main-loop", test_build_off_main_loop);
	g_test_add_data_func("/voice/local/building/cancelled", GINT_TO_POINTER(STOP_BY_CANCEL),
						 test_stopped_while_building);
	g_test_add_data_func("/voice/local/building/left", GINT_TO_POINTER(STOP_BY_LEAVE),
						 test_stopped_while_building);
	g_test_add_data_func("/voice/local/building/disposed", GINT_TO_POINTER(STOP_BY_DISPOSE),
						 test_stopped_while_building);
	return g_test_run();
}
