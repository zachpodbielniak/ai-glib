/*
 * ai-gui-actions.c - What the person can do in the window
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One handler for each action, whatever it was run by: a key, M-x, the
 * palette, a button, a menu, a slash command or `:`. Without an argument
 * a handler asks in the minibuffer; with one it does it at once. The
 * conversation's own actions and the panels' are registered after these
 * and win over them.
 */

#include <string.h>

#include "core/ai-theme.h"

#include "ai-gui-commands.h"
#include "ai-gui-hooks.h"
#include "ai-gui-i18n.h"
#include "ai-gui-prefs.h"
#include "ai-gui-style.h"
#include "ai-gui-uri.h"
#include "ai-gui-window-private.h"
#include "ai-gui-work.h"

#define STORE(self)    (ai_gui_hub_get_store((self)->hub))
#define SETTINGS(self) (ai_gui_hub_get_settings((self)->hub))
#define MB(self)       (ai_gui_keys_get_minibuffer((self)->keys))

static void say(AiGuiWindow *self, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

static void
say(AiGuiWindow *self, const gchar *format, ...)
{
	g_autofree gchar *text = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	ai_minibuffer_message(MB(self), text);
}

static void
free_candidates(GList *list)
{
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
}

static GList *
copy_sessions(GList *list)
{
	GList *copy = g_list_copy(list);

	g_list_foreach(copy, (GFunc)(void (*)(void))g_object_ref, NULL);
	return copy;
}

/* The open session on screen, or NULL after saying so. */
static AiGuiSession *
need_session(AiGuiWindow *self)
{
	AiGuiSession *session = ai_gui_window_get_session(self);

	if (session != NULL && ai_gui_session_get_open(session))
		return session;
	say(self, "%s", _("No conversation is open."));
	return NULL;
}

/* ================================================================
 * Choosing a session
 * ================================================================ */

static AiCandidate *
session_candidate(AiGuiSession *session)
{
	g_autofree gchar *project = ai_project_label_for_path(ai_gui_session_get_project(session));
	g_autofree gchar *when = ai_gui_format_relative_time(ai_gui_session_get_updated_at(session));
	const gchar *state = ai_gui_session_state_label(ai_gui_session_get_state(session));
	g_autofree gchar *detail = g_strdup_printf("%s · %s%s%s", project, state != NULL ? _(state) : "",
		state != NULL ? " · " : "", when);
	AiCandidate *candidate = ai_candidate_new(AI_CANDIDATE_SESSION, ai_gui_session_get_title(session), detail,
		ai_gui_session_get_id(session));

	switch (ai_gui_session_get_state(session))
	{
		case AI_GUI_SESSION_WAITING:
			ai_candidate_set_icon(candidate, "dialog-question-symbolic");
			break;
		case AI_GUI_SESSION_FAILED:
			ai_candidate_set_icon(candidate, "dialog-error-symbolic");
			break;
		case AI_GUI_SESSION_WORKING:
			ai_candidate_set_icon(candidate, "media-playback-start-symbolic");
			break;
		case AI_GUI_SESSION_IDLE:
		default:
			ai_candidate_set_icon(candidate, ai_gui_session_get_pinned(session) ? "view-pin-symbolic"
				: "chat-message-new-symbolic");
			break;
	}
	return candidate;
}

static gint
compare_recent(gconstpointer a, gconstpointer b)
{
	AiGuiSession *first = (AiGuiSession *)a;
	AiGuiSession *second = (AiGuiSession *)b;
	gint urgent = (ai_gui_session_get_state(second) == AI_GUI_SESSION_WAITING) -
		(ai_gui_session_get_state(first) == AI_GUI_SESSION_WAITING);

	if (urgent != 0)
		return urgent;
	return ai_gui_session_get_updated_at(first) > ai_gui_session_get_updated_at(second) ? -1
		: ai_gui_session_get_updated_at(first) < ai_gui_session_get_updated_at(second) ? 1 : 0;
}

/* What waits first, then by when it was touched. Without the one on
 * screen: the key and Enter go back to the one before. */
static GList *
session_candidates(AiGuiWindow *self)
{
	g_autoptr(GList) sessions = NULL;
	AiGuiSession *current = ai_gui_window_get_session(self);
	GList *out = NULL;
	GList *iter;
	guint i;

	for (i = 0; i < ai_gui_session_store_get_n_sessions(STORE(self)); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(STORE(self), i);

		if (session != current && ai_gui_session_get_lifecycle(session) != AI_THREAD_ARCHIVED)
			sessions = g_list_prepend(sessions, session);
	}
	sessions = g_list_sort(sessions, compare_recent);
	for (iter = sessions; iter != NULL; iter = iter->next)
		out = g_list_prepend(out, session_candidate(iter->data));
	return g_list_reverse(out);
}

/* By id, or by the title as a person types it. */
static AiGuiSession *
find_session(AiGuiWindow *self, const gchar *words)
{
	AiGuiSession *best = ai_gui_session_store_lookup(STORE(self), words);
	gint best_score = 0;
	guint i;

	if (best != NULL)
		return best;
	for (i = 0; i < ai_gui_session_store_get_n_sessions(STORE(self)); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(STORE(self), i);
		gint score = 0;

		if (ai_fuzzy_match(words, ai_gui_session_get_title(session), &score, NULL, NULL) &&
			(best == NULL || score > best_score))
		{
			best = session;
			best_score = score;
		}
	}
	return best;
}

static void
on_session_answer(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = value != NULL ? find_session(self, value) : NULL;

	g_clear_object(&self->searching);
	if (session != NULL)
		ai_gui_window_show_session(self, session, TRUE);
}

/* Going through the list shows those that are open already. The others
 * would have to be opened for a look, which starts things. */
static void
on_session_preview(const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	const gchar *id = candidate != NULL ? ai_candidate_get_value(candidate)
		: g_object_get_data(G_OBJECT(self), "ai-before");
	AiGuiSession *session = id != NULL ? ai_gui_session_store_lookup(STORE(self), id) : NULL;

	if (session != NULL && ai_gui_session_get_open(session) && !ai_gui_window_get_dashboard(self))
		ai_gui_pane_set_session(self->pane, session, FALSE);
}

static void
ask_session(AiGuiWindow *self, const gchar *name, const gchar *prompt, AiPromptDoneFunc done)
{
	AiGuiSession *current = ai_gui_window_get_session(self);
	GList *list = session_candidates(self);

	g_object_set_data_full(G_OBJECT(self), "ai-before",
		current != NULL ? g_strdup(ai_gui_session_get_id(current)) : NULL, g_free);
	ai_minibuffer_read(MB(self), name, prompt, NULL, list, TRUE, done, self, NULL);
	free_candidates(list);
}

static void
do_switch_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (argument != NULL)
	{
		AiGuiSession *session = find_session(self, argument);

		if (session != NULL)
			ai_gui_window_show_session(self, session, TRUE);
		else
			say(self, _("No session is called \"%s\"."), argument);
		return;
	}
	ask_session(self, "switch-session", _("Switch to session:"), on_session_answer);
	/* Only where nothing else is on screen that it would take away. */
	if (self->panes->len == 1)
		ai_minibuffer_set_preview_func(MB(self), on_session_preview, self, NULL);
}

static void
do_next_waiting(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *next = ai_gui_session_store_next_waiting(STORE(self), ai_gui_window_get_session(self));

	if (next != NULL)
		ai_gui_window_show_session(self, next, TRUE);
	else
		say(self, "%s", _("Nothing is waiting for you."));
}

static void
step_session(AiGuiWindow *self, gint direction, const gchar *argument)
{
	AiGuiSession *at = ai_gui_window_get_session(self);
	guint n = argument != NULL ? (guint)CLAMP(g_ascii_strtoll(argument, NULL, 10), 1, 1000) : 1;
	g_autoptr(AiGuiSidebarModel) own = NULL;
	AiGuiSidebarModel *model = self->model;

	if (model == NULL)
		model = own = ai_gui_sidebar_model_new(STORE(self));
	while (n-- > 0)
		at = ai_gui_sidebar_model_step(model, at, direction);
	if (at != NULL)
		ai_gui_window_show_session(self, at, TRUE);
}

static void
do_next_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	step_session(user_data, 1, argument);
}

static void
do_previous_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	step_session(user_data, -1, argument);
}

/* ---- Searching all of them ---- */

static void
on_hits(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;
	GList *hits = ai_thread_index_search_finish(AI_THREAD_INDEX(source), result, &error);
	GList *list = NULL;
	GList *iter;
	guint n = 0;

	if (error != NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) && self->keys != NULL)
			say(self, "%s", error->message);
		return;
	}
	if (self->keys == NULL || g_strcmp0(ai_minibuffer_get_name(MB(self)), "search-sessions") != 0)
	{
		g_list_free_full(hits, g_object_unref);
		return;
	}
	for (iter = hits; iter != NULL; iter = iter->next, n++)
	{
		AiThreadHit *hit = iter->data;
		const gchar *title = ai_thread_hit_get_title(hit);
		const gchar *snippet = ai_thread_hit_get_snippet(hit);
		g_autofree gchar *when = ai_gui_format_relative_time(ai_thread_hit_get_updated(hit) / G_USEC_PER_SEC);
		g_autofree gchar *detail = g_strdup_printf("%s%s%s", when, snippet != NULL && *snippet != '\0' ? " · " : "",
			snippet != NULL ? snippet : "");

		list = g_list_prepend(list, ai_candidate_new(AI_CANDIDATE_MESSAGE,
			title != NULL && *title != '\0' ? title : _("Untitled"), detail, ai_thread_hit_get_id(hit)));
	}
	list = g_list_reverse(list);
	/* "": they match already, in the order of the search */
	ai_minibuffer_set_candidates(MB(self), list, "");
	{
		g_autofree gchar *note = n == 0 ? g_strdup(_("Nothing found"))
			: g_strdup_printf(ngettext_gui("%u session", "%u sessions", n), n);

		ai_minibuffer_set_note(MB(self), note);
	}
	free_candidates(list);
	g_list_free_full(hits, g_object_unref);
}

static void
search_sessions_now(AiGuiWindow *self)
{
	if (g_strcmp0(ai_minibuffer_get_name(MB(self)), "search-sessions") != 0)
		return;
	if (self->searching != NULL)
		g_cancellable_cancel(self->searching);
	g_clear_object(&self->searching);
	self->searching = g_cancellable_new();
	ai_thread_index_search_async(ai_gui_session_store_get_index(STORE(self)), ai_minibuffer_get_input(MB(self)),
		50, self->searching, on_hits, g_object_ref(self));
}

static void
on_index_updated(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;

	if (ai_thread_index_update_finish(AI_THREAD_INDEX(source), result, &error) > 0 && self->keys != NULL)
		search_sessions_now(self);
	else if (error != NULL)
		g_debug("ai-gui: the search index: %s", error->message);
}

static void
on_search_input(AiMinibuffer *minibuffer, const gchar *input, gpointer user_data)
{
	search_sessions_now(user_data);
}

static void
do_search_sessions(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	guint i;

	/* What is being typed is searched as well. */
	for (i = 0; i < self->panes->len; i++)
		ai_gui_pane_keep_draft(g_ptr_array_index(self->panes, i));
	ai_minibuffer_read(MB(self), "search-sessions", _("Search every session:"), argument, NULL, TRUE,
		on_session_answer, self, NULL);
	ai_minibuffer_set_note(MB(self),
		_("Words anywhere in title, branch, project or conversation; \"together\", project:name, after:7d, is:archived"));
	ai_thread_index_update_async(ai_gui_session_store_get_index(STORE(self)), self->cancellable, on_index_updated,
		g_object_ref(self));
	search_sessions_now(self);
}

/* ================================================================
 * Sessions, one or several
 * ================================================================ */

static void
do_new_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);
	const gchar *project = self->model != NULL ? ai_gui_sidebar_model_get_project(self->model) : NULL;
	g_autofree gchar *path = NULL;

	if (argument != NULL)
		path = ai_minibuffer_expand_path(argument,
			session != NULL ? ai_gui_session_get_working_directory(session) : NULL);
	else if (project != NULL && (session == NULL || g_strcmp0(ai_gui_session_get_project(session), project) != 0))
	{
		/* One project is on show: a new session belongs to it. */
		AiGuiSession *first = ai_gui_sidebar_model_step(self->model, NULL, 1);

		path = g_strdup(first != NULL ? ai_gui_session_get_working_directory(first) : project);
	}
	ai_gui_window_new_session(self, path, NULL, NULL);
}

static void
on_worktree_made(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiWorktree) worktree = ai_worktrees_create_finish(AI_WORKTREES(source), result, &error);
	AiGuiSession *session;

	if (worktree == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			ai_gui_window_toast(self, _("No worktree was made: %s"), error->message);
		return;
	}
	session = ai_gui_window_new_session(self, ai_worktree_get_path(worktree), NULL, NULL);
	if (session == NULL)
		return;
	{
		const gchar *url = g_object_get_data(G_OBJECT(source), "ai-link");

		if (url != NULL)
		{
			ai_thread_add_link(ai_gui_session_get_thread(session), url, "assigned",
				g_object_get_data(G_OBJECT(source), "ai-link-title"), NULL);
			ai_gui_session_set_draft(session, g_object_get_data(G_OBJECT(source), "ai-draft"), -1, NULL);
		}
	}
	/* whose it is, so that it is cleaned up with it and not before */
	ai_worktrees_mark_async(AI_WORKTREES(source), ai_worktree_get_path(worktree), ai_gui_session_get_id(session),
		FALSE, NULL, NULL, NULL);
	if (ai_worktree_get_warning(worktree) != NULL)
		ai_gui_window_toast(self, "%s", ai_worktree_get_warning(worktree));
	else
		say(self, _("On branch %s in %s"), ai_worktree_get_branch(worktree), ai_worktree_get_path(worktree));
}

static AiWorktrees *
make_worktree(AiGuiWindow *self, const gchar *branch)
{
	AiConfig *config = ai_gui_hub_get_config(self->hub);
	AiGuiSession *session = ai_gui_window_get_session(self);
	g_autofree gchar *from = g_strdup(g_object_get_data(G_OBJECT(self), "ai-worktree-from"));
	g_autofree gchar *location = ai_config_dup_worktree_location(config);
	g_autoptr(AiWorktrees) worktrees = NULL;
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();

	g_object_set_data(G_OBJECT(self), "ai-worktree-from", NULL);
	if (from == NULL && session != NULL)
		from = g_strdup(ai_gui_session_get_working_directory(session));
	if (from == NULL)
	{
		say(self, "%s", _("Open a project first."));
		return NULL;
	}
	worktrees = ai_worktrees_new(from);
	if (location != NULL)
		g_object_set(worktrees, "root", location, NULL);
	g_object_set(worktrees, "branch-prefix", ai_config_get_worktree_branch_prefix(config), NULL);
	if (branch != NULL && *branch != '\0')
		g_object_set(options, "branch", branch, NULL);
	say(self, "%s", _("Making a worktree…"));
	ai_worktrees_create_async(worktrees, options, self->cancellable, on_worktree_made, g_object_ref(self));
	return worktrees;    /* kept by what was asked of it */
}

void
ai_gui_window_work_in_worktree(AiGuiWindow *self, const gchar *title, const gchar *url, const gchar *draft)
{
	g_autofree gchar *words = NULL;
	g_autofree gchar *branch = NULL;
	AiWorktrees *worktrees;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));
	words = ai_text_generator_local(AI_TEXT_BRANCH, title);
	if (words != NULL)
		branch = g_strconcat(ai_config_get_worktree_branch_prefix(ai_gui_hub_get_config(self->hub)), words, NULL);
	worktrees = make_worktree(self, branch);
	if (worktrees == NULL)
		return;
	g_object_set_data_full(G_OBJECT(worktrees), "ai-link", g_strdup(url), g_free);
	g_object_set_data_full(G_OBJECT(worktrees), "ai-link-title", g_strdup(title), g_free);
	g_object_set_data_full(G_OBJECT(worktrees), "ai-draft", g_strdup(draft), g_free);
}

static void
on_worktree_branch(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		make_worktree(user_data, value);
	else
		g_object_set_data(G_OBJECT(user_data), "ai-worktree-from", NULL);
}

static void
do_new_session_worktree(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GtkWidget *composer = ai_gui_window_get_composer(self);
	g_autofree gchar *draft = NULL;
	g_autofree gchar *suggestion = NULL;
	GList *list = NULL;

	if (argument != NULL)
	{
		make_worktree(self, argument);
		return;
	}
	draft = composer != NULL ? ai_gui_composer_get_text(AI_GUI_COMPOSER(composer)) : NULL;
	if (draft != NULL && *draft != '\0')
		suggestion = ai_text_generator_local(AI_TEXT_BRANCH, draft);
	if (suggestion != NULL)
	{
		g_autofree gchar *branch = g_strconcat(
			ai_config_get_worktree_branch_prefix(ai_gui_hub_get_config(self->hub)), suggestion, NULL);

		list = g_list_append(NULL, ai_candidate_new(AI_CANDIDATE_BRANCH, branch, _("from what is in the draft"), branch));
	}
	ai_minibuffer_read(MB(self), "new-worktree", _("New branch (empty for a generated name):"), NULL, list, FALSE,
		on_worktree_branch, self, NULL);
	ai_minibuffer_set_prefer_input(MB(self), TRUE);
	free_candidates(list);
}

static void
on_session_ended(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;

	if (!self->leaving && self->hub != NULL)
		ai_gui_session_store_save(STORE(self), AI_GUI_SESSION(source));
}

/* Ends what runs for it. It stays in the list and opens again. */
static void
do_close_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	g_autolist(AiGuiSession) targets = ai_gui_window_dup_targets(self);
	GList *iter;

	for (iter = targets; iter != NULL; iter = iter->next)
	{
		AiGuiSession *session = iter->data;
		gboolean loops = ai_gui_session_get_open(session) && ai_gui_session_has_loops(session);

		if (session == ai_gui_window_get_session(self))
		{
			AiGuiSession *next = self->model != NULL ? ai_gui_sidebar_model_step(self->model, session, 1) : NULL;

			if (self->secondary)
			{
				gtk_window_close(GTK_WINDOW(self));
				continue;
			}
			if (self->panes->len > 1)
				ai_gui_window_close_pane(self, self->pane);
			else if (next != NULL && next != session)
				ai_gui_window_show_session(self, next, TRUE);
			else
				ai_gui_window_new_session(self, NULL, NULL, NULL);
		}
		ai_gui_session_close_async(session, 5000, on_session_ended, g_object_ref(self));
		if (loops)
			ai_gui_window_toast(self, _("\"%s\" is closed. Its loops and goals rest until it is opened again."),
				ai_gui_session_get_title(session));
	}
}

static void
on_new_title(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL && *value != '\0')
		ai_gui_session_set_title(user_data, value);
}

static void
do_rename_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	g_autolist(AiGuiSession) targets = ai_gui_window_dup_targets(self);
	AiGuiSession *session = targets != NULL ? targets->data : NULL;

	if (session == NULL)
		return;
	if (argument != NULL)
	{
		ai_gui_session_set_title(session, argument);
		return;
	}
	if (self->sidebar != NULL && ai_gui_window_get_list_shown(self) &&
		ai_gui_sidebar_rename(AI_GUI_SIDEBAR(self->sidebar), session))
		return;
	ai_minibuffer_read(MB(self), NULL, _("New name:"), ai_gui_session_get_title(session), NULL, FALSE,
		on_new_title, g_object_ref(session), g_object_unref);
}

static void
do_pin_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	g_autolist(AiGuiSession) targets = ai_gui_window_dup_targets(user_data);
	GList *iter;
	gboolean pin;

	if (targets == NULL)
		return;
	pin = !ai_gui_session_get_pinned(targets->data);
	for (iter = targets; iter != NULL; iter = iter->next)
		ai_gui_session_set_pinned(iter->data, pin);
}

/* ---- Put away, with a way back ---- */

static void
free_sessions(gpointer data, GClosure *closure)
{
	g_list_free_full(data, g_object_unref);
}

static void
on_undo_lifecycle(AdwToast *toast, gpointer user_data)
{
	GList *iter;

	for (iter = user_data; iter != NULL; iter = iter->next)
		ai_gui_session_undo_lifecycle(iter->data);
}

static void
put_away(AiGuiWindow *self, AiThreadLifecycle lifecycle, gint64 until_us)
{
	g_autolist(AiGuiSession) targets = ai_gui_window_dup_targets(self);
	g_autofree gchar *text = NULL;
	const gchar *word;
	AiGuiSession *next;
	GList *iter;
	guint n = g_list_length(targets);
	guint i;

	if (n == 0)
		return;
	/* On what is away already it is the way back. */
	if (ai_gui_session_get_lifecycle(targets->data) == lifecycle && lifecycle != AI_THREAD_SNOOZED)
		lifecycle = AI_THREAD_ACTIVE;
	for (iter = targets; iter != NULL; iter = iter->next)
		ai_gui_session_set_lifecycle(iter->data, lifecycle, until_us);
	if (lifecycle == AI_THREAD_ACTIVE)
	{
		say(self, "%s", _("Back in the list."));
		return;
	}
	word = lifecycle == AI_THREAD_ARCHIVED ? _("Archived") : lifecycle == AI_THREAD_SETTLED ? _("Settled")
		: _("Snoozed");
	text = n == 1 ? g_strdup_printf("%s: %s", word, ai_gui_session_get_title(targets->data))
		: g_strdup_printf(ngettext_gui("%s: %u session", "%s: %u sessions", n), word, n);
	ai_gui_window_offer_undo(self, text, G_CALLBACK(on_undo_lifecycle), copy_sessions(targets), free_sessions);

	/* The one on screen went away: the next takes its place. */
	next = ai_gui_window_get_session(self);
	if (g_list_find(targets, next) == NULL || self->model == NULL)
		return;
	for (i = 0; i <= g_list_model_get_n_items(G_LIST_MODEL(self->model)); i++)
	{
		next = ai_gui_sidebar_model_step(self->model, next, 1);
		if (next == NULL)
			return;
		if (g_list_find(targets, next) == NULL && ai_gui_session_get_lifecycle(next) <= AI_THREAD_ACTIVE)
		{
			ai_gui_window_show_session(self, next, FALSE);
			return;
		}
	}
}

static void
do_archive_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	put_away(user_data, AI_THREAD_ARCHIVED, 0);
}

static void
do_settle_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	put_away(user_data, AI_THREAD_SETTLED, 0);
}

static void
snooze(AiGuiWindow *self, const gchar *word)
{
	gint64 until = ai_gui_snooze_until(word, g_get_real_time());

	if (until == 0)
		say(self, _("\"%s\" is not a time: 30m, 3h, 2d, 1w, tonight, tomorrow, monday"), word);
	else
		put_away(self, AI_THREAD_SNOOZED, until);
}

static void
on_snooze(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		snooze(user_data, value);
}

static void
do_snooze_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	static const gchar *times[][2] = {
		{ "1h", N_("In an hour") },
		{ "3h", N_("In three hours") },
		{ "tonight", N_("This evening") },
		{ "tomorrow", N_("Tomorrow morning") },
		{ "monday", N_("Next Monday") }
	};
	AiGuiWindow *self = user_data;
	GList *list = NULL;
	gsize i;

	if (argument != NULL)
	{
		snooze(self, argument);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(times); i++)
	{
		g_autoptr(GDateTime) then = g_date_time_new_from_unix_local(
			ai_gui_snooze_until(times[i][0], g_get_real_time()) / G_USEC_PER_SEC);
		g_autofree gchar *weekday = then != NULL ? g_date_time_format(then, "%a") : NULL;
		g_autofree gchar *day = then != NULL ? ai_gui_format_day(then) : NULL;
		g_autofree gchar *clock = then != NULL ? ai_gui_format_clock(then) : NULL;
		g_autofree gchar *when = then != NULL ? g_strdup_printf("%s %s, %s", weekday, day, clock) : NULL;

		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, _(times[i][1]), when, times[i][0]));
	}
	ai_minibuffer_read(MB(self), "snooze", _("Hide until (or 30m, 2d, 1w):"), NULL, list, FALSE, on_snooze, self, NULL);
	free_candidates(list);
}

static void
on_undo_delete(AdwToast *toast, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	ai_gui_session_store_undo_remove(STORE(self));
}

static void
on_delete_answer(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autolist(AiGuiSession) sessions = g_object_steal_data(source, "ai-sessions");
	GList *iter;

	if (g_strcmp0(adw_alert_dialog_choose_finish(ADW_ALERT_DIALOG(source), result), "delete") != 0)
		return;
	for (iter = sessions; iter != NULL; iter = iter->next)
		ai_gui_session_store_remove(STORE(self), iter->data);
	if (sessions != NULL && sessions->next == NULL)
	{
		g_autofree gchar *text = g_strdup_printf(_("Deleted: %s"), ai_gui_session_get_title(sessions->data));

		ai_gui_window_offer_undo(self, text, G_CALLBACK(on_undo_delete), self, NULL);
	}
}

static void
do_delete_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GList *targets = ai_gui_window_dup_targets(self);
	guint n = g_list_length(targets);
	g_autofree gchar *title = NULL;
	AdwDialog *dialog;

	if (n == 0)
		return;
	title = n == 1 ? g_strdup_printf(_("Delete \"%s\"?"), ai_gui_session_get_title(targets->data))
		: g_strdup_printf(_("Delete %u sessions?"), n);
	dialog = adw_alert_dialog_new(title,
		_("It goes to the trash with everything that was said, and its loops and goals are removed. "
		  "The provider's own record of it is not touched."));
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", _("Cancel"), "delete", _("Delete"), NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "delete", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data(G_OBJECT(dialog), "ai-sessions", targets);
	adw_alert_dialog_choose(ADW_ALERT_DIALOG(dialog), GTK_WIDGET(self), NULL, on_delete_answer, g_object_ref(self));
}

static void
do_take_over(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiSession *session = need_session(user_data);

	if (session != NULL)
		ai_gui_session_take_over(session);
}

static void
do_undo_delete(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (!ai_gui_session_store_undo_remove(STORE(self)))
		say(self, "%s", _("Nothing was deleted."));
}

static void
do_mark_unread(AiActions *actions, const gchar *argument, gpointer user_data)
{
	g_autolist(AiGuiSession) targets = ai_gui_window_dup_targets(user_data);
	GList *iter;

	for (iter = targets; iter != NULL; iter = iter->next)
		ai_gui_session_mark_unread(iter->data);
}

static void
on_fork_source_open(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiSession) fork = NULL;

	if (!ai_gui_session_open_finish(AI_GUI_SESSION(source), result, &error))
	{
		ai_gui_window_toast(self, "%s", error->message);
		return;
	}
	fork = ai_gui_session_fork(AI_GUI_SESSION(source), G_MAXUINT, G_MAXUINT);
	ai_gui_session_store_add(STORE(self), fork);
	ai_gui_window_show_session(self, fork, TRUE);
	say(self, "%s", _("A new session, from here on. The other one stays as it is."));
}

static void
do_fork_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	g_autolist(AiGuiSession) targets = ai_gui_window_dup_targets(self);

	if (targets != NULL)
		ai_gui_session_open_async(targets->data, ai_gui_session_store_get_threads(STORE(self)), NULL,
			on_fork_source_open, g_object_ref(self));
}

static void
do_clear_session(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);

	if (session == NULL)
		return;
	ai_gui_window_cancel_decision(self);
	ai_gui_session_clear(session);
	say(self, "%s", _("The conversation is empty."));
}

/* ================================================================
 * Projects
 * ================================================================ */

static void
on_project_path(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);
	g_autofree gchar *path = NULL;

	if (value == NULL || *value == '\0')
		return;
	path = ai_minibuffer_expand_path(value,
		session != NULL ? ai_gui_session_get_working_directory(session) : NULL);
	ai_gui_window_open_project(self, path);
}

static void
do_open_project(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);
	g_autofree gchar *start = NULL;

	if (argument != NULL)
	{
		on_project_path(argument, NULL, self);
		return;
	}
	/* beside the work, not in the home directory */
	if (session != NULL)
	{
		g_autofree gchar *parent = g_path_get_dirname(ai_gui_session_get_working_directory(session));
		const gchar *home = g_get_home_dir();
		gsize n = strlen(home);

		if (g_str_has_prefix(parent, home) && (parent[n] == '/' || parent[n] == '\0'))
			start = g_strdup_printf("~%s/", parent + n);
		else
			start = g_strdup_printf("%s/", g_str_equal(parent, "/") ? "" : parent);
	}
	ai_minibuffer_read_file(MB(self), "open-project", _("Open project:"), start != NULL ? start : "~/", NULL, TRUE,
		on_project_path, self, NULL);
}

static void
on_folder_chosen(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GFile) folder = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), result, NULL);
	g_autofree gchar *path = folder != NULL ? g_file_get_path(folder) : NULL;

	if (path != NULL)
		ai_gui_window_open_project(self, path);
	else if (folder != NULL)
		ai_gui_window_toast(self, "%s", _("That folder is not on this machine's file system."));
}

static void
do_choose_folder(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);
	g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();

	gtk_file_dialog_set_title(dialog, _("Open a project"));
	if (session != NULL)
	{
		g_autoptr(GFile) start = g_file_new_for_path(ai_gui_session_get_working_directory(session));

		gtk_file_dialog_set_initial_folder(dialog, start);
	}
	gtk_file_dialog_select_folder(dialog, GTK_WINDOW(self), self->cancellable, on_folder_chosen, g_object_ref(self));
}

static void
go_to_project(AiGuiWindow *self, const gchar *path)
{
	AiGuiSession *best = NULL;
	guint i;

	for (i = 0; i < ai_gui_session_store_get_n_sessions(STORE(self)); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(STORE(self), i);

		if (g_strcmp0(ai_gui_session_get_project(session), path) == 0 &&
			ai_gui_session_get_lifecycle(session) != AI_THREAD_ARCHIVED &&
			(best == NULL || ai_gui_session_get_updated_at(session) > ai_gui_session_get_updated_at(best)))
			best = session;
	}
	if (best != NULL)
		ai_gui_window_show_session(self, best, TRUE);
	else
		ai_gui_window_open_project(self, path);
}

static void
on_project(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL && candidate != NULL)
		go_to_project(user_data, value);
}

static void
do_switch_project(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	g_autoptr(AiGuiSidebarModel) own = NULL;
	AiGuiSidebarModel *model = self->model;
	g_autoptr(GPtrArray) projects = NULL;
	GList *list = NULL;
	guint i;

	if (model == NULL)
		model = own = ai_gui_sidebar_model_new(STORE(self));
	projects = ai_gui_sidebar_model_dup_projects(model);
	for (i = 0; i < projects->len; i++)
	{
		const AiGuiProject *project = g_ptr_array_index(projects, i);
		const gchar *state = ai_gui_session_state_label(project->state);
		g_autofree gchar *detail = g_strdup_printf("%s%s%s", state != NULL ? _(state) : "",
			state != NULL ? " · " : "", project->path);

		if (argument != NULL && g_ascii_strcasecmp(argument, project->label) == 0)
		{
			free_candidates(list);
			go_to_project(self, project->path);
			return;
		}
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PROJECT, project->label, detail, project->path));
	}
	ai_minibuffer_read(MB(self), "switch-project", _("Switch to project:"), argument, list, TRUE, on_project, self, NULL);
	free_candidates(list);
}

/* ================================================================
 * Model, provider, effort, permissions
 * ================================================================ */

static void
set_model(AiGuiWindow *self, const gchar *provider, const gchar *model)
{
	AiGuiSession *session = ai_gui_window_get_session(self);
	g_autoptr(GError) error = NULL;

	if (session == NULL)
		return;
	if (ai_gui_session_get_busy(session))
	{
		say(self, "%s", _("It is working. Switch when the turn has ended."));
		return;
	}
	if (!ai_gui_session_switch_provider(session, provider, model, &error))
	{
		ai_gui_window_toast(self, "%s", error->message);
		return;
	}
	if (ai_gui_session_get_open(session))
		ai_gui_composer_sync_model(AI_GUI_COMPOSER(ai_gui_window_get_composer(self)));
	else
		ai_gui_pane_set_session(self->pane, session, TRUE);
	say(self, "%s · %s", ai_gui_session_get_provider_name(session),
		ai_gui_session_get_model(session) != NULL ? ai_gui_session_get_model(session) : _("default model"));
}

static void
on_model(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiGuiSession *session = ai_gui_window_get_session(user_data);

	if (value != NULL && *value != '\0' && session != NULL)
	{
		g_autofree gchar *provider = g_strdup(ai_gui_session_get_provider_id(session));

		set_model(user_data, provider, value);
	}
}

static void
detail_add(GString *detail, const gchar *text)
{
	g_string_append_printf(detail, "%s%s", detail->len > 0 ? " · " : "", text);
}

static GList *
model_candidates(AiGuiWindow *self, const gchar *provider)
{
	GList *models = ai_model_catalog_list(ai_gui_hub_get_catalog(self->hub), provider, FALSE);
	GList *list = NULL;
	GList *iter;

	for (iter = models; iter != NULL; iter = iter->next)
	{
		const AiModelInfo *info = iter->data;
		g_autoptr(GString) detail = g_string_new(NULL);
		const gchar *name = ai_model_info_get_name(info);
		gint64 window = ai_model_info_get_context_window(info);

		/* an account that cannot use it does not want to see it */
		if (ai_model_info_get_listed(info) == AI_TRI_FALSE)
			continue;
		if (name != NULL && g_strcmp0(name, ai_model_info_get_id(info)) != 0)
			detail_add(detail, name);
		if (window > 0)
		{
			g_autofree gchar *amount = window >= 1000000 ? g_strdup_printf("%.3gM", (gdouble)window / 1e6)
				: g_strdup_printf("%" G_GINT64_FORMAT "k", window / 1000);
			g_autofree gchar *size = g_strdup_printf(_("%s context"), amount);

			detail_add(detail, size);
		}
		if (ai_model_info_get_is_default(info))
			detail_add(detail, _("default"));
		if (ai_model_info_get_status(info) == AI_MODEL_STATUS_PREVIEW ||
			ai_model_info_get_status(info) == AI_MODEL_STATUS_DEPRECATED)
			detail_add(detail, ai_model_status_to_string(ai_model_info_get_status(info)));
		list = g_list_prepend(list, ai_candidate_new(AI_CANDIDATE_MODEL, ai_model_info_get_id(info), detail->str,
			ai_model_info_get_id(info)));
	}
	g_list_free_full(models, (GDestroyNotify)ai_model_info_unref);
	return g_list_reverse(list);
}

static void
on_models_refreshed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;
	AiGuiSession *session;
	GList *list;

	if (!ai_model_catalog_refresh_finish(AI_MODEL_CATALOG(source), result, &error) && error != NULL)
		g_debug("ai-gui: the provider's models: %s", error->message);
	session = self->keys != NULL ? ai_gui_window_get_session(self) : NULL;
	if (session == NULL || g_strcmp0(ai_minibuffer_get_name(MB(self)), "switch-model") != 0)
		return;
	list = model_candidates(self, ai_gui_session_get_provider_id(session));
	ai_minibuffer_set_candidates(MB(self), list, NULL);
	free_candidates(list);
}

static void
do_switch_model(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	GObject *provider;
	GList *list;

	if (session == NULL)
		return;
	if (argument != NULL)
	{
		on_model(argument, NULL, self);
		return;
	}
	list = model_candidates(self, ai_gui_session_get_provider_id(session));
	/* any id may be typed: a model newer than the table is still one */
	ai_minibuffer_read(MB(self), "switch-model", _("Model:"), NULL, list, FALSE, on_model, self, NULL);
	if (ai_gui_session_get_model(session) != NULL)
		ai_minibuffer_select(MB(self), ai_gui_session_get_model(session));
	free_candidates(list);
	provider = ai_gui_session_get_provider(session);
	if (provider != NULL && AI_IS_PROVIDER(provider) &&
		AI_PROVIDER_GET_IFACE(provider)->list_models_async != NULL)
		ai_model_catalog_refresh_async(ai_gui_hub_get_catalog(self->hub), AI_PROVIDER(provider), 86400,
			self->cancellable, on_models_refreshed, g_object_ref(self));
}

static void
on_provider(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (value != NULL && candidate != NULL)
	{
		g_autoptr(AiModelInfo) model = ai_model_catalog_get_default(ai_gui_hub_get_catalog(self->hub), value);

		set_model(self, value, model != NULL ? ai_model_info_get_id(model) : NULL);
	}
}

static GList *
provider_candidates(AiGuiWindow *self)
{
	AiProviderHealthMonitor *health = ai_gui_hub_get_health(self->hub);
	GList *names = ai_provider_factory_list_names();
	GList *good = NULL;
	GList *bad = NULL;
	GList *iter;

	for (iter = names; iter != NULL; iter = iter->next)
	{
		g_autoptr(AiProviderHealth) answer = ai_provider_health_monitor_get(health, iter->data);
		AiCandidate *candidate = ai_candidate_new(AI_CANDIDATE_PROVIDER, ai_gui_provider_label(iter->data),
			answer != NULL ? ai_provider_health_get_message(answer) : NULL, iter->data);

		if (answer != NULL && ai_provider_health_get_state(answer) == AI_HEALTH_ERROR)
			bad = g_list_prepend(bad, candidate);
		else
			good = g_list_prepend(good, candidate);
	}
	g_list_free_full(names, g_free);
	/* what will not work is at the end, with why */
	return g_list_concat(g_list_reverse(good), g_list_reverse(bad));
}

static void
on_health(AiProviderHealthMonitor *health, const gchar *name, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GList *list;

	if (self->keys == NULL || g_strcmp0(ai_minibuffer_get_name(MB(self)), "switch-provider") != 0)
		return;
	list = provider_candidates(self);
	ai_minibuffer_set_candidates(MB(self), list, NULL);
	free_candidates(list);
}

static void
do_switch_provider(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);
	AiProviderHealthMonitor *health = ai_gui_hub_get_health(self->hub);
	GList *list;

	if (session == NULL)
		return;
	if (argument != NULL)
	{
		g_auto(GStrv) words = g_strsplit(argument, " ", 2);

		set_model(self, words[0], words[1]);
		return;
	}
	if (g_object_get_data(G_OBJECT(self), "ai-health") == NULL)
	{
		g_signal_connect_object(health, "changed", G_CALLBACK(on_health), self, 0);
		g_object_set_data(G_OBJECT(self), "ai-health", health);
	}
	list = provider_candidates(self);
	ai_minibuffer_read(MB(self), "switch-provider", _("Provider:"), NULL, list, TRUE, on_provider, self, NULL);
	ai_minibuffer_select(MB(self), ai_gui_session_get_provider_id(session));
	free_candidates(list);
	if (!ai_provider_health_monitor_is_checking(health))
		ai_provider_health_monitor_check_all_async(health, self->cancellable, NULL, NULL);
}

static void
on_effort(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session;
	g_autoptr(GError) error = NULL;
	const gchar *effort;

	if (value == NULL || *value == '\0')
		return;
	session = need_session(self);
	if (session == NULL)
		return;
	effort = g_str_equal(value, "default") ? NULL : value;
	if (ai_gui_session_get_busy(session))
		say(self, "%s", _("It is working. Switch when the turn has ended."));
	else if (!ai_gui_session_set_effort(session, effort, &error))
		ai_gui_window_toast(self, "%s", error->message);
	else
		say(self, _("Effort: %s"), effort != NULL ? effort : _("the model's own"));
}

static void
do_switch_effort(AiActions *actions, const gchar *argument, gpointer user_data)
{
	static const gchar *usual[] = { "low", "medium", "high", "xhigh", "max", NULL };
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	g_autoptr(AiModelInfo) info = NULL;
	const gchar * const *efforts = NULL;
	GList *list = NULL;
	guint i;

	if (session == NULL)
		return;
	if (argument != NULL)
	{
		on_effort(argument, NULL, self);
		return;
	}
	if (ai_gui_session_get_model(session) != NULL)
		info = ai_model_catalog_lookup(ai_gui_hub_get_catalog(self->hub),
			ai_gui_session_get_provider_id(session), ai_gui_session_get_model(session));
	if (info != NULL)
		efforts = ai_model_info_get_efforts(info);
	if (efforts == NULL || efforts[0] == NULL)
		efforts = (const gchar * const *)usual;
	list = g_list_append(NULL, ai_candidate_new(AI_CANDIDATE_PLAIN, _("The model's own"),
		info != NULL ? ai_model_info_get_default_effort(info) : NULL, "default"));
	for (i = 0; efforts[i] != NULL; i++)
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, efforts[i], NULL, efforts[i]));
	ai_minibuffer_read(MB(self), "switch-effort", _("Effort:"), NULL, list, TRUE, on_effort, self, NULL);
	ai_minibuffer_select(MB(self),
		ai_gui_session_get_effort(session) != NULL ? ai_gui_session_get_effort(session) : "default");
	free_candidates(list);
}

/* How much runs without a question, to see which way a change goes. */
static gint
looseness(AiPermissionMode mode)
{
	switch (mode)
	{
		case AI_PERMISSION_MODE_PLAN:         return 0;
		case AI_PERMISSION_MODE_ACCEPT_EDITS: return 2;
		case AI_PERMISSION_MODE_AUTO:         return 3;
		case AI_PERMISSION_MODE_FULL_ACCESS:  return 4;
		case AI_PERMISSION_MODE_SUPERVISED:
		case AI_PERMISSION_MODE_DEFAULT:
		default:                              return 1;
	}
}

static void
set_mode(AiGuiWindow *self, AiPermissionMode mode)
{
	AiGuiSession *session = need_session(self);
	g_autofree gchar *reason = NULL;
	AiPermissionMode before;
	AiPermissionMode now;

	if (session == NULL)
		return;
	before = ai_gui_session_get_access_mode(session);
	now = ai_gui_session_set_access_mode(session, mode, &reason);
	if (reason != NULL)
		ai_gui_window_toast(self, "%s", reason);
	/* Loosening it says what that means; the rest is a word. */
	else if (looseness(now) > looseness(before))
		ai_gui_window_toast(self, "%s: %s", ai_permission_mode_get_label(now), ai_permission_mode_get_description(now));
	else
		say(self, "%s", ai_permission_mode_get_label(now));
}

static void
on_mode(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiPermissionMode mode;

	if (value != NULL && ai_permission_mode_from_string(value, &mode))
		set_mode(user_data, mode);
	else if (value != NULL)
		say(user_data, _("\"%s\" is not a permission mode."), value);
}

static void
do_permission_mode(AiActions *actions, const gchar *argument, gpointer user_data)
{
	static const AiPermissionMode modes[] = {
		AI_PERMISSION_MODE_PLAN, AI_PERMISSION_MODE_SUPERVISED, AI_PERMISSION_MODE_ACCEPT_EDITS,
		AI_PERMISSION_MODE_AUTO, AI_PERMISSION_MODE_FULL_ACCESS
	};
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	GList *list = NULL;
	gsize i;

	if (session == NULL)
		return;
	if (argument != NULL)
	{
		on_mode(argument, NULL, self);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(modes); i++)
	{
		g_autofree gchar *reason = NULL;
		AiCandidate *candidate = ai_candidate_new(AI_CANDIDATE_SETTING, ai_permission_mode_get_label(modes[i]),
			ai_permission_mode_get_description(modes[i]), ai_permission_mode_to_string(modes[i]));

		if (!ai_gui_session_supports_access_mode(session, modes[i], &reason))
			ai_candidate_set_disabled_reason(candidate, reason != NULL ? reason : _("Not with this provider"));
		list = g_list_append(list, candidate);
	}
	ai_minibuffer_read(MB(self), "permission-mode", _("What runs without asking:"), NULL, list, TRUE, on_mode, self, NULL);
	ai_minibuffer_select(MB(self), ai_permission_mode_to_string(ai_gui_session_get_access_mode(session)));
	free_candidates(list);
}

/* Full access is not on the way: one key pressed once too often must not
 * give it. It is chosen from the list. */
static void
do_cycle_mode(AiActions *actions, const gchar *argument, gpointer user_data)
{
	static const AiPermissionMode cycle[] = {
		AI_PERMISSION_MODE_SUPERVISED, AI_PERMISSION_MODE_ACCEPT_EDITS, AI_PERMISSION_MODE_AUTO,
		AI_PERMISSION_MODE_PLAN
	};
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	AiPermissionMode now;
	guint at = G_N_ELEMENTS(cycle) - 1;
	guint i;

	if (session == NULL)
		return;
	now = ai_gui_session_get_access_mode(session);
	for (i = 0; i < G_N_ELEMENTS(cycle); i++)
		if (cycle[i] == now)
			at = i;
	if (now == AI_PERMISSION_MODE_DEFAULT)
		at = 0;
	for (i = 1; i <= G_N_ELEMENTS(cycle); i++)
	{
		AiPermissionMode next = cycle[(at + i) % G_N_ELEMENTS(cycle)];

		if (next != now && ai_gui_session_supports_access_mode(session, next, NULL))
		{
			set_mode(self, next);
			return;
		}
	}
	say(self, "%s", _("This provider has one permission mode."));
}

static void
do_plan_mode(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	AiPermissionMode before;

	if (session == NULL)
		return;
	if (ai_gui_session_get_access_mode(session) != AI_PERMISSION_MODE_PLAN)
	{
		g_object_set_data(G_OBJECT(session), "ai-before-plan",
			GINT_TO_POINTER((gint)ai_gui_session_get_access_mode(session)));
		set_mode(self, AI_PERMISSION_MODE_PLAN);
		return;
	}
	/* never looser than it was before */
	before = (AiPermissionMode)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(session), "ai-before-plan"));
	set_mode(self, before == AI_PERMISSION_MODE_DEFAULT ? AI_PERMISSION_MODE_SUPERVISED : before);
}

/* ================================================================
 * Context and limits
 * ================================================================ */

static void
on_compacted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;

	if (!ai_conversation_compact_finish(AI_CONVERSATION(source), result, &message, &error))
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			ai_gui_window_toast(self, "%s", error->message);
	}
	else if (message != NULL)
		ai_gui_window_toast(self, "%s", message);
}

static void
do_compact(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	AiConversation *conversation;
	g_autoptr(GError) error = NULL;

	if (session == NULL)
		return;
	conversation = ai_gui_session_get_conversation(session);
	if (g_strcmp0(argument, "undo") == 0)
	{
		if (ai_conversation_undo_compaction(conversation, &error))
			say(self, "%s", _("The whole history is back."));
		else
			say(self, "%s", error->message);
		return;
	}
	say(self, "%s", _("Summarising the history…"));
	ai_conversation_compact_async(conversation, argument, self->cancellable, on_compacted, g_object_ref(self));
}

static void
do_resume_at_reset(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	AiLimitRecovery *limits = session != NULL ? ai_gui_session_get_limits(session) : NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	if (limits == NULL)
		return;
	if (!ai_limit_recovery_accept(limits, g_get_real_time(), &error))
	{
		say(self, "%s", error->message);
		return;
	}
	text = ai_limit_recovery_dup_text(limits, g_get_real_time());
	ai_gui_window_toast(self, "%s", text != NULL ? text : _("It goes on when the limit resets."));
}

/* ================================================================
 * Turns and the draft
 * ================================================================ */

static void
do_send(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (self->pane != NULL)
		ai_gui_pane_submit(self->pane);
}

static void
do_stop(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);

	ai_gui_window_cancel_decision(self);
	if (session != NULL && ai_gui_session_get_busy(session))
	{
		ai_gui_session_cancel(session);
		say(self, "%s", _("Stopping…"));
	}
	else
		say(self, "%s", _("Nothing is running."));
}

static void
do_steer(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	g_autofree gchar *text = NULL;
	AiGuiComposer *composer;

	if (session == NULL)
		return;
	composer = AI_GUI_COMPOSER(ai_gui_window_get_composer(self));
	text = argument != NULL ? g_strdup(argument) : ai_gui_composer_get_text(composer);
	if (text == NULL || *g_strstrip(text) == '\0')
		return;
	if (!ai_gui_session_get_busy(session))
	{
		ai_gui_pane_submit(self->pane);
		return;
	}
	if (argument == NULL)
		ai_gui_composer_set_text(composer, "");
	ai_gui_session_steer(session, text);
}

static void
do_focus_composer(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (ai_gui_window_get_dashboard(self))
		ai_gui_window_show_dashboard(self, FALSE);
	ai_gui_window_compose(self, NULL);
}

static void
do_clear_draft(AiActions *actions, const gchar *argument, gpointer user_data)
{
	GtkWidget *composer = ai_gui_window_get_composer(user_data);

	if (composer != NULL)
		ai_gui_composer_set_text(AI_GUI_COMPOSER(composer), "");
}

static void
on_files(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);
	const gchar *directory;
	g_autoptr(GPtrArray) paths = NULL;
	GList *answers;
	GList *iter;

	if (value == NULL || session == NULL)
		return;
	directory = ai_gui_session_get_working_directory(session);
	paths = g_ptr_array_new_with_free_func(g_free);
	answers = candidate != NULL ? ai_minibuffer_dup_answers(MB(self)) : NULL;
	for (iter = answers; iter != NULL; iter = iter->next)
		g_ptr_array_add(paths, ai_minibuffer_expand_path(ai_candidate_get_value(iter->data), directory));
	if (answers == NULL)
		g_ptr_array_add(paths, ai_minibuffer_expand_path(value, directory));
	free_candidates(answers);
	g_ptr_array_add(paths, NULL);
	ai_gui_window_attach_files(self, (const gchar * const *)paths->pdata);
}

static void
do_find_file(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);

	if (session == NULL)
		return;
	if (argument != NULL)
	{
		on_files(argument, NULL, self);
		return;
	}
	ai_minibuffer_read_file(MB(self), "find-file", _("Attach file:"), NULL,
		ai_gui_session_get_working_directory(session), FALSE, on_files, self, NULL);
	ai_minibuffer_set_multiple(MB(self), TRUE);
}

static void
do_attach_clipboard(AiActions *actions, const gchar *argument, gpointer user_data)
{
	GtkWidget *composer = ai_gui_window_get_composer(user_data);

	if (composer != NULL)
		ai_gui_composer_paste_image(AI_GUI_COMPOSER(composer));
}

static void
on_transcript_search(const gchar *input, gint direction, gpointer user_data)
{
	GtkWidget *chat = ai_gui_window_get_chat(user_data);

	if (chat != NULL && direction == 0)
		ai_gui_chat_view_set_search(AI_GUI_CHAT_VIEW(chat), input);
}

static void
on_transcript_search_done(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	GtkWidget *chat = ai_gui_window_get_chat(user_data);

	if (chat != NULL && value == NULL)
		ai_gui_chat_view_set_search(AI_GUI_CHAT_VIEW(chat), NULL);
}

static void
do_search_transcript(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (need_session(self) == NULL)
		return;
	if (argument != NULL)
	{
		on_transcript_search(argument, 0, self);
		return;
	}
	ai_minibuffer_read_search(MB(self), "search-transcript", _("Find:"), NULL, on_transcript_search_done, self, NULL);
	ai_minibuffer_set_search_func(MB(self), on_transcript_search, self, NULL);
}

static void
do_follow_latest(AiActions *actions, const gchar *argument, gpointer user_data)
{
	GtkWidget *chat = ai_gui_window_get_chat(user_data);

	if (chat != NULL)
		ai_gui_chat_view_scroll_to_bottom(AI_GUI_CHAT_VIEW(chat));
}

static void
do_expand_all(AiActions *actions, const gchar *argument, gpointer user_data)
{
	GtkWidget *chat = ai_gui_window_get_chat(user_data);

	if (chat != NULL)
		ai_gui_chat_view_set_expanded_all(AI_GUI_CHAT_VIEW(chat), TRUE);
}

static void
do_collapse_all(AiActions *actions, const gchar *argument, gpointer user_data)
{
	GtkWidget *chat = ai_gui_window_get_chat(user_data);

	if (chat != NULL)
		ai_gui_chat_view_set_expanded_all(AI_GUI_CHAT_VIEW(chat), FALSE);
}

/* The draft, else the last prompt, as a link that opens it as a draft. */
static void
do_copy_prompt_link(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	AiTranscript *transcript;
	g_autofree gchar *draft = NULL;
	g_autofree gchar *link = NULL;
	const gchar *prompt = NULL;
	guint i;

	if (session == NULL)
		return;
	draft = ai_gui_composer_get_text(AI_GUI_COMPOSER(ai_gui_window_get_composer(self)));
	if (draft != NULL && *draft != '\0')
		prompt = draft;
	transcript = ai_gui_session_get_transcript(session);
	for (i = ai_transcript_get_n_blocks(transcript); prompt == NULL && i > 0; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i - 1);

		if (AI_IS_VIEW_TURN_BLOCK(block))
			prompt = ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block));
	}
	if (prompt == NULL)
	{
		say(self, "%s", _("There is no prompt to link to."));
		return;
	}
	link = ai_gui_uri_format(prompt, ai_gui_session_get_provider_id(session), ai_gui_session_get_model(session));
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(self)), link);
	say(self, "%s", _("Copied a link that opens this prompt as a draft."));
}

static void
do_copy_selection(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self));
	g_autofree gchar *text = NULL;
	gint start = 0;
	gint end = 0;
	glong n;

	if (focus != NULL && GTK_IS_LABEL(focus) && gtk_label_get_selection_bounds(GTK_LABEL(focus), &start, &end))
		text = g_utf8_substring(gtk_label_get_text(GTK_LABEL(focus)), MIN(start, end), MAX(start, end));
	else if (focus != NULL && GTK_IS_TEXT_VIEW(focus))
	{
		GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(focus));
		GtkTextIter a;
		GtkTextIter b;

		if (gtk_text_buffer_get_selection_bounds(buffer, &a, &b))
			text = gtk_text_buffer_get_text(buffer, &a, &b, FALSE);
	}
	else if (focus != NULL && GTK_IS_EDITABLE(focus) &&
		gtk_editable_get_selection_bounds(GTK_EDITABLE(focus), &start, &end))
		text = gtk_editable_get_chars(GTK_EDITABLE(focus), start, end);
	if (text == NULL || *text == '\0')
	{
		say(self, "%s", _("Nothing is selected."));
		return;
	}
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(self)), text);
	n = g_utf8_strlen(text, -1);
	say(self, ngettext_gui("Copied %ld character", "Copied %ld characters", (gulong)n), n);
}

/* ================================================================
 * The transcript, outside
 * ================================================================ */

static AiExportFormat
format_for_path(const gchar *path)
{
	if (g_str_has_suffix(path, ".md") || g_str_has_suffix(path, ".markdown"))
		return AI_EXPORT_FORMAT_MARKDOWN;
	if (g_str_has_suffix(path, ".org"))
		return AI_EXPORT_FORMAT_ORG;
	return AI_EXPORT_FORMAT_TEXT;
}

static void
on_exported(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_file_get_path(G_FILE(source));

	if (g_file_replace_contents_finish(G_FILE(source), result, NULL, &error))
		ai_gui_window_toast(self, _("Exported to %s"), path);
	else
		ai_gui_window_toast(self, "%s", error->message);
}

static void
export_to(AiGuiWindow *self, GFile *file, AiExportFormat format)
{
	AiGuiSession *session = need_session(self);
	g_autoptr(GBytes) bytes = NULL;
	gchar *text;

	if (session == NULL)
		return;
	text = ai_gui_session_export(session, format);
	/* never nothing at all: GIO's asynchronous write refuses an empty one,
	 * and then never answers */
	if (text == NULL || *text == '\0')
	{
		g_free(text);
		text = g_strdup("\n");
	}
	bytes = g_bytes_new_take(text, strlen(text));
	g_file_replace_contents_bytes_async(file, bytes, NULL, FALSE, G_FILE_CREATE_NONE, NULL, on_exported,
		g_object_ref(self));
}

static void
on_export_chosen(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GFile) file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, NULL);
	g_autofree gchar *path = file != NULL ? g_file_get_path(file) : NULL;

	if (path != NULL)
		export_to(self, file, format_for_path(path));
}

void
ai_gui_window_export(AiGuiWindow *self, const gchar *arguments)
{
	AiGuiSession *session;
	g_autofree gchar *line = g_strstrip(g_strdup(arguments != NULL ? arguments : ""));
	g_auto(GStrv) parts = g_strsplit(line, " ", 2);
	AiExportFormat format = AI_EXPORT_FORMAT_ORG;
	gboolean named = parts[0] != NULL && ai_export_format_from_string(parts[0], &format);
	const gchar *path = named ? parts[1] : line;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	session = need_session(self);
	if (session == NULL)
		return;
	if (path != NULL && *path != '\0')
	{
		g_autofree gchar *full = ai_minibuffer_expand_path(path, ai_gui_session_get_working_directory(session));
		g_autoptr(GFile) file = g_file_new_for_path(full);

		export_to(self, file, named ? format : format_for_path(full));
	}
	else
	{
		g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
		const gchar *extension = ai_export_format_extension(format);
		g_autofree gchar *name = g_strdup_printf("%s%s%s", ai_gui_session_get_title(session),
			extension[0] == '.' ? "" : ".", extension);

		g_strdelimit(name, "/", '-');
		gtk_file_dialog_set_title(dialog, _("Export the transcript"));
		gtk_file_dialog_set_initial_name(dialog, name);
		gtk_file_dialog_save(dialog, GTK_WINDOW(self), self->cancellable, on_export_chosen, g_object_ref(self));
	}
}

static void
do_export(AiActions *actions, const gchar *argument, gpointer user_data)
{
	ai_gui_window_export(user_data, argument);
}

static void
do_copy_transcript(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = need_session(self);
	g_autofree gchar *text = NULL;

	if (session == NULL)
		return;
	text = ai_gui_session_export(session, AI_EXPORT_FORMAT_MARKDOWN);
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(self)), text != NULL ? text : "");
	say(self, "%s", _("Copied the transcript."));
}

/* ================================================================
 * The window
 * ================================================================ */

static void
on_split_session(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GtkOrientation orientation = (GtkOrientation)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(self), "ai-split"));
	AiGuiSession *session = value != NULL ? find_session(self, value) : NULL;

	if (session != NULL)
		ai_gui_window_split(self, orientation, session);
}

static void
split(AiGuiWindow *self, GtkOrientation orientation, const gchar *argument)
{
	AiGuiSession *session;

	if (self->layout == LAYOUT_NARROW)
		say(self, "%s", _("There is no room for two here."));
	else if (self->panes->len >= 6)
		say(self, "%s", _("Six at once is enough."));
	else if (argument != NULL)
	{
		session = find_session(self, argument);
		if (session != NULL)
			ai_gui_window_split(self, orientation, session);
		else
			say(self, _("No session is called \"%s\"."), argument);
	}
	else
	{
		g_object_set_data(G_OBJECT(self), "ai-split", GINT_TO_POINTER((gint)orientation));
		ask_session(self, "split-session", orientation == GTK_ORIENTATION_HORIZONTAL ? _("Show beside this one:")
			: _("Show below this one:"), on_split_session);
	}
}

static void
do_split_right(AiActions *actions, const gchar *argument, gpointer user_data)
{
	split(user_data, GTK_ORIENTATION_HORIZONTAL, argument);
}

static void
do_split_below(AiActions *actions, const gchar *argument, gpointer user_data)
{
	split(user_data, GTK_ORIENTATION_VERTICAL, argument);
}

static void
do_other_pane(AiActions *actions, const gchar *argument, gpointer user_data)
{
	ai_gui_window_focus_next(user_data);
}

static void
do_close_pane(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self));

	if (focus != NULL && gtk_widget_is_ancestor(focus, self->side))
		ai_gui_window_close_panel(self, NULL);
	else if (self->panes->len > 1)
		ai_gui_window_close_pane(self, self->pane);
	else if (self->side_open)
		ai_gui_window_show_side(self, FALSE);
	else
		say(self, "%s", _("This is the only pane."));
}

static void
do_close_other_panes(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiPane *keep = self->pane;

	while (self->panes->len > 1)
		ai_gui_window_close_pane(self,
			g_ptr_array_index(self->panes, g_ptr_array_index(self->panes, 0) == keep ? 1 : 0));
	if (self->side_open)
		ai_gui_window_show_side(self, FALSE);
}

static void
do_pop_out(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	g_autolist(AiGuiSession) targets = ai_gui_window_dup_targets(self);
	AiGuiSession *session = targets != NULL ? targets->data : NULL;

	if (session == NULL || self->secondary)
		return;
	if (session == ai_gui_window_get_session(self))
	{
		AiGuiSession *next = ai_gui_sidebar_model_step(self->model, session, 1);

		if (self->panes->len > 1)
			ai_gui_window_close_pane(self, self->pane);
		else if (next != NULL && next != session)
			ai_gui_window_show_session(self, next, FALSE);
		else
			ai_gui_window_new_session(self, NULL, NULL, NULL);
	}
	gtk_window_present(GTK_WINDOW(ai_gui_window_new_for_session(self, session)));
}

static void
do_toggle_sidebar(AiActions *actions, const gchar *argument, gpointer user_data)
{
	ai_gui_window_show_list(user_data, !ai_gui_window_get_list_shown(user_data));
}

static void
do_focus_sidebar(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (self->secondary)
		return;
	if (!ai_gui_window_get_list_shown(self))
		ai_gui_window_show_list(self, TRUE);
	ai_gui_sidebar_focus_search(AI_GUI_SIDEBAR(self->sidebar));
}

static void
do_toggle_panel(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	ai_gui_window_show_side(self, !self->side_open);
	if (self->side_open)
		ai_gui_side_focus(AI_GUI_SIDE(self->side));
}

static void
do_reopen_panel(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (ai_gui_side_reopen(AI_GUI_SIDE(self->side)))
		ai_gui_window_show_side(self, TRUE);
	else
		say(self, "%s", _("No panel was closed."));
}

static void
do_dashboard(AiActions *actions, const gchar *argument, gpointer user_data)
{
	ai_gui_window_show_dashboard(user_data, !ai_gui_window_get_dashboard(user_data));
}

static void
do_fullscreen(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (self->zen)
		ai_gui_window_set_zen(self, FALSE);
	else if (gtk_window_is_fullscreen(GTK_WINDOW(self)))
		gtk_window_unfullscreen(GTK_WINDOW(self));
	else
		gtk_window_fullscreen(GTK_WINDOW(self));
}

static void
do_zen(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	ai_gui_window_set_zen(self, !self->zen);
	if (self->zen)
		say(self, "%s", _("Only the conversation. The same again brings the rest back."));
}

/* ---- Appearance ---- */

static void
on_theme_preview(const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	ai_gui_style_set_theme(candidate != NULL ? ai_candidate_get_value(candidate) : self->theme_before);
}

static void
on_theme(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (value != NULL)
		ai_gui_window_set_theme(self, value);
	g_clear_pointer(&self->theme_before, g_free);
}

static void
do_themes(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GList *list = NULL;
	guint i;

	if (argument != NULL)
	{
		ai_gui_window_set_theme(self, argument);
		return;
	}
	for (i = 0; i < ai_theme_count(); i++)
	{
		const AiTheme *theme = ai_theme_get(i);
		AiUserTheme *user = ai_theme_registry_find(ai_theme_registry_get_default(), theme->name);
		const gchar *kind = ai_theme_is_monochrome(theme) ? _("no colours")
			: ai_theme_is_native(theme) ? _("the desktop's own")
			: ai_theme_is_dark(theme) ? _("dark") : _("light");
		g_autofree gchar *detail = user != NULL && ai_user_theme_get_path(user) != NULL
			? g_strdup_printf("%s · %s", kind, ai_user_theme_get_path(user)) : g_strdup(kind);

		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, theme->name, detail, theme->name));
	}
	g_free(self->theme_before);
	self->theme_before = g_strdup(ai_gui_style_get_theme());
	ai_minibuffer_read(MB(self), "themes", _("Theme:"), NULL, list, TRUE, on_theme, self, NULL);
	ai_minibuffer_select(MB(self), self->theme_before);
	ai_minibuffer_set_preview_func(MB(self), on_theme_preview, self, NULL);
	free_candidates(list);
}

static void
do_next_theme(AiActions *actions, const gchar *argument, gpointer user_data)
{
	guint index = 0;

	ai_theme_find(ai_gui_style_get_theme(), &index);
	ai_gui_window_set_theme(user_data, ai_theme_get((index + 1) % ai_theme_count())->name);
	say(user_data, _("Theme: %s"), ai_gui_style_get_theme());
}

static void
zoom(AiGuiWindow *self, gint direction)
{
	AiGuiSettings *settings = SETTINGS(self);

	settings->zoom = ai_gui_settings_step_zoom(settings->zoom, direction);
	ai_gui_style_apply_settings(settings);
	ai_gui_hub_settings_changed(self->hub);
	say(self, "%d %%", settings->zoom);
}

static void
do_zoom_in(AiActions *actions, const gchar *argument, gpointer user_data)
{
	zoom(user_data, 1);
}

static void
do_zoom_out(AiActions *actions, const gchar *argument, gpointer user_data)
{
	zoom(user_data, -1);
}

static void
do_zoom_reset(AiActions *actions, const gchar *argument, gpointer user_data)
{
	zoom(user_data, 0);
}

static void
do_preferences(AiActions *actions, const gchar *argument, gpointer user_data)
{
	ai_gui_prefs_present(user_data, argument);
}

static void
do_welcome(AiActions *actions, const gchar *argument, gpointer user_data)
{
	ai_gui_window_show_welcome(user_data, TRUE);
}

static void
do_quit(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GList *iter = gtk_application_get_windows(gtk_window_get_application(GTK_WINDOW(self)));

	/* the main one takes the others with it */
	for (; iter != NULL; iter = iter->next)
		if (AI_GUI_IS_WINDOW(iter->data) && !AI_GUI_WINDOW(iter->data)->secondary)
		{
			gtk_window_close(GTK_WINDOW(iter->data));
			return;
		}
	gtk_window_close(GTK_WINDOW(self));
}

static void
do_update(AiActions *actions, const gchar *argument, gpointer user_data)
{
	ai_gui_window_update(user_data, argument);
}

static void
do_about(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AdwDialog *about = adw_about_dialog_new();
	g_autofree gchar *version = ai_build_info_dup_summary();

	adw_about_dialog_set_application_name(ADW_ABOUT_DIALOG(about), "ai-gui");
	adw_about_dialog_set_application_icon(ADW_ABOUT_DIALOG(about), "chat-message-new-symbolic");
	adw_about_dialog_set_version(ADW_ABOUT_DIALOG(about), version);
	adw_about_dialog_set_developer_name(ADW_ABOUT_DIALOG(about), "ai-glib");
	adw_about_dialog_set_license_type(ADW_ABOUT_DIALOG(about), GTK_LICENSE_AGPL_3_0);
	adw_about_dialog_set_comments(ADW_ABOUT_DIALOG(about),
		_("A desktop front end over ai-glib's conversation and harness layers, the same model ai-tui draws in a terminal."));
	adw_about_dialog_set_website(ADW_ABOUT_DIALOG(about), "https://gitlab.com/zachpodbielniak/ai-glib");
	adw_dialog_present(about, GTK_WIDGET(user_data));
}

/* Cancels the innermost thing that is half done; with nothing left, and
 * a turn running, that. The library has dropped a half typed sequence and
 * closed a prompt before this is reached. */
static void
do_keyboard_quit(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);
	GtkWidget *chat = ai_gui_window_get_chat(self);

	if (ai_gui_conversation_quit != NULL && chat != NULL &&
		ai_gui_conversation_quit(chat, ai_gui_window_get_composer(self)))
		return;
	if (session != NULL && ai_gui_session_get_busy(session))
	{
		do_stop(actions, NULL, self);
		return;
	}
	if (chat != NULL && ai_gui_conversation_quit == NULL)
		ai_gui_chat_view_set_search(AI_GUI_CHAT_VIEW(chat), NULL);
	say(self, "%s", "Quit");
}

/* ================================================================
 * Built-ins whose answer is text in the transcript
 * ================================================================ */

/* action, and the slash command that does it */
static const gchar *COMMANDS[][2] = {
	{ "help", "help" },
	{ "commands", "commands" },
	{ "reload", "reload" },
	{ "reset-session", "reset" },
	{ "save-transcript", "save" },
	{ "change-directory", "cwd" },
	{ "linked-items", "links" },
	{ "link-issue", "issue" },
	{ "link-pr", "pr" },
	{ "work-on-issue", "work" },
	{ "expand", "expand" },
	{ "todos", "todos" },
	{ "decide", "decide" },
	{ "edit-queue", "queue" },
	{ "tools", "tools" },
	{ "agents", "running" },
	{ "kill-agent", "kill" },
	{ "agent-profiles", "agents" },
	{ "skills", "skills" },
	{ "loops", "loop" },
	{ "goals", "goal" },
	{ "context", "context" }
};

static void
do_command(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *self = g_object_get_data(G_OBJECT(actions), "ai-window");
	AiGuiSession *session = need_session(self);

	if (session != NULL)
		ai_gui_commands_handle(self, session, user_data, argument);
}

/* ================================================================
 * The table
 * ================================================================ */

static const struct
{
	const gchar  *name;
	AiActionFunc  func;
} HANDLERS[] = {
	{ "keyboard-quit", do_keyboard_quit },
	{ "update", do_update },
	{ "quit", do_quit },
	{ "switch-session", do_switch_session },
	{ "next-waiting", do_next_waiting },
	{ "new-session", do_new_session },
	{ "new-session-worktree", do_new_session_worktree },
	{ "next-session", do_next_session },
	{ "previous-session", do_previous_session },
	{ "close-session", do_close_session },
	{ "rename-session", do_rename_session },
	{ "pin-session", do_pin_session },
	{ "snooze-session", do_snooze_session },
	{ "settle-session", do_settle_session },
	{ "archive-session", do_archive_session },
	{ "fork-session", do_fork_session },
	{ "clear-session", do_clear_session },
	{ "export", do_export },
	{ "dashboard", do_dashboard },
	{ "switch-project", do_switch_project },
	{ "open-project", do_open_project },
	{ "search-transcript", do_search_transcript },
	{ "search-sessions", do_search_sessions },
	{ "follow-latest", do_follow_latest },
	{ "copy-selection", do_copy_selection },
	{ "copy-prompt-link", do_copy_prompt_link },
	{ "send", do_send },
	{ "stop", do_stop },
	{ "steer", do_steer },
	{ "focus-composer", do_focus_composer },
	{ "clear-draft", do_clear_draft },
	{ "find-file", do_find_file },
	{ "attach-clipboard", do_attach_clipboard },
	{ "switch-model", do_switch_model },
	{ "switch-provider", do_switch_provider },
	{ "switch-effort", do_switch_effort },
	{ "permission-mode", do_permission_mode },
	{ "cycle-permission-mode", do_cycle_mode },
	{ "plan-mode", do_plan_mode },
	{ "compact", do_compact },
	{ "resume-at-reset", do_resume_at_reset },
	{ "split-right", do_split_right },
	{ "split-below", do_split_below },
	{ "other-pane", do_other_pane },
	{ "close-pane", do_close_pane },
	{ "close-other-panes", do_close_other_panes },
	{ "pop-out", do_pop_out },
	{ "toggle-sidebar", do_toggle_sidebar },
	{ "toggle-panel", do_toggle_panel },
	{ "themes", do_themes },
	{ "next-theme", do_next_theme },
	{ "preferences", do_preferences }
};

/* What only a window has. They are in M-x and the palette like the rest. */
static const struct
{
	const gchar  *name;
	const gchar  *group;
	const gchar  *description;
	const gchar  *key;       /* in every profile, or NULL */
	AiActionFunc  func;
} OWN[] = {
	{ "delete-session", "Sessions", N_("Delete this session"), NULL, do_delete_session },
	{ "undo-delete", "Sessions", N_("Bring the last deleted session back"), NULL, do_undo_delete },
	{ "take-over", "Sessions", N_("Stop the program that runs this session, and go on here"), NULL, do_take_over },
	{ "mark-unread", "Sessions", N_("Mark this session as not read"), NULL, do_mark_unread },
	{ "copy-transcript", "Sessions", N_("Copy the whole transcript as Markdown"), NULL, do_copy_transcript },
	{ "choose-folder", "Projects", N_("Open a project with the desktop's file dialog"), NULL, do_choose_folder },
	{ "expand-all", "Transcript", N_("Expand every block"), NULL, do_expand_all },
	{ "collapse-all", "Transcript", N_("Collapse every block"), NULL, do_collapse_all },
	{ "focus-sidebar", "Window", N_("Filter the session list"), "C-M-f", do_focus_sidebar },
	{ "reopen-panel", "Window", N_("Open the panel that was closed last"), NULL, do_reopen_panel },
	{ "fullscreen", "Window", N_("Fill the screen, or not"), "F11", do_fullscreen },
	{ "zen", "Window", N_("Show only the conversation"), "S-F11", do_zen },
	{ "zoom-in", "Window", N_("Make everything larger"), "C-+", do_zoom_in },
	{ "zoom-out", "Window", N_("Make everything smaller"), "C--", do_zoom_out },
	{ "zoom-reset", "Window", N_("Back to the normal size"), "C-0", do_zoom_reset },
	{ "welcome", "Window", N_("Show the first-run page again"), NULL, do_welcome },
	{ "about", "Keys and help", N_("Say what this is, and which version"), NULL, do_about }
};

/* Why it cannot be done now. Only looks at what is in memory: it is asked
 * about every action each time the palette opens. */
static gchar *
why_not(AiActions *actions, const gchar *name, gpointer user_data)
{
	static const gchar *main_only[] = {
		"toggle-sidebar", "dashboard", "pop-out", "focus-sidebar", "welcome", NULL
	};
	/* what changes a conversation, which one that is only read must not */
	static const gchar *writes[] = {
		"send", "steer", "stop", "clear-session", "reset-session", "compact", "switch-model", "switch-provider",
		"switch-effort", "permission-mode", "cycle-permission-mode", "plan-mode", "change-directory", "loops",
		"goals", "resume-at-reset", "edit-from-here", "retry", "rewind-files", NULL
	};
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_window_get_session(self);
	GtkWidget *chat = ai_gui_window_get_chat(self);

	if (self->leaving)
		return g_strdup(_("The window is closing."));
	if (self->secondary && g_strv_contains(main_only, name))
		return g_strdup(_("That is in the main window."));
	if (g_str_equal(name, "take-over") && (session == NULL || !ai_gui_session_can_take_over(session)))
		return g_strdup(session != NULL && ai_gui_session_get_read_only(session) != NULL
			? ai_gui_session_get_read_only(session) : _("It is this window's already."));
	if (session != NULL && ai_gui_session_get_read_only(session) != NULL && g_strv_contains(writes, name))
		return g_strdup(ai_gui_session_get_read_only(session));
	if (session != NULL && ai_gui_session_get_open(session))
	{
		gchar *reason = NULL;

		if (g_str_equal(name, "compact") &&
			ai_conversation_get_compact_method(ai_gui_session_get_conversation(session), &reason) == AI_COMPACT_NONE &&
			!ai_conversation_can_undo_compaction(ai_gui_session_get_conversation(session)))
			return reason != NULL ? reason : g_strdup(_("Not with this provider"));
		g_free(reason);
		if (g_str_equal(name, "resume-at-reset") && (ai_gui_session_get_limits(session) == NULL ||
			!ai_limit_recovery_can_accept(ai_gui_session_get_limits(session))))
			return g_strdup(_("No usage limit was reached here."));
	}
	if (ai_gui_conversation_dup_refusal != NULL && chat != NULL)
		return ai_gui_conversation_dup_refusal(name, chat, ai_gui_window_get_composer(self));
	return NULL;
}

typedef struct
{
	AiGuiWindow *window;
	const gchar *panel;
} PanelAction;

static void
on_panel_action(AiActions *actions, const gchar *argument, gpointer user_data)
{
	PanelAction *action = user_data;

	ai_gui_window_open_panel(action->window, action->panel, argument);
	ai_gui_side_focus(AI_GUI_SIDE(action->window->side));
}

static gboolean
which_pane(gpointer *chat, gpointer *composer, gpointer user_data)
{
	AiGuiSession *session = ai_gui_window_get_session(user_data);

	if (session == NULL || !ai_gui_session_get_open(session))
		return FALSE;
	if (chat != NULL)
		*chat = ai_gui_window_get_chat(user_data);
	if (composer != NULL)
		*composer = ai_gui_window_get_composer(user_data);
	return TRUE;
}

void
ai_gui_window_register_actions(AiGuiWindow *self)
{
	AiActions *actions = ai_gui_window_get_actions(self);
	AiKeymap *keymap = ai_gui_keys_get_keymap(self->keys);
	const AiGuiPanelClass * const *panels = ai_gui_panel_list();
	gsize i;

	g_object_set_data(G_OBJECT(actions), "ai-window", self);
	for (i = 0; i < G_N_ELEMENTS(COMMANDS); i++)
		ai_actions_register(actions, COMMANDS[i][0], NULL, NULL, do_command, (gpointer)COMMANDS[i][1], NULL);
	for (i = 0; i < G_N_ELEMENTS(HANDLERS); i++)
		ai_actions_register(actions, HANDLERS[i].name, NULL, NULL, HANDLERS[i].func, self, NULL);
	for (i = 0; i < G_N_ELEMENTS(OWN); i++)
	{
		g_autoptr(GError) error = NULL;

		ai_actions_register(actions, OWN[i].name, _(OWN[i].description), OWN[i].group, OWN[i].func, self, NULL);
		if (OWN[i].key != NULL && !ai_keymap_bind(keymap, AI_KEYMAP_STATE_GLOBAL, OWN[i].key, OWN[i].name, &error))
			g_warning("ai-gui: %s: %s", OWN[i].name, error->message);
	}
	/* the key under + without Shift means the same */
	ai_keymap_bind(keymap, AI_KEYMAP_STATE_GLOBAL, "C-=", "zoom-in", NULL);
	/* the candidates come from the index, so each letter asks it again */
	g_signal_connect_object(MB(self), "input-changed", G_CALLBACK(on_search_input), self, 0);

	for (i = 0; panels[i] != NULL; i++)
	{
		PanelAction *action;

		if (panels[i]->action == NULL)
			continue;
		action = g_new0(PanelAction, 1);
		action->window = self;
		action->panel = panels[i]->id;
		ai_actions_register(actions, panels[i]->action, NULL, NULL, on_panel_action, action, g_free);
	}
	if (ai_gui_conversation_register_actions != NULL)
		ai_gui_conversation_register_actions(actions, which_pane, self);
#define REGISTER(file) \
	if (ai_gui_##file##_register != NULL) \
		ai_gui_##file##_register(self);
	AI_GUI_HOOK_FILES(REGISTER)
#undef REGISTER
	ai_actions_set_enabled_func(actions, why_not, self, NULL);
}

/* ================================================================
 * Menus
 * ================================================================ */

static void
menu_add(GMenu *menu, const gchar *label, const gchar *action)
{
	g_autoptr(GMenuItem) item = g_menu_item_new(label, NULL);

	g_menu_item_set_action_and_target(item, "win.run", "s", action);
	g_menu_append_item(menu, item);
}

static GMenu *
menu_next(GMenu *menu, GMenu *section)
{
	g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
	g_object_unref(section);
	return g_menu_new();
}

GMenuModel *
ai_gui_window_build_menu(void)
{
	GMenu *menu = g_menu_new();
	GMenu *section = g_menu_new();

	menu_add(section, _("New session"), "new-session");
	menu_add(section, _("New session in a worktree…"), "new-session-worktree");
	menu_add(section, _("Open a folder…"), "choose-folder");
	menu_add(section, _("Fork this session"), "fork-session");
	menu_add(section, _("Sessions of other programs…"), "import-sessions");
	section = menu_next(menu, section);
	menu_add(section, _("Split right…"), "split-right");
	menu_add(section, _("Split below…"), "split-below");
	menu_add(section, _("Open in its own window"), "pop-out");
	menu_add(section, _("Only the conversation"), "zen");
	section = menu_next(menu, section);
	menu_add(section, _("Find…"), "search-transcript");
	menu_add(section, _("Expand everything"), "expand-all");
	menu_add(section, _("Collapse everything"), "collapse-all");
	menu_add(section, _("Copy the transcript"), "copy-transcript");
	menu_add(section, _("Export…"), "export");
	menu_add(section, _("Clear the conversation"), "clear-session");
	section = menu_next(menu, section);
	menu_add(section, _("Run any action…"), "execute-command");
	menu_add(section, _("Keys"), "describe-bindings");
	menu_add(section, _("Theme…"), "themes");
	menu_add(section, _("Preferences"), "preferences");
	menu_add(section, _("First steps"), "welcome");
	menu_add(section, _("Check for updates"), "update status");
	menu_add(section, _("About ai-gui"), "about");
	menu_add(section, _("Quit"), "quit");
	g_object_unref(menu_next(menu, section));
	return G_MENU_MODEL(menu);
}

static gboolean
drop_targets(gpointer user_data)
{
	AiGuiWindow *self = user_data;

	g_list_free_full((GList *)g_steal_pointer(&self->targets), g_object_unref);
	return G_SOURCE_REMOVE;
}

static void
on_menu_closed(GtkPopover *popover, gpointer user_data)
{
	/* the item's action comes after this: it still needs them */
	g_idle_add_full(G_PRIORITY_LOW, drop_targets, g_object_ref(user_data), g_object_unref);
}

void
ai_gui_window_popup_session_menu(AiGuiWindow *self, GtkWidget *parent, gdouble x, gdouble y, GList *sessions)
{
	g_autoptr(GMenu) menu = g_menu_new();
	GMenu *section = g_menu_new();
	AiGuiSession *first = sessions->data;
	gboolean several = sessions->next != NULL;
	GdkRectangle at = { (gint)x, (gint)y, 1, 1 };
	AiThreadLifecycle lifecycle = ai_gui_session_get_lifecycle(first);
	graphene_point_t point;
	GtkWidget *popover;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	g_list_free_full((GList *)g_steal_pointer(&self->targets), g_object_unref);
	self->targets = copy_sessions(sessions);

	if (!several)
	{
		menu_add(section, _("Rename"), "rename-session");
		menu_add(section, _("Fork"), "fork-session");
		menu_add(section, _("Open in its own window"), "pop-out");
		section = menu_next(menu, section);
	}
	menu_add(section, lifecycle == AI_THREAD_PINNED ? _("Unpin") : _("Pin"), "pin-session");
	menu_add(section, _("Snooze…"), "snooze-session");
	menu_add(section, lifecycle == AI_THREAD_SETTLED ? _("Not settled") : _("Settled"), "settle-session");
	menu_add(section, lifecycle == AI_THREAD_ARCHIVED ? _("Bring back from the archive") : _("Archive"), "archive-session");
	menu_add(section, _("Mark as not read"), "mark-unread");
	section = menu_next(menu, section);
	if (ai_gui_session_get_open(first))
		menu_add(section, _("Close"), "close-session");
	menu_add(section, several ? _("Delete them…") : _("Delete…"), "delete-session");
	g_object_unref(menu_next(menu, section));

	/* On the pages and not on the list: a popover's parent has to let it
	 * be placed, which a widget of our own would have to do itself. */
	if (gtk_widget_compute_point(parent, self->pages, &GRAPHENE_POINT_INIT((gfloat)x, (gfloat)y), &point))
	{
		at.x = (gint)point.x;
		at.y = (gint)point.y;
	}
	if (self->menu_popover != NULL)
		gtk_widget_unparent(self->menu_popover);
	popover = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
	g_set_weak_pointer(&self->menu_popover, popover);
	gtk_popover_set_has_arrow(GTK_POPOVER(popover), FALSE);
	gtk_widget_set_halign(popover, GTK_ALIGN_START);
	gtk_widget_set_parent(popover, self->pages);
	gtk_popover_set_pointing_to(GTK_POPOVER(popover), &at);
	g_signal_connect(popover, "closed", G_CALLBACK(on_menu_closed), self);
	gtk_popover_popup(GTK_POPOVER(popover));
}
