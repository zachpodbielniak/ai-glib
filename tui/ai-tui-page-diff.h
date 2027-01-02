/*
 * ai-tui-page-diff.h - A file's diff inside any page
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-tui-page-util.h"

G_BEGIN_DECLS

typedef enum
{
	AI_TUI_LAYOUT_AUTO,      /* side by side from 120 columns on */
	AI_TUI_LAYOUT_UNIFIED,
	AI_TUI_LAYOUT_SPLIT
} AiTuiLayout;

/* Drawn for this page's width now; kept with the file until that changes. */
AiDiffRendering *
ai_tui_diff_rendering(gpointer page, AiDiffFile *file, AiTuiLayout layout);

/* The file's lines without its own heading, as rows of @kind whose item is
 * the file and whose number is the rendering's row. */
void
ai_tui_diff_lines(gpointer page, AiDiffFile *file, AiTuiLayout layout, const gchar *key, gint kind);

/* "+12 -3" as two cells, or "binary". */
void
ai_tui_diff_counts(gpointer page, AiDiffFile *file);

/* One letter and its style: M, A, D, R, C, T. */
const gchar *
ai_tui_diff_letter(AiDiffFile *file, AiStyleTag *tag);

/* A whole diff as foldable files, for pages that only show one. Files are
 * loaded already or by ai_diff_load_all(). */
void
ai_tui_diff_files(gpointer page, AiDiff *diff, AiTuiLayout layout, const gchar *key, gint file_kind, gint line_kind);

/*
 * Posts a review of the pull request as it was @shown, which is the object
 * that was on screen and not one fetched for this; blocks. New commits since
 * then are %G_IO_ERROR_WRONG_ETAG and nothing is posted.
 */
gboolean
ai_tui_post_review(
	const gchar         *directory,
	AiForgeRequest      *shown,
	AiForgeReviewEvent   event,
	AiReview            *review,
	GCancellable        *cancellable,
	GError             **error
);

G_END_DECLS
