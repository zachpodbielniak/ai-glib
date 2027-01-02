/*
 * ai-gui-panel-mcp.c - MCP servers: which run, which may
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A server of the project names a program that runs as the person.  The
 * answer is to the exact definition, and that is what is shown, whole.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	AiGuiKit   *kit;
	AiMcpTools *tools;
} State;

static void
unwatch(State *self)
{
	if (self->tools != NULL)
		g_signal_handlers_disconnect_by_data(self->tools, self);
	g_clear_object(&self->tools);
}

static void
state_free(gpointer data)
{
	unwatch(data);
	g_free(data);
}

static AiMcpTools *
tools_of(AiGuiKit *kit)
{
	AiGuiSession *session = ai_gui_kit_session(kit);
	gpointer found = session != NULL ? ai_gui_panels_get_mcp(session) : NULL;

	return AI_IS_MCP_TOOLS(found) ? found : NULL;
}

static void
state_look(AiMcpServerState state, AiGuiTone *tone)
{
	switch (state)
	{
		case AI_MCP_SERVER_READY: *tone = AI_GUI_TONE_OK; break;
		case AI_MCP_SERVER_STARTING: *tone = AI_GUI_TONE_WORK; break;
		case AI_MCP_SERVER_FAILED: *tone = AI_GUI_TONE_BAD; break;
		case AI_MCP_SERVER_NEEDS_APPROVAL: *tone = AI_GUI_TONE_WARN; break;
		case AI_MCP_SERVER_STOPPED:
		case AI_MCP_SERVER_DISABLED:
		case AI_MCP_SERVER_DENIED:
		case AI_MCP_SERVER_SKIPPED:
		default: *tone = AI_GUI_TONE_DIM; break;
	}
}

static void on_servers(AiMcpTools *tools, gpointer user_data);

static void
on_refresh(AiGuiKit *kit)
{
	State *self = ai_gui_kit_state(kit);
	AiMcpTools *tools = tools_of(kit);
	GList *servers, *l;
	GPtrArray *rows;
	guint ready = 0, pending = 0, pass;
	g_autofree gchar *caption = NULL;

	if (!ai_gui_kit_need_session(kit))
		return;
	if (tools != self->tools)
	{
		unwatch(self);
		self->tools = tools != NULL ? g_object_ref(tools) : NULL;
		if (tools != NULL)
		{
			g_signal_connect(tools, "servers-changed", G_CALLBACK(on_servers), self);
			g_signal_connect(tools, "tools-changed", G_CALLBACK(on_servers), self);
		}
	}
	if (tools == NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "network-server-symbolic", _("Not for this provider"),
		                      AI_IS_CLI_CLIENT(ai_gui_session_get_provider(ai_gui_kit_session(kit)))
		                      ? _("This program starts the MCP servers of its own configuration by itself.")
		                      : _("Local tools are off for this conversation, and MCP servers are local tools."));
		return;
	}
	servers = ai_mcp_tools_list_servers(tools);
	if (servers == NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "network-server-symbolic", _("No MCP servers"),
		                      _("They are read from ai-glib/mcp.json in your configuration directory and from the project's .mcp.json. r reads them again."));
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	/* Those that wait for an answer come first. */
	for (pass = 0; pass < 2; pass++)
		for (l = servers; l != NULL; l = l->next)
		{
			AiMcpServer *server = l->data;
			AiMcpServerState state = ai_mcp_server_get_state(server);
			gboolean waits = state == AI_MCP_SERVER_NEEDS_APPROVAL;
			const gchar *error = ai_mcp_server_get_error(server);
			AiGuiTone tone;
			AiGuiRow *row;

			if (waits != (pass == 0))
				continue;
			ready += state == AI_MCP_SERVER_READY;
			pending += waits;
			state_look(state, &tone);
			row = ai_gui_row_new(ai_mcp_server_get_name(server), ai_mcp_server_get_name(server), error != NULL ? error : ai_mcp_server_get_summary(server));
			row->icon = "network-server-symbolic";
			row->tone = tone;
			if (ai_mcp_server_get_n_tools(server) > 0)
				row->meta = g_strdup_printf(ngettext_gui("%u tool", "%u tools", ai_mcp_server_get_n_tools(server)), ai_mcp_server_get_n_tools(server));
			ai_gui_row_set_badge(row, waits ? _("may it run?") : ai_mcp_server_state_to_string(state), tone);
			ai_gui_row_set_data(row, ai_mcp_server_ref(server), (GDestroyNotify)ai_mcp_server_unref);
			g_ptr_array_add(rows, row);
		}
	g_list_free_full(servers, (GDestroyNotify)ai_mcp_server_unref);
	caption = pending > 0 ? g_strdup_printf(ngettext_gui("%u waits for your answer", "%u wait for your answer", pending), pending)
		: g_strdup_printf(_("%u of %u ready"), ready, rows->len);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	ai_gui_kit_update_detail(kit);
}

static void
on_servers(AiMcpTools *tools, gpointer user_data)
{
	ai_gui_kit_refresh(((State *)user_data)->kit);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	AiMcpServer *server = row->data;
	AiMcpTools *tools = tools_of(kit);
	AiGuiSession *session = ai_gui_kit_session(kit);
	AiToolExecutor *executor = session != NULL ? ai_conversation_get_executor(ai_gui_session_get_conversation(session)) : NULL;
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL);
	AiGuiTone tone;
	GList *l;
	gboolean first = TRUE;

	state_look(ai_mcp_server_get_state(server), &tone);
	gtk_widget_add_css_class(ai_gui_card_text(card, ai_mcp_server_get_name(server), FALSE, FALSE), "heading");
	ai_gui_card_fact(card, _("State"), ai_mcp_server_state_to_string(ai_mcp_server_get_state(server)), tone);
	ai_gui_card_fact(card, _("Version"), ai_mcp_server_get_version(server), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("From"), ai_mcp_server_get_source(server), AI_GUI_TONE_DIM);
	ai_gui_card_fact(card, _("Whose"), ai_mcp_server_get_trusted(server) ? _("yours") : _("the project's"), ai_mcp_server_get_trusted(server)
	                 ? AI_GUI_TONE_NONE : AI_GUI_TONE_WARN);
	if (ai_mcp_server_get_error(server) != NULL)
		ai_gui_card_text(ai_gui_card_new(page, _("What went wrong")), ai_mcp_server_get_error(server), FALSE, FALSE);
	ai_gui_card_text(ai_gui_card_new(page, _("Its definition")), ai_mcp_server_get_definition(server), TRUE, FALSE);
	for (l = executor != NULL && tools != NULL ? ai_tool_executor_get_tools(executor) : NULL; l != NULL; l = l->next)
	{
		g_autofree gchar *of = NULL;
		g_autofree gchar *name = NULL;
		const gchar *description = ai_tool_get_description(l->data);

		if (!ai_mcp_tools_lookup_tool(tools, ai_tool_get_name(l->data), &of, &name, NULL) || g_strcmp0(of, ai_mcp_server_get_name(server)) != 0)
			continue;
		if (first)
			card = ai_gui_card_new(page, _("Tools, as the server describes them"));
		first = FALSE;
		ai_gui_card_text(card, name, TRUE, FALSE);
		if (description != NULL && *description != '\0')
			ai_gui_card_text(card, description, FALSE, TRUE);
	}
	if (ai_mcp_server_get_n_skipped_tools(server) > 0)
	{
		g_autofree gchar *count = g_strdup_printf("%u", ai_mcp_server_get_n_skipped_tools(server));

		ai_gui_card_fact(ai_gui_card_new(page, NULL), _("Tools that were not usable"), count, AI_GUI_TONE_WARN);
	}
	return page;
}

/* ---- answers ------------------------------------------------------------------------------------- */

static void
on_answer(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	AiMcpTools *tools = tools_of(kit);
	g_autoptr(GError) error = NULL;
	gboolean done;

	if (tools == NULL)
		return;
	/* The object that was shown: if the file changed since, it refuses. */
	done = strcmp(verb, _("Never run it")) == 0 ? ai_mcp_tools_deny(tools, data, &error) : ai_mcp_tools_approve(tools, data, &error);
	if (!done)
		ai_gui_kit_show_error(kit, error->message);
	ai_gui_kit_refresh(kit);
}

static void
act_answer(AiGuiKit *kit, AiGuiRow *row)
{
	AiMcpServer *server = row->data;
	g_autofree gchar *title = g_strdup_printf(_("May this project run the server \xe2\x80\x9c%s\xe2\x80\x9d?"), ai_mcp_server_get_name(server));
	g_autofree gchar *text = g_strdup_printf(_("%s\n\n%s\n\nFrom %s\n\nIt runs as you. The answer is for this definition only and is asked again when it changes; "
	                                           "what the program does is not covered by it."),
	                                         ai_mcp_server_get_summary(server), ai_mcp_server_get_definition(server), ai_mcp_server_get_source(server));

	ai_gui_kit_confirm_either(kit, title, text, _("Let it run"), _("Never run it"), FALSE, on_answer, ai_mcp_server_ref(server),
	                          (GDestroyNotify)ai_mcp_server_unref);
}

static gchar *
why_answer(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && !ai_mcp_server_get_trusted(row->data) && (ai_mcp_server_get_state(row->data) == AI_MCP_SERVER_NEEDS_APPROVAL ||
		ai_mcp_server_get_state(row->data) == AI_MCP_SERVER_DENIED) ? NULL : g_strdup("");
}

static void
act_restart(AiGuiKit *kit, AiGuiRow *row)
{
	if (!ai_mcp_tools_restart_server(tools_of(kit), row->id))
		ai_gui_kit_say(kit, _("%s cannot be started now"), row->id);
	ai_gui_kit_refresh(kit);
}

static gchar *
why_restart(AiGuiKit *kit, AiGuiRow *row)
{
	AiMcpServerState state = row != NULL ? ai_mcp_server_get_state(row->data) : AI_MCP_SERVER_DISABLED;

	return state == AI_MCP_SERVER_READY || state == AI_MCP_SERVER_FAILED || state == AI_MCP_SERVER_STOPPED ? NULL : g_strdup("");
}

static void
act_enable(AiGuiKit *kit, AiGuiRow *row)
{
	gboolean off = ai_mcp_server_get_state(row->data) == AI_MCP_SERVER_DISABLED;

	ai_mcp_tools_set_server_enabled(tools_of(kit), row->id, off);
	ai_gui_kit_say(kit, off ? _("%s is on again") : _("%s is off until you turn it on"), row->id);
	ai_gui_kit_refresh(kit);
}

static void
on_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	g_autoptr(GError) error = NULL;
	gboolean loaded = ai_mcp_tools_load_finish(AI_MCP_TOOLS(source), result, &error);

	g_weak_ref_clear(ref);
	g_free(ref);
	if (kit == NULL || ai_gui_kit_state(kit) == NULL || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (!loaded)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_refresh(kit);
}

static void
act_reload(AiGuiKit *kit, AiGuiRow *row)
{
	AiMcpTools *tools = tools_of(kit);
	GWeakRef *ref;

	if (tools == NULL)
		return;
	ref = g_new0(GWeakRef, 1);
	g_weak_ref_init(ref, kit);
	ai_mcp_tools_load_async(tools, ai_gui_kit_get_cancellable(kit), on_loaded, ref);
}

static gchar *
why_on(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && ai_mcp_server_get_state(row->data) == AI_MCP_SERVER_DISABLED ? NULL : g_strdup("");
}

static gchar *
why_off(AiGuiKit *kit, AiGuiRow *row)
{
	AiMcpServerState state = row != NULL ? ai_mcp_server_get_state(row->data) : AI_MCP_SERVER_DISABLED;

	return state == AI_MCP_SERVER_DISABLED || state == AI_MCP_SERVER_NEEDS_APPROVAL || state == AI_MCP_SERVER_DENIED ? g_strdup("") : NULL;
}

static const AiGuiAct ACTS[] = {
	{ "a", N_("Answer"), NULL, AI_GUI_ACT_PRIMARY, act_answer, why_answer },
	{ "R", N_("Start again"), NULL, AI_GUI_ACT_PRIMARY, act_restart, why_restart },
	{ "SPC", N_("Turn on"), NULL, AI_GUI_ACT_PRIMARY, act_enable, why_on },
	{ "SPC", N_("Turn off"), NULL, AI_GUI_ACT_PRIMARY, act_enable, why_off },
	{ "r", N_("Read the files again"), NULL, AI_GUI_ACT_PANEL, act_reload, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
mcp_create(AiGuiWindow *window, const gchar *argument)
{
	State *self = g_new0(State, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, state_free);

	self->kit = AI_GUI_KIT(panel);
	ai_gui_kit_set_detail(self->kit, on_detail);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	ai_gui_kit_refresh(self->kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_mcp = {
	"mcp", N_("MCP servers"), "network-server-symbolic", "mcp-servers", FALSE,
	mcp_create, ai_gui_kit_set_session, ai_gui_kit_key
};
