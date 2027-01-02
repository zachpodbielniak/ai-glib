/*
 * ai-tui-project.h - Worktrees for sessions, and the project's own scripts
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What is made and what runs is the library's (ai_project_worktree_create(),
 * ai_project_run_event()).  Here is what a person sees of it: what ran, what
 * failed, and the question about each script they have not allowed yet, with
 * its whole command.  A script in a page's list (project-scripts) is the
 * same script and the same permission.
 */

#pragma once

#include "ai-tui-app.h"

/* Somebody is answering something else, or is in the middle of a key. */
static gboolean
minibuffer_is_taken(App *app)
{
	AiMinibufferState state = ai_minibuffer_get_state(app->minibuffer);

	return state == AI_MINIBUFFER_PROMPT || state == AI_MINIBUFFER_ECHO;
}

/* ================================================================
 * Scripts that wait
 * ================================================================ */

typedef struct
{
	Session      *session;
	AiProjectRun *run;
	GList        *rest;      /* AiProjectRun, to be asked about next */
} ScriptQuestion;

static void
script_question_free(gpointer data)
{
	ScriptQuestion *question = data;

	session_unref(question->session);
	g_clear_object(&question->run);
	g_list_free_full(question->rest, g_object_unref);
	g_free(question);
}

static void scripts_ask(Session *s, GList *waiting);

static void
on_allowed_script_ran(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiProjectRun) run = g_task_propagate_pointer(G_TASK(result), &error);

	s->app->busy_work--;
	if (s->app->running)
	{
		g_autofree gchar *summary = run != NULL ? ai_project_run_dup_summary(run) : NULL;

		say(s, "%s", run != NULL ? summary : error->message);
		app_schedule_redraw(s->app);
	}
	session_unref(s);
}

static void
allow_and_run(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	AiProjectRun *waiting = data;
	g_autoptr(GError) error = NULL;

	if (!ai_project_file_approve(ai_project_run_get_file(waiting), ai_project_run_get_script(waiting), cancellable, &error))
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, ai_project_run_script(ai_project_run_get_file(waiting),
			ai_project_run_get_script(waiting), 0, cancellable), g_object_unref);
}

static void
on_script_answered(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	ScriptQuestion *question = user_data;
	Session *s = question->session;
	GList *rest = g_steal_pointer(&question->rest);

	if (g_strcmp0(value, "yes") == 0)
	{
		g_autoptr(GTask) task = g_task_new(NULL, s->app->cancel, on_allowed_script_ran, session_ref(s));

		g_task_set_check_cancellable(task, FALSE);
		g_task_set_task_data(task, g_object_ref(question->run), g_object_unref);
		s->app->busy_work++;
		app_message(s->app, "Running %s...", ai_project_script_get_name(ai_project_run_get_script(question->run)));
		g_task_run_in_thread(task, allow_and_run);
	}
	/* A question put away is a no to all of them; the page has them still. */
	if (value != NULL)
		scripts_ask(s, rest);
	else
		g_list_free_full(rest, g_object_unref);
}

/* Takes @waiting. One question after another, unless one is open already. */
static void
scripts_ask(Session *s, GList *waiting)
{
	ScriptQuestion *question;
	AiProjectScript *script;
	g_autofree gchar *command = NULL;
	g_autofree gchar *clean = NULL;
	g_autofree gchar *prompt = NULL;
	GList *list = NULL;

	if (waiting == NULL)
		return;
	if (!s->app->interactive || minibuffer_is_taken(s->app))
	{
		g_list_free_full(waiting, g_object_unref);
		return;
	}
	question = g_new0(ScriptQuestion, 1);
	question->session = session_ref(s);
	question->run = waiting->data;
	question->rest = g_list_delete_link(waiting, waiting);
	script = ai_project_run_get_script(question->run);
	command = ai_project_script_dup_command_line(script);
	clean = ai_tui_clean_line(command);
	prompt = g_strdup_printf("The project wants to run %s here. Allow exactly this, now and next time?\n%s",
		ai_project_script_get_name(script), clean);
	list = add_candidate(list, AI_CANDIDATE_PLAIN, "No", NULL, "no");
	list = add_candidate(list, AI_CANDIDATE_PLAIN, "Yes, allow exactly this, and run it", "asked again when the command or a file it names changes", "yes");
	ai_minibuffer_read(s->app->minibuffer, NULL, prompt, NULL, list, TRUE, on_script_answered, question, script_question_free);
	free_candidates(list);
}

/*
 * scripts_tell:
 * @runs: (element-type AiProjectRun) (nullable): what became of them
 * @notice: (nullable): what the library says a person has to know
 *
 * Says it in the session, and asks about the ones that wait.
 */
static void
scripts_tell(Session *s, GList *runs, const gchar *notice)
{
	GList *waiting = NULL, *l;

	if (notice != NULL)
	{
		g_autofree gchar *how = how_to(s->app, "project-scripts");

		for (l = runs; l != NULL; l = l->next)
			if (ai_project_run_get_state(l->data) == AI_PROJECT_RUN_WAITING)
				waiting = g_list_append(waiting, g_object_ref(l->data));
		if (waiting != NULL)
			say(s, "%s\n%s shows the project's scripts.", notice, how);
		else
			say(s, "%s", notice);
	}
	scripts_ask(s, waiting);
}

/* ================================================================
 * Settling
 * ================================================================ */

static void
on_settle_scripts(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autolist(AiProjectRun) runs = ai_project_run_event_finish(result, &error);

	s->app->busy_work--;
	if (s->app->running)
	{
		g_autofree gchar *notice = error != NULL ? g_strdup(error->message) : ai_project_runs_dup_notice(runs);

		scripts_tell(s, runs, notice);
		app_schedule_redraw(s->app);
	}
	session_unref(s);
}

/* A session was settled: its dev server is told to stop, and the scripts
 * the project has for that moment run. */
static void
scripts_settle(App *app, AiThread *thread)
{
	const gchar *directory = ai_thread_get_field(thread, "directory");
	guint stopped;

	if (directory == NULL || !g_path_is_absolute(directory))
		return;
	stopped = ai_tui_scripts_stop_on_settle(directory);
	if (stopped > 0)
		say(app->s, "%u project script%s told to stop", stopped, stopped == 1 ? " was" : "s were");
	app->busy_work++;
	ai_project_run_event_async(directory, AI_PROJECT_EVENT_SETTLED, 0, app->cancel, on_settle_scripts, session_ref(app->s));
}

/* ================================================================
 * A session in a worktree
 * ================================================================ */

typedef struct
{
	Session         *session;
	AiWorktrees     *worktrees;
	gchar           *branch;
} WorktreeAsk;

static void
worktree_ask_free(gpointer data)
{
	WorktreeAsk *ask = data;

	session_unref(ask->session);
	g_clear_object(&ask->worktrees);
	g_free(ask->branch);
	g_free(ask);
}

static void
on_worktree_made(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiProjectWorktree) made = ai_project_worktree_create_finish(result, &error);

	s->app->busy_work--;
	if (s->app->running)
	{
		if (made == NULL)
			app_message(s->app, "No worktree: %s", error->message);
		else
			session_start_made(s->app, made);
	}
	session_unref(s);
}

static void
worktree_make(WorktreeAsk *ask, gboolean all)
{
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	App *app = ask->session->app;

	g_object_set(options, "all-repositories", all, NULL);
	if (ask->branch != NULL && *ask->branch != '\0')
		g_object_set(options, "branch", ask->branch, NULL);
	app_message(app, "Making a worktree, and what the project runs in a new one...");
	app->busy_work++;
	ai_project_worktree_create_async(ask->worktrees, options, app->cancel, on_worktree_made, session_ref(ask->session));
}

static void
on_which_repositories(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		worktree_make(user_data, g_str_equal(value, "all"));
}

/* Several repositories are one project: of which is asked, since one of
 * all is as many branches. */
static void
on_repositories(GObject *source, GAsyncResult *result, gpointer user_data)
{
	WorktreeAsk *ask = user_data;
	App *app = ask->session->app;
	g_autolist(AiRepository) all = ai_repository_set_list_finish(AI_REPOSITORY_SET(source), result, NULL);
	g_autoptr(GString) names = g_string_new(NULL);
	g_autofree gchar *clean = NULL;
	g_autofree gchar *every = NULL;
	GList *list = NULL, *l;
	gboolean own = FALSE;
	guint n = 0;

	app->busy_work--;
	for (l = all; l != NULL; l = l->next)
	{
		if (ai_repository_get_is_submodule(l->data))
			continue;
		n++;
		own = own || g_str_equal(ai_repository_get_name(l->data), ".");
		g_string_append_printf(names, "%s%s", names->len > 0 ? ", " : "",
			g_str_equal(ai_repository_get_name(l->data), ".") ? "the project's own" : ai_repository_get_name(l->data));
	}
	if (!app->running || n < 2 || minibuffer_is_taken(app))
	{
		/* A folder that holds one repository and is none needs all of them. */
		if (app->running)
			worktree_make(ask, n > 0 && !own);
		worktree_ask_free(ask);
		return;
	}
	clean = ai_tui_clean_line(names->str);
	every = g_strdup_printf("Of every repository (%u)", n);
	if (own)
		list = add_candidate(list, AI_CANDIDATE_PLAIN, "Of the project's own repository", NULL, "one");
	list = add_candidate(list, AI_CANDIDATE_PLAIN, every, clean, "all");
	ai_minibuffer_read(app->minibuffer, NULL, "A worktree:", NULL, list, TRUE, on_which_repositories, ask, worktree_ask_free);
	free_candidates(list);
	app_schedule_redraw(app);
}

static void
session_start_in_worktree(Session *s, const gchar *branch)
{
	App *app = s->app;
	const gchar *directory = ai_conversation_get_working_directory(s->conversation);
	g_autofree gchar *root = ai_config_dup_worktree_location(app->config);
	g_autoptr(AiRepositorySet) set = ai_repository_set_new(directory, NULL, NULL);
	WorktreeAsk *ask = g_new0(WorktreeAsk, 1);

	ask->session = session_ref(s);
	ask->branch = g_strdup(branch);
	ask->worktrees = g_object_new(AI_TYPE_WORKTREES, "directory", directory,
		"root", root, "branch-prefix", ai_config_get_worktree_branch_prefix(app->config), NULL);
	app->busy_work++;
	ai_repository_set_list_async(set, app->cancel, on_repositories, ask);
}
