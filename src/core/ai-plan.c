/*
 * ai-plan.c - What an agent says it is going to do
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Two things agents call a plan end up here.  A *proposal* is a document
 * the person is meant to read before anything is done (Claude Code's
 * ExitPlanMode, codex's plan item).  The other is a checklist the agent
 * keeps while it works (ACP's plan, codex's turn/plan/updated), sent again
 * whole each time a step moves on.
 */

#include "config.h"

#include <string.h>

#include "core/ai-plan.h"

/* What one plan may hold.  It is an agent's text, so it is bounded. */
#define PLAN_TEXT_MAX  (256 * 1024)
#define PLAN_STEPS_MAX (200)

typedef struct
{
	gchar            *text;
	AiPlanStepStatus  status;
} PlanStep;

struct _AiPlan
{
	GObject    parent_instance;

	gchar     *id;
	gchar     *text;
	gboolean   proposal;
	GPtrArray *steps;
};

G_DEFINE_TYPE(AiPlan, ai_plan, G_TYPE_OBJECT)

GType
ai_plan_step_status_get_type(void)
{
	static GType status_type = 0;

	if (g_once_init_enter(&status_type))
	{
		static const GEnumValue values[] = {
			{ AI_PLAN_STEP_PENDING, "AI_PLAN_STEP_PENDING", "pending" },
			{ AI_PLAN_STEP_IN_PROGRESS, "AI_PLAN_STEP_IN_PROGRESS",
			  "in-progress" },
			{ AI_PLAN_STEP_COMPLETED, "AI_PLAN_STEP_COMPLETED", "completed" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("AiPlanStepStatus", values);

		g_once_init_leave(&status_type, type);
	}

	return status_type;
}

/**
 * ai_plan_step_status_to_string:
 * @status: an #AiPlanStepStatus
 *
 * Returns: (transfer none): "pending", "in-progress" or "completed"
 *
 * Since: 0.33.0
 */
const gchar *
ai_plan_step_status_to_string(AiPlanStepStatus status)
{
	if (status == AI_PLAN_STEP_COMPLETED)
		return "completed";
	return status == AI_PLAN_STEP_IN_PROGRESS ? "in-progress" : "pending";
}

static void
plan_step_free(gpointer data)
{
	PlanStep *step = data;

	g_free(step->text);
	g_free(step);
}

static void
ai_plan_finalize(GObject *object)
{
	AiPlan *self = AI_PLAN(object);

	g_free(self->id);
	g_free(self->text);
	g_ptr_array_unref(self->steps);

	G_OBJECT_CLASS(ai_plan_parent_class)->finalize(object);
}

static void
ai_plan_class_init(AiPlanClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_plan_finalize;
}

static void
ai_plan_init(AiPlan *self)
{
	self->steps = g_ptr_array_new_with_free_func(plan_step_free);
}

/* @text as valid UTF-8 of at most @max bytes, cut between characters. */
static gchar *
plan_bounded(const gchar *text, gsize max)
{
	gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);

	if (strlen(valid) > max)
	{
		gchar *end = g_utf8_find_prev_char(valid, valid + max + 1);

		*(end != NULL ? end : valid) = '\0';
	}
	return valid;
}

/**
 * ai_plan_new:
 * @id: (nullable): what the engine calls this plan; a later plan with the
 *   same id replaces it
 * @text: (nullable): the plan as the agent wrote it, usually markdown
 * @proposal: whether the person is meant to read it before work begins
 *
 * Creates a plan with no steps.
 *
 * Returns: (transfer full): a new #AiPlan
 *
 * Since: 0.33.0
 */
AiPlan *
ai_plan_new(
	const gchar *id,
	const gchar *text,
	gboolean     proposal
){
	AiPlan *self = g_object_new(AI_TYPE_PLAN, NULL);

	self->id = g_strdup(id);
	self->text = plan_bounded(text, PLAN_TEXT_MAX);
	self->proposal = proposal;
	return self;
}

/**
 * ai_plan_add_step:
 * @self: an #AiPlan
 * @text: what the step is
 * @status: how far it has got
 *
 * Adds a step at the end.  For whoever builds the plan, before it is
 * published; past 200 steps the rest are left out.
 *
 * Since: 0.33.0
 */
void
ai_plan_add_step(
	AiPlan           *self,
	const gchar      *text,
	AiPlanStepStatus  status
){
	PlanStep *step;

	g_return_if_fail(AI_IS_PLAN(self));

	if (text == NULL || *text == '\0' || self->steps->len >= PLAN_STEPS_MAX)
		return;
	step = g_new0(PlanStep, 1);
	step->text = plan_bounded(text, 4096);
	step->status = status;
	g_ptr_array_add(self->steps, step);
}

/**
 * ai_plan_get_id:
 * @self: an #AiPlan
 *
 * Returns: (transfer none) (nullable): the engine's id for it
 *
 * Since: 0.33.0
 */
const gchar *
ai_plan_get_id(AiPlan *self)
{
	g_return_val_if_fail(AI_IS_PLAN(self), NULL);

	return self->id;
}

/**
 * ai_plan_get_text:
 * @self: an #AiPlan
 *
 * Returns: (transfer none): the plan's own words; empty when it is only
 *   a list of steps
 *
 * Since: 0.33.0
 */
const gchar *
ai_plan_get_text(AiPlan *self)
{
	g_return_val_if_fail(AI_IS_PLAN(self), NULL);

	return self->text;
}

/**
 * ai_plan_get_proposal:
 * @self: an #AiPlan
 *
 * Returns: whether it is put to the person before work begins, rather
 *   than a checklist the agent keeps as it goes
 *
 * Since: 0.33.0
 */
gboolean
ai_plan_get_proposal(AiPlan *self)
{
	g_return_val_if_fail(AI_IS_PLAN(self), FALSE);

	return self->proposal;
}

/**
 * ai_plan_get_n_steps:
 * @self: an #AiPlan
 *
 * Returns: how many steps it lists
 *
 * Since: 0.33.0
 */
guint
ai_plan_get_n_steps(AiPlan *self)
{
	g_return_val_if_fail(AI_IS_PLAN(self), 0);

	return self->steps->len;
}

/**
 * ai_plan_get_step:
 * @self: an #AiPlan
 * @index: which step, from 0
 * @text: (out) (optional) (transfer none): what it is
 * @status: (out) (optional): how far it has got
 *
 * Returns: whether there is such a step
 *
 * Since: 0.33.0
 */
gboolean
ai_plan_get_step(
	AiPlan            *self,
	guint              index,
	const gchar      **text,
	AiPlanStepStatus  *status
){
	PlanStep *step;

	g_return_val_if_fail(AI_IS_PLAN(self), FALSE);

	if (index >= self->steps->len)
		return FALSE;
	step = g_ptr_array_index(self->steps, index);
	if (text != NULL)
		*text = step->text;
	if (status != NULL)
		*status = step->status;
	return TRUE;
}

/**
 * ai_plan_to_markdown:
 * @self: an #AiPlan
 *
 * The plan as text: its own words, then a task list of its steps.  What a
 * "copy" or "save" action wants.
 *
 * Returns: (transfer full): markdown
 *
 * Since: 0.33.0
 */
gchar *
ai_plan_to_markdown(AiPlan *self)
{
	GString *out;
	guint i;

	g_return_val_if_fail(AI_IS_PLAN(self), NULL);

	out = g_string_new(self->text);
	for (i = 0; i < self->steps->len; i++)
	{
		PlanStep *step = g_ptr_array_index(self->steps, i);

		if (i == 0 && out->len > 0)
			g_string_append(out, "\n\n");
		g_string_append_printf(out, "%s- [%c] %s", i > 0 ? "\n" : "",
		                       step->status == AI_PLAN_STEP_COMPLETED ? 'x'
		                       : step->status == AI_PLAN_STEP_IN_PROGRESS ? '-'
		                       : ' ', step->text);
	}
	return g_string_free(out, FALSE);
}
