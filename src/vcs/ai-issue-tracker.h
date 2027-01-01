/*
 * ai-issue-tracker.h - Issues, wherever they are kept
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

#define AI_TYPE_ISSUE (ai_issue_get_type())
G_DECLARE_FINAL_TYPE(AiIssue, ai_issue, AI, ISSUE, GObject)

const gchar          *ai_issue_get_key(AiIssue *self);
const gchar          *ai_issue_get_title(AiIssue *self);
const gchar          *ai_issue_get_body(AiIssue *self);
const gchar          *ai_issue_get_state(AiIssue *self);
const gchar          *ai_issue_get_url(AiIssue *self);
const gchar          *ai_issue_get_assignee(AiIssue *self);
const gchar * const  *ai_issue_get_labels(AiIssue *self);
guint                 ai_issue_get_n_comments(AiIssue *self);
gboolean              ai_issue_get_comment(AiIssue *self, guint index_, const gchar **author, const gchar **body,
                                           const gchar **created);
gchar                *ai_issue_dup_context(AiIssue *self);

#define AI_TYPE_ISSUE_TRACKER (ai_issue_tracker_get_type())
G_DECLARE_INTERFACE(AiIssueTracker, ai_issue_tracker, AI, ISSUE_TRACKER, GObject)

/**
 * AiIssueTrackerInterface:
 * @parent_iface: the parent interface
 * @get: reads one issue
 * @search: finds issues
 * @comment: comments on one
 * @set_state: moves one to another state
 * @dup_name: what to call the tracker
 * @_reserved: reserved for future expansion
 *
 * A service that keeps issues. Every function blocks and is called on a
 * worker, possibly on several at once: an implementation is set up once
 * and does not change.
 */
struct _AiIssueTrackerInterface
{
	GTypeInterface parent_iface;

	AiIssue  *(*get)      (AiIssueTracker *self, const gchar *key, GCancellable *cancellable, GError **error);
	GList    *(*search)   (AiIssueTracker *self, const gchar *query, guint limit, GCancellable *cancellable,
	                       GError **error);
	gboolean  (*comment)  (AiIssueTracker *self, const gchar *key, const gchar *body, GCancellable *cancellable,
	                       GError **error);
	gboolean  (*set_state)(AiIssueTracker *self, const gchar *key, const gchar *state, GCancellable *cancellable,
	                       GError **error);
	gchar    *(*dup_name) (AiIssueTracker *self);

	/*< private >*/
	gpointer _reserved[8];
};

gchar *ai_issue_tracker_dup_name(AiIssueTracker *self);

AiIssue *ai_issue_tracker_get(
	AiIssueTracker *self,
	const gchar *key,
	GCancellable *cancellable,
	GError **error
);
void ai_issue_tracker_get_async(
	AiIssueTracker *self,
	const gchar *key,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiIssue *ai_issue_tracker_get_finish(AiIssueTracker *self, GAsyncResult *result, GError **error);

GList *ai_issue_tracker_search(
	AiIssueTracker *self,
	const gchar *query,
	guint limit,
	GCancellable *cancellable,
	GError **error
);
void ai_issue_tracker_search_async(
	AiIssueTracker *self,
	const gchar *query,
	guint limit,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_issue_tracker_search_finish(AiIssueTracker *self, GAsyncResult *result, GError **error);

gboolean ai_issue_tracker_comment(
	AiIssueTracker *self,
	const gchar *key,
	const gchar *body,
	GCancellable *cancellable,
	GError **error
);
void ai_issue_tracker_comment_async(
	AiIssueTracker *self,
	const gchar *key,
	const gchar *body,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
gboolean ai_issue_tracker_comment_finish(AiIssueTracker *self, GAsyncResult *result, GError **error);

gboolean ai_issue_tracker_set_state(
	AiIssueTracker *self,
	const gchar *key,
	const gchar *state,
	GCancellable *cancellable,
	GError **error
);
void ai_issue_tracker_set_state_async(
	AiIssueTracker *self,
	const gchar *key,
	const gchar *state,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
gboolean ai_issue_tracker_set_state_finish(AiIssueTracker *self, GAsyncResult *result, GError **error);

G_END_DECLS
