/*
 * ai-tui-setup.h - The first run, asked in the minibuffer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiSetupPlan has the steps, their choices and what is wrong with one;
 * this asks them one after the other.  It comes up by itself only when
 * nothing is configured and nothing was said on the command line, and
 * "M-x setup" brings it back.
 */

#pragma once

#include "ai-tui-app.h"

typedef struct
{
	App          *app;
	AiSetupPlan  *plan;
	AiProviderHealthMonitor *health;
} Setup;

static void setup_ask(Setup *setup);

static void
setup_free(Setup *setup)
{
	g_clear_object(&setup->plan);
	g_clear_object(&setup->health);
	setup->app->busy_work--;
	g_free(setup);
}

static void
on_setup_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Setup *setup = user_data;
	App *app = setup->app;
	g_autoptr(GError) error = NULL;
	gboolean ok = ai_setup_plan_save_finish(AI_SETUP_PLAN(source), result, &error);

	if (!ok)
		app_message(app, "Not saved: %s", error->message);
	else if (app->running)
	{
		const gchar *provider = ai_setup_plan_get_choice(setup->plan, AI_SETUP_STEP_PROVIDER);
		const gchar *model = ai_setup_plan_get_choice(setup->plan, AI_SETUP_STEP_MODEL);
		const gchar *keymap, *theme;
		AiPermissionMode mode;
		g_autofree gchar *name = ai_provider_factory_dup_name(ai_conversation_get_provider(app->s->conversation));

		/* What was saved is for the next start; this one follows by hand. */
		g_object_unref(app->config);
		app->config = ai_config_new();
		keymap = ai_config_get_keymap(app->config, "ai-tui");
		theme = ai_config_get_theme(app->config, "ai-tui");
		ai_keymap_set_profile(app->keymap, ai_keymap_profile_from_string(keymap));
		apply_theme(app, theme != NULL ? ai_theme_find(theme, NULL) : NULL);
		if (provider != NULL && g_strcmp0(provider, name) != 0)
			apply_provider(app->s, provider);
		if (model != NULL && *model != '\0' && !g_str_equal(model, "default"))
			apply_model(app->s, model);
		if (ai_permission_mode_from_string(ai_config_get_permission_mode(app->config, "ai-tui"), &mode))
		{
			app->mode = mode;
			apply_mode(app->s, mode);
		}
		app_message(app, "Saved. The actions setup and preferences change it.");
	}
	app_schedule_redraw(app);
	setup_free(setup);
}

/* Whoever left the questions is not asked again at the next start. */
static gchar *
setup_dup_mark(void)
{
	return g_build_filename(g_get_user_state_dir(), "ai-glib", "ai-tui-setup-seen", NULL);
}

static void
on_setup_marked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_file_replace_contents_finish(G_FILE(source), result, NULL, NULL);
	((App *)user_data)->busy_work--;
}

static void
setup_mark_seen(App *app)
{
	g_autofree gchar *path = setup_dup_mark();
	g_autoptr(GFile) file = g_file_new_for_path(path);

	app->busy_work++;
	g_file_replace_contents_async(file, "", 0, NULL, FALSE, G_FILE_CREATE_NONE, NULL, on_setup_marked, app);
}

static void
on_setup_answer(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	Setup *setup = user_data;
	App *app = setup->app;
	AiSetupStep step = ai_setup_plan_get_step(setup->plan);
	g_autoptr(GError) error = NULL;

	if (value == NULL)
	{
		setup_mark_seen(app);
		{
			g_autofree gchar *again = how_to(app, "setup");

			app_message(app, "Setup left; %s comes back to it", again);
		}
		setup_free(setup);
		return;
	}
	if (g_str_equal(value, "ai-tui-back"))
		ai_setup_plan_back(setup->plan);
	else if (step == AI_SETUP_STEP_REVIEW)
	{
		ai_setup_plan_save_async(setup->plan, "ai-tui", NULL, on_setup_saved, setup);
		return;
	}
	else if ((!g_str_equal(value, "ai-tui-next") && !ai_setup_plan_choose(setup->plan, step, value, &error)) ||
	         !ai_setup_plan_next(setup->plan, &error))
		app_message(app, "%s", error->message);
	setup_ask(setup);
	if (error != NULL)
		ai_minibuffer_set_note(app->minibuffer, error->message);
}

static void
setup_ask(Setup *setup)
{
	App *app = setup->app;
	AiSetupStep step = ai_setup_plan_get_step(setup->plan);
	g_autolist(AiSetupChoice) choices = ai_setup_plan_list_choices(setup->plan, step);
	g_autofree gchar *prompt = g_strdup_printf("Setup %d/%d, %s:", (gint)step + 1, AI_SETUP_N_STEPS,
		ai_setup_plan_get_step_title(setup->plan, step));
	g_autofree gchar *note = NULL;
	GList *list = NULL, *l;
	const gchar *selected = NULL;

	for (l = choices; l != NULL; l = l->next)
	{
		const AiSetupChoice *choice = l->data;
		const gchar *fix = ai_setup_choice_get_fix_command(choice);
		g_autofree gchar *detail = g_strdup_printf("%s%s%s%s",
			ai_setup_choice_get_detail(choice) != NULL ? ai_setup_choice_get_detail(choice) : "",
			ai_setup_choice_get_recommended(choice) ? "  recommended" : "", fix != NULL ? "  run: " : "", fix != NULL ? fix : "");

		if (ai_setup_choice_get_selected(choice))
			selected = ai_setup_choice_get_value(choice);
		list = add_candidate(list, AI_CANDIDATE_SETTING, ai_setup_choice_get_label(choice), detail, ai_setup_choice_get_value(choice));
	}
	if (step == AI_SETUP_STEP_REVIEW)
	{
		note = ai_setup_plan_dup_summary(setup->plan);
		list = add_candidate(list, AI_CANDIDATE_PLAIN, "Save it", "in config.yaml, for ai-tui", "ai-tui-save");
	}
	else if (step == AI_SETUP_STEP_AGENTS)
		list = g_list_prepend(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Go on", "what is installed here is listed below", "ai-tui-next"));
	if (step != AI_SETUP_STEP_AGENTS)
		list = add_candidate(list, AI_CANDIDATE_PLAIN, "Back", "to the question before", "ai-tui-back");
	ai_minibuffer_read(app->minibuffer, NULL, prompt, NULL, list, step != AI_SETUP_STEP_MODEL, on_setup_answer, setup, NULL);
	if (selected != NULL)
		ai_minibuffer_select(app->minibuffer, selected);
	ai_minibuffer_set_note(app->minibuffer, note != NULL ? note : ai_setup_plan_get_step_help(setup->plan, step));
	free_candidates(list);
}

static void
on_setup_health(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Setup *setup = user_data;
	g_autolist(AiProviderHealth) answers = ai_provider_health_monitor_check_all_finish(AI_PROVIDER_HEALTH_MONITOR(source), result, NULL);

	if (!setup->app->running)
	{
		setup_free(setup);
		return;
	}
	ai_setup_plan_set_health(setup->plan, answers);
	setup_ask(setup);
}

/* What is installed and signed in is looked at first, without a login, a
 * model call or a credential being read. */
static void
setup_begin(App *app)
{
	Setup *setup = g_new0(Setup, 1);

	setup->app = app;
	app->busy_work++;
	setup->plan = ai_setup_plan_new(app->catalog);
	setup->health = ai_provider_health_monitor_new(app->config);
	app_message(app, "Looking at which providers are here...");
	ai_provider_health_monitor_check_all_async(setup->health, app->cancel, on_setup_health, setup);
}
