/*
 * test-minibuffer.c - Prompts, completion, previews, history, the echo area
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Ported from lattice's test-minibuffer.c (the minibuffer half) and
 * extended. Nothing here reads the user's files: paths are under a
 * temporary directory, which is also HOME.
 */

#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

static gchar *sandbox;

/* What a prompt answered. */
typedef struct
{
	guint  calls;
	gchar *value;
	gint   kind;
} Answer;

static void
on_done(
	const gchar       *value,
	const AiCandidate *candidate,
	gpointer           user_data
){
	Answer *a = user_data;

	a->calls++;
	g_free(a->value);
	a->value = g_strdup(value);
	a->kind = candidate != NULL ? (gint)ai_candidate_get_kind(candidate) : -1;
}

static void
keys(
	AiMinibuffer *mb,
	const gchar  *sequence
){
	g_auto(GStrv) list = g_strsplit(sequence, " ", -1);
	guint i;

	for (i = 0; list[i] != NULL; i++)
		g_assert_true(ai_minibuffer_handle_key(mb, list[i]));
}

static void
type(
	AiMinibuffer *mb,
	const gchar  *text
){
	const gchar *p;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gchar one[8] = { 0 };

		g_unichar_to_utf8(g_utf8_get_char(p), one);
		g_assert_true(ai_minibuffer_handle_key(mb, *p == ' ' ? "SPC" : one));
	}
}

static void
candidates_free(GList *list)
{
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
}

static GList *
some(void)
{
	GList *c = NULL;

	c = g_list_append(c, ai_candidate_new(AI_CANDIDATE_PLAIN, "Design sync", "a call is going on", "ds"));
	c = g_list_append(c, ai_candidate_new(AI_CANDIDATE_SESSION, "Lattice Dev", "Building lattice", "ld"));
	c = g_list_append(c, ai_candidate_new(AI_CANDIDATE_PLAIN, "dev", NULL, "dev"));
	c = g_list_append(c, ai_candidate_new(AI_CANDIDATE_PLAIN, "Release notes", "devops log", "rn"));
	return c;
}

static const gchar *
label_at(
	AiMinibuffer *mb,
	guint         index
){
	return ai_candidate_get_label(ai_minibuffer_get_match(mb, index));
}

static gsize
n_positions(
	AiMinibuffer *mb,
	guint         index,
	gboolean      detail
){
	gsize n = 99;
	g_autofree guint *pos = ai_minibuffer_dup_match_positions(mb, index, detail, &n);

	g_assert_cmpint(pos != NULL, ==, n > 0);
	return n;
}

static void
test_prompt(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	GList *c = some();
	Answer a = { 0 };

	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_HIDDEN);
	g_assert_false(ai_minibuffer_handle_key(mb, "a"));
	g_assert_false(ai_minibuffer_get_require_match(mb));
	ai_minibuffer_read(mb, "pick", "Pick:", NULL, c, TRUE, on_done, &a, NULL);
	g_assert_true(ai_minibuffer_get_require_match(mb));
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_PROMPT);
	g_assert_cmpstr(ai_minibuffer_get_prompt(mb), ==, "Pick:");
	g_assert_cmpstr(ai_minibuffer_get_name(mb), ==, "pick");
	/* nothing typed: everything, in order */
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 4);
	g_assert_cmpstr(label_at(mb, 0), ==, "Design sync");

	/* "dev": the exact label, then a word match, then a detail match */
	type(mb, "dev");
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 3);
	g_assert_cmpstr(label_at(mb, 0), ==, "dev");
	g_assert_cmpstr(label_at(mb, 1), ==, "Lattice Dev");
	g_assert_cmpstr(label_at(mb, 2), ==, "Release notes");
	g_assert_cmpuint(n_positions(mb, 2, TRUE), ==, 3);
	g_assert_cmpuint(n_positions(mb, 2, FALSE), ==, 0);
	g_assert_cmpuint(n_positions(mb, 1, FALSE), ==, 3);
	g_assert_cmpuint(n_positions(mb, 77, FALSE), ==, 0);

	/* move and answer */
	keys(mb, "C-j");
	g_assert_cmpint(ai_minibuffer_get_selected(mb), ==, 1);
	keys(mb, "C-k C-k");
	g_assert_cmpint(ai_minibuffer_get_selected(mb), ==, 0);
	keys(mb, "M-> C-p RET");
	g_assert_cmpuint(a.calls, ==, 1);
	g_assert_cmpstr(a.value, ==, "ld");
	g_assert_cmpint(a.kind, ==, AI_CANDIDATE_SESSION);
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_HIDDEN);

	/* a required match: nothing matches, RET says so and stays */
	ai_minibuffer_read(mb, NULL, "Pick:", NULL, c, TRUE, on_done, &a, NULL);
	type(mb, "zzz");
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 0);
	g_assert_cmpint(ai_minibuffer_get_selected(mb), ==, -1);
	keys(mb, "RET");
	g_assert_cmpuint(a.calls, ==, 1);
	g_assert_cmpstr(ai_minibuffer_get_message(mb), ==, "[No match]");
	/* C-g cancels: the answer is NULL */
	keys(mb, "C-g");
	g_assert_cmpuint(a.calls, ==, 2);
	g_assert_null(a.value);
	g_assert_null(ai_minibuffer_dup_answers(mb));
	g_assert_cmpstr(ai_minibuffer_get_message(mb), ==, "Quit");
	/* a second C-g says "Quit" again, which dismisses it at once; a third
	 * says it again */
	ai_minibuffer_message(mb, "Quit");
	g_assert_null(ai_minibuffer_get_message(mb));
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_HIDDEN);
	ai_minibuffer_message(mb, "Quit");
	g_assert_cmpstr(ai_minibuffer_get_message(mb), ==, "Quit");
	/* any other message replaces it as before */
	ai_minibuffer_message(mb, "Copied 3 characters");
	ai_minibuffer_message(mb, "Copied 3 characters");
	g_assert_cmpstr(ai_minibuffer_get_message(mb), ==, "Copied 3 characters");
	/* saying the message that is there is not reading freed memory */
	ai_minibuffer_message(mb, ai_minibuffer_get_message(mb));
	g_assert_cmpstr(ai_minibuffer_get_message(mb), ==, "Copied 3 characters");
	ai_minibuffer_message(mb, NULL);

	/* not required: M-RET answers as typed, RET with the match */
	ai_minibuffer_read(mb, NULL, "Name:", "lat", c, FALSE, on_done, &a, NULL);
	g_assert_cmpuint(ai_minibuffer_get_cursor(mb), ==, 3);
	keys(mb, "M-RET");
	g_assert_cmpstr(a.value, ==, "lat");
	g_assert_cmpint(a.kind, ==, -1);
	ai_minibuffer_read(mb, NULL, "Name:", "lat", c, FALSE, on_done, &a, NULL);
	ai_minibuffer_set_prefer_input(mb, TRUE);
	keys(mb, "RET");
	g_assert_cmpstr(a.value, ==, "lat");
	/* unless the user went to a candidate */
	ai_minibuffer_read(mb, NULL, "Name:", "lat", c, FALSE, on_done, &a, NULL);
	ai_minibuffer_set_prefer_input(mb, TRUE);
	keys(mb, "Down Up RET");
	g_assert_cmpstr(a.value, ==, "ld");
	/* a click */
	ai_minibuffer_read(mb, NULL, "Pick:", NULL, c, TRUE, on_done, &a, NULL);
	ai_minibuffer_choose(mb, 3);
	g_assert_cmpstr(a.value, ==, "rn");
	g_free(a.value);
	candidates_free(c);
}

static void
test_editing(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_autofree gchar *huge = g_strnfill(5000, 'x');
	Answer a = { 0 };

	ai_minibuffer_read(mb, NULL, "Edit:", "~/Documents/notes", NULL, FALSE, on_done, &a, NULL);
	keys(mb, "C-w");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "~/Documents/");
	keys(mb, "C-w");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "~/");
	keys(mb, "C-a");
	g_assert_cmpuint(ai_minibuffer_get_cursor(mb), ==, 0);
	type(mb, "x");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "x~/");
	keys(mb, "C-d");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "x/");
	keys(mb, "C-e DEL");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "x");
	type(mb, "yz");
	keys(mb, "Left C-K");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "xy");
	keys(mb, "C-b M-k");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "x");
	/* a paste: newlines and controls become spaces; UTF-8 is characters */
	ai_minibuffer_insert(mb, "a\nb\t\xc3\xa9");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "xa b \xc3\xa9");
	g_assert_cmpuint(ai_minibuffer_get_cursor(mb), ==, 6);
	keys(mb, "DEL");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "xa b ");
	/* invalid UTF-8, and more than a prompt is for, is not pasted */
	ai_minibuffer_insert(mb, "\xff");
	ai_minibuffer_insert(mb, huge);
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "xa b ");
	/* C-y is the frontend's; a chord without a use is swallowed */
	g_assert_false(ai_minibuffer_handle_key(mb, "C-y"));
	keys(mb, "C-t F5 C-SPC TAB");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "xa b ");
	keys(mb, "C-u");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "");
	keys(mb, "DEL C-w M-k Left RET");
	g_assert_cmpstr(a.value, ==, "");
	g_free(a.value);
}

/* ── prompt actions, notes, answers that arrive ──────────────────────── */

typedef struct
{
	AiMinibuffer *mb;
	guint         calls;
	gboolean      cancel;
} Act;

static void
on_act(
	const AiCandidate *candidate,
	gpointer           user_data
){
	Act *act = user_data;

	g_assert_cmpint(ai_candidate_get_kind(candidate), ==, AI_CANDIDATE_PROMPT_ACTION);
	act->calls++;
	if (act->cancel)
		ai_minibuffer_cancel(act->mb);
}

static void
test_actions(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	GList *c = NULL;
	Answer a = { 0 };
	Act act = { mb, 0, FALSE };
	guint i;

	for (i = 0; i < 40; i++)
	{
		g_autofree gchar *label = g_strdup_printf("turn %02u", i);

		c = g_list_append(c, ai_candidate_new(AI_CANDIDATE_MESSAGE, label, NULL, NULL));
	}
	c = g_list_append(c, ai_candidate_new(AI_CANDIDATE_PROMPT_ACTION, "Search older sessions", NULL, "older"));
	ai_minibuffer_read(mb, "search", "Search:", NULL, c, TRUE, on_done, &a, NULL);
	ai_minibuffer_set_action_func(mb, on_act, &act, NULL);
	ai_minibuffer_set_note(mb, "searched 3 sessions");
	g_assert_cmpstr(ai_minibuffer_get_note(mb), ==, "searched 3 sessions");
	g_assert_cmpuint(ai_minibuffer_get_n_actions(mb), ==, 1);

	/* windowing: the selection in view, near the middle */
	g_assert_cmpuint(ai_minibuffer_get_first_visible(mb, 10), ==, 0);
	g_assert_true(ai_minibuffer_select(mb, "turn 20"));
	g_assert_cmpuint(ai_minibuffer_get_first_visible(mb, 10), ==, 15);
	/* on the action the list stays where it was */
	g_assert_true(ai_minibuffer_select(mb, "older"));
	g_assert_cmpuint(ai_minibuffer_get_first_visible(mb, 10), ==, 15);
	g_assert_false(ai_minibuffer_select(mb, "nothing"));
	/* down from the action is the first row, up from there the action */
	keys(mb, "Down");
	g_assert_cmpint(ai_minibuffer_get_selected(mb), ==, 0);
	keys(mb, "Up");
	g_assert_cmpint(ai_minibuffer_get_selected(mb), ==, 40);
	/* it acts, and the prompt stays with its words */
	keys(mb, "RET TAB");
	g_assert_cmpuint(act.calls, ==, 1);
	g_assert_cmpuint(a.calls, ==, 0);
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_PROMPT);
	/* whatever is typed, the action is offered, last */
	type(mb, "zzz");
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 1);
	g_assert_cmpuint(ai_minibuffer_get_n_actions(mb), ==, 1);
	/* an action that closes the prompt it is in */
	act.cancel = TRUE;
	keys(mb, "RET");
	g_assert_cmpuint(act.calls, ==, 2);
	g_assert_cmpuint(a.calls, ==, 1);
	g_assert_null(ai_minibuffer_get_note(mb));
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_HIDDEN);
	candidates_free(c);
}

static void
count_free(gpointer data)
{
	(*(guint *)data)++;
}

static void
test_arriving_candidates(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	GList *c = some();
	Answer a = { 0 };
	guint freed = 0;

	/* without a prompt there is nobody to take them: the data is freed */
	ai_minibuffer_set_candidates(mb, c, NULL);
	ai_minibuffer_set_action_func(mb, on_act, &freed, count_free);
	g_assert_cmpuint(freed, ==, 1);
	ai_minibuffer_read(mb, NULL, "Search:", "kittens", NULL, TRUE, on_done, &a, NULL);
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 0);
	/* matched elsewhere: show them all, in this order */
	ai_minibuffer_set_candidates(mb, c, "");
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 4);
	g_assert_cmpstr(label_at(mb, 0), ==, "Design sync");
	keys(mb, "Down Down");
	/* more arrive: what the user moved to stays selected */
	c = g_list_prepend(c, ai_candidate_new(AI_CANDIDATE_PLAIN, "New", NULL, NULL));
	ai_minibuffer_set_candidates(mb, c, "");
	g_assert_cmpstr(label_at(mb, (guint)ai_minibuffer_get_selected(mb)), ==, "dev");
	/* the next key matches against the input again */
	keys(mb, "C-u");
	type(mb, "new");
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 1);
	keys(mb, "RET");
	g_assert_cmpstr(a.value, ==, "New");
	g_free(a.value);
	candidates_free(c);
}

/* ── disabled, icons ─────────────────────────────────────────────────── */

static void
test_disabled(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_autoptr(AiCandidate) c = ai_candidate_new(AI_CANDIDATE_ACTION, "stop", NULL, NULL);
	g_autoptr(AiCandidate) copy = NULL;
	g_autoptr(GList) list = NULL;
	Answer a = { 0 };

	ai_candidate_set_icon(c, "media-playback-stop-symbolic");
	ai_candidate_set_disabled_reason(c, "Nothing is running");
	copy = ai_candidate_copy(c);
	g_assert_cmpstr(ai_candidate_get_icon(copy), ==, "media-playback-stop-symbolic");
	g_assert_cmpstr(ai_candidate_get_disabled_reason(copy), ==, "Nothing is running");
	ai_candidate_set_icon(copy, "/tmp/a b.png");
	g_assert_cmpstr(ai_candidate_get_icon(copy), ==, "/tmp/a b.png");
	/* never an address, never a relative path */
	ai_candidate_set_icon(copy, "https://example.org/x.png");
	g_assert_null(ai_candidate_get_icon(copy));
	ai_candidate_set_icon(copy, "../x.png");
	g_assert_null(ai_candidate_get_icon(copy));
	ai_candidate_set_icon(copy, "");
	g_assert_null(ai_candidate_get_icon(copy));

	list = g_list_append(NULL, c);
	ai_minibuffer_read(mb, NULL, "M-x", NULL, list, FALSE, on_done, &a, NULL);
	ai_minibuffer_set_multiple(mb, TRUE);
	keys(mb, "C-SPC RET");
	g_assert_cmpuint(a.calls, ==, 0);
	g_assert_cmpuint(ai_minibuffer_get_n_marked(mb), ==, 0);
	g_assert_cmpstr(ai_minibuffer_get_message(mb), ==, "Nothing is running");
	keys(mb, "ESC");
}

/* ── several answers ─────────────────────────────────────────────────── */

static void
test_multiple(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	GList *c = some();
	GList *answers;
	Answer a = { 0 };

	ai_minibuffer_read(mb, "pick", "Pick:", NULL, c, TRUE, on_done, &a, NULL);
	/* one answer: C-SPC does nothing */
	keys(mb, "C-SPC");
	g_assert_cmpuint(ai_minibuffer_get_n_marked(mb), ==, 0);
	g_assert_cmpint(ai_minibuffer_get_selected(mb), ==, 0);
	ai_minibuffer_set_multiple(mb, TRUE);
	g_assert_true(ai_minibuffer_get_multiple(mb));
	/* it marks and goes down */
	keys(mb, "M-> C-SPC");
	g_assert_true(ai_minibuffer_is_marked(mb, 3));
	keys(mb, "M-< C-SPC");
	g_assert_true(ai_minibuffer_is_marked(mb, 0));
	g_assert_cmpint(ai_minibuffer_get_selected(mb), ==, 1);
	/* marks outlive narrowing */
	type(mb, "lattice");
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 1);
	g_assert_cmpuint(ai_minibuffer_get_n_marked(mb), ==, 2);
	keys(mb, "C-u");
	g_assert_true(ai_minibuffer_is_marked(mb, 0));
	/* a Ctrl+click marks and unmarks */
	ai_minibuffer_toggle_mark(mb, 2);
	ai_minibuffer_toggle_mark(mb, 2);
	ai_minibuffer_toggle_mark(mb, 99);
	g_assert_false(ai_minibuffer_is_marked(mb, 2));
	keys(mb, "RET");
	/* in the order they were marked */
	g_assert_cmpstr(a.value, ==, "rn");
	answers = ai_minibuffer_dup_answers(mb);
	g_assert_cmpuint(g_list_length(answers), ==, 2);
	g_assert_cmpstr(ai_candidate_get_value(answers->data), ==, "rn");
	g_assert_cmpstr(ai_candidate_get_value(answers->next->data), ==, "ds");
	candidates_free(answers);
	/* nothing marked: the selected one */
	ai_minibuffer_read(mb, "pick", "Pick:", NULL, c, TRUE, on_done, &a, NULL);
	ai_minibuffer_set_multiple(mb, TRUE);
	g_assert_cmpuint(ai_minibuffer_get_n_marked(mb), ==, 0);
	keys(mb, "Down RET");
	answers = ai_minibuffer_dup_answers(mb);
	g_assert_cmpuint(g_list_length(answers), ==, 1);
	g_assert_cmpstr(ai_candidate_get_value(answers->data), ==, "ld");
	candidates_free(answers);
	g_free(a.value);
	candidates_free(c);
}

/* ── previews ────────────────────────────────────────────────────────── */

static void
on_preview(
	const AiCandidate *candidate,
	gpointer           user_data
){
	g_string_append_printf(user_data, "%s ", candidate != NULL ? ai_candidate_get_value(candidate) : "-");
}

static void
on_selection(
	AiMinibuffer      *mb,
	const AiCandidate *candidate,
	gpointer           user_data
){
	on_preview(candidate, user_data);
}

static void
test_preview(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_autoptr(GString) seen = g_string_new(NULL);
	g_autoptr(GString) told = g_string_new(NULL);
	GList *c = some();
	Answer a = { 0 };

	g_signal_connect(mb, "selection-changed", G_CALLBACK(on_selection), told);
	ai_minibuffer_read(mb, NULL, "Theme:", NULL, c, TRUE, on_done, &a, NULL);
	g_assert_true(ai_minibuffer_select(mb, "dev"));
	ai_minibuffer_set_preview_func(mb, on_preview, seen, NULL);
	/* not for what is selected already */
	g_assert_cmpstr(seen->str, ==, "");
	keys(mb, "Up");
	g_assert_cmpstr(seen->str, ==, "ld ");
	/* a key that changes nothing says nothing */
	keys(mb, "C-b Left");
	g_assert_cmpstr(seen->str, ==, "ld ");
	type(mb, "rel");
	g_assert_cmpstr(seen->str, ==, "ld rn ");
	type(mb, "zzz");
	g_assert_cmpstr(seen->str, ==, "ld rn - ");
	keys(mb, "C-u");
	/* cancelled: put it back */
	keys(mb, "C-g");
	g_assert_cmpstr(seen->str, ==, "ld rn - ds - ");
	g_assert_cmpstr(told->str, ==, "ds dev ld rn - ds - ");

	/* answered: the answer says what to do */
	g_string_truncate(seen, 0);
	ai_minibuffer_read(mb, NULL, "Theme:", NULL, c, TRUE, on_done, &a, NULL);
	ai_minibuffer_set_preview_func(mb, on_preview, seen, NULL);
	keys(mb, "Down RET");
	g_assert_cmpstr(seen->str, ==, "ld ");
	/* cancelled before anything was previewed: nothing to put back */
	g_string_truncate(seen, 0);
	ai_minibuffer_read(mb, NULL, "Theme:", NULL, c, TRUE, on_done, &a, NULL);
	ai_minibuffer_set_preview_func(mb, on_preview, seen, NULL);
	keys(mb, "C-g");
	g_assert_cmpstr(seen->str, ==, "");
	g_free(a.value);
	candidates_free(c);
}

/* ── history ─────────────────────────────────────────────────────────── */

static void
test_history(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_auto(GStrv) names = NULL;
	GList *c = some();
	GList *entries;
	Answer a = { 0 };
	guint i;

	ai_minibuffer_read(mb, "name", "Name:", NULL, NULL, FALSE, on_done, &a, NULL);
	keys(mb, "M-p M-n");
	type(mb, "one");
	keys(mb, "RET");
	ai_minibuffer_read(mb, "name", "Name:", NULL, NULL, FALSE, on_done, &a, NULL);
	type(mb, "two");
	keys(mb, "RET");
	/* another prompt's history is another one */
	ai_minibuffer_read(mb, "pick", "Pick:", NULL, c, TRUE, on_done, &a, NULL);
	keys(mb, "M-p");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "");
	keys(mb, "Down RET");
	/* a cancelled prompt leaves nothing */
	ai_minibuffer_read(mb, "name", "Name:", NULL, NULL, FALSE, on_done, &a, NULL);
	type(mb, "never");
	keys(mb, "C-g");

	ai_minibuffer_read(mb, "name", "Name:", NULL, NULL, FALSE, on_done, &a, NULL);
	type(mb, "draft");
	keys(mb, "M-p");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "two");
	g_assert_cmpuint(ai_minibuffer_get_cursor(mb), ==, 3);
	keys(mb, "M-p M-p M-p");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "one");
	/* past the newest: what was typed */
	keys(mb, "M-n M-n M-n");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "draft");
	/* an answer given again is there once, the newest */
	keys(mb, "M-p M-p RET");
	entries = ai_minibuffer_dup_history(mb, "name");
	g_assert_cmpuint(g_list_length(entries), ==, 2);
	g_assert_cmpstr(entries->data, ==, "one");
	g_list_free_full(entries, g_free);
	/* a candidate is remembered by what a person would type */
	entries = ai_minibuffer_dup_history(mb, "pick");
	g_assert_cmpstr(entries->data, ==, "Lattice Dev");
	g_list_free_full(entries, g_free);
	names = ai_minibuffer_list_histories(mb);
	g_assert_cmpuint(g_strv_length(names), ==, 2);

	/* saved and put back: bounded, and nothing that is not text */
	entries = NULL;
	for (i = 0; i < 150; i++)
		entries = g_list_append(entries, g_strdup_printf("entry %u", i));
	entries = g_list_prepend(entries, g_strdup("\xff"));
	entries = g_list_prepend(entries, g_strdup(""));
	ai_minibuffer_set_history(mb, "name", entries);
	g_list_free_full(entries, g_free);
	entries = ai_minibuffer_dup_history(mb, "name");
	g_assert_cmpuint(g_list_length(entries), ==, 100);
	g_assert_cmpstr(entries->data, ==, "entry 0");
	g_list_free_full(entries, g_free);
	g_free(a.value);
	candidates_free(c);
}

/* ── searching as you type ───────────────────────────────────────────── */

static void
on_search(
	const gchar *input,
	gint         direction,
	gpointer     user_data
){
	g_string_append_printf(user_data, "%s%s;", input, direction == 0 ? "" : (direction > 0 ? "+" : "-"));
}

static void
test_search(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_autoptr(GString) seen = g_string_new(NULL);
	Answer a = { 0 };
	GList *hints;

	ai_minibuffer_read_search(mb, "find", "Search:", NULL, on_done, &a, NULL);
	ai_minibuffer_set_search_func(mb, on_search, seen, NULL);
	g_assert_true(ai_minibuffer_get_searching(mb));
	g_assert_cmpstr(seen->str, ==, "");
	/* with nothing typed and no search before, next does nothing */
	keys(mb, "C-s");
	g_assert_cmpstr(seen->str, ==, "");
	type(mb, "ab");
	keys(mb, "C-s C-n Down C-r C-p Up DEL Left");
	g_assert_cmpstr(seen->str, ==, "a;ab;ab+;ab+;ab+;ab-;ab-;ab-;a;");
	hints = ai_minibuffer_dup_hints(mb);
	g_assert_cmpstr(ai_key_hint_get_key(hints->data), ==, "C-s/C-r");
	g_list_free_full(hints, (GDestroyNotify)ai_key_hint_free);
	keys(mb, "RET");
	g_assert_cmpstr(a.value, ==, "a");
	g_assert_false(ai_minibuffer_get_searching(mb));
	/* C-s with nothing typed: the last one again */
	g_string_truncate(seen, 0);
	ai_minibuffer_read_search(mb, "find", "Search:", NULL, on_done, &a, NULL);
	ai_minibuffer_set_search_func(mb, on_search, seen, NULL);
	keys(mb, "C-s C-s C-g");
	g_assert_cmpstr(seen->str, ==, "a;a+;");
	g_assert_null(a.value);
	/* what it starts with is looked for at once */
	g_string_truncate(seen, 0);
	ai_minibuffer_read_search(mb, "find", "Search:", "word", on_done, &a, NULL);
	ai_minibuffer_set_search_func(mb, on_search, seen, NULL);
	g_assert_cmpstr(seen->str, ==, "word;");
	keys(mb, "C-g");
}

/* ── callbacks that do as they like ──────────────────────────────────── */

static void
on_done_reopen(
	const gchar       *value,
	const AiCandidate *candidate,
	gpointer           user_data
){
	ai_minibuffer_read(user_data, NULL, "Again:", NULL, NULL, FALSE, on_done_reopen, user_data, NULL);
}

static void
on_preview_cancel(
	const AiCandidate *candidate,
	gpointer           user_data
){
	if (candidate != NULL)
		ai_minibuffer_cancel(user_data);
}

static void
on_done_drop(
	const gchar       *value,
	const AiCandidate *candidate,
	gpointer           user_data
){
	g_clear_object((AiMinibuffer **)user_data);
}

static void
test_reentrancy(void)
{
	AiMinibuffer *mb = ai_minibuffer_new();
	GList *c = some();
	Answer a = { 0 };
	guint freed = 0;

	/* a prompt that opens itself again cannot hold off another one */
	ai_minibuffer_read(mb, NULL, "First:", NULL, NULL, FALSE, on_done_reopen, mb, NULL);
	keys(mb, "RET");
	g_assert_cmpstr(ai_minibuffer_get_prompt(mb), ==, "Again:");
	ai_minibuffer_read(mb, NULL, "Mine:", NULL, c, TRUE, on_done, &a, NULL);
	g_assert_cmpstr(ai_minibuffer_get_prompt(mb), ==, "Mine:");
	/* a preview that closes the prompt it is for */
	ai_minibuffer_set_preview_func(mb, on_preview_cancel, mb, NULL);
	keys(mb, "Down");
	g_assert_cmpuint(a.calls, ==, 1);
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_HIDDEN);
	/* an open prompt's data is freed with the minibuffer, unanswered */
	ai_minibuffer_read(mb, NULL, "Left:", NULL, c, TRUE, on_done, &freed, count_free);
	g_clear_object(&mb);
	g_assert_cmpuint(freed, ==, 1);
	/* an answer that drops the minibuffer */
	mb = ai_minibuffer_new();
	ai_minibuffer_read(mb, NULL, "Last:", NULL, c, TRUE, on_done_drop, &mb, NULL);
	keys(mb, "RET");
	g_assert_null(mb);
	candidates_free(c);
}

/* ── the echo area ───────────────────────────────────────────────────── */

static void
test_echo(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_autoptr(AiKeymap) map = ai_keymap_new(AI_KEYMAP_PROFILE_DOOM, AI_KEYMAP_FRONTEND_TERMINAL);
	GList *hints;
	GList *shown;
	guint changes = 0;

	g_signal_connect_swapped(mb, "changed", G_CALLBACK(g_atomic_int_inc), &changes);
	g_assert_cmpint(ai_keymap_feed(map, "C-x", TRUE, NULL), ==, AI_KEY_RESULT_PENDING);
	hints = ai_keymap_dup_continuations(map, TRUE);
	ai_minibuffer_echo(mb, ai_keymap_get_pending(map), hints);
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_ECHO);
	g_assert_cmpstr(ai_minibuffer_get_sequence(mb), ==, "C-x");
	shown = ai_minibuffer_dup_hints(mb);
	g_assert_cmpuint(g_list_length(shown), ==, g_list_length(hints));
	g_list_free_full(shown, (GDestroyNotify)ai_key_hint_free);
	ai_minibuffer_echo(mb, NULL, NULL);
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_HIDDEN);
	g_assert_null(ai_minibuffer_dup_hints(mb));
	ai_minibuffer_message(mb, "C-x C-z is undefined");
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_MESSAGE);
	g_assert_cmpuint(changes, ==, 3);

	/* with a delay the keys show at once and the list later; once it
	 * shows, the next key's list comes with it. On a context of our own:
	 * the timer must be there and not on the default one. */
	{
		g_autoptr(GMainContext) context = g_main_context_new();
		gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

		g_main_context_push_thread_default(context);
		ai_minibuffer_set_which_key_delay(mb, 20);
		g_assert_cmpuint(ai_minibuffer_get_which_key_delay(mb), ==, 20);
		ai_minibuffer_echo(mb, "C-x", hints);
		g_assert_cmpstr(ai_minibuffer_get_sequence(mb), ==, "C-x");
		g_assert_null(ai_minibuffer_dup_hints(mb));
		while ((shown = ai_minibuffer_dup_hints(mb)) == NULL && g_get_monotonic_time() < until)
			g_main_context_iteration(context, TRUE);
		g_assert_nonnull(shown);
		g_list_free_full(shown, (GDestroyNotify)ai_key_hint_free);
		ai_minibuffer_echo(mb, "C-x x", hints);
		shown = ai_minibuffer_dup_hints(mb);
		g_assert_nonnull(shown);
		g_list_free_full(shown, (GDestroyNotify)ai_key_hint_free);
		ai_minibuffer_echo(mb, NULL, NULL);
		/* and a timer still armed goes with the minibuffer */
		ai_minibuffer_echo(mb, "C-x", hints);
		ai_minibuffer_message(mb, "bye");
		g_clear_object(&mb);
		g_main_context_pop_thread_default(context);
		g_assert_false(g_main_context_iteration(context, FALSE));
	}
	g_list_free_full(hints, (GDestroyNotify)ai_key_hint_free);
}

/* ── files ───────────────────────────────────────────────────────────── */

static void
test_files(void)
{
	g_autofree gchar *dir = g_build_filename(sandbox, "files", NULL);
	g_autofree gchar *docs = g_build_filename(dir, "docs", NULL);
	g_autofree gchar *image = g_build_filename(dir, "dragon.png", NULL);
	g_autofree gchar *hidden = g_build_filename(dir, ".secret", NULL);
	g_autofree gchar *query = NULL;
	g_autofree gchar *path = NULL;
	GList *list;

	g_assert_cmpint(g_mkdir_with_parents(docs, 0700), ==, 0);
	g_assert_true(g_file_set_contents(image, "x", 1, NULL));
	g_assert_true(g_file_set_contents(hidden, "x", 1, NULL));

	/* directories first, no hidden entries, values in the typed spelling */
	list = ai_minibuffer_complete_files("~/files/", NULL, FALSE, &query);
	g_assert_cmpstr(query, ==, "");
	g_assert_cmpuint(g_list_length(list), ==, 2);
	g_assert_cmpint(ai_candidate_get_kind(list->data), ==, AI_CANDIDATE_DIRECTORY);
	g_assert_cmpstr(ai_candidate_get_label(list->data), ==, "docs/");
	g_assert_cmpstr(ai_candidate_get_value(list->data), ==, "~/files/docs/");
	candidates_free(list);
	g_clear_pointer(&query, g_free);
	/* a leading dot shows the hidden ones only */
	list = ai_minibuffer_complete_files("~/files/.", NULL, FALSE, &query);
	g_assert_cmpstr(query, ==, ".");
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_assert_cmpstr(ai_candidate_get_label(list->data), ==, ".secret");
	candidates_free(list);
	/* relative to the session's directory, not the program's */
	list = ai_minibuffer_complete_files("dr", dir, FALSE, NULL);
	g_assert_cmpuint(g_list_length(list), ==, 2);
	g_assert_cmpstr(ai_candidate_get_value(list->next->data), ==, "dragon.png");
	candidates_free(list);
	/* directories only: the directory itself, and no files */
	list = ai_minibuffer_complete_files("~/files/", NULL, TRUE, NULL);
	g_assert_cmpuint(g_list_length(list), ==, 2);
	g_assert_cmpstr(ai_candidate_get_value(list->data), ==, "~/files/");
	g_assert_cmpstr(ai_candidate_get_value(list->next->data), ==, "~/files/docs/");
	candidates_free(list);
	g_assert_null(ai_minibuffer_complete_files("~/nothing/here/", NULL, FALSE, NULL));

	path = ai_minibuffer_expand_path("~/files/docs/../dragon.png", NULL);
	g_assert_cmpstr(path, ==, image);
	g_free(path);
	path = ai_minibuffer_expand_path("dragon.png", dir);
	g_assert_cmpstr(path, ==, image);
	g_free(path);
	path = ai_minibuffer_expand_path("~", NULL);
	g_assert_cmpstr(path, ==, sandbox);
}

/* Turns the loop until the prompt has @n matches. */
static void
wait_for_matches(
	AiMinibuffer *mb,
	guint         n
){
	gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (ai_minibuffer_get_n_matches(mb) != n && g_get_monotonic_time() < until)
	{
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	}
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, n);
}

static void
test_files_async(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_autofree gchar *dir = g_build_filename(sandbox, "async", NULL);
	g_autofree gchar *docs = g_build_filename(dir, "docs", NULL);
	g_autofree gchar *inner = g_build_filename(docs, "readme.org", NULL);
	g_autofree gchar *file = g_build_filename(dir, "dragon.png", NULL);
	Answer a = { 0 };

	g_assert_cmpint(g_mkdir_with_parents(docs, 0700), ==, 0);
	g_assert_true(g_file_set_contents(file, "x", 1, NULL));
	g_assert_true(g_file_set_contents(inner, "x", 1, NULL));

	/* nothing is listed on the caller's thread */
	ai_minibuffer_read_file(mb, "find-file", "File:", NULL, dir, FALSE, on_done, &a, NULL);
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 0);
	wait_for_matches(mb, 2);
	type(mb, "dc");
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 1);
	/* RET descends, and the next listing arrives */
	keys(mb, "RET");
	g_assert_cmpuint(a.calls, ==, 0);
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "docs/");
	wait_for_matches(mb, 1);
	keys(mb, "RET");
	g_assert_cmpstr(a.value, ==, "docs/readme.org");
	g_assert_cmpint(a.kind, ==, AI_CANDIDATE_FILE);

	/* a directory is asked for: RET on it descends, RET again takes it */
	ai_minibuffer_read_file(mb, NULL, "Project:", "~/", NULL, TRUE, on_done, &a, NULL);
	type(mb, "asyn");
	wait_for_matches(mb, 1);
	keys(mb, "RET");
	wait_for_matches(mb, 2);
	keys(mb, "RET");
	g_assert_cmpstr(a.value, ==, "~/async/");

	/* a listing that comes for a prompt that is gone changes nothing */
	ai_minibuffer_read_file(mb, NULL, "File:", "~/async/", NULL, FALSE, on_done, &a, NULL);
	ai_minibuffer_read(mb, NULL, "Other:", NULL, NULL, FALSE, on_done, &a, NULL);
	g_usleep(20000);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_cmpuint(ai_minibuffer_get_n_matches(mb), ==, 0);
	/* nor for a minibuffer that is */
	ai_minibuffer_read_file(mb, NULL, "File:", "~/async/docs/", NULL, FALSE, on_done, &a, NULL);
	g_clear_object(&mb);
	g_usleep(20000);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_free(a.value);
}

static gboolean
on_heartbeat(gpointer user_data)
{
	(*(guint *)user_data)++;
	return G_SOURCE_CONTINUE;
}

/* A directory that does not answer (a fifo opened as one is refused, so a
 * worker pool that is full stands in for a dead mount): the loop goes on,
 * and so does typing. */
static void
block_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	while (!g_atomic_int_get((gint *)data))
		g_usleep(1000);
	g_task_return_boolean(task, TRUE);
}

static void
test_files_do_not_block(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	Answer a = { 0 };
	guint beats = 0;
	guint source = g_timeout_add(5, on_heartbeat, &beats);
	gint release = 0;
	guint i;

	for (i = 0; i < 10; i++)
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, NULL, NULL);

		g_task_set_task_data(task, &release, NULL);
		g_task_run_in_thread(task, block_thread);
	}
	ai_minibuffer_read_file(mb, NULL, "File:", "~/", NULL, FALSE, on_done, &a, NULL);
	while (beats < 10)
		g_main_context_iteration(NULL, TRUE);
	type(mb, "abc");
	g_assert_cmpstr(ai_minibuffer_get_input(mb), ==, "~/abc");
	g_atomic_int_set(&release, 1);
	keys(mb, "C-g");
	g_source_remove(source);
	/* the blocked ones hold &release until they are done */
	g_usleep(50000);
	while (g_main_context_iteration(NULL, FALSE))
		;
}

static void
test_hints(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	GList *c = some();
	GList *hints;
	GList *l;
	g_autoptr(GString) shown = g_string_new(NULL);
	Answer a = { 0 };

	ai_minibuffer_read(mb, NULL, "Pick:", NULL, c, TRUE, on_done, &a, NULL);
	ai_minibuffer_set_multiple(mb, TRUE);
	hints = ai_minibuffer_dup_hints(mb);
	for (l = hints; l != NULL; l = l->next)
		g_string_append_printf(shown, "%s ", ai_key_hint_get_key(l->data));
	g_assert_cmpstr(shown->str, ==, "RET C-SPC TAB C-j/C-k C-g ");
	g_list_free_full(hints, (GDestroyNotify)ai_key_hint_free);
	ai_minibuffer_cancel(mb);
	candidates_free(c);
}

/* Any keys, in any kind of prompt: the cursor and the selection stay
 * inside, and the input is text. */
static void
test_random_keys(void)
{
	static const gchar *const list[] = {
		"a", "e", "\xc3\xa9", "\xf0\x9f\x98\x80", "/", "~", ".", "SPC", "DEL", "Delete", "Left", "Right", "C-a",
		"C-e", "C-K", "C-u", "C-w", "TAB", "C-j", "C-k", "Page_Down", "Page_Up", "M-<", "M->", "C-SPC", "M-p",
		"M-n", "C-s", "C-r", "RET", "M-RET", "C-g", "F5", "C-", "\xff", ""
	};
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	GList *c = some();
	g_autoptr(GString) seen = g_string_new(NULL);
	Answer a = { 0 };
	guint i;

	c = g_list_append(c, ai_candidate_new(AI_CANDIDATE_PROMPT_ACTION, "More", NULL, NULL));
	for (i = 0; i < 20000; i++)
	{
		const gchar *input;
		gint selected;

		if (ai_minibuffer_get_state(mb) != AI_MINIBUFFER_PROMPT)
		{
			switch (g_test_rand_int_range(0, 4))
			{
				case 0:
					ai_minibuffer_read(mb, "r", "R:", NULL, c, TRUE, on_done, &a, NULL);
					ai_minibuffer_set_multiple(mb, TRUE);
					break;
				case 1:
					ai_minibuffer_read(mb, "r", "R:", "x", c, FALSE, on_done, &a, NULL);
					break;
				case 2:
					ai_minibuffer_read_file(mb, "f", "F:", "~/", NULL, FALSE, on_done, &a, NULL);
					break;
				default:
					g_string_truncate(seen, 0);
					ai_minibuffer_read_search(mb, "s", "S:", NULL, on_done, &a, NULL);
					ai_minibuffer_set_search_func(mb, on_search, seen, NULL);
					break;
			}
		}
		ai_minibuffer_handle_key(mb, list[g_test_rand_int_range(0, G_N_ELEMENTS(list))]);
		input = ai_minibuffer_get_input(mb);
		selected = ai_minibuffer_get_selected(mb);
		g_assert_true(g_utf8_validate(input, -1, NULL));
		g_assert_cmpint(ai_minibuffer_get_cursor(mb), <=, g_utf8_strlen(input, -1));
		g_assert_cmpint(selected, >=, -1);
		g_assert_cmpint(selected, <, (gint)ai_minibuffer_get_n_matches(mb));
		if (i % 64 == 0)
			g_main_context_iteration(NULL, FALSE);
	}
	g_free(a.value);
	candidates_free(c);
}

int
main(
	int    argc,
	char **argv
){
	gint status;

	sandbox = g_dir_make_tmp("ai-minibuffer-XXXXXX", NULL);
	g_assert_nonnull(sandbox);
	g_setenv("HOME", sandbox, TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-glib/minibuffer/prompt", test_prompt);
	g_test_add_func("/ai-glib/minibuffer/editing", test_editing);
	g_test_add_func("/ai-glib/minibuffer/actions", test_actions);
	g_test_add_func("/ai-glib/minibuffer/arriving-candidates", test_arriving_candidates);
	g_test_add_func("/ai-glib/minibuffer/disabled", test_disabled);
	g_test_add_func("/ai-glib/minibuffer/multiple", test_multiple);
	g_test_add_func("/ai-glib/minibuffer/preview", test_preview);
	g_test_add_func("/ai-glib/minibuffer/history", test_history);
	g_test_add_func("/ai-glib/minibuffer/search", test_search);
	g_test_add_func("/ai-glib/minibuffer/reentrancy", test_reentrancy);
	g_test_add_func("/ai-glib/minibuffer/echo", test_echo);
	g_test_add_func("/ai-glib/minibuffer/hints", test_hints);
	g_test_add_func("/ai-glib/minibuffer/files", test_files);
	g_test_add_func("/ai-glib/minibuffer/files-async", test_files_async);
	g_test_add_func("/ai-glib/minibuffer/files-do-not-block", test_files_do_not_block);
	g_test_add_func("/ai-glib/minibuffer/random-keys", test_random_keys);
	status = g_test_run();
	{
		const gchar *argv_rm[] = { "rm", "-rf", "--", sandbox, NULL };

		g_spawn_sync(NULL, (gchar **)argv_rm, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
	}
	g_free(sandbox);
	return status;
}
