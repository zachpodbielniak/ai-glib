/*
 * ai-tui-page-threads.c - Every thread, and the ones that work by themselves
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Threads are one list for ai-tui, ai-gui and `ai thread`.  The ones that
 * run in a process of their own are answered, told more and stopped from
 * here; one that another program has open is that program's, and the page
 * says whose.  Only the holder of a thread writes its record.
 */

#include "ai-tui-page-answer.h"
#include "ai-tui-pages-list.h"

#include <string.h>

#define MAX_THREADS (300)
#define HOLDER_KEY "ai-tui-holder"

enum { ROW_THREAD = 1 };

typedef struct
{
	AiTuiBase      base;
	AiThreadStore *store;
	GPtrArray     *threads;      /* AiThreadRecord, without their messages */
	GHashTable    *full;         /* id -> AiThreadRecord, with them */
	gboolean       settled;      /* show those too */
	gboolean       more;
} ThreadsPage;

typedef struct
{
	GPtrArray *threads;
	gboolean   more;
} Loaded;

static void
loaded_free(gpointer data)
{
	Loaded *loaded = data;

	g_clear_pointer(&loaded->threads, g_ptr_array_unref);
	g_free(loaded);
}

static gpointer
load_threads(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_thread_record_list(NULL, &local);
	Loaded *loaded;
	GList *l;

	(void)job;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	loaded = g_new0(Loaded, 1);
	loaded->threads = g_ptr_array_new_with_free_func(g_object_unref);
	for (l = list; l != NULL && !g_cancellable_is_cancelled(cancellable); l = l->next)
	{
		AiThreadRecord *record = g_object_ref(l->data);
		AiThreadState state = ai_thread_record_get_state(record);

		if (loaded->threads->len >= MAX_THREADS)
		{
			g_object_unref(record);
			loaded->more = TRUE;
			break;
		}
		/* one that says it works may have died without a word */
		if (state == AI_THREAD_STATE_WORKING || state == AI_THREAD_STATE_QUEUED)
		{
			AiThreadRecord *now = ai_thread_peek(NULL, ai_thread_record_get_id(record), g_get_real_time(), NULL);

			if (now != NULL)
			{
				g_object_unref(record);
				record = now;
			}
		}
		g_object_set_data_full(G_OBJECT(record), HOLDER_KEY, ai_thread_dup_holder(NULL, ai_thread_record_get_id(record)), g_free);
		g_ptr_array_add(loaded->threads, record);
	}
	g_list_free_full(list, g_object_unref);
	return loaded;
}

static gpointer
load_full(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)cancellable;
	return ai_thread_record_load(NULL, job->text, error);
}

static void
on_full(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	if (error == NULL)
		g_hash_table_insert(((ThreadsPage *)page)->full, g_strdup(job->text), g_steal_pointer(result));
}

static void
read_full(ThreadsPage *self, const gchar *id)
{
	AiTuiJob job = { 0 };

	job.text = id;
	job.number = (gint64)g_str_hash(id);
	ai_tui_load(self, "the thread", &job, load_full, g_object_unref, on_full);
}

static void
on_threads(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	ThreadsPage *self = page;
	Loaded *loaded = *result;
	guint i;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->threads, g_ptr_array_unref);
	self->threads = g_steal_pointer(&loaded->threads);
	self->more = loaded->more;
	/* what is open is read again, quietly */
	self->base.quiet = TRUE;
	for (i = 0; i < self->threads->len; i++)
	{
		const gchar *id = ai_thread_record_get_id(g_ptr_array_index(self->threads, i));
		g_autofree gchar *key = g_strconcat("thread ", id, NULL);

		if (ai_tui_get_open(self, key, FALSE))
			read_full(self, id);
	}
	self->base.quiet = FALSE;
}

static void
threads_load(gpointer page)
{
	ai_tui_load(page, "the threads", NULL, load_threads, loaded_free, on_threads);
}

static void
on_store_changed(gpointer page, const gchar *id)
{
	AiTuiBase *b = page;
	gboolean quiet = b->quiet;

	(void)id;
	b->quiet = TRUE;
	threads_load(page);
	b->quiet = quiet;
}

static void
threads_start(gpointer page, const gchar *argument)
{
	ThreadsPage *self = page;
	AiThreadStore *shared = ai_tui_shared(self, "thread-store");
	g_autofree gchar *key = argument != NULL ? g_strconcat("thread ", argument, NULL) : NULL;

	self->full = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	/* a program that watches its store tells at once; the timer is for the rest */
	if (shared != NULL)
	{
		self->store = g_object_ref(shared);
		ai_tui_connect(self, self->store, "thread-changed", G_CALLBACK(on_store_changed));
	}
	if (key != NULL)
	{
		self->settled = TRUE;
		ai_tui_set_open(page, key, TRUE);
		ai_tui_select(page, key);
	}
}

static void
threads_clear(gpointer page)
{
	ThreadsPage *self = page;

	g_clear_object(&self->store);
	g_clear_pointer(&self->threads, g_ptr_array_unref);
	g_clear_pointer(&self->full, g_hash_table_unref);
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

static const gchar *
holder_of(AiThreadRecord *thread)
{
	return g_object_get_data(G_OBJECT(thread), HOLDER_KEY);
}

static void
build_thread(ThreadsPage *self, AiThreadRecord *thread)
{
	AiThreadRecord *full = g_hash_table_lookup(self->full, ai_thread_record_get_id(thread));
	guint n, i;

	if (holder_of(thread) != NULL)
		ai_tui_note(self, AI_STYLE_STATUS, "%s has it open. Go on there, or close it there first.", holder_of(thread));
	if (full == NULL)
	{
		ai_tui_note(self, AI_STYLE_DIM, "Reading...");
		return;
	}
	if (ai_thread_record_get_state(full) == AI_THREAD_STATE_WAITING)
	{
		g_autoptr(AiInteraction) asked = ai_thread_record_dup_interaction(full);

		if (asked != NULL)
		{
			ai_tui_build_question(self, asked);
			ai_tui_note(self, AI_STYLE_STATUS, "a answers it.");
		}
	}
	{
		g_autofree gchar *details = ai_thread_record_dup_details(full);

		ai_tui_text(self, AI_STYLE_DIM, details, 0);
	}
	n = ai_thread_record_get_n_messages(full);
	if (n > 6)
		ai_tui_note(self, AI_STYLE_DIM, "%u earlier messages", n - 6);
	for (i = n > 6 ? n - 6 : 0; i < n; i++)
	{
		const gchar *role, *text;
		gint64 at;
		g_autofree gchar *when = NULL;

		ai_thread_record_get_message(full, i, &role, &text, &at);
		when = ai_tui_ago(at);
		ai_tui_note(self, AI_STYLE_MENTION, "%s, %s", strcmp(role, "user") == 0 ? "You" : role, when);
		ai_tui_markdown(self, text, 80);
	}
}

static void
build_row(ThreadsPage *self, AiThreadRecord *record)
{
	AiThread *thread = ai_thread_record_get_thread(record);
	AiThreadState state = ai_thread_record_get_state(record);
	g_autofree gchar *key = g_strconcat("thread ", ai_thread_record_get_id(record), NULL);
	g_autofree gchar *title = NULL;
	g_autofree gchar *directory = NULL;
	g_autofree gchar *provider = NULL;
	g_autofree gchar *when = ai_tui_ago(ai_thread_get_updated(thread));
	g_autofree gchar *where = NULL;
	gboolean settled = FALSE, outside = FALSE;
	guint table = self->base.table;
	gboolean open;

	g_object_get(record, "settled", &settled, "title", &title, "directory", &directory, "provider", &provider,
	             "external-input", &outside, NULL);
	where = directory != NULL ? g_path_get_basename(directory) : NULL;
	open = ai_tui_row(self, key, ROW_THREAD, g_object_ref(record), g_object_unref, TRUE);
	ai_tui_cell(self, AI_TUI_CELL_LEFT, settled ? AI_STYLE_DIM : state_tag(state),
	            state == AI_THREAD_STATE_WAITING ? "needs you" : ai_thread_state_to_string(state));
	ai_tui_cell(self, AI_TUI_CELL_FLEX, ai_thread_get_unread(thread) ? AI_STYLE_STRONG : AI_STYLE_DEFAULT,
	            title != NULL && *title != '\0' ? title : "(no title)");
	ai_tui_cell(self, AI_TUI_CELL_DROP_3, AI_STYLE_DIM, when);
	/* somebody else's words have reached it, so what it wants deserves a second look */
	ai_tui_cell(self, AI_TUI_CELL_DROP_3, AI_STYLE_STATUS, outside ? "outside text" : "");
	ai_tui_cellf(self, AI_TUI_CELL_DROP_2, AI_STYLE_STATUS, "%s%s", holder_of(record) != NULL ? "in " : "",
	             holder_of(record) != NULL ? holder_of(record) : "");
	ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_TOOL_TARGET, where);
	ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, provider);
	if (open)
	{
		ai_tui_details(self);
		build_thread(self, record);
		ai_tui_details_end(self);
		self->base.table = table;
	}
}

static guint
part_of(AiThreadRecord *record)
{
	AiThreadState state = ai_thread_record_get_state(record);

	return state == AI_THREAD_STATE_WAITING ? 0 : state == AI_THREAD_STATE_WORKING || state == AI_THREAD_STATE_QUEUED ? 1 : 2;
}

static void
threads_build(gpointer page)
{
	static const gchar *const titles[] = { "Need you", "Working", "The rest" };
	ThreadsPage *self = page;
	guint i, part, hidden = 0;

	if (self->threads == NULL)
		return;
	for (part = 0; part < G_N_ELEMENTS(titles); part++)
	{
		guint n = 0;

		for (i = 0; i < self->threads->len; i++)
		{
			AiThreadRecord *record = g_ptr_array_index(self->threads, i);
			gboolean settled = FALSE;

			g_object_get(record, "settled", &settled, NULL);
			if (part_of(record) != part)
				continue;
			if (settled && !self->settled)
			{
				hidden++;
				continue;
			}
			if (n++ == 0)
				ai_tui_section(self, titles[part], TRUE, "%s", titles[part]);
			build_row(self, record);
		}
		if (n > 0)
			ai_tui_section_end(self);
	}
	if (self->threads->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "No threads.");
		ai_tui_note(self, AI_STYLE_DIM, "n starts one that works without this window. Schedules start them too.");
	}
	if (hidden > 0)
		ai_tui_note(self, AI_STYLE_DIM, "%u settled ones are hidden; Z shows them.", hidden);
	if (self->more)
		ai_tui_note(self, AI_STYLE_DIM, "Only the newest %u are listed.", MAX_THREADS);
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

/* The answer names its question: when the thread asks something else by
 * then, the library refuses and says what. */
static gpointer
send_answer(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)cancellable;
	if (!ai_thread_answer(NULL, job->text, job->object, g_get_real_time(), error))
		return NULL;
	return GINT_TO_POINTER(ai_thread_launch(NULL, job->text, NULL, error));
}

static void
on_answered(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Answering", "Answered", job, send_answer, NULL, reload);
}

static gboolean
is_held(gpointer page, AiThreadRecord *thread)
{
	if (holder_of(thread) == NULL)
		return FALSE;
	ai_tui_say(page, "%s has this thread open; go on there, or close it there first", holder_of(thread));
	return TRUE;
}

static void
do_answer(gpointer page)
{
	AiThreadRecord *thread = current(page);
	g_autoptr(AiInteraction) asked = NULL;

	if (thread == NULL || is_held(page, thread))
		return;
	if (ai_thread_record_get_state(thread) == AI_THREAD_STATE_WAITING)
		asked = ai_thread_record_dup_interaction(thread);
	if (asked == NULL)
		ai_tui_say(page, "It asks nothing; m tells it something");
	else
		ai_tui_answer(page, asked, ai_thread_record_get_id(thread), on_answered);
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

	if (thread == NULL || is_held(page, thread))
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

static void
threads_open(gpointer page, AiTuiRow *row)
{
	ThreadsPage *self = page;
	g_autofree gchar *key = g_strdup(row->key);

	ai_tui_set_open(page, key, !ai_tui_get_open(page, key, FALSE));
	if (ai_tui_get_open(page, key, FALSE))
		read_full(self, ai_thread_record_get_id(row->item));
}

/* TAB reads too, or an opened row would stay empty until the next look. */
static void
do_toggle(gpointer page)
{
	AiTuiRow *row = ai_tui_current(page);

	if (row == NULL)
		return;
	if (row->kind == ROW_THREAD)
		threads_open(page, row);
	else if (row->kind == 0)
	{
		g_autofree gchar *key = g_strdup(row->key);

		ai_tui_set_open(page, key, !ai_tui_get_open(page, key, TRUE));
	}
}

static const AiTuiCommand COMMANDS[] = {
	{ "TAB", "read it", do_toggle },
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
	sizeof(ThreadsPage), COMMANDS, threads_start, threads_load, threads_build, threads_open, threads_clear, NULL, threads_load, 5
};

AI_TUI_DEFINE_PAGE(ai_tui_page_threads, "threads", "Threads", "threads", KIND,
                   "TAB read  n new  a answer  m tell  K stop  z settle  D remove  ? keys")
