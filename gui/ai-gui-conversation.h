/*
 * ai-gui-conversation.h - What the window calls to have a conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A pane is a chat view over a composer.  The window owns the panes, the
 * keymap and the minibuffer; this is the seam between the two: the window
 * makes a pane, attaches it, and has the conversation's actions
 * registered once.  Everything an action does is done in gui/ files that
 * belong to the conversation.
 */

#pragma once

#include "ai-gui-chat.h"
#include "ai-gui-composer.h"

G_BEGIN_DECLS

/**
 * AiGuiConversationFunc:
 * @chat: (out): the chat view that has the keys
 * @composer: (out): the composer below it
 * @user_data: what was given with it
 *
 * Which pane an action is for.  Asked each time one runs, so panes may
 * come and go.
 *
 * Returns: %FALSE when no conversation is on screen
 */
typedef gboolean (*AiGuiConversationFunc)(
	AiGuiChatView **chat,
	AiGuiComposer **composer,
	gpointer        user_data
);

/* The selection, copying, turns, retry, sending, steering, the queue,
 * stashes, attachments, captures, dictation, answers and side questions.
 * The names are in docs/specs/t3-parity/notes-guichat.org. */
void
ai_gui_conversation_register_actions(
	AiActions             *actions,
	AiGuiConversationFunc  which,
	gpointer               user_data
);

/* Why @name cannot run now, for the window's own enabled function: NULL
 * when it can, or when it is not one of the conversation's. */
gchar *
ai_gui_conversation_dup_refusal(
	const gchar   *name,
	AiGuiChatView *chat,
	AiGuiComposer *composer
);

/* Joins a pane: quotations go to the composer, menus run actions. */
void
ai_gui_conversation_attach(
	AiActions     *actions,
	AiGuiChatView *chat,
	AiGuiComposer *composer
);

/* keyboard-quit for a pane: one thing is cancelled, the innermost first
 * (recording, completion, a search, the selection).  %FALSE when there
 * was nothing, and then the window may stop the turn. */
gboolean
ai_gui_conversation_quit(
	AiGuiChatView *chat,
	AiGuiComposer *composer
);

/* The stylesheet of everything in the conversation. */
const gchar *
ai_gui_conversation_css(void);

G_END_DECLS
