/*
 * ai-gui-panel-devservers.c - What this conversation left listening
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	AiDevServers *servers;
	AiDevServer  *server;
} Ask;

static void
ask_free(gpointer data)
{
	Ask *ask = data;

	g_object_unref(ask->servers);
	g_clear_object(&ask->server);
	g_free(ask);
}

static Ask *
ask_new(AiDevServers *servers, AiDevServer *server)
{
	Ask *ask = g_new0(Ask, 1);

	ask->servers = g_object_ref(servers);
	ask->server = server != NULL ? g_object_ref(server) : NULL;
	return ask;
}

static gpointer
do_list(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(GError) problem = NULL;
	GPtrArray *all = g_ptr_array_new_with_free_func(g_object_unref);
	GList *list = ai_dev_servers_list(((Ask *)input)->servers, cancellable, &problem), *l;

	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(all, l->data);
	g_list_free(list);
	if (problem == NULL)
		return all;
	g_ptr_array_unref(all);
	g_propagate_error(error, g_steal_pointer(&problem));
	return NULL;
}

static void
on_listed(AiGuiKit *kit, gpointer result, const GError *error)
{
	GPtrArray *all = result;
	GPtrArray *rows;
	g_autofree gchar *caption = NULL;
	guint i;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	if (all->len == 0)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "network-server-symbolic", _("No server is running"),
		                      _("A server the agent, a project script or a terminal starts appears here by itself. One inside a container does not."));
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < all->len; i++)
	{
		AiDevServer *server = g_ptr_array_index(all, i);
		g_autofree gchar *id = g_strdup_printf("%d:%u", ai_dev_server_get_pid(server), ai_dev_server_get_port(server));
		AiGuiRow *row = ai_gui_row_new(id, ai_dev_server_get_url(server), ai_dev_server_get_command(server));

		row->icon = "network-server-symbolic";
		row->tone = AI_GUI_TONE_OK;
		row->meta = g_strdup_printf(_("process %d"), ai_dev_server_get_pid(server));
		ai_gui_row_set_data(row, g_object_ref(server), g_object_unref);
		g_ptr_array_add(rows, row);
	}
	caption = g_strdup_printf(ngettext_gui("%u server", "%u servers", all->len), all->len);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
}

static void
on_refresh(AiGuiKit *kit)
{
	if (!ai_gui_kit_need_session(kit) || ai_gui_kit_dev_servers(kit) == NULL)
		return;
	ai_gui_kit_show_loading(kit, _("Looking for servers\xe2\x80\xa6"));
	ai_gui_kit_load(kit, do_list, ask_new(ai_gui_kit_dev_servers(kit), NULL), ask_free, on_listed, (GDestroyNotify)g_ptr_array_unref);
}

static void
act_open(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_open_uri(kit, ai_dev_server_get_url(row->data));
}

static void
act_copy(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_copy(kit, ai_dev_server_get_url(row->data));
}

static gpointer
do_stop(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;

	return GINT_TO_POINTER(ai_dev_servers_stop(ask->servers, ask->server, cancellable, error));
}

static void
on_stopped(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("Stopped"));
	ai_gui_kit_refresh(kit);
}

static void
on_stop(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Ask *ask = data;
	g_autofree gchar *doing = g_strdup_printf(_("Stopping process %d"), ai_dev_server_get_pid(ask->server));

	ai_gui_kit_act(kit, doing, do_stop, ask_new(ask->servers, ask->server), ask_free, on_stopped, NULL);
}

static void
act_stop(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *title = g_strdup_printf(_("Stop the server on port %u?"), ai_dev_server_get_port(row->data));
	g_autofree gchar *text = g_strdup_printf(_("Process %d\n%s\n\nIt is asked to end, and ended after five seconds."), ai_dev_server_get_pid(row->data),
	                                         ai_dev_server_get_command(row->data));

	ai_gui_kit_confirm(kit, title, text, _("Stop it"), TRUE, on_stop, ask_new(ai_gui_kit_dev_servers(kit), row->data), ask_free);
}

static const AiGuiAct ACTS[] = {
	{ "RET", N_("Open in the browser"), NULL, AI_GUI_ACT_PRIMARY, act_open, NULL },
	{ "x", N_("Stop"), NULL, AI_GUI_ACT_PRIMARY | AI_GUI_ACT_DANGER, act_stop, NULL },
	{ "y", N_("Copy the address"), NULL, 0, act_copy, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
devservers_create(AiGuiWindow *window, const gchar *argument)
{
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, NULL, NULL);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_interval(kit, 5);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_devservers = {
	"devservers", N_("Dev servers"), "network-server-symbolic", "dev-servers", FALSE,
	devservers_create, ai_gui_kit_set_session, ai_gui_kit_key
};
