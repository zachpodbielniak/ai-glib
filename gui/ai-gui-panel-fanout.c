/*
 * ai-gui-panel-fanout.c - One prompt to several models, and which to keep
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Argument: a group's id, or a prompt to begin with.
 */

#include "ai-gui-panel-agents.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	AiGuiKit   *kit;
	gchar      *group;      /* the one on screen, or NULL */
	gchar      *prompt;
	GPtrArray  *targets;    /* chosen for the next one */
	gboolean    isolate;
	gboolean    composing;
	gchar      *shown;      /* what the columns were made from */
	gint        column;     /* the one the keys are about */
	GtkWidget  *columns;
	GtkWidget  *scroll;
} Fanout;

static void
fanout_free(gpointer data)
{
	Fanout *self = data;

	g_free(self->group);
	g_free(self->prompt);
	g_free(self->shown);
	g_ptr_array_unref(self->targets);
	g_free(self);
}

static void compose(Fanout *self);

static AiAgentGroup *
current(Fanout *self)
{
	AiBrigade *brigade = ai_gui_agents_brigade(self->kit);
	AiAgentGroup *group = NULL;
	GList *all;

	if (brigade == NULL)
		return NULL;
	if (self->group != NULL)
		return ai_brigade_get_group(brigade, self->group);
	/* The newest. */
	all = ai_brigade_list_groups(brigade);
	if (all != NULL)
		group = g_list_last(all)->data;
	g_list_free(all);
	return group;
}

/* ---- comparing -------------------------------------------------------------------- */

static AiAgent *
column_agent(Fanout *self)
{
	AiAgentGroup *group = current(self);
	GList *agents = group != NULL ? ai_agent_group_list_agents(group) : NULL;
	AiAgent *agent = g_list_nth_data(agents, (guint)MAX(self->column, 0));

	g_list_free(agents);
	return agent;
}

static void
on_column_keep(GtkButton *button, gpointer user_data)
{
	Fanout *self = user_data;
	AiAgentGroup *group = current(self);

	if (group != NULL)
		ai_gui_agents_keep(self->kit, ai_agent_group_get_id(group), g_object_get_data(G_OBJECT(button), "agent"));
}

static void
on_column_open(GtkButton *button, gpointer user_data)
{
	Fanout *self = user_data;

	if (ai_gui_kit_window(self->kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(self->kit), "agent", ai_agent_get_id(g_object_get_data(G_OBJECT(button), "agent")));
}

static void
open_diff(Fanout *self, AiAgent *agent)
{
	g_autofree gchar *argument = NULL;

	if (agent == NULL || ai_gui_kit_window(self->kit) == NULL)
		return;
	if (!ai_agent_get_isolated(agent) || ai_agent_get_run_directory(agent) == NULL)
	{
		ai_gui_kit_say(self->kit, _("It worked in your own folder; the Diff panel shows what is uncommitted there"));
		return;
	}
	argument = g_strdup_printf("at %s", ai_agent_get_run_directory(agent));
	ai_gui_window_open_panel(ai_gui_kit_window(self->kit), "diff", argument);
}

static void
on_column_diff(GtkButton *button, gpointer user_data)
{
	open_diff(user_data, g_object_get_data(G_OBJECT(button), "agent"));
}

static GtkWidget *
column_button(const gchar *label, AiAgent *agent, GCallback clicked, Fanout *self)
{
	GtkWidget *button = gtk_button_new_with_label(label);

	gtk_widget_add_css_class(button, "aip-act");
	g_object_set_data_full(G_OBJECT(button), "agent", g_object_ref(agent), g_object_unref);
	g_signal_connect(button, "clicked", clicked, self);
	return button;
}

static GtkWidget *
column_new(Fanout *self, AiAgentGroup *group, AiAgent *agent, gboolean marked)
{
	GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *buttons = adw_wrap_box_new();
	GtkWidget *label, *scroll, *text;
	AiAgentState state = ai_agent_get_state(agent);
	gboolean kept = g_strcmp0(ai_agent_group_get_kept(group), ai_agent_get_id(agent)) == 0;
	g_autofree gchar *target = ai_agent_dup_target(agent);
	g_autofree gchar *line = ai_gui_agents_dup_line(agent);
	g_autofree gchar *plain_target = ai_gui_plain_line(target);
	const gchar *result = ai_agent_get_result(agent);

	gtk_widget_add_css_class(column, "card");
	gtk_widget_add_css_class(column, "aip-column");
	if (marked)
		gtk_widget_add_css_class(column, "aip-column-marked");
	gtk_widget_add_css_class(head, "aip-card-row");
	label = gtk_label_new(plain_target);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
	gtk_widget_set_tooltip_text(label, plain_target);
	gtk_widget_set_hexpand(label, TRUE);
	gtk_widget_add_css_class(label, "heading");
	gtk_box_append(GTK_BOX(head), label);
	gtk_box_append(GTK_BOX(head), ai_gui_badge_new(kept ? _("kept") : ai_agent_state_to_string(state),
	                                               kept ? AI_GUI_TONE_OK : ai_gui_agents_tone(state)));
	gtk_box_append(GTK_BOX(column), head);
	label = gtk_label_new(line);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_widget_add_css_class(label, "aip-row-subtitle");
	gtk_widget_set_margin_start(label, 12);
	gtk_widget_set_margin_end(label, 12);
	gtk_widget_set_margin_bottom(label, 6);
	gtk_box_append(GTK_BOX(column), label);

	scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_widget_set_vexpand(scroll, TRUE);
	gtk_widget_set_size_request(scroll, -1, 120);
	text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	if (ai_agent_get_error(agent) != NULL)
		ai_gui_card_text(text, ai_agent_get_error(agent)->message, FALSE, FALSE);
	else if (result != NULL && *result != '\0')
		ai_gui_card_markdown(text, result);
	else
		ai_gui_card_text(text, ai_agent_state_is_live(state) ? _("Working\xe2\x80\xa6") : _("It said nothing."), FALSE, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), text);
	gtk_box_append(GTK_BOX(column), scroll);

	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(buttons), 6);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(buttons), 6);
	gtk_widget_add_css_class(buttons, "aip-card-row");
	if (ai_agent_group_get_kept(group) == NULL && ai_agent_group_is_settled(group) && state == AI_AGENT_STATE_DONE)
		adw_wrap_box_append(ADW_WRAP_BOX(buttons), column_button(_("Keep"), agent, G_CALLBACK(on_column_keep), self));
	if (ai_agent_get_isolated(agent))
		adw_wrap_box_append(ADW_WRAP_BOX(buttons), column_button(_("Changes"), agent, G_CALLBACK(on_column_diff), self));
	adw_wrap_box_append(ADW_WRAP_BOX(buttons), column_button(_("Open"), agent, G_CALLBACK(on_column_open), self));
	gtk_box_append(GTK_BOX(column), buttons);
	return column;
}

/* The columns are made again only when something in them reads differently:
 * a running one would otherwise lose its scroll position every second. */
static void
columns_make(Fanout *self, AiAgentGroup *group)
{
	gboolean wide = ai_gui_kit_get_wide(self->kit);
	GList *agents = ai_agent_group_list_agents(group), *l;
	g_autoptr(GString) key = g_string_new(NULL);
	GtkWidget *child;
	gint i = 0;

	self->column = CLAMP(self->column, 0, MAX((gint)g_list_length(agents) - 1, 0));
	g_string_append_printf(key, "%d %d %s %s", wide, self->column, ai_agent_group_get_id(group), ai_agent_group_get_kept(group));
	for (l = agents; l != NULL; l = l->next)
	{
		g_autofree gchar *line = ai_gui_agents_dup_line(l->data);

		g_string_append_printf(key, "\n%d %s %u", ai_agent_get_state(l->data), line,
		                       ai_agent_get_result(l->data) != NULL ? g_str_hash(ai_agent_get_result(l->data)) : 0);
	}
	if (g_strcmp0(key->str, self->shown) == 0)
	{
		g_list_free(agents);
		return;
	}
	g_free(self->shown);
	self->shown = g_strdup(key->str);
	while ((child = gtk_widget_get_first_child(self->columns)) != NULL)
		gtk_box_remove(GTK_BOX(self->columns), child);
	gtk_orientable_set_orientation(GTK_ORIENTABLE(self->columns), wide ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroll), wide ? GTK_POLICY_AUTOMATIC : GTK_POLICY_NEVER,
	                               wide ? GTK_POLICY_NEVER : GTK_POLICY_AUTOMATIC);
	for (l = agents; l != NULL; l = l->next, i++)
	{
		child = column_new(self, group, l->data, i == self->column);
		if (wide)
		{
			gtk_widget_set_size_request(child, 260, -1);
			gtk_widget_set_hexpand(child, TRUE);
		}
		else
			gtk_widget_set_size_request(child, -1, 260);
		gtk_box_append(GTK_BOX(self->columns), child);
	}
	g_list_free(agents);
}

static void
on_refresh(AiGuiKit *kit)
{
	Fanout *self = ai_gui_kit_state(kit);
	AiAgentGroup *group;
	GList *agents, *l;
	guint running = 0;
	g_autofree gchar *caption = NULL;
	g_autofree gchar *prompt = NULL;

	if (!ai_gui_kit_need_session(kit))
		return;
	ai_gui_agents_follow(kit, on_refresh);
	if (ai_gui_agents_brigade(kit) == NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "view-dual-symbolic", _("Background agents are off"),
		                      _("Asking several models needs them. Start the conversation without --no-agents."));
		return;
	}
	group = self->composing ? NULL : current(self);
	if (group == NULL)
	{
		compose(self);
		return;
	}
	agents = ai_agent_group_list_agents(group);
	for (l = agents; l != NULL; l = l->next)
		running += !ai_agent_state_is_settled(ai_agent_get_state(l->data));
	prompt = ai_gui_plain_line(ai_agent_group_get_prompt(group));
	caption = running > 0 ? g_strdup_printf(_("%u of %u still working \xc2\xb7 %s"), running, g_list_length(agents), prompt) : g_strdup(prompt);
	g_list_free(agents);
	ai_gui_kit_set_caption(kit, caption);
	columns_make(self, group);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroll), self->columns);
	ai_gui_kit_show_content(kit);
	ai_gui_kit_set_interval(kit, running > 0 ? 1 : 0);
	ai_gui_kit_update_acts(kit);
}

static void
on_resized(AiGuiKit *kit)
{
	ai_gui_kit_refresh(kit);
}

/* ---- asking ------------------------------------------------------------------------- */

static void
on_targets(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Fanout *self = ai_gui_kit_state(kit);
	AiMinibuffer *minibuffer = ai_gui_window_get_minibuffer(ai_gui_kit_window(kit));
	GList *answers = ai_minibuffer_dup_answers(minibuffer), *l;

	g_ptr_array_set_size(self->targets, 0);
	for (l = answers; l != NULL; l = l->next)
		g_ptr_array_add(self->targets, g_strdup(ai_candidate_get_value(l->data)));
	if (self->targets->len == 0)
		g_ptr_array_add(self->targets, g_strdup(value));
	g_list_free_full(answers, (GDestroyNotify)ai_candidate_free);
	compose(self);
}

static void
choose_targets(Fanout *self)
{
	AiMinibuffer *minibuffer = ai_gui_kit_window(self->kit) != NULL ? ai_gui_window_get_minibuffer(ai_gui_kit_window(self->kit)) : NULL;

	if (minibuffer == NULL)
		return;
	ai_gui_kit_ask(self->kit, "panel-fanout", _("Models, Ctrl+Space marks several"), NULL, ai_gui_agents_targets(self->kit), TRUE,
	               _("Each one is a run of its own and is paid for or counted by itself"), on_targets, NULL, NULL);
	ai_minibuffer_set_multiple(minibuffer, TRUE);
}

static void
on_choose_clicked(GtkButton *button, gpointer user_data)
{
	choose_targets(user_data);
}

static void
on_isolate(GObject *toggle, GParamSpec *pspec, gpointer user_data)
{
	((Fanout *)user_data)->isolate = gtk_switch_get_active(GTK_SWITCH(toggle));
}

static void
on_prompt(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Fanout *self = ai_gui_kit_state(kit);

	g_free(self->prompt);
	self->prompt = g_strstrip(g_strdup(value));
	compose(self);
}

static void
on_write_clicked(GtkButton *button, gpointer user_data)
{
	Fanout *self = user_data;

	ai_gui_kit_write(self->kit, _("What should every model do?"), _("They cannot see this conversation, so say everything they need."),
	                 self->prompt, _("Use this"), on_prompt, NULL, NULL);
}

static void
on_start(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Fanout *self = ai_gui_kit_state(kit);
	AiConversation *conversation = ai_gui_session_get_conversation(ai_gui_kit_session(kit));
	g_autoptr(GPtrArray) targets = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	AiAgentGroup *group;
	guint i;

	for (i = 0; i < self->targets->len; i++)
		g_ptr_array_add(targets, g_ptr_array_index(self->targets, i));
	g_ptr_array_add(targets, NULL);
	group = ai_tool_executor_fan_out(ai_conversation_get_executor(conversation), self->prompt, (const gchar *const *)targets->pdata,
	                                 self->isolate, &error);
	if (group == NULL)
	{
		ai_gui_kit_say(kit, "%s", error->message);
		return;
	}
	g_free(self->group);
	self->group = g_strdup(ai_agent_group_get_id(group));
	g_clear_pointer(&self->prompt, g_free);
	self->composing = FALSE;
	ai_gui_kit_refresh(kit);
}

static void
on_start_clicked(GtkButton *button, gpointer user_data)
{
	Fanout *self = user_data;
	g_autofree gchar *title = g_strdup_printf(ngettext_gui("Ask %u model?", "Ask %u models?", self->targets->len), self->targets->len);
	g_autoptr(GString) text = g_string_new(NULL);
	g_autofree gchar *verb = g_strdup_printf(ngettext_gui("Start %u run", "Start %u runs", self->targets->len), self->targets->len);
	guint i;
	guint away = 0;

	for (i = 0; i < self->targets->len; i++)
	{
		g_autofree gchar *where = ai_gui_agents_dup_where(g_ptr_array_index(self->targets, i));
		g_autofree gchar *machine = ai_gui_agents_dup_machine(g_ptr_array_index(self->targets, i));

		away += machine != NULL;
		g_string_append_printf(text, "%s\n", where);
	}
	g_string_append(text, self->isolate ? _("\nEach works in a worktree of its own; your files are not touched.\nWhat you have not committed they do not see.\n\n")
	                : _("\nAll of them work in your folder at the same time.\n\n"));
	if (away > 0)
		g_string_append(text, _("One on another machine works in that machine's files, with its login and permissions, and the prompt is sent there.\n\n"));
	g_string_append(text, self->prompt);
	ai_gui_kit_confirm(self->kit, title, text->str, verb, FALSE, on_start, NULL, NULL);
}

/* The form: what, by whom, where. */
static void
compose(Fanout *self)
{
	GtkWidget *page = ai_gui_card_page(), *card, *row, *button;
	gboolean ready = self->prompt != NULL && *self->prompt != '\0' && self->targets->len > 0;
	guint i;

	self->composing = TRUE;
	g_clear_pointer(&self->shown, g_free);
	card = ai_gui_card_new(page, _("What they are asked"));
	if (self->prompt != NULL && *self->prompt != '\0')
		ai_gui_card_text(card, self->prompt, FALSE, FALSE);
	ai_gui_card_button(card, self->prompt != NULL && *self->prompt != '\0' ? _("Change it") : _("Write it"), "document-edit-symbolic",
	                   G_CALLBACK(on_write_clicked), self);
	card = ai_gui_card_new(page, _("Models"));
	for (i = 0; i < self->targets->len; i++)
	{
		g_autofree gchar *where = ai_gui_agents_dup_where(g_ptr_array_index(self->targets, i));

		ai_gui_card_text(card, where, TRUE, FALSE);
	}
	ai_gui_card_button(card, self->targets->len > 0 ? _("Choose others") : _("Choose them"), "list-add-symbolic", G_CALLBACK(on_choose_clicked), self);
	card = ai_gui_card_new(page, _("Where they work"));
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_add_css_class(row, "aip-card-row");
	{
		GtkWidget *label = gtk_label_new(_("A worktree for each, which keeping one of them needs"));
		GtkWidget *toggle = gtk_switch_new();

		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_widget_set_hexpand(label, TRUE);
		gtk_box_append(GTK_BOX(row), label);
		gtk_switch_set_active(GTK_SWITCH(toggle), self->isolate);
		gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
		gtk_label_set_mnemonic_widget(GTK_LABEL(label), toggle);
		gtk_accessible_update_property(GTK_ACCESSIBLE(toggle), GTK_ACCESSIBLE_PROPERTY_LABEL, _("A worktree for each"), -1);
		g_signal_connect(toggle, "notify::active", G_CALLBACK(on_isolate), self);
		gtk_box_append(GTK_BOX(row), toggle);
	}
	ai_gui_card_append(card, row);
	button = gtk_button_new_with_label(_("Ask them"));
	gtk_widget_add_css_class(button, "pill");
	gtk_widget_add_css_class(button, "suggested-action");
	gtk_widget_set_halign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_top(button, 6);
	gtk_widget_set_sensitive(button, ready);
	g_signal_connect(button, "clicked", G_CALLBACK(on_start_clicked), self);
	gtk_box_append(GTK_BOX(page), button);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroll), page);
	ai_gui_kit_set_caption(self->kit, _("The same prompt for several models"));
	ai_gui_kit_set_interval(self->kit, 0);
	ai_gui_kit_show_content(self->kit);
	ai_gui_kit_update_acts(self->kit);
}

/* ---- actions -------------------------------------------------------------------------- */

static void
act_new(AiGuiKit *kit, AiGuiRow *row)
{
	compose(ai_gui_kit_state(kit));
}

static gchar *
why_compared(AiGuiKit *kit, AiGuiRow *row)
{
	Fanout *self = ai_gui_kit_state(kit);

	return self->composing || current(self) == NULL ? g_strdup("") : NULL;
}

static void
act_targets(AiGuiKit *kit, AiGuiRow *row)
{
	choose_targets(ai_gui_kit_state(kit));
}

static void
act_write(AiGuiKit *kit, AiGuiRow *row)
{
	on_write_clicked(NULL, ai_gui_kit_state(kit));
}

static void
act_start(AiGuiKit *kit, AiGuiRow *row)
{
	on_start_clicked(NULL, ai_gui_kit_state(kit));
}

static gchar *
why_composing(AiGuiKit *kit, AiGuiRow *row)
{
	return ((Fanout *)ai_gui_kit_state(kit))->composing ? NULL : g_strdup("");
}

static gchar *
why_start(AiGuiKit *kit, AiGuiRow *row)
{
	Fanout *self = ai_gui_kit_state(kit);

	if (!self->composing)
		return g_strdup("");
	return self->prompt == NULL || *self->prompt == '\0' ? g_strdup(_("write what they are asked first"))
		: self->targets->len == 0 ? g_strdup(_("choose the models first")) : NULL;
}

static void
act_keep(AiGuiKit *kit, AiGuiRow *row)
{
	Fanout *self = ai_gui_kit_state(kit);

	ai_gui_agents_keep(kit, ai_agent_group_get_id(current(self)), column_agent(self));
}

static void
act_none(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_agents_keep(kit, ai_agent_group_get_id(current(ai_gui_kit_state(kit))), NULL);
}

static gchar *
why_keep(AiGuiKit *kit, AiGuiRow *row)
{
	Fanout *self = ai_gui_kit_state(kit);
	AiAgentGroup *group = self->composing ? NULL : current(self);

	if (group == NULL || ai_agent_group_get_kept(group) != NULL)
		return g_strdup("");
	return ai_agent_group_is_settled(group) ? NULL : g_strdup(_("wait until all of them are finished"));
}

static void
act_diff(AiGuiKit *kit, AiGuiRow *row)
{
	open_diff(ai_gui_kit_state(kit), column_agent(ai_gui_kit_state(kit)));
}

static void
act_open(AiGuiKit *kit, AiGuiRow *row)
{
	AiAgent *agent = column_agent(ai_gui_kit_state(kit));

	if (agent != NULL && ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "agent", ai_agent_get_id(agent));
}

static void
on_group(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Fanout *self = ai_gui_kit_state(kit);

	g_free(self->group);
	self->group = g_strdup(value);
	self->composing = FALSE;
	ai_gui_kit_refresh(kit);
}

static void
act_choose(AiGuiKit *kit, AiGuiRow *row)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	GList *all = brigade != NULL ? ai_brigade_list_groups(brigade) : NULL, *l;
	GList *candidates = NULL;

	for (l = all; l != NULL; l = l->next)
	{
		g_autofree gchar *prompt = ai_gui_plain_line(ai_agent_group_get_prompt(l->data));

		candidates = g_list_prepend(candidates, ai_candidate_new(AI_CANDIDATE_AGENT, ai_agent_group_get_id(l->data), prompt,
		                            ai_agent_group_get_id(l->data)));
	}
	g_list_free(all);
	if (candidates == NULL)
		ai_gui_kit_say(kit, _("Nothing has been asked of several models yet"));
	else
		ai_gui_kit_ask(kit, "panel-group", _("Comparison"), NULL, candidates, TRUE, NULL, on_group, NULL, NULL);
}

static gboolean
on_key(AiGuiKit *kit, const gchar *key)
{
	Fanout *self = ai_gui_kit_state(kit);
	gint step = strcmp(key, "l") == 0 || strcmp(key, "j") == 0 || strcmp(key, "Right") == 0 || strcmp(key, "Down") == 0 ? 1
		: strcmp(key, "h") == 0 || strcmp(key, "k") == 0 || strcmp(key, "Left") == 0 || strcmp(key, "Up") == 0 ? -1 : 0;
	GtkWidget *child;

	if (strcmp(key, "ESC") == 0 && self->composing && current(self) != NULL)
	{
		self->composing = FALSE;
		ai_gui_kit_refresh(kit);
		return TRUE;
	}
	if (self->composing || step == 0 || current(self) == NULL)
		return FALSE;
	self->column = MAX(self->column + step, 0);
	columns_make(self, current(self));
	child = gtk_widget_get_first_child(self->columns);
	for (step = 0; child != NULL && step < self->column; step++)
		child = gtk_widget_get_next_sibling(child);
	if (child != NULL)
		gtk_widget_grab_focus(child);
	return TRUE;
}

static const AiGuiAct ACTS[] = {
	{ "w", N_("Write the prompt"), NULL, AI_GUI_ACT_PANEL, act_write, why_composing },
	{ "m", N_("Choose the models"), NULL, AI_GUI_ACT_PANEL, act_targets, why_composing },
	{ "S", N_("Ask them"), NULL, AI_GUI_ACT_PANEL, act_start, why_start },
	{ "RET", N_("Open this one"), NULL, AI_GUI_ACT_PANEL, act_open, why_compared },
	{ "d", N_("What it changed"), NULL, AI_GUI_ACT_PANEL, act_diff, why_compared },
	{ "K", N_("Keep this one"), NULL, AI_GUI_ACT_PANEL, act_keep, why_keep },
	{ "N", N_("Keep none"), NULL, AI_GUI_ACT_PANEL, act_none, why_keep },
	{ "n", N_("Ask again"), "list-add-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_new, why_compared },
	{ "o", N_("An earlier comparison"), "document-open-recent-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_choose, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
take_argument(Fanout *self, const gchar *argument)
{
	AiBrigade *brigade = ai_gui_agents_brigade(self->kit);

	if (argument == NULL || *argument == '\0')
		return;
	if (brigade != NULL && ai_brigade_get_group(brigade, argument) != NULL)
	{
		g_free(self->group);
		self->group = g_strdup(argument);
		self->composing = FALSE;
		return;
	}
	g_free(self->prompt);
	self->prompt = g_strdup(argument);
	self->composing = TRUE;
}

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	take_argument(ai_gui_kit_state(kit), argument);
	ai_gui_kit_refresh(kit);
}

static void
on_switched(AiGuiKit *kit)
{
	Fanout *self = ai_gui_kit_state(kit);

	/* A prompt that was typed stays; the groups are another session's. */
	g_clear_pointer(&self->group, g_free);
	g_clear_pointer(&self->shown, g_free);
	if (self->prompt != NULL)
	{
		g_autofree gchar *argument = g_strdup(self->prompt);

		take_argument(self, argument);
		if (!self->composing)
			g_clear_pointer(&self->prompt, g_free);
	}
}

static GtkWidget *
fanout_create(AiGuiWindow *window, const gchar *argument)
{
	Fanout *self = g_new0(Fanout, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, fanout_free);

	self->kit = AI_GUI_KIT(panel);
	self->isolate = TRUE;
	self->targets = g_ptr_array_new_with_free_func(g_free);
	self->columns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_set_margin_start(self->columns, 12);
	gtk_widget_set_margin_end(self->columns, 12);
	gtk_widget_set_margin_top(self->columns, 6);
	gtk_widget_set_margin_bottom(self->columns, 12);
	g_object_ref_sink(self->columns);
	g_object_set_data_full(G_OBJECT(panel), "columns", self->columns, g_object_unref);
	self->scroll = gtk_scrolled_window_new();
	ai_gui_kit_set_content(self->kit, self->scroll);
	take_argument(self, argument);
	ai_gui_kit_set_key_hook(self->kit, on_key);
	ai_gui_kit_set_resized(self->kit, on_resized);
	ai_gui_kit_set_switched(self->kit, on_switched);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	ai_gui_kit_set_go(self->kit, "fanout", on_go);
	ai_gui_kit_add_key_help(self->kit, "h l  j k", _("another column"));
	ai_gui_kit_refresh(self->kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_fanout = {
	"fanout", N_("Comparison"), "view-dual-symbolic", "fan-out", FALSE,
	fanout_create, ai_gui_kit_set_session, ai_gui_kit_key
};
