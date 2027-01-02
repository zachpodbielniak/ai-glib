/*
 * ai-tui-core-rows.h - A transcript as rows of a screen
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Toolkit-free.  Each block is rendered by the library and cut at its
 * newlines; every row points back at its block, so selection, a click and
 * a search need no geometry of their own.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

typedef enum
{
	AI_TUI_ROW_TEXT,
	AI_TUI_ROW_SPACE,        /* between two blocks */
	AI_TUI_ROW_HEADING,      /* who speaks, and when */
	AI_TUI_ROW_IMAGE         /* one of the rows a picture covers */
} AiTuiRowKind;

/*
 * @block: borrowed from the transcript
 * @start, @len: bytes of @rendered
 * @text, @right: a heading's words, and its time at the right edge
 * @image, @image_row: which of the block's pictures, and its how manieth row
 */
typedef struct
{
	AiTuiRowKind    kind;
	AiViewBlock    *block;
	guint           block_index;
	AiRenderedText *rendered;
	guint           start;
	guint           len;
	const gchar    *text;
	gchar          *right;
	guint           image;
	guint           image_row;
} AiTuiScreenRow;

typedef struct _AiTuiRows AiTuiRows;

AiTuiRows *
ai_tui_rows_new(AiTranscript *transcript);

void
ai_tui_rows_free(AiTuiRows *self);

/* Block @from and everything after it must be laid out again. */
void
ai_tui_rows_invalidate(AiTuiRows *self, guint from);

/* Pictures take @rows rows each; 0 says what they are in one line. */
void
ai_tui_rows_set_image_rows(AiTuiRows *self, guint rows);

/* Lays out what has changed, for @width columns. */
void
ai_tui_rows_update(AiTuiRows *self, guint width, gint64 now_us);

guint
ai_tui_rows_get_n(AiTuiRows *self);

const AiTuiScreenRow *
ai_tui_rows_get(AiTuiRows *self, guint index);

/* The first and last row of a block, its heading included. */
gboolean
ai_tui_rows_find_block(AiTuiRows *self, guint block_index, guint *first, guint *last);

/* (transfer full): what a row says, clean. */
gchar *
ai_tui_row_dup_text(const AiTuiScreenRow *row);

/* Where @needle is in @row, from byte @from on, without regard to case
 * unless it has a capital.  Offsets are into @rendered. */
gboolean
ai_tui_row_find(const AiTuiScreenRow *row, const gchar *needle, guint from, guint *start, guint *len);

/* The pictures that belong to a block: a GList of AiImageContent. */
void
ai_tui_block_set_images(AiViewBlock *block, GList *images);

GList *
ai_tui_block_get_images(AiViewBlock *block);

/* A line of this program's own (/help), which is not part of the thread. */
void
ai_tui_block_set_local(AiViewBlock *block);

gboolean
ai_tui_block_get_local(AiViewBlock *block);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiTuiRows, ai_tui_rows_free)

G_END_DECLS
