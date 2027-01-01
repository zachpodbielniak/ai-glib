/*
 * test-vcs-checkpoint.c - Nobody's uncommitted work is ever lost
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "test-vcs-util.h"

static AiCheckpoint *
capture(AiCheckpointStore *store, AiCheckpointPhase phase, gint turn)
{
	g_autoptr(GError) error = NULL;
	AiCheckpoint *item = ai_checkpoint_store_capture(store, phase, turn, NULL, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(item);
	return item;
}

static AiCheckpointPlan *
plan_for(AiCheckpointStore *store, AiCheckpoint *target)
{
	g_autoptr(GError) error = NULL;
	AiCheckpointPlan *plan = ai_checkpoint_store_plan_restore(store, target, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(plan);
	return plan;
}

static AiCheckpointPlan *
restore(AiCheckpointStore *store, AiCheckpoint *target)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(AiCheckpointPlan) plan = plan_for(store, target);
	AiCheckpointPlan *result = ai_checkpoint_store_restore(store, plan, AI_CHECKPOINT_RESTORE_NONE, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	return result;
}

/* "action path" of every change, one per line. */
static gchar *
describe(AiCheckpointPlan *plan)
{
	static const gchar *const names[] = { "create", "overwrite", "delete", "keep" };
	GString *text = g_string_new(NULL);
	guint i;

	for (i = 0; i < ai_checkpoint_plan_get_n_changes(plan); i++)
	{
		const gchar *path;
		AiCheckpointAction action;

		g_assert_true(ai_checkpoint_plan_get_change(plan, i, &path, &action, NULL, NULL));
		g_string_append_printf(text, "%s %s\n", names[action], path);
	}
	return g_string_free(text, FALSE);
}

/* Everything git knows apart from our own refs and objects. */
static gchar *
git_state(const gchar *repo)
{
	g_autofree gchar *refs = vcs_git_out(repo, "for-each-ref", "refs/heads", "refs/tags", "refs/remotes", "refs/stash");
	g_autofree gchar *head = vcs_read(repo, ".git/HEAD");
	g_autofree gchar *config = vcs_read(repo, ".git/config");
	g_autofree gchar *index = vcs_exists(repo, ".git/index") ? vcs_sha(repo, ".git/index") : g_strdup("none");

	return g_strjoin("|", refs, head, config, index, NULL);
}

static void
test_basic(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpoint) same = NULL;
	g_autoptr(AiCheckpoint) after = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autoptr(AiCheckpointPlan) undone = NULL;
	g_autofree gchar *before_state = NULL;
	g_autofree gchar *after_state = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *hook = NULL;

	(void)data;
	vcs_seed(f->repo);
	/* A dirty index, an edit on top of it, an untracked and an ignored file. */
	vcs_write(f->repo, "one.txt", "first\nstaged\nthird\n");
	vcs_git(f->repo, "add", "one.txt");
	vcs_write(f->repo, "one.txt", "first\nstaged\nedited\n");
	vcs_write(f->repo, "notes.txt", "mine\n");
	vcs_write(f->repo, "run.log", "ignored\n");
	hook = g_build_filename(f->repo, ".git", "hooks", NULL);
	g_mkdir_with_parents(hook, 0755);
	vcs_write_script(hook, "reference-transaction", "#!/bin/sh\ntouch \"$HOME/hook-ran\"\n");
	vcs_write_script(hook, "post-index-change", "#!/bin/sh\ntouch \"$HOME/hook-ran\"\n");
	before_state = git_state(f->repo);

	first = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	g_assert_cmpuint(ai_checkpoint_get_number(first), ==, 1);
	g_assert_true(ai_checkpoint_get_is_new(first));
	g_assert_cmpstr(ai_checkpoint_get_branch(first), ==, "main");
	same = capture(store, AI_CHECKPOINT_AFTER_TURN, 1);
	g_assert_cmpuint(ai_checkpoint_get_number(same), ==, 1);
	g_assert_false(ai_checkpoint_get_is_new(same));

	/* The turn. */
	vcs_write(f->repo, "one.txt", "rewritten\n");
	vcs_remove(f->repo, "dir/two.txt");
	vcs_write(f->repo, "new/deep/file.txt", "created\n");
	vcs_write(f->repo, "run.log", "ignored, changed\n");
	after = capture(store, AI_CHECKPOINT_AFTER_TURN, 2);
	g_assert_cmpuint(ai_checkpoint_get_number(after), ==, 2);

	/* A plan does nothing. */
	plan = plan_for(store, first);
	text = describe(plan);
	g_assert_cmpstr(text, ==, "create dir/two.txt\ndelete new/deep/file.txt\noverwrite one.txt\n");
	vcs_assert_file(f->repo, "one.txt", "rewritten\n");

	done = restore(store, first);
	g_assert_cmpuint(ai_checkpoint_plan_get_n_failed(done), ==, 0);
	vcs_assert_file(f->repo, "one.txt", "first\nstaged\nedited\n");
	vcs_assert_file(f->repo, "dir/two.txt", "alpha\nbeta\n");
	vcs_assert_file(f->repo, "notes.txt", "mine\n");
	vcs_assert_file(f->repo, "run.log", "ignored, changed\n");
	g_assert_false(vcs_exists(f->repo, "new"));

	/* And back again, from the safety checkpoint. */
	undone = restore(store, ai_checkpoint_plan_get_safety(done));
	vcs_assert_file(f->repo, "one.txt", "rewritten\n");
	vcs_assert_file(f->repo, "new/deep/file.txt", "created\n");
	g_assert_false(vcs_exists(f->repo, "dir/two.txt"));

	/* Index, HEAD, refs, configuration and hooks were never involved. */
	after_state = git_state(f->repo);
	g_assert_cmpstr(before_state, ==, after_state);
	g_assert_false(vcs_exists(f->root, "hook-ran"));
}

static void
test_empty_repository(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) nothing = capture(store, AI_CHECKPOINT_MANUAL, -1);
	g_autoptr(AiCheckpoint) one = NULL;
	g_autoptr(AiCheckpointPlan) a = NULL;
	g_autoptr(AiCheckpointPlan) b = NULL;

	(void)data;
	g_assert_null(ai_checkpoint_get_head(nothing));
	vcs_write(f->repo, "a", "a\n");
	one = capture(store, AI_CHECKPOINT_MANUAL, -1);
	a = restore(store, nothing);
	g_assert_false(vcs_exists(f->repo, "a"));
	b = restore(store, one);
	vcs_assert_file(f->repo, "a", "a\n");
}

/* A conflict half resolved: the markers are the person's work too. */
static void
test_mid_merge(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) conflict = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autofree gchar *markers = NULL;
	g_autofree gchar *unmerged = NULL;
	gint status = 0;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "checkout", "-q", "-b", "other");
	vcs_write(f->repo, "one.txt", "theirs\n");
	vcs_git(f->repo, "commit", "-qam", "theirs");
	vcs_git(f->repo, "checkout", "-q", "main");
	vcs_write(f->repo, "one.txt", "ours\n");
	vcs_git(f->repo, "commit", "-qam", "ours");
	g_free(vcs_run(f->repo, &status, (const gchar *const[]){ "git", "merge", "-q", "other", NULL }));
	g_assert_cmpint(status, !=, 0);
	markers = vcs_read(f->repo, "one.txt");
	g_assert_nonnull(strstr(markers, "<<<<<<<"));

	conflict = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "one.txt", "agent's answer\n");
	done = restore(store, conflict);
	vcs_assert_file(f->repo, "one.txt", markers);
	g_assert_true(vcs_exists(f->repo, ".git/MERGE_HEAD"));
	unmerged = vcs_git_out(f->repo, "ls-files", "-u");
	g_assert_cmpstr(unmerged, !=, "");
}

static void
test_detached(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) item = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "checkout", "-q", "--detach");
	item = capture(store, AI_CHECKPOINT_MANUAL, -1);
	g_assert_null(ai_checkpoint_get_branch(item));
	g_assert_nonnull(ai_checkpoint_get_head(item));
}

/* Names git itself has to quote, and bytes that are not UTF-8. */
static void
test_names(VcsFixture *f, gconstpointer data)
{
	static const gchar *const names[] = {
		"new\nline.txt", "caf\xe9.txt", "\"quoted\".txt", " space ", "*.txt", ":(top)x", "-n", "tab\there",
		"back\\slash", "dir with/new\nline/f",
	};
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) full = NULL;
	g_autoptr(AiCheckpoint) changed = NULL;
	g_autoptr(AiCheckpointPlan) a = NULL;
	gsize i;

	(void)data;
	vcs_seed(f->repo);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		vcs_write(f->repo, names[i], "before\n");
	full = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		if (i % 2 == 0)
			vcs_write(f->repo, names[i], "after\n");
		else
			vcs_remove(f->repo, names[i]);
	vcs_write(f->repo, "other\nnew", "created\n");
	a = restore(store, full);
	g_assert_cmpuint(ai_checkpoint_plan_get_n_changes(a), ==, G_N_ELEMENTS(names) + 1);
	g_assert_cmpuint(ai_checkpoint_plan_get_n_failed(a), ==, 0);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		vcs_assert_file(f->repo, names[i], "before\n");
	g_assert_false(vcs_exists(f->repo, "other\nnew"));
}

/* A symlink is a symlink. Nothing behind one is read, written or removed. */
static void
test_symlinks(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) a = NULL;
	g_autofree gchar *outside = g_build_filename(f->root, "outside", NULL);
	g_autofree gchar *link = g_build_filename(f->repo, "link", NULL);
	g_autofree gchar *dir = g_build_filename(f->repo, "dir", NULL);
	g_autofree gchar *target = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(outside, "two.txt", "not yours\n");
	g_assert_cmpint(symlink("/nonexistent/target", link), ==, 0);
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);

	/* The tracked directory becomes a link to somewhere else, where a file
	 * of the same name happens to be. */
	vcs_remove(f->repo, "dir/two.txt");
	g_assert_cmpint(g_rmdir(dir), ==, 0);
	g_assert_cmpint(symlink(outside, dir), ==, 0);
	g_assert_cmpint(g_unlink(link), ==, 0);
	g_assert_cmpint(symlink("elsewhere", link), ==, 0);

	a = restore(store, before);
	g_assert_cmpuint(ai_checkpoint_plan_get_n_failed(a), ==, 0);
	vcs_assert_file(outside, "two.txt", "not yours\n");
	g_assert_false(g_file_test(dir, G_FILE_TEST_IS_SYMLINK));
	vcs_assert_file(f->repo, "dir/two.txt", "alpha\nbeta\n");
	target = g_file_read_link(link, NULL);
	g_assert_cmpstr(target, ==, "/nonexistent/target");
}

/* A file where a directory was, and the reverse. */
static void
test_file_and_directory(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) a = NULL;
	g_autofree gchar *dir = g_build_filename(f->repo, "dir", NULL);

	(void)data;
	vcs_seed(f->repo);
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_remove(f->repo, "dir/two.txt");
	g_assert_cmpint(g_rmdir(dir), ==, 0);
	vcs_write(f->repo, "dir", "now a file\n");
	vcs_remove(f->repo, "one.txt");
	vcs_write(f->repo, "one.txt/inner", "now a directory\n");
	a = restore(store, before);
	g_assert_cmpuint(ai_checkpoint_plan_get_n_failed(a), ==, 0);
	vcs_assert_file(f->repo, "one.txt", "first\nsecond\nthird\n");
	vcs_assert_file(f->repo, "dir/two.txt", "alpha\nbeta\n");
}

/* core.autocrlf and clean filters change what git stores. The bytes that
 * come back must be the ones that were there. */
static void
test_exact_bytes(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) a = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "config", "core.autocrlf", "true");
	vcs_git(f->repo, "config", "filter.rot.clean", "tr a-z n-za-m");
	vcs_git(f->repo, "config", "filter.rot.smudge", "echo smudged; cat");
	vcs_git(f->repo, "config", "filter.gone.clean", "/nonexistent/filter");
	vcs_git(f->repo, "config", "filter.gone.required", "true");
	vcs_write(f->repo, ".gitattributes", "*.rot filter=rot\n*.txt text\n");
	vcs_write(f->repo, "mixed.txt", "dos\r\nunix\nno end");
	vcs_write(f->repo, "secret.rot", "hello\n");
	vcs_write_bytes(f->repo, "zero.bin", "a\0b\0", 4);
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "mixed.txt", "x");
	vcs_write(f->repo, "secret.rot", "y");
	vcs_remove(f->repo, "zero.bin");
	a = restore(store, before);
	vcs_assert_file(f->repo, "mixed.txt", "dos\r\nunix\nno end");
	vcs_assert_file(f->repo, "secret.rot", "hello\n");
	{
		g_autofree gchar *path = g_build_filename(f->repo, "zero.bin", NULL);
		g_autofree gchar *bytes = NULL;
		gsize length;

		g_assert_true(g_file_get_contents(path, &bytes, &length, NULL));
		g_assert_cmpmem(bytes, length, "a\0b\0", 4);
	}
	/* A filter that cannot run costs nothing either. */
	{
		g_autoptr(AiCheckpoint) broken = NULL;
		g_autoptr(AiCheckpointPlan) b = NULL;

		vcs_write(f->repo, ".gitattributes", "*.rot filter=gone\n");
		vcs_write(f->repo, "secret.rot", "precious\n");
		broken = capture(store, AI_CHECKPOINT_BEFORE_TURN, 2);
		vcs_write(f->repo, "secret.rot", "lost?\n");
		b = restore(store, broken);
		vcs_assert_file(f->repo, "secret.rot", "precious\n");
	}
}

static guint
mode_at(const gchar *repo, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(repo, name, NULL);
	struct stat st;

	g_assert_cmpint(lstat(path, &st), ==, 0);
	return st.st_mode & 07777;
}

static void
test_permissions(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) a = NULL;
	g_autofree gchar *env = g_build_filename(f->repo, ".env", NULL);
	g_autofree gchar *tool = g_build_filename(f->repo, "tool", NULL);

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, ".env", "TOKEN=1\n");
	g_chmod(env, 0600);
	vcs_write(f->repo, "tool", "#!/bin/sh\n");
	g_chmod(tool, 0755);
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_remove(f->repo, ".env");
	g_chmod(tool, 0644);
	a = restore(store, before);
	g_assert_cmpuint(mode_at(f->repo, ".env"), ==, 0600);
	g_assert_cmpuint(mode_at(f->repo, "tool"), ==, 0755);
	g_assert_cmpuint(mode_at(f->repo, "one.txt"), ==, 0644);
}

/* What could not be stored is named, and no restore goes near it. */
static void
test_skipped(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpoint) small = NULL;
	g_autoptr(AiCheckpointPlan) a = NULL;
	g_autoptr(AiCheckpointPlan) b = NULL;
	g_autofree gchar *nested = g_build_filename(f->repo, "nested", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GHashTable) names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint i;

	(void)data;
	vcs_seed(f->repo);
	g_object_set(store, "max-file-size", (gint64)10, NULL);
	vcs_write(f->repo, "huge.bin", "more than ten bytes\n");
	vcs_write(f->repo, "small.bin", "tiny\n");
	g_mkdir_with_parents(nested, 0755);
	vcs_git(nested, "init", "-q");
	vcs_write(nested, "inner", "its own\n");
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	for (i = 0; i < ai_checkpoint_get_n_skipped(before); i++)
	{
		const gchar *path, *reason;

		g_assert_true(ai_checkpoint_get_skipped(before, i, &path, &reason, NULL));
		g_assert_cmpstr(reason, !=, "");
		g_hash_table_add(names, g_strdup(path));
	}
	g_assert_cmpuint(g_hash_table_size(names), ==, 2);
	g_assert_true(g_hash_table_contains(names, "huge.bin"));
	g_assert_true(g_hash_table_contains(names, "nested/"));

	/* Shrunk since: the checkpoint cannot prove it is new, so it stays. */
	vcs_write(f->repo, "huge.bin", "small\n");
	/* Grown since: it cannot be stored first, so it stays as well. */
	vcs_write(f->repo, "small.bin", "has grown past the limit\n");
	small = capture(store, AI_CHECKPOINT_AFTER_TURN, 1);
	a = plan_for(store, before);
	text = describe(a);
	g_assert_cmpstr(text, ==, "keep huge.bin\nkeep small.bin\n");
	b = restore(store, before);
	vcs_assert_file(f->repo, "huge.bin", "small\n");
	vcs_assert_file(f->repo, "small.bin", "has grown past the limit\n");
	vcs_assert_file(nested, "inner", "its own\n");
}

/* Loosening .gitignore makes old files look new. They are not. */
static void
test_ignored_then_not(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "keep.log", "months of data\n");
	vcs_write(f->repo, "build/out/thing", "built\n");
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, ".gitignore", "");
	vcs_write(f->repo, "fresh.txt", "new\n");
	done = restore(store, before);
	vcs_assert_file(f->repo, "keep.log", "months of data\n");
	vcs_assert_file(f->repo, "build/out/thing", "built\n");
	vcs_assert_file(f->repo, ".gitignore", "*.log\nbuild/\n");
	g_assert_false(vcs_exists(f->repo, "fresh.txt"));
}

/* The other way round: what is ignored now is in the way of a file. */
static void
test_ignored_in_the_way(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	AiCheckpointAction action;
	const gchar *detail;
	guint i;
	gboolean seen = FALSE;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "data.txt", "old\n");
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, ".gitignore", "data.txt\n");
	vcs_write(f->repo, "data.txt", "cannot be given back\n");
	done = restore(store, before);
	for (i = 0; i < ai_checkpoint_plan_get_n_changes(done); i++)
	{
		const gchar *path;

		ai_checkpoint_plan_get_change(done, i, &path, &action, &detail, NULL);
		if (g_str_equal(path, "data.txt"))
		{
			g_assert_cmpint(action, ==, AI_CHECKPOINT_ACTION_KEEP);
			g_assert_nonnull(detail);
			seen = TRUE;
		}
	}
	g_assert_true(seen);
	vcs_assert_file(f->repo, "data.txt", "cannot be given back\n");
}

static void
test_submodule(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autofree gchar *upstream = g_build_filename(f->root, "upstream", NULL);
	g_autofree gchar *module = g_build_filename(f->repo, "lib", NULL);
	g_autofree gchar *head = NULL;
	g_autofree gchar *now = NULL;
	const gchar *path, *commit;
	gboolean dirty;

	(void)data;
	g_mkdir_with_parents(upstream, 0755);
	vcs_git(upstream, "init", "-q");
	vcs_seed(upstream);
	vcs_seed(f->repo);
	vcs_git(f->repo, "submodule", "--quiet", "add", upstream, "lib");
	vcs_git(f->repo, "commit", "-qm", "module");
	vcs_write(module, "one.txt", "edited inside\n");
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	g_assert_cmpuint(ai_checkpoint_get_n_submodules(before), ==, 1);
	g_assert_true(ai_checkpoint_get_submodule(before, 0, &path, &commit, &dirty));
	g_assert_cmpstr(path, ==, "lib");
	g_assert_true(dirty);
	head = vcs_git_out(module, "rev-parse", "HEAD");
	g_assert_cmpstr(commit, ==, head);

	vcs_git(module, "commit", "-qam", "moved on");
	now = vcs_git_out(module, "rev-parse", "HEAD");
	vcs_write(f->repo, "one.txt", "x\n");
	done = restore(store, before);
	g_assert_cmpuint(ai_checkpoint_plan_count(done, AI_CHECKPOINT_ACTION_KEEP), ==, 1);
	g_assert_cmpuint(ai_checkpoint_plan_count(done, AI_CHECKPOINT_ACTION_DELETE), ==, 0);
	vcs_assert_file(f->repo, "one.txt", "first\nsecond\nthird\n");
	g_free(head);
	head = vcs_git_out(module, "rev-parse", "HEAD");
	g_assert_cmpstr(head, ==, now);
	vcs_assert_file(module, "one.txt", "edited inside\n");
}

/* Two sessions in one worktree: the other one's files are not ours. */
static void
test_shared_worktree(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *registry = g_build_filename(f->root, "registry", NULL);
	g_autofree gchar *inner = g_build_filename(f->repo, "dir", NULL);
	g_autoptr(AiCheckpointStore) store = g_object_new(AI_TYPE_CHECKPOINT_STORE, "directory", f->repo,
	                                                  "session", "mine", "registry", registry, NULL);
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autoptr(AiWorkSession) other = NULL;
	g_auto(GStrv) others = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	vcs_seed(f->repo);
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "one.txt", "x\n");
	other = ai_work_session_new(inner);
	g_assert_true(ai_work_session_save(other, registry, TRUE, NULL));

	plan = plan_for(store, before);
	others = ai_checkpoint_plan_dup_other_sessions(plan);
	g_assert_cmpuint(g_strv_length(others), ==, 1);
	g_assert_cmpstr(others[0], ==, ai_work_session_get_id(other));
	g_assert_null(ai_checkpoint_store_restore(store, plan, AI_CHECKPOINT_RESTORE_NONE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
	vcs_assert_file(f->repo, "one.txt", "x\n");
	g_clear_error(&error);
	done = ai_checkpoint_store_restore(store, plan, AI_CHECKPOINT_RESTORE_SHARED, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(done);
	vcs_assert_file(f->repo, "one.txt", "first\nsecond\nthird\n");
}

static void
test_changed_since_plan(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	vcs_seed(f->repo);
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "one.txt", "x\n");
	plan = plan_for(store, before);
	vcs_write(f->repo, "typed-meanwhile.txt", "work\n");
	g_assert_null(ai_checkpoint_store_restore(store, plan, AI_CHECKPOINT_RESTORE_NONE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
	vcs_assert_file(f->repo, "typed-meanwhile.txt", "work\n");
	vcs_assert_file(f->repo, "one.txt", "x\n");
	g_clear_error(&error);
	done = ai_checkpoint_store_restore(store, plan, AI_CHECKPOINT_RESTORE_CHANGED, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(ai_checkpoint_plan_get_safety(done));
	g_assert_false(vcs_exists(f->repo, "typed-meanwhile.txt"));
}

/* Killed between the safety checkpoint and the last file. */
static void
test_interrupted(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpointStore) stranger = ai_checkpoint_store_new(f->repo, "s2");
	g_autoptr(AiCheckpoint) target = NULL;
	g_autoptr(AiCheckpoint) safety = NULL;
	g_autoptr(AiCheckpoint) found = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	(void)data;
	vcs_seed(f->repo);
	target = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "one.txt", "work\n");
	vcs_write(f->repo, "two.txt", "more work\n");
	safety = capture(store, AI_CHECKPOINT_SAFETY, -1);
	/* What the process had written by the time it died. */
	vcs_write(f->repo, ".git/ai-glib/restore-in-progress", "s1 2 1\n");
	vcs_remove(f->repo, "two.txt");
	g_assert_null(ai_checkpoint_store_get_interrupted(stranger, NULL, NULL));

	/* Pruning never takes the way back away. */
	for (i = 0; i < 5; i++)
	{
		g_autofree gchar *text = g_strdup_printf("%u\n", i);

		vcs_write(f->repo, "counter", text);
		g_object_unref(capture(store, AI_CHECKPOINT_MANUAL, -1));
	}
	vcs_remove(f->repo, "counter");
	g_object_set(store, "max-count", 1, NULL);
	g_assert_cmpint(ai_checkpoint_store_prune(store, NULL, &error), >, 0);
	g_assert_no_error(error);

	found = ai_checkpoint_store_get_interrupted(store, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(found);
	g_assert_cmpuint(ai_checkpoint_get_number(found), ==, ai_checkpoint_get_number(safety));
	done = restore(store, found);
	vcs_assert_file(f->repo, "one.txt", "work\n");
	vcs_assert_file(f->repo, "two.txt", "more work\n");
	g_assert_null(ai_checkpoint_store_get_interrupted(store, NULL, NULL));
}

static void
test_turns_and_prune(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "odd id/with..stuff");
	g_autoptr(AiCheckpointStore) other = ai_checkpoint_store_new(f->repo, "other");
	g_autoptr(AiCheckpoint) theirs = NULL;
	g_autoptr(AiCheckpoint) found = NULL;
	g_autoptr(GError) error = NULL;
	g_autolist(AiCheckpoint) list = NULL;
	g_autofree gchar *refs = NULL;
	gint i;

	(void)data;
	vcs_seed(f->repo);
	theirs = capture(other, AI_CHECKPOINT_MANUAL, -1);
	for (i = 1; i <= 4; i++)
	{
		g_autofree gchar *text = g_strdup_printf("turn %d\n", i);

		g_object_unref(capture(store, AI_CHECKPOINT_BEFORE_TURN, i));
		vcs_write(f->repo, "one.txt", text);
		g_object_unref(capture(store, AI_CHECKPOINT_AFTER_TURN, i));
	}
	g_assert_cmpint(ai_checkpoint_store_get_last_turn(store, NULL, NULL), ==, 4);
	found = ai_checkpoint_store_get_for_turn(store, 3, AI_CHECKPOINT_BEFORE_TURN, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_checkpoint_get_number(found), ==, 3);
	g_assert_true(ai_checkpoint_store_forget_turns_after(store, 2, NULL, &error));
	g_assert_cmpint(ai_checkpoint_store_get_last_turn(store, NULL, NULL), ==, 2);

	g_object_set(store, "max-count", 2, NULL);
	g_assert_cmpint(ai_checkpoint_store_prune(store, NULL, &error), ==, 3);
	g_assert_no_error(error);
	list = ai_checkpoint_store_list(store, NULL, &error);
	g_assert_cmpuint(g_list_length(list), ==, 2);
	g_assert_cmpuint(ai_checkpoint_get_number(list->data), ==, 4);
	g_assert_null(ai_checkpoint_store_get_for_turn(store, 1, AI_CHECKPOINT_BEFORE_TURN, NULL, NULL));

	g_assert_cmpint(ai_checkpoint_store_delete_all(store, NULL, &error), ==, 2);
	refs = vcs_git_out(f->repo, "for-each-ref", "--format=%(refname)", "refs/ai-glib");
	g_assert_cmpstr(refs, ==, "refs/ai-glib/checkpoints/other/1");
	vcs_assert_file(f->repo, "one.txt", "turn 4\n");
}

/* The contents are gone from the repository: refused before any change. */
static void
test_missing_object(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *oid = NULL;
	g_autofree gchar *object = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "only.txt", "nowhere else\n");
	oid = vcs_git_out(f->repo, "hash-object", "only.txt");
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "only.txt", "now\n");
	vcs_write(f->repo, "one.txt", "now\n");
	plan = plan_for(store, before);
	object = g_strdup_printf(".git/objects/%.2s/%s", oid, oid + 2);
	vcs_remove(f->repo, object);
	g_assert_null(ai_checkpoint_store_restore(store, plan, AI_CHECKPOINT_RESTORE_NONE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
	vcs_assert_file(f->repo, "only.txt", "now\n");
	vcs_assert_file(f->repo, "one.txt", "now\n");
}

static void
test_linked_worktree(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *linked = g_build_filename(f->root, "linked", NULL);
	g_autoptr(AiCheckpointStore) store = NULL;
	g_autoptr(AiCheckpointStore) in_main = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "worktree", "add", "-q", "-b", "side", linked);
	store = ai_checkpoint_store_new(linked, "s1");
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	/* The same session, another worktree: not where it was taken. */
	g_assert_null(ai_checkpoint_store_plan_restore(in_main, before, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	vcs_write(linked, "one.txt", "x\n");
	done = restore(store, before);
	vcs_assert_file(linked, "one.txt", "first\nsecond\nthird\n");
}

static void
test_sparse(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autofree gchar *names = NULL;
	g_autofree gchar *status = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "other/three.txt", "3\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "more");
	vcs_git(f->repo, "sparse-checkout", "set", "dir");
	g_assert_false(vcs_exists(f->repo, "other/three.txt"));
	before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	/* A file that is left out of the worktree was not deleted. */
	names = vcs_git_out(f->repo, "diff", "--name-only", "HEAD", ai_checkpoint_get_tree(before));
	g_assert_cmpstr(names, ==, "");
	vcs_write(f->repo, "dir/two.txt", "x\n");
	done = restore(store, before);
	g_assert_false(vcs_exists(f->repo, "other/three.txt"));
	status = vcs_git_out(f->repo, "status", "--porcelain");
	g_assert_cmpstr(status, ==, "");
}

static void
test_not_a_repository(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->root, "s1");
	g_autoptr(GError) error = NULL;

	(void)data;
	g_assert_null(ai_checkpoint_store_capture(store, AI_CHECKPOINT_MANUAL, -1, NULL, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

/* The loop keeps turning while a slow git runs. */
static void
test_async(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) item = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autolist(AiCheckpoint) list = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GCancellable) cancelled = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	VcsWait wait = { 0 };

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "config", "filter.slow.clean", "sleep 0.3; cat");
	vcs_write(f->repo, ".gitattributes", "slow.txt filter=slow\n");
	vcs_write(f->repo, "slow.txt", "s\n");
	ai_checkpoint_store_capture_async(store, AI_CHECKPOINT_BEFORE_TURN, 1, "go", NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_cmpuint(wait.beats, >, 20);
	item = ai_checkpoint_store_capture_finish(store, result, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_checkpoint_get_label(item), ==, "go");
	g_clear_object(&result);

	vcs_write(f->repo, "one.txt", "x\n");
	ai_checkpoint_store_plan_restore_async(store, item, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	plan = ai_checkpoint_store_plan_restore_finish(store, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	ai_checkpoint_store_restore_async(store, plan, AI_CHECKPOINT_RESTORE_NONE, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	done = ai_checkpoint_store_restore_finish(store, result, &error);
	g_assert_no_error(error);
	vcs_assert_file(f->repo, "one.txt", "first\nsecond\nthird\n");
	g_clear_object(&result);
	ai_checkpoint_store_list_async(store, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	list = ai_checkpoint_store_list_finish(store, result, &error);
	g_assert_cmpuint(g_list_length(list), ==, 2);
	g_clear_object(&result);

	g_cancellable_cancel(cancelled);
	ai_checkpoint_store_capture_async(store, AI_CHECKPOINT_MANUAL, -1, NULL, cancelled, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_null(ai_checkpoint_store_capture_finish(store, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

/* Indexes that are not the plain kind, and SHA-256 object names. */
static void
test_odd_indexes(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *other = g_build_filename(f->root, "sha256", NULL);
	const gchar *repos[2];
	gsize i;

	(void)data;
	g_mkdir_with_parents(other, 0755);
	vcs_git(other, "init", "-q", "--object-format=sha256");
	repos[0] = f->repo;
	repos[1] = other;
	for (i = 0; i < G_N_ELEMENTS(repos); i++)
	{
		g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(repos[i], "s1");
		g_autoptr(AiCheckpoint) before = NULL;
		g_autoptr(AiCheckpointPlan) done = NULL;
		g_autofree gchar *state = NULL;
		g_autofree gchar *state_after = NULL;
		g_autofree gchar *names = NULL;

		vcs_seed(repos[i]);
		vcs_git(repos[i], "update-index", "--split-index");
		vcs_write(repos[i], "intended.txt", "not added yet\n");
		vcs_git(repos[i], "add", "-N", "intended.txt");
		vcs_git(repos[i], "update-index", "--assume-unchanged", "one.txt");
		vcs_write(repos[i], "one.txt", "git was told not to look\n");
		state = git_state(repos[i]);
		before = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
		names = vcs_git_out(repos[i], "diff", "--name-only", "HEAD", ai_checkpoint_get_tree(before));
		g_assert_nonnull(strstr(names, "intended.txt"));
		vcs_write(repos[i], "one.txt", "x\n");
		vcs_remove(repos[i], "intended.txt");
		done = restore(store, before);
		vcs_assert_file(repos[i], "one.txt", "git was told not to look\n");
		vcs_assert_file(repos[i], "intended.txt", "not added yet\n");
		state_after = git_state(repos[i]);
		g_assert_cmpstr(state, ==, state_after);
	}
}

/* Several at once in one worktree take turns, and none is lost. */
static void
test_concurrent(VcsFixture *f, gconstpointer data)
{
	AiCheckpointStore *stores[4];
	VcsWait waits[4] = { { 0 } };
	g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
	guint i;

	(void)data;
	vcs_seed(f->repo);
	for (i = 0; i < 4; i++)
	{
		g_autofree gchar *name = g_strdup_printf("s%u", i % 2);

		stores[i] = ai_checkpoint_store_new(f->repo, name);
		waits[i].loop = loop;
		ai_checkpoint_store_capture_async(stores[i], AI_CHECKPOINT_BEFORE_TURN, (gint)i, NULL, NULL, vcs_wait_done, &waits[i]);
	}
	while (waits[0].result == NULL || waits[1].result == NULL || waits[2].result == NULL || waits[3].result == NULL)
		g_main_context_iteration(NULL, TRUE);
	for (i = 0; i < 4; i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(AiCheckpoint) item = ai_checkpoint_store_capture_finish(stores[i], waits[i].result, &error);

		g_assert_no_error(error);
		g_assert_cmpuint(ai_checkpoint_get_number(item), ==, 1);
		g_object_unref(waits[i].result);
		g_object_unref(stores[i]);
	}
}

#define ADD(path, func) g_test_add("/vcs/checkpoint/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	ADD("basic", test_basic);
	ADD("empty-repository", test_empty_repository);
	ADD("mid-merge", test_mid_merge);
	ADD("detached", test_detached);
	ADD("names", test_names);
	ADD("symlinks", test_symlinks);
	ADD("file-and-directory", test_file_and_directory);
	ADD("exact-bytes", test_exact_bytes);
	ADD("permissions", test_permissions);
	ADD("skipped", test_skipped);
	ADD("ignored-then-not", test_ignored_then_not);
	ADD("ignored-in-the-way", test_ignored_in_the_way);
	ADD("submodule", test_submodule);
	ADD("shared-worktree", test_shared_worktree);
	ADD("changed-since-plan", test_changed_since_plan);
	ADD("interrupted", test_interrupted);
	ADD("turns-and-prune", test_turns_and_prune);
	ADD("missing-object", test_missing_object);
	ADD("linked-worktree", test_linked_worktree);
	ADD("sparse", test_sparse);
	ADD("odd-indexes", test_odd_indexes);
	ADD("concurrent", test_concurrent);
	ADD("not-a-repository", test_not_a_repository);
	ADD("async", test_async);
	return g_test_run();
}
