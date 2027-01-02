/*
 * ai-git-changes.h - What is staged and what is not, file by file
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

#include "vcs/ai-checkpoint-store.h"
#include "vcs/ai-diff.h"

G_BEGIN_DECLS

#define AI_TYPE_GIT_CHANGE (ai_git_change_get_type())
G_DECLARE_FINAL_TYPE(AiGitChange, ai_git_change, AI, GIT_CHANGE, GObject)

const gchar *ai_git_change_get_path(AiGitChange *self);
const gchar *ai_git_change_get_old_path(AiGitChange *self);
gchar *ai_git_change_dup_display_path(AiGitChange *self);
gboolean ai_git_change_get_staged(AiGitChange *self);
const gchar *ai_git_change_get_state(AiGitChange *self);

#define AI_TYPE_GIT_CHANGES (ai_git_changes_get_type())
G_DECLARE_FINAL_TYPE(AiGitChanges, ai_git_changes, AI, GIT_CHANGES, GObject)

AiGitChanges *ai_git_changes_new(const gchar *directory);
const gchar *ai_git_changes_get_directory(AiGitChanges *self);

GList *ai_git_changes_list(AiGitChanges *self, GCancellable *cancellable, GError **error);
void ai_git_changes_list_async(AiGitChanges *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
GList *ai_git_changes_list_finish(AiGitChanges *self, GAsyncResult *result, GError **error);

gboolean ai_git_changes_stage(AiGitChanges *self, const gchar * const *paths, gboolean stage, GCancellable *cancellable, GError **error);
void ai_git_changes_stage_async(AiGitChanges *self, const gchar * const *paths, gboolean stage, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
gboolean ai_git_changes_stage_finish(AiGitChanges *self, GAsyncResult *result, GError **error);

AiCheckpoint *ai_git_changes_discard(AiGitChanges *self, GList *changes, const gchar *session, GCancellable *cancellable, GError **error);
void ai_git_changes_discard_async(AiGitChanges *self, GList *changes, const gchar *session, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
AiCheckpoint *ai_git_changes_discard_finish(AiGitChanges *self, GAsyncResult *result, GError **error);

AiDiff *ai_git_changes_diff(AiGitChanges *self, AiGitChange *change, GCancellable *cancellable, GError **error);
void ai_git_changes_diff_async(AiGitChanges *self, AiGitChange *change, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
AiDiff *ai_git_changes_diff_finish(AiGitChanges *self, GAsyncResult *result, GError **error);

gchar *ai_git_changes_dup_staged_patch(AiGitChanges *self, gsize max_bytes, GCancellable *cancellable, GError **error);

G_END_DECLS
