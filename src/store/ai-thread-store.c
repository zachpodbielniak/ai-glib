/*
 * ai-thread-store.c - Every conversation, in one place for every frontend
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One directory, and for each thread:
 *
 *   <id>.json     what it is: small, rewritten whole
 *   <id>.jsonl    what was said: a header line, then one line per message
 *                 or block, only ever added to
 *   <id>.files/   the images those two name
 *
 * The record and the conversation are apart so that a list of ten thousand
 * threads reads ten thousand small files, and so that one more turn does
 * not rewrite a long conversation.  A thread is found by either file: a
 * crash between the two writes of a new thread leaves a conversation that
 * is listed without its record rather than lost.
 *
 * Every write happens under one lock file for the directory.  Writes are
 * short, and one lock cannot be taken in two orders.
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include <glib/gstdio.h>

#include "store/ai-thread-store.h"
#include "store/ai-thread-private.h"
#include "store/ai-store-private.h"
#include "core/ai-config.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "vcs/ai-checkpoint-store-private.h"

#define RECORD_MAX     ((gsize)(16 * 1024 * 1024))
#define TRANSCRIPT_MAX ((gsize)(256 * 1024 * 1024))

/* A session file of ai-gui's, whose own bound this is. */
#define GUI_SESSION_MAX ((gsize)(32 * 1024 * 1024))

/* An image nobody names may belong to a save that is still going on. */
#define ORPHAN_AGE_US  ((gint64)24 * 3600 * G_USEC_PER_SEC)

#define TRASH ".trash"

struct _AiThreadStore
{
	GObject parent_instance;

	gchar        *directory;
	GFileMonitor *monitor;
};

/**
 * AiThreadStore:
 *
 * The directory the threads are in.
 */
G_DEFINE_FINAL_TYPE(AiThreadStore, ai_thread_store, G_TYPE_OBJECT)

enum { SIGNAL_THREAD_CHANGED, SIGNAL_THREAD_SPLIT, N_SIGNALS };
static guint signals[N_SIGNALS];

/* ================================================================
 * Paths
 * ================================================================ */

static gchar *
thread_path(const gchar *directory, const gchar *id, const gchar *suffix)
{
	g_autofree gchar *name = g_strconcat(id, suffix, NULL);

	return g_build_filename(directory, name, NULL);
}

static gint
lock_directory(const gchar *directory, gboolean exclusive,
               GCancellable *cancellable, GError **error)
{
	g_autofree gchar *path = g_build_filename(directory, ".lock", NULL);

	return ai_store_lock(path, exclusive, cancellable, error);
}

static gboolean
exists(const gchar *path)
{
	GStatBuf status;

	return g_lstat(path, &status) == 0;
}

/* ================================================================
 * The transcript file
 * ================================================================ */

static gchar *
make_header(const gchar *generation)
{
	return g_strdup_printf("{\"type\":\"header\",\"format\":\"ai-glib-thread\","
		"\"version\":%d,\"generation\":\"%s\"}\n", AI_THREAD_FORMAT_VERSION,
		generation);
}

/* The generation a transcript's first line names, or NULL. */
static gchar *
header_generation(const gchar *text, gsize length)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *end = memchr(text, '\n', length);
	JsonObject *header;

	if (end == NULL || end - text > 1024
	    || !json_parser_load_from_data(parser, text, (gssize)(end - text), NULL))
		return NULL;

	header = ai_json_root_object(parser);

	return g_strcmp0(ai_json_get_string(header, "type", NULL), "header") == 0
		? g_strdup(ai_json_get_string(header, "generation", NULL)) : NULL;
}

/* What is on disk now: FALSE when there is no transcript. */
static gboolean
transcript_state(const gchar *path, gchar **out_generation, goffset *out_size)
{
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autoptr(GFileInputStream) stream = NULL;
	gchar head[1025];
	gsize length = 0;
	GStatBuf status;

	*out_generation = NULL;
	*out_size = -1;

	if (g_lstat(path, &status) != 0 || !S_ISREG(status.st_mode))
		return FALSE;

	*out_size = status.st_size;
	stream = g_file_read(file, NULL, NULL);

	if (stream != NULL && g_input_stream_read_all(G_INPUT_STREAM(stream), head,
	                                              sizeof head - 1, &length,
	                                              NULL, NULL))
		*out_generation = header_generation(head, length);

	return TRUE;
}

static GString *
join_lines(GPtrArray *lines)
{
	GString *text = g_string_new(NULL);
	guint i;

	for (i = 0; i < lines->len; i++)
	{
		const gchar *line = g_ptr_array_index(lines, i);

		g_string_append_len(text, line,
			(gssize)g_ref_string_length((gchar *)line));
		g_string_append_c(text, '\n');
	}

	return text;
}

/* ================================================================
 * Writing one thread, on a worker
 * ================================================================ */

/* The images the record and its new lines name, each written once. */
static gboolean
write_images(const gchar *directory, const gchar *id, GHashTable *files,
             GError **error)
{
	g_autofree gchar *folder = NULL;
	GHashTableIter iter;
	gpointer name;
	gpointer bytes;
	gsize total = 0;

	if (g_hash_table_size(files) == 0)
		return TRUE;

	folder = thread_path(directory, id, ".files");

	if (!ai_store_make_directory(folder, error))
		return FALSE;

	g_hash_table_iter_init(&iter, files);

	while (g_hash_table_iter_next(&iter, &name, &bytes))
	{
		g_autofree gchar *path = g_build_filename(folder, name, NULL);

		total += g_bytes_get_size(bytes);

		if (total > AI_STORE_MAX_IMAGES)
		{
			g_debug("store: thread %s has more images than are kept", id);
			break;
		}

		/* A name is made once for one picture, so a file that is there is
		 * that picture. */
		if (!exists(path)
		    && !ai_store_write_file(path, g_bytes_get_data(bytes, NULL),
		                            (gssize)g_bytes_get_size(bytes), error))
			return FALSE;
	}

	return TRUE;
}

/* Members that say nothing about the thread itself. */
static gboolean
same_but_revision(JsonNode *a, JsonNode *b)
{
	g_autoptr(JsonNode) left = ai_store_json_dup(a);
	g_autoptr(JsonNode) right = ai_store_json_dup(b);

	json_object_remove_member(json_node_get_object(left), "revision");
	json_object_remove_member(json_node_get_object(right), "revision");
	return json_node_equal(left, right);
}

/*
 * An import may be written over while nobody has touched it since: then it
 * is still only a copy of the other program's file, and that file is newer.
 */
static gboolean
may_import_over(JsonObject *theirs, JsonObject *ours)
{
	JsonObject *import = ai_json_get_object(theirs, "import");
	const gchar *revision = ai_json_get_string(import, "revision", NULL);

	return revision != NULL
		&& g_strcmp0(revision, ai_json_get_string(theirs, "revision", NULL)) == 0
		&& ai_json_get_int(import, "updated", 0)
			< ai_json_get_int(ai_json_get_object(ours, "import"), "updated", 0);
}

/*
 * The record on disk, or NULL when there is none.  One that cannot be read
 * is set aside under another name: it is replaced by what we hold, and
 * whoever wants the remains can still find them.
 */
static gboolean
read_theirs(const gchar *path, JsonNode **out_theirs, GError **error)
{
	g_autoptr(GError) local = NULL;

	*out_theirs = NULL;

	if (!exists(path))
		return TRUE;

	*out_theirs = ai_store_read_json(path, RECORD_MAX, &local);

	if (*out_theirs != NULL)
	{
		if (ai_json_get_int(json_node_get_object(*out_theirs), "version", 1)
		    > AI_THREAD_FORMAT_VERSION)
		{
			g_clear_pointer(out_theirs, json_node_unref);
			g_set_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
			            "%s was written by a newer version of ai-glib", path);
			return FALSE;
		}

		return TRUE;
	}

	{
		g_autofree gchar *aside = g_strconcat(path, ".damaged", NULL);

		g_debug("store: setting aside %s: %s", path, local->message);

		if (g_rename(path, aside) != 0)
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return FALSE;
		}
	}

	return TRUE;
}

static gboolean
write_locked(const gchar *directory, AiThreadJob *job, GError **error)
{
	g_autofree gchar *record_path = thread_path(directory, job->id, ".json");
	g_autofree gchar *lines_path = thread_path(directory, job->id, ".jsonl");
	g_autoptr(JsonNode) theirs = NULL;
	g_autoptr(JsonNode) merged = NULL;
	g_autoptr(JsonNode) split = NULL;
	g_autofree gchar *generation = NULL;
	goffset size;
	gboolean had_lines;

	if (!read_theirs(record_path, &theirs, error))
		return FALSE;

	had_lines = transcript_state(lines_path, &generation, &size);

	if (job->only_if_new)
	{
		g_autofree gchar *trash = g_build_filename(directory, TRASH, NULL);
		g_autofree gchar *removed = thread_path(trash, job->id, ".removed");

		if (exists(removed)
		    || (theirs == NULL && had_lines)
		    || (theirs != NULL
		        && !may_import_over(json_node_get_object(theirs),
		                            json_node_get_object(job->data))))
		{
			job->skipped = TRUE;
			return TRUE;
		}

		g_clear_pointer(&theirs, json_node_unref);
		g_clear_pointer(&generation, g_free);
		had_lines = had_lines && g_unlink(lines_path) != 0;
		size = -1;
	}
	else if (theirs == NULL && !had_lines && job->base != NULL)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "thread %s has been removed", job->id);
		return FALSE;
	}

	/*
	 * Taking back part of a conversation somebody else has since added to:
	 * neither side can be written over the other, so ours becomes a thread
	 * of its own beside theirs.
	 */
	if (job->rewrite && had_lines
	    && (g_strcmp0(generation, job->generation) != 0 || size != job->size))
	{
		/* A copy: the owner compares against job->data afterwards. */
		JsonObject *object = json_node_get_object(
			split = ai_store_json_dup(job->data));
		const gchar *title = ai_json_get_string(object, "title", "Conversation");
		g_autofree gchar *split_title = g_strdup_printf("%s (separate copy)",
		                                                title);

		job->new_id = g_uuid_string_random();
		json_object_set_string_member(object, "title", split_title);
		json_object_set_string_member(object, "id", job->new_id);
		json_object_set_string_member(object, "parent", job->id);
		g_clear_pointer(&theirs, json_node_unref);
		g_free(record_path);
		g_free(lines_path);
		record_path = thread_path(directory, job->new_id, ".json");
		lines_path = thread_path(directory, job->new_id, ".jsonl");
	}

	if (!write_images(directory, job->new_id != NULL ? job->new_id : job->id,
	                  job->files, error))
		return FALSE;

	if (job->rewrite)
	{
		g_autofree gchar *token = g_uuid_string_random();
		g_autofree gchar *header = make_header(token);
		g_autoptr(GString) text = join_lines(job->lines);

		g_string_prepend(text, header);

		if (!ai_store_write_file(lines_path, text->str, (gssize)text->len, error))
			return FALSE;

		g_free(job->generation);
		job->generation = g_steal_pointer(&token);
		job->size = (goffset)text->len;
		job->lines_done = TRUE;
	}
	else if (job->lines->len > 0)
	{
		g_autofree gchar *token = g_uuid_string_random();
		g_autofree gchar *header = make_header(token);
		g_autoptr(GString) text = join_lines(job->lines);
		gboolean known = !had_lines
			|| (size == job->size
			    && g_strcmp0(generation, job->generation) == 0);
		goffset now = -1;

		if (!ai_store_append_file(lines_path, header, text->str, text->len,
		                          &now, error))
			return FALSE;

		if (!had_lines || size == 0)
		{
			g_free(job->generation);
			job->generation = g_steal_pointer(&token);
		}

		/* Somebody else's lines are in there too: remember that what is
		 * held here is not what is there. */
		job->size = known ? now : -1;
		job->lines_done = TRUE;
	}

	merged = theirs != NULL
		? ai_store_json_merge(job->base, job->data, theirs)
		: ai_store_json_dup(split != NULL ? split : job->data);

	if (theirs == NULL || !same_but_revision(merged, theirs))
	{
		JsonObject *object = json_node_get_object(merged);
		g_autofree gchar *revision = g_uuid_string_random();
		g_autofree gchar *text = NULL;

		if (job->only_if_new)
			ai_store_json_set_string(ai_json_get_object(object, "import"),
			                         "revision", revision);

		json_object_set_int_member(object, "version", AI_THREAD_FORMAT_VERSION);
		json_object_set_string_member(object, "revision", revision);
		text = ai_store_json_text(merged, TRUE);

		if (!ai_store_write_file(record_path, text, -1, error))
			return FALSE;
	}

	job->merged = g_steal_pointer(&merged);
	return TRUE;
}

static void
run_job(const gchar *directory, AiThreadJob *job, GCancellable *cancellable)
{
	gint fd = -1;

	if (ai_store_make_directory(directory, &job->error))
		fd = lock_directory(directory, TRUE, cancellable, &job->error);

	if (fd >= 0)
	{
		write_locked(directory, job, &job->error);
		ai_store_unlock(fd);
	}

	g_mutex_lock(&job->lock);
	job->done = TRUE;
	g_cond_broadcast(&job->finished);
	g_mutex_unlock(&job->lock);
}

/* ================================================================
 * Reading
 * ================================================================ */

/* A record for a thread whose own cannot be read. */
static JsonNode *
recovered_record(const gchar *id, const gchar *path)
{
	JsonObject *object = json_object_new();
	JsonNode *node = json_node_new(JSON_NODE_OBJECT);
	GStatBuf status;
	gint64 when = g_lstat(path, &status) == 0
		? (gint64)status.st_mtime * G_USEC_PER_SEC : 0;

	json_object_set_int_member(object, "version", AI_THREAD_FORMAT_VERSION);
	json_object_set_string_member(object, "id", id);
	json_object_set_int_member(object, "created", when);
	json_object_set_int_member(object, "updated", when);
	json_object_set_int_member(object, "seen", when);
	json_node_take_object(node, object);
	return node;
}

static AiThread *
read_record(const gchar *directory, const gchar *id, gboolean complete,
            guint *out_damaged)
{
	g_autofree gchar *path = thread_path(directory, id, ".json");
	g_autofree gchar *lines = thread_path(directory, id, ".jsonl");
	g_autoptr(GError) error = NULL;
	JsonNode *node = ai_store_read_json(path, RECORD_MAX, &error);

	*out_damaged = 0;

	if (node == NULL)
	{
		gboolean had_record = exists(path);

		if (!had_record && !exists(lines))
			return NULL;

		g_debug("store: reading %s without its record: %s", id, error->message);
		*out_damaged = 1;
		node = recovered_record(id, had_record ? path : lines);
	}

	return ai_thread_new_from_record(id, node, complete);
}

static GHashTable *
read_images(const gchar *directory, const gchar *id)
{
	GHashTable *files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		(GDestroyNotify)g_bytes_unref);
	g_autofree gchar *folder = thread_path(directory, id, ".files");
	g_autoptr(GDir) dir = g_dir_open(folder, 0, NULL);
	const gchar *name;
	gsize total = 0;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(folder, name, NULL);
		gchar *data;
		gsize length = 0;

		if (!ai_store_image_name_is_valid(name) || total > AI_STORE_MAX_IMAGES)
			continue;

		data = ai_store_read_file(path, AI_STORE_MAX_IMAGE, &length, NULL);

		if (data != NULL)
		{
			total += length;
			g_hash_table_insert(files, g_strdup(name),
			                    g_bytes_new_take(data, length));
		}
	}

	return files;
}

/* The first prompt of a thread that has lost its title. */
static void
name_recovered(AiThread *thread)
{
	guint i;

	for (i = 0; i < ai_thread_get_n_blocks(thread); i++)
	{
		AiViewBlockKind kind;
		const gchar *text;

		if (ai_thread_get_block(thread, i, &kind, &text, NULL)
		    && kind == AI_VIEW_BLOCK_TURN)
		{
			g_autofree gchar *title = ai_store_first_line(text, 80);

			ai_thread_set_title(thread, title, AI_THREAD_TITLE_PROMPT);
			return;
		}
	}
}

static AiThread *
load_thread(const gchar *directory, const gchar *id, GCancellable *cancellable,
            GError **error)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *generation = NULL;
	g_autoptr(AiThread) thread = NULL;
	g_autoptr(GError) local = NULL;
	gsize length = 0;
	guint damaged;
	gboolean lost;
	gint fd;

	if (!ai_store_id_is_valid(id))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "\"%s\" is not a thread id", id);
		return NULL;
	}

	if (!g_file_test(directory, G_FILE_TEST_IS_DIR))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "there is no thread %s", id);
		return NULL;
	}

	fd = lock_directory(directory, FALSE, cancellable, error);

	if (fd < 0)
		return NULL;

	path = thread_path(directory, id, ".jsonl");
	thread = read_record(directory, id, TRUE, &damaged);

	if (thread == NULL)
	{
		ai_store_unlock(fd);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "there is no thread %s", id);
		return NULL;
	}

	lost = damaged > 0;
	ai_thread_take_files(thread, read_images(directory, id));

	if (exists(path))
		text = ai_store_read_file(path, TRANSCRIPT_MAX, &length, &local);

	ai_store_unlock(fd);

	if (local != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	if (text != NULL)
	{
		const gchar *line = text;
		const gchar *end = text + length;
		gboolean first = TRUE;

		generation = header_generation(text, length);

		while (line < end)
		{
			const gchar *newline = memchr(line, '\n', (gsize)(end - line));
			gsize size = (gsize)((newline != NULL ? newline : end) - line);

			if (g_cancellable_set_error_if_cancelled(cancellable, error))
				return NULL;

			if (size > 0 && !(first && generation != NULL)
			    && (!g_utf8_validate(line, (gssize)size, NULL)
			        || !ai_thread_load_line(thread, line, size)))
			{
				g_debug("store: skipping a damaged line of %s", id);
				damaged++;
			}

			first = FALSE;
			line += size + 1;
		}
	}

	ai_thread_set_loaded(thread, generation,
	                     text != NULL ? (goffset)length : -1, damaged);

	if (lost)
		name_recovered(thread);

	return g_steal_pointer(&thread);
}

static gint
compare_now(gconstpointer a, gconstpointer b, gpointer now)
{
	return ai_thread_compare((AiThread *)a, (AiThread *)b, *(gint64 *)now);
}

static GList *
list_threads(const gchar *directory, GCancellable *cancellable, GError **error)
{
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	g_autoptr(GHashTable) ids = g_hash_table_new_full(g_str_hash, g_str_equal,
		g_free, NULL);
	GHashTableIter iter;
	gpointer id;
	GList *list = NULL;
	const gchar *name;
	gint64 now = g_get_real_time();

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		const gchar *suffix = g_str_has_suffix(name, ".json") ? ".json"
			: g_str_has_suffix(name, ".jsonl") ? ".jsonl" : NULL;
		g_autofree gchar *stem = NULL;

		if (suffix == NULL)
			continue;

		stem = g_strndup(name, strlen(name) - strlen(suffix));

		if (ai_store_id_is_valid(stem))
			g_hash_table_add(ids, g_steal_pointer(&stem));
	}

	g_hash_table_iter_init(&iter, ids);

	while (g_hash_table_iter_next(&iter, &id, NULL))
	{
		guint damaged;
		AiThread *thread;

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
		{
			g_list_free_full(list, g_object_unref);
			return NULL;
		}

		thread = read_record(directory, id, FALSE, &damaged);

		if (thread != NULL)
		{
			ai_thread_set_loaded(thread, NULL, -1, damaged);
			list = g_list_prepend(list, thread);
		}
	}

	return g_list_sort_with_data(list, compare_now, &now);
}

/* ================================================================
 * Removing
 * ================================================================ */

static const gchar *const suffixes[] = { ".json", ".jsonl", ".files" };

static gboolean
move_thread(const gchar *from, const gchar *to, const gchar *id,
            guint *out_moved, GError **error)
{
	guint i;

	*out_moved = 0;

	for (i = 0; i < G_N_ELEMENTS(suffixes); i++)
	{
		g_autofree gchar *source = thread_path(from, id, suffixes[i]);
		g_autofree gchar *target = thread_path(to, id, suffixes[i]);

		if (!exists(source))
			continue;

		if (g_rename(source, target) != 0)
		{
			gint saved = errno;

			g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
			            "cannot move %s: %s", source, g_strerror(saved));
			return FALSE;
		}

		(*out_moved)++;
	}

	return TRUE;
}

static const gchar *
or_empty(const gchar *text)
{
	return text != NULL ? text : "";
}

/* What a mark says after its time once the thread's checkpoints have gone. */
#define SWEPT "checkpoints deleted"

/* A thread in the trash whose checkpoints are to go. */
typedef struct
{
	gchar *id;
	gchar *places[3];
} Forgotten;

static void
forgotten_free(gpointer data)
{
	Forgotten *gone = data;

	g_free(gone->id);
	g_free(gone->places[0]);
	g_free(gone->places[1]);
	g_free(gone);
}

/* NULL when its record cannot be read: then nobody knows the repository. */
static Forgotten *
forgotten_new(const gchar *trash, const gchar *id)
{
	guint damaged;
	g_autoptr(AiThread) thread = read_record(trash, id, FALSE, &damaged);
	Forgotten *gone;

	if (thread == NULL)
		return NULL;

	gone = g_new0(Forgotten, 1);
	gone->id = g_strdup(id);
	gone->places[0] = g_strdup(or_empty(ai_thread_get_field(thread, "directory")));
	gone->places[1] = g_strdup(or_empty(ai_thread_get_field(thread, "project")));
	return gone;
}

/*
 * The checkpoints of threads that have been in the trash as long as any
 * checkpoint is kept.  Until then they wait with the thread, so that one
 * brought back is whole.  Nothing else in the trash is touched.  Blocks, on
 * git, so the store is locked only to look and to note what was done.
 */
static void
sweep_checkpoints(const gchar *directory, GCancellable *cancellable)
{
	g_autofree gchar *trash = g_build_filename(directory, TRASH, NULL);
	g_autoptr(GPtrArray) old = g_ptr_array_new_with_free_func(forgotten_free);
	g_autoptr(GDir) dir = NULL;
	gint days = ai_config_get_checkpoints_keep_days(ai_config_get_default());
	gint64 before = g_get_real_time() - (gint64)days * G_TIME_SPAN_DAY;
	const gchar *name;
	guint i;
	gint fd;

	/* 0 is for ever. */
	if (days <= 0 || (fd = lock_directory(directory, TRUE, cancellable, NULL)) < 0)
		return;

	dir = g_dir_open(trash, 0, NULL);

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *mark = g_build_filename(trash, name, NULL);
		g_autofree gchar *id = NULL;
		g_autofree gchar *text = NULL;
		gint64 when;
		Forgotten *gone;

		if (!g_str_has_suffix(name, ".removed"))
			continue;

		id = g_strndup(name, strlen(name) - strlen(".removed"));
		text = ai_store_read_file(mark, 64, NULL, NULL);
		when = text != NULL ? g_ascii_strtoll(text, NULL, 10) : 0;

		if (ai_store_id_is_valid(id) && when > 0 && when < before
		    && strstr(text, SWEPT) == NULL
		    && (gone = forgotten_new(trash, id)) != NULL)
			g_ptr_array_add(old, gone);
	}

	ai_store_unlock(fd);

	for (i = 0; i < old->len && !g_cancellable_is_cancelled(cancellable); i++)
	{
		Forgotten *gone = g_ptr_array_index(old, i);
		g_autofree gchar *mark = thread_path(trash, gone->id, ".removed");
		g_autofree gchar *text = NULL;
		g_autofree gchar *noted = NULL;

		/* Brought back since. */
		if (!exists(mark))
			continue;

		ai_checkpoints_forget_session((const gchar *const *)gone->places, gone->id, cancellable);

		if (g_cancellable_is_cancelled(cancellable)
		    || (fd = lock_directory(directory, TRUE, cancellable, NULL)) < 0)
			return;

		text = ai_store_read_file(mark, 64, NULL, NULL);

		if (text != NULL)
		{
			noted = g_strdup_printf("%" G_GINT64_FORMAT "\n" SWEPT "\n",
			                        g_ascii_strtoll(text, NULL, 10));
			if (!ai_store_write_file(mark, noted, -1, NULL))
				g_debug("store: cannot note that the checkpoints of %s are gone", gone->id);
		}

		ai_store_unlock(fd);
	}
}

/*
 * Into the trash, with a mark that says when.  The mark outlives the files:
 * an import must not bring back what somebody removed.
 */
static gboolean
remove_thread(const gchar *directory, const gchar *id, GCancellable *cancellable,
              GError **error)
{
	g_autofree gchar *trash = g_build_filename(directory, TRASH, NULL);
	g_autofree gchar *mark = NULL;
	g_autofree gchar *when = g_strdup_printf("%" G_GINT64_FORMAT "\n",
	                                         g_get_real_time());
	guint moved = 0;
	gboolean ok;
	gint fd;

	if (!ai_store_id_is_valid(id))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "\"%s\" is not a thread id", id);
		return FALSE;
	}

	if (!ai_store_make_directory(trash, error))
		return FALSE;

	fd = lock_directory(directory, TRUE, cancellable, error);

	if (fd < 0)
		return FALSE;

	mark = thread_path(trash, id, ".removed");
	ok = move_thread(directory, trash, id, &moved, error);

	if (ok && moved == 0)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "there is no thread %s", id);
		ok = FALSE;
	}

	if (ok)
		ok = ai_store_write_file(mark, when, -1, error);

	ai_store_unlock(fd);

	/* Its own checkpoints wait with it; those of older ones have waited long
	 * enough.  git is slow, so this is after the lock. */
	if (ok)
		sweep_checkpoints(directory, cancellable);

	return ok;
}

static void
delete_images(const gchar *folder)
{
	g_autoptr(GDir) dir = g_dir_open(folder, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(folder, name, NULL);

		if (g_unlink(path) != 0)
			g_debug("store: cannot delete %s", path);
	}

	if (g_rmdir(folder) != 0)
		g_debug("store: cannot delete %s", folder);
}

/* Images in a thread's folder that neither of its files names. */
static guint
collect_orphans(const gchar *directory, const gchar *id)
{
	g_autofree gchar *folder = thread_path(directory, id, ".files");
	g_autofree gchar *path = thread_path(directory, id, ".jsonl");
	g_autofree gchar *record_path = thread_path(directory, id, ".json");
	g_autoptr(GDir) dir = g_dir_open(folder, 0, NULL);
	g_autoptr(JsonNode) record = NULL;
	g_autoptr(GHashTable) names = NULL;
	g_autofree gchar *text = NULL;
	gint64 now = g_get_real_time();
	const gchar *name;
	guint removed = 0;

	if (dir == NULL)
		return 0;

	/* Anything that cannot be read might name any of them. */
	record = ai_store_read_json(record_path, RECORD_MAX, NULL);
	text = ai_store_read_file(path, TRANSCRIPT_MAX, NULL, NULL);

	if (record == NULL || (text == NULL && exists(path)))
		return 0;

	names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	ai_store_collect_image_names(record, names);

	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *image = g_build_filename(folder, name, NULL);
		GStatBuf status;

		if (g_hash_table_contains(names, name)
		    || (text != NULL && strstr(text, name) != NULL)
		    || g_lstat(image, &status) != 0
		    || now - (gint64)status.st_mtime * G_USEC_PER_SEC < ORPHAN_AGE_US)
			continue;

		if (g_unlink(image) == 0)
			removed++;
	}

	return removed;
}

/* ================================================================
 * ai-gui's own files
 * ================================================================ */

/*
 * One ai-gui session as a thread.
 *
 * The blocks are all there is: ai-gui never kept the messages, so a thread
 * made from one has nothing to send but its native session id, exactly as
 * before.  Nothing is invented from the blocks to fill the gap.
 */
static AiThread *
thread_from_gui(JsonObject *object, const gchar *name)
{
	static const struct { const gchar *from; const gchar *to; } map[] = {
		{ "provider", "provider" }, { "model", "model" },
		{ "working-directory", "directory" }, { "project", "project" },
		{ "session-id", "native-session-id" }
	};
	const gchar *id = ai_json_get_string(object, "id", NULL);
	g_autofree gchar *stem = g_strndup(name, strlen(name) - strlen(".json"));
	JsonArray *blocks = ai_json_get_array(object, "blocks");
	JsonArray *links = ai_json_get_array(object, "work-links");
	/* ai-gui keeps seconds. */
	gint64 created = ai_json_get_int(object, "created", 0) * G_USEC_PER_SEC;
	gint64 updated = MAX(created,
		ai_json_get_int(object, "updated", 0) * G_USEC_PER_SEC);
	const gchar *title = ai_json_get_string(object, "title", NULL);
	AiThread *thread;
	JsonObject *data;
	JsonObject *import;
	guint i;

	/* Whatever the file is called is what a second import has to find. */
	if (!ai_store_id_is_valid(id))
		id = ai_store_id_is_valid(stem) ? stem : NULL;

	if (id == NULL || (blocks == NULL && title == NULL))
		return NULL;

	thread = ai_thread_new(id);
	data = ai_thread_get_data(thread);

	for (i = 0; i < G_N_ELEMENTS(map); i++)
		ai_thread_set_field(thread, map[i].to,
		                    ai_json_get_string(object, map[i].from, NULL));

	ai_thread_set_title(thread, title,
		ai_json_get_boolean(object, "automatic-title", FALSE)
			? AI_THREAD_TITLE_PROMPT : AI_THREAD_TITLE_PERSON);

	for (i = 0; links != NULL && i < json_array_get_length(links); i++)
	{
		JsonObject *link = ai_json_array_get_object(links, i);
		const gchar *url = ai_json_get_string(link, "url", NULL);

		if (url != NULL)
			ai_thread_add_link(thread, url,
				ai_json_get_string(link, "relationship", NULL),
				ai_json_get_string(link, "title", NULL),
				ai_json_get_string(link, "state", NULL));
	}

	for (i = 0; blocks != NULL && i < json_array_get_length(blocks); i++)
	{
		JsonObject *block = ai_json_array_get_object(blocks, i);
		const gchar *text = ai_json_get_string(block, "text", NULL);

		if (text != NULL && text[0] != '\0')
			ai_thread_append_text_block(thread, ai_thread_block_kind_from_name(
				ai_json_get_string(block, "kind", NULL)), text, 0);
	}

	if (ai_json_get_boolean(object, "pinned", FALSE))
		ai_thread_set_lifecycle(thread, AI_THREAD_PINNED, 0, "ai-gui", updated);

	import = json_object_new();
	json_object_set_string_member(import, "from", "ai-gui");
	json_object_set_int_member(import, "updated", updated);
	json_object_set_object_member(data, "import", import);
	json_object_set_int_member(data, "created", created);
	json_object_set_int_member(data, "updated", updated);
	json_object_set_int_member(data, "seen", updated);
	return thread;
}

static gint
import_gui(const gchar *directory, const gchar *from, GCancellable *cancellable,
           GError **error)
{
	g_autoptr(GDir) dir = g_dir_open(from, 0, NULL);
	const gchar *name;
	gint imported = 0;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = NULL;
		g_autoptr(JsonNode) node = NULL;
		g_autoptr(AiThread) thread = NULL;
		g_autoptr(AiThreadJob) job = NULL;
		g_autoptr(GError) local = NULL;

		if (!g_str_has_suffix(name, ".json"))
			continue;

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
			return -1;

		path = g_build_filename(from, name, NULL);
		node = ai_store_read_json(path, GUI_SESSION_MAX, &local);

		if (node == NULL)
		{
			g_debug("store: not importing %s: %s", path, local->message);
			continue;
		}

		thread = thread_from_gui(json_node_get_object(node), name);

		if (thread == NULL)
		{
			g_debug("store: not importing %s: not a session", path);
			continue;
		}

		job = ai_thread_begin_save(thread);
		job->only_if_new = TRUE;
		run_job(directory, job, cancellable);

		/* A store that cannot be written fails the same way every time. */
		if (job->error != NULL)
		{
			g_propagate_error(error, g_steal_pointer(&job->error));
			return -1;
		}

		if (!job->skipped)
			imported++;
	}

	return imported;
}

/* ================================================================
 * The public calls
 * ================================================================ */

/**
 * ai_thread_store_default_directory:
 *
 * Returns: (transfer full): `$XDG_STATE_HOME/ai-glib/threads`
 */
gchar *
ai_thread_store_default_directory(void)
{
	return g_build_filename(g_get_user_state_dir(), "ai-glib", "threads", NULL);
}

/**
 * ai_thread_store_new:
 * @directory: (nullable): where the threads are, or %NULL for
 *   ai_thread_store_default_directory()
 *
 * The store. Making one touches nothing on disk, and any number of them may
 * use one directory, in this process or in others.
 *
 * Returns: (transfer full): a new store
 */
AiThreadStore *
ai_thread_store_new(const gchar *directory)
{
	AiThreadStore *self = g_object_new(AI_TYPE_THREAD_STORE, NULL);

	self->directory = directory != NULL
		? g_strdup(directory) : ai_thread_store_default_directory();
	return self;
}

/**
 * ai_thread_store_get_directory:
 * @self: a store
 *
 * Returns: (transfer none): where the threads are
 */
const gchar *
ai_thread_store_get_directory(AiThreadStore *self)
{
	g_return_val_if_fail(AI_IS_THREAD_STORE(self), NULL);

	return self->directory;
}

static void
on_file_changed(
	GFileMonitor      *monitor,
	GFile             *file,
	GFile             *other,
	GFileMonitorEvent  event,
	gpointer           user_data
){
	AiThreadStore *self = user_data;
	GFile *files[2];
	guint i;

	/* A write is a temporary file renamed into place, so the record may be
	 * either of the two. */
	files[0] = file;
	files[1] = other;

	for (i = 0; i < 2; i++)
	{
		g_autofree gchar *name = files[i] != NULL
			? g_file_get_basename(files[i]) : NULL;
		g_autofree gchar *id = NULL;

		if (name == NULL || !g_str_has_suffix(name, ".json"))
			continue;

		id = g_strndup(name, strlen(name) - strlen(".json"));

		if (ai_store_id_is_valid(id))
			g_signal_emit(self, signals[SIGNAL_THREAD_CHANGED], 0, id);
	}
}

/**
 * ai_thread_store_watch:
 * @self: a store
 * @error: return location for a #GError
 *
 * Starts emitting #AiThreadStore::thread-changed when a thread is written
 * or removed, by this process or another. Uses the thread-default main
 * context. Creates the directory when it is not there.
 *
 * Returns: whether the directory is being watched
 */
gboolean
ai_thread_store_watch(AiThreadStore *self, GError **error)
{
	g_autoptr(GFile) file = NULL;

	g_return_val_if_fail(AI_IS_THREAD_STORE(self), FALSE);

	if (self->monitor != NULL)
		return TRUE;

	if (!ai_store_make_directory(self->directory, error))
		return FALSE;

	file = g_file_new_for_path(self->directory);
	self->monitor = g_file_monitor_directory(file, G_FILE_MONITOR_WATCH_MOVES,
	                                         NULL, error);

	if (self->monitor == NULL)
		return FALSE;

	g_signal_connect(self->monitor, "changed", G_CALLBACK(on_file_changed), self);
	return TRUE;
}

/**
 * ai_thread_store_load:
 * @self: a store
 * @id: a thread's id
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Reads a thread with its conversation. Blocks; a program with a main loop
 * uses ai_thread_store_load_async().
 *
 * A part of the files that cannot be read is left out and counted by
 * ai_thread_get_damaged(); the rest is returned. %G_IO_ERROR_NOT_FOUND is
 * the error when there is no such thread.
 *
 * Returns: (transfer full) (nullable): the thread, or %NULL on error
 */
AiThread *
ai_thread_store_load(
	AiThreadStore  *self,
	const gchar    *id,
	GCancellable   *cancellable,
	GError        **error
){
	g_return_val_if_fail(AI_IS_THREAD_STORE(self), NULL);
	g_return_val_if_fail(id != NULL, NULL);

	return load_thread(self->directory, id, cancellable, error);
}

static void
list_free(gpointer data)
{
	g_list_free_full(data, g_object_unref);
}

static void
load_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_autoptr(GError) error = NULL;
	AiThread *thread = load_thread(AI_THREAD_STORE(source)->directory, data,
	                               cancellable, &error);

	if (thread != NULL)
		g_task_return_pointer(task, thread, g_object_unref);
	else
		g_task_return_error(task, g_steal_pointer(&error));
}

static void
list_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_autoptr(GError) error = NULL;
	GList *list = list_threads(AI_THREAD_STORE(source)->directory, cancellable,
	                           &error);

	if (error == NULL)
		g_task_return_pointer(task, list, list_free);
	else
		g_task_return_error(task, g_steal_pointer(&error));
}

static void
remove_worker(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
	g_autoptr(GError) error = NULL;

	if (remove_thread(AI_THREAD_STORE(source)->directory, data, cancellable,
	                  &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, g_steal_pointer(&error));
}

static gchar *
gui_directory(const gchar *directory)
{
	return directory != NULL ? g_strdup(directory)
		: g_build_filename(g_get_user_data_dir(), "ai-glib", "gui", "sessions",
		                   NULL);
}

static void
import_worker(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
	g_autoptr(GError) error = NULL;
	gint imported = import_gui(AI_THREAD_STORE(source)->directory, data,
	                           cancellable, &error);

	if (error == NULL)
		g_task_return_int(task, imported);
	else
		g_task_return_error(task, g_steal_pointer(&error));
}

static void
start(AiThreadStore *self, gpointer tag, gchar *data, GTaskThreadFunc worker,
      GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

	g_task_set_source_tag(task, tag);
	g_task_set_task_data(task, data, g_free);
	g_task_run_in_thread(task, worker);
}

/**
 * ai_thread_store_load_async:
 * @self: a store
 * @id: a thread's id
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * As ai_thread_store_load(), without blocking.
 */
void
ai_thread_store_load_async(
	AiThreadStore       *self,
	const gchar         *id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(AI_IS_THREAD_STORE(self));
	g_return_if_fail(id != NULL);

	start(self, ai_thread_store_load_async, g_strdup(id), load_worker,
	      cancellable, callback, user_data);
}

/**
 * ai_thread_store_load_finish:
 * @self: a store
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the thread, or %NULL on error
 */
AiThread *
ai_thread_store_load_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* The owner's half of a finished save. */
static void
finish_job(AiThreadStore *self, AiThread *thread, AiThreadJob *job)
{
	gboolean fresh = !job->applied;

	ai_thread_finish_save(thread, job);

	if (fresh && job->new_id != NULL)
		g_signal_emit(self, signals[SIGNAL_THREAD_SPLIT], 0, thread, job->id);
}

/**
 * ai_thread_store_save:
 * @self: a store
 * @thread: a thread
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Writes what has changed. Blocks; a program with a main loop uses
 * ai_thread_store_save_async(), and this at exit, where it also waits for a
 * save of @thread that is still running.
 *
 * When another process has written the thread since it was read, both sets
 * of changes are kept: what each added to the conversation, and of the rest
 * whatever only one of them changed. The one thing that cannot be combined
 * is a conversation taken back here and added to there. Then the other is
 * left alone, @thread becomes a new thread whose `parent` is the old one,
 * and #AiThreadStore::thread-split says so.
 *
 * %G_IO_ERROR_NOT_FOUND means the thread has been removed meanwhile;
 * ai_thread_store_restore() brings it back.
 *
 * Returns: whether the thread is on disk
 */
gboolean
ai_thread_store_save(
	AiThreadStore  *self,
	AiThread       *thread,
	GCancellable   *cancellable,
	GError        **error
){
	g_autoptr(AiThreadJob) job = NULL;
	AiThreadJob *running;

	g_return_val_if_fail(AI_IS_THREAD_STORE(self), FALSE);
	g_return_val_if_fail(AI_IS_THREAD(thread), FALSE);

	running = ai_thread_get_job(thread);

	if (running != NULL)
	{
		g_autoptr(AiThreadJob) hold = ai_thread_job_ref(running);

		ai_thread_job_wait(hold);
		finish_job(self, thread, hold);
	}

	if (!ai_thread_get_dirty(thread))
		return TRUE;

	job = ai_thread_begin_save(thread);
	run_job(self->directory, job, cancellable);
	finish_job(self, thread, job);

	if (job->error != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&job->error));
		return FALSE;
	}

	return TRUE;
}

static void save_next(AiThreadStore *self, AiThread *thread);

typedef struct
{
	AiThread    *thread;
	AiThreadJob *job;
	GList       *callers;   /* GTask, each answered with this save */
} SaveRun;

static void
save_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	SaveRun *run = data;

	run_job(AI_THREAD_STORE(source)->directory, run->job, NULL);
	g_task_return_boolean(task, TRUE);
}

static void
on_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiThreadStore *self = AI_THREAD_STORE(source);
	SaveRun *run = user_data;
	GList *iter;

	finish_job(self, run->thread, run->job);

	for (iter = run->callers; iter != NULL; iter = iter->next)
	{
		GTask *caller = iter->data;

		if (run->job->error != NULL)
			g_task_return_error(caller, g_error_copy(run->job->error));
		else
			g_task_return_boolean(caller, TRUE);
	}

	save_next(self, run->thread);

	g_list_free_full(run->callers, g_object_unref);
	ai_thread_job_unref(run->job);
	g_object_unref(run->thread);
	g_free(run);
}

/* One save of a thread at a time; whoever asked during one shares the next. */
static void
save_next(AiThreadStore *self, AiThread *thread)
{
	GQueue *waiting = ai_thread_get_waiting(thread);
	g_autoptr(GTask) task = NULL;
	SaveRun *run;

	if (ai_thread_get_job(thread) != NULL || g_queue_is_empty(waiting))
		return;

	run = g_new0(SaveRun, 1);
	run->thread = g_object_ref(thread);

	while (!g_queue_is_empty(waiting))
		run->callers = g_list_append(run->callers, g_queue_pop_head(waiting));

	run->job = ai_thread_begin_save(thread);
	task = g_task_new(self, NULL, on_saved, run);
	g_task_set_source_tag(task, save_next);
	g_task_set_task_data(task, run, NULL);
	g_task_run_in_thread(task, save_worker);
}

/**
 * ai_thread_store_save_async:
 * @self: a store
 * @thread: a thread
 * @cancellable: (nullable): a #GCancellable; cancels the answer, not a
 *   write that has started
 * @callback: (scope async) (nullable): called when done
 * @user_data: data for @callback
 *
 * As ai_thread_store_save(), without blocking. The thread is copied before
 * this returns and may be changed at once. Calls made while a save of
 * @thread is running share one more save after it, so calling this after
 * every change is cheap.
 */
void
ai_thread_store_save_async(
	AiThreadStore       *self,
	AiThread            *thread,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(AI_IS_THREAD_STORE(self));
	g_return_if_fail(AI_IS_THREAD(thread));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_thread_store_save_async);

	if (ai_thread_get_job(thread) == NULL && !ai_thread_get_dirty(thread))
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}

	g_queue_push_tail(ai_thread_get_waiting(thread), task);
	save_next(self, thread);
}

/**
 * ai_thread_store_save_finish:
 * @self: a store
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: whether the thread is on disk
 */
gboolean
ai_thread_store_save_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * ai_thread_store_list:
 * @self: a store
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Every thread, in the order of ai_thread_compare(), without their
 * conversations. Blocks; a program with a main loop uses
 * ai_thread_store_list_async(). A store that does not exist yet is an empty
 * list.
 *
 * Returns: (transfer full) (element-type AiThread): the threads
 */
GList *
ai_thread_store_list(
	AiThreadStore  *self,
	GCancellable   *cancellable,
	GError        **error
){
	g_return_val_if_fail(AI_IS_THREAD_STORE(self), NULL);

	return list_threads(self->directory, cancellable, error);
}

/**
 * ai_thread_store_list_async:
 * @self: a store
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * As ai_thread_store_list(), without blocking.
 */
void
ai_thread_store_list_async(
	AiThreadStore       *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(AI_IS_THREAD_STORE(self));

	start(self, ai_thread_store_list_async, NULL, list_worker, cancellable,
	      callback, user_data);
}

/**
 * ai_thread_store_list_finish:
 * @self: a store
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type AiThread): the threads
 */
GList *
ai_thread_store_list_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * ai_thread_store_remove:
 * @self: a store
 * @id: a thread's id
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Moves a thread to the store's trash, from where ai_thread_store_restore()
 * brings it back until ai_thread_store_prune() empties it. Blocks; see
 * ai_thread_store_remove_async(). Loops and goals that belong to the thread
 * are the caller's to remove. Its checkpoints (#AiCheckpointStore) stay, so
 * that a thread brought back is whole. They are deleted from the repository
 * of its directory by the first removal after it has been in the trash for
 * `checkpoints.keep-days`, or by ai_thread_store_prune().
 *
 * Returns: whether it was removed
 */
gboolean
ai_thread_store_remove(
	AiThreadStore  *self,
	const gchar    *id,
	GCancellable   *cancellable,
	GError        **error
){
	g_return_val_if_fail(AI_IS_THREAD_STORE(self), FALSE);
	g_return_val_if_fail(id != NULL, FALSE);

	return remove_thread(self->directory, id, cancellable, error);
}

/**
 * ai_thread_store_remove_async:
 * @self: a store
 * @id: a thread's id
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called when done
 * @user_data: data for @callback
 *
 * As ai_thread_store_remove(), without blocking.
 */
void
ai_thread_store_remove_async(
	AiThreadStore       *self,
	const gchar         *id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(AI_IS_THREAD_STORE(self));
	g_return_if_fail(id != NULL);

	start(self, ai_thread_store_remove_async, g_strdup(id), remove_worker,
	      cancellable, callback, user_data);
}

/**
 * ai_thread_store_remove_finish:
 * @self: a store
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: whether it was removed
 */
gboolean
ai_thread_store_remove_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * ai_thread_store_restore:
 * @self: a store
 * @id: a removed thread's id
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Takes a thread back out of the trash. Two renames, but still disk work.
 *
 * Returns: whether it was brought back
 */
gboolean
ai_thread_store_restore(
	AiThreadStore  *self,
	const gchar    *id,
	GCancellable   *cancellable,
	GError        **error
){
	g_autofree gchar *trash = NULL;
	g_autofree gchar *mark = NULL;
	g_autofree gchar *record = NULL;
	guint moved = 0;
	gboolean ok = TRUE;
	gint fd;

	g_return_val_if_fail(AI_IS_THREAD_STORE(self), FALSE);
	g_return_val_if_fail(ai_store_id_is_valid(id), FALSE);

	trash = g_build_filename(self->directory, TRASH, NULL);
	mark = thread_path(trash, id, ".removed");
	record = thread_path(self->directory, id, ".json");

	if (!ai_store_make_directory(trash, error))
		return FALSE;

	fd = lock_directory(self->directory, TRUE, cancellable, error);

	if (fd < 0)
		return FALSE;

	if (exists(record))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
		            "there is a thread %s already", id);
		ok = FALSE;
	}

	ok = ok && move_thread(trash, self->directory, id, &moved, error);

	if (ok && moved == 0)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            "thread %s is not in the trash", id);
		ok = FALSE;
	}

	if (ok)
		g_unlink(mark);

	ai_store_unlock(fd);
	return ok;
}

/**
 * ai_thread_store_prune:
 * @self: a store
 * @older_than_us: delete what was removed before this time, in microseconds
 *   since the epoch
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Empties the trash of threads removed before @older_than_us, for good and
 * with their checkpoints, and deletes images no thread names any more. Reads every conversation that
 * has images, so this is maintenance for a worker thread, not for a click.
 *
 * Returns: how many threads were deleted
 */
guint
ai_thread_store_prune(
	AiThreadStore  *self,
	gint64          older_than_us,
	GCancellable   *cancellable,
	GError        **error
){
	g_autofree gchar *trash = NULL;
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GDir) live = NULL;
	g_autoptr(GPtrArray) forgotten = g_ptr_array_new_with_free_func(forgotten_free);
	Forgotten *gone;
	const gchar *name;
	guint deleted = 0;
	guint n;
	gint fd;

	g_return_val_if_fail(AI_IS_THREAD_STORE(self), 0);

	trash = g_build_filename(self->directory, TRASH, NULL);

	if (!g_file_test(self->directory, G_FILE_TEST_IS_DIR))
		return 0;

	fd = lock_directory(self->directory, TRUE, cancellable, error);

	if (fd < 0)
		return 0;

	dir = g_dir_open(trash, 0, NULL);

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *mark = NULL;
		g_autofree gchar *id = NULL;
		g_autofree gchar *text = NULL;
		gboolean any = FALSE;
		guint i;

		if (!g_str_has_suffix(name, ".removed"))
			continue;

		mark = g_build_filename(trash, name, NULL);
		id = g_strndup(name, strlen(name) - strlen(".removed"));
		text = ai_store_read_file(mark, 64, NULL, NULL);

		if (text == NULL || !ai_store_id_is_valid(id)
		    || g_ascii_strtoll(text, NULL, 10) <= 0
		    || g_ascii_strtoll(text, NULL, 10) >= older_than_us)
			continue;

		/* The record says which repository, so it is read first. */
		if ((gone = forgotten_new(trash, id)) != NULL)
			g_ptr_array_add(forgotten, gone);

		for (i = 0; i < G_N_ELEMENTS(suffixes); i++)
		{
			g_autofree gchar *path = thread_path(trash, id, suffixes[i]);

			if (!exists(path))
				continue;

			any = TRUE;

			if (g_str_equal(suffixes[i], ".files"))
				delete_images(path);
			else if (g_unlink(path) != 0)
				g_debug("store: cannot delete %s", path);
		}

		if (any)
			deleted++;
	}

	live = g_dir_open(self->directory, 0, NULL);

	while (live != NULL && (name = g_dir_read_name(live)) != NULL
	       && !g_cancellable_is_cancelled(cancellable))
	{
		g_autofree gchar *id = g_str_has_suffix(name, ".files")
			? g_strndup(name, strlen(name) - strlen(".files")) : NULL;

		if (ai_store_id_is_valid(id))
			collect_orphans(self->directory, id);
	}

	ai_store_unlock(fd);

	/* Not cancellable: with the records gone, nobody could find them again. */
	for (n = 0; n < forgotten->len; n++)
	{
		gone = g_ptr_array_index(forgotten, n);
		ai_checkpoints_forget_session((const gchar *const *)gone->places, gone->id, NULL);
	}

	return deleted;
}

/**
 * ai_thread_store_import_gui_sessions:
 * @self: a store
 * @directory: (nullable): where ai-gui kept its sessions, or %NULL for
 *   where it does by default
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Makes a thread of every session ai-gui saved before there was a store,
 * under the same id. Safe to call at every start: a session that is already
 * a thread is left alone, unless its file is newer and the thread has not
 * been touched since it was made. A thread somebody removed does not come
 * back. ai-gui's files are only ever read. Blocks; see
 * ai_thread_store_import_gui_sessions_async().
 *
 * Returns: how many threads were made or brought up to date
 */
guint
ai_thread_store_import_gui_sessions(
	AiThreadStore  *self,
	const gchar    *directory,
	GCancellable   *cancellable,
	GError        **error
){
	g_autofree gchar *from = NULL;
	gint imported;

	g_return_val_if_fail(AI_IS_THREAD_STORE(self), 0);

	from = gui_directory(directory);
	imported = import_gui(self->directory, from, cancellable, error);
	return (guint)MAX(imported, 0);
}

/**
 * ai_thread_store_import_gui_sessions_async:
 * @self: a store
 * @directory: (nullable): where ai-gui kept its sessions, or %NULL for the
 *   default
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * As ai_thread_store_import_gui_sessions(), without blocking.
 */
void
ai_thread_store_import_gui_sessions_async(
	AiThreadStore       *self,
	const gchar         *directory,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(AI_IS_THREAD_STORE(self));

	start(self, ai_thread_store_import_gui_sessions_async,
	      gui_directory(directory), import_worker, cancellable, callback,
	      user_data);
}

/**
 * ai_thread_store_import_gui_sessions_finish:
 * @self: a store
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: how many threads were made or brought up to date, or -1 on error
 */
gint
ai_thread_store_import_gui_sessions_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), -1);

	return (gint)g_task_propagate_int(G_TASK(result), error);
}

static void
ai_thread_store_finalize(GObject *object)
{
	AiThreadStore *self = AI_THREAD_STORE(object);

	if (self->monitor != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->monitor, self);
		g_file_monitor_cancel(self->monitor);
		g_object_unref(self->monitor);
	}

	g_free(self->directory);

	G_OBJECT_CLASS(ai_thread_store_parent_class)->finalize(object);
}

static void
ai_thread_store_class_init(AiThreadStoreClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_thread_store_finalize;

	/**
	 * AiThreadStore::thread-changed:
	 * @self: the store
	 * @id: the thread's id
	 *
	 * A thread's record was written or removed, here or by another
	 * process. Emitted only after ai_thread_store_watch(). One save can
	 * emit it more than once; load the thread again when it matters.
	 */
	signals[SIGNAL_THREAD_CHANGED] = g_signal_new("thread-changed",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * AiThreadStore::thread-split:
	 * @self: the store
	 * @thread: the thread that was being saved, under its new id
	 * @old_id: the id it had, which is now only the other one's
	 *
	 * A save could not combine @thread with what another process wrote and
	 * made it a thread of its own. See ai_thread_store_save().
	 */
	signals[SIGNAL_THREAD_SPLIT] = g_signal_new("thread-split",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 2, AI_TYPE_THREAD, G_TYPE_STRING);
}

static void
ai_thread_store_init(AiThreadStore *self)
{
}
