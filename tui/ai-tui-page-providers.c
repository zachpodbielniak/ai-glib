/*
 * ai-tui-page-providers.c - The providers: working or not, and their models
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Looking is passive: nothing here signs in, calls a model or reads a
 * credential.  A command that would put something right is shown, and runs
 * in the terminal only after a yes.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_PROVIDER = 1, ROW_MODEL };

typedef struct
{
	AiTuiBase                 base;
	AiProviderHealthMonitor  *monitor;
	AiModelCatalog           *catalog;
} ProvidersPage;

static void
on_checked(GObject *source, GAsyncResult *result, gpointer data)
{
	AiTuiBase *b = data;
	g_autoptr(GError) error = NULL;
	GList *list = ai_provider_health_monitor_check_all_finish(AI_PROVIDER_HEALTH_MONITOR(source), result, &error);

	g_list_free_full(list, (GDestroyNotify)ai_provider_health_unref);
	if (!b->dead)
	{
		b->arrived = TRUE;
		if (error != NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			ai_tui_set_error(b, error->message);
		ai_tui_changed(b);
	}
	ai_tui_unref(b);
}

static void
on_catalog(GObject *source, GAsyncResult *result, gpointer data)
{
	AiTuiBase *b = data;
	g_autoptr(GError) error = NULL;

	if (!ai_model_catalog_load_finish(AI_MODEL_CATALOG(source), result, &error) && !b->dead
	    && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		ai_tui_say(b, "Your models.yaml was not used: %s", error->message);
	if (!b->dead)
		ai_tui_changed(b);
	ai_tui_unref(b);
}

static void
providers_load(gpointer page)
{
	ProvidersPage *self = page;

	if (!ai_provider_health_monitor_is_checking(self->monitor))
		ai_provider_health_monitor_check_all_async(self->monitor, self->base.cancellable, on_checked, ai_tui_ref(self));
}

static void
providers_start(gpointer page, const gchar *argument)
{
	ProvidersPage *self = page;
	gpointer shared = ai_tui_shared(self, "health");
	AiModelCatalog *catalog = ai_tui_shared(self, "models");

	self->monitor = shared != NULL ? g_object_ref(shared) : ai_provider_health_monitor_new(NULL);
	if (catalog == NULL)
		catalog = ai_conversation_get_model_catalog(self->base.host->get_conversation(self->base.host->data));
	if (catalog != NULL)
		self->catalog = g_object_ref(catalog);
	else
	{
		self->catalog = ai_model_catalog_new();
		ai_model_catalog_load_async(self->catalog, self->base.cancellable, on_catalog, ai_tui_ref(self));
	}
	ai_tui_connect(self, self->monitor, "changed", NULL);
	ai_tui_connect(self, self->catalog, "changed", NULL);
	if (argument != NULL)
	{
		g_autofree gchar *key = g_strconcat("provider ", argument, NULL);

		ai_tui_set_open(self, key, TRUE);
		ai_tui_select(self, key);
	}
}

static void
providers_clear(gpointer page)
{
	ProvidersPage *self = page;

	g_clear_object(&self->monitor);
	g_clear_object(&self->catalog);
}

/* ---- building ---------------------------------------------------------------------- */

static AiStyleTag
state_tag(AiHealthState state)
{
	return state == AI_HEALTH_OK ? AI_STYLE_TOOL_OK : state == AI_HEALTH_WARNING ? AI_STYLE_STATUS :
		state == AI_HEALTH_ERROR ? AI_STYLE_TOOL_FAILED : AI_STYLE_DIM;
}

static void
build_models(ProvidersPage *self, const gchar *provider, const gchar *key)
{
	GList *models = ai_model_catalog_list(self->catalog, provider, FALSE);
	GList *l;

	ai_tui_note(self, AI_STYLE_SUBHEADING, "Models");
	if (models == NULL)
		ai_tui_note(self, AI_STYLE_DIM, "None are known. M asks it.");
	ai_tui_table(self);
	for (l = models; l != NULL; l = l->next)
	{
		AiModelInfo *model = l->data;
		gint64 window = ai_model_info_get_context_window(model);
		gint64 output = ai_model_info_get_max_output(model);
		const gchar *const *efforts = ai_model_info_get_efforts(model);
		g_autofree gchar *effort = efforts != NULL ? g_strjoinv(" ", (gchar **)efforts) : NULL;
		g_autofree gchar *in = ai_tui_number(window > 0 ? window : -1);
		g_autofree gchar *out = ai_tui_number(output > 0 ? output : -1);
		g_autofree gchar *row = g_strdup_printf("%s model %s", key, ai_model_info_get_id(model));
		AiModelStatus status = ai_model_info_get_status(model);

		if (ai_model_info_get_listed(model) == AI_TRI_FALSE)
			continue;
		ai_tui_row(self, row, ROW_MODEL, ai_model_info_ref(model), (GDestroyNotify)ai_model_info_unref, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_OK, ai_model_info_get_is_default(model) ? "*" : "");
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, ai_model_info_get_id(model));
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT, AI_STYLE_DIM, "%s context", in);
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT | AI_TUI_CELL_DROP_2, AI_STYLE_DIM, "%s out", out);
		ai_tui_cell(self, AI_TUI_CELL_DROP_3, status == AI_MODEL_STATUS_DEPRECATED ? AI_STYLE_TOOL_FAILED : AI_STYLE_STATUS,
		            status == AI_MODEL_STATUS_DEPRECATED || status == AI_MODEL_STATUS_PREVIEW ? ai_model_status_to_string(status) : "");
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, effort);
	}
	g_list_free_full(models, (GDestroyNotify)ai_model_info_unref);
}

static void
build_provider(ProvidersPage *self, AiProviderHealth *health, const gchar *current)
{
	const gchar *name = ai_provider_health_get_provider(health);
	AiHealthState state = ai_provider_health_get_state(health);
	const gchar *fix = ai_provider_health_get_fix_command(health);
	g_autofree gchar *key = g_strconcat("provider ", name, NULL);
	guint table = self->base.table;
	gboolean open = ai_tui_row(self, key, ROW_PROVIDER, ai_provider_health_ref(health), (GDestroyNotify)ai_provider_health_unref, TRUE);

	ai_tui_cell(self, AI_TUI_CELL_LEFT, state_tag(state), ai_health_state_to_string(state));
	ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_STRONG, name);
	ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_MENTION, g_strcmp0(name, current) == 0 ? "in use" : "");
	ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, ai_provider_health_get_version(health));
	ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, open ? "" : ai_provider_health_get_message(health));
	if (!open)
		return;
	ai_tui_details(self);
	ai_tui_note(self, AI_STYLE_DEFAULT, "%s", ai_provider_health_get_message(health));
	ai_tui_field(self, "Fix", AI_STYLE_COMMAND, fix);
	if (fix != NULL)
		ai_tui_note(self, AI_STYLE_DIM, "x runs that in this terminal.");
	ai_tui_field(self, "Program", AI_STYLE_TOOL_TARGET, ai_provider_health_get_executable(health));
	ai_tui_field(self, "Account", AI_STYLE_DEFAULT, ai_provider_health_get_account(health));
	ai_tui_field(self, "API key", AI_STYLE_DEFAULT, ai_provider_health_get_has_api_key(health) ? ai_provider_health_get_api_key_source(health) : NULL);
	ai_tui_field(self, "Server", AI_STYLE_LINK, ai_provider_health_get_endpoint(health));
	if (ai_provider_health_get_update_available(health) == AI_TRI_TRUE)
	{
		ai_tui_field(self, "Newer", AI_STYLE_STATUS, ai_provider_health_get_latest_version(health));
		ai_tui_field(self, "Update", AI_STYLE_COMMAND, ai_provider_health_get_update_command(health));
	}
	build_models(self, name, key);
	ai_tui_details_end(self);
	self->base.table = table;
}

static void
providers_build(gpointer page)
{
	ProvidersPage *self = page;
	GList *list = ai_provider_health_monitor_list(self->monitor);
	g_autofree gchar *current = ai_provider_factory_dup_name(ai_conversation_get_provider(self->base.host->get_conversation(self->base.host->data)));
	GList *l;

	if (ai_provider_health_monitor_is_checking(self->monitor))
		ai_tui_note(self, AI_STYLE_DIM, "Looking at each of them...");
	else if (list == NULL)
		ai_tui_note(self, AI_STYLE_DIM, "g looks at each of them.");
	for (l = list; l != NULL; l = l->next)
		build_provider(self, l->data, current);
	if (list != NULL && ai_model_catalog_get_updated(self->catalog) != NULL)
		ai_tui_note(self, AI_STYLE_DIM, "Limits of models as their providers published them on %s.", ai_model_catalog_get_updated(self->catalog));
	g_list_free_full(list, (GDestroyNotify)ai_provider_health_unref);
}

/* ---- acting ------------------------------------------------------------------------------ */

/* What is shown is a line for a shell, with pipes in some of them. */
static void
on_run(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	const gchar *argv[] = { "sh", "-c", job->text, NULL };
	g_autoptr(GError) error = NULL;

	(void)value;
	if (!b->host->suspend(b->host->data, argv, &error))
		ai_tui_say(page, "It did not run: %s", error != NULL ? error->message : "unknown reason");
	providers_load(page);
}

static void
run_command(gpointer page, const gchar *command)
{
	AiTuiJob job = { 0 };
	g_autofree gchar *question = NULL;

	if (command == NULL)
	{
		ai_tui_say(page, "There is nothing to run for it");
		return;
	}
	job.text = command;
	question = g_strdup_printf("Run this in the terminal?\n%s", command);
	ai_tui_confirm(page, question, "Yes, run it", &job, on_run);
}

/* The whole command stands on the page while the question is open. */
static void
show_details(gpointer page)
{
	g_autofree gchar *key = g_strdup(ai_tui_current(page)->key);

	ai_tui_set_open(page, key, TRUE);
}

static void
do_fix(gpointer page)
{
	AiProviderHealth *health = ai_tui_current_item(page, ROW_PROVIDER, "a provider");

	if (health == NULL)
		return;
	show_details(page);
	run_command(page, ai_provider_health_get_fix_command(health));
}

static void
do_update(gpointer page)
{
	AiProviderHealth *health = ai_tui_current_item(page, ROW_PROVIDER, "a provider");

	if (health == NULL)
		return;
	show_details(page);
	run_command(page, ai_provider_health_get_update_command(health));
}

static void
on_refreshed(GObject *source, GAsyncResult *result, gpointer data)
{
	AiTuiBase *b = data;
	g_autoptr(GError) error = NULL;
	gboolean ok = ai_model_catalog_refresh_finish(AI_MODEL_CATALOG(source), result, &error);

	g_clear_pointer(&b->doing, g_free);
	if (!b->dead)
	{
		if (!ok)
			ai_tui_set_error(b, error->message);
		else
			ai_tui_say(b, "These are its models now");
		ai_tui_changed(b);
	}
	ai_tui_unref(b);
}

static void
do_models(gpointer page)
{
	ProvidersPage *self = page;
	AiProviderHealth *health = ai_tui_current_item(page, ROW_PROVIDER, "a provider");
	g_autoptr(GObject) client = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;

	if (health == NULL || self->base.doing != NULL)
		return;
	client = ai_provider_factory_new_from_string(ai_provider_health_get_provider(health), NULL, &error);
	if (client == NULL || !AI_IS_PROVIDER(client) || AI_PROVIDER_GET_IFACE(client)->list_models_async == NULL)
	{
		ai_tui_say(page, "%s", error != NULL ? error->message : "It has no list of its models to ask for");
		return;
	}
	key = g_strconcat("provider ", ai_provider_health_get_provider(health), NULL);
	ai_tui_set_open(page, key, TRUE);
	self->base.doing = g_strdup("Asking for its models");
	ai_model_catalog_refresh_async(self->catalog, AI_PROVIDER(client), 0, self->base.cancellable, on_refreshed, ai_tui_ref(page));
}

static void
providers_open(gpointer page, AiTuiRow *row)
{
	AiTuiBase *b = page;
	AiActions *actions = b->host->get_actions(b->host->data);
	g_autofree gchar *key = g_strdup(row->key);
	g_autofree gchar *line = NULL;

	if (row->kind == ROW_PROVIDER)
	{
		ai_tui_set_open(page, key, !ai_tui_get_open(page, key, FALSE));
		return;
	}
	line = g_strdup_printf("switch-model %s/%s", ai_model_info_get_provider(row->item), ai_model_info_get_id(row->item));
	if (!ai_actions_has(actions, "switch-model") || !ai_actions_run(actions, line))
		ai_tui_say(page, "%s", ai_model_info_get_id(row->item));
}

static void
do_use(gpointer page)
{
	AiTuiBase *b = page;
	AiActions *actions = b->host->get_actions(b->host->data);
	AiProviderHealth *health = ai_tui_current_item(page, ROW_PROVIDER, "a provider");
	g_autofree gchar *line = NULL;

	if (health == NULL)
		return;
	line = g_strdup_printf("switch-provider %s", ai_provider_health_get_provider(health));
	if (!ai_actions_has(actions, "switch-provider") || !ai_actions_run(actions, line))
		ai_tui_say(page, "The provider cannot be changed from here");
}

static const AiTuiCommand COMMANDS[] = {
	{ "x", "run the command that puts it right, in this terminal", do_fix },
	{ "s", "use it in this conversation", do_use },
	{ "M", "ask it for its models", do_models },
	{ "U", "run the command that updates it", do_update },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ProvidersPage), COMMANDS, providers_start, providers_load, providers_build, providers_open, providers_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_providers, "providers", "Providers", "switch-provider", KIND,
                   "TAB details and models  x fix  s use  M models  U update  ? keys")
