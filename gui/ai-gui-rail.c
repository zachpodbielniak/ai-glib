/*
 * ai-gui-rail.c - The projects, as a narrow column of avatars
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Everything first, then each project with what is going on in it: a
 * badge for what was not read, a dot for what runs or waits.  Below them
 * what is not about a project: the dashboard, the search over everything,
 * the settings.
 */

#include "ai-gui-hooks.h"
#include "ai-gui-i18n.h"
#include "ai-gui-rail.h"

struct _AiGuiRail
{
	GtkWidget parent_instance;

	AiGuiSidebarModel *model;
	AiGuiKeys         *keys;
	GtkWidget         *box;
	GtkWidget         *list;
};

G_DEFINE_FINAL_TYPE(AiGuiRail, ai_gui_rail, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_SELECTED,
	SIGNAL_PROJECT_DROPPED,
	SIGNAL_SESSION_DROPPED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

const gchar *
ai_gui_rail_css(void)
{
	return
	"ai-rail { background: @sidebar_bg_color; color: @sidebar_fg_color; }\n"
	"ai-rail > box { padding: 4px 4px 8px 4px; }\n"
	".ai-rail-tile { padding: 4px; border-radius: 12px; min-height: 0; min-width: 0; }\n"
	".ai-rail-tile.selected { background: alpha(@accent_color, 0.22); }\n"
	".ai-rail-tile.drop { box-shadow: inset 0 3px 0 @accent_color; }\n"
	".ai-badge {\n"
	"  background: @accent_color; color: @accent_fg_color;\n"
	"  border-radius: 999px; padding: 0 5px; min-height: 15px; min-width: 5px;\n"
	"  font-size: 0.72em; font-weight: bold;\n"
	"}\n"
	".ai-badge.waiting { background: @warning_color; color: @warning_fg_color; }\n"
	".ai-badge.failed { background: @error_color; color: @error_fg_color; }\n"
	".ai-dot { border-radius: 999px; min-width: 8px; min-height: 8px; background: alpha(currentColor, 0.25); }\n"
	".ai-dot.working { background: @accent_color; animation: ai-pulse 1.6s ease-in-out infinite alternate; }\n"
	".ai-dot.waiting { background: @warning_color; }\n"
	".ai-dot.failed { background: @error_color; }\n"
	".ai-dot.unread { background: @success_color; }\n"
	".ai-dot.ringed { box-shadow: 0 0 0 2px @sidebar_bg_color; }\n"
	"@keyframes ai-pulse { from { opacity: 1.0; } to { opacity: 0.35; } }\n"
	".ai-reduced-motion .ai-dot.working { animation: none; }\n"
	".ai-avatar { border-radius: 999px; color: white; font-weight: bold; }\n"
	".ai-avatar.hue0 { background: linear-gradient(to bottom, #7aa5e8, #4571c4); }\n"
	".ai-avatar.hue1 { background: linear-gradient(to bottom, #b592ea, #7d55c7); }\n"
	".ai-avatar.hue2 { background: linear-gradient(to bottom, #e58fb4, #bb4f80); }\n"
	".ai-avatar.hue3 { background: linear-gradient(to bottom, #e69a78, #b75d3a); }\n"
	".ai-avatar.hue4 { background: linear-gradient(to bottom, #d4a94e, #94701a); }\n"
	".ai-avatar.hue5 { background: linear-gradient(to bottom, #86bd6c, #4b8433); }\n"
	".ai-avatar.hue6 { background: linear-gradient(to bottom, #58bcae, #22806f); }\n"
	".ai-avatar.hue7 { background: linear-gradient(to bottom, #9a9fb0, #636a80); }\n"
	".ai-avatar.everything { background: linear-gradient(to bottom, @accent_color, shade(@accent_color, 0.75)); color: @accent_fg_color; }\n";
}

GtkWidget *
ai_gui_avatar_new(const gchar *name, gint size)
{
	g_autofree gchar *initials = ai_gui_initials(name);
	g_autofree gchar *hue = g_strdup_printf("hue%u", g_str_hash(name != NULL ? name : "") % 8);
	GtkWidget *label = gtk_label_new(initials);
	PangoAttrList *attributes = pango_attr_list_new();

	pango_attr_list_insert(attributes, pango_attr_size_new_absolute((gint)(size * 0.38 * PANGO_SCALE)));
	gtk_label_set_attributes(GTK_LABEL(label), attributes);
	pango_attr_list_unref(attributes);
	gtk_widget_set_size_request(label, size, size);
	gtk_widget_set_halign(label, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(label, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(label, "ai-avatar");
	gtk_widget_add_css_class(label, hue);
	return label;
}

static void
on_tile_clicked(GtkButton *tile, gpointer user_data)
{
	g_signal_emit(user_data, signals[SIGNAL_SELECTED], 0, g_object_get_data(G_OBJECT(tile), "ai-project"));
}

/* ---- Dragging ---- */

static GdkContentProvider *
on_drag_prepare(GtkDragSource *source, gdouble x, gdouble y, gpointer user_data)
{
	GtkWidget *tile = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
	const gchar *path = g_object_get_data(G_OBJECT(tile), "ai-project");
	g_autofree gchar *text = NULL;

	if (path == NULL)
		return NULL;
	gtk_drag_source_set_icon(source, gtk_widget_paintable_new(tile), (gint)x, (gint)y);
	text = g_strconcat("ai-project:", path, NULL);
	return gdk_content_provider_new_typed(G_TYPE_STRING, text);
}

static gboolean
on_drop(GtkDropTarget *target, const GValue *value, gdouble x, gdouble y, gpointer user_data)
{
	GtkWidget *tile = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(target));
	const gchar *path = g_object_get_data(G_OBJECT(tile), "ai-project");
	const gchar *text = g_value_get_string(value);

	gtk_widget_remove_css_class(tile, "drop");
	if (path == NULL || text == NULL)
		return FALSE;
	if (g_str_has_prefix(text, "ai-project:"))
		g_signal_emit(user_data, signals[SIGNAL_PROJECT_DROPPED], 0, text + strlen("ai-project:"), path);
	else if (g_str_has_prefix(text, "ai-session:"))
		g_signal_emit(user_data, signals[SIGNAL_SESSION_DROPPED], 0, text + strlen("ai-session:"), path);
	else
		return FALSE;
	return TRUE;
}

static GdkDragAction
on_drop_enter(GtkDropTarget *target, gdouble x, gdouble y, gpointer user_data)
{
	gtk_widget_add_css_class(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(target)), "drop");
	return GDK_ACTION_COPY;
}

static void
on_drop_leave(GtkDropTarget *target, gpointer user_data)
{
	gtk_widget_remove_css_class(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(target)), "drop");
}

/* ---- Tiles ---- */

static GtkWidget *
build_tile(AiGuiRail *self, const AiGuiProject *project, guint waiting, guint unread)
{
	GtkWidget *tile = gtk_button_new();
	GtkWidget *overlay = gtk_overlay_new();
	GtkWidget *avatar;
	const gchar *path = project != NULL ? project->path : NULL;
	g_autofree gchar *tip = NULL;
	guint count = project != NULL ? project->n_unread : unread;
	gboolean waits = project != NULL ? project->state == AI_GUI_SESSION_WAITING : waiting > 0;

	if (project != NULL)
		avatar = ai_gui_avatar_new(project->label, 34);
	else
	{
		avatar = gtk_image_new_from_icon_name("view-grid-symbolic");
		gtk_widget_set_size_request(avatar, 34, 34);
		gtk_widget_add_css_class(avatar, "ai-avatar");
		gtk_widget_add_css_class(avatar, "everything");
	}
	gtk_overlay_set_child(GTK_OVERLAY(overlay), avatar);
	if (count > 0 || waits)
	{
		g_autofree gchar *text = waits && count == 0 ? g_strdup("!") : g_strdup_printf(count > 99 ? "99+" : "%u", count);
		GtkWidget *badge = gtk_label_new(text);

		gtk_widget_add_css_class(badge, "ai-badge");
		if (waits)
			gtk_widget_add_css_class(badge, "waiting");
		else if (project != NULL && project->state == AI_GUI_SESSION_FAILED)
			gtk_widget_add_css_class(badge, "failed");
		gtk_widget_set_halign(badge, GTK_ALIGN_END);
		gtk_widget_set_valign(badge, GTK_ALIGN_START);
		gtk_overlay_add_overlay(GTK_OVERLAY(overlay), badge);
	}
	if (project != NULL && project->state == AI_GUI_SESSION_WORKING)
	{
		GtkWidget *dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

		gtk_widget_add_css_class(dot, "ai-dot");
		gtk_widget_add_css_class(dot, "working");
		gtk_widget_add_css_class(dot, "ringed");
		gtk_widget_set_halign(dot, GTK_ALIGN_END);
		gtk_widget_set_valign(dot, GTK_ALIGN_END);
		gtk_widget_set_margin_end(dot, 2);
		gtk_widget_set_margin_bottom(dot, 2);
		gtk_overlay_add_overlay(GTK_OVERLAY(overlay), dot);
	}
	gtk_button_set_child(GTK_BUTTON(tile), overlay);
	gtk_widget_add_css_class(tile, "flat");
	gtk_widget_add_css_class(tile, "ai-rail-tile");
	if (g_strcmp0(path, ai_gui_sidebar_model_get_project(self->model)) == 0)
		gtk_widget_add_css_class(tile, "selected");
	if (project != NULL)
	{
		const gchar *state = ai_gui_session_state_label(project->state);

		tip = g_strdup_printf("%s\n%s\n%u %s%s%s", project->label, project->path, project->n_sessions,
			ngettext_gui("session", "sessions", project->n_sessions),
			state != NULL ? " · " : "", state != NULL ? _(state) : "");
	}
	else
		tip = g_strdup(_("All projects"));
	gtk_widget_set_tooltip_text(tile, tip);
	gtk_accessible_update_property(GTK_ACCESSIBLE(tile), GTK_ACCESSIBLE_PROPERTY_LABEL, tip, -1);
	g_object_set_data_full(G_OBJECT(tile), "ai-project", g_strdup(path), g_free);
	g_signal_connect(tile, "clicked", G_CALLBACK(on_tile_clicked), self);
	if (project != NULL)
	{
		GtkDragSource *drag = gtk_drag_source_new();
		GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_STRING, GDK_ACTION_COPY);

		g_signal_connect(drag, "prepare", G_CALLBACK(on_drag_prepare), self);
		gtk_widget_add_controller(tile, GTK_EVENT_CONTROLLER(drag));
		g_signal_connect(drop, "drop", G_CALLBACK(on_drop), self);
		g_signal_connect(drop, "enter", G_CALLBACK(on_drop_enter), self);
		g_signal_connect(drop, "leave", G_CALLBACK(on_drop_leave), self);
		gtk_widget_add_controller(tile, GTK_EVENT_CONTROLLER(drop));
	}
	return tile;
}

static void
rail_rebuild(AiGuiRail *self)
{
	g_autoptr(GPtrArray) projects = ai_gui_sidebar_model_dup_projects(self->model);
	g_autoptr(GString) shape = g_string_new(ai_gui_sidebar_model_get_project(self->model));
	GtkWidget *child;
	guint waiting = 0;
	guint unread = 0;
	guint i;

	for (i = 0; i < projects->len; i++)
	{
		const AiGuiProject *project = g_ptr_array_index(projects, i);

		unread += project->n_unread;
		if (project->state == AI_GUI_SESSION_WAITING)
			waiting++;
		g_string_append_printf(shape, "|%s %u %u %d", project->path, project->n_sessions, project->n_unread,
			(gint)project->state);
	}
	/* Nothing in it changed: the tile under the pointer stays. */
	if (g_strcmp0(g_object_get_data(G_OBJECT(self), "ai-shape"), shape->str) == 0)
		return;
	g_object_set_data_full(G_OBJECT(self), "ai-shape", g_strdup(shape->str), g_free);
	while ((child = gtk_widget_get_first_child(self->list)) != NULL)
		gtk_box_remove(GTK_BOX(self->list), child);
	gtk_box_append(GTK_BOX(self->list), build_tile(self, NULL, waiting, unread));
	for (i = 0; i < projects->len; i++)
		gtk_box_append(GTK_BOX(self->list), build_tile(self, g_ptr_array_index(projects, i), 0, 0));
}

static void
on_model_changed(AiGuiSidebarModel *model, gpointer user_data)
{
	rail_rebuild(user_data);
}

static GtkWidget *
rail_button(AiGuiRail *self, const gchar *icon, const gchar *action, const gchar *text)
{
	GtkWidget *button = ai_gui_keys_icon_button(self->keys, icon, action, text);

	gtk_widget_set_halign(button, GTK_ALIGN_CENTER);
	return button;
}

GtkWidget *
ai_gui_rail_new(AiGuiSidebarModel *model, AiGuiKeys *keys)
{
	AiGuiRail *self = g_object_new(AI_GUI_TYPE_RAIL, NULL);
	GtkWidget *scroller = gtk_scrolled_window_new();

	self->model = g_object_ref(model);
	self->keys = keys;
	self->list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), self->list);
	gtk_widget_set_vexpand(scroller, TRUE);
	gtk_box_append(GTK_BOX(self->box), scroller);
	gtk_box_append(GTK_BOX(self->box), rail_button(self, "list-add-symbolic", "open-project",
		_("Open a directory as a project")));
	gtk_box_append(GTK_BOX(self->box), rail_button(self, "go-home-symbolic", "dashboard", _("Dashboard")));
	gtk_box_append(GTK_BOX(self->box), rail_button(self, "system-search-symbolic", "search-sessions",
		_("Search every session")));
	gtk_box_append(GTK_BOX(self->box), rail_button(self, "emblem-system-symbolic", "preferences", _("Settings")));
	g_signal_connect(model, "changed", G_CALLBACK(on_model_changed), self);
	rail_rebuild(self);
	return GTK_WIDGET(self);
}

static void
ai_gui_rail_dispose(GObject *object)
{
	AiGuiRail *self = AI_GUI_RAIL(object);

	if (self->model != NULL)
		g_signal_handlers_disconnect_by_data(self->model, self);
	g_clear_object(&self->model);
	g_clear_pointer(&self->box, gtk_widget_unparent);
	G_OBJECT_CLASS(ai_gui_rail_parent_class)->dispose(object);
}

static void
ai_gui_rail_class_init(AiGuiRailClass *klass)
{
	GType type = G_TYPE_FROM_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_rail_dispose;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(GTK_WIDGET_CLASS(klass), "ai-rail");
	gtk_widget_class_set_accessible_role(GTK_WIDGET_CLASS(klass), GTK_ACCESSIBLE_ROLE_NAVIGATION);
	signals[SIGNAL_SELECTED] = g_signal_new("project-selected", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_PROJECT_DROPPED] = g_signal_new("project-dropped", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL,
		NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
	signals[SIGNAL_SESSION_DROPPED] = g_signal_new("session-dropped", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL,
		NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
}

static void
ai_gui_rail_init(AiGuiRail *self)
{
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));
	gtk_accessible_update_property(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Projects"), -1);
}
