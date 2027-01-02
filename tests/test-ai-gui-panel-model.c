/*
 * test-ai-gui-panel-model.c - What the panels work out, without a display
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-panel-model.h"

#include "core/ai-theme.h"
#include "test-vcs-util.h"

/* ---- text -------------------------------------------------------------------- */

static void
test_plain(void)
{
	static const struct { const gchar *in; const gchar *line; const gchar *text; } cases[] = {
		{ "plain", "plain", "plain" },
		{ "two\nlines\tand a tab", "two lines and a tab", "two\nlines\tand a tab" },
		{ "\033[31mred\033[0m", "[31mred [0m", "[31mred[0m" },
		{ "a\xe2\x80\xae" "b", "a\xef\xbf\xbd" "b", "a\xef\xbf\xbd" "b" },
		{ "bad \xff byte", "bad \xef\xbf\xbd byte", "bad \xef\xbf\xbd byte" },
		{ "", "", "" },
		{ NULL, "", "" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *line = ai_gui_plain_line(cases[i].in);
		g_autofree gchar *text = ai_gui_plain_text(cases[i].in);

		g_assert_cmpstr(line, ==, cases[i].line);
		g_assert_cmpstr(text, ==, cases[i].text);
	}
}

static gchar *
in_pieces(const gchar *text, gsize length, gsize piece)
{
	g_autoptr(GByteArray) rest = g_byte_array_new();
	GString *out = g_string_new(NULL);
	gsize at;

	for (at = 0; at < length; at += piece)
	{
		g_autofree gchar *part = ai_gui_output_text(text + at, MIN(piece, length - at), rest);

		g_string_append(out, part);
	}
	return g_string_free(out, FALSE);
}

/* Wherever the pipe cuts it, the words are the same. */
static void
test_output(void)
{
	static const gchar said[] = "\033[1;32mok\033[0m caf\xc3\xa9\n\033]0;title\aafter \033(Bhere\nbad \xff\nend \xe2\x82\xac";
	gsize piece;

	for (piece = 1; piece < sizeof said + 3; piece++)
	{
		g_autofree gchar *text = in_pieces(said, sizeof said - 1, piece);

		g_assert_cmpstr(text, ==, "ok caf\xc3\xa9\nafter here\nbad \xef\xbf\xbd\nend \xe2\x82\xac");
	}
	{
		g_autofree gchar *progress = in_pieces("10%\r50%\r100%\ndone\r\n", 20, 100);

		g_assert_cmpstr(progress, ==, "100%\ndone\n");
	}
	{
		/* One that never ends is not held for ever. */
		g_autoptr(GString) open = g_string_new("\033]");
		g_autofree gchar *text = NULL;

		while (open->len < 10000)
			g_string_append_c(open, 'x');
		text = in_pieces(open->str, open->len, 1000);
		g_assert_cmpuint(strlen(text), >, 1000);
	}
}

/* ---- numbers ------------------------------------------------------------------- */

static void
test_numbers(void)
{
	static const struct { gint64 value; const gchar *count; const gchar *cost; } cases[] = {
		{ -1, "unknown", "unknown" }, { 0, "0", "$0.00" }, { 1, "1", "<$0.01" }, { 9999, "10k", "<$0.01" },
		{ 999950, "1.0M", "$1.00" }, { 1240000, "1.2M", "$1.24" }, { 99400000, "99M", "$99.40" },
		{ G_GINT64_CONSTANT(1234560000), "1.2B", "$1,235" }, { G_GINT64_CONSTANT(2000000000000), "2.0T", "$2,000,000" }
	};
	static const struct { gint64 ms; const gchar *text; } times[] = {
		{ -5, "0s" }, { 999, "0s" }, { 61000, "1m 1s" }, { 120000, "2m" }, { 3600000, "1h" }, { 7500000, "2h 5m" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *count = ai_gui_format_count(cases[i].value);
		g_autofree gchar *cost = ai_gui_format_cost(cases[i].value);

		g_assert_cmpstr(count, ==, cases[i].count);
		g_assert_cmpstr(cost, ==, cases[i].cost);
	}
	for (i = 0; i < G_N_ELEMENTS(times); i++)
	{
		g_autofree gchar *text = ai_gui_format_ms(times[i].ms);

		g_assert_cmpstr(text, ==, times[i].text);
	}
	g_assert_cmpfloat_with_epsilon(ai_gui_axis_step(9.3, 3), 5.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(ai_gui_axis_step(0.031, 3), 0.02, 1e-9);
	g_assert_cmpfloat_with_epsilon(ai_gui_axis_step(0.0, 3), 1.0, 1e-9);
}

/* ---- charts ----------------------------------------------------------------------- */

static void
use(AiUsageLedger *ledger, const gchar *day, const gchar *model, gint64 input)
{
	g_autofree gchar *stamp = g_strdup_printf("%sT12:00:00Z", day);
	g_autoptr(GDateTime) at = g_date_time_new_from_iso8601(stamp, NULL);
	g_autoptr(AiUsageRecord) record = ai_usage_record_new("p", model, g_date_time_to_unix(at) * G_USEC_PER_SEC);

	g_object_set(record, "input", input, "output", (gint64)0, "project", "/src/a/.git", NULL);
	g_assert_true(ai_usage_ledger_add(ledger, record, NULL, NULL));
}

static void
test_chart(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *dir = g_build_filename(f->root, "ledger", NULL);
	g_autoptr(AiUsageLedger) ledger = ai_usage_ledger_new(dir);
	GList *sums;
	AiGuiChartData *chart;
	guint i;

	for (i = 0; i < 8; i++)
	{
		g_autofree gchar *model = g_strdup_printf("m%u", i);

		use(ledger, "2026-12-01", model, 100 * (i + 1));
	}
	use(ledger, "2026-12-04", "m7", 50);
	sums = ai_usage_ledger_summarise(ledger, NULL, AI_USAGE_GROUP_DAY | AI_USAGE_GROUP_MODEL, 0, 0, NULL, NULL);
	chart = ai_gui_chart_data_by_day(sums, AI_USAGE_GROUP_MODEL, "tokens");
	/* The two days without anything have a place. */
	g_assert_cmpuint(chart->labels->len, ==, 4);
	g_assert_cmpstr(g_ptr_array_index(chart->labels, 1), ==, "2026-12-02");
	g_assert_cmpfloat(ai_gui_chart_data_total(chart, 1), ==, 0.0);
	/* Five with a name of their own, and the rest; nothing is lost. */
	g_assert_true(chart->other);
	g_assert_cmpuint(chart->names->len, ==, AI_GUI_CHART_MAX_SERIES);
	g_assert_cmpstr(g_ptr_array_index(chart->names, 0), ==, "m3");
	g_assert_cmpstr(g_ptr_array_index(chart->names, 5), ==, "Other");
	g_assert_cmpfloat(ai_gui_chart_data_get(chart, 5, 0), ==, 600.0);
	g_assert_cmpfloat(ai_gui_chart_data_total(chart, 0), ==, 3600.0);
	g_assert_cmpfloat(ai_gui_chart_data_get(chart, 4, 3), ==, 50.0);
	ai_gui_chart_data_free(chart);

	/* No price is known, so a cost chart has nothing to draw. */
	chart = ai_gui_chart_data_by_label(sums, AI_USAGE_GROUP_MODEL, "cost", 4);
	g_assert_cmpuint(chart->labels->len, ==, 0);
	ai_gui_chart_data_free(chart);
	chart = ai_gui_chart_data_by_label(sums, AI_USAGE_GROUP_MODEL, "tokens", 4);
	g_assert_cmpuint(chart->labels->len, ==, 4);
	g_assert_cmpstr(g_ptr_array_index(chart->labels, 0), ==, "m7");
	g_assert_cmpstr(g_ptr_array_index(chart->labels, 3), ==, "Other");
	ai_gui_chart_data_free(chart);
	g_list_free_full(sums, g_object_unref);
	chart = ai_gui_chart_data_by_day(NULL, AI_USAGE_GROUP_MODEL, "cost");
	g_assert_cmpuint(chart->labels->len, ==, 0);
	ai_gui_chart_data_free(chart);
}

/* A mark that cannot be seen is no mark, in any theme. */
static void
test_colours(void)
{
	guint i, k, other;

	g_assert_cmpfloat_with_epsilon(ai_gui_contrast(0x000000, 0xffffff), 21.0, 0.01);
	for (i = 0; i < ai_theme_count(); i++)
	{
		const AiTheme *theme = ai_theme_get(i);
		guint page = ai_theme_is_native(theme) ? 0xfafafb : theme->background;
		guint text = ai_theme_is_native(theme) ? 0x333338 : theme->text;

		for (k = 0; k < AI_GUI_CHART_MAX_SERIES; k++)
		{
			guint colour = ai_gui_chart_colour(k, FALSE, page, text);

			if (ai_gui_contrast(colour, page) < 1.9)
				g_error("%s: series %u has contrast %.2f", theme->name, k, ai_gui_contrast(colour, page));
			for (other = 0; other < k; other++)
				g_assert_cmphex(colour, !=, ai_gui_chart_colour(other, FALSE, page, text));
		}
		g_assert_cmpfloat(ai_gui_contrast(ai_gui_chart_colour(0, TRUE, page, text), page), >=, 1.9);
	}
}

/* ---- files --------------------------------------------------------------------------- */

static AiGuiFile *
find_file(GPtrArray *files, const gchar *name)
{
	guint i;

	for (i = 0; i < files->len; i++)
		if (strcmp(((AiGuiFile *)g_ptr_array_index(files, i))->name, name) == 0)
			return g_ptr_array_index(files, i);
	return NULL;
}

static void
link_to(const gchar *dir, const gchar *name, const gchar *target)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_unlink(path);
	g_assert_cmpint(symlink(target, path), ==, 0);
}

static void
test_files(VcsFixture *f, gconstpointer data)
{
	g_autoptr(GPtrArray) top = NULL;
	g_autoptr(GPtrArray) sub = NULL;
	g_autoptr(GPtrArray) all = NULL;
	g_autoptr(GHashTable) state = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *inner = g_build_filename(f->repo, "sub", NULL);

	vcs_write(f->repo, "sub/deep/b.txt", "b\n");
	vcs_write(f->repo, "A.txt", "a\n");
	vcs_write(f->repo, "ignored.log", "x\n");
	vcs_write(f->repo, ".gitignore", "*.log\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "files");
	vcs_write(f->repo, "sub/deep/b.txt", "changed\n");
	vcs_write(f->repo, "sub/<b>new</b> $(id)\n.txt", "n\n");
	link_to(f->repo, "out", "/etc");
	link_to(f->repo, "in", "A.txt");

	top = ai_gui_files_list(f->repo, "", NULL, &error);
	g_assert_no_error(error);
	/* Folders first, and git's own is not one of them. */
	g_assert_true(((AiGuiFile *)g_ptr_array_index(top, 0))->directory);
	g_assert_null(find_file(top, ".git"));
	g_assert_true(find_file(top, "out")->outside);
	g_assert_false(find_file(top, "out")->directory);
	g_assert_false(find_file(top, "in")->outside);

	g_assert_null(ai_gui_files_list(f->repo, "out", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	g_assert_null(ai_gui_files_list(f->repo, "..", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);

	state = ai_gui_files_git_state(f->repo, NULL);
	g_assert_cmpstr(g_hash_table_lookup(state, "sub/deep/b.txt"), ==, "M");
	g_assert_cmpstr(g_hash_table_lookup(state, "sub/deep"), ==, ".");
	g_assert_cmpstr(g_hash_table_lookup(state, "sub"), ==, ".");
	g_assert_cmpstr(g_hash_table_lookup(state, "sub/<b>new</b> $(id)\n.txt"), ==, "?");
	g_hash_table_unref(state);
	/* From a folder below the top the names are that folder's. */
	state = ai_gui_files_git_state(inner, NULL);
	g_assert_cmpstr(g_hash_table_lookup(state, "deep/b.txt"), ==, "M");

	all = ai_gui_files_find(f->repo, 100, NULL, &error);
	g_assert_true(g_ptr_array_find_with_equal_func(all, "sub/deep/b.txt", g_str_equal, NULL));
	g_assert_false(g_ptr_array_find_with_equal_func(all, "ignored.log", g_str_equal, NULL));
	sub = ai_gui_files_find(f->root, 2, NULL, &error);
	g_assert_cmpuint(sub->len, <=, 2);
}

static void
test_document(VcsFixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	AiGuiDocument *doc, *linked, *away;
	g_autofree gchar *path = g_build_filename(f->repo, "note.txt", NULL);
	g_autofree gchar *elsewhere = g_build_filename(f->root, "elsewhere.txt", NULL);
	g_autofree gchar *now = NULL;
	struct stat st;

	vcs_write(f->repo, "note.txt", "one\n");
	vcs_write(f->root, "elsewhere.txt", "private\n");
	g_assert_cmpint(g_chmod(path, 0640), ==, 0);
	link_to(f->repo, "link.txt", "note.txt");
	link_to(f->repo, "away.txt", elsewhere);

	doc = ai_gui_document_read(f->repo, "note.txt", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(doc->kind, ==, AI_GUI_DOCUMENT_TEXT);
	g_assert_false(doc->read_only);
	g_assert_true(ai_gui_document_write(doc, "two\n", FALSE, NULL, &error));
	g_assert_no_error(error);
	now = vcs_read(f->repo, "note.txt");
	g_assert_cmpstr(now, ==, "two\n");
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmphex(st.st_mode & 0777, ==, 0640);
	/* And again, from what was just written. */
	g_assert_true(ai_gui_document_write(doc, "three\n", FALSE, NULL, &error));

	/* Somebody else was faster: nothing is lost unless it is asked for. */
	vcs_write(f->repo, "note.txt", "theirs\n");
	g_assert_false(ai_gui_document_write(doc, "mine\n", FALSE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
	g_clear_error(&error);
	g_free(now);
	now = vcs_read(f->repo, "note.txt");
	g_assert_cmpstr(now, ==, "theirs\n");
	g_assert_true(ai_gui_document_write(doc, "mine\n", TRUE, NULL, &error));

	/* A link inside opens what it names, and that is what is written. */
	linked = ai_gui_document_read(f->repo, "link.txt", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(linked->path, ==, "note.txt");
	g_assert_true(ai_gui_document_write(linked, "through\n", FALSE, NULL, &error));
	g_free(now);
	now = vcs_read(f->repo, "note.txt");
	g_assert_cmpstr(now, ==, "through\n");

	/* One that leads out is shown, and never written, forced or not. */
	away = ai_gui_document_read(f->repo, "away.txt", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(away->outside);
	g_assert_true(away->read_only);
	g_assert_false(ai_gui_document_write(away, "gone\n", TRUE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_READ_ONLY);
	g_clear_error(&error);

	/* The file became a link since: what it names is not touched. */
	link_to(f->repo, "note.txt", elsewhere);
	g_assert_false(ai_gui_document_write(linked, "gone\n", FALSE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
	g_clear_error(&error);
	g_assert_true(ai_gui_document_write(linked, "mine\n", TRUE, NULL, &error));
	g_free(now);
	now = vcs_read(f->root, "elsewhere.txt");
	g_assert_cmpstr(now, ==, "private\n");

	g_assert_null(ai_gui_document_read(f->repo, "no-such", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	ai_gui_document_free(doc);
	ai_gui_document_free(linked);
	ai_gui_document_free(away);
}

static void
test_document_kinds(VcsFixture *f, gconstpointer data)
{
	static const struct { const gchar *name; const gchar *bytes; gsize length; AiGuiDocumentKind kind; gboolean crlf; } cases[] = {
		{ "empty", "", 0, AI_GUI_DOCUMENT_TEXT, FALSE },
		{ "dos", "a\r\nb\r\n", 6, AI_GUI_DOCUMENT_TEXT, TRUE },
		{ "zeros", "a\0b", 3, AI_GUI_DOCUMENT_BINARY, FALSE },
		{ "latin", "caf\xe9", 4, AI_GUI_DOCUMENT_BINARY, FALSE },
		{ "page.png", "<html>", 6, AI_GUI_DOCUMENT_TEXT, FALSE },
		{ "image", "\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\0\1\0\0\0\1\10\6\0\0\0", 29, AI_GUI_DOCUMENT_IMAGE, FALSE }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GError) error = NULL;
		AiGuiDocument *doc;

		vcs_write_bytes(f->repo, cases[i].name, cases[i].bytes, (gssize)cases[i].length);
		doc = ai_gui_document_read(f->repo, cases[i].name, NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpint(doc->kind, ==, cases[i].kind);
		g_assert_cmpint(doc->crlf, ==, cases[i].crlf);
		ai_gui_document_free(doc);
	}
}

/* ---- a diff --------------------------------------------------------------------------- */

static GPtrArray *
draw_all(AiDiff *diff, AiDiffLayout layout, guint columns)
{
	GPtrArray *all = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = 0; i < ai_diff_get_n_files(diff); i++)
		g_ptr_array_add(all, ai_diff_render_file(ai_diff_get_file(diff, i), layout, columns));
	return all;
}

static gint
first_of(GArray *rows, AiGuiDiffRowKind kind)
{
	guint i;

	for (i = 0; i < rows->len; i++)
		if (g_array_index(rows, AiGuiDiffRow, i).kind == kind)
			return (gint)i;
	return -1;
}

static void
test_diff_rows(void)
{
	g_autoptr(AiDiff) diff = ai_diff_new_from_patch(
		"diff --git a/a.c b/a.c\n--- a/a.c\n+++ b/a.c\n@@ -1,4 +1,5 @@\n one\n-two\n+TWO\n+Between\n three\n four\n"
		"diff --git a/b.c b/b.c\n--- a/b.c\n+++ b/b.c\n@@ -1 +1 @@\n-x\n+needle\n", -1, NULL);
	g_autoptr(AiReview) review = ai_review_new("r");
	g_autoptr(GHashTable) folded = g_hash_table_new(NULL, NULL);
	g_autoptr(GPtrArray) drawn = draw_all(diff, AI_DIFF_LAYOUT_UNIFIED, 60);
	g_autoptr(GArray) rows = NULL;
	g_autoptr(GError) error = NULL;
	AiDiffFile *file;
	AiDiffSide side;
	guint start, end, i, comments = 0;
	const gchar *reason = NULL;
	gint at;

	rows = ai_gui_diff_rows(diff, drawn, folded, review, 60);
	g_assert_cmpint(g_array_index(rows, AiGuiDiffRow, 0).kind, ==, AI_GUI_DIFF_FILE);
	g_assert_cmpint(g_array_index(rows, AiGuiDiffRow, 1).kind, ==, AI_GUI_DIFF_HUNK);

	/* Rows 2..7: one, -two, +TWO, +Between, three, four. */
	g_assert_true(ai_gui_diff_range(diff, rows, 5, 4, FALSE, &file, &side, &start, &end, &reason));
	g_assert_cmpstr(ai_diff_file_get_path(file), ==, "a.c");
	g_assert_cmpint(side, ==, AI_DIFF_SIDE_NEW);
	g_assert_cmpuint(start, ==, 2);
	g_assert_cmpuint(end, ==, 3);
	/* Only a removed line: the comment is about the old side. */
	g_assert_true(ai_gui_diff_range(diff, rows, 3, 3, FALSE, &file, &side, &start, &end, &reason));
	g_assert_cmpint(side, ==, AI_DIFF_SIDE_OLD);
	g_assert_cmpuint(start, ==, 2);
	g_assert_false(ai_gui_diff_range(diff, rows, 0, 1, FALSE, &file, &side, &start, &end, &reason));
	g_assert_false(ai_gui_diff_range(diff, rows, 2, rows->len - 1, FALSE, &file, &side, &start, &end, &reason));
	g_assert_nonnull(strstr(reason, "one file"));

	/* It wraps, both ways, and ignores case unless a capital is typed. */
	at = ai_gui_diff_search(diff, drawn, rows, "NEEDLE", 0, FALSE);
	g_assert_cmpint(at, ==, -1);
	at = ai_gui_diff_search(diff, drawn, rows, "needle", 0, TRUE);
	g_assert_cmpint(at, ==, (gint)rows->len - 1);
	g_assert_cmpint(ai_gui_diff_search(diff, drawn, rows, "two", at, FALSE), ==, 3);
	g_assert_cmpint(ai_gui_diff_search(diff, drawn, rows, "", 0, FALSE), ==, -1);

	/* A comment stands after the last line it is about. */
	g_assert_nonnull(ai_review_add(review, ai_diff_get_file(diff, 0), AI_DIFF_SIDE_NEW, 2, 3, "why\nnot", &error));
	g_assert_no_error(error);
	g_array_unref(rows);
	rows = ai_gui_diff_rows(diff, drawn, folded, review, 60);
	at = first_of(rows, AI_GUI_DIFF_COMMENT);
	g_assert_cmpint(at, ==, 6);
	for (i = 0; i < rows->len; i++)
		comments += g_array_index(rows, AiGuiDiffRow, i).kind == AI_GUI_DIFF_COMMENT;
	g_assert_cmpuint(comments, ==, 3);

	/* A closed file is its name. */
	g_hash_table_add(folded, GUINT_TO_POINTER(0));
	g_array_unref(rows);
	rows = ai_gui_diff_rows(diff, drawn, folded, review, 60);
	g_assert_cmpint(g_array_index(rows, AiGuiDiffRow, 1).kind, ==, AI_GUI_DIFF_FILE);
	g_assert_cmpuint(g_array_index(rows, AiGuiDiffRow, 1).file, ==, 1);
}

/* Twenty thousand changed lines are ordered quicker than a frame or two. */
static void
test_diff_large(void)
{
	g_autoptr(GString) old_text = g_string_new(NULL);
	g_autoptr(GString) new_text = g_string_new(NULL);
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(GPtrArray) drawn = NULL;
	g_autoptr(GHashTable) folded = g_hash_table_new(NULL, NULL);
	g_autoptr(GArray) rows = NULL;
	gint64 began;
	guint i;

	for (i = 0; i < 10000; i++)
	{
		g_string_append_printf(old_text, "line %u of the old text\n", i);
		g_string_append_printf(new_text, "line %u of the new text\n", i);
	}
	diff = ai_diff_new_from_texts("big.txt", old_text->str, new_text->str, 3, FALSE);
	drawn = draw_all(diff, AI_DIFF_LAYOUT_SPLIT, 160);
	began = g_get_monotonic_time();
	rows = ai_gui_diff_rows(diff, drawn, folded, NULL, 160);
	g_test_message("%u rows in %" G_GINT64_FORMAT " us", rows->len, g_get_monotonic_time() - began);
	g_assert_cmpuint(rows->len, >=, 10000);
	g_assert_cmpint(g_get_monotonic_time() - began, <, 500000);
}

/* ---- context -------------------------------------------------------------------------- */

static void
test_context(void)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(mock));
	g_autoptr(AiMessage) asked = ai_message_new_user("12345678");
	g_autoptr(AiMessage) said = ai_message_new_assistant("1234");
	g_autoptr(AiMessage) result = ai_message_new_tool_result_with_name("t", "bash", "0123456789", FALSE);
	GList *messages = NULL;
	g_autoptr(GArray) parts = NULL;

	messages = g_list_append(messages, asked);
	messages = g_list_append(messages, said);
	messages = g_list_append(messages, result);
	g_assert_true(ai_conversation_set_messages(conversation, messages, NULL));
	g_list_free(messages);
	parts = ai_gui_context_parts(conversation);
	g_assert_cmpuint(parts->len, ==, 3);
	g_assert_cmpstr(g_array_index(parts, AiGuiContextPart, 0).name, ==, "Your messages");
	g_assert_cmpint(g_array_index(parts, AiGuiContextPart, 0).tokens, ==, 2);
	g_assert_cmpstr(g_array_index(parts, AiGuiContextPart, 2).name, ==, "Tool results");
	g_assert_cmpint(g_array_index(parts, AiGuiContextPart, 2).tokens, ==, 3);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/gui/panel-model/plain", test_plain);
	g_test_add_func("/gui/panel-model/output", test_output);
	g_test_add_func("/gui/panel-model/numbers", test_numbers);
	g_test_add("/gui/panel-model/chart", VcsFixture, GINT_TO_POINTER(1), vcs_set_up, test_chart, vcs_tear_down);
	g_test_add_func("/gui/panel-model/colours", test_colours);
	g_test_add("/gui/panel-model/files", VcsFixture, GINT_TO_POINTER(1), vcs_set_up, test_files, vcs_tear_down);
	g_test_add("/gui/panel-model/document", VcsFixture, GINT_TO_POINTER(1), vcs_set_up, test_document, vcs_tear_down);
	g_test_add("/gui/panel-model/document-kinds", VcsFixture, GINT_TO_POINTER(1), vcs_set_up, test_document_kinds, vcs_tear_down);
	g_test_add_func("/gui/panel-model/diff-rows", test_diff_rows);
	g_test_add_func("/gui/panel-model/diff-large", test_diff_large);
	g_test_add_func("/gui/panel-model/context", test_context);
	return g_test_run();
}
