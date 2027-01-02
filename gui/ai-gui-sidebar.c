/*
 * ai-gui-sidebar.c - The session list
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Draws gui/ai-gui-sidebar-model.c: what is in it, in which order and
 * under which heading is decided there. A row is two lines: what it is
 * called and when it was last touched; then what it is doing, or what was
 * said last.
 */

#include <string.h>

#include "ai-gui-hooks.h"
#include "ai-gui-i18n.h"
#include "ai-gui-rail.h"
#include "ai-gui-sidebar.h"

struct _AiGuiSidebar
{
	GtkWidget parent_instance;

	AiGuiSidebarModel *model;
	GtkMultiSelection *selection;
	GtkWidget         *box;
	GtkWidget         *search;
	GtkWidget         *stack;
	GtkWidget         *list;
	GtkWidget         *empty;
	GHashTable        *bound;       /* AiGuiSession to SidebarRow */
	AiGuiSession      *current;     /* what is on screen in the window */
	gboolean           selecting;   /* not the person's doing */
};

G_DEFINE_FINAL_TYPE(AiGuiSidebar, ai_gui_sidebar, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_CHOSEN,
	SIGNAL_TOGGLED,
	SIGNAL_MENU,
	SIGNAL_DROPPED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* The widgets of one list item, a heading's and a session's. */
typedef struct
{
	AiGuiSidebar *sidebar;     /* borrowed */
	GtkListItem  *item;        /* borrowed */
	AiGuiSession *session;
	gchar        *key;
	gulong        notify_id;

	GtkWidget *root;
	GtkWidget *heading;
	GtkWidget *arrow;
	GtkWidget *name;
	GtkWidget *count;

	GtkWidget *row;
	GtkWidget *dot;
	GtkWidget *title;
	GtkWidget *title_box;
	GtkWidget *edit;
	GtkWidget *time;
	GtkWidget *detail;
	GtkWidget *pin;
	GtkWidget *loops;
	GtkWidget *outside;
	GtkWidget *branch;
	GtkWidget *queued;
} SidebarRow;

const gchar *
ai_gui_sidebar_css(void)
{
	return
	"ai-sidebar { background: @sidebar_bg_color; color: @sidebar_fg_color; }\n"
	"ai-sidebar searchbar > revealer > box { padding: 0; }\n"
	".ai-sidebar-search { margin: 2px 8px 6px 8px; min-height: 30px; border-radius: 9px; }\n"
	".ai-sidebar-list { background: transparent; padding: 0 6px 12px 6px; }\n"
	".ai-sidebar-list > row { padding: 0; margin: 1px 0; border-radius: 10px; background: none; }\n"
	".ai-sidebar-list > row:selected { background: alpha(currentColor, 0.11); color: inherit; }\n"
	".ai-sidebar-list > row:hover:not(:selected) { background: alpha(currentColor, 0.05); }\n"
	".ai-sidebar-list > row.heading, .ai-sidebar-list > row.heading:hover { background: none; }\n"
	".ai-heading { padding: 12px 6px 4px 6px; font-size: 0.86em; font-weight: bold; }\n"
	".ai-heading image { -gtk-icon-size: 12px; opacity: 0.7; transition: -gtk-icon-transform 120ms; }\n"
	".ai-heading.collapsed image { -gtk-icon-transform: rotate(-90deg); }\n"
	".ai-heading .count { opacity: 0.5; font-weight: normal; }\n"
	".ai-session-row { padding: 6px 8px 7px 8px; }\n"
	".ai-compact .ai-session-row { padding: 3px 8px; }\n"
	".ai-session-row .title { font-size: 0.97em; }\n"
	".ai-session-row.unread .title { font-weight: bold; }\n"
	".ai-session-row .time { font-size: 0.78em; opacity: 0.55; }\n"
	".ai-session-row .detail { font-size: 0.84em; opacity: 0.6; }\n"
	".ai-session-row .detail.waiting { color: @warning_color; opacity: 1; }\n"
	".ai-session-row .detail.failed { color: @error_color; opacity: 1; }\n"
	".ai-session-row .detail.working { color: @accent_color; opacity: 0.95; }\n"
	".ai-session-row image { -gtk-icon-size: 12px; opacity: 0.5; }\n"
	".ai-session-row .branch { font-size: 0.76em; opacity: 0.55; }\n"
	".ai-session-row.away .title { opacity: 0.6; }\n"
	".ai-card-tip { padding: 4px 2px; }\n"
	".ai-card-tip .title { font-weight: bold; }\n"
	".ai-card-tip .line { font-size: 0.9em; opacity: 0.8; }\n";
}

/* ================================================================
 * One row
 * ================================================================ */

static void
set_class(GtkWidget *widget, const gchar *name, gboolean on)
{
	if (on)
		gtk_widget_add_css_class(widget, name);
	else
		gtk_widget_remove_css_class(widget, name);
}

/* "14:05", "Tue", "3 Jan": short, because every row has one. */
static gchar *
short_time(gint64 unix_time)
{
	g_autoptr(GDateTime) then = NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	gint64 days;

	if (unix_time <= 0)
		return g_strdup("");
	then = g_date_time_new_from_unix_local(unix_time);
	if (then == NULL)
		return g_strdup("");
	if (g_date_time_get_year(then) == g_date_time_get_year(now) &&
		g_date_time_get_day_of_year(then) == g_date_time_get_day_of_year(now))
		return ai_gui_format_clock(then);
	days = g_date_time_difference(now, then) / G_TIME_SPAN_DAY;
	if (days < 6)
		return g_date_time_format(then, "%a");
	if (g_date_time_get_year(then) == g_date_time_get_year(now))
		return ai_gui_format_day(then);
	/* "3 Jan" or "Jan 3": the day's order is the locale's */
	return g_date_time_format(then, "%b %Y");
}

static gchar *
first_line(const gchar *text)
{
	g_autofree gchar *line = NULL;

	if (text == NULL)
		return NULL;
	while (g_ascii_isspace(*text))
		text++;
	line = g_strndup(text, strcspn(text, "\n"));
	return *line != '\0' ? (gchar *)g_steal_pointer(&line) : NULL;
}

static void
row_sync(SidebarRow *row)
{
	AiGuiSession *session = row->session;
	AiGuiSessionState state;
	gboolean unread;
	g_autofree gchar *when = NULL;
	g_autofree gchar *detail = NULL;
	g_autofree gchar *loops = NULL;
	g_autofree gchar *spoken = NULL;
	const gchar *branch;
	const gchar *label;
	guint queued;

	if (session == NULL)
		return;
	state = ai_gui_session_get_state(session);
	unread = ai_gui_session_get_unread(session);
	label = ai_gui_session_state_label(state);
	when = short_time(ai_gui_session_get_updated_at(session));
	gtk_label_set_text(GTK_LABEL(row->title), ai_gui_session_get_title(session));
	gtk_label_set_text(GTK_LABEL(row->time), when);

	switch (state)
	{
		case AI_GUI_SESSION_WAITING:
			detail = ai_gui_session_dup_waiting_text(session);
			if (detail == NULL || *detail == '\0')
			{
				g_free(detail);
				detail = g_strdup(_("Needs you"));
			}
			g_strdelimit(detail, "\n\r\t", ' ');
			break;
		case AI_GUI_SESSION_WORKING:
		{
			const gchar *activity = ai_gui_session_get_activity(session);

			detail = g_strdup(activity != NULL && *activity != '\0' ? activity : _("Working"));
			break;
		}
		case AI_GUI_SESSION_FAILED:
			detail = g_strdup(_("Failed"));
			break;
		case AI_GUI_SESSION_IDLE:
		default:
			detail = first_line(ai_gui_session_get_field(session, "preview"));
			if (detail == NULL)
				detail = g_strdup_printf("%s · %s", ai_gui_session_get_provider_name(session),
					ai_gui_session_get_model(session) != NULL ? ai_gui_session_get_model(session) : _("default"));
			break;
	}
	gtk_label_set_text(GTK_LABEL(row->detail), detail);
	set_class(row->detail, "waiting", state == AI_GUI_SESSION_WAITING);
	set_class(row->detail, "working", state == AI_GUI_SESSION_WORKING);
	set_class(row->detail, "failed", state == AI_GUI_SESSION_FAILED);
	set_class(row->dot, "waiting", state == AI_GUI_SESSION_WAITING);
	set_class(row->dot, "working", state == AI_GUI_SESSION_WORKING);
	set_class(row->dot, "failed", state == AI_GUI_SESSION_FAILED && unread);
	set_class(row->dot, "unread", state == AI_GUI_SESSION_IDLE && unread);
	gtk_widget_set_opacity(row->dot, state != AI_GUI_SESSION_IDLE || unread ? 1.0
		: ai_gui_session_get_open(session) ? 0.55 : 0.0);
	set_class(row->row, "unread", unread);
	set_class(row->row, "away", ai_gui_session_get_lifecycle(session) > AI_THREAD_ACTIVE);

	loops = ai_gui_session_dup_loop_summary(session);
	gtk_widget_set_visible(row->loops, loops != NULL);
	gtk_widget_set_tooltip_text(row->loops, loops);
	gtk_widget_set_visible(row->outside, ai_gui_session_get_external(session));
	queued = ai_gui_session_get_queued(session);
	gtk_widget_set_visible(row->queued, queued > 0);
	if (queued > 0)
	{
		g_autofree gchar *text = g_strdup_printf("+%u", queued);

		gtk_label_set_text(GTK_LABEL(row->queued), text);
	}
	gtk_widget_set_visible(row->pin, ai_gui_session_get_pinned(session));
	/* The main branch is no news in a list. */
	branch = ai_gui_session_get_field(session, "branch");
	if (branch != NULL && (g_str_equal(branch, "main") || g_str_equal(branch, "master") || g_str_equal(branch, "HEAD")))
		branch = NULL;
	gtk_widget_set_visible(row->branch, branch != NULL);
	gtk_label_set_text(GTK_LABEL(row->branch), branch != NULL ? branch : "");

	/* What the marks say, in words. */
	spoken = g_strdup_printf("%s, %s%s%s, %s", ai_gui_session_get_title(session),
		label != NULL ? _(label) : detail, unread ? ", " : "", unread ? _("unread") : "", when);
	gtk_list_item_set_accessible_label(row->item, spoken);
}

static void
on_session_notify(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	row_sync(user_data);
}

/* ---- Renaming in place ---- */

static void
rename_end(SidebarRow *row, gboolean keep)
{
	GtkWidget *edit = row->edit;

	if (edit == NULL)
		return;
	row->edit = NULL;
	if (keep && row->session != NULL)
		ai_gui_session_set_title(row->session, gtk_editable_get_text(GTK_EDITABLE(edit)));
	gtk_box_remove(GTK_BOX(row->title_box), edit);
	gtk_widget_set_visible(row->title, TRUE);
}

static void
on_edit_activate(GtkText *edit, gpointer user_data)
{
	SidebarRow *row = user_data;

	rename_end(row, TRUE);
	gtk_widget_grab_focus(row->sidebar->list);
}

static gboolean
on_edit_key(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
	SidebarRow *row = user_data;

	if (keyval != GDK_KEY_Escape)
		return GDK_EVENT_PROPAGATE;
	rename_end(row, FALSE);
	gtk_widget_grab_focus(row->sidebar->list);
	return GDK_EVENT_STOP;
}

static void
on_edit_left(GtkEventControllerFocus *controller, gpointer user_data)
{
	rename_end(user_data, TRUE);
}

gboolean
ai_gui_sidebar_rename(AiGuiSidebar *self, AiGuiSession *session)
{
	SidebarRow *row;
	GtkEventController *keys;
	GtkEventController *focus;
	gint at;

	g_return_val_if_fail(AI_GUI_IS_SIDEBAR(self), FALSE);

	at = ai_gui_sidebar_model_find(self->model, session);
	if (at < 0 || !gtk_widget_get_mapped(GTK_WIDGET(self)))
		return FALSE;
	gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), (guint)at, GTK_LIST_SCROLL_NONE, NULL);
	row = g_hash_table_lookup(self->bound, session);
	if (row == NULL || row->edit != NULL)
		return FALSE;
	row->edit = gtk_text_new();
	gtk_widget_set_hexpand(row->edit, TRUE);
	gtk_editable_set_text(GTK_EDITABLE(row->edit), ai_gui_session_get_title(session));
	gtk_accessible_update_property(GTK_ACCESSIBLE(row->edit), GTK_ACCESSIBLE_PROPERTY_LABEL, _("New name"), -1);
	g_signal_connect(row->edit, "activate", G_CALLBACK(on_edit_activate), row);
	keys = gtk_event_controller_key_new();
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_edit_key), row);
	gtk_widget_add_controller(row->edit, keys);
	focus = gtk_event_controller_focus_new();
	g_signal_connect(focus, "leave", G_CALLBACK(on_edit_left), row);
	gtk_widget_add_controller(row->edit, focus);
	gtk_widget_set_visible(row->title, FALSE);
	gtk_box_append(GTK_BOX(row->title_box), row->edit);
	gtk_widget_grab_focus(row->edit);
	gtk_editable_select_region(GTK_EDITABLE(row->edit), 0, -1);
	return TRUE;
}

/* ---- The card under the pointer ---- */

static void
card_line(GtkWidget *card, const gchar *text, const gchar *css_class)
{
	GtkWidget *label;

	if (text == NULL || *text == '\0')
		return;
	label = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 46);
	gtk_label_set_lines(GTK_LABEL(label), 3);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(label, css_class);
	gtk_box_append(GTK_BOX(card), label);
}

static gboolean
on_query_card(GtkWidget *widget, gint x, gint y, gboolean keyboard, GtkTooltip *tooltip, gpointer user_data)
{
	SidebarRow *row = user_data;
	AiGuiSession *session = row->session;
	AiThread *thread;
	GtkWidget *card;
	AiPermissionMode mode;
	const gchar *label;
	gint64 input = 0;
	gint64 output = 0;
	gint64 cost = -1;
	g_autofree gchar *what = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *where = NULL;
	g_autofree gchar *used = NULL;
	g_autofree gchar *loops = NULL;

	if (session == NULL)
		return FALSE;
	thread = ai_gui_session_get_thread(session);
	mode = ai_gui_session_get_access_mode(session);
	label = ai_gui_session_state_label(ai_gui_session_get_state(session));
	what = g_strdup_printf("%s · %s%s%s", ai_gui_session_get_provider_name(session),
		ai_gui_session_get_model(session) != NULL ? ai_gui_session_get_model(session) : _("default model"),
		mode != AI_PERMISSION_MODE_DEFAULT ? " · " : "",
		mode != AI_PERMISSION_MODE_DEFAULT ? ai_permission_mode_get_label(mode) : "");
	where = ai_gui_session_get_field(session, "branch") != NULL
		? g_strdup_printf("%s (%s)", ai_gui_session_get_working_directory(session),
			ai_gui_session_get_field(session, "branch"))
		: g_strdup(ai_gui_session_get_working_directory(session));
	when = ai_gui_format_relative_time(ai_gui_session_get_updated_at(session));
	if (ai_thread_get_usage(thread, &input, &output, NULL, NULL, &cost, NULL) > 0)
	{
		g_autofree gchar *money = cost >= 0 ? g_strdup_printf(", $%.2f", (gdouble)cost / 1e6) : g_strdup("");

		g_autofree gchar *in = g_strdup_printf("%" G_GINT64_FORMAT, input);
		g_autofree gchar *out = g_strdup_printf("%" G_GINT64_FORMAT, output);

		used = g_strdup_printf(_("%s tokens in, %s out%s"), in, out, money);
	}
	loops = ai_gui_session_dup_loop_summary(session);

	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	gtk_widget_add_css_class(card, "ai-card-tip");
	card_line(card, ai_gui_session_get_title(session), "title");
	card_line(card, label != NULL ? _(label) : NULL, "line");
	card_line(card, ai_gui_session_get_read_only(session), "line");
	if (ai_gui_session_get_external(session))
		card_line(card, _("Started by text from outside: commands and the network are asked about"), "line");
	card_line(card, ai_gui_session_get_field(session, "preview"), "line");
	card_line(card, what, "line");
	card_line(card, where, "line");
	card_line(card, used, "line");
	card_line(card, loops, "line");
	card_line(card, when, "line");
	gtk_tooltip_set_custom(tooltip, card);
	return TRUE;
}

/* ---- Pointer ---- */

static void
on_heading_released(GtkGestureClick *click, gint n_press, gdouble x, gdouble y, gpointer user_data)
{
	SidebarRow *row = user_data;
	g_autofree gchar *key = g_strdup(row->key);

	g_signal_emit(row->sidebar, signals[SIGNAL_TOGGLED], 0, key);
}

static void
on_row_menu(GtkGestureClick *click, gint n_press, gdouble x, gdouble y, gpointer user_data)
{
	SidebarRow *row = user_data;
	AiGuiSidebar *self = row->sidebar;
	guint position = gtk_list_item_get_position(row->item);
	graphene_point_t at;

	/* A menu on something else than what is selected is about that. */
	if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(self->selection), position))
	{
		self->selecting = TRUE;
		gtk_selection_model_select_item(GTK_SELECTION_MODEL(self->selection), position, TRUE);
		self->selecting = FALSE;
	}
	if (!gtk_widget_compute_point(row->root, GTK_WIDGET(self), &GRAPHENE_POINT_INIT((gfloat)x, (gfloat)y), &at))
		return;
	gtk_gesture_set_state(GTK_GESTURE(click), GTK_EVENT_SEQUENCE_CLAIMED);
	g_signal_emit(self, signals[SIGNAL_MENU], 0, (gdouble)at.x, (gdouble)at.y);
}

static GdkContentProvider *
on_drag_prepare(GtkDragSource *source, gdouble x, gdouble y, gpointer user_data)
{
	SidebarRow *row = user_data;
	g_autofree gchar *text = NULL;

	if (row->session == NULL)
		return NULL;
	gtk_drag_source_set_icon(source, gtk_widget_paintable_new(row->row), (gint)x, (gint)y);
	text = g_strconcat("ai-session:", ai_gui_session_get_id(row->session), NULL);
	return gdk_content_provider_new_typed(G_TYPE_STRING, text);
}

static gboolean
on_drop(GtkDropTarget *target, const GValue *value, gdouble x, gdouble y, gpointer user_data)
{
	SidebarRow *row = user_data;
	const gchar *text = g_value_get_string(value);

	if (row->key == NULL || text == NULL || !g_str_has_prefix(text, "ai-session:"))
		return FALSE;
	g_signal_emit(row->sidebar, signals[SIGNAL_DROPPED], 0, text + strlen("ai-session:"), row->key);
	return TRUE;
}

/* ================================================================
 * The factory
 * ================================================================ */

static void
sidebar_row_free(gpointer data)
{
	SidebarRow *row = data;

	if (row->session != NULL)
		g_clear_signal_handler(&row->notify_id, row->session);
	g_clear_object(&row->session);
	g_free(row->key);
	g_free(row);
}

static GtkWidget *
small_label(const gchar *css_class)
{
	GtkWidget *label = gtk_label_new(NULL);

	gtk_widget_add_css_class(label, css_class);
	return label;
}

static void
on_setup(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	SidebarRow *row = g_new0(SidebarRow, 1);
	GtkWidget *lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
	GtkWidget *first = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *second = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkGesture *fold = gtk_gesture_click_new();
	GtkGesture *menu = gtk_gesture_click_new();
	GtkDragSource *drag = gtk_drag_source_new();
	GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_STRING, GDK_ACTION_COPY);

	row->sidebar = user_data;
	row->item = GTK_LIST_ITEM(object);
	row->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

	row->heading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_add_css_class(row->heading, "ai-heading");
	row->arrow = gtk_image_new_from_icon_name("pan-down-symbolic");
	row->name = gtk_label_new(NULL);
	gtk_label_set_ellipsize(GTK_LABEL(row->name), PANGO_ELLIPSIZE_END);
	row->count = small_label("count");
	gtk_box_append(GTK_BOX(row->heading), row->arrow);
	gtk_box_append(GTK_BOX(row->heading), row->name);
	gtk_box_append(GTK_BOX(row->heading), row->count);
	g_signal_connect(fold, "released", G_CALLBACK(on_heading_released), row);
	gtk_widget_add_controller(row->heading, GTK_EVENT_CONTROLLER(fold));
	g_signal_connect(drop, "drop", G_CALLBACK(on_drop), row);
	gtk_widget_add_controller(row->heading, GTK_EVENT_CONTROLLER(drop));
	gtk_box_append(GTK_BOX(row->root), row->heading);

	row->row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(row->row, "ai-session-row");
	row->dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(row->dot, "ai-dot");
	gtk_widget_set_valign(row->dot, GTK_ALIGN_START);
	gtk_widget_set_margin_top(row->dot, 6);
	gtk_box_append(GTK_BOX(row->row), row->dot);

	row->title_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_hexpand(row->title_box, TRUE);
	row->title = small_label("title");
	gtk_label_set_xalign(GTK_LABEL(row->title), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(row->title), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(row->title, TRUE);
	gtk_box_append(GTK_BOX(row->title_box), row->title);
	row->pin = gtk_image_new_from_icon_name("view-pin-symbolic");
	row->time = small_label("time");
	gtk_label_set_single_line_mode(GTK_LABEL(row->time), TRUE);
	gtk_box_append(GTK_BOX(first), row->title_box);
	gtk_box_append(GTK_BOX(first), row->pin);
	gtk_box_append(GTK_BOX(first), row->time);

	row->detail = small_label("detail");
	gtk_label_set_xalign(GTK_LABEL(row->detail), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(row->detail), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(row->detail, TRUE);
	row->branch = small_label("branch");
	gtk_label_set_ellipsize(GTK_LABEL(row->branch), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_max_width_chars(GTK_LABEL(row->branch), 14);
	row->loops = gtk_image_new_from_icon_name("media-playlist-repeat-symbolic");
	row->queued = small_label("branch");
	gtk_box_append(GTK_BOX(second), row->detail);
	gtk_box_append(GTK_BOX(second), row->branch);
	gtk_box_append(GTK_BOX(second), row->queued);
	row->outside = gtk_image_new_from_icon_name("network-receive-symbolic");
	gtk_widget_set_tooltip_text(row->outside,
		_("Started by text from outside: commands and the network are asked about"));
	gtk_box_append(GTK_BOX(second), row->outside);
	gtk_box_append(GTK_BOX(second), row->loops);

	gtk_widget_set_hexpand(lines, TRUE);
	gtk_box_append(GTK_BOX(lines), first);
	gtk_box_append(GTK_BOX(lines), second);
	gtk_box_append(GTK_BOX(row->row), lines);
	gtk_widget_set_has_tooltip(row->row, TRUE);
	g_signal_connect(row->row, "query-tooltip", G_CALLBACK(on_query_card), row);
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(menu), GDK_BUTTON_SECONDARY);
	g_signal_connect(menu, "pressed", G_CALLBACK(on_row_menu), row);
	gtk_widget_add_controller(row->row, GTK_EVENT_CONTROLLER(menu));
	g_signal_connect(drag, "prepare", G_CALLBACK(on_drag_prepare), row);
	gtk_widget_add_controller(row->row, GTK_EVENT_CONTROLLER(drag));
	gtk_box_append(GTK_BOX(row->root), row->row);

	g_object_set_data_full(G_OBJECT(row->root), "ai-row", row, sidebar_row_free);
	gtk_list_item_set_child(GTK_LIST_ITEM(object), row->root);
}

static void
on_bind(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	AiGuiSidebar *self = user_data;
	GtkListItem *item = GTK_LIST_ITEM(object);
	AiGuiSidebarRow *model = gtk_list_item_get_item(item);
	SidebarRow *row = g_object_get_data(G_OBJECT(gtk_list_item_get_child(item)), "ai-row");
	gboolean heading = ai_gui_sidebar_row_get_kind(model) == AI_GUI_SIDEBAR_HEADING;
	GtkWidget *parent;

	gtk_widget_set_visible(row->heading, heading);
	gtk_widget_set_visible(row->row, !heading);
	gtk_list_item_set_selectable(item, !heading);
	gtk_list_item_set_activatable(item, TRUE);
	parent = gtk_widget_get_parent(row->root);
	if (parent != NULL)
		set_class(parent, "heading", heading);
	g_free(row->key);
	row->key = g_strdup(ai_gui_sidebar_row_get_key(model));
	if (heading)
	{
		g_autofree gchar *count = g_strdup_printf("%u", ai_gui_sidebar_row_get_count(model));
		gboolean collapsed = ai_gui_sidebar_row_get_collapsed(model);
		const gchar *title = ai_gui_sidebar_row_get_title(model);

		title = ai_gui_sidebar_row_get_is_project(model) ? title : _(title);
		gtk_label_set_text(GTK_LABEL(row->name), title);
		gtk_label_set_text(GTK_LABEL(row->count), count);
		set_class(row->heading, "collapsed", collapsed);
		gtk_widget_set_tooltip_text(row->heading,
			ai_gui_sidebar_row_get_is_project(model) ? row->key : NULL);
		gtk_list_item_set_accessible_label(item, title);
		return;
	}
	row->session = g_object_ref(ai_gui_sidebar_row_get_session(model));
	row->notify_id = g_signal_connect(row->session, "notify", G_CALLBACK(on_session_notify), row);
	g_hash_table_insert(self->bound, row->session, row);
	row_sync(row);
}

static void
on_unbind(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	AiGuiSidebar *self = user_data;
	GtkWidget *child = gtk_list_item_get_child(GTK_LIST_ITEM(object));
	SidebarRow *row = child != NULL ? g_object_get_data(G_OBJECT(child), "ai-row") : NULL;

	if (row == NULL || row->session == NULL)
		return;
	rename_end(row, TRUE);
	if (self->bound != NULL && g_hash_table_lookup(self->bound, row->session) == row)
		g_hash_table_remove(self->bound, row->session);
	g_clear_signal_handler(&row->notify_id, row->session);
	g_clear_object(&row->session);
}

/* ================================================================
 * Selection
 * ================================================================ */

GList *
ai_gui_sidebar_dup_selected(AiGuiSidebar *self)
{
	g_autoptr(GtkBitset) selected = NULL;
	GtkBitsetIter iter;
	GList *list = NULL;
	guint at;

	g_return_val_if_fail(AI_GUI_IS_SIDEBAR(self), NULL);

	selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(self->selection));
	if (!gtk_bitset_iter_init_first(&iter, selected, &at))
		return NULL;
	do
	{
		g_autoptr(AiGuiSidebarRow) row = g_list_model_get_item(G_LIST_MODEL(self->model), at);

		if (row != NULL && ai_gui_sidebar_row_get_session(row) != NULL)
			list = g_list_prepend(list, g_object_ref(ai_gui_sidebar_row_get_session(row)));
	}
	while (gtk_bitset_iter_next(&iter, &at));
	return g_list_reverse(list);
}

static void
on_selection_changed(GtkSelectionModel *selection, guint position, guint n, gpointer user_data)
{
	AiGuiSidebar *self = user_data;
	g_autolist(AiGuiSession) chosen = NULL;

	if (self->selecting)
		return;
	chosen = ai_gui_sidebar_dup_selected(self);
	/* several are for an action on all of them, and show nothing new */
	if (chosen != NULL && chosen->next == NULL)
		g_signal_emit(self, signals[SIGNAL_CHOSEN], 0, chosen->data);
}

static void
on_activate(GtkListView *list, guint position, gpointer user_data)
{
	AiGuiSidebar *self = user_data;
	g_autoptr(AiGuiSidebarRow) row = g_list_model_get_item(G_LIST_MODEL(self->model), position);

	if (row == NULL)
		return;
	if (ai_gui_sidebar_row_get_session(row) != NULL)
		g_signal_emit(self, signals[SIGNAL_CHOSEN], 0, ai_gui_sidebar_row_get_session(row));
	else
		g_signal_emit(self, signals[SIGNAL_TOGGLED], 0, ai_gui_sidebar_row_get_key(row));
}

void
ai_gui_sidebar_select(AiGuiSidebar *self, AiGuiSession *session)
{
	gint at;

	g_return_if_fail(AI_GUI_IS_SIDEBAR(self));

	g_set_object(&self->current, session);
	at = ai_gui_sidebar_model_find(self->model, session);
	self->selecting = TRUE;
	if (at >= 0)
		gtk_selection_model_select_item(GTK_SELECTION_MODEL(self->selection), (guint)at, TRUE);
	else
		gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(self->selection));
	self->selecting = FALSE;
}

static void
sync_empty(AiGuiSidebar *self)
{
	gboolean any = g_list_model_get_n_items(G_LIST_MODEL(self->model)) > 0;
	gboolean searching = *gtk_editable_get_text(GTK_EDITABLE(self->search)) != '\0';

	gtk_stack_set_visible_child_name(GTK_STACK(self->stack), any ? "list" : "empty");
	gtk_label_set_text(GTK_LABEL(self->empty), searching
		? _("No session matches. Search every session, with what was said in it, from the magnifier on the left.")
		: _("No sessions yet"));
}

static void
on_model_changed(AiGuiSidebarModel *model, gpointer user_data)
{
	AiGuiSidebar *self = user_data;

	sync_empty(self);
	/* A row that moved was taken out and put in: selected again. */
	if (self->current != NULL)
	{
		gint at = ai_gui_sidebar_model_find(model, self->current);
		g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(self->selection));

		if (at >= 0 && gtk_bitset_is_empty(selected))
			ai_gui_sidebar_select(self, self->current);
	}
}

static void
on_search_changed(GtkSearchEntry *entry, gpointer user_data)
{
	AiGuiSidebar *self = user_data;

	ai_gui_sidebar_model_set_search(self->model, gtk_editable_get_text(GTK_EDITABLE(entry)));
	sync_empty(self);
}

/* Enter in the search opens the first that matched. */
static void
on_search_activate(GtkSearchEntry *entry, gpointer user_data)
{
	AiGuiSidebar *self = user_data;
	AiGuiSession *first = ai_gui_sidebar_model_step(self->model, NULL, 1);

	if (first != NULL)
	{
		gtk_editable_set_text(GTK_EDITABLE(entry), "");
		g_signal_emit(self, signals[SIGNAL_CHOSEN], 0, first);
	}
}

static void
on_search_stop(GtkSearchEntry *entry, gpointer user_data)
{
	AiGuiSidebar *self = user_data;

	gtk_editable_set_text(GTK_EDITABLE(entry), "");
	ai_gui_sidebar_focus_list(self);
}

static gboolean
on_search_key(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
	if (keyval != GDK_KEY_Down)
		return GDK_EVENT_PROPAGATE;
	ai_gui_sidebar_focus_list(user_data);
	return GDK_EVENT_STOP;
}

void
ai_gui_sidebar_focus_search(AiGuiSidebar *self)
{
	g_return_if_fail(AI_GUI_IS_SIDEBAR(self));
	gtk_widget_grab_focus(self->search);
}

void
ai_gui_sidebar_focus_list(AiGuiSidebar *self)
{
	gint at;

	g_return_if_fail(AI_GUI_IS_SIDEBAR(self));

	at = ai_gui_sidebar_model_find(self->model, self->current);
	if (at >= 0)
		gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), (guint)at, GTK_LIST_SCROLL_FOCUS, NULL);
	else
		gtk_widget_child_focus(self->list, GTK_DIR_TAB_FORWARD);
}

GtkWidget *
ai_gui_sidebar_get_search_entry(AiGuiSidebar *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR(self), NULL);
	return self->search;
}

/* ================================================================
 * Building
 * ================================================================ */

GtkWidget *
ai_gui_sidebar_new(AiGuiSidebarModel *model)
{
	AiGuiSidebar *self = g_object_new(AI_GUI_TYPE_SIDEBAR, NULL);
	GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
	GtkWidget *scroller = gtk_scrolled_window_new();
	GtkEventController *keys = gtk_event_controller_key_new();

	self->model = g_object_ref(model);
	self->search = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(self->search), _("Filter sessions"));
	gtk_widget_add_css_class(self->search, "ai-sidebar-search");
	g_signal_connect(self->search, "search-changed", G_CALLBACK(on_search_changed), self);
	g_signal_connect(self->search, "activate", G_CALLBACK(on_search_activate), self);
	g_signal_connect(self->search, "stop-search", G_CALLBACK(on_search_stop), self);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_search_key), self);
	gtk_widget_add_controller(self->search, keys);
	gtk_box_append(GTK_BOX(self->box), self->search);

	g_signal_connect(factory, "setup", G_CALLBACK(on_setup), self);
	g_signal_connect(factory, "bind", G_CALLBACK(on_bind), self);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_unbind), self);
	self->selection = gtk_multi_selection_new(g_object_ref(G_LIST_MODEL(model)));
	g_signal_connect(self->selection, "selection-changed", G_CALLBACK(on_selection_changed), self);
	self->list = gtk_list_view_new(g_object_ref(GTK_SELECTION_MODEL(self->selection)), factory);
	gtk_widget_add_css_class(self->list, "ai-sidebar-list");
	gtk_accessible_update_property(GTK_ACCESSIBLE(self->list), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Sessions"), -1);
	g_signal_connect(self->list, "activate", G_CALLBACK(on_activate), self);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), self->list);

	self->empty = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(self->empty), TRUE);
	gtk_label_set_justify(GTK_LABEL(self->empty), GTK_JUSTIFY_CENTER);
	gtk_widget_add_css_class(self->empty, "dim-label");
	gtk_widget_set_margin_start(self->empty, 20);
	gtk_widget_set_margin_end(self->empty, 20);
	gtk_widget_set_margin_top(self->empty, 40);
	gtk_widget_set_valign(self->empty, GTK_ALIGN_START);

	self->stack = gtk_stack_new();
	gtk_widget_set_vexpand(self->stack, TRUE);
	gtk_stack_add_named(GTK_STACK(self->stack), scroller, "list");
	gtk_stack_add_named(GTK_STACK(self->stack), self->empty, "empty");
	gtk_box_append(GTK_BOX(self->box), self->stack);
	g_signal_connect(model, "changed", G_CALLBACK(on_model_changed), self);
	sync_empty(self);
	return GTK_WIDGET(self);
}

static void
ai_gui_sidebar_dispose(GObject *object)
{
	AiGuiSidebar *self = AI_GUI_SIDEBAR(object);

	if (self->model != NULL)
		g_signal_handlers_disconnect_by_data(self->model, self);
	if (self->selection != NULL)
		g_signal_handlers_disconnect_by_data(self->selection, self);
	g_clear_pointer(&self->box, gtk_widget_unparent);
	g_clear_object(&self->selection);
	g_clear_object(&self->model);
	g_clear_object(&self->current);
	g_clear_pointer(&self->bound, g_hash_table_unref);
	G_OBJECT_CLASS(ai_gui_sidebar_parent_class)->dispose(object);
}

static void
ai_gui_sidebar_class_init(AiGuiSidebarClass *klass)
{
	GType type = G_TYPE_FROM_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_sidebar_dispose;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(GTK_WIDGET_CLASS(klass), "ai-sidebar");
	signals[SIGNAL_CHOSEN] = g_signal_new("session-chosen", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, AI_GUI_TYPE_SESSION);
	signals[SIGNAL_TOGGLED] = g_signal_new("heading-toggled", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_MENU] = g_signal_new("context-menu", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 2, G_TYPE_DOUBLE, G_TYPE_DOUBLE);
	signals[SIGNAL_DROPPED] = g_signal_new("session-dropped", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
}

static void
ai_gui_sidebar_init(AiGuiSidebar *self)
{
	self->bound = g_hash_table_new(NULL, NULL);
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));
}
