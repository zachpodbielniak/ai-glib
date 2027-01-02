/*
 * ai-gui-panel-issues.c - What this conversation is about, and what else is open
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Linked issues and pull requests come from the work session, open issues
 * from AiForge.  Everything they say is somebody else's text.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

enum
{
	ROW_LINKED = 1,
	ROW_OPEN
};

/* A row: a link of the conversation, or an issue the forge listed. */
typedef struct
{
	gchar   *url;
	gchar   *relationship;
	AiIssue *issue;
} Issue;

typedef struct
{
	GPtrArray *issues;   /* AiIssue */
	gchar     *problem;  /* why there is no list of open ones */
} Found;

typedef struct
{
	GHashTable *read;     /* address -> AiIssue with its comments */
	gchar      *reading;
} State;

static void
state_free(gpointer data)
{
	State *self = data;

	g_hash_table_unref(self->read);
	g_free(self->reading);
	g_free(self);
}

static void
issue_free(gpointer data)
{
	Issue *issue = data;

	g_free(issue->url);
	g_free(issue->relationship);
	g_clear_object(&issue->issue);
	g_free(issue);
}

static void
found_free(gpointer data)
{
	Found *found = data;

	g_ptr_array_unref(found->issues);
	g_free(found->problem);
	g_free(found);
}

static gpointer
do_find(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(input);
	g_autoptr(GError) problem = NULL;
	Found *found = g_new0(Found, 1);
	GList *list, *l;

	found->issues = g_ptr_array_new_with_free_func(g_object_unref);
	list = ai_forge_list_issues(forge, NULL, cancellable, &problem);
	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(found->issues, l->data);
	g_list_free(list);
	if (g_error_matches(problem, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		found_free(found);
		g_propagate_error(error, g_steal_pointer(&problem));
		return NULL;
	}
	/* What is linked can be shown without them. */
	if (problem != NULL)
		found->problem = g_strdup(problem->message);
	return found;
}

typedef struct
{
	gchar *directory;
	guint  number;
} One;

static void
one_free(gpointer data)
{
	g_free(((One *)data)->directory);
	g_free(data);
}

static gpointer
do_one(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(((One *)input)->directory);

	return ai_forge_get_issue(forge, ((One *)input)->number, cancellable, error);
}

static void
on_one(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);

	if (result != NULL && self->reading != NULL)
		g_hash_table_replace(self->read, g_steal_pointer(&self->reading), g_object_ref(result));
	else
		return;   /* the row has what the list said, and that is shown */
	ai_gui_kit_update_detail(kit);
}

static gboolean
link_is_request(const gchar *url)
{
	return strstr(url, "/pull/") != NULL || strstr(url, "/pulls/") != NULL || strstr(url, "/merge_requests/") != NULL;
}

static AiWorkSession *
work_of(AiGuiKit *kit)
{
	return ai_gui_kit_session(kit) != NULL ? ai_gui_session_get_work(ai_gui_kit_session(kit)) : NULL;
}

static void
on_found(AiGuiKit *kit, gpointer result, const GError *error)
{
	Found *found = result;
	AiWorkSession *work = work_of(kit);
	g_auto(GStrv) links = work != NULL ? ai_work_session_dup_links(work) : NULL;
	GPtrArray *rows;
	guint i;
	g_autofree gchar *caption = NULL;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	if (links != NULL && links[0] != NULL)
		g_ptr_array_add(rows, ai_gui_row_new_heading(_("Linked to this session")));
	for (i = 0; links != NULL && links[i] != NULL; i++)
	{
		const gchar *title = ai_work_session_get_link_title(work, links[i]);
		const gchar *state = ai_work_session_get_link_state(work, links[i]);
		g_autofree gchar *id = g_strdup_printf("link %s", links[i]);
		AiGuiRow *row = ai_gui_row_new(id, title != NULL && *title != '\0' ? title : links[i], links[i]);
		Issue *issue = g_new0(Issue, 1);

		issue->url = g_strdup(links[i]);
		issue->relationship = g_strdup(ai_work_session_get_link_relationship(work, links[i]));
		row->icon = link_is_request(links[i]) ? "media-playlist-shuffle-symbolic" : "checkbox-symbolic";
		row->tone = AI_GUI_TONE_WORK;
		row->tag = ROW_LINKED;
		ai_gui_row_set_badge(row, state, g_strcmp0(state, "open") == 0 ? AI_GUI_TONE_OK : AI_GUI_TONE_DIM);
		ai_gui_row_set_data(row, issue, issue_free);
		g_ptr_array_add(rows, row);
	}
	if (found->issues->len > 0)
		g_ptr_array_add(rows, ai_gui_row_new_heading(_("On the forge")));
	for (i = 0; i < found->issues->len; i++)
	{
		AiIssue *found_issue = g_ptr_array_index(found->issues, i);
		Issue *issue = g_new0(Issue, 1);
		g_autofree gchar *labels = ai_issue_get_labels(found_issue) != NULL ? g_strjoinv(", ", (gchar **)ai_issue_get_labels(found_issue)) : g_strdup("");
		const gchar *assignee = ai_issue_get_assignee(found_issue);
		g_autofree gchar *about = g_strdup_printf("%s%s%s%s%s%s", g_ascii_isdigit(*ai_issue_get_key(found_issue)) ? "#" : "", ai_issue_get_key(found_issue), *labels != '\0' ? " \xc2\xb7 " : "", labels,
		                                          assignee != NULL && *assignee != '\0' ? " \xc2\xb7 " : "", assignee != NULL ? assignee : "");
		AiGuiRow *row = ai_gui_row_new(ai_issue_get_url(found_issue), ai_issue_get_title(found_issue), about);

		issue->url = g_strdup(ai_issue_get_url(found_issue));
		issue->issue = g_object_ref(found_issue);
		row->icon = "checkbox-symbolic";
		row->tag = ROW_OPEN;
		ai_gui_row_set_data(row, issue, issue_free);
		g_ptr_array_add(rows, row);
	}
	if (rows->len == 0)
	{
		g_ptr_array_unref(rows);
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "checkbox-symbolic", _("No issues"), found->problem != NULL ? found->problem
		                      : _("Nothing is open, and nothing is linked. Link an issue by its address with L; each turn is then given what it says."));
		return;
	}
	caption = g_strdup_printf(_("%u linked \xc2\xb7 %u open"), links != NULL ? g_strv_length(links) : 0, found->issues->len);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	if (found->problem != NULL)
		ai_gui_kit_show_error(kit, found->problem);
}

static void
on_refresh(AiGuiKit *kit)
{
	if (!ai_gui_kit_need_session(kit))
		return;
	ai_gui_kit_show_loading(kit, _("Asking the forge…"));
	ai_gui_kit_load(kit, do_find, g_strdup(ai_gui_kit_directory(kit)), g_free, on_found, found_free);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);
	Issue *issue = row->data;
	AiIssue *whole = g_hash_table_lookup(self->read, issue->url);
	AiIssue *known = whole != NULL ? whole : issue->issue;
	GtkWidget *page = ai_gui_card_page();
	GtkWidget *card = ai_gui_card_new(page, NULL);
	guint i;

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	if (known != NULL)
	{
		g_autofree gchar *labels = ai_issue_get_labels(known) != NULL ? g_strjoinv(", ", (gchar **)ai_issue_get_labels(known)) : NULL;

		ai_gui_card_fact(card, _("State"), ai_issue_get_state(known), AI_GUI_TONE_NONE);
		ai_gui_card_fact(card, _("Assigned to"), ai_issue_get_assignee(known), AI_GUI_TONE_NONE);
		ai_gui_card_fact(card, _("Labels"), labels, AI_GUI_TONE_NONE);
	}
	ai_gui_card_fact(card, _("Linked as"), issue->relationship, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Address"), issue->url, AI_GUI_TONE_DIM);
	if (row->tag == ROW_LINKED)
		ai_gui_card_text(ai_gui_card_new(page, NULL),
		                 _("Before each turn its description and comments are read and given to the model as somebody else's words."), FALSE, TRUE);
	if (known == NULL)
		return page;
	if (ai_issue_get_body(known) != NULL && *ai_issue_get_body(known) != '\0')
		ai_gui_card_markdown(ai_gui_card_new(page, _("Description")), ai_issue_get_body(known));
	else
		ai_gui_card_text(ai_gui_card_new(page, _("Description")), _("It has no description."), FALSE, TRUE);
	if (whole == NULL)
	{
		const gchar *number = ai_issue_get_key(known);

		/* The list has no comments: one more question for the one that is looked at. */
		while (number != NULL && *number != '\0' && !g_ascii_isdigit(*number))
			number++;
		if (number != NULL && *number != '\0' && g_strcmp0(self->reading, issue->url) != 0)
		{
			One *one = g_new0(One, 1);

			one->directory = g_strdup(ai_gui_kit_directory(kit));
			one->number = (guint)g_ascii_strtoull(number, NULL, 10);
			g_free(self->reading);
			self->reading = g_strdup(issue->url);
			ai_gui_kit_load_detail(kit, do_one, one, one_free, on_one, g_object_unref);
		}
		return page;
	}
	if (ai_issue_get_n_comments(whole) > 0)
		gtk_box_append(GTK_BOX(page), ai_gui_card_heading(_("Comments")));
	for (i = 0; i < ai_issue_get_n_comments(whole); i++)
	{
		const gchar *author, *body, *created;
		g_autofree gchar *when = NULL;

		if (!ai_issue_get_comment(whole, i, &author, &body, &created))
			continue;
		card = ai_gui_card_new(page, NULL);
		when = ai_gui_kit_dup_iso_time(created);
		ai_gui_card_fact(card, author != NULL ? author : "?", *when != '\0' ? when : " ", AI_GUI_TONE_DIM);
		ai_gui_card_markdown(card, body != NULL ? body : "");
	}
	return page;
}

static void
link_url(AiGuiKit *kit, const gchar *url)
{
	AiWorkSession *work = work_of(kit);
	g_autoptr(GError) error = NULL;

	if (work == NULL || !ai_work_session_add_link(work, url, &error))
	{
		ai_gui_kit_say(kit, "%s", error != NULL ? error->message : _("This conversation is not registered yet"));
		return;
	}
	ai_gui_session_publish_work(ai_gui_kit_session(kit));
	ai_gui_kit_say(kit, _("Linked"));
	ai_gui_kit_refresh(kit);
}

static void
on_url(AiGuiKit *kit, const gchar *value, gpointer data)
{
	g_autofree gchar *url = g_strstrip(g_strdup(value));

	if (*url != '\0')
		link_url(kit, url);
}

static void
act_add(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_ask(kit, "panel-link", _("Address of an issue or pull request"), NULL, NULL, FALSE,
	               _("What it says goes to the model with every turn"), on_url, NULL, NULL);
}

static void
act_link(AiGuiKit *kit, AiGuiRow *row)
{
	Issue *issue = row->data;
	AiWorkSession *work = work_of(kit);

	if (row->tag == ROW_OPEN)
	{
		link_url(kit, issue->url);
		return;
	}
	if (work != NULL && ai_work_session_remove_link(work, issue->url))
	{
		ai_gui_session_publish_work(ai_gui_kit_session(kit));
		ai_gui_kit_say(kit, _("No longer linked"));
		ai_gui_kit_refresh(kit);
	}
}

/* Another conversation, with a worktree if the person wants one: the
 * window's action asks. */
static void
act_work(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *line = g_strdup_printf("work-on-issue %s", ((Issue *)row->data)->url);

	if (ai_gui_kit_window(kit) != NULL)
		ai_actions_run(ai_gui_window_get_actions(ai_gui_kit_window(kit)), line);
}

static void
act_browser(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_open_uri(kit, ((Issue *)row->data)->url);
}

static gchar *
why_link(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && row->tag == ROW_OPEN ? NULL : g_strdup("");
}

static gchar *
why_unlink(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && row->tag == ROW_LINKED ? NULL : g_strdup("");
}

static const AiGuiAct ACTS[] = {
	{ "w", N_("Work on it"), NULL, AI_GUI_ACT_PRIMARY, act_work, NULL },
	{ "SPC", N_("Link here"), NULL, AI_GUI_ACT_PRIMARY, act_link, why_link },
	{ "SPC", N_("Unlink"), NULL, AI_GUI_ACT_PRIMARY, act_link, why_unlink },
	{ "o", N_("Open in the browser"), NULL, 0, act_browser, NULL },
	{ "L", N_("Link an address"), "insert-link-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_add, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
issues_create(AiGuiWindow *window, const gchar *argument)
{
	State *self = g_new0(State, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, state_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	self->read = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);

	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_issues = {
	"issues", N_("Issues"), "checkbox-symbolic", "issues", FALSE,
	issues_create, ai_gui_kit_set_session, ai_gui_kit_key
};
