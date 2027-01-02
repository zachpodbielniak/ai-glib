/*
 * test-tui-core-graphics.c - Pictures as a terminal takes them
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <string.h>

#include "ai-tui-core-graphics.h"

static void
test_replies(void)
{
	static const struct
	{
		const gchar   *reply;
		AiTuiGraphics  can;
	} CASES[] = {
		{ "_Gi=31;OK", AI_TUI_GRAPHICS_KITTY },
		{ "_Gi=31;ENOTSUPPORTED:no", AI_TUI_GRAPHICS_NONE },
		{ "_Gi=7;OK", AI_TUI_GRAPHICS_NONE },
		{ "[?62;4;22c", AI_TUI_GRAPHICS_SIXEL },
		{ "[?4c", AI_TUI_GRAPHICS_NONE },
		{ "[?64;14;42c", AI_TUI_GRAPHICS_NONE },
		{ "[?1;2c", AI_TUI_GRAPHICS_NONE },
		{ "[?", AI_TUI_GRAPHICS_NONE }, { "", AI_TUI_GRAPHICS_NONE }, { "_G", AI_TUI_GRAPHICS_NONE }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		g_test_message("case %u", i);
		g_assert_cmpint(ai_tui_graphics_from_reply(CASES[i].reply), ==, CASES[i].can);
	}
}

/* In pieces of at most 4096, each said to be followed or the last, and
 * together the picture: nothing else may be in an escape sequence. */
static void
test_kitty(void)
{
	static const gsize SIZES[] = { 1, 3000, 3072, 3073, 10000 };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(SIZES); i++)
	{
		g_autofree guint8 *data = g_malloc(SIZES[i]);
		g_autoptr(GBytes) bytes = NULL;
		g_autofree gchar *sent = NULL;
		g_autofree guchar *back = NULL;
		g_autoptr(GString) joined = g_string_new(NULL);
		g_auto(GStrv) parts = NULL;
		gsize length = 0, k;
		guint j;

		for (k = 0; k < SIZES[i]; k++)
			data[k] = (guint8)(k * 7);
		bytes = g_bytes_new(data, SIZES[i]);
		sent = ai_tui_kitty_send(5, bytes, TRUE, 0, 0);
		g_assert_true(g_str_has_prefix(sent, "\033_G"));
		g_assert_nonnull(strstr(sent, "i=5"));
		g_assert_nonnull(strstr(sent, "f=100"));
		/* Quiet: an answer would arrive as keys. */
		g_assert_nonnull(strstr(sent, "q=2"));
		parts = g_strsplit(sent, "\033\\", -1);
		for (j = 0; parts[j] != NULL && *parts[j] != '\0'; j++)
		{
			const gchar *payload = strchr(parts[j], ';');
			gboolean last = *parts[j + 1] == '\0';

			g_assert_nonnull(payload);
			g_assert_cmpuint(strlen(payload + 1), <=, 4096);
			if (!last)
				g_assert_nonnull(strstr(parts[j], "m=1"));
			else if (j > 0)
				g_assert_nonnull(strstr(parts[j], "m=0"));
			g_string_append(joined, payload + 1);
		}
		back = g_base64_decode(joined->str, &length);
		g_assert_cmpmem(back, length, data, SIZES[i]);
	}
}

static void
test_kitty_place(void)
{
	g_autofree gchar *shown = ai_tui_kitty_show(9, 4, 10, 6, 20);

	/* The cursor is put there, and stays: "C=1". */
	g_assert_nonnull(strstr(shown, "\033[5;11H"));
	g_assert_nonnull(strstr(shown, "i=9"));
	g_assert_nonnull(strstr(shown, "r=6"));
	g_assert_nonnull(strstr(shown, "c=20"));
}

static void
test_sixel(void)
{
	guint8 rgba[4 * 4 * 7];
	g_autofree gchar *out = NULL;
	const gchar *p;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rgba); i++)
		rgba[i] = i % 4 == 3 ? 255 : i % 4 == 0 ? 255 : 0;
	out = ai_tui_sixel(rgba, 4, 7, 2, 3);
	g_assert_nonnull(strstr(out, "\033[3;4H"));
	g_assert_nonnull(strstr(out, "\033P"));
	g_assert_nonnull(strstr(out, "\033\\"));
	/* Red is declared and two bands are drawn. */
	g_assert_nonnull(strstr(out, ";2;100;0;0"));
	g_assert_nonnull(strchr(out, '-'));
	for (p = strstr(out, "\033P") + 2; *p != '\033'; p++)
		g_assert_true(g_ascii_isprint(*p));
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/tui/graphics/replies", test_replies);
	g_test_add_func("/tui/graphics/kitty", test_kitty);
	g_test_add_func("/tui/graphics/kitty-place", test_kitty_place);
	g_test_add_func("/tui/graphics/sixel", test_sixel);
	return g_test_run();
}
