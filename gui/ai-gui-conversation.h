/*
 * ai-gui-conversation.h - What the window asks of the conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The window finds these without including this file (gui/ai-gui-hooks.h
 * declares them with plain pointers).  Its actions are registered by
 * ai_gui_chat_register(), a hook as well.
 */

#pragma once

/* This file has the types; the hooks have them as pointers. */
#define AI_GUI_CONVERSATION_SEAM

#include "ai-gui-chat.h"
#include "ai-gui-composer.h"

G_BEGIN_DECLS

/* Why @name cannot run now: NULL when it can, or when it is not one of the
 * conversation's. */
gchar *
ai_gui_conversation_dup_refusal(
	const gchar   *name,
	AiGuiChatView *chat,
	AiGuiComposer *composer
);

/* keyboard-quit for a pane: one thing is called off, the innermost first
 * (a recording, the completion, reading aloud, a search, the cursor).
 * %FALSE when there was nothing, and then the turn may be stopped. */
gboolean
ai_gui_conversation_quit(
	AiGuiChatView *chat,
	AiGuiComposer *composer
);

G_END_DECLS
