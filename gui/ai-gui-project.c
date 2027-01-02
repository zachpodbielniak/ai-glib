/*
 * ai-gui-project.c - Worktrees for conversations, and the project's own scripts
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What is made and what runs is the library's (ai_project_worktree_create(),
 * ai_project_run_event()).  Here is what a person sees of it: what failed,
 * and a question about each script that was not allowed yet, with its whole
 * command.  Allowed is exactly what was shown, as in the scripts panel.
 */

#include <string.h>

#include "ai-gui-hub.h"
#include "ai-gui-i18n.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panel.h"
#include "ai-gui-project.h"
#include "ai-gui-window-private.h"

void
ai_gui_start_free(AiGuiStart *start)
{
	if (start == NULL)
		return;
	g_free(start->branch);
	g_free(start->url);
	g_free(start->title);
	g_free(start->draft);
	g_free(start);
}

/* ================================================================
 * Scripts that wait for a yes
 * ================================================================ */

typedef struct
{
	AiGuiWindow *window;
	GList       *waiting;     /* AiProjectRun; the first is asked about */
} Ask;

static void
ask_free(Ask *ask)
{
	g_object_unref(ask->window);
	g_list_free_full(ask->waiting, g_object_unref);
	g_free(ask);
}

static void ask_next(Ask *ask);

static void
on_ran(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiProjectRun) run = g_task_propagate_pointer(G_TASK(result), &error);
	g_autofree gchar *summary = run != NULL ? ai_project_run_dup_summary(run) : NULL;
	g_autofree gchar *line = summary != NULL ? ai_gui_plain_line(summary) : NULL;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	ai_gui_window_toast(window, "%s", line != NULL ? line : error->message);
}

static void
allow_and_run(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	AiProjectFile *file = ai_project_run_get_file(data);
	AiProjectScript *script = ai_project_run_get_script(data);
	GError *error = NULL;

	if (!ai_project_file_approve(file, script, cancellable, &error))
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, ai_project_run_script(file, script, 0, cancellable), g_object_unref);
}

static void
on_answered(AdwAlertDialog *dialog, const gchar *response, gpointer user_data)
{
	Ask *ask = user_data;
	g_autoptr(AiProjectRun) run = ask->waiting->data;

	/* one answer: the next question has a dialog of its own */
	g_signal_handlers_disconnect_by_data(dialog, ask);
	ask->waiting = g_list_delete_link(ask->waiting, ask->waiting);
	if (g_str_equal(response, "allow"))
	{
		g_autoptr(GTask) task = g_task_new(NULL, ask->window->cancellable, on_ran, g_object_ref(ask->window));

		g_task_set_task_data(task, g_object_ref(run), g_object_unref);
		ai_gui_window_toast(ask->window, _("Running %s…"), ai_project_script_get_name(ai_project_run_get_script(run)));
		g_task_run_in_thread(task, allow_and_run);
	}
	ask_next(ask);
}

/* One question after another.  Takes @ask. */
static void
ask_next(Ask *ask)
{
	AiProjectScript *script;
	AiProjectFile *file;
	AdwDialog *dialog;
	GtkWidget *label;
	g_autofree gchar *name = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *command = NULL;
	g_autofree gchar *shown = NULL;

	if (ask->waiting == NULL || ask->window->leaving)
	{
		ask_free(ask);
		return;
	}
	file = ai_project_run_get_file(ask->waiting->data);
	script = ai_project_run_get_script(ask->waiting->data);
	name = ai_gui_plain_line(ai_project_script_get_name(script));
	command = ai_project_script_dup_command_line(script);
	shown = ai_gui_plain_text(command);
	title = g_strdup_printf(_("Let the project run “%s”?"), name);
	body = g_strdup_printf(_("Its .ai-glib.yaml wants this to run by itself, in %s. It runs as you, with everything you may do. "
		"Allowed is exactly this; you are asked again when it changes."), ai_project_file_get_root(file));
	dialog = adw_alert_dialog_new(title, body);
	label = gtk_label_new(shown);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_set_focusable(label, FALSE);
	gtk_widget_add_css_class(label, "ai-command");
	gtk_widget_add_css_class(label, "ai-monospace");
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), label);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "no", _("Not now"), "allow", _("Allow it, and run it"), NULL);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "no");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "no");
	g_signal_connect(dialog, "response", G_CALLBACK(on_answered), ask);
	adw_dialog_present(dialog, GTK_WIDGET(ask->window));
}

/* @notice is the library's word about what a person has to know of @runs. */
static void
tell(AiGuiWindow *window, GList *runs, const gchar *notice)
{
	Ask *ask;
	GList *l;

	if (notice != NULL)
	{
		g_autofree gchar *line = ai_gui_plain_line(notice);

		ai_gui_window_toast(window, "%s", line);
	}
	ask = g_new0(Ask, 1);
	ask->window = g_object_ref(window);
	for (l = runs; l != NULL; l = l->next)
		if (ai_project_run_get_state(l->data) == AI_PROJECT_RUN_WAITING)
			ask->waiting = g_list_append(ask->waiting, g_object_ref(l->data));
	ask_next(ask);
}

/* ================================================================
 * A conversation in a worktree
 * ================================================================ */

typedef struct
{
	AiGuiWindow *window;
	AiWorktrees *worktrees;
	AiGuiStart  *start;
} Making;

static void
making_free(gpointer data)
{
	Making *making = data;

	g_object_unref(making->window);
	g_object_unref(making->worktrees);
	ai_gui_start_free(making->start);
	g_free(making);
}

static void
on_made(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Making *making = user_data;
	AiGuiWindow *self = making->window;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiProjectWorktree) made = ai_project_worktree_create_finish(result, &error);
	g_autofree gchar *notice = NULL;
	AiGuiSession *session;
	GList *l;

	if (made == NULL || self->leaving)
	{
		if (made == NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			ai_gui_window_toast(self, _("No worktree was made: %s"), error->message);
		making_free(making);
		return;
	}
	session = ai_gui_window_new_session(self, ai_project_worktree_get_directory(made), NULL, NULL);
	if (session == NULL)
	{
		making_free(making);
		return;
	}
	if (making->start->url != NULL)
		ai_thread_add_link(ai_gui_session_get_thread(session), making->start->url, "assigned", making->start->title, NULL);
	if (making->start->draft != NULL)
		ai_gui_session_set_draft(session, making->start->draft, -1, NULL);
	/* whose they are, so that they are cleaned up with it and not before */
	for (l = ai_project_worktree_get_worktrees(made); l != NULL; l = l->next)
	{
		g_autoptr(AiWorktrees) of = ai_worktrees_new(ai_worktree_get_path(l->data));

		ai_worktrees_mark_async(of, ai_worktree_get_path(l->data), ai_gui_session_get_id(session), FALSE, NULL, NULL, NULL);
	}
	notice = ai_project_worktree_dup_notice(made);
	if (notice == NULL)
	{
		AiWorktree *worktree = ai_project_worktree_get_worktree(made);

		if (worktree != NULL && ai_worktree_get_warning(worktree) != NULL)
			ai_gui_window_toast(self, "%s", ai_worktree_get_warning(worktree));
		else if (worktree != NULL)
			ai_gui_window_toast(self, _("On branch %s in %s"), ai_worktree_get_branch(worktree), ai_project_worktree_get_directory(made));
	}
	tell(self, ai_project_worktree_get_runs(made), notice);
	making_free(making);
}

/* Takes @making. */
static void
make(Making *making, gboolean all)
{
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();

	g_object_set(options, "all-repositories", all, NULL);
	if (making->start->branch != NULL && *making->start->branch != '\0')
		g_object_set(options, "branch", making->start->branch, NULL);
	ai_gui_window_toast(making->window, "%s", _("Making a worktree, and what the project runs in a new one…"));
	ai_project_worktree_create_async(making->worktrees, options, making->window->cancellable, on_made, making);
}

static void
on_which(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	Making **making = user_data;

	if (value != NULL)
		make(g_steal_pointer(making), g_str_equal(value, "all"));
}

static void
which_free(gpointer data)
{
	Making **making = data;

	if (*making != NULL)
		making_free(*making);
	g_free(making);
}

/* Several repositories are one project: of which is asked, since one of
 * all is as many branches. */
static void
on_repositories(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Making *making = user_data;
	g_autolist(AiRepository) all = ai_repository_set_list_finish(AI_REPOSITORY_SET(source), result, NULL);
	g_autoptr(GString) names = g_string_new(NULL);
	gboolean own = FALSE;
	guint n = 0;
	GList *l;

	if (making->window->leaving)
	{
		making_free(making);
		return;
	}
	for (l = all; l != NULL; l = l->next)
	{
		const gchar *name = ai_repository_get_name(l->data);
		gboolean is_own = g_str_equal(name, ".");

		if (ai_repository_get_is_submodule(l->data))
			continue;
		n++;
		own = own || is_own;
		g_string_append_printf(names, "%s%s", names->len > 0 ? ", " : "", is_own ? _("the project's own") : name);
	}
	if (n < 2)
	{
		/* A folder that holds one repository and is none needs all of them. */
		make(making, n > 0 && !own);
		return;
	}
	{
		Making **held = g_new0(Making *, 1);
		g_autofree gchar *every = g_strdup_printf(_("Of every repository (%u)"), n);
		g_autofree gchar *about = ai_gui_plain_line(names->str);
		GList *list = NULL;

		*held = making;
		if (own)
			list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, _("Of the project's own repository"), NULL, "one"));
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, every, about, "all"));
		ai_minibuffer_read(ai_gui_window_get_minibuffer(making->window), "worktree-of", _("A worktree:"), NULL, list, TRUE,
			on_which, held, which_free);
		g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
	}
}

void
ai_gui_project_start(AiGuiWindow *window, const gchar *directory, AiGuiStart *start)
{
	AiConfig *config;
	g_autofree gchar *location = NULL;
	g_autoptr(AiRepositorySet) set = NULL;
	Making *making;

	g_return_if_fail(AI_GUI_IS_WINDOW(window));
	g_return_if_fail(directory != NULL);

	config = ai_gui_hub_get_config(ai_gui_window_get_hub(window));
	location = ai_config_dup_worktree_location(config);
	making = g_new0(Making, 1);
	making->window = g_object_ref(window);
	making->start = start;
	making->worktrees = g_object_new(AI_TYPE_WORKTREES, "directory", directory, "root", location,
		"branch-prefix", ai_config_get_worktree_branch_prefix(config), NULL);
	set = ai_repository_set_new(directory, NULL, NULL);
	ai_repository_set_list_async(set, window->cancellable, on_repositories, making);
}

/* ================================================================
 * Settled
 * ================================================================ */

static void
on_settled(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;
	g_autoptr(GError) error = NULL;
	g_autolist(AiProjectRun) runs = ai_project_run_event_finish(result, &error);
	g_autofree gchar *notice = ai_project_runs_dup_notice(runs);

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || window->leaving)
		return;
	tell(window, runs, error != NULL ? error->message : notice);
}

void
ai_gui_project_settled(AiGuiWindow *window, AiGuiSession *session)
{
	const gchar *directory;
	guint stopped;

	g_return_if_fail(AI_GUI_IS_WINDOW(window));

	directory = ai_gui_session_get_working_directory(session);
	if (directory == NULL || !g_path_is_absolute(directory))
		return;
	stopped = ai_gui_scripts_stop_on_settle(session);
	if (stopped > 0)
		ai_gui_window_toast(window, ngettext_gui("%u project script is being stopped", "%u project scripts are being stopped", stopped), stopped);
	ai_project_run_event_async(directory, AI_PROJECT_EVENT_SETTLED, 0, window->cancellable, on_settled, g_object_ref(window));
}
