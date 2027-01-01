/*
 * ai-interaction-desk.h - Where a conversation's interactions wait
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiConversation's half of asking a person: it looks up what was allowed
 * before, adds the lasting answers a request may be given, puts what is
 * left to the front (the conversation's own AiInteractive::interaction),
 * and remembers the answer.  One desk serves a provider's requests and a
 * local tool's alike, so a frontend has one queue.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include "core/ai-approval-store.h"
#include "core/ai-interactive.h"

G_BEGIN_DECLS

typedef struct _AiInteractionDesk AiInteractionDesk;

/*
 * @opened when somebody has been asked and the answer is awaited, and
 * again, FALSE, once it is settled.
 */
typedef void (*AiDeskWatch) (AiInteraction *interaction,
                             gboolean       opened,
                             gpointer       user_data);

/* Something the transcript should say. */
typedef void (*AiDeskSay) (const gchar *text,
                           gpointer     user_data);

/* @front is borrowed: free the desk before it goes. */
AiInteractionDesk *
ai_interaction_desk_new(
	AiInteractive *front,
	AiDeskWatch    watch,
	AiDeskSay      say,
	gpointer       user_data
);

/* Withdraws nothing: whoever asked does that.  Nothing is called after. */
void
ai_interaction_desk_free(AiInteractionDesk *desk);

/* Where "always" goes; NULL offers no such answer. */
void
ai_interaction_desk_set_store(
	AiInteractionDesk *desk,
	AiApprovalStore   *store,
	const gchar       *project
);

/* The store of @from, and its project: for a branch. */
void
ai_interaction_desk_copy_store(
	AiInteractionDesk *desk,
	AiInteractionDesk *from
);

AiApprovalStore *
ai_interaction_desk_get_store(AiInteractionDesk *desk);

/*
 * Takes @interaction.  With @remembered FALSE it is always asked, and
 * only for this once: nothing was ever allowed that should let it pass.
 */
void
ai_interaction_desk_take(
	AiInteractionDesk *desk,
	AiInteraction     *interaction,
	gboolean           remembered
);

/* (transfer full) (element-type AiInteraction): asked and unanswered. */
GList *
ai_interaction_desk_list(AiInteractionDesk *desk);

G_END_DECLS
