/*
 * test-tui-core-parts.c - ai-tui's parts that need no terminal
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Rows, the draft, the card that asks, the session list and the
 * minibuffer's layout, each called and read back as text.
 */

#include "ai-tui-core-ask.h"
#include "ai-tui-core-composer.h"
#include "ai-tui-core-list.h"
#include "ai-tui-core-mini.h"
#include "ai-tui-core-rows.h"
#include "ai-tui-core-text.h"
#include "core/ai-interaction-private.h"

#include <locale.h>
#include <string.h>

#define MS(n) ((gint64)(n) * G_TIME_SPAN_MILLISECOND)

static gboolean
contains(AiRenderedText *text, const gchar *needle)
{
	gboolean found = strstr(ai_rendered_text_get_text(text), needle) != NULL;

	if (!found)
		g_test_message("no \"%s\" in:\n%s", needle, ai_rendered_text_get_text(text));
	return found;
}

/* ---- rows ---- */

static void
test_rows(void)
{
	g_autoptr(AiTranscript) transcript = ai_transcript_new();
	g_autoptr(AiTuiRows) rows = ai_tui_rows_new(transcript);
	g_autoptr(AiViewBlock) turn = ai_view_turn_block_new("find the bug");
	g_autoptr(AiViewBlock) answer = ai_view_text_block_new();
	g_autoptr(AiViewBlock) status = ai_view_status_block_new(AI_VIEW_STATUS_INFO, "note");
	guint first, last, i, start, len;
	gboolean found = FALSE;

	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(answer), "It is here.\n\nAnd Here too.");
	ai_transcript_append(transcript, turn);
	ai_transcript_append(transcript, answer);
	ai_tui_rows_update(rows, 40, 0);
	g_assert_cmpint(ai_tui_rows_get(rows, 0)->kind, ==, AI_TUI_ROW_HEADING);
	g_assert_cmpstr(ai_tui_rows_get(rows, 0)->text, ==, "YOU");
	g_assert_cmpuint(strlen(ai_tui_rows_get(rows, 0)->right), >, 0);
	g_assert_true(ai_tui_rows_find_block(rows, 1, &first, &last));
	g_assert_cmpstr(ai_tui_rows_get(rows, first)->text, ==, "ASSISTANT");
	g_assert_cmpuint(last, ==, ai_tui_rows_get_n(rows) - 1);

	/* A small search ignores case, one with a capital does not. */
	for (i = first; i <= last; i++)
		found |= ai_tui_row_find(ai_tui_rows_get(rows, i), "here", 0, &start, &len);
	g_assert_true(found);
	g_assert_false(ai_tui_row_find(ai_tui_rows_get(rows, first + 1), "Here", 0, &start, &len));

	/* A new block lays out only itself; a changed one itself and after. */
	ai_transcript_append(transcript, status);
	ai_tui_rows_invalidate(rows, 2);
	g_assert_cmpuint(ai_tui_rows_get_n(rows), ==, last + 1);
	ai_tui_rows_update(rows, 40, 0);
	g_assert_cmpuint(ai_tui_rows_get_n(rows), >, last + 1);
	g_assert_false(ai_tui_rows_find_block(rows, 3, &first, &last));

	/* Rows of blocks that are gone are gone. */
	ai_transcript_clear(transcript);
	ai_tui_rows_invalidate(rows, 0);
	g_assert_cmpuint(ai_tui_rows_get_n(rows), ==, 0);
	ai_tui_rows_update(rows, 40, 0);
	g_assert_cmpuint(ai_tui_rows_get_n(rows), ==, 0);
}

/* ---- the draft ---- */

static void
press(AiTuiComposer *c, const gchar *keys)
{
	g_auto(GStrv) each = g_strsplit(keys, " ", -1);
	guint i;

	for (i = 0; each[i] != NULL; i++)
		g_assert_true(ai_tui_composer_key(c, each[i]));
}

static void
test_composer(void)
{
	AiTuiComposer c;
	guint line, column;

	ai_tui_composer_init(&c);
	ai_tui_composer_insert(&c, "one two");
	press(&c, "C-w");
	g_assert_cmpstr(c.text->str, ==, "one ");
	press(&c, "C-y C-a");
	g_assert_cmpstr(c.text->str, ==, "one two");
	g_assert_cmpuint(c.cursor, ==, 0);
	press(&c, "M-f C-k");
	g_assert_cmpstr(c.text->str, ==, "one");
	g_assert_cmpstr(c.killed, ==, " two");

	/* Whole characters, always. */
	ai_tui_composer_set(&c, "a中b");
	press(&c, "Left DEL");
	g_assert_cmpstr(c.text->str, ==, "ab");
	press(&c, "Delete");
	g_assert_cmpstr(c.text->str, ==, "a");

	/* Up goes through the lines first and then through the history. */
	ai_tui_composer_remember(&c, "earlier");
	ai_tui_composer_remember(&c, "earlier");
	g_assert_cmpuint(c.history->len, ==, 1);
	ai_tui_composer_set(&c, "first\nsecond");
	press(&c, "Up");
	g_assert_cmpuint(c.cursor, ==, 5);
	press(&c, "Up");
	g_assert_cmpstr(c.text->str, ==, "earlier");
	press(&c, "Down");
	g_assert_cmpstr(c.text->str, ==, "first\nsecond");

	/* Home and End are the line's. */
	press(&c, "C-a");
	g_assert_cmpuint(c.cursor, ==, 6);

	/* A wrapped draft, wide characters, and the cursor in it. */
	ai_tui_composer_set(&c, "ab中中cd");
	{
		g_autoptr(AiRenderedText) out = ai_tui_composer_layout(&c, 5, &line, &column);

		g_assert_cmpstr(ai_rendered_text_get_text(out), ==, "ab中\n中cd");
		g_assert_cmpuint(line, ==, 1);
		g_assert_cmpuint(column, ==, 4);
	}
	ai_tui_composer_set(&c, "abcde");
	{
		g_autoptr(AiRenderedText) out = ai_tui_composer_layout(&c, 5, &line, &column);

		g_assert_cmpuint(line, ==, 1);
		g_assert_cmpuint(column, ==, 0);
	}
	ai_tui_composer_set(&c, "/model see @file.c");
	{
		g_autoptr(AiRenderedText) out = ai_tui_composer_layout(&c, 40, &line, &column);

		g_assert_cmpint(ai_rendered_text_get_tag_at(out, 1), ==, AI_STYLE_COMMAND);
		g_assert_cmpint(ai_rendered_text_get_tag_at(out, 12), ==, AI_STYLE_MENTION);
	}
	g_assert_false(ai_tui_composer_key(&c, "a"));
	ai_tui_composer_clear(&c);
}

/* ---- the card ---- */

static AiInteraction *
permission(const gchar *command)
{
	AiInteraction *i = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);

	ai_interaction_set_text_internal(i, AI_INTERACTION_TEXT_TITLE, "Run a command?");
	ai_interaction_set_text_internal(i, AI_INTERACTION_TEXT_COMMAND, command);
	ai_interaction_set_text_internal(i, AI_INTERACTION_TEXT_CWD, "/srv/work");
	ai_interaction_set_text_internal(i, AI_INTERACTION_TEXT_DIFF, "@@ -1 +1 @@\n-old\n+new\n");
	ai_interaction_add_option_internal(i, AI_INTERACTION_CHOICE_ALLOW_ONCE, "Allow once", NULL);
	ai_interaction_add_option_internal(i, AI_INTERACTION_CHOICE_ALLOW_ALWAYS, "Allow always", NULL);
	ai_interaction_add_option_internal(i, AI_INTERACTION_CHOICE_DENY, "Deny", NULL);
	ai_interaction_add_option_internal(i, AI_INTERACTION_CHOICE_DENY_FEEDBACK, "Deny and say why", NULL);
	return i;
}

static void
test_ask_permission(void)
{
	g_autoptr(AiInteraction) interaction = permission("rm -rf build\033[2J && make");
	g_autoptr(AiTuiAsk) ask = ai_tui_ask_new(interaction, "the other session");
	g_autoptr(AiRenderedText) text = NULL;
	g_autofree gchar *hints = ai_tui_ask_dup_hints(ask);
	guint line = 0;

	text = ai_tui_ask_render(ask, 60, &line);
	g_assert_true(contains(text, "$ rm -rf build<U+001B>[2J && make"));
	g_assert_null(strchr(ai_rendered_text_get_text(text), '\033'));
	g_assert_true(contains(text, "in /srv/work"));
	g_assert_true(contains(text, "+new"));
	g_assert_true(contains(text, "the other session"));
	g_assert_nonnull(strstr(hints, "y Allow once"));
	g_assert_null(strstr(hints, "  s Allow"));

	/* Not before it is seen, nor right after. */
	g_assert_cmpint(ai_tui_ask_key(ask, "y", MS(1000)), ==, AI_TUI_ASK_EARLY);
	ai_tui_ask_seen(ask, MS(1000));
	g_assert_cmpint(ai_tui_ask_key(ask, "y", MS(1100)), ==, AI_TUI_ASK_EARLY);
	/* A key held down never gets through: each one starts the wait again. */
	g_assert_cmpint(ai_tui_ask_key(ask, "y", MS(1400)), ==, AI_TUI_ASK_EARLY);
	g_assert_cmpint(ai_tui_ask_key(ask, "y", MS(1700)), ==, AI_TUI_ASK_EARLY);
	g_assert_cmpint(ai_interaction_get_state(interaction), ==, AI_INTERACTION_PENDING);
	/* Enter, Space and what is not on offer are no answer. */
	g_assert_cmpint(ai_tui_ask_key(ask, "RET", MS(3000)), ==, AI_TUI_ASK_PASS);
	g_assert_cmpint(ai_tui_ask_key(ask, "SPC", MS(3000)), ==, AI_TUI_ASK_PASS);
	g_assert_cmpint(ai_tui_ask_key(ask, "s", MS(4000)), ==, AI_TUI_ASK_TAKEN);
	g_assert_nonnull(ai_tui_ask_get_problem(ask));
	g_assert_cmpint(ai_interaction_get_state(interaction), ==, AI_INTERACTION_PENDING);
	g_assert_cmpint(ai_tui_ask_key(ask, "y", MS(5000)), ==, AI_TUI_ASK_DONE);
	g_assert_cmpint(ai_interaction_get_choice(interaction), ==, AI_INTERACTION_CHOICE_ALLOW_ONCE);
}

static void
test_ask_words(void)
{
	g_autoptr(AiInteraction) interaction = permission("make install");
	g_autoptr(AiTuiAsk) ask = ai_tui_ask_new(interaction, NULL);

	ai_tui_ask_seen(ask, MS(1));
	g_assert_cmpint(ai_tui_ask_key(ask, "r", MS(1000)), ==, AI_TUI_ASK_PROMPT);
	/* Giving up on the words is no answer. */
	g_assert_cmpint(ai_tui_ask_give_text(ask, NULL), ==, AI_TUI_ASK_TAKEN);
	g_assert_cmpint(ai_interaction_get_state(interaction), ==, AI_INTERACTION_PENDING);
	g_assert_cmpint(ai_tui_ask_key(ask, "r", MS(2000)), ==, AI_TUI_ASK_PROMPT);
	g_assert_cmpint(ai_tui_ask_give_text(ask, "use PREFIX"), ==, AI_TUI_ASK_DONE);
	g_assert_cmpstr(ai_interaction_get_feedback(interaction), ==, "use PREFIX");
}

static void
test_ask_questions(void)
{
	g_autoptr(AiInteraction) interaction = ai_interaction_new_internal(AI_INTERACTION_QUESTION);
	g_autoptr(AiTuiAsk) ask = NULL;
	guint one, two, line = 0;
	gboolean secret = TRUE;

	one = ai_interaction_add_question_internal(interaction, "a", "Store", "Which database?", FALSE, TRUE, FALSE);
	ai_interaction_add_question_choice_internal(interaction, one, "sqlite", "one file");
	ai_interaction_add_question_choice_internal(interaction, one, "postgres", NULL);
	two = ai_interaction_add_question_internal(interaction, "b", NULL, "Which tests?", TRUE, FALSE, FALSE);
	ai_interaction_add_question_choice_internal(interaction, two, "unit", NULL);
	ai_interaction_add_question_choice_internal(interaction, two, "end to end", NULL);
	ask = ai_tui_ask_new(interaction, NULL);
	ai_tui_ask_seen(ask, MS(1));
	{
		g_autoptr(AiRenderedText) text = ai_tui_ask_render(ask, 60, &line);

		g_assert_true(contains(text, "1 of 2"));
		g_assert_true(contains(text, "3 Something else"));
	}
	/* Enter on nothing chosen does nothing. */
	g_assert_cmpint(ai_tui_ask_key(ask, "RET", MS(1000)), ==, AI_TUI_ASK_TAKEN);
	g_assert_cmpint(ai_tui_ask_key(ask, "3", MS(2000)), ==, AI_TUI_ASK_PROMPT);
	g_assert_nonnull(ai_tui_ask_get_prompt(ask, &secret));
	g_assert_false(secret);
	g_assert_cmpint(ai_tui_ask_give_text(ask, "duckdb"), ==, AI_TUI_ASK_TAKEN);
	g_assert_cmpint(ai_tui_ask_key(ask, "1", MS(3000)), ==, AI_TUI_ASK_TAKEN);
	g_assert_cmpint(ai_tui_ask_key(ask, "j", MS(3050)), ==, AI_TUI_ASK_TAKEN);
	g_assert_cmpint(ai_tui_ask_key(ask, "SPC", MS(4000)), ==, AI_TUI_ASK_TAKEN);
	g_assert_cmpint(ai_tui_ask_key(ask, "RET", MS(5000)), ==, AI_TUI_ASK_DONE);
	g_assert_cmpint(ai_interaction_get_state(interaction), ==, AI_INTERACTION_ANSWERED);
	g_assert_cmpstr(ai_interaction_answer_internal(interaction, one)[0], ==, "duckdb");
	g_assert_cmpstr(ai_interaction_answer_internal(interaction, two)[0], ==, "unit");
	g_assert_cmpstr(ai_interaction_answer_internal(interaction, two)[1], ==, "end to end");
}

static void
test_ask_form(void)
{
	g_autoptr(AiInteraction) interaction = ai_interaction_new_internal(AI_INTERACTION_ELICITATION);
	g_autoptr(JsonNode) schema = json_from_string(
		"{\"type\":\"object\",\"required\":[\"name\",\"port\"],\"properties\":{"
		"\"name\":{\"type\":\"string\",\"title\":\"Name\"},"
		"\"port\":{\"type\":\"integer\",\"default\":8080},"
		"\"tls\":{\"type\":\"boolean\"},"
		"\"level\":{\"type\":\"string\",\"enum\":[\"low\",\"high\"]}}}", NULL);
	g_autoptr(AiTuiAsk) ask = NULL;
	gint64 now = MS(1000);
	guint line = 0;

	ai_interaction_set_schema_internal(interaction, schema);
	ask = ai_tui_ask_new(interaction, NULL);
	ai_tui_ask_seen(ask, MS(1));
	/* To "Send" and Enter: a required field is missing. */
	g_assert_cmpint(ai_tui_ask_key(ask, "k", now), ==, AI_TUI_ASK_TAKEN);
	g_assert_cmpint(ai_tui_ask_key(ask, "RET", now += MS(500)), ==, AI_TUI_ASK_TAKEN);
	g_assert_nonnull(ai_tui_ask_get_problem(ask));
	while (ai_tui_ask_key(ask, "k", now) == AI_TUI_ASK_TAKEN && line++ < 6)
		;
	g_assert_cmpint(ai_tui_ask_key(ask, "RET", now += MS(500)), ==, AI_TUI_ASK_PROMPT);
	g_assert_cmpstr(ai_tui_ask_get_prompt(ask, NULL), ==, "Name:");
	g_assert_cmpint(ai_tui_ask_give_text(ask, "web"), ==, AI_TUI_ASK_TAKEN);
	ai_tui_ask_key(ask, "j", now);
	ai_tui_ask_key(ask, "j", now);
	g_assert_cmpint(ai_tui_ask_key(ask, "RET", now += MS(500)), ==, AI_TUI_ASK_TAKEN);
	{
		g_autoptr(AiRenderedText) text = ai_tui_ask_render(ask, 60, &line);

		g_assert_true(contains(text, "port*: 8080"));
		g_assert_true(contains(text, "tls: yes"));
	}
	ai_tui_ask_key(ask, "j", now);
	ai_tui_ask_key(ask, "j", now);
	g_assert_cmpint(ai_tui_ask_key(ask, "RET", now += MS(500)), ==, AI_TUI_ASK_DONE);
	{
		g_autofree gchar *json = json_to_string(ai_interaction_form_internal(interaction), FALSE);

		g_assert_cmpstr(json, ==, "{\"name\":\"web\",\"port\":8080,\"tls\":true}");
	}
}

static void
on_own(gchar choice, gpointer data)
{
	*(gchar *)data = choice;
}

static void
test_ask_own(void)
{
	AiRenderedText *body = ai_rendered_text_new();
	gchar chosen = 0;
	g_autoptr(AiTuiAsk) ask = NULL;

	ai_rendered_text_append(body, "npx something", AI_STYLE_CODE);
	ask = ai_tui_ask_new_own("Start a server?", body, "y=Start it|n=Never", on_own, &chosen, NULL);
	ai_tui_ask_seen(ask, MS(1));
	g_assert_cmpint(ai_tui_ask_key(ask, "y", MS(2)), ==, AI_TUI_ASK_EARLY);
	g_assert_cmpint(ai_tui_ask_key(ask, "q", MS(1000)), ==, AI_TUI_ASK_PASS);
	g_assert_cmpint(ai_tui_ask_key(ask, "y", MS(2000)), ==, AI_TUI_ASK_DONE);
	g_assert_cmpint(chosen, ==, 'y');
}

/* ---- the list ---- */

static AiTuiListItem *
add_item(GPtrArray *items, const gchar *id, const gchar *project, const gchar *title, guint order)
{
	AiTuiListItem *item = ai_tui_list_item_new(id);

	item->project = g_strdup(project);
	item->title = g_strdup(title);
	item->order = order;
	g_ptr_array_add(items, item);
	return item;
}

static void
test_list(void)
{
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func((GDestroyNotify)ai_tui_list_item_free);
	g_autoptr(GArray) lines = g_array_new(FALSE, FALSE, sizeof(gint));
	g_autoptr(AiRenderedText) text = NULL;
	g_auto(GStrv) each = NULL;
	guint i;

	add_item(items, "a", "/src/alpha/.git", "A 中文 title that is far too long for it", 2);
	add_item(items, "b", "/src/beta/.git", "B\033[31m", 1)->mark = AI_TUI_MARK_WAITING;
	add_item(items, "c", "/src/alpha/.git", "C", 0)->updated = 1;
	ai_tui_list_sort(items);
	g_assert_cmpstr(((AiTuiListItem *)g_ptr_array_index(items, 0))->id, ==, "c");
	g_assert_cmpstr(((AiTuiListItem *)g_ptr_array_index(items, 1))->id, ==, "a");
	g_assert_cmpstr(((AiTuiListItem *)g_ptr_array_index(items, 2))->id, ==, "b");

	text = ai_tui_list_render(items, "a", 24, G_GINT64_CONSTANT(3600) * G_USEC_PER_SEC, NULL, lines);
	g_assert_true(contains(text, "alpha"));
	g_assert_true(contains(text, "needs you"));
	g_assert_null(strchr(ai_rendered_text_get_text(text), '\033'));
	each = g_strsplit(ai_rendered_text_get_text(text), "\n", -1);
	g_assert_cmpuint(lines->len, ==, g_strv_length(each) - 1);
	for (i = 0; i < lines->len; i++)
		g_assert_cmpuint(ai_style_text_width(each[i]), <=, 24);
	g_assert_cmpint(g_array_index(lines, gint, 0), ==, -1);
	g_assert_cmpint(g_array_index(lines, gint, 1), ==, 0);
}

/* ---- the minibuffer ---- */

static void
on_read(const gchar *value, const AiCandidate *candidate, gpointer data)
{
}

static void
test_mini(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	GList *candidates = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	gint line, column;
	guint i;

	lines = ai_tui_mini_layout(mb, 60, 20, FALSE, &line, &column);
	g_assert_cmpuint(lines->len, ==, 0);
	g_clear_pointer(&lines, g_ptr_array_unref);

	for (i = 0; i < 30; i++)
	{
		g_autofree gchar *label = g_strdup_printf("model-%02u 中", i);

		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_MODEL, label, "200k", label));
	}
	ai_minibuffer_read(mb, "switch-model", "Model:", NULL, candidates, TRUE, on_read, NULL, NULL);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
	ai_minibuffer_handle_key(mb, "0");
	ai_minibuffer_handle_key(mb, "7");
	lines = ai_tui_mini_layout(mb, 60, 20, FALSE, &line, &column);
	g_assert_cmpint(line, ==, (gint)lines->len - 2);
	g_assert_cmpint(column, ==, (gint)strlen(" Model: 07"));
	g_assert_true(contains(((AiTuiMiniLine *)g_ptr_array_index(lines, 0))->text, "model-07"));
	g_assert_true(((AiTuiMiniLine *)g_ptr_array_index(lines, 0))->selected);
	g_clear_pointer(&lines, g_ptr_array_unref);

	/* No more rows than there are, at any size, and never too wide. */
	ai_minibuffer_handle_key(mb, "C-u");
	for (i = 0; i < 14; i++)
	{
		guint j;

		lines = ai_tui_mini_layout(mb, 8 + i * 9, i, FALSE, &line, &column);
		g_assert_cmpuint(lines->len, <=, i);
		for (j = 0; j < lines->len; j++)
			g_assert_cmpuint(ai_style_text_width(ai_rendered_text_get_text(
				((AiTuiMiniLine *)g_ptr_array_index(lines, j))->text)), <=, 8 + i * 9 + 3);
		g_clear_pointer(&lines, g_ptr_array_unref);
	}

	/* A secret is not shown. */
	ai_minibuffer_read(mb, NULL, "Token:", NULL, NULL, FALSE, on_read, NULL, NULL);
	ai_minibuffer_insert(mb, "hunter2");
	lines = ai_tui_mini_layout(mb, 60, 5, TRUE, &line, &column);
	g_assert_true(contains(((AiTuiMiniLine *)g_ptr_array_index(lines, (guint)line))->text, "*******"));
	g_assert_null(strstr(ai_rendered_text_get_text(((AiTuiMiniLine *)g_ptr_array_index(lines, (guint)line))->text), "hunter"));
	ai_minibuffer_cancel(mb);
}

int
main(int argc, char *argv[])
{
	g_setenv("LC_ALL", "C.UTF-8", TRUE);
	setlocale(LC_ALL, "");
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/tui/rows", test_rows);
	g_test_add_func("/tui/composer", test_composer);
	g_test_add_func("/tui/ask/permission", test_ask_permission);
	g_test_add_func("/tui/ask/words", test_ask_words);
	g_test_add_func("/tui/ask/questions", test_ask_questions);
	g_test_add_func("/tui/ask/form", test_ask_form);
	g_test_add_func("/tui/ask/own", test_ask_own);
	g_test_add_func("/tui/list", test_list);
	g_test_add_func("/tui/mini", test_mini);
	return g_test_run();
}
