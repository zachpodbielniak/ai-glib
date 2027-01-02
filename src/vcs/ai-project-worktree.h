/*
 * ai-project-worktree.h - A new worktree, ready to be worked in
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

#include "vcs/ai-project-run.h"
#include "vcs/ai-worktrees.h"

G_BEGIN_DECLS

#define AI_TYPE_PROJECT_WORKTREE (ai_project_worktree_get_type())
G_DECLARE_FINAL_TYPE(AiProjectWorktree, ai_project_worktree, AI, PROJECT_WORKTREE, GObject)

const gchar       *ai_project_worktree_get_directory(AiProjectWorktree *self);
AiWorktree        *ai_project_worktree_get_worktree(AiProjectWorktree *self);
GList             *ai_project_worktree_get_worktrees(AiProjectWorktree *self);
GList             *ai_project_worktree_get_runs(AiProjectWorktree *self);
guint              ai_project_worktree_get_n_waiting(AiProjectWorktree *self);
gchar             *ai_project_worktree_dup_notice(AiProjectWorktree *self);

AiProjectWorktree *ai_project_worktree_create(AiWorktrees *worktrees, AiWorktreeOptions *options,
                                              GCancellable *cancellable, GError **error);
void               ai_project_worktree_create_async(AiWorktrees *worktrees, AiWorktreeOptions *options,
                                                    GCancellable *cancellable, GAsyncReadyCallback callback,
                                                    gpointer user_data);
AiProjectWorktree *ai_project_worktree_create_finish(GAsyncResult *result, GError **error);

G_END_DECLS
