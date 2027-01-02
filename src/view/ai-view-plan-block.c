/*
 * ai-view-plan-block.c - An agent's plan, on screen
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "view/ai-markup.h"
#include "view/ai-view-plan-block.h"

struct _AiViewPlanBlock
{
	AiViewBlock      parent_instance;

	AiPlan          *plan;
	AiViewPlanState  state;
};

/**
 * AiViewPlanBlock:
 *
 * The transcript's block for a plan.
 */
G_DEFINE_TYPE(AiViewPlanBlock, ai_view_plan_block, AI_TYPE_VIEW_BLOCK)

/* Adds @more, spans and all, to the end of @out. */
static void
plan_append_rendered(AiRenderedText *out, AiRenderedText *more)
{
	const gchar *text = ai_rendered_text_get_text(more);
	guint n_spans = ai_rendered_text_get_n_spans(more);
	gsize length = strlen(text);
	gsize at = 0;
	guint i;

	for (i = 0; i < n_spans; i++)
	{
		guint start = 0;
		guint span = 0;
		AiStyleTag tag = AI_STYLE_DEFAULT;
		g_autofree gchar *plain = NULL;
		g_autofree gchar *styled = NULL;

		if (!ai_rendered_text_get_span(more, i, &start, &span, &tag) || start < at)
			continue;
		plain = g_strndup(text + at, start - at);
		styled = g_strndup(text + start, span);
		ai_rendered_text_append(out, plain, AI_STYLE_DEFAULT);
		ai_rendered_text_append(out, styled, tag);
		at = (gsize)start + span;
	}
	if (at < length)
		ai_rendered_text_append(out, text + at, AI_STYLE_DEFAULT);
}

static AiRenderedText *
plan_render(AiViewBlock *block)
{
	AiViewPlanBlock *self = AI_VIEW_PLAN_BLOCK(block);
	AiRenderedText *out = ai_rendered_text_new();
	const gchar *text = ai_plan_get_text(self->plan);
	guint n_steps = ai_plan_get_n_steps(self->plan);
	guint done = 0;
	guint i;

	ai_rendered_text_append(out, ai_plan_get_proposal(self->plan)
	                        ? "Proposed plan" : "Plan", AI_STYLE_HEADING);
	if (self->state == AI_VIEW_PLAN_ACCEPTED)
		ai_rendered_text_append(out, "  accepted", AI_STYLE_TOOL_OK);
	else if (self->state == AI_VIEW_PLAN_DECLINED)
		ai_rendered_text_append(out, "  sent back", AI_STYLE_TOOL_FAILED);

	if (*text != '\0')
	{
		g_autoptr(AiRenderedText) body = ai_markup_render(text, NULL);

		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		plan_append_rendered(out, body);
	}
	for (i = 0; i < n_steps; i++)
	{
		const gchar *step = NULL;
		AiPlanStepStatus status = AI_PLAN_STEP_PENDING;
		AiStyleTag tag;

		ai_plan_get_step(self->plan, i, &step, &status);
		tag = status == AI_PLAN_STEP_COMPLETED ? AI_STYLE_TODO_DONE
		    : status == AI_PLAN_STEP_IN_PROGRESS ? AI_STYLE_TODO_ACTIVE
		    : AI_STYLE_TODO_PENDING;
		done += status == AI_PLAN_STEP_COMPLETED;
		/* The same boxes the todo list draws. */
		ai_rendered_text_append(out, status == AI_PLAN_STEP_COMPLETED
			? "\n\342\230\221 " : status == AI_PLAN_STEP_IN_PROGRESS
			? "\n\342\227\220 " : "\n\342\230\220 ", tag);
		ai_rendered_text_append(out, step, tag);
	}
	if (n_steps > 0)
		ai_rendered_text_append_printf(out, AI_STYLE_DIM, "\n%u/%u done", done, n_steps);
	return out;
}

static AiViewBlockKind
plan_get_kind(AiViewBlock *block)
{
	(void)block;
	return AI_VIEW_BLOCK_PLAN;
}

static void
ai_view_plan_block_finalize(GObject *object)
{
	g_clear_object(&AI_VIEW_PLAN_BLOCK(object)->plan);

	G_OBJECT_CLASS(ai_view_plan_block_parent_class)->finalize(object);
}

static void
ai_view_plan_block_class_init(AiViewPlanBlockClass *klass)
{
	AiViewBlockClass *block_class = AI_VIEW_BLOCK_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = ai_view_plan_block_finalize;
	block_class->render = plan_render;
	block_class->get_kind = plan_get_kind;
}

static void
ai_view_plan_block_init(AiViewPlanBlock *self)
{
	self->plan = ai_plan_new(NULL, NULL, FALSE);
}

/**
 * ai_view_plan_block_new:
 * @plan: (nullable): the plan to show
 *
 * Creates a block for an agent's plan: its text, its steps and how many
 * are done.
 *
 * Returns: (transfer full): a new #AiViewBlock
 *
 * Since: 0.33.0
 */
AiViewBlock *
ai_view_plan_block_new(AiPlan *plan)
{
	AiViewPlanBlock *self = g_object_new(AI_TYPE_VIEW_PLAN_BLOCK, NULL);

	if (plan != NULL)
		g_set_object(&self->plan, plan);
	return AI_VIEW_BLOCK(self);
}

/**
 * ai_view_plan_block_set_plan:
 * @self: an #AiViewPlanBlock
 * @plan: the plan as it now is
 *
 * Replaces the plan in place: an agent sends its checklist again each
 * time a step moves on.
 *
 * Since: 0.33.0
 */
void
ai_view_plan_block_set_plan(
	AiViewPlanBlock *self,
	AiPlan          *plan
){
	g_return_if_fail(AI_IS_VIEW_PLAN_BLOCK(self));
	g_return_if_fail(AI_IS_PLAN(plan));

	g_set_object(&self->plan, plan);
	ai_view_block_changed(AI_VIEW_BLOCK(self));
}

/**
 * ai_view_plan_block_get_plan:
 * @self: an #AiViewPlanBlock
 *
 * Returns: (transfer none): the plan
 *
 * Since: 0.33.0
 */
AiPlan *
ai_view_plan_block_get_plan(AiViewPlanBlock *self)
{
	g_return_val_if_fail(AI_IS_VIEW_PLAN_BLOCK(self), NULL);

	return self->plan;
}

/**
 * ai_view_plan_block_set_state:
 * @self: an #AiViewPlanBlock
 * @state: what became of it
 *
 * Says what became of the plan, and draws it again.
 *
 * Since: 0.33.0
 */
void
ai_view_plan_block_set_state(
	AiViewPlanBlock *self,
	AiViewPlanState  state
){
	g_return_if_fail(AI_IS_VIEW_PLAN_BLOCK(self));

	if (self->state == state)
		return;
	self->state = state;
	ai_view_block_changed(AI_VIEW_BLOCK(self));
}

/**
 * ai_view_plan_block_get_state:
 * @self: an #AiViewPlanBlock
 *
 * Returns: what became of it
 *
 * Since: 0.33.0
 */
AiViewPlanState
ai_view_plan_block_get_state(AiViewPlanBlock *self)
{
	g_return_val_if_fail(AI_IS_VIEW_PLAN_BLOCK(self), AI_VIEW_PLAN_OPEN);

	return self->state;
}
