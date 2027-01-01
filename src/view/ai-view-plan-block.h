/*
 * ai-view-plan-block.h - An agent's plan, on screen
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

#include "core/ai-plan.h"
#include "view/ai-view-block.h"

G_BEGIN_DECLS

/**
 * AiViewPlanState:
 * @AI_VIEW_PLAN_OPEN: nobody has said anything about it
 * @AI_VIEW_PLAN_ACCEPTED: the person told the agent to go ahead
 * @AI_VIEW_PLAN_DECLINED: the person sent it back
 *
 * What became of a plan that was put to somebody.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_VIEW_PLAN_OPEN,
	AI_VIEW_PLAN_ACCEPTED,
	AI_VIEW_PLAN_DECLINED
} AiViewPlanState;

#define AI_TYPE_VIEW_PLAN_BLOCK (ai_view_plan_block_get_type())

G_DECLARE_FINAL_TYPE(AiViewPlanBlock, ai_view_plan_block,
                     AI, VIEW_PLAN_BLOCK, AiViewBlock)

AiViewBlock *
ai_view_plan_block_new(AiPlan *plan);

void
ai_view_plan_block_set_plan(
	AiViewPlanBlock *self,
	AiPlan          *plan
);

AiPlan *
ai_view_plan_block_get_plan(AiViewPlanBlock *self);

void
ai_view_plan_block_set_state(
	AiViewPlanBlock *self,
	AiViewPlanState  state
);

AiViewPlanState
ai_view_plan_block_get_state(AiViewPlanBlock *self);

G_END_DECLS
