/*
 * ai-project-run.h - A project's own scripts, run to their end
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

#include "vcs/ai-project-file.h"

G_BEGIN_DECLS

/* How long one script has, in seconds. */
#define AI_PROJECT_RUN_TIMEOUT (600)

/**
 * AiProjectEvent:
 * @AI_PROJECT_EVENT_WORKTREE_CREATED: a worktree was made: the scripts with
 *   `run-on-worktree-create`
 * @AI_PROJECT_EVENT_SETTLED: a session was settled: those with
 *   `run-on-settle`
 *
 * What makes a project's scripts run by themselves.
 */
typedef enum
{
	AI_PROJECT_EVENT_WORKTREE_CREATED = 0,
	AI_PROJECT_EVENT_SETTLED
} AiProjectEvent;

/**
 * AiProjectRunState:
 * @AI_PROJECT_RUN_DONE: it ran and ended with status 0
 * @AI_PROJECT_RUN_WAITING: it was not started: nobody approved it as it is
 *   now
 * @AI_PROJECT_RUN_FAILED: it could not be started, or ended otherwise
 * @AI_PROJECT_RUN_TIMED_OUT: it was still going when its time was up, and
 *   was stopped with everything it had started
 * @AI_PROJECT_RUN_CANCELLED: it was stopped, or not started, by a cancel
 *
 * What became of one script.
 */
typedef enum
{
	AI_PROJECT_RUN_DONE = 0,
	AI_PROJECT_RUN_WAITING,
	AI_PROJECT_RUN_FAILED,
	AI_PROJECT_RUN_TIMED_OUT,
	AI_PROJECT_RUN_CANCELLED
} AiProjectRunState;

#define AI_TYPE_PROJECT_RUN (ai_project_run_get_type())
G_DECLARE_FINAL_TYPE(AiProjectRun, ai_project_run, AI, PROJECT_RUN, GObject)

AiProjectFile     *ai_project_run_get_file(AiProjectRun *self);
AiProjectScript   *ai_project_run_get_script(AiProjectRun *self);
AiProjectRunState  ai_project_run_get_state(AiProjectRun *self);
gint               ai_project_run_get_exit_status(AiProjectRun *self);
const gchar       *ai_project_run_get_output(AiProjectRun *self);
gboolean           ai_project_run_get_is_truncated(AiProjectRun *self);
gchar             *ai_project_run_dup_summary(AiProjectRun *self);

AiProjectRun      *ai_project_run_script(AiProjectFile *file, AiProjectScript *script, guint timeout,
                                         GCancellable *cancellable);
void               ai_project_run_script_async(AiProjectFile *file, AiProjectScript *script, guint timeout,
                                               GCancellable *cancellable, GAsyncReadyCallback callback,
                                               gpointer user_data);
AiProjectRun      *ai_project_run_script_finish(GAsyncResult *result, GError **error);

GList             *ai_project_run_event(const gchar *directory, AiProjectEvent event, guint timeout,
                                        GCancellable *cancellable, GError **error);
void               ai_project_run_event_async(const gchar *directory, AiProjectEvent event, guint timeout,
                                              GCancellable *cancellable, GAsyncReadyCallback callback,
                                              gpointer user_data);
GList             *ai_project_run_event_finish(GAsyncResult *result, GError **error);

gchar             *ai_project_runs_dup_notice(GList *runs);

G_END_DECLS
