/*
 * ai-thread-index.c - Search across every conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One document per thread: its title, branch, project, links and everything
 * that was said in it.  Every word of a query has to be somewhere in the
 * thread, which is what somebody means by two words, and would not be what
 * they got from one document per message.
 *
 * Two searches over the same documents.  With sqlite3 they are in an FTS5
 * table in the cache directory; without it they are in memory, folded, and
 * searched from end to end.  Both rank by the same formula (FTS5's bm25()
 * with the weights below), cut words the same way (ai-thread-query.c) and
 * share the filters and the snippets, so they differ in speed and in how
 * much of a very long conversation they hold.
 *
 * The index is a cache.  A database that is damaged, or of another version,
 * is deleted and made again from the threads.
 */

#include "config.h"

#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "store/ai-thread-index.h"
#include "store/ai-thread-private.h"
#include "store/ai-thread-query-private.h"
#include "store/ai-store-private.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-native-session.h"

#ifdef AI_HAVE_SQLITE
#include "core/ai-sqlite-private.h"
#endif

/* Raise this when a document would come out differently: every database
 * made by an older version is then made again. */
#define INDEX_VERSION (1)

/* Of one conversation, the end of it: what somebody looks for is more often
 * recent, and a build log from the start is not what they look for. */
#define BODY_MAX       (4 * 1024 * 1024)
#define SCAN_BODY_MAX  (1024 * 1024)
#define SCAN_TOTAL_MAX ((gsize)128 * 1024 * 1024)

#define RECORD_MAX     ((gsize)(16 * 1024 * 1024))
#define TRANSCRIPT_MAX ((gsize)(256 * 1024 * 1024))

#define COMMIT_EVERY   (200)
#define HIT_LIMIT      (500)

/* A word in the title is worth ten in the conversation. */
enum { COL_TITLE, COL_BRANCH, COL_PROJECT, COL_LINKS, COL_BODY, N_COLS };
static const gdouble weights[N_COLS] = { 10.0, 5.0, 5.0, 5.0, 1.0 };

/* ================================================================
 * One result
 * ================================================================ */

struct _AiThreadHit
{
	GObject parent_instance;

	gchar  *id;
	gchar  *source;
	gchar  *title;
	gchar  *project;
	gchar  *branch;
	gchar  *provider;
	gchar  *path;
	gchar  *snippet;
	gint64  updated;
	GArray *snippet_spans;
	GArray *title_spans;
};

/**
 * AiThreadHit:
 *
 * One result, with what matched.
 */
G_DEFINE_FINAL_TYPE(AiThreadHit, ai_thread_hit, G_TYPE_OBJECT)

static void
ai_thread_hit_finalize(GObject *object)
{
	AiThreadHit *self = AI_THREAD_HIT(object);

	g_free(self->id);
	g_free(self->source);
	g_free(self->title);
	g_free(self->project);
	g_free(self->branch);
	g_free(self->provider);
	g_free(self->path);
	g_free(self->snippet);
	g_clear_pointer(&self->snippet_spans, g_array_unref);
	g_clear_pointer(&self->title_spans, g_array_unref);

	G_OBJECT_CLASS(ai_thread_hit_parent_class)->finalize(object);
}

static void
ai_thread_hit_class_init(AiThreadHitClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_thread_hit_finalize;
}

static void
ai_thread_hit_init(AiThreadHit *self)
{
}

/**
 * ai_thread_hit_get_id:
 * @self: a result
 *
 * Returns: (transfer none): the thread's id, or for another program's
 *   session its id there
 */
const gchar *
ai_thread_hit_get_id(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), NULL);
	return self->id;
}

/**
 * ai_thread_hit_get_source:
 * @self: a result
 *
 * Returns: (transfer none): `thread`, or `native` for a session another
 *   program keeps, which ai_native_session_read_file() opens from
 *   ai_thread_hit_get_path()
 */
const gchar *
ai_thread_hit_get_source(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), NULL);
	return self->source;
}

/**
 * ai_thread_hit_get_title:
 * @self: a result
 *
 * Returns: (transfer none): the title, or an empty string
 */
const gchar *
ai_thread_hit_get_title(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), NULL);
	return self->title;
}

/**
 * ai_thread_hit_get_project:
 * @self: a result
 *
 * Returns: (transfer none) (nullable): the project, or the directory when
 *   the project is not known
 */
const gchar *
ai_thread_hit_get_project(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), NULL);
	return self->project;
}

/**
 * ai_thread_hit_get_branch:
 * @self: a result
 *
 * Returns: (transfer none) (nullable): the branch
 */
const gchar *
ai_thread_hit_get_branch(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), NULL);
	return self->branch;
}

/**
 * ai_thread_hit_get_provider:
 * @self: a result
 *
 * Returns: (transfer none) (nullable): the canonical provider name
 */
const gchar *
ai_thread_hit_get_provider(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), NULL);
	return self->provider;
}

/**
 * ai_thread_hit_get_path:
 * @self: a result
 *
 * Returns: (transfer none) (nullable): for a `native` result, the file the
 *   session is in
 */
const gchar *
ai_thread_hit_get_path(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), NULL);
	return self->path;
}

/**
 * ai_thread_hit_get_updated:
 * @self: a result
 *
 * Returns: when something last happened in it, in microseconds since the
 *   epoch
 */
gint64
ai_thread_hit_get_updated(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), 0);
	return self->updated;
}

/**
 * ai_thread_hit_get_snippet:
 * @self: a result
 *
 * Returns: (transfer none): one line of the conversation around the first
 *   match, or its beginning when the match was elsewhere
 */
const gchar *
ai_thread_hit_get_snippet(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), NULL);
	return self->snippet;
}

static gboolean
get_span(GArray *spans, guint index_, gsize *out_start, gsize *out_length)
{
	if (spans == NULL || index_ >= spans->len)
		return FALSE;

	if (out_start != NULL)
		*out_start = g_array_index(spans, AiQuerySpan, index_).start;
	if (out_length != NULL)
		*out_length = g_array_index(spans, AiQuerySpan, index_).length;

	return TRUE;
}

/**
 * ai_thread_hit_get_n_snippet_spans:
 * @self: a result
 *
 * Returns: how many pieces of the snippet matched
 */
guint
ai_thread_hit_get_n_snippet_spans(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), 0);
	return self->snippet_spans != NULL ? self->snippet_spans->len : 0;
}

/**
 * ai_thread_hit_get_snippet_span:
 * @self: a result
 * @index_: which, from 0
 * @out_start: (out) (optional): where it starts, in bytes into the UTF-8
 * @out_length: (out) (optional): how long it is, in bytes
 *
 * Returns: %TRUE if there is a span at @index_
 */
gboolean
ai_thread_hit_get_snippet_span(AiThreadHit *self, guint index_,
                               gsize *out_start, gsize *out_length)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), FALSE);
	return get_span(self->snippet_spans, index_, out_start, out_length);
}

/**
 * ai_thread_hit_get_n_title_spans:
 * @self: a result
 *
 * Returns: how many pieces of the title matched
 */
guint
ai_thread_hit_get_n_title_spans(AiThreadHit *self)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), 0);
	return self->title_spans != NULL ? self->title_spans->len : 0;
}

/**
 * ai_thread_hit_get_title_span:
 * @self: a result
 * @index_: which, from 0
 * @out_start: (out) (optional): where it starts, in bytes into the UTF-8
 * @out_length: (out) (optional): how long it is, in bytes
 *
 * Returns: %TRUE if there is a span at @index_
 */
gboolean
ai_thread_hit_get_title_span(AiThreadHit *self, guint index_,
                             gsize *out_start, gsize *out_length)
{
	g_return_val_if_fail(AI_IS_THREAD_HIT(self), FALSE);
	return get_span(self->title_spans, index_, out_start, out_length);
}

/* ================================================================
 * Documents
 * ================================================================ */

typedef struct
{
	gchar    *key;          /* "thread\nID" or "native\nPROVIDER\nID" */
	gchar    *stamp;        /* changes when the files do */
	gchar    *id;
	gchar    *path;
	gchar    *title;
	gchar    *project;
	gchar    *directory;
	gchar    *branch;
	gchar    *provider;
	gchar    *native_id;
	gchar    *links;
	gchar    *body;
	gint64    updated;
	gint64    until;
	gint      lifecycle;
	gint      wake_to;
	gboolean  native;
	gboolean  waiting;
	gboolean  unread;
	gboolean  shadowed;     /* a session one of our threads came from */

	/* The scan's own. */
	gchar    *folded[N_COLS];
	guint     n_words;
} Doc;

typedef struct
{
	gchar *provider;
	gchar *root;
} NativeRoot;

struct _AiThreadIndex
{
	GObject parent_instance;

	gchar      *directory;     /* the store's */
	gchar      *path;
	gboolean    force_scan;
	GPtrArray  *roots;         /* NativeRoot */
	GMutex      update_lock;   /* one update at a time */
	GMutex      search_lock;   /* @reader, or @docs */
	GHashTable *docs;          /* the scan's: key -> Doc */
#ifdef AI_HAVE_SQLITE
	sqlite3    *writer;
	sqlite3    *reader;
#endif
};

/**
 * AiThreadIndex:
 *
 * Search by title, branch, project, link and text.
 */
G_DEFINE_FINAL_TYPE(AiThreadIndex, ai_thread_index, G_TYPE_OBJECT)

enum { PROP_0, PROP_FULL_TEXT, N_PROPS };
static GParamSpec *properties[N_PROPS];

static void
doc_free(gpointer data)
{
	Doc *doc = data;
	guint i;

	g_free(doc->key);
	g_free(doc->stamp);
	g_free(doc->id);
	g_free(doc->path);
	g_free(doc->title);
	g_free(doc->project);
	g_free(doc->directory);
	g_free(doc->branch);
	g_free(doc->provider);
	g_free(doc->native_id);
	g_free(doc->links);
	g_free(doc->body);

	for (i = 0; i < N_COLS; i++)
		g_free(doc->folded[i]);

	g_free(doc);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Doc, doc_free)

static void
root_free(gpointer data)
{
	NativeRoot *root = data;

	g_free(root->provider);
	g_free(root->root);
	g_free(root);
}

/* Keep the end of @body, from the start of a line. */
static gchar *
take_end(GString *body, gsize limit)
{
	gchar *text = g_string_free(body, FALSE);
	gsize length = strlen(text);
	const gchar *start;
	gchar *kept;

	if (length <= limit)
		return text;

	start = strchr(text + length - limit, '\n');
	start = start != NULL ? start : g_utf8_find_next_char(text + length - limit, NULL);
	kept = g_strdup(start);
	g_free(text);
	return kept;
}

/* Words already in the document are not put in twice: a prompt is in the
 * file as what was sent and as what was shown. */
static void
add_words(GString *body, GHashTable *seen, const gchar *text)
{
	guint hash;

	if (text == NULL || text[0] == '\0')
		return;

	hash = g_str_hash(text) ^ (guint)strlen(text);

	if (!g_hash_table_add(seen, GUINT_TO_POINTER(hash)))
		return;

	g_string_append(body, text);
	g_string_append_c(body, '\n');
}

static gchar *
read_body(const gchar *path)
{
	g_autofree gchar *text = NULL;
	g_autoptr(GHashTable) seen = g_hash_table_new(NULL, NULL);
	GString *body = g_string_new(NULL);
	const gchar *line;
	const gchar *end;
	gsize length = 0;

	text = ai_store_read_file(path, TRANSCRIPT_MAX, &length, NULL);

	for (line = text, end = text + length; line != NULL && line < end;)
	{
		const gchar *newline = memchr(line, '\n', (gsize)(end - line));
		gsize size = (gsize)((newline != NULL ? newline : end) - line);
		g_autoptr(JsonParser) parser = json_parser_new();

		if (size > 0 && g_utf8_validate(line, (gssize)size, NULL)
		    && json_parser_load_from_data(parser, line, (gssize)size, NULL))
		{
			JsonObject *object = ai_json_root_object(parser);
			JsonObject *block = ai_json_get_object(object, "block");
			JsonArray *content = ai_json_get_array(
				ai_json_get_object(object, "message"), "content");
			guint i;

			/* Reasoning is not something anybody said. */
			if (block != NULL && !g_str_equal(
			        ai_json_get_string(block, "kind", ""), "thinking"))
				add_words(body, seen, ai_json_get_string(block, "text", NULL));

			for (i = 0; content != NULL && i < json_array_get_length(content); i++)
			{
				JsonObject *part = ai_json_array_get_object(content, i);

				if (g_str_equal(ai_json_get_string(part, "type", ""), "text"))
					add_words(body, seen, ai_json_get_string(part, "text", NULL));
			}
		}

		line += size + 1;
	}

	return take_end(body, BODY_MAX);
}

static Doc *
make_thread_doc(const gchar *directory, const gchar *id)
{
	g_autofree gchar *name = g_strconcat(id, ".json", NULL);
	g_autofree gchar *lines = g_strconcat(id, ".jsonl", NULL);
	g_autofree gchar *record_path = g_build_filename(directory, name, NULL);
	g_autofree gchar *lines_path = g_build_filename(directory, lines, NULL);
	g_autoptr(JsonNode) record = ai_store_read_json(record_path, RECORD_MAX, NULL);
	g_autoptr(AiThread) thread = NULL;
	g_autoptr(GString) links = g_string_new(NULL);
	gint64 since;
	const gchar *title;
	Doc *doc = g_new0(Doc, 1);
	guint i;

	/* Without its record a thread is still searched by what was said. */
	if (record == NULL)
	{
		record = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(record, json_object_new());
	}

	thread = ai_thread_new_from_record(id, g_steal_pointer(&record), FALSE);
	title = ai_thread_get_field(thread, "title");

	for (i = 0; i < ai_thread_get_n_links(thread); i++)
	{
		const gchar *url;
		const gchar *name_of;

		ai_thread_get_link(thread, i, &url, NULL, &name_of, NULL);
		g_string_append_printf(links, "%s %s\n", url,
		                       name_of != NULL ? name_of : "");
	}

	doc->id = g_strdup(id);
	doc->title = g_strdup(title != NULL ? title : "");
	doc->project = g_strdup(ai_thread_get_field(thread, "project"));
	doc->directory = g_strdup(ai_thread_get_field(thread, "directory"));
	doc->branch = g_strdup(ai_thread_get_field(thread, "branch"));
	doc->provider = g_strdup(ai_thread_get_field(thread, "provider"));
	doc->native_id = g_strdup(ai_thread_get_field(thread, "native-session-id"));
	doc->links = g_strdup(links->str);
	doc->body = read_body(lines_path);
	doc->updated = ai_thread_get_updated(thread);
	doc->lifecycle = (gint)ai_thread_get_lifecycle_details(thread, &since,
		&doc->until, NULL);
	/* What a snooze that is over goes back to. */
	doc->wake_to = doc->lifecycle == AI_THREAD_SNOOZED && doc->until > 0
		? (gint)ai_thread_get_lifecycle(thread, G_MAXINT64)
		: (gint)AI_THREAD_ACTIVE;
	doc->waiting = g_strcmp0(ai_thread_get_field(thread, "status"), "INPUT") == 0;
	doc->unread = ai_thread_get_unread(thread);
	return doc;
}

static Doc *
make_native_doc(AiNativeSessionInfo *info)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(AiNativeSession) session = ai_native_session_info_read(info, &error);
	g_autoptr(GHashTable) seen = g_hash_table_new(NULL, NULL);
	GString *body = g_string_new(NULL);
	const gchar *title = ai_native_session_info_get_title(info);
	Doc *doc = g_new0(Doc, 1);
	guint i;

	if (session == NULL)
		g_debug("index: %s", error->message);

	for (i = 0; session != NULL && i < ai_native_session_get_n_items(session); i++)
	{
		AiNativeItemKind kind;
		const gchar *text;

		ai_native_session_get_item(session, i, &kind, &text, NULL, NULL, NULL,
		                           NULL);

		if (kind <= AI_NATIVE_ITEM_ASSISTANT)
			add_words(body, seen, text);
	}

	doc->native = TRUE;
	doc->id = g_strdup(ai_native_session_info_get_session_id(info));
	doc->native_id = g_strdup(doc->id);
	doc->path = g_strdup(ai_native_session_info_get_path(info));
	doc->title = g_strdup(title != NULL ? title : "");
	doc->directory = g_strdup(ai_native_session_info_get_directory(info));
	doc->project = g_strdup(doc->directory);
	doc->provider = g_strdup(ai_native_session_info_get_provider(info));
	doc->updated = ai_native_session_info_get_updated(info);
	doc->lifecycle = AI_THREAD_ACTIVE;
	doc->wake_to = AI_THREAD_ACTIVE;
	doc->body = take_end(body, BODY_MAX);
	return doc;
}

/* ================================================================
 * What is on disk, and what has changed
 * ================================================================ */

typedef struct
{
	gchar               *key;
	gchar               *stamp;
	gint64               changed;    /* newest first */
	gchar               *id;         /* a thread, or ... */
	AiNativeSessionInfo *info;       /* ... somebody else's session */
} Source;

static void
source_free(gpointer data)
{
	Source *source = data;

	g_free(source->key);
	g_free(source->stamp);
	g_free(source->id);
	g_clear_object(&source->info);
	g_free(source);
}

static gint
newest_source(gconstpointer a, gconstpointer b)
{
	const Source *left = *(Source * const *)a;
	const Source *right = *(Source * const *)b;

	return left->changed > right->changed ? -1
		: left->changed < right->changed ? 1 : g_strcmp0(left->key, right->key);
}

static void
add_stat(GString *stamp, const gchar *directory, const gchar *id,
         const gchar *suffix, gint64 *changed)
{
	g_autofree gchar *name = g_strconcat(id, suffix, NULL);
	g_autofree gchar *path = g_build_filename(directory, name, NULL);
	struct stat status;

	if (lstat(path, &status) != 0)
	{
		g_string_append(stamp, "-;");
		return;
	}

	/* The inode too: a record is replaced, and can be replaced twice in one
	 * tick of the clock by one of the same size. */
	g_string_append_printf(stamp, "%" G_GINT64_FORMAT ".%09ld.%" G_GINT64_FORMAT
		".%" G_GUINT64_FORMAT ";", (gint64)status.st_mtim.tv_sec,
		(glong)status.st_mtim.tv_nsec, (gint64)status.st_size,
		(guint64)status.st_ino);
	*changed = MAX(*changed, (gint64)status.st_mtim.tv_sec * G_USEC_PER_SEC
		+ status.st_mtim.tv_nsec / 1000);
}

static GPtrArray *
find_sources(AiThreadIndex *self, GPtrArray *roots, GCancellable *cancellable,
             GError **error)
{
	g_autoptr(GPtrArray) sources = g_ptr_array_new_with_free_func(source_free);
	g_autoptr(GHashTable) ids = g_hash_table_new_full(g_str_hash, g_str_equal,
		g_free, NULL);
	g_autoptr(GDir) dir = g_dir_open(self->directory, 0, NULL);
	GHashTableIter iter;
	gpointer id;
	const gchar *name;
	guint i;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		const gchar *suffix = g_str_has_suffix(name, ".json") ? ".json"
			: g_str_has_suffix(name, ".jsonl") ? ".jsonl" : NULL;
		g_autofree gchar *stem = suffix != NULL
			? g_strndup(name, strlen(name) - strlen(suffix)) : NULL;

		if (ai_store_id_is_valid(stem))
			g_hash_table_add(ids, g_steal_pointer(&stem));
	}

	g_hash_table_iter_init(&iter, ids);

	while (g_hash_table_iter_next(&iter, &id, NULL))
	{
		GString *stamp = g_string_new(NULL);
		Source *source = g_new0(Source, 1);

		add_stat(stamp, self->directory, id, ".json", &source->changed);
		add_stat(stamp, self->directory, id, ".jsonl", &source->changed);
		source->key = g_strconcat("thread\n", id, NULL);
		source->stamp = g_string_free(stamp, FALSE);
		source->id = g_strdup(id);
		g_ptr_array_add(sources, source);
	}

	for (i = 0; i < roots->len; i++)
	{
		NativeRoot *root = g_ptr_array_index(roots, i);
		g_autoptr(GError) local = NULL;
		GList *list = ai_native_session_list(root->provider, root->root, NULL, 0,
		                                     cancellable, &local);
		GList *item;

		if (local != NULL)
		{
			if (g_cancellable_set_error_if_cancelled(cancellable, error))
				return NULL;

			g_debug("index: %s: %s", root->provider, local->message);
			continue;
		}

		for (item = list; item != NULL; item = item->next)
		{
			Source *source = g_new0(Source, 1);

			source->info = item->data;
			source->changed = ai_native_session_info_get_updated(item->data);
			source->key = g_strdup_printf("native\n%s\n%s", root->provider,
				ai_native_session_info_get_session_id(item->data));
			source->stamp = g_strdup_printf("%" G_GINT64_FORMAT ".%"
				G_GUINT64_FORMAT, source->changed,
				ai_native_session_info_get_size(item->data));
			g_ptr_array_add(sources, source);
		}

		g_list_free(list);
	}

	g_ptr_array_sort(sources, newest_source);
	return g_steal_pointer(&sources);
}

static Doc *
make_doc(AiThreadIndex *self, Source *source)
{
	Doc *doc = source->id != NULL
		? make_thread_doc(self->directory, source->id)
		: make_native_doc(source->info);

	doc->key = g_strdup(source->key);
	doc->stamp = g_strdup(source->stamp);
	return doc;
}

static void
facts_of(const Doc *doc, AiQueryFacts *facts)
{
	facts->project = doc->project;
	facts->directory = doc->directory;
	facts->provider = doc->provider;
	facts->updated = doc->updated;
	facts->until = doc->until;
	facts->lifecycle = doc->lifecycle;
	facts->wake_to = doc->wake_to;
	facts->waiting = doc->waiting;
	facts->unread = doc->unread;
}

static AiThreadHit *
make_hit(AiThreadQuery *query, const Doc *doc, const gchar *body)
{
	AiThreadHit *hit = g_object_new(AI_TYPE_THREAD_HIT, NULL);

	hit->id = g_strdup(doc->id);
	hit->source = g_strdup(doc->native ? "native" : "thread");
	hit->title = g_strdup(doc->title != NULL ? doc->title : "");
	hit->project = g_strdup(doc->project != NULL ? doc->project : doc->directory);
	hit->branch = g_strdup(doc->branch);
	hit->provider = g_strdup(doc->provider);
	hit->path = g_strdup(doc->path);
	hit->updated = doc->updated;
	hit->title_spans = ai_thread_query_spans(query, hit->title, 16);
	hit->snippet = ai_thread_query_snippet(query, body != NULL ? body : "",
	                                       &hit->snippet_spans);
	return hit;
}

/* ================================================================
 * The scan
 * ================================================================ */

static void
fold_doc(Doc *doc, gsize body_limit)
{
	const gchar *columns[N_COLS];
	guint i;

	columns[COL_TITLE] = doc->title;
	columns[COL_BRANCH] = doc->branch;
	columns[COL_PROJECT] = doc->project;
	columns[COL_LINKS] = doc->links;
	columns[COL_BODY] = doc->body;
	doc->n_words = 0;

	for (i = 0; i < N_COLS; i++)
	{
		const gchar *text = columns[i];
		guint n = 0;

		if (i == COL_BODY && text != NULL && strlen(text) > body_limit)
			text = body_limit == 0 ? NULL
				: g_utf8_find_next_char(text + strlen(text) - body_limit, NULL);

		doc->folded[i] = ai_query_fold_text(text, G_MAXSIZE, &n);
		doc->n_words += n;
	}

	/* The snippet reads the file again: twice the text is not worth it. */
	g_clear_pointer(&doc->body, g_free);
}

/* Which native sessions one of our threads already is. */
static void
shadow_docs(GHashTable *docs)
{
	g_autoptr(GHashTable) ours = g_hash_table_new(g_str_hash, g_str_equal);
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, docs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (!((Doc *)value)->native && ((Doc *)value)->native_id != NULL)
			g_hash_table_add(ours, ((Doc *)value)->native_id);

	g_hash_table_iter_init(&iter, docs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (((Doc *)value)->native)
			((Doc *)value)->shadowed =
				g_hash_table_contains(ours, ((Doc *)value)->native_id);
}

static gint
scan_update(AiThreadIndex *self, GPtrArray *sources, GCancellable *cancellable,
            GError **error)
{
	g_autoptr(GHashTable) present = g_hash_table_new(g_str_hash, g_str_equal);
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	gsize total = 0;
	gint changed = 0;
	guint i;

	for (i = 0; i < sources->len; i++)
	{
		Source *source = g_ptr_array_index(sources, i);
		Doc *known;
		Doc *doc;
		gboolean same;
		guint c;

		g_hash_table_add(present, source->key);

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
			return -1;

		/* Only this thread writes @docs, so reading it needs no lock. */
		known = g_hash_table_lookup(self->docs, source->key);
		same = known != NULL && g_str_equal(known->stamp, source->stamp);

		if (!same)
		{
			doc = make_doc(self, source);
			fold_doc(doc, total < SCAN_TOTAL_MAX ? SCAN_BODY_MAX : 0);
			g_mutex_lock(&self->search_lock);
			g_hash_table_replace(self->docs, doc->key, doc);
			g_mutex_unlock(&self->search_lock);
			known = doc;
			changed++;
		}

		for (c = 0; c < N_COLS; c++)
			total += strlen(known->folded[c]);
	}

	g_mutex_lock(&self->search_lock);
	g_hash_table_iter_init(&iter, self->docs);

	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		if (!g_hash_table_contains(present, key))
		{
			g_hash_table_iter_remove(&iter);
			changed++;
		}
	}

	if (changed > 0)
		shadow_docs(self->docs);

	g_mutex_unlock(&self->search_lock);
	return changed;
}

typedef struct
{
	const Doc *doc;
	gdouble    score;
	gdouble   *frequency;    /* one per term */
} Ranked;

static gint
best_first(gconstpointer a, gconstpointer b)
{
	const Ranked *left = a;
	const Ranked *right = b;

	if (left->score != right->score)
		return left->score < right->score ? -1 : 1;

	if (left->doc->updated != right->doc->updated)
		return left->doc->updated > right->doc->updated ? -1 : 1;

	return g_strcmp0(left->doc->key, right->doc->key);
}

/*
 * FTS5's bm25(), which the SQLite search uses: k1 1.2, b 0.75, a term's
 * frequency weighted by column, and lower is better.
 */
static GList *
scan_search(AiThreadIndex *self, AiThreadQuery *query, guint limit,
            GCancellable *cancellable, GError **error)
{
	g_autoptr(GArray) ranked = g_array_new(FALSE, FALSE, sizeof(Ranked));
	g_autofree guint *in_docs = NULL;
	g_autofree gdouble *frequencies = NULL;
	GHashTableIter iter;
	gpointer value;
	guint n_terms = query->terms->len;
	guint n_docs;
	guint64 words = 0;
	gdouble average;
	gint64 now = g_get_real_time();
	GList *hits = NULL;
	guint taken = 0;
	guint i;

	g_mutex_lock(&self->search_lock);
	n_docs = g_hash_table_size(self->docs);
	in_docs = g_new0(guint, MAX(n_terms, 1));
	frequencies = g_new0(gdouble, (gsize)MAX(n_terms, 1) * MAX(n_docs, 1));
	g_hash_table_iter_init(&iter, self->docs);

	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		const Doc *doc = value;
		Ranked entry;
		guint t;
		gboolean all = TRUE;

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
		{
			g_mutex_unlock(&self->search_lock);
			return NULL;
		}

		entry.doc = doc;
		entry.score = 0;
		entry.frequency = frequencies + (gsize)ranked->len * MAX(n_terms, 1);
		words += doc->n_words;

		for (t = 0; t < n_terms; t++)
		{
			guint c;

			entry.frequency[t] = 0;

			for (c = 0; c < N_COLS; c++)
				entry.frequency[t] += weights[c] * ai_query_count(
					g_ptr_array_index(query->terms, t), doc->folded[c]);

			if (entry.frequency[t] > 0)
				in_docs[t]++;
			else
				all = FALSE;
		}

		if (all)
			g_array_append_val(ranked, entry);
	}

	average = n_docs > 0 ? (gdouble)words / n_docs : 1;

	for (i = 0; i < ranked->len; i++)
	{
		Ranked *entry = &g_array_index(ranked, Ranked, i);
		guint t;

		for (t = 0; t < n_terms; t++)
		{
			gdouble idf = log((n_docs - in_docs[t] + 0.5) / (in_docs[t] + 0.5));
			gdouble f = entry->frequency[t];

			entry->score -= MAX(idf, 1e-6) * (f * 2.2)
				/ (f + 1.2 * (0.25 + 0.75 * entry->doc->n_words / MAX(average, 1)));
		}
	}

	g_array_sort(ranked, best_first);

	for (i = 0; i < ranked->len && taken < limit; i++)
	{
		const Doc *doc = g_array_index(ranked, Ranked, i).doc;
		AiQueryFacts facts;

		facts_of(doc, &facts);

		if (!doc->shadowed && ai_thread_query_accepts(query, &facts, now))
		{
			g_autofree gchar *name = g_strconcat(doc->id, ".jsonl", NULL);
			g_autofree gchar *path = doc->native ? NULL
				: g_build_filename(self->directory, name, NULL);
			g_autofree gchar *body = NULL;

			/* A native session is not read again for its snippet; its own
			 * words, folded, are still its words. */
			body = path != NULL ? read_body(path)
				: g_strdup(doc->folded[COL_BODY]);
			hits = g_list_prepend(hits, make_hit(query, doc, body));
			taken++;
		}
	}

	g_mutex_unlock(&self->search_lock);
	return g_list_reverse(hits);
}

/* ================================================================
 * SQLite
 * ================================================================ */

#ifdef AI_HAVE_SQLITE

static const gchar *schema =
	"CREATE TABLE IF NOT EXISTS docs ("
	" rowid INTEGER PRIMARY KEY, key TEXT UNIQUE NOT NULL, stamp TEXT NOT NULL,"
	" id TEXT, path TEXT, title TEXT, project TEXT, directory TEXT, branch TEXT,"
	" provider TEXT, native_id TEXT, updated INTEGER, until INTEGER,"
	" lifecycle INTEGER, wake_to INTEGER, native INTEGER, waiting INTEGER,"
	" unread INTEGER, shadowed INTEGER NOT NULL DEFAULT 0);"
	"CREATE INDEX IF NOT EXISTS docs_updated ON docs(updated DESC);"
	"CREATE VIRTUAL TABLE IF NOT EXISTS words USING fts5("
	" title, branch, project, links, body,"
	" tokenize=\"unicode61 remove_diacritics 2\", prefix='2 3');";

#define DOC_COLUMNS "d.key, d.id, d.path, d.title, d.project, d.directory," \
	" d.branch, d.provider, d.updated, d.until, d.lifecycle, d.wake_to," \
	" d.native, d.waiting, d.unread, d.rowid"

static void
close_databases(AiThreadIndex *self)
{
	g_clear_pointer(&self->writer, ai_sqlite_close);
	g_clear_pointer(&self->reader, ai_sqlite_close);
}

static void
delete_database(AiThreadIndex *self)
{
	static const gchar *const suffixes[] = { "", "-wal", "-shm" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(suffixes); i++)
	{
		g_autofree gchar *path = g_strconcat(self->path, suffixes[i], NULL);

		if (g_unlink(path) != 0 && i == 0)
			g_debug("index: cannot delete %s", path);
	}
}

/*
 * The file as SQLite is to find it: ours alone.  SQLite would make it with
 * the umask, and its -wal and -shm, which hold what people wrote too, get
 * the mode the database has when they are made.
 *
 * One that is there is never opened here: closing it would drop the locks
 * SQLite holds on it in this process.
 */
static gboolean
make_private(const gchar *path)
{
	static const gchar *const suffixes[] = { "", "-wal", "-shm" };
	gint fd = g_open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	guint i;

	if (fd >= 0)
		close(fd);

	for (i = 0; i < G_N_ELEMENTS(suffixes); i++)
	{
		g_autofree gchar *file = g_strconcat(path, suffixes[i], NULL);
		GStatBuf status;

		if (g_lstat(file, &status) != 0)
		{
			if (i == 0)
				return FALSE;
			continue;
		}

		if (!S_ISREG(status.st_mode)
		    || ((status.st_mode & 0077) != 0 && g_chmod(file, 0600) != 0))
		{
			g_debug("index: %s is not a file of ours alone", file);
			return FALSE;
		}
	}

	return TRUE;
}

static sqlite3 *
open_database(const gchar *path)
{
	sqlite3 *db = NULL;

	if (!make_private(path))
		return NULL;
	if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE
	        | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK)
	{
		ai_sqlite_close(db);
		return NULL;
	}

	sqlite3_busy_timeout(db, 5000);
	sqlite3_limit(db, SQLITE_LIMIT_LENGTH, AI_SQLITE_MAX_ROW);

	/* A cache: what a power cut loses is made again. */
	if (sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=OFF;",
	                 NULL, NULL, NULL) != SQLITE_OK)
	{
		ai_sqlite_close(db);
		return NULL;
	}

	return db;
}

static gint
user_version(sqlite3 *db)
{
	g_autoptr(sqlite3_stmt) statement = NULL;

	return sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &statement, NULL)
			== SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW
		? sqlite3_column_int(statement, 0) : -1;
}

/*
 * Open both ends, making the file again when it is not one of ours.
 * Called with both locks held.  FALSE when this SQLite has no FTS5, or the
 * cache directory cannot be written.
 */
static gboolean
ensure_open(AiThreadIndex *self)
{
	g_autofree gchar *folder = g_path_get_dirname(self->path);
	guint attempt;

	if (self->writer != NULL && self->reader != NULL)
		return TRUE;

	if (!ai_store_make_directory(folder, NULL))
		return FALSE;

	for (attempt = 0; attempt < 2; attempt++)
	{
		g_autofree gchar *stamp = g_strdup_printf("PRAGMA user_version=%d;",
		                                          INDEX_VERSION);
		gint version;

		close_databases(self);
		self->writer = open_database(self->path);
		version = self->writer != NULL ? user_version(self->writer) : -1;

		if ((version == 0 || version == INDEX_VERSION)
		    && sqlite3_exec(self->writer, "BEGIN IMMEDIATE", NULL, NULL, NULL)
		        == SQLITE_OK
		    && sqlite3_exec(self->writer, schema, NULL, NULL, NULL) == SQLITE_OK
		    && sqlite3_exec(self->writer, stamp, NULL, NULL, NULL) == SQLITE_OK
		    && sqlite3_exec(self->writer, "COMMIT", NULL, NULL, NULL) == SQLITE_OK
		    && (self->reader = open_database(self->path)) != NULL)
		{
			return TRUE;
		}

		g_debug("index: making %s again: %s", self->path,
		        self->writer != NULL ? sqlite3_errmsg(self->writer)
		                             : "it cannot be opened");
		close_databases(self);
		delete_database(self);
	}

	return FALSE;
}

static void
bind_text(sqlite3_stmt *statement, gint position, const gchar *text)
{
	sqlite3_bind_text(statement, position, text, -1, SQLITE_TRANSIENT);
}

static gboolean
run(sqlite3_stmt *statement)
{
	gboolean ok = sqlite3_step(statement) == SQLITE_DONE;

	sqlite3_reset(statement);
	sqlite3_clear_bindings(statement);
	return ok;
}

static gboolean
sql_write_doc(sqlite3 *db, sqlite3_stmt *drop_words, sqlite3_stmt *drop,
              sqlite3_stmt *add, sqlite3_stmt *add_row, const Doc *doc)
{
	gint64 row;

	bind_text(drop_words, 1, doc->key);
	bind_text(drop, 1, doc->key);

	if (!run(drop_words) || !run(drop))
		return FALSE;

	bind_text(add, 1, doc->key);
	bind_text(add, 2, doc->stamp);
	bind_text(add, 3, doc->id);
	bind_text(add, 4, doc->path);
	bind_text(add, 5, doc->title);
	bind_text(add, 6, doc->project);
	bind_text(add, 7, doc->directory);
	bind_text(add, 8, doc->branch);
	bind_text(add, 9, doc->provider);
	bind_text(add, 10, doc->native_id);
	sqlite3_bind_int64(add, 11, doc->updated);
	sqlite3_bind_int64(add, 12, doc->until);
	sqlite3_bind_int(add, 13, doc->lifecycle);
	sqlite3_bind_int(add, 14, doc->wake_to);
	sqlite3_bind_int(add, 15, doc->native);
	sqlite3_bind_int(add, 16, doc->waiting);
	sqlite3_bind_int(add, 17, doc->unread);

	if (!run(add))
		return FALSE;

	row = sqlite3_last_insert_rowid(db);
	sqlite3_bind_int64(add_row, 1, row);
	bind_text(add_row, 2, doc->title);
	bind_text(add_row, 3, doc->branch);
	bind_text(add_row, 4, doc->project);
	bind_text(add_row, 5, doc->links);
	bind_text(add_row, 6, doc->body);
	return run(add_row);
}

/* -1 with @error on failure.  What was done before a cancellation stays. */
static gint
sql_update(AiThreadIndex *self, GPtrArray *sources, GCancellable *cancellable,
           GError **error)
{
	sqlite3 *db = self->writer;
	g_autoptr(GHashTable) known = g_hash_table_new_full(g_str_hash, g_str_equal,
		g_free, g_free);
	g_autoptr(sqlite3_stmt) list = NULL;
	g_autoptr(sqlite3_stmt) drop_words = NULL;
	g_autoptr(sqlite3_stmt) drop = NULL;
	g_autoptr(sqlite3_stmt) add = NULL;
	g_autoptr(sqlite3_stmt) add_row = NULL;
	GHashTableIter iter;
	gpointer key;
	gboolean in_transaction = FALSE;
	gint changed = 0;
	guint i;
	gint status;

#define PREPARE(sql, out) (sqlite3_prepare_v2(db, sql, -1, out, NULL) == SQLITE_OK)
	if (!PREPARE("SELECT key, stamp FROM docs", &list)
	    || !PREPARE("DELETE FROM words WHERE rowid ="
	                " (SELECT rowid FROM docs WHERE key = ?1)", &drop_words)
	    || !PREPARE("DELETE FROM docs WHERE key = ?1", &drop)
	    || !PREPARE("INSERT INTO docs (key, stamp, id, path, title, project,"
	                " directory, branch, provider, native_id, updated, until,"
	                " lifecycle, wake_to, native, waiting, unread) VALUES"
	                " (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17)",
	                &add)
	    || !PREPARE("INSERT INTO words (rowid, title, branch, project, links,"
	                " body) VALUES (?1,?2,?3,?4,?5,?6)", &add_row))
		goto failed;
#undef PREPARE

	while ((status = sqlite3_step(list)) == SQLITE_ROW)
		g_hash_table_insert(known,
			g_strdup((const gchar *)sqlite3_column_text(list, 0)),
			g_strdup((const gchar *)sqlite3_column_text(list, 1)));

	if (status != SQLITE_DONE)
		goto failed;

	for (i = 0; i < sources->len; i++)
	{
		Source *source = g_ptr_array_index(sources, i);
		g_autoptr(Doc) doc = NULL;
		gboolean same = g_strcmp0(g_hash_table_lookup(known, source->key),
		                          source->stamp) == 0;

		g_hash_table_remove(known, source->key);

		if (same)
			continue;

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
		{
			if (in_transaction)
				sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
			return -1;
		}

		doc = make_doc(self, source);

		if (!in_transaction
		    && sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
			goto failed;

		in_transaction = TRUE;

		if (!sql_write_doc(db, drop_words, drop, add, add_row, doc))
			goto failed;

		changed++;

		/* Another process may be waiting to write, and a search sees what
		 * has been committed. */
		if (changed % COMMIT_EVERY == 0)
		{
			if (sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK)
				goto failed;
			in_transaction = FALSE;
		}
	}

	g_hash_table_iter_init(&iter, known);

	while (g_hash_table_iter_next(&iter, &key, NULL))
	{
		if (!in_transaction
		    && sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
			goto failed;

		in_transaction = TRUE;
		bind_text(drop_words, 1, key);
		bind_text(drop, 1, key);

		if (!run(drop_words) || !run(drop))
			goto failed;

		changed++;
	}

	if (changed > 0 && sqlite3_exec(db,
		"UPDATE docs SET shadowed = native_id IN"
		" (SELECT native_id FROM docs WHERE NOT native AND native_id IS NOT NULL)"
		" WHERE native", NULL, NULL, NULL) != SQLITE_OK)
		goto failed;

	if (in_transaction && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK)
		goto failed;

	return changed;

failed:
	ai_sqlite_error(db, cancellable, "the search index", error);

	if (sqlite3_get_autocommit(db) == 0)
		sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);

	return -1;
}

static gchar *
column(sqlite3_stmt *statement, gint position)
{
	const gchar *text = (const gchar *)sqlite3_column_text(statement, position);

	return text != NULL ? g_utf8_make_valid(text, -1) : NULL;
}

static GList *
sql_search(AiThreadIndex *self, AiThreadQuery *query, guint limit,
           GCancellable *cancellable, GError **error)
{
	sqlite3 *db = self->reader;
	g_autofree gchar *match = ai_thread_query_to_match(query);
	g_autofree gchar *sql = NULL;
	g_autoptr(sqlite3_stmt) statement = NULL;
	g_autoptr(sqlite3_stmt) body = NULL;
	GList *hits = NULL;
	guint taken = 0;
	gint64 now = g_get_real_time();
	gint status = SQLITE_OK;

	sql = query->terms->len > 0
		? g_strdup_printf("SELECT " DOC_COLUMNS ", bm25(words, %g, %g, %g, %g, %g)"
			" AS score FROM words JOIN docs d ON d.rowid = words.rowid"
			" WHERE words MATCH ?1 AND NOT d.shadowed"
			" ORDER BY score, d.updated DESC, d.key", weights[0], weights[1],
			weights[2], weights[3], weights[4])
		: g_strdup("SELECT " DOC_COLUMNS " FROM docs d WHERE NOT d.shadowed"
			" ORDER BY d.updated DESC, d.key");

	ai_sqlite_set_cancellable(db, cancellable);

	if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK
	    || sqlite3_prepare_v2(db, "SELECT body FROM words WHERE rowid = ?1", -1,
	                          &body, NULL) != SQLITE_OK)
	{
		status = SQLITE_ERROR;
	}
	else if (query->terms->len > 0)
	{
		bind_text(statement, 1, match);
	}

	while (status != SQLITE_ERROR && taken < limit
	       && (status = sqlite3_step(statement)) == SQLITE_ROW)
	{
		g_autoptr(Doc) doc = g_new0(Doc, 1);
		g_autofree gchar *text = NULL;
		AiQueryFacts facts;

		doc->key = column(statement, 0);
		doc->id = column(statement, 1);
		doc->path = column(statement, 2);
		doc->title = column(statement, 3);
		doc->project = column(statement, 4);
		doc->directory = column(statement, 5);
		doc->branch = column(statement, 6);
		doc->provider = column(statement, 7);
		doc->updated = sqlite3_column_int64(statement, 8);
		doc->until = sqlite3_column_int64(statement, 9);
		doc->lifecycle = sqlite3_column_int(statement, 10);
		doc->wake_to = sqlite3_column_int(statement, 11);
		doc->native = sqlite3_column_int(statement, 12);
		doc->waiting = sqlite3_column_int(statement, 13);
		doc->unread = sqlite3_column_int(statement, 14);
		facts_of(doc, &facts);

		if (!ai_thread_query_accepts(query, &facts, now))
			continue;

		sqlite3_bind_int64(body, 1, sqlite3_column_int64(statement, 15));

		if (sqlite3_step(body) == SQLITE_ROW)
			text = column(body, 0);

		sqlite3_reset(body);
		hits = g_list_prepend(hits, make_hit(query, doc, text));
		taken++;
	}

	if (status != SQLITE_ROW && status != SQLITE_DONE && status != SQLITE_OK)
	{
		ai_sqlite_error(db, cancellable, "the search index", error);
		g_list_free_full(hits, g_object_unref);
		hits = NULL;
	}

	ai_sqlite_set_cancellable(db, NULL);
	return g_list_reverse(hits);
}

#endif /* AI_HAVE_SQLITE */

/* ================================================================
 * Both
 * ================================================================ */

/* TRUE when the search goes through SQLite.  Falls back for good, in this
 * process, when that turns out not to be possible. */
static gboolean
use_sqlite(AiThreadIndex *self)
{
	gboolean ready = FALSE;

#ifdef AI_HAVE_SQLITE
	g_mutex_lock(&self->search_lock);

	if (!self->force_scan)
	{
		ready = ensure_open(self);
		self->force_scan = !ready;
	}

	g_mutex_unlock(&self->search_lock);
#endif

	return ready;
}

static gint
update(AiThreadIndex *self, GPtrArray *roots, GCancellable *cancellable,
       GError **error)
{
	g_autoptr(GPtrArray) sources = NULL;
	gint changed = -1;

	g_mutex_lock(&self->update_lock);
	sources = find_sources(self, roots, cancellable, error);

	if (sources == NULL)
	{
		g_mutex_unlock(&self->update_lock);
		return -1;
	}

	if (use_sqlite(self))
	{
#ifdef AI_HAVE_SQLITE
		g_autoptr(GError) local = NULL;

		changed = sql_update(self, sources, cancellable, &local);

		/* Damaged after it was opened: once more from nothing. */
		if (changed < 0 && !g_error_matches(local, G_IO_ERROR,
		                                    G_IO_ERROR_CANCELLED))
		{
			gint code = sqlite3_errcode(self->writer) & 0xff;

			if (code != SQLITE_BUSY && code != SQLITE_FULL)
			{
				g_mutex_lock(&self->search_lock);
				close_databases(self);
				delete_database(self);
				g_mutex_unlock(&self->search_lock);
				g_clear_error(&local);

				if (use_sqlite(self))
					changed = sql_update(self, sources, cancellable, &local);
				else
					changed = scan_update(self, sources, cancellable, &local);
			}
		}

		if (local != NULL)
			g_propagate_error(error, g_steal_pointer(&local));
#endif
	}
	else
	{
		changed = scan_update(self, sources, cancellable, error);
	}

	g_mutex_unlock(&self->update_lock);
	return changed;
}

static GList *
search(AiThreadIndex *self, const gchar *text, guint limit,
       GCancellable *cancellable, GError **error)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(AiThreadQuery) query = ai_thread_query_parse(text, now);
	GList *hits = NULL;

	limit = limit == 0 ? HIT_LIMIT : MIN(limit, HIT_LIMIT);

	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;

	if (!use_sqlite(self))
		return scan_search(self, query, limit, cancellable, error);

#ifdef AI_HAVE_SQLITE
	g_mutex_lock(&self->search_lock);

	if (self->reader != NULL)
		hits = sql_search(self, query, limit, cancellable, error);

	g_mutex_unlock(&self->search_lock);
#endif
	return hits;
}

static GPtrArray *
copy_roots(AiThreadIndex *self)
{
	GPtrArray *copy = g_ptr_array_new_with_free_func(root_free);
	guint i;

	for (i = 0; i < self->roots->len; i++)
	{
		NativeRoot *from = g_ptr_array_index(self->roots, i);
		NativeRoot *to = g_new0(NativeRoot, 1);

		to->provider = g_strdup(from->provider);
		to->root = g_strdup(from->root);
		g_ptr_array_add(copy, to);
	}

	return copy;
}

/**
 * ai_thread_index_new:
 * @store: the threads to search
 * @path: (nullable): the database, or %NULL for one named after the store
 *   under `$XDG_CACHE_HOME/ai-glib`
 *
 * A search over @store. Nothing is read until the first update or search.
 * The database is a cache and may be deleted at any time. In a build
 * without sqlite3 there is none, and the threads are read into memory by
 * the first update of each process instead.
 *
 * Returns: (transfer full): a new index
 */
AiThreadIndex *
ai_thread_index_new(AiThreadStore *store, const gchar *path)
{
	AiThreadIndex *self;

	g_return_val_if_fail(AI_IS_THREAD_STORE(store), NULL);

	self = g_object_new(AI_TYPE_THREAD_INDEX, NULL);
	self->directory = g_strdup(ai_thread_store_get_directory(store));

	if (path != NULL)
	{
		self->path = g_strdup(path);
	}
	else
	{
		g_autofree gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256,
			self->directory, -1);
		g_autofree gchar *name = g_strdup_printf("threads-%.12s.db", sum);

		self->path = g_build_filename(g_get_user_cache_dir(), "ai-glib", name,
		                              NULL);
	}

	return self;
}

/**
 * ai_thread_index_get_full_text:
 * @self: an index
 *
 * Whether searches use SQLite's full-text index. %FALSE in a build without
 * sqlite3, when the SQLite there has no FTS5, when the cache cannot be
 * written, and when #AiThreadIndex:full-text was turned off. The results
 * are in the same order either way; of a very long conversation the scan
 * holds less.
 *
 * Returns: %TRUE for the full-text index
 */
gboolean
ai_thread_index_get_full_text(AiThreadIndex *self)
{
	g_return_val_if_fail(AI_IS_THREAD_INDEX(self), FALSE);

#ifdef AI_HAVE_SQLITE
	return !self->force_scan;
#else
	return FALSE;
#endif
}

/**
 * ai_thread_index_add_native_root:
 * @self: an index
 * @provider: a provider ai_native_session_kind_for_provider() can read
 * @root: its directory, as ai_cli_client_dup_native_session_root() gives it
 *
 * Also searches the sessions another program keeps, read-only. Nothing is
 * read from any of them unless this is called. A session that one of the
 * store's threads continues is found as that thread only. Call it before
 * the first update, from the thread that owns @self.
 */
void
ai_thread_index_add_native_root(
	AiThreadIndex *self,
	const gchar   *provider,
	const gchar   *root
){
	NativeRoot *entry;
	guint i;

	g_return_if_fail(AI_IS_THREAD_INDEX(self));
	g_return_if_fail(provider != NULL && root != NULL);

	for (i = 0; i < self->roots->len; i++)
	{
		entry = g_ptr_array_index(self->roots, i);

		if (g_str_equal(entry->root, root)
		    && g_str_equal(entry->provider, provider))
			return;
	}

	entry = g_new0(NativeRoot, 1);
	entry->provider = g_strdup(provider);
	entry->root = g_strdup(root);
	g_ptr_array_add(self->roots, entry);
}

/**
 * ai_thread_index_add_native_client:
 * @self: an index
 * @client: a CLI client
 *
 * ai_thread_index_add_native_root() for the sessions @client's CLI keeps,
 * with the account and environment that client has.
 *
 * Returns: %FALSE for a provider whose sessions cannot be read
 */
gboolean
ai_thread_index_add_native_client(AiThreadIndex *self, AiCliClient *client)
{
	g_autofree gchar *root = NULL;

	g_return_val_if_fail(AI_IS_THREAD_INDEX(self), FALSE);
	g_return_val_if_fail(AI_IS_CLI_CLIENT(client), FALSE);

	root = ai_cli_client_dup_native_session_root(client);

	if (root == NULL)
		return FALSE;

	ai_thread_index_add_native_root(self, ai_provider_type_to_string(
		ai_provider_get_provider_type(AI_PROVIDER(client))), root);
	return TRUE;
}

/**
 * ai_thread_index_update:
 * @self: an index
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Takes in what has changed since the last update: new threads, threads
 * with more in them, and threads that are gone. Only those are read, so
 * this is cheap when little has changed. Cancelling keeps what was done.
 * Blocks; see ai_thread_index_update_async().
 *
 * Returns: how many threads were taken in or dropped, or -1 on error
 */
gint
ai_thread_index_update(
	AiThreadIndex  *self,
	GCancellable   *cancellable,
	GError        **error
){
	g_return_val_if_fail(AI_IS_THREAD_INDEX(self), -1);

	return update(self, self->roots, cancellable, error);
}

static void
update_worker(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
	g_autoptr(GError) error = NULL;
	gint changed = update(AI_THREAD_INDEX(source), data, cancellable, &error);

	if (error != NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_int(task, changed);
}

/**
 * ai_thread_index_update_async:
 * @self: an index
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called when done
 * @user_data: data for @callback
 *
 * As ai_thread_index_update(), without blocking. Searches go on meanwhile
 * and see what is already in. Call it when the search box is opened, and on
 * #AiThreadStore::thread-changed while it is.
 */
void
ai_thread_index_update_async(
	AiThreadIndex       *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(AI_IS_THREAD_INDEX(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_thread_index_update_async);
	g_task_set_task_data(task, copy_roots(self),
	                     (GDestroyNotify)g_ptr_array_unref);
	g_task_run_in_thread(task, update_worker);
}

/**
 * ai_thread_index_update_finish:
 * @self: an index
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: how many threads were taken in or dropped, or -1 on error
 */
gint
ai_thread_index_update_finish(
	AiThreadIndex  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), -1);

	return (gint)g_task_propagate_int(G_TASK(result), error);
}

/**
 * ai_thread_index_search:
 * @self: an index
 * @query: what to look for
 * @limit: at most this many results, or 0 for 500, which is also the most
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Finds threads by title, branch, project, links and what was said, best
 * first. Nothing in @query is an error.
 *
 * Every word has to be in the thread. `"quoted words"` have to be together.
 * The last word may be the beginning of one, and so may any written `so*`.
 * `project:`, `provider:`, `before:` and `after:` (`2026-09-08`, `2026-09`,
 * `today`, `yesterday`, `7d`, `2w`, `3h`) and `is:` (`waiting`, `unread`,
 * `pinned`, `active`, `snoozed`, `settled`, `archived`) narrow it down;
 * archived threads are only found with `is:archived`. With no words the
 * threads that pass the filters come latest first.
 *
 * Blocks for a few milliseconds; see ai_thread_index_search_async(). It
 * searches what ai_thread_index_update() has taken in.
 *
 * Returns: (transfer full) (element-type AiThreadHit): the results
 */
GList *
ai_thread_index_search(
	AiThreadIndex  *self,
	const gchar    *query,
	guint           limit,
	GCancellable   *cancellable,
	GError        **error
){
	g_return_val_if_fail(AI_IS_THREAD_INDEX(self), NULL);

	return search(self, query, limit, cancellable, error);
}

typedef struct
{
	gchar *query;
	guint  limit;
} SearchJob;

static void
search_job_free(gpointer data)
{
	g_free(((SearchJob *)data)->query);
	g_free(data);
}

static void
hits_free(gpointer data)
{
	g_list_free_full(data, g_object_unref);
}

static void
search_worker(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
	SearchJob *job = data;
	g_autoptr(GError) error = NULL;
	GList *hits = search(AI_THREAD_INDEX(source), job->query, job->limit,
	                     cancellable, &error);

	if (error != NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, hits, hits_free);
}

/**
 * ai_thread_index_search_async:
 * @self: an index
 * @query: what to look for
 * @limit: at most this many results, or 0 for the most
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * As ai_thread_index_search(), without blocking. Made to be called on every
 * key: cancel the one before, and it gives way to this one.
 */
void
ai_thread_index_search_async(
	AiThreadIndex       *self,
	const gchar         *query,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	SearchJob *job;

	g_return_if_fail(AI_IS_THREAD_INDEX(self));

	job = g_new0(SearchJob, 1);
	job->query = g_strdup(query);
	job->limit = limit;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_thread_index_search_async);
	g_task_set_task_data(task, job, search_job_free);
	g_task_run_in_thread(task, search_worker);
}

/**
 * ai_thread_index_search_finish:
 * @self: an index
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type AiThreadHit): the results
 */
GList *
ai_thread_index_search_finish(
	AiThreadIndex  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ================================================================
 * GObject
 * ================================================================ */

static void
ai_thread_index_get_property(GObject *object, guint id, GValue *value,
                             GParamSpec *spec)
{
	if (id == PROP_FULL_TEXT)
		g_value_set_boolean(value,
			ai_thread_index_get_full_text(AI_THREAD_INDEX(object)));
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
ai_thread_index_set_property(GObject *object, guint id, const GValue *value,
                             GParamSpec *spec)
{
	if (id == PROP_FULL_TEXT)
		AI_THREAD_INDEX(object)->force_scan = !g_value_get_boolean(value);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
ai_thread_index_finalize(GObject *object)
{
	AiThreadIndex *self = AI_THREAD_INDEX(object);

#ifdef AI_HAVE_SQLITE
	close_databases(self);
#endif
	g_free(self->directory);
	g_free(self->path);
	g_ptr_array_unref(self->roots);
	g_hash_table_unref(self->docs);
	g_mutex_clear(&self->update_lock);
	g_mutex_clear(&self->search_lock);

	G_OBJECT_CLASS(ai_thread_index_parent_class)->finalize(object);
}

static void
ai_thread_index_class_init(AiThreadIndexClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = ai_thread_index_get_property;
	object_class->set_property = ai_thread_index_set_property;
	object_class->finalize = ai_thread_index_finalize;

	/**
	 * AiThreadIndex:full-text:
	 *
	 * Whether to use SQLite's full-text index. Set it to %FALSE before the
	 * first update to search by scanning; setting it to %TRUE does nothing
	 * where there is no such index.
	 */
	properties[PROP_FULL_TEXT] = g_param_spec_boolean("full-text", "full-text",
		"Search through SQLite's full-text index", TRUE,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_thread_index_init(AiThreadIndex *self)
{
	g_mutex_init(&self->update_lock);
	g_mutex_init(&self->search_lock);
	self->roots = g_ptr_array_new_with_free_func(root_free);
	/* The key is the document's own. */
	self->docs = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, doc_free);
#ifndef AI_HAVE_SQLITE
	self->force_scan = TRUE;
#endif
}
