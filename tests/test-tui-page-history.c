/*
 * test-tui-page-history.c - Checkpoints and worktrees
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "tui-page-test.h"

static void
run_turn(PageFixture *f, AiCheckpointStore *store, gint turn, const gchar *text)
{
	g_autoptr(GError) error = NULL;

	g_object_unref(ai_checkpoint_store_capture(store, AI_CHECKPOINT_BEFORE_TURN, turn, NULL, NULL, &error));
	g_assert_no_error(error);
	if (text != NULL)
		vcs_write(f->directory, "one.txt", text);
	g_object_unref(ai_checkpoint_store_capture(store, AI_CHECKPOINT_AFTER_TURN, turn, NULL, NULL, &error));
	g_assert_no_error(error);
}

static void
test_restore(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->directory, ai_work_session_get_id(f->work));

	(void)data;
	vcs_seed(f->directory);
	page_open(f, "checkpoints", NULL);
	page_wait(f, "No turn of this session");
	run_turn(f, store, 1, "one\n");
	run_turn(f, store, 2, "two\n");
	run_turn(f, store, 3, NULL);
	vcs_write(f->directory, "extra.txt", "later\n");
	page_press(f, "g");
	page_wait(f, "Turns (3)");
	g_assert_true(page_has(f, "no files"));
	page_go(f, "turn 2");
	page_press(f, "TAB");
	g_assert_true(page_has(f, "one.txt"));
	page_press(f, "RET");
	g_assert_cmpstr(f->opened, ==, "diff turn 2");

	/* the plan is drawn, and nothing is written for a No */
	page_press(f, "R");
	page_expect_prompt(f, "Go back to the files");
	page_answer(f, "Before turn 2");
	page_expect_prompt(f, "before turn 2?");
	g_assert_true(page_has(f, "What going back would do"));
	g_assert_true(page_has(f, "overwrite"));
	g_assert_true(page_has(f, "extra.txt"));
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	vcs_assert_file(f->directory, "one.txt", "two\n");
	page_press(f, "x");
	g_assert_false(page_has(f, "What going back"));

	page_press(f, "R");
	page_answer(f, "Before turn 2");
	page_confirm(f, "before turn 2?");
	page_wait(f, "u undoes the last going back");
	vcs_assert_file(f->directory, "one.txt", "one\n");
	g_assert_false(vcs_exists(f->directory, "extra.txt"));
	page_wait(f, "Other copies (1)");

	page_press(f, "u");
	page_confirm(f, "before you went back?");
	page_until(f, vcs_exists(f->directory, "extra.txt"));
	page_until(f, strstr(f->message, "before you went back. u undoes") != NULL);
	vcs_assert_file(f->directory, "one.txt", "two\n");

	page_press(f, "c");
	page_answer(f, "my copy");
	page_wait(f, "my copy");
	page_press(f, "c");
	page_answer(f, "again");
	page_until(f, strstr(f->message, "Nothing has changed") != NULL);
	page_go(f, "my copy");
	page_press(f, "d");
	g_assert_true(g_str_has_prefix(f->opened, "diff between "));
}

/* What changed between the plan and the yes is not overwritten. */
static void
test_changed_meanwhile(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->directory, ai_work_session_get_id(f->work));

	(void)data;
	vcs_seed(f->directory);
	run_turn(f, store, 1, "one\n");
	page_open(f, "checkpoints", "1");
	page_wait(f, "Turns (1)");
	page_press(f, "R");
	page_answer(f, "Before turn 1");
	page_expect_prompt(f, "before turn 1?");
	vcs_write(f->directory, "one.txt", "typed just now\n");
	page_answer(f, "Yes");
	page_wait(f, "have changed since the plan");
	vcs_assert_file(f->directory, "one.txt", "typed just now\n");
	page_confirm(f, "before turn 1?");
	page_wait(f, "u undoes");
	vcs_assert_file(f->directory, "one.txt", "first\nsecond\nthird\n");
}

static void
test_worktrees(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *made = NULL;
	g_autoptr(AiWorktrees) worktrees = NULL;
	GList *list;

	(void)data;
	vcs_seed(f->directory);
	page_open(f, "worktrees", NULL);
	page_wait(f, "Only the repository itself");
	page_press(f, "n");
	page_answer(f, "side");
	page_expect_prompt(f, "Start from");
	page_answer(f, "");
	page_wait(f, "Worktrees (2)");
	page_go(f, "side");
	page_press(f, "TAB");
	page_wait(f, "nothing would be lost");
	g_assert_true(page_has(f, "this session"));

	worktrees = ai_worktrees_new(f->directory);
	list = ai_worktrees_list(worktrees, NULL, NULL);
	made = g_strdup(ai_worktree_get_path(g_list_last(list)->data));
	g_list_free_full(list, g_object_unref);
	vcs_write(made, "work.txt", "not committed\n");
	page_press(f, "g");
	page_wait(f, "Kept because");
	g_assert_true(page_has(f, "changes"));
	page_press(f, "d");
	g_assert_nonnull(strstr(f->opened, "diff in="));

	/* clean-up keeps it; removing it by name asks in other words */
	page_press(f, "C");
	page_answer(f, "Any of these");
	page_wait(f, "Cleaning up would remove 0");
	page_go(f, "side");
	page_press(f, "D");
	page_expect_prompt(f, "although something is in it?");
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	g_assert_true(g_file_test(made, G_FILE_TEST_IS_DIR));
	vcs_remove(made, "work.txt");
	page_press(f, "s");
	page_wait(f, "settled");
	page_press(f, "C");
	page_answer(f, "Settled");
	page_expect_prompt(f, "Remove the 1 worktree");
	g_assert_true(page_has(f, "would remove 1 of 1"));
	page_answer(f, "Yes");
	page_wait(f, "Worktrees (1)");
	g_assert_false(g_file_test(made, G_FILE_TEST_IS_DIR));
	page_press(f, "D");
	g_assert_nonnull(strstr(f->message, "repository itself"));
}

/* What the project runs in a new worktree is shown and asked for once. */
static void
test_worktree_scripts(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *project = NULL;
	g_autoptr(AiWorktrees) worktrees = NULL;
	g_autolist(AiWorktree) list = NULL;
	const gchar *made;

	(void)data;
	vcs_seed(f->directory);
	vcs_write(f->directory, ".ai-glib.yaml",
		"version: 1\nscripts:\n  setup: { run: [sh, -c, \"echo prepared > ready.txt\"], run-on-worktree-create: true }\n");
	vcs_git(f->directory, "add", "-A");
	vcs_git(f->directory, "commit", "-qm", "project");
	page_open(f, "worktrees", NULL);
	page_wait(f, "Only the repository itself");
	page_press(f, "N");
	page_answer(f, "side");
	page_expect_prompt(f, "Start from");
	page_answer(f, "");
	page_wait(f, "waits for your approval");
	page_expect_prompt(f, "The project wants to run this in it");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "echo prepared > ready.txt"));
	worktrees = ai_worktrees_new(f->directory);
	list = ai_worktrees_list(worktrees, NULL, NULL);
	made = ai_worktree_get_path(g_list_last(list)->data);
	g_assert_false(vcs_exists(made, "ready.txt"));
	page_answer(f, "Yes");
	page_until(f, vcs_exists(made, "ready.txt"));
	page_until(f, strstr(f->message, "The worktree is ready") != NULL);

	page_press(f, "n");
	page_answer(f, "second");
	page_expect_prompt(f, "Start from");
	page_answer(f, "");
	page_wait(f, "Worktrees (3)");
	project = vcs_git_out(f->directory, "worktree", "list", "--porcelain");
	g_assert_nonnull(strstr(project, "refs/heads/second"));
	g_assert_false(page_has(f, "waits for your approval"));
}

/* `worktrees:` is about the ones made here too. */
static void
test_worktree_settings(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *config = g_build_filename(g_get_user_config_dir(), "ai-glib", NULL);
	g_autofree gchar *trees = g_strconcat(f->directory, "-trees", NULL);
	g_autofree gchar *text = g_strdup_printf("worktrees:\n  location: %s\n  branch-prefix: mine/\n", trees);
	g_autoptr(AiWorktrees) worktrees = NULL;
	g_autolist(AiWorktree) list = NULL;
	AiWorktree *made;

	(void)data;
	vcs_seed(f->directory);
	g_assert_cmpint(g_mkdir_with_parents(config, 0700), ==, 0);
	vcs_write(config, "config.yaml", text);
	page_open(f, "worktrees", NULL);
	page_wait(f, "Only the repository itself");
	page_press(f, "n");
	page_answer(f, "");
	page_expect_prompt(f, "Start from");
	page_answer(f, "");
	page_wait(f, "Worktrees (2)");
	vcs_remove(config, "config.yaml");
	worktrees = ai_worktrees_new(f->directory);
	list = ai_worktrees_list(worktrees, NULL, NULL);
	made = g_list_last(list)->data;
	g_assert_true(g_str_has_prefix(ai_worktree_get_path(made), trees));
	g_assert_true(g_str_has_prefix(ai_worktree_get_branch(made), "mine/"));
}

/* One worktree's changes on the diff page, by "in=". */
static void
test_diff_elsewhere(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *other = g_build_filename(f->vcs.root, "work", "a b", NULL);
	g_autofree gchar *escaped = g_uri_escape_string(other, "/", FALSE);
	g_autofree gchar *argument = g_strdup_printf("in=%s uncommitted", escaped);

	(void)data;
	vcs_seed(f->directory);
	vcs_git(f->directory, "worktree", "add", "-q", other, "-b", "x");
	vcs_write(other, "one.txt", "over there\n");
	page_open(f, "diff", argument);
	page_wait(f, "over there");
}

static void
test_closed_early(PageFixture *f, gconstpointer data)
{
	(void)data;
	vcs_seed(f->directory);
	page_open(f, "checkpoints", NULL);
	page_open(f, "worktrees", NULL);
	page_press(f, "n");
	/* the question goes with its page */
	page_shut(f);
	g_assert_cmpint(ai_minibuffer_get_state(f->minibuffer), !=, AI_MINIBUFFER_PROMPT);
}

int
main(int argc, char *argv[])
{
	page_test_init(&argc, &argv);
	PAGE_TEST("/tui-page/checkpoints/restore", test_restore);
	PAGE_TEST("/tui-page/checkpoints/changed-meanwhile", test_changed_meanwhile);
	PAGE_TEST("/tui-page/worktrees/life", test_worktrees);
	PAGE_TEST("/tui-page/worktrees/scripts", test_worktree_scripts);
	PAGE_TEST("/tui-page/worktrees/settings", test_worktree_settings);
	PAGE_TEST("/tui-page/worktrees/diff", test_diff_elsewhere);
	PAGE_TEST("/tui-page/closed-early", test_closed_early);
	return g_test_run();
}
