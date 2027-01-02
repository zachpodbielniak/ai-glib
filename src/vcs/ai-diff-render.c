/*
 * ai-diff-render.c - One way to draw a diff, for every frontend
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Text and spans as the view layer has them, plus what a diff needs more:
 * which line of which file each row is, and which bytes of a changed line
 * are the change. File contents are not trusted: a control character is
 * drawn as a picture of itself, so a file cannot drive the terminal.
 */

#include "vcs/ai-diff-render.h"
#include "vcs/ai-vcs-private.h"

#include <string.h>

#define TAB_WIDTH (4)
#define DEFAULT_SPLIT_WIDTH (160)
#define MIN_TEXT_WIDTH (8)

typedef struct
{
	AiDiffRowKind  kind;
	guint          start;
	guint          length;
	guint          file;
	gint           old_line;
	gint           new_line;
} Row;

typedef struct
{
	guint           start;
	guint           length;
	AiDiffLineKind  kind;
} Emphasis;

struct _AiDiffRendering
{
	GObject          parent_instance;
	AiRenderedText  *text;
	GArray          *rows;
	GArray          *emphasis;
};
/**
 * AiDiffRendering:
 *
 * A diff as text and styled spans, with what each row stands for.
 */
G_DEFINE_TYPE(AiDiffRendering, ai_diff_rendering, G_TYPE_OBJECT)

static void
ai_diff_rendering_finalize(GObject *object)
{
	AiDiffRendering *self = AI_DIFF_RENDERING(object);

	ai_rendered_text_unref(self->text);
	g_array_unref(self->rows);
	g_array_unref(self->emphasis);
	G_OBJECT_CLASS(ai_diff_rendering_parent_class)->finalize(object);
}

static void
ai_diff_rendering_class_init(AiDiffRenderingClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_diff_rendering_finalize;
}

static void
ai_diff_rendering_init(AiDiffRendering *self)
{
	self->text = ai_rendered_text_new();
	self->rows = g_array_new(FALSE, FALSE, sizeof(Row));
	self->emphasis = g_array_new(FALSE, FALSE, sizeof(Emphasis));
}

/* ---- one line of text as screen cells ------------------------------------ */

/* A stretch of a line that fits one row. */
typedef struct
{
	GString  *text;
	GArray   *emphasis;   /* Emphasis, relative to text */
	guint     columns;
} Fragment;

static void
fragment_free(gpointer data)
{
	Fragment *fragment = data;

	g_string_free(fragment->text, TRUE);
	g_array_unref(fragment->emphasis);
	g_free(fragment);
}

static Fragment *
fragment_new(void)
{
	Fragment *fragment = g_new0(Fragment, 1);

	fragment->text = g_string_new(NULL);
	fragment->emphasis = g_array_new(FALSE, FALSE, sizeof(Emphasis));
	return fragment;
}

static void
fragment_emphasize(Fragment *fragment, guint start, guint length, AiDiffLineKind kind)
{
	Emphasis *last = fragment->emphasis->len > 0
		? &g_array_index(fragment->emphasis, Emphasis, fragment->emphasis->len - 1) : NULL;
	Emphasis item;

	if (last != NULL && last->start + last->length == start)
	{
		last->length += length;
		return;
	}
	item.start = start;
	item.length = length;
	item.kind = kind;
	g_array_append_val(fragment->emphasis, item);
}

/*
 * Breaks a line into rows of at most @width columns (0 is one row), with
 * tabs expanded and control characters made visible. The ranges the diff
 * emphasises are carried over.
 */
static GPtrArray *
layout_line(AiDiffFile *file, guint index, guint width)
{
	GPtrArray *fragments = g_ptr_array_new_with_free_func(fragment_free);
	Fragment *current = fragment_new();
	AiDiffLineKind kind = AI_DIFF_LINE_CONTEXT;
	const gchar *text = "";
	const gchar *p;
	gboolean no_newline = FALSE;
	guint range = 0, range_start = 0, range_length = 0, column = 0;
	gboolean ranged;

	g_ptr_array_add(fragments, current);
	ai_diff_file_get_line(file, index, &kind, NULL, NULL, &text, &no_newline);
	ranged = ai_diff_file_get_emphasis(file, index, range, &range_start, &range_length);
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		guint at = (guint)(p - text), before, columns, k;
		gchar shown[16];
		gint bytes;

		if (c == '\t')
		{
			columns = TAB_WIDTH - column % TAB_WIDTH;
			for (k = 0; k < columns; k++)
				shown[k] = ' ';
			bytes = (gint)columns;
		}
		else if (c == '\r' && p[1] == '\0' && kind == AI_DIFF_LINE_CONTEXT)
			continue; /* both sides have it, so it says nothing */
		else if (c < 32 || c == 127)
		{
			/* U+2400 and on are pictures of the control characters. */
			bytes = g_unichar_to_utf8(c == 127 ? 0x2421 : 0x2400 + c, shown);
			columns = 1;
		}
		else if ((c >= 0x80 && c < 0xa0) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069) ||
		         c == 0x200e || c == 0x200f || c == 0x061c)
		{
			/* C1 controls, and the marks that reorder text on screen. */
			bytes = g_unichar_to_utf8(0xfffd, shown);
			columns = 1;
		}
		else
		{
			bytes = g_unichar_to_utf8(c, shown);
			columns = g_unichar_iszerowidth(c) ? 0 : g_unichar_iswide(c) ? 2 : 1;
		}
		if (width != 0 && current->columns > 0 && current->columns + columns > width)
		{
			current = fragment_new();
			g_ptr_array_add(fragments, current);
		}
		before = (guint)current->text->len;
		g_string_append_len(current->text, shown, bytes);
		current->columns += columns;
		column += columns;
		while (ranged && at >= range_start + range_length)
			ranged = ai_diff_file_get_emphasis(file, index, ++range, &range_start, &range_length);
		if (ranged && at >= range_start)
			fragment_emphasize(current, before, (guint)bytes, kind);
	}
	if (no_newline && kind != AI_DIFF_LINE_CONTEXT)
	{
		/* Two lines that read the same have to show why they differ. */
		static const gchar mark[] = " (no newline)";

		if (width == 0 || current->columns + sizeof mark - 1 <= width)
		{
			g_string_append(current->text, mark);
			current->columns += sizeof mark - 1;
		}
	}
	return fragments;
}

/* ---- rows ------------------------------------------------------------------ */

static guint
begin_row(AiDiffRendering *self, AiDiffRowKind kind, guint file, gint old_line, gint new_line)
{
	Row row;

	row.kind = kind;
	row.start = ai_rendered_text_get_length(self->text);
	row.length = 0;
	row.file = file;
	row.old_line = old_line;
	row.new_line = new_line;
	g_array_append_val(self->rows, row);
	return self->rows->len - 1;
}

static void
end_row(AiDiffRendering *self, guint index)
{
	Row *row = &g_array_index(self->rows, Row, index);

	row->length = ai_rendered_text_get_length(self->text) - row->start;
	ai_rendered_text_append(self->text, "\n", AI_STYLE_DEFAULT);
}

static void
append_piece(AiDiffRendering *self, const Fragment *fragment, guint start, guint end, AiStyleTag tag)
{
	g_autofree gchar *piece = g_strndup(fragment->text->str + start, end - start);

	if (end > start)
		ai_rendered_text_append(self->text, piece, tag);
}

/* The changed words have a tag of their own, and are in the list as well:
 * a frontend that can draw behind text needs no spans for that. */
static void
append_fragment(AiDiffRendering *self, const Fragment *fragment, AiStyleTag tag)
{
	guint base = ai_rendered_text_get_length(self->text);
	guint i, at = 0;

	for (i = 0; i <= fragment->emphasis->len; i++)
	{
		Emphasis item;

		if (i == fragment->emphasis->len)
		{
			append_piece(self, fragment, at, (guint)fragment->text->len, tag);
			break;
		}
		item = g_array_index(fragment->emphasis, Emphasis, i);
		append_piece(self, fragment, at, item.start, tag);
		at = item.start + item.length;
		append_piece(self, fragment, item.start, at,
		             item.kind == AI_DIFF_LINE_ADDED ? AI_STYLE_ADDED_WORD : AI_STYLE_REMOVED_WORD);
		item.start += base;
		g_array_append_val(self->emphasis, item);
	}
}

static void
pad(AiDiffRendering *self, guint columns)
{
	g_autofree gchar *blanks = g_strnfill(columns, ' ');

	if (columns > 0)
		ai_rendered_text_append(self->text, blanks, AI_STYLE_DEFAULT);
}

static guint
digits(guint number)
{
	guint count = 1;

	while (number >= 10)
	{
		number /= 10;
		count++;
	}
	return count;
}

static AiStyleTag
kind_tag(AiDiffLineKind kind)
{
	return kind == AI_DIFF_LINE_ADDED ? AI_STYLE_ADDED :
		kind == AI_DIFF_LINE_REMOVED ? AI_STYLE_REMOVED : AI_STYLE_DEFAULT;
}

static const gchar *
kind_sign(AiDiffLineKind kind)
{
	return kind == AI_DIFF_LINE_ADDED ? "+" : kind == AI_DIFF_LINE_REMOVED ? "-" : " ";
}

static void
append_number(AiDiffRendering *self, guint number, guint width)
{
	if (number != 0)
		ai_rendered_text_append_printf(self->text, AI_STYLE_DIM, "%*u ", (gint)width, number);
	else
		pad(self, width + 1);
}

static void
render_unified_line(AiDiffRendering *self, AiDiffFile *file, guint file_index, guint line, guint gutter, guint width)
{
	AiDiffLineKind kind;
	guint old_number, new_number, i;
	guint taken = 2 * (gutter + 1) + 2;
	g_autoptr(GPtrArray) fragments = NULL;

	ai_diff_file_get_line(file, line, &kind, &old_number, &new_number, NULL, NULL);
	fragments = layout_line(file, line, width == 0 ? 0 : MAX(width > taken ? width - taken : 0, MIN_TEXT_WIDTH));
	for (i = 0; i < fragments->len; i++)
	{
		guint row = begin_row(self, AI_DIFF_ROW_LINE, file_index,
		                      kind != AI_DIFF_LINE_ADDED ? (gint)line : -1,
		                      kind != AI_DIFF_LINE_REMOVED ? (gint)line : -1);

		append_number(self, i == 0 ? old_number : 0, gutter);
		append_number(self, i == 0 ? new_number : 0, gutter);
		ai_rendered_text_append(self->text, kind_sign(kind), kind_tag(kind));
		ai_rendered_text_append(self->text, " ", kind_tag(kind));
		append_fragment(self, g_ptr_array_index(fragments, i), kind_tag(kind));
		end_row(self, row);
	}
}

/* One side of a split row: number, sign, text, and blanks to the middle. */
static void
render_half(AiDiffRendering *self, AiDiffFile *file, gint line, GPtrArray *fragments, guint index, gboolean old_side,
            guint gutter, guint width, gboolean fill)
{
	AiDiffLineKind kind = AI_DIFF_LINE_CONTEXT;
	guint old_number = 0, new_number = 0;
	const Fragment *fragment = fragments != NULL && index < fragments->len ? g_ptr_array_index(fragments, index) : NULL;

	if (fragment == NULL)
	{
		if (fill)
			pad(self, gutter + 3 + width);
		return;
	}
	ai_diff_file_get_line(file, (guint)line, &kind, &old_number, &new_number, NULL, NULL);
	append_number(self, index == 0 ? (old_side ? old_number : new_number) : 0, gutter);
	ai_rendered_text_append(self->text, kind_sign(kind), kind_tag(kind));
	ai_rendered_text_append(self->text, " ", kind_tag(kind));
	append_fragment(self, fragment, kind_tag(kind));
	if (fill && fragment->columns < width)
		pad(self, width - fragment->columns);
}

static void
render_split_pair(AiDiffRendering *self, AiDiffFile *file, guint file_index, gint old_line, gint new_line,
                  guint gutter, guint half)
{
	g_autoptr(GPtrArray) left = old_line >= 0 ? layout_line(file, (guint)old_line, half) : NULL;
	g_autoptr(GPtrArray) right = new_line >= 0 ? layout_line(file, (guint)new_line, half) : NULL;
	guint count = MAX(left != NULL ? left->len : 0, right != NULL ? right->len : 0);
	guint i;

	for (i = 0; i < count; i++)
	{
		guint row = begin_row(self, AI_DIFF_ROW_LINE, file_index, old_line, new_line);

		render_half(self, file, old_line, left, i, TRUE, gutter, half, TRUE);
		ai_rendered_text_append(self->text, "\xe2\x94\x82 ", AI_STYLE_DIM);
		render_half(self, file, new_line, right, i, FALSE, gutter, half, FALSE);
		end_row(self, row);
	}
}

static void
render_hunk_split(AiDiffRendering *self, AiDiffFile *file, guint file_index, guint first, guint count, guint gutter,
                  guint half)
{
	guint i = first, end = first + count;

	while (i < end)
	{
		AiDiffLineKind kind;
		guint removed = i, added, last;

		ai_diff_file_get_line(file, i, &kind, NULL, NULL, NULL, NULL);
		if (kind == AI_DIFF_LINE_CONTEXT)
		{
			render_split_pair(self, file, file_index, (gint)i, (gint)i, gutter, half);
			i++;
			continue;
		}
		while (i < end && ai_diff_file_get_line(file, i, &kind, NULL, NULL, NULL, NULL) && kind == AI_DIFF_LINE_REMOVED)
			i++;
		added = i;
		while (i < end && ai_diff_file_get_line(file, i, &kind, NULL, NULL, NULL, NULL) && kind == AI_DIFF_LINE_ADDED)
			i++;
		last = i;
		for (i = 0; removed + i < added || added + i < last; i++)
			render_split_pair(self, file, file_index, removed + i < added ? (gint)(removed + i) : -1,
			                  added + i < last ? (gint)(added + i) : -1, gutter, half);
		i = last;
	}
}

static const gchar *
status_word(AiDiffFile *file)
{
	switch (ai_diff_file_get_status(file))
	{
		case AI_DIFF_ADDED: return "Added";
		case AI_DIFF_DELETED: return "Deleted";
		case AI_DIFF_RENAMED: return "Renamed";
		case AI_DIFF_COPIED: return "Copied";
		case AI_DIFF_TYPE_CHANGED: return "Changed type";
		case AI_DIFF_MODIFIED:
		default: return "Modified";
	}
}

static void
render_note(AiDiffRendering *self, guint file_index, const gchar *note)
{
	guint row = begin_row(self, AI_DIFF_ROW_NOTE, file_index, -1, -1);

	ai_rendered_text_append(self->text, note, AI_STYLE_DIM);
	end_row(self, row);
}

static void
render_one(AiDiffRendering *self, AiDiffFile *file, guint file_index, AiDiffLayout layout, guint width)
{
	g_autofree gchar *path = ai_diff_file_dup_display_path(file);
	guint old_mode = ai_diff_file_get_old_mode(file), new_mode = ai_diff_file_get_new_mode(file);
	guint i, gutter = 1;
	guint row = begin_row(self, AI_DIFF_ROW_FILE, file_index, -1, -1);

	ai_rendered_text_append(self->text, status_word(file), AI_STYLE_TOOL_NAME);
	ai_rendered_text_append(self->text, " ", AI_STYLE_DEFAULT);
	ai_rendered_text_append(self->text, path, AI_STYLE_TOOL_TARGET);
	if (!ai_diff_file_get_is_binary(file))
	{
		ai_rendered_text_append(self->text, "  ", AI_STYLE_DEFAULT);
		ai_rendered_text_append_printf(self->text, AI_STYLE_ADDED, "+%u", ai_diff_file_get_additions(file));
		ai_rendered_text_append_printf(self->text, AI_STYLE_REMOVED, "-%u", ai_diff_file_get_deletions(file));
	}
	if (old_mode != 0 && new_mode != 0 && old_mode != new_mode)
		ai_rendered_text_append_printf(self->text, AI_STYLE_DIM, "  mode %o -> %o", old_mode, new_mode);
	end_row(self, row);

	if (ai_diff_file_get_is_binary(file))
	{
		render_note(self, file_index, "Binary file");
		return;
	}
	if (!ai_diff_file_get_is_loaded(file))
	{
		render_note(self, file_index, "Not loaded");
		return;
	}
	for (i = 0; i < ai_diff_file_get_n_lines(file); i++)
	{
		guint old_number, new_number;

		ai_diff_file_get_line(file, i, NULL, &old_number, &new_number, NULL, NULL);
		gutter = MAX(gutter, digits(MAX(old_number, new_number)));
	}
	for (i = 0; i < ai_diff_file_get_n_hunks(file); i++)
	{
		guint old_start, old_count, new_start, new_count, first, count, k;
		const gchar *section;
		g_autofree gchar *shown = NULL;

		ai_diff_file_get_hunk(file, i, &old_start, &old_count, &new_start, &new_count, &first, &count, &section);
		shown = ai_vcs_display_path(section);
		row = begin_row(self, AI_DIFF_ROW_HUNK, file_index, (gint)first, (gint)first);
		ai_rendered_text_append_printf(self->text, AI_STYLE_STATUS, "@@ -%u,%u +%u,%u @@%s%s", old_start, old_count,
		                               new_start, new_count, *shown != '\0' ? " " : "", shown);
		end_row(self, row);
		if (layout == AI_DIFF_LAYOUT_SPLIT)
		{
			/* number, sign and blank on both sides, and the line between. */
			guint all = width != 0 ? width : DEFAULT_SPLIT_WIDTH;
			guint taken = 2 * (gutter + 3) + 2;

			render_hunk_split(self, file, file_index, first, count, gutter,
			                  MAX(all > taken ? (all - taken) / 2 : 0, MIN_TEXT_WIDTH));
		}
		else
			for (k = first; k < first + count; k++)
				render_unified_line(self, file, file_index, k, gutter, width);
	}
	if (ai_diff_file_get_note(file) != NULL)
		render_note(self, file_index, ai_diff_file_get_note(file));
}

/**
 * ai_diff_render_file:
 * @file: a file, loaded or not
 * @layout: how to lay it out
 * @width: the columns there are, or 0 not to wrap; a split layout needs a
 *   width and takes 160 then
 *
 * Draws one file: its name, its hunks, its lines with their numbers. The
 * same text and the same spans for a terminal, a window and Emacs.
 *
 * Returns: (transfer full): the rendering, whose file index is always 0
 */
AiDiffRendering *
ai_diff_render_file(AiDiffFile *file, AiDiffLayout layout, guint width)
{
	AiDiffRendering *self;

	g_return_val_if_fail(AI_IS_DIFF_FILE(file), NULL);
	self = g_object_new(AI_TYPE_DIFF_RENDERING, NULL);
	render_one(self, file, 0, layout, width);
	return self;
}

/**
 * ai_diff_render:
 * @diff: a diff
 * @layout: how to lay it out
 * @width: the columns there are, or 0 not to wrap
 *
 * Draws every file one under another. A file that is not loaded is its
 * name and a note; load it and draw again.
 *
 * Returns: (transfer full): the rendering
 */
AiDiffRendering *
ai_diff_render(AiDiff *diff, AiDiffLayout layout, guint width)
{
	AiDiffRendering *self;
	guint i;

	g_return_val_if_fail(AI_IS_DIFF(diff), NULL);
	self = g_object_new(AI_TYPE_DIFF_RENDERING, NULL);
	for (i = 0; i < ai_diff_get_n_files(diff); i++)
		render_one(self, ai_diff_get_file(diff, i), i, layout, width);
	if (ai_diff_get_is_truncated(diff))
		render_note(self, 0, "More files changed than are listed");
	return self;
}

/**
 * ai_diff_rendering_get_text:
 * @self: a rendering
 *
 * Returns: (transfer none): its text and spans
 */
AiRenderedText *
ai_diff_rendering_get_text(AiDiffRendering *self)
{
	g_return_val_if_fail(AI_IS_DIFF_RENDERING(self), NULL);
	return self->text;
}

/**
 * ai_diff_rendering_get_n_rows:
 * @self: a rendering
 *
 * Returns: how many rows it has
 */
guint
ai_diff_rendering_get_n_rows(AiDiffRendering *self)
{
	g_return_val_if_fail(AI_IS_DIFF_RENDERING(self), 0);
	return self->rows->len;
}

/**
 * ai_diff_rendering_get_row:
 * @self: a rendering
 * @row: which one
 * @kind: (out) (optional): what it is
 * @start: (out) (optional): its first byte in the text
 * @length: (out) (optional): its length in bytes, without the newline
 * @file: (out) (optional): index of its file in the diff
 * @old_line: (out) (optional): for ai_diff_file_get_line(), the line shown
 *   on the old side, or -1
 * @new_line: (out) (optional): the same for the new side
 *
 * For a click, a cursor and a comment: what is at this row.
 *
 * Returns: %FALSE when @row is out of range
 */
gboolean
ai_diff_rendering_get_row(
	AiDiffRendering  *self,
	guint             row,
	AiDiffRowKind    *kind,
	guint            *start,
	guint            *length,
	guint            *file,
	gint             *old_line,
	gint             *new_line
){
	const Row *item;

	g_return_val_if_fail(AI_IS_DIFF_RENDERING(self), FALSE);
	if (row >= self->rows->len)
		return FALSE;
	item = &g_array_index(self->rows, Row, row);
	if (kind != NULL)
		*kind = item->kind;
	if (start != NULL)
		*start = item->start;
	if (length != NULL)
		*length = item->length;
	if (file != NULL)
		*file = item->file;
	if (old_line != NULL)
		*old_line = item->old_line;
	if (new_line != NULL)
		*new_line = item->new_line;
	return TRUE;
}

/**
 * ai_diff_rendering_find_row:
 * @self: a rendering
 * @file: index of a file in the diff
 * @kind: what to look for
 * @line: for %AI_DIFF_ROW_LINE and %AI_DIFF_ROW_HUNK, a line index; -1 for any
 *
 * Returns: the first such row, or -1
 */
gint
ai_diff_rendering_find_row(AiDiffRendering *self, guint file, AiDiffRowKind kind, gint line)
{
	guint i;

	g_return_val_if_fail(AI_IS_DIFF_RENDERING(self), -1);
	for (i = 0; i < self->rows->len; i++)
	{
		const Row *row = &g_array_index(self->rows, Row, i);

		if (row->file == file && row->kind == kind && (line < 0 || row->old_line == line || row->new_line == line))
			return (gint)i;
	}
	return -1;
}

/**
 * ai_diff_rendering_get_row_at:
 * @self: a rendering
 * @offset: a byte in the text
 *
 * Returns: the row that holds it, or -1
 */
gint
ai_diff_rendering_get_row_at(AiDiffRendering *self, guint offset)
{
	guint low = 0, high;

	g_return_val_if_fail(AI_IS_DIFF_RENDERING(self), -1);
	high = self->rows->len;
	while (low < high)
	{
		guint middle = low + (high - low) / 2;
		const Row *row = &g_array_index(self->rows, Row, middle);

		if (offset < row->start)
			high = middle;
		else if (offset > row->start + row->length)
			low = middle + 1;
		else
			return (gint)middle;
	}
	return -1;
}

/**
 * ai_diff_rendering_get_n_emphasis:
 * @self: a rendering
 *
 * Returns: how many stretches of changed lines are themselves the change
 */
guint
ai_diff_rendering_get_n_emphasis(AiDiffRendering *self)
{
	g_return_val_if_fail(AI_IS_DIFF_RENDERING(self), 0);
	return self->emphasis->len;
}

/**
 * ai_diff_rendering_get_emphasis:
 * @self: a rendering
 * @index_: which one
 * @start: (out) (optional): its first byte in the text
 * @length: (out) (optional): its length in bytes
 * @kind: (out) (optional): whether it was added or removed
 *
 * To draw stronger than the rest of its line -- bold, reversed, a darker
 * background -- over the span that is already there. In text order.
 *
 * Returns: %FALSE when @index_ is out of range
 */
gboolean
ai_diff_rendering_get_emphasis(AiDiffRendering *self, guint index_, guint *start, guint *length, AiDiffLineKind *kind)
{
	const Emphasis *item;

	g_return_val_if_fail(AI_IS_DIFF_RENDERING(self), FALSE);
	if (index_ >= self->emphasis->len)
		return FALSE;
	item = &g_array_index(self->emphasis, Emphasis, index_);
	if (start != NULL)
		*start = item->start;
	if (length != NULL)
		*length = item->length;
	if (kind != NULL)
		*kind = item->kind;
	return TRUE;
}
