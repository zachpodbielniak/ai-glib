/*
 * ai-thread.c - Headless threads: starting, sending, answering, waiting
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A headless thread is a record, an inbox and, while it has something to
 * do, one process that holds its claim (AiThreadRunner). Everything here
 * is the other side: programs that want something from a thread. They
 * never write the record of a running one; they put a file in the inbox.
 *
 * All of it reads or writes files and some of it waits, so in a program
 * with a main loop every function here belongs on a worker.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-thread-private.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-subprocess-util.h"

#define INBOX_MAX      200
#define TEXT_MAX       (512 * 1024)
/* How long a message may lie unread before nobody is coming for it. */
#define PICKUP_MS      15000
/* Long enough to outlast somebody's ai_thread_is_running(). */
#define PROBE_MS       250
#define GIT_TIMEOUT_MS 60000

static const GEnumValue post_values[] = {
	{ AI_THREAD_POST_SEND, "AI_THREAD_POST_SEND", "send" },
	{ AI_THREAD_POST_FRESH, "AI_THREAD_POST_FRESH", "fresh" },
	{ AI_THREAD_POST_STEER, "AI_THREAD_POST_STEER", "steer" },
	{ AI_THREAD_POST_ANSWER, "AI_THREAD_POST_ANSWER", "answer" },
	{ AI_THREAD_POST_STOP, "AI_THREAD_POST_STOP", "stop" },
	{ AI_THREAD_POST_CONFIGURE, "AI_THREAD_POST_CONFIGURE", "configure" },
	{ 0, NULL, NULL }
};

GType
ai_thread_post_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
		g_once_init_leave(&type, g_enum_register_static("AiThreadPost", post_values));

	return (GType)type;
}

static gchar *
place(const gchar *store, const gchar *id, const gchar *name)
{
	g_autofree gchar *fallback = store == NULL ? ai_thread_record_default_store() : NULL;

	return g_build_filename(store != NULL ? store : fallback, id, name, NULL);
}

static gboolean
check_id(const gchar *id, GError **error)
{
	if (ai_automation_id_is_valid(id))
		return TRUE;

	g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A thread id must be a plain identifier.");
	return FALSE;
}

/**
 * ai_thread_find_program:
 * @error: (nullable): return location for a #GError
 *
 * The `ai` program that runs a thread: this process when it is `ai`, the
 * `ai` installed beside it (so a build tree's ai-tui uses that tree's
 * `ai`), or the one on `PATH`.
 *
 * Returns: (transfer full) (nullable): its path
 */
gchar *
ai_thread_find_program(GError **error)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	gchar            *found;

	if (self != NULL)
	{
		g_autofree gchar *parent = g_path_get_dirname(self);
		g_autofree gchar *beside = g_build_filename(parent, "ai", NULL);

		if (g_file_test(beside, G_FILE_TEST_IS_EXECUTABLE) && !g_file_test(beside, G_FILE_TEST_IS_DIR))
			return g_steal_pointer(&beside);
	}

	found = g_find_program_in_path("ai");

	if (found == NULL)
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND,
		                    "The `ai` program that runs headless threads was not found on PATH.");

	return found;
}

/**
 * ai_thread_post:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @kind: what it is
 * @text: (nullable): the message, answer or setting
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Puts something in a thread's inbox. The process running the thread sees
 * it within half a second; when none is, call ai_thread_launch() too.
 *
 * Returns: %TRUE once it is stored
 */
gboolean
ai_thread_post(
	const gchar   *store,
	const gchar   *id,
	AiThreadPost   kind,
	const gchar   *text,
	gint64         now_us,
	GError       **error
){
	static gint            counter = 0;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autofree gchar      *record = NULL;
	g_autofree gchar      *inbox = NULL;
	g_autofree gchar      *name = NULL;
	g_autofree gchar      *path = NULL;

	if (!check_id(id, error))
		return FALSE;

	g_return_val_if_fail((guint)kind < G_N_ELEMENTS(post_values) - 1, FALSE);
	record = place(store, id, "record.json");

	if (!g_file_test(record, G_FILE_TEST_EXISTS))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "No thread '%s'.", id);
		return FALSE;
	}

	if (kind != AI_THREAD_POST_STOP && (text == NULL || text[0] == '\0'))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "There is nothing to send.");
		return FALSE;
	}

	if (text != NULL && (strlen(text) > TEXT_MAX || !g_utf8_validate(text, -1, NULL)))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "A message must be UTF-8 text of at most 512 KiB.");
		return FALSE;
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	ai_automation_add_string(builder, "kind", post_values[kind].value_nick);
	ai_automation_add_string(builder, "text", text);
	json_builder_end_object(builder);

	/* Names sort into arrival order; the tail keeps two writers apart. */
	name = g_strdup_printf("%020" G_GINT64_FORMAT "-%06d-%08x", MAX(now_us, 0),
	                       g_atomic_int_add(&counter, 1) % 1000000, g_random_int());
	inbox = place(store, id, "inbox");
	path = g_build_filename(inbox, name, NULL);
	return ai_automation_write_builder(path, builder, error);
}

void
ai_thread_item_free(AiThreadItem *item)
{
	g_free(item->name);
	g_free(item->text);
	g_free(item);
}

/*
 * What has arrived that is not in @seen, oldest first. A file that is not
 * an item is removed: it would otherwise keep the thread alive for ever.
 */
GList *
ai_thread_read_inbox(const gchar *store, const gchar *id, GHashTable *seen)
{
	g_autofree gchar *inbox = place(store, id, "inbox");
	g_autoptr(GDir)   dir = g_dir_open(inbox, 0, NULL);
	GList            *names = NULL;
	GList            *items = NULL;
	GList            *l;
	const gchar      *entry;

	while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL)
	{
		/* g_file_set_contents() writes NAME.XXXXXX first, then renames. */
		if (strchr(entry, '.') == NULL && (seen == NULL || !g_hash_table_contains(seen, entry)))
			names = g_list_prepend(names, g_strdup(entry));
	}

	names = g_list_sort(names, (GCompareFunc)g_strcmp0);

	for (l = names; l != NULL && g_list_length(items) < INBOX_MAX; l = l->next)
	{
		g_autofree gchar     *path = g_build_filename(inbox, l->data, NULL);
		g_autoptr(JsonParser) parser = ai_automation_read_json(path, NULL);
		JsonObject           *object = parser != NULL ? ai_json_root_object(parser) : NULL;
		const gchar          *kind = ai_json_get_string(object, "kind", "");
		AiThreadItem         *item = NULL;
		guint                 i;

		for (i = 0; post_values[i].value_nick != NULL; i++)
		{
			if (!g_str_equal(post_values[i].value_nick, kind))
				continue;

			item = g_new0(AiThreadItem, 1);
			item->name = g_strdup(l->data);
			item->kind = (AiThreadPost)post_values[i].value;
			item->text = g_strdup(ai_json_get_string(object, "text", ""));
			items = g_list_append(items, item);
		}

		if (item == NULL)
		{
			g_debug("thread %s: dropping unreadable inbox file %s", id, (gchar *)l->data);
			g_unlink(path);
		}
	}

	g_list_free_full(names, g_free);
	return items;
}

void
ai_thread_drop_item(const gchar *store, const gchar *id, const gchar *name)
{
	g_autofree gchar *inbox = place(store, id, "inbox");
	g_autofree gchar *path = g_build_filename(inbox, name, NULL);

	g_unlink(path);
}

static gboolean
inbox_is_empty(const gchar *store, const gchar *id)
{
	g_autofree gchar *inbox = place(store, id, "inbox");
	g_autoptr(GDir)   dir = g_dir_open(inbox, 0, NULL);
	const gchar      *entry;

	while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL)
	{
		if (strchr(entry, '.') == NULL)
			return FALSE;
	}

	return TRUE;
}

/**
 * ai_thread_claim:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @wait_ms: how long to wait for another holder
 * @error: (nullable): return location for a #GError
 *
 * Takes the lock that says this process runs the thread and may write its
 * record. Close the descriptor to release it; a process that dies
 * releases it too.
 *
 * Returns: a descriptor, or -1 (%G_IO_ERROR_BUSY when another has it)
 */
gint
ai_thread_claim(const gchar *store, const gchar *id, guint wait_ms, GError **error)
{
	g_autofree gchar *path = NULL;

	if (!check_id(id, error))
		return -1;

	path = place(store, id, "claim.lock");
	return ai_automation_lock(path, wait_ms, error);
}

/**
 * ai_thread_is_running:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 *
 * Returns: whether a process holds the thread's claim
 */
gboolean
ai_thread_is_running(const gchar *store, const gchar *id)
{
	g_autofree gchar *path = NULL;
	gint              fd;

	/* Asking must not create the directory of a thread that is gone. */
	if (!ai_automation_id_is_valid(id))
		return FALSE;

	path = place(store, id, "claim.lock");

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return FALSE;

	/* Another program asking the same question holds it for a moment. */
	fd = ai_thread_claim(store, id, 20, NULL);

	if (fd < 0)
		return TRUE;

	close(fd);
	return FALSE;
}

/* Runs between fork and exec: async-signal-safe calls only. */
static void
detach_child(gpointer data)
{
	const gchar *log = data;
	gint         null = open("/dev/null", O_RDWR);
	gint         out = open(log, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);

	setsid();
	dup2(null, STDIN_FILENO);
	dup2(out >= 0 ? out : null, STDOUT_FILENO);
	dup2(out >= 0 ? out : null, STDERR_FILENO);

	if (null > STDERR_FILENO)
		close(null);

	if (out > STDERR_FILENO)
		close(out);
}

/**
 * ai_thread_launch:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @program: (nullable): the `ai` program, or %NULL for
 *   ai_thread_find_program()
 * @error: (nullable): return location for a #GError
 *
 * Starts the process that works through the thread's inbox, in a session
 * of its own with its output in the thread's `log`, so it outlives the
 * caller. Harmless when one is already running: the second finds the claim
 * taken, and the first takes what is in the inbox.
 *
 * Returns: %TRUE once it is started
 */
gboolean
ai_thread_launch(const gchar *store, const gchar *id, const gchar *program, GError **error)
{
	g_autofree gchar *fallback = store == NULL ? ai_thread_record_default_store() : NULL;
	g_autofree gchar *found = NULL;
	g_autofree gchar *log = NULL;
	gchar            *argv[7];

	if (!check_id(id, error))
		return FALSE;

	if (program == NULL)
	{
		found = ai_thread_find_program(error);

		if (found == NULL)
			return FALSE;

		program = found;
	}

	log = place(store, id, "log");
	argv[0] = (gchar *)program;
	argv[1] = (gchar *)"thread";
	argv[2] = (gchar *)"run-detached";
	argv[3] = (gchar *)id;
	argv[4] = (gchar *)"--store";
	argv[5] = store != NULL ? (gchar *)store : fallback;
	argv[6] = NULL;

	/* No DO_NOT_REAP_CHILD: GLib forks twice, so nobody has to wait. */
	return g_spawn_async(NULL, argv, NULL, G_SPAWN_DEFAULT, detach_child, log, NULL, error);
}

/**
 * ai_thread_start:
 * @record: a new record
 * @store: (nullable): the store, or %NULL for the default
 * @prompt: the first message
 * @program: (nullable): see ai_thread_launch()
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Saves @record, posts @prompt and launches it. On failure the record is
 * removed again, and a worktree made for it with it.
 *
 * Returns: %TRUE once it is started
 */
gboolean
ai_thread_start(
	AiThreadRecord  *record,
	const gchar     *store,
	const gchar     *prompt,
	const gchar     *program,
	gint64           now_us,
	GError         **error
){
	const gchar      *id;
	g_autofree gchar *title = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(record), FALSE);
	id = ai_thread_record_get_id(record);
	g_object_get(record, "title", &title, NULL);

	if (title == NULL && prompt != NULL)
	{
		g_autofree gchar *line = ai_automation_clean_line(prompt, 60);

		g_object_set(record, "title", line, NULL);
	}

	if (ai_thread_record_save(record, store, error) &&
	    ai_thread_post(store, id, AI_THREAD_POST_SEND, prompt, now_us, error) &&
	    ai_thread_launch(store, id, program, error))
		return TRUE;

	ai_thread_remove(store, id, NULL, NULL);
	return FALSE;
}

/**
 * ai_thread_configure:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @name: a setting of ai_thread_record_configure()
 * @value: (nullable): its value as text
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Changes one setting: at once when the thread is idle, and through its
 * inbox when it is running, from its next message on.
 *
 * Returns: %FALSE for a value the setting cannot take
 */
gboolean
ai_thread_configure(
	const gchar  *store,
	const gchar  *id,
	const gchar  *name,
	const gchar  *value,
	gint64        now_us,
	GError      **error
){
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GError)         busy = NULL;
	gint                      fd;
	gboolean                  ok;

	/* Checked against a copy first, so a running thread is never sent a
	 * value it can only ignore. */
	record = ai_thread_record_load(store, id, error);

	if (record == NULL || !ai_thread_record_configure(record, name, value, error))
		return FALSE;

	fd = ai_thread_claim(store, id, PROBE_MS, &busy);

	if (fd < 0)
	{
		g_autofree gchar *setting = NULL;

		if (!g_error_matches(busy, G_IO_ERROR, G_IO_ERROR_BUSY))
		{
			g_propagate_error(error, g_steal_pointer(&busy));
			return FALSE;
		}

		setting = g_strdup_printf("%s=%s", name, value != NULL ? value : "");
		return ai_thread_post(store, id, AI_THREAD_POST_CONFIGURE, setting, now_us, error);
	}

	/* Read again under the claim: its runner may just have finished. */
	g_clear_object(&record);
	record = ai_thread_record_load(store, id, error);
	ok = record != NULL && ai_thread_record_configure(record, name, value, error) &&
	     ai_thread_record_save(record, store, error);
	close(fd);
	return ok;
}

/**
 * ai_thread_peek:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * The record, corrected for what the file cannot know: a thread recorded
 * as working whose process is gone has failed, and one with unread
 * messages is queued. Nothing is written.
 *
 * Returns: (transfer full) (nullable): the record
 */
AiThreadRecord *
ai_thread_peek(const gchar *store, const gchar *id, gint64 now_us, GError **error)
{
	g_autoptr(AiThreadRecord) record = NULL;
	gboolean                  running;
	gboolean                  empty;
	gint64                    updated_us;
	guint                     attempt;

	if (!check_id(id, error))
		return NULL;

	/*
	 * The inbox, the claim, then the record: a runner saves the record
	 * before it drops a message and before it lets go of the claim, so
	 * what is read last is never older than what the first two said. A
	 * runner that starts in between shows up on a second look.
	 */
	for (attempt = 0; attempt < 3; attempt++)
	{
		AiThreadState state;

		g_clear_object(&record);
		empty = inbox_is_empty(store, id);
		running = ai_thread_is_running(store, id);
		record = ai_thread_record_load(store, id, error);

		if (record == NULL || running)
			return g_steal_pointer(&record);

		state = ai_thread_record_get_state(record);

		if (!empty)
		{
			if (state != AI_THREAD_STATE_WAITING)
				ai_thread_record_set_state(record, AI_THREAD_STATE_QUEUED, NULL, now_us);

			return g_steal_pointer(&record);
		}

		if (state != AI_THREAD_STATE_WORKING && state != AI_THREAD_STATE_QUEUED)
			return g_steal_pointer(&record);
	}

	/* Saved and about to be posted to, by ai_thread_start(). */
	g_object_get(record, "updated-us", &updated_us, NULL);

	if (ai_thread_record_get_state(record) == AI_THREAD_STATE_QUEUED &&
	    now_us - updated_us < (gint64)PICKUP_MS * 1000)
		return g_steal_pointer(&record);

	ai_thread_record_set_state(record, AI_THREAD_STATE_FAILED, "its process ended before it finished", now_us);
	return g_steal_pointer(&record);
}

/*
 * Whether something in @items will move the thread on by itself. Waiting
 * for an approval, a message does not: it is next, after the answer.
 */
static gboolean
items_move_it(GList *items, AiThreadRecord *record)
{
	g_autofree gchar *kind = NULL;
	GList            *l;

	if (ai_thread_record_get_state(record) != AI_THREAD_STATE_WAITING)
		return items != NULL;

	g_object_get(record, "waiting-kind", &kind, NULL);

	for (l = items; l != NULL; l = l->next)
	{
		AiThreadItem *item = l->data;

		if (item->kind == AI_THREAD_POST_ANSWER || item->kind == AI_THREAD_POST_STOP ||
		    (item->kind == AI_THREAD_POST_SEND && g_strcmp0(kind, "question") == 0))
			return TRUE;
	}

	return FALSE;
}

/**
 * ai_thread_wait:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @timeout_ms: how long to wait, or 0 for ever
 * @cancellable: (nullable): cancellation
 * @error: (nullable): return location for a #GError
 *
 * Waits until the thread has nothing left to do, or needs a person.
 *
 * Returns: (transfer full) (nullable): the record as it then stands;
 *   %AI_ERROR_TIMEOUT when it is still working
 */
AiThreadRecord *
ai_thread_wait(const gchar *store, const gchar *id, gint64 timeout_ms, GCancellable *cancellable, GError **error)
{
	gint64 started = g_get_monotonic_time();
	gint64 unread_since = 0;

	for (;;)
	{
		g_autoptr(AiThreadRecord) record = NULL;
		gint64                    now = g_get_monotonic_time();
		AiThreadState             state;
		GList                    *items;
		gboolean                  moves;

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
			return NULL;

		/* Before the record, for the reason ai_thread_peek() gives: an
		 * unread message or answer means this is not its last word. */
		items = check_id(id, NULL) ? ai_thread_read_inbox(store, id, NULL) : NULL;
		record = ai_thread_peek(store, id, g_get_real_time(), error);
		moves = record != NULL && items_move_it(items, record);
		g_list_free_full(items, (GDestroyNotify)ai_thread_item_free);

		if (record == NULL)
			return NULL;

		state = ai_thread_record_get_state(record);

		if (!moves && state != AI_THREAD_STATE_WORKING && state != AI_THREAD_STATE_QUEUED)
			return g_steal_pointer(&record);

		if (!moves || ai_thread_is_running(store, id))
			unread_since = 0;
		else if (unread_since == 0)
			unread_since = now;
		else if (now - unread_since > (gint64)PICKUP_MS * 1000)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
			            "No process picked up thread %s; see its log.", id);
			return NULL;
		}

		if (timeout_ms > 0 && now - started > timeout_ms * 1000)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_TIMEOUT, "Thread %.8s is still working.", id);
			return NULL;
		}

		g_usleep(100 * 1000);
	}
}

static gboolean
git(const gchar *directory, gchar **output, GError **error, const gchar *first, ...)
{
	g_autoptr(GPtrArray)   argv = g_ptr_array_new();
	g_autoptr(GSubprocess) child = NULL;
	g_autofree gchar      *out = NULL;
	g_autofree gchar      *err = NULL;
	const gchar           *word;
	va_list                args;

	g_ptr_array_add(argv, (gpointer)"git");
	g_ptr_array_add(argv, (gpointer)"-C");
	g_ptr_array_add(argv, (gpointer)directory);
	va_start(args, first);

	for (word = first; word != NULL; word = va_arg(args, const gchar *))
		g_ptr_array_add(argv, (gpointer)word);

	va_end(args);
	g_ptr_array_add(argv, NULL);
	child = g_subprocess_newv((const gchar *const *)argv->pdata,
	                          G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, error);

	if (child == NULL ||
	    !ai_subprocess_communicate_utf8_bounded(child, NULL, GIT_TIMEOUT_MS, NULL, &out, &err, error))
		return FALSE;

	if (!g_subprocess_get_successful(child))
	{
		g_autofree gchar *line = ai_automation_clean_line(err, 300);

		g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION, "git %s: %s", first, line);
		return FALSE;
	}

	if (output != NULL)
		*output = g_strstrip(g_steal_pointer(&out));

	return TRUE;
}

/**
 * ai_thread_create_worktree:
 * @record: a record whose directory is inside a git repository
 * @error: (nullable): return location for a #GError
 *
 * Gives the thread a worktree on a new branch `ai/SHORTID` from the
 * current commit, under `$XDG_DATA_HOME/ai-glib/worktrees`, and moves the
 * record's directory to the same place inside it. Uncommitted changes stay
 * where they are.
 *
 * Returns: %FALSE when there is no repository or git refuses
 */
gboolean
ai_thread_create_worktree(AiThreadRecord *record, GError **error)
{
	g_autofree gchar *directory = NULL;
	g_autofree gchar *top = NULL;
	g_autofree gchar *prefix = NULL;
	g_autofree gchar *project = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *branch = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *parent = NULL;
	g_autofree gchar *inside = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(record), FALSE);
	g_object_get(record, "directory", &directory, NULL);

	if (!git(directory, &top, error, "rev-parse", "--show-toplevel", NULL) ||
	    !git(directory, &prefix, error, "rev-parse", "--show-prefix", NULL))
		return FALSE;

	project = g_path_get_basename(top);
	name = g_strdup_printf("%s-%.8s", project, ai_thread_record_get_id(record));
	branch = g_strdup_printf("ai/%.8s", ai_thread_record_get_id(record));
	path = g_build_filename(g_get_user_data_dir(), "ai-glib", "worktrees", name, NULL);
	parent = g_path_get_dirname(path);

	if (g_mkdir_with_parents(parent, 0700) != 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno), "Cannot create %s: %s", parent,
		            g_strerror(errno));
		return FALSE;
	}

	if (!git(directory, NULL, error, "worktree", "add", "-b", branch, path, "HEAD", NULL))
		return FALSE;

	inside = prefix[0] != '\0' ? g_build_filename(path, prefix, NULL) : g_strdup(path);

	/* A directory nobody has committed does not exist over there. */
	if (!g_file_test(inside, G_FILE_TEST_IS_DIR))
	{
		g_free(inside);
		inside = g_strdup(path);
	}

	g_object_set(record, "directory", inside, "worktree", path, "branch", branch, NULL);
	return TRUE;
}

/**
 * ai_thread_remove:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @out_notice: (out) (optional) (transfer full) (nullable): what was kept
 * @error: (nullable): return location for a #GError
 *
 * Deletes an idle thread. Its worktree goes too when git calls it clean;
 * one with changes is kept and named in @out_notice, and its branch is
 * always kept.
 *
 * Returns: %FALSE when it is running
 */
gboolean
ai_thread_remove(const gchar *store, const gchar *id, gchar **out_notice, GError **error)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GError)         local = NULL;
	g_autofree gchar         *worktree = NULL;
	g_autofree gchar         *branch = NULL;
	gint                      fd;
	gboolean                  ok;

	if (out_notice != NULL)
		*out_notice = NULL;

	fd = ai_thread_claim(store, id, PROBE_MS, &local);

	if (fd < 0)
	{
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_BUSY))
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "Thread %.8s is running. Stop it first.", id);
		else
			g_propagate_error(error, g_steal_pointer(&local));

		return FALSE;
	}

	record = ai_thread_record_load(store, id, NULL);

	if (record != NULL)
		g_object_get(record, "worktree", &worktree, "branch", &branch, NULL);

	if (worktree != NULL && g_file_test(worktree, G_FILE_TEST_IS_DIR))
	{
		/* Without --force git refuses while anything is uncommitted. */
		if (git(worktree, NULL, &local, "worktree", "remove", worktree, NULL))
		{
			if (out_notice != NULL)
				*out_notice = g_strdup_printf("Its branch %s is kept.", branch);
		}
		else if (out_notice != NULL)
			*out_notice = g_strdup_printf("Its worktree is kept, it has changes: %s", worktree);
	}

	ok = ai_thread_record_delete(store, id, error);
	close(fd);
	return ok;
}
