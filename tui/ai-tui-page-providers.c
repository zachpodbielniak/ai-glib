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

#include "vcs/ai-vcs-private.h"

#include <string.h>

enum { ROW_PROVIDER = 1, ROW_MODEL };

typedef struct
{
	AiTuiBase                 base;
	AiProviderHealthMonitor  *monitor;
	AiModelCatalog           *catalog;
	GList                    *offered;   /* AiAcpPreset, of the registry */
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
	g_list_free_full(self->offered, (GDestroyNotify)ai_acp_preset_unref);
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

/* ---- an agent from the registry ------------------------------------------------------------ */

typedef struct
{
	gpointer  page;      /* a reference */
	gboolean  fetched;
} RegistryRead;

static void
free_presets(gpointer data)
{
	g_list_free_full(data, (GDestroyNotify)ai_acp_preset_unref);
}

static AiAcpPreset *
find_offered(gpointer page, const gchar *id)
{
	ProvidersPage *self = page;
	GList *l;

	for (l = self->offered; l != NULL; l = l->next)
		if (g_str_equal(ai_acp_preset_get_id(l->data), id))
			return l->data;
	return NULL;
}

static gpointer
save_preset(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiAcpPreset) preset = ai_acp_presets_lookup(job->text);

	(void)cancellable;
	return GINT_TO_POINTER(preset != NULL && ai_acp_presets_keep(preset, error));
}

static void
on_preset_saved(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	AiAcpPreset *preset = find_offered(page, job->text);
	g_autofree gchar *key = NULL;

	(void)result;
	if (error != NULL)
	{
		ai_acp_presets_unregister(job->text);
		return;
	}
	key = g_strconcat("provider ", job->text, NULL);
	ai_tui_set_open(page, key, TRUE);
	ai_tui_select(page, key);
	ai_tui_say(page, "%s is a provider now; s uses it", job->text);
	providers_load(page);
	/* What installs it is a command for these two, and is asked about by
	 * itself; an archive is for the person to unpack. */
	if (preset != NULL && (ai_acp_preset_get_source(preset) == AI_ACP_PRESET_SOURCE_NPX ||
	                       ai_acp_preset_get_source(preset) == AI_ACP_PRESET_SOURCE_UVX))
		run_command(page, ai_acp_preset_get_install_hint(preset));
}

static void
on_preset_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiAcpPreset *preset = find_offered(page, job->text);
	g_autoptr(GError) error = NULL;

	(void)value;
	if (preset == NULL)
		return;
	if (!ai_acp_presets_register(preset, &error))
		ai_tui_set_error(page, error->message);
	else
		ai_tui_act(page, "Adding it", "", job, save_preset, NULL, on_preset_saved);
}

/* All of it: this is what the yes is for. */
static void
on_preset_chosen(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiAcpPreset *preset = find_offered(page, value);
	g_autoptr(GString) question = NULL;
	g_autofree gchar *yes = NULL;
	const gchar *const *argv;
	const gchar *const *environment;
	AiTuiJob next = { 0 };
	guint i;

	(void)job;
	if (preset == NULL)
		return;
	question = g_string_new(NULL);
	g_string_append_printf(question, "Add %s as the provider \"%s\"?\nIt runs:", ai_acp_preset_get_name(preset), ai_acp_preset_get_id(preset));
	argv = ai_acp_preset_get_argv(preset);
	for (i = 0; argv[i] != NULL; i++)
	{
		g_autofree gchar *word = g_shell_quote(argv[i]);
		gboolean plain = strpbrk(argv[i], " \t\n'\"\\$`;&|<>()*?[]#~!{}") == NULL && argv[i][0] != '\0';
		/* Somebody else wrote it: what cannot be seen is spelled out. */
		g_autofree gchar *shown = ai_vcs_display_path(plain ? argv[i] : word);

		g_string_append_printf(question, " %s", shown);
	}
	environment = ai_acp_preset_get_environment(preset);
	for (i = 0; environment != NULL && environment[i] != NULL; i++)
	{
		g_autofree gchar *shown = ai_vcs_display_path(environment[i]);

		g_string_append_printf(question, "%s %s", i == 0 ? "\nWith:" : "", shown);
	}
	if (ai_acp_preset_get_install_hint(preset) != NULL)
		g_string_append_printf(question, "\nNot installed by this: %s", ai_acp_preset_get_install_hint(preset));
	if (ai_acp_preset_get_docs_url(preset) != NULL)
		g_string_append_printf(question, "\n%s", ai_acp_preset_get_docs_url(preset));
	next.text = value;
	yes = g_strdup_printf("Yes, add \"%s\"", ai_acp_preset_get_id(preset));
	ai_tui_confirm(page, question->str, yes, &next, on_preset_confirmed);
}

static void
on_registry(GObject *source, GAsyncResult *result, gpointer data)
{
	RegistryRead *reading = data;
	ProvidersPage *self = reading->page;
	AiTuiBase *b = reading->page;
	g_autoptr(GError) error = NULL;
	GList *presets = reading->fetched ? ai_acp_registry_fetch_finish(result, &error) : ai_acp_registry_load_finish(result, &error);
	GList *list = NULL, *l;

	(void)source;
	g_clear_pointer(&b->doing, g_free);
	if (b->dead)
		free_presets(presets);
	else if (presets == NULL)
	{
		ai_tui_set_error(b, error != NULL ? error->message : "The registry names no agent for this machine.");
		ai_tui_changed(b);
	}
	else
	{
		g_clear_pointer(&self->offered, free_presets);
		self->offered = presets;
		for (l = presets; l != NULL; l = l->next)
		{
			g_autofree gchar *detail = g_strdup_printf("%s%s%s", ai_acp_preset_get_version(l->data) != NULL ? ai_acp_preset_get_version(l->data) : "",
				ai_acp_preset_get_version(l->data) != NULL ? "  " : "",
				ai_acp_preset_get_description(l->data) != NULL ? ai_acp_preset_get_description(l->data) : "");

			list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PROVIDER, ai_acp_preset_get_name(l->data), detail, ai_acp_preset_get_id(l->data)));
		}
		ai_tui_changed(b);
		ai_tui_choose(b, "acp-agent", "Add which agent:", list, NULL, on_preset_chosen);
	}
	ai_tui_unref(b);
	g_free(reading);
}

static RegistryRead *
registry_read(gpointer page, gboolean fetched)
{
	RegistryRead *reading = g_new0(RegistryRead, 1);

	reading->page = ai_tui_ref(page);
	reading->fetched = fetched;
	((AiTuiBase *)page)->doing = g_strdup("Reading the registry");
	ai_tui_changed(page);
	return reading;
}

static void
on_registry_file(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	g_autofree gchar *home = g_str_has_prefix(value, "~/") ? g_build_filename(g_get_home_dir(), value + 2, NULL) : g_strdup(value);
	g_autofree gchar *path = g_canonicalize_filename(home, ai_tui_directory(page));
	g_autoptr(GFile) file = g_file_new_for_path(path);

	(void)job;
	if (*value != '\0' && b->doing == NULL)
		ai_acp_registry_load_async(file, b->cancellable, on_registry, registry_read(page, FALSE));
}

/* AI_ACP_REGISTRY names another list, as in ai-gui. */
static const gchar *
registry_url(void)
{
	const gchar *other = g_getenv("AI_ACP_REGISTRY");

	return other != NULL && *other != '\0' ? other : AI_ACP_REGISTRY_URL;
}

static void
on_registry_source(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;

	(void)job;
	if (b->doing != NULL)
		return;
	if (g_str_equal(value, "file"))
		ai_tui_ask(page, "acp-registry", "The registry's file:", NULL, NULL, on_registry_file);
	else if (g_str_equal(value, "official"))
		ai_acp_registry_fetch_async(registry_url(), b->cancellable, on_registry, registry_read(page, TRUE));
}

static void
do_add(gpointer page)
{
	GList *list = NULL;

	list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PLAIN, "Fetch the official list", registry_url(), "official"));
	list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PLAIN, "Read a file", "one that was downloaded, or your own", "file"));
	ai_tui_choose(page, NULL, "Agents that speak the Agent Client Protocol, from:", list, NULL, on_registry_source);
}

static gpointer
forget_preset(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)cancellable;
	return GINT_TO_POINTER(ai_acp_presets_forget(job->text, error));
}

static void
on_forgotten(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)result;
	if (error != NULL)
		return;
	ai_tui_say(page, "%s is no provider any more; the program is where it was", job->text);
	providers_load(page);
}

static void
on_forget_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Forgetting it", "", job, forget_preset, NULL, on_forgotten);
}

static void
do_forget(gpointer page)
{
	AiProviderHealth *health = ai_tui_current_item(page, ROW_PROVIDER, "a provider");
	g_autoptr(AiAcpPreset) preset = NULL;
	g_autofree gchar *question = NULL;
	AiTuiJob job = { 0 };

	if (health == NULL)
		return;
	job.text = ai_provider_health_get_provider(health);
	preset = ai_acp_presets_lookup(job.text);
	if (preset == NULL || ai_acp_preset_get_source(preset) == AI_ACP_PRESET_SOURCE_BUILTIN)
	{
		ai_tui_say(page, "%s was not added by you", job.text);
		return;
	}
	question = g_strdup_printf("Forget the agent \"%s\" that was added?\nSessions that used it cannot go on with it.", job.text);
	ai_tui_confirm(page, question, "Yes, forget it", &job, on_forget_confirmed);
}

static const AiTuiCommand COMMANDS[] = {
	{ "A", "add an agent from the ACP registry", do_add },
	{ "D", "forget one that was added", do_forget },
	{ "x", "run the command that puts it right, in this terminal", do_fix },
	{ "s", "use it in this conversation", do_use },
	{ "M", "ask it for its models", do_models },
	{ "U", "run the command that updates it", do_update },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ProvidersPage), COMMANDS, providers_start, providers_load, providers_build, providers_open, providers_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_providers, "providers", "Providers", "providers", KIND,
                   "TAB details and models  x fix  s use  M models  U update  ? keys")
