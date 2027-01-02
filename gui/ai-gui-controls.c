/*
 * ai-gui-controls.c - The small buttons inside the message box
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <math.h>

#include "ai-gui-controls.h"
#include "ai-gui-panel.h"

typedef struct
{
	GtkWidget    *button;
	GtkWidget    *icon;
	GtkWidget    *label;
	GtkWidget    *box;          /* in the popover */
	GtkWidget    *ring;
	AiGuiSession *session;
	GObject      *watched;
	gulong        notify_id;
	gdouble       share;
	void        (*sync)(gpointer self);
} Control;

static void
control_unwatch(Control *self)
{
	if (self->watched != NULL)
		g_clear_signal_handler(&self->notify_id, self->watched);
	g_clear_object(&self->watched);
	g_clear_object(&self->session);
}

static void
control_free(gpointer data)
{
	control_unwatch(data);
	g_free(data);
}

static Control *
control_new(const gchar *words)
{
	Control *self = g_new0(Control, 1);
	GtkWidget *popover = gtk_popover_new();

	self->button = gtk_menu_button_new();
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_popover_set_child(GTK_POPOVER(popover), self->box);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(self->button), popover);
	gtk_menu_button_set_direction(GTK_MENU_BUTTON(self->button), GTK_ARROW_UP);
	gtk_widget_add_css_class(self->button, "flat");
	gtk_widget_add_css_class(self->button, "ai-control");
	gtk_widget_set_tooltip_text(self->button, words);
	g_object_set_data_full(G_OBJECT(self->button), "ai-control", self, control_free);
	return self;
}

static void
clear_box(GtkWidget *box)
{
	GtkWidget *child;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
}

static void
on_watched_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Control *self = user_data;

	self->sync(self);
}

static void
run_action(
	GtkWidget   *widget,
	const gchar *line
){
	GtkRoot *root = gtk_widget_get_root(widget);

	if (AI_GUI_IS_WINDOW(root))
		ai_actions_run(ai_gui_window_get_actions(AI_GUI_WINDOW(root)), line);
}

/* ================================================================
 * What runs without asking
 * ================================================================ */

/* From the strictest to the loosest. */
static const AiPermissionMode MODES[] = {
	AI_PERMISSION_MODE_PLAN,
	AI_PERMISSION_MODE_SUPERVISED,
	AI_PERMISSION_MODE_ACCEPT_EDITS,
	AI_PERMISSION_MODE_AUTO,
	AI_PERMISSION_MODE_FULL_ACCESS
};

static const gchar *
mode_icon(AiPermissionMode mode)
{
	switch (mode)
	{
		case AI_PERMISSION_MODE_PLAN:         return "view-list-symbolic";
		case AI_PERMISSION_MODE_SUPERVISED:   return "changes-prevent-symbolic";
		case AI_PERMISSION_MODE_ACCEPT_EDITS: return "document-edit-symbolic";
		case AI_PERMISSION_MODE_AUTO:         return "emblem-system-symbolic";
		case AI_PERMISSION_MODE_FULL_ACCESS:  return "changes-allow-symbolic";
		case AI_PERMISSION_MODE_DEFAULT:
		default:                              return "changes-prevent-symbolic";
	}
}

static gint
mode_rank(AiPermissionMode mode)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(MODES); i++)
		if (MODES[i] == mode)
			return (gint)i;
	return 1;
}

gchar *
ai_gui_mode_apply(
	AiGuiSession     *session,
	AiPermissionMode  mode
){
	AiConversation *conversation;
	AiPermissionMode before;
	AiPermissionMode now;
	g_autofree gchar *reason = NULL;

	g_return_val_if_fail(AI_GUI_IS_SESSION(session), NULL);

	conversation = ai_gui_session_get_conversation(session);
	before = ai_conversation_get_access_mode(conversation);
	now = ai_conversation_set_access_mode(conversation, mode, &reason);
	if (reason != NULL)
		return g_steal_pointer(&reason);
	if (mode_rank(now) > mode_rank(before))
		return g_strdup_printf("%s: %s", ai_permission_mode_get_label(now),
			ai_permission_mode_get_description(now));
	return NULL;
}

static void
on_mode_chosen(
	GtkButton *button,
	gpointer   user_data
){
	Control *self = user_data;
	AiPermissionMode mode = (AiPermissionMode)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "ai-mode"));
	g_autofree gchar *words = NULL;
	GtkRoot *root = gtk_widget_get_root(self->button);

	gtk_menu_button_popdown(GTK_MENU_BUTTON(self->button));
	if (self->session == NULL)
		return;
	words = ai_gui_mode_apply(self->session, mode);
	if (words != NULL && AI_GUI_IS_WINDOW(root))
		ai_gui_window_toast(AI_GUI_WINDOW(root), "%s", words);
	self->sync(self);
}

static void
mode_sync(gpointer data)
{
	Control *self = data;
	AiPermissionMode mode = AI_PERMISSION_MODE_DEFAULT;

	if (self->session != NULL)
		mode = ai_conversation_get_access_mode(ai_gui_session_get_conversation(self->session));
	gtk_image_set_from_icon_name(GTK_IMAGE(self->icon), mode_icon(mode));
	gtk_label_set_text(GTK_LABEL(self->label), mode == AI_PERMISSION_MODE_DEFAULT
		? "Access" : ai_permission_mode_get_label(mode));
	if (mode == AI_PERMISSION_MODE_FULL_ACCESS)
		gtk_widget_add_css_class(self->button, "ai-control-loose");
	else
		gtk_widget_remove_css_class(self->button, "ai-control-loose");
	if (mode == AI_PERMISSION_MODE_PLAN)
		gtk_widget_add_css_class(self->button, "ai-control-plan");
	else
		gtk_widget_remove_css_class(self->button, "ai-control-plan");
}

/* Filled when it opens: what a provider can keep is asked then. */
static void
on_mode_open(
	GtkWidget *popover,
	gpointer   user_data
){
	Control *self = user_data;
	AiConversation *conversation;
	AiPermissionMode now;
	guint i;

	clear_box(self->box);
	if (self->session == NULL)
		return;
	conversation = ai_gui_session_get_conversation(self->session);
	now = ai_conversation_get_access_mode(conversation);
	for (i = 0; i < G_N_ELEMENTS(MODES); i++)
	{
		g_autofree gchar *reason = NULL;
		gboolean can = ai_conversation_supports_access_mode(conversation, MODES[i], &reason);
		GtkWidget *row = gtk_button_new();
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		GtkWidget *label;
		GtkWidget *check;

		gtk_box_append(GTK_BOX(line), gtk_image_new_from_icon_name(mode_icon(MODES[i])));
		label = gtk_label_new(ai_permission_mode_get_label(MODES[i]));
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_box_append(GTK_BOX(column), label);
		label = gtk_label_new(can || reason == NULL ? ai_permission_mode_get_description(MODES[i]) : reason);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 42);
		gtk_widget_add_css_class(label, "ai-caption");
		gtk_box_append(GTK_BOX(column), label);
		gtk_widget_set_hexpand(column, TRUE);
		gtk_box_append(GTK_BOX(line), column);
		check = gtk_image_new_from_icon_name("object-select-symbolic");
		gtk_widget_set_opacity(check, MODES[i] == now ? 1.0 : 0.0);
		gtk_box_append(GTK_BOX(line), check);
		gtk_button_set_child(GTK_BUTTON(row), line);
		gtk_widget_add_css_class(row, "flat");
		gtk_widget_add_css_class(row, "ai-menu-row");
		gtk_widget_set_sensitive(row, can);
		g_object_set_data(G_OBJECT(row), "ai-mode", GINT_TO_POINTER(MODES[i]));
		g_signal_connect(row, "clicked", G_CALLBACK(on_mode_chosen), self);
		gtk_box_append(GTK_BOX(self->box), row);
	}
}

GtkWidget *
ai_gui_mode_button_new(void)
{
	Control *self = control_new("What it may do without asking");
	GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

	self->sync = mode_sync;
	self->icon = gtk_image_new();
	self->label = gtk_label_new(NULL);
	gtk_label_set_ellipsize(GTK_LABEL(self->label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(self->label, "ai-control-label");
	gtk_box_append(GTK_BOX(line), self->icon);
	gtk_box_append(GTK_BOX(line), self->label);
	gtk_menu_button_set_child(GTK_MENU_BUTTON(self->button), line);
	g_signal_connect(gtk_menu_button_get_popover(GTK_MENU_BUTTON(self->button)), "show",
		G_CALLBACK(on_mode_open), self);
	mode_sync(self);
	return self->button;
}

/* ================================================================
 * How full it is
 * ================================================================ */

static void
on_ring_draw(
	GtkDrawingArea *area,
	cairo_t        *cr,
	gint            width,
	gint            height,
	gpointer        user_data
){
	Control *self = user_data;
	gdouble radius = MIN(width, height) / 2.0 - 2.0;
	GdkRGBA ink;

	gtk_widget_get_color(GTK_WIDGET(area), &ink);
	cairo_set_line_width(cr, 2.6);
	cairo_arc(cr, width / 2.0, height / 2.0, radius, 0.0, 2.0 * G_PI);
	cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, 0.22);
	cairo_stroke(cr);
	if (self->share <= 0.0)
		return;
	cairo_arc(cr, width / 2.0, height / 2.0, radius, -G_PI / 2.0,
		-G_PI / 2.0 + 2.0 * G_PI * MIN(self->share, 1.0));
	gdk_cairo_set_source_rgba(cr, &ink);
	cairo_stroke(cr);
}

static void
meter_sync(gpointer data)
{
	Control *self = data;
	AiContextMeter *meter = self->session != NULL
		? ai_conversation_get_context_meter(ai_gui_session_get_conversation(self->session)) : NULL;
	g_autofree gchar *words = meter != NULL ? ai_context_meter_dup_text(meter) : NULL;
	AiContextLevel level = meter != NULL ? ai_context_meter_get_level(meter) : AI_CONTEXT_UNKNOWN;

	self->share = meter != NULL ? ai_context_meter_get_share(meter) : -1.0;

	/* Nothing known is nothing shown: an empty ring would say "empty". */
	gtk_widget_set_visible(self->button, self->share >= 0.0);
	gtk_widget_set_tooltip_text(self->button, words != NULL && *words != '\0' ? words : "Context used");
	gtk_widget_remove_css_class(self->button, "ai-control-near");
	gtk_widget_remove_css_class(self->button, "ai-control-loose");
	if (level == AI_CONTEXT_NEAR)
		gtk_widget_add_css_class(self->button, "ai-control-near");
	if (level == AI_CONTEXT_FULL)
		gtk_widget_add_css_class(self->button, "ai-control-loose");
	gtk_widget_queue_draw(self->ring);
}

static void
on_compact_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Control *self = user_data;

	gtk_menu_button_popdown(GTK_MENU_BUTTON(self->button));
	run_action(self->button, "compact");
}

static void
on_meter_open(
	GtkWidget *popover,
	gpointer   user_data
){
	Control *self = user_data;
	AiConversation *conversation;
	AiContextMeter *meter;
	g_autofree gchar *details = NULL;
	g_autofree gchar *reason = NULL;
	GtkWidget *label;
	GtkWidget *button;
	gboolean can;

	clear_box(self->box);
	if (self->session == NULL)
		return;
	conversation = ai_gui_session_get_conversation(self->session);
	meter = ai_conversation_get_context_meter(conversation);
	details = meter != NULL ? ai_context_meter_dup_details(meter) : NULL;
	label = gtk_label_new(details != NULL ? details : "Not known yet");
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 40);
	gtk_widget_add_css_class(label, "ai-control-details");
	gtk_box_append(GTK_BOX(self->box), label);

	can = ai_conversation_get_compact_method(conversation, &reason) != AI_COMPACT_NONE;
	button = gtk_button_new_with_label("Make room");
	gtk_widget_set_tooltip_text(button, can ? "Replace older turns with a summary" : reason);
	gtk_widget_set_sensitive(button, can);
	gtk_widget_add_css_class(button, "ai-row-button");
	g_signal_connect(button, "clicked", G_CALLBACK(on_compact_clicked), self);
	gtk_box_append(GTK_BOX(self->box), button);
}

GtkWidget *
ai_gui_meter_new(void)
{
	Control *self = control_new("Context used");

	self->sync = meter_sync;
	self->ring = gtk_drawing_area_new();
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(self->ring), 18);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(self->ring), 18);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(self->ring), on_ring_draw, self, NULL);
	gtk_menu_button_set_child(GTK_MENU_BUTTON(self->button), self->ring);
	g_signal_connect(gtk_menu_button_get_popover(GTK_MENU_BUTTON(self->button)), "show",
		G_CALLBACK(on_meter_open), self);
	meter_sync(self);
	return self->button;
}

void
ai_gui_control_set_session(
	GtkWidget    *control,
	AiGuiSession *session
){
	Control *self = g_object_get_data(G_OBJECT(control), "ai-control");

	g_return_if_fail(self != NULL);

	if (self->session == session)
		return;
	control_unwatch(self);
	g_set_object(&self->session, session);
	if (session != NULL)
	{
		AiConversation *conversation = ai_gui_session_get_conversation(session);

		if (self->ring != NULL)
		{
			AiContextMeter *meter = ai_conversation_get_context_meter(conversation);

			self->watched = meter != NULL ? g_object_ref(G_OBJECT(meter)) : NULL;
			if (self->watched != NULL)
				self->notify_id = g_signal_connect(self->watched, "notify", G_CALLBACK(on_watched_notify), self);
		}
		else
		{
			self->watched = g_object_ref(G_OBJECT(conversation));
			self->notify_id = g_signal_connect(self->watched, "notify::access-mode",
				G_CALLBACK(on_watched_notify), self);
		}
	}
	self->sync(self);
}

/* ================================================================
 * How hard it thinks
 * ================================================================ */

const gchar *
ai_gui_effort_get(GObject *provider)
{
	if (AI_IS_CLI_CLIENT(provider))
		return ai_cli_client_get_effort_level(AI_CLI_CLIENT(provider));
	if (AI_IS_CLIENT(provider))
		return ai_client_get_effort_level(AI_CLIENT(provider));
	return NULL;
}

gboolean
ai_gui_effort_set(
	GObject     *provider,
	const gchar *level
){
	if (AI_IS_CLI_CLIENT(provider))
		ai_cli_client_set_effort_level(AI_CLI_CLIENT(provider), level);
	else if (AI_IS_CLIENT(provider))
		ai_client_set_effort_level(AI_CLIENT(provider), level);
	else
		return FALSE;
	return g_strcmp0(ai_gui_effort_get(provider), level) == 0;
}
