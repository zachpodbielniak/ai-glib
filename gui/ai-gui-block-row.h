/*
 * ai-gui-block-row.h - One transcript block, as a widget
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A row in a #GtkListView, recycled: it must be able to show any block
 * and to let go of it again.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_BLOCK_ROW (ai_gui_block_row_get_type())

/**
 * AiGuiBlockRow:
 *
 * ::open-file (path, line), ::notice (text), ::selection-changed,
 * ::action (line): a button in the row runs an action of the table.
 */
G_DECLARE_FINAL_TYPE(AiGuiBlockRow, ai_gui_block_row, AI_GUI, BLOCK_ROW,
                     GtkWidget)

GtkWidget *
ai_gui_block_row_new(void);

/* Binds @block, or %NULL to let go of it.  It draws itself again when the
 * block changes, once a frame. */
void
ai_gui_block_row_set_block(
	AiGuiBlockRow *self,
	AiViewBlock   *block
);

AiViewBlock *
ai_gui_block_row_get_block(AiGuiBlockRow *self);

void
ai_gui_block_row_refresh(AiGuiBlockRow *self);

/* The theme changed: what is drawn has colours baked in. */
void
ai_gui_block_row_restyle(AiGuiBlockRow *self);

/* What a path in the block is relative to. */
void
ai_gui_block_row_set_directory(
	AiGuiBlockRow *self,
	const gchar   *directory
);

/* The line above the row (a new day) and the one below it (how long the
 * turn took), or %NULL. */
void
ai_gui_block_row_set_context(
	AiGuiBlockRow *self,
	const gchar   *divider,
	const gchar   *footer
);

/* Offers to undo what the note in it says (a compaction). */
void
ai_gui_block_row_set_undo(
	AiGuiBlockRow *self,
	gboolean       undo
);

/* The keyboard's cursor is on this block. */
void
ai_gui_block_row_set_cursor(
	AiGuiBlockRow *self,
	gboolean       cursor
);

/* The words of a search, marked. */
void
ai_gui_block_row_set_needle(
	AiGuiBlockRow *self,
	const gchar   *needle
);

/* What is selected in it with the pointer, as a quotation. */
AiQuote *
ai_gui_block_row_dup_quote(AiGuiBlockRow *self);

/* What is selected in it, as it is drawn. */
gchar *
ai_gui_block_row_dup_selected_text(AiGuiBlockRow *self);

/* The whole block: as text, as Markdown or as Org. */
gchar *
ai_gui_block_dup_text(
	AiViewBlock    *block,
	AiExportFormat  format
);

const gchar *
ai_gui_block_row_css(void);

G_END_DECLS
