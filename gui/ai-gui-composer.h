/*
 * ai-gui-composer.h - The input area: text, attachments and completion
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"
#include "ai-gui-session.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_COMPOSER (ai_gui_composer_get_type())

G_DECLARE_FINAL_TYPE(AiGuiComposer, ai_gui_composer, AI_GUI, COMPOSER,
                     GtkWidget)

GtkWidget *
ai_gui_composer_new(void);

/**
 * ai_gui_composer_set_session:
 * @self: a composer
 * @session: (nullable): the session being typed into
 *
 * Switching sessions swaps the draft as well as the completion context:
 * a half-written prompt belongs to the conversation it was aimed at, and
 * carrying it to the next one is how it gets sent to the wrong model.
 */
void
ai_gui_composer_set_session(
	AiGuiComposer *self,
	AiGuiSession  *session
);

AiGuiSession *
ai_gui_composer_get_session(AiGuiComposer *self);

/**
 * ai_gui_composer_take_text:
 * @self: a composer
 *
 * Returns: (transfer full): the buffer's contents, and empties it
 */
gchar *
ai_gui_composer_take_text(AiGuiComposer *self);

/**
 * ai_gui_composer_take_images:
 * @self: a composer
 *
 * What was attached, as #AiContentBlock: pictures, documents and texts,
 * in the form the provider takes.  Ready by the time ::submit comes.
 *
 * Returns: (transfer full) (element-type AiContentBlock): the blocks
 */
GList *
ai_gui_composer_take_images(AiGuiComposer *self);

/* ---- attachments ---- */

/* Bytes that are not a file: a capture, a paste. */
void
ai_gui_composer_attach_bytes(
	AiGuiComposer *self,
	GBytes        *bytes,
	const gchar   *name
);

/* What was sent once, to be sent again: pictures and documents. */
void
ai_gui_composer_attach_blocks(
	AiGuiComposer *self,
	GList         *blocks
);

guint
ai_gui_composer_get_n_attachments(AiGuiComposer *self);

/* ---- sending ---- */

/* What Enter does (@alternate: what the other key does). */
void
ai_gui_composer_send(
	AiGuiComposer *self,
	gboolean       alternate
);

/* Puts @text into the running turn; queued when nobody would take it. */
void
ai_gui_composer_steer(
	AiGuiComposer *self,
	const gchar   *text
);

/* The draft into the running turn where somebody takes words, whatever
 * Enter does. */
void
ai_gui_composer_send_into_turn(AiGuiComposer *self);

/* Queues the draft whatever Enter does. */
void
ai_gui_composer_queue(AiGuiComposer *self);

/* What Enter does during a turn, for every composer: a word of
 * ai_config_get_while_busy(). */
void
ai_gui_composer_set_while_busy(const gchar *word);

/* Whether what ::submit is about shall not wait for the end of the turn:
 * once, for whoever sends it. */
gboolean
ai_gui_composer_take_interrupt(AiGuiComposer *self);

/* ---- the draft ---- */

/* Aside, and back: the newest first.  Each conversation has its own. */
gboolean
ai_gui_composer_stash(AiGuiComposer *self);

gboolean
ai_gui_composer_pop_stash(AiGuiComposer *self);

/* Any of them, by its place in the list; the draft takes its place. */
gboolean
ai_gui_composer_take_stash(
	AiGuiComposer *self,
	guint          index
);

/* (transfer container) (element-type utf8): newest first, from the
 * conversation's record. */
GList *
ai_gui_composer_list_stashes(AiGuiSession *session);

/* A quotation of an answer at the cursor, and room for a comment. */
void
ai_gui_composer_quote(
	AiGuiComposer *self,
	AiQuote       *quote
);

/* Escape: the innermost thing that can be called off.  %FALSE: nothing. */
gboolean
ai_gui_composer_quit(AiGuiComposer *self);

/* The requests above the box (gui/ai-gui-interaction.h) and the
 * microphone in it (gui/ai-gui-voice.h). */
GtkWidget *
ai_gui_composer_get_dock(AiGuiComposer *self);

GtkWidget *
ai_gui_composer_get_dictation(AiGuiComposer *self);

/* The files that secrets were put in go with the program: at quitting. */
void
ai_gui_composer_forget_secrets(void);

const gchar *
ai_gui_composer_css(void);

void
ai_gui_composer_set_text(
	AiGuiComposer *self,
	const gchar   *text
);

gchar *
ai_gui_composer_get_text(AiGuiComposer *self);

void
ai_gui_composer_insert(
	AiGuiComposer *self,
	const gchar   *text
);

/**
 * ai_gui_composer_paste_image:
 * @self: a composer
 *
 * Attaches an image from the desktop clipboard.
 *
 * Bound to Ctrl+V, but only when the clipboard actually holds one: a
 * text paste has to stay a text paste.
 */
void
ai_gui_composer_paste_image(AiGuiComposer *self);

void
ai_gui_composer_attach_file(
	AiGuiComposer *self,
	GFile         *file
);

void
ai_gui_composer_focus(AiGuiComposer *self);

void
ai_gui_composer_set_busy(
	AiGuiComposer *self,
	gboolean       busy
);

/**
 * ai_gui_composer_get_selected_provider:
 * @self: a composer
 *
 * The provider the next question should go to.
 *
 * Returns: (transfer none) (nullable): a canonical provider name
 */
const gchar *
ai_gui_composer_get_selected_provider(AiGuiComposer *self);

/**
 * ai_gui_composer_get_selected_model:
 * @self: a composer
 *
 * Returns: (transfer none) (nullable): the model id, or %NULL for the
 *   provider's own default
 */
const gchar *
ai_gui_composer_get_selected_model(AiGuiComposer *self);

/**
 * ai_gui_composer_sync_model:
 * @self: a composer
 *
 * Re-reads the session's provider and model into the pickers.
 *
 * Called after a switch that did not come from the pickers — the
 * preferences dialog, or a restored session — so the two controls never
 * disagree about which model the next question goes to.
 */
void
ai_gui_composer_sync_model(AiGuiComposer *self);

G_END_DECLS
