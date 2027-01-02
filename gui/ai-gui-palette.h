/*
 * ai-gui-palette.h - A window's colours, worked out from a theme's twelve
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A theme (src/core/ai-theme.h) has a background, one raised surface, a
 * text and nine hues. A window needs more steps between them, and hues
 * that can be read as small text. No GTK: tests/test-ai-gui-theme.c
 * checks every built-in theme's contrast here.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* WCAG AA for text. */
#define AI_GUI_CONTRAST_TEXT (4.5)

/* 0xRRGGBB each. */
typedef struct
{
	gboolean dark;
	guint window_bg;
	guint window_fg;
	guint sidebar_bg;     /* a step away from the page, quieter than it */
	guint card_bg;
	guint popover_bg;
	guint muted;
	guint accent;         /* as text and as a fill */
	guint accent_fg;      /* on the fill */
	guint success;
	guint success_fg;
	guint warning;
	guint warning_fg;
	guint error;
	guint error_fg;
} AiGuiPalette;

/* FALSE for a theme without colours of its own ("terminal"). */
gboolean
ai_gui_palette_for_theme(
	const gchar  *theme,
	AiGuiPalette *out
);

/* @share of @b in @a, 0 to 1. */
guint
ai_gui_palette_mix(
	guint   a,
	guint   b,
	gdouble share
);

/* 1 to 21, as WCAG has it. */
gdouble
ai_gui_palette_contrast(
	guint a,
	guint b
);

/* @colour, moved towards @text just far enough to be read on @background. */
guint
ai_gui_palette_readable(
	guint   colour,
	guint   background,
	guint   text,
	gdouble contrast
);

G_END_DECLS
