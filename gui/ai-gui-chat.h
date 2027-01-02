/*
 * ai-gui-chat.h - The transcript, on screen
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

#define AI_GUI_TYPE_CHAT_VIEW (ai_gui_chat_view_get_type())

/**
 * AiGuiChatView:
 *
 * A list of blocks with a cursor, a search and a map of its turns.
 * ::notice (text): something to tell the person.
 *
 * Its actions are in gui/ai-gui-chat-actions.c.
 */
G_DECLARE_FINAL_TYPE(AiGuiChatView, ai_gui_chat_view, AI_GUI, CHAT_VIEW,
                     GtkWidget)

GtkWidget *
ai_gui_chat_view_new(void);

void
ai_gui_chat_view_set_session(
	AiGuiChatView *self,
	AiGuiSession  *session
);

AiGuiSession *
ai_gui_chat_view_get_session(AiGuiChatView *self);

/* Shows a transcript without a session: an agent's, a side question's.
 * @directory is what paths are relative to.  The window's actions are for
 * its own conversation, so here a block can be copied, and what else a row
 * offers ("retry") comes as ::action (line). */
void
ai_gui_chat_view_set_transcript(
	AiGuiChatView *self,
	AiTranscript  *transcript,
	const gchar   *directory
);

/* ---- searching ---- */

/**
 * ai_gui_chat_view_set_search:
 * @self: a chat view
 * @needle: (nullable): what to look for
 *
 * Marks every place with @needle and goes to the nearest one before the
 * end.  Nothing is hidden: what is around a place is how it is
 * understood.  The blocks are looked through a few at a time.
 */
void
ai_gui_chat_view_set_search(
	AiGuiChatView *self,
	const gchar   *needle
);

/* To the next (1) or the one before (-1).  Words for the minibuffer's
 * note: "3 of 17", "Nothing". */
void
ai_gui_chat_view_find(
	AiGuiChatView *self,
	gint           direction
);

/* ::search-changed tells when this changed. */
gchar *
ai_gui_chat_view_dup_search_note(AiGuiChatView *self);

/* ---- moving ---- */

void
ai_gui_chat_view_scroll_to_bottom(AiGuiChatView *self);

/* Pages, half pages, lines: @pages is a share of what is on screen. */
void
ai_gui_chat_view_scroll(
	AiGuiChatView *self,
	gdouble        pages,
	gint           lines
);

/* The block the cursor is on, or %NULL. */
AiViewBlock *
ai_gui_chat_view_get_selected(AiGuiChatView *self);

void
ai_gui_chat_view_select(
	AiGuiChatView *self,
	AiViewBlock   *block
);

/* @delta blocks on; the first step starts at what is being read. */
void
ai_gui_chat_view_move(
	AiGuiChatView *self,
	gint           delta
);

/* The first (FALSE) or the last block. */
void
ai_gui_chat_view_select_end(
	AiGuiChatView *self,
	gboolean       last
);

/* @delta turns on, to where the question is. */
void
ai_gui_chat_view_move_turn(
	AiGuiChatView *self,
	gint           delta
);

void
ai_gui_chat_view_goto_turn(
	AiGuiChatView *self,
	guint          turn
);

/* %NULL without a session.  A turn's number here is its number in
 * ai_conversation_get_turn() only as long as the whole history is in the
 * transcript: use ai_conversation_find_turn(). */
AiTurnIndex *
ai_gui_chat_view_get_turns(AiGuiChatView *self);

/* ---- what is selected with the pointer ---- */

gchar *
ai_gui_chat_view_dup_selected_text(AiGuiChatView *self);

AiQuote *
ai_gui_chat_view_dup_quote(AiGuiChatView *self);

/* The context menu at the cursor, for the keyboard. */
void
ai_gui_chat_view_open_menu(AiGuiChatView *self);

void
ai_gui_chat_view_notice(
	AiGuiChatView *self,
	const gchar   *format,
	...
) G_GNUC_PRINTF(2, 3);

/* Re-render every visible row: a theme change does not invalidate the
 * colours already baked into its text. */
void
ai_gui_chat_view_restyle(AiGuiChatView *self);

void
ai_gui_chat_view_set_expanded_all(
	AiGuiChatView *self,
	gboolean       expanded
);

const gchar *
ai_gui_chat_css(void);

/* Why an action of the conversation cannot run now, for the window's
 * enabled function: NULL when it can, or when it is somebody else's. */
gchar *
ai_gui_chat_dup_refusal(
	AiGuiWindow *window,
	const gchar *name
);

G_END_DECLS
