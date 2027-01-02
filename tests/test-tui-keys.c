/*
 * test-tui-keys.c - The minibuffer, which-key and the four key profiles
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "tui-drive.h"

static void
start_profile(const gchar *profile, const gchar *more)
{
	g_autofree gchar *path = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "ai-glib", "config.yaml", NULL);
	g_autofree gchar *text = g_strdup_printf("ui:\n  keymap: %s\n  which-key-delay: 150\n%s", profile, more != NULL ? more : "");

	drive_write(path, text, 0600);
	drive_start("a", NULL);
}

/* ^C while a turn runs: what stops it is on the screen, and does. */
static void
check_stop(const gchar *key, const gchar *words)
{
	drive_hold(TRUE);
	drive_send("a", "long work");
	drive_see("a", words);
	drive_keys("a", key);
	drive_gone("a", words);
	drive_hold(FALSE);
}

/* No modes: letters are text, C-c interrupts, C-p is the palette. */
static void
test_none(void)
{
	drive_begin();
	start_profile("none", NULL);
	drive_type("a", ": jk gg text");
	drive_see("a", ": jk gg text");
	drive_keys("a", "C-u");
	check_stop("C-c", "^C to stop");
	drive_keys("a", "C-x");
	drive_see("a", "toggle-panel");
	drive_shot("a", "tui-which-key");
	drive_keys("a", "Escape");
	drive_gone("a", "toggle-panel");
	drive_keys("a", "C-x p");
	drive_see("a", "Panel hidden");
	/* Nothing is bound to it: said, and not typed. */
	drive_keys("a", "C-x Z");
	drive_see("a", "C-x Z");
	drive_gone("a", "│ Z");
	drive_quit("a");
	drive_end();
}

/* Emacs: C-c is a prefix, C-g stops, M-x runs, C-x C-c leaves. */
static void
test_emacs(void)
{
	drive_begin();
	start_profile("emacs", NULL);
	check_stop("C-g", "C-g to stop");
	drive_keys("a", "C-c");
	drive_see("a", "C-c-");
	drive_shot("a", "tui-which-key-emacs");
	drive_keys("a", "C-g");
	drive_gone("a", "C-c-");
	drive_type("a", "sent by C-c C-c");
	drive_keys("a", "C-c C-c");
	drive_see("a", "very well");
	drive_keys("a", "M-x");
	drive_see("a", "M-x");
	drive_type("a", "tog panel");
	drive_see("a", "toggle-panel");
	drive_keys("a", "Enter");
	drive_see("a", "Panel hidden");
	drive_keys("a", "C-s");
	drive_type("a", "sent by");
	drive_see("a", "matching rows");
	drive_keys("a", "Escape");
	drive_keys("a", "C-x C-c");
	drive_see("a", "LEFT 0");
	drive_end();
}

/* Doom: a normal state, SPC leads, M-SPC leads while typing, : commands. */
static void
test_doom(void)
{
	drive_begin();
	start_profile("doom", NULL);
	drive_send("a", "first");
	drive_see("a", "very well");
	drive_type("a", "j is a letter here");
	drive_see("a", "j is a letter here");
	drive_keys("a", "M-Space");
	drive_see("a", "M-SPC-");
	/* The groups of what may follow. */
	drive_see("a", "session");
	drive_shot("a", "tui-which-key-doom");
	drive_keys("a", "C-g");
	drive_keys("a", "C-c C-u");
	drive_gone("a", "j is a letter");
	drive_keys("a", "Escape");
	drive_see("a", "NORMAL");
	drive_keys("a", "k");
	drive_keys("a", "Space");
	drive_see("a", "SPC-");
	drive_keys("a", "b");
	drive_see("a", "rename-session");
	drive_keys("a", "r");
	drive_see("a", "Title:");
	drive_keys("a", "C-u");
	drive_send("a", "named by leader");
	drive_see("a", "named by leader");
	drive_keys("a", ":");
	drive_type("a", "themes");
	drive_see("a", ": themes");
	drive_keys("a", "Enter");
	drive_see("a", "Theme:");
	drive_keys("a", "Escape");
	drive_keys("a", "i");
	drive_type("a", "typing again");
	drive_see("a", "typing again");
	drive_keys("a", "C-c C-u C-x C-c");
	drive_see("a", "LEFT 0");
	drive_end();
}

static void
test_vim(void)
{
	drive_begin();
	start_profile("vim", NULL);
	check_stop("C-c", "^C to stop");
	drive_send("a", "first");
	drive_see("a", "very well");
	drive_keys("a", "Escape");
	drive_see("a", "NORMAL");
	drive_keys("a", "g g");
	drive_see("a", "first");
	drive_keys("a", "/");
	drive_type("a", "first");
	drive_see("a", "matching rows");
	drive_keys("a", "Enter");
	drive_keys("a", ":");
	drive_type("a", "q");
	drive_see("a", ": q");
	drive_keys("a", "Enter");
	drive_see("a", "LEFT 0");
	drive_end();
}

/* A key of somebody's own wins, and a wrong one is said and ignored. */
static void
test_bindings(void)
{
	drive_begin();
	start_profile("none", "  bindings:\n    - C-t = toggle-sidebar\n");
	drive_keys("a", "C-t");
	drive_see("a", "Session list hidden");
	drive_quit("a");
	drive_end();
}

/* What each terminal sends for one and the same key. */
static void
test_encodings(void)
{
	static const struct
	{
		const gchar *bytes;
		const gchar *then;
	} CASES[] = {
		/* C-p: as a byte, CSI u (kitty, gst), modifyOtherKeys (xterm) */
		{ "\020", "Run:" }, { "\033[112;5u", "Run:" }, { "\033[27;5;112~", "Run:" },
		{ "\033[112:80;5:1u", "Run:" },
		/* M-m */
		{ "\033m", "Model:" }, { "\033[109;3u", "Model:" }, { "\033[27;3;109~", "Model:" },
		/* F1 */
		{ "\033OP", "Keys and actions" }, { "\033[11~", "Keys and actions" }, { "\033[P", "Keys and actions" }
	};
	guint i;

	drive_begin();
	drive_start("a", NULL);
	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		g_test_message("case %u", i);
		drive_type("a", CASES[i].bytes);
		if (i >= 7)
			drive_see("a", i == 7 ? "Keys" : "Keys");
		else
			drive_see("a", CASES[i].then);
		drive_keys("a", "Escape");
		if (i >= 7)
			drive_keys("a", "q");
		drive_gone("a", CASES[i].then);
	}
	/* A newline in the draft, in each way there is to say it. */
	drive_keys("a", "C-u");
	drive_type("a", "one\033\rtwo\033[13;2uthree\033[27;2;13~four");
	drive_see("a", "│ one ");
	drive_see("a", "│ two ");
	drive_see("a", "│ three ");
	drive_see("a", "│ four ");
	/* A release, a lone modifier and a report type nothing. */
	drive_type("a", "\033[97;1:3u\033[57441;1u\033[?62;4c\033[I\033[O");
	g_usleep(200000);
	drive_see("a", "│ four ");
	drive_keys("a", "C-u C-c");
	drive_quit("a");
	drive_end();
}

/* A theme under the cursor is looked at; leaving puts the old one back. */
static void
test_preview(void)
{
	g_autofree gchar *path = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "x", NULL);
	g_autofree gchar *mine = NULL;

	drive_begin();
	g_free(path);
	path = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "ai-glib", "themes", "sea.yaml", NULL);
	mine = g_strdup("name: \"sea-of-mine\"\ncolors:\n  background: \"#001122\"\n  text: \"#ddeeff\"\n  accent: \"#33aaff\"\n");
	drive_write(path, mine, 0600);
	drive_start("a", NULL);
	drive_see("a", "catppuccin-mocha");
	drive_run("a", "themes");
	drive_see("a", "accept  ");
	drive_type("a", "nord");
	drive_see("a", "  nord");
	drive_keys("a", "Escape");
	drive_see("a", "catppuccin-mocha");
	drive_gone("a", "  nord");
	drive_run("a", "themes");
	drive_type("a", "sea");
	drive_see("a", "sea-of-mine");
	drive_keys("a", "Enter");
	drive_see("a", "Theme: sea-of-mine");
	drive_quit("a");
	/* And it is kept. */
	drive_start("b", NULL);
	drive_see("b", "sea-of-mine");
	drive_quit("b");
	drive_end();
}

/*
 * Every action is here or says why not, and none is without a word.  A new
 * action of the library has to be given a handler or a line in NOT_HERE.
 */
static void
test_list_keys(void)
{
	static const gchar * const ABSENT[] = { "attach-window-capture", "copy-prompt-link", "import-sessions", NULL };
	static const gchar * const PROFILES[] = { "none", "doom", "emacs", "vim" };
	g_auto(GStrv) names = ai_action_list_names();
	guint i, j;

	drive_begin();
	for (j = 0; j < G_N_ELEMENTS(PROFILES); j++)
	{
		g_autofree gchar *path = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "ai-glib", "config.yaml", NULL);
		g_autofree gchar *text = g_strdup_printf("ui:\n  keymap: %s\n", PROFILES[j]);
		g_autofree gchar *out = NULL;
		const gchar *absent;

		drive_write(path, text, 0600);
		out = drive_sh("'%s' --list-keys", drive_binary);
		g_assert_nonnull(strstr(out, PROFILES[j]));
		absent = strstr(out, "\nNot in ai-tui\n");
		g_assert_nonnull(absent);
		g_assert_null(strstr(out, "not built yet"));
		for (i = 0; names[i] != NULL; i++)
		{
			g_autofree gchar *line = g_strdup_printf("\n  %s ", names[i]);
			const gchar *at = strstr(out, line);

			if (at == NULL)
				g_error("%s is not listed", names[i]);
			g_assert_cmpint(at > absent, ==, g_strv_contains(ABSENT, names[i]));
		}
	}
	drive_end();
}

int
main(int argc, char *argv[])
{
	if (!drive_init(&argc, &argv))
		return 0;
	g_test_add_func("/tui/keys/none", test_none);
	g_test_add_func("/tui/keys/emacs", test_emacs);
	g_test_add_func("/tui/keys/doom", test_doom);
	g_test_add_func("/tui/keys/vim", test_vim);
	g_test_add_func("/tui/keys/bindings", test_bindings);
	g_test_add_func("/tui/keys/encodings", test_encodings);
	g_test_add_func("/tui/keys/preview", test_preview);
	g_test_add_func("/tui/keys/list-keys", test_list_keys);
	return drive_finish();
}
