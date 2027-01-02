/*
 * ai-gui-pane.h - One conversation in the window: transcript and composer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The window has one pane, or several side by side.  A pane shows one
 * session and opens it when it has to; what is inside the transcript and
 * the composer is theirs.
 */

#pragma once

#include "ai-gui-chat.h"
#include "ai-gui-composer.h"
#include "ai-gui-hub.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_PANE (ai_gui_pane_get_type())

/**
 * AiGuiPane:
 *
 * ::ready when its session is open and on screen, ::focused when the
 * keyboard came into it.
 */
G_DECLARE_FINAL_TYPE(AiGuiPane, ai_gui_pane, AI_GUI, PANE, GtkWidget)

GtkWidget *
ai_gui_pane_new(
	AiGuiWindow *window,
	AiGuiHub    *hub
);

/* @focus: give the composer the keyboard when it is there. */
void
ai_gui_pane_set_session(
	AiGuiPane    *self,
	AiGuiSession *session,
	gboolean      focus
);

AiGuiSession *
ai_gui_pane_get_session(AiGuiPane *self);

GtkWidget *
ai_gui_pane_get_chat(AiGuiPane *self);

GtkWidget *
ai_gui_pane_get_composer(AiGuiPane *self);

/* The title strip over it, which a single pane does not need. */
void
ai_gui_pane_set_titled(
	AiGuiPane *self,
	gboolean   titled,
	gboolean   current
);

/* What is typed goes into the session's record now. */
void
ai_gui_pane_keep_draft(AiGuiPane *self);

void
ai_gui_pane_focus(AiGuiPane *self);

/* As the composer's button: a built-in runs, anything else is sent. */
void
ai_gui_pane_submit(AiGuiPane *self);

G_END_DECLS
