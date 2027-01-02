/*
 * ai-gui-sidechat.c - A question beside the work (/btw)
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A branch of the conversation as it is now, with a client of its own: the
 * turn that runs hears nothing of it, and nothing of it is in the history
 * until somebody brings it back.  The panel is registered as "side".
 */

#include <string.h>

#include "ai-gui-chat.h"
#include "ai-gui-composer.h"
#include "ai-gui-i18n.h"
#include "ai-gui-panel.h"
#include "ai-gui-sidechat.h"
#include "ai-gui-waiting.h"

typedef struct
{
	GtkWidget      *box;
	GtkWidget      *chat;
	GtkWidget      *entry;
	GtkWidget      *send;
	GtkWidget      *back;
	AiGuiWindow    *window;        /* weak */
	AiConversation *branch;
	gulong          busy_id;
} SideChat;

/* What names a session of the wrapped program: a branch has its own. */
static const gchar *const NOT_COPIED[] = {
	"session-id", "continue-session", "fork-session", "config", "session-persistence", NULL
};

GObject *
ai_gui_clone_provider(
	GObject      *provider,
	const gchar  *name,
	GError      **error
){
	g_autoptr(AiConfig) config = ai_config_new();
	GObject *copy = ai_provider_factory_new_from_string(name, config, error);
	g_autofree GParamSpec **pspecs = NULL;
	guint n = 0;
	guint i;

	if (copy == NULL || G_OBJECT_TYPE(copy) != G_OBJECT_TYPE(provider))
		return copy;

	/* Every setting it has, by its own list: a new one is copied without
	 * an edit here. */
	pspecs = g_object_class_list_properties(G_OBJECT_GET_CLASS(provider), &n);
	for (i = 0; i < n; i++)
	{
		g_auto(GValue) value = G_VALUE_INIT;
		GType type = G_TYPE_FUNDAMENTAL(pspecs[i]->value_type);

		if ((pspecs[i]->flags & G_PARAM_READWRITE) != G_PARAM_READWRITE ||
		    (pspecs[i]->flags & G_PARAM_CONSTRUCT_ONLY) != 0 || g_strv_contains(NOT_COPIED, pspecs[i]->name) ||
		    type == G_TYPE_OBJECT || type == G_TYPE_POINTER)
			continue;
		g_value_init(&value, pspecs[i]->value_type);
		g_object_get_property(provider, pspecs[i]->name, &value);
		if (!g_param_value_defaults(pspecs[i], &value))
			g_object_set_property(copy, pspecs[i]->name, &value);
	}
	return copy;
}

static AiViewBlock *
side_answer(SideChat *self)
{
	AiTranscript *transcript = ai_conversation_get_transcript(self->branch);
	guint i;

	for (i = ai_transcript_get_n_blocks(transcript); i > 0; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i - 1);

		if (AI_IS_VIEW_TEXT_BLOCK(block))
			return block;
	}
	return NULL;
}

static void
side_sync(SideChat *self)
{
	gboolean busy = self->branch != NULL && ai_conversation_get_busy(self->branch);

	gtk_button_set_icon_name(GTK_BUTTON(self->send), busy ? "media-playback-stop-symbolic" : "go-up-symbolic");
	gtk_widget_set_tooltip_text(self->send, busy ? _("Stop") : _("Ask"));
	gtk_widget_set_sensitive(self->back, self->branch != NULL && side_answer(self) != NULL);
}

static void
on_branch_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	side_sync(user_data);
}

static void
on_asked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GtkWidget) keep = user_data;
	g_autoptr(GError) error = NULL;

	/* What went wrong is in the transcript already. */
	if (!ai_conversation_send_finish(AI_CONVERSATION(source), result, &error))
		g_debug("ai-gui: a side question ended: %s", error != NULL ? error->message : "no reason");
}

static void
side_ask(
	SideChat    *self,
	const gchar *text
){
	if (self->branch == NULL || text == NULL || *text == '\0' || ai_conversation_get_busy(self->branch))
		return;
	ai_conversation_send_async(self->branch, text, NULL, on_asked, g_object_ref(self->box));
	side_sync(self);
}

static void
on_entered(
	GtkWidget *widget,
	gpointer   user_data
){
	SideChat *self = user_data;
	g_autofree gchar *text = NULL;

	if (self->branch == NULL)
		return;
	if (ai_conversation_get_busy(self->branch))
	{
		if (widget == self->send)
			ai_conversation_cancel(self->branch);
		return;
	}
	text = g_strdup(gtk_editable_get_text(GTK_EDITABLE(self->entry)));
	gtk_editable_set_text(GTK_EDITABLE(self->entry), "");
	side_ask(self, text);
}

/* Into the message of the conversation it came from, as a quotation: what
 * is selected, or the last answer. */
static void
on_bring_back(
	GtkButton *button,
	gpointer   user_data
){
	SideChat *self = user_data;
	g_autoptr(AiQuote) quote = ai_gui_chat_view_dup_quote(AI_GUI_CHAT_VIEW(self->chat));
	AiViewBlock *answer = side_answer(self);

	if (self->window == NULL)
		return;
	if (quote == NULL && answer != NULL)
		quote = ai_quote_new_from_source(answer, 0,
			(guint)strlen(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(answer))));
	if (quote != NULL)
		ai_gui_composer_quote(AI_GUI_COMPOSER(ai_gui_window_get_composer(self->window)), quote);
}

static void
side_free(gpointer data)
{
	SideChat *self = data;

	if (self->branch != NULL)
	{
		g_clear_signal_handler(&self->busy_id, self->branch);
		ai_conversation_cancel(self->branch);
	}
	g_clear_object(&self->branch);
	g_clear_weak_pointer(&self->window);
	g_free(self);
}

/* "Try again", and "Stop", of a row in here. */
static void
on_side_action(
	AiGuiChatView *chat,
	const gchar   *line,
	gpointer       user_data
){
	SideChat *self = user_data;
	AiTranscript *transcript;
	guint i;

	if (self->branch == NULL)
		return;
	if (g_strcmp0(line, "stop") == 0)
	{
		ai_conversation_cancel(self->branch);
		return;
	}
	if (g_strcmp0(line, "retry") != 0)
		return;
	transcript = ai_conversation_get_transcript(self->branch);
	for (i = ai_transcript_get_n_blocks(transcript); i > 0; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i - 1);

		if (AI_IS_VIEW_TURN_BLOCK(block))
		{
			g_autofree gchar *text = g_strdup(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));

			side_ask(self, text);
			return;
		}
	}
}

static GtkWidget *
side_create(
	AiGuiWindow *window,
	const gchar *argument
){
	SideChat *self = g_new0(SideChat, 1);
	AiGuiSession *session = ai_gui_window_get_session(window);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	g_autoptr(GError) error = NULL;

	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	g_object_set_data_full(G_OBJECT(self->box), "ai-side", self, side_free);
	g_set_weak_pointer(&self->window, window);
	self->chat = ai_gui_chat_view_new();
	gtk_widget_set_vexpand(self->chat, TRUE);
	g_signal_connect(self->chat, "action", G_CALLBACK(on_side_action), self);
	gtk_box_append(GTK_BOX(self->box), self->chat);

	self->back = gtk_button_new_with_label(_("Bring back"));
	gtk_widget_set_tooltip_text(self->back, _("Quote the answer, or what is selected of it, in the message"));
	gtk_widget_add_css_class(self->back, "ai-row-button");
	gtk_widget_set_valign(self->back, GTK_ALIGN_CENTER);
	g_signal_connect(self->back, "clicked", G_CALLBACK(on_bring_back), self);
	self->entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(self->entry), _("Ask aside"));
	gtk_widget_set_hexpand(self->entry, TRUE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(self->entry), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Ask aside"), -1);
	g_signal_connect(self->entry, "activate", G_CALLBACK(on_entered), self);
	self->send = gtk_button_new();
	gtk_widget_add_css_class(self->send, "ai-send");
	g_signal_connect(self->send, "clicked", G_CALLBACK(on_entered), self);
	gtk_box_append(GTK_BOX(bar), self->back);
	gtk_box_append(GTK_BOX(bar), self->entry);
	gtk_box_append(GTK_BOX(bar), self->send);
	gtk_widget_add_css_class(bar, "ai-side-bar");
	gtk_box_append(GTK_BOX(self->box), bar);

	if (session != NULL)
	{
		AiConversation *parent = ai_gui_session_get_conversation(session);
		g_autoptr(GObject) provider = ai_gui_clone_provider(ai_gui_session_get_provider(session),
			ai_gui_session_get_provider_id(session), &error);

		if (provider != NULL)
			self->branch = ai_conversation_fork(parent, provider, &error);
	}
	if (self->branch == NULL)
	{
		g_autoptr(AiTranscript) said = ai_transcript_new();
		g_autoptr(AiViewBlock) block = ai_view_status_block_new(AI_VIEW_STATUS_ERROR,
			error != NULL ? error->message : _("There is no conversation to branch from."));

		ai_transcript_append(said, block);
		ai_gui_chat_view_set_transcript(AI_GUI_CHAT_VIEW(self->chat), said, NULL);
		gtk_widget_set_sensitive(bar, FALSE);
		side_sync(self);
		return self->box;
	}
	ai_gui_chat_view_set_transcript(AI_GUI_CHAT_VIEW(self->chat), ai_conversation_get_transcript(self->branch),
		ai_gui_session_get_working_directory(session));
	g_object_set_data_full(G_OBJECT(self->box), "ai-title",
		g_strdup_printf("a side question of %s", ai_gui_session_get_title(session)), g_free);
	ai_gui_waiting_watch(ai_gui_waiting_get_default(), AI_INTERACTIVE(self->branch), G_OBJECT(self->box));
	self->busy_id = g_signal_connect(self->branch, "notify::busy", G_CALLBACK(on_branch_notify), self);
	side_sync(self);
	if (argument != NULL && *argument != '\0')
		side_ask(self, argument);
	else
		gtk_widget_grab_focus(self->entry);
	return self->box;
}

static gboolean
side_key(
	GtkWidget   *panel,
	const gchar *key
){
	SideChat *self = g_object_get_data(G_OBJECT(panel), "ai-side");

	if (g_strcmp0(key, "j") == 0)
		ai_gui_chat_view_move(AI_GUI_CHAT_VIEW(self->chat), 1);
	else if (g_strcmp0(key, "k") == 0)
		ai_gui_chat_view_move(AI_GUI_CHAT_VIEW(self->chat), -1);
	else if (g_strcmp0(key, "i") == 0)
		gtk_widget_grab_focus(self->entry);
	else if (g_strcmp0(key, "b") == 0)
		on_bring_back(NULL, self);
	else
		return FALSE;
	return TRUE;
}

/* Another conversation is in front: a side question is a branch of the one
 * it was asked in, and stays that. */
static void
side_set_session(
	GtkWidget    *panel,
	AiGuiSession *session
){
}

const AiGuiPanelClass ai_gui_panel_side = {
	"side", N_("Side question"), "chat-message-new-symbolic", "side-question", TRUE,
	side_create, side_set_session, side_key
};
