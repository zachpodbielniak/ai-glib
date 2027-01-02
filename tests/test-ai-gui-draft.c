/*
 * test-ai-gui-draft.c - What the message box and the queue of questions decide
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.  No display and no toolkit.
 */

#include "core/ai-interaction-private.h"

#include <string.h>
#include <ai-glib.h>

#include "ai-gui-draft.h"
#include "ai-gui-waiting.h"

/* ---- the one button ---- */

static void
test_decide(void)
{
	AiGuiDraftState s = { 0 };

	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_NOTHING);
	s.has_content = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_SEND);
	s.alternate = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_SEND);
	s.alternate = FALSE;

	s.busy = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_QUEUE);
	s.can_steer = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_QUEUE);
	s.alternate = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_STEER);
	s.while_busy = "steer";
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_QUEUE);
	s.alternate = FALSE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_STEER);

	s.while_busy = "interrupt";
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_INTERRUPT);
	s.alternate = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_QUEUE);
	/* nobody takes words: the other key of "queue" stops it, as in ai-tui */
	s.while_busy = "queue";
	s.can_steer = FALSE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_INTERRUPT);
	s.alternate = FALSE;
	s.can_steer = TRUE;
	s.while_busy = "steer";

	/* a turn takes words: no command, no file */
	s.is_command = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_QUEUE);
	s.is_command = FALSE;
	s.has_files = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_QUEUE);

	/* an empty box stops, or starts a stopped queue again */
	s.has_content = FALSE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_STOP);
	s.busy = FALSE;
	s.queue_paused = TRUE;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_NOTHING);
	s.queued = 2;
	g_assert_cmpint(ai_gui_draft_decide(&s), ==, AI_GUI_DRAFT_RESUME);
}

/* ---- writing ---- */

static void
test_lists(void)
{
	static const struct { const gchar *line; const gchar *next; guint remove; } CASES[] = {
		{ "- one", "- ", 0 },
		{ "  * two", "  * ", 0 },
		{ "\t+ three", "\t+ ", 0 },
		{ "1. a", "2. ", 0 },
		{ "  9) b", "  10) ", 0 },
		{ "- [x] done", "- [ ] ", 0 },
		{ "- [ ] open", "- [ ] ", 0 },
		{ "> quoted", "> ", 0 },
		{ "- ", NULL, 2 },
		{ "  - [ ] ", NULL, 8 },
		{ "3. ", NULL, 3 },
		{ "> ", NULL, 2 },
		{ "plain", NULL, 0 },
		{ "-5 degrees", NULL, 0 },
		{ "1.5 is a number", NULL, 0 },
		{ "99999999999. too many", NULL, 0 },
		{ "", NULL, 0 }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		guint remove = 99;
		g_autofree gchar *next = ai_gui_draft_continue_line(CASES[i].line, &remove);

		g_assert_cmpstr(next, ==, CASES[i].next);
		g_assert_cmpuint(remove, ==, CASES[i].remove);
	}
}

static void
test_fences(void)
{
	const gchar *text = "a\n```c\nint x;\n```\nb";

	g_assert_false(ai_gui_draft_in_fence(text, 0));
	g_assert_true(ai_gui_draft_in_fence(text, 9));
	g_assert_false(ai_gui_draft_in_fence(text, (guint)strlen(text)));
	g_assert_true(ai_gui_draft_in_fence("````\n```\nx", 10));
	g_assert_false(ai_gui_draft_in_fence("", 0));
}

static AiStyleTag
tag_of(const gchar *text, const gchar *word)
{
	g_autoptr(AiRenderedText) shown = ai_gui_draft_highlight(text);

	/* whatever is tagged, the text is the text */
	g_assert_cmpstr(ai_rendered_text_get_text(shown), ==, text);
	return ai_rendered_text_get_tag_at(shown, (guint)(strstr(text, word) - text));
}

static void
test_highlight(void)
{
	g_assert_cmpint(tag_of("/review src", "/review"), ==, AI_STYLE_COMMAND);
	g_assert_cmpint(tag_of("see /review", "/review"), ==, AI_STYLE_DEFAULT);
	g_assert_cmpint(tag_of("look at @src/a.c now", "@src"), ==, AI_STYLE_MENTION);
	g_assert_cmpint(tag_of("look at @src/a.c now", "now"), ==, AI_STYLE_DEFAULT);
	g_assert_cmpint(tag_of("use `make @x` here", "make"), ==, AI_STYLE_CODE);
	g_assert_cmpint(tag_of("```\n@x\n```\nafter @y", "@x"), ==, AI_STYLE_CODE);
	g_assert_cmpint(tag_of("```\n@x\n```\nafter @y", "@y"), ==, AI_STYLE_MENTION);
	g_assert_cmpint(tag_of("\xc3\xa9t\xc3\xa9 @na\xc3\xafve.txt", "@na"), ==, AI_STYLE_MENTION);
	g_assert_cmpint(tag_of("one ` tick", "tick"), ==, AI_STYLE_DEFAULT);
}

static void
test_trigger(void)
{
	g_autofree gchar *query = NULL;
	guint start = 0;

	g_assert_cmpint(ai_gui_draft_trigger("see #12", 7, &start, &query), ==, '#');
	g_assert_cmpuint(start, ==, 4);
	g_assert_cmpstr(query, ==, "12");
	g_clear_pointer(&query, g_free);
	g_assert_cmpint(ai_gui_draft_trigger("@rev", 4, &start, &query), ==, '@');
	g_assert_cmpstr(query, ==, "rev");
	g_assert_cmpint(ai_gui_draft_trigger("# Title", 7, NULL, NULL), ==, 0);
	g_assert_cmpint(ai_gui_draft_trigger("## ", 2, NULL, NULL), ==, 0);
	g_assert_cmpint(ai_gui_draft_trigger("a@b", 3, NULL, NULL), ==, 0);
	g_assert_cmpint(ai_gui_draft_trigger("```\n#inc", 8, NULL, NULL), ==, 0);
	g_assert_cmpint(ai_gui_draft_trigger("", 0, NULL, NULL), ==, 0);
}

static void
test_history(void)
{
	AiGuiHistory *h = ai_gui_history_new();

	g_assert_null(ai_gui_history_step(h, -1, "x"));
	ai_gui_history_add(h, "one");
	ai_gui_history_add(h, "two");
	ai_gui_history_add(h, "one");
	ai_gui_history_add(h, "");
	g_assert_null(ai_gui_history_step(h, 1, "draft"));
	g_assert_cmpstr(ai_gui_history_step(h, -1, "draft"), ==, "one");
	g_assert_cmpstr(ai_gui_history_step(h, -1, "ignored"), ==, "two");
	g_assert_null(ai_gui_history_step(h, -1, NULL));
	g_assert_cmpstr(ai_gui_history_step(h, 1, NULL), ==, "one");
	g_assert_cmpstr(ai_gui_history_step(h, 1, NULL), ==, "draft");
	ai_gui_history_free(h);
}

static void
test_tables(void)
{
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(
		"| name | n |\n|:-----|--:|\n| a b | 1 |\n| **c** | 22 |\n");
	g_autofree gchar *tsv = ai_gui_table_to_tsv(ai_markup_doc_get_block(doc, 0));
	g_autofree gchar *markdown = ai_gui_table_to_markdown(ai_markup_doc_get_block(doc, 0));
	g_autoptr(AiMarkupDoc) again = ai_markup_doc_new(markdown);

	g_assert_cmpstr(tsv, ==, "name\tn\na b\t1\n**c**\t22\n");
	g_assert_cmpuint(ai_markup_block_get_n_rows(ai_markup_doc_get_block(again, 0)), ==, 3);
	g_assert_cmpint(ai_markup_block_get_align(ai_markup_doc_get_block(again, 0), 1), ==, AI_MARKUP_ALIGN_RIGHT);
}

static void
test_folds(void)
{
	g_autofree gchar *blob = g_strnfill(5000, 'x');
	g_autofree gchar *text = g_strconcat("short\n", blob, "\nshort", NULL);
	g_autofree gchar *folded = ai_gui_fold(text);
	g_autoptr(GArray) folds = ai_gui_folds(text);
	g_auto(GStrv) pieces = NULL;
	g_autofree gchar *again = NULL;

	g_assert_null(ai_gui_folds("short"));
	g_assert_cmpuint(folds->len, ==, 12);
	g_assert_cmpuint(g_array_index(folds, guint, 0), ==, 6 + 400);
	/* nothing is missing: without the line breaks it is the same */
	pieces = g_strsplit(folded, "\n", -1);
	again = g_strjoinv("", pieces);
	g_assert_cmpuint(strlen(again), ==, 5010);
}

static void
test_speakable(void)
{
	g_auto(GStrv) said = ai_gui_speakable("# Title\n\nSee [the docs](https://example.org/x) and `make`. Then stop.\n\n- [x] done\n\n```c\nint x;\n```\n\n|a|\n|-|\n|1|\n");

	g_assert_cmpuint(g_strv_length(said), ==, 3);
	g_assert_cmpstr(said[0], ==, "Title");
	g_assert_cmpstr(said[1], ==, "See the docs and make. Then stop.");
	g_assert_cmpstr(said[2], ==, "done");
}

static void
test_level(void)
{
	static const gint16 SILENCE[160] = { 0 };
	gint16 loud[160];
	g_autoptr(GBytes) quiet = g_bytes_new_static(SILENCE, sizeof SILENCE);
	g_autoptr(GBytes) noise = NULL;
	guint i;

	for (i = 0; i < 160; i++)
		loud[i] = i % 2 == 0 ? 20000 : -20000;
	noise = g_bytes_new(loud, sizeof loud);
	g_assert_cmpfloat(ai_gui_level(quiet), ==, 0.0);
	g_assert_cmpfloat(ai_gui_level(noise), >, 0.9);
	g_assert_cmpfloat(ai_gui_level(NULL), ==, 0.0);
}

/* ---- what waits ---- */

typedef struct { GObject parent; } Asker;
typedef struct { GObjectClass parent; } AskerClass;
static GType asker_get_type(void);
static void asker_iface(AiInteractiveInterface *iface) { }
G_DEFINE_TYPE_WITH_CODE(Asker, asker, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_INTERACTIVE, asker_iface))
static void asker_class_init(AskerClass *klass) { }
static void asker_init(Asker *self) { }

static AiInteraction *
permission(const gchar *command)
{
	AiInteraction *i = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);

	ai_interaction_set_text_internal(i, AI_INTERACTION_TEXT_COMMAND, command);
	ai_interaction_add_option_internal(i, AI_INTERACTION_CHOICE_ALLOW_ONCE, "Allow once", NULL);
	ai_interaction_add_option_internal(i, AI_INTERACTION_CHOICE_DENY, "Deny", NULL);
	return i;
}

static void
on_changed(AiGuiWaiting *waiting, guint *count)
{
	(*count)++;
}

static void
test_waiting(void)
{
	g_autoptr(AiGuiWaiting) waiting = ai_gui_waiting_new();
	g_autoptr(GObject) first = g_object_new(asker_get_type(), NULL);
	g_autoptr(GObject) second = g_object_new(asker_get_type(), NULL);
	GObject *owner = g_object_new(G_TYPE_OBJECT, NULL);
	g_autoptr(GObject) other = g_object_new(G_TYPE_OBJECT, NULL);
	g_autoptr(AiInteraction) a = permission("make");
	g_autoptr(AiInteraction) b = permission("make test");
	g_autoptr(AiInteraction) c = permission("make install");
	guint changes = 0;

	g_signal_connect(waiting, "changed", G_CALLBACK(on_changed), &changes);
	ai_gui_waiting_watch(waiting, AI_INTERACTIVE(first), owner);
	ai_gui_waiting_watch(waiting, AI_INTERACTIVE(first), owner);
	ai_gui_waiting_watch(waiting, AI_INTERACTIVE(second), other);

	g_assert_true(ai_interactive_offer(AI_INTERACTIVE(first), a));
	g_assert_true(ai_interactive_offer(AI_INTERACTIVE(second), b));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(waiting)), ==, 2);
	g_assert_cmpuint(ai_gui_waiting_count(waiting, owner), ==, 1);
	g_assert_true(ai_gui_waiting_get_oldest(waiting, NULL) == a);
	g_assert_true(ai_gui_waiting_get_oldest(waiting, other) == b);
	g_assert_true(ai_gui_waiting_get_owner(waiting, b) == other);

	/* not before it was drawn, and not at once after */
	g_assert_false(ai_gui_waiting_may_answer(waiting, a, 5000000));
	ai_gui_waiting_shown(waiting, a, 1000000);
	ai_gui_waiting_shown(waiting, a, 9000000);
	g_assert_false(ai_gui_waiting_may_answer(waiting, a, 1000000 + AI_GUI_WAITING_GUARD_US - 1));
	g_assert_true(ai_gui_waiting_may_answer(waiting, a, 1000000 + AI_GUI_WAITING_GUARD_US));

	/* answered anywhere, it is gone from here */
	g_assert_true(ai_interaction_deny(a, NULL, NULL));
	g_assert_true(ai_gui_waiting_get_oldest(waiting, NULL) == b);
	g_assert_false(ai_gui_waiting_may_answer(waiting, a, 99000000));
	g_assert_cmpuint(changes, ==, 3);

	/* a session that is gone has nobody to show it */
	g_object_unref(owner);
	g_assert_false(ai_interactive_offer(AI_INTERACTIVE(first), c));
	g_assert_cmpuint(ai_gui_waiting_count(waiting, NULL), ==, 1);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-gui/draft/decide", test_decide);
	g_test_add_func("/ai-gui/draft/lists", test_lists);
	g_test_add_func("/ai-gui/draft/fences", test_fences);
	g_test_add_func("/ai-gui/draft/highlight", test_highlight);
	g_test_add_func("/ai-gui/draft/trigger", test_trigger);
	g_test_add_func("/ai-gui/draft/history", test_history);
	g_test_add_func("/ai-gui/draft/tables", test_tables);
	g_test_add_func("/ai-gui/draft/folds", test_folds);
	g_test_add_func("/ai-gui/draft/speakable", test_speakable);
	g_test_add_func("/ai-gui/draft/level", test_level);
	g_test_add_func("/ai-gui/waiting", test_waiting);
	return g_test_run();
}
