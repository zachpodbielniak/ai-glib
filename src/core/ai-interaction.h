/*
 * ai-interaction.h - Something an agent is waiting for a person to answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

#include "core/ai-plan.h"

G_BEGIN_DECLS

/**
 * AI_INTERACTION_ERROR:
 *
 * The error domain of an answer that was not taken.
 *
 * Since: 0.32.0
 */
#define AI_INTERACTION_ERROR (ai_interaction_error_quark())

/**
 * AiInteractionError:
 * @AI_INTERACTION_ERROR_CLOSED: it was answered already, or the turn that
 *   asked is over; the answer went nowhere
 * @AI_INTERACTION_ERROR_INVALID: the answer does not fit the question; it
 *   is still open and can be answered again
 *
 * Why an answer to an #AiInteraction was not taken.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_INTERACTION_ERROR_CLOSED,
	AI_INTERACTION_ERROR_INVALID
} AiInteractionError;

GQuark
ai_interaction_error_quark(void);

/**
 * AiInteractionKind:
 * @AI_INTERACTION_PERMISSION: may this tool call run
 * @AI_INTERACTION_QUESTION: one or more questions, with choices or free text
 * @AI_INTERACTION_PLAN: may the agent go ahead with this plan
 * @AI_INTERACTION_ELICITATION: a form an MCP server wants filled in, or a
 *   page it wants opened
 * @AI_INTERACTION_SECRET: a question whose answer must not be shown or kept
 *
 * What is being asked.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_INTERACTION_PERMISSION,
	AI_INTERACTION_QUESTION,
	AI_INTERACTION_PLAN,
	AI_INTERACTION_ELICITATION,
	AI_INTERACTION_SECRET
} AiInteractionKind;

/**
 * AiInteractionChoice:
 * @AI_INTERACTION_CHOICE_NONE: nothing was chosen
 * @AI_INTERACTION_CHOICE_ALLOW_ONCE: this call only
 * @AI_INTERACTION_CHOICE_ALLOW_SESSION: this, and the same again until the
 *   conversation ends
 * @AI_INTERACTION_CHOICE_ALLOW_ALWAYS: this, and the same again from now on
 * @AI_INTERACTION_CHOICE_DENY: not this call
 * @AI_INTERACTION_CHOICE_DENY_FEEDBACK: not this call, and here is why
 *
 * The answers a permission or a plan offers.  Only the ones an interaction
 * lists (ai_interaction_get_option()) are taken.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_INTERACTION_CHOICE_NONE,
	AI_INTERACTION_CHOICE_ALLOW_ONCE,
	AI_INTERACTION_CHOICE_ALLOW_SESSION,
	AI_INTERACTION_CHOICE_ALLOW_ALWAYS,
	AI_INTERACTION_CHOICE_DENY,
	AI_INTERACTION_CHOICE_DENY_FEEDBACK
} AiInteractionChoice;

/**
 * AiInteractionState:
 * @AI_INTERACTION_PENDING: waiting for an answer
 * @AI_INTERACTION_ANSWERED: answered
 * @AI_INTERACTION_CANCELLED: the person closed it without answering
 * @AI_INTERACTION_WITHDRAWN: nobody can answer it any more: the turn
 *   ended, its process died, or the engine took the question back
 *
 * Where an interaction has got to.  It leaves PENDING once and for good.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_INTERACTION_PENDING,
	AI_INTERACTION_ANSWERED,
	AI_INTERACTION_CANCELLED,
	AI_INTERACTION_WITHDRAWN
} AiInteractionState;

#define AI_TYPE_INTERACTION_KIND   (ai_interaction_kind_get_type())
#define AI_TYPE_INTERACTION_CHOICE (ai_interaction_choice_get_type())
#define AI_TYPE_INTERACTION_STATE  (ai_interaction_state_get_type())

GType
ai_interaction_kind_get_type(void) G_GNUC_CONST;

GType
ai_interaction_choice_get_type(void) G_GNUC_CONST;

GType
ai_interaction_state_get_type(void) G_GNUC_CONST;

/**
 * AiInteraction:
 *
 * A request an agent made of a person, and the one answer it gets.
 *
 * Since: 0.32.0
 */
#define AI_TYPE_INTERACTION (ai_interaction_get_type())
G_DECLARE_FINAL_TYPE(AiInteraction, ai_interaction, AI, INTERACTION, GObject)

/* What is asked */

AiInteractionKind
ai_interaction_get_kind(AiInteraction *self);

const gchar *
ai_interaction_get_id(AiInteraction *self);

const gchar *
ai_interaction_get_title(AiInteraction *self);

const gchar *
ai_interaction_get_detail(AiInteraction *self);

const gchar *
ai_interaction_get_source(AiInteraction *self);

const gchar *
ai_interaction_get_agent(AiInteraction *self);

const gchar *
ai_interaction_get_tool(AiInteraction *self);

const gchar *
ai_interaction_get_tool_use_id(AiInteraction *self);

const gchar *
ai_interaction_get_command(AiInteraction *self);

const gchar *
ai_interaction_get_target(AiInteraction *self);

const gchar *
ai_interaction_get_cwd(AiInteraction *self);

const gchar *
ai_interaction_get_diff(AiInteraction *self);

const gchar *
ai_interaction_get_url(AiInteraction *self);

AiPlan *
ai_interaction_get_plan(AiInteraction *self);

gchar *
ai_interaction_dup_schema(AiInteraction *self);

guint
ai_interaction_get_n_options(AiInteraction *self);

gboolean
ai_interaction_get_option(
	AiInteraction        *self,
	guint                 index,
	AiInteractionChoice  *choice,
	const gchar         **label
);

gboolean
ai_interaction_has_option(
	AiInteraction       *self,
	AiInteractionChoice  choice
);

guint
ai_interaction_get_n_questions(AiInteraction *self);

gboolean
ai_interaction_get_question(
	AiInteraction  *self,
	guint           index,
	const gchar   **header,
	const gchar   **text,
	gboolean       *multiple,
	gboolean       *free_text,
	gboolean       *secret
);

guint
ai_interaction_get_n_question_choices(
	AiInteraction *self,
	guint          index
);

gboolean
ai_interaction_get_question_choice(
	AiInteraction  *self,
	guint           index,
	guint           choice,
	const gchar   **label,
	const gchar   **description
);

/* The answer */

AiInteractionState
ai_interaction_get_state(AiInteraction *self);

AiInteractionChoice
ai_interaction_get_choice(AiInteraction *self);

const gchar *
ai_interaction_get_feedback(AiInteraction *self);

gboolean
ai_interaction_allow(
	AiInteraction        *self,
	AiInteractionChoice   choice,
	GError              **error
);

gboolean
ai_interaction_deny(
	AiInteraction  *self,
	const gchar    *feedback,
	GError        **error
);

gboolean
ai_interaction_set_answer(
	AiInteraction        *self,
	guint                 index,
	const gchar * const  *values,
	GError              **error
);

gboolean
ai_interaction_submit(
	AiInteraction  *self,
	GError        **error
);

gboolean
ai_interaction_submit_form(
	AiInteraction  *self,
	const gchar    *json,
	GError        **error
);

gboolean
ai_interaction_cancel(
	AiInteraction  *self,
	GError        **error
);

gboolean
ai_interaction_dismiss(AiInteraction *self);

G_END_DECLS
