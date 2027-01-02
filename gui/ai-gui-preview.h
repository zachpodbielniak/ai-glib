/*
 * ai-gui-preview.h - Looking at what the conversation is talking about
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Nothing here opens by itself: each is what a click did.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

/* Shows a file: an image, or up to a megabyte of text.  Read off the main
 * loop; the dialog is there at once. */
void
ai_gui_preview_present_file(
	GtkWidget   *parent,
	const gchar *path
);

/* The same, at a line (1 is the first; 0 is the beginning). */
void
ai_gui_preview_present_file_at(
	GtkWidget   *parent,
	const gchar *path,
	guint        line
);

/* An attachment: zoomed with Ctrl+wheel, moved by dragging, copied,
 * saved, marked up. */
void
ai_gui_preview_present_image(
	GtkWidget      *parent,
	AiImageContent *image,
	const gchar    *name
);

/* Text that is not a file. */
void
ai_gui_preview_present_text(
	GtkWidget   *parent,
	const gchar *title,
	const gchar *text
);

/* A small picture of an attachment, or %NULL when GDK cannot read it. */
GtkWidget *
ai_gui_preview_thumbnail(
	AiImageContent *image,
	gint            size
);

G_END_DECLS
