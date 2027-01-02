/*
 * ai-gui-pane.c - One conversation in the window: transcript and composer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-hooks.h"
#include "ai-gui-hub.h"
#include "ai-gui-i18n.h"
#include "ai-gui-keys.h"
#include "ai-gui-pane.h"
#include "ai-gui-panel.h"

gpointer ai_gui_waiting_get_default(void) __attribute__((weak));

/* How often what is being typed is written down. */
#define PANE_DRAFT_SECONDS (2)
/* Opening is usually quicker than a page that says so. */
#define PANE_LOADING_DELAY_MS (200)
#define PANE_COLUMN (880)

struct _AiGuiPane
{
	GtkWidget parent_instance;

	AiGuiWindow  *window;      /* borrowed: it holds this */
	AiGuiHub     *hub;
	AiGuiSession *session;
	GCancellable *opening;
	GSource      *loading;
	GSource      *draft;
	gboolean      attached;
	gboolean      want_focus;
	gulong        open_id;
	gulong        busy_id;
	gulong        title_id;
	gulong        model_id;
	gulong        read_only_id;

	GtkWidget *box;
	GtkWidget *reading;        /* in place of the composer */
	GtkWidget *reading_text;
	GtkWidget *take_over;
	GtkWidget *cards_place;    /* the cards show themselves; this hides them */
	GtkWidget *cards;          /* what it waits for, or NULL in a build without */
	GtkWidget *strip;
	GtkWidget *strip_title;
	GtkWidget *stack;
	GtkWidget *chat;
	GtkWidget *composer;
	GtkWidget *failure;
};

G_DEFINE_FINAL_TYPE(AiGuiPane, ai_gui_pane, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_READY,
	SIGNAL_FOCUSED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
clear_source(GSource **source)
{
	if (*source == NULL)
		return;
	g_source_destroy(*source);
	g_clear_pointer(source, g_source_unref);
}

/* ================================================================
 * The draft
 * ================================================================ */

void
ai_gui_pane_keep_draft(AiGuiPane *self)
{
	g_autofree gchar *text = NULL;

	g_return_if_fail(AI_GUI_IS_PANE(self));

	if (!self->attached || self->session == NULL)
		return;
	text = ai_gui_composer_get_text(AI_GUI_COMPOSER(self->composer));
	ai_gui_session_set_draft(self->session, text, -1, NULL);
}

static gboolean
on_draft_due(gpointer user_data)
{
	ai_gui_pane_keep_draft(user_data);
	return G_SOURCE_CONTINUE;
}

/* ================================================================
 * Sending
 * ================================================================ */

/*
 * Apply the pickers before anything is sent.
 *
 * "Per question" is only true if the switch happens between questions,
 * so it happens here rather than when a menu changes: a switch while a
 * reply is still arriving would move the conversation out from under it.
 *
 * Returns: %FALSE when the question must not be sent after all
 */
static gboolean
apply_selection(AiGuiPane *self)
{
	const gchar *provider = ai_gui_composer_get_selected_provider(AI_GUI_COMPOSER(self->composer));
	const gchar *model = ai_gui_composer_get_selected_model(AI_GUI_COMPOSER(self->composer));
	g_autoptr(GError) error = NULL;

	if (provider == NULL || (g_strcmp0(provider, ai_gui_session_get_provider_id(self->session)) == 0 &&
		g_strcmp0(model, ai_gui_session_get_model(self->session)) == 0))
		return TRUE;
	/*
	 * A turn in flight owns the provider. Saying so and queueing against
	 * the current one is better than either refusing the text or
	 * pretending the queued question went somewhere it did not.
	 */
	if (ai_gui_session_get_busy(self->session))
	{
		ai_gui_window_toast(self->window,
			_("Still answering: this follow-up uses %s · %s. Switch once the turn ends."),
			ai_gui_session_get_provider_name(self->session),
			ai_gui_session_get_model(self->session) != NULL
				? ai_gui_session_get_model(self->session) : _("default"));
		return TRUE;
	}
	if (ai_gui_session_switch_provider(self->session, provider, model, &error))
	{
		ai_gui_composer_sync_model(AI_GUI_COMPOSER(self->composer));
		return TRUE;
	}
	/* The text stays in the composer: sending it to the provider they
	 * just moved away from is the one outcome nobody asked for. */
	ai_gui_window_toast(self->window, "%s", error != NULL ? error->message : _("The provider was not switched."));
	return FALSE;
}

void
ai_gui_pane_submit(AiGuiPane *self)
{
	AiGuiComposer *composer;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *draft = NULL;
	g_autofree gchar *text = NULL;
	GList *blocks;
	gboolean interrupt;

	g_return_if_fail(AI_GUI_IS_PANE(self));

	if (self->session == NULL || !self->attached)
		return;
	composer = AI_GUI_COMPOSER(self->composer);
	interrupt = ai_gui_composer_take_interrupt(composer);
	draft = ai_gui_composer_get_text(composer);
	g_strstrip(draft);

	/* A built-in is an action, as its key and its menu item are. What is
	 * not one goes on: a skill, a file's command, or the wrapped CLI's. */
	if (draft[0] == '/')
	{
		g_autofree gchar *name = g_strndup(draft + 1, strcspn(draft + 1, " \t\n"));

		if (ai_action_from_slash(name) != NULL)
		{
			ai_gui_composer_set_text(composer, "");
			ai_actions_run_slash(ai_gui_window_get_actions(self->window), draft);
			return;
		}
	}
	if (!apply_selection(self))
		return;
	text = ai_gui_composer_take_text(composer);
	blocks = ai_gui_composer_take_images(composer);
	if ((text == NULL || *text == '\0') && blocks == NULL)
		return;
	if (!ai_gui_session_send(self->session, text != NULL ? text : "", blocks, &error))
	{
		ai_gui_window_toast(self->window, "%s", error->message);
		ai_gui_composer_set_text(composer, text);
	}
	else if (interrupt && ai_gui_session_get_busy(self->session))
		ai_gui_session_interrupt(self->session);
	ai_gui_session_set_draft(self->session, NULL, 0, NULL);
	g_list_free_full(blocks, g_object_unref);
}

static void
on_submit(AiGuiComposer *composer, gpointer user_data)
{
	ai_gui_pane_submit(user_data);
}

static void
on_stop(AiGuiComposer *composer, gpointer user_data)
{
	AiGuiPane *self = user_data;

	ai_actions_run(ai_gui_window_get_actions(self->window), "stop");
}

static void
on_notice(GtkWidget *widget, const gchar *text, gpointer user_data)
{
	AiGuiPane *self = user_data;

	ai_gui_window_toast(self->window, "%s", text);
}

/* ================================================================
 * The session
 * ================================================================ */

static void
sync_title(AiGuiPane *self)
{
	gtk_label_set_text(GTK_LABEL(self->strip_title),
		self->session != NULL ? ai_gui_session_get_title(self->session) : "");
}

static void
on_title(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	sync_title(user_data);
}

static void
on_busy(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	AiGuiPane *self = user_data;

	if (self->attached)
		ai_gui_composer_set_busy(AI_GUI_COMPOSER(self->composer), ai_gui_session_get_busy(self->session));
}

static void
on_model(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	AiGuiPane *self = user_data;

	if (self->attached)
		ai_gui_composer_sync_model(AI_GUI_COMPOSER(self->composer));
}

static void
pane_detach(AiGuiPane *self)
{
	if (!self->attached)
		return;
	ai_gui_pane_keep_draft(self);
	self->attached = FALSE;
	clear_source(&self->draft);
	ai_gui_composer_set_session(AI_GUI_COMPOSER(self->composer), NULL);
	ai_gui_chat_view_set_session(AI_GUI_CHAT_VIEW(self->chat), NULL);
}

/* Somebody else runs it: why, where the composer would be. */
static void
sync_read_only(AiGuiPane *self)
{
	const gchar *reason = self->session != NULL ? ai_gui_session_get_read_only(self->session) : NULL;

	gtk_label_set_text(GTK_LABEL(self->reading_text), reason != NULL ? reason : "");
	gtk_widget_set_visible(self->reading, reason != NULL);
	gtk_widget_set_visible(self->composer, reason == NULL);
	if (self->cards != NULL)
	{
		/* the composer has its own, and is not there now */
		ai_gui_interaction_dock_set_owner(self->cards, reason != NULL ? G_OBJECT(self->session) : NULL);
		gtk_widget_set_visible(self->cards_place, reason != NULL);
	}
	gtk_widget_set_visible(self->take_over, self->session != NULL && ai_gui_session_can_take_over(self->session));
}

static void
on_read_only(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	sync_read_only(user_data);
}

static void
pane_attach(AiGuiPane *self)
{
	const gchar *draft;
	g_autofree gchar *text = NULL;

	clear_source(&self->loading);
	self->attached = TRUE;
	ai_gui_chat_view_set_session(AI_GUI_CHAT_VIEW(self->chat), self->session);
	ai_gui_composer_set_session(AI_GUI_COMPOSER(self->composer), self->session);
	ai_gui_composer_set_busy(AI_GUI_COMPOSER(self->composer), ai_gui_session_get_busy(self->session));
	draft = ai_gui_session_get_draft(self->session, NULL, NULL);
	text = ai_gui_composer_get_text(AI_GUI_COMPOSER(self->composer));
	if (draft != NULL && (text == NULL || *text == '\0'))
		ai_gui_composer_set_text(AI_GUI_COMPOSER(self->composer), draft);
	sync_read_only(self);
	gtk_stack_set_visible_child_name(GTK_STACK(self->stack), "chat");
	self->draft = g_timeout_source_new_seconds(PANE_DRAFT_SECONDS);
	g_source_set_callback(self->draft, on_draft_due, self, NULL);
	g_source_attach(self->draft, g_main_context_get_thread_default());
	if (self->want_focus)
		ai_gui_pane_focus(self);
	g_signal_emit(self, signals[SIGNAL_READY], 0);
}

static void
on_opened(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiPane) self = user_data;
	g_autoptr(GError) error = NULL;

	if (ai_gui_session_open_finish(AI_GUI_SESSION(source), result, &error))
	{
		if (self->session == AI_GUI_SESSION(source) && !self->attached)
			pane_attach(self);
		return;
	}
	if (self->session != AI_GUI_SESSION(source) || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	clear_source(&self->loading);
	adw_status_page_set_description(ADW_STATUS_PAGE(self->failure), NULL);
	{
		g_autofree gchar *text = g_markup_escape_text(error->message, -1);

		adw_status_page_set_description(ADW_STATUS_PAGE(self->failure), text);
	}
	gtk_stack_set_visible_child_name(GTK_STACK(self->stack), "failure");
}

static gboolean
on_loading(gpointer user_data)
{
	AiGuiPane *self = user_data;

	g_clear_pointer(&self->loading, g_source_unref);
	gtk_stack_set_visible_child_name(GTK_STACK(self->stack), "loading");
	return G_SOURCE_REMOVE;
}

static void
pane_open(AiGuiPane *self)
{
	if (self->opening != NULL)
		g_cancellable_cancel(self->opening);
	g_clear_object(&self->opening);
	self->opening = g_cancellable_new();
	clear_source(&self->loading);
	self->loading = g_timeout_source_new(PANE_LOADING_DELAY_MS);
	g_source_set_callback(self->loading, on_loading, self, NULL);
	g_source_attach(self->loading, g_main_context_get_thread_default());
	ai_gui_session_open_async(self->session,
		ai_gui_session_store_get_threads(ai_gui_hub_get_store(self->hub)), self->opening, on_opened,
		g_object_ref(self));
}

/* Ended while it was on screen: what was said is still there to read, and
 * sending needs it open again. */
static void
on_open_changed(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	AiGuiPane *self = user_data;

	if (ai_gui_session_get_open(self->session))
	{
		if (!self->attached)
			pane_attach(self);
	}
	else
		pane_detach(self);
}

void
ai_gui_pane_set_session(AiGuiPane *self, AiGuiSession *session, gboolean focus)
{
	g_return_if_fail(AI_GUI_IS_PANE(self));

	self->want_focus = focus;
	if (self->session == session && (session == NULL || self->attached))
	{
		if (focus && session != NULL)
			ai_gui_pane_focus(self);
		return;
	}
	pane_detach(self);
	if (self->opening != NULL)
		g_cancellable_cancel(self->opening);
	g_clear_object(&self->opening);
	clear_source(&self->loading);
	if (self->session != NULL)
	{
		g_clear_signal_handler(&self->open_id, self->session);
		g_clear_signal_handler(&self->busy_id, self->session);
		g_clear_signal_handler(&self->title_id, self->session);
		g_clear_signal_handler(&self->model_id, self->session);
		g_clear_signal_handler(&self->read_only_id, self->session);
	}
	g_set_object(&self->session, session);
	sync_title(self);
	if (session == NULL)
	{
		gtk_stack_set_visible_child_name(GTK_STACK(self->stack), "blank");
		return;
	}
	self->open_id = g_signal_connect(session, "notify::open", G_CALLBACK(on_open_changed), self);
	self->busy_id = g_signal_connect(session, "notify::busy", G_CALLBACK(on_busy), self);
	self->title_id = g_signal_connect(session, "notify::title", G_CALLBACK(on_title), self);
	self->model_id = g_signal_connect(session, "notify::model", G_CALLBACK(on_model), self);
	self->read_only_id = g_signal_connect(session, "notify::read-only", G_CALLBACK(on_read_only), self);
	if (ai_gui_session_get_open(session))
		pane_attach(self);
	else
		pane_open(self);
}

AiGuiSession *
ai_gui_pane_get_session(AiGuiPane *self)
{
	g_return_val_if_fail(AI_GUI_IS_PANE(self), NULL);
	return self->session;
}

GtkWidget *
ai_gui_pane_get_chat(AiGuiPane *self)
{
	g_return_val_if_fail(AI_GUI_IS_PANE(self), NULL);
	return self->chat;
}

GtkWidget *
ai_gui_pane_get_composer(AiGuiPane *self)
{
	g_return_val_if_fail(AI_GUI_IS_PANE(self), NULL);
	return self->composer;
}

void
ai_gui_pane_set_titled(AiGuiPane *self, gboolean titled, gboolean current)
{
	g_return_if_fail(AI_GUI_IS_PANE(self));

	gtk_widget_set_visible(self->strip, titled);
	if (titled && current)
		gtk_widget_add_css_class(GTK_WIDGET(self), "current");
	else
		gtk_widget_remove_css_class(GTK_WIDGET(self), "current");
}

void
ai_gui_pane_focus(AiGuiPane *self)
{
	g_return_if_fail(AI_GUI_IS_PANE(self));

	if (self->attached)
		ai_gui_composer_focus(AI_GUI_COMPOSER(self->composer));
	else
		gtk_widget_child_focus(self->stack, GTK_DIR_TAB_FORWARD);
}

/* ================================================================
 * Building
 * ================================================================ */

static void
on_focus_enter(GtkEventControllerFocus *controller, gpointer user_data)
{
	g_signal_emit(user_data, signals[SIGNAL_FOCUSED], 0);
}

static void
on_retry(GtkButton *button, gpointer user_data)
{
	AiGuiPane *self = user_data;

	if (self->session != NULL)
		pane_open(self);
}

static void
on_other_provider(GtkButton *button, gpointer user_data)
{
	AiGuiPane *self = user_data;

	g_signal_emit(self, signals[SIGNAL_FOCUSED], 0);
	ai_actions_run(ai_gui_window_get_actions(self->window), "switch-provider");
}

/* A session that could not be opened with what it has: why, and the two
 * things that may help. */
static GtkWidget *
build_failure(AiGuiPane *self)
{
	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *retry = gtk_button_new_with_label(_("Try again"));
	GtkWidget *other = gtk_button_new_with_label(_("Use another provider…"));

	self->failure = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(self->failure), "dialog-warning-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(self->failure), _("This conversation could not be opened"));
	gtk_widget_add_css_class(self->failure, "compact");
	gtk_widget_set_halign(buttons, GTK_ALIGN_CENTER);
	g_signal_connect(retry, "clicked", G_CALLBACK(on_retry), self);
	g_signal_connect(other, "clicked", G_CALLBACK(on_other_provider), self);
	gtk_box_append(GTK_BOX(buttons), retry);
	gtk_box_append(GTK_BOX(buttons), other);
	adw_status_page_set_child(ADW_STATUS_PAGE(self->failure), buttons);
	return self->failure;
}

static GtkWidget *
build_loading(void)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *spinner = GTK_WIDGET(adw_spinner_new());
	GtkWidget *label = gtk_label_new(_("Opening…"));

	gtk_widget_set_size_request(spinner, 28, 28);
	gtk_widget_add_css_class(label, "dim-label");
	gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
	gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(box), spinner);
	gtk_box_append(GTK_BOX(box), label);
	return box;
}

static GtkWidget *
build_blank(void)
{
	GtkWidget *page = adw_status_page_new();

	adw_status_page_set_icon_name(ADW_STATUS_PAGE(page), "chat-message-new-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(page), _("No conversation"));
	adw_status_page_set_description(ADW_STATUS_PAGE(page), _("Start one, or choose one from the list."));
	gtk_widget_add_css_class(page, "compact");
	return page;
}

GtkWidget *
ai_gui_pane_new(AiGuiWindow *window, AiGuiHub *hub)
{
	AiGuiPane *self = g_object_new(AI_GUI_TYPE_PANE, NULL);
	AiGuiKeys *keys = ai_gui_window_get_keys(window);
	GtkWidget *chat_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *below = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *clamp = adw_clamp_new();
	GtkEventController *focus = gtk_event_controller_focus_new();

	self->window = window;
	self->hub = g_object_ref(hub);

	self->strip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	gtk_widget_add_css_class(self->strip, "ai-pane-strip");
	self->strip_title = gtk_label_new(NULL);
	gtk_label_set_ellipsize(GTK_LABEL(self->strip_title), PANGO_ELLIPSIZE_END);
	gtk_label_set_xalign(GTK_LABEL(self->strip_title), 0.0f);
	gtk_widget_set_hexpand(self->strip_title, TRUE);
	gtk_box_append(GTK_BOX(self->strip), self->strip_title);
	{
		GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic");

		gtk_widget_add_css_class(close, "flat");
		gtk_widget_add_css_class(close, "circular");
		ai_gui_keys_bind_button(keys, close, "close-pane", _("Close this pane"));
		gtk_box_append(GTK_BOX(self->strip), close);
	}
	gtk_widget_set_visible(self->strip, FALSE);
	gtk_box_prepend(GTK_BOX(self->box), self->strip);

	self->chat = ai_gui_chat_view_new();
	gtk_widget_set_vexpand(self->chat, TRUE);
	gtk_box_append(GTK_BOX(chat_page), self->chat);
	self->composer = ai_gui_composer_new();
	gtk_widget_add_css_class(self->composer, "ai-pane-composer");
	gtk_box_append(GTK_BOX(chat_page), self->composer);
	if (ai_gui_interaction_dock_new != NULL && ai_gui_waiting_get_default != NULL)
	{
		self->cards = ai_gui_interaction_dock_new(ai_gui_waiting_get_default());
		self->cards_place = adw_bin_new();
		adw_bin_set_child(ADW_BIN(self->cards_place), self->cards);
		gtk_widget_add_css_class(self->cards_place, "ai-pane-composer");
		gtk_widget_set_visible(self->cards_place, FALSE);
		gtk_box_append(GTK_BOX(below), self->cards_place);
	}
	self->reading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(self->reading, "ai-card");
	gtk_widget_add_css_class(self->reading, "ai-pane-composer");
	gtk_box_append(GTK_BOX(self->reading), gtk_image_new_from_icon_name("changes-prevent-symbolic"));
	self->reading_text = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(self->reading_text), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(self->reading_text), TRUE);
	gtk_widget_set_hexpand(self->reading_text, TRUE);
	gtk_box_append(GTK_BOX(self->reading), self->reading_text);
	self->take_over = gtk_button_new_with_label(_("Stop and take over"));
	gtk_widget_set_valign(self->take_over, GTK_ALIGN_CENTER);
	ai_gui_keys_bind_button(keys, self->take_over, "take-over", _("Stop it, and go on here"));
	gtk_box_append(GTK_BOX(self->reading), self->take_over);
	gtk_widget_set_visible(self->reading, FALSE);
	gtk_box_append(GTK_BOX(below), self->reading);
	/* as wide as the message box it stands in for */
	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), PANE_COLUMN);
	adw_clamp_set_tightening_threshold(ADW_CLAMP(clamp), PANE_COLUMN);
	adw_clamp_set_child(ADW_CLAMP(clamp), below);
	gtk_box_append(GTK_BOX(chat_page), clamp);
	g_signal_connect(self->composer, "submit", G_CALLBACK(on_submit), self);
	g_signal_connect(self->composer, "stop", G_CALLBACK(on_stop), self);
	g_signal_connect(self->composer, "notice", G_CALLBACK(on_notice), self);
	if (g_signal_lookup("notice", G_OBJECT_TYPE(self->chat)) != 0)
		g_signal_connect(self->chat, "notice", G_CALLBACK(on_notice), self);
	if (ai_gui_conversation_attach != NULL)
		ai_gui_conversation_attach(ai_gui_window_get_actions(window), (gpointer)self->chat,
			(gpointer)self->composer);

	gtk_stack_add_named(GTK_STACK(self->stack), build_blank(), "blank");
	gtk_stack_add_named(GTK_STACK(self->stack), chat_page, "chat");
	gtk_stack_add_named(GTK_STACK(self->stack), build_loading(), "loading");
	gtk_stack_add_named(GTK_STACK(self->stack), build_failure(self), "failure");

	g_signal_connect(focus, "enter", G_CALLBACK(on_focus_enter), self);
	gtk_widget_add_controller(GTK_WIDGET(self), focus);
	return GTK_WIDGET(self);
}

static void
ai_gui_pane_dispose(GObject *object)
{
	AiGuiPane *self = AI_GUI_PANE(object);

	if (self->session != NULL)
		ai_gui_pane_set_session(self, NULL, FALSE);
	clear_source(&self->loading);
	clear_source(&self->draft);
	g_clear_pointer(&self->box, gtk_widget_unparent);
	g_clear_object(&self->hub);
	G_OBJECT_CLASS(ai_gui_pane_parent_class)->dispose(object);
}

static void
ai_gui_pane_class_init(AiGuiPaneClass *klass)
{
	GType type = G_TYPE_FROM_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_pane_dispose;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(GTK_WIDGET_CLASS(klass), "ai-pane");
	gtk_widget_class_set_accessible_role(GTK_WIDGET_CLASS(klass), GTK_ACCESSIBLE_ROLE_REGION);
	signals[SIGNAL_READY] = g_signal_new("ready", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 0);
	signals[SIGNAL_FOCUSED] = g_signal_new("focused", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 0);
}

static void
ai_gui_pane_init(AiGuiPane *self)
{
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	self->stack = gtk_stack_new();
	gtk_widget_set_vexpand(self->stack, TRUE);
	gtk_widget_set_hexpand(self->stack, TRUE);
	gtk_box_append(GTK_BOX(self->box), self->stack);
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));
}
