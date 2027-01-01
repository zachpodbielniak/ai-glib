/*
 * ai-plan.h - What an agent says it is going to do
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

G_BEGIN_DECLS

/**
 * AiPlanStepStatus:
 * @AI_PLAN_STEP_PENDING: not begun
 * @AI_PLAN_STEP_IN_PROGRESS: being done
 * @AI_PLAN_STEP_COMPLETED: done
 *
 * How far one step of an #AiPlan has got.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_PLAN_STEP_PENDING,
	AI_PLAN_STEP_IN_PROGRESS,
	AI_PLAN_STEP_COMPLETED
} AiPlanStepStatus;

#define AI_TYPE_PLAN_STEP_STATUS (ai_plan_step_status_get_type())

GType
ai_plan_step_status_get_type(void) G_GNUC_CONST;

const gchar *
ai_plan_step_status_to_string(AiPlanStepStatus status);

/**
 * AiPlan:
 *
 * A plan as data: the text the agent wrote, and the steps it listed, with
 * how far each has got.  Either may be empty.
 *
 * Since: 0.32.0
 */
#define AI_TYPE_PLAN (ai_plan_get_type())
G_DECLARE_FINAL_TYPE(AiPlan, ai_plan, AI, PLAN, GObject)

AiPlan *
ai_plan_new(
	const gchar *id,
	const gchar *text,
	gboolean     proposal
);

void
ai_plan_add_step(
	AiPlan           *self,
	const gchar      *text,
	AiPlanStepStatus  status
);

const gchar *
ai_plan_get_id(AiPlan *self);

const gchar *
ai_plan_get_text(AiPlan *self);

gboolean
ai_plan_get_proposal(AiPlan *self);

guint
ai_plan_get_n_steps(AiPlan *self);

gboolean
ai_plan_get_step(
	AiPlan            *self,
	guint              index,
	const gchar      **text,
	AiPlanStepStatus  *status
);

gchar *
ai_plan_to_markdown(AiPlan *self);

G_END_DECLS
