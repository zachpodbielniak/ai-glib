/*
 * ai-gui-panel-providers.c - Which providers work here, and their models
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Looking is passive: no login, no model is asked, no key is read out.  A
 * command that would fix something is put on a prompt and not run.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	AiGuiKit                *kit;
	AiProviderHealthMonitor *monitor;
	AiModelCatalog          *catalog;
	GSource                 *soon;
} State;

static void
state_free(gpointer data)
{
	State *self = data;

	if (self->soon != NULL)
	{
		g_source_destroy(self->soon);
		g_source_unref(self->soon);
	}
	if (self->monitor != NULL)
		g_signal_handlers_disconnect_by_data(self->monitor, self);
	g_clear_object(&self->monitor);
	g_clear_object(&self->catalog);
	g_free(self);
}

static AiGuiTone
tone_of(AiHealthState state)
{
	return state == AI_HEALTH_OK ? AI_GUI_TONE_OK : state == AI_HEALTH_WARNING ? AI_GUI_TONE_WARN
		: state == AI_HEALTH_ERROR ? AI_GUI_TONE_BAD : AI_GUI_TONE_DIM;
}

static void
rows_make(State *self)
{
	GList *all = self->monitor != NULL ? ai_provider_health_monitor_list(self->monitor) : NULL, *l;
	GPtrArray *rows;
	guint fine = 0, pass;
	g_autofree gchar *caption = NULL;

	if (all == NULL)
		return;
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (pass = 0; pass < 2; pass++)
	{
		gboolean first = TRUE;

		for (l = all; l != NULL; l = l->next)
		{
			AiProviderHealth *health = l->data;
			AiHealthState state = ai_provider_health_get_state(health);
			gboolean works = state == AI_HEALTH_OK || state == AI_HEALTH_WARNING;
			AiGuiRow *row;

			if (works != (pass == 0))
				continue;
			if (first)
				g_ptr_array_add(rows, ai_gui_row_new_heading(works ? _("Ready") : _("Not ready")));
			first = FALSE;
			fine += works;
			row = ai_gui_row_new(ai_provider_health_get_provider(health), ai_provider_health_get_name(health), ai_provider_health_get_message(health));
			row->icon = ai_provider_health_get_is_program(health) ? "utilities-terminal-symbolic" : "network-server-symbolic";
			row->tone = tone_of(state);
			row->dim = !works;
			ai_gui_row_set_badge(row, ai_health_state_to_string(state), tone_of(state));
			ai_gui_row_set_data(row, ai_provider_health_ref(health), (GDestroyNotify)ai_provider_health_unref);
			g_ptr_array_add(rows, row);
		}
	}
	g_list_free_full(all, (GDestroyNotify)ai_provider_health_unref);
	caption = g_strdup_printf(_("%u ready%s"), fine, ai_provider_health_monitor_is_checking(self->monitor) ? _(" \xc2\xb7 still looking") : "");
	ai_gui_kit_set_caption(self->kit, caption);
	ai_gui_kit_take_rows(self->kit, rows);
	ai_gui_kit_update_detail(self->kit);
}

static gboolean
on_soon(gpointer user_data)
{
	State *self = user_data;

	g_clear_pointer(&self->soon, g_source_unref);
	rows_make(self);
	return G_SOURCE_REMOVE;
}

/* A dozen answers arrive within a moment: one redraw for them. */
static void
redraw_soon(State *self)
{
	if (self->soon != NULL)
		return;
	self->soon = g_timeout_source_new(120);
	g_source_set_callback(self->soon, on_soon, self, NULL);
	g_source_attach(self->soon, g_main_context_get_thread_default());
}

static void
on_health(AiProviderHealthMonitor *monitor, const gchar *name, gpointer user_data)
{
	redraw_soon(user_data);
}

static void
on_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	g_autoptr(GError) error = NULL;
	GList *all = ai_provider_health_monitor_check_all_finish(AI_PROVIDER_HEALTH_MONITOR(source), result, &error);

	g_list_free_full(all, (GDestroyNotify)ai_provider_health_unref);
	g_weak_ref_clear(ref);
	g_free(ref);
	if (kit == NULL || ai_gui_kit_state(kit) == NULL || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		redraw_soon(ai_gui_kit_state(kit));
}

static gpointer
do_config(gpointer input, GCancellable *cancellable, GError **error)
{
	return ai_config_new();
}

static void
on_config(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);
	GWeakRef *ref;

	if (self->monitor == NULL)
	{
		self->monitor = ai_provider_health_monitor_new(result);
		g_signal_connect(self->monitor, "changed", G_CALLBACK(on_health), self);
	}
	ref = g_new0(GWeakRef, 1);
	g_weak_ref_init(ref, kit);
	ai_provider_health_monitor_check_all_async(self->monitor, ai_gui_kit_get_cancellable(kit), on_checked, ref);
}

static void
on_refresh(AiGuiKit *kit)
{
	ai_gui_kit_show_loading(kit, _("Looking at every provider\xe2\x80\xa6"));
	/* The configuration is a file, so it is read on a thread. */
	ai_gui_kit_load(kit, do_config, NULL, NULL, on_config, g_object_unref);
}

static const gchar *
say(AiTriState state)
{
	return state == AI_TRI_TRUE ? _("yes") : state == AI_TRI_FALSE ? _("no") : NULL;
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);
	AiProviderHealth *health = row->data;
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL);
	GList *models = ai_model_catalog_list(self->catalog, row->id, FALSE), *l;

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_text(card, ai_provider_health_get_message(health), FALSE, FALSE);
	ai_gui_card_fact(card, _("Installed"), say(ai_provider_health_get_installed(health)), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Version"), ai_provider_health_get_version(health), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Signed in"), say(ai_provider_health_get_signed_in(health)), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Account"), ai_provider_health_get_account(health), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Key from"), ai_provider_health_get_api_key_source(health), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Address"), ai_provider_health_get_endpoint(health), AI_GUI_TONE_DIM);
	ai_gui_card_fact(card, _("Program"), ai_provider_health_get_executable(health), AI_GUI_TONE_DIM);
	if (ai_provider_health_get_fix_command(health) != NULL)
		ai_gui_card_text(ai_gui_card_new(page, _("This would fix it")), ai_provider_health_get_fix_command(health), TRUE, FALSE);
	if (ai_provider_health_get_update_available(health) == AI_TRI_TRUE)
		ai_gui_card_text(ai_gui_card_new(page, _("A newer version is there")), ai_provider_health_get_update_command(health) != NULL
		                 ? ai_provider_health_get_update_command(health) : ai_provider_health_get_latest_version(health), TRUE, FALSE);
	if (models != NULL)
		card = ai_gui_card_new(page, _("Models"));
	for (l = models; l != NULL; l = l->next)
	{
		gint64 window = ai_model_info_get_context_window(l->data);
		g_autofree gchar *size = window > 0 ? ai_gui_format_count(window) : NULL;
		const gchar *status = ai_model_info_get_status(l->data) == AI_MODEL_STATUS_CURRENT ? NULL : ai_model_status_to_string(ai_model_info_get_status(l->data));
		g_autofree gchar *value = g_strdup_printf("%s%s%s%s", size != NULL ? size : "", size != NULL ? _(" tokens") : "",
		                                          size != NULL && status != NULL ? " \xc2\xb7 " : "", status != NULL ? status : "");

		ai_gui_card_fact(card, ai_model_info_get_id(l->data), *value != '\0' ? value : "\xe2\x80\x94", ai_model_info_get_status(l->data) == AI_MODEL_STATUS_DEPRECATED
		                 ? AI_GUI_TONE_WARN : AI_GUI_TONE_DIM);
	}
	g_list_free_full(models, (GDestroyNotify)ai_model_info_unref);
	return page;
}

static void
act_fix(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *argument = g_strdup_printf("run %s", ai_provider_health_get_fix_command(row->data));

	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "terminal", argument);
}

static gchar *
why_fix(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && ai_provider_health_get_fix_command(row->data) != NULL ? NULL : g_strdup("");
}

static void
act_copy(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_copy(kit, ai_provider_health_get_fix_command(row->data));
}

static void
act_use(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *line = g_strdup_printf("switch-provider %s", row->id);

	if (ai_gui_kit_window(kit) != NULL)
		ai_actions_run(ai_gui_window_get_actions(ai_gui_kit_window(kit)), line);
}

static gchar *
why_use(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_session(kit) == NULL)
		return g_strdup("");
	return row != NULL && ai_provider_health_get_state(row->data) == AI_HEALTH_ERROR ? g_strdup(_("it is not ready")) : NULL;
}

static const AiGuiAct ACTS[] = {
	{ "f", N_("Fix in a terminal"), NULL, AI_GUI_ACT_PRIMARY, act_fix, why_fix },
	{ "u", N_("Use it here"), NULL, AI_GUI_ACT_PRIMARY, act_use, why_use },
	{ "y", N_("Copy the fix"), NULL, 0, act_copy, why_fix },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
providers_create(AiGuiWindow *window, const gchar *argument)
{
	State *self = g_new0(State, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, state_free);

	self->kit = AI_GUI_KIT(panel);
	self->catalog = ai_model_catalog_new();
	ai_gui_kit_set_filter(self->kit, TRUE);
	ai_gui_kit_set_detail(self->kit, on_detail);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	ai_gui_kit_refresh(self->kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_providers = {
	"providers", N_("Providers"), "preferences-system-symbolic", "providers", FALSE,
	providers_create, ai_gui_kit_set_session, ai_gui_kit_key
};
