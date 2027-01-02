/*
 * test-vcs-worktrees.c - Made in one place, removed only when empty of work
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "test-vcs-util.h"

static AiWorktree *
create(AiWorktrees *worktrees, const gchar *first, ...)
{
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autoptr(GError) error = NULL;
	AiWorktree *made;
	va_list args;

	va_start(args, first);
	if (first != NULL)
		g_object_set_valist(G_OBJECT(options), first, args);
	va_end(args);
	made = ai_worktrees_create(worktrees, options, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(made);
	return made;
}

static void
assert_kept(AiWorktrees *worktrees, const gchar *path, const gchar *because)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(AiWorktreeCheck) check = ai_worktrees_remove(worktrees, path, FALSE, NULL, &error);

	g_assert_no_error(error);
	g_assert_false(ai_worktree_check_get_was_removed(check));
	g_assert_false(ai_worktree_check_get_can_remove(check));
	if (strstr(ai_worktree_check_get_reason(check), because) == NULL)
		g_error("'%s' does not say '%s'", ai_worktree_check_get_reason(check), because);
	g_assert_true(g_file_test(path, G_FILE_TEST_IS_DIR));
}

static gboolean
has_branch(const gchar *repo, const gchar *branch)
{
	gint status = 0;
	g_autofree gchar *ref = g_strconcat("refs/heads/", branch, NULL);

	g_free(vcs_run(repo, &status, (const gchar *const[]){ "git", "rev-parse", "-q", "--verify", ref, NULL }));
	return status == 0;
}

/* The same place and the same branch name ai-tui and ai-gui have made. */
static void
test_layout(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *inside = g_build_filename(f->repo, "dir", NULL);
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(inside);
	g_autoptr(AiWorktrees) nested = NULL;
	g_autoptr(AiWorktree) made = NULL;
	g_autoptr(AiWorktree) second = NULL;
	g_autoptr(AiWorktreeCheck) gone = NULL;
	g_autoptr(GError) error = NULL;
	g_autolist(AiWorktree) list = NULL;
	g_autofree gchar *expected = NULL;
	g_autofree gchar *parent = g_build_filename(f->root, "work", ".ai-worktrees", NULL);
	g_autofree gchar *status = NULL;
	AiWorktree *item;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "uncommitted.txt", "stays here\n");
	made = create(worktrees, "session", "s1", NULL);
	g_assert_true(g_str_has_prefix(ai_worktree_get_branch(made), "ai/"));
	expected = g_strdup_printf("%s/project-%s", parent, ai_worktree_get_branch(made) + 3);
	g_assert_cmpstr(ai_worktree_get_path(made), ==, expected);
	vcs_assert_file(expected, "one.txt", "first\nsecond\nthird\n");
	g_assert_false(vcs_exists(expected, "uncommitted.txt"));
	status = vcs_git_out(expected, "status", "--porcelain", "--ignored");
	g_assert_cmpstr(status, ==, "");

	/* From inside one, the next goes beside it and not into it. */
	nested = ai_worktrees_new(expected);
	second = create(nested, NULL);
	g_assert_true(g_str_has_prefix(ai_worktree_get_path(second), parent));
	g_assert_null(strstr(ai_worktree_get_path(second) + strlen(parent), ".ai-worktrees"));

	list = ai_worktrees_list(worktrees, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(list), ==, 3);
	g_assert_true(ai_worktree_get_is_main(list->data));
	/* Git lists them in no order that means anything. */
	item = list->next->data;
	if (!g_str_equal(ai_worktree_get_path(item), expected))
		item = list->next->next->data;
	g_assert_true(ai_worktree_get_is_managed(item));
	g_assert_cmpstr(ai_worktree_get_session(item), ==, "s1");

	/* Nothing in it: gone, and its branch too. */
	gone = ai_worktrees_remove(worktrees, expected, FALSE, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ai_worktree_check_get_was_removed(gone));
	g_assert_false(g_file_test(expected, G_FILE_TEST_EXISTS));
	g_assert_false(has_branch(f->repo, ai_worktree_get_branch(made)));
	assert_kept(worktrees, f->repo, "own worktree");
}

static void
test_options(VcsFixture *f, gconstpointer data)
{
	static const gchar *const sparse[] = { "dir", NULL };
	static const gchar *const patterns[] = { "/*.txt", NULL };
	g_autoptr(AiWorktrees) worktrees = g_object_new(AI_TYPE_WORKTREES, "directory", f->repo, "root", "../elsewhere",
	                                                "branch-prefix", "wip-", NULL);
	g_autoptr(AiWorktree) old = NULL;
	g_autoptr(AiWorktree) cone = NULL;
	g_autoptr(AiWorktree) some = NULL;
	g_autoptr(AiWorktree) none = NULL;
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autoptr(GError) error = NULL;

	g_autofree gchar *taken = g_build_filename(f->root, "taken", NULL);
	g_autofree gchar *branches = NULL;
	g_autofree gchar *status = NULL;

	(void)data;
	none = ai_worktrees_create(worktrees, NULL, NULL, &error);
	g_assert_null(none);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);
	vcs_seed(f->repo);
	vcs_git(f->repo, "tag", "v1");
	vcs_write(f->repo, "one.txt", "newer\n");
	vcs_git(f->repo, "commit", "-qam", "newer");

	old = create(worktrees, "base", "v1", "name", "../a/b", NULL);
	g_assert_true(g_str_has_prefix(ai_worktree_get_branch(old), "wip-"));
	g_assert_null(strstr(ai_worktree_get_path(old), "/../"));
	vcs_assert_file(ai_worktree_get_path(old), "one.txt", "first\nsecond\nthird\n");
	cone = create(worktrees, "branch", "topic", "sparse", sparse, NULL);
	g_assert_true(vcs_exists(ai_worktree_get_path(cone), "dir/two.txt"));
	g_assert_true(vcs_exists(ai_worktree_get_path(cone), "one.txt"));
	some = create(worktrees, "sparse", patterns, NULL);
	g_assert_false(vcs_exists(ai_worktree_get_path(some), "dir"));
	status = vcs_git_out(ai_worktree_get_path(some), "status", "--porcelain");
	g_assert_cmpstr(status, ==, "");
	/* The repository itself is not sparse because one of them is. */
	g_assert_true(vcs_exists(f->repo, "dir/two.txt"));

	g_object_set(options, "branch", "topic", NULL);
	g_assert_null(ai_worktrees_create(worktrees, options, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS);
	g_clear_error(&error);
	g_object_set(options, "branch", "bad..name", NULL);
	g_assert_null(ai_worktrees_create(worktrees, options, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	/* A directory that is there already is somebody's. */
	vcs_write(taken, "file", "mine\n");
	g_object_set(options, "branch", "fine", "path", taken, NULL);
	g_assert_null(ai_worktrees_create(worktrees, options, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS);
	g_clear_error(&error);
	vcs_assert_file(taken, "file", "mine\n");
	g_object_set(options, "base", "--upload-pack=x", "path", NULL, NULL);
	g_assert_null(ai_worktrees_create(worktrees, options, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	branches = vcs_git_out(f->repo, "branch", "--list", "fine");
	g_assert_cmpstr(branches, ==, "");
}

/* Every kind of work that removal would lose, one at a time. */
static void
test_keeps_work(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *registry = g_build_filename(f->root, "registry", NULL);
	g_autoptr(AiWorktrees) worktrees = g_object_new(AI_TYPE_WORKTREES, "directory", f->repo, "registry", registry, NULL);
	g_autoptr(AiWorktree) made = NULL;
	g_autoptr(AiWorkSession) session = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	const gchar *path;
	g_autofree gchar *nested = NULL;

	gint status;

	(void)data;
	vcs_seed(f->repo);
	made = create(worktrees, NULL);
	path = ai_worktree_get_path(made);

	vcs_write(path, "one.txt", "edited\n");
	assert_kept(worktrees, path, "uncommitted");
	vcs_git(path, "checkout", "-q", "one.txt");
	vcs_write(path, "new.txt", "untracked\n");
	assert_kept(worktrees, path, "uncommitted");
	/* Deep inside is the same place. */
	nested = g_build_filename(path, "dir", NULL);
	assert_kept(worktrees, nested, "uncommitted");
	vcs_git(path, "add", "-A");
	assert_kept(worktrees, path, "uncommitted");
	vcs_git(path, "commit", "-qm", "only here");
	assert_kept(worktrees, path, "1 commit that is nowhere else");

	/* The same commit on another branch is enough. */
	vcs_git(f->repo, "branch", "copy", ai_worktree_get_branch(made));
	check = ai_worktrees_check(worktrees, path, NULL, NULL);
	g_assert_true(ai_worktree_check_get_can_remove(check));
	g_assert_cmpuint(ai_worktree_check_get_n_unpushed(check), ==, 0);
	g_clear_object(&check);

	/* What git was told not to look at. */
	vcs_git(path, "update-index", "--assume-unchanged", "one.txt");
	vcs_write(path, "one.txt", "hidden edit\n");
	assert_kept(worktrees, path, "assume-unchanged");
	vcs_git(path, "update-index", "--no-assume-unchanged", "one.txt");
	vcs_git(path, "checkout", "-q", "one.txt");

	/* Ignored files go with it, but another repository does not. */
	vcs_write(path, "trace.log", "x\n");
	check = ai_worktrees_check(worktrees, path, NULL, NULL);
	g_assert_true(ai_worktree_check_get_can_remove(check));
	g_assert_cmpuint(ai_worktree_check_get_n_ignored(check), ==, 1);
	g_clear_object(&check);
	g_free(nested);
	nested = g_build_filename(path, "build", NULL);
	g_mkdir_with_parents(nested, 0755);
	vcs_git(nested, "init", "-q");
	assert_kept(worktrees, path, "repository of its own");
	vcs_delete_tree(nested);

	vcs_git(path, "checkout", "-q", "-b", "side");
	vcs_write(path, "one.txt", "side\n");
	vcs_git(path, "commit", "-qam", "side");
	vcs_git(path, "checkout", "-q", ai_worktree_get_branch(made));
	vcs_write(path, "one.txt", "here\n");
	vcs_git(path, "commit", "-qam", "here");
	g_free(vcs_run(path, &status, (const gchar *const[]){ "git", "merge", "-q", "side", NULL }));
	assert_kept(worktrees, path, "a merge is in progress");
	vcs_git(path, "merge", "--abort");
	vcs_git(path, "reset", "-q", "--hard", "HEAD~1");

	session = ai_work_session_new(path);
	g_assert_true(ai_work_session_save(session, registry, TRUE, NULL));
	assert_kept(worktrees, path, "a session is working in it");
	g_assert_true(ai_work_session_save(session, registry, FALSE, NULL));
	vcs_git(f->repo, "worktree", "lock", path);
	assert_kept(worktrees, path, "locked");
	vcs_git(f->repo, "worktree", "unlock", path);
	check = ai_worktrees_remove(worktrees, path, FALSE, NULL, NULL);
	g_assert_true(ai_worktree_check_get_was_removed(check));
}

/* A submodule's repository is inside what gets deleted. */
static void
test_submodule(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) plain = NULL;
	g_autoptr(AiWorktree) made = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autofree gchar *upstream = g_build_filename(f->root, "upstream", NULL);
	g_autofree gchar *module = NULL;
	const gchar *path;

	(void)data;
	g_mkdir_with_parents(upstream, 0755);
	vcs_git(upstream, "init", "-q");
	vcs_seed(upstream);
	vcs_seed(f->repo);
	vcs_git(f->repo, "submodule", "--quiet", "add", upstream, "lib");
	vcs_git(f->repo, "commit", "-qm", "module");
	plain = create(worktrees, NULL);
	g_assert_false(vcs_exists(ai_worktree_get_path(plain), "lib/one.txt"));
	made = create(worktrees, "submodules", TRUE, NULL);
	g_assert_null(ai_worktree_get_warning(made));
	path = ai_worktree_get_path(made);
	g_assert_true(vcs_exists(path, "lib/one.txt"));
	module = g_build_filename(path, "lib", NULL);

	vcs_write(module, "one.txt", "x\n");
	assert_kept(worktrees, path, "the submodule lib has uncommitted changes");
	vcs_git(module, "checkout", "-q", "-b", "work");
	vcs_git(module, "commit", "-qam", "module work");
	vcs_git(module, "checkout", "-q", "--detach", "HEAD~1");
	/* Clean, and at the commit that is recorded: still not pushed. */
	assert_kept(worktrees, path, "the submodule lib has commits that were not pushed");
	vcs_git(module, "branch", "-q", "-D", "work");
	check = ai_worktrees_remove(worktrees, path, FALSE, NULL, NULL);
	g_assert_true(ai_worktree_check_get_was_removed(check));
}

static void
test_force(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) made = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autoptr(AiWorktreeCheck) own = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *saved = NULL;
	g_autofree gchar *spec = NULL;
	const gchar *commit;

	(void)data;
	vcs_seed(f->repo);
	made = create(worktrees, "session", "gone", NULL);
	vcs_write(ai_worktree_get_path(made), "a.txt", "committed\n");
	vcs_git(ai_worktree_get_path(made), "add", "-A");
	vcs_git(ai_worktree_get_path(made), "commit", "-qm", "work");
	vcs_write(ai_worktree_get_path(made), "b.txt", "not committed\n");
	check = ai_worktrees_remove(worktrees, ai_worktree_get_path(made), TRUE, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ai_worktree_check_get_was_removed(check));
	g_assert_false(g_file_test(ai_worktree_get_path(made), G_FILE_TEST_EXISTS));
	/* Said and done, and still not lost. */
	g_assert_true(has_branch(f->repo, ai_worktree_get_branch(made)));
	commit = strrchr(ai_worktree_check_get_reason(check), ' ') + 1;
	spec = g_strconcat(commit, ":files/b.txt", NULL);
	saved = vcs_git_out(f->repo, "show", spec);
	g_assert_cmpstr(saved, ==, "not committed");

	own = ai_worktrees_remove(worktrees, f->repo, TRUE, NULL, NULL);
	g_assert_false(ai_worktree_check_get_was_removed(own));
	vcs_assert_file(f->repo, "one.txt", "first\nsecond\nthird\n");
}

static AiWorktreeCheck *
find_check(GList *checks, AiWorktree *worktree)
{
	for (; checks != NULL; checks = checks->next)
		if (g_str_equal(ai_worktree_get_path(ai_worktree_check_get_worktree(checks->data)), ai_worktree_get_path(worktree)))
			return checks->data;
	return NULL;
}

static void
commit_in(AiWorktree *worktree, const gchar *name)
{
	vcs_write(ai_worktree_get_path(worktree), name, "x\n");
	vcs_git(ai_worktree_get_path(worktree), "add", "-A");
	vcs_git(ai_worktree_get_path(worktree), "commit", "-qm", name);
}

static void
test_cleanup(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) merged = NULL;
	g_autoptr(AiWorktree) squashed = NULL;
	g_autoptr(AiWorktree) unmerged = NULL;
	g_autoptr(AiWorktree) fresh = NULL;
	g_autoptr(AiWorktree) settled = NULL;
	g_autoptr(AiWorktree) dirty = NULL;
	g_autoptr(AiWorktree) idle = NULL;
	g_autolist(AiWorktreeCheck) plan = NULL;
	g_autolist(AiWorktreeCheck) done = NULL;
	g_autolist(AiWorktreeCheck) later = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *foreign = g_build_filename(f->root, "foreign", NULL);
	g_autofree gchar *common = g_build_filename(f->repo, ".git", "worktrees", NULL);

	(void)data;
	vcs_seed(f->repo);
	merged = create(worktrees, NULL);
	squashed = create(worktrees, NULL);
	unmerged = create(worktrees, NULL);
	fresh = create(worktrees, NULL);
	settled = create(worktrees, NULL);
	dirty = create(worktrees, NULL);
	idle = create(worktrees, NULL);
	vcs_git(f->repo, "worktree", "add", "-q", "-b", "theirs", foreign);
	commit_in(merged, "m");
	commit_in(squashed, "s1");
	commit_in(squashed, "s2");
	commit_in(unmerged, "u");
	vcs_git(f->repo, "merge", "-q", "--no-ff", "-m", "merge", ai_worktree_get_branch(merged));
	vcs_git(f->repo, "merge", "-q", "--squash", ai_worktree_get_branch(squashed));
	vcs_git(f->repo, "commit", "-qm", "squashed");
	g_assert_true(ai_worktrees_mark(worktrees, ai_worktree_get_path(settled), NULL, TRUE, NULL, &error));
	g_assert_true(ai_worktrees_mark(worktrees, ai_worktree_get_path(dirty), NULL, TRUE, NULL, &error));
	vcs_write(ai_worktree_get_path(dirty), "wip", "x\n");

	plan = ai_worktrees_cleanup(worktrees, AI_WORKTREE_POLICY_MERGED | AI_WORKTREE_POLICY_SETTLED, TRUE, NULL, &error);
	g_assert_no_error(error);
	/* One that ai-glib did not make is not even looked at. */
	g_assert_cmpuint(g_list_length(plan), ==, 7);
	g_assert_true(ai_worktree_check_get_can_remove(find_check(plan, merged)));
	g_assert_true(ai_worktree_check_get_is_merged(find_check(plan, squashed)));
	g_assert_true(ai_worktree_check_get_can_remove(find_check(plan, squashed)));
	g_assert_true(ai_worktree_check_get_can_remove(find_check(plan, settled)));
	g_assert_false(ai_worktree_check_get_can_remove(find_check(plan, unmerged)));
	g_assert_false(ai_worktree_check_get_can_remove(find_check(plan, fresh)));
	g_assert_cmpstr(ai_worktree_check_get_reason(find_check(plan, fresh)), ==, "it is still in use");
	g_assert_cmpstr(ai_worktree_check_get_reason(find_check(plan, dirty)), ==, "it has uncommitted changes");
	g_assert_true(vcs_exists(ai_worktree_get_path(merged), "m"));

	done = ai_worktrees_cleanup(worktrees, AI_WORKTREE_POLICY_MERGED | AI_WORKTREE_POLICY_SETTLED, FALSE, NULL, &error);
	g_assert_no_error(error);
	g_assert_false(g_file_test(ai_worktree_get_path(merged), G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(ai_worktree_get_path(squashed), G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(ai_worktree_get_path(settled), G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(ai_worktree_get_path(unmerged), G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(ai_worktree_get_path(dirty), G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(foreign, G_FILE_TEST_EXISTS));

	/* Twenty days pass for one of them. */
	{
		g_autofree gchar *leaf = g_path_get_basename(ai_worktree_get_path(idle));
		g_autofree gchar *dir = g_build_filename(common, leaf, NULL);
		g_autofree gchar *index = g_build_filename(dir, "index", NULL);
		struct timespec old[2];

		old[0].tv_sec = old[1].tv_sec = g_get_real_time() / G_USEC_PER_SEC - 20 * 24 * 3600;
		old[0].tv_nsec = old[1].tv_nsec = 0;
		vcs_write(dir, "ai-glib/worktree.json", "{\"version\":1,\"used\":1}");
		g_assert_cmpint(utimensat(AT_FDCWD, index, old, 0), ==, 0);
	}
	later = ai_worktrees_cleanup(worktrees, AI_WORKTREE_POLICY_IDLE, FALSE, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_worktree_check_get_idle_days(find_check(later, idle)), ==, 20);
	g_assert_true(ai_worktree_check_get_was_removed(find_check(later, idle)));
	g_assert_true(g_file_test(ai_worktree_get_path(fresh), G_FILE_TEST_EXISTS));
}

static void
test_prune(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) made = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	vcs_seed(f->repo);
	made = create(worktrees, NULL);
	commit_in(made, "x");
	vcs_delete_tree(ai_worktree_get_path(made));
	check = ai_worktrees_remove(worktrees, ai_worktree_get_path(made), TRUE, NULL, &error);
	g_assert_no_error(error);
	g_assert_false(ai_worktree_check_get_was_removed(check));
	g_assert_cmpint(ai_worktrees_prune(worktrees, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_true(has_branch(f->repo, ai_worktree_get_branch(made)));
}

static void
test_isolation(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *inside = g_build_filename(f->repo, "dir", NULL);
	g_autoptr(AiWorktreeIsolation) isolation = NULL;
	g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
	g_autoptr(AiAgent) tidy = ai_agent_new("tidy", AI_PROVIDER(provider));
	g_autoptr(AiAgent) busy = ai_agent_new("busy", AI_PROVIDER(provider));
	g_autoptr(AiAgent) never = ai_agent_new("never", AI_PROVIDER(provider));
	g_autoptr(AiWorktree) kept = NULL;
	g_autoptr(GHashTable) env = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tidy_cwd = NULL;
	g_autofree gchar *busy_cwd = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *reason = NULL;
	g_autofree gchar *head = NULL;

	(void)data;
	vcs_seed(f->repo);
	isolation = ai_worktree_isolation_new(inside, NULL);
	label = ai_agent_isolation_describe(AI_AGENT_ISOLATION(isolation));
	g_assert_cmpstr(label, ==, "git worktree");
	g_assert_true(ai_agent_isolation_prepare(AI_AGENT_ISOLATION(isolation), tidy, &tidy_cwd, &env, &error));
	g_assert_no_error(error);
	g_assert_true(ai_agent_isolation_prepare(AI_AGENT_ISOLATION(isolation), busy, &busy_cwd, NULL, &error));
	g_assert_cmpstr(tidy_cwd, !=, busy_cwd);
	g_assert_true(g_str_has_suffix(busy_cwd, "/dir"));
	vcs_assert_file(busy_cwd, "two.txt", "alpha\nbeta\n");
	head = vcs_git_out(f->repo, "rev-parse", "HEAD");
	kept = ai_worktree_isolation_ref_worktree(isolation, "busy");
	g_assert_cmpstr(ai_worktree_get_head(kept), ==, head);

	vcs_write(busy_cwd, "result.txt", "found it\n");
	ai_agent_cancel(busy);
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(isolation), tidy);
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(isolation), tidy);
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(isolation), busy);
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(isolation), busy);
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(isolation), never);
	g_assert_false(g_file_test(tidy_cwd, G_FILE_TEST_EXISTS));
	vcs_assert_file(busy_cwd, "result.txt", "found it\n");
	reason = ai_worktree_isolation_dup_kept_reason(isolation, "busy");
	g_assert_cmpstr(reason, ==, "it has uncommitted changes");
}

static AiAgent *
new_agent(const gchar *id)
{
	g_autoptr(AiMockProvider) provider = ai_mock_provider_new();

	return ai_agent_new(id, AI_PROVIDER(provider));
}

static gchar *
prepare(AiWorktreeIsolation *isolation, AiAgent *agent)
{
	g_autoptr(GError) error = NULL;
	gchar *cwd = NULL;

	g_assert_true(ai_agent_isolation_prepare(AI_AGENT_ISOLATION(isolation), agent, &cwd, NULL, &error));
	g_assert_no_error(error);
	return cwd;
}

/* Another process, the same session: the sandbox is found by the id. */
static void
test_isolation_restart(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktreeIsolation) before = NULL;
	g_autoptr(AiWorktreeIsolation) after = NULL;
	g_autoptr(AiWorktreeIsolation) other = NULL;
	g_autoptr(AiAgent) agent = new_agent("agent-1");
	g_autofree gchar *first = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *names = NULL;
	guint files = 0, added = 0, removed = 0;

	(void)data;
	vcs_seed(f->repo);
	before = ai_worktree_isolation_new(f->repo, "s1");
	first = prepare(before, agent);
	g_assert_nonnull(strstr(first, "/project-agent-1-"));
	vcs_write(first, "half.txt", "1\n2\n");
	vcs_write(first, "one.txt", "first\n");
	g_clear_object(&before);

	/* Somebody else's agent-1 is another agent. */
	other = ai_worktree_isolation_new(f->repo, "s2");
	theirs = prepare(other, agent);
	g_assert_cmpstr(theirs, !=, first);
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(other), agent);
	g_assert_false(g_file_test(theirs, G_FILE_TEST_EXISTS));

	after = ai_worktree_isolation_new(f->repo, "s1");
	g_assert_true(ai_agent_isolation_get_diffstat(AI_AGENT_ISOLATION(after), agent, &files, &added, &removed));
	g_assert_cmpuint(files, ==, 2);
	g_assert_cmpuint(added, ==, 2);
	g_assert_cmpuint(removed, ==, 2);
	again = prepare(after, agent);
	g_assert_cmpstr(again, ==, first);
	vcs_assert_file(again, "half.txt", "1\n2\n");
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(after), agent);
	vcs_assert_file(again, "half.txt", "1\n2\n");
	vcs_remove(again, "half.txt");
	vcs_git(again, "checkout", "-q", "one.txt");
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(after), agent);
	g_assert_false(g_file_test(first, G_FILE_TEST_EXISTS));
	names = vcs_git_out(f->repo, "branch", "--format=%(refname:short)");
	g_assert_cmpstr(names, ==, "main");
}

/* Committed, edited, new, deleted, executable: into a parent that has
 * uncommitted work of its own, whose index nobody touches. */
static void
test_isolation_keep(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktreeIsolation) isolation = NULL;
	g_autoptr(AiAgent) agent = new_agent("worker");
	g_autoptr(AiWorktree) worktree = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cwd = NULL;
	g_autofree gchar *tool = NULL;
	g_autofree gchar *kept_tool = g_build_filename(f->repo, "tool", NULL);
	g_autofree gchar *head = NULL;
	g_autofree gchar *head_after = NULL;
	g_autofree gchar *index = NULL;
	g_autofree gchar *index_after = NULL;
	g_autofree gchar *branch = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "config", "core.autocrlf", "true");
	vcs_write(f->repo, "both.txt", "1\n2\n3\n4\n5\n6\n7\n8\n9\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "both");
	isolation = ai_worktree_isolation_new(f->repo, "s1");
	cwd = prepare(isolation, agent);
	worktree = ai_worktree_isolation_ref_worktree(isolation, "worker");
	branch = g_strdup(ai_worktree_get_branch(worktree));
	tool = g_build_filename(cwd, "tool", NULL);

	vcs_write(cwd, "committed.txt", "c\r\n");
	vcs_git(cwd, "add", "-A");
	vcs_git(cwd, "commit", "-qm", "the agent's own");
	vcs_write(cwd, "both.txt", "ONE\r\n2\r\n3\r\n4\r\n5\r\n6\r\n7\r\n8\r\n9\r\n");
	vcs_write(cwd, "new/unix.txt", "stays unix\n");
	vcs_write(cwd, "tool", "#!/bin/sh\n");
	g_chmod(tool, 0755);
	vcs_remove(cwd, "dir/two.txt");

	vcs_write(f->repo, "both.txt", "1\r\n2\r\n3\r\n4\r\n5\r\n6\r\n7\r\n8\r\nNINE\r\n");
	vcs_write(f->repo, "mine.txt", "typed\n");
	head = vcs_git_out(f->repo, "rev-parse", "HEAD");
	index = vcs_sha(f->repo, ".git/index");
	g_assert_true(ai_agent_isolation_keep(AI_AGENT_ISOLATION(isolation), agent, &error));
	g_assert_no_error(error);
	vcs_assert_file(f->repo, "both.txt", "ONE\r\n2\r\n3\r\n4\r\n5\r\n6\r\n7\r\n8\r\nNINE\r\n");
	vcs_assert_file(f->repo, "committed.txt", "c\r\n");
	vcs_assert_file(f->repo, "new/unix.txt", "stays unix\n");
	vcs_assert_file(f->repo, "mine.txt", "typed\n");
	g_assert_true(g_file_test(kept_tool, G_FILE_TEST_IS_EXECUTABLE));
	g_assert_false(vcs_exists(f->repo, "dir/two.txt"));
	head_after = vcs_git_out(f->repo, "rev-parse", "HEAD");
	index_after = vcs_sha(f->repo, ".git/index");
	g_assert_cmpstr(head, ==, head_after);
	g_assert_cmpstr(index, ==, index_after);

	/* One more change after that is not taken: it stays. */
	vcs_write(cwd, "late.txt", "l\n");
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(isolation), agent);
	vcs_assert_file(cwd, "late.txt", "l\n");
	g_assert_true(ai_agent_isolation_keep(AI_AGENT_ISOLATION(isolation), agent, &error));
	g_assert_no_error(error);
	vcs_assert_file(f->repo, "late.txt", "l\n");
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(isolation), agent);
	g_assert_false(g_file_test(cwd, G_FILE_TEST_EXISTS));
	/* Its commit is a commit nobody else has. */
	g_assert_true(has_branch(f->repo, branch));
}

/* Nothing is touched, and the error says where the work is. */
static void
test_isolation_conflict(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktreeIsolation) isolation = NULL;
	g_autoptr(AiAgent) agent = new_agent("worker");
	g_autoptr(AiAgent) stranger = new_agent("stranger");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cwd = NULL;
	g_autofree gchar *nested = NULL;

	(void)data;
	vcs_seed(f->repo);
	isolation = ai_worktree_isolation_new(f->repo, "s1");
	cwd = prepare(isolation, agent);
	vcs_write(cwd, "one.txt", "agent\n");
	vcs_write(cwd, "fine.txt", "fine\n");
	vcs_write(f->repo, "one.txt", "person\n");
	g_assert_false(ai_agent_isolation_keep(AI_AGENT_ISOLATION(isolation), agent, &error));
	g_assert_nonnull(strstr(error->message, "one.txt"));
	g_assert_nonnull(strstr(error->message, cwd));
	g_assert_nonnull(strstr(error->message, "ai/worker-"));
	g_clear_error(&error);
	vcs_assert_file(f->repo, "one.txt", "person\n");
	g_assert_false(vcs_exists(f->repo, "fine.txt"));
	ai_agent_isolation_teardown(AI_AGENT_ISOLATION(isolation), agent);
	vcs_assert_file(cwd, "one.txt", "agent\n");

	/* In the way, and not ours to replace: an ignored file. */
	vcs_git(f->repo, "checkout", "-q", "one.txt");
	vcs_write(cwd, ".gitignore", "");
	vcs_write(cwd, "run.log", "agent's\n");
	vcs_write(f->repo, "run.log", "person's\n");
	g_assert_false(ai_agent_isolation_keep(AI_AGENT_ISOLATION(isolation), agent, &error));
	g_assert_nonnull(strstr(error->message, "run.log"));
	g_clear_error(&error);
	vcs_assert_file(f->repo, "run.log", "person's\n");
	vcs_assert_file(f->repo, "one.txt", "first\nsecond\nthird\n");

	/* A repository of its own cannot be carried over, so nothing is. */
	vcs_remove(f->repo, "run.log");
	nested = g_build_filename(cwd, "nested", NULL);
	g_mkdir_with_parents(nested, 0755);
	vcs_git(nested, "init", "-q");
	vcs_write(nested, "x", "x\n");
	g_assert_false(ai_agent_isolation_keep(AI_AGENT_ISOLATION(isolation), agent, &error));
	g_assert_nonnull(strstr(error->message, "nested/"));
	g_clear_error(&error);
	g_assert_false(vcs_exists(f->repo, "fine.txt"));

	g_assert_false(ai_agent_isolation_keep(AI_AGENT_ISOLATION(isolation), stranger, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_assert_false(ai_agent_isolation_get_diffstat(AI_AGENT_ISOLATION(isolation), stranger, NULL, NULL, NULL));
}

static void
mark_settled(AiBrigade *brigade, const gchar *group, gpointer data)
{
	(void)brigade;
	(void)group;
	*(gboolean *)data = TRUE;
}

/* The whole way: a real brigade, two agents that write with bash, one kept
 * and the other decided against. */
static void
test_fan_out(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiBrigade) brigade = ai_brigade_new();
	g_autoptr(AiLocalWorker) worker = ai_local_worker_new();
	g_autoptr(AiWorktreeIsolation) isolation = NULL;
	g_autolist(AiAgent) agents = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	AiWorktree *places[3];
	AiAgentGroup *group;
	static const gchar *const ids[] = { "left", "right", "idle" };
	VcsWait wait = { 0 };
	gboolean settled = FALSE;
	guint i, files = 0, added = 0;
	gint64 deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;

	(void)data;
	vcs_seed(f->repo);
	isolation = ai_worktree_isolation_new(f->repo, "s1");
	ai_brigade_set_worker(brigade, AI_AGENT_WORKER(worker));
	ai_brigade_set_isolation(brigade, AI_AGENT_ISOLATION(isolation));
	g_signal_connect(brigade, "group-settled", G_CALLBACK(mark_settled), &settled);
	for (i = 0; i < 3; i++)
	{
		g_autoptr(AiToolExecutor) tools = ai_tool_executor_new();
		g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
		AiAgent *agent;

		if (i < 2)
		{
			g_autofree gchar *call = g_strdup_printf("{\"command\":\"echo %s > answer.txt\"}", ids[i]);

			ai_mock_provider_push_tool_use(mock, "bash", call);
		}
		agent = ai_agent_new(ids[i], AI_PROVIDER(mock));
		ai_agent_set_executor(agent, tools);
		agents = g_list_append(agents, agent);
	}
	group = ai_brigade_fan_out(brigade, agents, "write the answer", TRUE, &error);
	g_assert_no_error(error);
	g_assert_nonnull(group);
	while (!settled || !ai_agent_get_diffstat(agents->data, &files, &added, NULL))
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, TRUE);
	}
	g_assert_cmpuint(files, ==, 1);
	g_assert_cmpuint(added, ==, 1);
	g_assert_false(vcs_exists(f->repo, "answer.txt"));
	for (i = 0; i < 3; i++)
	{
		places[i] = ai_worktree_isolation_ref_worktree(isolation, ids[i]);
		g_assert_nonnull(places[i]);
	}
	vcs_assert_file(ai_worktree_get_path(places[1]), "answer.txt", "right\n");

	ai_brigade_keep_async(brigade, ai_agent_group_get_id(group), "left", NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_true(ai_brigade_keep_finish(brigade, result, &error));
	g_assert_no_error(error);
	vcs_assert_file(f->repo, "answer.txt", "left\n");
	g_assert_false(g_file_test(ai_worktree_get_path(places[0]), G_FILE_TEST_EXISTS));
	while (g_file_test(ai_worktree_get_path(places[2]), G_FILE_TEST_EXISTS))
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	/* Decided against is not thrown away: it did something. */
	{
		g_autofree gchar *reason = NULL;

		while ((reason = ai_worktree_isolation_dup_kept_reason(isolation, "right")) == NULL)
		{
			g_assert_cmpint(g_get_monotonic_time(), <, deadline);
			g_main_context_iteration(NULL, FALSE);
			g_usleep(1000);
		}
		g_assert_cmpstr(reason, ==, "it has uncommitted changes");
	}
	vcs_assert_file(ai_worktree_get_path(places[1]), "answer.txt", "right\n");
	for (i = 0; i < 3; i++)
		g_object_unref(places[i]);
	/* A worker may still be looking at the last one; the repository must
	 * not go from under it. */
	g_clear_object(&result);
	g_clear_object(&brigade);
	while (g_atomic_int_get((gint *)&G_OBJECT(isolation)->ref_count) > 1)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

static void
test_async(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) made = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autolist(AiWorktree) list = NULL;
	g_autolist(AiWorktreeCheck) checks = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *hooks = g_build_filename(f->repo, ".git", "hooks", NULL);
	VcsWait wait = { 0 };

	(void)data;
	vcs_seed(f->repo);
	g_mkdir_with_parents(hooks, 0755);
	vcs_write_script(hooks, "post-checkout", "#!/bin/sh\nsleep 0.3\n");
	ai_worktrees_create_async(worktrees, NULL, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_cmpuint(wait.beats, >, 20);
	made = ai_worktrees_create_finish(worktrees, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	ai_worktrees_mark_async(worktrees, ai_worktree_get_path(made), "me", TRUE, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_true(ai_worktrees_mark_finish(worktrees, result, &error));
	g_clear_object(&result);
	ai_worktrees_list_async(worktrees, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	list = ai_worktrees_list_finish(worktrees, result, &error);
	g_assert_cmpstr(ai_worktree_get_session(list->next->data), ==, "me");
	g_clear_object(&result);
	ai_worktrees_check_async(worktrees, ai_worktree_get_path(made), NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	check = ai_worktrees_check_finish(worktrees, result, &error);
	g_assert_true(ai_worktree_check_get_can_remove(check));
	g_clear_object(&result);
	ai_worktrees_cleanup_async(worktrees, AI_WORKTREE_POLICY_SETTLED, FALSE, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	checks = ai_worktrees_cleanup_finish(worktrees, result, &error);
	g_assert_true(ai_worktree_check_get_was_removed(checks->data));
	g_clear_object(&result);
	ai_worktrees_prune_async(worktrees, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_cmpint(ai_worktrees_prune_finish(worktrees, result, &error), ==, 0);
}

static AiWorktreeCheck *
remove_it(AiWorktrees *worktrees, AiWorktree *item, gboolean force)
{
	g_autoptr(GError) error = NULL;
	AiWorktreeCheck *check = ai_worktrees_remove(worktrees, ai_worktree_get_path(item), force, NULL, &error);

	g_assert_no_error(error);
	return check;
}

/* What `git status` does not mention, and a clean-up must not take. */
static void
test_silent_work(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) settings = NULL;
	g_autoptr(AiWorktree) hidden = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autofree gchar *saved = NULL;
	g_autofree gchar *shown = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, ".git/info/exclude", ".env\n*.local.json\n");
	settings = create(worktrees, NULL);
	vcs_write(ai_worktree_get_path(settings), ".env", "KEY=1\n");
	assert_kept(worktrees, ai_worktree_get_path(settings), ".env is ignored and is nowhere else");
	/* The same file as the main worktree's is a copy. */
	vcs_write(f->repo, ".env", "KEY=1\n");
	vcs_write(ai_worktree_get_path(settings), "x.log", "made by a program\n");
	check = remove_it(worktrees, settings, FALSE);
	g_assert_true(ai_worktree_check_get_was_removed(check));
	g_clear_object(&check);

	hidden = create(worktrees, NULL);
	vcs_git(ai_worktree_get_path(hidden), "update-index", "--skip-worktree", "one.txt");
	vcs_write(ai_worktree_get_path(hidden), "one.txt", "mine\n");
	assert_kept(worktrees, ai_worktree_get_path(hidden), "skip-worktree");
	check = remove_it(worktrees, hidden, TRUE);
	g_assert_true(ai_worktree_check_get_was_removed(check));
	saved = g_strconcat(strrchr(ai_worktree_check_get_reason(check), ' ') + 1, ":files/one.txt", NULL);
	shown = vcs_git_out(f->repo, "show", saved);
	g_assert_cmpstr(shown, ==, "mine");
}

/* Force saves first, and what it cannot save it leaves. */
static void
test_force_saves(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *other = g_build_filename(f->root, "work", "library", NULL);
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) large = NULL;
	g_autoptr(AiWorktree) nested = NULL;
	g_autoptr(AiWorktree) module = NULL;
	g_autoptr(AiWorktree) detached = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *size = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *kept = NULL;

	(void)data;
	vcs_seed(f->repo);
	g_mkdir_with_parents(other, 0755);
	vcs_git(other, "init", "-q");
	vcs_seed(other);

	/* Larger than what a checkpoint of a turn stores. */
	large = create(worktrees, NULL);
	path = g_build_filename(ai_worktree_get_path(large), "data", NULL);
	vcs_write(ai_worktree_get_path(large), "data", "");
	g_assert_cmpint(truncate(path, 33 * 1024 * 1024), ==, 0);
	check = remove_it(worktrees, large, TRUE);
	g_assert_true(ai_worktree_check_get_was_removed(check));
	name = g_strconcat(strrchr(ai_worktree_check_get_reason(check), ' ') + 1, ":files/data", NULL);
	size = vcs_git_out(f->repo, "cat-file", "-s", name);
	g_assert_cmpstr(size, ==, "34603008");
	g_clear_object(&check);

	nested = create(worktrees, NULL);
	g_free(path);
	path = g_build_filename(ai_worktree_get_path(nested), "inner", NULL);
	g_mkdir_with_parents(path, 0755);
	vcs_git(path, "init", "-q");
	vcs_write(path, "work", "mine\n");
	check = remove_it(worktrees, nested, TRUE);
	g_assert_false(ai_worktree_check_get_was_removed(check));
	vcs_assert_file(path, "work", "mine\n");
	g_clear_object(&check);

	detached = create(worktrees, NULL);
	vcs_git(ai_worktree_get_path(detached), "checkout", "-q", "--detach");
	vcs_git(ai_worktree_get_path(detached), "commit", "-q", "--allow-empty", "-m", "found it");
	head = vcs_git_out(ai_worktree_get_path(detached), "rev-parse", "HEAD");
	check = remove_it(worktrees, detached, TRUE);
	g_assert_true(ai_worktree_check_get_was_removed(check));
	kept = vcs_git_out(f->repo, "for-each-ref", "--contains", head, "--format=%(objectname)");
	g_assert_cmpstr(kept, ==, head);
	g_clear_object(&check);

	vcs_git(f->repo, "submodule", "-q", "add", other, "sub");
	vcs_git(f->repo, "commit", "-qm", "sub");
	module = create(worktrees, "submodules", TRUE, NULL);
	g_free(path);
	path = g_build_filename(ai_worktree_get_path(module), "sub", NULL);
	vcs_write(path, "work", "mine\n");
	check = remove_it(worktrees, module, TRUE);
	g_assert_false(ai_worktree_check_get_was_removed(check));
	vcs_assert_file(path, "work", "mine\n");
}

/* Only the branch made with the worktree goes with it, and not when it is
 * the last name of the commit it was made at. */
static void
test_branches(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *remote = g_build_filename(f->root, "remote.git", NULL);
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) switched = NULL;
	g_autoptr(AiWorktree) last = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->root, "init", "-q", "--bare", remote);
	vcs_git(f->repo, "remote", "add", "origin", remote);
	switched = create(worktrees, NULL);
	vcs_git(ai_worktree_get_path(switched), "switch", "-qc", "mine");
	vcs_git(ai_worktree_get_path(switched), "commit", "-q", "--allow-empty", "-m", "mine");
	vcs_git(ai_worktree_get_path(switched), "push", "-q", "origin", "mine");
	check = remove_it(worktrees, switched, FALSE);
	g_assert_true(ai_worktree_check_get_was_removed(check));
	g_assert_true(has_branch(f->repo, "mine"));
	g_clear_object(&check);

	vcs_git(f->repo, "switch", "-qc", "topic");
	vcs_git(f->repo, "commit", "-q", "--allow-empty", "-m", "topic");
	last = create(worktrees, NULL);
	vcs_git(f->repo, "switch", "-q", "main");
	vcs_git(f->repo, "branch", "-qD", "topic");
	check = remove_it(worktrees, last, FALSE);
	g_assert_true(has_branch(f->repo, ai_worktree_get_branch(last)));
}

static void
test_symlinked(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktree) made = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autofree gchar *moved = g_build_filename(f->root, "moved", NULL);

	(void)data;
	vcs_seed(f->repo);
	made = create(worktrees, NULL);
	g_assert_cmpint(g_rename(ai_worktree_get_path(made), moved), ==, 0);
	g_assert_cmpint(symlink(moved, ai_worktree_get_path(made)), ==, 0);
	assert_kept(worktrees, ai_worktree_get_path(made), "symlink");
	check = remove_it(worktrees, made, TRUE);
	g_assert_false(ai_worktree_check_get_was_removed(check));
	vcs_assert_file(moved, "one.txt", "first\nsecond\nthird\n");
}

static gpointer
make_same(gpointer data)
{
	VcsFixture *f = data;
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(f->repo);
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autofree gchar *path = g_build_filename(f->root, "work", "same", NULL);

	g_object_set(options, "path", path, "branch", "ai/same", NULL);
	return ai_worktrees_create(worktrees, options, NULL, NULL);
}

/* The one that comes second must not clear away the first one's. */
static void
test_made_twice(VcsFixture *f, gconstpointer data)
{
	GThread *threads[6];
	g_autofree gchar *path = g_build_filename(f->root, "work", "same", NULL);
	guint round, i;

	(void)data;
	vcs_seed(f->repo);
	for (round = 0; round < 5; round++)
	{
		guint made = 0;

		for (i = 0; i < G_N_ELEMENTS(threads); i++)
			threads[i] = g_thread_new("same", make_same, f);
		for (i = 0; i < G_N_ELEMENTS(threads); i++)
		{
			g_autoptr(AiWorktree) item = g_thread_join(threads[i]);

			made += item != NULL;
		}
		g_assert_cmpuint(made, ==, 1);
		vcs_assert_file(path, "one.txt", "first\nsecond\nthird\n");
		vcs_git(f->repo, "worktree", "remove", path);
		vcs_git(f->repo, "branch", "-qD", "ai/same");
	}
}

/* The parent's own changes that git was told not to show are changes. */
static void
test_isolation_hidden(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktreeIsolation) isolation = NULL;
	g_autoptr(AiAgent) agent = new_agent("agent-1");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cwd = NULL;
	g_autofree gchar *script = g_build_filename(f->repo, "private.sh", NULL);
	g_autofree gchar *theirs = NULL;
	struct stat st;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "private.sh", "echo\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "script");
	g_assert_cmpint(g_chmod(script, 0600), ==, 0);
	vcs_git(f->repo, "update-index", "--skip-worktree", "one.txt");
	vcs_write(f->repo, "one.txt", "my settings\n");
	isolation = ai_worktree_isolation_new(f->repo, "s1");
	cwd = prepare(isolation, agent);
	vcs_write(cwd, "one.txt", "the agent's\n");
	g_assert_false(ai_agent_isolation_keep(AI_AGENT_ISOLATION(isolation), agent, &error));
	g_assert_nonnull(strstr(error->message, "one.txt"));
	g_clear_error(&error);
	vcs_assert_file(f->repo, "one.txt", "my settings\n");

	/* A private file that became a program is still private. */
	vcs_git(cwd, "checkout", "-q", "one.txt");
	theirs = g_build_filename(cwd, "private.sh", NULL);
	g_assert_cmpint(g_chmod(theirs, 0755), ==, 0);
	g_assert_true(ai_agent_isolation_keep(AI_AGENT_ISOLATION(isolation), agent, &error));
	g_assert_no_error(error);
	g_assert_cmpint(stat(script, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
}

#define ADD(path, func) g_test_add("/vcs/worktrees/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	ADD("layout", test_layout);
	ADD("options", test_options);
	ADD("keeps-work", test_keeps_work);
	ADD("submodule", test_submodule);
	ADD("force", test_force);
	ADD("cleanup", test_cleanup);
	ADD("prune", test_prune);
	ADD("isolation", test_isolation);
	ADD("isolation-restart", test_isolation_restart);
	ADD("isolation-keep", test_isolation_keep);
	ADD("isolation-conflict", test_isolation_conflict);
	ADD("fan-out", test_fan_out);
	ADD("async", test_async);
	ADD("silent-work", test_silent_work);
	ADD("force-saves", test_force_saves);
	ADD("branches", test_branches);
	ADD("symlinked", test_symlinked);
	ADD("made-twice", test_made_twice);
	ADD("isolation-hidden", test_isolation_hidden);
	return g_test_run();
}
