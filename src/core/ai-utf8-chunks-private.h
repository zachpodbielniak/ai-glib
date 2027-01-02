/*
 * ai-utf8-chunks-private.h - Text out of bytes that arrive in pieces
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A pipe and a terminal hand over bytes wherever a read happened to end,
 * which can be in the middle of a character.  This holds such a beginning
 * back until the rest of it comes, so every piece handed on is whole.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <glib.h>
#include <string.h>

G_BEGIN_DECLS

/* All zero is the starting state. */
typedef struct
{
	gchar held[4];    /* the start of a character, at most 3 bytes */
	guint n_held;
} AiUtf8Chunks;

static inline void
ai_utf8_chunks_clear(AiUtf8Chunks *self)
{
	self->n_held = 0;
}

/*
 * ai_utf8_chunks_push:
 *
 * Returns: (transfer full): the whole characters there are so far, as
 *   valid UTF-8; bytes that can never be text are replaced
 */
static inline gchar *
ai_utf8_chunks_push(AiUtf8Chunks *self, const gchar *bytes, gsize length)
{
	g_autoptr(GString) all = g_string_new_len(self->held, self->n_held);
	gsize keep = 0;
	gsize i;

	if (length > 0)
		g_string_append_len(all, bytes, (gssize)length);
	self->n_held = 0;

	/* Is the end the start of a character that is not all there? */
	for (i = 1; i <= 3 && i <= all->len; i++)
	{
		guchar byte = (guchar)all->str[all->len - i];
		gsize want;

		if ((byte & 0xC0) == 0x80)
			continue;
		want = (byte & 0xE0) == 0xC0 ? 2 : (byte & 0xF0) == 0xE0 ? 3
		     : (byte & 0xF8) == 0xF0 ? 4 : 1;
		if (want > i)
			keep = i;
		break;
	}
	if (keep > 0)
	{
		memcpy(self->held, all->str + all->len - keep, keep);
		self->n_held = (guint)keep;
		g_string_truncate(all, all->len - keep);
	}
	return g_utf8_make_valid(all->str, (gssize)all->len);
}

/* Appends valid @text to @tail and keeps the last @max bytes, whole. */
static inline void
ai_utf8_append_tail(GString *tail, const gchar *text, gsize max)
{
	gsize cut;

	g_string_append(tail, text);
	if (tail->len <= max)
		return;
	cut = tail->len - max;
	while (cut < tail->len && ((guchar)tail->str[cut] & 0xC0) == 0x80)
		cut++;
	g_string_erase(tail, 0, (gssize)cut);
}

G_END_DECLS
