/*
 * ai-repository-set.h - A project that is several repositories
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

#include "vcs/ai-checkpoint-store.h"
#include "vcs/ai-diff-source.h"
#include "vcs/ai-worktrees.h"

G_BEGIN_DECLS

#define AI_TYPE_REPOSITORY (ai_repository_get_type())
G_DECLARE_FINAL_TYPE(AiRepository, ai_repository, AI, REPOSITORY, GObject)

const gchar *ai_repository_get_path(AiRepository *self);
const gchar *ai_repository_get_name(AiRepository *self);
gboolean     ai_repository_get_is_submodule(AiRepository *self);

#define AI_TYPE_REPOSITORY_SET (ai_repository_set_get_type())
G_DECLARE_FINAL_TYPE(AiRepositorySet, ai_repository_set, AI, REPOSITORY_SET, GObject)

AiRepositorySet *ai_repository_set_new(const gchar *directory, const gchar *session, const gchar * const *ignored);

GList *ai_repository_set_list(
	AiRepositorySet *self,
	GCancellable *cancellable,
	GError **error
);
void ai_repository_set_list_async(
	AiRepositorySet *self,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_repository_set_list_finish(AiRepositorySet *self, GAsyncResult *result, GError **error);

AiDiff *ai_repository_set_diff(
	AiRepositorySet *self,
	AiDiffKind kind,
	const gchar *argument,
	GCancellable *cancellable,
	GError **error
);
void ai_repository_set_diff_async(
	AiRepositorySet *self,
	AiDiffKind kind,
	const gchar *argument,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiDiff *ai_repository_set_diff_finish(AiRepositorySet *self, GAsyncResult *result, GError **error);

GList *ai_repository_set_capture(
	AiRepositorySet *self,
	AiCheckpointPhase phase,
	gint turn,
	const gchar *label,
	GCancellable *cancellable,
	GError **error
);
void ai_repository_set_capture_async(
	AiRepositorySet *self,
	AiCheckpointPhase phase,
	gint turn,
	const gchar *label,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_repository_set_capture_finish(AiRepositorySet *self, GAsyncResult *result, GError **error);

GList *ai_repository_set_plan_restore(
	AiRepositorySet *self,
	gint turn,
	AiCheckpointPhase phase,
	GCancellable *cancellable,
	GError **error
);
void ai_repository_set_plan_restore_async(
	AiRepositorySet *self,
	gint turn,
	AiCheckpointPhase phase,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_repository_set_plan_restore_finish(AiRepositorySet *self, GAsyncResult *result, GError **error);

AiCheckpointPlan *ai_repository_set_restore(
	AiRepositorySet *self,
	AiCheckpointPlan *plan,
	AiCheckpointRestoreFlags flags,
	GCancellable *cancellable,
	GError **error
);
void ai_repository_set_restore_async(
	AiRepositorySet *self,
	AiCheckpointPlan *plan,
	AiCheckpointRestoreFlags flags,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
AiCheckpointPlan *ai_repository_set_restore_finish(AiRepositorySet *self, GAsyncResult *result, GError **error);

GList *ai_repository_set_create_worktrees(
	AiRepositorySet *self,
	AiWorktreeOptions *options,
	GCancellable *cancellable,
	GError **error
);
void ai_repository_set_create_worktrees_async(
	AiRepositorySet *self,
	AiWorktreeOptions *options,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);
GList *ai_repository_set_create_worktrees_finish(AiRepositorySet *self, GAsyncResult *result, GError **error);

G_END_DECLS
