/*
 * ai-gui-minimap.h - The turns of a conversation, small, beside it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_MINIMAP (ai_gui_minimap_get_type())

/**
 * AiGuiMinimap:
 *
 * A mark for each turn, as long as the turn is; the one being read in the
 * accent.  Resting on one says what was asked and what came of it.
 * ::goto-turn (index): one was chosen.
 */
G_DECLARE_FINAL_TYPE(AiGuiMinimap, ai_gui_minimap, AI_GUI, MINIMAP, GtkWidget)

GtkWidget *
ai_gui_minimap_new(void);

void
ai_gui_minimap_set_turns(
	AiGuiMinimap *self,
	AiTurnIndex  *turns
);

/* The turn that is on screen, or -1. */
void
ai_gui_minimap_set_current(
	AiGuiMinimap *self,
	gint          turn
);

G_END_DECLS
