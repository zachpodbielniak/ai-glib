/*
 * ai-worktrees.h - Linked worktrees for sessions and agents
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
 * AiWorktreePolicy:
 * @AI_WORKTREE_POLICY_NONE: nothing
 * @AI_WORKTREE_POLICY_MERGED: what it was made for is in the main branch
 * @AI_WORKTREE_POLICY_IDLE: nobody used it for #AiWorktrees:idle-days
 * @AI_WORKTREE_POLICY_SETTLED: its session was marked settled
 *
 * Which worktrees ai_worktrees_cleanup() may remove. Any one reason is
 * enough, and none of them is enough for one that holds work.
 */
typedef enum
{
	AI_WORKTREE_POLICY_NONE    = 0,
	AI_WORKTREE_POLICY_MERGED  = 1 << 0,
	AI_WORKTREE_POLICY_IDLE    = 1 << 1,
	AI_WORKTREE_POLICY_SETTLED = 1 << 2
} AiWorktreePolicy;

#define AI_TYPE_WORKTREE (ai_worktree_get_type())
G_DECLARE_FINAL_TYPE(AiWorktree, ai_worktree, AI, WORKTREE, GObject)

const gchar  *ai_worktree_get_path(AiWorktree *self);
const gchar  *ai_worktree_get_branch(AiWorktree *self);
const gchar  *ai_worktree_get_head(AiWorktree *self);
const gchar  *ai_worktree_get_base(AiWorktree *self);
const gchar  *ai_worktree_get_session(AiWorktree *self);
gint64        ai_worktree_get_created(AiWorktree *self);
gint64        ai_worktree_get_last_used(AiWorktree *self);
gboolean      ai_worktree_get_is_main(AiWorktree *self);
gboolean      ai_worktree_get_is_managed(AiWorktree *self);
gboolean      ai_worktree_get_is_locked(AiWorktree *self);
gboolean      ai_worktree_get_is_missing(AiWorktree *self);
gboolean      ai_worktree_get_is_settled(AiWorktree *self);
const gchar  *ai_worktree_get_warning(AiWorktree *self);

#define AI_TYPE_WORKTREE_CHECK (ai_worktree_check_get_type())
G_DECLARE_FINAL_TYPE(AiWorktreeCheck, ai_worktree_check, AI, WORKTREE_CHECK, GObject)

AiWorktree   *ai_worktree_check_get_worktree(AiWorktreeCheck *self);
gboolean      ai_worktree_check_get_can_remove(AiWorktreeCheck *self);
const gchar  *ai_worktree_check_get_reason(AiWorktreeCheck *self);
gboolean      ai_worktree_check_get_has_changes(AiWorktreeCheck *self);
guint         ai_worktree_check_get_n_unpushed(AiWorktreeCheck *self);
guint         ai_worktree_check_get_n_ignored(AiWorktreeCheck *self);
gboolean      ai_worktree_check_get_is_merged(AiWorktreeCheck *self);
gint          ai_worktree_check_get_idle_days(AiWorktreeCheck *self);
gboolean      ai_worktree_check_get_was_removed(AiWorktreeCheck *self);

#define AI_TYPE_WORKTREE_OPTIONS (ai_worktree_options_get_type())
G_DECLARE_FINAL_TYPE(AiWorktreeOptions, ai_worktree_options, AI, WORKTREE_OPTIONS, GObject)

AiWorktreeOptions *ai_worktree_options_new(void);
AiWorktreeOptions *ai_worktree_options_copy(AiWorktreeOptions *from);

#define AI_TYPE_WORKTREES (ai_worktrees_get_type())
G_DECLARE_FINAL_TYPE(AiWorktrees, ai_worktrees, AI, WORKTREES, GObject)

AiWorktrees      *ai_worktrees_new(const gchar *directory);

AiWorktree       *ai_worktrees_create(AiWorktrees *self, AiWorktreeOptions *options, GCancellable *cancellable,
                                      GError **error);
void              ai_worktrees_create_async(AiWorktrees *self, AiWorktreeOptions *options, GCancellable *cancellable,
                                            GAsyncReadyCallback callback, gpointer user_data);
AiWorktree       *ai_worktrees_create_finish(AiWorktrees *self, GAsyncResult *result, GError **error);

GList            *ai_worktrees_list(AiWorktrees *self, GCancellable *cancellable, GError **error);
void              ai_worktrees_list_async(AiWorktrees *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                                          gpointer user_data);
GList            *ai_worktrees_list_finish(AiWorktrees *self, GAsyncResult *result, GError **error);

AiWorktreeCheck  *ai_worktrees_check(AiWorktrees *self, const gchar *path, GCancellable *cancellable, GError **error);
void              ai_worktrees_check_async(AiWorktrees *self, const gchar *path, GCancellable *cancellable,
                                           GAsyncReadyCallback callback, gpointer user_data);
AiWorktreeCheck  *ai_worktrees_check_finish(AiWorktrees *self, GAsyncResult *result, GError **error);

AiWorktreeCheck  *ai_worktrees_remove(AiWorktrees *self, const gchar *path, gboolean force,
                                      GCancellable *cancellable, GError **error);
void              ai_worktrees_remove_async(AiWorktrees *self, const gchar *path, gboolean force,
                                            GCancellable *cancellable, GAsyncReadyCallback callback,
                                            gpointer user_data);
AiWorktreeCheck  *ai_worktrees_remove_finish(AiWorktrees *self, GAsyncResult *result, GError **error);

GList            *ai_worktrees_cleanup(AiWorktrees *self, AiWorktreePolicy policy, gboolean dry_run,
                                       GCancellable *cancellable, GError **error);
void              ai_worktrees_cleanup_async(AiWorktrees *self, AiWorktreePolicy policy, gboolean dry_run,
                                             GCancellable *cancellable, GAsyncReadyCallback callback,
                                             gpointer user_data);
GList            *ai_worktrees_cleanup_finish(AiWorktrees *self, GAsyncResult *result, GError **error);

gint              ai_worktrees_prune(AiWorktrees *self, GCancellable *cancellable, GError **error);
void              ai_worktrees_prune_async(AiWorktrees *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                                           gpointer user_data);
gint              ai_worktrees_prune_finish(AiWorktrees *self, GAsyncResult *result, GError **error);

gboolean          ai_worktrees_mark(AiWorktrees *self, const gchar *path, const gchar *session, gboolean settled,
                                    GCancellable *cancellable, GError **error);
void              ai_worktrees_mark_async(AiWorktrees *self, const gchar *path, const gchar *session,
                                          gboolean settled, GCancellable *cancellable, GAsyncReadyCallback callback,
                                          gpointer user_data);
gboolean          ai_worktrees_mark_finish(AiWorktrees *self, GAsyncResult *result, GError **error);

G_END_DECLS
