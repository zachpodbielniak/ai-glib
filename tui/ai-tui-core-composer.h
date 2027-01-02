/*
 * ai-tui-core-composer.h - The draft: its text, its cursor, its history
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Toolkit-free.  @cursor is a byte offset that never falls inside a
 * character.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

typedef struct
{
	GString   *text;
	guint      cursor;
	GPtrArray *history;
	gint       history_at;       /* -1: a new line */
	gchar     *history_draft;    /* what was being written before looking back */
	gchar     *killed;
	gchar     *suggestion;       /* an offered next prompt, shown while empty */
} AiTuiComposer;

void
ai_tui_composer_init(AiTuiComposer *self);

void
ai_tui_composer_clear(AiTuiComposer *self);

void
ai_tui_composer_set(AiTuiComposer *self, const gchar *text);

void
ai_tui_composer_insert(AiTuiComposer *self, const gchar *text);

gboolean
ai_tui_composer_is_blank(AiTuiComposer *self);

/* Remembers @line for Up, unless it is the one before. */
void
ai_tui_composer_remember(AiTuiComposer *self, const gchar *line);

/*
 * One editing key by its name.  FALSE when it is not one.  Up and Down
 * move between lines and, at the first and the last, through the history.
 */
gboolean
ai_tui_composer_key(AiTuiComposer *self, const gchar *key);

/*
 * (transfer full): the draft wrapped to @width, styled as the input
 * pipeline will read it: /commands and @mentions.  The cursor's line and
 * column come back.
 */
AiRenderedText *
ai_tui_composer_layout(AiTuiComposer *self, gint width, guint *cursor_line, guint *cursor_column);

G_END_DECLS
