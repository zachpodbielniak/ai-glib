/*
 * test-tui-core-input.c - Every way a terminal says a key, and clean text
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-core-input.h"
#include "ai-tui-core-text.h"

#include <string.h>

/* The names of every key in @bytes, separated by spaces. */
static gchar *
keys_of(const gchar *bytes, gsize n, gsize step)
{
	g_autoptr(AiTuiInput) input = ai_tui_input_new();
	g_autoptr(GString) out = g_string_new(NULL);
	g_auto(AiTuiEvent) event = { 0 };
	gsize at;

	for (at = 0; at < n; at += step)
	{
		ai_tui_input_feed(input, bytes + at, MIN(step, n - at));
		while (ai_tui_input_next(input, FALSE, &event))
		{
			g_string_append_printf(out, "%s%s", out->len > 0 ? " " : "",
				event.kind == AI_TUI_EVENT_KEY ? event.name : event.kind == AI_TUI_EVENT_PASTE ? "<paste>" : "<other>");
			ai_tui_event_clear(&event);
		}
	}
	while (ai_tui_input_next(input, TRUE, &event))
	{
		g_string_append_printf(out, "%s%s", out->len > 0 ? " " : "",
			event.kind == AI_TUI_EVENT_KEY ? event.name : "<other>");
		ai_tui_event_clear(&event);
	}
	g_assert_false(ai_tui_input_is_partial(input));
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static void
test_keys(void)
{
	static const struct { const gchar *bytes; const gchar *keys; } CASES[] = {
		/* plain and control */
		{ "a", "a" }, { "A", "A" }, { " ", "SPC" }, { "\r", "RET" }, { "\n", "C-j" },
		{ "\t", "TAB" }, { "\177", "DEL" }, { "\b", "C-h" }, { "\003", "C-c" }, { "\034", "C-\\" },
		{ "\035", "C-]" }, { "\033", "ESC" }, { "\xc3\xa9", "\xc3\xa9" }, { "\xe4\xb8\xad", "\xe4\xb8\xad" },
		/* Alt */
		{ "\033x", "M-x" }, { "\033\r", "M-RET" }, { "\033\003", "C-M-c" }, { "\033[", "M-[" }, { "\033O", "M-O" },
		{ "\033\033[A", "M-Up" }, { "\033]", "M-]" },
		/* arrows, both modes, and with modifiers */
		{ "\033[A", "Up" }, { "\033OA", "Up" }, { "\033[1;3A", "M-Up" }, { "\033[1;5B", "C-Down" },
		{ "\033[1;2C", "S-Right" }, { "\033[a", "S-Up" },
		/* Home and End in all their forms */
		{ "\033[H", "Home" }, { "\033[1~", "Home" }, { "\033[7~", "Home" }, { "\033OH", "Home" },
		{ "\033[F", "End" }, { "\033[4~", "End" }, { "\033[8~", "End" },
		{ "\033[3~", "Delete" }, { "\033[5~", "Page_Up" }, { "\033[6;5~", "C-Page_Down" }, { "\033[3^", "C-Delete" },
		/* function keys */
		{ "\033OP", "F1" }, { "\033[11~", "F1" }, { "\033[[A", "F1" }, { "\033[15~", "F5" }, { "\033[24~", "F12" },
		{ "\033[1;2R", "S-F3" }, { "\033[13;2~", "S-F3" },
		/* Shift+Tab: terminfo, gst, kitty, modifyOtherKeys */
		{ "\033[Z", "S-TAB" }, { "\033[1;2Z", "S-TAB" }, { "\033[9;2u", "S-TAB" }, { "\033[27;2;9~", "S-TAB" },
		/* Shift+Enter, Ctrl+Enter */
		{ "\033[13;2u", "S-RET" }, { "\033[27;2;13~", "S-RET" }, { "\033[13;5u", "C-RET" },
		/* Ctrl+C every way */
		{ "\033[99;5u", "C-c" }, { "\033[99;5:1u", "C-c" }, { "\033[99;5:2u", "C-c" }, { "\033[67;5u", "C-c" },
		{ "\033[3;5u", "C-c" }, { "\033[27;5;99~", "C-c" }, { "\033[27;5;67~", "C-c" }, { "\033[27;5;3~", "C-c" },
		/* a release says nothing */
		{ "\033[99;5:3u", "" },
		/* Alt+Q three ways */
		{ "\033q", "M-q" }, { "\033[113;3u", "M-q" }, { "\033[27;3;113~", "M-q" },
		/* kitty: Escape, and what other terminals cannot tell apart */
		{ "\033[27u", "ESC" }, { "\033[105;5u", "TAB" }, { "\033[109;5u", "RET" }, { "\033[97:65;2u", "A" },
		{ "\033[32;5u", "C-SPC" }, { "\033[57414u", "RET" }, { "\033[57441u", "" }, { "\033[57400u", "1" },
		{ "\033[112;6u", "C-P" },
		/* the keypad in application mode */
		{ "\033OM", "RET" }, { "\033Oq", "1" },
		/* several at once; and nonsense is dropped, not typed */
		{ "\030\006", "C-x C-f" }, { "\033[?1;2;4cab", "<other> a b" }, { "\033[999zq", "q" }, { "\xff" "a", "a" },
		{ "\033_Gi=31;OK\033\\x", "<other> x" }, { "\033[I\033[O", "<other> <other>" }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		gsize n = strlen(CASES[i].bytes);
		g_autofree gchar *whole = keys_of(CASES[i].bytes, n, n);
		/* However the bytes are cut, as over a slow line. */
		g_autofree gchar *split = keys_of(CASES[i].bytes, n, 1);

		if (g_strcmp0(whole, CASES[i].keys) != 0)
			g_test_message("case %u", (guint)i);
		g_assert_cmpstr(whole, ==, CASES[i].keys);
		g_assert_cmpstr(split, ==, CASES[i].keys);
	}
	{
		g_autofree gchar *nul = keys_of("\0", 1, 1);

		g_assert_cmpstr(nul, ==, "C-SPC");
	}
}

/* A terminal whose Backspace is ^H has no C-h to give. */
static void
test_erase(void)
{
	g_autoptr(AiTuiInput) input = ai_tui_input_new();
	g_auto(AiTuiEvent) event = { 0 };

	ai_tui_input_set_erase(input, 8);
	ai_tui_input_feed(input, "\b", 1);
	g_assert_true(ai_tui_input_next(input, FALSE, &event));
	g_assert_cmpstr(event.name, ==, "DEL");
}

static void
test_paste(void)
{
	g_autoptr(AiTuiInput) input = ai_tui_input_new();
	g_auto(AiTuiEvent) event = { 0 };
	const gchar *bytes = "\033[200~one\rtwo\r\nthree\033[31m\ttab \xe4\xb8\xad\033[201~x";
	gsize i;

	for (i = 0; i < strlen(bytes); i++)
	{
		ai_tui_input_feed(input, bytes + i, 1);
		if (ai_tui_input_next(input, FALSE, &event))
			break;
	}
	g_assert_cmpint(event.kind, ==, AI_TUI_EVENT_PASTE);
	/* An escape in it is text, never a key; the newlines are newlines. */
	g_assert_cmpstr(event.text, ==, "one\ntwo\nthree[31m\ttab \xe4\xb8\xad");
	ai_tui_event_clear(&event);
	ai_tui_input_feed(input, bytes + i + 1, strlen(bytes) - i - 1);
	g_assert_true(ai_tui_input_next(input, FALSE, &event));
	g_assert_cmpstr(event.name, ==, "x");
}

static void
test_mouse(void)
{
	static const struct { const gchar *bytes; gint button, x, y; gboolean pressed, moved; } CASES[] = {
		{ "\033[<0;10;5M", 1, 9, 4, TRUE, FALSE },
		{ "\033[<0;10;5m", 1, 9, 4, FALSE, FALSE },
		{ "\033[<32;11;5M", 1, 10, 4, TRUE, TRUE },
		{ "\033[<2;1;1M", 3, 0, 0, TRUE, FALSE },
		{ "\033[<64;3;4M", 4, 2, 3, TRUE, FALSE },
		{ "\033[<65;3;4M", 5, 2, 3, TRUE, FALSE },
		{ "\033[M !!", 1, 0, 0, TRUE, FALSE },
		{ "\033[<0;300;200M", 1, 299, 199, TRUE, FALSE }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		g_autoptr(AiTuiInput) input = ai_tui_input_new();
		g_auto(AiTuiEvent) event = { 0 };

		ai_tui_input_feed(input, CASES[i].bytes, strlen(CASES[i].bytes));
		g_assert_true(ai_tui_input_next(input, FALSE, &event));
		g_assert_cmpint(event.kind, ==, AI_TUI_EVENT_MOUSE);
		g_assert_cmpint(event.button, ==, CASES[i].button);
		g_assert_cmpint(event.x, ==, CASES[i].x);
		g_assert_cmpint(event.y, ==, CASES[i].y);
		g_assert_cmpint(event.pressed, ==, CASES[i].pressed);
		g_assert_cmpint(event.moved, ==, CASES[i].moved);
	}
}

/* Any bytes at all: no crash, an end, and no control character typed. */
static void
test_noise(void)
{
	guint round;

	for (round = 0; round < 3000; round++)
	{
		g_autoptr(AiTuiInput) input = ai_tui_input_new();
		g_auto(AiTuiEvent) event = { 0 };
		gchar bytes[64];
		guint i, n = (guint)g_test_rand_int_range(1, 64), events = 0;

		for (i = 0; i < n; i++)
			bytes[i] = g_test_rand_bit() ? "\033[<O;:0127~uMmP_]?$"[g_test_rand_int_range(0, 19)]
				: (gchar)g_test_rand_int_range(0, 256);
		ai_tui_input_feed(input, bytes, n);
		while (ai_tui_input_next(input, TRUE, &event))
		{
			g_assert_true(event.ch == 0 || !g_unichar_iscntrl(event.ch));
			g_assert_true(event.text == NULL || g_utf8_validate(event.text, -1, NULL));
			ai_tui_event_clear(&event);
			g_assert_cmpuint(++events, <=, 64);
		}
	}
}

static void
test_text(void)
{
	static const struct { const gchar *text; gint columns; const gchar *fitted; } CASES[] = {
		{ "hello", 5, "hello" }, { "hello", 4, "hel…" }, { "hello", 1, "…" }, { "hello", 0, "" }, { "|", 1, "|" },
		{ "a\nb\033[31mc", 20, "a b [31mc" }, { "中文字", 6, "中文字" }, { "中文字", 5, "中文…" }, { "中文字", 4, "中…" },
		{ "x\xe2\x80\xaegpj.exe", 20, "x gpj.exe" }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		g_autofree gchar *fitted = ai_tui_fit(CASES[i].text, CASES[i].columns);

		g_assert_cmpstr(fitted, ==, CASES[i].fitted);
	}
	{
		g_autofree gchar *end = ai_tui_fit_end("/home/a/b/project", 9);
		g_autofree gchar *slice = ai_tui_slice("a中b", 1, 3);
		g_autofree gchar *count = ai_tui_format_count(1000000);
		g_autofree gchar *small = ai_tui_format_count(1234);
		g_autofree gchar *age = ai_tui_format_age(1, 1 + G_GINT64_CONSTANT(7200) * G_USEC_PER_SEC);

		g_assert_cmpstr(end, ==, "…/project");
		g_assert_cmpstr(slice, ==, "中");
		g_assert_cmpstr(count, ==, "1M");
		g_assert_cmpstr(small, ==, "1.2k");
		g_assert_cmpstr(age, ==, "2h");
	}
	{
		g_autoptr(AiRenderedText) text = ai_rendered_text_new();
		guint start, len;

		ai_rendered_text_append(text, "one\n\nthree\n", AI_STYLE_DEFAULT);
		g_assert_cmpuint(ai_tui_count_lines(text), ==, 3);
		g_assert_true(ai_tui_line_range(text, 2, &start, &len));
		g_assert_cmpuint(start, ==, 5);
		g_assert_cmpuint(len, ==, 5);
		g_assert_true(ai_tui_line_range(text, 1, &start, &len));
		g_assert_cmpuint(len, ==, 0);
		g_assert_false(ai_tui_line_range(text, 3, &start, &len));
	}
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/tui/input/keys", test_keys);
	g_test_add_func("/tui/input/erase", test_erase);
	g_test_add_func("/tui/input/paste", test_paste);
	g_test_add_func("/tui/input/mouse", test_mouse);
	g_test_add_func("/tui/input/noise", test_noise);
	g_test_add_func("/tui/text", test_text);
	return g_test_run();
}
