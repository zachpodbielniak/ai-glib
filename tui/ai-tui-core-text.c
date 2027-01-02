/*
 * ai-tui-core-text.c - Text for a screen: one line, clean, as wide as it is
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-core-text.h"

#include <string.h>

/*
 * Bidirectional overrides and isolates are format characters, not controls:
 * they let a name read as something it is not ("gpj.exe" shown backwards),
 * so they go with the controls.
 */
gboolean
ai_tui_char_is_unsafe(gunichar ch)
{
	return g_unichar_iscntrl(ch) ||
		(ch >= 0x202a && ch <= 0x202e) || (ch >= 0x2066 && ch <= 0x2069) ||
		ch == 0x2028 || ch == 0x2029;
}

gint
ai_tui_char_columns(gunichar ch)
{
	if (ai_tui_char_is_unsafe(ch))
		return 1;
	if (g_unichar_iszerowidth(ch))
		return 0;
	return g_unichar_iswide(ch) ? 2 : 1;
}

static gchar *
clean(const gchar *text, gboolean keep_lines)
{
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	GString *out = g_string_sized_new(strlen(valid));
	const gchar *p;

	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar ch = g_utf8_get_char(p);

		if (keep_lines && (ch == '\n' || ch == '\t'))
			g_string_append_c(out, (gchar)ch);
		else if (!ai_tui_char_is_unsafe(ch))
			g_string_append_len(out, p, g_utf8_next_char(p) - p);
		else if (!keep_lines)
			g_string_append_c(out, ' ');
	}
	return g_string_free(out, FALSE);
}

gchar *
ai_tui_clean_line(const gchar *text)
{
	return clean(text, FALSE);
}

gchar *
ai_tui_clean_text(const gchar *text)
{
	return clean(text, TRUE);
}

gchar *
ai_tui_fit(const gchar *text, gint columns)
{
	g_autofree gchar *line = ai_tui_clean_line(text);
	const gchar *p;
	gint used = 0;

	if (columns <= 0)
		return g_strdup("");
	if ((gint)ai_style_text_width(line) <= columns)
		return g_steal_pointer(&line);

	/* It does not fit, so one column is the ellipsis's. */
	for (p = line; *p != '\0'; p = g_utf8_next_char(p))
	{
		gint w = ai_tui_char_columns(g_utf8_get_char(p));

		if (used + w > columns - 1)
			break;
		used += w;
	}
	return g_strdup_printf("%.*s…", (gint)(p - line), line);
}

gchar *
ai_tui_fit_end(const gchar *text, gint columns)
{
	g_autofree gchar *line = ai_tui_clean_line(text);
	const gchar *p = line;
	gint width = (gint)ai_style_text_width(line);

	if (width <= columns)
		return g_steal_pointer(&line);
	if (columns <= 1)
		return g_strdup(columns == 1 ? "…" : "");
	while (*p != '\0' && width > columns - 1)
	{
		width -= ai_tui_char_columns(g_utf8_get_char(p));
		p = g_utf8_next_char(p);
	}
	return g_strconcat("…", p, NULL);
}

gchar *
ai_tui_slice(const gchar *text, gint from, gint to)
{
	GString *out = g_string_new(NULL);
	const gchar *p;
	gint col = 0;

	for (p = text != NULL ? text : ""; *p != '\0' && col < to; p = g_utf8_next_char(p))
	{
		gint w = ai_tui_char_columns(g_utf8_get_char(p));

		if (col + w > from)
			g_string_append_len(out, p, g_utf8_next_char(p) - p);
		col += w;
	}
	return g_string_free(out, FALSE);
}

gchar *
ai_tui_format_age(gint64 then_us, gint64 now_us)
{
	gint64 s = (now_us - then_us) / G_USEC_PER_SEC;

	if (then_us <= 0)
		return g_strdup("");
	if (s < 0)
		s = 0;
	if (s < 60)
		return g_strdup_printf("%ds", (gint)s);
	if (s < 3600)
		return g_strdup_printf("%dm", (gint)(s / 60));
	if (s < 86400)
		return g_strdup_printf("%dh", (gint)(s / 3600));
	if (s < 86400 * 365)
		return g_strdup_printf("%dd", (gint)(s / 86400));
	return g_strdup_printf("%dy", (gint)(s / (86400 * 365)));
}

gchar *
ai_tui_format_count(gint64 n)
{
	if (n < 1000)
		return g_strdup_printf("%" G_GINT64_FORMAT, n);
	if (n < 10000)
		return g_strdup_printf("%.1fk", (gdouble)n / 1000.0);
	if (n < 1000000)
		return g_strdup_printf("%" G_GINT64_FORMAT "k", n / 1000);
	if (n % 1000000 < 50000)
		return g_strdup_printf("%" G_GINT64_FORMAT "M", n / 1000000);
	return g_strdup_printf("%.1fM", (gdouble)n / 1000000.0);
}

gchar *
ai_tui_osc52(const gchar *text, gboolean tmux)
{
	g_autofree gchar *b64 = g_base64_encode((const guchar *)text, strlen(text));

	/* tmux itself understands OSC 52 (set-clipboard), so the plain form is
	 * what it wants; the passthrough is for a tmux told to keep out of it. */
	if (tmux)
		return g_strdup_printf("\033]52;c;%s\a\033Ptmux;\033\033]52;c;%s\a\033\\", b64, b64);
	return g_strdup_printf("\033]52;c;%s\a", b64);
}

void
ai_tui_append_cell(AiRenderedText *out, const gchar *text, gint columns, AiStyleTag tag)
{
	g_autofree gchar *fitted = ai_tui_fit(text, columns);
	gint pad = columns - (gint)ai_style_text_width(fitted);

	ai_rendered_text_append(out, fitted, tag);
	if (pad > 0)
	{
		g_autofree gchar *space = g_strnfill((gsize)pad, ' ');

		ai_rendered_text_append(out, space, AI_STYLE_DEFAULT);
	}
}

gboolean
ai_tui_line_range(AiRenderedText *rendered, guint line, guint *start, guint *len)
{
	const gchar *text = ai_rendered_text_get_text(rendered);
	const gchar *p = text;
	const gchar *end;

	while (line > 0)
	{
		p = strchr(p, '\n');
		if (p == NULL)
			return FALSE;
		p++;
		line--;
	}
	if (*p == '\0' && p != text)
		return FALSE;
	end = strchr(p, '\n');
	*start = (guint)(p - text);
	*len = end != NULL ? (guint)(end - p) : (guint)strlen(p);
	return TRUE;
}

guint
ai_tui_count_lines(AiRenderedText *rendered)
{
	const gchar *p = ai_rendered_text_get_text(rendered);
	guint n = 0;

	while (*p != '\0')
	{
		const gchar *end = strchr(p, '\n');

		n++;
		if (end == NULL)
			break;
		p = end + 1;
	}
	return n;
}
