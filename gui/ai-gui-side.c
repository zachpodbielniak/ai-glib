/*
 * ai-gui-side.c - The right-hand side: panels in tabs
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-hooks.h"
#include "ai-gui-i18n.h"
#include "ai-gui-side.h"

#define SIDE_CLOSED_MAX (10)

typedef struct
{
	const AiGuiPanelClass *klass;
	gchar                 *argument;
} SidePanel;

struct _AiGuiSide
{
	GtkWidget parent_instance;

	AiGuiWindow  *window;    /* borrowed: it holds this */
	AiGuiKeys    *keys;
	AiGuiSession *session;
	GtkWidget    *box;
	GtkWidget    *stack;
	AdwTabView   *tabs;
	GtkWidget    *kinds;     /* what can be opened, when nothing is */
	GPtrArray    *closed;    /* "id argument", newest last */
};

G_DEFINE_FINAL_TYPE(AiGuiSide, ai_gui_side, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
side_panel_free(gpointer data)
{
	SidePanel *panel = data;

	g_free(panel->argument);
	g_free(panel);
}

static SidePanel *
panel_of(GtkWidget *child)
{
	return g_object_get_data(G_OBJECT(child), "ai-side-panel");
}

static gchar *
panel_line(SidePanel *panel)
{
	return panel->argument != NULL
		? g_strdup_printf("%s %s", panel->klass->id, panel->argument)
		: g_strdup(panel->klass->id);
}

static void
side_changed(AiGuiSide *self)
{
	gtk_stack_set_visible_child_name(GTK_STACK(self->stack),
		adw_tab_view_get_n_pages(self->tabs) > 0 ? "tabs" : "empty");
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* Each panel in front hears about the session, the others when they come
 * to the front: a hidden diff has no business reading a repository. */
static void
tell_session(AiGuiSide *self, GtkWidget *child)
{
	SidePanel *panel = panel_of(child);

	if (panel == NULL || panel->klass->set_session == NULL)
		return;
	if (g_object_get_data(G_OBJECT(child), "ai-side-told") == self->session &&
		g_object_get_data(G_OBJECT(child), "ai-side-ready") != NULL)
		return;
	g_object_set_data(G_OBJECT(child), "ai-side-ready", GINT_TO_POINTER(TRUE));
	/* only ever compared, never followed */
	g_object_set_data(G_OBJECT(child), "ai-side-told", self->session);
	panel->klass->set_session(child, self->session);
}

static void
on_selected(AdwTabView *tabs, GParamSpec *pspec, gpointer user_data)
{
	AiGuiSide *self = user_data;
	AdwTabPage *page = adw_tab_view_get_selected_page(tabs);

	if (page != NULL)
		tell_session(self, adw_tab_page_get_child(page));
	side_changed(self);
}

/* Files with words in them that are nowhere else. */
AdwDialog *
ai_gui_unsaved_dialog_new(gchar **paths, const gchar *what, const gchar *yes)
{
	g_autoptr(GString) body = g_string_new(NULL);
	AdwDialog *dialog;
	guint i;

	for (i = 0; paths[i] != NULL && i < 8; i++)
	{
		g_autofree gchar *name = g_path_get_basename(paths[i]);

		g_string_append_printf(body, "%s\n", name);
	}
	if (paths[i] != NULL)
		g_string_append(body, "…\n");
	g_string_append_printf(body, "\n%s", what);
	dialog = adw_alert_dialog_new(_("Not saved"), body->str);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "keep", _("Keep it open"), "close", yes, NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "close", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "keep");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "keep");
	return dialog;
}

static void
close_page(AiGuiSide *self, AdwTabPage *page, gboolean yes)
{
	SidePanel *panel = panel_of(adw_tab_page_get_child(page));

	if (yes && panel != NULL)
	{
		g_ptr_array_add(self->closed, panel_line(panel));
		if (self->closed->len > SIDE_CLOSED_MAX)
			g_ptr_array_remove_index(self->closed, 0);
	}
	adw_tab_view_close_page_finish(self->tabs, page, yes);
	side_changed(self);
}

static void
on_close_answer(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSide) self = user_data;
	AdwTabPage *page = g_object_get_data(source, "ai-page");
	gboolean yes = g_strcmp0(adw_alert_dialog_choose_finish(ADW_ALERT_DIALOG(source), result), "close") == 0;

	if (self->tabs != NULL)
		close_page(self, page, yes);
}

static gboolean
on_close_page(AdwTabView *tabs, AdwTabPage *page, gpointer user_data)
{
	AiGuiSide *self = user_data;
	g_auto(GStrv) unsaved = ai_gui_files_dup_unsaved != NULL
		? ai_gui_files_dup_unsaved(adw_tab_page_get_child(page)) : NULL;

	if (unsaved != NULL && unsaved[0] != NULL)
	{
		AdwDialog *dialog = ai_gui_unsaved_dialog_new(unsaved,
			_("What was typed is kept as long as this window is open. Opening the file again shows it."), _("Close the panel"));

		g_object_set_data_full(G_OBJECT(dialog), "ai-page", g_object_ref(page), g_object_unref);
		adw_alert_dialog_choose(ADW_ALERT_DIALOG(dialog), GTK_WIDGET(self), NULL, on_close_answer, g_object_ref(self));
		return GDK_EVENT_STOP;
	}
	close_page(self, page, TRUE);
	return GDK_EVENT_STOP;
}

static AdwTabPage *
find_page(AiGuiSide *self, const AiGuiPanelClass *klass, const gchar *argument)
{
	gint n = adw_tab_view_get_n_pages(self->tabs);
	gint i;

	for (i = 0; i < n; i++)
	{
		AdwTabPage *page = adw_tab_view_get_nth_page(self->tabs, i);
		SidePanel *panel = panel_of(adw_tab_page_get_child(page));

		if (panel != NULL && panel->klass == klass &&
			(!klass->several || g_strcmp0(panel->argument, argument) == 0))
			return page;
	}
	return NULL;
}

gboolean
ai_gui_side_open(AiGuiSide *self, const gchar *id, const gchar *argument)
{
	const AiGuiPanelClass *klass = ai_gui_panel_find(id);
	AdwTabPage *page;
	AdwTabPage *old;
	SidePanel *panel;
	GtkWidget *child;
	g_autoptr(GIcon) icon = NULL;
	gint position = -1;

	g_return_val_if_fail(AI_GUI_IS_SIDE(self), FALSE);

	if (klass == NULL)
		return FALSE;
	if (argument != NULL && *argument == '\0')
		argument = NULL;
	old = find_page(self, klass, argument);
	if (old != NULL && (argument == NULL ||
		g_strcmp0(panel_of(adw_tab_page_get_child(old))->argument, argument) == 0))
	{
		adw_tab_view_set_selected_page(self->tabs, old);
		side_changed(self);
		return TRUE;
	}

	child = klass->create(self->window, argument);
	g_return_val_if_fail(GTK_IS_WIDGET(child), FALSE);
	panel = g_new0(SidePanel, 1);
	panel->klass = klass;
	panel->argument = g_strdup(argument);
	g_object_set_data_full(G_OBJECT(child), "ai-side-panel", panel, side_panel_free);

	/* another argument for the only one of its kind takes its place */
	if (old != NULL)
		position = adw_tab_view_get_page_position(self->tabs, old);
	page = position >= 0 ? adw_tab_view_insert(self->tabs, child, position)
		: adw_tab_view_append(self->tabs, child);
	adw_tab_page_set_title(page, _(klass->title));
	icon = g_themed_icon_new(klass->icon);
	adw_tab_page_set_icon(page, icon);
	if (old != NULL)
	{
		adw_tab_view_close_page(self->tabs, old);
		g_ptr_array_set_size(self->closed, self->closed->len - 1);
	}
	adw_tab_view_set_selected_page(self->tabs, page);
	tell_session(self, child);
	side_changed(self);
	return TRUE;
}

static AdwTabPage *
page_with(AiGuiSide *self, GtkWidget *widget)
{
	gint n = adw_tab_view_get_n_pages(self->tabs);
	gint i;

	for (i = 0; i < n; i++)
	{
		AdwTabPage *page = adw_tab_view_get_nth_page(self->tabs, i);
		GtkWidget *child = adw_tab_page_get_child(page);

		if (widget == child || gtk_widget_is_ancestor(widget, child))
			return page;
	}
	return NULL;
}

void
ai_gui_side_close(AiGuiSide *self, GtkWidget *panel)
{
	AdwTabPage *page;

	g_return_if_fail(AI_GUI_IS_SIDE(self));

	page = panel != NULL ? page_with(self, panel) : adw_tab_view_get_selected_page(self->tabs);
	if (page != NULL)
		adw_tab_view_close_page(self->tabs, page);
}

static gboolean
open_line(AiGuiSide *self, const gchar *line)
{
	g_auto(GStrv) parts = g_strsplit(line, " ", 2);

	return parts[0] != NULL && ai_gui_side_open(self, parts[0], parts[1]);
}

gboolean
ai_gui_side_reopen(AiGuiSide *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDE(self), FALSE);

	while (self->closed->len > 0)
	{
		g_autofree gchar *line = g_strdup(g_ptr_array_index(self->closed, self->closed->len - 1));

		g_ptr_array_set_size(self->closed, self->closed->len - 1);
		if (open_line(self, line))
			return TRUE;
	}
	return FALSE;
}

void
ai_gui_side_set_panel_title(AiGuiSide *self, GtkWidget *panel, const gchar *title)
{
	AdwTabPage *page;

	g_return_if_fail(AI_GUI_IS_SIDE(self));

	page = page_with(self, panel);
	if (page == NULL)
		return;
	if (title != NULL)
		adw_tab_page_set_title(page, title);
	side_changed(self);
}

void
ai_gui_side_set_session(AiGuiSide *self, AiGuiSession *session)
{
	AdwTabPage *page;
	gint n;
	gint i;

	g_return_if_fail(AI_GUI_IS_SIDE(self));

	if (!g_set_object(&self->session, session))
		return;
	n = adw_tab_view_get_n_pages(self->tabs);
	for (i = 0; i < n; i++)
		g_object_set_data(G_OBJECT(adw_tab_page_get_child(adw_tab_view_get_nth_page(self->tabs, i))),
			"ai-side-ready", NULL);
	page = adw_tab_view_get_selected_page(self->tabs);
	if (page != NULL)
		tell_session(self, adw_tab_page_get_child(page));
}

guint
ai_gui_side_get_n_panels(AiGuiSide *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDE(self), 0);
	return (guint)adw_tab_view_get_n_pages(self->tabs);
}

const gchar *
ai_gui_side_get_current(AiGuiSide *self)
{
	AdwTabPage *page;
	SidePanel *panel;

	g_return_val_if_fail(AI_GUI_IS_SIDE(self), NULL);

	page = adw_tab_view_get_selected_page(self->tabs);
	panel = page != NULL ? panel_of(adw_tab_page_get_child(page)) : NULL;
	return panel != NULL ? panel->klass->id : NULL;
}

gboolean
ai_gui_side_contains(AiGuiSide *self, GtkWidget *widget)
{
	g_return_val_if_fail(AI_GUI_IS_SIDE(self), FALSE);
	return widget != NULL && page_with(self, widget) != NULL;
}

gboolean
ai_gui_side_key(AiGuiSide *self, const gchar *key)
{
	AdwTabPage *page;
	SidePanel *panel;

	g_return_val_if_fail(AI_GUI_IS_SIDE(self), FALSE);

	page = adw_tab_view_get_selected_page(self->tabs);
	panel = page != NULL ? panel_of(adw_tab_page_get_child(page)) : NULL;
	return panel != NULL && panel->klass->key != NULL &&
		panel->klass->key(adw_tab_page_get_child(page), key);
}

void
ai_gui_side_focus(AiGuiSide *self)
{
	AdwTabPage *page;

	g_return_if_fail(AI_GUI_IS_SIDE(self));

	page = adw_tab_view_get_selected_page(self->tabs);
	if (page != NULL)
		gtk_widget_child_focus(adw_tab_page_get_child(page), GTK_DIR_TAB_FORWARD);
	else
		gtk_widget_child_focus(GTK_WIDGET(self), GTK_DIR_TAB_FORWARD);
}

gchar **
ai_gui_side_dup_state(AiGuiSide *self)
{
	GPtrArray *lines = g_ptr_array_new();
	AdwTabPage *selected;
	gint n;
	gint i;

	g_return_val_if_fail(AI_GUI_IS_SIDE(self), NULL);

	selected = adw_tab_view_get_selected_page(self->tabs);
	n = adw_tab_view_get_n_pages(self->tabs);
	for (i = 0; i < n; i++)
	{
		AdwTabPage *page = adw_tab_view_get_nth_page(self->tabs, i);
		SidePanel *panel = panel_of(adw_tab_page_get_child(page));
		g_autofree gchar *line = NULL;

		if (panel == NULL)
			continue;
		line = panel_line(panel);
		g_ptr_array_add(lines, g_strconcat(page == selected ? "*" : "", line, NULL));
	}
	g_ptr_array_add(lines, NULL);
	return (gchar **)g_ptr_array_free(lines, FALSE);
}

void
ai_gui_side_restore_state(AiGuiSide *self, const gchar * const *state)
{
	const gchar *front = NULL;
	gsize i;

	g_return_if_fail(AI_GUI_IS_SIDE(self));

	for (i = 0; state != NULL && state[i] != NULL; i++)
	{
		const gchar *line = state[i][0] == '*' ? state[i] + 1 : state[i];

		if (state[i][0] == '*')
			front = line;
		open_line(self, line);
	}
	if (front != NULL)
		open_line(self, front);
}

/* ================================================================
 * Building
 * ================================================================ */

static void
on_kind_clicked(GtkButton *button, gpointer user_data)
{
	AiGuiSide *self = user_data;
	const gchar *id = g_object_get_data(G_OBJECT(button), "ai-panel");
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	ai_gui_side_open(self, id, NULL);
	ai_gui_side_focus(self);
}

/* A row for every panel there is, in the order of the table. */
static GtkWidget *
build_kinds(AiGuiSide *self)
{
	const AiGuiPanelClass * const *panels = ai_gui_panel_list();
	GtkWidget *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gsize i;

	for (i = 0; panels[i] != NULL; i++)
	{
		GtkWidget *button = gtk_button_new();
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *label = gtk_label_new(_(panels[i]->title));

		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_widget_set_hexpand(label, TRUE);
		gtk_box_append(GTK_BOX(row), gtk_image_new_from_icon_name(panels[i]->icon));
		gtk_box_append(GTK_BOX(row), label);
		if (panels[i]->action != NULL)
		{
			g_autofree gchar *where = ai_keymap_where_is(ai_gui_keys_get_keymap(self->keys), panels[i]->action);
			g_autofree gchar *shown = where != NULL ? ai_key_sequence_describe(where) : NULL;

			if (shown != NULL)
			{
				GtkWidget *key = gtk_label_new(shown);

				gtk_widget_add_css_class(key, "ai-key");
				gtk_box_append(GTK_BOX(row), key);
			}
		}
		gtk_button_set_child(GTK_BUTTON(button), row);
		gtk_widget_add_css_class(button, "flat");
		gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, _(panels[i]->title), -1);
		g_object_set_data(G_OBJECT(button), "ai-panel", (gpointer)panels[i]->id);
		g_signal_connect(button, "clicked", G_CALLBACK(on_kind_clicked), self);
		gtk_box_append(GTK_BOX(list), button);
	}
	return list;
}

static void
on_add_popover(GtkMenuButton *button, gpointer user_data)
{
	AiGuiSide *self = user_data;
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *list = build_kinds(self);

	gtk_widget_set_size_request(list, 220, -1);
	gtk_popover_set_child(GTK_POPOVER(popover), list);
	gtk_menu_button_set_popover(button, popover);
}

GtkWidget *
ai_gui_side_new(AiGuiWindow *window, AiGuiKeys *keys)
{
	AiGuiSide *self = g_object_new(AI_GUI_TYPE_SIDE, NULL);
	GtkWidget *bar = GTK_WIDGET(adw_tab_bar_new());
	GtkWidget *add = gtk_menu_button_new();
	GtkWidget *close;
	GtkWidget *ends = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *title = gtk_label_new(_("Open a panel"));
	GtkWidget *scroller = gtk_scrolled_window_new();
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

	self->window = window;
	self->keys = keys;

	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(add), "list-add-symbolic");
	gtk_widget_add_css_class(add, "flat");
	gtk_widget_set_tooltip_text(add, _("Open another panel"));
	gtk_accessible_update_property(GTK_ACCESSIBLE(add), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Open another panel"), -1);
	gtk_menu_button_set_create_popup_func(GTK_MENU_BUTTON(add), on_add_popover, self, NULL);
	close = ai_gui_keys_icon_button(keys, "window-close-symbolic", "toggle-panel", _("Hide the panel"));
	gtk_box_append(GTK_BOX(ends), add);
	gtk_box_append(GTK_BOX(ends), close);

	adw_tab_bar_set_view(ADW_TAB_BAR(bar), self->tabs);
	adw_tab_bar_set_autohide(ADW_TAB_BAR(bar), FALSE);
	adw_tab_bar_set_expand_tabs(ADW_TAB_BAR(bar), FALSE);
	adw_tab_bar_set_end_action_widget(ADW_TAB_BAR(bar), ends);
	gtk_widget_add_css_class(bar, "inline");
	gtk_widget_set_vexpand(GTK_WIDGET(self->tabs), TRUE);
	gtk_box_append(GTK_BOX(page), bar);
	gtk_box_append(GTK_BOX(page), GTK_WIDGET(self->tabs));
	gtk_stack_add_named(GTK_STACK(self->stack), page, "tabs");

	gtk_widget_add_css_class(title, "heading");
	gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
	gtk_widget_set_hexpand(title, TRUE);
	gtk_box_append(GTK_BOX(top), title);
	gtk_box_append(GTK_BOX(top), ai_gui_keys_icon_button(keys, "window-close-symbolic", "toggle-panel", _("Hide the panel")));
	gtk_box_append(GTK_BOX(empty), top);
	self->kinds = build_kinds(self);
	gtk_box_append(GTK_BOX(empty), self->kinds);
	gtk_widget_add_css_class(empty, "ai-side-empty");
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), empty);
	gtk_stack_add_named(GTK_STACK(self->stack), scroller, "empty");
	side_changed(self);
	return GTK_WIDGET(self);
}

static void
ai_gui_side_dispose(GObject *object)
{
	AiGuiSide *self = AI_GUI_SIDE(object);

	if (self->tabs != NULL)
		g_signal_handlers_disconnect_by_data(self->tabs, self);
	g_clear_object(&self->tabs);
	g_clear_pointer(&self->box, gtk_widget_unparent);
	g_clear_object(&self->session);
	g_clear_pointer(&self->closed, g_ptr_array_unref);
	G_OBJECT_CLASS(ai_gui_side_parent_class)->dispose(object);
}

static void
ai_gui_side_class_init(AiGuiSideClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = ai_gui_side_dispose;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(GTK_WIDGET_CLASS(klass), "ai-side");
	gtk_widget_class_set_accessible_role(GTK_WIDGET_CLASS(klass), GTK_ACCESSIBLE_ROLE_REGION);
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_gui_side_init(AiGuiSide *self)
{
	self->closed = g_ptr_array_new_with_free_func(g_free);
	self->tabs = g_object_ref_sink(ADW_TAB_VIEW(adw_tab_view_new()));
	/* its own Ctrl+Tab and friends: the keymap has the keys here */
	adw_tab_view_remove_shortcuts(self->tabs, ADW_TAB_VIEW_SHORTCUT_ALL_SHORTCUTS);
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	self->stack = gtk_stack_new();
	gtk_widget_set_vexpand(self->stack, TRUE);
	gtk_box_append(GTK_BOX(self->box), self->stack);
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));
	g_signal_connect(self->tabs, "notify::selected-page", G_CALLBACK(on_selected), self);
	g_signal_connect(self->tabs, "close-page", G_CALLBACK(on_close_page), self);
}
