/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif
#include "view/ai-conversation.h"
#include "voice/ai-voice-responder.h"
G_BEGIN_DECLS
#define AI_TYPE_CONVERSATION_RESPONDER (ai_conversation_responder_get_type())
G_DECLARE_FINAL_TYPE(AiConversationResponder, ai_conversation_responder, AI,
					 CONVERSATION_RESPONDER, GObject)

AiConversationResponder *
ai_conversation_responder_new(AiConversation *conversation);
G_END_DECLS
