/*
 * ai-style-private.h - What the view layer knows about a rendering and a frontend does not
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. A block is rendered once, unwrapped, and then wrapped to
 * whatever width each frontend has. Filling words is not enough for a list
 * item (its continuation lines hang under the text), and wrong for a table
 * (its columns have to be laid out again). A *region* says so: it covers
 * whole lines of the unwrapped text, and ai_rendered_text_wrap() asks it
 * instead of filling those lines as prose.
 */
#pragma once

#ifndef AI_GLIB_COMPILATION
#error "This is a private ai-glib header."
#endif

#include "view/ai-style.h"

/*
 * Lay a region out for @width columns. Returns the lines without their
 * prefix and without a trailing newline; never NULL. @width is at least 1.
 */
typedef AiRenderedText *
(*AiLayoutFunc)(gpointer data, guint width);

void
ai_rendered_text_append_len_internal(
	AiRenderedText *self,
	const gchar    *text,
	gsize           length,
	AiStyleTag      tag
);

void
ai_rendered_text_append_range_internal(
	AiRenderedText *self,
	AiRenderedText *source,
	guint           from,
	guint           to
);

void
ai_rendered_text_add_link_internal(
	AiRenderedText *self,
	guint           start,
	guint           length,
	const gchar    *target
);

void
ai_rendered_text_add_source_internal(
	AiRenderedText *self,
	guint           start,
	guint           length,
	guint           source_start,
	guint           source_length
);

/*
 * @start to the end of the text so far is one region. @prefix (nullable)
 * begins every line after the first; the first has it already, in its
 * first @lead bytes, which are never broken. With @func the region is
 * laid out by it; without, it is filled.
 */
void
ai_rendered_text_add_region_internal(
	AiRenderedText *self,
	guint           start,
	guint           lead,
	AiRenderedText *prefix,
	AiLayoutFunc    func,
	gpointer        data,
	GDestroyNotify  destroy
);

static inline guint
ai_style_char_width(gunichar c)
{
	if (c == '\n' || g_unichar_iszerowidth(c))
		return 0;
	return g_unichar_iswide(c) ? 2 : 1;
}
