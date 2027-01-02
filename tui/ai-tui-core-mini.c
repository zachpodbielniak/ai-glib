/*
 * ai-tui-core-mini.c - The minibuffer as lines over the bottom rows
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The order is lattice's: the matches, a note, what the prompt offers to
 * do, the prompt itself, the keys.
 */

#include "ai-tui-core-mini.h"
#include "ai-tui-core-text.h"

#include <string.h>

#define MATCH_ROWS (10)

void
ai_tui_mini_line_free(AiTuiMiniLine *line)
{
	ai_rendered_text_unref(line->text);
	g_free(line);
}

static AiTuiMiniLine *
line_new(AiTuiMiniLineKind kind)
{
	AiTuiMiniLine *line = g_new0(AiTuiMiniLine, 1);

	line->kind = kind;
	line->match = -1;
	line->text = ai_rendered_text_new();
	return line;
}

/* @text at most @columns wide, the characters at @at (offsets in
 * characters) marked; then spaces up to @columns when @pad. */
static void
append_marked(AiRenderedText *out, const gchar *text, gint columns, const guint *at, gsize n_at,
              AiStyleTag tag, gboolean pad)
{
	g_autofree gchar *fitted = ai_tui_fit(text, columns);
	const gchar *p;
	gint used = (gint)ai_style_text_width(fitted);
	guint i;
	gsize next = 0;

	for (p = fitted, i = 0; *p != '\0'; p = g_utf8_next_char(p), i++)
	{
		g_autofree gchar *one = g_strndup(p, (gsize)(g_utf8_next_char(p) - p));
		gboolean hit = next < n_at && at[next] == i;

		if (hit)
			next++;
		ai_rendered_text_append(out, one, hit ? AI_STYLE_MENTION : tag);
	}
	if (pad && used < columns)
	{
		g_autofree gchar *space = g_strnfill((gsize)(columns - used), ' ');

		ai_rendered_text_append(out, space, AI_STYLE_DEFAULT);
	}
}

static AiTuiMiniLine *
match_line(AiMinibuffer *mb, guint index, guint width, gint label_width)
{
	const AiCandidate *c = ai_minibuffer_get_match(mb, index);
	const gchar *detail = ai_candidate_get_detail(c);
	const gchar *why = ai_candidate_get_disabled_reason(c);
	gboolean multiple = ai_minibuffer_get_multiple(mb);
	AiTuiMiniLine *line = line_new(AI_TUI_MINI_MATCH);
	AiCandidateKind kind = ai_candidate_get_kind(c);
	gint room = (gint)width - 2 - (multiple ? 2 : 0);
	g_autofree guint *at = NULL;
	gsize n_at = 0;

	line->match = (gint)index;
	line->selected = (gint)index == ai_minibuffer_get_selected(mb);
	ai_rendered_text_append(line->text, line->selected ? (g_get_charset(NULL) ? "› " : "> ") : "  ", AI_STYLE_TOOL_NAME);
	if (multiple)
		ai_rendered_text_append(line->text, ai_minibuffer_is_marked(mb, index) ? "* " : "  ", AI_STYLE_TOOL_OK);

	/* What is done rather than chosen, and a message, are read in full. */
	if (kind == AI_CANDIDATE_PROMPT_ACTION || detail == NULL || *detail == '\0')
		label_width = room;
	at = ai_minibuffer_dup_match_positions(mb, index, FALSE, &n_at);
	append_marked(line->text, ai_candidate_get_label(c), MIN(label_width, room), at, n_at,
		why != NULL ? AI_STYLE_DIM : kind == AI_CANDIDATE_PROMPT_ACTION ? AI_STYLE_TOOL_NAME : AI_STYLE_DEFAULT,
		label_width < room);
	if (why != NULL || (detail != NULL && *detail != '\0'))
	{
		gint left = room - label_width - 2;

		if (left > 4)
		{
			g_autofree guint *at2 = NULL;
			gsize n_at2 = 0;

			if (why == NULL)
				at2 = ai_minibuffer_dup_match_positions(mb, index, TRUE, &n_at2);
			ai_rendered_text_append(line->text, "  ", AI_STYLE_DEFAULT);
			append_marked(line->text, why != NULL ? why : detail, left, at2, n_at2, AI_STYLE_DIM, FALSE);
		}
	}
	return line;
}

/* Keys and what they do: in columns while a sequence is half typed, one
 * after the other under a prompt. */
static void
add_hints(GPtrArray *lines, AiMinibuffer *mb, guint width, guint max_rows, gboolean columns)
{
	g_autolist(AiKeyHint) hints = ai_minibuffer_dup_hints(mb);
	gint key_width = 0, text_width = 0, cell;
	AiTuiMiniLine *line = NULL;
	GList *l;
	gint used = 0;
	guint rows = 0, n = g_list_length(hints), per_row, n_rows, i, j;

	if (hints == NULL || max_rows == 0)
		return;
	for (l = hints; l != NULL; l = l->next)
	{
		const gchar *what = ai_key_hint_get_is_prefix(l->data) || ai_key_hint_get_action(l->data) == NULL
			? ai_key_hint_get_description(l->data) : ai_key_hint_get_action(l->data);

		key_width = MAX(key_width, (gint)ai_style_text_width(ai_key_hint_get_key(l->data)));
		text_width = MAX(text_width, (gint)ai_style_text_width(what != NULL ? what : ""));
	}

	if (!columns)
	{
		for (l = hints; l != NULL; l = l->next)
		{
			const gchar *key = ai_key_hint_get_key(l->data);
			const gchar *what = ai_key_hint_get_description(l->data) != NULL ? ai_key_hint_get_description(l->data) : "";
			gint w = (gint)(ai_style_text_width(key) + 1 + ai_style_text_width(what));

			if (line == NULL || used + w + 2 > (gint)width)
			{
				if (++rows > max_rows)
					return;
				line = line_new(AI_TUI_MINI_HINTS);
				g_ptr_array_add(lines, line);
				ai_rendered_text_append(line->text, " ", AI_STYLE_DEFAULT);
				used = 1;
			}
			ai_rendered_text_append(line->text, key, AI_STYLE_TOOL_NAME);
			ai_rendered_text_append_printf(line->text, AI_STYLE_DIM, " %s   ", what);
			used += w + 3;
		}
		return;
	}

	text_width = MIN(text_width, 24);
	cell = key_width + 1 + text_width + 2;
	per_row = MAX(1, (width - 1) / (guint)cell);
	n_rows = (n + per_row - 1) / per_row;
	if (n_rows > max_rows)
		n_rows = max_rows;
	/* Down the columns, as which-key reads. */
	for (i = 0; i < n_rows; i++)
	{
		line = line_new(AI_TUI_MINI_HINTS);
		g_ptr_array_add(lines, line);
		ai_rendered_text_append(line->text, " ", AI_STYLE_DEFAULT);
		for (j = i; j < n && (j - i) / n_rows < per_row; j += n_rows)
		{
			AiKeyHint *hint = g_list_nth_data(hints, j);
			gboolean prefix = ai_key_hint_get_is_prefix(hint);
			const gchar *what = prefix || ai_key_hint_get_action(hint) == NULL
				? ai_key_hint_get_description(hint) : ai_key_hint_get_action(hint);

			ai_tui_append_cell(line->text, ai_key_hint_get_key(hint), key_width, AI_STYLE_TOOL_NAME);
			ai_rendered_text_append(line->text, " ", AI_STYLE_DEFAULT);
			ai_tui_append_cell(line->text, what != NULL ? what : "", text_width, prefix ? AI_STYLE_TOOL_TARGET : AI_STYLE_DEFAULT);
			ai_rendered_text_append(line->text, "  ", AI_STYLE_DEFAULT);
		}
	}
}

static void
add_prompt(GPtrArray *lines, AiMinibuffer *mb, guint width, gboolean hidden, gint *cursor_line, gint *cursor_column)
{
	AiTuiMiniLine *line = line_new(AI_TUI_MINI_STATUS);
	g_autofree gchar *prompt = ai_tui_fit(ai_minibuffer_get_prompt(mb), (gint)width * 2 / 3);
	const gchar *input = ai_minibuffer_get_input(mb);
	const gchar *message = ai_minibuffer_get_message(mb);
	g_autofree gchar *dots = hidden ? g_strnfill((gsize)g_utf8_strlen(input, -1), '*') : NULL;
	guint at = ai_minibuffer_get_cursor(mb);
	gint lead, room, before;
	const gchar *shown;
	g_autofree gchar *head = NULL;
	g_autofree gchar *fitted = NULL;

	if (dots != NULL)
		input = dots;
	ai_rendered_text_append_printf(line->text, AI_STYLE_STRONG, " %s ", prompt);
	lead = (gint)ai_style_text_width(prompt) + 2;
	room = MAX(4, (gint)width - lead - 1);
	head = g_strndup(input, (gsize)(g_utf8_offset_to_pointer(input, (glong)at) - input));
	/* A long input is shown around the cursor. */
	shown = input;
	before = (gint)ai_style_text_width(head);
	while (before > room - 1 && *shown != '\0')
	{
		before -= ai_tui_char_columns(g_utf8_get_char(shown));
		shown = g_utf8_next_char(shown);
	}
	fitted = ai_tui_slice(shown, 0, room);
	{
		g_autofree gchar *clean = ai_tui_clean_line(fitted);

		ai_rendered_text_append(line->text, clean, AI_STYLE_DEFAULT);
	}
	if (message != NULL)
	{
		gint left = (gint)width - lead - (gint)ai_style_text_width(fitted) - 4;
		g_autofree gchar *said = ai_tui_fit(message, left);

		if (left > 4)
			ai_rendered_text_append_printf(line->text, AI_STYLE_DIM, "  [%s]", said);
	}
	*cursor_line = (gint)lines->len;
	*cursor_column = lead + before;
	g_ptr_array_add(lines, line);
}

GPtrArray *
ai_tui_mini_layout(AiMinibuffer *mb, guint width, guint max_rows, gboolean hidden,
                   gint *cursor_line, gint *cursor_column)
{
	GPtrArray *lines = g_ptr_array_new_with_free_func((GDestroyNotify)ai_tui_mini_line_free);
	AiMinibufferState state = ai_minibuffer_get_state(mb);
	guint n, actions, first, rows, i;

	*cursor_line = -1;
	*cursor_column = 0;
	if (state == AI_MINIBUFFER_HIDDEN || max_rows == 0 || width < 8)
		return lines;

	if (state == AI_MINIBUFFER_MESSAGE)
	{
		/* All of what it says, when that is more than one line. */
		g_autoptr(AiRenderedText) text = ai_rendered_text_new();
		g_autoptr(AiRenderedText) wrapped = NULL;
		g_autofree gchar *clean = ai_tui_clean_text(ai_minibuffer_get_message(mb));
		g_auto(GStrv) each = NULL;

		ai_rendered_text_append(text, clean, AI_STYLE_DEFAULT);
		wrapped = ai_rendered_text_wrap(text, width - 2);
		each = g_strsplit(ai_rendered_text_get_text(wrapped), "\n", -1);
		for (i = 0; each[i] != NULL && i < MIN(max_rows, 6); i++)
		{
			AiTuiMiniLine *line;

			if (each[i][0] == '\0' && each[i + 1] == NULL && i > 0)
				break;
			line = line_new(AI_TUI_MINI_STATUS);
			ai_rendered_text_append_printf(line->text, AI_STYLE_DEFAULT, " %s", each[i]);
			g_ptr_array_add(lines, line);
		}
		return lines;
	}
	if (state == AI_MINIBUFFER_ECHO)
	{
		AiTuiMiniLine *line = line_new(AI_TUI_MINI_STATUS);

		add_hints(lines, mb, width, max_rows > 1 ? max_rows - 1 : 0, TRUE);
		ai_rendered_text_append_printf(line->text, AI_STYLE_STRONG, " %s", ai_minibuffer_get_sequence(mb));
		g_ptr_array_add(lines, line);
		return lines;
	}

	n = ai_minibuffer_get_n_matches(mb);
	actions = MIN(ai_minibuffer_get_n_actions(mb), n);
	n -= actions;
	/* The prompt and its keys always; then the actions, the note, the rest. */
	rows = max_rows > 2 ? max_rows - 2 : 0;
	if (actions > rows)
		actions = rows;
	rows -= actions;
	if (ai_minibuffer_get_note(mb) != NULL && rows > 0)
		rows--;
	rows = MIN(MIN(n, rows), MATCH_ROWS);
	if (rows > 0)
	{
		gint label_width = 0;

		first = ai_minibuffer_get_first_visible(mb, rows);
		for (i = 0; i < rows && first + i < n; i++)
			label_width = MAX(label_width, (gint)ai_style_text_width(
				ai_candidate_get_label(ai_minibuffer_get_match(mb, first + i))));
		label_width = CLAMP(label_width, 12, MAX(12, (gint)width * 3 / 5));
		for (i = 0; i < rows && first + i < n; i++)
			g_ptr_array_add(lines, match_line(mb, first + i, width, label_width));
	}
	if (ai_minibuffer_get_note(mb) != NULL && max_rows > 2 + actions)
	{
		AiTuiMiniLine *line = line_new(AI_TUI_MINI_NOTE);
		g_autofree gchar *note = ai_tui_fit(ai_minibuffer_get_note(mb), (gint)width - 2);

		ai_rendered_text_append_printf(line->text, AI_STYLE_STATUS, " %s", note);
		g_ptr_array_add(lines, line);
	}
	for (i = 0; i < actions; i++)
		g_ptr_array_add(lines, match_line(mb, n + i, width, (gint)width));
	add_prompt(lines, mb, width, hidden, cursor_line, cursor_column);
	if (max_rows > 1)
		add_hints(lines, mb, width, 1, FALSE);
	return lines;
}
