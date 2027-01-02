/*
 * ai-gui-waiting.h - Everything in the program that waits for an answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One queue for every session in the program, oldest first.  GTK-free, so
 * tests/test-ai-gui-waiting.c links it without a display.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

/* How long a card is on screen before an answer counts: a click or a key
 * that was on its way to something else is not an answer. */
#define AI_GUI_WAITING_GUARD_US (400 * 1000)

#define AI_GUI_TYPE_WAITING (ai_gui_waiting_get_type())

/**
 * AiGuiWaiting:
 *
 * A #GListModel of #AiInteraction.
 *
 * ::changed (no arguments) after anything in it changed.
 */
G_DECLARE_FINAL_TYPE(AiGuiWaiting, ai_gui_waiting, AI_GUI, WAITING, GObject)

AiGuiWaiting *
ai_gui_waiting_new(void);

/* The program's own. */
AiGuiWaiting *
ai_gui_waiting_get_default(void);

/* Takes @source's requests from now on, for @owner (the session; not
 * referenced).  Call it for every session when it is made, before its
 * first turn: an agent is only told that it may ask when somebody already
 * listens.  Again is harmless. */
void
ai_gui_waiting_watch(
	AiGuiWaiting  *self,
	AiInteractive *source,
	GObject       *owner
);

#define ai_gui_waiting_watch_session(self, session) \
	ai_gui_waiting_watch((self), \
		AI_INTERACTIVE(ai_gui_session_get_conversation(session)), G_OBJECT(session))

/* (transfer none) (nullable): the owner it was asked for. */
GObject *
ai_gui_waiting_get_owner(
	AiGuiWaiting  *self,
	AiInteraction *interaction
);

/* (transfer none) (nullable): the oldest of @owner's, or of all. */
AiInteraction *
ai_gui_waiting_get_oldest(
	AiGuiWaiting *self,
	GObject      *owner
);

/* How many of @owner's wait, or of all with %NULL. */
guint
ai_gui_waiting_count(
	AiGuiWaiting *self,
	GObject      *owner
);

/* A card for @interaction was drawn at @now_us (g_get_monotonic_time()).
 * The first call counts. */
void
ai_gui_waiting_shown(
	AiGuiWaiting  *self,
	AiInteraction *interaction,
	gint64         now_us
);

/* Whether an answer given at @now_us may be meant for it. */
gboolean
ai_gui_waiting_may_answer(
	AiGuiWaiting  *self,
	AiInteraction *interaction,
	gint64         now_us
);

/**
 * ai_gui_stored_rule:
 * @interaction: a request for permission
 * @option: one of its options
 *
 * What ai-glib would remember if this option were chosen.  The rule is made
 * from the request the way the library makes it, and it is given only if the
 * option says the very same: a rule that is shown is the rule that is kept.
 *
 * Returns: (transfer full) (nullable): the rule; %NULL for an answer that
 *   does not last, and for a lasting one of the engine's own, which the
 *   engine remembers and nobody here can describe
 */
AiApprovalRule *
ai_gui_stored_rule(
	AiInteraction *interaction,
	guint          option
);

G_END_DECLS
