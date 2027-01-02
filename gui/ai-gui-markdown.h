/*
 * ai-gui-markdown.h - Prose as widgets: tables, code, lists, pictures
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiMarkupDoc says what each part is; this makes a widget of it.  No text
 * of a model is ever handed to Pango as markup: every label is plain text
 * with attributes made from the library's spans.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_MARKDOWN (ai_gui_markdown_get_type())

/**
 * AiGuiMarkdown:
 *
 * ::open-file (path, line): a file in the text was chosen; the path as it
 * is written.
 * ::notice (text): something to tell the person.
 * ::selection-changed: some text was selected with the pointer, or no
 * longer is.
 */
G_DECLARE_FINAL_TYPE(AiGuiMarkdown, ai_gui_markdown, AI_GUI, MARKDOWN, GtkWidget)

GtkWidget *
ai_gui_markdown_new(void);

/* Parts that did not change keep their widgets: a stream of deltas
 * redraws its last paragraph, and a selection above it stays. */
void
ai_gui_markdown_set_text(
	AiGuiMarkdown *self,
	const gchar   *text
);

/* The answer the text is from, so that code has a language server's colours
 * once they have come; %NULL for text that is no answer.  Call it after
 * ai_gui_markdown_set_text(), and again when the block changed. */
void
ai_gui_markdown_set_block(
	AiGuiMarkdown   *self,
	AiViewTextBlock *block
);

/* What is relative in the text is relative to this. */
void
ai_gui_markdown_set_directory(
	AiGuiMarkdown *self,
	const gchar   *directory
);

/* The theme changed: every attribute again. */
void
ai_gui_markdown_restyle(AiGuiMarkdown *self);

/* What is selected, as bytes of the source.  A selection is in one label:
 * paragraphs that follow each other share one. */
gboolean
ai_gui_markdown_get_selection(
	AiGuiMarkdown *self,
	guint         *out_start,
	guint         *out_len
);

/* What is selected, as it is drawn. */
gchar *
ai_gui_markdown_dup_selected_text(AiGuiMarkdown *self);

/* The needle of a search, marked in every part, or NULL. */
void
ai_gui_markdown_set_needle(
	AiGuiMarkdown *self,
	const gchar   *needle
);

/* ---- shared with the other rows ---- */

/* A label for text that is not ours: plain, selectable, wrapping. */
GtkWidget *
ai_gui_text_label_new(gboolean monospace);

/* A card for code: a bar with what it is, wrap and copy, and the text
 * below it, scrolling sideways. */
GtkWidget *
ai_gui_code_card_new(
	const gchar    *title,
	AiRenderedText *rendered,
	const gchar    *copy_text
);

/* @child in something that scrolls sideways and is exactly as tall as the
 * child is at the width it gets.  (A scrolled window alone asks for the
 * height of the narrowest it could be.) */
GtkWidget *
ai_gui_side_scroller_new(GtkWidget *child);

/* The same, and no taller than @most: then it scrolls both ways. */
GtkWidget *
ai_gui_bounded_scroller_new(
	GtkWidget *child,
	gint       most
);

/* Shows where @target goes, next to @x, @y of @widget, and opens it only
 * when that is chosen. */
void
ai_gui_link_ask(
	GtkWidget   *widget,
	gdouble      x,
	gdouble      y,
	const gchar *target
);

/* "Copied", beside the thing that was copied from. */
void
ai_gui_copy(
	GtkWidget   *widget,
	const gchar *text
);

/* Background attributes over every place @needle is in @text. */
void
ai_gui_mark_needle(
	PangoAttrList *attributes,
	const gchar   *text,
	const gchar   *needle
);

G_END_DECLS
