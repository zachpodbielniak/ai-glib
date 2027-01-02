/*
 * ai-tui-core-text.h - Text for a screen: one line, clean, as wide as it is
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Toolkit-free.  Every string that reaches the terminal goes through one
 * of these, because most of them come from a model, a forge or a file
 * name: a control character that got through would move the cursor.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

/* Columns of one character: 0, 1 or 2. */
/* A control, or a mark that turns the text around it. */
gboolean
ai_tui_char_is_unsafe(gunichar ch);

gint
ai_tui_char_columns(gunichar ch);

/* (transfer full): one line of valid UTF-8 without a control character. */
gchar *
ai_tui_clean_line(const gchar *text);

/* (transfer full): valid UTF-8; newlines and tabs stay, other controls go. */
gchar *
ai_tui_clean_text(const gchar *text);

/* (transfer full): clean, at most @columns wide, with an ellipsis if cut. */
gchar *
ai_tui_fit(const gchar *text, gint columns);

/* (transfer full): like ai_tui_fit(), but the start is what is cut. */
gchar *
ai_tui_fit_end(const gchar *text, gint columns);

/* (transfer full): the columns [@from, @to) of one line.  A character that
 * @from falls into is taken whole, as a terminal's own selection does. */
gchar *
ai_tui_slice(const gchar *text, gint from, gint to);

/* (transfer full): "4s", "3m", "2h", "5d": how long ago, for a narrow list. */
gchar *
ai_tui_format_age(gint64 then_us, gint64 now_us);

/* (transfer full): "1.2k", "180k", "1M". */
gchar *
ai_tui_format_count(gint64 n);

/* (transfer full): the OSC 52 that puts @text on the terminal's clipboard,
 * wrapped for tmux when @tmux. */
gchar *
ai_tui_osc52(const gchar *text, gboolean tmux);

/* Appends @text cut or padded to exactly @columns. */
void
ai_tui_append_cell(AiRenderedText *out, const gchar *text, gint columns, AiStyleTag tag);

/* The start and length in bytes of line @line of @rendered; FALSE past the
 * last one. */
gboolean
ai_tui_line_range(AiRenderedText *rendered, guint line, guint *start, guint *len);

/* How many lines; a final newline does not begin one. */
guint
ai_tui_count_lines(AiRenderedText *rendered);

G_END_DECLS
