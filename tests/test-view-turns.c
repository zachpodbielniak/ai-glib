/*
 * test-view-turns.c - Times, turns and quotations
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>

#include <ai-glib.h>

#define AT(seconds) (G_GINT64_CONSTANT(1800000000) * G_USEC_PER_SEC + (gint64)((seconds) * G_USEC_PER_SEC))

static AiViewBlock *
add(AiTranscript *transcript, AiViewBlock *made, gdouble from, gdouble to)
{
	g_autoptr(AiViewBlock) block = made;

	ai_view_block_set_times(block, AT(from), to > 0 ? AT(to) : 0);
	ai_transcript_append(transcript, block);
	return ai_transcript_get_last(transcript);
}

static AiViewBlock *
prose(const gchar *text)
{
	AiViewBlock *block = ai_view_text_block_new();

	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), text);
	ai_view_block_set_complete(block, TRUE);
	return block;
}

static AiViewBlock *
edit(gboolean failed)
{
	AiViewBlock *block = ai_view_tool_block_new();
	g_autoptr(JsonNode) input = json_from_string("{\"path\":\"a.c\",\"old_string\":\"x\",\"new_string\":\"y\\nz\"}", NULL);
	g_autoptr(AiToolUse) use = ai_tool_use_new("t1", "edit_file", input);
	g_autoptr(AiToolResult) result = ai_tool_result_new("t1", "done", failed);

	ai_tool_call_finish(ai_view_tool_block_add_call(AI_VIEW_TOOL_BLOCK(block), use), result);
	return block;
}

/* ================================================================
 * Times
 * ================================================================ */

static void
count_notify(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	(void)object;
	(void)pspec;
	(*(guint *)user_data)++;
}

static void
test_block_times(void)
{
	g_autoptr(AiViewBlock) block = ai_view_text_block_new();
	gint64 now = g_get_real_time();
	gint64 created = 0;
	gint64 finished = -1;
	guint notified = 0;

	g_signal_connect(block, "notify::finished-at", G_CALLBACK(count_notify), &notified);
	g_assert_cmpint(ABS(ai_view_block_get_created_at(block) - now), <, 60 * G_USEC_PER_SEC);
	g_assert_cmpint(ai_view_block_get_finished_at(block), ==, 0);
	ai_view_block_set_complete(block, TRUE);
	g_assert_cmpint(ai_view_block_get_finished_at(block), >=, ai_view_block_get_created_at(block));
	g_assert_cmpuint(notified, ==, 1);
	/* A saved block gets its own times back, through properties too. */
	g_object_set(block, "created-at", AT(1), "finished-at", AT(5), NULL);
	g_object_get(block, "created-at", &created, "finished-at", &finished, NULL);
	g_assert_cmpint(created, ==, AT(1));
	g_assert_cmpint(finished, ==, AT(5));
	g_assert_true(ai_view_block_get_complete(block));
	ai_view_block_set_complete(block, FALSE);
	g_assert_cmpint(ai_view_block_get_finished_at(block), ==, 0);
	ai_view_block_set_times(block, 0, 0);
	g_assert_cmpint(ai_view_block_get_created_at(block), ==, 0);
}

static void
assert_duration(gdouble seconds, const gchar *expected)
{
	g_autofree gchar *text = ai_view_format_duration((gint64)(seconds * G_USEC_PER_SEC));

	g_assert_cmpstr(text, ==, expected);
}

static void
test_format(void)
{
	g_autoptr(GTimeZone) zone = g_time_zone_new_local();
	g_autoptr(GDateTime) noon = g_date_time_new(zone, 2026, 7, 15, 12, 0, 0);
	gint64 now = g_date_time_to_unix(noon) * G_USEC_PER_SEC;
	static const struct
	{
		gint         hours;
		const gchar *text;
	} CASES[] = { { 1, "11:00" }, { 13, "yesterday 23:00" }, { 24 * 10, "12:00" }, { 24 * 300, "2025-09-18 12:00" } };
	g_autofree gchar *unknown = ai_view_format_time(0, now);
	guint i;

	assert_duration(-1, "");
	assert_duration(0.44, "0.4s");
	assert_duration(9.99, "9.9s");
	assert_duration(12.7, "12s");
	assert_duration(245, "4m 05s");
	assert_duration(3725, "1h 02m");
	g_assert_cmpstr(unknown, ==, "");
	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		g_autofree gchar *text = ai_view_format_time(now - CASES[i].hours * G_TIME_SPAN_HOUR, now);

		g_assert_true(g_str_has_suffix(text, CASES[i].text));
	}
}

/* ================================================================
 * Turns
 * ================================================================ */

static void
on_turn_changed(AiTurnIndex *index, guint which, AiTurn *turn, gpointer user_data)
{
	g_assert_true(ai_turn_index_get_turn(index, which) == turn);
	(*(guint *)user_data)++;
}

static void
on_turns(GListModel *model, guint position, guint removed, guint added, gpointer user_data)
{
	guint *log = user_data;

	(void)model;
	log[0]++;
	log[1] = position;
	log[2] = removed;
	log[3] = added;
}

static void
test_index(void)
{
	g_autoptr(AiTranscript) transcript = ai_transcript_new();
	g_autoptr(AiTurnIndex) index = NULL;
	g_autofree gchar *summary = NULL;
	guint changes = 0;
	guint log[4] = { 0, 0, 0, 0 };
	AiTurn *turn;

	add(transcript, ai_view_status_block_new(AI_VIEW_STATUS_INFO, "hello"), 0, 0);
	add(transcript, ai_view_turn_block_new("\n## Fix   the bug\nplease"), 10, 10);
	index = ai_turn_index_new(transcript);
	g_signal_connect(index, "turn-changed", G_CALLBACK(on_turn_changed), &changes);
	g_signal_connect(index, "items-changed", G_CALLBACK(on_turns), log);

	g_assert_cmpuint(ai_turn_index_get_n_turns(index), ==, 1);
	turn = ai_turn_index_get_turn(index, 0);
	g_assert_cmpstr(ai_turn_get_title(turn), ==, "Fix the bug");
	g_assert_cmpuint(ai_turn_get_position(turn), ==, 1);
	g_assert_cmpint(ai_turn_get_started_at(turn), ==, AT(10));
	g_assert_cmpint(ai_turn_get_duration_us(turn), ==, -1);

	add(transcript, prose("Looking."), 11, 12);
	add(transcript, edit(FALSE), 12, 15);
	add(transcript, edit(TRUE), 15, 16);
	add(transcript, prose("Done."), 16, 22);
	g_assert_cmpuint(log[0], ==, 0);
	g_assert_cmpuint(changes, >, 0);
	g_assert_cmpuint(ai_turn_get_n_tools(turn), ==, 2);
	g_assert_cmpuint(ai_turn_get_n_failed(turn), ==, 1);
	g_assert_cmpuint(ai_turn_get_n_blocks(turn), ==, 5);
	g_assert_cmpint(ai_turn_get_duration_us(turn), ==, 12 * G_USEC_PER_SEC);
	summary = ai_turn_dup_summary(turn);
	g_assert_true(g_str_has_prefix(summary, "2 tools, 1 failed"));
	g_assert_true(g_str_has_suffix(summary, "12s"));

	add(transcript, ai_view_turn_block_new("Again"), 30, 30);
	g_assert_cmpuint(log[0], ==, 1);
	g_assert_cmpuint(log[1], ==, 1);
	g_assert_cmpuint(log[3], ==, 1);
	add(transcript, ai_view_status_block_new(AI_VIEW_STATUS_ERROR, "no"), 31, 31);
	g_assert_cmpuint(ai_turn_get_n_errors(ai_turn_index_get_turn(index, 1)), ==, 1);
	g_assert_cmpuint(ai_turn_get_n_errors(turn), ==, 0);

	g_assert_cmpint(ai_turn_index_find(index, 0), ==, -1);
	g_assert_cmpint(ai_turn_index_find(index, 1), ==, 0);
	g_assert_cmpint(ai_turn_index_find(index, 5), ==, 0);
	g_assert_cmpint(ai_turn_index_find(index, 7), ==, 1);
	g_assert_cmpint(ai_turn_index_next(index, 0), ==, 1);
	g_assert_cmpint(ai_turn_index_next(index, 1), ==, 6);
	g_assert_cmpint(ai_turn_index_next(index, 6), ==, -1);
	g_assert_cmpint(ai_turn_index_previous(index, 7), ==, 6);
	g_assert_cmpint(ai_turn_index_previous(index, 6), ==, 1);
	g_assert_cmpint(ai_turn_index_previous(index, 1), ==, -1);
	g_assert_cmpint(ai_turn_index_previous(index, 0), ==, -1);

	ai_transcript_clear(transcript);
	g_assert_cmpuint(ai_turn_index_get_n_turns(index), ==, 0);
	g_assert_cmpuint(log[2], ==, 2);
}

static void
test_index_busy(void)
{
	g_autoptr(AiTranscript) transcript = ai_transcript_new();
	g_autoptr(AiTurnIndex) index = ai_turn_index_new(transcript);
	AiTurn *turn;

	ai_turn_index_set_busy(index, TRUE);
	add(transcript, ai_view_turn_block_new("one"), 0, 0);
	turn = ai_turn_index_get_turn(index, 0);
	g_assert_true(ai_turn_get_running(turn));
	add(transcript, ai_view_turn_block_new("two"), 1, 1);
	g_assert_false(ai_turn_get_running(turn));
	g_assert_true(ai_turn_get_running(ai_turn_index_get_turn(index, 1)));
	ai_turn_index_set_busy(index, FALSE);
	g_assert_false(ai_turn_get_running(ai_turn_index_get_turn(index, 1)));
}

static void
test_index_render(void)
{
	g_autoptr(AiTranscript) transcript = ai_transcript_new();
	g_autoptr(AiTurnIndex) index = ai_turn_index_new(transcript);
	g_autoptr(AiRenderedText) text = NULL;
	guint first = 99;
	guint width;
	guint i;

	for (i = 0; i < 9; i++)
	{
		g_autofree gchar *title = g_strdup_printf("question 質問 number %u", i);

		add(transcript, ai_view_turn_block_new(title), i * 10, i * 10);
		add(transcript, prose("answer"), i * 10 + 1, i * 10 + 4);
	}
	text = ai_turn_index_render(index, 40, 3, 9, &first);
	g_assert_cmpuint(first, ==, 3);
	g_assert_cmpstr(ai_rendered_text_get_text(text), ==,
		"  question 質問 number 3            4.0s\n"
		"▸ question 質問 number 4            4.0s\n"
		"  question 質問 number 5            4.0s");
	g_clear_pointer(&text, ai_rendered_text_unref);
	text = ai_turn_index_render(index, 14, 1, 0, NULL);
	g_assert_cmpstr(ai_rendered_text_get_text(text), ==, "▸ question 質…");
	for (width = 1; width < 60; width++)
	{
		g_auto(GStrv) lines = NULL;

		g_clear_pointer(&text, ai_rendered_text_unref);
		text = ai_turn_index_render(index, width, 0, 4, NULL);
		lines = g_strsplit(ai_rendered_text_get_text(text), "\n", -1);
		g_assert_cmpuint(g_strv_length(lines), ==, 9);
		for (i = 0; i < 9; i++)
			g_assert_cmpuint(ai_style_text_width(lines[i]), <=, width);
	}
}

/* ================================================================
 * Quotations
 * ================================================================ */

static AiQuote *
quote_words(AiViewBlock *block, guint width, const gchar *from, const gchar *to)
{
	g_autoptr(AiRenderedText) rendered = ai_view_block_render(block, width);
	const gchar *text = ai_rendered_text_get_text(rendered);
	const gchar *start = strstr(text, from);
	const gchar *end = strstr(text, to);

	g_assert_nonnull(start);
	g_assert_nonnull(end);
	return ai_quote_new(block, rendered, (guint)(start - text), (guint)(end + strlen(to) - start));
}

static void
test_quote(void)
{
	g_autoptr(AiViewBlock) block = prose("Some **bold words** in a long line.\n\n```c\nint `x`;\nreturn;\n```\n\n- last\n");
	g_autoptr(AiQuote) quote = quote_words(block, 12, "Some", "line.");
	g_autoptr(AiQuote) code = quote_words(block, 0, "int", "return;");
	g_autoptr(AiQuote) both = quote_words(block, 0, "return", "last");
	g_autoptr(AiQuote) turn = NULL;
	g_autoptr(AiViewBlock) asked = ai_view_turn_block_new("* a question");
	g_autofree gchar *text = NULL;

	ai_view_block_set_times(asked, 0, 0);
	/* As it was written, whatever the window did to it. */
	g_assert_cmpstr(ai_quote_get_text(quote), ==, "Some **bold words** in a long line.");
	g_assert_true(ai_quote_get_source_range(quote, NULL, NULL));
	g_assert_cmpuint(ai_quote_get_block_id(quote), ==, ai_view_block_get_id(block));
	text = ai_quote_format(quote, AI_EXPORT_FORMAT_MARKDOWN);
	g_assert_true(g_str_has_prefix(text, "You wrote ("));
	g_assert_true(g_str_has_suffix(text, "):\n\n> Some **bold words** in a long line.\n\n"));

	g_assert_cmpstr(ai_quote_get_text(code), ==, "int `x`;\nreturn;");
	g_free(text);
	text = ai_quote_format(code, AI_EXPORT_FORMAT_MARKDOWN);
	g_assert_true(g_str_has_suffix(text, "\n\n> ```\n> int `x`;\n> return;\n> ```\n\n"));
	/* Half a code block brings the other half. */
	g_assert_cmpstr(ai_quote_get_text(both), ==, "```c\nint `x`;\nreturn;\n```\n\n- last");

	/* A question has a mark in front on the screen, and is broken there. */
	{
		g_autoptr(AiViewBlock) question = ai_view_turn_block_new("Why does it break here,  and\n\tnot there?");
		g_autoptr(AiQuote) all = quote_words(question, 14, ">", "there?");
		g_autoptr(AiQuote) some = quote_words(question, 14, "break", "here,");

		g_assert_cmpstr(ai_quote_get_text(all), ==, "Why does it break here,  and\n\tnot there?");
		g_assert_cmpstr(ai_quote_get_text(some), ==, "break here,");
		g_assert_true(ai_quote_get_source_range(some, NULL, NULL));
	}
	turn = ai_quote_new_from_source(asked, 0, 99);
	g_free(text);
	text = ai_quote_format(turn, AI_EXPORT_FORMAT_ORG);
	g_assert_cmpstr(text, ==, "I wrote:\n\n#+begin_quote\n,* a question\n#+end_quote\n\n");
	g_assert_null(ai_quote_new_from_source(asked, 1, 1));
}

static void
test_quote_tool(void)
{
	g_autoptr(AiViewBlock) block = edit(FALSE);
	g_autoptr(AiQuote) quote = ai_quote_new(block, NULL, 0, G_MAXUINT);
	g_autofree gchar *text = NULL;

	g_assert_nonnull(quote);
	g_assert_cmpint(ai_quote_get_kind(quote), ==, AI_VIEW_BLOCK_TOOL);
	g_assert_false(ai_quote_get_source_range(quote, NULL, NULL));
	text = ai_quote_format(quote, AI_EXPORT_FORMAT_MARKDOWN);
	g_assert_nonnull(strstr(text, "> ```\n"));
	g_assert_null(ai_quote_new_from_source(block, 0, 5));
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-glib/turns/block-times", test_block_times);
	g_test_add_func("/ai-glib/turns/format", test_format);
	g_test_add_func("/ai-glib/turns/index", test_index);
	g_test_add_func("/ai-glib/turns/busy", test_index_busy);
	g_test_add_func("/ai-glib/turns/render", test_index_render);
	g_test_add_func("/ai-glib/quote/prose", test_quote);
	g_test_add_func("/ai-glib/quote/tool", test_quote_tool);
	return g_test_run();
}
