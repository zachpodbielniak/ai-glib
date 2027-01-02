/*
 * ai-diff-source.h - The diffs a session is asked for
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

G_BEGIN_DECLS

/**
 * AiDiffKind:
 * @AI_DIFF_KIND_UNCOMMITTED: HEAD against the files on disk, untracked ones too
 * @AI_DIFF_KIND_LATEST_TURN: what the newest turn did
 * @AI_DIFF_KIND_TURN: what one turn did; the argument is its number
 * @AI_DIFF_KIND_BRANCH: everything since this branch left its base, committed or
 *   not; the argument is the base, or %NULL for the usual one
 * @AI_DIFF_KIND_COMMIT: one commit against its first parent; the argument names it
 *
 * Which diff.
 */
typedef enum
{
	AI_DIFF_KIND_UNCOMMITTED = 0,
	AI_DIFF_KIND_LATEST_TURN,
	AI_DIFF_KIND_TURN,
	AI_DIFF_KIND_BRANCH,
	AI_DIFF_KIND_COMMIT
} AiDiffKind;

#define AI_TYPE_DIFF_COMMIT (ai_diff_commit_get_type())
G_DECLARE_FINAL_TYPE(AiDiffCommit, ai_diff_commit, AI, DIFF_COMMIT, GObject)

const gchar  *ai_diff_commit_get_id(AiDiffCommit *self);
const gchar  *ai_diff_commit_get_subject(AiDiffCommit *self);
const gchar  *ai_diff_commit_get_author(AiDiffCommit *self);
gint64        ai_diff_commit_get_time(AiDiffCommit *self);

#define AI_TYPE_DIFF_SOURCE (ai_diff_source_get_type())
G_DECLARE_FINAL_TYPE(AiDiffSource, ai_diff_source, AI, DIFF_SOURCE, GObject)

AiDiffSource *ai_diff_source_new(const gchar *directory, const gchar *session);

AiDiff       *ai_diff_source_load(AiDiffSource *self, AiDiffKind kind, const gchar *argument,
                                  GCancellable *cancellable, GError **error);
void          ai_diff_source_load_async(AiDiffSource *self, AiDiffKind kind, const gchar *argument,
                                        GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
AiDiff       *ai_diff_source_load_finish(AiDiffSource *self, GAsyncResult *result, GError **error);

AiDiff       *ai_diff_source_between(AiDiffSource *self, const gchar *from, const gchar *to, const gchar *title,
                                     GCancellable *cancellable, GError **error);
void          ai_diff_source_between_async(AiDiffSource *self, const gchar *from, const gchar *to,
                                           const gchar *title, GCancellable *cancellable,
                                           GAsyncReadyCallback callback, gpointer user_data);
AiDiff       *ai_diff_source_between_finish(AiDiffSource *self, GAsyncResult *result, GError **error);

GList        *ai_diff_source_list_commits(AiDiffSource *self, guint limit, GCancellable *cancellable, GError **error);
void          ai_diff_source_list_commits_async(AiDiffSource *self, guint limit, GCancellable *cancellable,
                                                GAsyncReadyCallback callback, gpointer user_data);
GList        *ai_diff_source_list_commits_finish(AiDiffSource *self, GAsyncResult *result, GError **error);

gchar        *ai_diff_source_dup_default_base(AiDiffSource *self, GCancellable *cancellable, GError **error);

G_END_DECLS
