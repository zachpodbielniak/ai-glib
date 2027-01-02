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
#include "core/ai-config.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "model/ai-attachment.h"
#include "vcs/ai-vcs-private.h"
#include "vcs/ai-worktrees.h"

#define INBOX_MAX      200
#define TEXT_MAX       (512 * 1024)
/* How long a message may lie unread before nobody is coming for it. */
#define PICKUP_MS      15000
/* Long enough to outlast somebody's ai_thread_is_running(). */
#define PROBE_MS       250
#define ATTACHMENTS_MAX 20
/* What the claim file says when the thread's own runner has it. */
#define RUNNER         "runner"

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

static gboolean
thread_exists(const gchar *store, const gchar *id, GError **error)
{
	g_autoptr(AiThreadRecord) record = ai_thread_record_load(store, id, error);

	return record != NULL;
}

static gint
take_claim(const gchar *store, const gchar *id, guint wait_ms, const gchar *who, GError **error)
{
	g_autofree gchar *path = NULL;
	gint              fd;

	if (!check_id(id, error))
		return -1;

	path = place(store, id, "claim.lock");
	fd = ai_automation_lock(path, wait_ms, error);

	if (fd >= 0 && who != NULL && (ftruncate(fd, 0) != 0 || write(fd, who, strlen(who)) < 0))
		g_debug("thread %s: cannot write who has it: %s", id, g_strerror(errno));

	return fd;
}

/* Who has the claim, when it is somebody other than a runner: a name to
 * show. Meaningful only while the claim is held. */
static gchar *
other_holder(const gchar *store, const gchar *id)
{
	g_autofree gchar *path = place(store, id, "claim.lock");
	g_autofree gchar *text = NULL;

	if (!g_file_test(path, G_FILE_TEST_EXISTS) || !ai_automation_read(path, &text, NULL) || text[0] == '\0' || g_str_equal(g_strchomp(text), RUNNER))
		return NULL;

	return ai_automation_clean_line(text, 60);
}

/**
 * ai_thread_dup_holder:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 *
 * The program that has the thread open and runs its turns itself, such as
 * `ai-gui`. See ai_thread_claim().
 *
 * Returns: (transfer full) (nullable): its name, or %NULL when there is
 *   none or it is the thread's own background process
 *
 * Since: 0.32.0
 */
gchar *
ai_thread_dup_holder(const gchar *store, const gchar *id)
{
	g_autofree gchar *holder = NULL;
	gint              fd;

	if (!ai_automation_id_is_valid(id) || (holder = other_holder(store, id)) == NULL)
		return NULL;

	/* The name stays in the file when its program is gone, and somebody
	 * who only asks holds the lock for a moment. */
	fd = take_claim(store, id, PROBE_MS, RUNNER, NULL);

	if (fd >= 0)
	{
		close(fd);
		return NULL;
	}

	return g_steal_pointer(&holder);
}

/* Copies of what is attached, where they are until the thread takes them. */
static gboolean
add_attachments(JsonBuilder *builder, const gchar *const *paths, const gchar *directory, GError **error)
{
	g_autoptr(AiAttachmentStore) files = ai_attachment_store_new(NULL);
	guint                        i;

	if (g_strv_length((gchar **)paths) > ATTACHMENTS_MAX)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A message takes at most %d files.", ATTACHMENTS_MAX);
		return FALSE;
	}

	json_builder_set_member_name(builder, "attachments");
	json_builder_begin_array(builder);

	for (i = 0; paths[i] != NULL; i++)
	{
		g_autoptr(AiAttachment) attachment = ai_attachment_load(paths[i], error);
		g_autofree gchar       *kept = attachment != NULL
			? ai_attachment_store_save(files, attachment, directory, error) : NULL;

		if (kept == NULL)
			return FALSE;

		json_builder_add_string_value(builder, kept);
	}

	json_builder_end_array(builder);
	return TRUE;
}

/**
 * ai_thread_post_files:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @kind: what it is
 * @text: (nullable): the message, answer or setting
 * @files: (nullable) (array zero-terminated=1) (element-type filename):
 *   files that go with a message
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * ai_thread_post() with files. They are read and copied now, except those
 * in the thread's own directory, which the agent is to see as they are;
 * how each reaches the model is ai_attachment_choose()'s decision.
 *
 * Returns: %TRUE once it is stored
 *
 * Since: 0.32.0
 */
gboolean
ai_thread_post_files(
	const gchar         *store,
	const gchar         *id,
	AiThreadPost         kind,
	const gchar         *text,
	const gchar *const  *files,
	gint64               now_us,
	GError             **error
){
	static gint            counter = 0;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autofree gchar      *inbox = NULL;
	g_autofree gchar      *name = NULL;
	g_autofree gchar      *path = NULL;
	g_autofree gchar      *holder = NULL;
	gboolean               message = kind == AI_THREAD_POST_SEND || kind == AI_THREAD_POST_FRESH;

	if (!check_id(id, error))
		return FALSE;

	g_return_val_if_fail((guint)kind < G_N_ELEMENTS(post_values) - 1, FALSE);

	/* A bare "allow" would land on whatever is asked when it is read. */
	if (kind == AI_THREAD_POST_ANSWER)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "An answer has to name its question: answer the thread's request and use ai_thread_answer().");
		return FALSE;
	}

	if (!thread_exists(store, id, error))
		return FALSE;

	if (files != NULL && files[0] == NULL)
		files = NULL;

	if (files != NULL && !message)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Only a message can have files with it.");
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

	/* A window that runs the thread itself does not read the inbox. */
	holder = ai_thread_dup_holder(store, id);

	if (holder != NULL)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
		            "Thread %.8s is open in %s. Continue it there, or close it there first.", id, holder);
		return FALSE;
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	ai_automation_add_string(builder, "kind", post_values[kind].value_nick);
	ai_automation_add_string(builder, "text", text);

	if (files != NULL)
	{
		g_autoptr(AiThreadRecord) record = ai_thread_record_load(store, id, error);
		g_autofree gchar         *directory = NULL;

		if (record == NULL)
			return FALSE;

		g_object_get(record, "directory", &directory, NULL);

		if (!add_attachments(builder, files, directory, error))
			return FALSE;
	}

	json_builder_end_object(builder);

	/* Names sort into arrival order; the tail keeps two writers apart. */
	name = g_strdup_printf("%020" G_GINT64_FORMAT "-%06d-%08x", MAX(now_us, 0),
	                       g_atomic_int_add(&counter, 1) % 1000000, g_random_int());
	inbox = place(store, id, "inbox");
	path = g_build_filename(inbox, name, NULL);
	return ai_automation_write_builder(path, builder, error);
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
 * it within half a second; when none is, call ai_thread_launch() too. Any
 * thread in the store will do, also one a window made: it is continued
 * with its own history and provider session.
 *
 * Returns: %TRUE once it is stored; %G_IO_ERROR_BUSY when a window has the
 *   thread open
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
	return ai_thread_post_files(store, id, kind, text, NULL, now_us, error);
}

/**
 * ai_thread_answer:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @interaction: what ai_thread_record_dup_interaction() returned, answered
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Sends a person's answer to the thread. It names the question it is for
 * (#AiThreadRecord:question-id) and is taken for no other: when the thread
 * asks something else now, or nothing, this fails and says what; when that
 * changes before the thread reads it, the thread drops it. Call
 * ai_thread_launch() afterwards, as after any post.
 *
 * The answer to a secret is in a file only its owner can read, which is
 * deleted as soon as the thread has read it.
 *
 * Returns: %TRUE once it is stored
 *
 * Since: 0.32.0
 */
gboolean
ai_thread_answer(const gchar *store, const gchar *id, AiInteraction *interaction, gint64 now_us, GError **error)
{
	g_autofree gchar         *answer = NULL;
	g_autofree gchar         *name = NULL;
	g_autofree gchar         *inbox = NULL;
	g_autofree gchar         *path = NULL;
	g_autofree gchar         *open = NULL;
	g_autofree gchar         *asks = NULL;
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(JsonBuilder)    builder = json_builder_new();

	g_return_val_if_fail(AI_IS_INTERACTION(interaction), FALSE);

	if (!check_id(id, error) || (record = ai_thread_record_load(store, id, error)) == NULL)
		return FALSE;

	answer = ai_thread_answer_dup_json(interaction);

	if (answer == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "It was not answered.");
		return FALSE;
	}

	g_object_get(record, "question-id", &open, "waiting-text", &asks, NULL);

	if (open == NULL || g_strcmp0(open, ai_thread_answer_get_question(interaction)) != 0)
	{
		if (open == NULL)
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Thread %.8s is not waiting for an answer any more.", id);
		else
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "That was for another question. Thread %.8s now asks: %s (question %s)", id, asks, open);

		return FALSE;
	}

	json_builder_begin_object(builder);
	ai_automation_add_string(builder, "kind", post_values[AI_THREAD_POST_ANSWER].value_nick);
	ai_automation_add_string(builder, "text", answer);
	json_builder_end_object(builder);
	name = g_strdup_printf("%020" G_GINT64_FORMAT "-answer-%08x", MAX(now_us, 0), g_random_int());
	inbox = place(store, id, "inbox");
	path = g_build_filename(inbox, name, NULL);
	return ai_automation_write_builder(path, builder, error);
}

void
ai_thread_item_free(AiThreadItem *item)
{
	g_free(item->name);
	g_free(item->text);
	g_free(item->problem);
	g_list_free_full(item->files, g_object_unref);
	g_free(item);
}

static void
read_files(AiThreadItem *item, JsonObject *object)
{
	g_auto(GStrv) paths = ai_automation_dup_strv(object, "attachments", ATTACHMENTS_MAX);
	guint         i;

	for (i = 0; item->problem == NULL && paths[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		AiAttachment     *file = ai_attachment_load(paths[i], &error);

		if (file != NULL)
			item->files = g_list_append(item->files, file);
		else
			item->problem = g_strdup(error->message);
	}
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
			read_files(item, object);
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
 * Takes the lock that says this process runs the thread's turns. A window
 * that has a thread open holds it, so that `ai thread send` and a schedule
 * do not run a turn in the same provider session underneath it; they name
 * the program (g_get_prgname()) instead. Close the descriptor to release
 * it; a process that dies releases it too.
 *
 * Returns: a descriptor, or -1 (%G_IO_ERROR_BUSY when another has it)
 */
gint
ai_thread_claim(const gchar *store, const gchar *id, guint wait_ms, GError **error)
{
	return take_claim(store, id, wait_ms, g_get_prgname() != NULL ? g_get_prgname() : "another program", error);
}

gint
ai_thread_claim_to_run(const gchar *store, const gchar *id, guint wait_ms, GError **error)
{
	return take_claim(store, id, wait_ms, RUNNER, error);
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
	fd = take_claim(store, id, 20, NULL, NULL);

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
 * ai_thread_start_files:
 * @record: a new record
 * @store: (nullable): the store, or %NULL for the default
 * @prompt: the first message
 * @files: (nullable) (array zero-terminated=1) (element-type filename):
 *   files that go with it
 * @program: (nullable): see ai_thread_launch()
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Saves @record, posts @prompt and launches it. On failure the record is
 * removed again, and a worktree made for it with it.
 *
 * Returns: %TRUE once it is started
 *
 * Since: 0.32.0
 */
gboolean
ai_thread_start_files(
	AiThreadRecord      *record,
	const gchar         *store,
	const gchar         *prompt,
	const gchar *const  *files,
	const gchar         *program,
	gint64               now_us,
	GError             **error
){
	const gchar      *id;
	g_autofree gchar *title = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(record), FALSE);
	id = ai_thread_record_get_id(record);
	g_object_get(record, "title", &title, NULL);

	if (title == NULL && prompt != NULL)
	{
		g_autofree gchar *line = ai_automation_clean_line(prompt, 60);

		/* A better one may replace it: nobody chose this. */
		ai_thread_set_title(ai_thread_record_get_thread(record), line, AI_THREAD_TITLE_PROMPT);
	}

	if (ai_thread_record_save(record, store, error) &&
	    ai_thread_post_files(store, id, AI_THREAD_POST_SEND, prompt, files, now_us, error) &&
	    ai_thread_launch(store, id, program, error))
		return TRUE;

	ai_thread_remove(store, id, NULL, NULL);
	return FALSE;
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
 * ai_thread_start_files() without files.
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
	return ai_thread_start_files(record, store, prompt, NULL, program, now_us, error);
}

/* A worktree whose thread is settled may be cleaned up by that rule. */
static void
mark_worktree(AiThreadRecord *record, gboolean settled)
{
	g_autofree gchar       *worktree = NULL;
	g_autoptr(AiWorktrees)  trees = NULL;
	g_autoptr(GError)       error = NULL;

	g_object_get(record, "worktree", &worktree, NULL);

	if (worktree == NULL || !g_file_test(worktree, G_FILE_TEST_IS_DIR))
		return;

	trees = ai_worktrees_new(worktree);

	if (!ai_worktrees_mark(trees, worktree, ai_thread_record_get_id(record), settled, NULL, &error))
		g_debug("thread %s: cannot mark its worktree: %s", ai_thread_record_get_id(record), error->message);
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

	if (g_str_equal(name, "settled"))
		mark_worktree(record, g_strcmp0(value, "true") == 0);

	fd = ai_thread_claim_to_run(store, id, PROBE_MS, &busy);

	if (fd < 0)
	{
		g_autofree gchar *setting = NULL;

		if (!g_error_matches(busy, G_IO_ERROR, G_IO_ERROR_BUSY))
		{
			g_propagate_error(error, g_steal_pointer(&busy));
			return FALSE;
		}

		/* What does not decide how a turn runs merges, whoever has it. */
		if (g_str_equal(name, "title") || g_str_equal(name, "settled"))
			return ai_thread_record_save(record, store, error);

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
	gint64                    resume_us;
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

	g_object_get(record, "updated-us", &updated_us, "resume-us", &resume_us, NULL);

	/* It was waiting for a usage limit, and its process is gone. The
	 * decision is still on disk: whoever starts it again keeps to it. */
	if (ai_thread_record_get_state(record) == AI_THREAD_STATE_QUEUED && resume_us > 0)
	{
		ai_thread_record_set_state(record, AI_THREAD_STATE_FAILED,
		                           "its process ended while it waited for a usage limit; `ai schedule run` or a message starts "
		                           "it again", now_us);
		g_object_set(record, "resume-us", resume_us, NULL);
		return g_steal_pointer(&record);
	}

	/* Saved and about to be posted to, by ai_thread_start(). */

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
gboolean
ai_thread_items_move(GList *items, AiThreadRecord *record)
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
		moves = record != NULL && ai_thread_items_move(items, record);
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

static AiWorktrees *
open_worktrees(const gchar *directory)
{
	g_autoptr(AiConfig) config = ai_config_new();
	g_autofree gchar   *location = ai_config_dup_worktree_location(config);

	return g_object_new(AI_TYPE_WORKTREES, "directory", directory, "root", location,
	                    "branch-prefix", ai_config_get_worktree_branch_prefix(config), NULL);
}

/**
 * ai_thread_create_worktree:
 * @record: a record whose directory is inside a git repository
 * @error: (nullable): return location for a #GError
 *
 * Gives the thread a worktree of its own (#AiWorktrees) on a new branch
 * from the current commit, and moves the record's directory to the same
 * place inside it. Uncommitted changes stay where they are. Where it goes
 * and how the branch is named are `worktrees.location` and
 * `worktrees.branch-prefix` in the configuration.
 *
 * Returns: %FALSE when there is no repository or git refuses
 */
gboolean
ai_thread_create_worktree(AiThreadRecord *record, GError **error)
{
	g_autoptr(AiWorktrees)       trees = NULL;
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autoptr(AiWorktree)        made = NULL;
	g_autofree gchar            *directory = NULL;
	g_autofree gchar            *prefix = NULL;
	g_autofree gchar            *inside = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(record), FALSE);
	g_object_get(record, "directory", &directory, NULL);
	trees = open_worktrees(directory);
	g_object_set(options, "session", ai_thread_record_get_id(record), NULL);
	made = ai_worktrees_create(trees, options, NULL, error);

	if (made == NULL)
		return FALSE;

	prefix = ai_vcs_git_line(directory, NULL, NULL, "rev-parse", "--show-prefix", NULL);
	inside = g_build_filename(ai_worktree_get_path(made), prefix != NULL ? prefix : "", NULL);

	/* A directory nobody has committed does not exist over there. */
	if (!g_file_test(inside, G_FILE_TEST_IS_DIR))
	{
		g_free(inside);
		inside = g_strdup(ai_worktree_get_path(made));
	}

	g_object_set(record, "directory", inside, "worktree", ai_worktree_get_path(made),
	             "branch", ai_worktree_get_branch(made), NULL);
	return TRUE;
}

/**
 * ai_thread_remove:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @out_notice: (out) (optional) (transfer full) (nullable): what was kept
 * @error: (nullable): return location for a #GError
 *
 * Moves an idle thread to the store's trash, from where
 * ai_thread_store_restore() brings it back. A worktree made for it goes
 * too when nothing would be lost with it; otherwise it is kept and
 * @out_notice says where it is and why.
 *
 * Returns: %FALSE when it is running
 */
gboolean
ai_thread_remove(const gchar *store, const gchar *id, gchar **out_notice, GError **error)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GError)         local = NULL;
	g_autofree gchar         *worktree = NULL;
	gint                      fd;
	gboolean                  ok;

	if (out_notice != NULL)
		*out_notice = NULL;

	/* Asking for the claim would make the directory of one that is not. */
	if (!check_id(id, error) || !thread_exists(store, id, error))
		return FALSE;

	fd = take_claim(store, id, PROBE_MS, NULL, &local);

	if (fd < 0)
	{
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_BUSY))
		{
			g_autofree gchar *holder = other_holder(store, id);

			if (holder != NULL)
				g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Thread %.8s is open in %s.", id, holder);
			else
				g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Thread %.8s is running. Stop it first.", id);
		}
		else
			g_propagate_error(error, g_steal_pointer(&local));

		return FALSE;
	}

	record = ai_thread_record_load(store, id, NULL);

	if (record != NULL)
		g_object_get(record, "worktree", &worktree, NULL);

	if (worktree != NULL && g_file_test(worktree, G_FILE_TEST_IS_DIR))
	{
		g_autoptr(AiWorktrees)     trees = open_worktrees(worktree);
		g_autoptr(AiWorktreeCheck) check = ai_worktrees_remove(trees, worktree, FALSE, NULL, &local);

		if (out_notice != NULL && (check == NULL || !ai_worktree_check_get_was_removed(check)))
			*out_notice = g_strdup_printf("Its worktree is kept: %s (%s)", worktree, check == NULL ? local->message
			                              : ai_worktree_check_get_reason(check));
	}

	ok = ai_thread_record_delete(store, id, error);
	close(fd);
	return ok;
}
