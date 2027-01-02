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

/* Programs the repository names in its configuration or hooks directory. */
static void
test_runs_nothing(VcsFixture *f, gconstpointer data)
{
	static const gchar *const events[] = { "reference-transaction", "post-index-change", "pre-auto-gc" };
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autofree gchar *command = g_strdup_printf("touch '%s/ran'; false", f->root);
	g_autofree gchar *script = g_strdup_printf("#!/bin/sh\n%s\n", command);
	g_autofree gchar *hooks = g_build_filename(f->repo, ".git", "hooks", NULL);
	g_autofree gchar *monitor = g_build_filename(hooks, "post-index-change", NULL);
	gsize i;

	(void)data;
	vcs_seed(f->repo);
	for (i = 0; i < G_N_ELEMENTS(events); i++)
	{
		vcs_git(f->repo, "config", "--add", "hook.mine.event", events[i]);
		vcs_write_script(hooks, events[i], script);
	}
	vcs_git(f->repo, "config", "hook.mine.command", command);
	vcs_git(f->repo, "config", "core.fsmonitor", monitor);
	g_free(vcs_run(f->root, NULL, (const gchar *const[]){ "rm", "-f", "ran", NULL }));

	first = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "one.txt", "changed\n");
	done = restore(store, first);
	g_assert_cmpuint(ai_checkpoint_plan_get_n_failed(done), ==, 0);
	g_assert_cmpint(ai_checkpoint_store_delete_all(store, NULL, NULL), >, 0);
	vcs_assert_file(f->repo, "one.txt", "first\nsecond\nthird\n");
	g_assert_false(vcs_exists(f->root, "ran"));
}

/* core.worktree may name the files of somebody else's repository. */
static void
test_other_worktree(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *other = g_build_filename(f->root, "work", "other", NULL);
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *refs = NULL;

	(void)data;
	vcs_seed(f->repo);
	g_mkdir_with_parents(other, 0755);
	vcs_git(other, "init", "-q");
	vcs_seed(other);
	vcs_git(f->repo, "config", "core.worktree", other);
	g_assert_null(ai_checkpoint_store_capture(store, AI_CHECKPOINT_MANUAL, -1, NULL, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
	refs = vcs_git_out(other, "for-each-ref", "refs/ai-glib");
	g_assert_cmpstr(refs, ==, "");
}

/* What could not be looked at proves nothing about what was in it. */
static void
test_closed_directory(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autofree gchar *closed = g_build_filename(f->repo, "private", NULL);
	g_autofree gchar *tracked = g_build_filename(f->repo, "dir", NULL);
	g_autofree gchar *text = NULL;

	(void)data;
	if (geteuid() == 0)
	{
		g_test_skip("root can read every directory");
		return;
	}
	vcs_seed(f->repo);
	vcs_write(f->repo, "private/key", "secret\n");
	g_assert_cmpint(g_chmod(closed, 0), ==, 0);
	g_assert_cmpint(g_chmod(tracked, 0), ==, 0);
	first = capture(store, AI_CHECKPOINT_MANUAL, -1);
	g_assert_cmpuint(ai_checkpoint_get_n_skipped(first), >, 0);
	g_assert_cmpint(g_chmod(closed, 0755), ==, 0);
	g_assert_cmpint(g_chmod(tracked, 0755), ==, 0);
	plan = plan_for(store, first);
	text = describe(plan);
	g_assert_cmpstr(text, ==, "keep dir/two.txt\nkeep private/key\n");
}

/* Git does not say what lies where a submodule would be checked out. */
static void
test_submodule_place(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *other = g_build_filename(f->root, "work", "library", NULL);
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autofree gchar *text = NULL;

	(void)data;
	vcs_seed(f->repo);
	g_mkdir_with_parents(other, 0755);
	vcs_git(other, "init", "-q");
	vcs_seed(other);
	vcs_git(f->repo, "submodule", "-q", "add", other, "sub");
	vcs_git(f->repo, "commit", "-qm", "sub");
	vcs_git(f->repo, "submodule", "-q", "deinit", "-f", "sub");
	vcs_write(f->repo, "sub/mine", "work\n");
	first = capture(store, AI_CHECKPOINT_MANUAL, -1);
	g_assert_cmpuint(ai_checkpoint_get_n_skipped(first), ==, 1);
	vcs_git(f->repo, "rm", "-q", "--cached", "sub");
	plan = plan_for(store, first);
	text = describe(plan);
	g_assert_cmpstr(text, ==, "keep sub/mine\n");
}

/* hash-object ends a name at "\r\n", and would read "f" for "f\r". */
static void
test_carriage_return(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "f", "one file\n");
	vcs_write(f->repo, "f\r", "another\n");
	first = capture(store, AI_CHECKPOINT_MANUAL, -1);
	vcs_remove(f->repo, "f\r");
	done = restore(store, first);
	vcs_assert_file(f->repo, "f\r", "another\n");
}

/* A repository copied from another system says that case does not matter. */
static void
test_case_rename(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "config", "core.ignorecase", "true");
	vcs_git(f->repo, "mv", "one.txt", "two.txt");
	vcs_git(f->repo, "commit", "-qm", "renamed");
	g_free(vcs_run(f->repo, NULL, (const gchar *const[]){ "mv", "two.txt", "TWO.txt", NULL }));
	vcs_write(f->repo, "TWO.txt", "mine\n");
	first = capture(store, AI_CHECKPOINT_MANUAL, -1);
	vcs_write(f->repo, "TWO.txt", "the agent's\n");
	done = restore(store, first);
	vcs_assert_file(f->repo, "TWO.txt", "mine\n");
	g_assert_false(vcs_exists(f->repo, "two.txt"));
}

/* `git replace` shows another object under the same id. */
static void
test_replaced_object(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *shown = NULL;

	(void)data;
	vcs_seed(f->repo);
	first = capture(store, AI_CHECKPOINT_MANUAL, -1);
	real = vcs_git_out(f->repo, "hash-object", "one.txt");
	shown = vcs_git_out(f->repo, "hash-object", "-w", ".gitignore");
	vcs_git(f->repo, "replace", real, shown);
	vcs_write(f->repo, "one.txt", "changed\n");
	done = restore(store, first);
	vcs_assert_file(f->repo, "one.txt", "first\nsecond\nthird\n");
}

/* A newer checkpoint that cannot be read holds its number, and one whose
 * list of skipped files is enormous must not cost the whole history. */
static void
test_odd_neighbours(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpoint) second = NULL;
	g_autoptr(AiCheckpoint) third = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autofree gchar *name = g_strnfill(240, 'x');
	g_autofree gchar *many = g_build_filename(f->repo, "many", NULL);
	gint dir;
	guint i;

	(void)data;
	vcs_seed(f->repo);
	first = capture(store, AI_CHECKPOINT_MANUAL, -1);
	vcs_git(f->repo, "update-ref", "refs/ai-glib/checkpoints/s1/7", "HEAD");
	vcs_write(f->repo, "one.txt", "changed\n");
	second = capture(store, AI_CHECKPOINT_MANUAL, -1);
	g_assert_cmpuint(ai_checkpoint_get_number(second), ==, 8);

	g_mkdir_with_parents(many, 0755);
	dir = open(many, O_RDONLY | O_DIRECTORY);
	for (i = 0; i < 64000; i++)
	{
		g_autofree gchar *leaf = g_strdup_printf("%s%06u", name, i);

		close(openat(dir, leaf, O_WRONLY | O_CREAT, 0644));
	}
	close(dir);
	g_object_set(store, "max-untracked-files", 1, NULL);
	third = capture(store, AI_CHECKPOINT_MANUAL, -1);
	g_assert_cmpuint(ai_checkpoint_get_n_skipped(third), >, 0);
	/* One of them that is there now may have been among the unnamed. */
	vcs_delete_tree(many);
	vcs_write(f->repo, "many/z", "one of them\n");
	plan = plan_for(store, third);
	g_assert_cmpuint(ai_checkpoint_plan_count(plan, AI_CHECKPOINT_ACTION_DELETE), ==, 0);
	g_clear_object(&plan);
	plan = plan_for(store, first);
	g_assert_cmpuint(ai_checkpoint_plan_count(plan, AI_CHECKPOINT_ACTION_OVERWRITE), ==, 1);
}

typedef struct
{
	gchar *path;
	guint  failed;
} Writer;

static gpointer
capture_often(gpointer data)
{
	Writer *writer = data;
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(writer->path, "s1");
	guint i;

	for (i = 0; i < 12; i++)
	{
		g_autofree gchar *text = g_strdup_printf("%s %u\n", writer->path, i);
		g_autoptr(AiCheckpoint) item = NULL;

		vcs_write(writer->path, "one.txt", text);
		item = ai_checkpoint_store_capture(store, AI_CHECKPOINT_MANUAL, -1, NULL, NULL, NULL);
		writer->failed += item == NULL;
	}
	return NULL;
}

/* A session and its agent have one list of checkpoints and two worktrees,
 * each with a lock of its own. */
static void
test_two_worktrees(VcsFixture *f, gconstpointer data)
{
	Writer writers[2] = { { NULL, 0 }, { NULL, 0 } };
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autolist(AiCheckpoint) list = NULL;
	GThread *thread;

	(void)data;
	vcs_seed(f->repo);
	writers[0].path = g_strdup(f->repo);
	writers[1].path = g_build_filename(f->root, "work", "second", NULL);
	vcs_git(f->repo, "worktree", "add", "-q", "-b", "second", writers[1].path);
	thread = g_thread_new("second", capture_often, &writers[1]);
	capture_often(&writers[0]);
	g_thread_join(thread);
	g_assert_cmpuint(writers[0].failed + writers[1].failed, ==, 0);
	list = ai_checkpoint_store_list(store, NULL, NULL);
	g_assert_cmpuint(g_list_length(list), ==, 24);
	g_free(writers[0].path);
	g_free(writers[1].path);
}

static gint stop_churning = 0;

static gpointer
churn(gpointer data)
{
	guint i;

	for (i = 0; g_atomic_int_get(&stop_churning) == 0; i++)
	{
		g_autofree gchar *name = g_strdup_printf("z-temporary-%u", i % 40);

		if (i / 40 % 2 == 0)
			vcs_write(data, name, "x\n");
		else
			vcs_remove(data, name);
	}
	return NULL;
}

/* A build that writes and deletes files is no reason to have no checkpoint. */
static void
test_while_changing(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	GThread *thread;
	guint i;

	(void)data;
	vcs_seed(f->repo);
	g_atomic_int_set(&stop_churning, 0);
	thread = g_thread_new("churn", churn, f->repo);
	for (i = 0; i < 10; i++)
	{
		g_autofree gchar *text = g_strdup_printf("%u\n", i);
		g_autoptr(AiCheckpoint) item = NULL;

		vcs_write(f->repo, "one.txt", text);
		item = capture(store, AI_CHECKPOINT_MANUAL, -1);
	}
	g_atomic_int_set(&stop_churning, 1);
	g_thread_join(thread);
}

/* `git status` is told not to look at these two; a diff of the disk does. */
static void
test_hidden_from_git(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiDiffSource) source = ai_diff_source_new(f->repo, NULL);
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "update-index", "--skip-worktree", "one.txt");
	vcs_git(f->repo, "update-index", "--assume-unchanged", "dir/two.txt");
	vcs_write(f->repo, "one.txt", "mine\n");
	vcs_write(f->repo, "dir/two.txt", "mine\n");
	before = git_state(f->repo);
	diff = ai_diff_source_load(source, AI_DIFF_KIND_UNCOMMITTED, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_diff_get_n_files(diff), ==, 2);
	after = git_state(f->repo);
	g_assert_cmpstr(before, ==, after);
}

static guint
n_refs(const gchar *repo, const gchar *below)
{
	g_autofree gchar *text = vcs_git_out(repo, "for-each-ref", "--format=%(refname)", below);
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint i, n = 0;

	for (i = 0; lines[i] != NULL; i++)
		n += *lines[i] != '\0';
	return n;
}

/* The setting is applied on a worker, to one session, and what undoes the
 * last restore survives it however old it is. */
static void
test_tidy(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpointStore) other = ai_checkpoint_store_new(f->repo, "s10");
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpointPlan) undo = NULL;
	g_autoptr(AiCheckpointPlan) done = NULL;
	g_autoptr(AiCheckpoint) safety = NULL;
	g_autolist(AiCheckpoint) plan = NULL;
	g_autolist(AiCheckpoint) left = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	VcsWait wait = { 0 };
	gint i;

	(void)data;
	vcs_seed(f->repo);
	first = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "one.txt", "work\n");
	undo = restore(store, first);
	for (i = 2; i < 8; i++)
	{
		g_autofree gchar *text = g_strdup_printf("%d\n", i);

		vcs_write(f->repo, "counter", text);
		g_object_unref(capture(store, AI_CHECKPOINT_BEFORE_TURN, i));
		g_object_unref(capture(other, AI_CHECKPOINT_BEFORE_TURN, i));
	}
	g_assert_null(ai_checkpoint_store_plan_prune(store, NULL, &error));
	g_assert_no_error(error);

	g_assert_true(ai_config_set_setting(config, NULL, "checkpoints.keep", "3", &error));
	ai_checkpoint_store_apply_config(store, config);
	plan = ai_checkpoint_store_plan_prune(store, NULL, &error);
	g_assert_no_error(error);
	/* Eight there are; the three newest and the safety one stay. */
	g_assert_cmpuint(g_list_length(plan), ==, 4);
	g_assert_cmpuint(ai_checkpoint_get_number(plan->data), ==, 1);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/s1/"), ==, 8);

	ai_checkpoint_store_tidy_async(store, config, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_cmpint(ai_checkpoint_store_tidy_finish(store, result, &error), ==, 4);
	g_assert_no_error(error);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/s1/"), ==, 4);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/turns/s1/"), ==, 3);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/s10/"), ==, 6);
	g_assert_cmpuint(n_refs(f->repo, "refs/heads/"), ==, 1);

	safety = ai_checkpoint_store_get(store, ai_checkpoint_get_number(ai_checkpoint_plan_get_safety(undo)), NULL, &error);
	g_assert_no_error(error);
	done = restore(store, safety);
	vcs_assert_file(f->repo, "one.txt", "work\n");

	/* For ever is for ever. */
	g_assert_true(ai_config_set_setting(config, NULL, "checkpoints.keep", "0", &error));
	g_assert_true(ai_config_set_setting(config, NULL, "checkpoints.keep-days", "0", &error));
	ai_checkpoint_store_apply_config(store, config);
	left = ai_checkpoint_store_plan_prune(store, NULL, &error);
	g_assert_no_error(error);
	g_assert_null(left);
}

/* An interrupted restore in one worktree, and the pruning in another. */
static void
test_prune_elsewhere(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *linked = g_build_filename(f->root, "linked", NULL);
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s1");
	g_autoptr(AiCheckpoint) target = NULL;
	g_autoptr(AiCheckpoint) safety = NULL;
	g_autoptr(AiCheckpoint) kept = NULL;
	g_autoptr(AiCheckpoint) also = NULL;
	g_autoptr(GError) error = NULL;
	gint i;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "worktree", "add", "-q", linked);
	target = capture(store, AI_CHECKPOINT_BEFORE_TURN, 1);
	vcs_write(f->repo, "one.txt", "work\n");
	safety = capture(store, AI_CHECKPOINT_SAFETY, -1);
	vcs_write(f->repo, ".git/worktrees/linked/ai-glib/restore-in-progress", "s1 2 1\n");
	for (i = 2; i < 6; i++)
	{
		g_autofree gchar *text = g_strdup_printf("%d\n", i);

		vcs_write(f->repo, "counter", text);
		g_object_unref(capture(store, i == 4 ? AI_CHECKPOINT_SAFETY : AI_CHECKPOINT_MANUAL, -1));
	}
	g_object_set(store, "max-count", 1, NULL);
	g_assert_cmpint(ai_checkpoint_store_prune(store, NULL, &error), ==, 2);
	g_assert_no_error(error);
	kept = ai_checkpoint_store_get(store, 1, NULL, &error);
	g_assert_no_error(error);
	also = ai_checkpoint_store_get(store, 2, NULL, &error);
	g_assert_no_error(error);
}

/* As if the thread had been in the trash for so many days. */
static void
age_mark(const gchar *folder, const gchar *id, gint days)
{
	g_autofree gchar *name = g_strdup_printf("%s.removed", id);
	g_autofree gchar *path = g_build_filename(folder, ".trash", name, NULL);
	g_autofree gchar *when = g_strdup_printf("%" G_GINT64_FORMAT "\n",
		g_get_real_time() - days * G_TIME_SPAN_DAY);

	g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));
	g_assert_true(g_file_set_contents(path, when, -1, NULL));
}

/* The snapshots wait in the trash with the thread, so one brought back is
 * whole. They go after as long as any snapshot is kept, or when the trash is
 * emptied, also when the worktree has gone first, and nobody else's do. */
static void
test_deleted_thread(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *folder = g_build_filename(f->root, "threads", NULL);
	g_autofree gchar *common = g_build_filename(f->repo, ".git", NULL);
	g_autofree gchar *linked = g_build_filename(f->root, "linked", NULL);
	g_autoptr(AiThreadStore) threads = ai_thread_store_new(folder);
	g_autoptr(AiThread) thread = ai_thread_new("mine");
	g_autoptr(AiThread) later = ai_thread_new("later");
	g_autoptr(AiCheckpointStore) again = ai_checkpoint_store_new(f->repo, "mine");
	g_autoptr(AiCheckpointStore) store = NULL;
	g_autoptr(AiCheckpointStore) other = ai_checkpoint_store_new(f->repo, "other");
	g_autoptr(GError) error = NULL;

	(void)data;
	vcs_seed(f->repo);
	vcs_git(f->repo, "worktree", "add", "-q", linked);
	store = ai_checkpoint_store_new(linked, "mine");
	g_object_unref(capture(store, AI_CHECKPOINT_BEFORE_TURN, 1));
	g_object_unref(capture(other, AI_CHECKPOINT_BEFORE_TURN, 1));
	ai_thread_set_field(thread, "directory", linked);
	ai_thread_set_field(thread, "project", common);
	g_assert_true(ai_thread_store_save(threads, thread, NULL, &error));
	g_assert_no_error(error);
	vcs_git(f->repo, "worktree", "remove", "--force", linked);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/mine/"), ==, 1);

	g_assert_true(ai_thread_store_remove(threads, "mine", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/mine/"), ==, 1);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/turns/mine/"), ==, 1);
	g_assert_true(ai_thread_store_restore(threads, "mine", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/mine/"), ==, 1);

	/* 29 days are not 30. */
	g_assert_true(ai_thread_store_remove(threads, "mine", NULL, &error));
	age_mark(folder, "mine", 29);
	g_assert_true(ai_thread_store_save(threads, later, NULL, &error));
	g_assert_true(ai_thread_store_remove(threads, "later", NULL, &error));
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/mine/"), ==, 1);
	g_assert_true(ai_thread_store_restore(threads, "later", NULL, &error));
	age_mark(folder, "mine", 31);
	g_assert_true(ai_thread_store_remove(threads, "later", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/mine/"), ==, 0);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/turns/mine/"), ==, 0);

	/* The conversation itself stays in the trash. */
	g_assert_true(ai_thread_store_restore(threads, "mine", NULL, &error));
	g_assert_no_error(error);

	g_object_unref(capture(again, AI_CHECKPOINT_BEFORE_TURN, 2));
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/mine/"), ==, 1);
	g_assert_true(ai_thread_store_remove(threads, "mine", NULL, &error));
	g_assert_cmpuint(ai_thread_store_prune(threads, G_MAXINT64, NULL, &error), ==, 2);
	g_assert_no_error(error);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/mine/"), ==, 0);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/turns/mine/"), ==, 0);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/checkpoints/other/"), ==, 1);
	g_assert_cmpuint(n_refs(f->repo, "refs/ai-glib/turns/other/"), ==, 1);
}

#define ADD(path, func) g_test_add("/vcs/checkpoint/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	ADD("basic", test_basic);
	ADD("tidy", test_tidy);
	ADD("prune-elsewhere", test_prune_elsewhere);
	ADD("deleted-thread", test_deleted_thread);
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
	ADD("runs-nothing", test_runs_nothing);
	ADD("other-worktree", test_other_worktree);
	ADD("closed-directory", test_closed_directory);
	ADD("submodule-place", test_submodule_place);
	ADD("carriage-return", test_carriage_return);
	ADD("case-rename", test_case_rename);
	ADD("replaced-object", test_replaced_object);
	ADD("odd-neighbours", test_odd_neighbours);
	ADD("two-worktrees", test_two_worktrees);
	ADD("while-changing", test_while_changing);
	ADD("hidden-from-git", test_hidden_from_git);
	return g_test_run();
}
