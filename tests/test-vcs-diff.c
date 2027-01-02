/*
 * test-vcs-diff.c - Files, hunks, lines, words and how they are drawn
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "test-vcs-util.h"

/* A file's lines as a patch would show them. */
static gchar *
lines_of(AiDiffFile *file)
{
	GString *text = g_string_new(NULL);
	guint i, k;

	for (i = 0; i < ai_diff_file_get_n_hunks(file); i++)
	{
		guint a, b, c, d, first, count;

		g_assert_true(ai_diff_file_get_hunk(file, i, &a, &b, &c, &d, &first, &count, NULL));
		g_string_append_printf(text, "@@ -%u,%u +%u,%u @@\n", a, b, c, d);
		for (k = first; k < first + count; k++)
		{
			AiDiffLineKind kind;
			const gchar *line;
			gboolean no_newline;

			g_assert_true(ai_diff_file_get_line(file, k, &kind, NULL, NULL, &line, &no_newline));
			g_string_append_printf(text, "%c%s\n%s", " +-"[kind], line, no_newline ? "\\\n" : "");
		}
	}
	return g_string_free(text, FALSE);
}

/* Applies a file's hunks to @old_text: the one real proof that the lines
 * and the numbers are right. */
static gchar *
apply(AiDiffFile *file, const gchar *old_text)
{
	g_auto(GStrv) old_lines = g_strsplit(old_text, "\n", -1);
	GString *out = g_string_new(NULL);
	guint at = 1, i, k, total = g_strv_length(old_lines);

	if (total > 0 && *old_lines[total - 1] == '\0')
		total--;
	for (i = 0; i < ai_diff_file_get_n_hunks(file); i++)
	{
		guint start, count, first, n;

		ai_diff_file_get_hunk(file, i, &start, &count, NULL, NULL, &first, &n, NULL);
		if (count == 0)
			start++;
		for (; at < start; at++)
			g_string_append_printf(out, "%s\n", old_lines[at - 1]);
		for (k = first; k < first + n; k++)
		{
			AiDiffLineKind kind;
			const gchar *line;
			guint old_number, new_number;

			ai_diff_file_get_line(file, k, &kind, &old_number, &new_number, &line, NULL);
			if (kind != AI_DIFF_LINE_ADDED)
			{
				g_assert_cmpuint(old_number, ==, at);
				g_assert_cmpstr(line, ==, old_lines[at - 1]);
				at++;
			}
			if (kind != AI_DIFF_LINE_REMOVED)
				g_string_append_printf(out, "%s\n", line);
		}
	}
	for (; at <= total; at++)
		g_string_append_printf(out, "%s\n", old_lines[at - 1]);
	return g_string_free(out, FALSE);
}

static void
test_texts(void)
{
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("f", "a\nb\nc\nd\ne\nf\ng\nh\n", "a\nb\nC\nd\ne\nf\ng\nh\ni", 1, FALSE);
	g_autoptr(AiDiff) same = ai_diff_new_from_texts("f", "a\n", "a\n", 3, FALSE);
	g_autoptr(AiDiff) ending = ai_diff_new_from_texts("f", "a\n", "a", 3, FALSE);
	g_autoptr(AiDiff) blanks = ai_diff_new_from_texts("f", "if (x)\n", "if  ( x )\n", 3, TRUE);
	g_autoptr(AiDiff) added = ai_diff_new_from_texts("f", NULL, "one\ntwo\n", 3, FALSE);
	g_autoptr(AiDiff) gone = ai_diff_new_from_texts("f", "one\n", NULL, 3, FALSE);
	g_autofree gchar *text = lines_of(ai_diff_get_file(diff, 0));
	g_autofree gchar *end_text = lines_of(ai_diff_get_file(ending, 0));
	g_autofree gchar *added_text = lines_of(ai_diff_get_file(added, 0));
	g_autofree gchar *gone_text = lines_of(ai_diff_get_file(gone, 0));

	g_assert_cmpstr(text, ==, "@@ -2,3 +2,3 @@\n b\n-c\n+C\n d\n@@ -8,1 +8,2 @@\n h\n+i\n\\\n");
	g_assert_cmpuint(ai_diff_get_n_files(same), ==, 0);
	g_assert_cmpuint(ai_diff_get_n_files(blanks), ==, 0);
	g_assert_cmpstr(end_text, ==, "@@ -1,1 +1,1 @@\n-a\n+a\n\\\n");
	g_assert_cmpstr(added_text, ==, "@@ -0,0 +1,2 @@\n+one\n+two\n");
	g_assert_cmpstr(gone_text, ==, "@@ -1,1 +0,0 @@\n-one\n");
	g_assert_cmpint(ai_diff_file_get_status(ai_diff_get_file(gone, 0)), ==, AI_DIFF_DELETED);
}

/* Any two texts: applying the diff to the one gives the other. */
static void
test_random(void)
{
	guint round;

	for (round = 0; round < 300; round++)
	{
		g_autoptr(GString) a = g_string_new(NULL);
		g_autoptr(GString) b = g_string_new(NULL);
		g_autoptr(AiDiff) diff = NULL;
		g_autofree gchar *applied = NULL;
		guint n = (guint)g_test_rand_int_range(0, 60), i;

		for (i = 0; i < n; i++)
		{
			gint letter = g_test_rand_int_range('a', 'f');
			gint what = g_test_rand_int_range(0, 8);

			g_string_append_printf(a, "%c\n", letter);
			if (what == 0)
				continue;
			if (what == 1)
				g_string_append_printf(b, "%c\n", g_test_rand_int_range('a', 'f'));
			g_string_append_printf(b, "%c\n", letter);
		}
		diff = ai_diff_new_from_texts("f", a->str, b->str, (guint)g_test_rand_int_range(0, 4), FALSE);
		if (g_str_equal(a->str, b->str))
		{
			g_assert_cmpuint(ai_diff_get_n_files(diff), ==, 0);
			continue;
		}
		applied = apply(ai_diff_get_file(diff, 0), a->str);
		g_assert_cmpstr(applied, ==, b->str);
	}
}

/* More edits than are searched for: still correct. */
static void
test_rewritten(void)
{
	g_autoptr(GString) a = g_string_new("same\n");
	g_autoptr(GString) b = g_string_new("same\n");
	g_autoptr(AiDiff) diff = NULL;
	g_autofree gchar *applied = NULL;
	guint i;

	for (i = 0; i < 4000; i++)
	{
		g_string_append_printf(a, "old %u\n", i);
		g_string_append_printf(b, "new %u\n", i);
	}
	diff = ai_diff_new_from_texts("f", a->str, b->str, 3, FALSE);
	applied = apply(ai_diff_get_file(diff, 0), a->str);
	g_assert_cmpstr(applied, ==, b->str);
}

static void
test_words(void)
{
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("f", "return old_name(arg, 1);\n", "return new_name(arg, 2);\n", 3, FALSE);
	g_autoptr(AiDiff) other = ai_diff_new_from_texts("f", "completely different\n", "nothing in common here\n", 3, FALSE);
	AiDiffFile *file = ai_diff_get_file(diff, 0);
	guint start, length;

	g_assert_cmpuint(ai_diff_file_get_n_emphasis(file, 0), ==, 2);
	g_assert_true(ai_diff_file_get_emphasis(file, 1, 0, &start, &length));
	g_assert_cmpuint(start, ==, 7);
	g_assert_cmpuint(length, ==, 8);
	g_assert_true(ai_diff_file_get_emphasis(file, 1, 1, &start, &length));
	g_assert_cmpuint(start, ==, 21);
	g_assert_cmpuint(length, ==, 1);
	g_assert_false(ai_diff_file_get_emphasis(file, 1, 2, NULL, NULL));
	g_assert_cmpuint(ai_diff_file_get_n_emphasis(ai_diff_get_file(other, 0), 0), ==, 0);
}

static void
test_patch(void)
{
	static const gchar patch[] =
		"From 123 Mon Sep 17 00:00:00 2001\nSubject: x\n\n"
		"diff --git a/a.txt b/a.txt\nindex 1..2 100644\n--- a/a.txt\n+++ b/a.txt\n"
		"@@ -1,3 +1,3 @@ void f(void)\n one\n--- two\n+++ two\n three\n"
		"diff --git a/old name b/new name\nsimilarity index 90%\nrename from old name\nrename to new name\n"
		"diff --git a/run b/run\nold mode 100644\nnew mode 100755\n"
		"diff --git a/img b/img\nnew file mode 100644\nindex 0..1\nBinary files /dev/null and b/img differ\n"
		"diff --git \"a/caf\\303\\251\" \"b/caf\\303\\251\"\ndeleted file mode 100644\n--- \"a/caf\\303\\251\"\n+++ /dev/null\n"
		"@@ -1 +0,0 @@\n-x\n\\ No newline at end of file\n"
		"diff --git a/empty b/empty\nnew file mode 100644\nindex 0..1\n";
	g_autoptr(AiDiff) diff = ai_diff_new_from_patch(patch, -1, NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *shown = NULL;
	AiDiffFile *file;
	const gchar *section;

	g_assert_cmpuint(ai_diff_get_n_files(diff), ==, 6);
	file = ai_diff_get_file(diff, 0);
	text = lines_of(file);
	g_assert_cmpstr(text, ==, "@@ -1,3 +1,3 @@\n one\n--- two\n+++ two\n three\n");
	ai_diff_file_get_hunk(file, 0, NULL, NULL, NULL, NULL, NULL, NULL, &section);
	g_assert_cmpstr(section, ==, "void f(void)");
	file = ai_diff_get_file(diff, 1);
	shown = ai_diff_file_dup_display_path(file);
	g_assert_cmpstr(shown, ==, "old name -> new name");
	g_assert_cmpint(ai_diff_file_get_status(file), ==, AI_DIFF_RENAMED);
	file = ai_diff_get_file(diff, 2);
	g_assert_cmpstr(ai_diff_file_get_path(file), ==, "run");
	g_assert_cmpuint(ai_diff_file_get_new_mode(file), ==, 0100755);
	g_assert_true(ai_diff_file_get_is_binary(ai_diff_get_file(diff, 3)));
	file = ai_diff_get_file(diff, 4);
	g_assert_cmpstr(ai_diff_file_get_path(file), ==, "caf\xc3\xa9");
	g_assert_cmpint(ai_diff_file_get_status(file), ==, AI_DIFF_DELETED);
	g_assert_cmpint(ai_diff_file_get_status(ai_diff_get_file(diff, 5)), ==, AI_DIFF_ADDED);
}

/* A patch comes from a model or a server. Nothing in one may crash. */
static void
test_patch_malformed(void)
{
	static const gchar *const patches[] = {
		"", "\n", "diff --git ", "diff --git \n", "diff --git a b c\n@@ \n", "diff --git \"\n", "diff --git \"a\" \"\n",
		"--- a\n", "--- a\n+++ b\n@@ -1,99999999999999999999 +1 @@\n x\n", "--- a\n+++ b\n@@ -1,2 +1,2 @@\n",
		"--- a\n+++ b\n@@ -x +1 @@\n", "--- /dev/null\n+++ /dev/null\n@@ -1 +1 @@\n-a\n+b\n",
		"diff --git a/x b/x\n@@@ -1 -1 +1 @@@\n", "--- a\n+++ b\n@@ -1 +1 @@\n\\ No newline\n", "@@ -1 +1 @@\n-a\n+b\n",
		"diff --git a/x b/x\nrename from \nrename to \n", "--- a\n+++ b\n@@ -1 +1 @@\n-\xff\xfe\n+\x01\n",
		"rename to x\nnew file mode\nold mode \n",
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(patches); i++)
	{
		g_autoptr(AiDiff) diff = ai_diff_new_from_patch(patches[i], -1, NULL);
		g_autoptr(AiDiffRendering) a = NULL;
		g_autoptr(AiDiffRendering) b = NULL;

		g_assert_nonnull(diff);
		a = ai_diff_render(diff, AI_DIFF_LAYOUT_UNIFIED, 20);
		b = ai_diff_render(diff, AI_DIFF_LAYOUT_SPLIT, 20);
		g_assert_true(g_utf8_validate(ai_rendered_text_get_text(ai_diff_rendering_get_text(a)), -1, NULL));
	}
}

static AiDiff *
load(AiDiffSource *source, AiDiffKind kind, const gchar *argument)
{
	g_autoptr(GError) error = NULL;
	AiDiff *diff = ai_diff_source_load(source, kind, argument, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(diff);
	return diff;
}

/* "status path +a-b" of every file. */
static gchar *
files_of(AiDiff *diff)
{
	GString *text = g_string_new(NULL);
	guint i;

	for (i = 0; i < ai_diff_get_n_files(diff); i++)
	{
		AiDiffFile *file = ai_diff_get_file(diff, i);
		g_autofree gchar *path = ai_diff_file_dup_display_path(file);

		g_string_append_printf(text, "%c %s +%u-%u%s\n", "MADRCT"[ai_diff_file_get_status(file)], path,
		                       ai_diff_file_get_additions(file), ai_diff_file_get_deletions(file),
		                       ai_diff_file_get_is_binary(file) ? " binary" : "");
	}
	return g_string_free(text, FALSE);
}

static void
test_uncommitted(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiDiffSource) source = ai_diff_source_new(f->repo, NULL);
	g_autoptr(AiDiff) fresh = NULL;
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(AiDiff) spaces = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *index = NULL;
	g_autofree gchar *index_after = NULL;
	AiDiffFile *file;
	guint i;

	(void)data;
	/* Before the first commit everything is new. */
	vcs_write(f->repo, "a", "a\n");
	fresh = load(source, AI_DIFF_KIND_UNCOMMITTED, NULL);
	first = files_of(fresh);
	g_assert_cmpstr(first, ==, "A a +1-0\n");
	vcs_seed(f->repo);
	vcs_write(f->repo, "moving.txt", "1\n2\n3\n4\n5\n6\n7\n8\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "two");

	/* The same size, in the same instant as the index: git only notices
	 * because the index copy keeps the date of the original. */
	vcs_write(f->repo, "one.txt", "first\nSECOND\nthird\n");
	vcs_remove(f->repo, "moving.txt");
	vcs_write(f->repo, "moved\nhere.txt", "1\n2\n3\n4\n5\n6\n7\n8\n9\n");
	vcs_remove(f->repo, "a");
	vcs_write_bytes(f->repo, "bin", "\0\1\2", 3);
	vcs_write(f->repo, "dir/two.txt", "alpha\n  beta\n");
	index = vcs_sha(f->repo, ".git/index");
	diff = load(source, AI_DIFF_KIND_UNCOMMITTED, NULL);
	list = files_of(diff);
	g_assert_cmpstr(list, ==, "D a +0-1\nA bin +0-0 binary\nM dir/two.txt +1-1\n"
	                "R moving.txt -> moved\\nhere.txt +1-0\nM one.txt +1-1\n");
	index_after = vcs_sha(f->repo, ".git/index");
	g_assert_cmpstr(index, ==, index_after);

	/* Lines are read later, and are those of the list all the same. */
	vcs_write(f->repo, "one.txt", "changed again\n");
	file = ai_diff_find_file(diff, "one.txt");
	g_assert_false(ai_diff_file_get_is_loaded(file));
	g_assert_true(ai_diff_file_load(file, NULL, &error));
	g_assert_no_error(error);
	text = lines_of(file);
	g_assert_cmpstr(text, ==, "@@ -1,3 +1,3 @@\n first\n-second\n+SECOND\n third\n");
	g_assert_true(ai_diff_load_all(diff, 0, NULL, &error));
	for (i = 0; i < ai_diff_get_n_files(diff); i++)
		g_assert_true(ai_diff_file_get_is_loaded(ai_diff_get_file(diff, i)));

	g_object_set(source, "ignore-whitespace", TRUE, NULL);
	spaces = load(source, AI_DIFF_KIND_UNCOMMITTED, NULL);
	/* Newer gits leave the file out, older ones list it without lines. */
	file = ai_diff_find_file(spaces, "dir/two.txt");
	if (file != NULL)
	{
		g_assert_cmpuint(ai_diff_file_get_additions(file), ==, 0);
		g_assert_true(ai_diff_file_load(file, NULL, NULL));
		g_assert_cmpuint(ai_diff_file_get_n_lines(file), ==, 0);
	}
	g_assert_nonnull(ai_diff_find_file(spaces, "one.txt"));
}

static void
test_turns(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(f->repo, "s");
	g_autoptr(AiDiffSource) source = ai_diff_source_new(f->repo, "s");
	g_autoptr(AiDiff) none = NULL;
	g_autoptr(AiDiff) one = NULL;
	g_autoptr(AiDiff) latest = NULL;
	g_autoptr(AiDiff) across = NULL;
	g_autoptr(AiCheckpoint) a = NULL;
	g_autoptr(AiCheckpoint) b = NULL;
	g_autoptr(AiCheckpoint) c = NULL;
	g_autoptr(AiCheckpoint) d = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *one_text = NULL;
	g_autofree gchar *latest_text = NULL;
	g_autofree gchar *across_text = NULL;

	(void)data;
	vcs_seed(f->repo);
	none = ai_diff_source_load(source, AI_DIFF_KIND_LATEST_TURN, NULL, NULL, &error);
	g_assert_null(none);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	a = ai_checkpoint_store_capture(store, AI_CHECKPOINT_BEFORE_TURN, 1, NULL, NULL, NULL);
	vcs_write(f->repo, "one.txt", "first\nsecond\nthird\nfourth\n");
	b = ai_checkpoint_store_capture(store, AI_CHECKPOINT_AFTER_TURN, 1, NULL, NULL, NULL);
	/* The person types between the turns: that is no turn's change. */
	vcs_write(f->repo, "mine.txt", "typed\n");
	c = ai_checkpoint_store_capture(store, AI_CHECKPOINT_BEFORE_TURN, 2, NULL, NULL, NULL);
	vcs_write(f->repo, "two.txt", "x\n");
	one = load(source, AI_DIFF_KIND_TURN, "1");
	one_text = files_of(one);
	g_assert_cmpstr(one_text, ==, "M one.txt +1-0\n");
	latest = load(source, AI_DIFF_KIND_LATEST_TURN, NULL);
	latest_text = files_of(latest);
	g_assert_cmpstr(ai_diff_get_title(latest), ==, "Turn 2, so far");
	g_assert_cmpstr(latest_text, ==, "A two.txt +1-0\n");
	d = ai_checkpoint_store_capture(store, AI_CHECKPOINT_AFTER_TURN, 2, NULL, NULL, NULL);
	across = ai_diff_source_between(source, ai_checkpoint_get_tree(a), ai_checkpoint_get_tree(d), "Both", NULL, NULL);
	across_text = files_of(across);
	g_assert_cmpstr(across_text, ==, "A mine.txt +1-0\nM one.txt +1-0\nA two.txt +1-0\n");
}

static void
test_branch_and_commits(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiDiffSource) source = ai_diff_source_new(f->repo, NULL);
	g_autoptr(AiDiff) branch = NULL;
	g_autoptr(AiDiff) commit = NULL;
	g_autoptr(AiDiff) root = NULL;
	g_autoptr(AiDiff) bad = NULL;
	g_autoptr(GError) error = NULL;
	g_autolist(AiDiffCommit) commits = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *branch_text = NULL;
	g_autofree gchar *commit_text = NULL;
	g_autofree gchar *root_text = NULL;

	(void)data;
	g_assert_null(ai_diff_source_list_commits(source, 0, NULL, &error));
	g_assert_no_error(error);
	vcs_seed(f->repo);
	vcs_git(f->repo, "checkout", "-qb", "topic");
	vcs_write(f->repo, "topic.txt", "t\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "topic work");
	vcs_git(f->repo, "checkout", "-q", "main");
	vcs_write(f->repo, "main.txt", "m\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "meanwhile");
	vcs_git(f->repo, "checkout", "-q", "topic");
	vcs_write(f->repo, "loose.txt", "l\n");

	base = ai_diff_source_dup_default_base(source, NULL, &error);
	g_assert_cmpstr(base, ==, "main");
	branch = load(source, AI_DIFF_KIND_BRANCH, NULL);
	branch_text = files_of(branch);
	g_assert_cmpstr(branch_text, ==, "A loose.txt +1-0\nA topic.txt +1-0\n");
	commits = ai_diff_source_list_commits(source, 100, NULL, &error);
	g_assert_cmpuint(g_list_length(commits), ==, 2);
	g_assert_cmpstr(ai_diff_commit_get_subject(commits->data), ==, "topic work");
	commit = load(source, AI_DIFF_KIND_COMMIT, ai_diff_commit_get_id(commits->data));
	commit_text = files_of(commit);
	g_assert_cmpstr(commit_text, ==, "A topic.txt +1-0\n");
	root = load(source, AI_DIFF_KIND_COMMIT, ai_diff_commit_get_id(commits->next->data));
	root_text = files_of(root);
	g_assert_cmpstr(root_text, ==, "A .gitignore +2-0\nA dir/two.txt +2-0\nA one.txt +3-0\n");
	bad = ai_diff_source_load(source, AI_DIFF_KIND_COMMIT, "--output=/tmp/x", NULL, &error);
	g_assert_null(bad);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

static void
test_large(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiDiffSource) source = ai_diff_source_new(f->repo, NULL);
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(GString) big = g_string_new(NULL);
	guint i;

	(void)data;
	vcs_seed(f->repo);
	for (i = 0; i < 30000; i++)
		g_string_append_printf(big, "line %u\n", i);
	vcs_write(f->repo, "big.txt", big->str);
	diff = load(source, AI_DIFF_KIND_UNCOMMITTED, NULL);
	g_assert_cmpuint(ai_diff_get_additions(diff), ==, 30000);
	g_assert_true(ai_diff_file_load(ai_diff_get_file(diff, 0), NULL, NULL));
	g_assert_cmpuint(ai_diff_file_get_n_lines(ai_diff_get_file(diff, 0)), ==, 20000);
	g_assert_nonnull(ai_diff_file_get_note(ai_diff_get_file(diff, 0)));
	g_clear_object(&diff);
	g_object_set(source, "max-file-size", (gint64)1000, NULL);
	diff = load(source, AI_DIFF_KIND_UNCOMMITTED, NULL);
	g_assert_true(ai_diff_file_load(ai_diff_get_file(diff, 0), NULL, NULL));
	g_assert_cmpuint(ai_diff_file_get_n_lines(ai_diff_get_file(diff, 0)), ==, 0);
	g_assert_cmpstr(ai_diff_file_get_note(ai_diff_get_file(diff, 0)), ==, "Too large to show");
}

static void
test_async(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiDiffSource) source = ai_diff_source_new(f->repo, NULL);
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	VcsWait wait = { 0 };
	AiDiffFile *file;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "one.txt", "x\n");
	vcs_write(f->repo, "two.txt", "x\n");
	vcs_git(f->repo, "config", "filter.slow.clean", "sleep 0.3; cat");
	vcs_write(f->repo, ".gitattributes", "two.txt filter=slow\n");
	ai_diff_source_load_async(source, AI_DIFF_KIND_UNCOMMITTED, NULL, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_cmpuint(wait.beats, >, 20);
	diff = ai_diff_source_load_finish(source, result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	file = ai_diff_find_file(diff, "one.txt");
	ai_diff_file_load_async(file, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_false(ai_diff_file_get_is_loaded(file));
	g_assert_true(ai_diff_file_load_finish(file, result, &error));
	g_assert_true(ai_diff_file_get_is_loaded(file));
	g_clear_object(&result);
	ai_diff_load_all_async(diff, 0, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_true(ai_diff_load_all_finish(diff, result, &error));
	g_assert_true(ai_diff_file_get_is_loaded(ai_diff_find_file(diff, "two.txt")));
}

static void
test_render_unified(void)
{
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("f.c", "a\n\tx = 1;\n", "a\n\tx = 2;\n", 3, FALSE);
	g_autoptr(AiDiffRendering) drawn = ai_diff_render(diff, AI_DIFF_LAYOUT_UNIFIED, 0);
	AiRenderedText *text = ai_diff_rendering_get_text(drawn);
	AiDiffRowKind kind;
	AiDiffLineKind line_kind;
	guint start, length, file, i, end = 0;
	gint old_line, new_line;

	g_assert_cmpstr(ai_rendered_text_get_text(text), ==,
		"Modified f.c  +1-1\n@@ -1,2 +1,2 @@\n1 1   a\n2   -     x = 1;\n  2 +     x = 2;\n");
	g_assert_cmpuint(ai_diff_rendering_get_n_rows(drawn), ==, 5);
	g_assert_true(ai_diff_rendering_get_row(drawn, 3, &kind, &start, &length, &file, &old_line, &new_line));
	g_assert_cmpint(kind, ==, AI_DIFF_ROW_LINE);
	g_assert_cmpint(old_line, ==, 1);
	g_assert_cmpint(new_line, ==, -1);
	g_assert_cmpint(ai_rendered_text_get_tag_at(text, start + 4), ==, AI_STYLE_REMOVED);
	g_assert_cmpint(ai_diff_rendering_get_row_at(drawn, start + length), ==, 3);
	g_assert_cmpint(ai_diff_rendering_find_row(drawn, 0, AI_DIFF_ROW_LINE, 2), ==, 4);
	/* The tab is four columns, so the emphasis moved with the text. */
	g_assert_cmpuint(ai_diff_rendering_get_n_emphasis(drawn), ==, 2);
	g_assert_true(ai_diff_rendering_get_emphasis(drawn, 1, &start, &length, &line_kind));
	g_assert_cmpint(line_kind, ==, AI_DIFF_LINE_ADDED);
	g_assert_cmpuint(length, ==, 1);
	g_assert_cmpint(ai_rendered_text_get_text(text)[start], ==, '2');
	/* A frontend with nothing but tags sees them too. */
	g_assert_cmpint(ai_rendered_text_get_tag_at(text, start), ==, AI_STYLE_ADDED_WORD);
	g_assert_cmpint(ai_rendered_text_get_tag_at(text, start - 1), ==, AI_STYLE_ADDED);
	g_assert_cmpint(ai_rendered_text_get_tag_at(text, start + 1), ==, AI_STYLE_ADDED);
	g_assert_true(ai_diff_rendering_get_emphasis(drawn, 0, &start, &length, NULL));
	g_assert_cmpint(ai_rendered_text_get_tag_at(text, start), ==, AI_STYLE_REMOVED_WORD);
	/* Spans are sorted, whole characters, and never overlap. */
	for (i = 0; i < ai_rendered_text_get_n_spans(text); i++)
	{
		ai_rendered_text_get_span(text, i, &start, &length, NULL);
		g_assert_cmpuint(start, >=, end);
		g_assert_cmpuint(length, >, 0);
		end = start + length;
	}
}

static void
test_render_split(void)
{
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("f", "same\nold\n", "same\nnew line that is long\nmore\n", 3, FALSE);
	g_autoptr(AiDiffRendering) drawn = ai_diff_render(diff, AI_DIFF_LAYOUT_SPLIT, 34);
	g_auto(GStrv) rows = g_strsplit(ai_rendered_text_get_text(ai_diff_rendering_get_text(drawn)), "\n", -1);
	guint i;

	/* (34 - 2 * 4 - 2) / 2 is 12 columns a side. */
	g_assert_cmpstr(rows[2], ==, "1   same        \xe2\x94\x82 1   same");
	g_assert_cmpstr(rows[3], ==, "2 - old         \xe2\x94\x82 2 + new line tha");
	g_assert_cmpstr(rows[4], ==, "                \xe2\x94\x82   + t is long");
	g_assert_cmpstr(rows[5], ==, "                \xe2\x94\x82 3 + more");
	for (i = 2; rows[i] != NULL; i++)
		g_assert_cmpuint(ai_style_text_width(rows[i]), <=, 34);
}

/* A file cannot move the cursor, hide text or reorder it. */
static void
test_render_hostile(void)
{
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("a\x1b[2J", "x\n", "\x1b]0;owned\x07\xe2\x80\xae" "evil\r\n", 3, FALSE);
	g_autoptr(AiDiffRendering) drawn = ai_diff_render(diff, AI_DIFF_LAYOUT_UNIFIED, 0);
	const gchar *text = ai_rendered_text_get_text(ai_diff_rendering_get_text(drawn));
	const gchar *p;

	for (p = text; *p != '\0'; p++)
		g_assert_true(*p == '\n' || (guchar)*p >= 32);
	g_assert_null(strstr(text, "\xe2\x80\xae"));
	/* A carriage return is drawn on a changed line: it may be the change. */
	g_assert_nonnull(strstr(text, "evil\xe2\x90\x8d"));
}

#define ADD(path, func) g_test_add("/vcs/diff/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/vcs/diff/texts", test_texts);
	g_test_add_func("/vcs/diff/random", test_random);
	g_test_add_func("/vcs/diff/rewritten", test_rewritten);
	g_test_add_func("/vcs/diff/words", test_words);
	g_test_add_func("/vcs/diff/patch", test_patch);
	g_test_add_func("/vcs/diff/patch-malformed", test_patch_malformed);
	g_test_add_func("/vcs/diff/render-unified", test_render_unified);
	g_test_add_func("/vcs/diff/render-split", test_render_split);
	g_test_add_func("/vcs/diff/render-hostile", test_render_hostile);
	ADD("uncommitted", test_uncommitted);
	ADD("turns", test_turns);
	ADD("branch-and-commits", test_branch_and_commits);
	ADD("large", test_large);
	ADD("async", test_async);
	return g_test_run();
}
