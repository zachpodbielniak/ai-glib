/*
 * ai-tui-core-rows.c - A transcript as rows of a screen
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-core-rows.h"
#include "ai-tui-core-text.h"

#include <string.h>

#define KEY_IMAGES "ai-tui-images"
#define KEY_LOCAL "ai-tui-local"

struct _AiTuiRows
{
	AiTranscript *transcript;
	GPtrArray    *rows;
	guint         width;
	guint         image_rows;
	guint         dirty_from;      /* rows of blocks before this stand */
};

static void
row_free(gpointer data)
{
	AiTuiScreenRow *row = data;

	g_clear_pointer(&row->rendered, ai_rendered_text_unref);
	g_free(row->right);
	g_free(row);
}

AiTuiRows *
ai_tui_rows_new(AiTranscript *transcript)
{
	AiTuiRows *self = g_new0(AiTuiRows, 1);

	self->transcript = g_object_ref(transcript);
	self->rows = g_ptr_array_new_with_free_func(row_free);
	return self;
}

void
ai_tui_rows_free(AiTuiRows *self)
{
	if (self == NULL)
		return;
	g_ptr_array_unref(self->rows);
	g_object_unref(self->transcript);
	g_free(self);
}

void
ai_tui_rows_invalidate(AiTuiRows *self, guint from)
{
	guint keep = self->rows->len;

	self->dirty_from = MIN(self->dirty_from, from);
	/* A row borrows its block, so rows go as soon as a block may have. */
	while (keep > 0 && ((AiTuiScreenRow *)g_ptr_array_index(self->rows, keep - 1))->block_index >= self->dirty_from)
		keep--;
	g_ptr_array_set_size(self->rows, (gint)keep);
}

void
ai_tui_rows_set_image_rows(AiTuiRows *self, guint rows)
{
	if (self->image_rows == rows)
		return;
	self->image_rows = rows;
	ai_tui_rows_invalidate(self, 0);
}

static AiTuiScreenRow *
add_row(AiTuiRows *self, AiTuiRowKind kind, AiViewBlock *block, guint index)
{
	AiTuiScreenRow *row = g_new0(AiTuiScreenRow, 1);

	row->kind = kind;
	row->block = block;
	row->block_index = index;
	g_ptr_array_add(self->rows, row);
	return row;
}

/* Whether block @index is the first the agent says after a prompt. */
static gboolean
begins_answer(AiTuiRows *self, guint index)
{
	while (index > 0)
	{
		AiViewBlock *before = ai_transcript_get_block(self->transcript, --index);

		switch (ai_view_block_get_kind(before))
		{
			case AI_VIEW_BLOCK_TURN:
				return TRUE;
			case AI_VIEW_BLOCK_STATUS:
				continue;
			default:
				return FALSE;
		}
	}
	return TRUE;
}

static void
add_heading(AiTuiRows *self, AiViewBlock *block, guint index, const gchar *who, gint64 now_us)
{
	AiTuiScreenRow *row = add_row(self, AI_TUI_ROW_HEADING, block, index);

	row->text = who;
	row->right = ai_view_format_time(ai_view_block_get_created_at(block), now_us);
}

static void
add_block(AiTuiRows *self, guint index, gint64 now_us)
{
	AiViewBlock *block = ai_transcript_get_block(self->transcript, index);
	AiViewBlockKind kind = ai_view_block_get_kind(block);
	g_autoptr(AiRenderedText) rendered = ai_view_block_render(block, self->width);
	const gchar *text = ai_rendered_text_get_text(rendered);
	const gchar *line = text;
	GList *images = ai_tui_block_get_images(block);
	guint n = 0;

	if (self->rows->len > 0)
		add_row(self, AI_TUI_ROW_SPACE, block, index);
	if (kind == AI_VIEW_BLOCK_TURN)
		add_heading(self, block, index, "YOU", now_us);
	else if (kind != AI_VIEW_BLOCK_STATUS && begins_answer(self, index))
		add_heading(self, block, index, "ASSISTANT", now_us);

	for (;;)
	{
		const gchar *end = strchr(line, '\n');
		AiTuiScreenRow *row;

		/* The newline that ends the last line begins no row. */
		if (end == NULL && *line == '\0' && line != text)
			break;
		row = add_row(self, AI_TUI_ROW_TEXT, block, index);
		row->rendered = ai_rendered_text_ref(rendered);
		row->start = (guint)(line - text);
		row->len = end != NULL ? (guint)(end - line) : (guint)strlen(line);
		if (end == NULL)
			break;
		line = end + 1;
	}

	for (; images != NULL; images = images->next, n++)
	{
		guint i;

		for (i = 0; i < MAX(1, self->image_rows); i++)
		{
			AiTuiScreenRow *row = add_row(self, AI_TUI_ROW_IMAGE, block, index);

			row->image = n;
			row->image_row = i;
			if (i == 0)
				row->right = g_strdup_printf("[picture: %s]",
					ai_image_get_mime_type(ai_image_content_get_image(AI_IMAGE_CONTENT(images->data))));
		}
	}
}

void
ai_tui_rows_update(AiTuiRows *self, guint width, gint64 now_us)
{
	guint n = ai_transcript_get_n_blocks(self->transcript);
	guint i;

	if (self->width != width)
	{
		self->width = width;
		ai_tui_rows_invalidate(self, 0);
	}
	for (i = self->dirty_from; i < n; i++)
		add_block(self, i, now_us);
	self->dirty_from = n;
}

guint
ai_tui_rows_get_n(AiTuiRows *self)
{
	return self->rows->len;
}

const AiTuiScreenRow *
ai_tui_rows_get(AiTuiRows *self, guint index)
{
	return index < self->rows->len ? g_ptr_array_index(self->rows, index) : NULL;
}

gboolean
ai_tui_rows_find_block(AiTuiRows *self, guint block_index, guint *first, guint *last)
{
	guint low = 0, high = self->rows->len, i;

	while (low < high)
	{
		guint middle = low + (high - low) / 2;

		if (((AiTuiScreenRow *)g_ptr_array_index(self->rows, middle))->block_index < block_index)
			low = middle + 1;
		else
			high = middle;
	}
	if (low >= self->rows->len || ((AiTuiScreenRow *)g_ptr_array_index(self->rows, low))->block_index != block_index)
		return FALSE;
	for (i = low; i + 1 < self->rows->len &&
	     ((AiTuiScreenRow *)g_ptr_array_index(self->rows, i + 1))->block_index == block_index; i++)
		;
	/* The space above it is not it. */
	if (((AiTuiScreenRow *)g_ptr_array_index(self->rows, low))->kind == AI_TUI_ROW_SPACE && low < i)
		low++;
	*first = low;
	*last = i;
	return TRUE;
}

gchar *
ai_tui_row_dup_text(const AiTuiScreenRow *row)
{
	g_autofree gchar *raw = NULL;

	switch (row->kind)
	{
		case AI_TUI_ROW_TEXT:
			raw = g_strndup(ai_rendered_text_get_text(row->rendered) + row->start, row->len);
			return ai_tui_clean_line(raw);
		case AI_TUI_ROW_HEADING:
			return g_strdup(row->text);
		case AI_TUI_ROW_IMAGE:
			return ai_tui_clean_line(row->right);
		case AI_TUI_ROW_SPACE:
		default:
			return g_strdup("");
	}
}

gboolean
ai_tui_row_find(const AiTuiScreenRow *row, const gchar *needle, guint from, guint *start, guint *len)
{
	const gchar *text, *p, *end;
	gboolean exact = FALSE;
	const gchar *q;

	if (row->kind != AI_TUI_ROW_TEXT || needle == NULL || *needle == '\0')
		return FALSE;
	for (q = needle; *q != '\0'; q = g_utf8_next_char(q))
		if (g_unichar_isupper(g_utf8_get_char(q)))
			exact = TRUE;
	text = ai_rendered_text_get_text(row->rendered);
	end = text + row->start + row->len;
	for (p = text + MAX(from, row->start); p < end; p = g_utf8_next_char(p))
	{
		const gchar *a = p;

		for (q = needle; *q != '\0' && a < end; q = g_utf8_next_char(q), a = g_utf8_next_char(a))
		{
			gunichar x = g_utf8_get_char(a), y = g_utf8_get_char(q);

			if (x != y && (exact || g_unichar_tolower(x) != g_unichar_tolower(y)))
				break;
		}
		if (*q == '\0')
		{
			*start = (guint)(p - text);
			*len = (guint)(a - p);
			return TRUE;
		}
	}
	return FALSE;
}

static void
images_free(gpointer data)
{
	g_list_free_full(data, g_object_unref);
}

void
ai_tui_block_set_images(AiViewBlock *block, GList *images)
{
	GList *copy = g_list_copy_deep(images, (GCopyFunc)(void (*)(void))g_object_ref, NULL);

	g_object_set_data_full(G_OBJECT(block), KEY_IMAGES, copy, images_free);
}

GList *
ai_tui_block_get_images(AiViewBlock *block)
{
	return g_object_get_data(G_OBJECT(block), KEY_IMAGES);
}

void
ai_tui_block_set_local(AiViewBlock *block)
{
	g_object_set_data(G_OBJECT(block), KEY_LOCAL, GINT_TO_POINTER(TRUE));
}

gboolean
ai_tui_block_get_local(AiViewBlock *block)
{
	return g_object_get_data(G_OBJECT(block), KEY_LOCAL) != NULL;
}
