/*
 * ai-gui-smoke.c - What a headless run asks the window
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * tests/gui/ types real keys through the compositor and looks at the
 * answers given here.  Nothing of it exists unless both variables are
 * set, and nothing in it can do what a key could not, but save a picture.
 */

#include "ai-gui-keys.h"
#include "ai-gui-panel.h"
#include "ai-gui-smoke.h"

#define SMOKE_PATH "/org/copyleft/AiGlib/Smoke"

static const gchar SMOKE_XML[] =
	"<node><interface name='org.copyleft.AiGlib.Smoke'>"
	"<method name='State'><arg type='s' direction='out'/></method>"
	"<method name='Run'><arg type='s' direction='in'/><arg type='b' direction='out'/></method>"
	"<method name='Resize'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
	"<method name='Screenshot'><arg type='s' direction='in'/><arg type='b' direction='out'/></method>"
	"<method name='Click'><arg type='s' direction='in'/><arg type='b' direction='out'/></method>"
	"<method name='Audit'><arg type='as' direction='out'/></method>"
	"</interface></node>";

static AiGuiWindow *
smoke_window(GtkApplication *app)
{
	GList *windows = gtk_application_get_windows(app);
	GtkWindow *active = gtk_application_get_active_window(app);

	if (active != NULL && AI_GUI_IS_WINDOW(active))
		return AI_GUI_WINDOW(active);
	for (; windows != NULL; windows = windows->next)
		if (AI_GUI_IS_WINDOW(windows->data))
			return AI_GUI_WINDOW(windows->data);
	return NULL;
}

static void
add_string(JsonBuilder *builder, const gchar *name, const gchar *value)
{
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value != NULL ? value : "");
}

static gchar *
smoke_state(AiGuiWindow *window)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	AiMinibuffer *mb = ai_gui_window_get_minibuffer(window);
	AiGuiKeys *keys = ai_gui_window_get_keys(window);
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(window));
	AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
	g_autoptr(GEnumClass) states = g_type_class_ref(AI_TYPE_MINIBUFFER_STATE);
	GEnumValue *value = g_enum_get_value(states, ai_minibuffer_get_state(mb));
	gint selected = ai_minibuffer_get_selected(mb);

	json_builder_begin_object(builder);
	add_string(builder, "minibuffer", value != NULL ? value->value_nick : "");
	add_string(builder, "prompt", ai_minibuffer_get_prompt(mb));
	add_string(builder, "input", ai_minibuffer_get_input(mb));
	add_string(builder, "message", ai_minibuffer_get_message(mb));
	add_string(builder, "sequence", ai_minibuffer_get_sequence(mb));
	json_builder_set_member_name(builder, "matches");
	json_builder_add_int_value(builder, ai_minibuffer_get_n_matches(mb));
	add_string(builder, "selected", selected >= 0
		? ai_candidate_get_label(ai_minibuffer_get_match(mb, (guint)selected)) : "");
	add_string(builder, "profile", ai_keymap_profile_to_string(ai_keymap_get_profile(ai_gui_keys_get_keymap(keys))));
	json_builder_set_member_name(builder, "typing");
	json_builder_add_boolean_value(builder, ai_gui_keys_is_typing(keys));
	add_string(builder, "focus", focus != NULL ? G_OBJECT_TYPE_NAME(focus) : "");
	add_string(builder, "dialog", dialog != NULL ? adw_dialog_get_title(dialog) : "");
	json_builder_set_member_name(builder, "has-dialog");
	json_builder_add_boolean_value(builder, dialog != NULL);
	json_builder_set_member_name(builder, "width");
	json_builder_add_int_value(builder, gtk_widget_get_width(GTK_WIDGET(window)));
	json_builder_set_member_name(builder, "height");
	json_builder_add_int_value(builder, gtk_widget_get_height(GTK_WIDGET(window)));
	json_builder_set_member_name(builder, "windows");
	json_builder_add_int_value(builder, g_list_length(gtk_application_get_windows(gtk_window_get_application(GTK_WINDOW(window)))));
	ai_gui_window_describe(window, builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	return json_generator_to_data(generator, NULL);
}

static gboolean
smoke_screenshot(GtkWidget *window, const gchar *path)
{
	g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new(window);
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	GtkSnapshot *snapshot = gtk_snapshot_new();
	graphene_rect_t bounds;
	gint width = gtk_widget_get_width(window);
	gint height = gtk_widget_get_height(window);

	gdk_paintable_snapshot(paintable, GDK_SNAPSHOT(snapshot), width, height);
	node = gtk_snapshot_free_to_node(snapshot);
	if (node == NULL)
		return FALSE;
	graphene_rect_init(&bounds, 0.0f, 0.0f, (gfloat)width, (gfloat)height);
	texture = gsk_renderer_render_texture(gtk_native_get_renderer(GTK_NATIVE(window)), node, &bounds);
	return gdk_texture_save_to_png(texture, path);
}

/* What a screen reader would call @widget, as far as GTK lets us ask. */
static gboolean
has_name(GtkWidget *widget)
{
	GtkWidget *child;
	const gchar *tooltip = gtk_widget_get_tooltip_text(widget);

	if (tooltip != NULL && *tooltip != '\0')
		return TRUE;
	if (GTK_IS_LABEL(widget) && gtk_widget_get_visible(widget))
		return *gtk_label_get_text(GTK_LABEL(widget)) != '\0';
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		if (has_name(child))
			return TRUE;
	return FALSE;
}

/* Everything that can be pressed and says nothing about what it does,
 * and everything that lies outside the window. */
static void
audit(GtkWidget *root, GtkWidget *widget, GPtrArray *found)
{
	GtkWidget *child;

	/* the toolkit's own parts have the toolkit's own names */
	if (!gtk_widget_get_mapped(widget) || GTK_IS_WINDOW_CONTROLS(widget) || GTK_IS_SPIN_BUTTON(widget) ||
		g_str_equal(G_OBJECT_TYPE_NAME(widget), "AdwSheetControls") ||
		g_str_equal(G_OBJECT_TYPE_NAME(widget), "AdwBackButton"))
		return;
	if ((GTK_IS_BUTTON(widget) || GTK_IS_MENU_BUTTON(widget)) &&
		gtk_widget_get_parent(widget) != NULL && !GTK_IS_MENU_BUTTON(gtk_widget_get_parent(widget)) &&
		!ADW_IS_TAB_BAR(gtk_widget_get_ancestor(widget, ADW_TYPE_TAB_BAR)) && !has_name(widget))
	{
		GtkWidget *parent = gtk_widget_get_parent(widget);

		g_ptr_array_add(found, g_strdup_printf("unnamed %s in %s (%s)", G_OBJECT_TYPE_NAME(widget),
			parent != NULL ? G_OBJECT_TYPE_NAME(parent) : "-",
			GTK_IS_BUTTON(widget) && gtk_button_get_icon_name(GTK_BUTTON(widget)) != NULL
				? gtk_button_get_icon_name(GTK_BUTTON(widget)) : ""));
	}
	if (GTK_IS_BUTTON(widget))
	{
		graphene_rect_t bounds;

		if (gtk_widget_compute_bounds(widget, root, &bounds) &&
			(bounds.origin.x < -1.0f ||
			 bounds.origin.x + bounds.size.width > (gfloat)gtk_widget_get_width(root) + 1.0f) &&
			gtk_widget_get_ancestor(widget, GTK_TYPE_SCROLLED_WINDOW) == NULL)
			g_ptr_array_add(found, g_strdup_printf("outside: %s \"%s\" at %.0f+%.0f",
				G_OBJECT_TYPE_NAME(widget),
				gtk_widget_get_tooltip_text(widget) != NULL ? gtk_widget_get_tooltip_text(widget) : "",
				bounds.origin.x, bounds.size.width));
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		audit(root, child, found);
}

/* The mapped button whose tooltip or label begins with @text. */
static GtkWidget *
find_button(GtkWidget *widget, const gchar *text)
{
	GtkWidget *child;

	if (!gtk_widget_get_mapped(widget))
		return NULL;
	if (GTK_IS_BUTTON(widget))
	{
		const gchar *tooltip = gtk_widget_get_tooltip_text(widget);
		const gchar *label = gtk_button_get_label(GTK_BUTTON(widget));

		if ((tooltip != NULL && g_str_has_prefix(tooltip, text)) ||
			(label != NULL && g_str_has_prefix(label, text)))
			return widget;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = find_button(child, text);

		if (found != NULL)
			return found;
	}
	return NULL;
}

static void
on_call(GDBusConnection *bus, const gchar *sender, const gchar *path, const gchar *interface, const gchar *method, GVariant *parameters, GDBusMethodInvocation *invocation, gpointer user_data)
{
	GtkApplication *app = user_data;
	AiGuiWindow *window = smoke_window(app);
	const gchar *text = NULL;

	if (window == NULL)
	{
		g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no window");
		return;
	}
	if (g_strcmp0(method, "State") == 0)
	{
		g_autofree gchar *state = smoke_state(window);

		g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", state));
	}
	else if (g_strcmp0(method, "Run") == 0)
	{
		g_variant_get(parameters, "(&s)", &text);
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)",
			ai_actions_run(ai_gui_window_get_actions(window), text)));
	}
	else if (g_strcmp0(method, "Resize") == 0)
	{
		gint width = 0;
		gint height = 0;

		g_variant_get(parameters, "(ii)", &width, &height);
		gtk_window_unmaximize(GTK_WINDOW(window));
		gtk_window_set_default_size(GTK_WINDOW(window), width, height);
		g_dbus_method_invocation_return_value(invocation, NULL);
	}
	else if (g_strcmp0(method, "Screenshot") == 0)
	{
		g_variant_get(parameters, "(&s)", &text);
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)",
			smoke_screenshot(GTK_WIDGET(window), text)));
	}
	else if (g_strcmp0(method, "Click") == 0)
	{
		GtkWidget *button;

		g_variant_get(parameters, "(&s)", &text);
		button = find_button(GTK_WIDGET(window), text);
		if (button != NULL)
			g_signal_emit_by_name(button, "clicked");
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", button != NULL));
	}
	else
	{
		g_autoptr(GPtrArray) found = g_ptr_array_new_with_free_func(g_free);

		audit(GTK_WIDGET(window), GTK_WIDGET(window), found);
		g_ptr_array_add(found, NULL);
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(^as)", found->pdata));
	}
}

void
ai_gui_smoke_start(GtkApplication *app)
{
	static const GDBusInterfaceVTable table = { on_call, NULL, NULL, { NULL } };
	static gboolean started = FALSE;
	g_autoptr(GDBusNodeInfo) info = NULL;
	GDBusConnection *bus;

	if (started || g_strcmp0(g_getenv("AI_GUI_HEADLESS"), "1") != 0 || g_strcmp0(g_getenv("AI_GUI_SMOKE"), "1") != 0)
		return;
	bus = g_application_get_dbus_connection(G_APPLICATION(app));
	if (bus == NULL)
		return;
	started = TRUE;
	info = g_dbus_node_info_new_for_xml(SMOKE_XML, NULL);
	g_dbus_connection_register_object(bus, SMOKE_PATH, info->interfaces[0], &table, app, NULL, NULL);
}
