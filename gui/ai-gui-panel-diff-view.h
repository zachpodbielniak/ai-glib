/*
 * ai-gui-panel-diff-view.h - Draws a diff, a screenful at a time
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_DIFF_VIEW (ai_gui_diff_view_get_type())
G_DECLARE_FINAL_TYPE(AiGuiDiffView, ai_gui_diff_view, AI_GUI, DIFF_VIEW, GtkWidget)

/*
 * A GtkScrollable, for a scrolled window.
 *
 * ::moved when the cursor or the marked range changed.
 * ::fold (file index) when a file's header was activated.
 * ::columns when the number of columns that fit changed: what is shown was
 * laid out for another width and should be drawn again.
 */
GtkWidget *
ai_gui_diff_view_new(void);

/* Keeps references.  @rows from ai_gui_diff_rows(), for @renderings. */
void
ai_gui_diff_view_set(AiGuiDiffView *self, AiDiff *diff, GPtrArray *renderings, GArray *rows);

guint
ai_gui_diff_view_get_columns(AiGuiDiffView *self);

gint
ai_gui_diff_view_get_cursor(AiGuiDiffView *self);

/* @extend keeps the other end of the range where it is. */
void
ai_gui_diff_view_set_cursor(AiGuiDiffView *self, gint row, gboolean extend);

/* The rows marked, in order; both the cursor when nothing is. */
void
ai_gui_diff_view_get_range(AiGuiDiffView *self, guint *first, guint *last);

gboolean
ai_gui_diff_view_has_range(AiGuiDiffView *self);

/* Marks from the cursor on, or stops. */
void
ai_gui_diff_view_toggle_mark(AiGuiDiffView *self);

/* The last press was on the left half of a split row. */
gboolean
ai_gui_diff_view_get_old_side(AiGuiDiffView *self);

void
ai_gui_diff_view_set_needle(AiGuiDiffView *self, const gchar *needle);

/* Rows that fit on the screen. */
guint
ai_gui_diff_view_get_page(AiGuiDiffView *self);

/* Puts @row at the top. */
void
ai_gui_diff_view_scroll_to(AiGuiDiffView *self, gint row);

/* The file at the top of the screen, or -1. */
gint
ai_gui_diff_view_get_top_file(AiGuiDiffView *self);

G_END_DECLS
