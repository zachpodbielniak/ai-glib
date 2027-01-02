/*
 * test-vcs-changes.c - Staging by file, and a forge's issues
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "test-vcs-util.h"

/* "state[+] path" for each, + when it is staged. */
static gchar *
listing(AiGitChanges *changes)
{
	g_autolist(AiGitChange) list = NULL;
	g_autoptr(GError) error = NULL;
	GString *text = g_string_new(NULL);
	GList *l;

	list = ai_git_changes_list(changes, NULL, &error);
	g_assert_no_error(error);
	for (l = list; l != NULL; l = l->next)
	{
		g_autofree gchar *path = ai_git_change_dup_display_path(l->data);

		g_string_append_printf(text, "%s%s %s\n", ai_git_change_get_state(l->data), ai_git_change_get_staged(l->data) ? "+" : "", path);
	}
	return g_string_free(text, FALSE);
}

#define assert_listing(changes, expected) \
	G_STMT_START { \
		g_autofree gchar *listed_ = listing(changes); \
		g_assert_cmpstr(listed_, ==, expected); \
	} G_STMT_END

static void
test_states(VcsFixture *f, gconstpointer data)
{
	static const gchar *const one[] = { "one.txt", NULL };
	static const gchar *const star[] = { "*.txt", NULL };
	static const gchar *const gone[] = { "dir/two.txt", NULL };
	static const gchar *const moved[] = { "one.txt", "moved.txt", NULL };
	static const gchar *const bad[] = { "../outside", NULL };
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(f->repo);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *index = NULL;

	(void)data;
	vcs_seed(f->repo);
	assert_listing(changes, "");
	vcs_write(f->repo, "one.txt", "changed\n");
	vcs_write(f->repo, "*.txt", "a star\n");
	vcs_write(f->repo, "ignored.log", "x\n");
	vcs_remove(f->repo, "dir/two.txt");
	assert_listing(changes, "deleted dir/two.txt\nmodified one.txt\nuntracked *.txt\n");

	g_assert_true(ai_git_changes_stage(changes, star, TRUE, NULL, &error));
	g_assert_no_error(error);
	assert_listing(changes, "new+ *.txt\ndeleted dir/two.txt\nmodified one.txt\n");
	g_assert_true(ai_git_changes_stage(changes, star, FALSE, NULL, &error));
	g_assert_true(ai_git_changes_stage(changes, gone, TRUE, NULL, &error));

	/* staged and changed again is there twice */
	g_assert_true(ai_git_changes_stage(changes, one, TRUE, NULL, &error));
	vcs_write(f->repo, "one.txt", "changed twice\n");
	assert_listing(changes, "deleted+ dir/two.txt\nmodified+ one.txt\nmodified one.txt\nuntracked *.txt\n");

	/* the file itself is never touched */
	g_assert_true(ai_git_changes_stage(changes, one, FALSE, NULL, &error));
	vcs_assert_file(f->repo, "one.txt", "changed twice\n");

	g_assert_false(ai_git_changes_stage(changes, bad, TRUE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME);
	g_clear_error(&error);

	vcs_git(f->repo, "checkout", "-q", "HEAD", "--", ".");
	vcs_git(f->repo, "mv", "one.txt", "moved.txt");
	assert_listing(changes, "renamed+ one.txt -> moved.txt\nuntracked *.txt\n");
	g_assert_true(ai_git_changes_stage(changes, moved, FALSE, NULL, &error));
	index = vcs_git_out(f->repo, "diff", "--cached", "--name-only");
	g_assert_cmpstr(index, ==, "");
}

/* Exactly the files that were named, each as it is listed, and all of it in
 * a checkpoint that brings them back. */
static void
test_discard(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(f->repo);
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) kept = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *one = NULL;
	GList *list;
	GList *l;
	GList *chosen = NULL;

	(void)data;
	vcs_seed(f->repo);
	one = vcs_read(f->repo, "one.txt");
	vcs_write(f->repo, "one.txt", "staged\n");
	vcs_write(f->repo, "staged-new.txt", "new\n");
	vcs_git(f->repo, "add", "one.txt", "staged-new.txt");
	vcs_write(f->repo, "one.txt", "and more\n");
	vcs_write(f->repo, "*.txt", "a star\n");
	vcs_write(f->repo, "other.txt", "stays\n");
	vcs_remove(f->repo, "dir/two.txt");

	/* what is not staged goes back to what is */
	list = ai_git_changes_list(changes, NULL, &error);
	g_assert_no_error(error);
	for (l = list; l != NULL; l = l->next)
		if (!ai_git_change_get_staged(l->data) && g_strcmp0(ai_git_change_get_path(l->data), "one.txt") == 0)
			chosen = g_list_append(chosen, l->data);
	kept = ai_git_changes_discard(changes, chosen, "s1", NULL, &error);
	g_assert_no_error(error);
	vcs_assert_file(f->repo, "one.txt", "staged\n");
	vcs_assert_file(f->repo, "*.txt", "a star\n");
	g_assert_cmpstr(ai_checkpoint_get_label(kept), ==, "Before discarding one.txt");
	g_clear_object(&kept);
	g_clear_pointer(&chosen, g_list_free);
	g_list_free_full(list, g_object_unref);

	/* staged ones to the commit, an untracked one is deleted: and no other */
	list = ai_git_changes_list(changes, NULL, &error);
	for (l = list; l != NULL; l = l->next)
		if (g_strcmp0(ai_git_change_get_path(l->data), "other.txt") != 0)
			chosen = g_list_append(chosen, l->data);
	kept = ai_git_changes_discard(changes, chosen, "s1", NULL, &error);
	g_assert_no_error(error);
	assert_listing(changes, "untracked other.txt\n");
	vcs_assert_file(f->repo, "one.txt", one);
	g_assert_false(vcs_exists(f->repo, "staged-new.txt"));
	g_assert_false(vcs_exists(f->repo, "*.txt"));
	g_assert_true(vcs_exists(f->repo, "dir/two.txt"));
	g_list_free(chosen);
	g_list_free_full(list, g_object_unref);

	plan = ai_checkpoint_store_plan_restore(store, kept, NULL, &error);
	g_assert_no_error(error);
	done = ai_checkpoint_store_restore(store, plan, AI_CHECKPOINT_RESTORE_NONE, NULL, &error);
	g_assert_no_error(error);
	vcs_assert_file(f->repo, "one.txt", "staged\n");
	vcs_assert_file(f->repo, "staged-new.txt", "new\n");
	vcs_assert_file(f->repo, "*.txt", "a star\n");
	g_assert_false(vcs_exists(f->repo, "dir/two.txt"));
}

/* No copy, no discarding. */
static void
test_discard_too_large(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(f->repo);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(f->repo, "big.bin", NULL);
	GList *list;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "big.bin", "x");
	g_assert_cmpint(truncate(path, 40 * 1024 * 1024), ==, 0);
	list = ai_git_changes_list(changes, NULL, &error);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_assert_null(ai_git_changes_discard(changes, list, "s1", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
	g_assert_nonnull(strstr(error->message, "big.bin"));
	g_assert_true(vcs_exists(f->repo, "big.bin"));
	g_list_free_full(list, g_object_unref);
}

static void
test_conflict(VcsFixture *f, gconstpointer data)
{
	static const gchar *const one[] = { "one.txt", NULL };
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(f->repo);
	g_autoptr(GError) error = NULL;
	gint status;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "checkout", "-q", "-b", "side");
	vcs_write(f->repo, "one.txt", "side\n");
	vcs_git(f->repo, "commit", "-qam", "side");
	vcs_git(f->repo, "checkout", "-q", "main");
	vcs_write(f->repo, "one.txt", "main\n");
	vcs_git(f->repo, "commit", "-qam", "main");
	g_free(vcs_run(f->repo, &status, (const gchar *const[]){ "git", "merge", "side", NULL }));
	assert_listing(changes, "conflict one.txt\n");
	vcs_write(f->repo, "one.txt", "both\n");
	g_assert_true(ai_git_changes_stage(changes, one, TRUE, NULL, &error));
	assert_listing(changes, "modified+ one.txt\n");
}

static void
test_diff(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(f->repo);
	g_autolist(AiGitChange) list = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *patch = NULL;
	GList *l;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "one.txt", "staged\n");
	vcs_git(f->repo, "add", "one.txt");
	vcs_write(f->repo, "one.txt", "staged\nand more\n");
	vcs_write(f->repo, "-new file", "n\n");
	list = ai_git_changes_list(changes, NULL, &error);
	g_assert_cmpuint(g_list_length(list), ==, 3);
	for (l = list; l != NULL; l = l->next)
	{
		g_autoptr(AiDiff) diff = ai_git_changes_diff(changes, l->data, NULL, &error);

		g_assert_no_error(error);
		g_assert_cmpuint(ai_diff_get_n_files(diff), ==, 1);
		g_assert_cmpuint(ai_diff_get_additions(diff), ==, 1);
		g_assert_cmpuint(ai_diff_get_deletions(diff), ==, ai_git_change_get_staged(l->data) ? 3 : 0);
	}
	patch = ai_git_changes_dup_staged_patch(changes, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(patch, "+staged"));
	g_assert_null(strstr(patch, "and more"));
}

static void
on_listed(GObject *source, GAsyncResult *result, gpointer data)
{
	*(GList **)data = ai_git_changes_list_finish(AI_GIT_CHANGES(source), result, NULL);
}

static void
test_async(VcsFixture *f, gconstpointer data)
{
	static const gchar *const one[] = { "one.txt", NULL };
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(f->repo);
	g_autoptr(AiGitChanges) nowhere = ai_git_changes_new(f->state);
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GAsyncResult) second = NULL;
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(GError) error = NULL;
	VcsWait wait = { 0 };
	GList *list = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "one.txt", "x\n");
	ai_git_changes_list_async(changes, NULL, on_listed, &list);
	while (list == NULL)
		g_main_context_iteration(NULL, TRUE);
	ai_git_changes_diff_async(changes, list->data, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	diff = ai_git_changes_diff_finish(changes, result, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_diff_get_n_files(diff), ==, 1);
	memset(&wait, 0, sizeof wait);
	ai_git_changes_stage_async(changes, one, TRUE, NULL, vcs_wait_done, &wait);
	second = vcs_wait_run(&wait);
	g_assert_true(ai_git_changes_stage_finish(changes, second, &error));
	assert_listing(changes, "modified+ one.txt\n");
	g_list_free_full(list, g_object_unref);

	g_assert_null(ai_git_changes_list(nowhere, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

/* ---- a forge's issues --------------------------------------------------------- */

static void
test_issues(VcsFixture *f, gconstpointer data)
{
	static const gchar stub[] =
		"#!/bin/sh\n"
		"for a in \"$@\"; do last=\"$a\"; done\n"
		"echo \"$last\" >> \"$HOME/asked\"\n"
		"case \"$last\" in\n"
		"  *issues/3/*) echo '[{\"system\":true,\"body\":\"closed it\"},{\"author\":{\"username\":\"ann\"},\"body\":\"me too\",\"created_at\":\"2026-01-01\"}]' ;;\n"
		"  *issues/3) echo '{\"iid\":3,\"title\":\"T\",\"description\":\"D\",\"state\":\"opened\",\"web_url\":\"u\",\"labels\":[\"bug\"]}' ;;\n"
		"  *) echo '[{\"iid\":3,\"title\":\"T\",\"state\":\"opened\",\"labels\":[\"bug\"]},{\"iid\":0},7]' ;;\n"
		"esac\n";
	g_autofree gchar *bin = g_build_filename(f->root, "bin", NULL);
	g_autofree gchar *path = g_strconcat(bin, ":", g_getenv("PATH"), NULL);
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autolist(AiIssue) list = NULL;
	g_autoptr(AiIssue) issue = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *asked = NULL;
	const gchar *author, *body;

	(void)data;
	vcs_write_script(bin, "glab", stub);
	g_setenv("PATH", path, TRUE);
	vcs_seed(f->repo);
	vcs_git(f->repo, "remote", "add", "origin", "https://gitlab.com/o/r.git");
	list = ai_forge_list_issues(forge, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_assert_cmpstr(ai_issue_get_key(list->data), ==, "3");
	g_assert_cmpstr(ai_issue_get_state(list->data), ==, "open");
	g_assert_cmpstr(ai_issue_get_labels(list->data)[0], ==, "bug");
	issue = ai_forge_get_issue(forge, 3, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_issue_get_body(issue), ==, "D");
	/* what the forge wrote down itself is no comment */
	g_assert_cmpuint(ai_issue_get_n_comments(issue), ==, 1);
	ai_issue_get_comment(issue, 0, &author, &body, NULL);
	g_assert_cmpstr(author, ==, "ann");
	g_assert_cmpstr(body, ==, "me too");
	asked = vcs_read(f->root, "asked");
	g_assert_nonnull(strstr(asked, "projects/o%2Fr/issues?state=opened&per_page=100"));
	g_assert_null(ai_forge_list_issues(forge, "strange", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
}

#define ADD(path, func) g_test_add("/vcs/changes/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	ADD("states", test_states);
	ADD("discard", test_discard);
	ADD("discard-too-large", test_discard_too_large);
	ADD("conflict", test_conflict);
	ADD("diff", test_diff);
	ADD("async", test_async);
	ADD("issues", test_issues);
	return g_test_run();
}
