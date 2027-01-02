/*
 * ai-tui-pickers.h - What is asked in the minibuffer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Sessions, projects, models, themes, files: each a prompt with fuzzy
 * completion, and a preview where looking is better than reading.
 */

#pragma once

#include "ai-tui-app.h"

static GList *
add_candidate(GList *list, AiCandidateKind kind, const gchar *label, const gchar *detail, const gchar *value)
{
	return g_list_append(list, ai_candidate_new(kind, label, detail, value));
}

static void
free_candidates(GList *list)
{
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
}

/* ================================================================
 * Sessions and projects
 * ================================================================ */

static void
on_session_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	preview_clear(app);
	if (value != NULL)
		session_open(app, value);
	app_schedule_redraw(app);
}

static void
on_session_looked_at(const AiCandidate *candidate, gpointer user_data)
{
	session_preview(user_data, candidate != NULL ? ai_candidate_get_value(candidate) : NULL);
}

static GList *
session_candidates(App *app, const gchar *project, gboolean all, gboolean here_too)
{
	g_autoptr(GPtrArray) items = app_list_items(app, all);
	GList *list = NULL;
	gint64 now = g_get_real_time();
	guint i;

	for (i = 0; i < items->len; i++)
	{
		AiTuiListItem *item = g_ptr_array_index(items, i);
		g_autofree gchar *label = ai_project_label_for_path(item->project);
		g_autofree gchar *age = ai_tui_format_age(item->updated, now);
		g_autofree gchar *detail = NULL;
		static const gchar * const MARKS[] = { "", "running, ", "needs you, ", "failed, ", "unread, ", "open elsewhere, " };
		static const gchar * const STATES[] = { "pinned, ", "", "snoozed, ", "settled, ", "archived, " };

		if ((project != NULL && g_strcmp0(item->project, project) != 0) ||
		    (!here_too && g_strcmp0(item->id, app->s->id) == 0))
			continue;
		detail = g_strdup_printf("%s%s%s%s%s%s%s", MARKS[item->mark], STATES[item->lifecycle], label,
			item->branch != NULL && *item->branch != '\0' ? " " : "", item->branch != NULL ? item->branch : "",
			*age != '\0' ? "  " : "", age);
		list = add_candidate(list, AI_CANDIDATE_SESSION, item->title != NULL && *item->title != '\0'
			? item->title : "New session", detail, item->id);
	}
	return list;
}

static void
pick_session(App *app, const gchar *project, const gchar *prompt)
{
	GList *list = session_candidates(app, project, FALSE, FALSE);

	ai_minibuffer_read(app->minibuffer, "switch-session", prompt, NULL, list, TRUE, on_session_chosen, app, NULL);
	ai_minibuffer_set_preview_func(app->minibuffer, on_session_looked_at, app, NULL);
	if (list == NULL)
		ai_minibuffer_set_note(app->minibuffer, "This is the only session. new-session starts another.");
	free_candidates(list);
}

/* By what was typed: an id, or the start of a title. */
static const gchar *
find_session_id(App *app, const gchar *words)
{
	GList *l;
	guint i;

	for (i = 0; i < app->sessions->len; i++)
	{
		Session *s = g_ptr_array_index(app->sessions, i);

		if (g_str_equal(s->id, words) || g_str_has_prefix(session_title(s), words))
			return s->id;
	}
	for (l = app->threads; l != NULL; l = l->next)
	{
		const gchar *title = ai_thread_get_field(l->data, "title");

		if (g_str_equal(ai_thread_get_id(l->data), words) || (title != NULL && g_str_has_prefix(title, words)))
			return ai_thread_get_id(l->data);
	}
	return NULL;
}

static void
on_switch_project(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	g_autofree gchar *project = g_strdup(value);

	if (project == NULL)
		return;
	pick_session(app, project, "Session of the project:");
}

static void
pick_project(App *app)
{
	g_autoptr(GPtrArray) items = app_list_items(app, TRUE);
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	GList *list = NULL;
	guint i;

	for (i = 0; i < items->len; i++)
	{
		AiTuiListItem *item = g_ptr_array_index(items, i);
		g_autofree gchar *label = NULL;

		if (item->project == NULL || g_hash_table_contains(seen, item->project))
			continue;
		g_hash_table_add(seen, item->project);
		label = ai_project_label_for_path(item->project);
		list = add_candidate(list, AI_CANDIDATE_PROJECT, label, item->project, item->project);
	}
	ai_minibuffer_read(app->minibuffer, "switch-project", "Project:", NULL, list, TRUE, on_switch_project, app, NULL);
	free_candidates(list);
}

/* ---- searching all of them ---- */

static void
on_hits(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	g_autoptr(GError) error = NULL;
	GList *hits = ai_thread_index_search_finish(AI_THREAD_INDEX(source), result, &error);
	GList *list = NULL, *l;

	app->busy_work--;
	if (error == NULL && app->running && g_strcmp0(ai_minibuffer_get_name(app->minibuffer), "search-sessions") == 0)
	{
		for (l = hits; l != NULL; l = l->next)
		{
			const gchar *title = ai_thread_hit_get_title(l->data);

			list = add_candidate(list, AI_CANDIDATE_MESSAGE, title != NULL && *title != '\0' ? title : "Untitled",
				ai_thread_hit_get_snippet(l->data), ai_thread_hit_get_id(l->data));
		}
		ai_minibuffer_set_candidates(app->minibuffer, list, "");
		free_candidates(list);
	}
	g_list_free_full(hits, g_object_unref);
}

static void
search_sessions_now(App *app)
{
	if (app->search_cancel != NULL)
		g_cancellable_cancel(app->search_cancel);
	g_clear_object(&app->search_cancel);
	app->search_cancel = g_cancellable_new();
	app->busy_work++;
	ai_thread_index_search_async(app->index, ai_minibuffer_get_input(app->minibuffer), 50, app->search_cancel, on_hits, app);
}

static void
on_index_updated(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;

	ai_thread_index_update_finish(AI_THREAD_INDEX(source), result, NULL);
	app->busy_work--;
	if (app->running && g_strcmp0(ai_minibuffer_get_name(app->minibuffer), "search-sessions") == 0)
		search_sessions_now(app);
}

static void
on_minibuffer_input(AiMinibuffer *minibuffer, const gchar *text, gpointer user_data)
{
	App *app = user_data;

	if (app->running && g_strcmp0(ai_minibuffer_get_name(minibuffer), "search-sessions") == 0)
		search_sessions_now(app);
}

static void
pick_by_text(App *app, const gchar *words)
{
	if (app->index == NULL)
		app->index = ai_thread_index_new(app->store, NULL);
	ai_minibuffer_read(app->minibuffer, "search-sessions", "Search sessions:", words, NULL, TRUE, on_session_chosen, app, NULL);
	ai_minibuffer_set_preview_func(app->minibuffer, on_session_looked_at, app, NULL);
	ai_minibuffer_set_note(app->minibuffer, "words, \"a phrase\", project:x branch:y before:2026-12 is:archived");
	app->busy_work++;
	ai_thread_index_update_async(app->index, app->cancel, on_index_updated, app);
	search_sessions_now(app);
}

/* ================================================================
 * Model, provider, effort, access mode, theme
 * ================================================================ */

static void
on_model_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	if (value != NULL && *value != '\0')
		apply_model(app->s, value);
}

static GList *
model_candidates(App *app, GList *also)
{
	GObject *provider = ai_conversation_get_provider(app->s->conversation);
	g_autofree gchar *name = ai_provider_factory_dup_name(provider);
	const gchar *current = current_model_id(provider);
	g_autolist(AiModelInfo) known = ai_model_catalog_list(app->catalog, name, FALSE);
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	GList *list = NULL, *l;

	for (l = known; l != NULL; l = l->next)
	{
		const AiModelInfo *info = l->data;
		const gchar *id = ai_model_info_get_id(info);
		AiModelStatus status = ai_model_info_get_status(info);
		g_autofree gchar *window = ai_model_info_get_context_window(info) > 0
			? ai_tui_format_count(ai_model_info_get_context_window(info)) : NULL;
		g_autofree gchar *detail = NULL;

		if (ai_model_info_get_listed(info) == AI_TRI_FALSE || g_hash_table_contains(seen, id))
			continue;
		g_hash_table_add(seen, (gpointer)id);
		detail = g_strdup_printf("%s%s%s%s%s%s", g_strcmp0(id, current) == 0 ? "current  " : "",
			ai_model_info_get_name(info) != NULL && g_strcmp0(ai_model_info_get_name(info), id) != 0 ? ai_model_info_get_name(info) : "",
			window != NULL ? "  " : "", window != NULL ? window : "",
			status == AI_MODEL_STATUS_PREVIEW ? "  preview" : "",
			status == AI_MODEL_STATUS_DEPRECATED ? "  deprecated" : "");
		list = add_candidate(list, AI_CANDIDATE_MODEL, id, detail, id);
	}
	for (l = also; l != NULL; l = l->next)
		if (!g_hash_table_contains(seen, l->data))
			list = add_candidate(list, AI_CANDIDATE_MODEL, l->data,
				g_strcmp0(l->data, current) == 0 ? "current" : NULL, l->data);
	return list;
}

static void
show_model_candidates(App *app, GList *also)
{
	GList *list;

	if (!app->running || g_strcmp0(ai_minibuffer_get_name(app->minibuffer), "switch-model") != 0)
		return;
	list = model_candidates(app, also);
	ai_minibuffer_set_candidates(app->minibuffer, list, NULL);
	if (*ai_minibuffer_get_input(app->minibuffer) == '\0')
		ai_minibuffer_select(app->minibuffer, current_model_id(ai_conversation_get_provider(app->s->conversation)));
	ai_minibuffer_set_note(app->minibuffer, list != NULL ? NULL : "This provider lists no models; type an id.");
	free_candidates(list);
}

static void
on_models_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	GList *models = ai_provider_list_models_finish(AI_PROVIDER(source), result, NULL);

	app->busy_work--;
	show_model_candidates(app, models);
	g_list_free_full(models, g_free);
}

static void
pick_model(App *app)
{
	GObject *provider = ai_conversation_get_provider(app->s->conversation);

	ai_minibuffer_read(app->minibuffer, "switch-model", "Model:", NULL, NULL, FALSE, on_model_chosen, app, NULL);
	show_model_candidates(app, NULL);
	/* The provider's own list is asked for and added when it comes. */
	if (AI_PROVIDER_GET_IFACE(provider)->list_models_async != NULL)
	{
		app->busy_work++;
		ai_provider_list_models_async(AI_PROVIDER(provider), app->cancel, on_models_listed, app);
	}
}

static void
on_provider_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	if (value != NULL)
		apply_provider(app->s, value);
}

static void
pick_provider(App *app)
{
	g_autofree gchar *current = ai_provider_factory_dup_name(ai_conversation_get_provider(app->s->conversation));
	GList *names = ai_provider_factory_list_names(), *list = NULL, *l;

	for (l = names; l != NULL; l = l->next)
		list = add_candidate(list, AI_CANDIDATE_PROVIDER, l->data, g_strcmp0(l->data, current) == 0 ? "current" : NULL, l->data);
	ai_minibuffer_read(app->minibuffer, "switch-provider", "Provider:", NULL, list, TRUE, on_provider_chosen, app, NULL);
	ai_minibuffer_select(app->minibuffer, current);
	ai_minibuffer_set_note(app->minibuffer, "The conversation goes along.");
	free_candidates(list);
	g_list_free_full(names, g_free);
}

static void
on_effort_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	if (value != NULL)
		apply_effort(app->s, value);
}

static void
pick_effort(App *app)
{
	GObject *provider = ai_conversation_get_provider(app->s->conversation);
	g_autofree gchar *name = ai_provider_factory_dup_name(provider);
	g_autoptr(AiModelInfo) info = NULL;
	const gchar *current, *model;
	GList *list = NULL;

	if (!AI_IS_CLI_CLIENT(provider))
	{
		app_message(app, "This provider has no effort level");
		return;
	}
	current = ai_cli_client_get_effort_level(AI_CLI_CLIENT(provider));
	model = current_model_id(provider);
	info = model != NULL ? ai_model_catalog_lookup(app->catalog, name, model) : NULL;
	if (info != NULL && ai_model_info_get_efforts(info) != NULL && ai_model_info_get_efforts(info)[0] != NULL)
	{
		const gchar * const *each;

		for (each = ai_model_info_get_efforts(info); *each != NULL; each++)
			list = add_candidate(list, AI_CANDIDATE_SETTING, *each, g_strcmp0(*each, current) == 0 ? "current"
				: g_strcmp0(*each, ai_model_info_get_default_effort(info)) == 0 ? "the model's default" : NULL, *each);
	}
	else
	{
		g_autoptr(GEnumClass) levels = g_type_class_ref(AI_TYPE_EFFORT_LEVEL);
		guint i;

		for (i = 0; i < levels->n_values; i++)
			list = add_candidate(list, AI_CANDIDATE_SETTING, levels->values[i].value_nick,
				g_strcmp0(levels->values[i].value_nick, current) == 0 ? "current" : NULL, levels->values[i].value_nick);
	}
	ai_minibuffer_read(app->minibuffer, "switch-effort", "Effort:", NULL, list, FALSE, on_effort_chosen, app, NULL);
	ai_minibuffer_select(app->minibuffer, current);
	free_candidates(list);
}

static const AiPermissionMode MODES[] = {
	AI_PERMISSION_MODE_SUPERVISED, AI_PERMISSION_MODE_ACCEPT_EDITS, AI_PERMISSION_MODE_AUTO,
	AI_PERMISSION_MODE_FULL_ACCESS, AI_PERMISSION_MODE_PLAN
};

static void
on_mode_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	AiPermissionMode mode;

	if (value != NULL && ai_permission_mode_from_string(value, &mode))
		apply_mode(app->s, mode);
}

static void
pick_mode(App *app)
{
	GList *list = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(MODES); i++)
	{
		g_autofree gchar *reason = NULL;
		AiCandidate *c = ai_candidate_new(AI_CANDIDATE_SETTING, ai_permission_mode_get_label(MODES[i]),
			ai_permission_mode_get_description(MODES[i]), ai_permission_mode_to_string(MODES[i]));

		if (!ai_conversation_supports_access_mode(app->s->conversation, MODES[i], &reason))
			ai_candidate_set_disabled_reason(c, reason != NULL ? reason : "not with this provider");
		list = g_list_append(list, c);
	}
	ai_minibuffer_read(app->minibuffer, "permission-mode", "Access:", NULL, list, TRUE, on_mode_chosen, app, NULL);
	ai_minibuffer_select(app->minibuffer, ai_permission_mode_to_string(ai_conversation_get_access_mode(app->s->conversation)));
	free_candidates(list);
}

/* The next one this provider can do; the others are passed over. */
static void
cycle_mode(Session *s)
{
	AiPermissionMode now = ai_conversation_get_access_mode(s->conversation);
	guint at = 0, i;

	if (app_is_busy(s))
	{
		app_message(s->app, "Wait for the current turn to finish before changing mode");
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(MODES); i++)
		if (MODES[i] == now)
			at = i + 1;
	for (i = 0; i < G_N_ELEMENTS(MODES); i++)
	{
		AiPermissionMode next = MODES[(at + i) % G_N_ELEMENTS(MODES)];

		if (next != now && ai_conversation_supports_access_mode(s->conversation, next, NULL))
		{
			apply_mode(s, next);
			return;
		}
	}
	{
		g_autofree gchar *reason = NULL;

		ai_conversation_supports_access_mode(s->conversation, MODES[at % G_N_ELEMENTS(MODES)], &reason);
		app_message(s->app, "%s", reason != NULL ? reason : "This provider has one mode only");
	}
}

/* ---- settings that are kept ---- */

static void
save_setting_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	const gchar *settings[2] = { data, NULL };
	GError *error = NULL;

	if (ai_config_save_settings(config, "ai-tui", settings, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_setting_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	g_autoptr(GError) error = NULL;

	app->busy_work--;
	if (!g_task_propagate_boolean(G_TASK(result), &error) && app->running)
		app_message(app, "Not saved: %s", error->message);
}

/* "ui.theme=nord": for ai-tui, in the person's own file, off the loop. */
static void
app_save_setting(App *app, const gchar *name, const gchar *value)
{
	g_autoptr(GTask) task = g_task_new(NULL, NULL, on_setting_saved, app);
	g_autoptr(GError) error = NULL;

	if (!ai_config_set_setting(app->config, "ai-tui", name, value, &error))
	{
		app_message(app, "%s", error->message);
		return;
	}
	app->busy_work++;
	g_task_set_task_data(task, g_strdup_printf("%s=%s", name, value), g_free);
	g_task_run_in_thread(task, save_setting_thread);
}

static void
apply_theme(App *app, const AiTheme *theme)
{
	guint i;

	if (theme == NULL || app->theme == theme)
		return;
	app->theme = theme;
	theme_off = FALSE;
	init_colours(app);
	clearok(curscr, TRUE);
	/* A span's colour is looked up as it is drawn; nothing else is old. */
	for (i = 0; i < app->sessions->len; i++)
		ai_tui_rows_invalidate(((Session *)g_ptr_array_index(app->sessions, i))->rows, 0);
	app_schedule_redraw(app);
}

static void
on_theme_looked_at(const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	apply_theme(app, candidate != NULL ? ai_theme_find(ai_candidate_get_value(candidate), NULL) : app->theme_before);
}

static void
on_theme_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	const AiTheme *theme = value != NULL ? ai_theme_find(value, NULL) : app->theme_before;

	apply_theme(app, theme);
	if (value != NULL && theme != NULL)
	{
		app_save_setting(app, "ui.theme", theme->name);
		app_message(app, "Theme: %s", theme->name);
	}
	app->theme_before = NULL;
}

static void
pick_theme(App *app)
{
	GList *list = NULL;
	const AiTheme *now = app->theme;
	guint i;

	for (i = 0; i < ai_theme_count(); i++)
	{
		const AiTheme *theme = ai_theme_get(i);

		list = add_candidate(list, AI_CANDIDATE_SETTING, theme->name, theme == now ? "current"
			: ai_theme_is_native(theme) ? "the terminal's own colours" : ai_theme_is_dark(theme) ? "dark" : "light", theme->name);
	}
	ai_minibuffer_read(app->minibuffer, "themes", "Theme:", NULL, list, TRUE, on_theme_chosen, app, NULL);
	app->theme_before = now;
	ai_minibuffer_select(app->minibuffer, now->name);
	ai_minibuffer_set_preview_func(app->minibuffer, on_theme_looked_at, app, NULL);
	free_candidates(list);
}

/* ================================================================
 * Settings by name
 * ================================================================ */

static const struct
{
	const gchar *name;
	const gchar *what;
	const gchar *values;     /* NULL: has a picker of its own */
} SETTINGS[] = {
	{ "ui.keymap", "Key profile", "none|doom|emacs|vim" },
	{ "ui.while-busy", "What Enter does during a turn", "queue|steer|interrupt" },
	{ "ui.permission-mode", "Access mode of new sessions", "supervised|accept-edits|auto|full-access|plan" },
	{ "ui.which-key-delay", "Milliseconds before the keys that may follow are shown", "0|200|500|1000" },
	{ "ui.theme", "Theme", NULL },
	{ "open-dashboard-on-load", "Begin with the dashboard", "true|false" }
};

static void
on_setting_value(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	g_autofree gchar *name = g_strdup(g_object_get_data(G_OBJECT(app->minibuffer), "ai-tui-setting"));

	if (value == NULL || name == NULL)
		return;
	app_save_setting(app, name, value);
	if (g_str_equal(name, "ui.keymap"))
	{
		ai_keymap_set_profile(app->keymap, ai_keymap_profile_from_string(value));
		app->normal = FALSE;
	}
	else if (g_str_equal(name, "ui.which-key-delay"))
		ai_minibuffer_set_which_key_delay(app->minibuffer, (guint)g_ascii_strtoull(value, NULL, 10));
	else if (g_str_equal(name, "ui.permission-mode"))
		ai_permission_mode_from_string(value, &app->mode);
	app_message(app, "%s: %s", name, value);
	app_schedule_redraw(app);
}

static void
on_setting_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	g_auto(GStrv) values = NULL;
	GList *list = NULL;
	guint i, j;

	for (i = 0; value != NULL && i < G_N_ELEMENTS(SETTINGS); i++)
	{
		if (!g_str_equal(SETTINGS[i].name, value))
			continue;
		if (SETTINGS[i].values == NULL)
		{
			pick_theme(app);
			return;
		}
		values = g_strsplit(SETTINGS[i].values, "|", -1);
		for (j = 0; values[j] != NULL; j++)
			list = add_candidate(list, AI_CANDIDATE_SETTING, values[j], NULL, values[j]);
		g_object_set_data_full(G_OBJECT(app->minibuffer), "ai-tui-setting", g_strdup(SETTINGS[i].name), g_free);
		ai_minibuffer_read(app->minibuffer, "preferences-value", SETTINGS[i].what, NULL, list,
			!g_str_equal(value, "ui.which-key-delay"), on_setting_value, app, NULL);
		free_candidates(list);
		return;
	}
}

static void
pick_setting(App *app)
{
	GList *list = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(SETTINGS); i++)
		list = add_candidate(list, AI_CANDIDATE_SETTING, SETTINGS[i].what, SETTINGS[i].name, SETTINGS[i].name);
	ai_minibuffer_read(app->minibuffer, "preferences", "Setting:", NULL, list, TRUE, on_setting_chosen, app, NULL);
	ai_minibuffer_set_note(app->minibuffer, "Kept in config.yaml under apps.ai-tui; the rest is edited there.");
	free_candidates(list);
}

/* ================================================================
 * Files, stashes, text
 * ================================================================ */

static void
on_files_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	const gchar *directory = ai_conversation_get_working_directory(app->s->conversation);
	GList *answers, *l;

	if (value == NULL)
		return;
	answers = ai_minibuffer_dup_answers(app->minibuffer);
	if (answers == NULL)
	{
		g_autofree gchar *path = ai_minibuffer_expand_path(value, directory);

		session_attach_path(app->s, path);
	}
	for (l = answers; l != NULL; l = l->next)
	{
		g_autofree gchar *path = ai_minibuffer_expand_path(ai_candidate_get_value(l->data), directory);

		session_attach_path(app->s, path);
	}
	free_candidates(answers);
}

static void
pick_files(App *app)
{
	ai_minibuffer_read_file(app->minibuffer, "find-file", "Attach file:", NULL,
		ai_conversation_get_working_directory(app->s->conversation), FALSE, on_files_chosen, app, NULL);
	ai_minibuffer_set_multiple(app->minibuffer, TRUE);
}

static void
take_stash(App *app, guint index)
{
	Session *s = app->s;
	const gchar *name = NULL, *text = NULL;
	g_autofree gchar *which = NULL;

	if (!ai_thread_get_stash(s->thread, index, &name, &text, NULL, NULL))
		return;
	which = g_strdup(name);
	/* What is being written is not lost to what comes back. */
	if (!ai_tui_composer_is_blank(&s->draft))
		g_free(ai_thread_add_stash(s->thread, NULL, s->draft.text->str, NULL, g_get_real_time()));
	ai_tui_composer_set(&s->draft, text);
	ai_thread_remove_stash(s->thread, which);
	composer_changed(s);
}

static void
on_stash_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		take_stash(user_data, (guint)g_ascii_strtoull(value, NULL, 10));
}

static void
pick_stash(App *app)
{
	Session *s = app->s;
	guint n = ai_thread_get_n_stashes(s->thread), i;
	GList *list = NULL;

	if (n == 0)
	{
		app_message(app, "Nothing is stashed");
		return;
	}
	if (n == 1)
	{
		take_stash(app, 0);
		return;
	}
	for (i = n; i > 0; i--)
	{
		const gchar *name = NULL, *text = NULL;
		gint64 at = 0;
		g_autofree gchar *age = NULL, *line = NULL, *index = g_strdup_printf("%u", i - 1);

		ai_thread_get_stash(s->thread, i - 1, &name, &text, NULL, &at);
		age = ai_tui_format_age(at, g_get_real_time());
		line = ai_tui_fit(text, 60);
		list = add_candidate(list, AI_CANDIDATE_PLAIN, line, age, index);
	}
	ai_minibuffer_read(app->minibuffer, "pop-stash", "Bring back:", NULL, list, TRUE, on_stash_chosen, app, NULL);
	free_candidates(list);
}

/* ---- searching in the transcript ---- */

static void
search_step(App *app, const gchar *words, gint direction)
{
	Session *s = app->s;
	guint n = ai_tui_rows_get_n(s->rows), i, at = 0, total = 0, place = 0;
	gint found = -1;
	guint start, len;

	for (i = 0; *words != '\0' && i < n; i++)
		if (ai_tui_row_find(ai_tui_rows_get(s->rows, i), words, 0, &start, &len))
		{
			total++;
			at = i;
			/* Forward: the first at or past here; backward: the last before. */
			if (direction >= 0 ? found < 0 && (gint)i >= app->search_row + direction : (gint)i < app->search_row)
			{
				found = (gint)i;
				place = total;
			}
		}
	if (found < 0 && total > 0)
	{
		/* Round the end. */
		for (i = 0; i < n && direction >= 0; i++)
			if (ai_tui_row_find(ai_tui_rows_get(s->rows, i), words, 0, &start, &len))
				break;
		found = direction >= 0 ? (gint)i : (gint)at;
		place = direction >= 0 ? 1 : total;
	}
	if (found >= 0)
	{
		app->search_row = found;
		s->scroll = MAX(0, found - app->transcript.h / 3);
		s->follow = FALSE;
	}
	if (ai_minibuffer_get_state(app->minibuffer) == AI_MINIBUFFER_PROMPT)
	{
		g_autofree gchar *note = *words == '\0' ? NULL : total == 0 ? g_strdup("No matches")
			: g_strdup_printf("%u of %u matching rows", place, total);

		ai_minibuffer_set_note(app->minibuffer, note);
	}
	else if (total == 0)
		app_message(app, "No matches for \"%s\"", words);
	else
		app_message(app, "%u of %u matching rows", place, total);
	app_schedule_redraw(app);
}

static void
on_search(const gchar *input, gint direction, gpointer user_data)
{
	App *app = user_data;

	g_free(app->search);
	app->search = g_strdup(input);
	if (direction == 0)
		app->search_row = app->search_origin;
	search_step(app, input, direction);
}

static void
on_search_done(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	if (value == NULL)
	{
		app->s->scroll = app->search_origin;
		app->s->follow = app->search_followed;
		g_clear_pointer(&app->search, g_free);
	}
	app_schedule_redraw(app);
}

static void
begin_search(App *app, const gchar *words)
{
	app->search_origin = app->s->scroll;
	app->search_followed = app->s->follow;
	app->search_row = app->s->scroll;
	ai_minibuffer_read_search(app->minibuffer, "search-transcript", "Search:", words, on_search_done, app, NULL);
	ai_minibuffer_set_search_func(app->minibuffer, on_search, app, NULL);
}
