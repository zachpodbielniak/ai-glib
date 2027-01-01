/*
 * test-setup-plan.c - AiSetupPlan: the steps, the choices and what is saved
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "test-sandbox.h"

#include "ai-glib.h"

static void
free_choices(GList *choices)
{
	g_list_free_full(choices, (GDestroyNotify)ai_setup_choice_unref);
}

/* codex ready, claude signed out, everything else absent. */
static AiSetupPlan *
plan_with_health(void)
{
	static const gchar * const names[] = { "claude-code", "codex-cli", "kiro", "claude" };
	g_autofree gchar *codex = test_sandbox_program("codex",
		"[ \"$1\" = --version ] && echo 1.0.0 || echo 'Logged in using ChatGPT'");
	g_autofree gchar *claude = test_sandbox_program("claude",
		"[ \"$1\" = --version ] && echo 1.0.0 || echo '{\"loggedIn\":false}'");
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiProviderHealthMonitor) monitor = ai_provider_health_monitor_new(config);
	AiSetupPlan *plan = ai_setup_plan_new(NULL);
	GList *answers;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		TestWait wait = { NULL, NULL, 0 };

		ai_provider_health_monitor_check_async(monitor, names[i], NULL,
		                                       test_wait_done, &wait);
		ai_provider_health_unref(ai_provider_health_monitor_check_finish(
			monitor, test_wait_for(&wait), NULL));
		test_wait_clear(&wait);
	}
	answers = ai_provider_health_monitor_list(monitor);
	ai_setup_plan_set_health(plan, answers);
	g_list_free_full(answers, (GDestroyNotify)ai_provider_health_unref);

	return plan;
}

static void
test_choices(void)
{
	g_autoptr(AiSetupPlan) plan = plan_with_health();
	GList *providers = ai_setup_plan_list_choices(plan, AI_SETUP_STEP_PROVIDER);
	GList *models;
	GList *item;
	guint step;
	guint recommended;

	/* The one that is ready is first, and is the recommendation. */
	g_assert_cmpuint(g_list_length(providers), ==, 4);
	g_assert_cmpstr(ai_setup_choice_get_value(providers->data), ==, "codex-cli");
	g_assert_true(ai_setup_choice_get_recommended(providers->data));
	g_assert_cmpint(ai_setup_choice_get_state(providers->data), ==, AI_HEALTH_OK);
	for (item = providers->next; item != NULL; item = item->next)
	{
		g_assert_false(ai_setup_choice_get_recommended(item->data));
		g_assert_cmpint(ai_setup_choice_get_state(item->data), ==, AI_HEALTH_ERROR);
		g_assert_nonnull(ai_setup_choice_get_detail(item->data));
	}
	g_assert_cmpstr(ai_setup_choice_get_fix_command(providers->next->data), ==,
	                "claude auth login");
	free_choices(providers);

	g_assert_null(ai_setup_plan_list_choices(plan, AI_SETUP_STEP_MODEL));
	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_PROVIDER, "claude", NULL));
	models = ai_setup_plan_list_choices(plan, AI_SETUP_STEP_MODEL);
	g_assert_cmpstr(ai_setup_choice_get_value(models->data), ==, "default");
	g_assert_true(ai_setup_choice_get_selected(models->data));
	g_assert_cmpstr(ai_setup_choice_get_value(models->next->data), ==, "claude-fable-5-2");
	g_assert_cmpstr(ai_setup_choice_get_detail(models->next->data), ==, "1M tokens of context");
	free_choices(models);

	for (step = AI_SETUP_STEP_PERMISSIONS; step <= AI_SETUP_STEP_THEME; step++)
	{
		GList *choices = ai_setup_plan_list_choices(plan, (AiSetupStep)step);

		recommended = 0;
		for (item = choices; item != NULL; item = item->next)
		{
			recommended += ai_setup_choice_get_recommended(item->data) ? 1 : 0;
			g_assert_true(ai_setup_plan_choose(plan, (AiSetupStep)step,
				ai_setup_choice_get_value(item->data), NULL));
		}
		g_assert_cmpuint(recommended, ==, 1);
		g_assert_true(ai_setup_choice_get_selected(choices->data));
		free_choices(choices);
	}
}

static void
test_validation(void)
{
	static const struct { AiSetupStep step; const gchar *value; } wrong[] = {
		{ AI_SETUP_STEP_AGENTS, "codex-cli" }, { AI_SETUP_STEP_REVIEW, "x" },
		{ AI_SETUP_STEP_PROVIDER, "nobody" }, { AI_SETUP_STEP_PROVIDER, "" },
		{ AI_SETUP_STEP_MODEL, "gpt-6-luna" },        /* no provider yet */
		{ AI_SETUP_STEP_PERMISSIONS, "yolo" }, { AI_SETUP_STEP_KEYMAP, "Emacs" },
		{ AI_SETUP_STEP_THEME, "plaid" }
	};
	g_autoptr(AiSetupPlan) plan = ai_setup_plan_new(NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *retired = NULL;
	g_autofree gchar *unknown = NULL;
	g_autofree gchar *preset = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(wrong); i++)
	{
		g_autoptr(GError) problem = NULL;

		g_assert_false(ai_setup_plan_choose(plan, wrong[i].step, wrong[i].value, &problem));
		g_assert_error(problem, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	}

	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_PROVIDER, "claude", &error));
	g_assert_false(ai_setup_plan_choose(plan, AI_SETUP_STEP_MODEL, "a\nb", NULL));
	/* Retired is said; unknown is not held against it. */
	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_MODEL, "claude-sonnet-4-5", &error));
	retired = ai_setup_plan_dup_problem(plan, AI_SETUP_STEP_MODEL);
	g_assert_nonnull(strstr(retired, "claude-sonnet-5-6"));
	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_MODEL, "claude-next", &error));
	unknown = ai_setup_plan_dup_problem(plan, AI_SETUP_STEP_MODEL);
	g_assert_null(unknown);

	/* A model belongs to its provider. */
	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_PROVIDER, "openai", &error));
	g_assert_cmpstr(ai_setup_plan_get_choice(plan, AI_SETUP_STEP_MODEL), ==, "default");

	/* The configuration has no way to name a preset yet: say so. */
	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_PROVIDER, "copilot", &error));
	preset = ai_setup_plan_dup_problem(plan, AI_SETUP_STEP_PROVIDER);
	g_assert_nonnull(strstr(preset, "--provider copilot"));
	g_assert_no_error(error);
}

static void
test_steps(void)
{
	g_autoptr(AiSetupPlan) plan = ai_setup_plan_new(NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *summary = NULL;
	guint i;

	for (i = 0; i < AI_SETUP_N_STEPS; i++)
	{
		g_assert_nonnull(ai_setup_plan_get_step_title(plan, (AiSetupStep)i));
		g_assert_nonnull(ai_setup_plan_get_step_help(plan, (AiSetupStep)i));
	}
	g_assert_false(ai_setup_plan_back(plan));
	g_assert_true(ai_setup_plan_next(plan, &error));
	g_assert_false(ai_setup_plan_next(plan, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_PROVIDER, "ollama", NULL));
	for (i = AI_SETUP_STEP_PROVIDER; i < AI_SETUP_STEP_REVIEW; i++)
		g_assert_true(ai_setup_plan_next(plan, &error));
	g_assert_cmpint(ai_setup_plan_get_step(plan), ==, AI_SETUP_STEP_REVIEW);
	g_assert_false(ai_setup_plan_next(plan, &error));
	g_assert_no_error(error);
	g_assert_true(ai_setup_plan_back(plan));
	g_assert_cmpstr(ai_setup_plan_get_choice(plan, AI_SETUP_STEP_PROVIDER), ==, "ollama");

	summary = ai_setup_plan_dup_summary(plan);
	g_assert_cmpstr(summary, ==,
		"Provider: ollama\nModel: default\nPermissions: supervised\n"
		"Keys: none\nTheme: catppuccin-mocha\n");
}

static void
test_save(void)
{
	g_autoptr(AiSetupPlan) plan = ai_setup_plan_new(NULL);
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(AiConfig) fresh = NULL;
	g_autoptr(GError) error = NULL;
	TestWait wait = { NULL, NULL, 0 };
	GList *unsaved;

	g_assert_false(ai_setup_plan_save(plan, config, "ai-tui", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);

	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_PROVIDER, "codex-cli", NULL));
	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_MODEL, "gpt-6-luna", NULL));
	g_assert_true(ai_setup_plan_save(plan, config, "ai-tui", &error));
	g_assert_no_error(error);
	g_assert_cmpint(ai_config_get_app_provider(config, "ai-tui"), ==, AI_PROVIDER_CODEX_CLI);

	g_assert_true(ai_setup_plan_choose(plan, AI_SETUP_STEP_PROVIDER, "pi", NULL));
	ai_setup_plan_save_async(plan, "ai-gui", NULL, test_wait_done, &wait);
	g_assert_true(ai_setup_plan_save_finish(plan, test_wait_for(&wait), &error));
	g_assert_no_error(error);
	test_wait_clear(&wait);

	fresh = ai_config_new();
	g_assert_cmpint(ai_config_get_app_provider(fresh, "ai-tui"), ==, AI_PROVIDER_CODEX_CLI);
	g_assert_cmpstr(ai_config_get_app_model(fresh, "ai-tui"), ==, "gpt-6-luna");
	g_assert_cmpint(ai_config_get_app_provider(fresh, "ai-gui"), ==, AI_PROVIDER_PI);
	g_assert_null(ai_config_get_app_model(fresh, "ai-gui"));

	/* What the configuration does not hold is handed over, not lost. */
	unsaved = ai_setup_plan_list_unsaved(plan);
	g_assert_cmpuint(g_list_length(unsaved), ==, 3);
	g_assert_cmpstr(unsaved->data, ==, "permission-mode=supervised");
	g_list_free_full(unsaved, g_free);
}

int
main(int argc, char *argv[])
{
	int status;

	test_sandbox_enter();
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/setup-plan/choices", test_choices);
	g_test_add_func("/setup-plan/validation", test_validation);
	g_test_add_func("/setup-plan/steps", test_steps);
	g_test_add_func("/setup-plan/save", test_save);
	status = g_test_run();
	test_sandbox_leave();

	return status;
}
