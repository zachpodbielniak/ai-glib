/*
 * test-vcs-repositories.c - A project that is several repositories
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "test-vcs-util.h"

static gchar *
make_repo(const gchar *parent, const gchar *name)
{
	gchar *path = g_build_filename(parent, name, NULL);

	g_mkdir_with_parents(path, 0755);
	vcs_git(path, "init", "-q");
	vcs_seed(path);
	return path;
}

static gchar *
names_of(AiRepositorySet *set)
{
	g_autoptr(GError) error = NULL;
	g_autolist(AiRepository) list = ai_repository_set_list(set, NULL, &error);
	GString *text = g_string_new(NULL);
	GList *l;

	g_assert_no_error(error);
	for (l = list; l != NULL; l = l->next)
		g_string_append_printf(text, "%s%s ", ai_repository_get_name(l->data),
		                       ai_repository_get_is_submodule(l->data) ? "(sub)" : "");
	return g_string_free(text, FALSE);
}

static void
test_discover(VcsFixture *f, gconstpointer data)
{
	static const gchar *const ignored[] = { "vendor/lib/", NULL };
	g_autofree gchar *project = g_build_filename(f->root, "several", NULL);
	g_autofree gchar *api = make_repo(project, "api");
	g_autofree gchar *web = make_repo(project, "web");
	g_autofree gchar *deep = make_repo(project, "apps/phone");
	g_autofree gchar *too_deep = make_repo(project, "apps/more/hidden");
	g_autofree gchar *vendor = make_repo(project, "vendor/lib");
	g_autofree gchar *secret = make_repo(project, ".hidden");
	g_autofree gchar *tree = g_build_filename(project, "api-side", NULL);
	g_autofree gchar *link = g_build_filename(project, "link", NULL);
	g_autofree gchar *inside = g_build_filename(web, "dir", NULL);
	g_autoptr(AiRepositorySet) set = ai_repository_set_new(project, NULL, ignored);
	g_autoptr(AiRepositorySet) all = ai_repository_set_new(project, NULL, NULL);
	g_autoptr(AiRepositorySet) part = ai_repository_set_new(inside, NULL, NULL);
	g_autoptr(AiRepositorySet) none = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *names = NULL;
	g_autofree gchar *all_names = NULL;
	g_autofree gchar *part_names = NULL;
	g_autofree gchar *own_names = NULL;
	g_autofree gchar *empty = g_build_filename(f->root, "empty", NULL);

	(void)data;
	(void)too_deep;
	/* The same repository twice, and a way out of the project. */
	vcs_git(api, "worktree", "add", "-q", "-b", "side", tree);
	g_assert_cmpint(symlink(f->repo, link), ==, 0);
	names = names_of(set);
	g_assert_cmpstr(names, ==, "api apps/phone web ");
	all_names = names_of(all);
	g_assert_cmpstr(all_names, ==, "api apps/phone vendor/lib web ");
	part_names = names_of(part);
	g_assert_cmpstr(part_names, ==, ". ");

	/* A repository with others inside it, one of them its submodule. */
	vcs_git(project, "init", "-q");
	vcs_git(project, "-c", "protocol.file.allow=always", "submodule", "--quiet", "add", deep, "sub");
	own_names = names_of(set);
	g_assert_cmpstr(own_names, ==, ". api apps/phone sub(sub) web ");

	g_mkdir_with_parents(empty, 0755);
	none = ai_repository_set_new(empty, NULL, NULL);
	g_assert_null(ai_repository_set_list(none, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

static void
test_together(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *project = g_build_filename(f->root, "several", NULL);
	g_autofree gchar *api = make_repo(project, "api");
	g_autofree gchar *web = make_repo(project, "web");
	g_autofree gchar *late = NULL;
	g_autoptr(AiRepositorySet) set = ai_repository_set_new(project, "s", NULL);
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(AiDiff) none = NULL;
	g_autolist(AiCheckpoint) before = NULL;
	g_autolist(AiCheckpoint) after = NULL;
	g_autolist(AiCheckpointPlan) plans = NULL;
	g_autoptr(GError) error = NULL;
	GList *l;

	(void)data;
	before = ai_repository_set_capture(set, AI_CHECKPOINT_BEFORE_TURN, 1, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(before), ==, 2);
	vcs_write(api, "one.txt", "api\n");
	vcs_write(web, "new.txt", "web\n");
	after = ai_repository_set_capture(set, AI_CHECKPOINT_AFTER_TURN, 1, NULL, NULL, &error);
	late = make_repo(project, "late");
	diff = ai_repository_set_diff(set, AI_DIFF_KIND_TURN, "1", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_diff_get_n_files(diff), ==, 2);
	g_assert_cmpstr(ai_diff_file_get_path(ai_diff_get_file(diff, 0)), ==, "api/one.txt");
	g_assert_cmpstr(ai_diff_file_get_path(ai_diff_get_file(diff, 1)), ==, "web/new.txt");
	/* Lines still come from the repository each file is in. */
	g_assert_true(ai_diff_load_all(diff, 0, NULL, &error));
	g_assert_cmpuint(ai_diff_file_get_n_lines(ai_diff_get_file(diff, 1)), ==, 1);
	none = ai_repository_set_diff(set, AI_DIFF_KIND_TURN, "9", NULL, &error);
	g_assert_null(none);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);

	plans = ai_repository_set_plan_restore(set, 1, AI_CHECKPOINT_BEFORE_TURN, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(plans), ==, 2);
	vcs_assert_file(api, "one.txt", "api\n");
	for (l = plans; l != NULL; l = l->next)
	{
		g_autoptr(AiCheckpointPlan) done = ai_repository_set_restore(set, l->data, AI_CHECKPOINT_RESTORE_NONE, NULL, &error);

		g_assert_no_error(error);
		g_assert_nonnull(ai_checkpoint_plan_get_safety(done));
	}
	vcs_assert_file(api, "one.txt", "first\nsecond\nthird\n");
	g_assert_false(vcs_exists(web, "new.txt"));
}

static void
test_worktrees(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *project = g_build_filename(f->root, "several", NULL);
	g_autofree gchar *api = make_repo(project, "api");
	g_autofree gchar *web = make_repo(project, "apps/web");
	g_autoptr(AiRepositorySet) set = ai_repository_set_new(project, "s", NULL);
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autolist(AiWorktree) made = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *branches = NULL;
	g_autofree gchar *listed = NULL;
	g_auto(GStrv) lines = NULL;
	VcsWait wait = { 0 };

	(void)data;
	ai_repository_set_create_worktrees_async(set, NULL, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	made = ai_repository_set_create_worktrees_finish(set, result, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(made), ==, 2);
	g_assert_cmpstr(ai_worktree_get_branch(made->data), ==, ai_worktree_get_branch(made->next->data));
	g_assert_true(g_str_has_suffix(ai_worktree_get_path(made->data), "/api"));
	g_assert_true(g_str_has_suffix(ai_worktree_get_path(made->next->data), "/apps/web"));
	g_assert_cmpstr(ai_worktree_get_session(made->data), ==, "s");
	g_assert_true(vcs_exists(ai_worktree_get_path(made->next->data), "one.txt"));

	/* The second has no such base: the first one is taken away again. */
	vcs_git(api, "branch", "only-here");
	g_object_set(options, "base", "only-here", NULL);
	g_assert_null(ai_repository_set_create_worktrees(set, options, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	branches = vcs_git_out(api, "branch", "--list", "--format=%(refname:short)", "ai/*");
	g_assert_cmpstr(branches, ==, ai_worktree_get_branch(made->data));
	listed = vcs_git_out(api, "worktree", "list");
	lines = g_strsplit(listed, "\n", -1);
	g_assert_cmpuint(g_strv_length(lines), ==, 2);
	(void)web;
}

#define ADD(path, func) g_test_add("/vcs/repositories/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	ADD("discover", test_discover);
	ADD("together", test_together);
	ADD("worktrees", test_worktrees);
	return g_test_run();
}
