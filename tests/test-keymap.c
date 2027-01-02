/*
 * test-keymap.c - Key names, fuzzy matching, the action table, sequences
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Ported from lattice's test-keymap.c and extended. The second half holds
 * the action table to its rules: no key that can never run, nothing a
 * terminal cannot send where a terminal needs it, every action reachable,
 * every slash command an action, the documentation in step.
 */

#include <ai-glib.h>
#include <string.h>

static const AiKeymapProfile PROFILES[] = {
	AI_KEYMAP_PROFILE_NONE, AI_KEYMAP_PROFILE_DOOM, AI_KEYMAP_PROFILE_EMACS, AI_KEYMAP_PROFILE_VIM
};

static const AiKeymapFrontend FRONTENDS[] = { AI_KEYMAP_FRONTEND_DESKTOP, AI_KEYMAP_FRONTEND_TERMINAL };

static void
hints_free(GList *list)
{
	g_list_free_full(list, (GDestroyNotify)ai_key_hint_free);
}

static void
expect_name(
	gunichar        ch,
	const gchar    *named,
	AiKeyModifiers  mods,
	const gchar    *expected
){
	g_autofree gchar *name = ai_key_name(ch, named, mods);

	g_assert_cmpstr(name, ==, expected);
}

static void
test_names(void)
{
	expect_name('x', NULL, AI_KEY_MODIFIER_CTRL, "C-x");
	expect_name('x', NULL, AI_KEY_MODIFIER_ALT, "M-x");
	expect_name('P', NULL, AI_KEY_MODIFIER_CTRL | AI_KEY_MODIFIER_SHIFT, "C-P");
	expect_name('G', NULL, AI_KEY_MODIFIER_SHIFT, "G");
	expect_name(':', NULL, AI_KEY_MODIFIER_SHIFT, ":");
	expect_name(' ', NULL, AI_KEY_MODIFIER_NONE, "SPC");
	expect_name(' ', NULL, AI_KEY_MODIFIER_ALT, "M-SPC");
	expect_name(0, "space", AI_KEY_MODIFIER_CTRL, "C-SPC");
	expect_name(0, "Return", AI_KEY_MODIFIER_ALT, "M-RET");
	expect_name(0, "KP_Enter", AI_KEY_MODIFIER_NONE, "RET");
	expect_name(0, "ISO_Left_Tab", AI_KEY_MODIFIER_SHIFT, "S-TAB");
	expect_name(0, "Escape", AI_KEY_MODIFIER_NONE, "ESC");
	expect_name(0, "BackSpace", AI_KEY_MODIFIER_ALT, "M-DEL");
	expect_name(0, "Next", AI_KEY_MODIFIER_NONE, "Page_Down");
	expect_name('x', NULL, AI_KEY_MODIFIER_CTRL | AI_KEY_MODIFIER_ALT | AI_KEY_MODIFIER_SUPER, "C-M-s-x");
	expect_name(0x00e9, NULL, AI_KEY_MODIFIER_NONE, "\xc3\xa9");
	/* bare modifiers, dead keys and nothing name no key */
	expect_name(0, "Control_L", AI_KEY_MODIFIER_CTRL, NULL);
	expect_name(0, "Shift_R", AI_KEY_MODIFIER_SHIFT, NULL);
	expect_name(0, "dead_acute", AI_KEY_MODIFIER_NONE, NULL);
	expect_name(0, NULL, AI_KEY_MODIFIER_CTRL, NULL);
	/* a control character is not printable: the name decides */
	expect_name(0x18, "x", AI_KEY_MODIFIER_CTRL, "C-x");

	g_assert_true(ai_key_sequence_is_valid("C-x C-f"));
	g_assert_true(ai_key_sequence_is_valid("SPC b b"));
	g_assert_true(ai_key_sequence_is_valid("M-SPC :"));
	g_assert_true(ai_key_sequence_is_valid("C--"));
	g_assert_true(ai_key_sequence_is_valid("C-M-S-Page_Down"));
	g_assert_false(ai_key_sequence_is_valid(""));
	g_assert_false(ai_key_sequence_is_valid(NULL));
	g_assert_false(ai_key_sequence_is_valid("C-x  C-f"));
	g_assert_false(ai_key_sequence_is_valid("C-"));
	g_assert_false(ai_key_sequence_is_valid("a b c d e f g h i"));
	g_assert_false(ai_key_sequence_is_valid("C-x\tC-f"));
	g_assert_false(ai_key_sequence_is_valid("Foo-Bar"));
	g_assert_false(ai_key_sequence_is_valid("\xff"));
}

/* What a terminal sends, byte by byte. */
static void
test_terminal_names(void)
{
	static const struct
	{
		gunichar     ch;
		gboolean     alt;
		const gchar *name;
	} cases[] = {
		{ 0, FALSE, "C-SPC" }, { 1, FALSE, "C-a" }, { 8, FALSE, "C-h" }, { 9, FALSE, "TAB" },
		{ 10, FALSE, "C-j" }, { 13, FALSE, "RET" }, { 24, FALSE, "C-x" }, { 27, FALSE, "ESC" },
		{ 28, FALSE, "C-\\" }, { 31, FALSE, "C-_" }, { ' ', FALSE, "SPC" }, { 'G', FALSE, "G" },
		{ 127, FALSE, "DEL" }, { 127, TRUE, "M-DEL" }, { 'x', TRUE, "M-x" }, { 13, TRUE, "M-RET" },
		{ 0x1F600, FALSE, "\xf0\x9f\x98\x80" }
	};
	static const struct
	{
		const gchar *sequence;
		gboolean     safe;
	} safe[] = {
		{ "C-x C-f", TRUE }, { "C-P", FALSE }, { "C-i", FALSE }, { "C-m", FALSE }, { "C-c C-m", FALSE },
		{ "C-,", FALSE }, { "S-TAB", TRUE }, { "S-F3", FALSE }, { "C-Page_Down", FALSE }, { "M-Down", TRUE },
		{ "F7", TRUE }, { "M-[", FALSE }, { "s-x", FALSE }, { "C-SPC", TRUE }, { "C-\\", TRUE }, { "G", TRUE },
		{ "C-RET", FALSE }, { "bad  one", FALSE }, { NULL, FALSE }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *name = ai_key_name_from_terminal(cases[i].ch, cases[i].alt);

		g_assert_cmpstr(name, ==, cases[i].name);
		g_assert_true(ai_key_sequence_is_valid(name));
	}
	for (i = 0; i < G_N_ELEMENTS(safe); i++)
	{
		g_test_message("%s", safe[i].sequence != NULL ? safe[i].sequence : "(null)");
		g_assert_cmpint(ai_key_sequence_is_terminal_safe(safe[i].sequence), ==, safe[i].safe);
	}
}

static void
test_normalize(void)
{
	static const struct
	{
		const gchar *written;
		const gchar *normal;
	} cases[] = {
		{ "C-S-p", "C-P" }, { "M-C-f", "C-M-f" }, { "  C-x   Return ", "C-x RET" }, { "<f5>", "F5" },
		{ "f5", "F5" }, { "C-<f5>", "C-F5" }, { "C-space", "C-SPC" }, { "C-@", "C-SPC" }, { "S-g", "G" },
		{ "S-Tab", "S-TAB" }, { "C-x C-f", "C-x C-f" }, { "C--", "C--" }, { "=", "=" },
		{ "C-C-x", NULL }, { "X-x", NULL }, { "", NULL }, { "   ", NULL }, { NULL, NULL },
		{ "Shift_L", NULL }, { "C-x rm;", NULL }, { "<>", NULL }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *normal = ai_key_sequence_normalize(cases[i].written);

		g_test_message("%s", cases[i].written != NULL ? cases[i].written : "(null)");
		g_assert_cmpstr(normal, ==, cases[i].normal);
	}
}

static gint
score_of(
	const gchar *query,
	const gchar *text
){
	gint score = 0;

	g_assert_true(ai_fuzzy_match(query, text, &score, NULL, NULL));
	return score;
}

static void
test_fuzzy(void)
{
	g_autofree guint *pos = NULL;
	gsize n = 0;
	gint score = 1;

	g_assert_true(ai_fuzzy_match("", "anything", &score, &pos, &n));
	g_assert_cmpint(score, ==, 0);
	g_assert_null(pos);
	g_assert_true(ai_fuzzy_match("ss", "switch-session", NULL, &pos, &n));
	/* the word starts are preferred: s and s */
	g_assert_cmpuint(n, ==, 2);
	g_assert_cmpuint(pos[0], ==, 0);
	g_assert_cmpuint(pos[1], ==, 7);
	g_clear_pointer(&pos, g_free);
	/* within a term the order counts, between terms it does not */
	g_assert_false(ai_fuzzy_match("dl", "Lattice Dev", NULL, NULL, NULL));
	g_assert_true(ai_fuzzy_match("dev lat", "Lattice Dev", NULL, NULL, NULL));
	g_assert_true(ai_fuzzy_match("LATTICE", "lattice dev", NULL, NULL, NULL));
	g_assert_false(ai_fuzzy_match("xyz", "Lattice Dev", NULL, NULL, NULL));
	g_assert_false(ai_fuzzy_match("lattice devs", "Lattice Dev", NULL, NULL, NULL));
	/* a word start scores more than a match inside a word */
	g_assert_cmpint(score_of("m", "Matrix HQ"), >, score_of("m", "Alice Chen (dm)"));
	g_assert_cmpint(score_of("ac", "Alice Chen"), >, score_of("ac", "space"));
	/* consecutive beats scattered */
	g_assert_cmpint(score_of("dev", "Lattice Dev"), >, score_of("dev", "Design every voice"));
	/* jumping to a word start must not lose the rest of the term */
	g_assert_true(ai_fuzzy_match("essi", "session s", NULL, NULL, NULL));
	g_assert_true(ai_fuzzy_match("ab", "xab a", NULL, NULL, NULL));
	/* two terms on one character: once in the positions */
	g_assert_true(ai_fuzzy_match("a a", "a", NULL, &pos, &n));
	g_assert_cmpuint(n, ==, 1);
	g_clear_pointer(&pos, g_free);
	/* UTF-8: characters, not bytes */
	g_assert_true(ai_fuzzy_match("\xc3\xa9t\xc3\xa9", "L'\xc3\x89t\xc3\xa9", NULL, &pos, &n));
	g_assert_cmpuint(n, ==, 3);
	g_assert_cmpuint(pos[0], ==, 2);
	/* invalid UTF-8 never matches a query, and a query of it nothing */
	g_assert_false(ai_fuzzy_match("a", "\xff\xfe", NULL, NULL, NULL));
	g_assert_false(ai_fuzzy_match("\xff", "a", NULL, NULL, NULL));
	g_assert_false(ai_fuzzy_match("a", NULL, NULL, NULL, NULL));
}

/* Feeds the keys of @sequence; returns the last result and its action. */
static AiKeyResult
feed(
	AiKeymap     *map,
	const gchar  *sequence,
	gboolean      typing,
	gchar       **action
){
	g_auto(GStrv) keys = g_strsplit(sequence, " ", -1);
	AiKeyResult result = AI_KEY_RESULT_PASS;
	guint i;

	for (i = 0; keys[i] != NULL; i++)
	{
		g_clear_pointer(action, g_free);
		result = ai_keymap_feed(map, keys[i], typing, action);
	}
	return result;
}

static void
expect_action(
	AiKeymap    *map,
	const gchar *sequence,
	gboolean     typing,
	const gchar *expected
){
	g_autofree gchar *action = NULL;
	AiKeyResult result = feed(map, sequence, typing, &action);

	g_test_message("%s", sequence);
	if (expected == NULL)
		g_assert_cmpint(result, !=, AI_KEY_RESULT_ACTION);
	else
	{
		g_assert_cmpint(result, ==, AI_KEY_RESULT_ACTION);
		g_assert_cmpstr(action, ==, expected);
	}
	ai_keymap_reset(map);
}

static const AiKeyHint *
find_hint(
	GList       *hints,
	const gchar *key
){
	GList *l;

	for (l = hints; l != NULL; l = l->next)
	{
		if (strcmp(ai_key_hint_get_key(l->data), key) == 0)
			return l->data;
	}
	return NULL;
}

static void
test_doom(void)
{
	g_autoptr(AiKeymap) map = ai_keymap_new(AI_KEYMAP_PROFILE_DOOM, AI_KEYMAP_FRONTEND_DESKTOP);
	g_autofree gchar *action = NULL;
	g_autofree gchar *where = NULL;
	const AiKeyHint *hint;
	GList *hints;

	/* a chord works while typing, and which-key lists what follows */
	g_assert_cmpint(feed(map, "C-x", TRUE, &action), ==, AI_KEY_RESULT_PENDING);
	g_assert_cmpstr(ai_keymap_get_pending(map), ==, "C-x");
	g_assert_null(action);
	hints = ai_keymap_dup_continuations(map, TRUE);
	hint = find_hint(hints, "C-f");
	g_assert_nonnull(hint);
	g_assert_cmpstr(ai_key_hint_get_action(hint), ==, "find-file");
	g_assert_cmpstr(ai_key_hint_get_description(hint), ==, "Attach a file");
	g_assert_false(ai_key_hint_get_is_prefix(hint));
	hints_free(hints);
	g_assert_cmpint(feed(map, "C-f", TRUE, &action), ==, AI_KEY_RESULT_ACTION);
	g_assert_cmpstr(action, ==, "find-file");
	g_assert_null(ai_keymap_get_pending(map));

	expect_action(map, "C-c C-c", TRUE, "send");
	expect_action(map, "C-c C-k", TRUE, "stop");
	expect_action(map, "M-x", TRUE, "execute-command");

	/* undefined ends the sequence; C-g and ESC quit it */
	g_assert_cmpint(feed(map, "C-x C-z", TRUE, &action), ==, AI_KEY_RESULT_UNDEFINED);
	g_assert_cmpstr(action, ==, "C-x C-z");
	g_assert_null(ai_keymap_get_pending(map));
	g_assert_cmpint(feed(map, "C-x C-g", TRUE, &action), ==, AI_KEY_RESULT_QUIT);
	g_assert_cmpint(feed(map, "C-c e ESC", TRUE, &action), ==, AI_KEY_RESULT_QUIT);
	g_assert_null(ai_keymap_get_pending(map));
	expect_action(map, "C-g", TRUE, "keyboard-quit");

	/* the leader: SPC out of the composer, never while typing */
	g_assert_cmpint(feed(map, "SPC", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	g_assert_cmpint(feed(map, "SPC", FALSE, &action), ==, AI_KEY_RESULT_PENDING);
	hints = ai_keymap_dup_continuations(map, FALSE);
	hint = find_hint(hints, "b");
	g_assert_nonnull(hint);
	g_assert_true(ai_key_hint_get_is_prefix(hint));
	g_assert_null(ai_key_hint_get_action(hint));
	g_assert_cmpstr(ai_key_hint_get_description(hint), ==, "+session");
	hints_free(hints);
	g_assert_cmpint(feed(map, "b b", FALSE, &action), ==, AI_KEY_RESULT_ACTION);
	g_assert_cmpstr(action, ==, "switch-session");
	expect_action(map, "M-SPC f a", TRUE, "find-file");
	/* git is under v everywhere, and under g for Doom's fingers */
	expect_action(map, "SPC v c", FALSE, "git-commit");
	expect_action(map, "SPC g c", FALSE, "git-commit");
	expect_action(map, "M-SPC g c", TRUE, "git-commit");
	/* plain keys are text while typing */
	g_assert_cmpint(feed(map, "j", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	g_assert_cmpint(feed(map, "RET", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	g_assert_cmpint(feed(map, "TAB", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	expect_action(map, "j", FALSE, "select-next");
	expect_action(map, "g g", FALSE, "select-first");
	expect_action(map, "ESC", FALSE, "select-none");
	expect_action(map, ":", FALSE, "command-line");
	/* Shift+Tab is a chord, in every profile */
	expect_action(map, "S-TAB", TRUE, "cycle-permission-mode");

	where = ai_keymap_where_is(map, "find-file");
	g_assert_cmpstr(where, ==, "C-x C-f");
}

/* The same second key after C-c, SPC and g. */
static void
test_same_second_key(void)
{
	static const struct
	{
		const gchar *keys;
		const gchar *action;
	} cases[] = {
		{ "j", "next-waiting" }, { "y", "approve" }, { "Y", "approve-always" }, { "n", "deny" },
		{ "b c", "new-session" }, { "p p", "switch-project" }, { "s s", "search-transcript" },
		{ "e u", "rewind-files" }, { "m m", "switch-model" }, { "v t", "diff-turn" }, { "v r", "create-pr" },
		{ "a f", "fan-out" }, { "l g", "goals" }, { "x c", "compact" }, { "w v", "split-right" },
		{ "t t", "next-theme" }, { "h b", "describe-bindings" }, { "q q", "quit" }, { "d", "dashboard" }
	};
	g_autoptr(AiKeymap) doom = ai_keymap_new(AI_KEYMAP_PROFILE_DOOM, AI_KEYMAP_FRONTEND_TERMINAL);
	g_autoptr(AiKeymap) emacs = ai_keymap_new(AI_KEYMAP_PROFILE_EMACS, AI_KEYMAP_FRONTEND_TERMINAL);
	g_autoptr(AiKeymap) vim = ai_keymap_new(AI_KEYMAP_PROFILE_VIM, AI_KEYMAP_FRONTEND_TERMINAL);
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *cc = g_strconcat("C-c ", cases[i].keys, NULL);
		g_autofree gchar *spc = g_strconcat("SPC ", cases[i].keys, NULL);
		g_autofree gchar *alt = g_strconcat("M-SPC ", cases[i].keys, NULL);
		g_autofree gchar *g = g_strconcat("g ", cases[i].keys, NULL);

		expect_action(emacs, cc, TRUE, cases[i].action);
		expect_action(doom, cc, TRUE, cases[i].action);
		expect_action(doom, spc, FALSE, cases[i].action);
		expect_action(doom, alt, TRUE, cases[i].action);
		expect_action(vim, g, FALSE, cases[i].action);
		expect_action(vim, g, TRUE, NULL);
	}
}

static void
test_profiles(void)
{
	g_autoptr(AiKeymap) map = ai_keymap_new(AI_KEYMAP_PROFILE_EMACS, AI_KEYMAP_FRONTEND_DESKTOP);
	g_autofree gchar *action = NULL;
	gint profile = -1;
	gsize i;

	/* emacs: the chords, no leader and no modes */
	expect_action(map, "C-x b", TRUE, "switch-session");
	g_assert_cmpint(feed(map, "SPC", FALSE, &action), ==, AI_KEY_RESULT_PASS);
	g_assert_cmpint(feed(map, "M-SPC", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	g_assert_cmpint(feed(map, "j", FALSE, &action), ==, AI_KEY_RESULT_PASS);
	g_assert_false(ai_keymap_is_modal(map));

	/* vim: no chords */
	ai_keymap_set_profile(map, AI_KEYMAP_PROFILE_VIM);
	g_assert_true(ai_keymap_is_modal(map));
	g_assert_cmpint(feed(map, "M-x", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	g_assert_cmpint(feed(map, "C-c", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	expect_action(map, "Z Z", FALSE, "quit");
	g_object_get(map, "profile", &profile, NULL);
	g_assert_cmpint(profile, ==, AI_KEYMAP_PROFILE_VIM);

	for (i = 0; i < G_N_ELEMENTS(PROFILES); i++)
		g_assert_cmpint(ai_keymap_profile_from_string(ai_keymap_profile_to_string(PROFILES[i])), ==, PROFILES[i]);
	g_assert_cmpint(ai_keymap_profile_from_string("anything"), ==, AI_KEYMAP_PROFILE_NONE);
	g_assert_cmpint(ai_keymap_profile_from_string(NULL), ==, AI_KEYMAP_PROFILE_NONE);
	g_assert_cmpint(ai_keymap_profile_from_string("DOOM"), ==, AI_KEYMAP_PROFILE_NONE);
}

/* none: an application's shortcuts; no prefix, no leader, no letters. */
static void
test_none(void)
{
	static const gchar *const passes[] = {
		"C-c", "M-x", "SPC", "M-SPC", "j", "ESC", "C-u", "C-a", "C-e", "C-y", "RET", "TAB", "C-d"
	};
	g_autoptr(AiKeymap) window = ai_keymap_new(AI_KEYMAP_PROFILE_NONE, AI_KEYMAP_FRONTEND_DESKTOP);
	g_autoptr(AiKeymap) terminal = ai_keymap_new(AI_KEYMAP_PROFILE_NONE, AI_KEYMAP_FRONTEND_TERMINAL);
	g_autofree gchar *action = NULL;
	gsize i;

	expect_action(window, "C-P", TRUE, "execute-command");
	expect_action(window, "C-n", TRUE, "new-session");
	expect_action(window, "C-f", TRUE, "search-transcript");
	expect_action(window, "C-,", TRUE, "preferences");
	expect_action(window, "M-y", TRUE, "approve");
	g_assert_cmpint(feed(window, "C-x", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	expect_action(terminal, "C-p", TRUE, "execute-command");
	expect_action(terminal, "C-x p", TRUE, "toggle-panel");
	expect_action(terminal, "C-o", TRUE, "help");
	expect_action(terminal, "C-\\", TRUE, "dashboard");
	expect_action(terminal, "M-q", TRUE, "edit-queue");
	g_assert_cmpint(feed(terminal, "C-P", TRUE, &action), ==, AI_KEY_RESULT_PASS);
	for (i = 0; i < G_N_ELEMENTS(passes); i++)
	{
		g_assert_cmpint(feed(window, passes[i], TRUE, &action), ==, AI_KEY_RESULT_PASS);
		g_assert_cmpint(feed(terminal, passes[i], TRUE, &action), ==, AI_KEY_RESULT_PASS);
		g_assert_null(ai_keymap_get_pending(window));
	}
}

static void
test_user_bindings(void)
{
	static const gchar *const lines[] = {
		"C-c t = next-theme", "  normal:  g r = retry ", "C-x C-c = none", "C-c T = themes dracula",
		"C-= = preferences", "C-S-u=usage", "no equals sign", "C-c t =", "C-  = quit",
		NULL
	};
	g_autoptr(AiKeymap) map = ai_keymap_new(AI_KEYMAP_PROFILE_EMACS, AI_KEYMAP_FRONTEND_DESKTOP);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *action = NULL;
	guint changes = 0;
	GList *problems;

	g_signal_connect_swapped(map, "changed", G_CALLBACK(g_atomic_int_inc), &changes);
	problems = ai_keymap_set_user_bindings(map, lines);
	g_assert_cmpuint(g_list_length(problems), ==, 3);
	g_list_free_full(problems, g_free);
	g_assert_cmpuint(changes, ==, 1);
	/* "C-c t" hides the whole toggle group under it, or it would never run */
	expect_action(map, "C-c t", TRUE, "next-theme");
	expect_action(map, "g r", FALSE, "retry");
	expect_action(map, "C-c T", TRUE, "themes dracula");
	expect_action(map, "C-=", TRUE, "preferences");
	expect_action(map, "C-U", TRUE, "usage");
	g_assert_cmpint(feed(map, "C-x C-c", TRUE, &action), ==, AI_KEY_RESULT_UNDEFINED);
	g_assert_null(ai_keymap_lookup(map, AI_KEYMAP_STATE_GLOBAL, "C-x C-c"));

	/* the other way round: a longer one hides a shorter one below */
	ai_keymap_set_profile(map, AI_KEYMAP_PROFILE_NONE);
	g_assert_true(ai_keymap_bind_from_string(map, "C-f x = usage", &error));
	g_assert_no_error(error);
	g_assert_cmpint(feed(map, "C-f", TRUE, &action), ==, AI_KEY_RESULT_PENDING);
	g_assert_cmpint(feed(map, "x", TRUE, &action), ==, AI_KEY_RESULT_ACTION);

	/* the whole prefix unbound, one key of it bound again */
	ai_keymap_set_profile(map, AI_KEYMAP_PROFILE_DOOM);
	{
		static const gchar *const only[] = { "C-c = none", "C-c s = stop", "normal: SPC = none", NULL };

		g_assert_null(ai_keymap_set_user_bindings(map, only));
	}
	expect_action(map, "C-c s", TRUE, "stop");
	g_assert_cmpint(feed(map, "C-c C-c", TRUE, &action), ==, AI_KEY_RESULT_UNDEFINED);
	g_assert_cmpint(feed(map, "SPC", FALSE, &action), ==, AI_KEY_RESULT_PASS);
	expect_action(map, "M-SPC b b", TRUE, "switch-session");

	/* and all of it gone again */
	g_assert_null(ai_keymap_set_user_bindings(map, NULL));
	expect_action(map, "C-c C-c", TRUE, "send");
	expect_action(map, "SPC b b", FALSE, "switch-session");

	g_assert_false(ai_keymap_bind_from_string(map, "nonsense", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	g_clear_error(&error);
	g_assert_false(ai_keymap_bind(map, AI_KEYMAP_STATE_GLOBAL, "C-x x", "Quit Now", &error));
	g_clear_error(&error);
	g_assert_true(ai_keymap_binding_is_valid("normal: g h = help", &error));
	g_assert_false(ai_keymap_binding_is_valid(NULL, NULL));
}

/* A frontend's keys go over the profile and under the user's. */
static void
test_layers(void)
{
	static const gchar *const user[] = { "normal: j = scroll-line-down", NULL };
	g_autoptr(AiKeymap) map = ai_keymap_new(AI_KEYMAP_PROFILE_VIM, AI_KEYMAP_FRONTEND_TERMINAL);
	g_autoptr(GError) error = NULL;
	GList *hints;
	GList *all;
	g_autofree gchar *action = NULL;

	g_assert_true(ai_keymap_bind(map, AI_KEYMAP_STATE_NORMAL, "k", "frobnicate", &error));
	g_assert_true(ai_keymap_bind(map, AI_KEYMAP_STATE_NORMAL, "j", "frobnicate", &error));
	g_assert_true(ai_keymap_bind(map, AI_KEYMAP_STATE_GLOBAL, "F12 a b", "frobnicate now", &error));
	g_assert_no_error(error);
	ai_keymap_set_prefix_label(map, "F12 a", "+mine");
	expect_action(map, "k", FALSE, "frobnicate");
	g_assert_null(ai_keymap_set_user_bindings(map, user));
	expect_action(map, "j", FALSE, "scroll-line-down");
	expect_action(map, "k", FALSE, "frobnicate");
	g_assert_cmpint(feed(map, "F12", TRUE, &action), ==, AI_KEY_RESULT_PENDING);
	hints = ai_keymap_dup_continuations(map, TRUE);
	g_assert_cmpuint(g_list_length(hints), ==, 1);
	g_assert_cmpstr(ai_key_hint_get_description(hints->data), ==, "+mine");
	hints_free(hints);
	/* each binding is listed once, the user's first */
	all = ai_keymap_list_bindings(map);
	g_assert_cmpstr(ai_key_hint_get_key(all->data), ==, "j");
	g_assert_cmpint(ai_key_hint_get_state(all->data), ==, AI_KEYMAP_STATE_NORMAL);
	hints_free(all);
}

/* ── the action table ────────────────────────────────────────────────── */

/* What the specification asks for, by name: a rename breaks here. */
static const gchar *const REQUIRED[] = {
	"execute-command", "find-file", "switch-session", "switch-project", "open-project", "new-session",
	"new-session-worktree", "close-session", "rename-session", "pin-session", "snooze-session",
	"settle-session", "archive-session", "search-sessions", "search-transcript", "next-turn", "previous-turn",
	"next-session", "previous-session", "next-waiting", "select-next", "select-previous", "toggle-block",
	"copy-block", "copy-code", "quote-block", "retry", "edit-from-here", "rewind-files", "fork-session",
	"side-question", "send", "queue-message", "steer", "stop", "edit-queue", "stash-draft", "pop-stash",
	"edit-in-editor", "switch-model", "switch-provider", "switch-effort", "permission-mode",
	"cycle-permission-mode", "plan-mode", "approve", "approve-always", "deny", "answer-question",
	"review-plan", "diff-turn", "diff-uncommitted", "diff-branch", "diff-commits", "comment-on-diff",
	"git-commit", "git-push", "create-pr", "review-pr", "merge-pr", "linked-items", "issues", "worktrees",
	"worktree-clean", "project-scripts", "dev-servers", "files", "terminal", "agents", "open-agent",
	"message-agent", "fan-out", "loops", "goals", "schedules", "threads", "approvals", "providers", "usage", "context", "compact",
	"resume-at-reset", "tools", "mcp-servers", "skills", "themes", "next-theme", "preferences", "dashboard",
	"dictate", "read-aloud", "attach-window-capture", "split-right", "split-below", "other-pane",
	"close-pane", "pop-out", "toggle-sidebar", "toggle-panel", "describe-bindings", "describe-key", "help",
	"export", "copy-prompt-link", "update", "quit"
};

static void
test_table(void)
{
	g_auto(GStrv) names = ai_action_list_names();
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) slashes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint i;
	guint j;

	for (i = 0; i < G_N_ELEMENTS(REQUIRED); i++)
	{
		g_test_message("%s", REQUIRED[i]);
		g_assert_true(ai_action_is_known(REQUIRED[i]));
	}
	for (i = 0; names[i] != NULL; i++)
	{
		g_auto(GStrv) slash = ai_action_dup_slash_names(names[i]);

		g_test_message("%s", names[i]);
		g_assert_true(ai_action_name_is_valid(names[i]));
		g_assert_true(g_hash_table_add(seen, names[i]));
		g_assert_nonnull(ai_action_get_group(names[i]));
		g_assert_cmpuint(strlen(ai_action_get_description(names[i])), <=, 64);
		for (j = 0; slash[j] != NULL; j++)
		{
			g_assert_true(g_hash_table_add(slashes, g_strdup(slash[j])));
			g_assert_cmpstr(ai_action_from_slash(slash[j]), ==, names[i]);
		}
	}
	g_assert_cmpstr(ai_action_from_slash("/model"), ==, "switch-model");
	g_assert_cmpstr(ai_action_from_slash("exit"), ==, "quit");
	g_assert_null(ai_action_from_slash("nope"));
	g_assert_null(ai_action_from_slash("/"));
	g_assert_null(ai_action_from_slash(NULL));
	g_assert_null(ai_action_get_description("nope"));
	g_assert_true(ai_action_takes_count("select-next"));
	g_assert_false(ai_action_takes_count("quit"));
	g_assert_false(ai_action_name_is_valid("Bad Name"));
	g_assert_false(ai_action_name_is_valid(""));
}

/* Every built-in slash command is an action, so /help, M-x and the keys
 * cannot disagree: a new built-in needs a row in the table. */
static void
test_every_slash_is_an_action(void)
{
	g_autoptr(AiCommandSet) commands = ai_command_set_new(NULL);
	GList *list = ai_command_set_list(commands);
	GList *l;
	guint n = 0;

	for (l = list; l != NULL; l = l->next)
	{
		const gchar *name = ai_command_get_name(l->data);

		if (ai_command_get_kind(l->data) != AI_COMMAND_BUILTIN)
			continue;
		g_test_message("/%s", name);
		g_assert_nonnull(ai_action_from_slash(name));
		n++;
	}
	g_assert_cmpuint(n, >, 30);
	g_list_free_full(list, g_object_unref);
}

/* Every profile, in a window and in a terminal. */
static void
test_profiles_are_sound(void)
{
	g_auto(GStrv) names = ai_action_list_names();
	guint p;
	guint f;
	guint i;

	for (p = 0; p < G_N_ELEMENTS(PROFILES); p++)
	{
		for (f = 0; f < G_N_ELEMENTS(FRONTENDS); f++)
		{
			g_autoptr(AiKeymap) map = ai_keymap_new(PROFILES[p], FRONTENDS[f]);
			g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
			GList *conflicts = ai_keymap_dup_conflicts(map);
			GList *bindings = ai_keymap_list_bindings(map);
			GList *l;

			g_test_message("%s, frontend %u", ai_keymap_profile_to_string(PROFILES[p]), f);
			for (l = conflicts; l != NULL; l = l->next)
				g_test_message("  %s", (const gchar *)l->data);
			g_assert_null(conflicts);
			for (l = bindings; l != NULL; l = l->next)
			{
				const gchar *keys = ai_key_hint_get_key(l->data);
				const gchar *action = ai_key_hint_get_action(l->data);
				gboolean normal = ai_key_hint_get_state(l->data) == AI_KEYMAP_STATE_NORMAL;
				gchar *id = g_strdup_printf("%d %s", normal, keys);

				g_assert_true(ai_key_sequence_is_valid(keys));
				g_assert_true(ai_action_is_known(action));
				/* the terminal is offered nothing it cannot send */
				if (FRONTENDS[f] == AI_KEYMAP_FRONTEND_TERMINAL)
					g_assert_true(ai_key_sequence_is_terminal_safe(keys));
				/* one action to a sequence */
				if (g_hash_table_contains(seen, id))
					g_error("%s runs both %s and %s", keys, action, (gchar *)g_hash_table_lookup(seen, id));
				g_hash_table_insert(seen, id, g_strdup(action));
				/* and typing it runs that action and no other */
				expect_action(map, keys, !normal, action);
			}
			hints_free(bindings);

			/* a leader reaches everything that is not a motion */
			if (PROFILES[p] == AI_KEYMAP_PROFILE_NONE)
				continue;
			for (i = 0; names[i] != NULL; i++)
			{
				g_autofree gchar *where = ai_keymap_where_is(map, names[i]);
				gboolean other = g_str_has_prefix(names[i], "scroll-") || g_str_has_prefix(names[i], "select-") ||
				                 strcmp(names[i], "command-line") == 0 || strcmp(names[i], "keyboard-quit") == 0 ||
				                 strcmp(names[i], "copy-selection") == 0 || strcmp(names[i], "follow-latest") == 0 ||
				                 strcmp(names[i], "send") == 0 || strcmp(names[i], "save-transcript") == 0;

				if (where == NULL && !other)
					g_error("%s has no key in %s", names[i], ai_keymap_profile_to_string(PROFILES[p]));
			}
		}
	}
}

/* The chord and terminal columns are written for terminals: a key that
 * was dropped from one there would be a key the table only pretends to
 * have. */
static void
test_chords_reach_terminals(void)
{
	static const AiKeymapProfile profiles[] = { AI_KEYMAP_PROFILE_DOOM, AI_KEYMAP_PROFILE_EMACS, AI_KEYMAP_PROFILE_VIM };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(profiles); i++)
	{
		g_autoptr(AiKeymap) window = ai_keymap_new(profiles[i], AI_KEYMAP_FRONTEND_DESKTOP);
		g_autoptr(AiKeymap) terminal = ai_keymap_new(profiles[i], AI_KEYMAP_FRONTEND_TERMINAL);
		GList *a = ai_keymap_list_bindings(window);
		GList *b = ai_keymap_list_bindings(terminal);

		g_assert_cmpuint(g_list_length(a), ==, g_list_length(b));
		hints_free(a);
		hints_free(b);
	}
}

/* docs/keys.org names every action. Skipped when run from elsewhere. */
static void
test_documented(void)
{
	g_auto(GStrv) names = ai_action_list_names();
	g_autofree gchar *docs = NULL;
	guint i;

	if (!g_file_get_contents("docs/keys.org", &docs, NULL, NULL))
	{
		g_test_skip("not run from the source tree");
		return;
	}
	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *verbatim = g_strdup_printf("=%s=", names[i]);

		if (strstr(docs, verbatim) == NULL)
			g_error("docs/keys.org does not mention %s", names[i]);
	}
}

/* ── pickers, words ──────────────────────────────────────────────────── */

static void
test_picker(void)
{
#define P_NONE  AI_KEYMAP_PROFILE_NONE
#define P_EMACS AI_KEYMAP_PROFILE_EMACS
#define P_DOOM  AI_KEYMAP_PROFILE_DOOM
#define P_VIM   AI_KEYMAP_PROFILE_VIM
	static const struct
	{
		AiKeymapProfile  profile;
		gboolean         typing;
		const gchar     *key;
		AiPickerMove     move;
	} cases[] = {
		{ P_NONE, TRUE, "Left", AI_PICKER_MOVE_LEFT },
		{ P_NONE, TRUE, "Home", AI_PICKER_MOVE_FIRST },
		{ P_NONE, TRUE, "ESC", AI_PICKER_MOVE_CLOSE },
		{ P_NONE, TRUE, "j", AI_PICKER_MOVE_PASS },
		{ P_NONE, TRUE, "C-n", AI_PICKER_MOVE_PASS },
		{ P_NONE, TRUE, "C-g", AI_PICKER_MOVE_PASS },
		{ P_EMACS, TRUE, "C-n", AI_PICKER_MOVE_DOWN },
		{ P_EMACS, TRUE, "C-f", AI_PICKER_MOVE_RIGHT },
		{ P_EMACS, TRUE, "M-v", AI_PICKER_MOVE_PAGE_UP },
		{ P_EMACS, TRUE, "M->", AI_PICKER_MOVE_LAST },
		{ P_EMACS, TRUE, "C-g", AI_PICKER_MOVE_CLOSE },
		{ P_EMACS, TRUE, "j", AI_PICKER_MOVE_PASS },
		{ P_DOOM, FALSE, "h", AI_PICKER_MOVE_LEFT },
		{ P_DOOM, FALSE, "j", AI_PICKER_MOVE_DOWN },
		{ P_DOOM, FALSE, "G", AI_PICKER_MOVE_LAST },
		{ P_DOOM, FALSE, "C-d", AI_PICKER_MOVE_HALF_PAGE_DOWN },
		{ P_DOOM, FALSE, "C-f", AI_PICKER_MOVE_PAGE_DOWN },
		{ P_DOOM, FALSE, "/", AI_PICKER_MOVE_SEARCH },
		{ P_DOOM, FALSE, "q", AI_PICKER_MOVE_CLOSE },
		/* the leader still works over a list */
		{ P_DOOM, FALSE, "SPC", AI_PICKER_MOVE_PASS },
		{ P_DOOM, TRUE, "j", AI_PICKER_MOVE_PASS },
		{ P_DOOM, TRUE, "Left", AI_PICKER_MOVE_PASS },
		{ P_DOOM, TRUE, "C-j", AI_PICKER_MOVE_DOWN },
		{ P_DOOM, TRUE, "ESC", AI_PICKER_MOVE_BROWSE },
		{ P_VIM, FALSE, "q", AI_PICKER_MOVE_CLOSE },
		{ P_VIM, FALSE, "C-g", AI_PICKER_MOVE_PASS },
		{ P_VIM, TRUE, "ESC", AI_PICKER_MOVE_BROWSE }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(AiKeymap) map = ai_keymap_new(cases[i].profile, AI_KEYMAP_FRONTEND_TERMINAL);

		g_test_message("case %u: %s", i, cases[i].key);
		g_assert_cmpint(ai_keymap_feed_picker(map, cases[i].key, cases[i].typing), ==, cases[i].move);
	}
	for (i = 0; i < G_N_ELEMENTS(PROFILES); i++)
	{
		g_autoptr(AiKeymap) map = ai_keymap_new(PROFILES[i], AI_KEYMAP_FRONTEND_TERMINAL);
		gboolean typing;

		for (typing = FALSE; typing <= TRUE; typing++)
		{
			GList *hints = ai_keymap_dup_picker_hints(map, typing);

			g_assert_cmpint(ai_keymap_feed_picker(map, "Up", typing), ==, AI_PICKER_MOVE_UP);
			g_assert_cmpint(ai_keymap_feed_picker(map, "RET", typing), ==, AI_PICKER_MOVE_CHOOSE);
			g_assert_cmpint(ai_keymap_feed_picker(map, NULL, typing), ==, AI_PICKER_MOVE_PASS);
			g_assert_nonnull(hints);
			hints_free(hints);
		}
	}

	/* g g: the first; a g and another key is that key; a reset forgets it */
	{
		g_autoptr(AiKeymap) map = ai_keymap_new(P_VIM, AI_KEYMAP_FRONTEND_TERMINAL);

		g_assert_cmpint(ai_keymap_feed_picker(map, "g", FALSE), ==, AI_PICKER_MOVE_PENDING);
		g_assert_cmpint(ai_keymap_feed_picker(map, "g", FALSE), ==, AI_PICKER_MOVE_FIRST);
		g_assert_cmpint(ai_keymap_feed_picker(map, "g", FALSE), ==, AI_PICKER_MOVE_PENDING);
		g_assert_cmpint(ai_keymap_feed_picker(map, "j", FALSE), ==, AI_PICKER_MOVE_DOWN);
		g_assert_cmpint(ai_keymap_feed_picker(map, "g", FALSE), ==, AI_PICKER_MOVE_PENDING);
		ai_keymap_reset(map);
		g_assert_cmpint(ai_keymap_feed_picker(map, "g", FALSE), ==, AI_PICKER_MOVE_PENDING);
	}
#undef P_NONE
#undef P_EMACS
#undef P_DOOM
#undef P_VIM
}

static void
test_describe(void)
{
	static const struct
	{
		const gchar *sequence;
		const gchar *shown;
	} cases[] = {
		{ "C-f", "Ctrl+F" }, { "C-F", "Ctrl+Shift+F" }, { "C-x C-f", "Ctrl+X Ctrl+F" }, { "M-x", "Alt+X" },
		{ "SPC h b", "Space h b" }, { "F1", "F1" }, { "C--", "Ctrl+-" }, { "-", "-" }, { "G", "Shift+G" },
		{ "S-TAB", "Shift+Tab" }, { "C-Page_Down", "Ctrl+Page Down" }, { "s-x", "Super+X" }, { "", "" }, { NULL, "" }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *shown = ai_key_sequence_describe(cases[i].sequence);

		g_assert_cmpstr(shown, ==, cases[i].shown);
	}
}

/* Any keys in any order: no crash, and the pending sequence is always the
 * beginning of something. */
static void
test_random_keys(void)
{
	static const gchar *const keys[] = {
		"C-x", "C-c", "C-h", "C-g", "ESC", "SPC", "M-SPC", "g", "b", "e", "v", "a", "s", "1", "0", "RET", "TAB",
		"S-TAB", "Z", "z", "M-x", ":", "C-P", "F1", "\xc3\xa9", "\xf0\x9f\x98\x80", "C-", "", "\xff", "C-C-x",
		"Up", "DEL", "s-x", "C-M-s-F12"
	};
	guint p;
	guint i;

	for (p = 0; p < G_N_ELEMENTS(PROFILES); p++)
	{
		g_autoptr(AiKeymap) map = ai_keymap_new(PROFILES[p], AI_KEYMAP_FRONTEND_DESKTOP);

		for (i = 0; i < 4000; i++)
		{
			const gchar *key = keys[g_test_rand_int_range(0, G_N_ELEMENTS(keys))];
			gboolean typing = g_test_rand_bit();
			g_autofree gchar *action = NULL;
			AiKeyResult result = ai_keymap_feed(map, key, typing, &action);

			/* no key at all leaves everything as it was */
			if (*key == '\0')
				continue;
			g_assert_cmpint(result == AI_KEY_RESULT_PENDING, ==, ai_keymap_get_pending(map) != NULL);
			g_assert_cmpint(result == AI_KEY_RESULT_ACTION || result == AI_KEY_RESULT_UNDEFINED, ==, action != NULL);
			if (result == AI_KEY_RESULT_ACTION)
				g_assert_true(ai_action_is_known(action));
			if (result == AI_KEY_RESULT_PENDING)
			{
				GList *hints = ai_keymap_dup_continuations(map, typing);

				g_assert_nonnull(hints);
				hints_free(hints);
			}
		}
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-glib/keys/names", test_names);
	g_test_add_func("/ai-glib/keys/terminal-names", test_terminal_names);
	g_test_add_func("/ai-glib/keys/normalize", test_normalize);
	g_test_add_func("/ai-glib/keys/fuzzy", test_fuzzy);
	g_test_add_func("/ai-glib/keys/doom", test_doom);
	g_test_add_func("/ai-glib/keys/same-second-key", test_same_second_key);
	g_test_add_func("/ai-glib/keys/profiles", test_profiles);
	g_test_add_func("/ai-glib/keys/none", test_none);
	g_test_add_func("/ai-glib/keys/user-bindings", test_user_bindings);
	g_test_add_func("/ai-glib/keys/layers", test_layers);
	g_test_add_func("/ai-glib/keys/table", test_table);
	g_test_add_func("/ai-glib/keys/every-slash-is-an-action", test_every_slash_is_an_action);
	g_test_add_func("/ai-glib/keys/profiles-are-sound", test_profiles_are_sound);
	g_test_add_func("/ai-glib/keys/chords-reach-terminals", test_chords_reach_terminals);
	g_test_add_func("/ai-glib/keys/documented", test_documented);
	g_test_add_func("/ai-glib/keys/picker", test_picker);
	g_test_add_func("/ai-glib/keys/describe", test_describe);
	g_test_add_func("/ai-glib/keys/random-keys", test_random_keys);
	return g_test_run();
}
