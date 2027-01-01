/*
 * ai-setup-plan.h - The steps of a first run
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

#include <gio/gio.h>

#include "core/ai-config.h"
#include "core/ai-model-catalog.h"
#include "core/ai-provider-health.h"

G_BEGIN_DECLS

/**
 * AiSetupStep:
 * @AI_SETUP_STEP_AGENTS: what is installed and signed in, and what to do
 *   about the rest
 * @AI_SETUP_STEP_PROVIDER: the provider to use by default
 * @AI_SETUP_STEP_MODEL: its model
 * @AI_SETUP_STEP_PERMISSIONS: what an agent may do without asking
 * @AI_SETUP_STEP_KEYMAP: the key profile
 * @AI_SETUP_STEP_THEME: the colours
 * @AI_SETUP_STEP_REVIEW: what will be written
 *
 * The steps of an #AiSetupPlan, in order.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_SETUP_STEP_AGENTS = 0,
	AI_SETUP_STEP_PROVIDER,
	AI_SETUP_STEP_MODEL,
	AI_SETUP_STEP_PERMISSIONS,
	AI_SETUP_STEP_KEYMAP,
	AI_SETUP_STEP_THEME,
	AI_SETUP_STEP_REVIEW
} AiSetupStep;

GType ai_setup_step_get_type(void);
#define AI_TYPE_SETUP_STEP (ai_setup_step_get_type())

/**
 * AI_SETUP_N_STEPS:
 *
 * How many steps there are.
 *
 * Since: 0.32.0
 */
#define AI_SETUP_N_STEPS (7)

#define AI_TYPE_SETUP_CHOICE (ai_setup_choice_get_type())

typedef struct _AiSetupChoice AiSetupChoice;

GType
ai_setup_choice_get_type(void) G_GNUC_CONST;

AiSetupChoice *
ai_setup_choice_ref(AiSetupChoice *self);

void
ai_setup_choice_unref(AiSetupChoice *self);

const gchar *
ai_setup_choice_get_value(const AiSetupChoice *self);

const gchar *
ai_setup_choice_get_label(const AiSetupChoice *self);

const gchar *
ai_setup_choice_get_detail(const AiSetupChoice *self);

const gchar *
ai_setup_choice_get_fix_command(const AiSetupChoice *self);

AiHealthState
ai_setup_choice_get_state(const AiSetupChoice *self);

gboolean
ai_setup_choice_get_recommended(const AiSetupChoice *self);

gboolean
ai_setup_choice_get_selected(const AiSetupChoice *self);

#define AI_TYPE_SETUP_PLAN (ai_setup_plan_get_type())

G_DECLARE_FINAL_TYPE(AiSetupPlan, ai_setup_plan, AI, SETUP_PLAN, GObject)

AiSetupPlan *
ai_setup_plan_new(AiModelCatalog *catalog);

void
ai_setup_plan_set_health(
	AiSetupPlan *self,
	GList       *answers
);

const gchar *
ai_setup_plan_get_step_title(
	AiSetupPlan *self,
	AiSetupStep  step
);

const gchar *
ai_setup_plan_get_step_help(
	AiSetupPlan *self,
	AiSetupStep  step
);

GList *
ai_setup_plan_list_choices(
	AiSetupPlan *self,
	AiSetupStep  step
);

gboolean
ai_setup_plan_choose(
	AiSetupPlan  *self,
	AiSetupStep   step,
	const gchar  *value,
	GError      **error
);

const gchar *
ai_setup_plan_get_choice(
	AiSetupPlan *self,
	AiSetupStep  step
);

gchar *
ai_setup_plan_dup_problem(
	AiSetupPlan *self,
	AiSetupStep  step
);

AiSetupStep
ai_setup_plan_get_step(AiSetupPlan *self);

gboolean
ai_setup_plan_next(
	AiSetupPlan  *self,
	GError      **error
);

gboolean
ai_setup_plan_back(AiSetupPlan *self);

gchar *
ai_setup_plan_dup_summary(AiSetupPlan *self);

GList *
ai_setup_plan_list_settings(AiSetupPlan *self);

gboolean
ai_setup_plan_save(
	AiSetupPlan  *self,
	AiConfig     *config,
	const gchar  *app,
	GError      **error
);

void
ai_setup_plan_save_async(
	AiSetupPlan         *self,
	const gchar         *app,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_setup_plan_save_finish(
	AiSetupPlan   *self,
	GAsyncResult  *result,
	GError       **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiSetupChoice, ai_setup_choice_unref)

G_END_DECLS
