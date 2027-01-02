/*
 * ai-gui-panel-agent.c - One agent: what it says, what it asks, a word to it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Argument: the agent's id.  Its transcript is drawn by the same rows as
 * the conversation's.
 */

#include "ai-gui-block-row.h"
#include "ai-gui-panel-agents.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	AiGuiKit        *kit;
	gchar           *id;
	AiAgent         *agent;
	AiInteraction   *asked;       /* the card on screen is about it */
	GtkWidget       *list;
	GtkWidget       *scroll;
	GtkWidget       *pill;
	GtkWidget       *card;        /* over the transcript: what it asks */
	gboolean         follow;      /* the end stays in view */
	GSource         *to_end;
} Agent;

static void
agent_free(gpointer data)
{
	Agent *self = data;

	if (self->to_end != NULL)
	{
		g_source_destroy(self->to_end);
		g_source_unref(self->to_end);
	}
	g_clear_object(&self->agent);
	g_clear_object(&self->asked);
	g_free(self->id);
	g_free(self);
}

/* ---- the transcript ------------------------------------------------------------- */

static void
on_setup(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	gtk_list_item_set_child(GTK_LIST_ITEM(object), ai_gui_block_row_new());
	gtk_list_item_set_activatable(GTK_LIST_ITEM(object), FALSE);
	gtk_list_item_set_selectable(GTK_LIST_ITEM(object), FALSE);
}

static void
on_bind(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	Agent *self = user_data;
	AiGuiBlockRow *row = AI_GUI_BLOCK_ROW(gtk_list_item_get_child(GTK_LIST_ITEM(object)));

	ai_gui_block_row_set_directory(row, self->agent != NULL ? ai_agent_get_run_directory(self->agent) : NULL);
	ai_gui_block_row_set_block(row, gtk_list_item_get_item(GTK_LIST_ITEM(object)));
}

static void
on_unbind(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	ai_gui_block_row_set_block(AI_GUI_BLOCK_ROW(gtk_list_item_get_child(GTK_LIST_ITEM(object))), NULL);
}

static gboolean
on_to_end(gpointer user_data)
{
	Agent *self = user_data;
	GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroll));

	g_clear_pointer(&self->to_end, g_source_unref);
	gtk_adjustment_set_value(adjustment, gtk_adjustment_get_upper(adjustment));
	return G_SOURCE_REMOVE;
}

/* The list grew: the end stays in view if that is where the person was. */
static void
on_grown(GtkAdjustment *adjustment, gpointer user_data)
{
	Agent *self = user_data;

	if (!self->follow || self->to_end != NULL)
		return;
	self->to_end = g_idle_source_new();
	g_source_set_callback(self->to_end, on_to_end, self, NULL);
	g_source_attach(self->to_end, g_main_context_get_thread_default());
}

static void
on_moved(GtkAdjustment *adjustment, gpointer user_data)
{
	Agent *self = user_data;

	self->follow = gtk_adjustment_get_value(adjustment) + gtk_adjustment_get_page_size(adjustment) >=
		gtk_adjustment_get_upper(adjustment) - 40.0;
}

/* ---- what it asks ------------------------------------------------------------------ */

static AiInteraction *
find_interaction(Agent *self)
{
	AiGuiSession *session = ai_gui_kit_session(self->kit);
	AiConversation *conversation = session != NULL ? ai_gui_session_get_conversation(session) : NULL;
	GList *all = conversation != NULL ? ai_conversation_list_interactions(conversation) : NULL, *l;
	AiInteraction *found = NULL;

	for (l = all; l != NULL && found == NULL; l = l->next)
	{
		const gchar *who = ai_interaction_get_agent(l->data);

		if (who != NULL && (strcmp(who, self->id) == 0 || g_strcmp0(who, ai_agent_get_description(self->agent)) == 0))
			found = g_object_ref(l->data);
	}
	g_list_free_full(all, g_object_unref);
	return found;
}

static void
on_answer(GtkButton *button, gpointer user_data)
{
	Agent *self = user_data;
	AiInteractionChoice choice = (AiInteractionChoice)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "choice"));
	g_autoptr(GError) error = NULL;
	gboolean said;

	if (self->asked == NULL)
		return;
	if (choice == AI_INTERACTION_CHOICE_DENY || choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
		said = ai_interaction_deny(self->asked, NULL, &error);
	else
		said = ai_interaction_allow(self->asked, choice, &error);
	if (!said)
		ai_gui_kit_say(self->kit, "%s", error->message);
	ai_gui_kit_refresh(self->kit);
}

static void
card_sync(Agent *self)
{
	g_autoptr(AiInteraction) now = find_interaction(self);
	GtkWidget *child, *card;
	AiToolUse *pending = ai_agent_get_pending_approval(self->agent);
	guint i;

	if (now != NULL && now == self->asked)
		return;     /* the buttons under the pointer stay where they are */
	while ((child = gtk_widget_get_first_child(self->card)) != NULL)
		gtk_box_remove(GTK_BOX(self->card), child);
	g_set_object(&self->asked, now);
	gtk_widget_set_visible(self->card, now != NULL || pending != NULL);
	if (now == NULL && pending == NULL)
		return;
	card = ai_gui_card_new(self->card, NULL);
	if (now == NULL)
	{
		g_autofree gchar *input = ai_tool_use_get_input(pending) != NULL ? json_to_string(ai_tool_use_get_input(pending), TRUE) : NULL;

		ai_gui_card_fact(card, _("Waits for your answer"), ai_tool_use_get_name(pending), AI_GUI_TONE_WARN);
		ai_gui_card_text(card, input != NULL ? input : "", TRUE, FALSE);
		ai_gui_card_text(card, _("The question is in the conversation."), FALSE, TRUE);
		return;
	}
	gtk_widget_add_css_class(ai_gui_card_text(card, ai_interaction_get_title(now), FALSE, FALSE), "heading");
	if (ai_interaction_get_command(now) != NULL)
		ai_gui_card_text(card, ai_interaction_get_command(now), TRUE, FALSE);
	else if (ai_interaction_get_target(now) != NULL)
		ai_gui_card_text(card, ai_interaction_get_target(now), TRUE, FALSE);
	ai_gui_card_fact(card, _("In"), ai_interaction_get_cwd(now), AI_GUI_TONE_DIM);
	if (ai_interaction_get_detail(now) != NULL)
		ai_gui_card_text(card, ai_interaction_get_detail(now), FALSE, TRUE);
	if (ai_interaction_get_diff(now) != NULL)
		ai_gui_card_text(card, ai_interaction_get_diff(now), TRUE, FALSE);
	if (ai_interaction_get_kind(now) != AI_INTERACTION_PERMISSION)
	{
		ai_gui_card_text(card, _("Answer it in the conversation."), FALSE, TRUE);
		return;
	}
	child = adw_wrap_box_new();
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(child), 8);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(child), 8);
	gtk_widget_add_css_class(child, "aip-card-row");
	for (i = 0; i < ai_interaction_get_n_options(now); i++)
	{
		AiInteractionChoice choice;
		const gchar *label;
		GtkWidget *button;

		if (!ai_interaction_get_option(now, i, &choice, &label) || choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
			continue;
		button = gtk_button_new_with_label(label);
		gtk_widget_add_css_class(button, "aip-act");
		if (choice == AI_INTERACTION_CHOICE_DENY)
			gtk_widget_add_css_class(button, "aip-act-danger");
		/* Reached by Tab and a press on purpose, never by a stray Enter. */
		g_object_set_data(G_OBJECT(button), "choice", GINT_TO_POINTER((gint)choice));
		g_signal_connect(button, "clicked", G_CALLBACK(on_answer), self);
		adw_wrap_box_append(ADW_WRAP_BOX(child), button);
	}
	ai_gui_card_append(card, child);
}

/* ---- the panel ------------------------------------------------------------------------ */

static void
on_refresh(AiGuiKit *kit)
{
	Agent *self = ai_gui_kit_state(kit);
	AiBrigade *brigade;
	AiAgent *agent;
	g_autofree gchar *caption = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *target = NULL;

	if (!ai_gui_kit_need_session(kit))
		return;
	ai_gui_agents_follow(kit, on_refresh);
	brigade = ai_gui_agents_brigade(kit);
	agent = brigade != NULL && self->id != NULL ? ai_brigade_get(brigade, self->id) : NULL;
	if (agent == NULL)
	{
		GList *all = brigade != NULL ? ai_brigade_list_collected(brigade) : NULL, *l;

		for (l = all; l != NULL && self->id != NULL; l = l->next)
			if (strcmp(ai_agent_get_id(l->data), self->id) == 0)
				agent = l->data;
		g_list_free(all);
	}
	if (agent == NULL)
	{
		gtk_widget_set_visible(self->pill, FALSE);
		ai_gui_kit_set_caption(kit, "");
		if (self->id == NULL)
			ai_gui_kit_show_empty(kit, "system-run-symbolic", _("No agent chosen"), _("Press o to choose one, or open it from the Agents panel."));
		else
			ai_gui_kit_show_empty(kit, "system-run-symbolic", _("This agent is gone"), _("It belongs to another conversation, or it was removed."));
		return;
	}
	if (agent != self->agent)
	{
		GtkNoSelection *model = gtk_no_selection_new(G_LIST_MODEL(g_object_ref(ai_agent_get_transcript(agent))));

		g_set_object(&self->agent, agent);
		self->follow = TRUE;
		gtk_list_view_set_model(GTK_LIST_VIEW(self->list), GTK_SELECTION_MODEL(model));
		g_object_unref(model);
		if (ai_gui_kit_window(kit) != NULL)
			ai_gui_window_panel_changed(ai_gui_kit_window(kit), GTK_WIDGET(kit), self->id);
	}
	line = ai_gui_agents_dup_line(agent);
	target = ai_agent_dup_target(agent);
	caption = g_strdup_printf("%s \xc2\xb7 %s \xc2\xb7 %s", ai_agent_state_to_string(ai_agent_get_state(agent)), target, line);
	ai_gui_kit_set_caption(kit, caption);
	card_sync(self);
	gtk_widget_set_visible(self->pill, TRUE);
	ai_gui_kit_show_content(kit);
	ai_gui_kit_update_acts(kit);
	ai_gui_kit_set_interval(kit, ai_agent_state_is_live(ai_agent_get_state(agent)) ? 1 : 0);
}

static void
on_switched(AiGuiKit *kit)
{
	Agent *self = ai_gui_kit_state(kit);

	gtk_list_view_set_model(GTK_LIST_VIEW(self->list), NULL);
	g_clear_object(&self->agent);
	g_clear_object(&self->asked);
	gtk_widget_set_visible(self->card, FALSE);
}

static void
on_say(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Agent *self = ai_gui_kit_state(kit);

	if (self->agent != NULL)
		ai_gui_agents_send(kit, self->id, value);
}

static void
act_write(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_pill_focus(((Agent *)ai_gui_kit_state(kit))->pill);
}

static void
act_stop(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_agents_stop(kit, ((Agent *)ai_gui_kit_state(kit))->agent);
}

static void
act_resume(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_agents_resume(kit, ((Agent *)ai_gui_kit_state(kit))->agent);
}

static gchar *
why_agent(AiGuiKit *kit, AiGuiRow *row)
{
	return ((Agent *)ai_gui_kit_state(kit))->agent != NULL ? NULL : g_strdup("");
}

static gchar *
why_live(AiGuiKit *kit, AiGuiRow *row)
{
	Agent *self = ai_gui_kit_state(kit);

	return self->agent != NULL && ai_agent_state_is_live(ai_agent_get_state(self->agent)) ? NULL : g_strdup("");
}

static gchar *
why_resume(AiGuiKit *kit, AiGuiRow *row)
{
	Agent *self = ai_gui_kit_state(kit);

	return self->agent != NULL && ai_agent_get_state(self->agent) == AI_AGENT_STATE_INTERRUPTED ? NULL : g_strdup("");
}

static gchar *
why_keep(AiGuiKit *kit, AiGuiRow *row)
{
	Agent *self = ai_gui_kit_state(kit);

	if (self->agent == NULL || ai_agent_get_group(self->agent) == NULL)
		return g_strdup("");
	return ai_agent_state_is_settled(ai_agent_get_state(self->agent)) ? NULL : g_strdup(_("it is still working"));
}

static void
act_keep(AiGuiKit *kit, AiGuiRow *row)
{
	Agent *self = ai_gui_kit_state(kit);

	ai_gui_agents_keep(kit, ai_agent_get_group(self->agent), self->agent);
}

static void
act_diff(AiGuiKit *kit, AiGuiRow *row)
{
	Agent *self = ai_gui_kit_state(kit);
	g_autofree gchar *argument = g_strdup_printf("at %s", ai_agent_get_run_directory(self->agent));

	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "diff", argument);
}

static gchar *
why_diff(AiGuiKit *kit, AiGuiRow *row)
{
	Agent *self = ai_gui_kit_state(kit);

	return self->agent != NULL && ai_agent_get_isolated(self->agent) && ai_agent_get_run_directory(self->agent) != NULL ? NULL : g_strdup("");
}

static void
on_chosen(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Agent *self = ai_gui_kit_state(kit);

	g_free(self->id);
	self->id = g_strdup(value);
	ai_gui_kit_refresh(kit);
}

static void
act_choose(AiGuiKit *kit, AiGuiRow *row)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	GList *all = brigade != NULL ? g_list_concat(ai_brigade_list(brigade), ai_brigade_list_collected(brigade)) : NULL, *l;
	GList *candidates = NULL;

	for (l = all; l != NULL; l = l->next)
		candidates = g_list_prepend(candidates, ai_candidate_new(AI_CANDIDATE_AGENT, ai_agent_get_id(l->data),
		                            ai_agent_get_description(l->data), ai_agent_get_id(l->data)));
	g_list_free(all);
	if (candidates == NULL)
		ai_gui_kit_say(kit, _("There are no agents"));
	else
		ai_gui_kit_ask(kit, "panel-agent", _("Agent"), NULL, g_list_reverse(candidates), TRUE, NULL, on_chosen, NULL, NULL);
}

static gboolean
on_key(AiGuiKit *kit, const gchar *key)
{
	Agent *self = ai_gui_kit_state(kit);
	GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroll));
	gdouble page = gtk_adjustment_get_page_size(adjustment), step = 0.0;

	if (self->agent == NULL)
		return FALSE;
	if (strcmp(key, "j") == 0 || strcmp(key, "Down") == 0)
		step = 60.0;
	else if (strcmp(key, "k") == 0 || strcmp(key, "Up") == 0)
		step = -60.0;
	else if (strcmp(key, "C-d") == 0 || strcmp(key, "Page_Down") == 0)
		step = page / 2.0;
	else if (strcmp(key, "C-u") == 0 || strcmp(key, "Page_Up") == 0)
		step = -page / 2.0;
	else if (strcmp(key, "g") == 0 || strcmp(key, "Home") == 0)
		step = -G_MAXINT;
	else if (strcmp(key, "G") == 0 || strcmp(key, "End") == 0)
		step = G_MAXINT;
	else
		return FALSE;
	gtk_adjustment_set_value(adjustment, gtk_adjustment_get_value(adjustment) + step);
	return TRUE;
}

static const AiGuiAct ACTS[] = {
	{ "i", N_("Write to it"), NULL, AI_GUI_ACT_PANEL, act_write, why_agent },
	{ "d", N_("What it changed"), "document-edit-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_diff, why_diff },
	{ "K", N_("Keep its work"), "object-select-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_keep, why_keep },
	{ "R", N_("Go on"), "media-playback-start-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_resume, why_resume },
	{ "x", N_("Stop"), "process-stop-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY | AI_GUI_ACT_DANGER, act_stop, why_live },
	{ "o", N_("Another agent"), NULL, AI_GUI_ACT_PANEL, act_choose, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
agent_create(AiGuiWindow *window, const gchar *argument)
{
	Agent *self = g_new0(Agent, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, agent_free);
	GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
	GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkAdjustment *adjustment;

	self->kit = AI_GUI_KIT(panel);
	self->id = g_strdup(argument);
	self->follow = TRUE;
	g_signal_connect(factory, "setup", G_CALLBACK(on_setup), self);
	g_signal_connect(factory, "bind", G_CALLBACK(on_bind), self);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_unbind), self);
	self->list = gtk_list_view_new(NULL, factory);
	gtk_widget_add_css_class(self->list, "ai-transcript");
	self->scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroll), self->list);
	gtk_widget_set_vexpand(self->scroll, TRUE);
	gtk_box_append(GTK_BOX(content), self->scroll);
	self->card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_margin_start(self->card, 12);
	gtk_widget_set_margin_end(self->card, 12);
	gtk_widget_set_margin_top(self->card, 6);
	gtk_widget_set_visible(self->card, FALSE);
	gtk_box_append(GTK_BOX(content), self->card);
	ai_gui_kit_set_content(self->kit, content);
	adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroll));
	g_signal_connect(adjustment, "changed", G_CALLBACK(on_grown), self);
	g_signal_connect(adjustment, "value-changed", G_CALLBACK(on_moved), self);

	self->pill = ai_gui_kit_pill_new(self->kit, _("Tell this agent something"), _("Send"), on_say, NULL);
	gtk_widget_set_visible(self->pill, FALSE);
	ai_gui_kit_set_bottom(self->kit, self->pill);
	ai_gui_kit_set_key_hook(self->kit, on_key);
	ai_gui_kit_set_switched(self->kit, on_switched);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	ai_gui_kit_add_key_help(self->kit, "j k  C-d C-u", _("scroll"));
	ai_gui_kit_refresh(self->kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_agent = {
	"agent", N_("Agent"), "user-info-symbolic", "open-agent", TRUE,
	agent_create, ai_gui_kit_set_session, ai_gui_kit_key
};
