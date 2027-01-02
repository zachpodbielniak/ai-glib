/*
 * ai-review.h - Comments on a diff, that survive the diff changing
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

#define AI_TYPE_REVIEW_COMMENT (ai_review_comment_get_type())
G_DECLARE_FINAL_TYPE(AiReviewComment, ai_review_comment, AI, REVIEW_COMMENT, GObject)

const gchar     *ai_review_comment_get_id(AiReviewComment *self);
const gchar     *ai_review_comment_get_path(AiReviewComment *self);
AiDiffSide       ai_review_comment_get_side(AiReviewComment *self);
guint            ai_review_comment_get_start(AiReviewComment *self);
guint            ai_review_comment_get_end(AiReviewComment *self);
const gchar     *ai_review_comment_get_body(AiReviewComment *self);
const gchar     *ai_review_comment_get_quoted(AiReviewComment *self);
gboolean         ai_review_comment_get_is_outdated(AiReviewComment *self);

#define AI_TYPE_REVIEW (ai_review_get_type())
G_DECLARE_FINAL_TYPE(AiReview, ai_review, AI, REVIEW, GObject)

AiReview        *ai_review_new(const gchar *id);
AiReview        *ai_review_copy(AiReview *self);

const gchar     *ai_review_get_id(AiReview *self);
const gchar     *ai_review_get_summary(AiReview *self);
void             ai_review_set_summary(AiReview *self, const gchar *summary);

AiReviewComment *ai_review_add(AiReview *self, AiDiffFile *file, AiDiffSide side, guint start, guint end,
                               const gchar *body, GError **error);
gboolean         ai_review_edit(AiReview *self, const gchar *comment_id, const gchar *body);
gboolean         ai_review_remove(AiReview *self, const gchar *comment_id);
void             ai_review_clear(AiReview *self);
guint            ai_review_get_n_comments(AiReview *self);
AiReviewComment *ai_review_get_comment(AiReview *self, guint index_);
guint            ai_review_reanchor(AiReview *self, AiDiff *diff);
guint            ai_review_reanchor_file(AiReview *self, AiDiffFile *file);
gchar           *ai_review_dup_prompt(AiReview *self);

gboolean         ai_review_save(AiReview *self, GCancellable *cancellable, GError **error);
void             ai_review_save_async(AiReview *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                                      gpointer user_data);
gboolean         ai_review_save_finish(AiReview *self, GAsyncResult *result, GError **error);
gboolean         ai_review_load(AiReview *self, GCancellable *cancellable, GError **error);
void             ai_review_load_async(AiReview *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                                      gpointer user_data);
gboolean         ai_review_load_finish(AiReview *self, GAsyncResult *result, GError **error);

G_END_DECLS
