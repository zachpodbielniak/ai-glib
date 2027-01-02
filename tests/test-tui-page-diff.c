/*
 * test-tui-page-diff.c - The diff page: folding, comments, what to compare
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "tui-page-test.h"

static void
test_uncommitted(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *wide = NULL;
	g_autofree gchar *narrow = NULL;

	(void)data;
	vcs_seed(f->directory);
	vcs_write(f->directory, "one.txt", "first\nsecond changed\nthird\n");
	vcs_write(f->directory, "new\x1b[31m.txt", "hello \x1b[2J\xe2\x80\xae there\n");
	vcs_remove(f->directory, "dir/two.txt");
	page_open(f, "diff", "uncommitted");
	page_wait(f, "3 files");
	page_wait(f, "second changed");
	text = page_text(f);
	g_assert_nonnull(strstr(text, "two.txt"));
	g_assert_nonnull(strstr(text, "+1"));
	g_assert_null(strchr(text, 0x1b));

	/* side by side from 120 columns on, and u turns it round */
	wide = page_text_at(f, 160, NULL);
	g_assert_nonnull(strstr(wide, "side by side"));
	narrow = page_text_at(f, 60, NULL);
	g_assert_nonnull(strstr(narrow, "unified"));
	g_assert_nonnull(page_text_at(f, 100, NULL));
	page_press(f, "u");
	g_assert_true(page_has(f, "side by side"));
	page_press(f, "u");

	/* a file folds under the cursor */
	page_go(f, "one.txt");
	page_press(f, "RET");
	g_assert_false(page_has(f, "second changed"));
	page_press(f, "TAB");
	g_assert_true(page_has(f, "second changed"));
}

static void
test_moving(PageFixture *f, gconstpointer data)
{
	GString *long_text = g_string_new(NULL);
	GString *changed = g_string_new(NULL);
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *file = NULL;
	guint i;

	(void)data;
	for (i = 1; i <= 60; i++)
	{
		g_string_append_printf(long_text, "line %u\n", i);
		g_string_append_printf(changed, i == 5 || i == 50 ? "LINE %u\n" : "line %u\n", i);
	}
	vcs_write(f->directory, "a.txt", long_text->str);
	vcs_write(f->directory, "b.txt", "b\n");
	vcs_git(f->directory, "add", "-A");
	vcs_git(f->directory, "commit", "-qm", "x");
	vcs_write(f->directory, "a.txt", changed->str);
	vcs_write(f->directory, "b.txt", "bb\n");
	page_open(f, "diff", "uncommitted");
	page_wait(f, "LINE 50");
	page_press(f, "< ]");
	first = page_line(f);
	g_assert_nonnull(strstr(first, "@@"));
	page_press(f, "]");
	second = page_line(f);
	g_assert_nonnull(strstr(second, "@@"));
	g_assert_cmpstr(first, !=, second);
	page_press(f, "}");
	file = page_line(f);
	g_assert_nonnull(strstr(file, "b.txt"));
	page_press(f, "{");
	page_go(f, "LINE 50");
	page_press(f, "e");
	g_test_message("%s", f->suspended);
	g_assert_nonnull(strstr(f->suspended, "vi +50 "));
	g_assert_true(g_str_has_suffix(f->suspended, "/a.txt"));

	/* lines around, and blanks */
	g_assert_false(page_has(f, "line 20"));
	page_press(f, "+ + +");
	page_wait(f, "line 20");
	g_string_free(long_text, TRUE);
	g_string_free(changed, TRUE);
}

static void
test_whitespace(PageFixture *f, gconstpointer data)
{
	(void)data;
	vcs_seed(f->directory);
	vcs_write(f->directory, "one.txt", "first\n  second\nthird\n");
	page_open(f, "diff", "uncommitted");
	page_wait(f, "1 file");
	page_press(f, "w");
	page_wait(f, "whitespace ignored");
	page_wait(f, "Nothing is different");
}

static void
test_comments(PageFixture *f, gconstpointer data)
{
	const gchar *sent;

	(void)data;
	vcs_seed(f->directory);
	vcs_write(f->directory, "one.txt", "first\nsecond new\nthird new\n");
	page_open(f, "diff", "uncommitted");
	page_wait(f, "third new");
	page_press(f, "s");
	g_assert_nonnull(strstr(f->message, "no comments"));

	/* one line */
	page_go(f, "second new");
	page_until(f, (page_press(f, "c"), ai_minibuffer_get_state(f->minibuffer) == AI_MINIBUFFER_PROMPT));
	page_expect_prompt(f, "line 2:");
	page_answer(f, "why new?");
	g_assert_true(page_has(f, "why new?"));
	g_assert_true(page_has(f, "1 comment"));

	/* a range */
	page_go(f, "second new");
	page_press(f, "m j j c");
	page_expect_prompt(f, "lines 2-3");
	page_answer(f, "both of them");
	g_assert_true(page_has(f, "lines 2-3"));

	/* a cancelled prompt does nothing */
	page_go(f, "third new");
	page_press(f, "c");
	ai_minibuffer_cancel(f->minibuffer);
	g_assert_true(page_has(f, "2 comments"));

	/* they are still there in another page */
	page_spin();
	g_usleep(50000);
	page_open(f, "diff", "uncommitted");
	page_wait(f, "both of them");

	/* edit and delete */
	page_go(f, "why new?");
	page_press(f, "RET");
	page_answer(f, "why, oh why?");
	g_assert_true(page_has(f, "why, oh why?"));
	page_go(f, "both of them");
	page_press(f, "d");
	page_confirm(f, "Delete this comment?");
	g_assert_false(page_has(f, "both of them"));

	/* RET alone is "No" */
	page_press(f, "s");
	page_expect_prompt(f, "Send 1 comment to the agent");
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	g_assert_cmpuint(f->submitted->len, ==, 0);
	page_press(f, "s");
	page_confirm(f, "Send 1 comment");
	g_assert_cmpuint(f->submitted->len, ==, 1);
	sent = g_ptr_array_index(f->submitted, 0);
	g_assert_nonnull(strstr(sent, "one.txt:2"));
	g_assert_nonnull(strstr(sent, "why, oh why?"));
	g_assert_false(page_has(f, "oh why"));
}

static void
test_turns(PageFixture *f, gconstpointer data)
{
	const gchar *session = ai_work_session_get_id(f->work);
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->directory, session);
	g_autoptr(GError) error = NULL;
	guint i;

	(void)data;
	vcs_seed(f->directory);
	page_open(f, "diff", NULL);
	page_wait(f, "t shows something else");
	g_assert_true(page_has(f, "No turn"));

	for (i = 1; i <= 2; i++)
	{
		g_autofree gchar *text = g_strdup_printf("turn %u wrote this\n", i);

		g_object_unref(ai_checkpoint_store_capture(store, AI_CHECKPOINT_BEFORE_TURN, (gint)i, NULL, NULL, &error));
		g_assert_no_error(error);
		vcs_write(f->directory, "one.txt", text);
		g_object_unref(ai_checkpoint_store_capture(store, AI_CHECKPOINT_AFTER_TURN, (gint)i, NULL, NULL, &error));
		g_assert_no_error(error);
	}
	page_press(f, "g");
	page_wait(f, "turn 2 wrote");
	page_press(f, "(");
	page_wait(f, "first");
	g_assert_true(page_has(f, "turn 1 wrote"));
	g_assert_false(page_has(f, "turn 2 wrote"));
	page_press(f, ")");
	page_wait(f, "turn 2 wrote");
	page_press(f, ")");
	g_assert_nonnull(strstr(f->message, "latest turn"));

	/* two checkpoints */
	page_press(f, "t");
	page_expect_prompt(f, "Show:");
	page_answer(f, "checkpoints");
	page_expect_prompt(f, "Compare checkpoint");
	page_answer(f, "before turn 1");
	page_expect_prompt(f, "With:");
	page_answer(f, "now");
	page_wait(f, "turn 2 wrote");
	g_assert_true(page_has(f, "first"));

	/* a commit, and a branch */
	page_press(f, "t");
	page_answer(f, "A commit");
	page_expect_prompt(f, "Show commit");
	page_answer(f, "seed");
	page_wait(f, "3 files");
	page_open(f, "diff", "branch nowhere");
	page_wait(f, "Could not load");
}

static void
test_outside(PageFixture *f, gconstpointer data)
{
	(void)data;
	g_free(f->directory);
	f->directory = g_strdup(f->vcs.state);
	page_open(f, "diff", "uncommitted");
	page_wait(f, "Could not load the changes");
	page_press(f, "g");
	page_wait(f, "Could not load the changes");
	/* gone while it still loads */
	page_open(f, "diff", "uncommitted");
	page_shut(f);
}

int
main(int argc, char *argv[])
{
	page_test_init(&argc, &argv);
	PAGE_TEST("/tui-page/diff/uncommitted", test_uncommitted);
	PAGE_TEST("/tui-page/diff/moving", test_moving);
	PAGE_TEST("/tui-page/diff/whitespace", test_whitespace);
	PAGE_TEST("/tui-page/diff/comments", test_comments);
	PAGE_TEST("/tui-page/diff/turns", test_turns);
	PAGE_TEST("/tui-page/diff/outside", test_outside);
	return g_test_run();
}
