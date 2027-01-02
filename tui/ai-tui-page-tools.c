/*
 * ai-tui-page-tools.c - What the model may call
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_TOOL = 1 };

typedef struct
{
	AiTuiBase  base;
} ToolsPage;

static gint
by_name(gconstpointer a, gconstpointer b)
{
	return strcmp(ai_tool_get_name((AiTool *)a), ai_tool_get_name((AiTool *)b));
}

static void
build_tool(ToolsPage *self, AiTool *tool)
{
	g_autofree gchar *key = g_strconcat("tool ", ai_tool_get_name(tool), NULL);
	g_autoptr(JsonNode) schema = NULL;
	g_autofree gchar *text = NULL;
	guint table = self->base.table;
	gboolean open = ai_tui_row(self, key, ROW_TOOL, g_object_ref(tool), g_object_unref, TRUE);

	ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_NAME, ai_tool_get_name(tool));
	ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, open ? "" : ai_tool_get_description(tool));
	if (!open)
		return;
	schema = ai_tool_get_parameters_json(tool);
	text = schema != NULL ? json_to_string(schema, TRUE) : NULL;
	ai_tui_details(self);
	ai_tui_text(self, AI_STYLE_DEFAULT, ai_tool_get_description(tool), 0);
	ai_tui_note(self, AI_STYLE_SUBHEADING, "Takes");
	ai_tui_text(self, AI_STYLE_CODE, text, 0);
	ai_tui_details_end(self);
	self->base.table = table;
}

static void
tools_build(gpointer page)
{
	static const gchar *const titles[] = { "Built in", "From MCP servers", "From this program" };
	ToolsPage *self = page;
	AiConversation *conversation = self->base.host->get_conversation(self->base.host->data);
	AiToolExecutor *executor = ai_conversation_get_executor(conversation);
	AiMcpTools *mcp = ai_tui_shared(self, "mcp-tools");
	g_autoptr(GList) tools = NULL;
	GList *l;
	gint pass;

	if (executor == NULL || !ai_conversation_get_local_tools(conversation))
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, AI_IS_CLI_CLIENT(ai_conversation_get_provider(conversation))
		            ? "The program behind this conversation has tools of its own and runs them itself."
		            : "No tools: this conversation only talks. Start with local tools to let it read, write and run.");
		return;
	}
	tools = g_list_sort(g_list_copy(ai_tool_executor_get_tools(executor)), by_name);
	for (pass = 0; pass < (gint)G_N_ELEMENTS(titles); pass++)
	{
		guint n = 0;

		for (l = tools; l != NULL; l = l->next)
		{
			g_autofree gchar *server = NULL;
			gboolean from_mcp = mcp != NULL && ai_mcp_tools_lookup_tool(mcp, ai_tool_get_name(l->data), &server, NULL, NULL);
			gint kind = from_mcp ? 1 : ai_tool_executor_is_builtin(executor, ai_tool_get_name(l->data)) ? 0 : 2;

			if (kind != pass)
				continue;
			if (n++ == 0)
				ai_tui_section(self, titles[pass], TRUE, "%s", titles[pass]);
			build_tool(self, l->data);
		}
		if (n > 0)
			ai_tui_section_end(self);
	}
	if (tools == NULL)
		ai_tui_note(self, AI_STYLE_DEFAULT, "No tools.");
}

static void
do_mode(gpointer page)
{
	AiTuiBase *b = page;
	AiActions *actions = b->host->get_actions(b->host->data);

	if (!ai_actions_has(actions, "permission-mode") || !ai_actions_run(actions, "permission-mode"))
		ai_tui_say(page, "The access mode cannot be changed from here");
}

static const AiTuiCommand COMMANDS[] = {
	{ "m", "what they may do without asking", do_mode },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ToolsPage), COMMANDS, NULL, NULL, tools_build, NULL, NULL, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_tools, "tools", "Tools", "tools", KIND,
                   "TAB what it takes  / filter  m access mode  ? keys")
