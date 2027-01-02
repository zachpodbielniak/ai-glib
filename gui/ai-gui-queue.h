/*
 * ai-gui-queue.h - What is sent after the running turn
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui-session.h"
#include <adwaita.h>

G_BEGIN_DECLS

/* The queue as a dialog, every message in an editor. */
void
ai_gui_queue_present(
	GtkWidget    *parent,
	AiGuiSession *session
);

#define AI_GUI_TYPE_QUEUE_STRIP (ai_gui_queue_strip_get_type())

/**
 * AiGuiQueueStrip:
 *
 * The queue above the message box: a line for each, dragged or moved with
 * Alt+Up and Alt+Down, edited, sent now or taken away.  Hidden when there
 * is nothing in it.
 *
 * ::edit (index): put this one back into the message box
 * ::send-now (index): into the running turn, or at once
 */
G_DECLARE_FINAL_TYPE(AiGuiQueueStrip, ai_gui_queue_strip, AI_GUI, QUEUE_STRIP, GtkWidget)

GtkWidget *
ai_gui_queue_strip_new(void);

void
ai_gui_queue_strip_set_session(
	AiGuiQueueStrip *self,
	AiGuiSession    *session
);

/* Moves an entry, its attachments with it. */
gboolean
ai_gui_queue_move(
	AiPromptQueue *queue,
	guint          from,
	guint          to
);

const gchar *
ai_gui_queue_css(void);

G_END_DECLS
