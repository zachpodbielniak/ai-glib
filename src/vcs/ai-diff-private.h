/*
 * ai-diff-private.h - building an AiDiff from two git trees
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-diff-private.h is an internal header"
#endif

#include "vcs/ai-diff.h"
#include "vcs/ai-vcs-private.h"

G_BEGIN_DECLS

typedef struct
{
	guint     context_lines;
	gboolean  ignore_whitespace;
	gsize     max_file_size;    /* a side larger than this is not read */
	guint     max_lines;        /* of one file */
	guint     max_files;
} AiDiffLimits;

extern const AiDiffLimits ai_diff_default_limits;

/* @from and @to are trees or commits; both must already exist, so what a
 * file's hunks are read from later is what the list was made from. */
AiDiff *ai_diff_new_from_trees(
	AiVcsRepo           *repo,
	const gchar         *from,
	const gchar         *to,
	const gchar         *title,
	const AiDiffLimits  *limits,
	GCancellable        *cancellable,
	GError             **error
);

/* Bytes of a line. */
typedef struct
{
	guint start;
	guint length;
} AiDiffRange;

/*
 * The words that differ between a line and the one that replaced it, as
 * AiDiffRange in order.  FALSE, with neither set, when the two have little in
 * common: marking nearly everything says nothing.
 */
gboolean ai_diff_changed_words(const gchar *removed, const gchar *added, GArray **in_removed, GArray **in_added);

/* Moves the files of @other behind those of @self, each path prefixed. */
void ai_diff_take_files(AiDiff *self, AiDiff *other, const gchar *prefix);
AiDiff *ai_diff_new_empty(const gchar *title);

G_END_DECLS
