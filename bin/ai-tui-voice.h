/*
 * ai-tui-voice.h - Speaking into the draft, and hearing an answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Both are behind their actions (dictate, read-aloud) and there only when
 * somebody set a speech service up: voice.stt_url and voice.tts_url.  The
 * microphone is open from one dictate to the next, which the status line
 * says all the while; what was said goes into the draft and never to a
 * model by itself.  Reading aloud opens no microphone: its transport has
 * silence for an input.
 */

#pragma once

#include "ai-tui-app.h"

#define VOICE_SPEAKER "local"
#define VOICE_SILENCE "audiotestsrc is-live=true wave=silence"
/* A microphone that somebody forgot is closed. */
#define VOICE_LONGEST_US (10 * 60 * G_USEC_PER_SEC)
/* About a paragraph: soon heard, and not too many requests. */
#define VOICE_PIECE (400)

typedef struct
{
	App                *app;
	gchar              *session;      /* whose draft it goes into */
	AiAudioTransport   *transport;
	AiSpeechRecognizer *recognizer;
	GCancellable       *cancellable;
	GString            *heard;
	gchar              *partial;
	gint64              since;
	gdouble             loud;
	gboolean            finishing;    /* spoken, and being written down */
} Dictation;

typedef struct
{
	App                 *app;
	AiAudioTransport    *transport;
	AiSpeechSynthesizer *voice;
	GCancellable        *cancellable;
	gchar              **pieces;
	guint                at;
	guint                writes;      /* sounds not heard to their end */
	gboolean             making;      /* a piece is asked for */
	gboolean             stopping;    /* flush answers from inside the call */
} Reading;

struct _Voice
{
	Dictation *dictation;
	Reading   *reading;
};

/* The library has an address for a service on this machine whether there is
 * one or not.  Somebody who set one up said so: in the environment, or with
 * an address of their own. */
static gchar *
voice_dup_url(App *app, const gchar *property, const gchar *variable)
{
	GParamSpec *pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(app->config), property);
	g_auto(GValue) value = G_VALUE_INIT;

	g_value_init(&value, G_TYPE_STRING);
	g_object_get_property(G_OBJECT(app->config), property, &value);
	if (g_value_get_string(&value) == NULL || *g_value_get_string(&value) == '\0' ||
	    (g_param_value_defaults(pspec, &value) && g_getenv(variable) == NULL))
		return NULL;
	return g_value_dup_string(&value);
}

static gchar *
voice_dup_listener(App *app)
{
	return voice_dup_url(app, "voice-stt-url", "AI_VOICE_STT_URL");
}

static gchar *
voice_dup_speaker(App *app)
{
	return voice_dup_url(app, "voice-tts-url", "AI_VOICE_TTS_URL");
}

static void
on_voice_left(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ai_audio_transport_leave_finish(AI_AUDIO_TRANSPORT(source), result, NULL);
	((App *)user_data)->busy_work--;
}

static void
voice_leave(App *app, AiAudioTransport *transport)
{
	app->busy_work++;
	ai_audio_transport_leave_async(transport, NULL, on_voice_left, app);
}

/* ================================================================
 * Dictation
 * ================================================================ */

/* The microphone first: whatever else is slow, that is closed at once. */
static void
dictation_close_microphone(Dictation *self)
{
	/* Taken first: leaving may end a join that is under way at once, and
	 * its callback must not find a transport that is still ours. */
	g_autoptr(AiAudioTransport) transport = g_steal_pointer(&self->transport);

	if (transport == NULL)
		return;
	g_signal_handlers_disconnect_by_data(transport, self);
	voice_leave(self->app, transport);
}

static void
dictation_free(Dictation *self)
{
	App *app = self->app;

	app->voice->dictation = NULL;
	dictation_close_microphone(self);
	g_cancellable_cancel(self->cancellable);
	g_object_unref(self->cancellable);
	g_signal_handlers_disconnect_by_data(self->recognizer, self);
	g_object_unref(self->recognizer);
	g_string_free(self->heard, TRUE);
	g_free(self->partial);
	g_free(self->session);
	g_free(self);
	app_schedule_redraw(app);
}

/* What was understood, also before it failed, into the draft it was for. */
static void
dictation_done(Dictation *self, const gchar *problem)
{
	App *app = self->app;
	Session *s = session_find(app, self->session);
	g_autofree gchar *text = g_strstrip(g_strdup(self->heard->str));
	g_autofree gchar *words = g_strdup(problem);

	dictation_free(self);
	if (*text != '\0' && s != NULL)
	{
		guint at = s->draft.cursor;
		gboolean apart = at > 0 && !g_ascii_isspace(s->draft.text->str[at - 1]);
		g_autofree gchar *piece = g_strdup_printf("%s%s", apart ? " " : "", text);

		ai_tui_composer_insert(&s->draft, piece);
		composer_changed(s);
	}
	if (words != NULL)
		app_message(app, "%s", words);
	else if (*text == '\0')
		app_message(app, "Nothing was understood");
}

static void
on_dictation_words(AiSpeechRecognizer *recognizer, const gchar *speaker, const gchar *text, gboolean final, gpointer user_data)
{
	Dictation *self = user_data;

	app_schedule_redraw(self->app);
	g_clear_pointer(&self->partial, g_free);
	if (!final)
	{
		self->partial = ai_tui_clean_line(text);
		return;
	}
	if (self->heard->len > 0 && *text != '\0')
		g_string_append_c(self->heard, ' ');
	g_string_append(self->heard, text);
	if (self->finishing)
		dictation_done(self, NULL);
}

static void
on_dictation_error(AiSpeechRecognizer *recognizer, const gchar *speaker, GError *error, gpointer user_data)
{
	dictation_done(user_data, error->message);
}

static void
on_microphone_error(AiAudioTransport *transport, GError *error, gpointer user_data)
{
	dictation_done(user_data, error->message);
}

/* How loud 16 bit samples are, 0 to 1. */
static gdouble
voice_level(GBytes *pcm)
{
	gsize size = 0, i;
	const guint8 *at = g_bytes_get_data(pcm, &size);
	gint peak = 0;

	for (i = 0; i + 1 < size; i += 2)
	{
		gint sample = (gint16)(at[i] | (at[i + 1] << 8));

		peak = MAX(peak, ABS(sample));
	}
	return peak / 32768.0;
}

static void dictation_end(Dictation *self);

static void
on_microphone_audio(AiAudioTransport *transport, const gchar *speaker, GBytes *pcm, gpointer user_data)
{
	Dictation *self = user_data;
	g_autoptr(GError) error = NULL;

	if (self->finishing)
		return;
	/* Up at once and down slowly, as a meter goes. */
	self->loud = MAX(voice_level(pcm), self->loud * 0.9);
	app_schedule_redraw(self->app);
	if (!ai_speech_recognizer_feed(self->recognizer, VOICE_SPEAKER, pcm, &error))
		dictation_done(self, error->message);
	else if (g_get_monotonic_time() - self->since > VOICE_LONGEST_US)
		dictation_end(self);
}

static void
on_microphone_open(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	g_autoptr(GError) error = NULL;
	Dictation *self = app->voice->dictation;

	app->busy_work--;
	if (!ai_audio_transport_join_finish(AI_AUDIO_TRANSPORT(source), result, &error) &&
	    self != NULL && self->transport == AI_AUDIO_TRANSPORT(source))
		dictation_done(self, error->message);
}

/* Spoken: what is missing is the recognizer's last word. */
static void
dictation_end(Dictation *self)
{
	if (self->finishing)
		return;
	self->finishing = TRUE;
	dictation_close_microphone(self);
	ai_speech_recognizer_end(self->recognizer, VOICE_SPEAKER);
	app_schedule_redraw(self->app);
}

static void
dictation_toggle(App *app)
{
	g_autofree gchar *url = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *input = g_getenv("AI_TUI_MICROPHONE");
	Dictation *self = app->voice->dictation;

	if (self != NULL)
	{
		dictation_end(self);
		return;
	}
	url = voice_dup_listener(app);
	if (url == NULL)
	{
		app_message(app, "No speech service is set up: voice.stt_url in config.yaml (docs/voice.org)");
		return;
	}
	self = g_new0(Dictation, 1);
	self->app = app;
	self->session = g_strdup(app->s->id);
	self->heard = g_string_new(NULL);
	self->cancellable = g_cancellable_new();
	self->since = g_get_monotonic_time();
	self->recognizer = g_str_has_prefix(url, "ws") ? AI_SPEECH_RECOGNIZER(ai_websocket_recognizer_new(url))
		: AI_SPEECH_RECOGNIZER(ai_http_recognizer_new(url));
	app->voice->dictation = self;
	g_signal_connect(self->recognizer, "transcript", G_CALLBACK(on_dictation_words), self);
	g_signal_connect(self->recognizer, "error", G_CALLBACK(on_dictation_error), self);
	if (!ai_speech_recognizer_begin(self->recognizer, VOICE_SPEAKER, &error))
	{
		dictation_done(self, error->message);
		return;
	}
	self->transport = AI_AUDIO_TRANSPORT(ai_local_audio_transport_new());
	g_object_set(self->transport, "output", "fakesink", NULL);
	if (input != NULL && *input != '\0')
		g_object_set(self->transport, "input", input, NULL);
	g_signal_connect(self->transport, "audio", G_CALLBACK(on_microphone_audio), self);
	g_signal_connect(self->transport, "error", G_CALLBACK(on_microphone_error), self);
	app->busy_work++;
	ai_audio_transport_join_async(self->transport, "", "", self->cancellable, on_microphone_open, app);
	app_schedule_redraw(app);
}

/* TRUE when it was recording: nothing of it is written down. */
static gboolean
dictation_cancel(App *app)
{
	Dictation *self = app->voice->dictation;

	if (self == NULL)
		return FALSE;
	ai_speech_recognizer_cancel(self->recognizer, VOICE_SPEAKER);
	dictation_free(self);
	app_message(app, "Dictation dropped");
	return TRUE;
}

/* ================================================================
 * Reading aloud
 * ================================================================ */

static void read_next(Reading *self);

static void
reading_free(Reading *self)
{
	App *app = self->app;

	if (app->voice->reading == self)
		app->voice->reading = NULL;
	g_signal_handlers_disconnect_by_data(self->voice, self);
	ai_audio_transport_flush(self->transport);
	voice_leave(app, self->transport);
	g_object_unref(self->transport);
	g_object_unref(self->voice);
	g_object_unref(self->cancellable);
	g_strfreev(self->pieces);
	g_free(self);
	app_schedule_redraw(app);
}

/* Freed when nothing of it is under way: no piece being made, no sound
 * being played. */
static void
reading_settle(Reading *self)
{
	if (!self->making && !self->stopping && self->writes == 0 &&
	    (self->pieces[self->at] == NULL || g_cancellable_is_cancelled(self->cancellable)))
		reading_free(self);
}

static void
on_piece_spoken(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Reading *self = user_data;
	g_autoptr(GError) error = NULL;

	self->app->busy_work--;
	self->making = FALSE;
	if (!ai_speech_synthesizer_synthesize_finish(AI_SPEECH_SYNTHESIZER(source), result, &error))
	{
		if (!g_cancellable_is_cancelled(self->cancellable))
			app_message(self->app, "%s", error->message);
		g_cancellable_cancel(self->cancellable);
	}
	else
		self->at++;
	read_next(self);
}

static void
on_sound_played(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Reading *self = user_data;

	ai_audio_transport_write_pcm_finish(AI_AUDIO_TRANSPORT(source), result, NULL);
	self->app->busy_work--;
	self->writes--;
	reading_settle(self);
}

static void
on_piece_audio(AiSpeechSynthesizer *voice, GBytes *pcm, guint rate, gpointer user_data)
{
	Reading *self = user_data;

	if (g_cancellable_is_cancelled(self->cancellable))
		return;
	self->writes++;
	self->app->busy_work++;
	ai_audio_transport_write_pcm_async(self->transport, pcm, rate, self->cancellable, on_sound_played, self);
}

static void
read_next(Reading *self)
{
	if (self->pieces[self->at] == NULL || g_cancellable_is_cancelled(self->cancellable))
	{
		reading_settle(self);
		return;
	}
	self->making = TRUE;
	self->app->busy_work++;
	ai_speech_synthesizer_synthesize_async(self->voice, self->pieces[self->at], self->cancellable, on_piece_spoken, self);
}

static void
on_speaker_open(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Reading *self = user_data;
	g_autoptr(GError) error = NULL;

	self->app->busy_work--;
	self->making = FALSE;
	if (!ai_audio_transport_join_finish(AI_AUDIO_TRANSPORT(source), result, &error))
	{
		if (!g_cancellable_is_cancelled(self->cancellable))
			app_message(self->app, "%s", error->message);
		g_cancellable_cancel(self->cancellable);
	}
	read_next(self);
}

/* The prose of Markdown: no code, no tables, no marks; in pieces that end
 * where a sentence does. */
static gchar **
voice_pieces(const gchar *text)
{
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	g_autoptr(GString) plain = g_string_new(NULL);
	g_autoptr(GPtrArray) pieces = g_ptr_array_new();
	gboolean code = FALSE;
	gsize start = 0, i;
	guint l;

	for (l = 0; lines[l] != NULL; l++)
	{
		const gchar *p = lines[l] + strspn(lines[l], " \t");

		if (g_str_has_prefix(p, "```") || g_str_has_prefix(p, "~~~"))
		{
			code = !code;
			continue;
		}
		if (code || *p == '|')
			continue;
		for (; *p != '\0'; p++)
		{
			/* [words](address): the words. */
			if (*p == ']' && p[1] == '(' && strchr(p, ')') != NULL)
				p = strchr(p, ')');
			else if (strchr("*_`#[]", *p) == NULL)
				g_string_append_c(plain, *p);
		}
		g_string_append_c(plain, '\n');
	}
	for (i = 0; i < plain->len; i++)
	{
		gboolean sentence = strchr(".!?\n", plain->str[i]) != NULL && (plain->str[i + 1] == '\0' || g_ascii_isspace(plain->str[i + 1]));

		if (plain->str[i + 1] == '\0' || (sentence && i - start > VOICE_PIECE / 2) || (i - start > VOICE_PIECE && plain->str[i] == ' '))
		{
			g_autofree gchar *piece = g_strstrip(g_strndup(plain->str + start, i + 1 - start));

			if (*piece != '\0')
				g_ptr_array_add(pieces, g_steal_pointer(&piece));
			start = i + 1;
		}
	}
	g_ptr_array_add(pieces, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&pieces), FALSE);
}

static gboolean
reading_stop(App *app)
{
	Reading *self = app->voice->reading;

	if (self == NULL)
		return FALSE;
	/* What is under way comes back cancelled, and frees it then. */
	app->voice->reading = NULL;
	self->stopping = TRUE;
	g_cancellable_cancel(self->cancellable);
	ai_audio_transport_flush(self->transport);
	self->stopping = FALSE;
	reading_settle(self);
	app_schedule_redraw(app);
	return TRUE;
}

static void
read_aloud(App *app, const gchar *text)
{
	g_autofree gchar *url = NULL;
	g_auto(GStrv) pieces = NULL;
	const gchar *output = g_getenv("AI_TUI_SPEAKER");
	Reading *self;

	if (reading_stop(app))
		return;
	url = voice_dup_speaker(app);
	if (url == NULL)
	{
		app_message(app, "No voice is set up: voice.tts_url in config.yaml (docs/voice.org)");
		return;
	}
	pieces = text != NULL ? voice_pieces(text) : NULL;
	if (pieces == NULL || pieces[0] == NULL)
	{
		app_message(app, "There is nothing here to read aloud");
		return;
	}
	self = g_new0(Reading, 1);
	self->app = app;
	self->pieces = g_steal_pointer(&pieces);
	self->cancellable = g_cancellable_new();
	self->voice = AI_SPEECH_SYNTHESIZER(ai_http_synthesizer_new(url));
	self->transport = AI_AUDIO_TRANSPORT(ai_local_audio_transport_new());
	g_object_set(self->transport, "input", VOICE_SILENCE, NULL);
	if (output != NULL && *output != '\0')
		g_object_set(self->transport, "output", output, NULL);
	g_signal_connect(self->voice, "audio", G_CALLBACK(on_piece_audio), self);
	app->voice->reading = self;
	self->making = TRUE;
	app->busy_work++;
	ai_audio_transport_join_async(self->transport, "", "", self->cancellable, on_speaker_open, self);
	app_message(app, "Reading aloud; the same again stops it");
}

/* ================================================================
 * The whole
 * ================================================================ */

static void
voice_init(App *app)
{
	app->voice = g_new0(Voice, 1);
}

/* Before the exit waits: nothing of it may be open after the program. */
static void
voice_stop(App *app)
{
	if (app->voice->dictation != NULL)
	{
		ai_speech_recognizer_cancel(app->voice->dictation->recognizer, VOICE_SPEAKER);
		dictation_free(app->voice->dictation);
	}
	reading_stop(app);
}

/* For the status line, NULL when there is nothing to say.  An open
 * microphone is said before anything else. */
static gchar *
voice_dup_words(App *app)
{
	static const gchar * const BARS[] = { "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█" };
	Dictation *self = app->voice->dictation;
	gint64 took;

	if (self == NULL)
		return app->voice->reading != NULL ? g_strdup("reading aloud") : NULL;
	if (self->finishing)
		return g_strdup("writing down what was said");
	took = (g_get_monotonic_time() - self->since) / G_USEC_PER_SEC;
	return g_strdup_printf("RECORDING %d:%02d %s  %s", (gint)(took / 60), (gint)(took % 60),
		BARS[CLAMP((gint)(self->loud * G_N_ELEMENTS(BARS)), 0, (gint)G_N_ELEMENTS(BARS) - 1)],
		self->partial != NULL ? self->partial : self->heard->len > 0 ? self->heard->str : "dictate ends it, Escape drops it");
}
