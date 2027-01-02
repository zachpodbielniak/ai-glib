/*
 * ai-gui-voice.h - Speaking into the message, and hearing an answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_DICTATION (ai_gui_dictation_get_type())

/**
 * AiGuiDictation:
 *
 * A microphone button and, while it records, a red bar with the level, the
 * time, Done and Cancel.  Not visible when nothing is configured.
 *
 * ::text (text): what was said, when it is done.  Never sent: it goes into
 * the draft.
 * ::notice (text)
 */
G_DECLARE_FINAL_TYPE(AiGuiDictation, ai_gui_dictation, AI_GUI, DICTATION, GtkWidget)

GtkWidget *
ai_gui_dictation_new(void);

/* The bar, to be put where the message is. */
GtkWidget *
ai_gui_dictation_get_bar(AiGuiDictation *self);

/* Starts, or ends and writes down what was said. */
void
ai_gui_dictation_toggle(AiGuiDictation *self);

/* %TRUE when it was recording: nothing is written down. */
gboolean
ai_gui_dictation_cancel(AiGuiDictation *self);

gboolean
ai_gui_dictation_is_recording(AiGuiDictation *self);

/* The microphone and the loudspeaker as GStreamer describes them, for the
 * preferences; %NULL is the desktop's own choice. */
void
ai_gui_voice_set_devices(
	const gchar *input,
	const gchar *output
);

const gchar *
ai_gui_voice_get_input(void);

/* One that is there now: what the desktop calls it, and what
 * ai_gui_voice_set_devices() takes. */
typedef struct
{
	gchar *name;
	gchar *description;
} AiGuiAudioDevice;

/* Microphones, or with @output loudspeakers.  Off the loop: asking for them
 * starts the desktop's sound libraries. */
void
ai_gui_voice_list_devices_async(
	gboolean             output,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* (transfer full) (element-type AiGuiAudioDevice) */
GPtrArray *
ai_gui_voice_list_devices_finish(
	GAsyncResult  *result,
	GError       **error
);

/* Whether speech can be written down, and whether text can be spoken. */
gboolean
ai_gui_voice_can_listen(void);

gboolean
ai_gui_voice_can_speak(void);

/* Speaks @text (Markdown is made plain), or stops when it speaks. */
void
ai_gui_voice_read(
	AiGuiWindow *window,
	const gchar *text
);

gboolean
ai_gui_voice_is_reading(void);

void
ai_gui_voice_stop_reading(void);

const gchar *
ai_gui_voice_css(void);

G_END_DECLS
