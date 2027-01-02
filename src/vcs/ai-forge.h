/*
 * ai-forge.h - Commit, push, and pull or merge requests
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
#include "vcs/ai-issue-tracker.h"
#include "vcs/ai-review.h"

G_BEGIN_DECLS

/**
 * AiForgeKind:
 * @AI_FORGE_AUTO: told from the remote's host name
 * @AI_FORGE_GITHUB: GitHub, through `gh`
 * @AI_FORGE_GITLAB: GitLab, through `glab`
 * @AI_FORGE_GITEA: Forgejo and Gitea, through `tea`
 *
 * What a remote is.
 */
typedef enum
{
	AI_FORGE_AUTO = 0,
	AI_FORGE_GITHUB,
	AI_FORGE_GITLAB,
	AI_FORGE_GITEA
} AiForgeKind;

#define AI_TYPE_FORGE_KIND (ai_forge_kind_get_type())

GType ai_forge_kind_get_type(void) G_GNUC_CONST;

/**
 * AiForgePushFlags:
 * @AI_FORGE_PUSH_NONE: a plain push, which never rewrites anything
 * @AI_FORGE_PUSH_SET_UPSTREAM: also make the branch follow the remote one
 * @AI_FORGE_PUSH_FORCE_WITH_LEASE: replace the remote branch, if it is still
 *   at the commit that was last fetched; never the main branch
 *
 * How to push.
 */
typedef enum
{
	AI_FORGE_PUSH_NONE             = 0,
	AI_FORGE_PUSH_SET_UPSTREAM     = 1 << 0,
	AI_FORGE_PUSH_FORCE_WITH_LEASE = 1 << 1
} AiForgePushFlags;

/**
 * AiForgeReviewEvent:
 * @AI_FORGE_REVIEW_COMMENT: only comments
 * @AI_FORGE_REVIEW_APPROVE: approves
 * @AI_FORGE_REVIEW_REQUEST_CHANGES: asks for changes; GitLab has no such thing
 *
 * What a review says.
 */
typedef enum
{
	AI_FORGE_REVIEW_COMMENT = 0,
	AI_FORGE_REVIEW_APPROVE,
	AI_FORGE_REVIEW_REQUEST_CHANGES
} AiForgeReviewEvent;

/**
 * AiForgeMergeMethod:
 * @AI_FORGE_MERGE_COMMIT: a merge commit
 * @AI_FORGE_MERGE_SQUASH: everything as one commit
 * @AI_FORGE_MERGE_REBASE: each commit on top; GitLab decides this by project
 *
 * How to merge.
 */
typedef enum
{
	AI_FORGE_MERGE_COMMIT = 0,
	AI_FORGE_MERGE_SQUASH,
	AI_FORGE_MERGE_REBASE
} AiForgeMergeMethod;

/**
 * AiForgeCheckState:
 * @AI_FORGE_CHECK_PENDING: not finished
 * @AI_FORGE_CHECK_PASSED: fine
 * @AI_FORGE_CHECK_FAILED: not fine, or stopped
 * @AI_FORGE_CHECK_SKIPPED: did not run, or does not count
 *
 * How a check went.
 */
typedef enum
{
	AI_FORGE_CHECK_PENDING = 0,
	AI_FORGE_CHECK_PASSED,
	AI_FORGE_CHECK_FAILED,
	AI_FORGE_CHECK_SKIPPED
} AiForgeCheckState;

#define AI_TYPE_FORGE_STATUS (ai_forge_status_get_type())
G_DECLARE_FINAL_TYPE(AiForgeStatus, ai_forge_status, AI, FORGE_STATUS, GObject)

const gchar         *ai_forge_status_get_branch(AiForgeStatus *self);
const gchar         *ai_forge_status_get_head(AiForgeStatus *self);
const gchar         *ai_forge_status_get_upstream(AiForgeStatus *self);
guint                ai_forge_status_get_ahead(AiForgeStatus *self);
guint                ai_forge_status_get_behind(AiForgeStatus *self);
guint                ai_forge_status_get_n_staged(AiForgeStatus *self);
guint                ai_forge_status_get_n_unstaged(AiForgeStatus *self);
guint                ai_forge_status_get_n_untracked(AiForgeStatus *self);
guint                ai_forge_status_get_n_conflicts(AiForgeStatus *self);
const gchar * const *ai_forge_status_get_commit_hooks(AiForgeStatus *self);
const gchar * const *ai_forge_status_get_push_hooks(AiForgeStatus *self);
const gchar         *ai_forge_status_get_push_target(AiForgeStatus *self);

#define AI_TYPE_FORGE_REQUEST (ai_forge_request_get_type())
G_DECLARE_FINAL_TYPE(AiForgeRequest, ai_forge_request, AI, FORGE_REQUEST, GObject)

guint                ai_forge_request_get_number(AiForgeRequest *self);
const gchar         *ai_forge_request_get_title(AiForgeRequest *self);
const gchar         *ai_forge_request_get_body(AiForgeRequest *self);
const gchar         *ai_forge_request_get_state(AiForgeRequest *self);
const gchar         *ai_forge_request_get_url(AiForgeRequest *self);
const gchar         *ai_forge_request_get_author(AiForgeRequest *self);
const gchar         *ai_forge_request_get_head(AiForgeRequest *self);
const gchar         *ai_forge_request_get_head_commit(AiForgeRequest *self);
const gchar         *ai_forge_request_get_base(AiForgeRequest *self);
gboolean             ai_forge_request_get_is_draft(AiForgeRequest *self);

#define AI_TYPE_FORGE_CHECK (ai_forge_check_get_type())
G_DECLARE_FINAL_TYPE(AiForgeCheck, ai_forge_check, AI, FORGE_CHECK, GObject)

const gchar         *ai_forge_check_get_name(AiForgeCheck *self);
AiForgeCheckState    ai_forge_check_get_state(AiForgeCheck *self);
const gchar         *ai_forge_check_get_url(AiForgeCheck *self);

#define AI_TYPE_FORGE_NOTE (ai_forge_note_get_type())
G_DECLARE_FINAL_TYPE(AiForgeNote, ai_forge_note, AI, FORGE_NOTE, GObject)

const gchar         *ai_forge_note_get_author(AiForgeNote *self);
const gchar         *ai_forge_note_get_body(AiForgeNote *self);
const gchar         *ai_forge_note_get_path(AiForgeNote *self);
guint                ai_forge_note_get_line(AiForgeNote *self);
const gchar         *ai_forge_note_get_created(AiForgeNote *self);

#define AI_TYPE_FORGE (ai_forge_get_type())
G_DECLARE_FINAL_TYPE(AiForge, ai_forge, AI, FORGE, GObject)

AiForge             *ai_forge_new(const gchar *directory);

AiForgeStatus *ai_forge_get_status(
	AiForge *self,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_get_status_async(
	AiForge *self,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiForgeStatus *ai_forge_get_status_finish(AiForge *self, GAsyncResult *result, GError **error);

gchar *ai_forge_commit(
	AiForge *self,
	const gchar *message,
	const gchar * const *paths,
	gboolean all,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_commit_async(
	AiForge *self,
	const gchar *message,
	const gchar * const *paths,
	gboolean all,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
gchar *ai_forge_commit_finish(AiForge *self, GAsyncResult *result, GError **error);

gchar *ai_forge_push(
	AiForge *self,
	const gchar *branch,
	AiForgePushFlags flags,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_push_async(
	AiForge *self,
	const gchar *branch,
	AiForgePushFlags flags,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
gchar *ai_forge_push_finish(AiForge *self, GAsyncResult *result, GError **error);

AiForgeRequest *ai_forge_create_request(
	AiForge *self,
	const gchar *title,
	const gchar *body,
	const gchar *head,
	const gchar *base,
	gboolean draft,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_create_request_async(
	AiForge *self,
	const gchar *title,
	const gchar *body,
	const gchar *head,
	const gchar *base,
	gboolean draft,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiForgeRequest *ai_forge_create_request_finish(AiForge *self, GAsyncResult *result, GError **error);

AiForgeRequest *ai_forge_get_request(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_get_request_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiForgeRequest *ai_forge_get_request_finish(AiForge *self, GAsyncResult *result, GError **error);

GList *ai_forge_list_requests(
	AiForge *self,
	const gchar *state,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_list_requests_async(
	AiForge *self,
	const gchar *state,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_forge_list_requests_finish(AiForge *self, GAsyncResult *result, GError **error);

GList *ai_forge_list_checks(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_list_checks_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_forge_list_checks_finish(AiForge *self, GAsyncResult *result, GError **error);

GList *ai_forge_list_comments(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_list_comments_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_forge_list_comments_finish(AiForge *self, GAsyncResult *result, GError **error);

gboolean ai_forge_comment(
	AiForge *self,
	guint number,
	const gchar *body,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_comment_async(
	AiForge *self,
	guint number,
	const gchar *body,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
gboolean ai_forge_comment_finish(AiForge *self, GAsyncResult *result, GError **error);

gboolean ai_forge_review_request(
	AiForge *self,
	AiForgeRequest *shown,
	AiForgeReviewEvent event,
	AiReview *review,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_review_request_async(
	AiForge *self,
	AiForgeRequest *shown,
	AiForgeReviewEvent event,
	AiReview *review,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
gboolean ai_forge_review_request_finish(AiForge *self, GAsyncResult *result, GError **error);

/* These three post nothing: they do not say which commit was looked at. */
gboolean ai_forge_review(
	AiForge *self,
	guint number,
	AiForgeReviewEvent event,
	AiReview *review,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_review_async(
	AiForge *self,
	guint number,
	AiForgeReviewEvent event,
	AiReview *review,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
gboolean ai_forge_review_finish(AiForge *self, GAsyncResult *result, GError **error);

gboolean ai_forge_merge(
	AiForge *self,
	guint number,
	AiForgeMergeMethod method,
	const gchar *expected_head,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_merge_async(
	AiForge *self,
	guint number,
	AiForgeMergeMethod method,
	const gchar *expected_head,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
gboolean ai_forge_merge_finish(AiForge *self, GAsyncResult *result, GError **error);

AiDiff *ai_forge_diff_request(
	AiForge *self,
	AiForgeRequest *shown,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_diff_request_async(
	AiForge *self,
	AiForgeRequest *shown,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiDiff *ai_forge_diff_request_finish(AiForge *self, GAsyncResult *result, GError **error);

AiDiff *ai_forge_get_request_diff(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_get_request_diff_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiDiff *ai_forge_get_request_diff_finish(AiForge *self, GAsyncResult *result, GError **error);

GList *ai_forge_list_issues(
	AiForge *self,
	const gchar *state,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_list_issues_async(
	AiForge *self,
	const gchar *state,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_forge_list_issues_finish(AiForge *self, GAsyncResult *result, GError **error);

AiIssue *ai_forge_get_issue(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GError **error
);
void ai_forge_get_issue_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiIssue *ai_forge_get_issue_finish(AiForge *self, GAsyncResult *result, GError **error);

G_END_DECLS
