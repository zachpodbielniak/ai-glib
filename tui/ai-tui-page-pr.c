/*
 * ai-tui-page-pr.c - Pull and merge requests
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Without an argument the list, with a number one request: its checks,
 * what people wrote, and what can be done about it.  Everything that is
 * visible to others is asked about first, in words that say what will
 * appear where.
 *
 * A watch outlives the page: it belongs to the conversation.
 */

#include "ai-tui-page-diff.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_REQUEST = 1, ROW_CHECK, ROW_NOTE };

typedef struct
{
	AiForgeRequest *request;
	GPtrArray      *checks;
	GPtrArray      *notes;
	gchar          *checks_error;
	gchar          *notes_error;
	AiReview       *review;
} One;

typedef struct
{
	AiTuiBase   base;
	gchar      *directory;
	guint       number;      /* 0: the list */
	const gchar *state;
	GPtrArray  *requests;
	One        *one;
} PrPage;

static void
one_free(gpointer data)
{
	One *one = data;

	g_clear_object(&one->request);
	g_clear_pointer(&one->checks, g_ptr_array_unref);
	g_clear_pointer(&one->notes, g_ptr_array_unref);
	g_free(one->checks_error);
	g_free(one->notes_error);
	g_clear_object(&one->review);
	g_free(one);
}

/* ---- watching ------------------------------------------------------------------- */

typedef struct
{
	AiWatch      *watch;
	AiTuiHost     host;        /* the program's, which outlives its pages */
	AiMinibuffer *minibuffer;
	GHashTable   *table;       /* not a reference */
	gboolean      tell_agent;
} Watched;

static void
watched_free(gpointer data)
{
	Watched *watched = data;

	g_signal_handlers_disconnect_by_data(watched->watch, watched);
	ai_watch_stop(watched->watch);
	g_object_unref(watched->watch);
	g_object_unref(watched->minibuffer);
	g_free(watched);
}

static void
on_watch_changed(AiWatch *watch, gpointer data)
{
	Watched *watched = data;
	GList *changes = ai_watch_take_changes(watch);

	if (changes == NULL)
		return;
	{
		g_autofree gchar *first = ai_tui_clean(ai_watch_change_get_summary(changes->data));
		guint n = g_list_length(changes);
		g_autofree gchar *text = n > 1 ? g_strdup_printf("%s, and %u more", first, n - 1) : g_strdup(first);

		ai_minibuffer_message(watched->minibuffer, text);
	}
	if (watched->tell_agent)
	{
		g_autofree gchar *prompt = ai_watch_dup_prompt(watch, changes);

		if (prompt != NULL)
			watched->host.submit(watched->host.data, prompt);
	}
	g_list_free_full(changes, g_object_unref);
}

static gboolean
drop_watch(gpointer data)
{
	Watched *watched = data;

	g_hash_table_remove(watched->table, ai_watch_get_url(watched->watch));
	return G_SOURCE_REMOVE;
}

static void
on_watch_finished(AiWatch *watch, const gchar *reason, gpointer data)
{
	Watched *watched = data;
	g_autofree gchar *clean = ai_tui_clean(reason);
	g_autoptr(GSource) idle = g_idle_source_new();

	(void)watch;
	on_watch_changed(watched->watch, watched);
	ai_minibuffer_message(watched->minibuffer, clean);
	/* not from inside its own signal */
	g_source_set_callback(idle, drop_watch, watched, NULL);
	g_source_attach(idle, g_main_context_get_thread_default());
}

static GHashTable *
watches(PrPage *self)
{
	GHashTable *table = ai_tui_shared(self, "watches");

	if (table == NULL)
	{
		table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, watched_free);
		ai_tui_share(self->base.host->get_conversation(self->base.host->data), "watches", table, (GDestroyNotify)g_hash_table_unref);
	}
	return table;
}

static void
start_watch(PrPage *self, const gchar *url, gboolean tell_agent)
{
	g_autoptr(GError) error = NULL;
	AiWatch *watch = ai_watch_new(url, &error);
	Watched *watched;

	if (watch == NULL)
	{
		ai_tui_say(self, "This cannot be watched: %s", error->message);
		return;
	}
	watched = g_new0(Watched, 1);
	watched->watch = watch;
	watched->host = *self->base.host;
	watched->minibuffer = g_object_ref(self->base.minibuffer);
	watched->table = watches(self);
	watched->tell_agent = tell_agent;
	g_signal_connect(watch, "changed", G_CALLBACK(on_watch_changed), watched);
	g_signal_connect(watch, "finished", G_CALLBACK(on_watch_finished), watched);
	g_hash_table_insert(watched->table, g_strdup(url), watched);
	ai_watch_start(watch);
	ai_tui_say(self, tell_agent ? "Watching. Each change goes to the agent as a prompt." : "Watching. Each change is said down here.");
	ai_tui_changed(self);
}

/* ---- loading ---------------------------------------------------------------------- */

static gpointer
load_list(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(job->directory);
	GError *local = NULL;
	GList *list = ai_forge_list_requests(forge, job->text, cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static void
on_list(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	PrPage *self = page;

	(void)job;
	g_clear_pointer(&self->requests, g_ptr_array_unref);
	if (error == NULL)
		self->requests = g_steal_pointer(result);
}

static gpointer
load_one(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(job->directory);
	GError *checks_error = NULL;
	GError *notes_error = NULL;
	One *one = g_new0(One, 1);

	one->request = ai_forge_get_request(forge, (guint)job->number, cancellable, error);
	if (one->request == NULL)
	{
		one_free(one);
		return NULL;
	}
	/* One of these failing is no reason not to show the other. */
	one->checks = ai_tui_take_list(ai_forge_list_checks(forge, (guint)job->number, cancellable, &checks_error));
	one->notes = ai_tui_take_list(ai_forge_list_comments(forge, (guint)job->number, cancellable, &notes_error));
	if (checks_error != NULL)
		one->checks_error = g_strdup(checks_error->message);
	if (notes_error != NULL)
		one->notes_error = g_strdup(notes_error->message);
	g_clear_error(&checks_error);
	g_clear_error(&notes_error);
	/* line comments made on the diff page and not posted yet */
	one->review = ai_review_new(ai_forge_request_get_url(one->request));
	ai_review_load(one->review, cancellable, NULL);
	return one;
}

static void
on_one(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	PrPage *self = page;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->one, one_free);
	self->one = g_steal_pointer(result);
}

static void
pr_load(gpointer page)
{
	PrPage *self = page;
	g_autofree gchar *what = NULL;
	AiTuiJob job = { 0 };

	job.directory = self->directory;
	if (self->number == 0)
	{
		job.text = self->state;
		ai_tui_load(self, "the pull requests", &job, load_list, (GDestroyNotify)g_ptr_array_unref, on_list);
		return;
	}
	what = g_strdup_printf("#%u", self->number);
	job.number = self->number;
	ai_tui_load(self, what, &job, load_one, one_free, on_one);
}

/* Checks that still run are looked at again by themselves. */
static void
pr_tick(gpointer page)
{
	PrPage *self = page;
	guint i;

	if (self->number == 0 || self->one == NULL)
		return;
	for (i = 0; i < self->one->checks->len; i++)
		if (ai_forge_check_get_state(g_ptr_array_index(self->one->checks, i)) == AI_FORGE_CHECK_PENDING)
		{
			pr_load(self);
			return;
		}
}

/* "7", "#7" or an address that ends in /7 */
static guint
number_in(const gchar *text)
{
	const gchar *digits = text + strlen(text);

	while (digits > text && g_ascii_isdigit(digits[-1]))
		digits--;
	return (guint)MIN(g_ascii_strtoull(digits, NULL, 10), G_MAXINT32);
}

static void
pr_start(gpointer page, const gchar *argument)
{
	PrPage *self = page;

	self->directory = g_strdup(ai_tui_directory(self));
	self->state = "open";
	self->number = argument != NULL ? number_in(argument) : 0;
}

static void
pr_clear(gpointer page)
{
	PrPage *self = page;

	g_clear_pointer(&self->requests, g_ptr_array_unref);
	g_clear_pointer(&self->one, one_free);
	g_free(self->directory);
}

static gchar *
pr_title(gpointer page)
{
	PrPage *self = page;

	if (self->number == 0)
		return g_strdup("Pull requests");
	return self->one != NULL
		? g_strdup_printf("#%u %s", self->number, ai_forge_request_get_title(self->one->request))
		: g_strdup_printf("Pull request #%u", self->number);
}

/* ---- building ------------------------------------------------------------------------ */

static AiStyleTag
state_tag(AiForgeRequest *request)
{
	const gchar *state = ai_forge_request_get_state(request);

	if (ai_forge_request_get_is_draft(request))
		return AI_STYLE_DIM;
	if (strcmp(state, "open") == 0)
		return AI_STYLE_TOOL_OK;
	return strcmp(state, "merged") == 0 ? AI_STYLE_COMMAND : AI_STYLE_TOOL_FAILED;
}

static void
build_list(PrPage *self)
{
	guint i;

	if (self->requests == NULL)
		return;
	if (self->requests->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, strcmp(self->state, "all") == 0 ? "This repository has no pull requests."
		            : "There are no %s pull requests.", self->state);
		ai_tui_note(self, AI_STYLE_DIM, "a shows closed ones too. r on the repository page opens one for the current branch.");
		return;
	}
	ai_tui_note(self, AI_STYLE_DIM, "%u %s", self->requests->len, strcmp(self->state, "all") == 0 ? "in all states" : self->state);
	for (i = 0; i < self->requests->len; i++)
	{
		AiForgeRequest *request = g_ptr_array_index(self->requests, i);
		g_autofree gchar *key = g_strdup_printf("request %u", ai_forge_request_get_number(request));

		ai_tui_row(self, key, ROW_REQUEST, g_object_ref(request), g_object_unref, FALSE);
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT, AI_STYLE_DIM, "#%u", ai_forge_request_get_number(request));
		ai_tui_cell(self, AI_TUI_CELL_LEFT, state_tag(request), ai_forge_request_get_is_draft(request) ? "draft" : ai_forge_request_get_state(request));
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, ai_forge_request_get_title(request));
		ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_MENTION, ai_forge_request_get_author(request));
		ai_tui_cellf(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, "%s \xe2\x86\x92 %s", ai_forge_request_get_head(request),
		             ai_forge_request_get_base(request));
	}
}

static void
build_checks(PrPage *self)
{
	static const struct { const gchar *word; AiStyleTag tag; } states[] = {
		{ "running", AI_STYLE_TOOL_PENDING }, { "passed", AI_STYLE_TOOL_OK }, { "failed", AI_STYLE_TOOL_FAILED }, { "skipped", AI_STYLE_DIM }
	};
	guint counts[4] = { 0 };
	GPtrArray *checks = self->one->checks;
	g_autoptr(GString) title = g_string_new("Checks");
	guint i, s;

	for (i = 0; i < checks->len; i++)
		counts[MIN(ai_forge_check_get_state(g_ptr_array_index(checks, i)), 3)]++;
	for (s = 0; s < 4; s++)
	{
		static const guint order[] = { AI_FORGE_CHECK_FAILED, AI_FORGE_CHECK_PENDING, AI_FORGE_CHECK_PASSED, AI_FORGE_CHECK_SKIPPED };

		if (counts[order[s]] > 0)
			g_string_append_printf(title, "%s %u %s", title->len == 6 ? ":" : ",", counts[order[s]], states[order[s]].word);
	}
	ai_tui_section(self, "checks", counts[AI_FORGE_CHECK_FAILED] > 0 || counts[AI_FORGE_CHECK_PENDING] > 0 || checks->len <= 6, "%s", title->str);
	if (self->one->checks_error != NULL)
		ai_tui_note(self, AI_STYLE_ERROR, "%s", self->one->checks_error);
	else if (checks->len == 0)
		ai_tui_note(self, AI_STYLE_DIM, "Nothing checks this branch.");
	for (i = 0; i < checks->len; i++)
	{
		AiForgeCheck *check = g_ptr_array_index(checks, i);
		guint state = MIN(ai_forge_check_get_state(check), 3);
		g_autofree gchar *key = g_strdup_printf("check %u", i);

		ai_tui_row(self, key, ROW_CHECK, g_object_ref(check), g_object_unref, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, states[state].tag, states[state].word);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, ai_forge_check_get_name(check));
	}
	ai_tui_section_end(self);
}

static void
build_notes(PrPage *self)
{
	GPtrArray *notes = self->one->notes;
	guint i;

	ai_tui_section(self, "notes", TRUE, "Comments (%u)", notes->len);
	if (self->one->notes_error != NULL)
		ai_tui_note(self, AI_STYLE_ERROR, "%s", self->one->notes_error);
	else if (notes->len == 0)
		ai_tui_note(self, AI_STYLE_DIM, "Nobody has said anything. c writes the first comment.");
	for (i = 0; i < notes->len; i++)
	{
		AiForgeNote *note = g_ptr_array_index(notes, i);
		g_autofree gchar *key = g_strdup_printf("note %u", i);
		g_autoptr(GDateTime) when = g_date_time_new_from_iso8601(ai_forge_note_get_created(note), NULL);
		g_autofree gchar *ago = ai_tui_ago(when != NULL ? g_date_time_to_unix(when) * G_USEC_PER_SEC : 0);
		gboolean open = ai_tui_row(self, key, ROW_NOTE, g_object_ref(note), g_object_unref, TRUE);

		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_MENTION, ai_forge_note_get_author(note));
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, ago);
		if (ai_forge_note_get_path(note) != NULL)
			ai_tui_cellf(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_2, AI_STYLE_TOOL_TARGET, "%s:%u", ai_forge_note_get_path(note),
			             ai_forge_note_get_line(note));
		else
			ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "");
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, open ? "" : ai_forge_note_get_body(note));
		if (open)
		{
			guint table = self->base.table;

			ai_tui_details(self);
			ai_tui_markdown(self, ai_forge_note_get_body(note), 0);
			ai_tui_details_end(self);
			self->base.table = table;
		}
	}
	ai_tui_section_end(self);
}

static void
build_one(PrPage *self)
{
	AiForgeRequest *request;
	Watched *watched;
	g_autofree gchar *branches = NULL;

	if (self->one == NULL)
		return;
	request = self->one->request;
	branches = g_strdup_printf("%s \xe2\x86\x92 %s", ai_forge_request_get_head(request), ai_forge_request_get_base(request));
	ai_tui_field(self, "State", state_tag(request), ai_forge_request_get_is_draft(request) ? "draft" : ai_forge_request_get_state(request));
	ai_tui_field(self, "Author", AI_STYLE_MENTION, ai_forge_request_get_author(request));
	ai_tui_field(self, "Branches", AI_STYLE_DEFAULT, branches);
	ai_tui_field(self, "Commit", AI_STYLE_DIM, ai_forge_request_get_head_commit(request));
	ai_tui_field(self, "Address", AI_STYLE_LINK, ai_forge_request_get_url(request));
	watched = g_hash_table_lookup(watches(self), ai_forge_request_get_url(request));
	if (watched != NULL)
		ai_tui_field(self, "Watched", AI_STYLE_STATUS, watched->tell_agent ? "yes, changes go to the agent" : "yes, changes are said below");
	if (ai_review_get_n_comments(self->one->review) > 0)
		ai_tui_note(self, AI_STYLE_STATUS, "%u line comments of yours are not posted yet. v posts them with a review.",
		            ai_review_get_n_comments(self->one->review));
	ai_tui_section(self, "description", TRUE, "Description");
	if (*ai_forge_request_get_body(request) == '\0')
		ai_tui_note(self, AI_STYLE_DIM, "There is none.");
	else
		ai_tui_markdown(self, ai_forge_request_get_body(request), 200);
	ai_tui_section_end(self);
	build_checks(self);
	build_notes(self);
}

static void
pr_build(gpointer page)
{
	PrPage *self = page;

	if (self->number == 0)
		build_list(self);
	else
		build_one(self);
}

/* ---- acting ---------------------------------------------------------------------------- */

static AiForgeRequest *
the_request(PrPage *self)
{
	if (self->number == 0)
		return ai_tui_current_item(self, ROW_REQUEST, "a pull request");
	if (self->one == NULL)
		ai_tui_say(self, "It is not loaded yet");
	return self->one != NULL ? self->one->request : NULL;
}

static void
reload(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	if (error == NULL)
		pr_load(page);
}

static void
go_to(PrPage *self, guint number)
{
	self->number = number;
	g_clear_pointer(&self->one, one_free);
	ai_tui_set_error(self, NULL);
	pr_load(self);
}

static void
do_back(gpointer page)
{
	PrPage *self = page;
	g_autofree gchar *key = g_strdup_printf("request %u", self->number);

	if (self->number == 0)
		return;
	go_to(self, 0);
	ai_tui_select(self, key);
}

static void
do_states(gpointer page)
{
	PrPage *self = page;

	if (self->number != 0)
		return;
	self->state = strcmp(self->state, "open") == 0 ? "closed" : strcmp(self->state, "closed") == 0 ? "all" : "open";
	g_clear_pointer(&self->requests, g_ptr_array_unref);
	pr_load(self);
}

static void
do_diff(gpointer page)
{
	PrPage *self = page;
	AiForgeRequest *request = the_request(self);
	g_autofree gchar *argument = NULL;

	if (request == NULL)
		return;
	argument = g_strdup_printf("pr %u", ai_forge_request_get_number(request));
	self->base.host->open_page(self->base.host->data, "diff", argument);
}

static gpointer
post_comment(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(job->directory);

	return GINT_TO_POINTER(ai_forge_comment(forge, (guint)job->number, job->text, cancellable, error));
}

static void
on_comment_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Posting the comment", "The comment is posted", job, post_comment, NULL, reload);
}

static void
on_comment(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;
	AiTuiJob next = *job;

	if (*value == '\0')
		return;
	next.text = value;
	question = g_strdup_printf("Publicly comment on #%d?\n\"%s\"", (gint)job->number, value);
	yes = g_strdup_printf("Yes, post it on #%d", (gint)job->number);
	ai_tui_confirm(page, question, yes, &next, on_comment_confirmed);
}

static void
ask_comment(PrPage *self, gboolean editor)
{
	AiForgeRequest *request = the_request(self);
	g_autofree gchar *prompt = NULL;
	AiTuiJob job = { 0 };

	if (request == NULL)
		return;
	job.directory = self->directory;
	job.number = ai_forge_request_get_number(request);
	prompt = g_strdup_printf("Comment on #%d:", (gint)job.number);
	if (editor)
		ai_tui_ask_editor(self, "comment", "", "A comment on the pull request, in Markdown.", &job, on_comment);
	else
		ai_tui_ask(self, "pr-comment", prompt, NULL, &job, on_comment);
}

static void do_comment(gpointer page) { ask_comment(page, FALSE); }
static void do_comment_editor(gpointer page) { ask_comment(page, TRUE); }

/* ---- a review --------------------------------------------------------------------------------- */

static gpointer
post_review(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	if (!ai_tui_post_review(job->directory, AI_FORGE_REQUEST(job->other), (AiForgeReviewEvent)job->number2, job->object,
	                        cancellable, error))
		return NULL;
	/* what was posted is not waiting any more */
	ai_review_clear(job->object);
	ai_review_set_summary(job->object, "");
	ai_review_save(job->object, NULL, NULL);
	return GINT_TO_POINTER(TRUE);
}

static void
on_read_again(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	(void)job;
	ai_tui_set_error(page, NULL);
	pr_load(page);
}

/* For a review and for a merge: both are about the commit that was read. */
static void
on_decided(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
		ai_tui_confirm(page, "Read the pull request again now?\nNothing was done. What you wrote is kept.", "Yes, read it again", NULL, on_read_again);
	else
		reload(page, job, result, error);
}

static void
on_review_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Posting the review", "The review is posted", job, post_review, NULL, on_decided);
}

static const gchar *const VERBS[] = { "Comment on", "Approve", "Request changes on" };

static void
on_review_summary(gpointer page, const gchar *value, AiTuiJob *job)
{
	PrPage *self = page;
	g_autoptr(AiReview) review = ai_review_copy(self->one->review);
	guint n = ai_review_get_n_comments(review);
	g_autofree gchar *count = ai_tui_count(n, "line comment", "line comments");
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;
	AiTuiJob next = *job;

	if (*value == '\0' && n == 0 && job->number2 != AI_FORGE_REVIEW_APPROVE)
	{
		ai_tui_say(self, "There is nothing to say in this review");
		return;
	}
	/* kept with the line comments until it is posted */
	ai_review_set_summary(self->one->review, value);
	ai_review_save_async(self->one->review, NULL, NULL, NULL);
	ai_review_set_summary(review, value);
	next.object = review;
	question = g_strdup_printf("%s #%d, publicly, at commit %.10s?\nWith %s. \"%s\"", VERBS[job->number2], (gint)job->number,
	                           ai_forge_request_get_head_commit(job->other), count, value);
	yes = g_strdup_printf("Yes: %s #%d", VERBS[job->number2], (gint)job->number);
	ai_tui_confirm(self, question, yes, &next, on_review_confirmed);
}

static void
on_review_kind(gpointer page, const gchar *value, AiTuiJob *job)
{
	job->number2 = g_ascii_strtoll(value, NULL, 10);
	ai_tui_ask(page, "review-summary", "What to say on the whole (may be empty):", ai_review_get_summary(((PrPage *)page)->one->review), job,
	           on_review_summary);
}

static void
do_review(gpointer page)
{
	PrPage *self = page;
	AiTuiJob job = { 0 };
	GList *list = NULL;

	if (self->number == 0 || self->one == NULL)
	{
		ai_tui_say(self, "Open a pull request first");
		return;
	}
	job.directory = self->directory;
	job.number = self->number;
	job.other = self->one->request;
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Comment", "decides nothing", "0"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Approve", NULL, "1"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Request changes", NULL, "2"));
	ai_tui_choose(self, "review-event", "Review:", list, &job, on_review_kind);
}

/* ---- merging --------------------------------------------------------------------------------- */

static gpointer
merge(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(job->directory);

	return GINT_TO_POINTER(ai_forge_merge(forge, (guint)job->number, (AiForgeMergeMethod)job->number2, job->text, cancellable, error));
}

static void
on_merge_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *did = g_strdup_printf("#%d is merged", (gint)job->number);

	(void)value;
	ai_tui_act(page, "Merging", did, job, merge, NULL, on_decided);
}

static void
on_method(gpointer page, const gchar *value, AiTuiJob *job)
{
	static const gchar *const how[] = { "with a merge commit", "squashed into one commit", "rebased, commit by commit" };
	PrPage *self = page;
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;
	guint failed = 0, pending = 0;
	guint i;

	job->number2 = CLAMP(g_ascii_strtoll(value, NULL, 10), 0, 2);
	for (i = 0; i < self->one->checks->len; i++)
	{
		AiForgeCheckState state = ai_forge_check_get_state(g_ptr_array_index(self->one->checks, i));

		failed += state == AI_FORGE_CHECK_FAILED;
		pending += state == AI_FORGE_CHECK_PENDING;
	}
	question = g_strdup_printf("Merge #%d into %s, %s?\nAt commit %.10s; if it has moved since, nothing happens. %s", (gint)job->number,
	                           job->text2, how[job->number2], job->text,
	                           self->one->checks_error != NULL ? "Its checks could not be read." :
	                           failed > 0 ? "CHECKS HAVE FAILED." : pending > 0 ? "Checks are still running." : "");
	yes = g_strdup_printf("Yes, merge into %s", job->text2);
	ai_tui_confirm(self, question, yes, job, on_merge_confirmed);
}

static void
do_merge(gpointer page)
{
	PrPage *self = page;
	AiForgeRequest *request;
	AiTuiJob job = { 0 };
	GList *list = NULL;

	if (self->number == 0 || self->one == NULL)
	{
		ai_tui_say(self, "Open the pull request first, to see what would be merged");
		return;
	}
	request = self->one->request;
	if (strcmp(ai_forge_request_get_state(request), "open") != 0 || ai_forge_request_get_is_draft(request))
	{
		ai_tui_say(self, "This one is %s", ai_forge_request_get_is_draft(request) ? "a draft" : ai_forge_request_get_state(request));
		return;
	}
	job.directory = self->directory;
	job.number = self->number;
	job.text = ai_forge_request_get_head_commit(request);
	job.text2 = ai_forge_request_get_base(request);
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Merge commit", "keeps the commits and adds one", "0"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Squash", "all of it as one commit", "1"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Rebase", "the commits on top, without a merge", "2"));
	ai_tui_choose(self, "merge-method", "Merge how:", list, &job, on_method);
}

/* ---- the rest ------------------------------------------------------------------------------------ */

static void
on_watch_choice(gpointer page, const gchar *value, AiTuiJob *job)
{
	PrPage *self = page;

	g_hash_table_remove(watches(self), job->text);
	if (strcmp(value, "off") == 0)
		ai_tui_say(self, "No longer watched");
	else
		start_watch(self, job->text, strcmp(value, "agent") == 0);
}

static void
do_watch(gpointer page)
{
	PrPage *self = page;
	AiForgeRequest *request = the_request(self);
	AiTuiJob job = { 0 };
	GList *list = NULL;

	if (request == NULL)
		return;
	job.text = ai_forge_request_get_url(request);
	if (g_hash_table_contains(watches(self), job.text))
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Stop watching", NULL, "off"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Tell me", "checks, reviews, comments, conflicts, the merge", "me"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Tell me and the agent", "each change becomes a prompt, and costs a turn", "agent"));
	ai_tui_choose(self, "pr-watch", "When this pull request changes:", list, &job, on_watch_choice);
}

static void
do_link(gpointer page)
{
	PrPage *self = page;
	AiForgeRequest *request = the_request(self);
	AiWorkSession *work = self->base.host->get_work(self->base.host->data);
	g_autoptr(GError) error = NULL;

	if (request == NULL || work == NULL)
		return;
	if (ai_work_session_get_link_relationship(work, ai_forge_request_get_url(request)) != NULL)
	{
		ai_work_session_remove_link(work, ai_forge_request_get_url(request));
		ai_tui_say(self, "Unlinked from this session");
	}
	else if (ai_work_session_add_link(work, ai_forge_request_get_url(request), &error))
		ai_tui_say(self, "Linked to this session");
	else
		ai_tui_say(self, "%s", error->message);
}

static void
do_browse(gpointer page)
{
	PrPage *self = page;
	AiTuiRow *row = ai_tui_current(self);
	AiForgeRequest *request;

	if (row != NULL && row->kind == ROW_CHECK)
	{
		ai_tui_open_url(self, ai_forge_check_get_url(row->item));
		return;
	}
	request = the_request(self);
	if (request != NULL)
		ai_tui_open_url(self, ai_forge_request_get_url(request));
}

static void
pr_open(gpointer page, AiTuiRow *row)
{
	g_autofree gchar *key = g_strdup(row->key);

	if (row->kind == ROW_REQUEST)
		go_to(page, ai_forge_request_get_number(row->item));
	else if (row->kind == ROW_CHECK)
		do_browse(page);
	else
		ai_tui_set_open(page, key, !ai_tui_get_open(page, key, FALSE));
}

static const AiTuiCommand COMMANDS[] = {
	{ "d", "its diff, to read and to comment on lines", do_diff },
	{ "c", "comment", do_comment },
	{ "C", "comment, written in $EDITOR", do_comment_editor },
	{ "v", "post a review: comment, approve or request changes", do_review },
	{ "M", "merge", do_merge },
	{ "w", "watch it, or stop watching", do_watch },
	{ "l", "link it to this session, or unlink it", do_link },
	{ "o", "open it in the browser", do_browse },
	{ "a", "open, closed, all", do_states },
	{ "b|DEL", "back to the list", do_back },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(PrPage), COMMANDS, pr_start, pr_load, pr_build, pr_open, pr_clear, pr_title, pr_tick, 60
};

AI_TUI_DEFINE_PAGE(ai_tui_page_pr, "pr", "Pull requests", "review-pr", KIND,
                   "RET open  d diff  c comment  v review  M merge  w watch  b back  ? keys")
