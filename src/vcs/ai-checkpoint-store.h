/*
 * ai-checkpoint-store.h - Snapshots of a worktree, and going back to one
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

#include "core/ai-config.h"

G_BEGIN_DECLS

/**
 * AiCheckpointPhase:
 * @AI_CHECKPOINT_MANUAL: somebody asked for it
 * @AI_CHECKPOINT_BEFORE_TURN: taken before a turn ran
 * @AI_CHECKPOINT_AFTER_TURN: taken after a turn ran
 * @AI_CHECKPOINT_SAFETY: taken by a restore, of what it was about to change
 *
 * Why a checkpoint was taken.
 */
typedef enum
{
	AI_CHECKPOINT_MANUAL = 0,
	AI_CHECKPOINT_BEFORE_TURN,
	AI_CHECKPOINT_AFTER_TURN,
	AI_CHECKPOINT_SAFETY
} AiCheckpointPhase;

/**
 * AiCheckpointAction:
 * @AI_CHECKPOINT_ACTION_CREATE: the file is gone and comes back
 * @AI_CHECKPOINT_ACTION_OVERWRITE: the file's contents or mode go back
 * @AI_CHECKPOINT_ACTION_DELETE: the file was created later and is removed
 * @AI_CHECKPOINT_ACTION_KEEP: the two differ here and the file is left as it
 *   is; the detail says why
 *
 * What a restore does to one path.
 */
typedef enum
{
	AI_CHECKPOINT_ACTION_CREATE = 0,
	AI_CHECKPOINT_ACTION_OVERWRITE,
	AI_CHECKPOINT_ACTION_DELETE,
	AI_CHECKPOINT_ACTION_KEEP
} AiCheckpointAction;

/**
 * AiCheckpointRestoreFlags:
 * @AI_CHECKPOINT_RESTORE_NONE: refuse whenever there is a reason to
 * @AI_CHECKPOINT_RESTORE_SHARED: restore although another live session works
 *   in the same worktree
 * @AI_CHECKPOINT_RESTORE_CHANGED: restore although the worktree is no longer
 *   what the plan described; the changes are worked out again
 *
 * What the person has agreed to.
 */
typedef enum
{
	AI_CHECKPOINT_RESTORE_NONE    = 0,
	AI_CHECKPOINT_RESTORE_SHARED  = 1 << 0,
	AI_CHECKPOINT_RESTORE_CHANGED = 1 << 1
} AiCheckpointRestoreFlags;

#define AI_TYPE_CHECKPOINT (ai_checkpoint_get_type())
G_DECLARE_FINAL_TYPE(AiCheckpoint, ai_checkpoint, AI, CHECKPOINT, GObject)

guint              ai_checkpoint_get_number(AiCheckpoint *self);
const gchar       *ai_checkpoint_get_session(AiCheckpoint *self);
AiCheckpointPhase  ai_checkpoint_get_phase(AiCheckpoint *self);
gint               ai_checkpoint_get_turn(AiCheckpoint *self);
gint64             ai_checkpoint_get_time(AiCheckpoint *self);
const gchar       *ai_checkpoint_get_label(AiCheckpoint *self);
const gchar       *ai_checkpoint_get_head(AiCheckpoint *self);
const gchar       *ai_checkpoint_get_branch(AiCheckpoint *self);
const gchar       *ai_checkpoint_get_worktree(AiCheckpoint *self);
const gchar       *ai_checkpoint_get_commit(AiCheckpoint *self);
const gchar       *ai_checkpoint_get_tree(AiCheckpoint *self);
gboolean           ai_checkpoint_get_is_new(AiCheckpoint *self);
guint              ai_checkpoint_get_n_skipped(AiCheckpoint *self);
gboolean           ai_checkpoint_get_skipped(AiCheckpoint *self, guint index_, const gchar **path,
                                             const gchar **reason, gint64 *size);
guint              ai_checkpoint_get_n_submodules(AiCheckpoint *self);
gboolean           ai_checkpoint_get_submodule(AiCheckpoint *self, guint index_, const gchar **path,
                                               const gchar **commit, gboolean *dirty);

#define AI_TYPE_CHECKPOINT_PLAN (ai_checkpoint_plan_get_type())
G_DECLARE_FINAL_TYPE(AiCheckpointPlan, ai_checkpoint_plan, AI, CHECKPOINT_PLAN, GObject)

AiCheckpoint      *ai_checkpoint_plan_get_target(AiCheckpointPlan *self);
AiCheckpoint      *ai_checkpoint_plan_get_safety(AiCheckpointPlan *self);
guint              ai_checkpoint_plan_get_n_changes(AiCheckpointPlan *self);
gboolean           ai_checkpoint_plan_get_change(AiCheckpointPlan *self, guint index_, const gchar **path,
                                                 AiCheckpointAction *action, const gchar **detail,
                                                 gboolean *done);
guint              ai_checkpoint_plan_count(AiCheckpointPlan *self, AiCheckpointAction action);
guint              ai_checkpoint_plan_get_n_failed(AiCheckpointPlan *self);
gchar            **ai_checkpoint_plan_dup_other_sessions(AiCheckpointPlan *self);
gchar             *ai_checkpoint_plan_dup_summary(AiCheckpointPlan *self);

#define AI_TYPE_CHECKPOINT_STORE (ai_checkpoint_store_get_type())
G_DECLARE_FINAL_TYPE(AiCheckpointStore, ai_checkpoint_store, AI, CHECKPOINT_STORE, GObject)

AiCheckpointStore *ai_checkpoint_store_new(const gchar *directory, const gchar *session);

const gchar       *ai_checkpoint_store_get_directory(AiCheckpointStore *self);
const gchar       *ai_checkpoint_store_get_session(AiCheckpointStore *self);

AiCheckpoint      *ai_checkpoint_store_capture(AiCheckpointStore *self, AiCheckpointPhase phase, gint turn,
                                               const gchar *label, GCancellable *cancellable, GError **error);
void               ai_checkpoint_store_capture_async(AiCheckpointStore *self, AiCheckpointPhase phase, gint turn,
                                                     const gchar *label, GCancellable *cancellable,
                                                     GAsyncReadyCallback callback, gpointer user_data);
AiCheckpoint      *ai_checkpoint_store_capture_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error);

GList             *ai_checkpoint_store_list(AiCheckpointStore *self, GCancellable *cancellable, GError **error);
void               ai_checkpoint_store_list_async(AiCheckpointStore *self, GCancellable *cancellable,
                                                  GAsyncReadyCallback callback, gpointer user_data);
GList             *ai_checkpoint_store_list_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error);

AiCheckpoint      *ai_checkpoint_store_get(AiCheckpointStore *self, guint number, GCancellable *cancellable,
                                           GError **error);
AiCheckpoint      *ai_checkpoint_store_get_for_turn(AiCheckpointStore *self, gint turn, AiCheckpointPhase phase,
                                                    GCancellable *cancellable, GError **error);
gint               ai_checkpoint_store_get_last_turn(AiCheckpointStore *self, GCancellable *cancellable,
                                                     GError **error);
gboolean           ai_checkpoint_store_forget_turns_after(AiCheckpointStore *self, gint turn,
                                                          GCancellable *cancellable, GError **error);

AiCheckpointPlan  *ai_checkpoint_store_plan_restore(AiCheckpointStore *self, AiCheckpoint *target,
                                                    GCancellable *cancellable, GError **error);
void               ai_checkpoint_store_plan_restore_async(AiCheckpointStore *self, AiCheckpoint *target,
                                                          GCancellable *cancellable, GAsyncReadyCallback callback,
                                                          gpointer user_data);
AiCheckpointPlan  *ai_checkpoint_store_plan_restore_finish(AiCheckpointStore *self, GAsyncResult *result,
                                                           GError **error);

AiCheckpointPlan  *ai_checkpoint_store_restore(AiCheckpointStore *self, AiCheckpointPlan *plan,
                                               AiCheckpointRestoreFlags flags, GCancellable *cancellable,
                                               GError **error);
void               ai_checkpoint_store_restore_async(AiCheckpointStore *self, AiCheckpointPlan *plan,
                                                     AiCheckpointRestoreFlags flags, GCancellable *cancellable,
                                                     GAsyncReadyCallback callback, gpointer user_data);
AiCheckpointPlan  *ai_checkpoint_store_restore_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error);

AiCheckpoint      *ai_checkpoint_store_get_interrupted(AiCheckpointStore *self, GCancellable *cancellable,
                                                       GError **error);
gboolean           ai_checkpoint_store_clear_interrupted(AiCheckpointStore *self, GCancellable *cancellable,
                                                         GError **error);

void               ai_checkpoint_store_apply_config(AiCheckpointStore *self, AiConfig *config);
GList             *ai_checkpoint_store_plan_prune(AiCheckpointStore *self, GCancellable *cancellable, GError **error);
void               ai_checkpoint_store_tidy_async(AiCheckpointStore *self, AiConfig *config, GCancellable *cancellable,
                                                  GAsyncReadyCallback callback, gpointer user_data);
gint               ai_checkpoint_store_tidy_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error);
gint               ai_checkpoint_store_prune(AiCheckpointStore *self, GCancellable *cancellable, GError **error);
void               ai_checkpoint_store_prune_async(AiCheckpointStore *self, GCancellable *cancellable,
                                                   GAsyncReadyCallback callback, gpointer user_data);
gint               ai_checkpoint_store_prune_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error);

gint               ai_checkpoint_store_delete_all(AiCheckpointStore *self, GCancellable *cancellable, GError **error);
void               ai_checkpoint_store_delete_all_async(AiCheckpointStore *self, GCancellable *cancellable,
                                                        GAsyncReadyCallback callback, gpointer user_data);
gint               ai_checkpoint_store_delete_all_finish(AiCheckpointStore *self, GAsyncResult *result,
                                                         GError **error);

G_END_DECLS
