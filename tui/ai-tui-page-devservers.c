/*
 * ai-tui-page-devservers.c - What this session serves on this machine
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_SERVER = 1 };

typedef struct
{
	AiTuiBase     base;
	AiDevServers *servers;
	GPtrArray    *found;
} DevServersPage;

static gpointer
load_servers(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_dev_servers_list(job->object, cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static void
on_servers(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	DevServersPage *self = page;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->found, g_ptr_array_unref);
	self->found = g_steal_pointer(result);
}

static void
devservers_load(gpointer page)
{
	DevServersPage *self = page;
	AiTuiJob job = { 0 };

	if (self->servers == NULL)
		return;
	job.object = self->servers;
	ai_tui_load(self, "the servers", &job, load_servers, (GDestroyNotify)g_ptr_array_unref, on_servers);
}

static void
devservers_start(gpointer page, const gchar *argument)
{
	DevServersPage *self = page;
	AiDevServers *shared = ai_tui_shared(self, "dev-servers");

	(void)argument;
	if (shared != NULL)
		self->servers = g_object_ref(shared);
	else if (ai_tui_session(self) != NULL)
		self->servers = ai_dev_servers_new(ai_tui_session(self));
}

static void
devservers_clear(gpointer page)
{
	DevServersPage *self = page;

	g_clear_object(&self->servers);
	g_clear_pointer(&self->found, g_ptr_array_unref);
}

static void
devservers_build(gpointer page)
{
	DevServersPage *self = page;
	guint i;

	if (self->servers == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "This conversation has no session yet.");
		return;
	}
	if (self->found == NULL)
		return;
	if (self->found->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "Nothing this session started is listening.");
		ai_tui_note(self, AI_STYLE_DIM, "A server the agent or a project script starts appears here by itself. One inside a container does not.");
		return;
	}
	for (i = 0; i < self->found->len; i++)
	{
		AiDevServer *server = g_ptr_array_index(self->found, i);
		g_autofree gchar *key = g_strdup_printf("port %u %d", ai_dev_server_get_port(server), ai_dev_server_get_pid(server));

		ai_tui_row(self, key, ROW_SERVER, g_object_ref(server), g_object_unref, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_LINK, ai_dev_server_get_url(server));
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, "pid %d", ai_dev_server_get_pid(server));
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_CODE, ai_dev_server_get_command(server));
	}
}

static gpointer
stop_server(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return GINT_TO_POINTER(ai_dev_servers_stop(job->object, job->other, cancellable, error));
}

static void
reload(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	(void)error;
	devservers_load(page);
}

static void
on_stop(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Stopping it", "Stopped", job, stop_server, NULL, reload);
}

static void
do_stop(gpointer page)
{
	AiDevServer *server = ai_tui_current_item(page, ROW_SERVER, "a server");
	g_autofree gchar *question = NULL;
	AiTuiJob job = { 0 };

	if (server == NULL)
		return;
	job.object = ((DevServersPage *)page)->servers;
	job.other = server;
	question = g_strdup_printf("Stop the program on port %u?\n%s (pid %d). It is ended if it does not stop in five seconds.", ai_dev_server_get_port(server),
	                           ai_dev_server_get_command(server), ai_dev_server_get_pid(server));
	ai_tui_confirm(page, question, "Yes, stop it", &job, on_stop);
}

static void
devservers_open(gpointer page, AiTuiRow *row)
{
	ai_tui_open_url(page, ai_dev_server_get_url(row->item));
}

static void
do_compose(gpointer page)
{
	AiTuiBase *b = page;
	AiDevServer *server = ai_tui_current_item(page, ROW_SERVER, "a server");

	if (server != NULL)
		b->host->compose(b->host->data, ai_dev_server_get_url(server));
}

static const AiTuiCommand COMMANDS[] = {
	{ "K", "stop it", do_stop },
	{ "i", "put its address into the composer", do_compose },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(DevServersPage), COMMANDS, devservers_start, devservers_load, devservers_build, devservers_open, devservers_clear, NULL,
	devservers_load, 3
};

AI_TUI_DEFINE_PAGE(ai_tui_page_devservers, "devservers", "Dev servers", "dev-servers", KIND,
                   "RET open in the browser  K stop  i address to the composer  ? keys")
