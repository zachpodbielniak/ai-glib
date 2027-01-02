/*
 * ai-gui-panel-pr.c - Pull and merge requests: checks, reviews, merging
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Arguments: a number, or "review" or "merge" for the one of this branch.
 *
 * Everything that is written here comes from other people.  It is shown as
 * plain text and is never a prompt by itself.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include "vcs/ai-vcs-private.h"

#include <string.h>

/* The checks and the words of one request. */
typedef struct
{
	GList *checks;
	GList *notes;
	gchar *error;
} More;

typedef struct
{
	const gchar *state;      /* "open", "closed", "all" */
	gchar       *soon;
	gchar       *branch;
	GHashTable  *more;       /* number -> More */
	guint        reading;    /* the number whose details are on the way */
} Requests;

typedef struct
{
	gchar  *directory;
	gchar  *state;
	guint   number;
	gint    method;
	gchar  *head;
	gchar  *text;
	AiForgeRequest *shown;    /* the one on screen, and no newer one */
} Ask;

typedef struct
{
	GList *list;
	gchar *branch;
} Listed;

static void
more_free(gpointer data)
{
	More *more = data;

	g_list_free_full(more->checks, g_object_unref);
	g_list_free_full(more->notes, g_object_unref);
	g_free(more->error);
	g_free(more);
}

static void
requests_free(gpointer data)
{
	Requests *self = data;

	g_free(self->soon);
	g_free(self->branch);
	g_hash_table_unref(self->more);
	g_free(self);
}

static void
ask_free(gpointer data)
{
	Ask *ask = data;

	g_free(ask->directory);
	g_free(ask->state);
	g_free(ask->head);
	g_free(ask->text);
	g_clear_object(&ask->shown);
	g_free(ask);
}

static void
listed_free(gpointer data)
{
	Listed *listed = data;

	g_list_free_full(listed->list, g_object_unref);
	g_free(listed->branch);
	g_free(listed);
}

static Ask *
ask_new(AiGuiKit *kit, AiForgeRequest *request)
{
	Ask *ask = g_new0(Ask, 1);

	ask->directory = g_strdup(ai_gui_kit_directory(kit));
	ask->state = g_strdup(((Requests *)ai_gui_kit_state(kit))->state);
	if (request != NULL)
	{
		ask->number = ai_forge_request_get_number(request);
		ask->head = g_strdup(ai_forge_request_get_head_commit(request));
		ask->shown = g_object_ref(request);
	}
	return ask;
}

/* ---- watching ---------------------------------------------------------------------- */

/* Watches belong to the window: closing the panel does not end one. */
static GHashTable *
watches(AiGuiKit *kit)
{
	AiGuiWindow *window = ai_gui_kit_window(kit);
	GHashTable *all;

	if (window == NULL)
		return NULL;
	all = g_object_get_data(G_OBJECT(window), "ai-gui-watches");
	if (all == NULL)
	{
		all = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
		g_object_set_data_full(G_OBJECT(window), "ai-gui-watches", all, (GDestroyNotify)g_hash_table_unref);
	}
	return all;
}

static void
on_watch_changed(AiWatch *watch, gpointer user_data)
{
	AiGuiWindow *window = user_data;
	GList *changes = ai_watch_take_changes(watch);
	GList *l;

	for (l = changes; l != NULL; l = l->next)
	{
		g_autofree gchar *line = ai_gui_plain_line(ai_watch_change_get_summary(l->data));

		ai_gui_window_toast(window, "%s", line);
	}
	if (changes != NULL && g_object_get_data(G_OBJECT(watch), "compose") != NULL)
	{
		/* Framed by the library as somebody else's words; the person
		 * reads it and sends it, or not. */
		g_autofree gchar *prompt = ai_watch_dup_prompt(watch, changes);

		ai_gui_window_compose(window, prompt);
	}
	g_list_free_full(changes, g_object_unref);
}

static void
on_watch_finished(AiWatch *watch, const gchar *reason, gpointer user_data)
{
	AiGuiWindow *window = user_data;
	GHashTable *all = g_object_get_data(G_OBJECT(window), "ai-gui-watches");
	g_autofree gchar *line = ai_gui_plain_line(reason);

	ai_gui_window_toast(window, _("No longer watching: %s"), line);
	if (all != NULL)
		g_hash_table_remove(all, g_object_get_data(G_OBJECT(watch), "url"));
}

static void
on_watch_how(AiGuiKit *kit, const gchar *value, gpointer data)
{
	GHashTable *all = watches(kit);
	g_autoptr(GError) error = NULL;
	AiWatch *watch = ai_watch_new(data, &error);

	if (watch == NULL || all == NULL)
	{
		ai_gui_kit_say(kit, "%s", error != NULL ? error->message : _("There is no window to tell"));
		g_clear_object(&watch);
		return;
	}
	g_object_set_data(G_OBJECT(watch), "compose", GINT_TO_POINTER(strcmp(value, "compose") == 0));
	g_object_set_data_full(G_OBJECT(watch), "url", g_strdup(data), g_free);
	g_signal_connect_object(watch, "changed", G_CALLBACK(on_watch_changed), ai_gui_kit_window(kit), 0);
	g_signal_connect_object(watch, "finished", G_CALLBACK(on_watch_finished), ai_gui_kit_window(kit), 0);
	g_hash_table_replace(all, g_strdup(data), watch);
	ai_watch_start(watch);
	ai_gui_kit_say(kit, _("Watching it until it is merged or closed"));
	ai_gui_kit_refresh(kit);
}

static gboolean
is_watched(AiGuiKit *kit, AiForgeRequest *request)
{
	GHashTable *all = watches(kit);

	return all != NULL && ai_forge_request_get_url(request) != NULL &&
		g_hash_table_contains(all, ai_forge_request_get_url(request));
}

static void
act_watch(AiGuiKit *kit, AiGuiRow *row)
{
	const gchar *url = ai_forge_request_get_url(row->data);
	GList *candidates = NULL;

	if (is_watched(kit, row->data))
	{
		ai_watch_stop(g_hash_table_lookup(watches(kit), url));
		g_hash_table_remove(watches(kit), url);
		ai_gui_kit_say(kit, _("No longer watching it"));
		ai_gui_kit_refresh(kit);
		return;
	}
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("Tell me"), _("checks, reviews, comments, conflicts"), "tell"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("Tell me, and write a message about it"),
	                           _("in the message field; you send it"), "compose"));
	ai_gui_kit_ask(kit, "panel-watch", _("When it changes"), NULL, candidates, TRUE, NULL, on_watch_how, g_strdup(url), g_free);
}

/* ---- reading ------------------------------------------------------------------------- */

static gpointer
do_list(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiForge) forge = ai_forge_new(ask->directory);
	g_autoptr(GError) problem = NULL;
	Listed *listed = g_new0(Listed, 1);

	listed->list = ai_forge_list_requests(forge, ask->state, cancellable, &problem);
	if (problem != NULL)
	{
		listed_free(listed);
		g_propagate_error(error, g_steal_pointer(&problem));
		return NULL;
	}
	listed->branch = ai_vcs_git_line(ask->directory, cancellable, NULL, "branch", "--show-current", NULL);
	return listed;
}

static void
state_of(AiForgeRequest *request, const gchar **word, AiGuiTone *tone)
{
	const gchar *state = ai_forge_request_get_state(request);

	if (ai_forge_request_get_is_draft(request))
	{
		*word = _("draft");
		*tone = AI_GUI_TONE_DIM;
	}
	else if (g_strcmp0(state, "merged") == 0)
	{
		*word = _("merged");
		*tone = AI_GUI_TONE_WORK;
	}
	else if (g_strcmp0(state, "closed") == 0)
	{
		*word = _("closed");
		*tone = AI_GUI_TONE_BAD;
	}
	else
	{
		*word = _("open");
		*tone = AI_GUI_TONE_OK;
	}
}

static void act_review(AiGuiKit *kit, AiGuiRow *row);
static void act_merge(AiGuiKit *kit, AiGuiRow *row);

static void
begin(AiGuiKit *kit, const gchar *argument)
{
	Requests *self = ai_gui_kit_state(kit);
	const gchar *word = strchr(argument, ' ') != NULL ? strchr(argument, ' ') + 1 : argument;
	gboolean merge = g_str_has_prefix(argument, "merge"), review = g_str_has_prefix(argument, "review");
	AiGuiRow *row;

	/* By number, or the one of the branch that is checked out. */
	if (g_ascii_isdigit(*word))
	{
		if (!ai_gui_kit_select(kit, word))
			ai_gui_kit_say(kit, _("#%s is not among these"), word);
	}
	else if (self->branch != NULL)
	{
		guint i;

		for (i = 0; i < ai_gui_kit_get_n_rows(kit); i++)
		{
			row = ai_gui_kit_get_row(kit, i);
			if (row->data != NULL && g_strcmp0(ai_forge_request_get_head(row->data), self->branch) == 0)
			{
				ai_gui_kit_select(kit, row->id);
				break;
			}
		}
	}
	row = ai_gui_kit_get_selected(kit);
	if (row != NULL && merge)
		act_merge(kit, row);
	else if (row != NULL && review)
		act_review(kit, row);
}

static void
on_listed(AiGuiKit *kit, gpointer result, const GError *error)
{
	Requests *self = ai_gui_kit_state(kit);
	Listed *listed = result;
	GPtrArray *rows;
	GList *l;
	g_autofree gchar *caption = NULL;
	g_autofree gchar *soon = g_steal_pointer(&self->soon);
	guint pass;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	g_free(self->branch);
	self->branch = g_strdup(listed->branch);
	g_hash_table_remove_all(self->more);
	self->reading = 0;
	if (listed->list == NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "media-playlist-shuffle-symbolic", strcmp(self->state, "open") == 0 ? _("No open pull request") : _("No pull request"),
		                      _("Commit and push a branch, then open one from the Commit panel (R)."));
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (pass = 0; pass < 2; pass++)
	{
		gboolean first = TRUE;

		for (l = listed->list; l != NULL; l = l->next)
		{
			AiForgeRequest *request = l->data;
			gboolean mine = self->branch != NULL && g_strcmp0(ai_forge_request_get_head(request), self->branch) == 0;
			g_autofree gchar *id = g_strdup_printf("%u", ai_forge_request_get_number(request));
			g_autofree gchar *about = NULL;
			const gchar *word;
			AiGuiTone tone;
			AiGuiRow *row;

			if (mine != (pass == 0))
				continue;
			if (first)
				g_ptr_array_add(rows, ai_gui_row_new_heading(mine ? _("This branch") : _("Others")));
			first = FALSE;
			about = g_strdup_printf("#%s \xc2\xb7 %s \xc2\xb7 %s \xe2\x86\x92 %s", id, ai_forge_request_get_author(request) != NULL
			                        ? ai_forge_request_get_author(request) : "?", ai_forge_request_get_head(request),
			                        ai_forge_request_get_base(request));
			row = ai_gui_row_new(id, ai_forge_request_get_title(request), about);
			state_of(request, &word, &tone);
			ai_gui_row_set_badge(row, word, tone);
			row->icon = is_watched(kit, request) ? "view-reveal-symbolic" : "media-playlist-shuffle-symbolic";
			row->tone = is_watched(kit, request) ? AI_GUI_TONE_WORK : tone;
			ai_gui_row_set_data(row, g_object_ref(request), g_object_unref);
			g_ptr_array_add(rows, row);
		}
	}
	caption = g_strdup_printf(ngettext_gui("%u pull request \xc2\xb7 %s", "%u pull requests \xc2\xb7 %s", g_list_length(listed->list)),
	                          g_list_length(listed->list), self->state);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	ai_gui_kit_update_detail(kit);
	if (soon != NULL)
		begin(kit, soon);
}

static void
on_refresh(AiGuiKit *kit)
{
	if (!ai_gui_kit_need_session(kit))
		return;
	ai_gui_kit_show_loading(kit, _("Asking the forge…"));
	ai_gui_kit_load(kit, do_list, ask_new(kit, NULL), ask_free, on_listed, listed_free);
}

static gpointer
do_more(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiForge) forge = ai_forge_new(ask->directory);
	g_autoptr(GError) problem = NULL;
	More *more = g_new0(More, 1);

	more->checks = ai_forge_list_checks(forge, ask->number, cancellable, &problem);
	if (problem == NULL)
		more->notes = ai_forge_list_comments(forge, ask->number, cancellable, &problem);
	if (problem != NULL && g_error_matches(problem, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		more_free(more);
		g_propagate_error(error, g_steal_pointer(&problem));
		return NULL;
	}
	if (problem != NULL)
		more->error = g_strdup(problem->message);
	return more;
}

static void
on_more(AiGuiKit *kit, gpointer result, const GError *error)
{
	Requests *self = ai_gui_kit_state(kit);
	More *more = result;
	More *kept;

	if (more == NULL)
		return;
	kept = g_new0(More, 1);
	kept->checks = g_steal_pointer(&more->checks);
	kept->notes = g_steal_pointer(&more->notes);
	kept->error = g_steal_pointer(&more->error);
	g_hash_table_replace(self->more, GUINT_TO_POINTER(self->reading), kept);
	self->reading = 0;
	ai_gui_kit_update_detail(kit);
}

static void
on_check_clicked(GtkButton *button, gpointer user_data)
{
	ai_gui_kit_open_uri(user_data, g_object_get_data(G_OBJECT(button), "url"));
}

static void
checks_card(AiGuiKit *kit, GtkWidget *page, More *more)
{
	static const struct { const gchar *word; AiGuiTone tone; const gchar *icon; } looks[] = {
		{ N_("running"), AI_GUI_TONE_WARN, "content-loading-symbolic" }, { N_("passed"), AI_GUI_TONE_OK, "object-select-symbolic" },
		{ N_("failed"), AI_GUI_TONE_BAD, "window-close-symbolic" }, { N_("skipped"), AI_GUI_TONE_DIM, "media-skip-forward-symbolic" }
	};
	GtkWidget *card = ai_gui_card_new(page, _("Checks"));
	GList *l;

	if (more->checks == NULL)
		ai_gui_card_text(card, _("No checks ran for the newest commit."), FALSE, TRUE);
	for (l = more->checks; l != NULL; l = l->next)
	{
		guint state = MIN((guint)ai_forge_check_get_state(l->data), G_N_ELEMENTS(looks) - 1);
		g_autofree gchar *name = ai_gui_plain_line(ai_forge_check_get_name(l->data));
		GtkWidget *button = ai_gui_card_button(card, name, looks[state].icon, G_CALLBACK(on_check_clicked), kit);

		gtk_box_append(GTK_BOX(gtk_button_get_child(GTK_BUTTON(button))), ai_gui_badge_new(_(looks[state].word), looks[state].tone));
		gtk_widget_set_hexpand(gtk_widget_get_next_sibling(gtk_widget_get_first_child(gtk_button_get_child(GTK_BUTTON(button)))), TRUE);
		g_object_set_data_full(G_OBJECT(button), "url", g_strdup(ai_forge_check_get_url(l->data)), g_free);
		gtk_widget_set_sensitive(button, ai_forge_check_get_url(l->data) != NULL);
	}
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	Requests *self = ai_gui_kit_state(kit);
	AiForgeRequest *request = row->data;
	guint number = ai_forge_request_get_number(request);
	GtkWidget *page = ai_gui_card_page(), *card;
	More *more = g_hash_table_lookup(self->more, GUINT_TO_POINTER(number));
	const gchar *word;
	AiGuiTone tone;
	g_autofree gchar *branches = g_strdup_printf("%s \xe2\x86\x92 %s", ai_forge_request_get_head(request), ai_forge_request_get_base(request));
	g_autofree gchar *head = ai_forge_request_get_head_commit(request) != NULL ? g_strdup_printf("%.12s", ai_forge_request_get_head_commit(request)) : NULL;
	GList *l;

	state_of(request, &word, &tone);
	card = ai_gui_card_new(page, NULL);
	gtk_widget_add_css_class(ai_gui_card_text(card, ai_forge_request_get_title(request), FALSE, FALSE), "heading");
	ai_gui_card_fact(card, _("State"), word, tone);
	ai_gui_card_fact(card, _("By"), ai_forge_request_get_author(request), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Branch"), branches, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Newest commit"), head, AI_GUI_TONE_DIM);
	if (is_watched(kit, request))
		ai_gui_card_fact(card, _("Watched"), _("until it is merged or closed"), AI_GUI_TONE_WORK);
	if (ai_forge_request_get_body(request) != NULL && *ai_forge_request_get_body(request) != '\0')
		ai_gui_card_markdown(ai_gui_card_new(page, _("Description")), ai_forge_request_get_body(request));
	if (more == NULL)
	{
		ai_gui_card_text(ai_gui_card_new(page, _("Checks and comments")), _("Reading…"), FALSE, TRUE);
		if (self->reading != number)
		{
			self->reading = number;
			ai_gui_kit_load_detail(kit, do_more, ask_new(kit, request), ask_free, on_more, more_free);
		}
		return page;
	}
	if (more->error != NULL)
		ai_gui_card_text(ai_gui_card_new(page, _("Checks and comments")), more->error, FALSE, TRUE);
	else
		checks_card(kit, page, more);
	if (more->notes != NULL)
		gtk_box_append(GTK_BOX(page), ai_gui_card_heading(_("Comments and reviews")));
	for (l = more->notes; l != NULL; l = l->next)
	{
		const gchar *path = ai_forge_note_get_path(l->data);
		g_autofree gchar *when = ai_gui_kit_dup_iso_time(ai_forge_note_get_created(l->data));
		g_autofree gchar *where = path == NULL ? NULL : ai_forge_note_get_line(l->data) > 0
			? g_strdup_printf("%s:%u", path, ai_forge_note_get_line(l->data)) : g_strdup(path);

		card = ai_gui_card_new(page, NULL);
		ai_gui_card_fact(card, ai_forge_note_get_author(l->data) != NULL ? ai_forge_note_get_author(l->data) : "?",
		                 *when != '\0' ? when : " ", AI_GUI_TONE_DIM);
		if (where != NULL)
			ai_gui_card_text(card, where, TRUE, TRUE);
		ai_gui_card_markdown(card, ai_forge_note_get_body(l->data));
	}
	return page;
}

/* ---- what can be done ------------------------------------------------------------------- */

static void
on_done(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("Done"));
	ai_gui_kit_refresh(kit);
}

static void
act_review(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *argument = g_strdup_printf("pr %u", ai_forge_request_get_number(row->data));

	if (ai_gui_kit_window(kit) == NULL)
		return;
	/* The review is about what is on screen here, so that object goes. */
	g_object_set_data_full(G_OBJECT(ai_gui_kit_window(kit)), "ai-shown-request", g_object_ref(row->data), g_object_unref);
	ai_gui_window_open_panel(ai_gui_kit_window(kit), "diff", argument);
}

static gpointer
do_comment(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiForge) forge = ai_forge_new(ask->directory);

	return GINT_TO_POINTER(ai_forge_comment(forge, ask->number, ask->text, cancellable, error));
}

static void
on_comment_text(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Ask *ask = ask_new(kit, data);

	ask->text = g_strdup(value);
	g_strstrip(ask->text);
	if (*ask->text == '\0')
		ask_free(ask);
	else
		ai_gui_kit_act(kit, _("Posting the comment"), do_comment, ask, ask_free, on_done, NULL);
}

static void
act_comment(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *title = g_strdup_printf(_("Comment on #%u"), ai_forge_request_get_number(row->data));

	ai_gui_kit_write(kit, title, _("Everybody who can see the pull request can read it. Ctrl+Enter posts it."), NULL,
	                 _("Post the comment"), on_comment_text, g_object_ref(row->data), g_object_unref);
}

static gpointer
do_approve(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiForge) forge = ai_forge_new(ask->directory);

	return GINT_TO_POINTER(ai_forge_review_request(forge, ask->shown, AI_FORGE_REVIEW_APPROVE, NULL, cancellable, error));
}

static void
on_approve(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	ai_gui_kit_act(kit, _("Approving"), do_approve, ask_new(kit, data), ask_free, on_done, NULL);
}

static void
act_approve(AiGuiKit *kit, AiGuiRow *row)
{
	AiForgeRequest *request = row->data;
	g_autofree gchar *title = g_strdup_printf(_("Approve #%u?"), ai_forge_request_get_number(request));
	g_autofree gchar *text = g_strdup_printf(_("%s\n\nAt commit %.12s. If somebody pushed since, nothing is approved.\nThe approval is posted under your name on the forge. To comment on lines first, use Review."),
	                                         ai_forge_request_get_title(request), ai_forge_request_get_head_commit(request) != NULL ? ai_forge_request_get_head_commit(request) : "?");

	ai_gui_kit_confirm(kit, title, text, _("Approve"), FALSE, on_approve, g_object_ref(request), g_object_unref);
}

static gpointer
do_merge(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiForge) forge = ai_forge_new(ask->directory);

	return GINT_TO_POINTER(ai_forge_merge(forge, ask->number, (AiForgeMergeMethod)ask->method, ask->head, cancellable, error));
}

static void
on_merge(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Ask *from = data;
	Ask *ask = g_new0(Ask, 1);
	g_autofree gchar *doing = g_strdup_printf(_("Merging #%u"), from->number);

	ask->directory = g_strdup(from->directory);
	ask->number = from->number;
	ask->head = g_strdup(from->head);
	ask->method = from->method;
	ai_gui_kit_act(kit, doing, do_merge, ask, ask_free, on_done, NULL);
}

static void
on_merge_method(AiGuiKit *kit, const gchar *value, gpointer data)
{
	static const gchar *const verbs[] = { N_("Merge with a merge commit"), N_("Squash into one commit"), N_("Rebase onto it") };
	Requests *self = ai_gui_kit_state(kit);
	AiForgeRequest *request = data;
	More *more = g_hash_table_lookup(self->more, GUINT_TO_POINTER(ai_forge_request_get_number(request)));
	Ask *ask = ask_new(kit, request);
	g_autofree gchar *title = g_strdup_printf(_("Merge #%u into %s?"), ai_forge_request_get_number(request), ai_forge_request_get_base(request));
	g_autoptr(GString) text = g_string_new(NULL);
	guint failed = 0, running = 0;
	GList *l;

	ask->method = (gint)CLAMP(g_ascii_strtoll(value, NULL, 10), 0, 2);
	for (l = more != NULL ? more->checks : NULL; l != NULL; l = l->next)
	{
		failed += ai_forge_check_get_state(l->data) == AI_FORGE_CHECK_FAILED;
		running += ai_forge_check_get_state(l->data) == AI_FORGE_CHECK_PENDING;
	}
	g_string_append_printf(text, _("%s\n\nAt commit %.12s. If somebody pushed since, nothing is merged."), ai_forge_request_get_title(request),
	                       ask->head != NULL ? ask->head : "?");
	if (more == NULL)
		g_string_append(text, _("\n\nIts checks have not been read."));
	else if (failed + running > 0)
		g_string_append_printf(text, _("\n\n%u checks failed and %u are still running."), failed, running);
	ai_gui_kit_confirm(kit, title, text->str, _(verbs[ask->method]), failed > 0, on_merge, ask, ask_free);
}

static void
act_merge(AiGuiKit *kit, AiGuiRow *row)
{
	GList *candidates = NULL;

	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("Squash"), _("one commit"), "1"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("Merge commit"), _("keeps every commit"), "0"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("Rebase"), _("its commits on top"), "2"));
	ai_gui_kit_ask(kit, "panel-merge", _("Merge how"), NULL, candidates, TRUE, NULL, on_merge_method, g_object_ref(row->data), g_object_unref);
}

static gchar *
why_open(AiGuiKit *kit, AiGuiRow *row)
{
	const gchar *state = row != NULL ? ai_forge_request_get_state(row->data) : NULL;

	return g_strcmp0(state, "open") == 0 || g_strcmp0(state, "opened") == 0 ? NULL : g_strdup("");
}

static void
act_browser(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_open_uri(kit, ai_forge_request_get_url(row->data));
}

static void
act_link(AiGuiKit *kit, AiGuiRow *row)
{
	AiWorkSession *work = ai_gui_session_get_work(ai_gui_kit_session(kit));
	g_autoptr(GError) error = NULL;

	if (work == NULL || !ai_work_session_add_link(work, ai_forge_request_get_url(row->data), &error))
		ai_gui_kit_say(kit, "%s", error != NULL ? error->message : _("This conversation is not registered yet"));
	else
	{
		ai_gui_session_publish_work(ai_gui_kit_session(kit));
		ai_gui_kit_say(kit, _("Linked: the next turn is given what it says"));
	}
}

static void
act_state(AiGuiKit *kit, AiGuiRow *row)
{
	Requests *self = ai_gui_kit_state(kit);

	self->state = strcmp(self->state, "open") == 0 ? "closed" : strcmp(self->state, "closed") == 0 ? "all" : "open";
	ai_gui_kit_say(kit, _("Showing: %s"), self->state);
	ai_gui_kit_refresh(kit);
}

static gchar *
why_watch(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && !is_watched(kit, row->data) ? why_open(kit, row) : g_strdup("");
}

static gchar *
why_unwatch(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && is_watched(kit, row->data) ? NULL : g_strdup("");
}

static const AiGuiAct ACTS[] = {
	{ "v", N_("Review"), NULL, AI_GUI_ACT_PRIMARY, act_review, NULL },
	{ "M", N_("Merge"), NULL, AI_GUI_ACT_PRIMARY, act_merge, why_open },
	{ "w", N_("Watch"), NULL, AI_GUI_ACT_PRIMARY, act_watch, why_watch },
	{ "w", N_("Stop watching"), NULL, AI_GUI_ACT_PRIMARY, act_watch, why_unwatch },
	{ "a", N_("Approve"), NULL, 0, act_approve, why_open },
	{ "c", N_("Comment"), NULL, 0, act_comment, NULL },
	{ "L", N_("Link to this conversation"), NULL, 0, act_link, NULL },
	{ "o", N_("Open in the browser"), NULL, 0, act_browser, NULL },
	{ "s", N_("Open, closed or all"), NULL, AI_GUI_ACT_PANEL, act_state, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	Requests *self = ai_gui_kit_state(kit);

	g_free(self->soon);
	self->soon = g_strdup(argument);
	ai_gui_kit_refresh(kit);
}

static GtkWidget *
pr_create(AiGuiWindow *window, const gchar *argument)
{
	Requests *self = g_new0(Requests, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, requests_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	self->state = "open";
	self->soon = g_strdup(argument);
	self->more = g_hash_table_new_full(NULL, NULL, NULL, more_free);
	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_go(kit, "pr", on_go);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_pr = {
	"pr", N_("Pull requests"), "media-playlist-shuffle-symbolic", "review-pr", FALSE,
	pr_create, ai_gui_kit_set_session, ai_gui_kit_key
};
