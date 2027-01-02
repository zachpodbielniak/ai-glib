/*
 * ai-gui-palette.c - A window's colours, worked out from a theme's twelve
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <ai-glib.h>

#include "core/ai-theme.h"

#include "ai-gui-palette.h"

guint
ai_gui_palette_mix(guint a, guint b, gdouble share)
{
	guint out = 0;
	gint shift;

	for (shift = 16; shift >= 0; shift -= 8)
	{
		gdouble from = (gdouble)((a >> shift) & 255);
		gdouble to = (gdouble)((b >> shift) & 255);

		out |= (guint)(from + (to - from) * share + 0.5) << shift;
	}
	return out;
}

/* x^2.4 without libm: the library links it, but the exact curve is not
 * worth a surprise in a test's link line. */
static gdouble
channel(guint value)
{
	gdouble c = (gdouble)value / 255.0;
	gdouble x;
	gdouble root;
	gint i;

	if (c <= 0.03928)
		return c / 12.92;
	x = (c + 0.055) / 1.055;
	/* x^2.4 = x^2 * (x^2)^(1/5) */
	root = 1.0;
	for (i = 0; i < 40; i++)
		root = root - (root * root * root * root * root - x * x) / (5.0 * root * root * root * root);
	return x * x * root;
}

static gdouble
luminance(guint rgb)
{
	return 0.2126 * channel((rgb >> 16) & 255) + 0.7152 * channel((rgb >> 8) & 255) + 0.0722 * channel(rgb & 255);
}

gdouble
ai_gui_palette_contrast(guint a, guint b)
{
	gdouble first = luminance(a);
	gdouble second = luminance(b);

	return first > second ? (first + 0.05) / (second + 0.05) : (second + 0.05) / (first + 0.05);
}

guint
ai_gui_palette_readable(guint colour, guint background, guint text, gdouble contrast)
{
	gdouble share;

	for (share = 0.0; share < 1.0; share += 0.05)
	{
		guint mixed = ai_gui_palette_mix(colour, text, share);

		if (ai_gui_palette_contrast(mixed, background) >= contrast)
			return mixed;
	}
	/* a theme whose own text is too faint: black or white then */
	return ai_gui_palette_contrast(text, background) >= contrast ? text
		: luminance(background) > 0.18 ? 0x000000 : 0xffffff;
}

/* What is written on a fill of @colour. */
static guint
ink_for(guint colour, guint background, guint text)
{
	if (ai_gui_palette_contrast(background, colour) >= AI_GUI_CONTRAST_TEXT)
		return background;
	if (ai_gui_palette_contrast(text, colour) >= AI_GUI_CONTRAST_TEXT)
		return text;
	return ai_gui_palette_contrast(0x000000, colour) > ai_gui_palette_contrast(0xffffff, colour) ? 0x000000 : 0xffffff;
}

gboolean
ai_gui_palette_for_theme(const gchar *name, AiGuiPalette *out)
{
	const AiTheme *theme = ai_theme_find(name, NULL);
	guint worst;

	g_return_val_if_fail(out != NULL, FALSE);

	if (theme == NULL || ai_theme_is_native(theme))
		return FALSE;
	out->dark = ai_theme_is_dark(theme);
	out->window_bg = theme->background;
	out->window_fg = ai_gui_palette_readable(theme->text, theme->background, theme->text, AI_GUI_CONTRAST_TEXT);
	out->sidebar_bg = out->dark ? ai_gui_palette_mix(theme->background, 0x000000, 0.20)
		: ai_gui_palette_mix(theme->background, theme->surface, 0.60);
	out->card_bg = ai_gui_palette_mix(theme->background, theme->surface, out->dark ? 0.55 : 0.0);
	if (!out->dark)
		out->card_bg = ai_gui_palette_mix(theme->background, 0xffffff, 0.65);
	out->popover_bg = out->dark ? ai_gui_palette_mix(theme->background, theme->surface, 0.80)
		: ai_gui_palette_mix(theme->background, 0xffffff, 0.45);
	/* Read on the page, the list, a card and a menu: the hardest of them
	 * decides. */
	worst = out->dark ? out->popover_bg : out->sidebar_bg;
	out->window_fg = ai_gui_palette_readable(out->window_fg, worst, out->window_fg, AI_GUI_CONTRAST_TEXT);
	out->muted = ai_gui_palette_readable(theme->muted, worst, out->window_fg, AI_GUI_CONTRAST_TEXT);
	out->accent = ai_gui_palette_readable(theme->accent, worst, out->window_fg, AI_GUI_CONTRAST_TEXT);
	out->success = ai_gui_palette_readable(theme->green, worst, out->window_fg, AI_GUI_CONTRAST_TEXT);
	out->warning = ai_gui_palette_readable(theme->yellow, worst, out->window_fg, AI_GUI_CONTRAST_TEXT);
	out->error = ai_gui_palette_readable(theme->red, worst, out->window_fg, AI_GUI_CONTRAST_TEXT);
	out->accent_fg = ink_for(out->accent, out->window_bg, out->window_fg);
	out->success_fg = ink_for(out->success, out->window_bg, out->window_fg);
	out->warning_fg = ink_for(out->warning, out->window_bg, out->window_fg);
	out->error_fg = ink_for(out->error, out->window_bg, out->window_fg);
	return TRUE;
}
