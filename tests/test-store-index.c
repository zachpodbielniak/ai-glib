/*
 * test-store-index.c - Searching the threads
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each case runs against both searches, SQLite's and the scan: they are
 * one feature, and what differs between them is a bug in one of them.
 */

#include <string.h>
#include <sys/stat.h>

#include <glib/gstdio.h>

#include "ai-glib.h"
#include "test-last-ref.h"

#ifdef AI_HAVE_SQLITE
#include <sqlite3.h>
#endif

typedef struct
{
	gchar         *root;
	gchar         *database;
	AiThreadStore *store;
	AiThreadIndex *index;
	gboolean       scan;
} Box;

static AiThreadIndex *
new_index(Box *box)
{
	AiThreadIndex *index = ai_thread_index_new(box->store, box->database);

	if (box->scan)
		g_object_set(index, "full-text", FALSE, NULL);

	return index;
}

static void
set_up(Box *box, gconstpointer data)
{
	g_autofree gchar *directory = NULL;

	box->scan = GPOINTER_TO_INT(data);
	box->root = g_dir_make_tmp("ai-index-XXXXXX", NULL);
	box->database = g_build_filename(box->root, "cache", "index.db", NULL);
	directory = g_build_filename(box->root, "threads", NULL);
	box->store = ai_thread_store_new(directory);
	box->index = new_index(box);
}

static void
tear_down(Box *box, gconstpointer data)
{
	gchar *argv[] = { (gchar *)"rm", (gchar *)"-rf", box->root, NULL };

	test_finalize_object(box->index);
	test_finalize_object(box->store);
	g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL,
	             NULL, NULL);
	g_free(box->root);
	g_free(box->database);
}

static gint
update(Box *box)
{
	g_autoptr(GError) error = NULL;
	gint changed = ai_thread_index_update(box->index, NULL, &error);

	g_assert_no_error(error);
	return changed;
}

/* The ids found, in order, joined by spaces. */
static gchar *
found(AiThreadIndex *index, const gchar *query)
{
	g_autoptr(GError) error = NULL;
	GList *hits = ai_thread_index_search(index, query, 0, NULL, &error);
	g_autoptr(GString) out = g_string_new(NULL);
	GList *iter;

	g_assert_no_error(error);

	for (iter = hits; iter != NULL; iter = iter->next)
		g_string_append_printf(out, "%s%s", out->len > 0 ? " " : "",
		                       ai_thread_hit_get_id(iter->data));

	g_list_free_full(hits, g_object_unref);
	return g_strdup(out->str);
}

#define FOUND(query, ids) G_STMT_START { \
	g_autofree gchar *found_ = found(box->index, query); \
	g_assert_cmpstr(found_, ==, ids); } G_STMT_END

static gint64
day(gint year, gint month, gint date)
{
	g_autoptr(GDateTime) when = g_date_time_new_local(year, month, date, 12, 0, 0);

	return (g_date_time_to_unix(when) * G_USEC_PER_SEC);
}

/* The time of a thread comes from what is in it. */
static AiThread *
add(Box *box, const gchar *id, const gchar *title, const gchar *project,
    const gchar *provider, const gchar *text, gint64 when)
{
	AiThread *thread = ai_thread_new(id);
	g_autofree gchar *name = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *record = NULL;
	g_autofree gchar *old = NULL;
	g_autofree gchar *new_text = NULL;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *wanted = NULL;
	g_autoptr(GError) error = NULL;

	ai_thread_set_title(thread, title, AI_THREAD_TITLE_PERSON);
	g_object_set(thread, "project", project, "provider", provider, NULL);
	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, text, 0);
	ai_thread_store_save(box->store, thread, NULL, &error);
	g_assert_no_error(error);

	/* As it would be had it been written then. */
	name = g_strconcat(id, ".json", NULL);
	path = g_build_filename(ai_thread_store_get_directory(box->store), name, NULL);
	g_assert_true(g_file_get_contents(path, &record, NULL, NULL));
	old = g_strdup_printf("%" G_GINT64_FORMAT, ai_thread_get_updated(thread));
	wanted = g_strdup_printf("%" G_GINT64_FORMAT, when);
	parts = g_strsplit(record, old, -1);
	new_text = g_strjoinv(wanted, parts);
	g_assert_true(g_file_set_contents(path, new_text, -1, NULL));
	g_object_unref(thread);
	return ai_thread_store_load(box->store, id, NULL, NULL);
}

static void
fill(Box *box)
{
	g_object_unref(add(box, "parser", "Fix the parser", "/src/alpha", "claude-code",
		"The tokenizer drops a trailing comma in nested arrays", day(2026, 9, 8)));
	g_object_unref(add(box, "docs", "Write docs", "/src/alpha", "codex-cli",
		"Document how the parser treats a comma, and naïve café spelling",
		day(2026, 10, 1)));
	g_object_unref(add(box, "ui", "Window layout", "/src/beta", "grok-build",
		"Move the sidebar; the comma key opens settings", day(2026, 11, 20)));
}

static void
test_query(Box *box, gconstpointer data)
{
	fill(box);
	g_assert_cmpint(update(box), ==, 3);
	g_assert_cmpint(update(box), ==, 0);

	/* A title is worth more than a mention. */
	FOUND("parser ", "parser docs");
	/* Every word, wherever in the thread it is. */
	FOUND("parser nested", "parser");
	FOUND("sidebar parser", "");
	/* Together, or not. */
	FOUND("\"trailing comma\"", "parser");
	FOUND("\"comma trailing\"", "");
	FOUND("\"trailing com\"", "");
	/* The last word may be unfinished, and only the last one. */
	FOUND("trailing com", "parser");
	FOUND("trail comma", "");
	FOUND("trail* comma", "parser");
	/* Without the marks, in any case. */
	FOUND("NAIVE cafe", "docs");
	FOUND("caf\xc3\xa9", "docs");
	/* Nothing typed breaks it. */
	FOUND("\"", "ui docs parser");
	FOUND("-- * ( ' \\ AND", "docs");
	FOUND("NEAR(", "");
	FOUND("title:parser", "");
	FOUND("", "ui docs parser");

	FOUND("project:alpha", "docs parser");
	FOUND("project:alpha project:beta comma", "ui parser docs");
	FOUND("provider:codex", "docs");
	FOUND("after:2026-10-01", "ui docs");
	FOUND("before:2026-10-01", "parser");
	FOUND("after:2026-09 before:2026-11 comma", "parser docs");
	FOUND("after:20 project:beta", "ui");
}

static void
test_spans(Box *box, gconstpointer data)
{
	g_autoptr(GString) text = g_string_new(NULL);
	GList *hits;
	AiThreadHit *hit;
	const gchar *snippet;
	gsize start;
	gsize length;
	guint i;
	gboolean seen = FALSE;

	for (i = 0; i < 400; i++)
		g_string_append(text, "caf\xc3\xa9 au lait \n");
	g_string_append(text, "and here the \xc3\xa9" "clair burns while ");
	for (i = 0; i < 400; i++)
		g_string_append(text, "more \xf0\x9f\x98\x80 text ");

	g_object_unref(add(box, "t", "An \xc3\xa9" "clair", NULL, NULL, text->str,
	                   day(2026, 9, 8)));
	update(box);
	hits = ai_thread_index_search(box->index, "eclair burn", 0, NULL, NULL);
	g_assert_cmpuint(g_list_length(hits), ==, 1);
	hit = hits->data;
	g_assert_cmpstr(ai_thread_hit_get_source(hit), ==, "thread");
	g_assert_true(ai_thread_hit_get_title_span(hit, 0, &start, &length));
	g_assert_cmpuint(start, ==, 3);
	g_assert_cmpuint(length, ==, strlen("\xc3\xa9" "clair"));

	snippet = ai_thread_hit_get_snippet(hit);
	g_assert_true(g_utf8_validate(snippet, -1, NULL));
	g_assert_null(strchr(snippet, '\n'));
	g_assert_cmpuint(g_utf8_strlen(snippet, -1), <, 260);
	g_assert_cmpuint(ai_thread_hit_get_n_snippet_spans(hit), ==, 2);

	for (i = 0; i < ai_thread_hit_get_n_snippet_spans(hit); i++)
	{
		g_autofree gchar *piece = NULL;

		g_assert_true(ai_thread_hit_get_snippet_span(hit, i, &start, &length));
		g_assert_cmpuint(start + length, <=, strlen(snippet));
		piece = g_strndup(snippet + start, length);
		g_assert_true(g_utf8_validate(piece, -1, NULL));
		seen = seen || g_str_equal(piece, "burns");
	}
	g_assert_true(seen);
	g_assert_false(ai_thread_hit_get_snippet_span(hit, 99, NULL, NULL));
	g_list_free_full(hits, g_object_unref);
}

static void
test_incremental(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = NULL;
	g_autoptr(AiThreadIndex) second = NULL;
	gint64 now = g_get_real_time();

	fill(box);
	update(box);
	thread = ai_thread_store_load(box->store, "ui", NULL, NULL);
	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TEXT, "Zanzibar", 0);
	ai_thread_add_link(thread, "https://example.org/thing/pull/4711", NULL,
	                   "Sidebar rework", "open");
	ai_thread_set_field(thread, "branch", "feat/drawer");
	ai_thread_set_field(thread, "status", "INPUT");
	g_assert_true(ai_thread_store_save(box->store, thread, NULL, NULL));
	g_assert_cmpint(update(box), ==, 1);
	FOUND("zanzibar", "ui");
	FOUND("4711", "ui");
	FOUND("drawer", "ui");
	FOUND("rework", "ui");
	FOUND("is:waiting", "ui");

	ai_thread_set_lifecycle(thread, AI_THREAD_ARCHIVED, 0, "person", now);
	g_assert_true(ai_thread_store_save(box->store, thread, NULL, NULL));
	g_assert_cmpint(update(box), ==, 1);
	FOUND("zanzibar", "");
	FOUND("is:archived", "ui");
	FOUND("is:archived parser", "");

	/* A snooze that has run out is over without an update. */
	ai_thread_set_lifecycle(thread, AI_THREAD_SNOOZED, now - 1, "person", now - 2);
	g_assert_true(ai_thread_store_save(box->store, thread, NULL, NULL));
	update(box);
	FOUND("is:snoozed", "");
	FOUND("is:active zanzibar", "ui");

	g_assert_true(ai_thread_store_remove(box->store, "ui", NULL, NULL));
	g_assert_cmpint(update(box), ==, 1);
	FOUND("zanzibar", "");

	/* What one process indexed, the next one finds done; a scan reads. */
	second = new_index(box);
	g_assert_cmpint(ai_thread_index_update(second, NULL, NULL), ==,
	                box->scan ? 2 : 0);
}

static void
test_native(Box *box, gconstpointer data)
{
	g_autofree gchar *bucket = g_build_filename(box->root, "claude", "projects",
		"-src-gamma", NULL);
	g_autofree gchar *root = g_build_filename(box->root, "claude", NULL);
	g_autofree gchar *one = g_build_filename(bucket, "one.jsonl", NULL);
	g_autofree gchar *two = g_build_filename(bucket, "two.jsonl", NULL);
	g_autoptr(AiThread) ours = ai_thread_new("ours");
	g_autoptr(AiThreadIndex) without = NULL;
	GList *hits;

	g_assert_cmpint(g_mkdir_with_parents(bucket, 0700), ==, 0);
	g_assert_true(g_file_set_contents(one,
		"{\"type\":\"user\",\"cwd\":\"/src/gamma\",\"message\":"
		"{\"content\":\"why does the walrus leak\"}}\n", -1, NULL));
	g_assert_true(g_file_set_contents(two,
		"{\"type\":\"user\",\"cwd\":\"/src/gamma\",\"message\":"
		"{\"content\":\"another walrus\"}}\n", -1, NULL));
	ai_thread_append_text_block(ours, AI_VIEW_BLOCK_TURN, "another walrus", 0);
	ai_thread_set_field(ours, "native-session-id", "two");
	g_assert_true(ai_thread_store_save(box->store, ours, NULL, NULL));

	/* Only when asked to. */
	update(box);
	FOUND("walrus", "ours");

	ai_thread_index_add_native_root(box->index, "claude-code", root);
	g_assert_cmpint(update(box), ==, 2);
	FOUND("walrus leak", "one");
	hits = ai_thread_index_search(box->index, "walrus", 0, NULL, NULL);
	/* "two" is the thread, once. */
	g_assert_cmpuint(g_list_length(hits), ==, 2);
	g_list_free_full(hits, g_object_unref);
	hits = ai_thread_index_search(box->index, "project:gamma", 0, NULL, NULL);
	g_assert_cmpuint(g_list_length(hits), ==, 1);
	g_assert_cmpstr(ai_thread_hit_get_source(hits->data), ==, "native");
	g_assert_cmpstr(ai_thread_hit_get_path(hits->data), ==, one);
	g_list_free_full(hits, g_object_unref);
}

static void
on_search(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GError **out = user_data;
	g_autoptr(GError) error = NULL;
	GList *hits = ai_thread_index_search_finish(AI_THREAD_INDEX(source), result,
	                                            &error);

	g_list_free_full(hits, g_object_unref);
	*out = error != NULL ? g_steal_pointer(&error)
		: g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "finished");
}

/* What people wrote is in all three files, whatever the umask. */
static void
test_private(Box *box, gconstpointer data)
{
	static const gchar *const suffixes[] = { "", "-wal", "-shm" };
	g_autofree gchar *folder = g_path_get_dirname(box->database);
	mode_t old = umask(022);
	guint i;

	(void)data;
	/* The directory may be one another program made. */
	g_assert_cmpint(g_mkdir(folder, 0755), ==, 0);
	g_object_unref(add(box, "one", "A secret title", "/p", "claude-code", "body", day(2026, 1, 1)));
	update(box);
	FOUND("secret", "one");

	for (i = 0; i < G_N_ELEMENTS(suffixes); i++)
	{
		g_autofree gchar *file = g_strconcat(box->database, suffixes[i], NULL);
		GStatBuf status;

		if (g_stat(file, &status) == 0)
			g_assert_cmpuint(status.st_mode & 0077, ==, 0);
	}
	umask(old);
}

static void
test_cancel(Box *box, gconstpointer data)
{
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) last = NULL;

	fill(box);
	g_cancellable_cancel(cancellable);
	g_assert_cmpint(ai_thread_index_update(box->index, cancellable, &error), ==, -1);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_assert_cmpint(update(box), ==, 3);

	ai_thread_index_search_async(box->index, "par", 10, cancellable, on_search,
	                             &error);
	ai_thread_index_search_async(box->index, "pars", 10, NULL, on_search, &last);
	while (error == NULL || last == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_error(last, G_IO_ERROR, G_IO_ERROR_FAILED);
	FOUND("parser", "parser docs");
}

/* ================================================================
 * SQLite's own trouble, and the two against each other
 * ================================================================ */

#ifdef AI_HAVE_SQLITE

static void
test_damaged(Box *box, gconstpointer data)
{
	g_autofree gchar *contents = NULL;
	g_autofree gchar *wal = g_strconcat(box->database, "-wal", NULL);
	g_autofree gchar *shm = g_strconcat(box->database, "-shm", NULL);
	gsize length;
	gsize cut;

	fill(box);
	update(box);
	test_finalize_object(box->index);
	g_assert_true(g_file_get_contents(box->database, &contents, &length, NULL));

	/* Cut short, scribbled over, gone: it is made again. */
	for (cut = 0; cut < length; cut += length / 9 + 1)
	{
		g_autofree gchar *bad = g_memdup2(contents, length);

		g_unlink(wal);
		g_unlink(shm);
		if (cut > 0)
			memset(bad + cut, 0x5a, MIN((gsize)6000, length - cut));
		g_assert_true(g_file_set_contents(box->database, bad,
			(gssize)(cut % 2 ? cut : length), NULL));
		box->index = new_index(box);
		update(box);
		g_object_unref(box->index);
	}

	g_unlink(wal);
	g_unlink(shm);
	g_assert_true(g_file_set_contents(box->database, "not a database", -1, NULL));
	box->index = new_index(box);
	g_assert_cmpint(update(box), ==, 3);
	g_assert_true(ai_thread_index_get_full_text(box->index));
	FOUND("parser", "parser docs");
}

/* No cache to write to: it still searches. */
static void
test_no_cache(Box *box, gconstpointer data)
{
	fill(box);
	g_object_unref(box->index);
	box->index = ai_thread_index_new(box->store, "/proc/none/index.db");
	g_assert_cmpint(update(box), ==, 3);
	g_assert_false(ai_thread_index_get_full_text(box->index));
	FOUND("parser", "parser docs");
}

#endif

static const gchar *const words[] = {
	"alpha", "bravo", "charlie", "delta", "echo", "foxtrot", "golf", "hotel",
	"india", "juliet", "kilo", "lima", "mike", "november", "oscar", "papa",
	"quebec", "romeo", "sierra", "tango", "uniform", "victor", "whiskey",
	"xray", "yankee", "zulu", "able", "baker", "dog", "easy", "fox", "george"
};

/* Files as the store writes them, without its locks: ten thousand saves
 * would be most of the test. */
static void
write_corpus(Box *box, guint n, guint n_words, guint32 seed)
{
	const gchar *directory = ai_thread_store_get_directory(box->store);
	g_autoptr(GRand) random = g_rand_new_with_seed(seed);
	guint i;

	g_assert_cmpint(g_mkdir_with_parents(directory, 0700), ==, 0);

	for (i = 0; i < n; i++)
	{
		g_autofree gchar *record = g_strdup_printf("%s/t%05u.json", directory, i);
		g_autofree gchar *lines = g_strdup_printf("%s/t%05u.jsonl", directory, i);
		g_autofree gchar *head = NULL;
		g_autoptr(GString) body = g_string_new(
			"{\"type\":\"header\",\"generation\":\"g\"}\n"
			"{\"type\":\"block\",\"block\":{\"kind\":\"turn\",\"text\":\"");
		guint w;
		guint count = 1 + (guint)g_rand_int_range(random, 0, (gint32)n_words);

		for (w = 0; w < count; w++)
		{
			/* Skewed, as words are. */
			gdouble r = g_rand_double(random);

			g_string_append_printf(body, "%s%s ",
				words[(guint)(r * r * G_N_ELEMENTS(words))],
				w % 7 == 0 ? "ish" : "");
		}

		g_string_append_printf(body, "unique%u\"}}\n", i);
		head = g_strdup_printf("{\"version\":1,\"id\":\"t%05u\",\"title\":"
			"\"%s %s\",\"project\":\"/src/%s\",\"provider\":\"codex-cli\","
			"\"updated\":%u}", i,
			words[g_rand_int_range(random, 0, G_N_ELEMENTS(words))],
			words[g_rand_int_range(random, 0, G_N_ELEMENTS(words))],
			words[i % 5], 1000 + i);
		g_assert_true(g_file_set_contents_full(record, head, -1,
			G_FILE_SET_CONTENTS_NONE, 0600, NULL));
		g_assert_true(g_file_set_contents_full(lines, body->str, -1,
			G_FILE_SET_CONTENTS_NONE, 0600, NULL));
	}
}

#ifdef AI_HAVE_SQLITE

/* The same threads in the same order from both, for any query. */
static void
test_same_order(Box *box, gconstpointer data)
{
	static const gchar *const queries[] = {
		"alpha ", "zulu", "fox", "alpha bravo ", "\"alpha bravo\"", "ech",
		"delta* golf", "unique4", "project:bravo kilo", "charlieish", "alphaish al",
		"before:1970-01-02 mike ", "", "nothing"
	};
	g_autoptr(AiThreadIndex) scan = NULL;
	guint i;

	write_corpus(box, 300, 60, 42);
	update(box);
	g_assert_true(ai_thread_index_get_full_text(box->index));
	scan = ai_thread_index_new(box->store, box->database);
	g_object_set(scan, "full-text", FALSE, NULL);
	g_assert_cmpint(ai_thread_index_update(scan, NULL, NULL), ==, 300);

	for (i = 0; i < G_N_ELEMENTS(queries); i++)
	{
		g_autofree gchar *left = found(box->index, queries[i]);
		g_autofree gchar *right = found(scan, queries[i]);

		g_assert_cmpstr(left, ==, right);
	}
}

#endif

/*
 * Ten thousand threads.  The bound is what a key press may take, with room
 * for a machine doing other things; the time itself is in the log.
 */
static void
test_many(Box *box, gconstpointer data)
{
	static const gchar *const typed[] = {
		"a", "al", "alp", "alpha", "alpha b", "alpha br", "alpha bravo",
		"project:charlie alpha", "\"alpha bravo\"", "unique9999"
	};
	g_autoptr(GTimer) timer = NULL;
	gdouble worst = 0;
	GList *all;
	guint i;

	write_corpus(box, 10000, 80, 7);
	timer = g_timer_new();
	all = ai_thread_store_list(box->store, NULL, NULL);
	g_assert_cmpuint(g_list_length(all), ==, 10000);
	g_list_free_full(all, g_object_unref);
	g_test_message("list of 10000: %.0f ms", g_timer_elapsed(timer, NULL) * 1000);

	g_timer_start(timer);
	g_assert_cmpint(update(box), ==, 10000);
	g_test_message("first update: %.0f ms", g_timer_elapsed(timer, NULL) * 1000);
	g_timer_start(timer);
	g_assert_cmpint(update(box), ==, 0);
	g_test_message("update with nothing new: %.0f ms",
	               g_timer_elapsed(timer, NULL) * 1000);

	for (i = 0; i < G_N_ELEMENTS(typed); i++)
	{
		gdouble took = G_MAXDOUBLE;
		guint round;

		/* The best of three: the machine is shared. */
		for (round = 0; round < 3; round++)
		{
			GList *hits;

			g_timer_start(timer);
			hits = ai_thread_index_search(box->index, typed[i], 20, NULL, NULL);
			took = MIN(took, g_timer_elapsed(timer, NULL));
			g_assert_cmpuint(g_list_length(hits), >, 0);
			g_list_free_full(hits, g_object_unref);
		}

		g_test_message("%-24s %.1f ms", typed[i], took * 1000);
		worst = MAX(worst, took);
	}

	g_assert_cmpfloat(worst, <, 1.0);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *home = g_dir_make_tmp("ai-index-home-XXXXXX", NULL);
	gint status;

	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_CACHE_HOME", home, TRUE);
	g_test_init(&argc, &argv, NULL);

#define ONE(path, func, scan) \
	g_test_add("/store/index/" path, Box, GINT_TO_POINTER(scan), set_up, func, tear_down)
#ifdef AI_HAVE_SQLITE
#define BOTH(path, func) ONE("sqlite/" path, func, FALSE); ONE("scan/" path, func, TRUE)
#else
#define BOTH(path, func) ONE("scan/" path, func, TRUE)
#endif
	BOTH("query", test_query);
	BOTH("spans", test_spans);
	BOTH("incremental", test_incremental);
	BOTH("native", test_native);
	BOTH("private", test_private);
	BOTH("cancel", test_cancel);
	BOTH("many", test_many);
#ifdef AI_HAVE_SQLITE
	ONE("sqlite/damaged", test_damaged, FALSE);
	ONE("sqlite/no-cache", test_no_cache, FALSE);
	ONE("same-order", test_same_order, FALSE);
#endif

	status = g_test_run();
	g_rmdir(home);
	return status;
}
