/*
 * test-tui-page-changes.c - The repository page: staging, committing, pushing
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "tui-page-test.h"

static gchar *
staged(PageFixture *f)
{
	return vcs_git_out(f->directory, "diff", "--cached", "--name-only");
}

static void
test_staging(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *first = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *all = NULL;

	(void)data;
	page_open(f, "changes", NULL);
	page_wait(f, "Nothing to commit");
	vcs_seed(f->directory);
	vcs_write(f->directory, "one.txt", "changed\n");
	vcs_write(f->directory, "*.txt", "a star\n");
	vcs_write(f->directory, "odd \x1b]0;x\x07 name", "x\n");
	page_press(f, "g");
	page_wait(f, "On main, not pushed yet");
	page_wait(f, "Untracked (2)");

	/* its diff is under it */
	page_go(f, "one.txt");
	page_press(f, "TAB");
	page_wait(f, "changed");
	page_wait(f, "second");
	page_press(f, "TAB");

	page_go(f, "modified");
	page_press(f, "s");
	page_wait(f, "Staged (1)");
	first = staged(f);
	g_assert_cmpstr(first, ==, "one.txt");

	/* a name is a name: staging the star stages one file */
	page_go(f, "*.txt");
	page_press(f, "s");
	page_wait(f, "Staged (2)");
	page_wait(f, "Untracked (1)");

	/* a whole section */
	page_go(f, "Staged (2)");
	page_press(f, "u");
	page_wait(f, "Untracked (2)");
	none = staged(f);
	g_assert_cmpstr(none, ==, "");
	page_press(f, "S");
	page_wait(f, "Staged (3)");
	all = staged(f);
	g_assert_nonnull(strstr(all, "one.txt"));
	page_press(f, "U");
	page_wait(f, "Not staged (1)");

	page_press(f, "u");
	g_assert_nonnull(strstr(f->message, "staged file"));
}

/* Thrown away after a yes, and in a checkpoint first. */
static void
test_discard(PageFixture *f, gconstpointer data)
{
	(void)data;
	vcs_seed(f->directory);
	vcs_write(f->directory, "one.txt", "changed\n");
	vcs_write(f->directory, "new.txt", "mine\n");
	page_open(f, "changes", NULL);
	page_wait(f, "Untracked (1)");
	page_go(f, "one.txt");
	page_press(f, "x");
	page_expect_prompt(f, "Discard the changes of one.txt?");
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	page_spin();
	vcs_assert_file(f->directory, "one.txt", "changed\n");
	page_press(f, "x");
	page_confirm(f, "Discard the changes of one.txt?");
	page_until(f, !page_has(f, "one.txt"));
	vcs_assert_file(f->directory, "one.txt", "first\nsecond\nthird\n");
	page_go(f, "new.txt");
	page_press(f, "x");
	page_confirm(f, "Delete new.txt?");
	page_wait(f, "Nothing to commit");
	g_assert_false(vcs_exists(f->directory, "new.txt"));
	{
		g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->directory, ai_work_session_get_id(f->work));
		g_autolist(AiCheckpoint) kept = ai_checkpoint_store_list(store, NULL, NULL);

		g_assert_cmpuint(g_list_length(kept), ==, 2);
	}
}

static void
test_commit(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *hooks = g_build_filename(f->directory, ".git", "hooks", NULL);
	g_autofree gchar *subject = NULL;
	g_autofree gchar *still = NULL;
	g_autofree gchar *all = NULL;
	g_autofree gchar *clean = NULL;
	g_autoptr(AiTextGenerator) generator = ai_text_generator_new(NULL);

	(void)data;
	vcs_seed(f->directory);
	g_mkdir_with_parents(hooks, 0755);
	vcs_write_script(hooks, "pre-commit", "#!/bin/sh\nexit 0\n");
	vcs_write(f->directory, "one.txt", "1\n");
	vcs_write(f->directory, "two.txt", "2\n");
	page_open(f, "changes", NULL);
	page_wait(f, "one.txt");
	page_go(f, "one.txt");
	page_press(f, "s");
	page_wait(f, "Staged (1)");
	page_press(f, "c");
	page_expect_prompt(f, "Commit 1 file.");
	page_answer(f, "Type one line");
	page_expect_prompt(f, "Message:");
	page_answer(f, "fix: the first");
	page_expect_prompt(f, "Commit 1 file to main?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "fix: the first"));
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "pre-commit"));
	page_confirm(f, "Commit 1 file");
	page_until(f, g_strcmp0(f->message, "Committed") == 0);
	page_until(f, !page_has(f, "Staged (1)"));
	subject = vcs_git_out(f->directory, "log", "-1", "--format=%s");
	g_assert_cmpstr(subject, ==, "fix: the first");

	/* no is no, with RET alone */
	page_press(f, "c");
	page_expect_prompt(f, "commit all 1 file, untracked ones too");
	page_answer(f, "Type one line");
	page_answer(f, "never");
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	page_spin();
	still = vcs_git_out(f->directory, "log", "-1", "--format=%s");
	g_assert_cmpstr(still, ==, "fix: the first");

	/* written for them; no model is set up, so from the files alone */
	ai_tui_share(f->conversation, "text-generator", generator, NULL);
	page_press(f, "c");
	page_answer(f, "Have it written");
	page_confirm(f, "Commit all 1 file to main?");
	page_until(f, g_strcmp0(f->message, "Committed") == 0);
	page_wait(f, "Nothing to commit");
	all = vcs_git_out(f->directory, "log", "-1", "--format=%s");
	g_assert_nonnull(strstr(all, "two.txt"));
	clean = vcs_git_out(f->directory, "status", "--porcelain");
	g_assert_cmpstr(clean, ==, "");
}

static void
test_hook_refuses(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *hooks = g_build_filename(f->directory, ".git", "hooks", NULL);

	(void)data;
	vcs_seed(f->directory);
	g_mkdir_with_parents(hooks, 0755);
	vcs_write_script(hooks, "pre-commit", "#!/bin/sh\necho 'lint says no' >&2\nexit 1\n");
	vcs_write(f->directory, "one.txt", "1\n");
	page_open(f, "changes", NULL);
	page_wait(f, "one.txt");
	page_press(f, "S");
	page_wait(f, "Staged (1)");
	page_press(f, "c");
	page_answer(f, "Type one line");
	page_answer(f, "x");
	page_confirm(f, "Commit 1 file");
	page_wait(f, "Committing failed");
	g_assert_true(page_has(f, "Staged (1)"));
	/* reading again takes the message away */
	page_press(f, "g");
	g_assert_false(page_has(f, "Committing failed"));
}

static void
test_push_and_request(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *remote = g_build_filename(f->vcs.root, "github", "o", "r.git", NULL);
	g_autofree gchar *there = NULL;
	g_autofree gchar *here = NULL;
	g_autofree gchar *calls = NULL;
	g_auto(GStrv) links = NULL;

	(void)data;
	page_forge(f);
	vcs_seed(f->directory);
	g_assert_cmpint(g_mkdir_with_parents(remote, 0755), ==, 0);
	vcs_git(remote, "init", "-q", "--bare");
	vcs_git(f->directory, "remote", "add", "origin", remote);
	vcs_git(f->directory, "push", "-q", "origin", "main");
	vcs_git(f->directory, "fetch", "-q");
	vcs_git(f->directory, "checkout", "-q", "-b", "topic");
	vcs_write(f->directory, "one.txt", "1\n");
	vcs_git(f->directory, "commit", "-qam", "feat: a topic");
	page_open(f, "changes", NULL);
	page_wait(f, "On topic, not pushed yet");
	page_press(f, "r");
	g_assert_nonnull(strstr(f->message, "Push topic first"));
	page_press(f, "P");
	page_confirm(f, "Push a new branch: refs/heads/topic to origin?");
	page_wait(f, "level with origin/topic");
	there = vcs_git_out(remote, "rev-parse", "topic");
	here = vcs_git_out(f->directory, "rev-parse", "HEAD");
	g_assert_cmpstr(there, ==, here);
	page_press(f, "P");
	g_assert_nonnull(strstr(f->message, "already"));

	/* the same repository, as a forge names it */
	vcs_git(f->directory, "config", "remote.origin.url", "https://github.com/o/r.git");
	page_forge_answer(f, "repos_o_r_pulls",
		"{\"number\":7,\"title\":\"feat: a topic\",\"state\":\"open\",\"html_url\":\"https://github.com/o/r/pull/7\","
		"\"user\":{\"login\":\"me\"},\"head\":{\"ref\":\"topic\",\"sha\":\"abc\"},\"base\":{\"ref\":\"main\"}}");
	page_forge_answer(f, "repos_o_r", "{\"id\":1,\"default_branch\":\"main\"}");
	page_press(f, "r");
	page_expect_prompt(f, "Title and description for topic");
	page_answer(f, "From its commits");
	page_expect_prompt(f, "Publicly ask to merge topic into main?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "feat: a topic"));
	page_answer(f, "draft");
	page_until(f, f->opened != NULL);
	g_assert_cmpstr(f->opened, ==, "pr 7");
	calls = page_forge_calls(f);
	g_assert_nonnull(strstr(calls, "\"draft\":true"));
	g_assert_nonnull(strstr(calls, "\"title\":\"feat: a topic\""));
	links = ai_work_session_dup_links(f->work);
	g_assert_cmpstr(links[0], ==, "https://github.com/o/r/pull/7");
}

static void
test_repositories(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *a = g_build_filename(f->vcs.root, "several", "alpha", NULL);
	g_autofree gchar *b = g_build_filename(f->vcs.root, "several", "beta", NULL);
	g_autofree gchar *in_b = NULL;

	(void)data;
	g_mkdir_with_parents(a, 0755);
	g_mkdir_with_parents(b, 0755);
	vcs_git(a, "init", "-q");
	vcs_git(b, "init", "-q");
	vcs_write(a, "file-a", "a\n");
	vcs_write(b, "file-b", "b\n");
	g_free(f->directory);
	f->directory = g_path_get_dirname(a);
	page_open(f, "changes", NULL);
	page_wait(f, "alpha");
	page_wait(f, "file-b");
	page_go(f, "file-b");
	page_press(f, "s");
	page_wait(f, "Staged (1)");
	in_b = vcs_git_out(b, "diff", "--cached", "--name-only");
	g_assert_cmpstr(in_b, ==, "file-b");
}

static void
test_no_repository(PageFixture *f, gconstpointer data)
{
	(void)data;
	g_free(f->directory);
	f->directory = g_strdup(f->vcs.state);
	page_open(f, "changes", NULL);
	page_wait(f, "no git repository");
	page_press(f, "c");
	g_assert_nonnull(strstr(f->message, "no repository"));
}

int
main(int argc, char *argv[])
{
	page_test_init(&argc, &argv);
	PAGE_TEST("/tui-page/changes/staging", test_staging);
	PAGE_TEST("/tui-page/changes/commit", test_commit);
	PAGE_TEST("/tui-page/changes/discard", test_discard);
	PAGE_TEST("/tui-page/changes/hook-refuses", test_hook_refuses);
	PAGE_TEST("/tui-page/changes/push-and-request", test_push_and_request);
	PAGE_TEST("/tui-page/changes/repositories", test_repositories);
	PAGE_TEST("/tui-page/changes/no-repository", test_no_repository);
	return g_test_run();
}
