/*
 * ai-tui-page-issues.c - Issues: linked here, open on the forge, in trackers
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every source is asked by itself and answers in its own section, so that
 * a forge without a login does not hide the linked ones.  An argument is a
 * search for the trackers.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_ISSUE = 1, ROW_LINK };

/* What one source answered. */
typedef struct
{
	gchar      *title;
	gchar      *error;
	GPtrArray  *issues;
	GObject    *source;     /* AiIssueTracker, or NULL for the forge */
	gboolean    asked;
} Source;

typedef struct
{
	AiTuiBase   base;
	gchar      *directory;
	gchar      *search;
	const gchar *state;
	GPtrArray  *sources;
	GHashTable *full;       /* key -> AiIssue with its comments */
} IssuesPage;

static void
source_free(gpointer data)
{
	Source *source = data;

	g_free(source->title);
	g_free(source->error);
	g_clear_pointer(&source->issues, g_ptr_array_unref);
	g_clear_object(&source->source);
	g_free(source);
}

/* ---- loading ----------------------------------------------------------------- */

/* The few that matter most of a tracker, when nothing is searched for. */
static const gchar *
default_query(GObject *tracker)
{
	return AI_IS_JIRA_TRACKER(tracker) ? "assignee = currentUser() AND resolution = Unresolved ORDER BY updated DESC" : NULL;
}

static gpointer
load_source(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list;

	if (job->object == NULL)
	{
		g_autoptr(AiForge) forge = ai_forge_new(job->directory);

		list = ai_forge_list_issues(forge, job->text2, cancellable, &local);
	}
	else
		list = ai_issue_tracker_search(AI_ISSUE_TRACKER(job->object), job->text, 50, cancellable, &local);
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static void
on_source(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	IssuesPage *self = page;
	Source *source;

	if ((guint)job->number >= self->sources->len)
		return;
	source = g_ptr_array_index(self->sources, (guint)job->number);
	source->asked = TRUE;
	g_clear_pointer(&source->issues, g_ptr_array_unref);
	g_clear_pointer(&source->error, g_free);
	if (error == NULL)
		source->issues = g_steal_pointer(result);
	else
	{
		/* in its own section, where it says which source it is */
		source->error = g_strdup(error->message);
		ai_tui_set_error(self, NULL);
	}
}

static void
issues_load(gpointer page)
{
	IssuesPage *self = page;
	AiWorkSession *work = self->base.host->get_work(self->base.host->data);
	guint i;

	g_hash_table_remove_all(self->full);
	for (i = 0; i < self->sources->len; i++)
	{
		Source *source = g_ptr_array_index(self->sources, i);
		const gchar *query = self->search != NULL ? self->search : source->source != NULL ? default_query(source->source) : NULL;
		AiTuiJob job = { 0 };

		/* A tracker without a question of its own waits for one. */
		if (source->source != NULL && query == NULL)
			continue;
		job.directory = self->directory;
		job.object = source->source;
		job.text = query;
		job.text2 = self->state;
		job.number = i;
		ai_tui_load(self, "the issues", &job, load_source, (GDestroyNotify)g_ptr_array_unref, on_source);
	}
	(void)work;
}

static void
add_source(IssuesPage *self, const gchar *title, gpointer tracker)
{
	Source *source = g_new0(Source, 1);

	source->title = g_strdup(title);
	source->source = tracker;
	g_ptr_array_add(self->sources, source);
}

static gboolean
is_set(const gchar *variable)
{
	const gchar *value = g_getenv(variable);

	return value != NULL && *value != '\0';
}

static void
issues_start(gpointer page, const gchar *argument)
{
	IssuesPage *self = page;
	GPtrArray *given;
	guint i;

	self->directory = g_strdup(ai_tui_directory(self));
	self->search = g_strdup(argument);
	self->state = "open";
	self->sources = g_ptr_array_new_with_free_func(source_free);
	self->full = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	add_source(self, "On the forge", NULL);
	given = ai_tui_shared(self, "issue-trackers");
	for (i = 0; given != NULL && i < given->len; i++)
	{
		AiIssueTracker *tracker = g_ptr_array_index(given, i);
		g_autofree gchar *name = ai_issue_tracker_dup_name(tracker);

		add_source(self, name, g_object_ref(tracker));
	}
	if (given != NULL)
		return;
	if (is_set("JIRA_URL"))
		add_source(self, "Jira", ai_jira_tracker_new(NULL, NULL, NULL));
	if (is_set("LINEAR_API_KEY"))
		add_source(self, "Linear", ai_linear_tracker_new(NULL, NULL));
	if (is_set("BITBUCKET_REPOSITORY"))
		add_source(self, "Bitbucket", ai_bitbucket_tracker_new(NULL, NULL, NULL, NULL));
}

static void
issues_clear(gpointer page)
{
	IssuesPage *self = page;

	g_clear_pointer(&self->sources, g_ptr_array_unref);
	g_clear_pointer(&self->full, g_hash_table_unref);
	g_free(self->directory);
	g_free(self->search);
}

/* ---- one issue -------------------------------------------------------------------- */

static gpointer
load_issue(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	if (job->object != NULL)
		return ai_issue_tracker_get(AI_ISSUE_TRACKER(job->object), job->text, cancellable, error);
	{
		g_autoptr(AiForge) forge = ai_forge_new(job->directory);

		return ai_forge_get_issue(forge, (guint)g_ascii_strtoull(job->text, NULL, 10), cancellable, error);
	}
}

static void
on_issue(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	IssuesPage *self = page;

	if (error == NULL)
		g_hash_table_insert(self->full, g_strdup(job->text2), g_steal_pointer(result));
}

static void
build_issue(IssuesPage *self, AiIssue *issue, const gchar *key)
{
	AiIssue *full = g_hash_table_lookup(self->full, key);
	guint i;

	if (ai_issue_get_labels(issue) != NULL && ai_issue_get_labels(issue)[0] != NULL)
	{
		g_autofree gchar *labels = g_strjoinv(", ", (gchar **)ai_issue_get_labels(issue));

		ai_tui_field(self, "Labels", AI_STYLE_STATUS, labels);
	}
	ai_tui_field(self, "Address", AI_STYLE_LINK, ai_issue_get_url(issue));
	if (*ai_issue_get_body(issue) != '\0')
		ai_tui_markdown(self, ai_issue_get_body(issue), 60);
	else
		ai_tui_note(self, AI_STYLE_DIM, "It has no description.");
	if (full == NULL)
	{
		ai_tui_note(self, AI_STYLE_DIM, "RET reads the comments too.");
		return;
	}
	if (ai_issue_get_n_comments(full) == 0)
		ai_tui_note(self, AI_STYLE_DIM, "No comments.");
	for (i = 0; i < ai_issue_get_n_comments(full); i++)
	{
		const gchar *author, *body, *created;

		ai_issue_get_comment(full, i, &author, &body, &created);
		ai_tui_note(self, AI_STYLE_MENTION, "%s, %.10s", author, created);
		ai_tui_markdown(self, body, 40);
	}
}

/* ---- building ----------------------------------------------------------------------- */

static const gchar *
last_part(const gchar *url)
{
	const gchar *slash = strrchr(url, '/');

	return slash != NULL && slash[1] != '\0' ? slash + 1 : url;
}

static void
build_linked(IssuesPage *self)
{
	AiWorkSession *work = self->base.host->get_work(self->base.host->data);
	g_auto(GStrv) links = work != NULL ? ai_work_session_dup_links(work) : NULL;
	guint n = links != NULL ? g_strv_length(links) : 0;
	guint i;

	ai_tui_section(self, "linked", TRUE, "Linked to this session (%u)", n);
	if (n == 0)
		ai_tui_note(self, AI_STYLE_DIM, "Nothing yet. l links the issue under the cursor, L one by its address.");
	for (i = 0; i < n; i++)
	{
		const gchar *url = links[i];
		const gchar *title = ai_work_session_get_link_title(work, url);
		const gchar *state = ai_work_session_get_link_state(work, url);
		const gchar *relationship = ai_work_session_get_link_relationship(work, url);
		g_autofree gchar *key = g_strconcat("link ", url, NULL);

		ai_tui_row(self, key, ROW_LINK, g_strdup(url), g_free, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, last_part(url));
		ai_tui_cell(self, AI_TUI_CELL_LEFT, state != NULL ? AI_STYLE_STATUS : AI_STYLE_DIM, state != NULL ? state : "?");
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, title != NULL ? title : url);
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, relationship);
	}
	ai_tui_section_end(self);
}

static void
build_source(IssuesPage *self, guint index)
{
	Source *source = g_ptr_array_index(self->sources, index);
	g_autofree gchar *section = g_strdup_printf("source %u", index);
	guint i;

	if (source->issues != NULL)
		ai_tui_section(self, section, TRUE, "%s (%u)", source->title, source->issues->len);
	else
		ai_tui_section(self, section, TRUE, "%s", source->title);
	if (source->error != NULL)
		ai_tui_note(self, AI_STYLE_ERROR, "%s", source->error);
	else if (source->issues == NULL)
		ai_tui_note(self, AI_STYLE_DIM, source->source != NULL && self->search == NULL && default_query(source->source) == NULL
		            ? "f searches it." : "Asking...");
	else if (source->issues->len == 0)
		ai_tui_note(self, AI_STYLE_DIM, self->search != NULL && source->source != NULL ? "Nothing was found." : "There are no %s issues.", self->state);
	for (i = 0; source->issues != NULL && i < source->issues->len; i++)
	{
		AiIssue *issue = g_ptr_array_index(source->issues, i);
		g_autofree gchar *key = g_strdup_printf("%u:%s", index, ai_issue_get_key(issue));
		gboolean closed = strcmp(ai_issue_get_state(issue), "closed") == 0;
		gboolean open = ai_tui_row(self, key, ROW_ISSUE, g_object_ref(issue), g_object_unref, TRUE);

		ai_tui_cellf(self, AI_TUI_CELL_RIGHT, AI_STYLE_DIM, "%s%s", source->source == NULL ? "#" : "", ai_issue_get_key(issue));
		ai_tui_cell(self, AI_TUI_CELL_LEFT, closed ? AI_STYLE_DIM : AI_STYLE_TOOL_OK, ai_issue_get_state(issue));
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, ai_issue_get_title(issue));
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_MENTION, ai_issue_get_assignee(issue));
		if (open)
		{
			guint table = self->base.table;

			ai_tui_details(self);
			build_issue(self, issue, key);
			ai_tui_details_end(self);
			self->base.table = table;
		}
	}
	ai_tui_section_end(self);
}

static void
issues_build(gpointer page)
{
	IssuesPage *self = page;
	guint i;

	if (self->search != NULL)
		ai_tui_note(self, AI_STYLE_STATUS, "The trackers were searched for \"%s\"", self->search);
	build_linked(self);
	for (i = 0; i < self->sources->len; i++)
		build_source(self, i);
	if (self->sources->len == 1)
		ai_tui_note(self, AI_STYLE_DIM, "JIRA_URL, LINEAR_API_KEY or BITBUCKET_REPOSITORY in the environment bring a tracker in.");
}

/* ---- acting ---------------------------------------------------------------------------- */

static const gchar *
current_url(IssuesPage *self)
{
	AiTuiRow *row = ai_tui_current(self);

	if (row != NULL && row->kind == ROW_LINK)
		return row->item;
	if (row != NULL && row->kind == ROW_ISSUE)
		return ai_issue_get_url(row->item);
	ai_tui_say(self, "Put the cursor on an issue first");
	return NULL;
}

static void
link_url(IssuesPage *self, const gchar *url)
{
	AiWorkSession *work = self->base.host->get_work(self->base.host->data);
	g_autoptr(GError) error = NULL;

	if (work == NULL)
		ai_tui_say(self, "There is no session to link it to yet");
	else if (ai_work_session_get_link_relationship(work, url) != NULL)
	{
		ai_work_session_remove_link(work, url);
		ai_tui_say(self, "Unlinked from this session");
	}
	else if (ai_work_session_add_link(work, url, &error))
		ai_tui_say(self, "Linked to this session");
	else
		ai_tui_say(self, "%s", error->message);
	ai_tui_changed(self);
}

static void
do_link(gpointer page)
{
	const gchar *url = current_url(page);

	if (url != NULL)
		link_url(page, url);
}

static void
on_link_url(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)job;
	if (*value != '\0')
		link_url(page, value);
}

static void
do_link_address(gpointer page)
{
	ai_tui_ask(page, "issue-url", "Link the issue or pull request at:", NULL, NULL, on_link_url);
}

static void
do_browse(gpointer page)
{
	const gchar *url = current_url(page);

	if (url != NULL)
		ai_tui_open_url(page, url);
}


static void
on_link_refreshed(GObject *source, GAsyncResult *result, gpointer data)
{
	IssuesPage *self = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = ai_work_session_refresh_link_finish(AI_WORK_SESSION(source), result, &error);

	if (!self->base.dead)
	{
		if (text == NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			ai_tui_say(self, "%s", error->message);
		ai_tui_changed(self);
	}
	ai_tui_unref(self);
}

static void
do_refresh_links(gpointer page)
{
	IssuesPage *self = page;
	AiWorkSession *work = self->base.host->get_work(self->base.host->data);
	g_auto(GStrv) links = work != NULL ? ai_work_session_dup_links(work) : NULL;
	guint i;

	for (i = 0; links != NULL && links[i] != NULL; i++)
		ai_work_session_refresh_link_async(work, links[i], self->base.cancellable, on_link_refreshed, ai_tui_ref(self));
	ai_tui_say(self, i > 0 ? "Asking how the linked ones are" : "Nothing is linked");
}

static void
on_search(gpointer page, const gchar *value, AiTuiJob *job)
{
	IssuesPage *self = page;
	guint i;

	(void)job;
	g_free(self->search);
	self->search = *value != '\0' ? g_strdup(value) : NULL;
	for (i = 0; i < self->sources->len; i++)
	{
		Source *source = g_ptr_array_index(self->sources, i);

		g_clear_pointer(&source->error, g_free);
		if (source->source != NULL)
			g_clear_pointer(&source->issues, g_ptr_array_unref);
	}
	issues_load(self);
}

static void
do_search(gpointer page)
{
	IssuesPage *self = page;

	if (self->sources->len == 1)
	{
		ai_tui_say(self, "No tracker is set up; / looks through what is listed");
		return;
	}
	ai_tui_ask(self, "issue-search", "Search the trackers (words, or JQL for Jira):", self->search, NULL, on_search);
}

static void
do_states(gpointer page)
{
	IssuesPage *self = page;

	self->state = strcmp(self->state, "open") == 0 ? "closed" : strcmp(self->state, "closed") == 0 ? "all" : "open";
	g_clear_pointer(&((Source *)g_ptr_array_index(self->sources, 0))->issues, g_ptr_array_unref);
	issues_load(self);
}

static Source *
current_source(IssuesPage *self)
{
	AiTuiRow *row = ai_tui_current(self);
	guint64 index = row != NULL && row->kind == ROW_ISSUE ? g_ascii_strtoull(row->key, NULL, 10) : G_MAXUINT;

	return index < self->sources->len ? g_ptr_array_index(self->sources, (guint)index) : NULL;
}

/* ---- work on it ------------------------------------------------------------------------------ */

static void
on_work_choice(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	AiActions *actions = b->host->get_actions(b->host->data);

	if (strcmp(value, "here") == 0)
	{
		if (ai_work_session_get_link_relationship(b->host->get_work(b->host->data), job->text) == NULL)
			link_url(page, job->text);
		b->host->compose(b->host->data, job->text2);
		ai_tui_say(b, "It is in the composer. Say what you want and send it.");
	}
	else
	{
		g_autofree gchar *line = g_strdup_printf("%s %s", value, job->text);

		ai_actions_run(actions, line);
	}
}

static void
do_work(gpointer page)
{
	IssuesPage *self = page;
	AiTuiRow *row = ai_tui_current(self);
	AiActions *actions = self->base.host->get_actions(self->base.host->data);
	g_autofree gchar *context = NULL;
	AiTuiJob job = { 0 };
	GList *list = NULL;

	job.text = current_url(self);
	if (job.text == NULL)
		return;
	if (self->base.host->get_work(self->base.host->data) == NULL)
	{
		ai_tui_say(self, "There is no session to work in yet");
		return;
	}
	if (row->kind == ROW_ISSUE)
	{
		AiIssue *full = g_hash_table_lookup(self->full, row->key);

		context = ai_issue_dup_context(full != NULL ? full : row->item);
	}
	else
		context = g_strdup(job.text);
	job.text2 = context;
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "In this session", "puts it into the composer", "here"));
	if (ai_actions_has(actions, "work-on-issue"))
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "As this session's assignment", "reads it again each time", "work-on-issue"));
	if (ai_actions_has(actions, "new-session-worktree"))
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "In a new session with a worktree", NULL, "new-session-worktree"));
	ai_tui_choose(self, "issue-work", "Work on it:", list, &job, on_work_choice);
}

/* ---- telling the tracker -------------------------------------------------------------------------- */

static gpointer
tell_tracker(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	AiIssueTracker *tracker = AI_ISSUE_TRACKER(job->object);

	return GINT_TO_POINTER(job->flag ? ai_issue_tracker_set_state(tracker, job->text, job->text2, cancellable, error)
	                                 : ai_issue_tracker_comment(tracker, job->text, job->text2, cancellable, error));
}

static void
on_told(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	if (error == NULL)
		issues_load(page);
}

static void
on_tell_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, job->flag ? "Changing the state" : "Posting the comment", job->flag ? "The state is changed" : "The comment is posted",
	           job, tell_tracker, NULL, on_told);
}

static void
on_tell(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *question = NULL;
	AiTuiJob next = *job;

	if (*value == '\0')
		return;
	next.text2 = value;
	question = job->flag ? g_strdup_printf("Set %s to \"%s\" in %s?", job->text, value, job->text3)
	                     : g_strdup_printf("Comment on %s in %s?\n\"%s\"", job->text, job->text3, value);
	ai_tui_confirm(page, question, job->flag ? "Yes, change it" : "Yes, post it", &next, on_tell_confirmed);
}

static void
tell(IssuesPage *self, gboolean state)
{
	Source *source = current_source(self);
	AiTuiJob job = { 0 };

	if (source == NULL || source->source == NULL)
	{
		ai_tui_say(self, "Only for an issue of a tracker; o opens the forge's own page");
		return;
	}
	job.object = source->source;
	job.text = ai_issue_get_key(ai_tui_current(self)->item);
	job.text3 = source->title;
	job.flag = state;
	ai_tui_ask(self, state ? "issue-state" : "issue-comment", state ? "New state, as the tracker calls it:" : "Comment:", NULL, &job, on_tell);
}

static void do_comment(gpointer page) { tell(page, FALSE); }
static void do_state(gpointer page) { tell(page, TRUE); }

static void
issues_open(gpointer page, AiTuiRow *row)
{
	IssuesPage *self = page;
	Source *source = current_source(self);
	g_autofree gchar *key = g_strdup(row->key);
	AiTuiJob job = { 0 };

	if (row->kind == ROW_LINK)
	{
		do_browse(self);
		return;
	}
	ai_tui_set_open(self, key, !ai_tui_get_open(self, key, FALSE));
	if (!ai_tui_get_open(self, key, FALSE) || g_hash_table_contains(self->full, key))
		return;
	job.object = source->source;
	job.text = ai_issue_get_key(row->item);
	job.text2 = key;
	job.directory = self->directory;
	job.number = (gint64)g_str_hash(key);
	ai_tui_load(self, "the comments", &job, load_issue, g_object_unref, on_issue);
}

static const AiTuiCommand COMMANDS[] = {
	{ "w", "work on it: in this session or a new one", do_work },
	{ "l", "link it to this session, or unlink it", do_link },
	{ "L", "link one by its address", do_link_address },
	{ "r", "ask how the linked ones are", do_refresh_links },
	{ "f", "search the trackers", do_search },
	{ "a", "open, closed, all of the forge's", do_states },
	{ "c", "comment on it in its tracker", do_comment },
	{ "S", "change its state in its tracker", do_state },
	{ "o", "open it in the browser", do_browse },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(IssuesPage), COMMANDS, issues_start, issues_load, issues_build, issues_open, issues_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_issues, "issues", "Issues", "issues", KIND,
                   "RET read  w work on it  l link  f search  o browser  ? keys")
