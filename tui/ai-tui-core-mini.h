/*
 * ai-tui-core-mini.h - The minibuffer as lines over the bottom rows
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Toolkit-free: what is where, and in which style.  AiMinibuffer decides
 * everything else.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

typedef enum
{
	AI_TUI_MINI_MATCH,       /* match: its index; a click chooses it */
	AI_TUI_MINI_NOTE,
	AI_TUI_MINI_STATUS,      /* the prompt and what is typed, a message */
	AI_TUI_MINI_HINTS
} AiTuiMiniLineKind;

typedef struct
{
	AiTuiMiniLineKind  kind;
	gint               match;
	gboolean           selected;
	AiRenderedText    *text;
} AiTuiMiniLine;

void
ai_tui_mini_line_free(AiTuiMiniLine *line);

/*
 * (transfer full) (element-type AiTuiMiniLine): top to bottom, at most
 * @max_rows of them; empty when there is nothing to show.  @hidden: what
 * is typed is a secret, and shows as dots.  @cursor_line is -1 unless a
 * prompt is open.
 */
GPtrArray *
ai_tui_mini_layout(AiMinibuffer *minibuffer, guint width, guint max_rows, gboolean hidden,
                   gint *cursor_line, gint *cursor_column);

G_END_DECLS
