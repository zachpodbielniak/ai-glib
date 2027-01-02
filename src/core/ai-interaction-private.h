/*
 * ai-interaction-private.h - Building an AiInteraction, and hearing its answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Whoever asks (a provider's parser, AiConversation for a local tool)
 * builds the request with the functions here, sets a resolver, and only
 * then shows it to anybody.  Nothing here is called after that.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <json-glib/json-glib.h>

#include "core/ai-interaction.h"

G_BEGIN_DECLS

/* The texts of a request.  Each is copied, made valid UTF-8 and bounded. */
typedef enum
{
	AI_INTERACTION_TEXT_TITLE,
	AI_INTERACTION_TEXT_DETAIL,
	AI_INTERACTION_TEXT_SOURCE,
	AI_INTERACTION_TEXT_AGENT,
	AI_INTERACTION_TEXT_TOOL,
	AI_INTERACTION_TEXT_TOOL_USE_ID,
	AI_INTERACTION_TEXT_COMMAND,
	AI_INTERACTION_TEXT_TARGET,
	AI_INTERACTION_TEXT_CWD,
	AI_INTERACTION_TEXT_DIFF,
	AI_INTERACTION_TEXT_URL,
	AI_INTERACTION_TEXT_DEFINITION,  /* digest of the tool's definition */
	AI_INTERACTION_N_TEXTS
} AiInteractionText;

AiInteraction *
ai_interaction_new_internal(AiInteractionKind kind);

void
ai_interaction_set_text_internal(
	AiInteraction     *self,
	AiInteractionText  which,
	const gchar       *text
);

/* @engine_id is the engine's own name for the option, if it has one. */
void
ai_interaction_add_option_internal(
	AiInteraction       *self,
	AiInteractionChoice  choice,
	const gchar         *label,
	const gchar         *engine_id
);

const gchar *
ai_interaction_definition_internal(AiInteraction *self);

const gchar *
ai_interaction_option_id_internal(
	AiInteraction       *self,
	AiInteractionChoice  choice
);

/* Returns the new question's index.  A secret one makes the kind SECRET. */
guint
ai_interaction_add_question_internal(
	AiInteraction *self,
	const gchar   *id,
	const gchar   *header,
	const gchar   *text,
	gboolean       multiple,
	gboolean       free_text,
	gboolean       secret
);

void
ai_interaction_add_question_choice_internal(
	AiInteraction *self,
	guint          index,
	const gchar   *label,
	const gchar   *description
);

const gchar *
ai_interaction_question_id_internal(AiInteraction *self, guint index);

/* The answers, secrets included: for the reply the engine gets only. */
const gchar * const *
ai_interaction_answer_internal(AiInteraction *self, guint index);

void
ai_interaction_set_plan_internal(AiInteraction *self, AiPlan *plan);

void
ai_interaction_set_schema_internal(AiInteraction *self, JsonNode *schema);

/* The form as it was submitted, or NULL. */
JsonNode *
ai_interaction_form_internal(AiInteraction *self);

/*
 * Set by whoever must never have the request remembered: it asks for more
 * than the command or file it shows (a network grant, extra permissions).
 */
void
ai_interaction_set_unrepeatable_internal(AiInteraction *self);

gboolean
ai_interaction_is_unrepeatable_internal(AiInteraction *self);

/*
 * Where the file it names, or the directory it runs in, really is: looked
 * up once, on a worker, before anybody is asked.  The first answer stays.
 * %NULL, and "" from the getter, is a link to nowhere.
 */
void
ai_interaction_set_real_internal(AiInteraction *self, const gchar *real);

/* Returns: (transfer none) (nullable) */
const gchar *
ai_interaction_real_internal(AiInteraction *self);

/*
 * Called once, on whatever thread answered, when the interaction leaves
 * PENDING by an answer or a cancel -- never when it is withdrawn.
 */
typedef void (*AiInteractionResolver) (AiInteraction *interaction,
                                       gpointer       user_data);

void
ai_interaction_set_resolver_internal(
	AiInteraction         *self,
	AiInteractionResolver  resolver,
	gpointer               user_data,
	GDestroyNotify         destroy
);

/*
 * Runs @func on @context: at once when this thread is the one turning it,
 * and as an idle there otherwise.  Not g_main_context_invoke(), which
 * runs @func on the *calling* thread whenever the default context happens
 * to be free, however wrong a thread that is for it.
 */
static inline void
ai_interaction_invoke_internal(
	GMainContext   *context,
	GSourceFunc     func,
	gpointer        data,
	GDestroyNotify  destroy
){
	GSource *idle;

	if (g_main_context_is_owner(context))
	{
		func(data);
		if (destroy != NULL)
			destroy(data);
		return;
	}
	idle = g_idle_source_new();
	g_source_set_priority(idle, G_PRIORITY_DEFAULT);
	g_source_set_callback(idle, func, data, destroy);
	g_source_attach(idle, context);
	g_source_unref(idle);
}

/*
 * Nobody can answer it any more.  Returns FALSE when it was answered
 * already.  The resolver is dropped, not called.
 */
gboolean
ai_interaction_withdraw_internal(AiInteraction *self);

/*
 * Whether @path, followed through every link there is today, is inside
 * @directory and not in a .git.  FALSE when that cannot be said.  Blocking.
 */
gboolean
ai_approval_path_is_beneath_internal(
	const gchar *path,
	const gchar *directory
);

G_END_DECLS
