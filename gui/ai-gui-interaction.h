/*
 * ai-gui-interaction.h - Somebody asks, and the answer is given here
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"
#include "ai-gui-waiting.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_INTERACTION_DOCK (ai_gui_interaction_dock_get_type())

/**
 * AiGuiInteractionDock:
 *
 * The oldest request of the session as a card, how many wait behind it,
 * and a line when another session waits.  Nothing in a card is a default:
 * Enter does not allow, and for the first 400 ms nothing is an answer.
 *
 * ::notice (text)
 * ::show-owner (GObject): go to the session that waits
 */
G_DECLARE_FINAL_TYPE(AiGuiInteractionDock, ai_gui_interaction_dock, AI_GUI, INTERACTION_DOCK, GtkWidget)

GtkWidget *
ai_gui_interaction_dock_new(AiGuiWaiting *waiting);

/* The owner whose requests have their card here; %NULL for none. */
void
ai_gui_interaction_dock_set_owner(
	AiGuiInteractionDock *self,
	GObject              *owner
);

/* ---- what the actions call ---- */

typedef enum
{
	AI_GUI_ANSWER_ALLOW,
	AI_GUI_ANSWER_ALWAYS,     /* the most lasting yes that is on offer */
	AI_GUI_ANSWER_DENY
} AiGuiAnswer;

/* Answers the oldest request of the program (the one on the card when it
 * is this session's).  @words go with a refusal.  A question, a form or a
 * plan that needs more than a yes is brought to the front instead. */
void
ai_gui_interaction_dock_answer(
	AiGuiInteractionDock *self,
	AiGuiAnswer           answer,
	const gchar          *words
);

/* The keyboard goes into the card. */
gboolean
ai_gui_interaction_dock_focus(AiGuiInteractionDock *self);

/* The request on the card, or %NULL. */
AiInteraction *
ai_gui_interaction_dock_get_current(AiGuiInteractionDock *self);

const gchar *
ai_gui_interaction_css(void);

G_END_DECLS
