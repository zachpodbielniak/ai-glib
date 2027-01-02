/*
 * ai-gui-panel-issues.c - What this conversation is about, and what else is open
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Linked issues and pull requests come from the work session, open issues
 * from AiForge and from the trackers the environment has a credential of.
 * Everything they say is somebody else's text.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

enum
{
	ROW_LINKED = 1,
	ROW_OPEN,
	ROW_SET_UP      /* how to have a tracker here */
};

/* A row: a link of the conversation, or an issue the forge listed. */
typedef struct
{
	gchar   *url;
	gchar   *relationship;
	AiIssue *issue;
	AiIssueTracker *tracker;   /* NULL: the forge's, or a link */
} Issue;

/* One place that has issues, and what it answered. */
typedef struct
{
	gchar          *directory;   /* the forge's */
	AiIssueTracker *tracker;
	gchar          *search;
	GCancellable   *cancellable;
	GList          *issues;      /* AiIssue */
	GError         *problem;     /* why there is no list */
} Source;

typedef struct
{
	gchar *directory;
	gchar *search;
} Wanted;

typedef struct
{
	GHashTable *read;     /* address -> AiIssue with its comments */
	gchar      *reading;
	gchar      *search;   /* what the trackers were asked for, or NULL */
} State;

static void
state_free(gpointer data)
{
	State *self = data;

	g_hash_table_unref(self->read);
	g_free(self->reading);
	g_free(self->search);
	g_free(self);
}

static void
issue_free(gpointer data)
{
	Issue *issue = data;

	g_free(issue->url);
	g_free(issue->relationship);
	g_clear_object(&issue->issue);
	g_clear_object(&issue->tracker);
	g_free(issue);
}

static void
source_free(gpointer data)
{
	Source *source = data;

	g_free(source->directory);
	g_free(source->search);
	g_clear_object(&source->tracker);
	g_clear_object(&source->cancellable);
	g_list_free_full(source->issues, g_object_unref);
	g_clear_error(&source->problem);
	g_free(source);
}

static void
wanted_free(gpointer data)
{
	Wanted *wanted = data;

	g_free(wanted->directory);
	g_free(wanted->search);
	g_free(wanted);
}

static gpointer
source_ask(gpointer data)
{
	Source *source = data;

	if (source->tracker != NULL)
		source->issues = ai_issue_tracker_search(source->tracker, source->search, 50, source->cancellable, &source->problem);
	else
	{
		g_autoptr(AiForge) forge = ai_forge_new(source->directory);

		source->issues = ai_forge_list_issues(forge, NULL, source->cancellable, &source->problem);
	}
	return NULL;
}

static gboolean
is_set(const gchar *variable)
{
	const gchar *value = g_getenv(variable);

	return value != NULL && *value != '\0';
}

/* All at once: one that is slow does not hold up the others. */
static gpointer
do_find(gpointer input, GCancellable *cancellable, GError **error)
{
	Wanted *wanted = input;
	GPtrArray *sources = g_ptr_array_new_with_free_func(source_free);
	GThread *threads[3] = { NULL };
	guint i;

	for (i = 0; i < 3; i++)
	{
		Source *source;

		if ((i == 1 && !is_set("JIRA_URL")) || (i == 2 && !is_set("LINEAR_API_KEY")))
			continue;
		source = g_new0(Source, 1);
		source->directory = g_strdup(wanted->directory);
		source->search = g_strdup(wanted->search);
		source->cancellable = cancellable != NULL ? g_object_ref(cancellable) : NULL;
		if (i == 1)
			source->tracker = AI_ISSUE_TRACKER(ai_jira_tracker_new(NULL, NULL, NULL));
		else if (i == 2)
			source->tracker = AI_ISSUE_TRACKER(ai_linear_tracker_new(NULL, NULL));
		threads[sources->len] = g_thread_new("issues", source_ask, source);
		g_ptr_array_add(sources, source);
	}
	for (i = 0; i < sources->len; i++)
		g_thread_join(threads[i]);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		g_clear_pointer(&sources, g_ptr_array_unref);
	return sources;
}

typedef struct
{
	gchar          *directory;
	gchar          *key;
	AiIssueTracker *tracker;
} One;

static void
one_free(gpointer data)
{
	One *one = data;

	g_free(one->directory);
	g_free(one->key);
	g_clear_object(&one->tracker);
	g_free(one);
}

static gpointer
do_one(gpointer input, GCancellable *cancellable, GError **error)
{
	One *one = input;
	g_autoptr(AiForge) forge = NULL;
	const gchar *number = one->key;

	if (one->tracker != NULL)
		return ai_issue_tracker_get(one->tracker, one->key, cancellable, error);
	while (*number != '\0' && !g_ascii_isdigit(*number))
		number++;
	forge = ai_forge_new(one->directory);
	return ai_forge_get_issue(forge, (guint)g_ascii_strtoull(number, NULL, 10), cancellable, error);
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
add_linked(AiGuiKit *kit, GPtrArray *rows, GStrv links)
{
	AiWorkSession *work = work_of(kit);
	guint i;

	if (links == NULL || links[0] == NULL)
		return;
	g_ptr_array_add(rows, ai_gui_row_new_heading(_("Linked to this session")));
	for (i = 0; links[i] != NULL; i++)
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
}

static guint
add_source(GPtrArray *rows, const Source *source)
{
	GList *iter;

	if (source->tracker != NULL)
	{
		g_autofree gchar *name = ai_issue_tracker_dup_name(source->tracker);
		g_autofree gchar *what = source->search != NULL ? g_strdup_printf(_("%s: \342\200\234%s\342\200\235"), name, source->search)
			: g_strdup_printf(_("%s: yours"), name);

		g_ptr_array_add(rows, ai_gui_row_new_heading(what));
	}
	else if (source->issues != NULL)
		g_ptr_array_add(rows, ai_gui_row_new_heading(_("On the forge")));
	for (iter = source->issues; iter != NULL; iter = iter->next)
	{
		AiIssue *found = iter->data;
		const gchar *key = ai_issue_get_key(found);
		const gchar *assignee = ai_issue_get_assignee(found);
		const gchar *state = ai_issue_get_state(found);
		g_autofree gchar *id = source->tracker != NULL ? g_strdup_printf("tracker %s", ai_issue_get_url(found)) : g_strdup(ai_issue_get_url(found));
		g_autoptr(GString) about = g_string_new(NULL);
		const gchar * const *labels = ai_issue_get_labels(found);
		Issue *issue = g_new0(Issue, 1);
		AiGuiRow *row;
		guint i;

		g_string_append_printf(about, "%s%s", g_ascii_isdigit(*key) ? "#" : "", key);
		for (i = 0; labels != NULL && labels[i] != NULL; i++)
			g_string_append_printf(about, "%s%s", i == 0 ? " \302\267 " : ", ", labels[i]);
		if (assignee != NULL && *assignee != '\0')
			g_string_append_printf(about, " \302\267 %s", assignee);
		row = ai_gui_row_new(id, ai_issue_get_title(found), about->str);
		issue->url = g_strdup(ai_issue_get_url(found));
		issue->issue = g_object_ref(found);
		g_set_object(&issue->tracker, source->tracker);
		row->icon = "checkbox-symbolic";
		row->tag = ROW_OPEN;
		/* a forge lists the open ones, a tracker has names of its own */
		if (source->tracker != NULL && state != NULL && *state != '\0')
			ai_gui_row_set_badge(row, state, AI_GUI_TONE_DIM);
		ai_gui_row_set_data(row, issue, issue_free);
		g_ptr_array_add(rows, row);
	}
	if (source->tracker != NULL && source->issues == NULL)
	{
		AiGuiRow *row = ai_gui_row_new("nothing", source->problem != NULL ? source->problem->message
			: source->search != NULL ? _("Nothing was found") : _("Nothing open is assigned to you"), NULL);

		row->tag = ROW_SET_UP;
		row->dim = TRUE;
		row->icon = source->problem != NULL ? "dialog-warning-symbolic" : "checkbox-symbolic";
		row->tone = source->problem != NULL ? AI_GUI_TONE_WARN : AI_GUI_TONE_DIM;
		ai_gui_row_set_data(row, g_new0(Issue, 1), issue_free);
		g_ptr_array_add(rows, row);
	}
	return g_list_length(source->issues);
}

static void
add_set_up(GPtrArray *rows)
{
	AiGuiRow *row = ai_gui_row_new("set up", _("Jira and Linear are not set up"), _("RET says what they need"));

	row->tag = ROW_SET_UP;
	row->dim = TRUE;
	row->icon = "dialog-information-symbolic";
	ai_gui_row_set_data(row, g_new0(Issue, 1), issue_free);
	g_ptr_array_add(rows, ai_gui_row_new_heading(_("Trackers")));
	g_ptr_array_add(rows, row);
}

static void
on_found(AiGuiKit *kit, gpointer result, const GError *error)
{
	GPtrArray *sources = result;
	AiWorkSession *work = work_of(kit);
	g_auto(GStrv) links = work != NULL ? ai_work_session_dup_links(work) : NULL;
	const GError *problem;
	GPtrArray *rows;
	guint open = 0;
	guint i;
	g_autofree gchar *caption = NULL;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	add_linked(kit, rows, links);
	for (i = 0; i < sources->len; i++)
		open += add_source(rows, g_ptr_array_index(sources, i));
	problem = ((Source *)g_ptr_array_index(sources, 0))->problem;
	if (rows->len == 0)
	{
		g_autofree gchar *words = g_strdup_printf("%s\n\n%s", problem != NULL ? problem->message
			: _("Nothing is open, and nothing is linked. Link an issue by its address with L; each turn is then given what it says."),
			_("With JIRA_URL, JIRA_EMAIL and JIRA_API_TOKEN, or LINEAR_API_KEY, in the environment ai-gui is started from, your issues of Jira or Linear are here as well."));

		g_ptr_array_unref(rows);
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "checkbox-symbolic", _("No issues"), words);
		return;
	}
	if (sources->len == 1)
		add_set_up(rows);
	caption = g_strdup_printf(_("%u linked \302\267 %u open"), links != NULL ? g_strv_length(links) : 0, open);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	/* What is linked can be shown without them. */
	if (problem != NULL)
		ai_gui_kit_show_error(kit, problem->message);
}

static void
on_refresh(AiGuiKit *kit)
{
	State *self = ai_gui_kit_state(kit);
	Wanted *wanted;

	if (!ai_gui_kit_need_session(kit))
		return;
	wanted = g_new0(Wanted, 1);
	wanted->directory = g_strdup(ai_gui_kit_directory(kit));
	wanted->search = g_strdup(self->search);
	ai_gui_kit_show_loading(kit, _("Asking the forge…"));
	ai_gui_kit_load(kit, do_find, wanted, wanted_free, on_found, (GDestroyNotify)g_ptr_array_unref);
}

static GtkWidget *
set_up_detail(AiGuiRow *row)
{
	GtkWidget *page = ai_gui_card_page();
	GtkWidget *card = ai_gui_card_new(page, NULL);

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_text(card, _("ai-gui takes them from the environment it is started from. It keeps none of them, shows none of them, and sends each to its own service only."), FALSE, TRUE);
	card = ai_gui_card_new(page, _("Jira"));
	ai_gui_card_fact(card, "JIRA_URL", _("the site, https://example.atlassian.net"), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, "JIRA_EMAIL", _("your account"), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, "JIRA_API_TOKEN", _("an API token of it"), AI_GUI_TONE_NONE);
	card = ai_gui_card_new(page, _("Linear"));
	ai_gui_card_fact(card, "LINEAR_API_KEY", _("a personal API key"), AI_GUI_TONE_NONE);
	return page;
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);
	Issue *issue = row->data;
	AiIssue *whole = issue->url != NULL ? g_hash_table_lookup(self->read, issue->url) : NULL;
	AiIssue *known = whole != NULL ? whole : issue->issue;
	GtkWidget *page;
	GtkWidget *card;
	guint i;

	if (row->tag == ROW_SET_UP)
		return set_up_detail(row);
	page = ai_gui_card_page();
	card = ai_gui_card_new(page, NULL);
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
		/* The list has no comments: one more question for the one that is looked at. */
		if (g_strcmp0(self->reading, issue->url) != 0)
		{
			One *one = g_new0(One, 1);

			one->directory = g_strdup(ai_gui_kit_directory(kit));
			one->key = g_strdup(ai_issue_get_key(known));
			g_set_object(&one->tracker, issue->tracker);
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

typedef struct
{
	gchar *url;
	gchar *title;    /* "PROJ-12 Slow start", or what the link is called */
} Work;

static void
work_free(gpointer data)
{
	Work *work = data;

	g_free(work->url);
	g_free(work->title);
	g_free(work);
}

static void
on_work_where(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Work *work = data;
	AiGuiWindow *window = ai_gui_kit_window(kit);
	/* Its words are given to the model with every turn, as somebody else's;
	 * here is only what it is called. */
	g_autofree gchar *draft = g_strdup_printf(_("Work on %s\n%s"), work->title, work->url);

	if (window == NULL)
		return;
	if (g_str_equal(value, "here"))
	{
		link_url(kit, work->url);
		ai_gui_window_compose(window, draft);
	}
	else if (g_str_equal(value, "worktree"))
		ai_gui_window_work_in_worktree(window, work->title, work->url, draft);
	else
	{
		g_autofree gchar *line = g_strdup_printf("work-on-issue %s", work->url);

		ai_actions_run(ai_gui_window_get_actions(window), line);
	}
}

static void
act_work(AiGuiKit *kit, AiGuiRow *row)
{
	Issue *issue = row->data;
	Work *work = g_new0(Work, 1);
	g_autofree gchar *title = ai_gui_plain_line(row->title);
	GList *where = NULL;

	work->url = g_strdup(issue->url);
	work->title = issue->tracker != NULL ? g_strdup_printf("%s %s", ai_issue_get_key(issue->issue), title)
		: issue->issue != NULL ? g_strdup_printf("#%s %s", ai_issue_get_key(issue->issue), title) : g_steal_pointer(&title);
	where = g_list_append(where, ai_candidate_new(AI_CANDIDATE_PLAIN, _("In this conversation"), _("links it and begins a message"), "here"));
	where = g_list_append(where, ai_candidate_new(AI_CANDIDATE_PLAIN, _("In a new one, with a worktree"), _("a branch named after it"), "worktree"));
	where = g_list_append(where, ai_candidate_new(AI_CANDIDATE_PLAIN, _("Here, and at once"), _("reads it and sends it as the next message"), "send"));
	ai_gui_kit_ask(kit, "issue-work", _("Work on it"), NULL, where, TRUE, NULL, on_work_where, work, work_free);
}

static void
on_search(AiGuiKit *kit, const gchar *value, gpointer data)
{
	State *self = ai_gui_kit_state(kit);
	g_autofree gchar *words = g_strstrip(g_strdup(value));

	g_set_str(&self->search, *words != '\0' ? words : NULL);
	ai_gui_kit_refresh(kit);
}

static void
act_search(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);

	ai_gui_kit_ask(kit, "panel-issue-search", _("Search Jira and Linear"), self->search, NULL, FALSE,
	               _("Words, a key, or JQL for Jira; empty for what is yours"), on_search, NULL, NULL);
}

static gchar *
why_search(AiGuiKit *kit, AiGuiRow *row)
{
	return is_set("JIRA_URL") || is_set("LINEAR_API_KEY") ? NULL : g_strdup(_("No tracker is set up; / filters what is listed"));
}

static gchar *
why_issue(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && row->tag != ROW_SET_UP ? NULL : g_strdup("");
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
	{ "w", N_("Work on it"), NULL, AI_GUI_ACT_PRIMARY, act_work, why_issue },
	{ "SPC", N_("Link here"), NULL, AI_GUI_ACT_PRIMARY, act_link, why_link },
	{ "SPC", N_("Unlink"), NULL, AI_GUI_ACT_PRIMARY, act_link, why_unlink },
	{ "o", N_("Open in the browser"), NULL, 0, act_browser, why_issue },
	{ "f", N_("Search the trackers"), "system-search-symbolic", AI_GUI_ACT_PANEL, act_search, why_search },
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
