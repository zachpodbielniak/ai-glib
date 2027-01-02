/*
 * ai-tui-page-util.c - What every page of ai-tui is made of
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-page-util.h"

#include "view/ai-style-private.h"

#include <glib/gstdio.h>
#include <string.h>

#define GUTTER (2)            /* the cursor's mark and a space */
#define MIN_WIDTH (8)
#define GAP (2)
#define FLEX_MIN (16)         /* a flexible column is not asked for less before others go */
#define DROP_SHIFT (4)

typedef enum
{
	LINE_HEADING,
	LINE_ROW,
	LINE_NOTE,
	LINE_FIELD,
	LINE_TEXT,
	LINE_BLANK
} LineType;

typedef struct
{
	AiTuiCellFlags   flags;
	AiStyleTag       tag;
	gchar           *text;
	guint            width;
} Cell;

typedef struct
{
	LineType         type;
	AiTuiRow         row;
	gboolean         selectable;
	gint             fold;      /* -1 does not, 0 closed, 1 open */
	gint             indent;
	guint            table;
	GPtrArray       *cells;     /* Cell */
	AiStyleTag       tag;
	gchar           *name;
	gchar           *text;
	AiRenderedText  *rendered;  /* LINE_TEXT: [start, end) of it */
	guint            start;
	guint            end;
	guint            span;      /* the first span that ends after start */
} Line;

static void
cell_free(gpointer data)
{
	Cell *cell = data;

	g_free(cell->text);
	g_free(cell);
}

static void
line_free(gpointer data)
{
	Line *line = data;

	g_free(line->row.key);
	if (line->row.item != NULL && line->row.item_free != NULL)
		line->row.item_free(line->row.item);
	g_clear_pointer(&line->cells, g_ptr_array_unref);
	g_free(line->name);
	g_free(line->text);
	g_clear_pointer(&line->rendered, ai_rendered_text_unref);
	g_free(line);
}

/* ---- text that is safe to draw --------------------------------------- */

/*
 * What is drawn for a character.  Everything a page shows may have come
 * from a model, a forge or a file name: a control character becomes its
 * picture, and a mark that turns the direction of text round is replaced,
 * because it can make a command read as another one.
 */
static gunichar
safe_char(gunichar c)
{
	if (c < 0x20)
		return 0x2400 + c;
	if (c == 0x7f)
		return 0x2421;
	if (c < 0xa0 && c > 0x7f)
		return 0xfffd;
	if ((c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069) || c == 0x200e || c == 0x200f || c == 0x061c)
		return 0xfffd;
	if (c == 0x2028 || c == 0x2029)
		return ' ';
	return c;
}

gchar *
ai_tui_clean(const gchar *text)
{
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	if (text == NULL)
		return g_strdup("");
	valid = g_utf8_make_valid(text, -1);
	out = g_string_sized_new(strlen(valid));
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (c == '\n' || c == '\r' || c == '\t')
		{
			if (out->len > 0 && out->str[out->len - 1] != ' ')
				g_string_append_c(out, ' ');
		}
		else
			g_string_append_unichar(out, safe_char(c));
	}
	return g_strchomp(g_string_free(out, FALSE));
}

gchar *
ai_tui_cut(const gchar *text, guint width, gboolean front)
{
	guint total = ai_style_text_width(text);
	guint used = 0;
	const gchar *p = text;

	if (total <= width)
		return g_strdup(text);
	if (width == 0)
		return g_strdup("");
	if (front)
	{
		/* drop from the start until what is left fits behind the mark */
		while (*p != '\0' && total > width - 1)
		{
			total -= ai_style_char_width(g_utf8_get_char(p));
			p = g_utf8_next_char(p);
		}
		while (*p != '\0' && g_unichar_iszerowidth(g_utf8_get_char(p)))
			p = g_utf8_next_char(p);
		return g_strconcat("\xe2\x80\xa6", p, NULL);
	}
	while (*p != '\0')
	{
		guint cells = ai_style_char_width(g_utf8_get_char(p));

		if (used + cells > width - 1)
			break;
		used += cells;
		p = g_utf8_next_char(p);
	}
	return g_strdup_printf("%.*s\xe2\x80\xa6", (gint)(p - text), text);
}

/*
 * The one place that puts characters down.  It counts columns and stops at
 * the width, so no page can draw past it whatever it was given.
 */
typedef struct
{
	AiRenderedText  *out;
	GString         *run;
	AiStyleTag       tag;
	guint            column;
	guint            width;
	gboolean         any;
} Writer;

static void
writer_flush(Writer *w)
{
	if (w->run->len > 0)
		ai_rendered_text_append(w->out, w->run->str, w->tag);
	g_string_truncate(w->run, 0);
}

static void
writer_put(Writer *w, const gchar *text, gssize length, AiStyleTag tag)
{
	const gchar *end = length < 0 ? text + strlen(text) : text + length;
	const gchar *p;

	if (tag != w->tag)
		writer_flush(w);
	w->tag = tag;
	for (p = text; p < end; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		guint cells;

		if (c == '\t')
		{
			do
			{
				if (w->column >= w->width)
					return;
				g_string_append_c(w->run, ' ');
				w->column++;
			}
			while (w->column % 4 != 0);
			continue;
		}
		c = safe_char(c);
		cells = ai_style_char_width(c);
		if (w->column + cells > w->width)
			return;
		g_string_append_unichar(w->run, c);
		w->column += cells;
	}
}

static void
writer_pad(Writer *w, guint column)
{
	while (w->column < column && w->column < w->width)
		writer_put(w, " ", 1, AI_STYLE_DEFAULT);
}

/* Begins a line; lines are parted and not ended by a newline. */
static void
writer_line(Writer *w)
{
	writer_flush(w);
	if (w->any)
		ai_rendered_text_append(w->out, "\n", AI_STYLE_DEFAULT);
	w->any = TRUE;
	w->column = 0;
}

/* Bytes [start, end) of a rendering, with its tags. */
static void
writer_put_range(Writer *w, AiRenderedText *text, guint start, guint end, guint span)
{
	const gchar *bytes = ai_rendered_text_get_text(text);
	guint n = ai_rendered_text_get_n_spans(text);
	guint at = start;

	for (; span < n && at < end; span++)
	{
		guint from, length, to;
		AiStyleTag tag;

		ai_rendered_text_get_span(text, span, &from, &length, &tag);
		to = MIN(from + length, end);
		if (to <= at)
			continue;
		if (from >= end)
			break;
		if (from > at)
			writer_put(w, bytes + at, from - at, AI_STYLE_DEFAULT);
		from = MAX(from, at);
		writer_put(w, bytes + from, to - from, tag);
		at = to;
	}
	if (at < end)
		writer_put(w, bytes + at, end - at, AI_STYLE_DEFAULT);
}

/* ---- building --------------------------------------------------------- */

static Line *
add_line(AiTuiBase *b, LineType type)
{
	Line *line = g_new0(Line, 1);

	line->type = type;
	line->fold = -1;
	line->indent = b->indent;
	line->table = b->table;
	g_ptr_array_add(b->lines, line);
	return line;
}

static Line *
last_line(AiTuiBase *b)
{
	return b->lines->len > 0 ? g_ptr_array_index(b->lines, b->lines->len - 1) : NULL;
}

gboolean
ai_tui_get_open(gpointer page, const gchar *key, gboolean fallback)
{
	AiTuiBase *b = page;
	gpointer value;

	if (g_hash_table_lookup_extended(b->folds, key, NULL, &value))
		return GPOINTER_TO_INT(value);
	return fallback;
}

void
ai_tui_set_open(gpointer page, const gchar *key, gboolean open)
{
	AiTuiBase *b = page;

	g_hash_table_insert(b->folds, g_strdup(key), GINT_TO_POINTER(open));
	ai_tui_changed(b);
}

gboolean
ai_tui_section(gpointer page, const gchar *key, gboolean open, const gchar *format, ...)
{
	AiTuiBase *b = page;
	Line *line;
	va_list args;

	if (b->hidden > 0)
	{
		b->hidden++;
		return FALSE;
	}
	/* a filter looks everywhere, or its answer would depend on the folds */
	open = b->filter != NULL || ai_tui_get_open(b, key, open);
	line = add_line(b, LINE_HEADING);
	line->row.key = g_strdup(key);
	line->selectable = TRUE;
	line->fold = open;
	va_start(args, format);
	line->text = g_strdup_vprintf(format, args);
	va_end(args);
	b->table = ++b->next_table;
	if (open)
		b->indent++;
	else
		b->hidden = 1;
	return open;
}

void
ai_tui_section_end(gpointer page)
{
	AiTuiBase *b = page;

	if (b->hidden > 0)
		b->hidden--;
	else
		b->indent--;
	b->table = ++b->next_table;
}

gboolean
ai_tui_row(gpointer page, const gchar *key, gint kind, gpointer item, GDestroyNotify item_free, gboolean folds)
{
	AiTuiBase *b = page;
	Line *line;

	if (b->hidden > 0)
	{
		if (item != NULL && item_free != NULL)
			item_free(item);
		return FALSE;
	}
	line = add_line(b, LINE_ROW);
	line->row.key = g_strdup(key);
	line->row.kind = kind;
	line->row.item = item;
	line->row.item_free = item_free;
	line->selectable = TRUE;
	line->fold = folds ? ai_tui_get_open(b, key, FALSE) : -1;
	line->cells = g_ptr_array_new_with_free_func(cell_free);
	return line->fold == 1;
}

void
ai_tui_cell(gpointer page, AiTuiCellFlags flags, AiStyleTag tag, const gchar *text)
{
	AiTuiBase *b = page;
	Line *line = last_line(b);
	Cell *cell;

	if (b->hidden > 0)
		return;
	g_return_if_fail(line != NULL && line->type == LINE_ROW);
	cell = g_new0(Cell, 1);
	cell->flags = flags;
	cell->tag = tag;
	cell->text = ai_tui_clean(text);
	cell->width = ai_style_text_width(cell->text);
	g_ptr_array_add(line->cells, cell);
}

void
ai_tui_cellf(gpointer page, AiTuiCellFlags flags, AiStyleTag tag, const gchar *format, ...)
{
	g_autofree gchar *text = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	ai_tui_cell(page, flags, tag, text);
}

void
ai_tui_table(gpointer page)
{
	AiTuiBase *b = page;

	b->table = ++b->next_table;
}

void
ai_tui_details(gpointer page)
{
	AiTuiBase *b = page;

	b->indent++;
	b->table = ++b->next_table;
}

void
ai_tui_details_end(gpointer page)
{
	((AiTuiBase *)page)->indent--;
}

void
ai_tui_note(gpointer page, AiStyleTag tag, const gchar *format, ...)
{
	AiTuiBase *b = page;
	g_autofree gchar *text = NULL;
	Line *line;
	va_list args;

	if (b->hidden > 0)
		return;
	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	line = add_line(b, LINE_NOTE);
	line->tag = tag;
	line->text = g_utf8_make_valid(text, -1);
}

void
ai_tui_field(gpointer page, const gchar *name, AiStyleTag tag, const gchar *value)
{
	AiTuiBase *b = page;
	Line *line;

	if (b->hidden > 0 || value == NULL || *value == '\0')
		return;
	line = add_line(b, LINE_FIELD);
	line->tag = tag;
	line->name = g_strdup(name);
	line->text = g_utf8_make_valid(value, -1);
	g_strchomp(line->text);
}

void
ai_tui_blank(gpointer page)
{
	AiTuiBase *b = page;

	if (b->hidden == 0)
		add_line(b, LINE_BLANK);
}

guint
ai_tui_inner_width(gpointer page)
{
	AiTuiBase *b = page;
	guint used = GUTTER + 2 * (guint)b->indent;

	return b->width > used + MIN_WIDTH ? b->width - used : MIN_WIDTH;
}

static void
add_rendered(AiTuiBase *b, AiRenderedText *text, const gchar *key, gint kind, gpointer item, guint first, guint max)
{
	const gchar *bytes = ai_rendered_text_get_text(text);
	guint length = ai_rendered_text_get_length(text);
	guint n_spans = ai_rendered_text_get_n_spans(text);
	guint start = 0;
	guint span = 0;
	guint i;

	for (i = 0; start < length; i++)
	{
		const gchar *newline = memchr(bytes + start, '\n', length - start);
		guint end = newline != NULL ? (guint)(newline - bytes) : length;
		Line *line;

		if (i < first)
		{
			start = end + 1;
			continue;
		}
		if (i - first >= max)
		{
			guint left = 1;

			if (kind >= 0)
				return;

			for (; newline != NULL && newline + 1 < bytes + length; left++)
				newline = memchr(newline + 1, '\n', (gsize)(bytes + length - newline - 1));
			ai_tui_note(b, AI_STYLE_DIM, "%u more lines", left);
			return;
		}
		for (; span < n_spans; span++)
		{
			guint from, len;

			ai_rendered_text_get_span(text, span, &from, &len, NULL);
			if (from + len > start)
				break;
		}
		line = add_line(b, LINE_TEXT);
		line->rendered = ai_rendered_text_ref(text);
		line->start = start;
		line->end = end;
		line->span = span;
		line->selectable = key != NULL;
		line->row.kind = kind;
		if (item != NULL)
		{
			line->row.item = g_object_ref(item);
			line->row.item_free = g_object_unref;
		}
		if (key != NULL)
			line->row.key = g_strdup_printf("%s:%u", key, i);
		start = end + 1;
	}
}

void
ai_tui_rendered(gpointer page, AiRenderedText *text, const gchar *key, gint kind)
{
	AiTuiBase *b = page;

	if (b->hidden == 0 && text != NULL)
		add_rendered(b, text, key, kind, NULL, 0, G_MAXUINT);
}

void
ai_tui_rendered_lines(gpointer page, AiRenderedText *text, const gchar *key, gint kind, gpointer item, guint first, guint count)
{
	AiTuiBase *b = page;

	if (b->hidden == 0 && text != NULL && count > 0)
		add_rendered(b, text, key, kind, item, first, count);
}

guint
ai_tui_row_number(const AiTuiRow *row)
{
	const gchar *colon = strrchr(row->key, ':');

	return colon != NULL ? (guint)g_ascii_strtoull(colon + 1, NULL, 10) : 0;
}

void
ai_tui_text(gpointer page, AiStyleTag tag, const gchar *text, guint max)
{
	AiTuiBase *b = page;
	g_autoptr(AiRenderedText) plain = NULL;
	g_autoptr(AiRenderedText) wrapped = NULL;
	g_autofree gchar *valid = NULL;
	g_autofree gchar *key = NULL;

	if (b->hidden > 0 || text == NULL || *text == '\0')
		return;
	valid = g_utf8_make_valid(text, -1);
	g_strchomp(valid);
	plain = ai_rendered_text_new();
	ai_rendered_text_append(plain, valid, tag);
	wrapped = ai_rendered_text_wrap(plain, ai_tui_inner_width(b));
	key = g_strdup_printf("text %u", b->texts++);
	add_rendered(b, wrapped, key, -1, NULL, 0, max > 0 ? max : G_MAXUINT);
}

void
ai_tui_markdown(gpointer page, const gchar *text, guint max)
{
	AiTuiBase *b = page;
	g_autoptr(AiViewBlock) block = NULL;
	g_autoptr(AiRenderedText) drawn = NULL;
	g_autofree gchar *valid = NULL;
	g_autofree gchar *key = NULL;

	if (b->hidden > 0 || text == NULL || *text == '\0')
		return;
	valid = g_utf8_make_valid(text, -1);
	g_strchomp(valid);
	block = ai_view_text_block_new();
	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), valid);
	ai_view_block_set_complete(block, TRUE);
	drawn = ai_view_block_render(block, ai_tui_inner_width(b));
	key = g_strdup_printf("text %u", b->texts++);
	add_rendered(b, drawn, key, -1, NULL, 0, max > 0 ? max : G_MAXUINT);
}

/* ---- the keys every page has ------------------------------------------ */

typedef struct
{
	const gchar *keys;
	const gchar *help;
} CommonKey;

static const CommonKey COMMON[] = {
	{ "j|k", "next and previous line (also n, p and the arrows)" },
	{ "M-n|M-p", "next and previous section" },
	{ "<|>", "first and last line" },
	{ "TAB", "fold or unfold" },
	{ "S-TAB", "fold or unfold everything" },
	{ "/", "show only lines that contain a text" },
	{ "g", "read it again" },
	{ "?", "these keys" },
	{ "q", "close the page" }
};

/* "a" in "a|b|C-c"; nothing in a command's keys is a "|" itself. */
static gboolean
has_key(const gchar *keys, const gchar *key)
{
	gsize length = strlen(key);
	const gchar *p = keys;

	while (p != NULL)
	{
		if (strncmp(p, key, length) == 0 && (p[length] == '|' || p[length] == '\0'))
			return TRUE;
		p = strchr(p, '|');
		if (p != NULL)
			p++;
	}
	return FALSE;
}

static void
key_row(AiTuiBase *b, const gchar *keys, const gchar *help)
{
	g_auto(GStrv) names = g_strsplit(keys, "|", -1);
	g_autofree gchar *shown = g_strjoinv(" ", names);
	g_autofree gchar *key = g_strconcat("key ", keys, NULL);

	ai_tui_row(b, key, -1, NULL, NULL, FALSE);
	ai_tui_cell(b, AI_TUI_CELL_LEFT, AI_STYLE_COMMAND, shown);
	ai_tui_cell(b, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, help);
}

static void
build_help(AiTuiBase *b)
{
	const AiTuiCommand *command;
	guint i;

	ai_tui_section(b, "keys here", TRUE, "%s", b->page->title);
	for (command = b->kind->commands; command != NULL && command->keys != NULL; command++)
		if (command->help != NULL)
			key_row(b, command->keys, command->help);
	ai_tui_section_end(b);
	ai_tui_section(b, "keys anywhere", TRUE, "Every page");
	for (i = 0; i < G_N_ELEMENTS(COMMON); i++)
		key_row(b, COMMON[i].keys, COMMON[i].help);
	ai_tui_section_end(b);
	ai_tui_note(b, AI_STYLE_DIM, "? goes back to the page");
}

/* ---- the cursor -------------------------------------------------------- */

static gboolean
line_matches(Line *line, const gchar *folded)
{
	guint i;

	for (i = 0; line->cells != NULL && i < line->cells->len; i++)
	{
		Cell *cell = g_ptr_array_index(line->cells, i);
		g_autofree gchar *text = g_utf8_casefold(cell->text, -1);

		if (strstr(text, folded) != NULL)
			return TRUE;
	}
	return FALSE;
}

/* Takes the rows out that the filter does not want, with their details. */
static void
apply_filter(AiTuiBase *b)
{
	g_autoptr(GPtrArray) kept = g_ptr_array_new_with_free_func(line_free);
	g_autofree gchar *folded = g_utf8_casefold(b->filter, -1);
	gint drop = -1;
	guint shown = 0;
	guint i;

	for (i = 0; i < b->lines->len; i++)
	{
		Line *line = g_ptr_array_index(b->lines, i);

		b->lines->pdata[i] = NULL;
		if (drop >= 0 && line->indent > drop)
		{
			line_free(line);
			continue;
		}
		drop = -1;
		if (line->type == LINE_ROW && line->row.kind > 0)
		{
			if (!line_matches(line, folded))
			{
				drop = line->indent;
				line_free(line);
				continue;
			}
			shown++;
		}
		g_ptr_array_add(kept, line);
	}
	g_ptr_array_set_free_func(b->lines, NULL);
	g_ptr_array_unref(b->lines);
	b->lines = g_steal_pointer(&kept);
	if (shown == 0)
		ai_tui_note(b, AI_STYLE_DIM, "Nothing here contains \"%s\". Press / and RET to see everything.", b->filter);
}

static Line *
line_at(AiTuiBase *b, guint index)
{
	return index < b->lines->len ? g_ptr_array_index(b->lines, index) : NULL;
}

static gint
find_line(AiTuiBase *b, const gchar *key)
{
	guint i;

	for (i = 0; key != NULL && i < b->lines->len; i++)
	{
		Line *line = g_ptr_array_index(b->lines, i);

		if (line->selectable && g_strcmp0(line->row.key, key) == 0)
			return (gint)i;
	}
	return -1;
}

static gint
next_selectable(AiTuiBase *b, gint from, gint direction)
{
	gint i;

	for (i = from; i >= 0 && i < (gint)b->lines->len; i += direction)
		if (((Line *)g_ptr_array_index(b->lines, i))->selectable)
			return i;
	return -1;
}

static void
put_cursor(AiTuiBase *b, gint index)
{
	if (index < 0)
		return;
	b->cursor_index = (guint)index;
	g_free(b->cursor);
	b->cursor = g_strdup(line_at(b, b->cursor_index)->row.key);
}

/*
 * The cursor stays on what it was on.  When that is gone it goes to what
 * took its place, so that a list can be worked through by pressing one key.
 */
static void
settle_cursor(AiTuiBase *b)
{
	gint index = find_line(b, b->wanted);

	if (index >= 0)
		g_clear_pointer(&b->wanted, g_free);
	else
		index = find_line(b, b->cursor);
	if (index < 0)
		index = next_selectable(b, (gint)MIN(b->cursor_index, MAX(b->lines->len, 1) - 1), 1);
	if (index < 0)
		index = next_selectable(b, (gint)b->lines->len - 1, -1);
	/* A page that has just opened starts on its first thing to act on. */
	if (b->cursor == NULL && index >= 0)
	{
		gint i;

		for (i = index; i < (gint)b->lines->len; i++)
			if (line_at(b, (guint)i)->selectable && line_at(b, (guint)i)->row.kind > 0)
			{
				index = i;
				break;
			}
		if (line_at(b, (guint)index)->row.kind <= 0)
		{
			/* nothing to act on yet: look again when there is */
			b->cursor_index = (guint)index;
			return;
		}
	}
	put_cursor(b, index);
}

void
ai_tui_follow(gpointer page)
{
	((AiTuiBase *)page)->follow = TRUE;
}

static void build_lines(AiTuiBase *b);

static void
build(AiTuiBase *b)
{
	gboolean at_end;

	if (b->built)
		return;
	at_end = b->follow && !b->help && b->wanted == NULL
		&& next_selectable(b, (gint)b->cursor_index + 1, 1) < 0;
	build_lines(b);
	if (at_end && !b->help)
		put_cursor(b, next_selectable(b, (gint)b->lines->len - 1, -1));
}

static void
build_lines(AiTuiBase *b)
{
	/* set first: what a build starts may ask for another one */
	b->built = TRUE;
	g_ptr_array_set_size(b->lines, 0);
	b->indent = 0;
	b->hidden = 0;
	b->table = 0;
	b->next_table = 0;
	b->texts = 0;
	if (b->help)
	{
		build_help(b);
		settle_cursor(b);
		return;
	}
	if (b->error != NULL)
		ai_tui_note(b, AI_STYLE_ERROR, "%s", b->error);
	if (b->doing != NULL)
		ai_tui_note(b, AI_STYLE_STATUS, "%s...", b->doing);
	if (b->loading != NULL)
		ai_tui_note(b, AI_STYLE_DIM, "Loading %s...", b->loading);
	if (b->filter != NULL)
		ai_tui_note(b, AI_STYLE_STATUS, "Only lines with \"%s\"", b->filter);
	b->kind->build(b);
	if (b->filter != NULL)
		apply_filter(b);
	settle_cursor(b);
}

AiTuiRow *
ai_tui_current(gpointer page)
{
	AiTuiBase *b = page;
	Line *line;

	build(b);
	line = line_at(b, b->cursor_index);
	return line != NULL && line->selectable ? &line->row : NULL;
}

gpointer
ai_tui_current_item(gpointer page, gint kind, const gchar *what)
{
	AiTuiRow *row = ai_tui_current(page);

	if (row != NULL && row->kind == kind && !((AiTuiBase *)page)->help)
		return row->item;
	ai_tui_say(page, "Put the cursor on %s first", what);
	return NULL;
}

void
ai_tui_select(gpointer page, const gchar *key)
{
	AiTuiBase *b = page;

	g_free(b->wanted);
	b->wanted = g_strdup(key);
	ai_tui_changed(b);
}

gboolean
ai_tui_step_kind(gpointer page, gint kind, gint direction)
{
	AiTuiBase *b = page;
	gint i;

	build(b);
	for (i = (gint)b->cursor_index + direction; i >= 0 && i < (gint)b->lines->len; i += direction)
	{
		Line *line = line_at(b, (guint)i);

		if (line->selectable && line->row.kind == kind)
		{
			put_cursor(b, i);
			return TRUE;
		}
	}
	return FALSE;
}

void
ai_tui_changed(gpointer page)
{
	AiTuiBase *b = page;

	b->built = FALSE;
	if (!b->dead)
		b->host->redraw(b->host->data);
}

typedef struct
{
	GObject  *object;
	gchar    *signal;
	gulong    id;
} Handler;

static void
handler_free(gpointer data)
{
	Handler *handler = data;

	g_signal_handler_disconnect(handler->object, handler->id);
	g_object_unref(handler->object);
	g_free(handler->signal);
	g_free(handler);
}

void
ai_tui_connect(gpointer page, gpointer object, const gchar *signal, GCallback func)
{
	AiTuiBase *b = page;
	Handler *handler;
	guint i;

	if (object == NULL || b->dead)
		return;
	for (i = 0; i < b->handlers->len; i++)
	{
		handler = g_ptr_array_index(b->handlers, i);
		if (handler->object == object && strcmp(handler->signal, signal) == 0)
			return;
	}
	handler = g_new0(Handler, 1);
	handler->object = g_object_ref(object);
	handler->signal = g_strdup(signal);
	handler->id = g_signal_connect_swapped(object, signal, func != NULL ? func : G_CALLBACK(ai_tui_changed), b);
	g_ptr_array_add(b->handlers, handler);
}

/* ---- laying out -------------------------------------------------------- */

#define MAX_COLUMNS (16)

typedef struct
{
	guint   width[MAX_COLUMNS];
	gint    flags[MAX_COLUMNS];
	guint   n;
	guint   prefix;
	gboolean folds;
} Table;

static guint
table_need(const Table *t, gboolean natural)
{
	guint need = 0;
	guint i, shown = 0;

	for (i = 0; i < t->n; i++)
	{
		if (t->width[i] == 0)
			continue;
		need += (t->flags[i] & AI_TUI_CELL_FLEX) != 0 && !natural ? MIN(t->width[i], FLEX_MIN) : t->width[i];
		shown++;
	}
	return need + (shown > 1 ? (shown - 1) * GAP : 0);
}

/*
 * Widths for the rows of one table.  What is least needed goes first, then
 * the flexible columns share what is left; a short one takes only what it
 * uses.
 */
static void
fit_table(Table *t, guint width)
{
	guint i;

	while (table_need(t, FALSE) > width)
	{
		gint worst = -1;

		for (i = 0; i < t->n; i++)
			if (t->width[i] > 0 && (t->flags[i] >> DROP_SHIFT) > 0
			    && (worst < 0 || (t->flags[i] >> DROP_SHIFT) >= (t->flags[worst] >> DROP_SHIFT)))
				worst = (gint)i;
		if (worst < 0)
			break;
		t->width[worst] = 0;
	}
	if (table_need(t, TRUE) > width)
	{
		guint fixed = table_need(t, TRUE);
		guint flex = 0, left;
		guint n = 0;

		for (i = 0; i < t->n; i++)
			if (t->width[i] > 0 && (t->flags[i] & AI_TUI_CELL_FLEX) != 0)
			{
				flex += t->width[i];
				n++;
			}
		left = width > fixed - flex ? width - (fixed - flex) : n;
		while (n > 0)
		{
			guint share = MAX(left / n, 1);
			gboolean settled = FALSE;

			for (i = 0; i < t->n; i++)
				if (t->width[i] > 0 && (t->flags[i] & AI_TUI_CELL_FLEX) != 0 && t->width[i] <= share)
				{
					left -= MIN(left, t->width[i]);
					t->flags[i] &= ~AI_TUI_CELL_FLEX;
					n--;
					settled = TRUE;
				}
			if (settled)
				continue;
			for (i = 0; i < t->n; i++)
				if (t->width[i] > 0 && (t->flags[i] & AI_TUI_CELL_FLEX) != 0)
				{
					t->width[i] = share + (left % n > 0 && left > share * n ? 1 : 0);
					if (left > share * n)
						left--;
				}
			break;
		}
	}
}

static GHashTable *
measure_tables(AiTuiBase *b)
{
	GHashTable *tables = g_hash_table_new_full(NULL, NULL, NULL, g_free);
	GHashTableIter iter;
	gpointer value;
	guint i, c;

	for (i = 0; i < b->lines->len; i++)
	{
		Line *line = g_ptr_array_index(b->lines, i);
		Table *t;

		if (line->type != LINE_ROW)
			continue;
		t = g_hash_table_lookup(tables, GUINT_TO_POINTER(line->table));
		if (t == NULL)
		{
			t = g_new0(Table, 1);
			g_hash_table_insert(tables, GUINT_TO_POINTER(line->table), t);
		}
		t->prefix = MAX(t->prefix, GUTTER + 2 * (guint)line->indent);
		t->folds = t->folds || line->fold >= 0;
		for (c = 0; c < line->cells->len && c < MAX_COLUMNS; c++)
		{
			Cell *cell = g_ptr_array_index(line->cells, c);

			t->width[c] = MAX(t->width[c], cell->width);
			t->flags[c] |= (gint)cell->flags;
		}
		t->n = MAX(t->n, c);
	}
	g_hash_table_iter_init(&iter, tables);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Table *t = value;

		if (t->folds)
			t->prefix += 2;
		fit_table(t, b->width > t->prefix ? b->width - t->prefix : 1);
	}
	return tables;
}

static void
begin(Writer *w, AiTuiBase *b, Line *line, guint index, gboolean first)
{
	writer_line(w);
	g_array_append_val(b->places, index);
	if (first && line->selectable && index == b->cursor_index)
		writer_put(w, "\xe2\x96\x8c", -1, AI_STYLE_MARKER);
	writer_pad(w, GUTTER + 2 * (guint)line->indent);
}

static void
write_wrapped(Writer *w, AiTuiBase *b, Line *line, guint index, guint column)
{
	g_autoptr(AiRenderedText) plain = ai_rendered_text_new();
	g_autoptr(AiRenderedText) wrapped = NULL;
	const gchar *text, *next;
	gboolean first = TRUE;

	ai_rendered_text_append(plain, line->text, line->tag);
	wrapped = ai_rendered_text_wrap(plain, b->width > column + 2 ? b->width - column : 2);
	text = ai_rendered_text_get_text(wrapped);
	for (; text != NULL; text = next)
	{
		const gchar *newline = strchr(text, '\n');

		next = newline != NULL ? newline + 1 : NULL;
		if (!first)
			begin(w, b, line, index, FALSE);
		writer_pad(w, column);
		writer_put(w, text, newline != NULL ? newline - text : -1, line->tag);
		first = FALSE;
	}
}

static void
write_line(Writer *w, AiTuiBase *b, Line *line, guint index, GHashTable *tables)
{
	static const gchar *const marks[] = { "\xe2\x96\xb8 ", "\xe2\x96\xbe " };
	guint c;

	begin(w, b, line, index, TRUE);
	switch (line->type)
	{
		case LINE_HEADING:
			writer_put(w, marks[line->fold == 1], -1, AI_STYLE_MARKER);
			{
				g_autofree gchar *clean = ai_tui_clean(line->text);
				g_autofree gchar *cut = ai_tui_cut(clean, b->width > w->column ? b->width - w->column : 1, FALSE);

				writer_put(w, cut, -1, line->indent == 0 ? AI_STYLE_HEADING : AI_STYLE_SUBHEADING);
			}
			break;
		case LINE_ROW:
		{
			Table *t = g_hash_table_lookup(tables, GUINT_TO_POINTER(line->table));
			guint column;
			gboolean any = FALSE;

			if (line->fold >= 0)
				writer_put(w, marks[line->fold], -1, AI_STYLE_MARKER);
			else if (t->folds)
				writer_pad(w, w->column + 2);
			column = w->column;
			for (c = 0; c < t->n; c++)
			{
				Cell *cell = c < line->cells->len ? g_ptr_array_index(line->cells, c) : NULL;
				g_autofree gchar *cut = NULL;

				if (t->width[c] == 0)
					continue;
				if (any)
					column += GAP;
				any = TRUE;
				if (cell != NULL && cell->width > 0)
				{
					cut = ai_tui_cut(cell->text, t->width[c], (cell->flags & AI_TUI_CELL_PATH) != 0);
					writer_pad(w, column);
					if ((cell->flags & AI_TUI_CELL_RIGHT) != 0)
						writer_pad(w, column + t->width[c] - MIN(ai_style_text_width(cut), t->width[c]));
					writer_put(w, cut, -1, cell->tag);
				}
				column += t->width[c];
			}
			break;
		}
		case LINE_NOTE:
			write_wrapped(w, b, line, index, w->column);
			break;
		case LINE_FIELD:
		{
			guint column = w->column + (b->width >= 50 ? 14 : 10);

			writer_put(w, line->name, -1, AI_STYLE_DIM);
			writer_put(w, " ", 1, AI_STYLE_DEFAULT);
			write_wrapped(w, b, line, index, MAX(column, w->column));
			break;
		}
		case LINE_TEXT:
			writer_put_range(w, line->rendered, line->start, line->end, line->span);
			break;
		case LINE_BLANK:
			break;
	}
}

AiRenderedText *
ai_tui_page_render(gpointer page, guint width, guint height, guint *cursor_line)
{
	AiTuiBase *b = page;
	g_autoptr(GHashTable) tables = NULL;
	Writer w = { 0 };
	guint i;

	(void)height;
	width = MAX(width, MIN_WIDTH);
	if (width != b->width)
	{
		b->width = width;
		b->built = FALSE;
	}
	build(b);
	tables = measure_tables(b);
	g_array_set_size(b->places, 0);
	w.out = ai_rendered_text_new();
	w.run = g_string_new(NULL);
	w.width = width;
	for (i = 0; i < b->lines->len; i++)
	{
		if (i == b->cursor_index && cursor_line != NULL && line_at(b, i)->selectable)
			*cursor_line = b->places->len;
		write_line(&w, b, g_ptr_array_index(b->lines, i), i, tables);
	}
	writer_flush(&w);
	g_string_free(w.run, TRUE);
	return w.out;
}

/* ---- keys -------------------------------------------------------------- */

static void
toggle_fold(AiTuiBase *b)
{
	Line *line;
	gint i;

	build(b);
	line = line_at(b, b->cursor_index);
	if (line == NULL)
		return;
	/* On something without a fold: the nearest thing around it that has one. */
	if (line->fold < 0)
		for (i = (gint)b->cursor_index; i >= 0; i--)
		{
			Line *above = line_at(b, (guint)i);

			if (above->fold >= 0 && above->indent < line->indent)
			{
				line = above;
				break;
			}
		}
	if (line->fold < 0)
		return;
	g_hash_table_insert(b->folds, g_strdup(line->row.key), GINT_TO_POINTER(line->fold == 0));
	g_free(b->cursor);
	b->cursor = g_strdup(line->row.key);
	ai_tui_changed(b);
}

static void
toggle_all(AiTuiBase *b)
{
	gboolean any = FALSE;
	guint i;

	build(b);
	for (i = 0; i < b->lines->len; i++)
		any = any || (line_at(b, i)->type == LINE_HEADING && line_at(b, i)->fold == 1);
	for (i = 0; i < b->lines->len; i++)
		if (line_at(b, i)->type == LINE_HEADING)
			g_hash_table_insert(b->folds, g_strdup(line_at(b, i)->row.key), GINT_TO_POINTER(!any));
	ai_tui_changed(b);
}

static void
on_filter(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;

	(void)job;
	g_clear_pointer(&b->filter, g_free);
	if (*value != '\0')
		b->filter = g_strdup(value);
	ai_tui_changed(b);
}

static gboolean
step_section(AiTuiBase *b, gint direction)
{
	gint i;

	for (i = (gint)b->cursor_index + direction; i >= 0 && i < (gint)b->lines->len; i += direction)
		if (line_at(b, (guint)i)->type == LINE_HEADING)
		{
			put_cursor(b, i);
			return TRUE;
		}
	return FALSE;
}

void
ai_tui_set_error(gpointer page, const gchar *text)
{
	AiTuiBase *b = page;

	g_free(b->error);
	b->error = g_strdup(text);
	ai_tui_changed(b);
}

static gboolean
open_row(AiTuiBase *b)
{
	Line *line = line_at(b, b->cursor_index);

	if (line == NULL)
		return FALSE;
	if (line->type == LINE_HEADING || b->kind->open == NULL || line->row.kind <= 0)
	{
		if (line->fold >= 0)
			toggle_fold(b);
		return line->fold >= 0;
	}
	b->kind->open(b, &line->row);
	return TRUE;
}

static gboolean
take_key(AiTuiBase *b, const gchar *key)
{
	const AiTuiCommand *command;
	gint direction = 0;
	gint next;

	build(b);
	if (strcmp(key, "?") == 0)
	{
		/* back to where it was when the keys go away */
		if (!b->help)
		{
			g_free(b->wanted);
			b->wanted = g_steal_pointer(&b->cursor);
		}
		else
			g_clear_pointer(&b->cursor, g_free);
		b->help = !b->help;
		ai_tui_changed(b);
		return TRUE;
	}
	for (command = b->help ? NULL : b->kind->commands; command != NULL && command->keys != NULL; command++)
		if (command->run != NULL && has_key(command->keys, key))
		{
			command->run(b);
			return TRUE;
		}
	if (has_key("j|n|Down|C-n", key))
		direction = 1;
	else if (has_key("k|p|Up|C-p", key))
		direction = -1;
	if (direction != 0)
	{
		if (next_selectable(b, 0, 1) < 0)
			return FALSE;
		next = next_selectable(b, (gint)b->cursor_index + direction, direction);
		if (next >= 0)
			put_cursor(b, next);
		b->host->redraw(b->host->data);
		return TRUE;
	}
	if (has_key("<|Home|M-<", key) || has_key(">|G|End|M->", key))
	{
		gboolean first = has_key("<|Home|M-<", key);

		next = next_selectable(b, first ? 0 : (gint)b->lines->len - 1, first ? 1 : -1);
		if (next < 0)
			return FALSE;
		put_cursor(b, next);
		b->host->redraw(b->host->data);
		return TRUE;
	}
	if (has_key("M-n|}", key) || has_key("M-p|{", key))
	{
		step_section(b, has_key("M-n|}", key) ? 1 : -1);
		b->host->redraw(b->host->data);
		return TRUE;
	}
	if (strcmp(key, "TAB") == 0)
	{
		toggle_fold(b);
		return TRUE;
	}
	if (strcmp(key, "S-TAB") == 0)
	{
		toggle_all(b);
		return TRUE;
	}
	if (b->help)
		return FALSE;
	if (strcmp(key, "RET") == 0)
	{
		open_row(b);
		return TRUE;
	}
	if (strcmp(key, "/") == 0)
	{
		ai_tui_ask(b, "page-filter", "Show only lines with:", b->filter, NULL, on_filter);
		return TRUE;
	}
	if (strcmp(key, "g") == 0 || strcmp(key, "F5") == 0)
	{
		g_clear_pointer(&b->error, g_free);
		if (b->kind->load != NULL)
			b->kind->load(b);
		ai_tui_changed(b);
		return TRUE;
	}
	return FALSE;
}

/* An act may open another page in this one's place: the reference keeps it
 * until the act is over. */
gboolean
ai_tui_page_key(gpointer page, const gchar *key)
{
	gboolean taken;

	ai_tui_ref(page);
	taken = take_key(page, key);
	ai_tui_unref(page);
	return taken;
}

static gboolean
take_click(AiTuiBase *b, guint line, gboolean twice)
{
	guint index;
	Line *hit;

	if (line >= b->places->len || !b->built)
		return FALSE;
	index = g_array_index(b->places, guint, line);
	hit = line_at(b, index);
	if (hit == NULL || !hit->selectable)
		return FALSE;
	put_cursor(b, (gint)index);
	if (hit->type == LINE_HEADING)
		toggle_fold(b);
	else if (twice && !b->help)
		open_row(b);
	else
		b->host->redraw(b->host->data);
	return TRUE;
}

gboolean
ai_tui_page_click(gpointer page, guint line, guint column, gboolean twice)
{
	gboolean taken;

	(void)column;
	ai_tui_ref(page);
	taken = take_click(page, line, twice);
	ai_tui_unref(page);
	return taken;
}

/* ---- a page's life ------------------------------------------------------ */

static gboolean
on_timer(gpointer data)
{
	AiTuiBase *b = data;

	if (b->kind->tick != NULL)
	{
		/* what looks again by itself does not say "Loading" every time */
		b->quiet = TRUE;
		b->kind->tick(b);
		b->quiet = FALSE;
	}
	ai_tui_changed(b);
	return G_SOURCE_CONTINUE;
}

gpointer
ai_tui_page_new(const AiTuiPageClass *page, const AiTuiKind *kind, AiTuiHost *host, const gchar *argument)
{
	AiTuiBase *b;

	g_return_val_if_fail(kind->size >= sizeof(AiTuiBase), NULL);
	b = g_malloc0(kind->size);
	b->host = host;
	b->page = page;
	b->kind = kind;
	b->refs = 1;
	b->width = 80;
	b->cancellable = g_cancellable_new();
	b->minibuffer = g_object_ref(host->get_minibuffer(host->data));
	b->lines = g_ptr_array_new_with_free_func(line_free);
	b->places = g_array_new(FALSE, FALSE, sizeof(guint));
	b->folds = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	b->handlers = g_ptr_array_new_with_free_func(handler_free);
	b->loads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	if (argument != NULL && *argument == '\0')
		argument = NULL;
	if (kind->start != NULL)
		kind->start(b, argument);
	if (kind->load != NULL)
		kind->load(b);
	if (kind->tick_seconds > 0)
	{
		b->timer = g_timeout_source_new_seconds(kind->tick_seconds);
		g_source_set_callback(b->timer, on_timer, b, NULL);
		g_source_attach(b->timer, g_main_context_get_thread_default());
	}
	return b;
}

gpointer
ai_tui_ref(gpointer page)
{
	((AiTuiBase *)page)->refs++;
	return page;
}

void
ai_tui_unref(gpointer page)
{
	AiTuiBase *b = page;

	if (--b->refs > 0)
		return;
	g_clear_object(&b->cancellable);
	g_clear_object(&b->minibuffer);
	g_free(b->error);
	g_free(b->doing);
	g_free(b->loading);
	g_free(b->cursor);
	g_free(b->wanted);
	g_free(b->filter);
	g_ptr_array_unref(b->lines);
	g_array_unref(b->places);
	g_hash_table_unref(b->folds);
	g_hash_table_unref(b->loads);
	g_ptr_array_unref(b->handlers);
	g_free(b);
}

void
ai_tui_page_destroy(gpointer page)
{
	AiTuiBase *b = page;
	GHashTableIter iter;
	gpointer value;

	if (b == NULL || b->dead)
		return;
	b->dead = TRUE;
	if (b->timer != NULL)
	{
		g_source_destroy(b->timer);
		g_clear_pointer(&b->timer, g_source_unref);
	}
	if (b->prompt != NULL)
		ai_minibuffer_cancel(b->minibuffer);
	g_ptr_array_set_size(b->handlers, 0);
	g_cancellable_cancel(b->cancellable);
	g_hash_table_iter_init(&iter, b->loads);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_cancellable_cancel(value);
	g_ptr_array_set_size(b->lines, 0);
	if (b->kind->clear != NULL)
		b->kind->clear(b);
	b->host = NULL;
	ai_tui_unref(b);
}

gchar *
ai_tui_page_dup_title(gpointer page)
{
	AiTuiBase *b = page;
	gchar *title = b->kind->dup_title != NULL ? b->kind->dup_title(b) : NULL;
	g_autofree gchar *raw = title;

	return raw != NULL ? ai_tui_clean(raw) : g_strdup(b->page->title);
}

/* ---- saying -------------------------------------------------------------- */

void
ai_tui_say(gpointer page, const gchar *format, ...)
{
	AiTuiBase *b = page;
	g_autofree gchar *text = NULL;
	g_autofree gchar *clean = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	clean = ai_tui_clean(text);
	if (b->dead)
		ai_minibuffer_message(b->minibuffer, clean);
	else
		b->host->message(b->host->data, clean);
}

/* ---- work on other threads ------------------------------------------------ */

typedef struct
{
	AiTuiBase       *page;
	AiTuiJob         job;
	AiTuiWork        work;
	AiTuiDone        done;
	GDestroyNotify   result_free;
	gchar           *what;
	gchar           *did;
	gchar           *slot;       /* NULL: an act */
	GCancellable    *cancellable;
} Work;

static void
job_copy(AiTuiJob *to, const AiTuiJob *from)
{
	memset(to, 0, sizeof *to);
	if (from == NULL)
		return;
	*to = *from;
	if (to->object != NULL)
		g_object_ref(to->object);
	if (to->other != NULL)
		g_object_ref(to->other);
	to->text = g_strdup(from->text);
	to->text2 = g_strdup(from->text2);
	to->text3 = g_strdup(from->text3);
	to->directory = g_strdup(from->directory);
	to->list = (const gchar *const *)g_strdupv((gchar **)from->list);
}

static void
job_clear(AiTuiJob *job)
{
	g_clear_object(&job->object);
	g_clear_object(&job->other);
	g_free((gchar *)job->text);
	g_free((gchar *)job->text2);
	g_free((gchar *)job->text3);
	g_free((gchar *)job->directory);
	g_strfreev((gchar **)job->list);
}

static void
work_free(Work *work)
{
	job_clear(&work->job);
	g_free(work->what);
	g_free(work->did);
	g_free(work->slot);
	g_clear_object(&work->cancellable);
	ai_tui_unref(work->page);
	g_free(work);
}

static void
work_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Work *work = data;
	GError *error = NULL;
	gpointer result;

	(void)source;
	result = work->work(&work->job, cancellable, &error);
	if (error != NULL)
	{
		if (result != NULL && work->result_free != NULL)
			work->result_free(result);
		g_task_return_error(task, error);
	}
	else
		g_task_return_pointer(task, result, work->result_free);
}

static void
on_work(GObject *source, GAsyncResult *result, gpointer data)
{
	Work *work = data;
	AiTuiBase *b = work->page;
	g_autoptr(GError) error = NULL;
	gpointer value = g_task_propagate_pointer(G_TASK(result), &error);
	gboolean cancelled = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

	(void)source;
	if (work->slot != NULL)
	{
		if (--b->n_loading == 0)
			g_clear_pointer(&b->loading, g_free);
		if (g_hash_table_lookup(b->loads, work->slot) == work->cancellable)
			g_hash_table_remove(b->loads, work->slot);
		else
			cancelled = TRUE;      /* a newer one took its place */
	}
	else
		g_clear_pointer(&b->doing, g_free);
	if (b->dead || cancelled)
	{
		/* A page that was closed meanwhile still owes an answer about what it did. */
		if (work->slot == NULL && error != NULL && !cancelled)
			ai_tui_say(b, "%s failed: %s", work->what, error->message);
		else if (work->slot == NULL && error == NULL && (work->did == NULL || *work->did != '\0'))
			ai_tui_say(b, "%s: done", work->did != NULL ? work->did : work->what);
		if (!b->dead)
			ai_tui_changed(b);
	}
	else
	{
		b->arrived = TRUE;
		if (error != NULL)
		{
			g_autofree gchar *text = work->slot != NULL
				? g_strdup_printf("Could not load %s: %s", work->what, error->message)
				: g_strdup_printf("%s failed: %s", work->what, error->message);

			ai_tui_set_error(b, text);
		}
		else if (work->did != NULL && *work->did != '\0')
			ai_tui_say(b, "%s", work->did);
		if (work->done != NULL)
			work->done(b, &work->job, &value, error);
		ai_tui_changed(b);
	}
	if (value != NULL && work->result_free != NULL)
		work->result_free(value);
	work_free(work);
}

static void
start_work(Work *work)
{
	g_autoptr(GTask) task = g_task_new(NULL, work->cancellable, on_work, work);

	g_task_set_source_tag(task, start_work);
	g_task_set_task_data(task, work, NULL);
	g_task_run_in_thread(task, work_thread);
}

static Work *
work_new(AiTuiBase *b, const gchar *what, const AiTuiJob *job, AiTuiWork func, GDestroyNotify result_free, AiTuiDone done)
{
	Work *work = g_new0(Work, 1);

	work->page = ai_tui_ref(b);
	job_copy(&work->job, job);
	work->work = func;
	work->done = done;
	work->result_free = result_free;
	work->what = ai_tui_clean(what);
	return work;
}

void
ai_tui_load(gpointer page, const gchar *what, const AiTuiJob *job, AiTuiWork func, GDestroyNotify result_free, AiTuiDone done)
{
	AiTuiBase *b = page;
	Work *work;
	GCancellable *older;

	if (b->dead)
		return;
	work = work_new(b, what, job, func, result_free, done);
	work->slot = g_strdup_printf("%p %" G_GINT64_FORMAT, (gpointer)func, work->job.number);
	work->cancellable = g_cancellable_new();
	older = g_hash_table_lookup(b->loads, work->slot);
	if (older != NULL)
		g_cancellable_cancel(older);
	g_hash_table_insert(b->loads, g_strdup(work->slot), g_object_ref(work->cancellable));
	b->n_loading++;
	if (!b->quiet)
	{
		g_free(b->loading);
		b->loading = g_strdup(work->what);
		ai_tui_changed(b);
	}
	start_work(work);
}

gboolean
ai_tui_act(
	gpointer          page,
	const gchar      *doing,
	const gchar      *did,
	const AiTuiJob   *job,
	AiTuiWork         func,
	GDestroyNotify    result_free,
	AiTuiDone         done
){
	AiTuiBase *b = page;
	Work *work;

	if (b->dead)
		return FALSE;
	if (b->doing != NULL)
	{
		ai_tui_say(b, "Wait: %s", b->doing);
		return FALSE;
	}
	g_clear_pointer(&b->error, g_free);
	work = work_new(b, doing, job, func, result_free, done);
	work->did = g_strdup(did);
	b->doing = g_strdup(work->what);
	ai_tui_changed(b);
	start_work(work);
	return TRUE;
}

GPtrArray *
ai_tui_take_list(GList *list)
{
	GPtrArray *array = g_ptr_array_new_with_free_func(g_object_unref);
	GList *l;

	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(array, l->data);
	g_list_free(list);
	return array;
}

/* ---- asking ---------------------------------------------------------------- */

typedef struct
{
	AiTuiBase    *page;
	AiTuiJob      job;
	AiTuiAnswer   answer;
	gboolean      confirm;
	gboolean      many;
} Prompt;

static void
prompt_free(gpointer data)
{
	Prompt *prompt = data;

	if (prompt->page->prompt == prompt)
		prompt->page->prompt = NULL;
	job_clear(&prompt->job);
	ai_tui_unref(prompt->page);
	g_free(prompt);
}

static void
on_answer(const gchar *value, const AiCandidate *candidate, gpointer data)
{
	Prompt *prompt = data;
	g_autofree gchar *answer = NULL;

	if (prompt->page->prompt == prompt)
		prompt->page->prompt = NULL;
	if (value == NULL || prompt->page->dead)
		return;
	if (candidate != NULL && ai_candidate_get_value(candidate) != NULL)
		value = ai_candidate_get_value(candidate);
	if (prompt->confirm && strcmp(value, "yes") != 0)
		return;
	if (prompt->many)
	{
		GList *answers = ai_minibuffer_dup_answers(prompt->page->minibuffer);
		GString *all = g_string_new(NULL);
		GList *l;

		for (l = answers; l != NULL; l = l->next)
			g_string_append_printf(all, "%s%s", all->len > 0 ? "\n" : "", ai_candidate_get_value(l->data));
		if (answers == NULL)
			g_string_append(all, value);
		g_list_free_full(answers, (GDestroyNotify)ai_candidate_free);
		answer = g_string_free(all, FALSE);
	}
	else
		answer = g_strdup(value);
	prompt->answer(prompt->page, answer, &prompt->job);
	ai_tui_changed(prompt->page);
}

static void
open_prompt(
	AiTuiBase        *b,
	const gchar      *name,
	const gchar      *text,
	const gchar      *initial,
	GList            *candidates,
	gboolean          match,
	gboolean          confirm,
	const AiTuiJob   *job,
	AiTuiAnswer       answer
){
	Prompt *prompt = g_new0(Prompt, 1);
	g_auto(GStrv) parts = g_strsplit(text, "\n", 2);
	g_autofree gchar *question = ai_tui_clean(parts[0]);

	prompt->page = ai_tui_ref(b);
	job_copy(&prompt->job, job);
	prompt->answer = answer;
	prompt->confirm = confirm;
	ai_minibuffer_read(b->minibuffer, name, question, initial, candidates, match, on_answer, prompt, prompt_free);
	b->prompt = prompt;
	if (parts[0] != NULL && parts[1] != NULL)
	{
		g_autofree gchar *note = ai_tui_clean(parts[1]);

		ai_minibuffer_set_note(b->minibuffer, note);
	}
}

void
ai_tui_ask(gpointer page, const gchar *name, const gchar *prompt, const gchar *initial, const AiTuiJob *job, AiTuiAnswer answer)
{
	open_prompt(page, name, prompt, initial, NULL, FALSE, FALSE, job, answer);
}

void
ai_tui_choose(gpointer page, const gchar *name, const gchar *prompt, GList *candidates, const AiTuiJob *job, AiTuiAnswer answer)
{
	open_prompt(page, name, prompt, NULL, candidates, TRUE, FALSE, job, answer);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
}

void
ai_tui_choose_or_type(gpointer page, const gchar *name, const gchar *prompt, GList *candidates, const AiTuiJob *job, AiTuiAnswer answer)
{
	open_prompt(page, name, prompt, NULL, candidates, FALSE, FALSE, job, answer);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
}

void
ai_tui_choose_many(gpointer page, const gchar *name, const gchar *prompt, GList *candidates, const AiTuiJob *job, AiTuiAnswer answer)
{
	AiTuiBase *b = page;

	open_prompt(b, name, prompt, NULL, candidates, FALSE, FALSE, job, answer);
	((Prompt *)b->prompt)->many = TRUE;
	ai_minibuffer_set_multiple(b->minibuffer, TRUE);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
}

void
ai_tui_confirm(gpointer page, const gchar *question, const gchar *yes, const AiTuiJob *job, AiTuiAnswer answer)
{
	GList *list = NULL;

	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "No", NULL, "no"));
	list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PLAIN, yes, NULL, "yes"));
	open_prompt(page, NULL, question, NULL, list, TRUE, TRUE, job, answer);
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
}

#define CUT_LINE "------------------------ >8 ------------------------"

static gpointer
write_draft(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *name = g_strdup_printf("ai-tui-%s-XXXXXX", job->text2);
	g_autofree gchar *text = NULL;
	gchar *path = NULL;
	gint fd = g_file_open_tmp(name, &path, error);

	(void)cancellable;
	if (fd < 0)
		return NULL;
	g_close(fd, NULL);
	text = g_strdup_printf("%s\n\n" CUT_LINE "\n%s\nThis line and everything below it is left out.\n", job->text, job->text3);
	if (!g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_NONE, 0600, error))
	{
		g_unlink(path);
		g_clear_pointer(&path, g_free);
	}
	return path;
}

static gpointer
read_draft(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	gchar *text = NULL;
	gchar *cut;

	(void)cancellable;
	if (g_file_get_contents(job->text, &text, NULL, error))
	{
		gchar *valid = g_utf8_make_valid(text, -1);

		g_free(text);
		text = valid;
		cut = strstr(text, CUT_LINE);
		if (cut != NULL)
			*cut = '\0';
		g_strstrip(text);
	}
	g_unlink(job->text);
	return text;
}

/* What waits while the editor runs: the caller's job and where to go on. */
typedef struct
{
	AiTuiJob     job;
	AiTuiAnswer  answer;
} Waiting;

static void
waiting_free(gpointer data)
{
	Waiting *waiting = data;

	job_clear(&waiting->job);
	g_free(waiting);
}

static void
on_draft_read(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	Waiting *waiting = g_object_get_data(job->object, "waiting");

	if (error == NULL)
		waiting->answer(page, *result, &waiting->job);
}

static void
on_draft_written(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	AiTuiJob next = { 0 };

	if (error != NULL)
		return;
	ai_tui_edit_file(page, *result, 0);
	next.object = job->object;
	next.text = *result;
	ai_tui_act(page, "Reading what was written", "", &next, read_draft, g_free, on_draft_read);
}

static gpointer
carry(const AiTuiJob *job, AiTuiAnswer answer)
{
	GObject *carrier = g_object_new(G_TYPE_OBJECT, NULL);
	Waiting *waiting = g_new0(Waiting, 1);

	job_copy(&waiting->job, job);
	waiting->answer = answer;
	g_object_set_data_full(carrier, "waiting", waiting, waiting_free);
	return carrier;
}

void
ai_tui_ask_editor(gpointer page, const gchar *name, const gchar *initial, const gchar *help, const AiTuiJob *job, AiTuiAnswer answer)
{
	g_autoptr(GObject) carrier = carry(job, answer);
	AiTuiJob next = { 0 };

	next.object = carrier;
	next.text = initial != NULL ? initial : "";
	next.text2 = name;
	next.text3 = help != NULL ? help : "";
	ai_tui_act(page, "Opening the editor", "", &next, write_draft, g_free, on_draft_written);
}

typedef struct
{
	AiTuiBase  *page;
	GObject    *carrier;
	gchar      *input;
	AiTextKind  kind;
} Generating;

static void
on_generated(GObject *source, GAsyncResult *result, gpointer data)
{
	Generating *generating = data;
	AiTuiBase *b = generating->page;
	Waiting *waiting = g_object_get_data(generating->carrier, "waiting");
	g_autoptr(GError) error = NULL;
	gboolean from_model = FALSE;
	g_autofree gchar *text = ai_text_generator_generate_finish(AI_TEXT_GENERATOR(source), result, &from_model, &error);

	g_clear_pointer(&b->doing, g_free);
	if (!b->dead)
	{
		if (text == NULL)
			text = ai_text_generator_local(generating->kind, generating->input);
		if (text == NULL)
			ai_tui_set_error(b, error != NULL ? error->message : "There is nothing to write about.");
		else
		{
			if (!from_model)
				ai_tui_say(b, "%s%s", "Written from the changes alone",
				           error != NULL ? ": the model gave no answer" : ", no model is set up for texts");
			waiting->answer(b, text, &waiting->job);
		}
		ai_tui_changed(b);
	}
	ai_tui_unref(b);
	g_object_unref(generating->carrier);
	g_free(generating->input);
	g_free(generating);
}

static void
generate_with(AiTuiBase *b, AiTextGenerator *generator, const gchar *doing, AiTextKind kind, const gchar *input, GObject *carrier)
{
	Generating *generating = g_new0(Generating, 1);

	generating->page = ai_tui_ref(b);
	generating->carrier = g_object_ref(carrier);
	generating->input = g_strdup(input);
	generating->kind = kind;
	b->doing = g_strdup(doing);
	ai_text_generator_generate_async(generator, kind, input, b->cancellable, on_generated, generating);
	ai_tui_changed(b);
}

static gpointer
make_generator(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)job;
	(void)cancellable;
	return ai_text_generator_new_from_config(NULL, error);
}

static void
on_generator(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	g_autoptr(AiTextGenerator) fallback = NULL;
	AiTextGenerator *generator = *result;

	if (error != NULL)
		generator = fallback = ai_text_generator_new(NULL);
	generate_with(page, generator, job->text2, (AiTextKind)job->number, job->text, job->object);
}

void
ai_tui_generate(gpointer page, const gchar *doing, AiTextKind kind, const gchar *input, const AiTuiJob *job, AiTuiAnswer answer)
{
	AiTuiBase *b = page;
	g_autoptr(GObject) carrier = carry(job, answer);
	AiTextGenerator *shared = ai_tui_shared(b, "text-generator");
	AiTuiJob next = { 0 };

	if (b->doing != NULL)
	{
		ai_tui_say(b, "Wait: %s", b->doing);
		return;
	}
	g_clear_pointer(&b->error, g_free);
	if (shared != NULL)
	{
		generate_with(b, shared, doing, kind, input, carrier);
		return;
	}
	next.object = carrier;
	next.text = input;
	next.text2 = doing;
	next.number = kind;
	ai_tui_act(b, doing, "", &next, make_generator, g_object_unref, on_generator);
}

AiCandidate *
ai_tui_candidate(AiCandidateKind kind, const gchar *label, const gchar *detail, const gchar *value)
{
	g_autofree gchar *shown = ai_tui_clean(label);
	g_autofree gchar *more = detail != NULL ? ai_tui_clean(detail) : NULL;

	return ai_candidate_new(kind, shown, more, value);
}

/* ---- small things ------------------------------------------------------------ */

gchar *
ai_tui_count(gint64 n, const gchar *one, const gchar *many)
{
	return g_strdup_printf("%" G_GINT64_FORMAT " %s", n, n == 1 ? one : many);
}

gchar *
ai_tui_ago(gint64 then_us)
{
	gint64 seconds;

	if (then_us <= 0)
		return g_strdup("");
	seconds = (g_get_real_time() - then_us) / G_USEC_PER_SEC;
	if (seconds < 10)
		return g_strdup("just now");
	if (seconds < 60)
		return g_strdup_printf("%ds ago", (gint)seconds);
	if (seconds < 3600)
		return g_strdup_printf("%dm ago", (gint)(seconds / 60));
	if (seconds < 86400)
		return g_strdup_printf("%dh ago", (gint)(seconds / 3600));
	return g_strdup_printf("%" G_GINT64_FORMAT "d ago", seconds / 86400);
}

gchar *
ai_tui_number(gint64 n)
{
	if (n < 0)
		return g_strdup("-");
	if (n < 1000)
		return g_strdup_printf("%d", (gint)n);
	if (n < 999950)
		return g_strdup_printf("%.1fk", (gdouble)n / 1000);
	if (n < G_GINT64_CONSTANT(999950000))
		return g_strdup_printf("%.1fM", (gdouble)n / 1000000);
	return g_strdup_printf("%.1fG", (gdouble)n / 1000000000);
}

gchar *
ai_tui_money(gint64 micros)
{
	if (micros < 0)
		return g_strdup("unknown");
	if (micros > 0 && micros < 10000)
		return g_strdup_printf("$%.4f", (gdouble)micros / 1000000);
	return g_strdup_printf("$%.2f", (gdouble)micros / 1000000);
}

gchar *
ai_tui_bar(gdouble part, gdouble whole, guint cells)
{
	GString *out = g_string_new(NULL);
	gint eighths;
	gint full;

	if (whole <= 0 || part <= 0 || cells == 0)
		return g_string_free(out, FALSE);
	eighths = (gint)(CLAMP(part / whole, 0.0, 1.0) * cells * 8 + 0.5);
	/* something is never drawn as nothing */
	eighths = MAX(eighths, 1);
	for (full = eighths / 8; full > 0; full--)
		g_string_append_unichar(out, 0x2588);
	if (eighths % 8 != 0)
		g_string_append_unichar(out, (gunichar)(0x2590 - eighths % 8));
	return g_string_free(out, FALSE);
}

void
ai_tui_edit_file(gpointer page, const gchar *path, guint line)
{
	AiTuiBase *b = page;
	const gchar *editor = g_getenv("VISUAL");
	g_auto(GStrv) words = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;
	guint i;

	if (editor == NULL || *editor == '\0')
		editor = g_getenv("EDITOR");
	if (editor == NULL || *editor == '\0')
		editor = "vi";
	if (!g_shell_parse_argv(editor, NULL, &words, &error))
	{
		ai_tui_say(b, "EDITOR is not a command line: %s", error->message);
		return;
	}
	for (i = 0; words[i] != NULL; i++)
		g_ptr_array_add(argv, g_strdup(words[i]));
	name = g_path_get_basename(words[0]);
	if (line > 0 && (g_str_has_prefix(name, "code") || g_strcmp0(name, "zed") == 0 || g_strcmp0(name, "subl") == 0))
	{
		if (g_str_has_prefix(name, "code"))
			g_ptr_array_add(argv, g_strdup("-g"));
		g_ptr_array_add(argv, g_strdup_printf("%s:%u", path, line));
	}
	else
	{
		/* vi, emacs, emacsclient, nano, micro and kakoune all take this */
		if (line > 0)
			g_ptr_array_add(argv, g_strdup_printf("+%u", line));
		g_ptr_array_add(argv, g_strdup(path));
	}
	g_ptr_array_add(argv, NULL);
	if (!b->host->suspend(b->host->data, (const gchar *const *)argv->pdata, &error))
		ai_tui_say(b, "The editor did not run: %s", error != NULL ? error->message : "unknown reason");
}

static void
on_open_url(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	const gchar *argv[] = { "xdg-open", job->text, NULL };
	g_autoptr(GError) error = NULL;

	(void)value;
	if (!b->host->suspend(b->host->data, argv, &error))
		ai_tui_say(b, "It did not open: %s", error != NULL ? error->message : "unknown reason");
}

void
ai_tui_open_url(gpointer page, const gchar *url)
{
	AiTuiJob job = { 0 };
	g_autoptr(GUri) uri = url != NULL ? g_uri_parse(url, G_URI_FLAGS_NONE, NULL) : NULL;
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;

	if (uri == NULL || (strcmp(g_uri_get_scheme(uri), "https") != 0 && strcmp(g_uri_get_scheme(uri), "http") != 0)
	    || g_uri_get_host(uri) == NULL)
	{
		ai_tui_say(page, "There is no web address here");
		return;
	}
	job.text = url;
	question = g_strdup_printf("Open this address?\n%s", url);
	yes = g_strdup_printf("Yes, open %s", g_uri_get_host(uri));
	ai_tui_confirm(page, question, yes, &job, on_open_url);
}

const gchar *
ai_tui_session(gpointer page)
{
	AiTuiBase *b = page;
	AiWorkSession *work = b->host->get_work(b->host->data);

	return work != NULL ? ai_work_session_get_id(work) : NULL;
}

const gchar *
ai_tui_directory(gpointer page)
{
	AiTuiBase *b = page;
	const gchar *directory = b->host->get_directory(b->host->data);

	return directory != NULL && *directory != '\0' ? directory : ".";
}

void
ai_tui_share(AiConversation *conversation, const gchar *name, gpointer object, GDestroyNotify free_func)
{
	g_autofree gchar *key = g_strconcat("ai-tui-page ", name, NULL);

	g_object_set_data_full(G_OBJECT(conversation), key, object, free_func);
}

gpointer
ai_tui_shared(gpointer page, const gchar *name)
{
	AiTuiBase *b = page;
	AiConversation *conversation = b->host->get_conversation(b->host->data);
	g_autofree gchar *key = g_strconcat("ai-tui-page ", name, NULL);

	return conversation != NULL ? g_object_get_data(G_OBJECT(conversation), key) : NULL;
}
