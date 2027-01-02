/*
 * ai-tui-page-servers.c - MCP servers: state, tools, and allowing one
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A project's server runs a program somebody else wrote down.  Its exact
 * definition is drawn in full before it can be allowed, and what is allowed
 * is that definition: when it changes between the page and the yes, the
 * library refuses.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_SERVER = 1, ROW_TOOL };

typedef struct
{
	AiTuiBase  base;
} ServersPage;

static AiMcpTools *
tools_of(gpointer page)
{
	gpointer tools = ai_tui_shared(page, "mcp-tools");

	return tools != NULL && AI_IS_MCP_TOOLS(tools) ? tools : NULL;
}

static AiStyleTag
state_tag(AiMcpServerState state)
{
	switch (state)
	{
		case AI_MCP_SERVER_READY:          return AI_STYLE_TOOL_OK;
		case AI_MCP_SERVER_STARTING:       return AI_STYLE_TOOL_PENDING;
		case AI_MCP_SERVER_FAILED:         return AI_STYLE_TOOL_FAILED;
		case AI_MCP_SERVER_NEEDS_APPROVAL: return AI_STYLE_ERROR;
		default:                           return AI_STYLE_DIM;
	}
}

/* ---- building -------------------------------------------------------------------- */

static void
build_tools(ServersPage *self, AiMcpTools *tools, AiMcpServer *server, const gchar *key)
{
	AiToolExecutor *executor = ai_conversation_get_executor(self->base.host->get_conversation(self->base.host->data));
	GList *l;
	guint n = 0;

	for (l = executor != NULL ? ai_tool_executor_get_tools(executor) : NULL; l != NULL; l = l->next)
	{
		AiTool *tool = l->data;
		g_autofree gchar *owner = NULL;
		g_autofree gchar *name = NULL;
		g_autofree gchar *row = NULL;
		AiMcpHints hints = AI_MCP_HINT_NONE;

		if (!ai_mcp_tools_lookup_tool(tools, ai_tool_get_name(tool), &owner, &name, &hints)
		    || g_strcmp0(owner, ai_mcp_server_get_name(server)) != 0)
			continue;
		if (n++ == 0)
			ai_tui_table(self);
		row = g_strdup_printf("%s tool %s", key, name);
		ai_tui_row(self, row, ROW_TOOL, NULL, NULL, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_NAME, name);
		/* what the server says about itself: shown as its claim */
		ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_DIM, (hints & AI_MCP_HINT_READ_ONLY) != 0 ? "says it only reads" :
		            (hints & AI_MCP_HINT_DESTRUCTIVE) != 0 ? "says it destroys" : "");
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_1, AI_STYLE_DEFAULT, ai_tool_get_description(tool));
	}
	if (n == 0 && ai_mcp_server_get_n_tools(server) > 0)
		ai_tui_note(self, AI_STYLE_DIM, "Its tools are found with tool_search and loaded when they are needed.");
}

static void
build_server(ServersPage *self, AiMcpTools *tools, AiMcpServer *server)
{
	const gchar *name = ai_mcp_server_get_name(server);
	g_autofree gchar *key = g_strconcat("server ", name, NULL);
	AiMcpServerState state = ai_mcp_server_get_state(server);
	gboolean asks = state == AI_MCP_SERVER_NEEDS_APPROVAL;
	gboolean open;

	/* one that asks is open from the start: what it runs is the question */
	if (asks && !g_hash_table_contains(self->base.folds, key))
		g_hash_table_insert(self->base.folds, g_strdup(key), GINT_TO_POINTER(TRUE));
	open = ai_tui_row(self, key, ROW_SERVER, ai_mcp_server_ref(server), (GDestroyNotify)ai_mcp_server_unref, TRUE);
	ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_STRONG, name);
	ai_tui_cell(self, AI_TUI_CELL_LEFT, state_tag(state), asks ? "needs you" : ai_mcp_server_state_to_string(state));
	if (ai_mcp_server_get_n_tools(server) > 0)
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT, AI_STYLE_DEFAULT, "%u tools", ai_mcp_server_get_n_tools(server));
	else
		ai_tui_cell(self, AI_TUI_CELL_RIGHT, AI_STYLE_DIM, "");
	ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_DIM, ai_mcp_server_get_trusted(server) ? "yours" : "the project's");
	ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, ai_mcp_server_get_summary(server));
	if (!open)
		return;
	{
		guint table = self->base.table;

		ai_tui_details(self);
		ai_tui_field(self, "Error", AI_STYLE_ERROR, ai_mcp_server_get_error(server));
		ai_tui_field(self, "From", AI_STYLE_TOOL_TARGET, ai_mcp_server_get_source(server));
		ai_tui_field(self, "Runs", AI_STYLE_CODE, ai_mcp_server_get_summary(server));
		ai_tui_field(self, "Version", AI_STYLE_DEFAULT, ai_mcp_server_get_version(server));
		ai_tui_note(self, AI_STYLE_SUBHEADING, "Definition");
		ai_tui_text(self, AI_STYLE_CODE, ai_mcp_server_get_definition(server), 0);
		if (asks)
			ai_tui_note(self, AI_STYLE_STATUS, "The project brought this. y allows exactly what stands above, N refuses it. Nothing of it runs until then.");
		if (ai_mcp_server_get_n_skipped_tools(server) > 0)
			ai_tui_note(self, AI_STYLE_STATUS, "%u of its tools were left out.", ai_mcp_server_get_n_skipped_tools(server));
		build_tools(self, tools, server, key);
		ai_tui_details_end(self);
		self->base.table = table;
	}
}

static void
servers_build(gpointer page)
{
	ServersPage *self = page;
	AiMcpTools *tools = tools_of(self);
	AiConversation *conversation = self->base.host->get_conversation(self->base.host->data);
	GList *servers, *l;

	if (tools == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, AI_IS_CLI_CLIENT(ai_conversation_get_provider(conversation))
		            ? "The program behind this conversation runs its own MCP servers; its own settings list them."
		            : "This conversation uses no MCP servers: they come with local tools.");
		return;
	}
	ai_tui_connect(self, tools, "servers-changed", NULL);
	ai_tui_connect(self, tools, "tools-changed", NULL);
	servers = ai_mcp_tools_list_servers(tools);
	if (servers == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "No MCP servers.");
		ai_tui_note(self, AI_STYLE_DIM, "They are read from ai-glib/mcp.json in your configuration directory and from the project's .mcp.json.");
	}
	if (ai_mcp_tools_get_searching(tools))
		ai_tui_note(self, AI_STYLE_DIM, "There are many tools, so the model searches for the ones it needs.");
	for (l = servers; l != NULL; l = l->next)
		build_server(self, tools, l->data);
	g_list_free_full(servers, (GDestroyNotify)ai_mcp_server_unref);
}

/* ---- acting --------------------------------------------------------------------------- */

static AiMcpServer *
current(gpointer page)
{
	return ai_tui_current_item(page, ROW_SERVER, "a server");
}

/* The server with that name as it is now, if it is still what was shown. */
static AiMcpServer *
find_shown(AiMcpTools *tools, const gchar *name, const gchar *fingerprint)
{
	GList *servers = ai_mcp_tools_list_servers(tools);
	AiMcpServer *found = NULL;
	GList *l;

	for (l = servers; l != NULL && found == NULL; l = l->next)
		if (g_strcmp0(ai_mcp_server_get_name(l->data), name) == 0 && g_strcmp0(ai_mcp_server_get_fingerprint(l->data), fingerprint) == 0)
			found = ai_mcp_server_ref(l->data);
	g_list_free_full(servers, (GDestroyNotify)ai_mcp_server_unref);
	return found;
}

static void
on_decided(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiMcpTools *tools = tools_of(page);
	g_autoptr(GError) error = NULL;
	AiMcpServer *server = tools != NULL ? find_shown(tools, job->text, job->text2) : NULL;
	gboolean ok;

	(void)value;
	if (server == NULL)
	{
		ai_tui_set_error(page, "Its definition has changed since it was shown. Read it again.");
		return;
	}
	ok = job->flag ? ai_mcp_tools_approve(tools, server, &error) : ai_mcp_tools_deny(tools, server, &error);
	ai_mcp_server_unref(server);
	if (!ok)
		ai_tui_set_error(page, error->message);
	else
		ai_tui_say(page, job->flag ? "Allowed in this project, until its definition changes" : "Refused");
	ai_tui_changed(page);
}

static void
decide(gpointer page, gboolean allow)
{
	AiMcpServer *server = current(page);
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;
	AiTuiJob job = { 0 };

	if (server == NULL)
		return;
	if (ai_mcp_server_get_trusted(server))
	{
		ai_tui_say(page, "This one is from your own configuration and needs no permission");
		return;
	}
	if (allow && !ai_tui_get_open(page, ai_tui_current(page)->key, FALSE))
	{
		g_autofree gchar *key = g_strdup(ai_tui_current(page)->key);

		ai_tui_set_open(page, key, TRUE);
		ai_tui_say(page, "Read what it runs first, then y again");
		return;
	}
	job.text = ai_mcp_server_get_name(server);
	job.text2 = ai_mcp_server_get_fingerprint(server);
	job.flag = allow;
	question = allow
		? g_strdup_printf("Let %s run in this project?\n%s", job.text, ai_mcp_server_get_summary(server))
		: g_strdup_printf("Refuse %s in this project?\nIt is not asked about again until its definition changes.", job.text);
	yes = g_strdup_printf(allow ? "Yes, run %s" : "Yes, refuse %s", job.text);
	ai_tui_confirm(page, question, yes, &job, on_decided);
}

static void do_allow(gpointer page) { decide(page, TRUE); }
static void do_refuse(gpointer page) { decide(page, FALSE); }

static void
do_restart(gpointer page)
{
	AiMcpServer *server = current(page);

	if (server == NULL)
		return;
	if (ai_mcp_tools_restart_server(tools_of(page), ai_mcp_server_get_name(server)))
		ai_tui_say(page, "Restarting %s", ai_mcp_server_get_name(server));
	else
		ai_tui_say(page, "%s is not allowed to run", ai_mcp_server_get_name(server));
}

static void
do_enable(gpointer page)
{
	AiMcpServer *server = current(page);
	gboolean on;

	if (server == NULL)
		return;
	on = ai_mcp_server_get_state(server) == AI_MCP_SERVER_DISABLED;
	ai_mcp_tools_set_server_enabled(tools_of(page), ai_mcp_server_get_name(server), on);
	ai_tui_say(page, "%s is %s in this session", ai_mcp_server_get_name(server), on ? "on" : "off");
	ai_tui_changed(page);
}

static void
on_reloaded(GObject *source, GAsyncResult *result, gpointer data)
{
	AiTuiBase *b = data;
	g_autoptr(GError) error = NULL;
	gboolean ok = ai_mcp_tools_load_finish(AI_MCP_TOOLS(source), result, &error);

	if (!b->dead)
	{
		if (!ok && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			ai_tui_set_error(b, error->message);
		ai_tui_changed(b);
	}
	ai_tui_unref(b);
}

static void
do_reload(gpointer page)
{
	AiTuiBase *b = page;

	if (tools_of(page) == NULL)
		return;
	ai_tui_set_error(page, NULL);
	ai_mcp_tools_load_async(tools_of(page), b->cancellable, on_reloaded, ai_tui_ref(page));
}

static const AiTuiCommand COMMANDS[] = {
	{ "y", "allow a project's server to run, as it is defined", do_allow },
	{ "N", "refuse it", do_refuse },
	{ "R", "restart it", do_restart },
	{ "s", "switch it off in this session, or on again", do_enable },
	{ "g", "read the files again", do_reload },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ServersPage), COMMANDS, NULL, NULL, servers_build, NULL, NULL, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_servers, "servers", "MCP servers", "mcp-servers", KIND,
                   "TAB definition and tools  y allow  N refuse  R restart  s on or off  ? keys")
