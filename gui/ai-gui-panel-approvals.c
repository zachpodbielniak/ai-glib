/*
 * ai-gui-panel-approvals.c - What was allowed for good, and taking it back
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
	gboolean here;      /* this project only */
} State;

typedef struct
{
	AiApprovalStore *store;
	gchar           *id;
	gchar           *project;
	gboolean         here;
} Ask;

static void
ask_free(gpointer data)
{
	Ask *ask = data;

	g_object_unref(ask->store);
	g_free(ask->id);
	g_free(ask->project);
	g_free(ask);
}

/* The conversation's own store, so that what is taken back here counts at
 * once; without a conversation the file itself. */
static Ask *
ask_new(AiGuiKit *kit, const gchar *id)
{
	AiGuiSession *session = ai_gui_kit_session(kit);
	AiConversation *conversation = session != NULL ? ai_gui_session_get_conversation(session) : NULL;
	AiApprovalStore *store = conversation != NULL ? ai_conversation_get_approval_store(conversation) : NULL;
	Ask *ask = g_new0(Ask, 1);

	ask->store = store != NULL ? g_object_ref(store) : ai_approval_store_new(NULL);
	ask->id = g_strdup(id);
	ask->project = session != NULL ? g_strdup(ai_gui_session_get_project(session)) : NULL;
	ask->here = ((State *)ai_gui_kit_state(kit))->here;
	return ask;
}

static gpointer
do_list(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(GError) problem = NULL;
	GPtrArray *all = g_ptr_array_new_with_free_func(g_object_unref);
	GList *list = ai_approval_store_list(ask->store, ask->here ? ask->project : NULL, &problem), *l;

	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(all, l->data);
	g_list_free(list);
	if (problem == NULL)
		return all;
	g_ptr_array_unref(all);
	g_propagate_error(error, g_steal_pointer(&problem));
	return NULL;
}

static gint
by_project(gconstpointer a, gconstpointer b)
{
	AiApprovalRule *x = *(AiApprovalRule *const *)a, *y = *(AiApprovalRule *const *)b;
	gint order = g_strcmp0(ai_approval_rule_get_project(x), ai_approval_rule_get_project(y));

	if (order != 0)
		return order;
	return ai_approval_rule_get_created_at(x) > ai_approval_rule_get_created_at(y) ? -1 : 1;
}

static void
on_listed(AiGuiKit *kit, gpointer result, const GError *error)
{
	static const gchar *const icons[] = { "utilities-terminal-symbolic", "document-edit-symbolic", "application-x-addon-symbolic" };
	GPtrArray *all = result, *rows;
	const gchar *project = NULL;
	g_autofree gchar *caption = NULL;
	guint i;

	if (error != NULL)
	{
		g_autofree gchar *text = g_strdup_printf(_("%s\n\nNothing in it is used until it can be read, so you are asked about everything. C forgets all of it."), error->message);

		ai_gui_kit_show_error(kit, text);
		return;
	}
	if (all->len == 0)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "security-high-symbolic", _("Nothing is allowed for good"),
		                      _("When you answer \xe2\x80\x9c" "always\xe2\x80\x9d, the exact command or file is listed here, and can be taken back."));
		return;
	}
	g_ptr_array_sort(all, by_project);
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < all->len; i++)
	{
		AiApprovalRule *rule = g_ptr_array_index(all, i);
		g_autofree gchar *description = ai_approval_rule_dup_description(rule);
		g_autofree gchar *when = ai_gui_format_relative_time(ai_approval_rule_get_created_at(rule));
		g_autofree gchar *about = g_strdup_printf("%s \xc2\xb7 %s", ai_approval_rule_get_provider(rule) != NULL ? ai_approval_rule_get_provider(rule) : "?", description);
		AiGuiRow *row;

		if (i == 0 || g_strcmp0(project, ai_approval_rule_get_project(rule)) != 0)
		{
			project = ai_approval_rule_get_project(rule);
			if (project != NULL)
			{
				g_autofree gchar *label = ai_project_label_for_path(project);

				g_ptr_array_add(rows, ai_gui_row_new_heading(label));
			}
		}
		row = ai_gui_row_new(ai_approval_rule_get_id(rule), ai_approval_rule_get_value(rule) != NULL ? ai_approval_rule_get_value(rule) : description, about);
		row->mono = ai_approval_rule_get_kind(rule) != AI_APPROVAL_RULE_TOOL;
		row->icon = icons[MIN((guint)ai_approval_rule_get_kind(rule), G_N_ELEMENTS(icons) - 1)];
		row->meta = g_steal_pointer(&when);
		ai_gui_row_set_data(row, g_object_ref(rule), g_object_unref);
		g_ptr_array_add(rows, row);
	}
	caption = g_strdup_printf(ngettext_gui("%u rule", "%u rules", all->len), all->len);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
}

static void
on_refresh(AiGuiKit *kit)
{
	ai_gui_kit_show_loading(kit, _("Reading the rules\xe2\x80\xa6"));
	ai_gui_kit_load(kit, do_list, ask_new(kit, NULL), ask_free, on_listed, (GDestroyNotify)g_ptr_array_unref);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	AiApprovalRule *rule = row->data;
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *description = ai_approval_rule_dup_description(rule);

	ai_gui_card_text(card, description, FALSE, FALSE);
	if (ai_approval_rule_get_value(rule) != NULL)
		ai_gui_card_text(card, ai_approval_rule_get_value(rule), TRUE, FALSE);
	ai_gui_card_fact(card, _("Tool"), ai_approval_rule_get_tool(rule), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Provider"), ai_approval_rule_get_provider(rule), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Project"), ai_approval_rule_get_project(rule), AI_GUI_TONE_DIM);
	ai_gui_card_fact(card, _("Only in"), ai_approval_rule_get_cwd(rule), AI_GUI_TONE_DIM);
	ai_gui_card_fact(card, _("Allowed"), row->meta, AI_GUI_TONE_NONE);
	ai_gui_card_text(ai_gui_card_new(page, NULL), _("It covers exactly this and nothing like it. Anything else is asked about."), FALSE, TRUE);
	return page;
}

static gpointer
do_revoke(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;

	return GINT_TO_POINTER(ask->id != NULL ? ai_approval_store_revoke(ask->store, ask->id, error)
	                       : ai_approval_store_clear(ask->store, ask->here ? ask->project : NULL, error));
}

static void
on_revoked(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("From now on you are asked again"));
	ai_gui_kit_refresh(kit);
}

static void
act_revoke(AiGuiKit *kit, AiGuiRow *row)
{
	/* Being asked once more costs nothing, so this does not ask. */
	ai_gui_kit_act(kit, _("Taking it back"), do_revoke, ask_new(kit, row->id), ask_free, on_revoked, NULL);
}

static void
on_clear(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	ai_gui_kit_act(kit, _("Forgetting the rules"), do_revoke, ask_new(kit, NULL), ask_free, on_revoked, NULL);
}

static void
act_clear(AiGuiKit *kit, AiGuiRow *row)
{
	gboolean here = ((State *)ai_gui_kit_state(kit))->here && ai_gui_kit_session(kit) != NULL;

	ai_gui_kit_confirm(kit, here ? _("Forget every rule of this project?") : _("Forget every rule of every project?"),
	                   _("Everything that was allowed for good is asked about again."), _("Forget them"), TRUE, on_clear, NULL, NULL);
}

static void
act_scope(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);

	self->here = !self->here;
	ai_gui_kit_say(kit, "%s", self->here ? _("Rules of this project") : _("Rules of every project"));
	ai_gui_kit_refresh(kit);
}

static const AiGuiAct ACTS[] = {
	{ "x", N_("Take it back"), NULL, AI_GUI_ACT_PRIMARY, act_revoke, NULL },
	{ "s", N_("This project or all"), NULL, AI_GUI_ACT_PANEL, act_scope, NULL },
	{ "C", N_("Forget all"), NULL, AI_GUI_ACT_PANEL | AI_GUI_ACT_DANGER, act_clear, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
approvals_create(AiGuiWindow *window, const gchar *argument)
{
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, g_new0(State, 1), g_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_approvals = {
	"approvals", N_("Remembered approvals"), "security-high-symbolic", "approvals", FALSE,
	approvals_create, ai_gui_kit_set_session, ai_gui_kit_key
};
