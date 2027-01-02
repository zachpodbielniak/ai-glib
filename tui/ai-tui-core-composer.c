/*
 * ai-tui-core-composer.c - The draft: its text, its cursor, its history
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-core-composer.h"
#include "ai-tui-core-text.h"

#include <string.h>

#define HISTORY_MAX (500)

void
ai_tui_composer_init(AiTuiComposer *self)
{
	memset(self, 0, sizeof *self);
	self->text = g_string_new(NULL);
	self->history = g_ptr_array_new_with_free_func(g_free);
	self->history_at = -1;
}

void
ai_tui_composer_clear(AiTuiComposer *self)
{
	if (self->text != NULL)
		g_string_free(self->text, TRUE);
	g_clear_pointer(&self->history, g_ptr_array_unref);
	g_free(self->history_draft);
	g_free(self->killed);
	g_free(self->suggestion);
	memset(self, 0, sizeof *self);
}

void
ai_tui_composer_set(AiTuiComposer *self, const gchar *text)
{
	g_string_assign(self->text, text != NULL ? text : "");
	self->cursor = (guint)self->text->len;
	self->history_at = -1;
}

void
ai_tui_composer_insert(AiTuiComposer *self, const gchar *text)
{
	g_string_insert(self->text, (gssize)self->cursor, text);
	self->cursor += (guint)strlen(text);
}

gboolean
ai_tui_composer_is_blank(AiTuiComposer *self)
{
	const gchar *p = self->text->str;

	while (*p != '\0' && g_unichar_isspace(g_utf8_get_char(p)))
		p = g_utf8_next_char(p);
	return *p == '\0';
}

void
ai_tui_composer_remember(AiTuiComposer *self, const gchar *line)
{
	if (line == NULL || *line == '\0' ||
	    (self->history->len > 0 && g_str_equal(line, g_ptr_array_index(self->history, self->history->len - 1))))
		return;
	if (self->history->len >= HISTORY_MAX)
		g_ptr_array_remove_index(self->history, 0);
	g_ptr_array_add(self->history, g_strdup(line));
}

/* ---- where things are ---- */

static guint
line_start(AiTuiComposer *self, guint at)
{
	while (at > 0 && self->text->str[at - 1] != '\n')
		at--;
	return at;
}

static guint
line_end(AiTuiComposer *self, guint at)
{
	while (self->text->str[at] != '\0' && self->text->str[at] != '\n')
		at++;
	return at;
}

static guint
step(AiTuiComposer *self, guint at, gint direction)
{
	const gchar *s = self->text->str;

	if (direction < 0)
		return at > 0 ? (guint)(g_utf8_prev_char(s + at) - s) : 0;
	return at < self->text->len ? (guint)(g_utf8_next_char(s + at) - s) : at;
}

/* Over the white space, then over what is not; as the shell's words. */
static guint
word(AiTuiComposer *self, guint at, gint direction)
{
	gboolean in_word = FALSE;

	for (;;)
	{
		guint next = step(self, at, direction);
		gunichar ch;

		if (next == at)
			return at;
		ch = g_utf8_get_char(self->text->str + MIN(at, next));
		if (g_unichar_isspace(ch))
		{
			if (in_word)
				return at;
		}
		else
			in_word = TRUE;
		at = next;
	}
}

static void
erase(AiTuiComposer *self, guint from, guint to, gboolean keep)
{
	if (from >= to)
		return;
	/* An empty kill leaves what was killed before. */
	if (keep)
	{
		g_free(self->killed);
		self->killed = g_strndup(self->text->str + from, to - from);
	}
	g_string_erase(self->text, (gssize)from, (gssize)(to - from));
	self->cursor = from;
}

static gboolean
move_line(AiTuiComposer *self, gint direction)
{
	guint start = line_start(self, self->cursor);
	guint end = line_end(self, self->cursor);
	glong column = g_utf8_pointer_to_offset(self->text->str + start, self->text->str + self->cursor);
	guint at;

	if (direction < 0)
	{
		if (start == 0)
			return FALSE;
		at = line_start(self, start - 1);
		end = start - 1;
	}
	else
	{
		if (self->text->str[end] == '\0')
			return FALSE;
		at = end + 1;
		end = line_end(self, at);
	}
	while (column-- > 0 && at < end)
		at = step(self, at, 1);
	self->cursor = at;
	return TRUE;
}

static void
recall(AiTuiComposer *self, gint direction)
{
	gint at = self->history_at;

	if (self->history->len == 0 || (at < 0 && direction > 0))
		return;
	if (at < 0)
	{
		g_free(self->history_draft);
		self->history_draft = g_strdup(self->text->str);
		at = (gint)self->history->len - 1;
	}
	else
		at = MAX(0, at + direction);
	if (at >= (gint)self->history->len)
	{
		ai_tui_composer_set(self, self->history_draft);
		return;
	}
	ai_tui_composer_set(self, g_ptr_array_index(self->history, at));
	self->history_at = at;
}

gboolean
ai_tui_composer_key(AiTuiComposer *self, const gchar *key)
{
	static const struct { const gchar *key; gchar what; } KEYS[] = {
		{ "DEL", 'h' }, { "C-h", 'h' }, { "Delete", 'x' }, { "C-d", 'x' },
		{ "Left", 'l' }, { "C-b", 'l' }, { "Right", 'r' },
		{ "M-b", 'b' }, { "C-Left", 'b' }, { "M-Left", 'b' }, { "M-f", 'f' }, { "C-Right", 'f' }, { "M-Right", 'f' },
		{ "C-a", 'a' }, { "Home", 'a' }, { "C-e", 'e' }, { "End", 'e' },
		{ "C-Home", 'A' }, { "C-End", 'E' },
		{ "C-k", 'k' }, { "C-w", 'w' }, { "M-DEL", 'w' }, { "C-DEL", 'w' }, { "M-d", 'd' }, { "C-Delete", 'd' },
		{ "C-u", 'u' }, { "C-y", 'y' }, { "Up", 'p' }, { "Down", 'n' },
		{ "M-RET", '\n' }, { "S-RET", '\n' }, { "C-j", '\n' }
	};
	gchar what = 0;
	guint at;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(KEYS); i++)
		if (g_str_equal(KEYS[i].key, key))
			what = KEYS[i].what;
	switch (what)
	{
		case 'h': erase(self, step(self, self->cursor, -1), self->cursor, FALSE); break;
		case 'x': erase(self, self->cursor, step(self, self->cursor, 1), FALSE); break;
		case 'l': self->cursor = step(self, self->cursor, -1); break;
		case 'r': self->cursor = step(self, self->cursor, 1); break;
		case 'b': self->cursor = word(self, self->cursor, -1); break;
		case 'f': self->cursor = word(self, self->cursor, 1); break;
		/* To the end of the line; from there, to the end of the draft. */
		case 'a':
			at = line_start(self, self->cursor);
			self->cursor = at == self->cursor ? 0 : at;
			break;
		case 'e':
			at = line_end(self, self->cursor);
			self->cursor = at == self->cursor ? (guint)self->text->len : at;
			break;
		case 'A': self->cursor = 0; break;
		case 'E': self->cursor = (guint)self->text->len; break;
		case 'k':
			/* To the end of the line, or the newline when already there. */
			at = line_end(self, self->cursor);
			erase(self, self->cursor, at > self->cursor ? at : step(self, at, 1), TRUE);
			break;
		case 'w': erase(self, word(self, self->cursor, -1), self->cursor, TRUE); break;
		case 'd': erase(self, self->cursor, word(self, self->cursor, 1), TRUE); break;
		case 'u': erase(self, 0, (guint)self->text->len, TRUE); break;
		case 'y':
			if (self->killed != NULL)
				ai_tui_composer_insert(self, self->killed);
			break;
		case 'p':
			if (self->history_at >= 0 || !move_line(self, -1))
				recall(self, -1);
			break;
		case 'n':
			if (self->history_at >= 0 || !move_line(self, 1))
				recall(self, 1);
			break;
		case '\n': ai_tui_composer_insert(self, "\n"); break;
		default: return FALSE;
	}
	return TRUE;
}

/* ================================================================
 * Layout
 * ================================================================ */

typedef struct
{
	AiRenderedText *out;
	gint            width;
	gint            column;
	guint           line;
	gsize           at;            /* bytes of the draft laid out so far */
	gsize           cursor;
	gboolean        found;
	guint           cursor_line;
	guint           cursor_column;
} Pen;

static void
pen_note_cursor(Pen *pen)
{
	if (pen->found || pen->at != pen->cursor)
		return;
	pen->found = TRUE;
	pen->cursor_line = pen->line;
	pen->cursor_column = (guint)pen->column;
}

static void
pen_write(Pen *pen, const gchar *text, gsize n, AiStyleTag tag)
{
	const gchar *end = text + n;

	while (text < end)
	{
		const gchar *next = g_utf8_next_char(text);
		gunichar ch = g_utf8_get_char(text);
		gint w = ch == '\t' ? 2 : ai_tui_char_columns(ch);

		if (ch == '\n')
		{
			pen_note_cursor(pen);
			ai_rendered_text_append(pen->out, "\n", AI_STYLE_DEFAULT);
			pen->line++;
			pen->column = 0;
		}
		else
		{
			/* The cursor goes where the character does: past the wrap. */
			if (pen->column + w > pen->width)
			{
				ai_rendered_text_append(pen->out, "\n", AI_STYLE_DEFAULT);
				pen->line++;
				pen->column = 0;
			}
			pen_note_cursor(pen);
			if (ch == '\t')
				ai_rendered_text_append(pen->out, "  ", tag);
			else if (g_unichar_iscntrl(ch))
				ai_rendered_text_append(pen->out, " ", tag);
			else
			{
				g_autofree gchar *one = g_strndup(text, (gsize)(next - text));

				ai_rendered_text_append(pen->out, one, tag);
			}
			pen->column += w;
		}
		pen->at += (gsize)(next - text);
		text = next;
	}
}

AiRenderedText *
ai_tui_composer_layout(AiTuiComposer *self, gint width, guint *cursor_line, guint *cursor_column)
{
	GList *mentions = ai_mention_scan(self->text->str);
	const gchar *text = self->text->str;
	gsize offset = 0;
	Pen pen = { 0 };
	GList *l;

	pen.out = ai_rendered_text_new();
	pen.width = MAX(2, width);
	pen.cursor = self->cursor;

	if (ai_command_set_is_command_line(text))
	{
		offset = strcspn(text, " \n");
		pen_write(&pen, text, offset, AI_STYLE_COMMAND);
	}
	/* The scan the pipeline runs: a mention that will not resolve lights
	 * up too, so one sees it was noticed. */
	for (l = mentions; l != NULL; l = l->next)
	{
		const AiMention *mention = l->data;

		if (mention->start < offset)
			continue;
		pen_write(&pen, text + offset, mention->start - offset, AI_STYLE_DEFAULT);
		pen_write(&pen, text + mention->start, mention->len, AI_STYLE_MENTION);
		offset = mention->start + mention->len;
	}
	g_list_free_full(mentions, (GDestroyNotify)ai_mention_free);
	pen_write(&pen, text + offset, self->text->len - offset, AI_STYLE_DEFAULT);
	/* At the very end, a full last line leaves the cursor at the start of
	 * the next one. */
	if (!pen.found && pen.column >= pen.width)
	{
		ai_rendered_text_append(pen.out, "\n", AI_STYLE_DEFAULT);
		pen.line++;
		pen.column = 0;
	}
	pen_note_cursor(&pen);
	*cursor_line = pen.cursor_line;
	*cursor_column = pen.cursor_column;
	return pen.out;
}
