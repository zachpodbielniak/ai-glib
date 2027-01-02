/*
 * ai-gui-toolcard.h - A group of tool calls: one quiet line that opens
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_TOOLCARD (ai_gui_toolcard_get_type())

/**
 * AiGuiToolcard:
 *
 * ::open-file (path, line), ::stop
 */
G_DECLARE_FINAL_TYPE(AiGuiToolcard, ai_gui_toolcard, AI_GUI, TOOLCARD, GtkWidget)

GtkWidget *
ai_gui_toolcard_new(void);

/* %NULL for none.  Call again when the block changed: only what changed is
 * made again. */
void
ai_gui_toolcard_set_block(
	AiGuiToolcard   *self,
	AiViewToolBlock *block
);

/* Everything again: the theme changed. */
void
ai_gui_toolcard_restyle(AiGuiToolcard *self);

/* A diff as text with its lines tinted over the whole width. */
GtkWidget *
ai_gui_diff_text_new(AiDiff *diff);

G_END_DECLS
