/*
 * ai-diff.h - What changed, as files, hunks and lines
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

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * AiDiffStatus:
 * @AI_DIFF_MODIFIED: same path, other contents or mode
 * @AI_DIFF_ADDED: not there before
 * @AI_DIFF_DELETED: not there any more
 * @AI_DIFF_RENAMED: moved, possibly with changes
 * @AI_DIFF_COPIED: copied, possibly with changes
 * @AI_DIFF_TYPE_CHANGED: a file became a link or a submodule, or the reverse
 *
 * What happened to a file.
 */
typedef enum
{
	AI_DIFF_MODIFIED = 0,
	AI_DIFF_ADDED,
	AI_DIFF_DELETED,
	AI_DIFF_RENAMED,
	AI_DIFF_COPIED,
	AI_DIFF_TYPE_CHANGED
} AiDiffStatus;

/**
 * AiDiffLineKind:
 * @AI_DIFF_LINE_CONTEXT: in both
 * @AI_DIFF_LINE_ADDED: only in the new file
 * @AI_DIFF_LINE_REMOVED: only in the old file
 *
 * Which side a line is on.
 */
typedef enum
{
	AI_DIFF_LINE_CONTEXT = 0,
	AI_DIFF_LINE_ADDED,
	AI_DIFF_LINE_REMOVED
} AiDiffLineKind;

/**
 * AiDiffSide:
 * @AI_DIFF_SIDE_NEW: the new file
 * @AI_DIFF_SIDE_OLD: the old file
 *
 * Whose line numbers are meant.
 */
typedef enum
{
	AI_DIFF_SIDE_NEW = 0,
	AI_DIFF_SIDE_OLD
} AiDiffSide;

#define AI_TYPE_DIFF_FILE (ai_diff_file_get_type())
G_DECLARE_FINAL_TYPE(AiDiffFile, ai_diff_file, AI, DIFF_FILE, GObject)

const gchar   *ai_diff_file_get_path(AiDiffFile *self);
const gchar   *ai_diff_file_get_old_path(AiDiffFile *self);
const gchar   *ai_diff_file_get_new_path(AiDiffFile *self);
gchar         *ai_diff_file_dup_display_path(AiDiffFile *self);
AiDiffStatus   ai_diff_file_get_status(AiDiffFile *self);
guint          ai_diff_file_get_old_mode(AiDiffFile *self);
guint          ai_diff_file_get_new_mode(AiDiffFile *self);
gboolean       ai_diff_file_get_is_binary(AiDiffFile *self);
gboolean       ai_diff_file_get_is_submodule(AiDiffFile *self);
guint          ai_diff_file_get_additions(AiDiffFile *self);
guint          ai_diff_file_get_deletions(AiDiffFile *self);

gboolean       ai_diff_file_get_is_loaded(AiDiffFile *self);
const gchar   *ai_diff_file_get_note(AiDiffFile *self);
gboolean       ai_diff_file_load(AiDiffFile *self, GCancellable *cancellable, GError **error);
void           ai_diff_file_load_async(AiDiffFile *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                                       gpointer user_data);
gboolean       ai_diff_file_load_finish(AiDiffFile *self, GAsyncResult *result, GError **error);

guint          ai_diff_file_get_n_hunks(AiDiffFile *self);
gboolean       ai_diff_file_get_hunk(AiDiffFile *self, guint index_, guint *old_start, guint *old_count,
                                     guint *new_start, guint *new_count, guint *first_line, guint *n_lines,
                                     const gchar **section);
guint          ai_diff_file_get_n_lines(AiDiffFile *self);
gboolean       ai_diff_file_get_line(AiDiffFile *self, guint index_, AiDiffLineKind *kind, guint *old_number,
                                     guint *new_number, const gchar **text, gboolean *no_newline);
guint          ai_diff_file_get_n_emphasis(AiDiffFile *self, guint line);
gboolean       ai_diff_file_get_emphasis(AiDiffFile *self, guint line, guint index_, guint *start, guint *length);
gint           ai_diff_file_find_line(AiDiffFile *self, AiDiffSide side, guint number);

#define AI_TYPE_DIFF (ai_diff_get_type())
G_DECLARE_FINAL_TYPE(AiDiff, ai_diff, AI, DIFF, GObject)

AiDiff        *ai_diff_new_from_patch(const gchar *patch, gssize length, GError **error);
AiDiff        *ai_diff_new_from_texts(const gchar *path, const gchar *old_text, const gchar *new_text,
                                      guint context_lines, gboolean ignore_whitespace);

const gchar   *ai_diff_get_title(AiDiff *self);
guint          ai_diff_get_n_files(AiDiff *self);
AiDiffFile    *ai_diff_get_file(AiDiff *self, guint index_);
AiDiffFile    *ai_diff_find_file(AiDiff *self, const gchar *path);
guint          ai_diff_get_additions(AiDiff *self);
guint          ai_diff_get_deletions(AiDiff *self);
gboolean       ai_diff_get_is_truncated(AiDiff *self);
gchar         *ai_diff_dup_summary(AiDiff *self);

gboolean       ai_diff_load_all(AiDiff *self, guint max_lines, GCancellable *cancellable, GError **error);
void           ai_diff_load_all_async(AiDiff *self, guint max_lines, GCancellable *cancellable,
                                      GAsyncReadyCallback callback, gpointer user_data);
gboolean       ai_diff_load_all_finish(AiDiff *self, GAsyncResult *result, GError **error);

G_END_DECLS
