/*
 * ai-diff-render.h - One way to draw a diff, for every frontend
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include "vcs/ai-diff.h"
#include "view/ai-style.h"

G_BEGIN_DECLS

/**
 * AiDiffLayout:
 * @AI_DIFF_LAYOUT_UNIFIED: removed lines above added ones
 * @AI_DIFF_LAYOUT_SPLIT: the old file on the left, the new one on the right
 *
 * How a diff is laid out.
 */
typedef enum
{
	AI_DIFF_LAYOUT_UNIFIED = 0,
	AI_DIFF_LAYOUT_SPLIT
} AiDiffLayout;

/**
 * AiDiffRowKind:
 * @AI_DIFF_ROW_FILE: names a file
 * @AI_DIFF_ROW_HUNK: starts a hunk
 * @AI_DIFF_ROW_LINE: a line, or the continuation of a wrapped one
 * @AI_DIFF_ROW_NOTE: says what is not shown
 *
 * What a row of a rendering is.
 */
typedef enum
{
	AI_DIFF_ROW_FILE = 0,
	AI_DIFF_ROW_HUNK,
	AI_DIFF_ROW_LINE,
	AI_DIFF_ROW_NOTE
} AiDiffRowKind;

#define AI_TYPE_DIFF_RENDERING (ai_diff_rendering_get_type())
G_DECLARE_FINAL_TYPE(AiDiffRendering, ai_diff_rendering, AI, DIFF_RENDERING, GObject)

AiDiffRendering *ai_diff_render(AiDiff *diff, AiDiffLayout layout, guint width);
AiDiffRendering *ai_diff_render_file(AiDiffFile *file, AiDiffLayout layout, guint width);

AiRenderedText  *ai_diff_rendering_get_text(AiDiffRendering *self);
guint            ai_diff_rendering_get_n_rows(AiDiffRendering *self);
gboolean         ai_diff_rendering_get_row(AiDiffRendering *self, guint row, AiDiffRowKind *kind, guint *start,
                                           guint *length, guint *file, gint *old_line, gint *new_line);
gint             ai_diff_rendering_find_row(AiDiffRendering *self, guint file, AiDiffRowKind kind, gint line);
gint             ai_diff_rendering_get_row_at(AiDiffRendering *self, guint offset);
guint            ai_diff_rendering_get_n_emphasis(AiDiffRendering *self);
gboolean         ai_diff_rendering_get_emphasis(AiDiffRendering *self, guint index_, guint *start, guint *length,
                                                AiDiffLineKind *kind);

G_END_DECLS
