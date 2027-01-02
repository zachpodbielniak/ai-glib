/*
 * test-vcs-review.c - Comments stay with the lines they are about
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "test-vcs-util.h"

#define BEFORE "a\nb\nc\nd\ne\nf\n"

static AiReview *
new_review(VcsFixture *f)
{
	return g_object_new(AI_TYPE_REVIEW, "id", "https://example.invalid/pull/1", "directory", f->state, NULL);
}

static void
test_anchor(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiReview) review = new_review(f);
	g_autoptr(AiDiff) first = ai_diff_new_from_texts("x.c", BEFORE, "a\nb\nNEW\nd\ne\nf\n", 3, FALSE);
	g_autoptr(AiDiff) moved = ai_diff_new_from_texts("x.c", BEFORE, "0\n1\n2\na\nb\nNEW\nd\ne\nf\n", 3, FALSE);
	g_autoptr(AiDiff) twice = ai_diff_new_from_texts("x.c", BEFORE, "NEW\na\nb\nc\nd\nb\nNEW\nd\ne\nf\n", 3, FALSE);
	g_autoptr(AiDiff) gone = ai_diff_new_from_texts("x.c", BEFORE, "a\nb\nOTHER\nd\ne\nf\n", 3, FALSE);
	g_autoptr(AiDiff) elsewhere = ai_diff_new_from_texts("y.c", BEFORE, "a\n", 3, FALSE);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *prompt = NULL;
	AiReviewComment *comment;

	(void)data;
	g_assert_null(ai_review_dup_prompt(review));
	g_assert_null(ai_review_add(review, ai_diff_get_file(first, 0), AI_DIFF_SIDE_NEW, 40, 0, "x", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_null(ai_review_add(review, ai_diff_get_file(first, 0), AI_DIFF_SIDE_NEW, 1, 0, "", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);

	comment = ai_review_add(review, ai_diff_get_file(first, 0), AI_DIFF_SIDE_NEW, 3, 4, "why ```this```?", NULL);
	g_assert_cmpstr(ai_review_comment_get_quoted(comment), ==, "NEW\nd");
	g_assert_cmpuint(ai_review_reanchor(review, moved), ==, 0);
	g_assert_cmpuint(ai_review_comment_get_start(comment), ==, 6);
	g_assert_cmpuint(ai_review_comment_get_end(comment), ==, 7);
	/* Of two places the one with the same surroundings. */
	g_assert_cmpuint(ai_review_reanchor(review, twice), ==, 0);
	g_assert_cmpuint(ai_review_comment_get_start(comment), ==, 7);
	g_assert_cmpuint(ai_review_reanchor(review, gone), ==, 1);
	g_assert_true(ai_review_comment_get_is_outdated(comment));
	g_assert_cmpuint(ai_review_reanchor(review, elsewhere), ==, 1);
	g_assert_cmpuint(ai_review_reanchor(review, first), ==, 0);
	g_assert_cmpuint(ai_review_comment_get_start(comment), ==, 3);

	ai_review_add(review, ai_diff_get_file(first, 0), AI_DIFF_SIDE_OLD, 1, 0, "first line", NULL);
	ai_review_set_summary(review, "Nearly there.");
	prompt = ai_review_dup_prompt(review);
	g_assert_cmpstr(prompt, ==,
		"Address this review.\n\nNearly there.\n"
		"\n1. x.c:1 (before the change)\n```\na\n```\nfirst line\n"
		"\n2. x.c:3-4\n```\nNEW\nd\n```\nwhy ```this```?\n");
}

static void
test_persist(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiReview) review = new_review(f);
	g_autoptr(AiReview) again = new_review(f);
	g_autoptr(AiReview) empty = new_review(f);
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("odd\n\xff.c", BEFORE, "a\nB\n", 3, FALSE);
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	VcsWait wait = { 0 };
	AiReviewComment *comment;
	g_autofree gchar *id = NULL;

	(void)data;
	g_assert_true(ai_review_load(empty, NULL, &error));
	g_assert_no_error(error);
	comment = ai_review_add(review, ai_diff_get_file(diff, 0), AI_DIFF_SIDE_NEW, 2, 0, "say", NULL);
	id = g_strdup(ai_review_comment_get_id(comment));
	g_assert_true(ai_review_edit(review, id, "say more"));
	ai_review_save_async(review, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_true(ai_review_save_finish(review, result, &error));
	g_clear_object(&result);
	ai_review_load_async(again, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_true(ai_review_load_finish(again, result, &error));
	g_assert_cmpuint(ai_review_get_n_comments(again), ==, 1);
	comment = ai_review_get_comment(again, 0);
	g_assert_cmpstr(ai_review_comment_get_path(comment), ==, "odd\n\xff.c");
	g_assert_cmpstr(ai_review_comment_get_body(comment), ==, "say more");
	g_assert_cmpstr(ai_review_comment_get_id(comment), ==, id);
	g_assert_cmpuint(ai_review_reanchor(again, diff), ==, 0);

	/* Sent and cleared: nothing is left behind. */
	ai_review_clear(again);
	g_assert_true(ai_review_save(again, NULL, &error));
	g_assert_true(ai_review_load(review, NULL, &error));
	g_assert_cmpuint(ai_review_get_n_comments(review), ==, 0);
}

static void
count_saved(GObject *source, GAsyncResult *result, gpointer data)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(ai_review_save_finish(AI_REVIEW(source), result, &error));
	g_assert_no_error(error);
	(*(guint *)data)--;
}

/* Comments are saved as they are made. However many saves are under way, the
 * newest is what is kept, and what somebody reads meanwhile. */
static void
test_overtaken(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiReview) review = new_review(f);
	g_autoptr(AiReview) reader = new_review(f);
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("f.c", BEFORE, "a\nB\n", 3, FALSE);
	guint round, i, waiting = 0;

	(void)data;
	for (round = 0; round < 60; round++)
	{
		g_autoptr(GAsyncResult) result = NULL;
		g_autoptr(GError) error = NULL;
		VcsWait wait = { 0 };

		for (i = 0; i < 6; i++)
		{
			g_assert_nonnull(ai_review_add(review, ai_diff_get_file(diff, 0), AI_DIFF_SIDE_NEW, 2, 0, "x", NULL));
			waiting++;
			ai_review_save_async(review, NULL, count_saved, &waiting);
		}
		ai_review_load_async(reader, NULL, vcs_wait_done, &wait);
		result = vcs_wait_run(&wait);
		g_assert_true(ai_review_load_finish(reader, result, &error));
		g_assert_cmpuint(ai_review_get_n_comments(reader), ==, 6);
		while (waiting > 0)
			g_main_context_iteration(NULL, TRUE);
		g_assert_true(ai_review_load(reader, NULL, &error));
		g_assert_cmpuint(ai_review_get_n_comments(reader), ==, 6);

		/* One that was sent does not come back. */
		ai_review_clear(review);
		waiting++;
		ai_review_save_async(review, NULL, count_saved, &waiting);
		g_assert_true(ai_review_load(reader, NULL, &error));
		g_assert_cmpuint(ai_review_get_n_comments(reader), ==, 0);
		while (waiting > 0)
			g_main_context_iteration(NULL, TRUE);
		g_assert_true(ai_review_load(reader, NULL, &error));
		g_assert_cmpuint(ai_review_get_n_comments(reader), ==, 0);
	}
}

static void
test_malformed(VcsFixture *f, gconstpointer data)
{
	static const gchar *const files[] = {
		"", "null", "[]", "{}", "{\"version\":1,\"comments\":7}",
		"{\"version\":1,\"summary\":[],\"comments\":[null,7,{},{\"path\":3},{\"path\":\"%00\",\"body\":\"x\",\"start\":1,\"end\":1},"
		"{\"path\":\"a\",\"body\":\"x\",\"start\":5,\"end\":2},{\"path\":\"ok\",\"body\":\"x\",\"start\":1,\"end\":1}]}",
	};
	g_autoptr(AiReview) review = new_review(f);
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("x", BEFORE, "a\n", 3, FALSE);
	g_autoptr(GDir) dir = NULL;
	g_autofree gchar *name = NULL;
	gsize i;

	(void)data;
	ai_review_add(review, ai_diff_get_file(diff, 0), AI_DIFF_SIDE_NEW, 1, 0, "x", NULL);
	g_assert_true(ai_review_save(review, NULL, NULL));
	dir = g_dir_open(f->state, 0, NULL);
	name = g_strdup(g_dir_read_name(dir));
	for (i = 0; i < G_N_ELEMENTS(files); i++)
	{
		vcs_write(f->state, name, files[i]);
		if (ai_review_load(review, NULL, NULL))
			g_assert_cmpuint(ai_review_get_n_comments(review), ==, i == 5 ? 1 : 0);
	}
}

#define ADD(path, func) g_test_add("/vcs/review/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	ADD("anchor", test_anchor);
	ADD("persist", test_persist);
	ADD("overtaken", test_overtaken);
	ADD("malformed", test_malformed);
	return g_test_run();
}
