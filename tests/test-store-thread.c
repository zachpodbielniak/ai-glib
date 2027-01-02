/*
 * test-store-thread.c - Threads, and the directory they live in
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every case has its own HOME, XDG directories and store.  The two-process
 * cases run this binary again, so the locking is tested across processes
 * and not only across descriptors.
 */

#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "ai-glib.h"
#include "test-last-ref.h"

static const gchar *self_path;

typedef struct
{
	gchar         *root;
	AiThreadStore *store;
} Box;

static void
set_up(Box *box, gconstpointer data)
{
	g_autofree gchar *directory = NULL;

	box->root = g_dir_make_tmp("ai-store-XXXXXX", NULL);
	directory = g_build_filename(box->root, "threads", NULL);
	box->store = ai_thread_store_new(directory);
}

static void
tear_down(Box *box, gconstpointer data)
{
	gchar *argv[] = { (gchar *)"rm", (gchar *)"-rf", box->root, NULL };

	test_finalize_object(box->store);
	g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
	                           NULL, NULL, NULL, NULL));
	g_free(box->root);
}

static gchar *
path_of(Box *box, const gchar *id, const gchar *suffix)
{
	g_autofree gchar *name = g_strconcat(id, suffix, NULL);

	return g_build_filename(ai_thread_store_get_directory(box->store), name, NULL);
}

static void
save(Box *box, AiThread *thread)
{
	g_autoptr(GError) error = NULL;
	gboolean saved = ai_thread_store_save(box->store, thread, NULL, &error);

	g_assert_no_error(error);
	g_assert_true(saved);
	g_assert_false(ai_thread_get_dirty(thread));
}

static AiThread *
load(Box *box, const gchar *id)
{
	g_autoptr(GError) error = NULL;
	AiThread *thread = ai_thread_store_load(box->store, id, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(thread);
	return thread;
}

static AiImageContent *
picture(const gchar *bytes)
{
	g_autoptr(GBytes) data = g_bytes_new(bytes, strlen(bytes));

	return ai_image_content_new_from_bytes(data, "image/png");
}

static guint
mode_of(const gchar *path)
{
	GStatBuf status;

	g_assert_cmpint(g_lstat(path, &status), ==, 0);
	return status.st_mode & 0777;
}

/* Everything a thread holds comes back, and a second save writes nothing. */
static void
test_round_trip(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new(NULL);
	g_autoptr(AiThread) back = NULL;
	g_autoptr(AiClaudeCodeClient) cli = ai_claude_code_client_new();
	g_autoptr(AiPromptQueue) queue = ai_prompt_queue_new();
	g_autoptr(AiPromptQueue) restored = ai_prompt_queue_new();
	g_autoptr(AiMessage) question = ai_message_new_user("fix the parser please");
	g_autoptr(AiMessage) result = ai_message_new_tool_result_with_name("t1", "read",
		"contents", FALSE);
	g_autoptr(AiImageContent) image = picture("PIXELS");
	g_autoptr(AiUsage) usage = ai_usage_new(100, 20);
	g_autoptr(AiViewBlock) turn = ai_view_turn_block_new("fix the parser please");
	g_autoptr(AiViewBlock) group = ai_view_tool_block_new();
	g_autofree gchar *record = NULL;
	g_autofree gchar *lines = NULL;
	g_autofree gchar *stash = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	GList *images = g_list_append(NULL, image);
	GList *got;
	const gchar *text;
	gint64 when;
	gint cursor;
	AiViewBlockKind kind;

	ai_cli_client_set_model(AI_CLI_CLIENT(cli), "opus");
	ai_cli_client_set_session_id(AI_CLI_CLIENT(cli), "native-1");
	ai_thread_set_provider(thread, AI_PROVIDER(cli));
	/* The canonical name, never "Claude Code". */
	g_assert_cmpstr(ai_thread_get_field(thread, "provider"), ==, "claude-code");
	g_object_set(thread, "project", "/src/thing", "branch", "fix/parser",
	             "permission-mode", "accept-edits", NULL);

	ai_message_add_content_block(question, AI_CONTENT_BLOCK(g_object_ref(image)));
	ai_thread_append_message(thread, question, 1000);
	ai_thread_append_message(thread, result, 2000);
	ai_thread_append_block(thread, turn, 1000);
	{
		g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string("t1", "Read",
			"{\"file_path\":\"file.c\"}");
		g_autoptr(AiToolResult) answer = ai_tool_result_new("t1", "contents", FALSE);

		ai_tool_call_finish(ai_view_tool_block_add_call(
			AI_VIEW_TOOL_BLOCK(group), use), answer);
		ai_view_block_set_complete(group, TRUE);
	}
	ai_thread_append_block(thread, group, 2000);

	g_assert_true(ai_prompt_queue_push(queue, "next thing", NULL, FALSE, NULL));
	g_assert_true(ai_prompt_queue_push(queue, "look", images, FALSE, NULL));
	ai_thread_set_queue(thread, queue);
	ai_thread_set_draft(thread, "half a tho", 4, images, 3000);
	stash = ai_thread_add_stash(thread, NULL, "another idea\nwith more", NULL, 3000);
	g_assert_cmpstr(stash, ==, "another idea");
	g_free(ai_thread_add_stash(thread, NULL, "another idea", NULL, 3000));
	ai_thread_add_link(thread, "https://example.org/pr/7", "implements", "Fix", "open");
	ai_thread_add_checkpoint(thread, "ck1", "before", 1, 1, 1500);
	ai_thread_add_usage(thread, usage, 1234);
	ai_thread_add_usage(thread, NULL, -1);
	save(box, thread);
	g_list_free(images);

	record = path_of(box, ai_thread_get_id(thread), ".json");
	lines = path_of(box, ai_thread_get_id(thread), ".jsonl");
	g_assert_cmphex(mode_of(record), ==, 0600);
	g_assert_cmphex(mode_of(lines), ==, 0600);
	g_assert_cmphex(mode_of(ai_thread_store_get_directory(box->store)), ==, 0700);
	g_assert_true(g_file_get_contents(lines, &before, NULL, NULL));
	/* An image is beside the thread, not in it. */
	g_assert_null(strstr(before, "base64"));

	back = load(box, ai_thread_get_id(thread));
	g_assert_cmpuint(ai_thread_get_damaged(back), ==, 0);
	g_assert_true(ai_thread_get_complete(back));
	g_assert_false(ai_thread_get_dirty(back));
	g_assert_cmpstr(ai_thread_get_field(back, "title"), ==, "fix the parser please");
	g_assert_cmpint(ai_thread_get_title_source(back), ==, AI_THREAD_TITLE_PROMPT);
	g_assert_cmpstr(ai_thread_get_field(back, "native-session-id"), ==, "native-1");
	g_assert_cmpstr(ai_thread_get_field(back, "permission-mode"), ==, "accept-edits");

	got = ai_thread_get_messages(back);
	g_assert_cmpuint(g_list_length(got), ==, 2);
	{
		GList *blocks = ai_message_get_content_blocks(got->data);
		GBytes *bytes;

		g_assert_cmpuint(g_list_length(blocks), ==, 2);
		bytes = ai_image_get_bytes(ai_image_content_get_image(blocks->next->data));
		g_assert_cmpmem(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes),
		                "PIXELS", 6);
		blocks = ai_message_get_content_blocks(got->next->data);
		g_assert_cmpstr(ai_tool_result_get_tool_name(blocks->data), ==, "read");
	}

	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 2);
	g_assert_true(ai_thread_get_block(back, 0, &kind, &text, &when));
	g_assert_cmpint(kind, ==, AI_VIEW_BLOCK_TURN);
	/* The words, not "> fix the parser please". */
	g_assert_cmpstr(text, ==, "fix the parser please");
	g_assert_cmpint(when, ==, 1000);
	{
		g_autoptr(AiViewBlock) tool = ai_thread_dup_view_block(back, 1);
		g_autofree gchar *summary = NULL;

		g_assert_true(AI_IS_VIEW_TOOL_BLOCK(tool));
		summary = ai_view_tool_block_get_summary(AI_VIEW_TOOL_BLOCK(tool));
		g_assert_cmpstr(summary, ==, "Read file.c");
	}

	g_assert_cmpuint(ai_thread_load_queue(back, restored), ==, 2);
	/* Nobody has said these should be sent now. */
	g_assert_true(ai_prompt_queue_get_paused(restored));
	g_assert_cmpstr(ai_prompt_queue_get(restored, 1, &got), ==, "look");
	g_assert_cmpuint(g_list_length(got), ==, 1);

	g_assert_cmpstr(ai_thread_get_draft(back, &cursor, &got), ==, "half a tho");
	g_assert_cmpint(cursor, ==, 4);
	g_assert_cmpuint(g_list_length(got), ==, 1);
	g_list_free_full(got, g_object_unref);
	g_assert_cmpuint(ai_thread_get_n_stashes(back), ==, 2);
	g_assert_true(ai_thread_get_stash(back, 1, &text, NULL, NULL, NULL));
	g_assert_cmpstr(text, ==, "another idea (2)");
	g_assert_true(ai_thread_get_link(back, 0, NULL, NULL, &text, NULL));
	g_assert_cmpstr(text, ==, "Fix");
	g_assert_cmpuint(ai_thread_get_n_checkpoints(back), ==, 1);
	{
		gint64 input;
		gint64 cost;
		guint unpriced;

		g_assert_cmpuint(ai_thread_get_usage(back, &input, NULL, NULL, NULL,
		                                     &cost, &unpriced), ==, 2);
		g_assert_cmpint(input, ==, 100);
		g_assert_cmpint(cost, ==, 1234);
		g_assert_cmpuint(unpriced, ==, 1);
	}

	save(box, back);
	g_assert_true(g_file_get_contents(lines, &after, NULL, NULL));
	g_assert_cmpstr(before, ==, after);
}

/* A member this version does not know, in the record and as a line, is
 * still there after a save that changed something else. */
static void
test_unknown_kept(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new("known");
	g_autoptr(AiThread) back = NULL;
	g_autofree gchar *record = path_of(box, "known", ".json");
	g_autofree gchar *lines = path_of(box, "known", ".jsonl");
	g_autofree gchar *text = NULL;
	g_autofree gchar *edited = NULL;
	g_autofree gchar *all = NULL;
	g_autofree gchar *more = NULL;
	g_autofree gchar *newer = NULL;
	g_autoptr(GError) error = NULL;

	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, "one", 10);
	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TEXT, "two", 20);
	save(box, thread);
	g_assert_true(g_file_get_contents(record, &text, NULL, NULL));
	edited = g_strconcat("{\"future\":{\"a\":[1,2]},", strchr(text, '{') + 1, NULL);
	g_assert_true(g_file_set_contents(record, edited, -1, NULL));
	g_assert_true(g_file_get_contents(lines, &all, NULL, NULL));
	more = g_strconcat(all, "{\"type\":\"future\",\"x\":1}\n", NULL);
	g_assert_true(g_file_set_contents(lines, more, -1, NULL));

	back = load(box, "known");
	g_assert_cmpuint(ai_thread_get_damaged(back), ==, 0);
	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 2);
	ai_thread_truncate(back, 0, 1);
	ai_thread_set_title(back, "Renamed", AI_THREAD_TITLE_PERSON);
	save(box, back);

	g_clear_pointer(&text, g_free);
	g_clear_pointer(&all, g_free);
	g_assert_true(g_file_get_contents(record, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "\"future\""));
	g_assert_nonnull(strstr(text, "Renamed"));
	g_assert_true(g_file_get_contents(lines, &all, NULL, NULL));
	g_assert_nonnull(strstr(all, "\"future\""));
	g_assert_null(strstr(all, "two"));

	/* A whole format this version does not know is not written over. */
	newer = g_strdup("{\"version\":99,\"id\":\"known\",\"title\":\"later\"}");
	g_assert_true(g_file_set_contents(record, newer, -1, NULL));
	ai_thread_set_field(back, "branch", "x");
	g_assert_false(ai_thread_store_save(box->store, back, NULL, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED);
	g_assert_true(ai_thread_get_dirty(back));
}

/* Two frontends with one thread open.  Each writes; neither loses anything. */
static void
test_merge(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) first = ai_thread_new("shared");
	g_autoptr(AiThread) second = NULL;
	g_autoptr(AiThread) back = NULL;
	g_autoptr(AiUsage) usage = ai_usage_new(10, 1);
	g_autoptr(AiPromptQueue) queue = ai_prompt_queue_new();
	g_autoptr(AiPromptQueue) left = ai_prompt_queue_new();
	gint64 input;

	ai_thread_append_text_block(first, AI_VIEW_BLOCK_TURN, "start", 10);
	ai_thread_add_usage(first, usage, 5);
	ai_thread_add_link(first, "https://a", NULL, NULL, NULL);
	ai_prompt_queue_push(queue, "q1", NULL, FALSE, NULL);
	ai_prompt_queue_push(queue, "q2", NULL, FALSE, NULL);
	ai_thread_set_queue(first, queue);
	save(box, first);
	second = load(box, "shared");

	ai_thread_append_text_block(first, AI_VIEW_BLOCK_TEXT, "from one", 20);
	ai_thread_add_usage(first, usage, 5);
	ai_thread_add_link(first, "https://b", NULL, NULL, NULL);
	ai_thread_set_field(first, "branch", "one");
	g_free(ai_prompt_queue_pop(queue, NULL));
	ai_thread_set_queue(first, queue);
	save(box, first);

	ai_thread_append_text_block(second, AI_VIEW_BLOCK_TEXT, "from two", 30);
	ai_thread_add_usage(second, usage, 7);
	ai_thread_add_link(second, "https://c", NULL, NULL, NULL);
	ai_thread_remove_link(second, "https://a");
	ai_thread_set_title(second, "Two's", AI_THREAD_TITLE_PERSON);
	save(box, second);

	back = load(box, "shared");
	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 3);
	g_assert_cmpstr(ai_thread_get_field(back, "branch"), ==, "one");
	g_assert_cmpstr(ai_thread_get_field(back, "title"), ==, "Two's");
	ai_thread_get_usage(back, &input, NULL, NULL, NULL, NULL, NULL);
	g_assert_cmpint(input, ==, 30);
	g_assert_cmpuint(ai_thread_get_n_links(back), ==, 2);
	/* What one of them sent does not come back from the other. */
	g_assert_cmpuint(ai_thread_load_queue(back, left), ==, 0);
}

static void
on_split(AiThreadStore *store, AiThread *thread, const gchar *old_id,
         gpointer user_data)
{
	gchar **out = user_data;

	g_assert_cmpstr(ai_thread_get_id(thread), !=, old_id);
	*out = g_strdup(old_id);
}

/* Taken back here and added to there: both survive, as two threads. */
static void
test_split(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) first = ai_thread_new("split");
	g_autoptr(AiThread) second = NULL;
	g_autoptr(AiThread) theirs = NULL;
	g_autoptr(AiThread) ours = NULL;
	g_autofree gchar *old_id = NULL;
	GList *all;

	ai_thread_append_text_block(first, AI_VIEW_BLOCK_TURN, "a", 10);
	ai_thread_append_text_block(first, AI_VIEW_BLOCK_TEXT, "b", 20);
	save(box, first);
	second = load(box, "split");
	ai_thread_append_text_block(second, AI_VIEW_BLOCK_TURN, "c", 30);
	save(box, second);

	g_signal_connect(box->store, "thread-split", G_CALLBACK(on_split), &old_id);
	ai_thread_truncate(first, 0, 1);
	save(box, first);
	g_assert_cmpstr(old_id, ==, "split");
	g_assert_cmpstr(ai_thread_get_field(first, "parent"), ==, "split");

	theirs = load(box, "split");
	g_assert_cmpuint(ai_thread_get_n_blocks(theirs), ==, 3);
	ours = load(box, ai_thread_get_id(first));
	g_assert_cmpuint(ai_thread_get_n_blocks(ours), ==, 1);

	/* With nobody in between, taking back is just taking back. */
	ai_thread_truncate(theirs, 0, 1);
	save(box, theirs);
	g_assert_cmpstr(ai_thread_get_id(theirs), ==, "split");
	all = ai_thread_store_list(box->store, NULL, NULL);
	g_assert_cmpuint(g_list_length(all), ==, 2);
	g_list_free_full(all, g_object_unref);
}

/* Cut either file anywhere: what is before the cut is there, what comes
 * after can still be added, and the other threads do not notice. */
static void
test_truncated(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new("cut");
	g_autoptr(AiThread) other = ai_thread_new("other");
	g_autofree gchar *record = path_of(box, "cut", ".json");
	g_autofree gchar *lines = path_of(box, "cut", ".jsonl");
	g_autofree gchar *record_text = NULL;
	g_autofree gchar *lines_text = NULL;
	gsize record_length;
	gsize lines_length;
	gsize cut;
	guint i;

	for (i = 0; i < 5; i++)
	{
		g_autofree gchar *text = g_strdup_printf("block number %u", i);

		ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, text, i + 1);
	}
	save(box, thread);
	save(box, other);
	g_assert_true(g_file_get_contents(record, &record_text, &record_length, NULL));
	g_assert_true(g_file_get_contents(lines, &lines_text, &lines_length, NULL));

	for (cut = 0; cut <= lines_length; cut += 7)
	{
		g_autoptr(AiThread) back = NULL;
		g_autoptr(AiThread) again = NULL;
		guint before;

		g_assert_true(g_file_set_contents(record, record_text, -1, NULL));
		g_assert_true(g_file_set_contents(lines, lines_text, (gssize)cut, NULL));
		back = load(box, "cut");
		before = ai_thread_get_n_blocks(back);
		g_assert_cmpuint(before, <=, 5);
		g_assert_cmpuint(ai_thread_get_damaged(back), <=, 1);

		ai_thread_append_text_block(back, AI_VIEW_BLOCK_TURN, "after", 99);
		save(box, back);
		again = load(box, "cut");
		g_assert_cmpuint(ai_thread_get_n_blocks(again), ==, before + 1);
	}

	g_assert_true(g_file_set_contents(lines, lines_text, -1, NULL));

	for (cut = 0; cut < record_length - 2; cut += 11)
	{
		g_autoptr(AiThread) back = NULL;
		GList *all;

		g_assert_true(g_file_set_contents(record, record_text, (gssize)cut, NULL));
		back = load(box, "cut");
		g_assert_cmpuint(ai_thread_get_damaged(back), ==, 1);
		g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 5);
		g_assert_cmpstr(ai_thread_get_field(back, "title"), ==, "block number 0");

		all = ai_thread_store_list(box->store, NULL, NULL);
		g_assert_cmpuint(g_list_length(all), ==, 2);
		g_list_free_full(all, g_object_unref);
	}

	{
		g_autoptr(AiThread) back = load(box, "cut");
		g_autoptr(AiThread) again = NULL;
		g_autofree gchar *aside = path_of(box, "cut", ".json.damaged");

		ai_thread_set_field(back, "branch", "repaired");
		save(box, back);
		g_assert_true(g_file_test(aside, G_FILE_TEST_EXISTS));
		again = load(box, "cut");
		g_assert_cmpuint(ai_thread_get_damaged(again), ==, 0);
	}
}

/* The conversation was written and then the record could not be: trying
 * again does not say everything twice. */
static void
test_half_saved(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new("half");
	g_autoptr(AiThread) back = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *directory = ai_thread_store_get_directory(box->store);

	if (geteuid() == 0)
	{
		g_test_skip("root writes anywhere");
		return;
	}

	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, "one", 1);
	save(box, thread);
	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TEXT, "two", 2);
	ai_thread_set_field(thread, "branch", "b");

	/* No new file can be made here, and adding to one still works. */
	g_assert_cmpint(g_chmod(directory, 0500), ==, 0);
	g_assert_false(ai_thread_store_save(box->store, thread, NULL, &error));
	g_assert_nonnull(error);
	g_assert_cmpint(g_chmod(directory, 0700), ==, 0);
	g_assert_true(ai_thread_get_dirty(thread));
	save(box, thread);

	back = load(box, "half");
	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 2);
	g_assert_cmpstr(ai_thread_get_field(back, "branch"), ==, "b");
}

static void
test_lifecycle(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new(NULL);
	gint64 base = ai_thread_get_updated(thread);
	gint64 hour = (gint64)3600 * G_USEC_PER_SEC;
	gint64 since;
	gint64 until;
	const gchar *who;

	g_assert_cmpint(ai_thread_get_lifecycle(thread, base), ==, AI_THREAD_ACTIVE);
	g_assert_false(ai_thread_undo_lifecycle(thread));
	g_assert_false(ai_thread_get_unread(thread));

	/* Pinned, then snoozed: it wakes to where it was, by the clock alone. */
	g_assert_true(ai_thread_set_lifecycle(thread, AI_THREAD_PINNED, 0, "person", base));
	g_assert_false(ai_thread_set_lifecycle(thread, AI_THREAD_PINNED, 0, "person", base));
	g_assert_true(ai_thread_set_lifecycle(thread, AI_THREAD_SNOOZED, base + hour,
	                                      "person", base + 1));
	g_assert_cmpint(ai_thread_get_lifecycle(thread, base + hour - 1), ==,
	                AI_THREAD_SNOOZED);
	g_assert_cmpint(ai_thread_get_lifecycle(thread, base + hour), ==, AI_THREAD_PINNED);
	g_assert_cmpint(ai_thread_get_lifecycle_details(thread, &since, &until, &who),
	                ==, AI_THREAD_SNOOZED);
	g_assert_cmpint(since, ==, base + 1);
	g_assert_cmpint(until, ==, base + hour);
	g_assert_cmpstr(who, ==, "person");

	/* One step back, and only one. */
	g_assert_true(ai_thread_can_undo_lifecycle(thread));
	g_assert_true(ai_thread_undo_lifecycle(thread));
	ai_thread_get_lifecycle_details(thread, &since, NULL, NULL);
	g_assert_cmpint(since, ==, base);
	g_assert_cmpint(ai_thread_get_lifecycle(thread, base), ==, AI_THREAD_PINNED);
	g_assert_false(ai_thread_can_undo_lifecycle(thread));
	g_assert_false(ai_thread_undo_lifecycle(thread));

	/* Something happening wakes a snooze and a settled thread, and does
	 * not take an archived one out. */
	ai_thread_set_lifecycle(thread, AI_THREAD_SNOOZED, 0, "person", base + 2);
	g_assert_cmpint(ai_thread_get_lifecycle(thread, G_MAXINT64), ==, AI_THREAD_SNOOZED);
	g_assert_true(ai_thread_record_activity(thread, base + 3));
	g_assert_cmpint(ai_thread_get_lifecycle(thread, base + 3), ==, AI_THREAD_PINNED);
	g_assert_true(ai_thread_get_unread(thread));
	ai_thread_mark_seen(thread, base + 4);
	g_assert_false(ai_thread_get_unread(thread));
	ai_thread_mark_unread(thread);
	g_assert_true(ai_thread_get_unread(thread));
	ai_thread_set_lifecycle(thread, AI_THREAD_SETTLED, 0, "auto-settle", base + 5);
	g_assert_true(ai_thread_record_activity(thread, base + 6));
	g_assert_cmpint(ai_thread_get_lifecycle(thread, base + 6), ==, AI_THREAD_ACTIVE);
	ai_thread_set_lifecycle(thread, AI_THREAD_ARCHIVED, 0, "person", base + 7);
	g_assert_false(ai_thread_record_activity(thread, base + 8));
	g_assert_cmpint(ai_thread_get_lifecycle(thread, base + 8), ==, AI_THREAD_ARCHIVED);

	/* What may be settled without asking. */
	ai_thread_set_lifecycle(thread, AI_THREAD_ACTIVE, 0, "person", base + 9);
	g_assert_false(ai_thread_can_settle(thread, hour, base + 9));
	g_assert_true(ai_thread_can_settle(thread, hour, base + 2 * hour));
	ai_thread_set_field(thread, "status", "INPUT");
	g_assert_false(ai_thread_can_settle(thread, hour, base + 2 * hour));
	ai_thread_set_field(thread, "status", "DONE");
	ai_thread_set_draft(thread, "x", 0, NULL, base);
	g_assert_false(ai_thread_can_settle(thread, hour, base + 2 * hour));
}

static void
test_titles(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new(NULL);

	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, "/help", 1);
	g_assert_cmpint(ai_thread_get_title_source(thread), ==, AI_THREAD_TITLE_NONE);
	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, "\n## Do\tthe  thing\nnow", 2);
	g_assert_cmpstr(ai_thread_get_field(thread, "title"), ==, "Do the thing");
	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, "and then", 3);
	g_assert_cmpstr(ai_thread_get_field(thread, "title"), ==, "Do the thing");
	g_assert_cmpstr(ai_thread_get_field(thread, "preview"), ==, "and then");
	g_assert_true(ai_thread_set_title(thread, "Thing", AI_THREAD_TITLE_MODEL));
	g_assert_true(ai_thread_set_title(thread, "Mine", AI_THREAD_TITLE_PERSON));
	g_assert_false(ai_thread_set_title(thread, "Better", AI_THREAD_TITLE_MODEL));
	g_assert_cmpstr(ai_thread_get_field(thread, "title"), ==, "Mine");
}

static void
test_fork(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new("origin");
	g_autoptr(AiThread) fork = NULL;
	g_autoptr(AiThread) back = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("look");
	g_autoptr(AiMessage) later = ai_message_new_user("later");

	ai_message_add_content_block(message, AI_CONTENT_BLOCK(picture("PIC")));
	ai_thread_append_message(thread, message, 1);
	ai_thread_append_message(thread, later, 2);
	ai_thread_set_field(thread, "native-session-id", "n");
	ai_thread_set_field(thread, "provider", "codex-cli");
	save(box, thread);

	fork = ai_thread_fork(thread, 1, G_MAXUINT);
	save(box, fork);
	back = load(box, ai_thread_get_id(fork));
	g_assert_cmpstr(ai_thread_get_field(back, "parent"), ==, "origin");
	g_assert_cmpstr(ai_thread_get_field(back, "provider"), ==, "codex-cli");
	g_assert_null(ai_thread_get_field(back, "native-session-id"));
	g_assert_cmpuint(ai_thread_get_n_messages(back), ==, 1);
	g_assert_cmpuint(g_list_length(ai_message_get_content_blocks(
		ai_thread_get_messages(back)->data)), ==, 2);
}

static void
test_remove(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new("gone");
	g_autoptr(AiThread) back = NULL;
	g_autoptr(GError) error = NULL;
	GList *all;

	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, "words", 1);
	save(box, thread);
	g_assert_true(ai_thread_store_remove(box->store, "gone", NULL, &error));
	all = ai_thread_store_list(box->store, NULL, NULL);
	g_assert_null(all);
	g_assert_null(ai_thread_store_load(box->store, "gone", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* A window that still has it open does not bring half of it back. */
	ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, "more", 2);
	g_assert_false(ai_thread_store_save(box->store, thread, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);

	g_assert_true(ai_thread_store_restore(box->store, "gone", NULL, &error));
	save(box, thread);
	back = load(box, "gone");
	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 2);

	g_assert_true(ai_thread_store_remove(box->store, "gone", NULL, &error));
	g_assert_cmpuint(ai_thread_store_prune(box->store, 1, NULL, &error), ==, 0);
	g_assert_cmpuint(ai_thread_store_prune(box->store, G_MAXINT64, NULL, &error), ==, 1);
	g_assert_false(ai_thread_store_restore(box->store, "gone", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_null(ai_thread_store_load(box->store, "../escape", NULL, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

/* What ai-gui writes today, with its seconds, its "automatic-title" and a
 * rendered tool line. */
#define GUI_FILE(id, title, updated, extra) \
	"{\n  \"id\" : \"" id "\",\n  \"title\" : \"" title "\",\n" \
	"  \"provider\" : \"claude-code\",\n  \"provider-display\" : \"Claude Code\",\n" \
	"  \"model\" : \"opus\",\n  \"working-directory\" : \"/src/thing\",\n" \
	"  \"project\" : \"/src/thing/.git\",\n  \"created\" : 1700000000,\n" \
	"  \"updated\" : " updated ",\n  \"pinned\" : true,\n" \
	"  \"automatic-title\" : false,\n  \"session-id\" : \"native\",\n" \
	"  \"work-links\" : [ { \"url\" : \"https://example.org/pr/1\"," \
	" \"relationship\" : \"implements\" } ],\n  \"blocks\" : [\n" \
	"    { \"kind\" : \"turn\", \"text\" : \"do it\" },\n" \
	"    { \"kind\" : \"tool\", \"text\" : \"Ran make\" }" extra "\n  ]\n}"

static void
test_import_gui(Box *box, gconstpointer data)
{
	static const gchar *id = "0b9f0d3c-1111-4222-8333-444455556666";
	g_autofree gchar *from = g_build_filename(box->root, "gui", NULL);
	g_autofree gchar *name = g_strconcat(id, ".json", NULL);
	g_autofree gchar *good = g_build_filename(from, name, NULL);
	g_autofree gchar *bad = g_build_filename(from, "bad.json", NULL);
	g_autofree gchar *cut = g_build_filename(from, "cut.json", NULL);
	g_autofree gchar *after = NULL;
	g_autoptr(AiThread) thread = NULL;
	g_autoptr(AiThread) newer = NULL;
	g_autoptr(AiThread) kept = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *original = GUI_FILE("0b9f0d3c-1111-4222-8333-444455556666",
		"My name for it", "1700000100", "");
	const gchar *grown = GUI_FILE("0b9f0d3c-1111-4222-8333-444455556666",
		"My name for it", "1700000200", ",{\"kind\":\"text\",\"text\":\"done\"}");
	const gchar *text;

	g_assert_cmpint(g_mkdir(from, 0700), ==, 0);
	g_assert_true(g_file_set_contents(good, original, -1, NULL));
	g_assert_true(g_file_set_contents(bad, "{\"blocks\":7,\"id\":[]}", -1, NULL));
	g_assert_true(g_file_set_contents(cut, original, 200, NULL));

	g_assert_cmpuint(ai_thread_store_import_gui_sessions(box->store, from, NULL,
	                                                     &error), ==, 1);
	g_assert_no_error(error);
	thread = load(box, id);
	g_assert_cmpstr(ai_thread_get_field(thread, "title"), ==, "My name for it");
	g_assert_cmpint(ai_thread_get_title_source(thread), ==, AI_THREAD_TITLE_PERSON);
	g_assert_cmpstr(ai_thread_get_field(thread, "provider"), ==, "claude-code");
	g_assert_cmpstr(ai_thread_get_field(thread, "directory"), ==, "/src/thing");
	g_assert_cmpstr(ai_thread_get_field(thread, "native-session-id"), ==, "native");
	g_assert_cmpint(ai_thread_get_created(thread), ==,
	                G_GINT64_CONSTANT(1700000000) * G_USEC_PER_SEC);
	g_assert_cmpint(ai_thread_get_updated(thread), ==,
	                G_GINT64_CONSTANT(1700000100) * G_USEC_PER_SEC);
	g_assert_false(ai_thread_get_unread(thread));
	g_assert_cmpint(ai_thread_get_lifecycle(thread, 0), ==, AI_THREAD_PINNED);
	g_assert_cmpuint(ai_thread_get_n_blocks(thread), ==, 2);
	g_assert_cmpuint(ai_thread_get_n_messages(thread), ==, 0);
	g_assert_cmpuint(ai_thread_get_n_links(thread), ==, 1);

	/* Again: nothing to do.  Newer and untouched: brought up to date. */
	g_assert_cmpuint(ai_thread_store_import_gui_sessions(box->store, from, NULL,
	                                                     NULL), ==, 0);
	g_assert_true(g_file_set_contents(good, grown, -1, NULL));
	g_assert_cmpuint(ai_thread_store_import_gui_sessions(box->store, from, NULL,
	                                                     NULL), ==, 1);
	newer = load(box, id);
	g_assert_cmpuint(ai_thread_get_n_blocks(newer), ==, 3);

	/* Touched here: ours from now on. */
	ai_thread_set_title(newer, "Renamed since", AI_THREAD_TITLE_PERSON);
	save(box, newer);
	g_assert_true(g_file_set_contents(good,
		GUI_FILE("0b9f0d3c-1111-4222-8333-444455556666", "x", "1700000300", ""),
		-1, NULL));
	g_assert_cmpuint(ai_thread_store_import_gui_sessions(box->store, from, NULL,
	                                                     NULL), ==, 0);
	kept = load(box, id);
	g_assert_cmpstr(ai_thread_get_field(kept, "title"), ==, "Renamed since");

	/* Removed here: stays removed, trash emptied or not. */
	g_assert_true(ai_thread_store_remove(box->store, id, NULL, NULL));
	g_assert_cmpuint(ai_thread_store_import_gui_sessions(box->store, from, NULL,
	                                                     NULL), ==, 0);
	ai_thread_store_prune(box->store, G_MAXINT64, NULL, NULL);
	g_assert_cmpuint(ai_thread_store_import_gui_sessions(box->store, from, NULL,
	                                                     NULL), ==, 0);

	/* The original is as it was left. */
	g_assert_true(g_file_get_contents(good, &after, NULL, NULL));
	g_assert_nonnull(strstr(after, "1700000300"));
	g_assert_true(ai_thread_get_block(thread, 1, NULL, &text, NULL));
	g_assert_cmpstr(text, ==, "Ran make");
}

static void
test_import_native(Box *box, gconstpointer data)
{
	g_autofree gchar *path = g_build_filename(box->root, "s.jsonl", NULL);
	g_autoptr(AiNativeSession) session = NULL;
	g_autoptr(AiThread) thread = NULL;
	g_autoptr(AiThread) back = NULL;
	g_autoptr(AiViewBlock) group = NULL;
	g_autofree gchar *summary = NULL;
	g_autoptr(GError) error = NULL;
	gint64 when;

	g_assert_true(g_file_set_contents(path,
		"{\"type\":\"user\",\"timestamp\":\"2026-09-08T10:00:00Z\",\"message\":"
		"{\"content\":\"read it\"}}\n"
		"{\"type\":\"assistant\",\"timestamp\":\"2026-09-08T10:00:05Z\",\"message\":"
		"{\"content\":[{\"type\":\"tool_use\",\"id\":\"t\",\"name\":\"Read\","
		"\"input\":{\"file_path\":\"a.c\"}}]}}\n"
		"{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"tool_result\","
		"\"tool_use_id\":\"t\",\"content\":\"int x;\"}]}}\n"
		"{\"type\":\"assistant\",\"timestamp\":\"2026-09-08T10:00:09Z\",\"message\":"
		"{\"content\":[{\"type\":\"text\",\"text\":\"Done.\"}]}}\n", -1, NULL));
	session = ai_native_session_read_file("claude-code", path, "native", &error);
	g_assert_no_error(error);

	thread = ai_thread_new_from_native_session(session, "/src", NULL);
	save(box, thread);
	back = load(box, ai_thread_get_id(thread));
	g_assert_cmpstr(ai_thread_get_field(back, "title"), ==, "read it");
	g_assert_cmpstr(ai_thread_get_field(back, "native-session-id"), ==, "native");
	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 3);
	g_assert_true(ai_thread_get_block(back, 2, NULL, NULL, &when));
	g_assert_cmpint(when, ==, ai_thread_get_updated(back));
	group = ai_thread_dup_view_block(back, 1);
	summary = ai_view_tool_block_get_summary(AI_VIEW_TOOL_BLOCK(group));
	g_assert_cmpstr(summary, ==, "Read a.c");
	g_assert_cmpstr(ai_tool_call_get_result(ai_view_tool_block_get_call(
		AI_VIEW_TOOL_BLOCK(group), 0)), ==, "int x;");
}

/* ================================================================
 * Off the main loop
 * ================================================================ */

typedef struct
{
	guint saved;
	guint failed;
	GList *list;
	AiThread *loaded;
	gboolean done;
	guint beats;
} Loop;

static void
on_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Loop *loop = user_data;

	if (ai_thread_store_save_finish(AI_THREAD_STORE(source), result, NULL))
		loop->saved++;
	else
		loop->failed++;
}

static void
on_list(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Loop *loop = user_data;

	loop->list = ai_thread_store_list_finish(AI_THREAD_STORE(source), result, NULL);
	loop->done = TRUE;
}

static gboolean
on_beat(gpointer user_data)
{
	((Loop *)user_data)->beats++;
	return G_SOURCE_CONTINUE;
}

/* A hundred saves of one thread, changed between each: every caller is
 * answered, the last change is on disk, and a change made while one runs is
 * not lost. */
static void
test_async(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new("busy");
	g_autoptr(AiThread) back = NULL;
	Loop loop = { 0 };
	guint i;

	for (i = 0; i < 100; i++)
	{
		g_autofree gchar *text = g_strdup_printf("%u", i);

		ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TEXT, text, i + 1);
		ai_thread_store_save_async(box->store, thread, NULL, on_saved, &loop);

		if (i % 10 == 0)
			g_main_context_iteration(NULL, FALSE);
	}

	/* At exit: waits for the one that is running and writes the rest. */
	save(box, thread);
	back = load(box, "busy");
	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 100);

	while (loop.saved + loop.failed < 100)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(loop.saved, ==, 100);
	g_clear_object(&back);
	back = load(box, "busy");
	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 100);

	ai_thread_store_list_async(box->store, NULL, on_list, &loop);
	while (!loop.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(g_list_length(loop.list), ==, 1);
	g_assert_false(ai_thread_get_complete(loop.list->data));
	g_list_free_full(loop.list, g_object_unref);
}

/* Somebody else has the lock: the loop keeps turning while a save waits. */
static void
test_heartbeat(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new("waits");
	g_autofree gchar *lock = g_build_filename(
		ai_thread_store_get_directory(box->store), ".lock", NULL);
	g_autofree gchar *command = NULL;
	g_autoptr(GSubprocess) holder = NULL;
	g_autoptr(GDataInputStream) lines = NULL;
	g_autofree gchar *ready = NULL;
	Loop loop = { 0 };
	guint beat;

	save(box, thread);
	command = g_strdup_printf("exec 9<>'%s'; flock 9; echo held; sleep 0.4", lock);
	holder = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL, "sh", "-c",
	                          command, NULL);
	g_assert_nonnull(holder);
	lines = g_data_input_stream_new(g_subprocess_get_stdout_pipe(holder));
	ready = g_data_input_stream_read_line(lines, NULL, NULL, NULL);
	g_assert_cmpstr(ready, ==, "held");

	ai_thread_set_field(thread, "branch", "x");
	beat = g_timeout_add(10, on_beat, &loop);
	ai_thread_store_save_async(box->store, thread, NULL, on_saved, &loop);
	while (loop.saved + loop.failed == 0)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(beat);
	g_assert_cmpuint(loop.saved, ==, 1);
	g_assert_cmpuint(loop.beats, >, 5);
	g_subprocess_wait(holder, NULL, NULL);
}

static void
on_changed(AiThreadStore *store, const gchar *id, gpointer user_data)
{
	if (g_str_equal(id, "watched"))
		*(gboolean *)user_data = TRUE;
}

static gboolean
on_timeout(gpointer user_data)
{
	g_assert_not_reached();
	return G_SOURCE_REMOVE;
}

static void
test_watch(Box *box, gconstpointer data)
{
	g_autoptr(AiThreadStore) other =
		ai_thread_store_new(ai_thread_store_get_directory(box->store));
	g_autoptr(AiThread) thread = ai_thread_new("watched");
	gboolean changed = FALSE;
	guint timeout;

	g_assert_true(ai_thread_store_watch(box->store, NULL));
	g_signal_connect(box->store, "thread-changed", G_CALLBACK(on_changed), &changed);
	g_assert_true(ai_thread_store_save(other, thread, NULL, NULL));
	timeout = g_timeout_add_seconds(20, on_timeout, NULL);
	while (!changed)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(timeout);
}

/* ================================================================
 * Two processes
 * ================================================================ */

#define WRITES (60)

/* The child's half: load once, then add and count, saving each time. */
static int
writer(const gchar *directory, const gchar *who)
{
	g_autoptr(AiThreadStore) store = ai_thread_store_new(directory);
	g_autoptr(AiThread) thread = ai_thread_store_load(store, "both", NULL, NULL);
	g_autoptr(AiUsage) usage = ai_usage_new(1, 1);
	guint i;

	for (i = 0; thread != NULL && i < WRITES; i++)
	{
		g_autofree gchar *text = g_strdup_printf("%s %u", who, i);

		ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TEXT, text, i + 1);
		ai_thread_add_usage(thread, usage, 1);

		if (!ai_thread_store_save(store, thread, NULL, NULL))
			return 1;
	}

	return thread != NULL ? 0 : 1;
}

static void
test_two_processes(Box *box, gconstpointer data)
{
	g_autoptr(AiThread) thread = ai_thread_new("both");
	g_autoptr(AiThread) back = NULL;
	g_autoptr(GSubprocess) a = NULL;
	g_autoptr(GSubprocess) b = NULL;
	const gchar *directory = ai_thread_store_get_directory(box->store);
	guint seen[2] = { 0, 0 };
	gint64 input;
	guint i;

	save(box, thread);
	a = g_subprocess_new(0, NULL, self_path, "--writer", directory, "a", NULL);
	b = g_subprocess_new(0, NULL, self_path, "--writer", directory, "b", NULL);
	g_assert_true(g_subprocess_wait_check(a, NULL, NULL));
	g_assert_true(g_subprocess_wait_check(b, NULL, NULL));

	back = load(box, "both");
	g_assert_cmpuint(ai_thread_get_damaged(back), ==, 0);
	g_assert_cmpuint(ai_thread_get_n_blocks(back), ==, 2 * WRITES);
	ai_thread_get_usage(back, &input, NULL, NULL, NULL, NULL, NULL);
	g_assert_cmpint(input, ==, 2 * WRITES);

	/* Each one's own, in the order it wrote them. */
	for (i = 0; i < 2 * WRITES; i++)
	{
		const gchar *text;
		guint side;
		g_autofree gchar *expected = NULL;

		ai_thread_get_block(back, i, NULL, &text, NULL);
		side = text[0] == 'b';
		expected = g_strdup_printf("%c %u", text[0], seen[side]++);
		g_assert_cmpstr(text, ==, expected);
	}
}

int
main(int argc, char **argv)
{
	g_autofree gchar *home = NULL;
	gint status;

	if (argc == 4 && g_str_equal(argv[1], "--writer"))
		return writer(argv[2], argv[3]);

	self_path = argv[0];
	home = g_dir_make_tmp("ai-store-home-XXXXXX", NULL);
	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_CACHE_HOME", home, TRUE);
	g_test_init(&argc, &argv, NULL);

#define CASE(path, func) g_test_add("/store/thread/" path, Box, NULL, set_up, func, tear_down)
	CASE("round-trip", test_round_trip);
	CASE("unknown-kept", test_unknown_kept);
	CASE("merge", test_merge);
	CASE("split", test_split);
	CASE("truncated", test_truncated);
	CASE("half-saved", test_half_saved);
	CASE("lifecycle", test_lifecycle);
	CASE("titles", test_titles);
	CASE("fork", test_fork);
	CASE("remove", test_remove);
	CASE("import-gui", test_import_gui);
	CASE("import-native", test_import_native);
	CASE("async", test_async);
	CASE("heartbeat", test_heartbeat);
	CASE("watch", test_watch);
	CASE("two-processes", test_two_processes);
#undef CASE

	status = g_test_run();
	g_rmdir(home);
	return status;
}
