/*
 * ai-gui-panel-issues.c - What this conversation is about, and what else is open
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Linked issues and pull requests come from the work session.  Open issues
 * come from gh, glab or tea, run in the project's folder with the login
 * they have; no token is seen here.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include "core/ai-json-util.h"
#include "vcs/ai-vcs-private.h"

#include <string.h>

enum
{
	ROW_LINKED = 1,
	ROW_OPEN
};

typedef struct
{
	gchar *url;
	gchar *title;
	gchar *body;
	gchar *author;
	gchar *state;
	gchar *labels;
	gint64 number;
} Issue;

typedef struct
{
	GPtrArray *issues;   /* Issue */
	gchar     *problem;  /* why there is no list of open ones */
} Found;

static void
issue_free(gpointer data)
{
	Issue *issue = data;

	g_free(issue->url);
	g_free(issue->title);
	g_free(issue->body);
	g_free(issue->author);
	g_free(issue->state);
	g_free(issue->labels);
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

/* GitHub says labels as objects, GitLab and Gitea's tool as words. */
static gchar *
read_labels(JsonObject *object)
{
	JsonArray *array = ai_json_get_array(object, "labels");
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; array != NULL && i < json_array_get_length(array) && i < 8; i++)
	{
		JsonNode *node = json_array_get_element(array, i);
		JsonObject *label = ai_json_array_get_object(array, i);
		const gchar *name = label != NULL ? ai_json_get_string(label, "name", NULL)
			: JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING ? json_node_get_string(node) : NULL;

		if (name != NULL)
			g_string_append_printf(out, "%s%s", out->len > 0 ? ", " : "", name);
	}
	return g_string_free(out, FALSE);
}

static void
read_issues(const gchar *text, GPtrArray *issues)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode *root;
	JsonArray *array;
	guint i;

	if (!json_parser_load_from_data(parser, text, -1, NULL))
		return;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_ARRAY(root))
		return;
	array = json_node_get_array(root);
	for (i = 0; i < json_array_get_length(array); i++)
	{
		JsonObject *object = ai_json_array_get_object(array, i);
		JsonObject *author;
		Issue *issue;
		const gchar *url;

		if (object == NULL)
			continue;
		url = ai_json_get_string(object, "url", NULL);
		if (ai_json_get_string(object, "web_url", NULL) != NULL)
			url = ai_json_get_string(object, "web_url", NULL);
		if (url == NULL)
			continue;
		author = ai_json_get_object(object, "author");
		issue = g_new0(Issue, 1);
		issue->url = g_strdup(url);
		issue->title = g_strdup(ai_json_get_string(object, "title", url));
		issue->body = g_strdup(ai_json_get_string(object, "body", ai_json_get_string(object, "description", "")));
		issue->author = g_strdup(author != NULL ? ai_json_get_string(author, "login", ai_json_get_string(author, "username", ""))
		                         : ai_json_get_string(object, "author", ""));
		issue->state = g_strdup(ai_json_get_string(object, "state", "open"));
		issue->labels = read_labels(object);
		issue->number = ai_json_get_int(object, "number", ai_json_get_int(object, "iid", ai_json_get_int(object, "index", 0)));
		g_ptr_array_add(issues, issue);
	}
}

static gpointer
do_find(gpointer input, GCancellable *cancellable, GError **error)
{
	static const gchar *const gh[] = {
		"gh", "issue", "list", "--json", "number,title,body,state,url,author,labels", "--limit", "50", NULL
	};
	static const gchar *const glab[] = { "glab", "issue", "list", "--output", "json", "--per-page", "50", NULL };
	static const gchar *const tea[] = {
		"tea", "issues", "list", "--output", "json", "--fields", "index,title,body,state,url,author,labels", "--limit", "50", NULL
	};
	g_autofree gchar *remote = ai_vcs_git_line(input, cancellable, NULL, "remote", "get-url", "origin", NULL);
	g_auto(AiVcsOutput) out = { 0 };
	g_autoptr(GError) problem = NULL;
	const gchar *const *argv;
	AiVcsRun run = { 0 };
	Found *found = g_new0(Found, 1);

	found->issues = g_ptr_array_new_with_free_func(issue_free);
	if (remote == NULL)
	{
		found->problem = g_strdup(_("This folder has no remote called origin, so there is nobody to ask for open issues."));
		return found;
	}
	argv = strstr(remote, "github") != NULL ? gh : strstr(remote, "gitlab") != NULL ? glab : tea;
	run.cwd = input;
	run.timeout_ms = AI_VCS_CONNECTOR_TIMEOUT_MS;
	run.max_output = 4 * 1024 * 1024;
	run.flags = AI_VCS_RUN_CONNECTOR;
	if (!ai_vcs_exec(&run, argv, cancellable, &out, &problem))
	{
		if (g_error_matches(problem, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			found_free(found);
			g_propagate_error(error, g_steal_pointer(&problem));
			return NULL;
		}
		found->problem = g_strdup_printf(_("%s could not list the open issues: %s"), argv[0], problem->message);
		return found;
	}
	{
		g_autofree gchar *text = ai_vcs_bytes_text(out.data);

		read_issues(text, found->issues);
	}
	return found;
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
		g_ptr_array_add(rows, ai_gui_row_new_heading(_("Linked to this conversation")));
	for (i = 0; links != NULL && links[i] != NULL; i++)
	{
		const gchar *title = ai_work_session_get_link_title(work, links[i]);
		const gchar *state = ai_work_session_get_link_state(work, links[i]);
		g_autofree gchar *id = g_strdup_printf("link %s", links[i]);
		AiGuiRow *row = ai_gui_row_new(id, title != NULL && *title != '\0' ? title : links[i], links[i]);
		Issue *issue = g_new0(Issue, 1);

		issue->url = g_strdup(links[i]);
		issue->title = g_strdup(title);
		issue->state = g_strdup(state);
		issue->labels = g_strdup(ai_work_session_get_link_relationship(work, links[i]));
		row->icon = link_is_request(links[i]) ? "emblem-shared-symbolic" : "checkbox-symbolic";
		row->tone = AI_GUI_TONE_WORK;
		row->tag = ROW_LINKED;
		ai_gui_row_set_badge(row, state, g_strcmp0(state, "open") == 0 ? AI_GUI_TONE_OK : AI_GUI_TONE_DIM);
		ai_gui_row_set_data(row, issue, issue_free);
		g_ptr_array_add(rows, row);
	}
	if (found->issues->len > 0)
		g_ptr_array_add(rows, ai_gui_row_new_heading(_("Open")));
	for (i = 0; i < found->issues->len; i++)
	{
		Issue *issue = g_ptr_array_index(found->issues, i);
		g_autofree gchar *about = g_strdup_printf("#%" G_GINT64_FORMAT "%s%s%s%s", issue->number,
		                                          *issue->author != '\0' ? " \xc2\xb7 " : "", issue->author,
		                                          *issue->labels != '\0' ? " \xc2\xb7 " : "", issue->labels);
		AiGuiRow *row = ai_gui_row_new(issue->url, issue->title, about);

		row->icon = "checkbox-symbolic";
		row->tag = ROW_OPEN;
		ai_gui_row_set_data(row, issue, issue_free);
		found->issues->pdata[i] = g_new0(Issue, 1);   /* taken */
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
	Issue *issue = row->data;
	GtkWidget *page = ai_gui_card_page();
	GtkWidget *card = ai_gui_card_new(page, NULL);

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_fact(card, _("State"), issue->state, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("By"), issue->author, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, row->tag == ROW_LINKED ? _("Linked as") : _("Labels"), issue->labels, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Address"), issue->url, AI_GUI_TONE_DIM);
	if (issue->body != NULL && *issue->body != '\0')
		ai_gui_card_markdown(ai_gui_card_new(page, _("Description")), issue->body);
	if (row->tag == ROW_LINKED)
		ai_gui_card_text(ai_gui_card_new(page, NULL),
		                 _("Before each turn its description and comments are read and given to the model as somebody else's words."), FALSE, TRUE);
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
	{ "SPC", N_("Link to this conversation"), NULL, AI_GUI_ACT_PRIMARY, act_link, why_link },
	{ "SPC", N_("Unlink"), NULL, AI_GUI_ACT_PRIMARY, act_link, why_unlink },
	{ "o", N_("Open in the browser"), NULL, 0, act_browser, NULL },
	{ "L", N_("Link an address"), "insert-link-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_add, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
issues_create(AiGuiWindow *window, const gchar *argument)
{
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, NULL, NULL);
	AiGuiKit *kit = AI_GUI_KIT(panel);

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
