/*
 * ai-gui-draft.c - What the message box decides, without a message box
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <math.h>
#include <string.h>

#include "ai-gui-draft.h"
#include "ai-gui-i18n.h"

#define HISTORY_MAX (200)

/* ================================================================
 * Send, steer, queue, stop: one button
 * ================================================================ */

AiGuiDraftAction
ai_gui_draft_decide(const AiGuiDraftState *state)
{
	const gchar *what;

	g_return_val_if_fail(state != NULL, AI_GUI_DRAFT_NOTHING);

	if (!state->has_content)
	{
		if (state->busy)
			return AI_GUI_DRAFT_STOP;
		/* A queue that was stopped starts again from an empty box. */
		return state->queue_paused && state->queued > 0
			? AI_GUI_DRAFT_RESUME : AI_GUI_DRAFT_NOTHING;
	}
	if (!state->busy)
		return AI_GUI_DRAFT_SEND;

	/*
	 * As ai-tui has it: the other key queues, and where Enter queues it
	 * goes into the turn, or stops it where nobody takes words.
	 *
	 * A running turn takes words.  A command is for the turn after it
	 * and a file has no way in, so both wait whatever is preferred.
	 */
	what = state->while_busy != NULL ? state->while_busy : "queue";
	if (state->alternate)
		what = !g_str_equal(what, "queue") ? "queue" : state->can_steer ? "steer" : "interrupt";
	if (g_str_equal(what, "interrupt"))
		return AI_GUI_DRAFT_INTERRUPT;
	if (g_str_equal(what, "steer") && state->can_steer && !state->is_command && !state->has_files)
		return AI_GUI_DRAFT_STEER;
	return AI_GUI_DRAFT_QUEUE;
}

const gchar *
ai_gui_draft_action_label(AiGuiDraftAction action)
{
	switch (action)
	{
		case AI_GUI_DRAFT_SEND:      return _("Send");
		case AI_GUI_DRAFT_STEER:     return _("Tell it now, in this turn");
		case AI_GUI_DRAFT_QUEUE:     return _("Queue for after this turn");
		case AI_GUI_DRAFT_INTERRUPT: return _("Stop this turn and send");
		case AI_GUI_DRAFT_STOP:      return _("Stop this turn");
		case AI_GUI_DRAFT_RESUME:    return _("Send what is queued");
		case AI_GUI_DRAFT_NOTHING:
		default:                     return _("Write something to send");
	}
}

const gchar *
ai_gui_draft_action_icon(AiGuiDraftAction action)
{
	switch (action)
	{
		case AI_GUI_DRAFT_STEER:  return "go-next-symbolic";
		case AI_GUI_DRAFT_QUEUE:  return "list-add-symbolic";
		case AI_GUI_DRAFT_INTERRUPT: return "media-skip-forward-symbolic";
		case AI_GUI_DRAFT_STOP:   return "media-playback-stop-symbolic";
		case AI_GUI_DRAFT_RESUME: return "media-playback-start-symbolic";
		case AI_GUI_DRAFT_SEND:
		case AI_GUI_DRAFT_NOTHING:
		default:                  return "go-up-symbolic";
	}
}

/* ================================================================
 * Fences and highlighting
 * ================================================================ */

/* The fence a line opens or closes: its character and length, or 0. */
static guint
line_fence(
	const gchar *line,
	gsize        len,
	gchar       *out_mark
){
	gsize i = 0;
	guint n = 0;

	while (i < len && i < 3 && line[i] == ' ')
		i++;
	if (i >= len || (line[i] != '`' && line[i] != '~'))
		return 0;
	*out_mark = line[i];
	while (i < len && line[i] == *out_mark)
	{
		i++;
		n++;
	}
	return n >= 3 ? n : 0;
}

gboolean
ai_gui_draft_in_fence(
	const gchar *text,
	guint        offset
){
	const gchar *line = text;
	gchar open_mark = 0;
	guint open_len = 0;

	g_return_val_if_fail(text != NULL, FALSE);

	while (*line != '\0' && (guint)(line - text) < offset)
	{
		const gchar *end = strchr(line, '\n');
		gsize len = end != NULL ? (gsize)(end - line) : strlen(line);
		gchar mark = 0;
		guint n = line_fence(line, len, &mark);

		/* The line the cursor is in the middle of has not said so yet. */
		if ((guint)(line - text) + len >= offset && open_len == 0)
			return FALSE;
		if (n > 0 && open_len == 0)
		{
			open_mark = mark;
			open_len = n;
		}
		else if (n >= open_len && open_len > 0 && mark == open_mark)
		{
			open_len = 0;
		}
		if (end == NULL)
			break;
		line = end + 1;
	}
	return open_len > 0;
}

/* One line outside a fence: mentions, and code between backticks. */
static void
highlight_prose(
	AiRenderedText *out,
	const gchar    *line,
	gsize           len,
	gboolean        first
){
	g_autofree gchar *copy = g_strndup(line, len);
	GList *mentions = ai_mention_scan(copy);
	GList *next = mentions;
	gsize at = 0;
	gsize plain = 0;

#define FLUSH_PLAIN(upto) \
	G_STMT_START { \
		if ((upto) > plain) \
		{ \
			g_autofree gchar *run = g_strndup(copy + plain, (upto) - plain); \
			ai_rendered_text_append(out, run, AI_STYLE_DEFAULT); \
		} \
	} G_STMT_END

	/* A command is the first word of the draft, and only there. */
	if (first && copy[0] == '/' && g_ascii_isalpha(copy[1]))
	{
		gsize end = strcspn(copy, " \t");
		g_autofree gchar *word = g_strndup(copy, end);

		ai_rendered_text_append(out, word, AI_STYLE_COMMAND);
		at = plain = end;
	}
	while (at < len)
	{
		AiMention *mention = next != NULL ? next->data : NULL;

		if (mention != NULL && mention->start < at)
		{
			next = next->next;
			continue;
		}
		if (mention != NULL && mention->start == at)
		{
			g_autofree gchar *word = g_strndup(copy + at, mention->len);

			FLUSH_PLAIN(at);
			ai_rendered_text_append(out, word, AI_STYLE_MENTION);
			at += mention->len;
			plain = at;
			next = next->next;
			continue;
		}
		if (copy[at] == '`')
		{
			const gchar *close = strchr(copy + at + 1, '`');

			if (close != NULL)
			{
				gsize end = (gsize)(close - copy) + 1;
				g_autofree gchar *code = g_strndup(copy + at, end - at);

				FLUSH_PLAIN(at);
				ai_rendered_text_append(out, code, AI_STYLE_CODE);
				at = plain = end;
				continue;
			}
		}
		at++;
	}
	FLUSH_PLAIN(len);
#undef FLUSH_PLAIN
	g_list_free_full(mentions, (GDestroyNotify)ai_mention_free);
}

AiRenderedText *
ai_gui_draft_highlight(const gchar *text)
{
	AiRenderedText *out = ai_rendered_text_new();
	const gchar *line = text;
	gchar open_mark = 0;
	guint open_len = 0;

	g_return_val_if_fail(text != NULL, out);

	while (*line != '\0')
	{
		const gchar *end = strchr(line, '\n');
		gsize len = end != NULL ? (gsize)(end - line) : strlen(line);
		gchar mark = 0;
		guint n = line_fence(line, len, &mark);
		gboolean fence = open_len == 0 ? n > 0 : n >= open_len && mark == open_mark;

		if (fence || open_len > 0)
		{
			g_autofree gchar *run = g_strndup(line, len);

			ai_rendered_text_append(out, run, fence ? AI_STYLE_DIM : AI_STYLE_CODE);
			if (fence)
			{
				open_mark = mark;
				open_len = open_len == 0 ? n : 0;
			}
		}
		else
		{
			highlight_prose(out, line, len, line == text);
		}
		if (end == NULL)
			break;
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		line = end + 1;
	}
	return out;
}

/* ================================================================
 * Lists go on by themselves
 * ================================================================ */

gchar *
ai_gui_draft_continue_line(
	const gchar *line,
	guint       *out_remove
){
	gsize indent = 0;
	gsize at;
	gsize body;
	g_autofree gchar *lead = NULL;
	g_autofree gchar *marker = NULL;
	const gchar *check = "";

	g_return_val_if_fail(line != NULL, NULL);
	if (out_remove != NULL)
		*out_remove = 0;

	while (line[indent] == ' ' || line[indent] == '\t')
		indent++;
	at = indent;
	lead = g_strndup(line, indent);

	if ((line[at] == '-' || line[at] == '*' || line[at] == '+') && line[at + 1] == ' ')
	{
		marker = g_strndup(line + at, 1);
		at += 2;
	}
	else if (line[at] == '>')
	{
		at++;
		if (line[at] == ' ')
			at++;
		marker = g_strdup(">");
	}
	else if (g_ascii_isdigit(line[at]))
	{
		gsize digits = at;
		guint64 number;

		while (g_ascii_isdigit(line[digits]))
			digits++;
		/* Nine digits is what CommonMark allows, and keeps this exact. */
		if (digits - at > 9 || (line[digits] != '.' && line[digits] != ')') ||
		    line[digits + 1] != ' ')
		{
			return NULL;
		}
		number = g_ascii_strtoull(line + at, NULL, 10) + 1;
		marker = g_strdup_printf("%" G_GUINT64_FORMAT "%c", number, line[digits]);
		at = digits + 2;
	}
	else
	{
		return NULL;
	}

	body = at;
	if (marker[0] != '>' && line[body] == '[' &&
	    (line[body + 1] == ' ' || line[body + 1] == 'x' || line[body + 1] == 'X') &&
	    line[body + 2] == ']' && (line[body + 3] == ' ' || line[body + 3] == '\0'))
	{
		check = "[ ] ";
		body += line[body + 3] == ' ' ? 4 : 3;
	}
	while (line[body] == ' ')
		body++;
	if (line[body] == '\0')
	{
		/* Enter on an empty item ends the list. */
		if (out_remove != NULL)
			*out_remove = (guint)strlen(line);
		return NULL;
	}
	return g_strconcat(lead, marker, " ", check, NULL);
}

/* ================================================================
 * '@' and '#'
 * ================================================================ */

gchar
ai_gui_draft_trigger(
	const gchar  *text,
	guint         cursor,
	guint        *out_start,
	gchar       **out_query
){
	guint at = cursor;

	g_return_val_if_fail(text != NULL, 0);

	while (at > 0 && !g_ascii_isspace(text[at - 1]))
		at--;
	if (at >= cursor || (text[at] != '@' && text[at] != '#'))
		return 0;
	/* "# Title" and "## Title" are headings being written. */
	if (text[at] == '#' && at + 1 < cursor && text[at + 1] == '#')
		return 0;
	if (ai_gui_draft_in_fence(text, at))
		return 0;
	if (out_start != NULL)
		*out_start = at;
	if (out_query != NULL)
		*out_query = g_strndup(text + at + 1, cursor - at - 1);
	return text[at];
}

/* ================================================================
 * History
 * ================================================================ */

struct _AiGuiHistory
{
	GPtrArray *entries;
	gchar     *draft;
	gint       position;     /* -1: not walking */
};

AiGuiHistory *
ai_gui_history_new(void)
{
	AiGuiHistory *self = g_new0(AiGuiHistory, 1);

	self->entries = g_ptr_array_new_with_free_func(g_free);
	self->position = -1;
	return self;
}

void
ai_gui_history_free(AiGuiHistory *self)
{
	if (self == NULL)
		return;
	g_ptr_array_unref(self->entries);
	g_free(self->draft);
	g_free(self);
}

void
ai_gui_history_reset(AiGuiHistory *self)
{
	self->position = -1;
	g_clear_pointer(&self->draft, g_free);
}

void
ai_gui_history_add(
	AiGuiHistory *self,
	const gchar  *text
){
	guint i;

	g_return_if_fail(self != NULL && text != NULL);

	ai_gui_history_reset(self);
	if (*text == '\0')
		return;
	/* Once, and at the end: a prompt sent ten times is one step back. */
	for (i = 0; i < self->entries->len; i++)
	{
		if (strcmp(g_ptr_array_index(self->entries, i), text) == 0)
		{
			g_ptr_array_remove_index(self->entries, i);
			break;
		}
	}
	g_ptr_array_add(self->entries, g_strdup(text));
	if (self->entries->len > HISTORY_MAX)
		g_ptr_array_remove_index(self->entries, 0);
}

const gchar *
ai_gui_history_step(
	AiGuiHistory *self,
	gint          delta,
	const gchar  *draft
){
	g_return_val_if_fail(self != NULL, NULL);

	if (self->entries->len == 0)
		return NULL;
	if (self->position < 0)
	{
		if (delta >= 0)
			return NULL;
		g_free(self->draft);
		self->draft = g_strdup(draft != NULL ? draft : "");
		self->position = (gint)self->entries->len - 1;
		return g_ptr_array_index(self->entries, (guint)self->position);
	}
	if (self->position + delta < 0)
		return NULL;
	self->position += delta;
	if (self->position >= (gint)self->entries->len)
	{
		/* Past the newest is what was being written. */
		self->position = -1;
		return self->draft;
	}
	return g_ptr_array_index(self->entries, (guint)self->position);
}

GList *
ai_gui_history_list(AiGuiHistory *self)
{
	GList *list = NULL;
	guint i;

	for (i = 0; i < self->entries->len; i++)
		list = g_list_prepend(list, g_ptr_array_index(self->entries, i));
	return list;
}

/* ================================================================
 * Lines that are too long to lay out
 * ================================================================ */

#define FOLD_LINE (2000)
#define FOLD_AT   (400)

GArray *
ai_gui_folds(const gchar *text)
{
	GArray *folds = NULL;
	const gchar *line = text;

	g_return_val_if_fail(text != NULL, NULL);

	while (*line != '\0')
	{
		const gchar *end = strchr(line, '\n');
		gsize len = end != NULL ? (gsize)(end - line) : strlen(line);

		if (len > FOLD_LINE)
		{
			const gchar *stop = line + len;
			const gchar *p = line;
			guint n = 0;

			for (; p < stop; p = g_utf8_next_char(p), n++)
			{
				guint at = (guint)(p - text);

				if (n < FOLD_AT)
					continue;
				if (folds == NULL)
					folds = g_array_new(FALSE, FALSE, sizeof(guint));
				g_array_append_val(folds, at);
				n = 0;
			}
		}
		if (end == NULL)
			break;
		line = end + 1;
	}
	return folds;
}

gchar *
ai_gui_fold(const gchar *text)
{
	g_autoptr(GArray) folds = ai_gui_folds(text);
	GString *out;
	guint from = 0;
	guint i;

	if (folds == NULL)
		return g_strdup(text);
	out = g_string_sized_new(strlen(text) + folds->len);
	for (i = 0; i < folds->len; i++)
	{
		guint at = g_array_index(folds, guint, i);

		g_string_append_len(out, text + from, at - from);
		g_string_append_c(out, '\n');
		from = at;
	}
	g_string_append(out, text + from);
	return g_string_free(out, FALSE);
}

/* ================================================================
 * Tables
 * ================================================================ */

static gchar *
table_cell(
	AiMarkupBlock *table,
	guint          row,
	guint          column
){
	gchar *cell = ai_markup_block_dup_cell(table, row, column);

	if (cell == NULL)
		return g_strdup("");
	g_strdelimit(cell, "\t\r\n", ' ');
	return g_strstrip(cell);
}

gchar *
ai_gui_table_to_tsv(AiMarkupBlock *table)
{
	GString *out = g_string_new(NULL);
	guint rows = ai_markup_block_get_n_rows(table);
	guint columns = ai_markup_block_get_n_columns(table);
	guint r;
	guint c;

	for (r = 0; r < rows; r++)
	{
		for (c = 0; c < columns; c++)
		{
			g_autofree gchar *cell = table_cell(table, r, c);

			if (c > 0)
				g_string_append_c(out, '\t');
			g_string_append(out, cell);
		}
		g_string_append_c(out, '\n');
	}
	return g_string_free(out, FALSE);
}

gchar *
ai_gui_table_to_markdown(AiMarkupBlock *table)
{
	GString *out = g_string_new(NULL);
	guint rows = ai_markup_block_get_n_rows(table);
	guint columns = ai_markup_block_get_n_columns(table);
	guint headers = ai_markup_block_get_n_header_rows(table);
	g_autofree guint *widths = g_new0(guint, columns + 1);
	guint r;
	guint c;

	for (r = 0; r < rows; r++)
	{
		for (c = 0; c < columns; c++)
		{
			g_autofree gchar *cell = table_cell(table, r, c);

			widths[c] = MAX(MAX(widths[c], 3), ai_style_text_width(cell));
		}
	}
	for (r = 0; r < rows; r++)
	{
		for (c = 0; c < columns; c++)
		{
			g_autofree gchar *cell = table_cell(table, r, c);
			guint pad = widths[c] - ai_style_text_width(cell);

			g_string_append_printf(out, "| %s%*s ", cell, (gint)pad, "");
		}
		g_string_append(out, "|\n");
		if (r + 1 != MAX(headers, 1))
			continue;
		for (c = 0; c < columns; c++)
		{
			AiMarkupAlign align = ai_markup_block_get_align(table, c);
			guint i;

			g_string_append(out, align == AI_MARKUP_ALIGN_CENTER ? "| :" : "| ");
			for (i = align == AI_MARKUP_ALIGN_LEFT ? 0 : align == AI_MARKUP_ALIGN_CENTER ? 2 : 1;
			     i < widths[c]; i++)
				g_string_append_c(out, '-');
			g_string_append(out, align == AI_MARKUP_ALIGN_LEFT ? " " : ": ");
		}
		g_string_append(out, "|\n");
	}
	return g_string_free(out, FALSE);
}

/* ================================================================
 * Speaking and hearing
 * ================================================================ */

#define SPOKEN_MAX (600)

gchar **
ai_gui_speakable(const gchar *markdown)
{
	g_autoptr(GPtrArray) pieces = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(markdown != NULL ? markdown : "");
	guint i;

	for (i = 0; i < ai_markup_doc_get_n_blocks(doc); i++)
	{
		AiMarkupKind kind = ai_markup_block_get_kind(ai_markup_doc_get_block(doc, i));
		g_autoptr(AiRenderedText) shown = NULL;
		const gchar *text;

		/* Nobody can listen to a table or a program. */
		if (kind != AI_MARKUP_PARAGRAPH && kind != AI_MARKUP_HEADING && kind != AI_MARKUP_LIST_ITEM)
			continue;
		shown = ai_markup_doc_render_block(doc, i, 0);
		text = ai_rendered_text_get_text(shown);
		if (kind == AI_MARKUP_LIST_ITEM)
		{
			/* The bullet and the box are for the eye. */
			while (*text != '\0' && !g_unichar_isalnum(g_utf8_get_char(text)))
				text = g_utf8_next_char(text);
		}
		while (*text != '\0')
		{
			const gchar *end = text;
			const gchar *cut = NULL;
			gchar *piece;

			while (*end != '\0' && end - text < SPOKEN_MAX)
			{
				/* At the end of a sentence, or where a word ends. */
				if (strchr(".!?", *end) != NULL && (end[1] == ' ' || end[1] == '\n'))
					cut = end + 1;
				end = g_utf8_next_char(end);
			}
			if (*end == '\0' || cut == NULL)
				cut = end;
			piece = g_strndup(text, (gsize)(cut - text));
			g_strdelimit(piece, "\r\n\t", ' ');
			g_strstrip(piece);
			if (*piece != '\0')
				g_ptr_array_add(pieces, piece);
			else
				g_free(piece);
			text = cut;
		}
	}
	g_ptr_array_add(pieces, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&pieces), FALSE);
}

gdouble
ai_gui_level(GBytes *pcm)
{
	gsize size = 0;
	const guint8 *data;
	gdouble sum = 0.0;
	gsize n;
	gsize i;

	if (pcm == NULL)
		return 0.0;
	data = g_bytes_get_data(pcm, &size);
	n = size / 2;
	if (n == 0)
		return 0.0;
	for (i = 0; i < n; i++)
	{
		gint16 sample = (gint16)(data[i * 2] | data[i * 2 + 1] << 8);
		gdouble value = sample / 32768.0;

		sum += value * value;
	}
	/* -50 dB is silence and -8 dB is as loud as somebody speaks. */
	return CLAMP((10.0 * log10(sum / n + 1e-10) + 50.0) / 42.0, 0.0, 1.0);
}
