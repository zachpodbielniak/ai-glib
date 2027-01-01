/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Private, header-only setup UI: each C source in bin becomes an executable.
 */
#pragma once

typedef struct {
	gint refs;
	GMainLoop *loop;
	GList *models;
	GError *error;
	gboolean done;
	GCancellable *cancel;
} AiSetupModels;

/* A late discovery callback owns its state even after the deadline exits. */
static void
ai_setup_models_unref(AiSetupModels *state)
{
	if (--state->refs != 0)
		return;
	g_list_free_full(state->models, g_free);
	g_clear_error(&state->error);
	g_main_loop_unref(state->loop);
	g_object_unref(state->cancel);
	g_free(state);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiSetupModels, ai_setup_models_unref)

/* Finish through the public interface, including CLI static model lists. */
static void
ai_setup_models_ready(GObject *source, GAsyncResult *result, gpointer data)
{
	AiSetupModels *state = (AiSetupModels *)data;

	state->models = ai_provider_list_models_finish(AI_PROVIDER(source), result,
	                                              &state->error);
	state->done = TRUE;
	g_main_loop_quit(state->loop);
	ai_setup_models_unref(state);
}

/* Stop waiting even if a provider does not promptly honor cancellation. */
static gboolean
ai_setup_models_timeout(gpointer data)
{
	AiSetupModels *state = (AiSetupModels *)data;

	g_cancellable_cancel(state->cancel);
	g_main_loop_quit(state->loop);
	return G_SOURCE_REMOVE;
}

/* Read complete lines without a TTY requirement or fixed model-id limit. */
static gchar *
ai_setup_read(const gchar *prompt)
{
	g_autoptr(GString) line = g_string_new(NULL);
	gint ch;

	g_print("%s", prompt);
	fflush(stdout);
	while ((ch = fgetc(stdin)) != EOF && ch != '\n')
		g_string_append_c(line, (gchar)ch);
	if (ch == EOF)
		return NULL;
	g_strstrip(line->str);
	if (g_ascii_strcasecmp(line->str, "q") == 0 ||
	    g_ascii_strcasecmp(line->str, "cancel") == 0)
		return NULL;
	return g_strdup(line->str);
}

/* Zero is cancellation; menu choices are strictly positive decimal numbers. */
static guint
ai_setup_pick(const gchar *prompt, guint count)
{
	for (;;)
	{
		g_autofree gchar *line = ai_setup_read(prompt);
		guint64 value;

		if (line == NULL)
			return 0;
		if (g_ascii_string_to_unsigned(line, 10, 1, count, &value, NULL))
			return (guint)value;
		g_print("Choose a number from 1 to %u, or q to cancel.\n", count);
	}
}

/* The last question; anything but a yes is a no. */
static gboolean
ai_setup_confirm(void)
{
	for (;;)
	{
		g_autofree gchar *answer = ai_setup_read("Save? [y/N]: ");

		if (answer == NULL || answer[0] == '\0' ||
		    g_ascii_strcasecmp(answer, "n") == 0 || g_ascii_strcasecmp(answer, "no") == 0)
			return FALSE;
		if (g_ascii_strcasecmp(answer, "y") == 0 || g_ascii_strcasecmp(answer, "yes") == 0)
			return TRUE;
		g_print("Enter y to save, or n to cancel.\n");
	}
}

/* Scope 4: write updates.check and nothing else. q leaves the file alone. */
static gint
ai_setup_updates(AiConfig *config)
{
	g_autoptr(GError) error = NULL;
	gboolean current = FALSE;
	gboolean enable;

	g_object_get(config, "update-check", &current, NULL);
	g_print("\nBackground update checks are %s.\n"
	        "ai-tui and ai-gui fetch upstream on a timer and say when a newer build exists.\n"
	        "Leave them off on an immutable system. ai --check-update, ai --update and /update still work.\n",
	        current ? "on" : "off");
	for (;;)
	{
		g_autofree gchar *answer = ai_setup_read("Enable background update checks? [y/N]: ");

		if (answer == NULL)
			goto cancelled;
		if (answer[0] == '\0' || g_ascii_strcasecmp(answer, "n") == 0 ||
		    g_ascii_strcasecmp(answer, "no") == 0)
		{
			enable = FALSE;
			break;
		}
		if (g_ascii_strcasecmp(answer, "y") == 0 || g_ascii_strcasecmp(answer, "yes") == 0)
		{
			enable = TRUE;
			break;
		}
		g_print("Enter y to enable, or n to leave them off.\n");
	}
	if (!ai_config_save_update_check(config, enable, &error))
	{
		g_printerr("ai: could not save defaults: %s\n", error->message);
		return 1;
	}
	g_print("Background update checks %s. Run ai --setup again to change another scope.\n",
	        enable ? "enabled" : "left off");
	return 0;

cancelled:
	g_print("Setup cancelled; nothing saved.\n");
	return 0;
}

/*
 * Scope 5: how much an agent may do, the keys and the colours, for every
 * application. The choices and their words are the plan's, the same a
 * window's first run shows. Each question can be passed over, and what was
 * passed over is not written.
 */
static gint
ai_setup_interface(AiConfig *config)
{
	static const struct {
		AiSetupStep step;
		const gchar *name;
	} steps[] = {
		{ AI_SETUP_STEP_PERMISSIONS, "ui.permission-mode" },
		{ AI_SETUP_STEP_KEYMAP, "ui.keymap" },
		{ AI_SETUP_STEP_THEME, "ui.theme" }
	};
	g_autoptr(AiSetupPlan) plan = ai_setup_plan_new(NULL);
	g_autoptr(GPtrArray) settings = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(steps); i++)
	{
		const gchar *current = i == 0 ? ai_config_get_permission_mode(config, NULL) :
			i == 1 ? ai_config_get_keymap(config, NULL) : ai_config_get_theme(config, NULL);
		GList *choices = ai_setup_plan_list_choices(plan, steps[i].step);
		GList *item;
		guint count = 1;
		guint choice;

		g_print("\n%s: %s\n  1. Leave it (%s)\n",
		        ai_setup_plan_get_step_title(plan, steps[i].step),
		        ai_setup_plan_get_step_help(plan, steps[i].step),
		        current != NULL ? current : "not chosen");
		for (item = choices; item != NULL; item = item->next)
		{
			const gchar *detail = ai_setup_choice_get_detail(item->data);

			g_print("  %u. %s%s%s\n", ++count, ai_setup_choice_get_value(item->data),
			        detail != NULL ? " - " : "", detail != NULL ? detail : "");
		}
		choice = ai_setup_pick("Choice: ", count);
		if (choice > 1)
			g_ptr_array_add(settings, g_strconcat(steps[i].name, "=",
				ai_setup_choice_get_value(g_list_nth_data(choices, choice - 2)), NULL));
		g_list_free_full(choices, (GDestroyNotify)ai_setup_choice_unref);
		if (choice == 0)
			goto cancelled;
	}
	if (settings->len == 0)
	{
		g_print("Nothing to change.\n");
		return 0;
	}
	g_print("\nSave for every application:\n");
	for (i = 0; i < settings->len; i++)
		g_print("  %s\n", (const gchar *)g_ptr_array_index(settings, i));
	g_ptr_array_add(settings, NULL);
	if (!ai_setup_confirm())
		goto cancelled;
	if (!ai_config_save_settings(config, NULL, (const gchar * const *)settings->pdata, &error))
	{
		g_printerr("ai: could not save defaults: %s\n", error->message);
		return 1;
	}
	g_print("Saved. Run ai --setup again to change another scope.\n");
	return 0;

cancelled:
	g_print("Setup cancelled; nothing saved.\n");
	return 0;
}

/* Select and confirm one independent scope; no mutation precedes confirmation. */
static gint
ai_setup_run(AiConfig *config)
{
	const gchar *scopes[] = { "ai", "ai-tui", NULL };
	GList *providers = ai_provider_factory_list_names();
	g_autoptr(GObject) provider = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *model = NULL;
	g_autoptr(AiSetupModels) state = NULL;
	g_autoptr(GSource) deadline = NULL;
	const gchar *app;
	const gchar *saved_model;
	g_autofree gchar *selected = NULL;
	gboolean checks = FALSE;
	guint scope, choice, i, count;
	guint timeout;
	GList *item;
	gint status = 0;

	g_print("ai-glib defaults setup\n"
	        "Each scope is independent. q/cancel or EOF leaves files unchanged.\n\n");
	for (i = 0; i < G_N_ELEMENTS(scopes); i++)
	{
		g_autofree gchar *saved = scopes[i] != NULL ?
			ai_config_dup_app_provider_name(config, scopes[i]) :
			ai_config_dup_default_provider_name(config);

		saved_model = scopes[i] != NULL ? ai_config_get_app_model(config, scopes[i]) :
			ai_config_get_default_model(config);
		g_print("  %u. %s (current: %s / %s)\n", i + 1,
		        scopes[i] != NULL ? scopes[i] : "library",
		        saved != NULL ? saved : "unknown",
		        saved_model != NULL && saved_model[0] != '\0' ? saved_model : "native");
	}
	g_object_get(config, "update-check", &checks, NULL);
	g_print("  4. background update checks (current: %s)\n", checks ? "on" : "off");
	g_print("  5. permissions, keys and theme (current: %s / %s / %s)\n",
	        ai_config_get_permission_mode(config, NULL) != NULL ? ai_config_get_permission_mode(config, NULL) : "not chosen",
	        ai_config_get_keymap(config, NULL),
	        ai_config_get_theme(config, NULL) != NULL ? ai_config_get_theme(config, NULL) : "not chosen");
	scope = ai_setup_pick("Scope: ", 5);
	if (scope == 0)
		goto cancelled;
	if (scope >= 4)
	{
		status = scope == 4 ? ai_setup_updates(config) : ai_setup_interface(config);
		goto done;
	}
	app = scopes[scope - 1];
	if (g_getenv("AI_PROVIDER") != NULL && g_getenv("AI_PROVIDER")[0] != '\0')
		g_print("Warning: AI_PROVIDER overrides omitted provider selections; "
		        "use --provider default to bypass it.\n");
	if (app == NULL && (g_getenv("AI_GLIB_DEFAULT_PROVIDER") != NULL ||
	                    g_getenv("AI_GLIB_DEFAULT_MODEL") != NULL))
		g_print("Warning: AI_GLIB_DEFAULT_PROVIDER/AI_GLIB_DEFAULT_MODEL override "
		        "saved library defaults, not app defaults.\n");
	g_print("\nProviders\n");
	count = 0;
	for (item = providers; item != NULL; item = item->next)
		g_print("  %u. %s\n", ++count, (const gchar *)item->data);
	choice = ai_setup_pick("Provider: ", count);
	if (choice == 0)
		goto cancelled;
	selected = g_strdup(g_list_nth_data(providers, choice - 1));

	/* Bound network discovery, with no retries, without persisting those knobs. */
	timeout = CLAMP(ai_config_get_timeout(config), 1, 10);
	ai_config_set_timeout(config, timeout);
	ai_config_set_max_retries(config, 0);
	provider = ai_provider_factory_new_from_string(selected, config, &error);
	state = g_new0(AiSetupModels, 1);
	state->refs = 1;
	state->loop = g_main_loop_new(NULL, FALSE);
	state->cancel = g_cancellable_new();
	if (provider != NULL)
	{
		g_print("Loading models (at most %u seconds)...\n", timeout);
		deadline = g_timeout_source_new(timeout * 1000);
		g_source_set_callback(deadline, ai_setup_models_timeout, state, NULL);
		g_source_attach(deadline, NULL);
		state->refs++;
		ai_provider_list_models_async(AI_PROVIDER(provider), state->cancel,
		                              ai_setup_models_ready, state);
		if (!state->done)
			g_main_loop_run(state->loop);
		g_source_destroy(deadline);
		if (!state->done)
			g_print("Discovery timed out; native and manual choices remain available.\n");
		else if (state->error != NULL)
			g_print("Discovery unavailable: %s\n", state->error->message);
	}
	else
		g_print("Discovery unavailable: %s\n", error->message);
	g_print("\nModels\n  1. Provider native default\n  2. Enter model ID manually\n");
	count = 2;
	for (item = state->models; item != NULL; item = item->next)
		g_print("  %u. %s\n", ++count, (const gchar *)item->data);
	choice = ai_setup_pick("Model: ", count);
	if (choice == 0)
		goto cancelled;
	if (choice == 2)
	{
		for (;;)
		{
			model = ai_setup_read("Model ID: ");
			if (model == NULL)
				goto cancelled;
			if (model[0] != '\0' && g_utf8_validate(model, -1, NULL) &&
			    !g_str_equal(model, "default"))
				break;
			g_print("Enter a nonempty UTF-8 model ID (default is reserved).\n");
			g_clear_pointer(&model, g_free);
		}
	}
	else if (choice > 2)
		model = g_strdup((const gchar *)g_list_nth_data(state->models, choice - 3));
	g_print("\nSave %s defaults: provider=%s, model=%s\n",
	        app != NULL ? app : "library", selected,
	        model != NULL ? model : "native");
	if (!ai_setup_confirm())
		goto cancelled;
	g_clear_error(&error);
	if (!ai_config_save_default_provider(config, app, selected, model, &error))
	{
		g_printerr("ai: could not save defaults: %s\n", error->message);
		status = 1;
	}
	else
		g_print("Defaults saved. Run ai --setup again to change another scope.\n");
	goto done;

cancelled:
	g_print("Setup cancelled; nothing saved.\n");
done:
	g_list_free_full(providers, g_free);
	return status;
}
