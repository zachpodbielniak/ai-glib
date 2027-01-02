/*
 * ai-tui-core-graphics.h - Pictures for terminals that can show them
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The two protocols terminals speak, as strings: kitty's, which keeps a
 * picture under a number and shows it as often as asked, and sixel, which
 * paints it each time.  Nothing here writes to a terminal.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

typedef enum
{
	AI_TUI_GRAPHICS_NONE,
	AI_TUI_GRAPHICS_KITTY,
	AI_TUI_GRAPHICS_SIXEL
} AiTuiGraphics;

/* What to write to ask a terminal what it can do; every one answers the
 * second half. */
#define AI_TUI_GRAPHICS_QUERY "\033_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\033\\\033[c"

/* An answer, as AiTuiInput gives it ("_Gi=31;OK", "[?62;4c"). */
AiTuiGraphics
ai_tui_graphics_from_reply(const gchar *reply);

/* (transfer full): sends a PNG, or @width x @height RGBA, as picture @id. */
gchar *
ai_tui_kitty_send(guint id, GBytes *bytes, gboolean png, guint width, guint height);

/* (transfer full): shows picture @id at row @y, column @x over the cells. */
gchar *
ai_tui_kitty_show(guint id, gint y, gint x, guint rows, guint columns);

#define AI_TUI_KITTY_HIDE_ALL "\033_Ga=d,d=a,q=2\033\\"

/* (transfer full): RGBA as a sixel picture, in a cube of 216 colours. */
gchar *
ai_tui_sixel(const guint8 *rgba, guint width, guint height, gint y, gint x);

G_END_DECLS
