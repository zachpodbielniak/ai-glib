/*
 * ai-gui-panel-context.c - What the model is given, and making room
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Arguments: "compact", "compact undo", "compact WHAT TO KEEP", "resume",
 * "clear".
 */

#include "ai-gui-panel-chart.h"
#include "ai-gui-panel-kit.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	AiGuiKit       *kit;
	gchar          *soon;
	GtkWidget      *page;
	GtkWidget      *scroll;
	gboolean        compacting;
	AiConversation *watched;
	AiLimitRecovery *recovery;    /* of the conversation */
} Context;

static void
unwatch(Context *self)
{
	if (self->watched != NULL)
		g_signal_handlers_disconnect_by_data(self->watched, self);
	g_clear_object(&self->watched);
	if (self->recovery != NULL)
		g_signal_handlers_disconnect_by_data(self->recovery, self);
	g_clear_object(&self->recovery);
}

static void
context_free(gpointer data)
{
	Context *self = data;

	unwatch(self);
	g_free(self->soon);
	g_free(self);
}

static AiConversation *
conversation_of(AiGuiKit *kit)
{
	return ai_gui_kit_session(kit) != NULL ? ai_gui_session_get_conversation(ai_gui_kit_session(kit)) : NULL;
}

static AiLimitRecovery *
recovery_of(AiGuiKit *kit)
{
	return ai_gui_kit_session(kit) != NULL ? ai_gui_session_get_limits(ai_gui_kit_session(kit)) : NULL;
}

/* ---- compacting ------------------------------------------------------------------------- */

static void
on_compacted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	gboolean done = ai_conversation_compact_finish(AI_CONVERSATION(source), result, &message, &error);

	g_weak_ref_clear(ref);
	g_free(ref);
	if (kit == NULL || ai_gui_kit_state(kit) == NULL)
		return;
	((Context *)ai_gui_kit_state(kit))->compacting = FALSE;
	if (!done)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, "%s", message != NULL ? message : _("The older turns are a summary now"));
	ai_gui_kit_refresh(kit);
}

static void
on_compact(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	AiConversation *conversation = conversation_of(kit);
	GWeakRef *ref;

	if (conversation == NULL)
		return;
	ref = g_new0(GWeakRef, 1);
	g_weak_ref_init(ref, kit);
	((Context *)ai_gui_kit_state(kit))->compacting = TRUE;
	/* Of the conversation, not of the panel: closing it stops nothing. */
	ai_conversation_compact_async(conversation, data, NULL, on_compacted, ref);
	ai_gui_kit_refresh(kit);
}

static void
on_instructions(AiGuiKit *kit, const gchar *value, gpointer data)
{
	AiConversation *conversation = conversation_of(kit);
	g_autofree gchar *reason = NULL;
	g_autofree gchar *text = NULL;
	AiCompactMethod method;

	if (conversation == NULL)
		return;
	method = ai_conversation_get_compact_method(conversation, &reason);
	text = g_strdup_printf("%s%s%s\n\n%s", method == AI_COMPACT_NATIVE ? _("The program compacts its own session.")
	                       : _("The model is asked for a summary of the older turns, which is one more paid request. The summary then stands in their place."),
	                       *value != '\0' ? _("\n\nTo keep: ") : "", value,
	                       _("The transcript on your screen stays whole."));
	ai_gui_kit_confirm(kit, _("Compact this conversation?"), text, _("Compact"), FALSE, on_compact, *value != '\0' ? g_strdup(value) : NULL, g_free);
}

static void
act_compact(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_ask(kit, "panel-compact", _("What must the summary keep"), NULL, NULL, FALSE, _("Empty: what the model thinks matters"),
	               on_instructions, NULL, NULL);
}

static gchar *
why_compact(AiGuiKit *kit, AiGuiRow *row)
{
	AiConversation *conversation = conversation_of(kit);
	g_autofree gchar *reason = NULL;

	if (conversation == NULL)
		return g_strdup("");
	if (((Context *)ai_gui_kit_state(kit))->compacting)
		return g_strdup(_("it is being compacted"));
	if (ai_conversation_get_busy(conversation))
		return g_strdup(_("a turn is running"));
	if (ai_conversation_get_compact_method(conversation, &reason) == AI_COMPACT_NONE)
		return reason != NULL ? g_steal_pointer(&reason) : g_strdup(_("this provider cannot be compacted from here"));
	return NULL;
}

static void
act_uncompact(AiGuiKit *kit, AiGuiRow *row)
{
	g_autoptr(GError) error = NULL;

	if (!ai_conversation_undo_compaction(conversation_of(kit), &error))
		ai_gui_kit_say(kit, "%s", error->message);
	ai_gui_kit_refresh(kit);
}

static gchar *
why_uncompact(AiGuiKit *kit, AiGuiRow *row)
{
	AiConversation *conversation = conversation_of(kit);

	return conversation != NULL && ai_conversation_can_undo_compaction(conversation) ? NULL : g_strdup("");
}

/* ---- what was carried over ------------------------------------------------------------------ */

static void
on_drop(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	ai_conversation_clear_carried_context(conversation_of(kit));
	ai_gui_kit_refresh(kit);
}

static void
act_drop(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_confirm(kit, _("Drop what was carried over from the other provider?"), ai_conversation_get_carried_context(conversation_of(kit)),
	                   _("Drop it"), TRUE, on_drop, NULL, NULL);
}

static gchar *
why_drop(AiGuiKit *kit, AiGuiRow *row)
{
	AiConversation *conversation = conversation_of(kit);
	const gchar *carried = conversation != NULL ? ai_conversation_get_carried_context(conversation) : NULL;

	return carried != NULL && *carried != '\0' ? NULL : g_strdup("");
}

/* ---- going on after a limit -------------------------------------------------------------------- */

static void
act_resume(AiGuiKit *kit, AiGuiRow *row)
{
	AiLimitRecovery *recovery = recovery_of(kit);
	g_autoptr(GError) error = NULL;

	if (recovery == NULL)
		return;
	if (ai_limit_recovery_get_state(recovery) == AI_LIMIT_RECOVERY_WAITING)
		ai_limit_recovery_cancel(recovery);
	else if (!ai_limit_recovery_accept(recovery, g_get_real_time(), &error))
		ai_gui_kit_say(kit, "%s", error->message);
	ai_gui_kit_refresh(kit);
}

static gchar *
why_resume(AiGuiKit *kit, AiGuiRow *row)
{
	AiLimitRecovery *recovery = recovery_of(kit);
	AiLimitRecoveryState state = recovery != NULL ? ai_limit_recovery_get_state(recovery) : AI_LIMIT_RECOVERY_NONE;

	if (state == AI_LIMIT_RECOVERY_WAITING)
		return NULL;
	return recovery != NULL && ai_limit_recovery_can_accept(recovery) ? NULL : g_strdup("");
}

static void
on_resume_clicked(GtkButton *button, gpointer user_data)
{
	act_resume(user_data, NULL);
}

static void
on_compact_clicked(GtkButton *button, gpointer user_data)
{
	act_compact(user_data, NULL);
}

/* ---- the page ------------------------------------------------------------------------------------- */

static void
limit_card(Context *self)
{
	AiLimitRecovery *recovery = recovery_of(self->kit);
	AiLimitRecoveryState state = recovery != NULL ? ai_limit_recovery_get_state(recovery) : AI_LIMIT_RECOVERY_NONE;
	g_autofree gchar *text = NULL;
	GtkWidget *card;

	if (state == AI_LIMIT_RECOVERY_NONE || state == AI_LIMIT_RECOVERY_RESUMED)
		return;
	text = ai_limit_recovery_dup_text(recovery, g_get_real_time());
	card = ai_gui_card_new(self->page, _("The usage limit"));
	ai_gui_card_text(card, text != NULL ? text : "", FALSE, FALSE);
	if (state == AI_LIMIT_RECOVERY_WAITING)
		ai_gui_card_button(card, _("Do not go on by itself"), "window-close-symbolic", G_CALLBACK(on_resume_clicked), self->kit);
	else if (ai_limit_recovery_can_accept(recovery))
		ai_gui_card_button(card, _("Go on when it is over"), "alarm-symbolic", G_CALLBACK(on_resume_clicked), self->kit);
}

static void
on_refresh(AiGuiKit *kit)
{
	Context *self = ai_gui_kit_state(kit);
	AiConversation *conversation = conversation_of(kit);
	AiContextMeter *meter;
	GtkWidget *card, *child;
	GArray *parts;
	gint64 tokens, window;
	g_autofree gchar *used = NULL;
	g_autofree gchar *of = NULL;
	g_autofree gchar *caption = NULL;
	g_autofree gchar *why = NULL;
	g_autofree gchar *soon = g_steal_pointer(&self->soon);
	const gchar *carried;
	guint i;

	if (!ai_gui_kit_need_session(kit) || conversation == NULL)
		return;
	while ((child = gtk_widget_get_first_child(self->page)) != NULL)
		gtk_box_remove(GTK_BOX(self->page), child);
	meter = ai_conversation_get_context_meter(conversation);
	tokens = ai_context_meter_get_tokens(meter);
	window = ai_context_meter_get_window(meter);
	parts = ai_gui_context_parts(conversation);

	card = ai_gui_card_new(self->page, NULL);
	child = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_add_css_class(child, "aip-card-row");
	used = ai_gui_format_count(tokens);
	of = window > 0 ? ai_gui_format_count(window) : NULL;
	caption = of != NULL ? g_strdup_printf(_("%s of %s tokens"), used, of) : g_strdup_printf(_("%s tokens"), used);
	{
		GtkWidget *big = gtk_label_new(caption), *note;
		AiContextLevel level = ai_context_meter_get_level(meter);
		g_autofree gchar *line = NULL;
		gdouble share = ai_context_meter_get_share(meter);

		gtk_label_set_xalign(GTK_LABEL(big), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(big), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(big, "aip-big");
		if (level == AI_CONTEXT_FULL)
			gtk_widget_add_css_class(big, "aip-tone-bad");
		else if (level == AI_CONTEXT_NEAR)
			gtk_widget_add_css_class(big, "aip-tone-warn");
		gtk_box_append(GTK_BOX(child), big);
		line = g_strdup_printf("%s%s%s", tokens < 0 ? _("Not known before the first answer")
		                       : ai_context_meter_get_tokens_source(meter) == AI_CONTEXT_SOURCE_PROVIDER ? _("As the provider counted its last request")
		                       : _("Worked out from the length of the text"), window > 0 ? "" : " \xc2\xb7 ", window > 0 ? "" : _("the size of the window is not known"));
		note = gtk_label_new(line);
		gtk_label_set_xalign(GTK_LABEL(note), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(note), TRUE);
		gtk_widget_add_css_class(note, "aip-row-subtitle");
		gtk_box_append(GTK_BOX(child), note);
		if (share > 0.0)
		{
			g_autofree gchar *percent = g_strdup_printf(_("%.0f%% full"), share * 100.0);

			ai_gui_kit_set_caption(kit, percent);
		}
		else
			ai_gui_kit_set_caption(kit, _("What the model is given"));
	}
	ai_gui_card_append(card, child);
	if (parts->len > 0)
		ai_gui_card_append(card, ai_gui_chart_new_parts(g_array_ref(parts), window));
	why = why_compact(kit, NULL);
	child = ai_gui_card_button(card, self->compacting ? _("Compacting\xe2\x80\xa6") : _("Compact"), "view-restore-symbolic", G_CALLBACK(on_compact_clicked), kit);
	gtk_widget_set_sensitive(child, why == NULL);
	gtk_widget_set_tooltip_text(child, why);
	limit_card(self);

	if (parts->len > 0)
		card = ai_gui_card_new(self->page, _("What fills it, about"));
	for (i = 0; i < parts->len; i++)
	{
		const AiGuiContextPart *part = &g_array_index(parts, AiGuiContextPart, i);
		g_autofree gchar *count = ai_gui_format_count(part->tokens);
		g_autofree gchar *value = g_strdup_printf(ngettext_gui("%s tokens in %u piece", "%s tokens in %u pieces", part->count), count, part->count);

		ai_gui_card_fact(card, _(part->name), value, AI_GUI_TONE_NONE);
	}
	if (AI_IS_CLI_CLIENT(ai_conversation_get_provider(conversation)))
		ai_gui_card_text(ai_gui_card_new(self->page, NULL),
		                 _("This provider keeps a session of its own. What it read and did in it is not in these pieces; the number at the top counts it."),
		                 FALSE, TRUE);
	carried = ai_conversation_get_carried_context(conversation);
	if (carried != NULL && *carried != '\0')
	{
		g_autofree gchar *shown = g_utf8_substring(carried, 0, MIN(g_utf8_strlen(carried, -1), 4000));

		card = ai_gui_card_new(self->page, _("Carried from another provider"));
		ai_gui_card_text(card, shown, FALSE, FALSE);
		if (strlen(shown) < strlen(carried))
			ai_gui_card_text(card, _("There is more. Drop shows all of it."), FALSE, TRUE);
	}
	g_array_unref(parts);
	ai_gui_kit_show_content(kit);
	ai_gui_kit_update_acts(kit);
	if (soon == NULL)
		return;
	if (strcmp(soon, "compact") == 0)
		ai_gui_kit_run_act(kit, "c");
	else if (strcmp(soon, "compact undo") == 0)
		ai_gui_kit_run_act(kit, "u");
	else if (g_str_has_prefix(soon, "compact "))
	{
		g_autofree gchar *no = why_compact(kit, NULL);

		/* What to keep was said already, so only the yes is missing. */
		if (no != NULL)
			ai_gui_kit_say(kit, "%s", no);
		else
			on_instructions(kit, soon + strlen("compact "), NULL);
	}
	else if (strcmp(soon, "resume") == 0)
	{
		g_autofree gchar *no = why_resume(kit, NULL);

		if (no != NULL)
			ai_gui_kit_say(kit, _("No usage limit stands in the way"));
		else
			ai_gui_kit_run_act(kit, "w");
	}
	else if (strcmp(soon, "clear") == 0)
		ai_gui_kit_run_act(kit, "D");
}

static void
on_changed(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	ai_gui_kit_refresh(((Context *)user_data)->kit);
}

static void
on_history(AiConversation *conversation, AiHistoryChange change, gpointer user_data)
{
	ai_gui_kit_refresh(((Context *)user_data)->kit);
}

static void
on_switched(AiGuiKit *kit)
{
	Context *self = ai_gui_kit_state(kit);

	unwatch(self);
	self->compacting = FALSE;
	self->watched = conversation_of(kit);
	if (self->watched == NULL)
		return;
	g_object_ref(self->watched);
	g_signal_connect(self->watched, "notify::busy", G_CALLBACK(on_changed), self);
	if (g_signal_lookup("history-changed", AI_TYPE_CONVERSATION) != 0)
		g_signal_connect(self->watched, "history-changed", G_CALLBACK(on_history), self);
	self->recovery = recovery_of(kit);
	if (self->recovery != NULL)
	{
		g_object_ref(self->recovery);
		g_signal_connect(self->recovery, "notify::state", G_CALLBACK(on_changed), self);
	}
}

static const AiGuiAct ACTS[] = {
	{ "c", N_("Compact"), "view-restore-symbolic", AI_GUI_ACT_PANEL, act_compact, why_compact },
	{ "u", N_("Undo the compaction"), "edit-undo-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_uncompact, why_uncompact },
	{ "D", N_("Drop what was carried over"), NULL, AI_GUI_ACT_PANEL | AI_GUI_ACT_DANGER, act_drop, why_drop },
	{ "w", N_("Go on when the limit is over, or not"), "alarm-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_resume, why_resume },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	Context *self = ai_gui_kit_state(kit);

	g_free(self->soon);
	self->soon = g_strdup(argument);
	ai_gui_kit_refresh(kit);
}

static GtkWidget *
context_create(AiGuiWindow *window, const gchar *argument)
{
	Context *self = g_new0(Context, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, context_free);

	self->kit = AI_GUI_KIT(panel);
	self->soon = g_strdup(argument);
	self->page = ai_gui_card_page();
	self->scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroll), self->page);
	ai_gui_kit_set_content(self->kit, self->scroll);
	ai_gui_kit_set_switched(self->kit, on_switched);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	ai_gui_kit_set_go(self->kit, "context", on_go);
	/* A limit counts down. */
	ai_gui_kit_set_interval(self->kit, 30);
	if (ai_gui_kit_session(self->kit) == NULL)
		ai_gui_kit_need_session(self->kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_context = {
	"context", N_("Context"), "view-list-symbolic", "context", FALSE,
	context_create, ai_gui_kit_set_session, ai_gui_kit_key
};
