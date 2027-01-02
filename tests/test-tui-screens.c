/*
 * test-tui-screens.c - Every size, profile and alphabet; what cannot be
 * read or must not be there; the first run; a notification
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "tui-drive.h"

/*
 * What holds for every screen: no control character came through, no line is
 * wider than the terminal, and the draft is where somebody writes.
 */
static void
check_screen(const gchar *name, guint columns)
{
	g_autofree gchar *screen = drive_screen(name);
	g_auto(GStrv) lines = g_strsplit(screen, "\n", -1);
	const gchar *p;
	guint i;

	g_assert_true(g_utf8_validate(screen, -1, NULL));
	for (p = screen; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (c == '\n' || c == '\t')
			continue;
		if (g_unichar_iscntrl(c) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069))
			g_error("U+%04X on the screen:\n%s", c, screen);
	}
	/* tmux keeps the tabs of ncurses, so only lines without one tell. */
	for (i = 0; lines[i] != NULL; i++)
		if (strchr(lines[i], '\t') == NULL)
			g_assert_cmpuint(ai_style_text_width(lines[i]), <=, columns);
}

static void
test_sizes(void)
{
	static const guint SIZES[][2] = { { 40, 12 }, { 60, 20 }, { 80, 24 }, { 100, 30 }, { 118, 36 }, { 160, 45 }, { 250, 60 } };
	static const gchar * const PROFILES[] = { "none", "doom", "emacs", "vim" };
	guint i, j;

	for (j = 0; j < G_N_ELEMENTS(PROFILES); j++)
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *text = g_strdup_printf("ui:\n  keymap: %s\n", PROFILES[j]);

		drive_begin();
		path = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "ai-glib", "config.yaml", NULL);
		drive_write(path, text, 0600);
		drive_start_sized("a", 120, 36, NULL);
		drive_reply(DRIVE_RICH);
		drive_send("a", "why does it crash?");
		drive_see("a", "the docs");
		for (i = 0; i < G_N_ELEMENTS(SIZES); i++)
		{
			g_autofree gchar *x = g_strdup_printf("%u", SIZES[i][0]);
			g_autofree gchar *y = g_strdup_printf("%u", SIZES[i][1]);
			g_autofree gchar *shot = g_strdup_printf("size-%s-%sx%s", PROFILES[j], x, y);

			g_free(drive_tmux("resize-window", "-t", "a", "-x", x, "-y", y, NULL));
			g_usleep(150000);
			drive_see("a", "╰");
			/* The end of the answer stays in view. */
			drive_see("a", "1200 in / 300 out");
			check_screen("a", SIZES[i][0]);
			drive_type("a", "still here");
			drive_see("a", "still here");
			drive_shot("a", shot);
			drive_keys("a", g_str_equal(PROFILES[j], "emacs") || g_str_equal(PROFILES[j], "doom") ? "C-c C-u" : "C-u");
			drive_gone("a", "still here");
			/* The minibuffer fits too. */
			drive_keys("a", g_str_equal(PROFILES[j], "none") ? "C-p" : "M-x");
			if (!g_str_equal(PROFILES[j], "vim"))
			{
				const gchar *prompt = g_str_equal(PROFILES[j], "none") ? "Run:" : "M-x";

				drive_see("a", prompt);
				check_screen("a", SIZES[i][0]);
				drive_keys("a", "Escape");
				drive_gone("a", "accept  ");
			}
		}
		drive_end();
	}
}

/* Too small to show a draft: said, and nothing is sent from there. */
static void
test_tiny(void)
{
	g_autofree gchar *sent = NULL;
	g_autofree gchar *path = NULL;

	drive_begin();
	drive_start_sized("a", 80, 24, NULL);
	drive_type("a", "kept");
	drive_see("a", "kept");
	g_free(drive_tmux("resize-window", "-t", "a", "-x", "20", "-y", "4", NULL));
	g_usleep(300000);
	drive_send("a", "blind");
	g_free(drive_tmux("resize-window", "-t", "a", "-x", "80", "-y", "24", NULL));
	drive_see("a", "kept");
	path = g_strconcat(drive_stub, ".in", NULL);
	sent = drive_read(path);
	g_assert_null(sent);
	drive_keys("a", "C-u");
	drive_quit("a");
	drive_end();
}

/* Wide characters, marks, a right-to-left override, escapes in an answer. */
static void
test_alphabets(void)
{
	drive_begin();
	drive_start("a", NULL);
	drive_reply("{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":"
		"\"中文的回答，很长很长。 日本語 한국어 é café\\n\\n"
		"| 名前 | 値 |\\n|---|---|\\n| 東京 | 1 |\\n\\nhidden \\u001b[2J\\u202eevil\\u202c \\u0007bell end\"}}}\n"
		"{\"type\":\"result\",\"result\":\"x\",\"sessionId\":\"s\"}\n");
	drive_send("a", "你好吗");
	drive_see("a", "中文的回答");
	drive_see("a", "東京");
	drive_see("a", "bell end");
	drive_see("a", "> 你好吗");
	check_screen("a", 130);
	drive_shot("a", "tui-cjk");
	drive_type("a", "写中文");
	drive_keys("a", "Left");
	drive_type("a", "一");
	drive_see("a", "写中一文");
	drive_keys("a", "C-u");
	drive_quit("a");
	drive_end();
}

/* Without colours everything that colour said is still said. */
static void
test_monochrome(void)
{
	g_autofree gchar *pane = NULL;

	drive_begin();
	g_setenv("DRIVE_TERM", "vt100", TRUE);
	g_setenv("NO_COLOR", "1", TRUE);
	drive_start("a", NULL);
	g_unsetenv("DRIVE_TERM");
	g_unsetenv("NO_COLOR");
	drive_says("plain");
	drive_send("a", "hello");
	drive_see("a", "plain");
	pane = drive_tmux("capture-pane", "-p", "-e", "-t", "a", NULL);
	g_assert_null(strstr(pane, "\033[3"));
	g_assert_null(strstr(pane, "38;5"));
	drive_shot("a", "tui-monochrome");
	drive_quit("a");
	drive_end();
}

/* Nothing configured: a few questions, and what was answered is kept. */
static void
test_first_run(void)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *command = NULL;
	g_autofree gchar *written = NULL;
	guint i;

	drive_begin();
	command = g_strdup_printf("env TERM=xterm-256color LC_ALL=C.UTF-8 PATH=/usr/bin '%s' --no-animation 2>/dev/null; echo \"LEFT $?\"; exec sleep 600", drive_binary);
	g_free(drive_tmux("new-session", "-d", "-s", "a", "-x", "110", "-y", "34", "-c", drive_dir, "bash", "--norc", "-c", command, NULL));
	drive_see("a", "Setup 1/");
	drive_shot("a", "tui-setup");
	check_screen("a", 110);
	/* Left: nothing is written, and it can be had again. */
	drive_keys("a", "Escape");
	drive_see("a", "setup comes back to it");
	path = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "ai-glib", "config.yaml", NULL);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	drive_keys("a", "C-c C-c");
	drive_see("a", "LEFT 0");

	/* Not asked again; asked for, and gone through: what is offered first
	 * will do. */
	g_free(drive_tmux("new-session", "-d", "-s", "b", "-x", "110", "-y", "34", "-c", drive_dir, "bash", "--norc", "-c", command, NULL));
	drive_see("b", "COMPOSE");
	g_usleep(1000000);
	drive_gone("b", "Setup 1/");
	drive_run("b", "setup");
	for (i = 1; i <= 7; i++)
	{
		g_autofree gchar *step = g_strdup_printf("Setup %u/7", i);

		drive_see("b", step);
		if (i == 2)
			drive_type("b", "grok");
		g_usleep(100000);
		drive_keys("b", "Enter");
	}
	drive_see("b", "Saved.");
	written = drive_read(path);
	g_assert_nonnull(strstr(written, "default_provider: grok-build"));
	g_assert_nonnull(strstr(written, "permission-mode:"));
	drive_see("b", "Grok Build");
	drive_end();
}

/* A session nobody looks at finishes: the configured program is told, with
 * the session and without its words. */
static void
test_notify(void)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *program = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *said = NULL;

	drive_begin();
	program = g_build_filename(drive_dir, "..", "tell", NULL);
	text = g_strdup_printf("#!/bin/bash\nprintf '%%s\\n' \"$*\" \"$(env | grep '^AI_')\" >> '%s/told'\n", drive_dir);
	drive_write(program, text, 0700);
	path = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "ai-glib", "config.yaml", NULL);
	g_free(text);
	text = g_strdup_printf("notifications:\n  finished: true\n  command:\n    - %s\n", program);
	drive_write(path, text, 0600);
	drive_start("a", NULL);
	drive_hold(TRUE);
	drive_says("secret words of the answer");
	drive_send("a", "work for a while");
	drive_see("a", "^C to stop");
	/* The terminal says that it lost the keyboard. */
	drive_type("a", "\033[O");
	g_usleep(200000);
	drive_hold(FALSE);
	drive_see("a", "secret words");
	drive_file_has("told", "work for a while");
	said = drive_read("told");
	g_assert_null(strstr(said, "secret words"));
	drive_type("a", "\033[I");
	drive_quit("a");
	drive_end();
}

int
main(int argc, char *argv[])
{
	if (!drive_init(&argc, &argv))
		return 0;
	g_test_add_func("/tui/screens/sizes", test_sizes);
	g_test_add_func("/tui/screens/tiny", test_tiny);
	g_test_add_func("/tui/screens/alphabets", test_alphabets);
	g_test_add_func("/tui/screens/monochrome", test_monochrome);
	g_test_add_func("/tui/screens/first-run", test_first_run);
	g_test_add_func("/tui/screens/notify", test_notify);
	return drive_finish();
}
