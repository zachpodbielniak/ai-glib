/*
 * test-actions.c - Named actions: keys, M-x, slash commands and `:`
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <ai-glib.h>
#include <string.h>

typedef struct
{
	AiMinibuffer *mb;
	AiKeymap     *map;
	AiActions    *actions;
	GString      *log;      /* "name(argument);" per action run */
	const gchar  *off;      /* this one is disabled */
	guint         freed;
} Fixture;

static void
on_run(
	AiActions   *actions,
	const gchar *name,
	const gchar *argument,
	gpointer     user_data
){
	Fixture *f = user_data;

	g_string_append_printf(f->log, "%s(%s);", name, argument != NULL ? argument : "");
}

static void
nothing(
	AiActions   *actions,
	const gchar *argument,
	gpointer     user_data
){
}

static void
on_free(gpointer data)
{
	((Fixture *)data)->freed++;
}

static gchar *
why_not(
	AiActions   *actions,
	const gchar *name,
	gpointer     user_data
){
	Fixture *f = user_data;

	return g_strcmp0(name, f->off) == 0 ? g_strdup("Nothing is running") : NULL;
}

static void
setup(
	Fixture         *f,
	AiKeymapProfile  profile
){
	static const gchar *const names[] = {
		"switch-session", "find-file", "close-pane", "quit", "export", "goto-turn", "select-last",
		"select-previous", "select-next", "new-session", "switch-model", "themes", "stop", "help",
		"rewind-files", "open-project", NULL
	};
	guint i;

	memset(f, 0, sizeof(*f));
	f->log = g_string_new(NULL);
	f->mb = ai_minibuffer_new();
	f->map = ai_keymap_new(profile, AI_KEYMAP_FRONTEND_TERMINAL);
	f->actions = ai_actions_new(f->mb, f->map);
	g_signal_connect(f->actions, "action-run", G_CALLBACK(on_run), f);
	for (i = 0; names[i] != NULL; i++)
		ai_actions_register(f->actions, names[i], NULL, NULL, nothing, f, on_free);
	ai_actions_set_enabled_func(f->actions, why_not, f, on_free);
}

static void
teardown(Fixture *f)
{
	g_clear_object(&f->actions);
	/* sixteen actions and the predicate, each once */
	g_assert_cmpuint(f->freed, ==, 17);
	g_clear_object(&f->map);
	g_clear_object(&f->mb);
	g_string_free(f->log, TRUE);
}

static void
keys(
	Fixture     *f,
	const gchar *sequence,
	gboolean     typing
){
	g_auto(GStrv) list = g_strsplit(sequence, " ", -1);
	guint i;

	for (i = 0; list[i] != NULL; i++)
		g_assert_true(ai_actions_handle_key(f->actions, list[i], typing));
}

static void
type(
	Fixture     *f,
	const gchar *text
){
	for (; *text != '\0'; text++)
	{
		gchar one[2] = { *text, '\0' };

		g_assert_true(ai_actions_handle_key(f->actions, *text == ' ' ? "SPC" : one, TRUE));
	}
}

static void
expect(
	Fixture     *f,
	const gchar *log
){
	g_assert_cmpstr(f->log->str, ==, log);
	g_string_truncate(f->log, 0);
}

static void
expect_message(
	Fixture     *f,
	const gchar *text
){
	g_assert_cmpstr(ai_minibuffer_get_message(f->mb), ==, text);
	ai_minibuffer_message(f->mb, NULL);
}

static void
test_registry(void)
{
	Fixture f;
	g_autofree gchar *reason = NULL;
	g_auto(GStrv) missing = NULL;
	g_auto(GStrv) unhandled = NULL;

	setup(&f, AI_KEYMAP_PROFILE_DOOM);
	g_assert_true(ai_actions_has(f.actions, "find-file"));
	g_assert_true(ai_actions_has(f.actions, "execute-command"));
	g_assert_false(ai_actions_has(f.actions, "git-push"));
	g_assert_false(ai_actions_has(f.actions, NULL));
	/* the words come from the table unless the frontend has its own */
	g_assert_cmpstr(ai_actions_get_description(f.actions, "find-file"), ==, "Attach a file");
	g_assert_cmpstr(ai_actions_get_group(f.actions, "find-file"), ==, "Draft");
	ai_actions_register(f.actions, "frobnicate", "Frobnicate it", "Mine", nothing, NULL, NULL);
	g_assert_cmpstr(ai_actions_get_description(f.actions, "frobnicate"), ==, "Frobnicate it");
	g_assert_cmpstr(ai_actions_get_group(f.actions, "frobnicate"), ==, "Mine");

	g_assert_true(ai_actions_run(f.actions, "find-file"));
	g_assert_true(ai_actions_run(f.actions, "  find-file   a b  "));
	expect(&f, "find-file();find-file(a b  );");
	g_assert_false(ai_actions_run(f.actions, "git-push now"));
	expect_message(&f, "git-push is not available here");
	g_assert_false(ai_actions_run(f.actions, ""));
	g_assert_false(ai_actions_run(f.actions, NULL));
	f.off = "stop";
	g_assert_false(ai_actions_run(f.actions, "stop"));
	expect_message(&f, "Nothing is running");
	g_assert_false(ai_actions_is_enabled(f.actions, "stop", &reason));
	g_assert_cmpstr(reason, ==, "Nothing is running");
	expect(&f, "");

	/* what is left to write, and what the keys ask for in vain */
	missing = ai_actions_dup_missing(f.actions);
	g_assert_true(g_strv_contains((const gchar * const *)missing, "git-push"));
	g_assert_false(g_strv_contains((const gchar * const *)missing, "find-file"));
	g_assert_true(ai_keymap_bind_from_string(f.map, "F12 = typo-here now", NULL));
	unhandled = ai_actions_dup_unhandled(f.actions);
	g_assert_cmpstr(unhandled[0], ==, "typo-here");
	g_assert_false(g_strv_contains((const gchar * const *)unhandled, "find-file"));

	ai_actions_unregister(f.actions, "frobnicate");
	g_assert_false(ai_actions_has(f.actions, "frobnicate"));
	teardown(&f);
}

static void
test_slash(void)
{
	Fixture f;

	setup(&f, AI_KEYMAP_PROFILE_NONE);
	g_assert_true(ai_actions_run_slash(f.actions, "/model opus 5"));
	g_assert_true(ai_actions_run_slash(f.actions, "exit"));
	g_assert_true(ai_actions_run_slash(f.actions, "/project ~/src"));
	/* an action's own name, which has no slash command */
	g_assert_true(ai_actions_run_slash(f.actions, "/rewind-files"));
	expect(&f, "switch-model(opus 5);quit();open-project(~/src);rewind-files();");
	/* not ours: a skill, a path, or a command of this table that this
	 * frontend does not have. Silent, so that the caller can go on */
	g_assert_false(ai_actions_run_slash(f.actions, "/my-skill now"));
	g_assert_false(ai_actions_run_slash(f.actions, "/usr/bin/env"));
	g_assert_false(ai_actions_run_slash(f.actions, "/context"));
	g_assert_false(ai_actions_run_slash(f.actions, "/"));
	g_assert_false(ai_actions_run_slash(f.actions, NULL));
	expect_message(&f, NULL);
	/* ours, but not now: said, and handled */
	f.off = "switch-model";
	g_assert_true(ai_actions_run_slash(f.actions, "/model"));
	expect_message(&f, "Nothing is running");
	expect(&f, "");
	teardown(&f);
}

static void
test_command_line(void)
{
	static const struct
	{
		const gchar *line;
		const gchar *ran;
	} cases[] = {
		{ ":w ~/chat.org", "export(~/chat.org);" }, { "w", "export();" }, { ":w!", "export();" },
		{ ":e notes", "switch-session(notes);" }, { ":b notes", "switch-session(notes);" },
		{ ":17", "goto-turn(17);" }, { ":$", "select-last();" }, { ":enew", "new-session();" },
		{ ":colo nord", "themes(nord);" }, { ":h", "help();" }, { ":qa!", "quit();" }, { ":q", "close-pane();" },
		{ ":model opus", "switch-model(opus);" }, { ":find-file x", "find-file(x);" }, { ": stop", "stop();" },
		{ ":", "" }, { "", "" }, { NULL, "" }
	};
	Fixture f;
	gsize i;

	setup(&f, AI_KEYMAP_PROFILE_VIM);
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_test_message("%s", cases[i].line != NULL ? cases[i].line : "(null)");
		g_assert_cmpint(ai_actions_run_command_line(f.actions, cases[i].line), ==, *cases[i].ran != '\0');
		expect(&f, cases[i].ran);
	}
	/* the last pane: :q leaves */
	f.off = "close-pane";
	g_assert_true(ai_actions_run_command_line(f.actions, ":q"));
	expect(&f, "quit();");
	g_assert_false(ai_actions_run_command_line(f.actions, ":frob x"));
	expect_message(&f, "Not a command: frob");
	/* known to vim, not to this frontend */
	g_assert_false(ai_actions_run_command_line(f.actions, ":vs"));
	expect_message(&f, "Not a command: vs");

	/* through the prompt: what is typed is what runs, whatever it is like */
	keys(&f, ":", FALSE);
	g_assert_cmpstr(ai_minibuffer_get_name(f.mb), ==, "command-line");
	type(&f, "w a.org");
	keys(&f, "RET", TRUE);
	expect(&f, "command-line();export(a.org);");
	/* and a candidate one goes to */
	keys(&f, ":", FALSE);
	type(&f, "select-p");
	keys(&f, "Down RET", TRUE);
	expect(&f, "command-line();select-previous();");
	teardown(&f);
}

static void
test_execute_command(void)
{
	Fixture f;
	g_auto(GStrv) recent = NULL;
	GList *list;
	const AiCandidate *first;

	setup(&f, AI_KEYMAP_PROFILE_DOOM);
	f.off = "stop";
	keys(&f, "M-x", TRUE);
	g_assert_cmpstr(ai_minibuffer_get_prompt(f.mb), ==, "M-x");
	type(&f, "find");
	first = ai_minibuffer_get_match(f.mb, 0);
	g_assert_cmpstr(ai_candidate_get_label(first), ==, "find-file");
	g_assert_cmpstr(ai_candidate_get_detail(first), ==, "Attach a file (C-x C-f)");
	keys(&f, "RET", TRUE);
	/* a name with an argument, as typed */
	keys(&f, "M-x", TRUE);
	type(&f, "themes nord");
	keys(&f, "RET", TRUE);
	expect(&f, "execute-command();find-file();execute-command();themes(nord);");

	/* those used last come first, and what cannot be done last */
	list = ai_actions_list(f.actions);
	g_assert_cmpstr(ai_candidate_get_value(list->data), ==, "themes");
	g_assert_cmpstr(ai_candidate_get_value(list->next->data), ==, "find-file");
	first = g_list_last(list)->data;
	g_assert_cmpstr(ai_candidate_get_value(first), ==, "stop");
	g_assert_cmpstr(ai_candidate_get_disabled_reason(first), ==, "Nothing is running");
	g_assert_nonnull(strstr(ai_candidate_get_detail(first), "-- Nothing is running"));
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);

	/* saved and put back */
	recent = ai_actions_dup_recent(f.actions);
	g_assert_cmpuint(g_strv_length(recent), ==, 2);
	{
		static const gchar *const saved[] = { "quit", "Not One", "quit", "help", NULL };
		g_auto(GStrv) back = NULL;

		ai_actions_set_recent(f.actions, saved);
		back = ai_actions_dup_recent(f.actions);
		g_assert_cmpuint(g_strv_length(back), ==, 2);
		g_assert_cmpstr(back[0], ==, "quit");
	}

	/* describe-bindings: what is registered, and choosing one runs it */
	keys(&f, "C-h b", TRUE);
	g_assert_cmpuint(ai_minibuffer_get_n_matches(f.mb), >, 20);
	type(&f, "C-x C-f");
	keys(&f, "RET", TRUE);
	expect(&f, "describe-bindings();find-file();");
	teardown(&f);
}

static void
test_keys(void)
{
	Fixture f;
	GList *hints;

	setup(&f, AI_KEYMAP_PROFILE_DOOM);
	/* what types is the frontend's */
	g_assert_false(ai_actions_handle_key(f.actions, "a", TRUE));
	g_assert_false(ai_actions_handle_key(f.actions, "RET", TRUE));
	g_assert_false(ai_actions_handle_key(f.actions, NULL, TRUE));
	/* a prefix shows itself and what may follow */
	keys(&f, "C-x", TRUE);
	g_assert_cmpint(ai_minibuffer_get_state(f.mb), ==, AI_MINIBUFFER_ECHO);
	g_assert_cmpstr(ai_minibuffer_get_sequence(f.mb), ==, "C-x-");
	hints = ai_minibuffer_dup_hints(f.mb);
	g_assert_nonnull(hints);
	g_list_free_full(hints, (GDestroyNotify)ai_key_hint_free);
	keys(&f, "C-f", TRUE);
	g_assert_cmpint(ai_minibuffer_get_state(f.mb), ==, AI_MINIBUFFER_HIDDEN);
	expect(&f, "find-file();");
	keys(&f, "C-x C-z", TRUE);
	expect_message(&f, "C-x C-z is undefined");
	keys(&f, "C-x C-g", TRUE);
	expect_message(&f, "Quit");
	keys(&f, "C-g C-g", TRUE);
	expect_message(&f, NULL);
	expect(&f, "keyboard-quit();keyboard-quit();");

	/* counts, out of the composer */
	keys(&f, "5 k", FALSE);
	keys(&f, "1 0", FALSE);
	g_assert_cmpstr(ai_minibuffer_get_sequence(f.mb), ==, "10-");
	keys(&f, "j k", FALSE);
	expect(&f, "select-previous(5);select-next(10);select-previous();");
	/* a count means nothing to some, and digits type in the composer */
	keys(&f, "3 SPC h h", FALSE);
	expect(&f, "help();");
	g_assert_false(ai_actions_handle_key(f.actions, "5", TRUE));
	g_assert_false(ai_actions_handle_key(f.actions, "0", FALSE));
	/* dropped with the key that has no use for it, and by C-g */
	keys(&f, "4", FALSE);
	g_assert_false(ai_actions_handle_key(f.actions, "DEL", FALSE));
	keys(&f, "k", FALSE);
	expect(&f, "select-previous();");
	keys(&f, "9", FALSE);
	ai_actions_reset(f.actions);
	g_assert_cmpint(ai_minibuffer_get_state(f.mb), ==, AI_MINIBUFFER_HIDDEN);
	keys(&f, "k", FALSE);
	expect(&f, "select-previous();");
	/* a long one stops growing */
	keys(&f, "9 9 9 9 9 9 9 9 9 9 9 9 k", FALSE);
	expect(&f, "select-previous(9999);");

	/* an argument in the binding, and the minibuffer's own paste key */
	g_assert_true(ai_keymap_bind_from_string(f.map, "F12 = themes nord", NULL));
	keys(&f, "F12 M-x", TRUE);
	g_assert_false(ai_actions_handle_key(f.actions, "C-y", TRUE));
	keys(&f, "ESC", TRUE);
	expect(&f, "themes(nord);execute-command();");
	teardown(&f);
}

static void
test_describe_key(void)
{
	Fixture f;
	g_autofree gchar *text = NULL;

	setup(&f, AI_KEYMAP_PROFILE_DOOM);
	keys(&f, "C-h k", TRUE);
	g_assert_cmpint(ai_minibuffer_get_state(f.mb), ==, AI_MINIBUFFER_ECHO);
	keys(&f, "C-x", TRUE);
	g_assert_cmpstr(ai_minibuffer_get_sequence(f.mb), ==, "Describe key: C-x-");
	keys(&f, "C-f", TRUE);
	/* described, not done */
	expect_message(&f, "C-x C-f runs find-file: Attach a file");
	expect(&f, "describe-key();");
	/* even a key that types, and then keys work again */
	keys(&f, "C-h k a", TRUE);
	expect_message(&f, "a is not bound");
	keys(&f, "C-h k C-c v p", TRUE);
	expect_message(&f, "C-c v p runs git-push, which is not available here");
	keys(&f, "C-x C-f", TRUE);
	expect(&f, "describe-key();describe-key();find-file();");

	text = ai_actions_describe_key(f.actions, "j", FALSE);
	g_assert_cmpstr(text, ==, "j runs select-next: Select the next block");
	g_free(text);
	text = ai_actions_describe_key(f.actions, "j", TRUE);
	g_assert_cmpstr(text, ==, "j is not bound");
	g_free(text);
	text = ai_actions_describe_key(f.actions, "not a key at all, no", TRUE);
	g_assert_cmpstr(text, ==, "not a key at all, no is not a key");
	teardown(&f);
}

static void
test_search_keys(void)
{
	Fixture f;
	GList *found;

	setup(&f, AI_KEYMAP_PROFILE_DOOM);
	ai_actions_register(f.actions, "frobnicate", "Frobnicate the gadget", NULL, nothing, NULL, NULL);
	ai_actions_register(f.actions, "unbound", "Another gadget, without a key", NULL, nothing, NULL, NULL);
	g_assert_true(ai_keymap_bind(f.map, AI_KEYMAP_STATE_GLOBAL, "C-M-j", "frobnicate", NULL));
	found = ai_actions_search_keys(f.actions, "gadget");
	g_assert_cmpuint(g_list_length(found), ==, 1);
	g_assert_cmpstr(ai_candidate_get_label(found->data), ==, "Frobnicate the gadget");
	g_assert_cmpstr(ai_candidate_get_detail(found->data), ==, "frobnicate");
	g_assert_cmpstr(ai_candidate_get_value(found->data), ==, "C-M-j");
	g_list_free_full(found, (GDestroyNotify)ai_candidate_free);
	/* the key itself, either way it is written */
	found = ai_actions_search_keys(f.actions, "ctrl+alt+j");
	g_assert_cmpstr(ai_candidate_get_detail(found->data), ==, "frobnicate");
	g_list_free_full(found, (GDestroyNotify)ai_candidate_free);
	found = ai_actions_search_keys(f.actions, "C-M-j");
	g_assert_cmpstr(ai_candidate_get_detail(found->data), ==, "frobnicate");
	g_list_free_full(found, (GDestroyNotify)ai_candidate_free);
	g_assert_null(ai_actions_search_keys(f.actions, ""));
	g_assert_null(ai_actions_search_keys(f.actions, NULL));
	teardown(&f);
}

/* Without a minibuffer, or a keymap, or the registry a prompt was for. */
static void
test_without(void)
{
	g_autoptr(AiActions) bare = ai_actions_new(NULL, NULL);
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_autoptr(AiKeymap) map = ai_keymap_new(AI_KEYMAP_PROFILE_EMACS, AI_KEYMAP_FRONTEND_DESKTOP);
	AiActions *actions;
	GList *list;

	g_assert_false(ai_actions_has(bare, "execute-command"));
	g_assert_false(ai_actions_handle_key(bare, "C-x", TRUE));
	g_assert_false(ai_actions_run(bare, "quit"));
	g_assert_null(ai_actions_list_bindings(bare));
	ai_actions_reset(bare);
	ai_actions_register(bare, "quit", NULL, NULL, nothing, NULL, NULL);
	list = ai_actions_list(bare);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);

	actions = ai_actions_new(mb, map);
	g_assert_true(ai_actions_run(actions, "execute-command"));
	g_clear_object(&actions);
	g_assert_true(ai_minibuffer_handle_key(mb, "RET"));
	g_assert_cmpint(ai_minibuffer_get_state(mb), ==, AI_MINIBUFFER_HIDDEN);
}

static void
test_random_keys(void)
{
	static const gchar *const list[] = {
		"C-x", "C-c", "C-f", "C-h", "k", "b", "M-x", ":", "SPC", "g", "5", "0", "j", "G", "RET", "TAB", "Down",
		"C-g", "ESC", "C-SPC", "M-RET", "h", "e", "q", "\xc3\xa9", "\xff", "C-y", "M-p", "DEL", "w", "Z"
	};
	static const AiKeymapProfile profiles[] = {
		AI_KEYMAP_PROFILE_NONE, AI_KEYMAP_PROFILE_DOOM, AI_KEYMAP_PROFILE_EMACS, AI_KEYMAP_PROFILE_VIM
	};
	guint p;
	guint i;

	for (p = 0; p < G_N_ELEMENTS(profiles); p++)
	{
		Fixture f;

		setup(&f, profiles[p]);
		f.off = "close-pane";
		for (i = 0; i < 3000; i++)
			ai_actions_handle_key(f.actions, list[g_test_rand_int_range(0, G_N_ELEMENTS(list))], g_test_rand_bit());
		teardown(&f);
	}
}

/* Somebody with desktop shortcuts is not shown Emacs's spelling, and the
 * others are; a change of profile counts at once. */
static void
test_written_for_the_profile(void)
{
	g_autoptr(AiMinibuffer) mb = ai_minibuffer_new();
	g_autoptr(AiKeymap) keymap = ai_keymap_new(AI_KEYMAP_PROFILE_NONE, AI_KEYMAP_FRONTEND_DESKTOP);
	g_autoptr(AiActions) actions = ai_actions_new(mb, keymap);
	static const struct { AiKeymapProfile profile; const gchar *prompt; const gchar *keys; const gchar *hint; } rows[] = {
		{ AI_KEYMAP_PROFILE_NONE, "Run:", "(Ctrl+Shift+P)", "Enter" },
		{ AI_KEYMAP_PROFILE_EMACS, "M-x", "(M-x)", "RET" },
		{ AI_KEYMAP_PROFILE_NONE, "Run:", "(Ctrl+Shift+P)", "Enter" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
	{
		GList *list, *l, *hints;
		gboolean found = FALSE;

		ai_keymap_set_profile(keymap, rows[i].profile);
		list = ai_actions_list(actions);
		for (l = list; l != NULL; l = l->next)
			if (g_strcmp0(ai_candidate_get_value(l->data), "execute-command") == 0)
				found = strstr(ai_candidate_get_detail(l->data), rows[i].keys) != NULL;
		g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
		g_assert_true(found);
		g_assert_true(ai_actions_run(actions, "execute-command"));
		g_assert_cmpstr(ai_minibuffer_get_prompt(mb), ==, rows[i].prompt);
		hints = ai_minibuffer_dup_hints(mb);
		g_assert_cmpstr(ai_key_hint_get_key(hints->data), ==, rows[i].hint);
		g_list_free_full(hints, (GDestroyNotify)ai_key_hint_free);
		ai_minibuffer_cancel(mb);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-glib/actions/registry", test_registry);
	g_test_add_func("/ai-glib/actions/slash", test_slash);
	g_test_add_func("/ai-glib/actions/command-line", test_command_line);
	g_test_add_func("/ai-glib/actions/execute-command", test_execute_command);
	g_test_add_func("/ai-glib/actions/keys", test_keys);
	g_test_add_func("/ai-glib/actions/describe-key", test_describe_key);
	g_test_add_func("/ai-glib/actions/search-keys", test_search_keys);
	g_test_add_func("/ai-glib/actions/without", test_without);
	g_test_add_func("/ai-glib/actions/random-keys", test_random_keys);
	g_test_add_func("/actions/written-for-the-profile", test_written_for_the_profile);
	return g_test_run();
}
