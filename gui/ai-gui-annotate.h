/*
 * ai-gui-annotate.h - Marking up a picture before it is attached
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

/* @png is the picture with the marks in it, or %NULL when it was given
 * up.  Called once. */
typedef void (*AiGuiAnnotateFunc)(
	GBytes   *png,
	gpointer  user_data
);

/* Pen, arrow, box, text, blur, crop, undo.  A blurred part is averaged
 * away in the pixels that are saved: there is nothing under it. */
void
ai_gui_annotate_present(
	GtkWidget         *parent,
	GdkTexture        *texture,
	AiGuiAnnotateFunc  done,
	gpointer           user_data
);

/* ---- the drawing, without a window (tests) ---- */

typedef enum
{
	AI_GUI_MARK_PEN,
	AI_GUI_MARK_ARROW,
	AI_GUI_MARK_BOX,
	AI_GUI_MARK_TEXT,
	AI_GUI_MARK_BLUR,
	AI_GUI_MARK_CROP
} AiGuiMarkKind;

typedef struct
{
	AiGuiMarkKind  kind;
	GArray        *points;     /* of graphene_point_t, in the picture's pixels */
	gchar         *text;
	GdkRGBA        colour;
	gdouble        width;
} AiGuiMark;

AiGuiMark *
ai_gui_mark_new(
	AiGuiMarkKind  kind,
	const GdkRGBA *colour,
	gdouble        width
);

void
ai_gui_mark_free(AiGuiMark *self);

/* A copy of @picture (ARGB32) with @marks (AiGuiMark) drawn in, cropped. */
cairo_surface_t *
ai_gui_annotate_apply(
	cairo_surface_t *picture,
	GPtrArray       *marks
);

const gchar *
ai_gui_annotate_css(void);

G_END_DECLS
