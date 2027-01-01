/*
 * ai-project-file.h - What a repository says about working in it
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

#include "vcs/ai-worktrees.h"

G_BEGIN_DECLS

#define AI_PROJECT_FILE_NAME ".ai-glib.yaml"

#define AI_TYPE_PROJECT_SCRIPT (ai_project_script_get_type())
G_DECLARE_FINAL_TYPE(AiProjectScript, ai_project_script, AI, PROJECT_SCRIPT, GObject)

const gchar         *ai_project_script_get_name(AiProjectScript *self);
const gchar * const *ai_project_script_get_argv(AiProjectScript *self);
gchar               *ai_project_script_dup_command_line(AiProjectScript *self);
const gchar         *ai_project_script_get_directory(AiProjectScript *self);
gboolean             ai_project_script_get_run_on_worktree_create(AiProjectScript *self);
gboolean             ai_project_script_get_run_on_settle(AiProjectScript *self);
gboolean             ai_project_script_get_stop_on_settle(AiProjectScript *self);
gboolean             ai_project_script_get_is_approved(AiProjectScript *self);

#define AI_TYPE_PROJECT_FILE (ai_project_file_get_type())
G_DECLARE_FINAL_TYPE(AiProjectFile, ai_project_file, AI, PROJECT_FILE, GObject)

AiProjectFile       *ai_project_file_new_from_data(const gchar *data, gssize length, const gchar *root,
                                                   GError **error);
AiProjectFile       *ai_project_file_load(const gchar *directory, GCancellable *cancellable, GError **error);
void                 ai_project_file_load_async(const gchar *directory, GCancellable *cancellable,
                                                GAsyncReadyCallback callback, gpointer user_data);
AiProjectFile       *ai_project_file_load_finish(GAsyncResult *result, GError **error);

const gchar         *ai_project_file_get_root(AiProjectFile *self);
guint                ai_project_file_get_n_scripts(AiProjectFile *self);
AiProjectScript     *ai_project_file_get_script(AiProjectFile *self, guint index_);
AiProjectScript     *ai_project_file_find_script(AiProjectFile *self, const gchar *name);

void                 ai_project_file_apply_worktree_defaults(AiProjectFile *self, AiWorktreeOptions *options);
const gchar * const *ai_project_file_get_ignored_repositories(AiProjectFile *self);
const gchar         *ai_project_file_get_provider(AiProjectFile *self);
const gchar         *ai_project_file_get_model(AiProjectFile *self);
const gchar         *ai_project_file_get_permission_mode(AiProjectFile *self);
const gchar         *ai_project_file_limit_permission_mode(AiProjectFile *self, const gchar *mode);
const gchar         *ai_project_file_get_preview_url(AiProjectFile *self);

gboolean             ai_project_file_approve(AiProjectFile *self, AiProjectScript *script, GCancellable *cancellable,
                                             GError **error);
void                 ai_project_file_approve_async(AiProjectFile *self, AiProjectScript *script,
                                                   GCancellable *cancellable, GAsyncReadyCallback callback,
                                                   gpointer user_data);
gboolean             ai_project_file_approve_finish(AiProjectFile *self, GAsyncResult *result, GError **error);

GSubprocess         *ai_project_file_spawn(AiProjectFile *self, AiProjectScript *script, GSubprocessFlags flags,
                                           GCancellable *cancellable, GError **error);
void                 ai_project_file_spawn_async(AiProjectFile *self, AiProjectScript *script, GSubprocessFlags flags,
                                                 GCancellable *cancellable, GAsyncReadyCallback callback,
                                                 gpointer user_data);
GSubprocess         *ai_project_file_spawn_finish(AiProjectFile *self, GAsyncResult *result, GError **error);

G_END_DECLS
