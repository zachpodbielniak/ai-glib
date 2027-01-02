/*
 * ai-visible-text-private.h - Text somebody decides on, with nothing hidden
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private: NOT installed.  `static inline`, like ai-json-util.h.
 *
 * A person who is asked "may this run?" answers about the text on the
 * screen.  An escape sequence, a carriage return, a right-to-left override
 * or a character with no width makes the screen say something else than
 * what runs, in every frontend and however it draws.  So they are spelled
 * out here, before any frontend sees the text.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <glib.h>

G_BEGIN_DECLS

typedef enum
{
	AI_VISIBLE_PROSE   = 0,        /* line breaks, tabs and joiners are text */
	AI_VISIBLE_COMMAND = 1 << 0,   /* joiners and odd spaces are spelled out too */
	AI_VISIBLE_LINE    = 1 << 1    /* and so is a line break */
} AiVisibleFlags;

/* Whether @c is drawn as nothing, as a blank, or moves what is around it. */
static inline gboolean
ai_visible_is_hidden(gunichar c, AiVisibleFlags flags)
{
	if (c == '\n' || c == '\t')
		return (flags & AI_VISIBLE_LINE) != 0;
	if (c < 0x20 || (c >= 0x7f && c < 0xa0))
		return TRUE;
	if (c < 0xa0)
		return FALSE;

	/* Hangul fillers and the Braille blank are letters that draw nothing. */
	if (c == 0x115f || c == 0x1160 || c == 0x2800 || c == 0x3164 || c == 0xffa0 ||
	    (c >= 0xe0000 && c <= 0xe0fff))
		return TRUE;
	/* Joiners make words in Persian and Hindi, and emoji. */
	if (c == 0x200c || c == 0x200d)
		return (flags & AI_VISIBLE_COMMAND) != 0;

	switch (g_unichar_type(c))
	{
		case G_UNICODE_FORMAT:              /* bidi controls, zero width */
		case G_UNICODE_LINE_SEPARATOR:
		case G_UNICODE_PARAGRAPH_SEPARATOR:
			return TRUE;
		case G_UNICODE_SPACE_SEPARATOR:     /* a shell does not split on it */
			return (flags & AI_VISIBLE_COMMAND) != 0;
		default:
			return FALSE;
	}
}

/*
 * ai_visible_text:
 * @text: valid UTF-8
 * @changed: (out) (optional): whether something had to be spelled out
 *
 * Returns: (transfer full): @text with what would be hidden as `<U+202E>`
 */
static inline gchar *
ai_visible_text(const gchar *text, AiVisibleFlags flags, gboolean *changed)
{
	GString *out = g_string_new(NULL);
	const gchar *p;
	gboolean any = FALSE;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		/* The line end of a DOS file hides nothing. */
		if (ai_visible_is_hidden(c, flags) &&
		    !(c == '\r' && p[1] == '\n' && flags == AI_VISIBLE_PROSE))
		{
			any = TRUE;
			g_string_append_printf(out, "<U+%04X>", c);
		}
		else
		{
			/* What a NUL was turned into; see cli_line_show_nuls(). */
			any |= c == 0x2400;
			g_string_append_len(out, p, g_utf8_next_char(p) - p);
		}
	}
	if (changed != NULL)
		*changed = any;
	return g_string_free(out, FALSE);
}

G_END_DECLS
