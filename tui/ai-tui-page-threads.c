/*
 * ai-tui-page-threads.c - Conversations without a window
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A thread runs in a process of its own (`ai thread`).  This page reads
 * their records, answers what they ask and tells them more; only the
 * process that holds a thread writes its record.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_THREAD = 1 };

typedef struct
{
	AiTuiBase   base;
	GPtrArray  *threads;
	gboolean    settled;      /* show those too */
} ThreadsPage;

static gpointer
load_threads(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_thread_record_list(NULL, &local);
	GPtrArray *threads;
	GList *l;

	(void)job;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	threads = g_ptr_array_new_with_free_func(g_object_unref);
	for (l = list; l != NULL && !g_cancellable_is_cancelled(cancellable); l = l->next)
	{
		/* corrects for a process that died without saying so */
		AiThreadRecord *now = ai_thread_peek(NULL, ai_thread_record_get_id(l->data), g_get_real_time(), NULL);

		g_ptr_array_add(threads, now != NULL ? now : g_object_ref(l->data));
	}
	g_list_free_full(list, g_object_unref);
	return threads;
}

static void
on_threads(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	ThreadsPage *self = page;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->threads, g_ptr_array_unref);
	self->threads = g_steal_pointer(result);
}

static void
threads_load(gpointer page)
{
	ai_tui_load(page, "the threads", NULL, load_threads, (GDestroyNotify)g_ptr_array_unref, on_threads);
}

static void
threads_start(gpointer page, const gchar *argument)
{
	g_autofree gchar *key = argument != NULL ? g_strconcat("thread ", argument, NULL) : NULL;

	if (key != NULL)
	{
		((ThreadsPage *)page)->settled = TRUE;
		ai_tui_set_open(page, key, TRUE);
		ai_tui_select(page, key);
	}
}

static void
threads_clear(gpointer page)
{
	g_clear_pointer(&((ThreadsPage *)page)->threads, g_ptr_array_unref);
}

/* ---- building -------------------------------------------------------------------- */

static AiStyleTag
state_tag(AiThreadState state)
{
	switch (state)
	{
		case AI_THREAD_STATE_WAITING: return AI_STYLE_ERROR;
		case AI_THREAD_STATE_WORKING:
		case AI_THREAD_STATE_QUEUED:  return AI_STYLE_TOOL_PENDING;
		case AI_THREAD_STATE_DONE:    return AI_STYLE_TOOL_OK;
		case AI_THREAD_STATE_FAILED:  return AI_STYLE_TOOL_FAILED;
		default:                      return AI_STYLE_DIM;
	}
}

static void
build_thread(ThreadsPage *self, AiThreadRecord *thread)
{
	AiThreadState state = ai_thread_record_get_state(thread);
	g_autofree gchar *details = ai_thread_record_dup_details(thread);
	g_autofree gchar *waiting = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *tool = NULL;
	guint n = ai_thread_record_get_n_messages(thread);
	guint i;

	g_object_get(thread, "waiting-text", &waiting, "waiting-input", &input, "waiting-tool", &tool, NULL);
	if (state == AI_THREAD_STATE_WAITING)
	{
		ai_tui_field(self, "It asks", AI_STYLE_STRONG, waiting);
		ai_tui_field(self, "Tool", AI_STYLE_TOOL_NAME, tool);
		ai_tui_field(self, "With", AI_STYLE_CODE, input);
		ai_tui_note(self, AI_STYLE_STATUS, "a answers it.");
	}
	ai_tui_text(self, AI_STYLE_DIM, details, 30);
	if (n > 6)
		ai_tui_note(self, AI_STYLE_DIM, "%u earlier messages", n - 6);
	for (i = n > 6 ? n - 6 : 0; i < n; i++)
	{
		const gchar *role, *text;
		gint64 at;
		g_autofree gchar *when = NULL;

		ai_thread_record_get_message(thread, i, &role, &text, &at);
		when = ai_tui_ago(at);
		ai_tui_note(self, AI_STYLE_MENTION, "%s, %s", strcmp(role, "user") == 0 ? "You" : role, when);
		ai_tui_markdown(self, text, 80);
	}
}

static void
threads_build(gpointer page)
{
	ThreadsPage *self = page;
	gint64 now = g_get_real_time();
	guint i, hidden = 0;

	if (self->threads == NULL)
		return;
	for (i = 0; i < self->threads->len; i++)
	{
		AiThreadRecord *thread = g_ptr_array_index(self->threads, i);
		g_autofree gchar *key = g_strconcat("thread ", ai_thread_record_get_id(thread), NULL);
		g_autofree gchar *title = NULL;
		g_autofree gchar *directory = NULL;
		g_autofree gchar *provider = NULL;
		g_autofree gchar *when = NULL;
		g_autofree gchar *where = NULL;
		AiThreadState state = ai_thread_record_get_state(thread);
		const gchar *first = NULL;
		gboolean settled = FALSE;
		gint64 updated = 0;
		guint n = ai_thread_record_get_n_messages(thread);
		gboolean open;

		g_object_get(thread, "settled", &settled, "title", &title, "directory", &directory, "provider", &provider, NULL);
		if (settled && !self->settled)
		{
			hidden++;
			continue;
		}
		if (n > 0)
		{
			ai_thread_record_get_message(thread, 0, NULL, &first, NULL);
			ai_thread_record_get_message(thread, n - 1, NULL, NULL, &updated);
		}
		when = ai_tui_ago(MIN(updated, now));
		where = directory != NULL ? g_path_get_basename(directory) : NULL;
		open = ai_tui_row(self, key, ROW_THREAD, g_object_ref(thread), g_object_unref, TRUE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, settled ? AI_STYLE_DIM : state_tag(state),
		            state == AI_THREAD_STATE_WAITING ? "needs you" : ai_thread_state_to_string(state));
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, title != NULL && *title != '\0' ? title : first);
		ai_tui_cell(self, AI_TUI_CELL_DROP_3, AI_STYLE_DIM, when);
		ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_TOOL_TARGET, where);
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, provider);
		if (open)
		{
			guint table = self->base.table;

			ai_tui_details(self);
			build_thread(self, thread);
			ai_tui_details_end(self);
			self->base.table = table;
		}
	}
	if (self->threads->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "No threads.");
		ai_tui_note(self, AI_STYLE_DIM, "n starts one that works without this window. Schedules start them too.");
	}
	else if (hidden > 0)
		ai_tui_note(self, AI_STYLE_DIM, "%u settled ones are hidden; Z shows them.", hidden);
}

/* ---- acting --------------------------------------------------------------------------- */

static void
reload(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	(void)error;
	threads_load(page);
}

static AiThreadRecord *
current(gpointer page)
{
	return ai_tui_current_item(page, ROW_THREAD, "a thread");
}

/* A word for the thread, and the process that hears it. */
static gpointer
post(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)cancellable;
	if (!ai_thread_post(NULL, job->text, (AiThreadPost)job->number, job->text2, g_get_real_time(), error))
		return NULL;
	/* a stop is heard by the one that runs; nothing has to be started for it */
	if (job->number == AI_THREAD_POST_STOP && !ai_thread_is_running(NULL, job->text))
		return GINT_TO_POINTER(TRUE);
	return GINT_TO_POINTER(ai_thread_launch(NULL, job->text, NULL, error));
}

static void
on_answer(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	if (*value == '\0' || strcmp(value, "-") == 0)
		return;
	next.text2 = value;
	next.number = AI_THREAD_POST_ANSWER;
	ai_tui_act(page, "Answering", "Answered", &next, post, NULL, reload);
}

static void
do_answer(gpointer page)
{
	AiThreadRecord *thread = current(page);
	g_autofree gchar *kind = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *tool = NULL;
	g_autofree gchar *prompt = NULL;
	AiTuiJob job = { 0 };
	GList *list = NULL;

	if (thread == NULL)
		return;
	if (ai_thread_record_get_state(thread) != AI_THREAD_STATE_WAITING)
	{
		ai_tui_say(page, "It asks nothing; m tells it something");
		return;
	}
	g_object_get(thread, "waiting-kind", &kind, "waiting-text", &text, "waiting-input", &input, "waiting-tool", &tool, NULL);
	job.text = ai_thread_record_get_id(thread);
	if (g_strcmp0(kind, "approval") != 0)
	{
		prompt = g_strdup_printf("Answer:\n%s", text);
		ai_tui_ask(page, "thread-answer", prompt, NULL, &job, on_answer);
		return;
	}
	prompt = g_strdup_printf("%s\n%s", text, input != NULL ? input : "");
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Leave it open", NULL, "-"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Allow this once", NULL, "allow"));
	{
		g_autofree gchar *always = g_strdup_printf("Always allow %s in this thread", tool != NULL ? tool : "it");

		list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PLAIN, always, "whatever its arguments are", "always"));
	}
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "No", NULL, "deny"));
	ai_tui_choose(page, NULL, prompt, list, &job, on_answer);
}

static void
on_send(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	if (*value == '\0')
		return;
	next.text2 = value;
	ai_tui_act(page, "Sending it", "Sent", &next, post, NULL, reload);
}

static void
do_send(gpointer page)
{
	AiThreadRecord *thread = current(page);
	AiThreadState state;
	AiTuiJob job = { 0 };

	if (thread == NULL)
		return;
	state = ai_thread_record_get_state(thread);
	if (state == AI_THREAD_STATE_WAITING)
	{
		do_answer(page);
		return;
	}
	job.text = ai_thread_record_get_id(thread);
	job.number = state == AI_THREAD_STATE_WORKING ? AI_THREAD_POST_STEER : AI_THREAD_POST_SEND;
	ai_tui_ask(page, "thread-message", state == AI_THREAD_STATE_WORKING ? "Tell it while it works:" : "Go on with:", NULL, &job, on_send);
}

static void
on_stop(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Stopping it", "It was told to stop", job, post, NULL, reload);
}

static void
do_stop(gpointer page)
{
	AiThreadRecord *thread = current(page);
	AiTuiJob job = { 0 };

	if (thread == NULL)
		return;
	job.text = ai_thread_record_get_id(thread);
	job.number = AI_THREAD_POST_STOP;
	ai_tui_confirm(page, "Stop this thread?\nWhat it has done stays, and it can be told to go on.", "Yes, stop it", &job, on_stop);
}

static gpointer
remove_thread(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	gchar *notice = NULL;

	(void)cancellable;
	if (!ai_thread_remove(NULL, job->text, &notice, error))
		return NULL;
	return notice != NULL ? notice : g_strdup("Removed");
}

static void
on_removed(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	if (error == NULL)
		ai_tui_say(page, "%s", (const gchar *)*result);
	reload(page, job, result, error);
}

static void
on_remove(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Removing the thread", "", job, remove_thread, g_free, on_removed);
}

static void
do_remove(gpointer page)
{
	AiThreadRecord *thread = current(page);
	AiTuiJob job = { 0 };

	if (thread == NULL)
		return;
	job.text = ai_thread_record_get_id(thread);
	ai_tui_confirm(page, "Remove this thread and its messages for good?\nIts worktree goes too, unless there is work in it.",
	               "Yes, remove it for good", &job, on_remove);
}

static gpointer
settle(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)cancellable;
	return GINT_TO_POINTER(ai_thread_configure(NULL, job->text, "settled", job->text2, g_get_real_time(), error));
}

static void
do_settle(gpointer page)
{
	AiThreadRecord *thread = current(page);
	gboolean settled = FALSE;
	AiTuiJob job = { 0 };

	if (thread == NULL)
		return;
	g_object_get(thread, "settled", &settled, NULL);
	job.text = ai_thread_record_get_id(thread);
	job.text2 = settled ? "false" : "true";
	ai_tui_act(page, "Writing it down", settled ? "Back in the list" : "Settled", &job, settle, NULL, reload);
}

static void
do_show_settled(gpointer page)
{
	ThreadsPage *self = page;

	self->settled = !self->settled;
	ai_tui_changed(self);
}

/* ---- starting one ------------------------------------------------------------------------- */

static gpointer
start(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	gint64 now = g_get_real_time();
	g_autoptr(AiThreadRecord) record = ai_thread_record_new(job->directory, now);

	(void)cancellable;
	g_object_set(record, "permission", job->text2, NULL);
	if (job->text3 != NULL)
		g_object_set(record, "provider", job->text3, NULL);
	if (job->flag && !ai_thread_create_worktree(record, error))
		return NULL;
	if (!ai_thread_start(record, NULL, job->text, NULL, now, error))
		return NULL;
	return g_strdup(ai_thread_record_get_id(record));
}

static void
on_started(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	g_autofree gchar *key = NULL;

	if (error == NULL)
	{
		key = g_strconcat("thread ", (const gchar *)*result, NULL);
		ai_tui_select(page, key);
	}
	reload(page, job, result, error);
}

static void
on_start_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	if (strcmp(value, "no") == 0)
		return;
	next.flag = strcmp(value, "worktree") == 0;
	ai_tui_act(page, "Starting the thread", "It works by itself now", &next, start, g_free, on_started);
}

static void
on_mode(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;
	g_autofree gchar *question = g_strdup_printf("Start a thread, %s, in %s?\n\"%s\"  It costs what its turns cost.", value, job->directory, job->text);
	GList *list = NULL;

	next.text2 = value;
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "No", NULL, "no"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Yes, in a worktree of its own", "your files stay as they are", "worktree"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Yes, in this directory", NULL, "yes"));
	ai_tui_choose(page, NULL, question, list, &next, on_start_confirmed);
}

static void
on_prompt(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	GObject *provider = ai_conversation_get_provider(b->host->get_conversation(b->host->data));
	g_autofree gchar *name = ai_provider_factory_dup_name(provider);
	AiTuiJob next = { 0 };
	GList *list = NULL;

	(void)job;
	if (*value == '\0')
		return;
	next.text = value;
	next.text3 = name;
	next.directory = ai_tui_directory(page);
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "supervised", "whatever must be allowed waits for you here", "supervised"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "plan", "only reads and proposes", "plan"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "accept-edits", "may change files without asking", "accept-edits"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "auto", "the provider decides what is harmless", "auto"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "full-access", "does anything, with nobody watching", "full-access"));
	ai_tui_choose(page, "thread-mode", "What may it do with nobody there:", list, &next, on_mode);
}

static void
do_new(gpointer page)
{
	ai_tui_ask(page, "thread-prompt", "What should it do:", NULL, NULL, on_prompt);
}

static const AiTuiCommand COMMANDS[] = {
	{ "n", "start one that works without this window", do_new },
	{ "a", "answer what it asks", do_answer },
	{ "m", "tell it something", do_send },
	{ "K", "stop it", do_stop },
	{ "z", "settle it: out of the list, kept", do_settle },
	{ "Z", "show settled ones, or hide them", do_show_settled },
	{ "D", "remove it for good", do_remove },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ThreadsPage), COMMANDS, threads_start, threads_load, threads_build, NULL, threads_clear, NULL, threads_load, 5
};

AI_TUI_DEFINE_PAGE(ai_tui_page_threads, "threads", "Threads", NULL, KIND,
                   "TAB read  n new  a answer  m tell  K stop  z settle  D remove  ? keys")
