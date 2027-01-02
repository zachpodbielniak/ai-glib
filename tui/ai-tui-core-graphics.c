/*
 * ai-tui-core-graphics.c - Pictures for terminals that can show them
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * After lattice's lattice-tui-images.c.
 */

#include "ai-tui-core-graphics.h"

#include <string.h>

#define CHUNK (4096)

AiTuiGraphics
ai_tui_graphics_from_reply(const gchar *reply)
{
	if (g_str_has_prefix(reply, "_Gi=31;OK"))
		return AI_TUI_GRAPHICS_KITTY;
	if (g_str_has_prefix(reply, "[?") && g_str_has_suffix(reply, "c"))
	{
		g_autofree gchar *list = g_strndup(reply + 2, strlen(reply) - 3);
		g_auto(GStrv) each = g_strsplit(list, ";", -1);
		guint i;

		/* The first is what it calls itself, not what it can do. */
		for (i = 1; i < g_strv_length(each); i++)
			if (g_str_equal(each[i], "4"))
				return AI_TUI_GRAPHICS_SIXEL;
	}
	return AI_TUI_GRAPHICS_NONE;
}

gchar *
ai_tui_kitty_send(guint id, GBytes *bytes, gboolean png, guint width, guint height)
{
	gsize size = 0, length, at;
	const guint8 *data = g_bytes_get_data(bytes, &size);
	g_autofree gchar *b64 = g_base64_encode(data, size);
	GString *out;

	length = strlen(b64);
	out = g_string_sized_new(length + length / CHUNK * 16 + 128);
	for (at = 0; at < length || at == 0; at += CHUNK)
	{
		gsize n = MIN((gsize)CHUNK, length - at);
		gboolean more = at + n < length;

		if (at > 0)
			g_string_append_printf(out, "\033_Gm=%d;", more);
		else if (png)
			g_string_append_printf(out, "\033_Ga=t,f=100,i=%u,q=2,m=%d;", id, more);
		else
			g_string_append_printf(out, "\033_Ga=t,f=32,s=%u,v=%u,i=%u,q=2,m=%d;", width, height, id, more);
		g_string_append_len(out, b64 + at, (gssize)n);
		g_string_append(out, "\033\\");
		if (length == 0)
			break;
	}
	return g_string_free(out, FALSE);
}

gchar *
ai_tui_kitty_show(guint id, gint y, gint x, guint rows, guint columns)
{
	return g_strdup_printf("\0337\033[%d;%dH\033_Ga=p,i=%u,r=%u,c=%u,C=1,q=2\033\\\0338", y + 1, x + 1, id, rows, columns);
}

static guint
cube_index(const guint8 *p)
{
	/* What is see-through is nearly always meant for a light page. */
	if (p[3] < 128)
		return 215;
	return (guint)(p[0] * 6 / 256) * 36 + (guint)(p[1] * 6 / 256) * 6 + (guint)(p[2] * 6 / 256);
}

/* One colour's row of a band, runs counted. */
static void
append_run(GString *out, gchar sixel, guint n)
{
	if (n > 3)
		g_string_append_printf(out, "!%u%c", n, sixel);
	else
		while (n-- > 0)
			g_string_append_c(out, sixel);
}

gchar *
ai_tui_sixel(const guint8 *rgba, guint width, guint height, gint y, gint x)
{
	GString *out = g_string_new(NULL);
	guint band, c;

	g_string_append_printf(out, "\0337\033[%d;%dH\033Pq\"1;1;%u;%u", y + 1, x + 1, width, height);
	for (c = 0; c < 216; c++)
		g_string_append_printf(out, "#%u;2;%u;%u;%u", c, (c / 36) * 20, ((c / 6) % 6) * 20, (c % 6) * 20);
	for (band = 0; band < height; band += 6)
	{
		gboolean used[216] = { FALSE };
		guint i, j, n = MIN(6, height - band);

		for (j = 0; j < n; j++)
			for (i = 0; i < width; i++)
				used[cube_index(rgba + ((gsize)(band + j) * width + i) * 4)] = TRUE;
		for (c = 0; c < 216; c++)
		{
			gchar last = 0;
			guint run = 0;

			if (!used[c])
				continue;
			g_string_append_printf(out, "#%u", c);
			for (i = 0; i < width; i++)
			{
				guint bits = 0;
				gchar sixel;

				for (j = 0; j < n; j++)
					if (cube_index(rgba + ((gsize)(band + j) * width + i) * 4) == c)
						bits |= 1u << j;
				sixel = (gchar)('?' + bits);
				if (sixel != last && run > 0)
				{
					append_run(out, last, run);
					run = 0;
				}
				last = sixel;
				run++;
			}
			append_run(out, last, run);
			g_string_append_c(out, '$');
		}
		g_string_append_c(out, '-');
	}
	g_string_append(out, "\033\\\0338");
	return g_string_free(out, FALSE);
}
