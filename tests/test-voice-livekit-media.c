/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice-mocks.h"
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <string.h>

/*
 * The LiveKit transport's outbound path, end to end, with no server and no
 * network: two stand-in elements register under the LiveKit factory names.
 * The sink ends in an appsink "peer" that plays at the pipeline clock, so it
 * hears what a caller would hear and when. The source adds and removes
 * participant tracks on demand, like a caller who mutes and unmutes.
 *
 * These tests pin ai-glib issue #3: what the peer hears is exactly the
 * speech written, nothing of a finished or cancelled utterance comes back
 * later, silence follows speech at once, and media elements do not pile up
 * over a call.
 */

#define TEST_RATE 48000

/* ---- What reached a pad: the samples, and when each buffer arrived ---- */

typedef struct {
	gint64 at;		/* monotonic time the buffer arrived */
	gsize offset;	/* byte offset of the buffer in Record.pcm */
	gsize size;
	gboolean speech; /* any non-zero sample */
	guint rate;
	GstClockTime pts, duration;
} Mark;

typedef struct {
	GMutex lock;
	GByteArray *pcm;
	GArray *marks;
} Record;

static Record at_src, at_peer;

static void
record_reset(Record *r)
{
	g_mutex_lock(&r->lock);
	if (r->pcm == NULL) {
		r->pcm = g_byte_array_new();
		r->marks = g_array_new(FALSE, FALSE, sizeof(Mark));
	}
	g_byte_array_set_size(r->pcm, 0);
	g_array_set_size(r->marks, 0);
	g_mutex_unlock(&r->lock);
}

static void
record_buffer(Record *r, GstBuffer *buffer, guint rate)
{
	GstMapInfo map;
	Mark m;
	gsize i;
	if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
		return;
	m.at = g_get_monotonic_time();
	m.size = map.size;
	m.rate = rate;
	m.pts = GST_BUFFER_PTS(buffer);
	m.duration = GST_BUFFER_DURATION(buffer);
	m.speech = FALSE;
	for (i = 0; i < map.size; i++)
		if (map.data[i] != 0) {
			m.speech = TRUE;
			break;
		}
	g_mutex_lock(&r->lock);
	m.offset = r->pcm->len;
	g_byte_array_append(r->pcm, map.data, map.size);
	g_array_append_val(r->marks, m);
	g_mutex_unlock(&r->lock);
	gst_buffer_unmap(buffer, &map);
}

static guint
caps_rate(GstCaps *caps)
{
	gint rate = 0;
	if (caps != NULL && gst_caps_get_size(caps) > 0)
		gst_structure_get_int(gst_caps_get_structure(caps, 0), "rate", &rate);
	return (guint)rate;
}

/* The speech in a record: from its first non-zero byte to its last. */
static GBytes *
record_speech(Record *r)
{
	gsize first, last;
	GBytes *out;
	g_mutex_lock(&r->lock);
	for (first = 0; first < r->pcm->len && r->pcm->data[first] == 0; first++)
		;
	for (last = r->pcm->len; last > first && r->pcm->data[last - 1] == 0; last--)
		;
	/* Whole samples: a sample whose low byte is zero still counts. */
	first -= first % 2;
	last += last % 2;
	out = g_bytes_new(r->pcm->data + first, last - first);
	g_mutex_unlock(&r->lock);
	return out;
}

/* Bytes of speech that arrived at or after @since (monotonic). */
static gsize
record_speech_since(Record *r, gint64 since)
{
	gsize n = 0;
	guint i;
	g_mutex_lock(&r->lock);
	for (i = 0; i < r->marks->len; i++) {
		Mark *m = &g_array_index(r->marks, Mark, i);
		if (m->at >= since && m->speech)
			n += m->size;
	}
	g_mutex_unlock(&r->lock);
	return n;
}

/* Each buffer starts where the one before it ended, give or take a sample:
 * a gap or an overlap is a discontinuity the peer would hear. */
static void
assert_continuous(Record *r)
{
	guint i;
	g_mutex_lock(&r->lock);
	g_assert_cmpuint(r->marks->len, >, 1);
	for (i = 1; i < r->marks->len; i++) {
		Mark *prev = &g_array_index(r->marks, Mark, i - 1);
		Mark *m = &g_array_index(r->marks, Mark, i);
		GstClockTimeDiff step;
		g_assert_true(GST_CLOCK_TIME_IS_VALID(m->pts));
		g_assert_true(GST_CLOCK_TIME_IS_VALID(prev->duration));
		step = GST_CLOCK_DIFF(prev->pts + prev->duration, m->pts);
		if (ABS(step) > (GstClockTimeDiff)(GST_SECOND / TEST_RATE))
			g_error("discontinuity of %" G_GINT64_FORMAT " ns at buffer %u", step, i);
	}
	g_mutex_unlock(&r->lock);
}

/* ---- Stand-in signaller: the transport only reads connection-state ---- */

typedef struct {
	GObject parent;
	gchar *url, *token, *room;
	gint state;
} FakeSignaller;
typedef GObjectClass FakeSignallerClass;
G_DEFINE_TYPE(FakeSignaller, fake_signaller, G_TYPE_OBJECT)

static void
fake_signaller_get(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	FakeSignaller *s = (FakeSignaller *)object;
	if (id == 1)
		g_value_set_string(value, s->url);
	else if (id == 2)
		g_value_set_string(value, s->token);
	else if (id == 3)
		g_value_set_string(value, s->room);
	else
		g_value_set_int(value, s->state);
}
static void
fake_signaller_set(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	FakeSignaller *s = (FakeSignaller *)object;
	gchar **field = id == 1 ? &s->url : id == 2 ? &s->token : id == 3 ? &s->room : NULL;
	if (field != NULL) {
		g_free(*field);
		*field = g_value_dup_string(value);
	} else
		s->state = g_value_get_int(value);
}
static void
fake_signaller_finalize(GObject *object)
{
	FakeSignaller *s = (FakeSignaller *)object;
	g_free(s->url);
	g_free(s->token);
	g_free(s->room);
	G_OBJECT_CLASS(fake_signaller_parent_class)->finalize(object);
}
static void
fake_signaller_class_init(FakeSignallerClass *c)
{
	c->get_property = fake_signaller_get;
	c->set_property = fake_signaller_set;
	c->finalize = fake_signaller_finalize;
	g_object_class_install_property(
		c, 1, g_param_spec_string("ws-url", "", "", NULL, G_PARAM_READWRITE));
	g_object_class_install_property(
		c, 2, g_param_spec_string("auth-token", "", "", NULL, G_PARAM_READWRITE));
	g_object_class_install_property(
		c, 3, g_param_spec_string("room-name", "", "", NULL, G_PARAM_READWRITE));
	g_object_class_install_property(
		c, 4,
		g_param_spec_int("connection-state", "", "", 0, 10, 3, G_PARAM_READWRITE));
}
static void
fake_signaller_init(FakeSignaller *s)
{
	s->state = 3; /* connected */
}

/* ---- Stand-in livekitwebrtcsink: each audio pad is a peer that listens ---- */

typedef struct {
	GstBin parent;
	FakeSignaller *signaller;
	gchar *stun;
} FakeLkSink;
typedef GstBinClass FakeLkSinkClass;
G_DEFINE_TYPE(FakeLkSink, fake_lk_sink, GST_TYPE_BIN)

/* The sink the transport made last: a recovery makes a new one. */
static GstElement *current_sink;

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE(
	"audio_%u", GST_PAD_SINK, GST_PAD_REQUEST, GST_STATIC_CAPS_ANY);

static GstFlowReturn
peer_sample(GstAppSink *sink, gpointer data)
{
	GstSample *sample = gst_app_sink_pull_sample(sink);
	if (sample == NULL)
		return GST_FLOW_EOS;
	record_buffer(&at_peer, gst_sample_get_buffer(sample),
				  caps_rate(gst_sample_get_caps(sample)));
	gst_sample_unref(sample);
	return GST_FLOW_OK;
}

static GstPad *
fake_lk_sink_request(GstElement *element, GstPadTemplate *templ, const gchar *name,
					 const GstCaps *caps)
{
	GstElement *peer = gst_element_factory_make("appsink", NULL);
	GstAppSinkCallbacks callbacks;
	GstPad *target, *ghost;
	memset(&callbacks, 0, sizeof(callbacks));
	callbacks.new_sample = peer_sample;
	/* sync: the peer hears each sample when the clock reaches it. */
	g_object_set(peer, "sync", TRUE, "async", FALSE, NULL);
	gst_app_sink_set_callbacks(GST_APP_SINK(peer), &callbacks, NULL, NULL);
	gst_bin_add(GST_BIN(element), peer);
	target = gst_element_get_static_pad(peer, "sink");
	ghost = gst_ghost_pad_new_from_template(name != NULL ? name : "audio_0", target, templ);
	gst_object_unref(target);
	gst_pad_set_active(ghost, TRUE);
	gst_element_add_pad(element, ghost);
	gst_element_sync_state_with_parent(peer);
	return ghost;
}
static void
fake_lk_get(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	FakeLkSink *s = (FakeLkSink *)object;
	if (id == 1)
		g_value_set_object(value, s->signaller);
	else
		g_value_set_string(value, s->stun);
}
static void
fake_lk_set(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	FakeLkSink *s = (FakeLkSink *)object;
	if (id == 2) {
		g_free(s->stun);
		s->stun = g_value_dup_string(value);
	}
}
static void
fake_lk_finalize(GObject *object)
{
	FakeLkSink *s = (FakeLkSink *)object;
	g_clear_object(&s->signaller);
	g_free(s->stun);
	G_OBJECT_CLASS(fake_lk_sink_parent_class)->finalize(object);
}
static void
install_common(GObjectClass *oc)
{
	g_object_class_install_property(
		oc, 1,
		g_param_spec_object("signaller", "", "", G_TYPE_OBJECT, G_PARAM_READABLE));
	g_object_class_install_property(
		oc, 2, g_param_spec_string("stun-server", "", "", NULL, G_PARAM_READWRITE));
}
static void
fake_lk_sink_class_init(FakeLkSinkClass *c)
{
	GObjectClass *oc = G_OBJECT_CLASS(c);
	GstElementClass *ec = GST_ELEMENT_CLASS(c);
	oc->get_property = fake_lk_get;
	oc->set_property = fake_lk_set;
	oc->finalize = fake_lk_finalize;
	install_common(oc);
	g_signal_new("encoder-setup", G_TYPE_FROM_CLASS(c), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
				 NULL, G_TYPE_BOOLEAN, 3, G_TYPE_STRING, G_TYPE_STRING, GST_TYPE_ELEMENT);
	gst_element_class_add_static_pad_template(ec, &sink_template);
	gst_element_class_set_static_metadata(ec, "Fake LiveKit sink", "Sink/Audio",
										  "Test stand-in", "ai-glib");
	ec->request_new_pad = fake_lk_sink_request;
}
static void
fake_lk_sink_init(FakeLkSink *s)
{
	s->signaller = g_object_new(fake_signaller_get_type(), NULL);
	current_sink = GST_ELEMENT(s);
}

/* ---- Stand-in livekitwebrtcsrc: tracks come and go on request ---- */

typedef struct {
	GstPad parent;
	GstStructure *info;
} FakeTrackPad;
typedef GstPadClass FakeTrackPadClass;
G_DEFINE_TYPE(FakeTrackPad, fake_track_pad, GST_TYPE_PAD)

static void
fake_track_pad_get(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	g_value_set_boxed(value, ((FakeTrackPad *)object)->info);
}
static void
fake_track_pad_finalize(GObject *object)
{
	g_clear_pointer(&((FakeTrackPad *)object)->info, gst_structure_free);
	G_OBJECT_CLASS(fake_track_pad_parent_class)->finalize(object);
}
static void
fake_track_pad_class_init(FakeTrackPadClass *c)
{
	GObjectClass *oc = G_OBJECT_CLASS(c);
	oc->get_property = fake_track_pad_get;
	oc->finalize = fake_track_pad_finalize;
	g_object_class_install_property(
		oc, 1,
		g_param_spec_boxed("participant-info", "", "", GST_TYPE_STRUCTURE, G_PARAM_READABLE));
}
static void
fake_track_pad_init(FakeTrackPad *p)
{
}

typedef struct {
	GstBin parent;
	FakeSignaller *signaller;
	gchar *stun;
	guint tracks;
} FakeLkSrc;
typedef GstBinClass FakeLkSrcClass;
G_DEFINE_TYPE(FakeLkSrc, fake_lk_src, GST_TYPE_BIN)

static GstElement *current_src;

/* How the transport's build went: a test sets slow_build_ms to make each
 * stand-in source take that long to make, like a plugin loaded from disk the
 * first time, and reads where it was made. srcs_alive counts stand-in
 * sources not yet finalised: a pipeline that leaks keeps its source. */
static gint slow_build_ms, srcs_alive;
static GThread *src_made_on;
static gboolean src_made_owning_main;

static void
fake_lk_src_get(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	FakeLkSrc *s = (FakeLkSrc *)object;
	if (id == 1)
		g_value_set_object(value, s->signaller);
	else
		g_value_set_string(value, s->stun);
}
static void
fake_lk_src_set(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	FakeLkSrc *s = (FakeLkSrc *)object;
	if (id == 2) {
		g_free(s->stun);
		s->stun = g_value_dup_string(value);
	}
}
static void
fake_lk_src_finalize(GObject *object)
{
	FakeLkSrc *s = (FakeLkSrc *)object;
	g_clear_object(&s->signaller);
	g_free(s->stun);
	g_atomic_int_add(&srcs_alive, -1);
	G_OBJECT_CLASS(fake_lk_src_parent_class)->finalize(object);
}
static void
fake_lk_src_class_init(FakeLkSrcClass *c)
{
	GObjectClass *oc = G_OBJECT_CLASS(c);
	GstElementClass *ec = GST_ELEMENT_CLASS(c);
	oc->get_property = fake_lk_src_get;
	oc->set_property = fake_lk_src_set;
	oc->finalize = fake_lk_src_finalize;
	install_common(oc);
	gst_element_class_set_static_metadata(ec, "Fake LiveKit source", "Source/Audio",
										  "Test stand-in", "ai-glib");
}
static void
fake_lk_src_init(FakeLkSrc *s)
{
	s->signaller = g_object_new(fake_signaller_get_type(), NULL);
	current_src = GST_ELEMENT(s);
	g_atomic_int_inc(&srcs_alive);
	src_made_on = g_thread_self();
	src_made_owning_main = g_main_context_is_owner(g_main_context_default());
	if (g_atomic_int_get(&slow_build_ms) > 0)
		g_usleep((gulong)g_atomic_int_get(&slow_build_ms) * 1000);
}

/* A caller publishes a microphone track. */
static GstPad *
add_track(const gchar *identity)
{
	FakeLkSrc *src = (FakeLkSrc *)current_src;
	g_autofree gchar *name = g_strdup_printf("audio_%u", src->tracks++);
	FakeTrackPad *pad = g_object_new(fake_track_pad_get_type(), "name", name, "direction",
									 GST_PAD_SRC, NULL);
	pad->info = gst_structure_new("participant", "identity", G_TYPE_STRING, identity, "name",
								  G_TYPE_STRING, identity, NULL);
	gst_pad_set_active(GST_PAD(pad), TRUE);
	gst_element_add_pad(current_src, GST_PAD(pad));
	return GST_PAD(pad);
}

/* ---- Media elements alive in the process ---- */

static gint resamplers_alive, resamplers_made;

static void
resampler_gone(gpointer data, GObject *where)
{
	g_atomic_int_add(&resamplers_alive, -1);
}

static GstPadProbeReturn
src_probe(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
	GstCaps *caps = gst_pad_get_current_caps(pad);
	record_buffer(&at_src, GST_PAD_PROBE_INFO_BUFFER(info), caps_rate(caps));
	if (caps != NULL)
		gst_caps_unref(caps);
	return GST_PAD_PROBE_OK;
}

static gboolean
element_added(GSignalInvocationHint *hint, guint n, const GValue *values, gpointer data)
{
	GstElement *element = g_value_get_object(&values[1]);
	GstElementFactory *factory = gst_element_get_factory(element);
	const gchar *kind =
		factory != NULL ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)) : "";
	if (g_strcmp0(kind, "audioresample") == 0) {
		g_atomic_int_inc(&resamplers_alive);
		g_atomic_int_inc(&resamplers_made);
		g_object_weak_ref(G_OBJECT(element), resampler_gone, NULL);
	}
	if (g_strcmp0(kind, "appsrc") == 0 &&
		g_strcmp0(GST_ELEMENT_NAME(element), "voice-output") == 0) {
		GstPad *pad = gst_element_get_static_pad(element, "src");
		gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, src_probe, NULL, NULL);
		gst_object_unref(pad);
	}
	return TRUE;
}

static gboolean
available(void)
{
	static gsize once = 0;
	if (g_once_init_enter(&once)) {
		gst_init(NULL, NULL);
		gst_element_register(NULL, "livekitwebrtcsink", GST_RANK_NONE,
							 fake_lk_sink_get_type());
		gst_element_register(NULL, "livekitwebrtcsrc", GST_RANK_NONE,
							 fake_lk_src_get_type());
		g_signal_add_emission_hook(g_signal_lookup("element-added", GST_TYPE_BIN), 0,
								   element_added, NULL, NULL);
		g_once_init_leave(&once, 1);
	}
	return gst_element_factory_find("appsink") != NULL &&
		   gst_element_factory_find("audioresample") != NULL &&
		   gst_element_factory_find("audioconvert") != NULL;
}

/* ---- Driving the main context ---- */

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

typedef struct {
	gboolean done;
	GError *error;
	gint64 at;
} Done;

static void
join_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Done *d = data;
	ai_audio_transport_join_finish(AI_AUDIO_TRANSPORT(source), result, &d->error);
	d->at = g_get_monotonic_time();
	d->done = TRUE;
}
static void
leave_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Done *d = data;
	ai_audio_transport_leave_finish(AI_AUDIO_TRANSPORT(source), result, &d->error);
	d->at = g_get_monotonic_time();
	d->done = TRUE;
}
static void
write_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Done *d = data;
	ai_audio_transport_write_pcm_finish(AI_AUDIO_TRANSPORT(source), result, &d->error);
	d->at = g_get_monotonic_time();
	d->done = TRUE;
}

/* A publisher JWT whose subject is "agent"; only the subject is read. */
#define TOKEN "x.eyJzdWIiOiJhZ2VudCJ9.y"

static AiLivekitTransport *
join(guint reconnect_attempts)
{
	AiLivekitTransport *t = g_object_new(AI_TYPE_LIVEKIT_TRANSPORT, "url", "ws://unused",
										 "receive-token", TOKEN, "reconnect-attempts",
										 reconnect_attempts, "reconnect-delay-ms", 1, NULL);
	Done d = {0};
	record_reset(&at_src);
	record_reset(&at_peer);
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), "room", TOKEN, NULL, join_done,
								  &d);
	wait_for(&d.done, 5000);
	g_assert_true(d.done);
	g_assert_no_error(d.error);
	/* Let the peer hear the stream start. */
	pump(100);
	return t;
}
static void
leave(AiLivekitTransport *t)
{
	Done d = {0};
	ai_audio_transport_leave_async(AI_AUDIO_TRANSPORT(t), NULL, leave_done, &d);
	wait_for(&d.done, 5000);
	g_assert_true(d.done);
	g_assert_no_error(d.error);
	g_object_unref(t);
	/* The pipeline stops on a worker; give it time to let go. */
	pump(200);
}

/* Speech that is never zero, so where it starts and ends is unambiguous,
 * and @seed tells one utterance from another. */
static GBytes *
utterance(guint seed, guint rate, guint ms)
{
	guint n = rate * ms / 1000, i;
	gint16 *s = g_new(gint16, n);
	for (i = 0; i < n; i++)
		s[i] = (gint16)(1000 * (gint)seed + 1 + (gint)(i % 97) * 7);
	return g_bytes_new_take(s, n * sizeof(gint16));
}

static void
assert_concatenation(GBytes *heard, GBytes *a, GBytes *b)
{
	gsize size_a = g_bytes_get_size(a), size_b = g_bytes_get_size(b);
	gsize size = g_bytes_get_size(heard);
	const guint8 *h = g_bytes_get_data(heard, NULL);
	g_assert_cmpuint(size, ==, size_a + size_b);
	g_assert_true(memcmp(h, g_bytes_get_data(a, NULL), size_a) == 0);
	g_assert_true(memcmp(h + size_a, g_bytes_get_data(b, NULL), size_b) == 0);
}

/* Two writes back to back reach the peer as exactly their concatenation:
 * not a sample missing, repeated or added, and nothing after the second. */
static void
test_back_to_back(gconstpointer data)
{
	guint rate = GPOINTER_TO_UINT(data);
	g_autoptr(GBytes) a = utterance(1, rate, 300);
	g_autoptr(GBytes) b = utterance(2, rate, 300);
	g_autoptr(GBytes) sent = NULL;
	Done da = {0}, db = {0};
	AiLivekitTransport *t;
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	t = join(0);
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(t), a, rate, NULL, write_done,
									   &da);
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(t), b, rate, NULL, write_done,
									   &db);
	wait_for(&db.done, 5000);
	g_assert_true(da.done && db.done);
	g_assert_no_error(da.error);
	g_assert_no_error(db.error);
	pump(300);
	sent = record_speech(&at_src);
	assert_concatenation(sent, a, b);
	/* One running timeline from silence through both writes and back, on
	 * both sides of the converter, including across a change of rate. */
	assert_continuous(&at_src);
	assert_continuous(&at_peer);
	if (rate == TEST_RATE) {
		/* No resampling at the call's own rate: the peer hears the same. */
		g_autoptr(GBytes) heard = record_speech(&at_peer);
		assert_concatenation(heard, a, b);
	}
	leave(t);
}

/* A cancelled write stops at once: nothing of it is pushed after the
 * cancellation is reported, and the peer hears none of it later. */
static void
test_cancelled(void)
{
	g_autoptr(GBytes) a = utterance(3, TEST_RATE, 3000);
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	Done d = {0};
	AiLivekitTransport *t;
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	t = join(0);
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(t), a, TEST_RATE, cancel,
									   write_done, &d);
	pump(300);
	g_assert_false(d.done);
	g_cancellable_cancel(cancel);
	wait_for(&d.done, 1000);
	g_assert_true(d.done);
	g_assert_error(d.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	pump(400);
	/* The transport pushes at most one 10 ms buffer ahead of the clock, so
	 * that one may already be in GStreamer when the cancellation lands; the
	 * probe sees it when the peer plays it. Nothing after it. */
	g_assert_cmpuint(record_speech_since(&at_src, d.at), <=, 2 * TEST_RATE / 100);
	g_assert_cmpuint(record_speech_since(&at_peer, d.at + 30000), ==, 0);
	g_clear_error(&d.error);
	leave(t);
}

/* ---- The voice session on the real transport ---- */

/* Synthesises each line as utterance(seed): "1" -> seed 1, and so on. */
typedef struct {
	GObject parent;
} ToneSynth;
typedef GObjectClass ToneSynthClass;
static void
tone_iface(AiSpeechSynthesizerInterface *iface);
G_DEFINE_TYPE_WITH_CODE(ToneSynth, tone_synth, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_SYNTHESIZER, tone_iface))
static void
tone_synth_class_init(ToneSynthClass *c)
{
}
static void
tone_synth_init(ToneSynth *s)
{
}
static void
tone_synthesize(AiSpeechSynthesizer *self, const gchar *text, GCancellable *cancel,
				GAsyncReadyCallback cb, gpointer data)
{
	g_autoptr(GTask) task = g_task_new(self, cancel, cb, data);
	g_autoptr(GBytes) pcm = utterance((guint)g_ascii_strtoull(text, NULL, 10), TEST_RATE, 400);
	g_signal_emit_by_name(self, "audio", pcm, TEST_RATE);
	g_task_return_boolean(task, TRUE);
}
static gboolean
tone_finish(AiSpeechSynthesizer *self, GAsyncResult *result, GError **error)
{
	return g_task_propagate_boolean(G_TASK(result), error);
}
static void
tone_iface(AiSpeechSynthesizerInterface *iface)
{
	iface->synthesize_async = tone_synthesize;
	iface->synthesize_finish = tone_finish;
}

typedef struct {
	AiLivekitTransport *transport;
	TestRecognizer *stt;
	ToneSynth *tts;
	TestActivity *vad;
	AiMockProvider *provider;
	AiConversation *conversation;
	AiVoiceSession *session;
	gint64 listening_at;
	guint listening;
} Call;

static void
on_state(AiVoiceSession *s, gint state, gpointer data)
{
	Call *c = data;
	if (state == AI_VOICE_LISTENING) {
		c->listening_at = g_get_monotonic_time();
		c->listening++;
	}
}
static void
call_start(Call *c, guint reconnect_attempts)
{
	c->transport = join(reconnect_attempts);
	c->stt = g_object_new(test_recognizer_get_type(), NULL);
	c->tts = g_object_new(tone_synth_get_type(), NULL);
	c->vad = g_object_new(test_activity_get_type(), NULL);
	c->provider = ai_mock_provider_new();
	c->conversation = ai_conversation_new(G_OBJECT(c->provider));
	c->session = ai_voice_session_new(AI_AUDIO_TRANSPORT(c->transport),
									  AI_SPEECH_RECOGNIZER(c->stt),
									  AI_SPEECH_SYNTHESIZER(c->tts),
									  AI_VOICE_ACTIVITY(c->vad), c->conversation);
	g_signal_connect(c->session, "state-changed", G_CALLBACK(on_state), c);
}
/* Says @text and waits until the session listens again. */
static void
call_say(Call *c, const gchar *text)
{
	guint before = c->listening;
	gint64 limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	ai_voice_session_say(c->session, text);
	while (c->listening == before && g_get_monotonic_time() < limit)
		pump(5);
	g_assert_cmpuint(c->listening, >, before);
}
static void
call_end(Call *c)
{
	ai_voice_session_stop(c->session);
	g_clear_object(&c->session);
	leave(g_steal_pointer(&c->transport));
	g_clear_object(&c->conversation);
	g_clear_object(&c->provider);
	g_clear_object(&c->vad);
	g_clear_object(&c->tts);
	g_clear_object(&c->stt);
}

/* Two say() lines back to back reach the peer as exactly their
 * concatenation, and nothing of either plays after the session listens. */
static void
test_two_says(void)
{
	g_autoptr(GBytes) a = utterance(1, TEST_RATE, 400);
	g_autoptr(GBytes) b = utterance(2, TEST_RATE, 400);
	g_autoptr(GBytes) heard = NULL;
	Call c = {0};
	gint64 limit;
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	call_start(&c, 0);
	ai_voice_session_say(c.session, "1");
	ai_voice_session_say(c.session, "2");
	limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (c.listening == 0 && g_get_monotonic_time() < limit)
		pump(5);
	g_assert_cmpuint(c.listening, ==, 1);
	pump(400);
	heard = record_speech(&at_peer);
	assert_concatenation(heard, a, b);
	call_end(&c);
}

/* The peer hears silence within 100 ms of the session listening, and no
 * speech after it: a finished reply leaves nothing to play. */
static void
test_silence_when_listening(void)
{
	Call c = {0};
	guint i;
	gboolean silent = FALSE;
	gint64 first_silent = 0;
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	call_start(&c, 0);
	call_say(&c, "4");
	pump(400);
	g_mutex_lock(&at_peer.lock);
	for (i = 0; i < at_peer.marks->len; i++) {
		Mark *m = &g_array_index(at_peer.marks, Mark, i);
		if (m->at >= c.listening_at && !m->speech) {
			silent = TRUE;
			first_silent = m->at;
			break;
		}
	}
	g_mutex_unlock(&at_peer.lock);
	g_assert_true(silent);
	g_assert_cmpint(first_silent - c.listening_at, <, 100000);
	g_assert_cmpuint(record_speech_since(&at_peer, c.listening_at + 50000), ==, 0);
	call_end(&c);
}

/* A media failure soon after a reply finished: the call recovers, and the
 * caller hears no part of the finished reply again. */
static void
test_recovery_after_reply(void)
{
	Call c = {0};
	gint64 limit;
	guint made;
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	call_start(&c, 3);
	call_say(&c, "5");
	made = (guint)g_atomic_int_get(&resamplers_made);
	GST_ELEMENT_ERROR(current_sink, RESOURCE, FAILED, ("media lost"), (NULL));
	/* Recovered when a new sink exists and the new pipeline plays. */
	limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while ((guint)g_atomic_int_get(&resamplers_made) == made &&
		   g_get_monotonic_time() < limit)
		pump(5);
	record_reset(&at_src);
	pump(600);
	g_assert_cmpuint(record_speech_since(&at_src, 0), ==, 0);
	call_end(&c);
}

/* A media failure in the middle of a write: the write survives the
 * recovery and completes, and the caller hears all of it, with at most the
 * 20 ms resumed before the cut heard twice. */
static void
test_recovery_mid_write(void)
{
	g_autoptr(GBytes) a = utterance(6, TEST_RATE, 1500);
	gsize size = g_bytes_get_size(a), heard;
	AiLivekitTransport *t;
	Done d = {0};
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	t = join(3);
	ai_audio_transport_write_pcm_async(AI_AUDIO_TRANSPORT(t), a, TEST_RATE, NULL, write_done,
									   &d);
	pump(400);
	g_assert_false(d.done);
	GST_ELEMENT_ERROR(current_sink, RESOURCE, FAILED, ("media lost"), (NULL));
	wait_for(&d.done, 8000);
	g_assert_true(d.done);
	g_assert_no_error(d.error);
	pump(200);
	heard = record_speech_since(&at_src, 0);
	/* The old pipeline may drop the one buffer it held when it stopped. */
	g_assert_cmpuint(heard, >=, size - 2 * TEST_RATE / 100);
	g_assert_cmpuint(heard, <=, size + 2 * (TEST_RATE / 50));
	leave(t);
}

/* Media elements do not pile up over a call: not per line spoken, not per
 * track a caller publishes and withdraws, not per recovery. */
static void
test_no_element_growth(void)
{
	Call c = {0};
	gint base, after_first;
	guint i;
	gchar text[8];
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	pump(300); /* earlier tests' pipelines let go */
	base = g_atomic_int_get(&resamplers_alive);
	call_start(&c, 3);
	call_say(&c, "1");
	after_first = g_atomic_int_get(&resamplers_alive);
	/* One outbound converter for the call. */
	g_assert_cmpint(after_first - base, ==, 1);
	for (i = 2; i < 8; i++) {
		g_snprintf(text, sizeof(text), "%u", i % 9 + 1);
		call_say(&c, text);
	}
	g_assert_cmpint(g_atomic_int_get(&resamplers_alive), ==, after_first);
	/* A caller muting and unmuting: each track is received through its own
	 * chain, which goes when the track does. */
	for (i = 0; i < 6; i++) {
		GstPad *pad = add_track("caller");
		pump(30);
		gst_element_remove_pad(current_src, pad);
		pump(30);
	}
	pump(300);
	g_assert_cmpint(g_atomic_int_get(&resamplers_alive), ==, after_first);
	call_end(&c);
	g_assert_cmpint(g_atomic_int_get(&resamplers_alive), ==, base);
}

/* ---- The pipeline is built off the main loop (VENTURE #296) ---- */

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

/* Making the LiveKit elements can load plugins from disk. With the stand-in
 * source taking 600 ms to make, join_async() returns at once, the main loop
 * keeps running throughout, and the source is made on a thread that is not
 * the main context's owner. */
static void
test_build_off_main_loop(void)
{
	GMainContext *main_context = g_main_context_default();
	Heartbeat h = {0};
	GSource *beat;
	AiLivekitTransport *t;
	Done d = {0};
	gint64 called, returned;
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	/* The test thread owns the main context throughout, as a running
	 * GMainLoop's thread does, so "is owner" means "on the main loop". */
	g_assert_true(g_main_context_acquire(main_context));
	t = g_object_new(AI_TYPE_LIVEKIT_TRANSPORT, "url", "ws://unused", "receive-token", TOKEN,
					 "reconnect-attempts", 0, NULL);
	record_reset(&at_src);
	record_reset(&at_peer);
	beat = g_timeout_source_new(10);
	g_source_set_callback(beat, heartbeat, &h, NULL);
	g_source_attach(beat, main_context);
	src_made_on = NULL;
	g_atomic_int_set(&slow_build_ms, 600);
	called = h.last = g_get_monotonic_time();
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), "room", TOKEN, NULL, join_done, &d);
	returned = g_get_monotonic_time();
	/* Bounded: a join that never finishes fails here, not by hanging. */
	wait_for(&d.done, 5000);
	g_atomic_int_set(&slow_build_ms, 0);
	g_source_destroy(beat);
	g_source_unref(beat);
	g_test_message("join_async returned after %" G_GINT64_FORMAT " us; joined after %" G_GINT64_FORMAT
				   " us; longest main-loop gap %" G_GINT64_FORMAT " us over %u ticks",
				   returned - called, d.at - called, h.longest, h.ticks);
	g_assert_true(d.done);
	g_assert_no_error(d.error);
	g_assert_nonnull(src_made_on);
	g_assert_true(src_made_on != g_thread_self());
	g_assert_false(src_made_owning_main);
	g_assert_cmpint(returned - called, <, 100000);
	/* The build took 600 ms; the main loop never stopped for more than a
	 * fraction of it. */
	g_assert_cmpint(d.at - called, >=, 600000);
	g_assert_cmpint(h.longest, <, 300000);
	g_assert_cmpuint(h.ticks, >=, 20);
	leave(t);
	g_main_context_release(main_context);
}

typedef enum {
	STOP_BY_CANCEL,
	STOP_BY_LEAVE,
	STOP_BY_DISPOSE,
} StopHow;

/* A join stopped while its pipeline is still being built -- by its
 * cancellable, a leave, or dispose -- is answered CANCELLED, and the
 * half-built pipeline is released: no stand-in source and no resampler of
 * it is left alive. */
static void
test_stopped_while_building(gconstpointer data)
{
	StopHow how = (StopHow)GPOINTER_TO_INT(data);
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	AiLivekitTransport *t;
	Done d = {0}, l = {0};
	gint srcs_before, resamplers_before;
	gint64 limit;
	if (!available()) {
		g_test_skip("GStreamer base elements unavailable");
		return;
	}
	pump(300); /* earlier tests' pipelines let go */
	/* The appsrc probe records into these; run alone, nothing else has. */
	record_reset(&at_src);
	record_reset(&at_peer);
	srcs_before = g_atomic_int_get(&srcs_alive);
	resamplers_before = g_atomic_int_get(&resamplers_alive);
	t = g_object_new(AI_TYPE_LIVEKIT_TRANSPORT, "url", "ws://unused", "receive-token", TOKEN,
					 "reconnect-attempts", 0, NULL);
	g_atomic_int_set(&slow_build_ms, 300);
	ai_audio_transport_join_async(AI_AUDIO_TRANSPORT(t), "room", TOKEN, cancel, join_done,
								  &d);
	pump(50);
	g_assert_false(d.done);
	if (how == STOP_BY_CANCEL)
		g_cancellable_cancel(cancel);
	else if (how == STOP_BY_LEAVE) {
		ai_audio_transport_leave_async(AI_AUDIO_TRANSPORT(t), NULL, leave_done, &l);
		wait_for(&l.done, 2000);
		g_assert_true(l.done);
		g_assert_no_error(l.error);
	} else
		g_object_run_dispose(G_OBJECT(t));
	wait_for(&d.done, 2000);
	g_assert_true(d.done);
	g_assert_error(d.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&d.error);
	g_object_unref(t);
	/* The worker finishes its build, then the pipeline is released on
	 * another worker. Wait for that, bounded. */
	limit = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
	while ((g_atomic_int_get(&srcs_alive) != srcs_before ||
			g_atomic_int_get(&resamplers_alive) != resamplers_before) &&
		   g_get_monotonic_time() < limit)
		pump(10);
	g_atomic_int_set(&slow_build_ms, 0);
	g_assert_cmpint(g_atomic_int_get(&srcs_alive), ==, srcs_before);
	g_assert_cmpint(g_atomic_int_get(&resamplers_alive), ==, resamplers_before);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_data_func("/voice/livekit-media/back-to-back",
						 GUINT_TO_POINTER(TEST_RATE), test_back_to_back);
	g_test_add_data_func("/voice/livekit-media/back-to-back-24k", GUINT_TO_POINTER(24000),
						 test_back_to_back);
	g_test_add_func("/voice/livekit-media/cancelled", test_cancelled);
	g_test_add_func("/voice/livekit-media/two-says", test_two_says);
	g_test_add_func("/voice/livekit-media/silence-when-listening",
					test_silence_when_listening);
	g_test_add_func("/voice/livekit-media/recovery-after-reply", test_recovery_after_reply);
	g_test_add_func("/voice/livekit-media/recovery-mid-write", test_recovery_mid_write);
	g_test_add_func("/voice/livekit-media/no-element-growth", test_no_element_growth);
	g_test_add_func("/voice/livekit-media/build-off-main-loop", test_build_off_main_loop);
	g_test_add_data_func("/voice/livekit-media/building/cancelled",
						 GINT_TO_POINTER(STOP_BY_CANCEL), test_stopped_while_building);
	g_test_add_data_func("/voice/livekit-media/building/left", GINT_TO_POINTER(STOP_BY_LEAVE),
						 test_stopped_while_building);
	g_test_add_data_func("/voice/livekit-media/building/disposed",
						 GINT_TO_POINTER(STOP_BY_DISPOSE), test_stopped_while_building);
	return g_test_run();
}
