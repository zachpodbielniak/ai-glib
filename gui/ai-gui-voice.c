/*
 * ai-gui-voice.c - Speaking into the message, and hearing an answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The microphone is open only while the red bar is there, and what was
 * said goes into the draft and never to a model by itself.  Reading aloud
 * opens no microphone: its transport has silence for an input.
 */

#include <gst/gst.h>

#include "ai-gui-draft.h"
#include "ai-gui-hub.h"
#include "ai-gui-i18n.h"
#include "ai-gui-voice.h"

#define SPEAKER "local"
#define SILENT_INPUT "audiotestsrc is-live=true wave=silence"
#define LONGEST_US (10 * 60 * G_USEC_PER_SEC)

static gchar *voice_input;        /* the microphone that was chosen */
static gchar *voice_output;

void
ai_gui_voice_set_devices(
	const gchar *input,
	const gchar *output
){
	g_set_str(&voice_input, input);
	g_set_str(&voice_output, output);
}

const gchar *
ai_gui_voice_get_input(void)
{
	return voice_input;
}

/* ================================================================
 * What is configured
 * ================================================================ */

/* The library has an address for a service on this machine whether there
 * is one or not.  Somebody who set one up said so: in the environment, or
 * with an address of their own.  Without that there is no microphone. */
static gchar *
voice_url_read(const gchar *property)
{
	g_autoptr(AiConfig) config = ai_config_new();
	GParamSpec *pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(config), property);
	const gchar *variable = g_str_equal(property, "voice-stt-url") ? "AI_VOICE_STT_URL" : "AI_VOICE_TTS_URL";
	g_auto(GValue) value = G_VALUE_INIT;

	g_value_init(&value, G_TYPE_STRING);
	g_object_get_property(G_OBJECT(config), property, &value);
	if (g_value_get_string(&value) == NULL || *g_value_get_string(&value) == '\0' ||
	    (g_param_value_defaults(pspec, &value) && g_getenv(variable) == NULL))
		return NULL;
	return g_value_dup_string(&value);
}

/* Read once: it is asked for under every movement of the pointer. */
static gchar *
voice_url(const gchar *property)
{
	static GHashTable *known;
	gpointer url = NULL;

	if (known == NULL)
		known = g_hash_table_new(g_str_hash, g_str_equal);
	if (!g_hash_table_lookup_extended(known, property, NULL, &url))
	{
		url = voice_url_read(property);
		g_hash_table_insert(known, (gpointer)g_intern_string(property), url);
	}
	return g_strdup(url);
}

gboolean
ai_gui_voice_can_listen(void)
{
	g_autofree gchar *url = voice_url("voice-stt-url");

	return url != NULL;
}

gboolean
ai_gui_voice_can_speak(void)
{
	g_autofree gchar *url = voice_url("voice-tts-url");

	return url != NULL;
}

/* ================================================================
 * Dictation
 * ================================================================ */

struct _AiGuiDictation
{
	GtkWidget parent_instance;

	GtkWidget *button;
	GtkWidget *bar;
	GtkWidget *level;
	GtkWidget *time;
	GtkWidget *partial;
	GtkWidget *devices;

	AiAudioTransport   *transport;
	AiSpeechRecognizer *recognizer;
	GCancellable       *cancellable;
	GString            *heard;
	gint64              since;
	gdouble             loud;
	GSource            *tick;
	gboolean            recording;
	gboolean            finishing;     /* spoken, and being written down */
};

G_DEFINE_FINAL_TYPE(AiGuiDictation, ai_gui_dictation, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_TEXT,
	SIGNAL_NOTICE,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
on_left(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ai_audio_transport_leave_finish(AI_AUDIO_TRANSPORT(source), result, NULL);
}

static void
dictation_stop_tick(AiGuiDictation *self)
{
	if (self->tick == NULL)
		return;
	g_source_destroy(self->tick);
	g_clear_pointer(&self->tick, g_source_unref);
}

/* The microphone first: whatever else is slow, that is closed at once. */
static void
dictation_close_microphone(AiGuiDictation *self)
{
	/* Taken first: leaving may end a join that is under way at once, and its
	 * callback must not find a transport that is still ours. */
	g_autoptr(AiAudioTransport) transport = g_steal_pointer(&self->transport);

	if (transport == NULL)
		return;
	g_signal_handlers_disconnect_by_data(transport, self);
	ai_audio_transport_leave_async(transport, NULL, on_left, NULL);
}

static void
dictation_reset(AiGuiDictation *self)
{
	dictation_stop_tick(self);
	dictation_close_microphone(self);
	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->cancellable);
	if (self->recognizer != NULL)
		g_signal_handlers_disconnect_by_data(self->recognizer, self);
	g_clear_object(&self->recognizer);
	self->recording = FALSE;
	self->finishing = FALSE;
	self->loud = 0.0;
	if (self->bar != NULL)
		gtk_widget_set_visible(self->bar, FALSE);
	if (self->button != NULL)
	{
		gtk_widget_remove_css_class(self->button, "ai-recording");
		gtk_widget_set_tooltip_text(self->button, _("Speak the message"));
	}
}

static void
dictation_done(AiGuiDictation *self)
{
	g_autofree gchar *text = g_strdup(self->heard->str);

	dictation_reset(self);
	g_strstrip(text);
	if (*text != '\0')
		g_signal_emit(self, signals[SIGNAL_TEXT], 0, text);
	else
		g_signal_emit(self, signals[SIGNAL_NOTICE], 0, _("Nothing was understood."));
}

static void
dictation_failed(
	AiGuiDictation *self,
	const GError   *error
){
	g_autofree gchar *words = g_strdup(error != NULL ? error->message : _("It could not listen."));
	g_autofree gchar *text = g_strdup(self->heard->str);

	dictation_reset(self);

	/* What was understood before it failed is not thrown away. */
	g_strstrip(text);
	if (*text != '\0')
		g_signal_emit(self, signals[SIGNAL_TEXT], 0, text);
	g_signal_emit(self, signals[SIGNAL_NOTICE], 0, words);
}

static void
on_transcript(
	AiSpeechRecognizer *recognizer,
	const gchar        *speaker,
	const gchar        *text,
	gboolean            final,
	gpointer            user_data
){
	AiGuiDictation *self = user_data;

	if (!final)
	{
		gtk_label_set_text(GTK_LABEL(self->partial), text);
		return;
	}
	if (self->heard->len > 0 && *text != '\0')
		g_string_append_c(self->heard, ' ');
	g_string_append(self->heard, text);
	gtk_label_set_text(GTK_LABEL(self->partial), self->heard->str);
	if (self->finishing)
		dictation_done(self);
}

static void
on_recognizer_error(
	AiSpeechRecognizer *recognizer,
	const gchar        *speaker,
	GError             *error,
	gpointer            user_data
){
	dictation_failed(user_data, error);
}

static void
on_transport_error(
	AiAudioTransport *transport,
	GError           *error,
	gpointer          user_data
){
	dictation_failed(user_data, error);
}

static void
on_audio(
	AiAudioTransport *transport,
	const gchar      *speaker,
	GBytes           *pcm,
	gpointer          user_data
){
	AiGuiDictation *self = user_data;
	g_autoptr(GError) error = NULL;
	gdouble level = ai_gui_level(pcm);

	if (!self->recording || self->finishing)
		return;
	/* Up at once and down slowly, as a meter goes. */
	self->loud = MAX(level, self->loud * 0.9);
	gtk_widget_queue_draw(self->level);
	if (!ai_speech_recognizer_feed(self->recognizer, SPEAKER, pcm, &error))
		dictation_failed(self, error);
}

static gboolean
on_second(gpointer user_data)
{
	AiGuiDictation *self = user_data;
	gint64 took = g_get_monotonic_time() - self->since;
	g_autofree gchar *words = g_strdup_printf("%d:%02d", (gint)(took / G_USEC_PER_SEC / 60),
		(gint)(took / G_USEC_PER_SEC % 60));

	gtk_label_set_text(GTK_LABEL(self->time), self->finishing ? _("Writing it down") : words);

	/* A microphone that somebody forgot is closed. */
	if (took > LONGEST_US && !self->finishing)
		ai_gui_dictation_toggle(self);
	return G_SOURCE_CONTINUE;
}

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiDictation) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_audio_transport_join_finish(AI_AUDIO_TRANSPORT(source), result, &error) &&
	    self->transport == AI_AUDIO_TRANSPORT(source))
		dictation_failed(self, error);
}

static void
dictation_start(AiGuiDictation *self)
{
	g_autofree gchar *url = voice_url("voice-stt-url");
	g_autoptr(GError) error = NULL;

	if (url == NULL)
	{
		g_signal_emit(self, signals[SIGNAL_NOTICE], 0,
			_("No speech service is set up: voice.stt_url in config.yaml (docs/voice.org)."));
		return;
	}
	self->recognizer = g_str_has_prefix(url, "ws")
		? AI_SPEECH_RECOGNIZER(ai_websocket_recognizer_new(url)) : AI_SPEECH_RECOGNIZER(ai_http_recognizer_new(url));
	g_signal_connect(self->recognizer, "transcript", G_CALLBACK(on_transcript), self);
	g_signal_connect(self->recognizer, "error", G_CALLBACK(on_recognizer_error), self);
	g_string_truncate(self->heard, 0);
	self->cancellable = g_cancellable_new();
	self->since = g_get_monotonic_time();
	self->recording = TRUE;
	self->finishing = FALSE;
	gtk_label_set_text(GTK_LABEL(self->partial), _("Listening"));
	gtk_label_set_text(GTK_LABEL(self->time), "0:00");
	gtk_widget_set_visible(self->bar, TRUE);
	gtk_widget_add_css_class(self->button, "ai-recording");
	gtk_widget_set_tooltip_text(self->button, _("Done: write down what was said"));
	gtk_accessible_announce(GTK_ACCESSIBLE(self), _("Recording"), GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
	if (!ai_speech_recognizer_begin(self->recognizer, SPEAKER, &error))
	{
		dictation_failed(self, error);
		return;
	}
	self->transport = AI_AUDIO_TRANSPORT(ai_local_audio_transport_new());
	g_object_set(self->transport, "output", "fakesink", NULL);
	if (voice_input != NULL)
		g_object_set(self->transport, "input", voice_input, NULL);
	g_signal_connect(self->transport, "audio", G_CALLBACK(on_audio), self);
	g_signal_connect(self->transport, "error", G_CALLBACK(on_transport_error), self);
	self->tick = g_timeout_source_new(250);
	g_source_set_callback(self->tick, on_second, self, NULL);
	g_source_attach(self->tick, g_main_context_get_thread_default());
	ai_audio_transport_join_async(self->transport, "", "", self->cancellable, on_joined, g_object_ref(self));
}

void
ai_gui_dictation_toggle(AiGuiDictation *self)
{
	g_return_if_fail(AI_GUI_IS_DICTATION(self));

	if (!self->recording)
	{
		dictation_start(self);
		return;
	}
	if (self->finishing)
		return;
	self->finishing = TRUE;
	dictation_close_microphone(self);
	gtk_label_set_text(GTK_LABEL(self->time), _("Writing it down"));
	ai_speech_recognizer_end(self->recognizer, SPEAKER);
}

gboolean
ai_gui_dictation_cancel(AiGuiDictation *self)
{
	g_return_val_if_fail(AI_GUI_IS_DICTATION(self), FALSE);

	if (!self->recording)
		return FALSE;
	if (self->recognizer != NULL)
		ai_speech_recognizer_cancel(self->recognizer, SPEAKER);
	dictation_reset(self);
	return TRUE;
}

gboolean
ai_gui_dictation_is_recording(AiGuiDictation *self)
{
	g_return_val_if_fail(AI_GUI_IS_DICTATION(self), FALSE);
	return self->recording;
}

GtkWidget *
ai_gui_dictation_get_bar(AiGuiDictation *self)
{
	g_return_val_if_fail(AI_GUI_IS_DICTATION(self), NULL);
	return self->bar;
}

/* ---- which microphone, which loudspeaker ---- */

static void
device_free(gpointer data)
{
	AiGuiAudioDevice *device = data;

	g_free(device->name);
	g_free(device->description);
	g_free(device);
}

static void
devices_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	GPtrArray *found = g_ptr_array_new_with_free_func(device_free);
	GstDeviceMonitor *monitor;
	GList *devices;
	GList *at;

	gst_init(NULL, NULL);
	monitor = gst_device_monitor_new();
	gst_device_monitor_add_filter(monitor, GPOINTER_TO_INT(data) ? "Audio/Sink" : "Audio/Source", NULL);
	devices = gst_device_monitor_start(monitor) ? gst_device_monitor_get_devices(monitor) : NULL;
	for (at = devices; at != NULL; at = at->next)
	{
		g_autoptr(GstElement) element = gst_device_create_element(at->data, NULL);
		g_autofree gchar *name = gst_device_get_display_name(at->data);
		GstElementFactory *factory;
		static const gchar *const WHERE[] = { "target-object", "device", NULL };
		guint i;

		if (element == NULL)
			continue;
		gst_object_ref_sink(element);
		factory = gst_element_get_factory(element);
		for (i = 0; factory != NULL && WHERE[i] != NULL; i++)
		{
			g_autofree gchar *id = NULL;
			GParamSpec *pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(element), WHERE[i]);

			if (pspec == NULL || pspec->value_type != G_TYPE_STRING)
				continue;
			g_object_get(element, WHERE[i], &id, NULL);

			/* Into a description that is parsed: nothing that could end
			 * the quotation. */
			if (id != NULL && *id != '\0' && strpbrk(id, "\"\\!\n") == NULL)
			{
				AiGuiAudioDevice *device = g_new0(AiGuiAudioDevice, 1);

				device->name = g_strdup(name);
				device->description = g_strdup_printf("%s %s=\"%s\"",
					gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), WHERE[i], id);
				g_ptr_array_add(found, device);
				break;
			}
		}
	}
	g_list_free_full(devices, gst_object_unref);
	gst_device_monitor_stop(monitor);
	gst_object_unref(monitor);
	g_task_return_pointer(task, found, (GDestroyNotify)g_ptr_array_unref);
}

void
ai_gui_voice_list_devices_async(
	gboolean             output,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);

	g_task_set_task_data(task, GINT_TO_POINTER(output), NULL);
	g_task_run_in_thread(task, devices_thread);
}

GPtrArray *
ai_gui_voice_list_devices_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_microphone_chosen(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));

	g_set_str(&voice_input, g_object_get_data(G_OBJECT(button), "ai-input"));
	/* the same choice as in the preferences, so it is kept there */
	if (AI_GUI_IS_WINDOW(root))
	{
		AiGuiHub *hub = ai_gui_window_get_hub(AI_GUI_WINDOW(root));

		g_set_str(&ai_gui_hub_get_settings(hub)->voice_input, voice_input);
		ai_gui_hub_settings_changed(hub);
	}
	gtk_popover_popdown(GTK_POPOVER(popover));
}

static void
add_microphone(
	GtkWidget   *box,
	const gchar *name,
	const gchar *input
){
	GtkWidget *row = gtk_button_new_with_label(name);

	gtk_widget_add_css_class(row, "flat");
	gtk_widget_add_css_class(row, "ai-menu-row");
	if (g_strcmp0(input, voice_input) == 0)
		gtk_widget_add_css_class(row, "ai-menu-current");
	g_object_set_data_full(G_OBJECT(row), "ai-input", g_strdup(input), g_free);
	g_signal_connect(row, "clicked", G_CALLBACK(on_microphone_chosen), NULL);
	gtk_box_append(GTK_BOX(box), row);
}

static void
on_microphones(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GtkWidget) box = user_data;
	g_autoptr(GPtrArray) found = ai_gui_voice_list_devices_finish(result, NULL);
	GtkWidget *child;
	guint i;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
	add_microphone(box, _("The desktop's own choice"), NULL);
	for (i = 0; found != NULL && i < found->len; i++)
	{
		AiGuiAudioDevice *device = g_ptr_array_index(found, i);

		add_microphone(box, device->name, device->description);
	}
}

static void
on_devices_open(
	GtkWidget *popover,
	gpointer   user_data
){
	ai_gui_voice_list_devices_async(FALSE, NULL, on_microphones,
		g_object_ref(gtk_popover_get_child(GTK_POPOVER(popover))));
}

/* ---- the widgets ---- */

static void
on_level_draw(
	GtkDrawingArea *area,
	cairo_t        *cr,
	gint            width,
	gint            height,
	gpointer        user_data
){
	AiGuiDictation *self = user_data;
	gint bars = width / 5;
	gint i;
	GdkRGBA ink;

	gtk_widget_get_color(GTK_WIDGET(area), &ink);
	for (i = 0; i < bars; i++)
	{
		cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, (gdouble)i / bars < self->loud ? 1.0 : 0.25);
		cairo_rectangle(cr, i * 5, height * 0.15, 3, height * 0.7);
		cairo_fill(cr);
	}
}

static void
on_done_clicked(
	GtkButton *button,
	gpointer   user_data
){
	ai_gui_dictation_toggle(user_data);
}

static void
on_cancel_clicked(
	GtkButton *button,
	gpointer   user_data
){
	ai_gui_dictation_cancel(user_data);
}

static void
ai_gui_dictation_dispose(GObject *object)
{
	AiGuiDictation *self = AI_GUI_DICTATION(object);

	dictation_reset(self);
	g_clear_object(&self->bar);
	g_clear_pointer(&self->button, gtk_widget_unparent);
	G_OBJECT_CLASS(ai_gui_dictation_parent_class)->dispose(object);
}

static void
ai_gui_dictation_finalize(GObject *object)
{
	g_string_free(AI_GUI_DICTATION(object)->heard, TRUE);
	G_OBJECT_CLASS(ai_gui_dictation_parent_class)->finalize(object);
}

static void
ai_gui_dictation_class_init(AiGuiDictationClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = ai_gui_dictation_dispose;
	G_OBJECT_CLASS(klass)->finalize = ai_gui_dictation_finalize;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	signals[SIGNAL_TEXT] = g_signal_new("text", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_NOTICE] = g_signal_new("notice", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
ai_gui_dictation_init(AiGuiDictation *self)
{
	GtkWidget *dot = gtk_image_new_from_icon_name("media-record-symbolic");
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *button;

	self->heard = g_string_new(NULL);
	self->button = gtk_button_new_from_icon_name("audio-input-microphone-symbolic");
	gtk_widget_add_css_class(self->button, "flat");
	gtk_widget_add_css_class(self->button, "circular");
	g_signal_connect(self->button, "clicked", G_CALLBACK(on_done_clicked), self);
	gtk_widget_set_parent(self->button, GTK_WIDGET(self));
	gtk_widget_set_visible(GTK_WIDGET(self), ai_gui_voice_can_listen());

	self->bar = g_object_ref_sink(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
	gtk_widget_add_css_class(self->bar, "ai-record-bar");
	gtk_box_append(GTK_BOX(self->bar), dot);
	self->time = gtk_label_new("0:00");
	gtk_widget_add_css_class(self->time, "ai-record-time");
	gtk_box_append(GTK_BOX(self->bar), self->time);
	self->level = gtk_drawing_area_new();
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(self->level), 90);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(self->level), 20);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(self->level), on_level_draw, self, NULL);
	gtk_accessible_update_property(GTK_ACCESSIBLE(self->level), GTK_ACCESSIBLE_PROPERTY_LABEL, _("How loud it is"), -1);
	gtk_box_append(GTK_BOX(self->bar), self->level);
	self->partial = gtk_label_new(NULL);
	gtk_label_set_ellipsize(GTK_LABEL(self->partial), PANGO_ELLIPSIZE_START);
	gtk_label_set_xalign(GTK_LABEL(self->partial), 0.0f);
	gtk_widget_set_hexpand(self->partial, TRUE);
	gtk_box_append(GTK_BOX(self->bar), self->partial);

	self->devices = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(self->devices), "audio-input-microphone-symbolic");
	gtk_menu_button_set_direction(GTK_MENU_BUTTON(self->devices), GTK_ARROW_UP);
	gtk_widget_add_css_class(self->devices, "flat");
	gtk_widget_set_tooltip_text(self->devices, _("Which microphone, from the next time"));
	gtk_popover_set_child(GTK_POPOVER(popover), gtk_box_new(GTK_ORIENTATION_VERTICAL, 2));
	g_signal_connect(popover, "show", G_CALLBACK(on_devices_open), self);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(self->devices), popover);
	gtk_box_append(GTK_BOX(self->bar), self->devices);

	button = gtk_button_new_with_label(_("Cancel"));
	gtk_widget_add_css_class(button, "ai-row-button");
	g_signal_connect(button, "clicked", G_CALLBACK(on_cancel_clicked), self);
	gtk_box_append(GTK_BOX(self->bar), button);
	button = gtk_button_new_with_label(_("Done"));
	gtk_widget_add_css_class(button, "ai-row-button");
	g_signal_connect(button, "clicked", G_CALLBACK(on_done_clicked), self);
	gtk_box_append(GTK_BOX(self->bar), button);
	gtk_widget_set_visible(self->bar, FALSE);
}

GtkWidget *
ai_gui_dictation_new(void)
{
	return g_object_new(AI_GUI_TYPE_DICTATION, NULL);
}

/* ================================================================
 * Reading aloud: one thing at a time, in the whole program
 * ================================================================ */

typedef struct
{
	AiAudioTransport    *transport;
	AiSpeechSynthesizer *voice;
	GCancellable        *cancellable;
	gchar              **pieces;
	guint                at;
	AdwToast            *toast;
	GtkWidget           *window;      /* weak */
} Reading;

static Reading *reading;

static void read_next(Reading *self);

static void
reading_free(Reading *self)
{
	if (reading == self)
		reading = NULL;
	g_signal_handlers_disconnect_by_data(self->voice, self);
	ai_audio_transport_flush(self->transport);
	ai_audio_transport_leave_async(self->transport, NULL, on_left, NULL);
	g_clear_weak_pointer(&self->window);
	g_object_unref(self->transport);
	g_object_unref(self->voice);
	g_object_unref(self->cancellable);
	g_strfreev(self->pieces);
	g_free(self);
}

static void
on_spoken(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Reading *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_speech_synthesizer_synthesize_finish(AI_SPEECH_SYNTHESIZER(source), result, &error))
	{
		if (!g_cancellable_is_cancelled(self->cancellable) && self->window != NULL)
			ai_gui_window_toast(AI_GUI_WINDOW(self->window), "%s", error->message);
		reading_free(self);
		return;
	}
	self->at++;
	read_next(self);
}

static void
on_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GCancellable) cancellable = user_data;
	Reading *self = reading;

	ai_audio_transport_write_pcm_finish(AI_AUDIO_TRANSPORT(source), result, NULL);

	/* The last sound of the last piece ends it. */
	if (self != NULL && self->cancellable == cancellable && self->pieces[self->at] == NULL &&
	    GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(cancellable), "ai-writes")) == 1)
		reading_free(self);
	else
		g_object_set_data(G_OBJECT(cancellable), "ai-writes", GUINT_TO_POINTER(
			GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(cancellable), "ai-writes")) - 1));
}

static void
on_voice_audio(
	AiSpeechSynthesizer *voice,
	GBytes              *pcm,
	guint                rate,
	gpointer             user_data
){
	Reading *self = user_data;

	g_object_set_data(G_OBJECT(self->cancellable), "ai-writes", GUINT_TO_POINTER(
		GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(self->cancellable), "ai-writes")) + 1));
	ai_audio_transport_write_pcm_async(self->transport, pcm, rate, self->cancellable, on_written,
		g_object_ref(self->cancellable));
}

static void
read_next(Reading *self)
{
	if (self->pieces[self->at] == NULL)
	{
		/* All of it is made; what is still to be heard ends it. */
		if (GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(self->cancellable), "ai-writes")) == 0)
			reading_free(self);
		return;
	}
	ai_speech_synthesizer_synthesize_async(self->voice, self->pieces[self->at], self->cancellable, on_spoken, self);
}

static void
on_reading_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Reading *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_audio_transport_join_finish(AI_AUDIO_TRANSPORT(source), result, &error) ||
	    g_cancellable_is_cancelled(self->cancellable))
	{
		if (error != NULL && !g_cancellable_is_cancelled(self->cancellable) && self->window != NULL)
			ai_gui_window_toast(AI_GUI_WINDOW(self->window), "%s", error->message);
		reading_free(self);
		return;
	}
	read_next(self);
}

gboolean
ai_gui_voice_is_reading(void)
{
	return reading != NULL;
}

void
ai_gui_voice_stop_reading(void)
{
	Reading *self = reading;

	if (self == NULL)
		return;

	/* What is under way comes back cancelled, and frees it then. */
	reading = NULL;
	ai_audio_transport_flush(self->transport);
	g_cancellable_cancel(self->cancellable);
	if (self->pieces[self->at] == NULL)
		reading_free(self);
}

void
ai_gui_voice_read(
	AiGuiWindow *window,
	const gchar *text
){
	g_autofree gchar *url = voice_url("voice-tts-url");
	g_auto(GStrv) pieces = NULL;
	Reading *self;

	g_return_if_fail(AI_GUI_IS_WINDOW(window));

	if (reading != NULL)
	{
		ai_gui_voice_stop_reading();
		return;
	}
	if (url == NULL)
	{
		ai_gui_window_toast(window, _("No voice is set up: voice.tts_url in config.yaml (docs/voice.org)."));
		return;
	}
	pieces = ai_gui_speakable(text);
	if (pieces[0] == NULL)
	{
		ai_gui_window_toast(window, _("There is nothing in this to read aloud."));
		return;
	}
	self = g_new0(Reading, 1);
	self->pieces = g_steal_pointer(&pieces);
	self->cancellable = g_cancellable_new();
	self->voice = AI_SPEECH_SYNTHESIZER(ai_http_synthesizer_new(url));
	self->transport = AI_AUDIO_TRANSPORT(ai_local_audio_transport_new());
	g_object_set(self->transport, "input", SILENT_INPUT, NULL);
	if (voice_output != NULL)
		g_object_set(self->transport, "output", voice_output, NULL);
	g_set_weak_pointer(&self->window, GTK_WIDGET(window));
	g_signal_connect(self->voice, "audio", G_CALLBACK(on_voice_audio), self);
	reading = self;
	ai_audio_transport_join_async(self->transport, "", "", self->cancellable, on_reading_joined, self);
	ai_gui_window_toast(window, _("Reading aloud. The same again stops it."));
}

const gchar *
ai_gui_voice_css(void)
{
	return
	".ai-record-bar { background-color: alpha(@error_bg_color, 0.14); border: 1px solid alpha(@error_bg_color, 0.55);"
	" color: @error_color; border-radius: 999px; padding: 3px 6px 3px 14px; margin-bottom: 6px; }\n"
	".ai-record-bar label { color: @window_fg_color; }\n"
	".ai-record-time { font-feature-settings: \"tnum\"; font-weight: bold; }\n"
	".ai-recording { color: @error_color; background-color: alpha(@error_bg_color, 0.16); }\n"
	".ai-menu-current { font-weight: bold; }\n";
}
