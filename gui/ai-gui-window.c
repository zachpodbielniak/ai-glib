/*
 * ai-gui-window.c - The window: what is on screen, and where
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * From the left: the rail with the projects, the list of sessions, one or
 * several conversations, and a panel. How many of them fit is decided by
 * the width: three columns, two, or one with a way back. What can be done
 * is in ai-gui-actions.c.
 */

#include <string.h>

#include "ai-gui-commands.h"
#include "ai-gui-dashboard.h"
#include "ai-gui-hooks.h"
#include "ai-gui-i18n.h"
#include "ai-gui-quota.h"
#include "ai-gui-rail.h"
#include "ai-gui-setup.h"
#include "ai-gui-smoke.h"
#include "ai-gui-project.h"
#include "ai-gui-style.h"
#include "ai-gui-uri.h"
#include "ai-gui-voice.h"
#include "ai-gui-window-private.h"
#include "ai-gui-work.h"
#include "../bin/ai-decide-options.h"

#define WINDOW_LIST_WIDTH   (300)
#define WINDOW_LIST_LEAST   (230)
#define WINDOW_SIDE_WIDTH   (430)
#define WINDOW_SIDE_LEAST   (280)

G_DEFINE_FINAL_TYPE(AiGuiWindow, ai_gui_window, ADW_TYPE_APPLICATION_WINDOW)

/* One decision at a time. The generation is what a late callback checks,
 * so clear, stop, a session switch and dispose all drop the result. */
typedef struct
{
	AiGuiWindow *window;
	AiGuiSession *session;
	guint generation;
	gboolean json;
} GuiDecisionJob;

static void
decision_error(
	AiGuiSession *session,
	const gchar  *text
){
	g_autoptr(AiViewBlock) block = ai_view_status_block_new(AI_VIEW_STATUS_ERROR, text);

	ai_view_block_set_complete(block, TRUE);
	ai_transcript_append(ai_gui_session_get_transcript(session), block);
}

static void
on_gui_decision_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree GuiDecisionJob *job = user_data;
	AiGuiWindow *self = job->window;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiDecisionResponse) response = NULL;
	g_autofree gchar *text = NULL;

	response = ai_decider_decide_finish(AI_DECIDER(source), result, &error);
	if (job->generation == self->decision_generation)
	{
		self->decision_pending = FALSE;
		g_clear_object(&self->decision_cancel);
		if (response != NULL)
		{
			text = job->json
				? ai_decision_response_dup_json(response)
				: ai_decision_response_format(response);
			ai_gui_commands_say(job->session, _("Decision result:\n%s"), text);
		}
		else
		{
			g_autofree gchar *message = g_strdup_printf(_("Decision failed: %s"),
				error != NULL ? error->message : _("unknown error"));

			decision_error(job->session, message);
		}
	}
	g_object_unref(job->session);
	g_object_unref(job->window);
}

void
ai_gui_window_cancel_decision(AiGuiWindow *self)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	self->decision_generation++;
	if (self->decision_cancel != NULL)
		g_cancellable_cancel(self->decision_cancel);
}

void
ai_gui_window_run_decision(
	AiGuiWindow  *self,
	AiGuiSession *session,
	const gchar  *arguments
){
	DecideOptions options = { NULL, NULL, NULL, NULL, FALSE };
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	GuiDecisionJob *job;
	gint argc = 0;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));
	g_return_if_fail(AI_GUI_IS_SESSION(session));

	if (self->decision_pending)
	{
		ai_gui_commands_say(session, _("A decision is running. Stop cancels it."));
		return;
	}

	line = g_strconcat("decide ", arguments != NULL ? arguments : "", NULL);
	if (!g_shell_parse_argv(line, &argc, &argv, &error) ||
		!decide_options_parse(&options, argv, FALSE,
			ai_gui_session_get_working_directory(session), &error))
	{
		decision_error(session, error != NULL ? error->message : _("Could not parse /decide"));
		decide_options_clear(&options);
		return;
	}
	if (options.help != NULL)
	{
		ai_gui_commands_say(session, "%s", options.help);
		decide_options_clear(&options);
		return;
	}

	job = g_new0(GuiDecisionJob, 1);
	job->window = g_object_ref(self);
	job->session = g_object_ref(session);
	job->generation = ++self->decision_generation;
	job->json = options.json;
	self->decision_cancel = g_cancellable_new();
	self->decision_pending = TRUE;
	ai_gui_commands_say(session, _("Requesting decision from %s..."), options.provider_label);
	ai_decider_decide_async(AI_DECIDER(options.client), options.request,
		self->decision_cancel, on_gui_decision_done, job);
	decide_options_clear(&options);
}

static void sync_attention(AiGuiWindow *self);

/* ================================================================
 * Toasts
 * ================================================================ */

void
ai_gui_window_toast(
	AiGuiWindow *self,
	const gchar *format,
	...
){
	g_autofree gchar *text = NULL;
	va_list args;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);

	{
		AdwToast *toast = adw_toast_new("");
		g_autofree gchar *title = g_markup_escape_text(text, -1);

		/* a title is markup, and this may be anybody's words */
		adw_toast_set_title(toast, title);
		adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(self->toasts), toast);
	}
}


/* ================================================================
 * What others ask of the window
 * ================================================================ */

AiMinibuffer *
ai_gui_window_get_minibuffer(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);
	return ai_gui_keys_get_minibuffer(self->keys);
}

AiActions *
ai_gui_window_get_actions(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);
	return ai_gui_keys_get_actions(self->keys);
}

AiGuiKeys *
ai_gui_window_get_keys(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);
	return self->keys;
}

AiGuiHub *
ai_gui_window_get_hub(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);
	return self->hub;
}

AiGuiSession *
ai_gui_window_get_session(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);
	return self->pane != NULL ? ai_gui_pane_get_session(self->pane) : NULL;
}

GtkWidget *
ai_gui_window_get_chat(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);
	return self->pane != NULL ? ai_gui_pane_get_chat(self->pane) : NULL;
}

GtkWidget *
ai_gui_window_get_composer(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);
	return self->pane != NULL ? ai_gui_pane_get_composer(self->pane) : NULL;
}

gboolean
ai_gui_window_open_panel(AiGuiWindow *self, const gchar *id, const gchar *argument)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), FALSE);

	if (!ai_gui_side_open(AI_GUI_SIDE(self->side), id, argument))
		return FALSE;
	ai_gui_window_show_side(self, TRUE);
	return TRUE;
}

void
ai_gui_window_close_panel(AiGuiWindow *self, GtkWidget *panel)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));
	ai_gui_side_close(AI_GUI_SIDE(self->side), panel);
}

void
ai_gui_window_panel_changed(AiGuiWindow *self, GtkWidget *panel, const gchar *title)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));
	ai_gui_side_set_panel_title(AI_GUI_SIDE(self->side), panel, title);
}

void
ai_gui_window_compose(AiGuiWindow *self, const gchar *text)
{
	GtkWidget *composer;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	composer = ai_gui_window_get_composer(self);
	if (composer == NULL)
		return;
	/* On a narrow window the panel is in front of it. */
	if (self->layout != LAYOUT_WIDE && self->side_open)
		ai_gui_window_show_side(self, FALSE);
	if (text != NULL)
		ai_gui_composer_insert(AI_GUI_COMPOSER(composer), text);
	ai_gui_composer_focus(AI_GUI_COMPOSER(composer));
}

void
ai_gui_window_offer_undo(AiGuiWindow *self, const gchar *text, GCallback undo, gpointer user_data, GClosureNotify destroy)
{
	AdwToast *toast = adw_toast_new("");
	g_autofree gchar *title = g_markup_escape_text(text, -1);

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	adw_toast_set_title(toast, title);
	adw_toast_set_button_label(toast, _("Undo"));
	adw_toast_set_timeout(toast, 8);
	g_signal_connect_data(toast, "button-clicked", undo, user_data, destroy, 0);
	adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(self->toasts), toast);
	gtk_accessible_announce(GTK_ACCESSIBLE(self->toasts), text, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

GList *
ai_gui_window_dup_targets(AiGuiWindow *self)
{
	GList *list;

	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);

	if (self->targets != NULL)
		return g_list_copy_deep(self->targets, (GCopyFunc)(void (*)(void))g_object_ref, NULL);
	if (self->sidebar != NULL && ai_gui_window_get_list_shown(self))
	{
		list = ai_gui_sidebar_dup_selected(AI_GUI_SIDEBAR(self->sidebar));
		if (list != NULL && list->next != NULL)
			return list;
		g_list_free_full(list, g_object_unref);
	}
	return ai_gui_window_get_session(self) != NULL
		? g_list_prepend(NULL, g_object_ref(ai_gui_window_get_session(self))) : NULL;
}

/* ================================================================
 * Columns
 * ================================================================ */

gboolean
ai_gui_window_get_list_shown(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), FALSE);
	return self->left_column != NULL && gtk_widget_get_visible(self->left_column);
}

static void
place_side(AiGuiWindow *self)
{
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);
	gint width = gtk_widget_get_width(self->body);
	gint side = settings->side_width > 0 ? settings->side_width : WINDOW_SIDE_WIDTH;

	if (width <= 0 || !gtk_widget_get_visible(self->side) || !gtk_widget_get_visible(self->center))
		return;
	self->placing = TRUE;
	gtk_paned_set_position(GTK_PANED(self->body), MAX(width - CLAMP(side, WINDOW_SIDE_LEAST, width - 320), 320));
	self->placing = FALSE;
}

static gboolean
on_place_side(GtkWidget *body, GdkFrameClock *clock, gpointer user_data)
{
	place_side(user_data);
	return G_SOURCE_REMOVE;
}

void
ai_gui_window_arrange(AiGuiWindow *self)
{
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);
	gboolean narrow = self->layout == LAYOUT_NARROW;
	gboolean list;
	gboolean right;
	gboolean side = self->side_open;
	gboolean center;
	gboolean solo;
	guint i;

	if (self->secondary || self->zen)
	{
		list = FALSE;
		right = TRUE;
	}
	else if (narrow)
	{
		list = self->list_open;
		right = !list;
	}
	else
	{
		list = !settings->sidebar_hidden;
		right = TRUE;
	}
	if (self->zen)
		side = FALSE;
	center = !side || self->layout == LAYOUT_WIDE;

	gtk_widget_set_visible(self->left_column, list);
	gtk_widget_set_visible(self->right_column, right);
	gtk_widget_set_visible(self->center, center);
	if (gtk_widget_get_visible(self->side) != side || !center)
	{
		gtk_widget_set_visible(self->side, side);
		if (side && center)
			gtk_widget_add_tick_callback(self->body, on_place_side, self, NULL);
	}
	else if (side && center)
		gtk_widget_add_tick_callback(self->body, on_place_side, self, NULL);

	/* Several conversations side by side need room, the list's if need be;
	 * without it, the one with the keyboard. */
	solo = narrow || (self->layout == LAYOUT_MEDIUM && list);
	for (i = 0; i < self->panes->len; i++)
	{
		AiGuiPane *pane = g_ptr_array_index(self->panes, i);

		gtk_widget_set_visible(GTK_WIDGET(pane), !solo || pane == self->pane);
		ai_gui_pane_set_titled(pane, self->panes->len > 1 && !solo, pane == self->pane);
	}

	gtk_widget_set_visible(self->back, !self->secondary && narrow);
	gtk_widget_set_visible(self->list_button, !self->secondary && !narrow);
	adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(self->left_header), narrow);
	adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(self->right_header), !list || narrow);
	gtk_widget_set_visible(self->quota, !narrow);
	/* On a phone's width the title needs what there is: finding is in the
	 * menu, and a window that fills the screen has nothing to maximise. */
	gtk_widget_set_visible(self->find_button, !narrow);
	adw_header_bar_set_decoration_layout(ADW_HEADER_BAR(self->right_header), narrow ? ":close" : NULL);
	adw_header_bar_set_decoration_layout(ADW_HEADER_BAR(self->left_header), narrow ? ":close" : NULL);
	sync_attention(self);
	if (side)
		gtk_widget_add_css_class(self->side_button, "ai-on");
	else
		gtk_widget_remove_css_class(self->side_button, "ai-on");
	if (!narrow && list)
	{
		self->placing = TRUE;
		gtk_paned_set_position(GTK_PANED(self->columns),
			settings->sidebar_width > 0 ? MAX(settings->sidebar_width, WINDOW_LIST_LEAST) : WINDOW_LIST_WIDTH);
		self->placing = FALSE;
	}
}

void
ai_gui_window_show_side(AiGuiWindow *self, gboolean show)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	if (self->zen && show)
		ai_gui_window_set_zen(self, FALSE);
	if (self->side_open != show)
	{
		self->side_open = show;
		if (show)
			self->list_open = FALSE;
		ai_gui_window_arrange(self);
		if (!self->secondary)
		{
			ai_gui_hub_get_settings(self->hub)->side_shown = show;
			ai_gui_hub_settings_changed(self->hub);
		}
	}
	if (!show && self->pane != NULL)
		ai_gui_pane_focus(self->pane);
}

void
ai_gui_window_show_list(AiGuiWindow *self, gboolean show)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	if (self->secondary)
		return;
	if (self->layout == LAYOUT_NARROW)
	{
		self->list_open = show;
		if (show)
			self->side_open = FALSE;
	}
	else
	{
		ai_gui_hub_get_settings(self->hub)->sidebar_hidden = !show;
		ai_gui_hub_settings_changed(self->hub);
	}
	ai_gui_window_arrange(self);
	if (!show && self->pane != NULL)
		ai_gui_pane_focus(self->pane);
}

void
ai_gui_window_set_zen(AiGuiWindow *self, gboolean zen)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	self->zen = zen;
	if (zen)
		gtk_window_fullscreen(GTK_WINDOW(self));
	else
		gtk_window_unfullscreen(GTK_WINDOW(self));
	adw_toolbar_view_set_reveal_top_bars(ADW_TOOLBAR_VIEW(self->right_column), !zen);
	ai_gui_window_arrange(self);
	if (self->pane != NULL)
		ai_gui_pane_focus(self->pane);
}

static void
on_columns_moved(GObject *paned, GParamSpec *pspec, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);

	if (self->placing || self->layout == LAYOUT_NARROW || !gtk_widget_get_visible(self->left_column) ||
		!gtk_widget_get_mapped(self->columns))
		return;
	settings->sidebar_width = gtk_paned_get_position(GTK_PANED(paned));
	ai_gui_hub_settings_changed(self->hub);
}

static void
on_body_moved(GObject *paned, GParamSpec *pspec, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);
	gint width = gtk_widget_get_width(self->side);

	/* Only the person's hand on the handle: a window that gets wider
	 * moves the position as well. */
	if (self->placing || self->layout != LAYOUT_WIDE || !gtk_widget_get_visible(self->side) || width <= 0 ||
		!(gtk_widget_get_state_flags(self->body) & GTK_STATE_FLAG_ACTIVE))
		return;
	settings->side_width = gtk_widget_get_width(self->body) - gtk_paned_get_position(GTK_PANED(paned));
	ai_gui_hub_settings_changed(self->hub);
}

static void
set_layout(AiGuiWindow *self, WindowLayout layout)
{
	if (self->layout == layout)
		return;
	self->layout = layout;
	if (layout == LAYOUT_NARROW)
		gtk_widget_add_css_class(GTK_WIDGET(self), "ai-narrow");
	else
		gtk_widget_remove_css_class(GTK_WIDGET(self), "ai-narrow");
	ai_gui_window_arrange(self);
}

static void
on_medium(AdwBreakpoint *breakpoint, gpointer user_data)
{
	set_layout(user_data, LAYOUT_MEDIUM);
}

static void
on_narrow(AdwBreakpoint *breakpoint, gpointer user_data)
{
	set_layout(user_data, LAYOUT_NARROW);
}

static void
on_roomier(AdwBreakpoint *breakpoint, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	/* Going from one breakpoint to another applies the new one after
	 * this, so wide is only right when neither holds. */
	set_layout(self, LAYOUT_WIDE);
}

static void
add_breakpoint(AiGuiWindow *self, const gchar *condition, GCallback applied)
{
	AdwBreakpoint *breakpoint = adw_breakpoint_new(adw_breakpoint_condition_parse(condition));

	g_signal_connect(breakpoint, "apply", applied, self);
	g_signal_connect(breakpoint, "unapply", G_CALLBACK(on_roomier), self);
	adw_application_window_add_breakpoint(ADW_APPLICATION_WINDOW(self), breakpoint);
}

/* ================================================================
 * The header
 * ================================================================ */

static void
sync_header(AiGuiWindow *self)
{
	AiGuiSession *session = ai_gui_window_get_session(self);
	g_autofree gchar *subtitle = NULL;

	if (ai_gui_window_get_dashboard(self))
	{
		adw_window_title_set_title(ADW_WINDOW_TITLE(self->title), _("Dashboard"));
		adw_window_title_set_subtitle(ADW_WINDOW_TITLE(self->title), "");
		gtk_window_set_title(GTK_WINDOW(self), _("Dashboard"));
		return;
	}
	if (session == NULL)
	{
		adw_window_title_set_title(ADW_WINDOW_TITLE(self->title), "ai-gui");
		adw_window_title_set_subtitle(ADW_WINDOW_TITLE(self->title), "");
		gtk_window_set_title(GTK_WINDOW(self), "ai-gui");
		return;
	}
	subtitle = ai_gui_session_dup_subtitle(session);
	adw_window_title_set_title(ADW_WINDOW_TITLE(self->title), ai_gui_session_get_title(session));
	adw_window_title_set_subtitle(ADW_WINDOW_TITLE(self->title), subtitle);
	gtk_window_set_title(GTK_WINDOW(self), ai_gui_session_get_title(session));
}

/* How many others need the person, and the way there. */
static void
sync_attention(AiGuiWindow *self)
{
	AiGuiSession *session = ai_gui_window_get_session(self);
	guint n = ai_gui_hub_get_n_waiting(self->hub);
	g_autofree gchar *text = NULL;

	if (session != NULL && ai_gui_session_get_state(session) == AI_GUI_SESSION_WAITING && n > 0)
		n--;
	gtk_widget_set_visible(self->attention, n > 0);
	text = g_strdup_printf(ngettext_gui("%u needs you", "%u need you", n), n);
	if (self->layout == LAYOUT_NARROW)
	{
		g_free(text);
		text = g_strdup_printf("%u", n);
	}
	gtk_button_set_label(GTK_BUTTON(self->attention), text);
}

static void
on_attention(AiGuiHub *hub, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	guint n = ai_gui_hub_get_n_waiting(hub);

	sync_attention(self);
	if (n > 0 && gtk_widget_get_visible(self->attention))
		gtk_accessible_announce(GTK_ACCESSIBLE(self->attention), gtk_button_get_label(GTK_BUTTON(self->attention)),
			GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

/* "NORMAL" in the profiles that have such a state. */
static void
sync_mode_badge(AiGuiWindow *self)
{
	gboolean modal = ai_keymap_is_modal(ai_gui_keys_get_keymap(self->keys));
	gboolean typing = ai_gui_keys_is_typing(self->keys);

	gtk_widget_set_visible(self->mode_badge, modal);
	gtk_label_set_text(GTK_LABEL(self->mode_badge), typing ? "INSERT" : "NORMAL");
	if (typing)
		gtk_widget_remove_css_class(self->mode_badge, "normal");
	else
		gtk_widget_add_css_class(self->mode_badge, "normal");
}

static void
on_focus_widget(GObject *window, GParamSpec *pspec, gpointer user_data)
{
	sync_mode_badge(user_data);
}

static void
on_keymap(AiKeymap *keymap, gpointer user_data)
{
	sync_mode_badge(user_data);
}

/* ================================================================
 * Panes
 * ================================================================ */

static void
on_session_header(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	sync_header(user_data);
}

static void
on_session_state(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	sync_attention(self);
	ai_gui_window_update_refresh(self);
}

/* The current pane is another one, or shows another session. */
static void
sync_current(AiGuiWindow *self)
{
	AiGuiSession *session = ai_gui_window_get_session(self);
	AiGuiSession *before = g_object_get_data(G_OBJECT(self), "ai-shown");
	gboolean open = session != NULL && ai_gui_session_get_open(session);

	if (before != session)
	{
		ai_gui_window_cancel_decision(self);
		if (before != NULL)
		{
			g_signal_handlers_disconnect_by_func(before, G_CALLBACK(on_session_header), self);
			g_signal_handlers_disconnect_by_func(before, G_CALLBACK(on_session_state), self);
		}
		g_object_set_data_full(G_OBJECT(self), "ai-shown", session != NULL ? g_object_ref(session) : NULL,
			g_object_unref);
		if (session != NULL)
		{
			g_signal_connect(session, "notify::title", G_CALLBACK(on_session_header), self);
			g_signal_connect(session, "notify::model", G_CALLBACK(on_session_header), self);
			g_signal_connect(session, "notify::project", G_CALLBACK(on_session_header), self);
			g_signal_connect(session, "notify::state", G_CALLBACK(on_session_state), self);
		}
	}
	sync_header(self);
	sync_attention(self);
	if (self->sidebar != NULL)
		ai_gui_sidebar_select(AI_GUI_SIDEBAR(self->sidebar), session);
	/* Panels and the quota are about a conversation that runs. */
	ai_gui_side_set_session(AI_GUI_SIDE(self->side), open ? session : NULL);
	ai_gui_quota_set_session(AI_GUI_QUOTA(self->quota), open ? session : NULL);
	ai_gui_window_refresh_links(self);
	ai_gui_window_update_refresh(self);
	if (gtk_window_is_active(GTK_WINDOW(self)))
		ai_gui_hub_set_focused(self->hub, ai_gui_window_get_dashboard(self) ? NULL : session);
}

static void
on_pane_ready(AiGuiPane *pane, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (pane == self->pane)
		sync_current(self);
}

static void
make_current(AiGuiWindow *self, AiGuiPane *pane)
{
	if (self->pane == pane)
		return;
	self->pane = pane;
	ai_gui_window_arrange(self);
	sync_current(self);
}

static void
on_pane_focused(AiGuiPane *pane, gpointer user_data)
{
	make_current(user_data, pane);
}

static AiGuiPane *
add_pane(AiGuiWindow *self)
{
	AiGuiPane *pane = AI_GUI_PANE(g_object_ref_sink(ai_gui_pane_new(self, self->hub)));

	g_ptr_array_add(self->panes, pane);
	g_signal_connect(pane, "ready", G_CALLBACK(on_pane_ready), self);
	g_signal_connect(pane, "focused", G_CALLBACK(on_pane_focused), self);
	return pane;
}

/* What is on screen, for the next start. */
static void
remember_panes(AiGuiWindow *self)
{
	AiGuiSettings *settings;
	GPtrArray *list;
	guint i;

	if (self->secondary || !self->restored || self->leaving)
		return;
	settings = ai_gui_hub_get_settings(self->hub);
	list = g_ptr_array_new();
	for (i = 0; i < self->panes->len; i++)
	{
		AiGuiPane *pane = g_ptr_array_index(self->panes, i);
		AiGuiSession *session = ai_gui_pane_get_session(pane);

		if (session != NULL)
			g_ptr_array_add(list, g_strconcat(pane == self->pane ? "*" : "", ai_gui_session_get_id(session), NULL));
	}
	g_ptr_array_add(list, NULL);
	g_strfreev(settings->panes);
	settings->panes = (gchar **)g_ptr_array_free(list, FALSE);
	ai_gui_hub_settings_changed(self->hub);
}

static AiGuiPane *
pane_showing(AiGuiWindow *self, AiGuiSession *session)
{
	guint i;

	for (i = 0; i < self->panes->len; i++)
		if (ai_gui_pane_get_session(g_ptr_array_index(self->panes, i)) == session)
			return g_ptr_array_index(self->panes, i);
	return NULL;
}

/* One conversation has one composer: in a window of its own, that window
 * comes to the front. */
static AiGuiWindow *
window_showing(AiGuiWindow *self, AiGuiSession *session)
{
	GList *iter = gtk_application_get_windows(gtk_window_get_application(GTK_WINDOW(self)));

	for (; iter != NULL; iter = iter->next)
		if (iter->data != self && AI_GUI_IS_WINDOW(iter->data) && pane_showing(iter->data, session) != NULL)
			return iter->data;
	return NULL;
}

void
ai_gui_window_show_session(AiGuiWindow *self, AiGuiSession *session, gboolean focus)
{
	AiGuiPane *there;
	AiGuiWindow *other;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));
	g_return_if_fail(AI_GUI_IS_SESSION(session));

	other = window_showing(self, session);
	if (other != NULL)
	{
		gtk_window_present(GTK_WINDOW(other));
		return;
	}
	if (ai_gui_window_get_dashboard(self))
		ai_gui_window_show_dashboard(self, FALSE);
	if (g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(self->pages)), "welcome") == 0)
		ai_gui_window_show_welcome(self, FALSE);
	there = pane_showing(self, session);
	if (there != NULL)
		make_current(self, there);
	if (self->layout != LAYOUT_WIDE && self->side_open && focus)
	{
		self->side_open = FALSE;
		ai_gui_window_arrange(self);
	}
	if (self->layout == LAYOUT_NARROW && self->list_open && focus)
	{
		self->list_open = FALSE;
		ai_gui_window_arrange(self);
	}
	ai_gui_pane_set_session(self->pane, session, focus);
	sync_current(self);
	remember_panes(self);
}

AiGuiSession *
ai_gui_window_new_session(AiGuiWindow *self, const gchar *directory, const gchar *provider, const gchar *model)
{
	g_autoptr(AiThread) thread = ai_thread_new(NULL);
	g_autoptr(AiGuiOptions) options = NULL;
	g_autoptr(AiGuiSession) session = NULL;
	AiGuiSession *current;
	gint64 now = g_get_real_time();

	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);

	current = ai_gui_window_get_session(self);
	options = current != NULL || self->restored ? ai_gui_options_new_conversation(ai_gui_hub_get_options(self->hub))
		: ai_gui_options_copy(ai_gui_hub_get_options(self->hub));
	/* In the project somebody is in, not the one ai-gui was started from:
	 * a new row in another group would read as the grouping being wrong. */
	if (directory == NULL && current != NULL)
		directory = ai_gui_session_get_working_directory(current);
	if (directory == NULL)
		directory = options->working_directory;
	ai_thread_set_field(thread, "directory", directory);
	ai_thread_set_field(thread, "provider", provider != NULL ? provider : options->provider);
	ai_thread_set_field(thread, "model", model != NULL ? model : provider != NULL ? NULL : options->model);
	ai_thread_set_field(thread, "effort", options->effort);
	ai_thread_record_activity(thread, now);
	ai_thread_mark_seen(thread, now);
	session = ai_gui_session_new_for_thread(thread, options);
	ai_gui_session_store_add(ai_gui_hub_get_store(self->hub), session);
	ai_gui_window_show_session(self, session, TRUE);
	return session;
}

AiGuiSession *
ai_gui_window_find_native(AiGuiWindow *self, const gchar *provider, const gchar *native_id)
{
	AiGuiSessionStore *store;
	guint i;

	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);

	store = ai_gui_hub_get_store(self->hub);
	for (i = 0; native_id != NULL && i < ai_gui_session_store_get_n_sessions(store); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(store, i);

		if (g_strcmp0(ai_gui_session_get_field(session, "native-session-id"), native_id) == 0 &&
			g_strcmp0(ai_gui_session_get_provider_id(session), provider) == 0)
			return session;
	}
	return NULL;
}

void
ai_gui_window_adopt_thread(AiGuiWindow *self, AiThread *thread, gboolean show)
{
	g_autoptr(AiGuiOptions) options = NULL;
	g_autoptr(AiGuiSession) session = NULL;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));
	g_return_if_fail(AI_IS_THREAD(thread));

	options = ai_gui_options_new_conversation(ai_gui_hub_get_options(self->hub));
	ai_thread_mark_seen(thread, g_get_real_time());
	session = ai_gui_session_new_for_thread(thread, options);
	ai_gui_session_store_add(ai_gui_hub_get_store(self->hub), session);
	ai_gui_session_store_save(ai_gui_hub_get_store(self->hub), session);
	if (show)
		ai_gui_window_show_session(self, session, TRUE);
}

void
ai_gui_window_go_to_session(AiGuiWindow *self, AiGuiSession *session)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	ai_gui_window_show_session(self, session, TRUE);
}

void
ai_gui_window_focus_pane(AiGuiWindow *self, AiGuiPane *pane)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	make_current(self, pane);
	ai_gui_pane_focus(pane);
}

AiGuiPane *
ai_gui_window_split(AiGuiWindow *self, GtkOrientation orientation, AiGuiSession *session)
{
	GtkWidget *paned = gtk_paned_new(orientation);
	GtkWidget *old = GTK_WIDGET(self->pane);
	GtkWidget *parent = gtk_widget_get_parent(old);
	AiGuiPane *pane = add_pane(self);

	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), NULL);

	g_object_ref(old);
	if (GTK_IS_PANED(parent))
	{
		gboolean start = gtk_paned_get_start_child(GTK_PANED(parent)) == old;

		if (start)
			gtk_paned_set_start_child(GTK_PANED(parent), paned);
		else
			gtk_paned_set_end_child(GTK_PANED(parent), paned);
	}
	else
		adw_bin_set_child(ADW_BIN(self->splits), paned);
	gtk_widget_add_css_class(paned, "ai-split");
	gtk_paned_set_start_child(GTK_PANED(paned), old);
	gtk_paned_set_end_child(GTK_PANED(paned), GTK_WIDGET(pane));
	gtk_paned_set_shrink_start_child(GTK_PANED(paned), FALSE);
	gtk_paned_set_shrink_end_child(GTK_PANED(paned), FALSE);
	gtk_paned_set_wide_handle(GTK_PANED(paned), FALSE);
	g_object_unref(old);
	make_current(self, pane);
	if (session != NULL)
		ai_gui_window_show_session(self, session, TRUE);
	return pane;
}

void
ai_gui_window_close_pane(AiGuiWindow *self, AiGuiPane *pane)
{
	GtkWidget *parent;
	GtkWidget *sibling;
	GtkWidget *above;
	guint at = 0;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	if (self->panes->len < 2 || !g_ptr_array_find(self->panes, pane, &at))
		return;
	ai_gui_pane_set_session(pane, NULL, FALSE);
	parent = gtk_widget_get_parent(GTK_WIDGET(pane));
	g_return_if_fail(GTK_IS_PANED(parent));
	sibling = gtk_paned_get_start_child(GTK_PANED(parent)) == GTK_WIDGET(pane)
		? gtk_paned_get_end_child(GTK_PANED(parent)) : gtk_paned_get_start_child(GTK_PANED(parent));
	above = gtk_widget_get_parent(parent);
	g_object_ref(sibling);
	g_object_ref(parent);
	gtk_paned_set_start_child(GTK_PANED(parent), NULL);
	gtk_paned_set_end_child(GTK_PANED(parent), NULL);
	if (GTK_IS_PANED(above))
	{
		if (gtk_paned_get_start_child(GTK_PANED(above)) == parent)
			gtk_paned_set_start_child(GTK_PANED(above), sibling);
		else
			gtk_paned_set_end_child(GTK_PANED(above), sibling);
	}
	else
		adw_bin_set_child(ADW_BIN(self->splits), sibling);
	g_object_unref(sibling);
	g_object_unref(parent);
	g_signal_handlers_disconnect_by_data(pane, self);
	g_ptr_array_remove_index(self->panes, at);
	if (self->pane == pane)
	{
		self->pane = NULL;
		make_current(self, g_ptr_array_index(self->panes, MIN(at, self->panes->len - 1)));
	}
	else
		ai_gui_window_arrange(self);
	ai_gui_pane_focus(self->pane);
	remember_panes(self);
}

void
ai_gui_window_focus_next(AiGuiWindow *self)
{
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self));
	gboolean in_list = self->left_column != NULL && focus != NULL && gtk_widget_is_ancestor(focus, self->left_column);
	gboolean in_side = focus != NULL && gtk_widget_is_ancestor(focus, self->side);
	guint at = 0;

	g_ptr_array_find(self->panes, self->pane, &at);
	if (in_list)
		ai_gui_window_focus_pane(self, g_ptr_array_index(self->panes, 0));
	else if (!in_side && at + 1 < self->panes->len && gtk_widget_get_visible(self->center))
		ai_gui_window_focus_pane(self, g_ptr_array_index(self->panes, at + 1));
	else if (!in_side && gtk_widget_get_visible(self->side))
		ai_gui_side_focus(AI_GUI_SIDE(self->side));
	else if (ai_gui_window_get_list_shown(self) && self->layout != LAYOUT_NARROW)
		ai_gui_sidebar_focus_list(AI_GUI_SIDEBAR(self->sidebar));
	else
		ai_gui_window_focus_pane(self, g_ptr_array_index(self->panes, 0));
}

/* ================================================================
 * Pages
 * ================================================================ */

void
ai_gui_window_show_dashboard(AiGuiWindow *self, gboolean show)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	if (self->secondary)
		return;
	gtk_stack_set_visible_child_name(GTK_STACK(self->center), show ? "dashboard" : "panes");
	/* Polling stops with the page: a window showing a conversation has
	 * no use for a registry re-read every two seconds. */
	ai_gui_dashboard_set_polling(AI_GUI_DASHBOARD(self->dashboard), show);
	if (self->layout == LAYOUT_NARROW && show)
		self->list_open = FALSE;
	if (show && self->layout != LAYOUT_WIDE)
		self->side_open = FALSE;
	ai_gui_window_arrange(self);
	sync_header(self);
	if (show)
		gtk_widget_child_focus(self->dashboard, GTK_DIR_TAB_FORWARD);
	else if (self->pane != NULL)
		ai_gui_pane_focus(self->pane);
	if (gtk_window_is_active(GTK_WINDOW(self)))
		ai_gui_hub_set_focused(self->hub, show ? NULL : ai_gui_window_get_session(self));
}

gboolean
ai_gui_window_get_dashboard(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), FALSE);
	return self->center != NULL &&
		g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(self->center)), "dashboard") == 0;
}

static void
on_setup_finished(GtkWidget *setup, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	ai_gui_hub_get_settings(self->hub)->set_up = TRUE;
	ai_gui_hub_settings_changed(self->hub);
	ai_gui_window_show_welcome(self, FALSE);
}

void
ai_gui_window_show_welcome(AiGuiWindow *self, gboolean show)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	if (show && self->setup == NULL)
	{
		self->setup = ai_gui_setup_new(self);
		g_signal_connect(self->setup, "finished", G_CALLBACK(on_setup_finished), self);
		gtk_stack_add_named(GTK_STACK(self->pages), self->setup, "welcome");
	}
	gtk_stack_set_visible_child_name(GTK_STACK(self->pages), show ? "welcome" : "main");
	if (!show && self->setup != NULL)
	{
		GtkWidget *setup = self->setup;

		self->setup = NULL;
		gtk_stack_remove(GTK_STACK(self->pages), setup);
	}
	if (!show && self->pane != NULL)
	{
		if (ai_gui_window_get_session(self) == NULL && self->restored)
			ai_gui_window_new_session(self, NULL, NULL, NULL);
		ai_gui_pane_focus(self->pane);
	}
}

static void
open_directory(AiGuiWindow *self, const gchar *directory)
{
	AiGuiSessionStore *store = ai_gui_hub_get_store(self->hub);
	AiGuiSession *best = NULL;
	guint i;

	/* A conversation that is there already, the newest, over a new one. */
	for (i = 0; i < ai_gui_session_store_get_n_sessions(store); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(store, i);

		if (g_strcmp0(ai_gui_session_get_working_directory(session), directory) == 0 &&
			ai_gui_session_get_lifecycle(session) != AI_THREAD_ARCHIVED &&
			(best == NULL || ai_gui_session_get_updated_at(session) > ai_gui_session_get_updated_at(best)))
			best = session;
	}
	if (best != NULL)
		ai_gui_window_show_session(self, best, TRUE);
	else
		ai_gui_window_new_session(self, directory, NULL, NULL);
	if (self->model != NULL && ai_gui_sidebar_model_get_project(self->model) != NULL)
		ai_gui_sidebar_model_set_project(self->model, NULL);
}

typedef struct
{
	AiGuiWindow *window;
	gchar       *asked;
} DirectoryCheck;

static void
directory_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	gchar *real = realpath(data, NULL);

	if (real != NULL && g_file_test(real, G_FILE_TEST_IS_DIR))
		g_task_return_pointer(task, g_strdup(real), g_free);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY, _("No such directory: %s"), (gchar *)data);
	free(real);
}

static void
on_directory_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_task_propagate_pointer(G_TASK(result), &error);

	if (path != NULL)
		open_directory(self, path);
	else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		ai_gui_window_toast(self, "%s", error->message);
}

void
ai_gui_window_open_project(AiGuiWindow *self, const gchar *directory)
{
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));
	g_return_if_fail(directory != NULL);

	task = g_task_new(NULL, self->cancellable, on_directory_checked, g_object_ref(self));
	g_task_set_task_data(task, g_strdup(directory), g_free);
	g_task_run_in_thread(task, directory_thread);
}

void
ai_gui_window_attach_files(AiGuiWindow *self, const gchar *const *paths)
{
	GtkWidget *composer;
	gsize i;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	composer = ai_gui_window_get_composer(self);
	if (paths == NULL || composer == NULL)
		return;
	for (i = 0; paths[i] != NULL; i++)
	{
		g_autoptr(GFile) file = g_file_new_for_commandline_arg(paths[i]);

		ai_gui_composer_attach_file(AI_GUI_COMPOSER(composer), file);
	}
	ai_gui_composer_focus(AI_GUI_COMPOSER(composer));
}

void
ai_gui_window_start_draft(AiGuiWindow *self, const gchar *directory, const gchar *provider, const gchar *model, const gchar *draft, const gchar *note)
{
	AiGuiSession *session;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	session = ai_gui_window_new_session(self, directory, provider, model);
	if (session == NULL)
		return;
	if (draft != NULL)
	{
		ai_gui_session_set_draft(session, draft, -1, NULL);
		if (ai_gui_session_get_open(session))
			ai_gui_composer_set_text(AI_GUI_COMPOSER(ai_gui_window_get_composer(self)), draft);
	}
	if (note != NULL)
	{
		adw_banner_set_title(ADW_BANNER(self->banner), note);
		adw_banner_set_button_label(ADW_BANNER(self->banner), _("Dismiss"));
		g_object_set_data(G_OBJECT(self->banner), "ai-note", GINT_TO_POINTER(TRUE));
		adw_banner_set_revealed(ADW_BANNER(self->banner), TRUE);
	}
}


/* A link names a directory of somebody's choosing. Used when it is there,
 * and said either way. */
typedef struct
{
	AiGuiUri *uri;
	gboolean  exists;
} LinkCheck;

static void
link_check_free(gpointer data)
{
	LinkCheck *check = data;

	ai_gui_uri_free(check->uri);
	g_free(check);
}

static void
link_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	LinkCheck *check = data;

	check->exists = check->uri->directory != NULL && g_file_test(check->uri->directory, G_FILE_TEST_IS_DIR);
	g_task_return_boolean(task, TRUE);
}

static void
on_link_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	LinkCheck *check = g_task_get_task_data(G_TASK(result));
	AiGuiUri *uri = check->uri;
	g_autoptr(GString) note = g_string_new(_("This draft came from a link. Read it before you send it."));
	gboolean known = FALSE;
	GList *names;
	GList *iter;

	if (!g_task_propagate_boolean(G_TASK(result), NULL))
		return;
	names = ai_provider_factory_list_names();
	for (iter = names; iter != NULL; iter = iter->next)
		known = known || (uri->provider != NULL && g_strcmp0(iter->data, uri->provider) == 0);
	g_list_free_full(names, g_free);
	if (uri->n_hidden > 0)
		g_string_append_printf(note, ngettext_gui(" %u invisible character was taken out.",
			" %u invisible characters were taken out.", uri->n_hidden), uri->n_hidden);
	if (uri->directory != NULL)
		g_string_append_printf(note, check->exists ? _(" It starts in %s.") : _(" There is no directory %s here."),
			uri->directory);
	if (uri->provider != NULL && !known)
		g_string_append_printf(note, _(" There is no provider \"%s\"."), uri->provider);
	ai_gui_window_start_draft(self, check->exists ? uri->directory : NULL, known ? uri->provider : NULL,
		known ? uri->model : NULL, uri->prompt, note->str);
}

void
ai_gui_window_open_uri(AiGuiWindow *self, const gchar *address)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GTask) task = NULL;
	AiGuiUri *uri;
	LinkCheck *check;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	uri = ai_gui_uri_parse(address, &error);
	if (uri == NULL)
	{
		ai_gui_window_toast(self, "%s", error->message);
		return;
	}
	check = g_new0(LinkCheck, 1);
	check->uri = uri;
	task = g_task_new(NULL, self->cancellable, on_link_checked, g_object_ref(self));
	g_task_set_task_data(task, check, link_check_free);
	g_task_run_in_thread(task, link_thread);
}

/* ================================================================
 * Appearance
 * ================================================================ */

/*
 * The chrome follows the stylesheet by itself; the transcript does not.
 * Registered once for the window's lifetime so it also covers the change
 * nobody here initiated -- the desktop going dark at sunset.
 */
static void
on_appearance_changed(gpointer user_data)
{
	AiGuiWindow *self = user_data;
	guint i;

	for (i = 0; i < self->panes->len; i++)
		ai_gui_chat_view_restyle(AI_GUI_CHAT_VIEW(ai_gui_pane_get_chat(g_ptr_array_index(self->panes, i))));
}

void
ai_gui_window_set_theme(AiGuiWindow *self, const gchar *name)
{
	AiGuiSettings *settings;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	settings = ai_gui_hub_get_settings(self->hub);
	if (!ai_gui_style_set_theme(name))
	{
		ai_gui_window_toast(self, _("No theme called '%s'."), name);
		return;
	}
	/* One for day and one for night: the choice is for the one it is. */
	if (settings->follow_scheme)
		g_set_str(ai_gui_style_get_wants_dark() ? &settings->dark_theme : &settings->light_theme, name);
	else
		ai_gui_settings_set_theme(settings, name);
	settings->theme_chosen = TRUE;
	ai_gui_hub_settings_changed(self->hub);
}

void
ai_gui_window_set_color_scheme(AiGuiWindow *self, const gchar *name)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	if (!ai_gui_style_set_color_scheme(name))
		return;
	ai_gui_settings_set_color_scheme(ai_gui_hub_get_settings(self->hub), name);
	ai_gui_hub_settings_changed(self->hub);
}

/* ================================================================
 * What the store and the hub tell
 * ================================================================ */

static gboolean
is_front(AiGuiWindow *self)
{
	GtkWindow *active = gtk_application_get_active_window(gtk_window_get_application(GTK_WINDOW(self)));

	return active == GTK_WINDOW(self) || (active == NULL && !self->secondary);
}

static void
on_store_notice(AiGuiSessionStore *store, AiGuiSession *session, const gchar *text, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	/* Of one on screen in another window: said there. */
	if (session != NULL && pane_showing(self, session) == NULL && window_showing(self, session) != NULL)
		return;
	if (!is_front(self) && (session == NULL || pane_showing(self, session) == NULL))
		return;
	if (session != NULL && session != ai_gui_window_get_session(self))
		ai_gui_window_toast(self, "%s: %s", ai_gui_session_get_title(session), text);
	else
		ai_gui_window_toast(self, "%s", text);
}

static void
on_turn_finished(AiGuiSessionStore *store, AiGuiSession *session, gboolean ok, const gchar *message, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (session == ai_gui_window_get_session(self))
	{
		/* A turn can have linked work through a tool or a /work
		 * assignment that resolved while it ran. */
		ai_gui_window_refresh_links(self);
		gtk_accessible_announce(GTK_ACCESSIBLE(self), ok ? _("The answer is complete.")
			: message != NULL ? message : _("Stopped."), GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
	}
	if (!ok && message != NULL && is_front(self) && pane_showing(self, session) != NULL)
		ai_gui_window_toast(self, "%s", message);
}

static void
on_agent_finished(AiGuiSessionStore *store, AiGuiSession *session, const gchar *agent, gint state, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	/*
	 * That an agent finished, never what it said: an answer nobody asked
	 * for costs a person's attention as it costs a model's context.
	 */
	if (pane_showing(self, session) != NULL)
		ai_gui_window_toast(self, _("Agent %s: %s"), agent, ai_agent_state_to_string((AiAgentState)state));
}

static void
on_builtin(AiGuiSessionStore *store, AiGuiSession *session, AiCommandResult *command, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	/* One that was queued and comes to its turn now. */
	if (pane_showing(self, session) != NULL || (is_front(self) && window_showing(self, session) == NULL))
		ai_gui_commands_handle(self, session, ai_command_result_get_name(command),
			ai_command_result_get_arguments(command));
}

/* The list is there: what was on screen last time, or what was asked for. */
static void
on_loaded(AiGuiSessionStore *store, guint n, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);
	const AiGuiOptions *options = ai_gui_hub_get_options(self->hub);
	g_auto(GStrv) panes = g_strdupv(settings->panes);
	AiGuiPane *front = NULL;
	gboolean asked = options->provider != NULL || options->model != NULL || options->continue_session ||
		options->sets != NULL;
	guint i;

	if (self->restored)
		return;
	/* A provider, a model or a session on the command line is a new
	 * conversation with them, in front of the old ones. */
	if (!asked && ai_gui_window_get_session(self) == NULL)
	{
		for (i = 0; panes != NULL && panes[i] != NULL; i++)
		{
			gboolean current = panes[i][0] == '*';
			AiGuiSession *session = ai_gui_session_store_lookup(store, panes[i] + (current ? 1 : 0));

			if (session == NULL || pane_showing(self, session) != NULL)
				continue;
			if (ai_gui_window_get_session(self) != NULL)
				ai_gui_window_split(self, GTK_ORIENTATION_HORIZONTAL, NULL);
			ai_gui_pane_set_session(self->pane, session, FALSE);
			if (current)
				front = self->pane;
		}
		if (front != NULL)
			make_current(self, front);
		if (ai_gui_window_get_session(self) == NULL && n > 0 && settings->panes == NULL)
			ai_gui_pane_set_session(self->pane, ai_gui_sidebar_model_step(self->model, NULL, 1), FALSE);
	}
	if (ai_gui_window_get_session(self) == NULL)
		ai_gui_window_new_session(self, NULL, NULL, NULL);
	self->restored = TRUE;
	sync_current(self);
	remember_panes(self);
	if (!settings->set_up && n == 0 && !asked)
		ai_gui_window_show_welcome(self, TRUE);
	else if (options->dashboard)
		ai_gui_window_show_dashboard(self, TRUE);
	else
		ai_gui_pane_focus(self->pane);
}

static void
on_store_changed(GListModel *store, guint position, guint removed, guint added, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	guint i;

	if (removed == 0 || !self->restored)
		return;
	/* A pane whose session was removed shows the next one of the list. */
	for (i = 0; i < self->panes->len; i++)
	{
		AiGuiPane *pane = g_ptr_array_index(self->panes, i);
		AiGuiSession *session = ai_gui_pane_get_session(pane);
		AiGuiSession *next = NULL;

		if (session == NULL || ai_gui_session_store_find(AI_GUI_SESSION_STORE(store), session, NULL))
			continue;
		if (self->model != NULL)
			next = ai_gui_sidebar_model_step(self->model, NULL, 1);
		if (next != NULL && pane_showing(self, next) != NULL)
			next = NULL;
		ai_gui_pane_set_session(pane, next, FALSE);
		if (next == NULL && self->secondary)
			gtk_window_close(GTK_WINDOW(self));
	}
	sync_current(self);
	remember_panes(self);
}

static void
on_config_changed(AiGuiHub *hub, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	ai_gui_keys_reload(self->keys, ai_gui_hub_get_config(hub));
	sync_mode_badge(self);
}

static void
on_open_session(AiGuiHub *hub, AiGuiSession *session, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (self->secondary)
		return;
	gtk_window_present(GTK_WINDOW(self));
	if (session != NULL)
		ai_gui_window_show_session(self, session, TRUE);
}

static void
on_active_changed(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	AiGuiWindow *self = AI_GUI_WINDOW(object);
	gboolean active = gtk_window_is_active(GTK_WINDOW(self));

	if (self->leaving)
		return;
	/* A report is a CLI subprocess: a window behind a browser has no
	 * business starting one every minute. */
	ai_gui_quota_set_active(AI_GUI_QUOTA(self->quota), active);
	ai_gui_hub_set_focused(self->hub, active && !ai_gui_window_get_dashboard(self)
		? ai_gui_window_get_session(self) : NULL);
}

/* ================================================================
 * The list's signals
 * ================================================================ */

static void
on_session_chosen(AiGuiSidebar *sidebar, AiGuiSession *session, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self));
	/* Walking through the list with the arrows stays in the list. */
	gboolean by_key = focus != NULL && gtk_widget_is_ancestor(focus, self->sidebar) &&
		gtk_widget_get_state_flags(focus) & GTK_STATE_FLAG_FOCUS_VISIBLE && self->layout != LAYOUT_NARROW;

	ai_gui_window_show_session(self, session, !by_key);
}

static void
on_heading_toggled(AiGuiSidebar *sidebar, const gchar *key, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);

	g_strfreev(settings->collapsed);
	settings->collapsed = ai_gui_sidebar_model_toggle(self->model, key);
	ai_gui_hub_settings_changed(self->hub);
}

static void
on_context_menu(AiGuiSidebar *sidebar, gdouble x, gdouble y, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	g_autolist(AiGuiSession) sessions = ai_gui_sidebar_dup_selected(sidebar);

	if (sessions != NULL)
		ai_gui_window_popup_session_menu(self, GTK_WIDGET(sidebar), x, y, sessions);
}

static void
move_session(AiGuiWindow *self, const gchar *id, const gchar *key)
{
	AiGuiSession *session = ai_gui_session_store_lookup(ai_gui_hub_get_store(self->hub), id);
	g_autofree gchar *label = NULL;
	const gchar *native;

	if (session == NULL || g_strcmp0(ai_gui_session_get_project(session), key) == 0)
		return;
	if (g_str_equal(key, "pinned"))
	{
		ai_gui_session_set_pinned(session, TRUE);
		return;
	}
	if (g_str_equal(key, "settled") || g_str_equal(key, "archived"))
	{
	{
		ai_gui_session_set_lifecycle(session, g_str_equal(key, "settled") ? AI_THREAD_SETTLED : AI_THREAD_ARCHIVED, 0);
		if (g_str_equal(key, "settled"))
			ai_gui_project_settled(self, session);
	}
		return;
	}
	if (!g_path_is_absolute(key))
		return;
	/* A wrapped CLI's session belongs to the directory it began in. */
	native = ai_gui_session_get_field(session, "native-session-id");
	label = ai_project_label_for_path(key);
	if (native != NULL || ai_gui_session_get_busy(session))
	{
		ai_gui_window_toast(self, ai_gui_session_get_busy(session)
			? _("It is working. Move it to %s when it is done.")
			: _("Its history belongs to the directory it began in. Start a session in %s instead."), label);
		return;
	}
	ai_gui_session_set_working_directory(session, key);
	ai_gui_window_toast(self, _("Moved to %s"), label);
}

static void
on_session_dropped(GtkWidget *widget, const gchar *id, const gchar *key, gpointer user_data)
{
	move_session(user_data, id, key);
}

static void
on_project_dropped(AiGuiRail *rail, const gchar *dragged, const gchar *before, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);
	g_autoptr(GPtrArray) projects = NULL;
	GPtrArray *order;
	guint i;

	if (g_strcmp0(dragged, before) == 0)
		return;
	projects = ai_gui_sidebar_model_dup_projects(self->model);
	order = g_ptr_array_new();
	for (i = 0; i < projects->len; i++)
	{
		const AiGuiProject *project = g_ptr_array_index(projects, i);

		if (g_strcmp0(project->path, before) == 0)
			g_ptr_array_add(order, g_strdup(dragged));
		if (g_strcmp0(project->path, dragged) != 0)
			g_ptr_array_add(order, g_strdup(project->path));
	}
	g_ptr_array_add(order, NULL);
	g_strfreev(settings->project_order);
	settings->project_order = (gchar **)g_ptr_array_free(order, FALSE);
	ai_gui_sidebar_model_set_project_order(self->model, (const gchar * const *)settings->project_order);
	ai_gui_hub_settings_changed(self->hub);
}

static void
sync_list_title(AiGuiWindow *self)
{
	const gchar *project = ai_gui_sidebar_model_get_project(self->model);
	g_autofree gchar *label = project != NULL ? ai_project_label_for_path(project) : g_strdup(_("Sessions"));

	adw_window_title_set_title(ADW_WINDOW_TITLE(self->list_title), label);
}

static void
on_project_selected(AiGuiRail *rail, const gchar *project, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	const gchar *shown = ai_gui_sidebar_model_get_project(self->model);

	/* the same again is all of them */
	ai_gui_sidebar_model_set_project(self->model, project != NULL && g_strcmp0(project, shown) == 0 ? NULL : project);
	sync_list_title(self);
}

static void
on_side_changed(AiGuiSide *side, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSettings *settings;

	if (ai_gui_side_get_n_panels(side) == 0 && self->side_open && self->restored)
		ai_gui_window_show_side(self, FALSE);
	if (self->secondary || !self->restored)
		return;
	settings = ai_gui_hub_get_settings(self->hub);
	g_strfreev(settings->panels);
	settings->panels = ai_gui_side_dup_state(side);
	ai_gui_hub_settings_changed(self->hub);
}

/* ---- The dashboard's ---- */

static void
on_dashboard_activated(AiGuiDashboard *dashboard, AiGuiSession *session, gpointer user_data)
{
	ai_gui_window_show_session(user_data, session, TRUE);
}

static void
on_dashboard_closed(AiGuiDashboard *dashboard, gpointer user_data)
{
	ai_gui_window_show_dashboard(user_data, FALSE);
}

static void
on_dashboard_project(AiGuiDashboard *dashboard, const gchar *directory, gpointer user_data)
{
	ai_gui_window_open_project(user_data, directory);
}

/* A record of the dashboard whose program is gone: its thread when there
 * is one, else a new conversation that resumes the engine's session. */
static void
on_dashboard_resume(AiGuiDashboard *dashboard, AiWorkSession *work, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	AiGuiSession *session = ai_gui_session_store_lookup(ai_gui_hub_get_store(self->hub), ai_work_session_get_id(work));
	g_autoptr(AiThread) thread = NULL;
	g_autoptr(AiGuiSession) fresh = NULL;

	if (session != NULL)
	{
		ai_gui_window_show_session(self, session, TRUE);
		return;
	}
	if (!ai_gui_work_can_resume(work))
	{
		ai_gui_window_toast(self, _("Only a session that ended, with a session id of its provider, can be resumed."));
		return;
	}
	thread = ai_thread_new(ai_work_session_get_id(work));
	ai_thread_set_field(thread, "directory", ai_work_session_get_field(work, "directory"));
	ai_thread_set_field(thread, "project", ai_work_session_get_field(work, "project"));
	ai_thread_set_field(thread, "provider", ai_work_session_get_field(work, "provider"));
	ai_thread_set_field(thread, "model", ai_work_session_get_field(work, "model"));
	ai_thread_set_field(thread, "native-session-id", ai_work_session_get_field(work, "provider-session"));
	ai_thread_set_title(thread, ai_work_session_get_field(work, "title"), AI_THREAD_TITLE_PERSON);
	ai_thread_record_activity(thread, g_get_real_time());
	fresh = ai_gui_session_new_for_thread(thread, ai_gui_hub_get_options(self->hub));
	ai_gui_session_store_add(ai_gui_hub_get_store(self->hub), fresh);
	ai_gui_window_show_session(self, fresh, TRUE);
}

static void
on_dashboard_worktree(AiGuiDashboard *dashboard, AiWorkSession *work, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	g_autofree gchar *line = NULL;

	g_object_set_data_full(G_OBJECT(self), "ai-worktree-from",
		g_strdup(ai_work_session_get_field(work, "directory")), g_free);
	line = g_strdup("new-session-worktree");
	ai_actions_run(ai_gui_window_get_actions(self), line);
}

/* ================================================================
 * Linked work
 * ================================================================ */

static void
on_link_row_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiWindow *self = user_data;
	const gchar *url = g_object_get_data(G_OBJECT(button), "ai-url");
	g_autoptr(GError) error = NULL;

	if (url != NULL && !ai_gui_work_open_url(url, &error))
		ai_gui_window_toast(self, "%s", error->message);
}

void
ai_gui_window_refresh_links(AiGuiWindow *self)
{
	AiWorkSession *work;
	GtkWidget *child;
	g_auto(GStrv) links = NULL;
	guint i;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	while ((child = gtk_widget_get_first_child(self->links_list)) != NULL)
		gtk_box_remove(GTK_BOX(self->links_list), child);

	work = ai_gui_window_get_session(self) != NULL ? ai_gui_session_get_work(ai_gui_window_get_session(self))
	                             : NULL;

	if (work == NULL)
	{
		gtk_widget_set_visible(self->links_button, FALSE);
		return;
	}

	links = ai_work_session_dup_links(work);
	gtk_widget_set_visible(self->links_button, links[0] != NULL);

	for (i = 0; links[i] != NULL; i++)
	{
		const gchar *state = ai_work_session_get_link_state(work, links[i]);
		const gchar *title = ai_work_session_get_link_title(work, links[i]);
		g_autofree gchar *number = g_path_get_basename(links[i]);
		g_autofree gchar *label = NULL;
		GtkWidget *button;

		/*
		 * Number, cached state, then title -- the order ai-tui uses, so
		 * the same link reads the same way in both. The state is cached
		 * and says so by being beside the number rather than replacing
		 * it: a stale "open" must not look like a fresh fetch.
		 */
		label = g_strdup_printf("#%s%s%s\n%s", number,
			state != NULL && *state != '\0' ? "  ·  " : "",
			state != NULL ? state : "",
			title != NULL && *title != '\0' ? title : links[i]);

		button = gtk_button_new_with_label(label);
		gtk_widget_add_css_class(button, "flat");
		gtk_button_set_can_shrink(GTK_BUTTON(button), TRUE);
		gtk_widget_set_tooltip_text(button, links[i]);
		g_object_set_data_full(G_OBJECT(button), "ai-url",
		                       g_strdup(links[i]), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_link_row_clicked),
		                 self);

		{
			GtkWidget *content = gtk_button_get_child(GTK_BUTTON(button));

			if (GTK_IS_LABEL(content))
			{
				gtk_label_set_xalign(GTK_LABEL(content), 0.0f);
				gtk_label_set_ellipsize(GTK_LABEL(content),
				                        PANGO_ELLIPSIZE_END);
			}
		}

		gtk_box_append(GTK_BOX(self->links_list), button);
	}
}

/* ================================================================
 * Updates
 * ================================================================ */

/* Whether any session in this window has a turn in flight. An update
 * replaces the binaries under all of them, so one busy session is
 * enough to refuse. */
static gboolean
window_any_busy(AiGuiWindow *self)
{
	guint i;
	guint n = ai_gui_session_store_get_n_sessions(ai_gui_hub_get_store(self->hub));

	for (i = 0; i < n; i++)
	{
		if (ai_gui_session_get_busy(ai_gui_session_store_get(ai_gui_hub_get_store(self->hub), i)))
			return TRUE;
	}
	return FALSE;
}

/*
 * The banner says what is happening; the header's button is the one
 * thing to do about it -- Update, or Restart now once a newer build is
 * installed. The decision is the GTK-free controller's; this maps it.
 */
void
ai_gui_window_update_refresh(AiGuiWindow *self)
{
	g_autofree gchar *text = NULL;
	AiGuiUpdateAction action;
	gboolean sensitive = FALSE;

	if (self->update == NULL || self->update_button == NULL)
		return;
	if (g_object_get_data(G_OBJECT(self->banner), "ai-note") != NULL)
		return;
	text = ai_gui_update_dup_banner(self->update);
	adw_banner_set_title(ADW_BANNER(self->banner), text != NULL ? text : "");
	adw_banner_set_revealed(ADW_BANNER(self->banner), text != NULL);

	action = ai_gui_update_get_action(self->update, window_any_busy(self), &sensitive);
	gtk_button_set_label(GTK_BUTTON(self->update_button),
		action == AI_GUI_UPDATE_ACTION_RESTART ? _("Restart now") : _("Update"));
	gtk_widget_set_tooltip_text(self->update_button,
		action == AI_GUI_UPDATE_ACTION_RESTART
			? _("Save every session and start the newly installed ai-gui")
			: sensitive ? _("Pull, rebuild and install the latest ai-glib")
			            : _("Unavailable while a turn or an update is running"));
	gtk_widget_set_sensitive(self->update_button, sensitive);
	gtk_widget_set_visible(self->update_button, action != AI_GUI_UPDATE_ACTION_NONE);
}

static void
on_update_changed(AiGuiUpdate *update, gpointer user_data)
{
	ai_gui_window_update_refresh(user_data);
}

/* Steps and outcomes go to the transcript the person is looking at. */
static void
on_update_message(AiGuiUpdate *update, const gchar *text, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (ai_gui_window_get_session(self) != NULL)
		ai_gui_commands_say(ai_gui_window_get_session(self), "%s", text);
	else
		ai_gui_window_toast(self, "%s", text);
}

/*
 * Restart: every window closes -- which saves its sessions, exactly as
 * quitting does -- and main() then replaces the process with the binary
 * just installed. Spawning it from here instead would race the bus name
 * this unique application still owns.
 */
static void
window_restart(AiGuiWindow *self)
{
	GtkApplication *app = gtk_window_get_application(GTK_WINDOW(self));
	g_autofree gchar *path = ai_gui_update_dup_restart_path(self->update);
	g_autoptr(GList) windows = NULL;
	GList *iter;

	if (path == NULL || !g_file_test(path, G_FILE_TEST_IS_EXECUTABLE))
	{
		ai_gui_window_toast(self, _("The new ai-gui is not where it was installed; start it by hand."));
		return;
	}

	ai_gui_request_restart(path);
	windows = app != NULL ? g_list_copy(gtk_application_get_windows(app))
	                      : g_list_prepend(NULL, self);
	for (iter = windows; iter != NULL; iter = iter->next)
		gtk_window_close(GTK_WINDOW(iter->data));
}

static void
on_update_clicked(GtkButton *button, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	gboolean busy = window_any_busy(self);
	gboolean sensitive = FALSE;
	AiGuiUpdateAction action = ai_gui_update_get_action(self->update, busy, &sensitive);

	/* The button follows only this session's turn; another session's
	 * may have started since it was drawn. Check again at the click. */
	if (action == AI_GUI_UPDATE_ACTION_RESTART && sensitive)
		window_restart(self);
	else if (action == AI_GUI_UPDATE_ACTION_RESTART)
		on_update_message(self->update,
			_("A turn is running. Stop it or let it finish, then restart."), self);
	else
		ai_gui_update_run(self->update, busy);
	ai_gui_window_update_refresh(self);
}

void
ai_gui_window_update(
	AiGuiWindow *self,
	const gchar *arguments
){
	g_autofree gchar *args = NULL;

	g_return_if_fail(AI_GUI_IS_WINDOW(self));

	args = g_strstrip(g_strdup(arguments != NULL ? arguments : ""));
	if (g_str_equal(args, "status"))
		ai_gui_update_check(self->update);
	else if (args[0] == '\0')
		ai_gui_update_run(self->update, window_any_busy(self));
	else
		on_update_message(self->update, _("Usage: /update [status]"), self);
}


/* ================================================================
 * Leaving
 * ================================================================ */

static void
on_left(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_gui_hub_shutdown_finish(AI_GUI_HUB(source), result, &error))
		g_debug("ai-gui: %s", error->message);
	self->left = TRUE;
	gtk_window_close(GTK_WINDOW(self));
}

static void
on_leave_now(GtkButton *button, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	self->left = TRUE;
	gtk_window_close(GTK_WINDOW(self));
}

static GtkWidget *
build_leaving(AiGuiWindow *self)
{
	GtkWidget *page = adw_status_page_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	GtkWidget *spinner = GTK_WIDGET(adw_spinner_new());
	GtkWidget *now = gtk_button_new_with_label(_("Leave now"));

	adw_status_page_set_title(ADW_STATUS_PAGE(page), _("Finishing up"));
	adw_status_page_set_description(ADW_STATUS_PAGE(page),
		_("Turns are being stopped and everything that was said is being saved. This takes a few seconds at most."));
	gtk_widget_set_size_request(spinner, 32, 32);
	gtk_widget_set_halign(now, GTK_ALIGN_CENTER);
	g_signal_connect(now, "clicked", G_CALLBACK(on_leave_now), self);
	gtk_box_append(GTK_BOX(box), spinner);
	gtk_box_append(GTK_BOX(box), now);
	adw_status_page_set_child(ADW_STATUS_PAGE(page), box);
	return page;
}

static void
remember_shape(AiGuiWindow *self)
{
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);
	AiActions *actions = ai_gui_window_get_actions(self);
	AiMinibuffer *minibuffer = ai_gui_window_get_minibuffer(self);
	g_auto(GStrv) names = NULL;
	guint i;

	if (self->secondary)
		return;
	settings->maximized = gtk_window_is_maximized(GTK_WINDOW(self));
	if (!settings->maximized && !gtk_window_is_fullscreen(GTK_WINDOW(self)))
	{
		settings->width = gtk_widget_get_width(GTK_WIDGET(self));
		settings->height = gtk_widget_get_height(GTK_WIDGET(self));
	}
	g_strfreev(settings->recent_actions);
	settings->recent_actions = ai_actions_dup_recent(actions);
	names = ai_minibuffer_list_histories(minibuffer);
	for (i = 0; names != NULL && names[i] != NULL; i++)
		g_hash_table_replace(settings->histories, g_strdup(names[i]), ai_minibuffer_dup_history(minibuffer, names[i]));
}

static void
on_discard_answer(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) self = user_data;

	self->asking_to_leave = FALSE;
	if (g_strcmp0(adw_alert_dialog_choose_finish(ADW_ALERT_DIALOG(source), result), "close") != 0)
		return;
	self->no_questions = TRUE;
	gtk_window_close(GTK_WINDOW(self));
}

gboolean
ai_gui_window_get_is_main(AiGuiWindow *self)
{
	g_return_val_if_fail(AI_GUI_IS_WINDOW(self), FALSE);
	return !self->secondary;
}

/* Ended by a signal: nobody may be there to answer. */
void
ai_gui_window_leave(AiGuiWindow *self)
{
	g_return_if_fail(AI_GUI_IS_WINDOW(self));
	self->no_questions = TRUE;
	gtk_window_close(GTK_WINDOW(self));
}

static gboolean
on_close_request(GtkWindow *window, gpointer user_data)
{
	AiGuiWindow *self = AI_GUI_WINDOW(window);
	guint i;

	if (self->left)
		return GDK_EVENT_PROPAGATE;
	if (self->leaving || self->asking_to_leave)
		return GDK_EVENT_STOP;
	if (!self->no_questions && ai_gui_files_dup_unsaved != NULL)
	{
		g_auto(GStrv) unsaved = ai_gui_files_dup_unsaved(GTK_WIDGET(self));

		if (unsaved[0] != NULL)
		{
			AdwDialog *dialog = ai_gui_unsaved_dialog_new(unsaved, _("Closing the window loses what was typed in them."),
				_("Close and lose it"));

			self->asking_to_leave = TRUE;
			adw_alert_dialog_choose(ADW_ALERT_DIALOG(dialog), GTK_WIDGET(self), NULL, on_discard_answer,
				g_object_ref(self));
			return GDK_EVENT_STOP;
		}
	}
	for (i = 0; i < self->panes->len; i++)
		ai_gui_pane_keep_draft(g_ptr_array_index(self->panes, i));
	if (self->secondary)
	{
		/* only this view of it ends */
		for (i = 0; i < self->panes->len; i++)
			ai_gui_pane_set_session(g_ptr_array_index(self->panes, i), NULL, FALSE);
		ai_gui_quota_shutdown(AI_GUI_QUOTA(self->quota));
		return GDK_EVENT_PROPAGATE;
	}
	self->leaving = TRUE;
	/* a dialog in front of it would be asked first, and keep the window */
	{
		AdwDialog *dialog;

		while ((dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self))) != NULL)
			adw_dialog_force_close(dialog);
	}
	remember_shape(self);
	/* The others are views of the same sessions. */
	{
		g_autoptr(GList) windows = g_list_copy(gtk_application_get_windows(gtk_window_get_application(window)));
		GList *iter;

		for (iter = windows; iter != NULL; iter = iter->next)
			if (iter->data != self)
				gtk_window_close(GTK_WINDOW(iter->data));
	}
	ai_gui_hub_set_focused(self->hub, NULL);
	ai_gui_dashboard_set_polling(AI_GUI_DASHBOARD(self->dashboard), FALSE);
	/* Reporting work is cancelled and drained while the widget tree is
	 * still whole; a drain iterates the main context and a half-torn
	 * window is not somewhere to re-enter. */
	ai_gui_quota_shutdown(AI_GUI_QUOTA(self->quota));
	if (self->update != NULL)
	{
		ai_gui_update_shutdown(self->update);
		ai_gui_update_drain(self->update);
	}
	for (i = 0; i < self->panes->len; i++)
		ai_gui_pane_set_session(g_ptr_array_index(self->panes, i), NULL, FALSE);
	sync_current(self);
	gtk_stack_set_visible_child_name(GTK_STACK(self->pages), "leaving");
	ai_gui_hub_shutdown_async(self->hub, on_left, g_object_ref(self));
	return GDK_EVENT_STOP;
}

/* ================================================================
 * Building
 * ================================================================ */

void
ai_gui_window_describe(AiGuiWindow *self, JsonBuilder *builder)
{
	static const gchar *layouts[] = { "wide", "medium", "narrow" };
	AiGuiSession *session = ai_gui_window_get_session(self);
	const gchar *panel = ai_gui_side_get_current(AI_GUI_SIDE(self->side));
	g_autofree gchar *draft = session != NULL && ai_gui_session_get_open(session)
		? ai_gui_composer_get_text(AI_GUI_COMPOSER(ai_gui_window_get_composer(self))) : NULL;
	AiTranscript *transcript = session != NULL ? ai_gui_session_get_transcript(session) : NULL;

#define ADD_TEXT(name, value) \
	json_builder_set_member_name(builder, name); \
	json_builder_add_string_value(builder, value)
#define ADD_INT(name, value) \
	json_builder_set_member_name(builder, name); \
	json_builder_add_int_value(builder, value)
#define ADD_BOOL(name, value) \
	json_builder_set_member_name(builder, name); \
	json_builder_add_boolean_value(builder, value)

	ADD_TEXT("title", session != NULL ? ai_gui_session_get_title(session) : "");
	ADD_TEXT("session", session != NULL ? ai_gui_session_get_id(session) : "");
	ADD_BOOL("open", session != NULL && ai_gui_session_get_open(session));
	ADD_BOOL("busy", session != NULL && ai_gui_session_get_busy(session));
	ADD_TEXT("provider", session != NULL ? ai_gui_session_get_provider_id(session) : "");
	ADD_TEXT("model", session != NULL && ai_gui_session_get_model(session) != NULL ? ai_gui_session_get_model(session) : "");
	ADD_TEXT("mode", session != NULL ? ai_permission_mode_to_string(ai_gui_session_get_access_mode(session)) : "");
	{
		g_autofree gchar *access = session != NULL ? ai_gui_session_dup_access(session, NULL, NULL) : NULL;
		AiContextMeter *meter = session != NULL && ai_gui_session_get_open(session)
			? ai_conversation_get_context_meter(ai_gui_session_get_conversation(session)) : NULL;
		g_autofree gchar *full = meter != NULL ? ai_context_meter_dup_short_text(meter) : NULL;

		ADD_TEXT("access", access != NULL ? access : "");
		ADD_TEXT("meter", full != NULL ? full : "");
	}
	ADD_TEXT("read-only", session != NULL && ai_gui_session_get_read_only(session) != NULL
		? ai_gui_session_get_read_only(session) : "");
	ADD_TEXT("directory", session != NULL ? ai_gui_session_get_working_directory(session) : "");
	ADD_TEXT("lifecycle", session != NULL && ai_gui_session_get_pinned(session) ? "pinned"
		: session != NULL && ai_gui_session_get_lifecycle(session) == AI_THREAD_ARCHIVED ? "archived" : "");
	ADD_INT("blocks", transcript != NULL ? ai_transcript_get_n_blocks(transcript) : 0);
	ADD_INT("queued", session != NULL ? ai_gui_session_get_queued(session) : 0);
	ADD_TEXT("draft", draft != NULL ? draft : "");
	ADD_TEXT("panel", gtk_widget_get_visible(self->side) ? (panel != NULL ? panel : "none") : "");
	ADD_INT("panes", self->panes->len);
	ADD_INT("sessions", ai_gui_session_store_get_n_sessions(ai_gui_hub_get_store(self->hub)));
	ADD_INT("rows", self->model != NULL ? g_list_model_get_n_items(G_LIST_MODEL(self->model)) : 0);
	ADD_INT("waiting", ai_gui_hub_get_n_waiting(self->hub));
	ADD_TEXT("layout", layouts[self->layout]);
	ADD_BOOL("list", ai_gui_window_get_list_shown(self));
	ADD_BOOL("conversation", gtk_widget_get_visible(self->right_column) && gtk_widget_get_visible(self->center));
	ADD_BOOL("dashboard", ai_gui_window_get_dashboard(self));
	ADD_TEXT("page", gtk_stack_get_visible_child_name(GTK_STACK(self->pages)));
	ADD_TEXT("theme", ai_gui_style_get_theme());
	ADD_INT("zoom", ai_gui_hub_get_settings(self->hub)->zoom);
	ADD_TEXT("banner", adw_banner_get_revealed(ADW_BANNER(self->banner)) ? adw_banner_get_title(ADW_BANNER(self->banner)) : "");
	ADD_BOOL("zen", self->zen);
	/* whether requests are shown as cards in this build */
	ADD_BOOL("cards", ai_gui_conversation_attach != NULL);
#undef ADD_TEXT
#undef ADD_INT
#undef ADD_BOOL
}

static GtkWidget *
build_left(AiGuiWindow *self)
{
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *filter = gtk_menu_button_new();
	g_autoptr(GMenu) menu = g_menu_new();
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);

	self->model = ai_gui_sidebar_model_new(ai_gui_hub_get_store(self->hub));
	ai_gui_sidebar_model_set_show_archived(self->model, settings->show_archived);
	ai_gui_sidebar_model_set_collapsed(self->model, (const gchar * const *)settings->collapsed);
	ai_gui_sidebar_model_set_project_order(self->model, (const gchar * const *)settings->project_order);

	self->left_header = adw_header_bar_new();
	self->list_title = adw_window_title_new(_("Sessions"), NULL);
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(self->left_header), self->list_title);
	adw_header_bar_pack_start(ADW_HEADER_BAR(self->left_header),
		ai_gui_keys_icon_button(self->keys, "tab-new-symbolic", "new-session", _("New session in this project")));
	g_menu_append(menu, _("New session in a worktree…"), "win.run::new-session-worktree");
	g_menu_append(menu, _("Show archived sessions"), "win.show-archived");
	g_menu_append(menu, _("Undo the last removal"), "win.run::undo-delete");
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(filter), "view-more-symbolic");
	gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(filter), G_MENU_MODEL(menu));
	gtk_widget_set_tooltip_text(filter, _("What the list shows"));
	gtk_accessible_update_property(GTK_ACCESSIBLE(filter), GTK_ACCESSIBLE_PROPERTY_LABEL, _("What the list shows"), -1);
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->left_header), filter);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), self->left_header);

	self->rail = ai_gui_rail_new(self->model, self->keys);
	g_signal_connect(self->rail, "project-selected", G_CALLBACK(on_project_selected), self);
	g_signal_connect(self->rail, "project-dropped", G_CALLBACK(on_project_dropped), self);
	g_signal_connect(self->rail, "session-dropped", G_CALLBACK(on_session_dropped), self);
	self->sidebar = ai_gui_sidebar_new(self->model);
	gtk_widget_set_hexpand(self->sidebar, TRUE);
	g_signal_connect(self->sidebar, "session-chosen", G_CALLBACK(on_session_chosen), self);
	g_signal_connect(self->sidebar, "heading-toggled", G_CALLBACK(on_heading_toggled), self);
	g_signal_connect(self->sidebar, "context-menu", G_CALLBACK(on_context_menu), self);
	g_signal_connect(self->sidebar, "session-dropped", G_CALLBACK(on_session_dropped), self);
	gtk_box_append(GTK_BOX(row), self->rail);
	gtk_box_append(GTK_BOX(row), self->sidebar);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), row);
	gtk_widget_add_css_class(toolbar, "ai-left");
	return toolbar;
}

static void
on_back(GtkButton *button, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	if (self->side_open)
		ai_gui_window_show_side(self, FALSE);
	else if (ai_gui_window_get_dashboard(self))
		ai_gui_window_show_dashboard(self, FALSE);
	else
		ai_gui_window_show_list(self, TRUE);
}

static void
on_banner_button(AdwBanner *banner, gpointer user_data)
{
	AiGuiWindow *self = user_data;

	g_object_set_data(G_OBJECT(banner), "ai-note", NULL);
	adw_banner_set_revealed(banner, FALSE);
	adw_banner_set_button_label(banner, NULL);
	ai_gui_window_update_refresh(self);
}

static GtkWidget *
build_right(AiGuiWindow *self)
{
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *menu_button = gtk_menu_button_new();
	GtkWidget *links = gtk_popover_new();
	GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	g_autoptr(GMenuModel) menu = ai_gui_window_build_menu();

	self->right_header = adw_header_bar_new();
	self->title = adw_window_title_new("ai-gui", NULL);
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(self->right_header), self->title);

	self->back = gtk_button_new_from_icon_name("go-previous-symbolic");
	gtk_widget_set_tooltip_text(self->back, _("Back"));
	g_signal_connect(self->back, "clicked", G_CALLBACK(on_back), self);
	adw_header_bar_pack_start(ADW_HEADER_BAR(self->right_header), self->back);
	self->list_button = ai_gui_keys_icon_button(self->keys, "sidebar-show-symbolic", "toggle-sidebar",
		_("Show or hide the session list"));
	adw_header_bar_pack_start(ADW_HEADER_BAR(self->right_header), self->list_button);
	self->mode_badge = gtk_label_new("INSERT");
	gtk_widget_add_css_class(self->mode_badge, "ai-mode-badge");
	gtk_widget_set_valign(self->mode_badge, GTK_ALIGN_CENTER);
	adw_header_bar_pack_start(ADW_HEADER_BAR(self->right_header), self->mode_badge);
	self->attention = gtk_button_new_with_label("");
	ai_gui_keys_bind_button(self->keys, self->attention, "next-waiting", _("Go to the session that needs you"));
	gtk_widget_add_css_class(self->attention, "ai-attention");
	gtk_widget_set_valign(self->attention, GTK_ALIGN_CENTER);
	gtk_widget_set_visible(self->attention, FALSE);
	adw_header_bar_pack_start(ADW_HEADER_BAR(self->right_header), self->attention);

	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu_button), "open-menu-symbolic");
	gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(menu_button), menu);
	gtk_menu_button_set_primary(GTK_MENU_BUTTON(menu_button), FALSE);
	gtk_widget_set_tooltip_text(menu_button, _("Menu"));
	gtk_accessible_update_property(GTK_ACCESSIBLE(menu_button), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Menu"), -1);
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->right_header), menu_button);
	self->side_button = ai_gui_keys_icon_button(self->keys, "sidebar-show-right-symbolic", "toggle-panel",
		_("Show or hide the panel"));
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->right_header), self->side_button);
	self->find_button = ai_gui_keys_icon_button(self->keys, "system-search-symbolic", "search-transcript",
		_("Find in this conversation"));
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->right_header), self->find_button);

	/* Linked work lives in the header: a count that is always visible is
	 * what makes somebody notice the link is there. */
	self->links_button = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(self->links_button), "insert-link-symbolic");
	gtk_widget_set_tooltip_text(self->links_button, _("Linked issues and pull requests"));
	gtk_widget_set_visible(self->links_button, FALSE);
	self->links_list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_set_size_request(self->links_list, 300, -1);
	gtk_popover_set_child(GTK_POPOVER(links), self->links_list);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(self->links_button), links);
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->right_header), self->links_button);

	self->quota = ai_gui_quota_new();
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->right_header), self->quota);

	/* Shown only when there is an update to install or a build to restart
	 * into; the controller decides which, and when it is off. */
	self->update_button = gtk_button_new_with_label(_("Update"));
	gtk_widget_add_css_class(self->update_button, "suggested-action");
	gtk_widget_set_visible(self->update_button, FALSE);
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->right_header), self->update_button);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), self->right_header);

	self->banner = adw_banner_new("");
	g_signal_connect(self->banner, "button-clicked", G_CALLBACK(on_banner_button), self);
	gtk_box_append(GTK_BOX(column), self->banner);

	self->splits = adw_bin_new();
	self->center = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(self->center), self->splits, "panes");
	self->dashboard = ai_gui_dashboard_new(self);
	g_signal_connect(self->dashboard, "session-activated", G_CALLBACK(on_dashboard_activated), self);
	g_signal_connect(self->dashboard, "resume-requested", G_CALLBACK(on_dashboard_resume), self);
	g_signal_connect(self->dashboard, "worktree-requested", G_CALLBACK(on_dashboard_worktree), self);
	g_signal_connect(self->dashboard, "project-requested", G_CALLBACK(on_dashboard_project), self);
	g_signal_connect(self->dashboard, "closed", G_CALLBACK(on_dashboard_closed), self);
	gtk_stack_add_named(GTK_STACK(self->center), self->dashboard, "dashboard");

	self->side = ai_gui_side_new(self, self->keys);
	gtk_widget_set_visible(self->side, FALSE);
	gtk_widget_set_size_request(self->side, WINDOW_SIDE_LEAST, -1);
	g_signal_connect(self->side, "changed", G_CALLBACK(on_side_changed), self);
	self->body = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_paned_set_start_child(GTK_PANED(self->body), self->center);
	gtk_paned_set_end_child(GTK_PANED(self->body), self->side);
	gtk_paned_set_resize_end_child(GTK_PANED(self->body), FALSE);
	gtk_paned_set_shrink_start_child(GTK_PANED(self->body), FALSE);
	gtk_paned_set_shrink_end_child(GTK_PANED(self->body), FALSE);
	gtk_widget_set_vexpand(self->body, TRUE);
	g_signal_connect(self->body, "notify::position", G_CALLBACK(on_body_moved), self);
	gtk_box_append(GTK_BOX(column), self->body);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), column);
	gtk_widget_add_css_class(toolbar, "ai-right");
	return toolbar;
}

static gboolean
window_key_filter(const gchar *key, gboolean typing, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self));

	return focus != NULL && !ai_gui_keys_is_typing(self->keys) &&
		ai_gui_side_contains(AI_GUI_SIDE(self->side), focus) &&
		ai_gui_side_key(AI_GUI_SIDE(self->side), key);
}

/* Out of the text field, into the transcript. */
static void
to_normal_state(gpointer keys, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	GtkWidget *chat = ai_gui_window_get_chat(self);

	if (chat == NULL)
		return;
	if (!gtk_widget_grab_focus(chat) && !gtk_widget_child_focus(chat, GTK_DIR_TAB_FORWARD))
		gtk_root_set_focus(GTK_ROOT(self), NULL);
}

/* What the message box and the microphone take from the settings. */
static void
apply_talking(AiGuiHub *hub, gpointer user_data)
{
	AiGuiWindow *self = user_data;
	const AiGuiSettings *settings = ai_gui_hub_get_settings(hub);

	ai_gui_composer_set_while_busy(ai_config_get_while_busy(ai_gui_hub_get_config(hub), "ai-gui"));
	ai_gui_voice_set_devices(settings->voice_input, settings->voice_output);
	/* Colours are in the labels: what is on screen is drawn again. */
	if (self->semantic_colours != settings->semantic_colours)
	{
		self->semantic_colours = settings->semantic_colours;
		on_appearance_changed(self);
	}
}

static void
build_window(AiGuiWindow *self)
{
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);
	AiGuiSessionStore *store = ai_gui_hub_get_store(self->hub);
	GHashTableIter iter;
	gpointer name;
	gpointer entries;

	self->cancellable = g_cancellable_new();
	self->panes = g_ptr_array_new_with_free_func(g_object_unref);
	self->keys = ai_gui_keys_new(ADW_APPLICATION_WINDOW(self), ai_gui_hub_get_config(self->hub));
	ai_gui_keys_set_filter(self->keys, window_key_filter, self);
	ai_gui_keys_set_normal_func(self->keys, to_normal_state, self);
	if (settings->recent_actions != NULL)
		ai_actions_set_recent(ai_gui_window_get_actions(self), (const gchar * const *)settings->recent_actions);
	g_hash_table_iter_init(&iter, settings->histories);
	while (g_hash_table_iter_next(&iter, &name, &entries))
		ai_minibuffer_set_history(ai_gui_window_get_minibuffer(self), name, entries);

	self->columns = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	self->left_column = build_left(self);
	self->right_column = build_right(self);
	gtk_paned_set_start_child(GTK_PANED(self->columns), self->left_column);
	gtk_paned_set_end_child(GTK_PANED(self->columns), self->right_column);
	gtk_paned_set_resize_start_child(GTK_PANED(self->columns), FALSE);
	gtk_paned_set_shrink_start_child(GTK_PANED(self->columns), FALSE);
	gtk_paned_set_shrink_end_child(GTK_PANED(self->columns), FALSE);
	g_signal_connect(self->columns, "notify::position", G_CALLBACK(on_columns_moved), self);

	self->pages = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(self->pages), self->columns, "main");
	self->leaving_page = build_leaving(self);
	gtk_stack_add_named(GTK_STACK(self->pages), self->leaving_page, "leaving");
	self->toasts = adw_toast_overlay_new();
	adw_toast_overlay_set_child(ADW_TOAST_OVERLAY(self->toasts), ai_gui_keys_wrap(self->keys, self->pages));
	adw_application_window_set_content(ADW_APPLICATION_WINDOW(self), self->toasts);

	self->pane = add_pane(self);
	adw_bin_set_child(ADW_BIN(self->splits), GTK_WIDGET(self->pane));

	gtk_widget_set_size_request(GTK_WIDGET(self), 340, 320);
	add_breakpoint(self, "max-width: 1060px", G_CALLBACK(on_medium));
	add_breakpoint(self, "max-width: 720px", G_CALLBACK(on_narrow));

	ai_gui_window_register_actions(self);
	g_signal_connect(self, "close-request", G_CALLBACK(on_close_request), NULL);
	g_signal_connect(self, "notify::is-active", G_CALLBACK(on_active_changed), NULL);
	g_signal_connect(self, "notify::focus-widget", G_CALLBACK(on_focus_widget), self);
	g_signal_connect(ai_gui_keys_get_keymap(self->keys), "changed", G_CALLBACK(on_keymap), self);
	g_signal_connect_object(store, "notice", G_CALLBACK(on_store_notice), self, 0);
	g_signal_connect_object(store, "turn-finished", G_CALLBACK(on_turn_finished), self, 0);
	g_signal_connect_object(store, "agent-finished", G_CALLBACK(on_agent_finished), self, 0);
	g_signal_connect_object(store, "builtin-command", G_CALLBACK(on_builtin), self, 0);
	g_signal_connect_object(store, "items-changed", G_CALLBACK(on_store_changed), self, 0);
	g_signal_connect_object(self->hub, "config-changed", G_CALLBACK(on_config_changed), self, 0);
	g_signal_connect_object(self->hub, "attention", G_CALLBACK(on_attention), self, 0);
	g_signal_connect_object(self->hub, "settings-changed", G_CALLBACK(apply_talking), self, 0);
	g_signal_connect_object(self->hub, "config-changed", G_CALLBACK(apply_talking), self, 0);
	apply_talking(self->hub, self);
	g_signal_connect_object(self->hub, "open-session", G_CALLBACK(on_open_session), self, 0);
	ai_gui_style_add_changed(on_appearance_changed, self);
	ai_gui_dashboard_set_store(AI_GUI_DASHBOARD(self->dashboard), store);
	sync_mode_badge(self);
}

AiGuiWindow *
ai_gui_window_new(AdwApplication *app, AiGuiHub *hub)
{
	AiGuiWindow *self;
	AiGuiSettings *settings;

	g_return_val_if_fail(ADW_IS_APPLICATION(app), NULL);
	g_return_val_if_fail(AI_GUI_IS_HUB(hub), NULL);

	self = g_object_new(AI_GUI_TYPE_WINDOW, "application", app, NULL);
	self->hub = g_object_ref(hub);
	settings = ai_gui_hub_get_settings(hub);
	build_window(self);
	gtk_window_set_default_size(GTK_WINDOW(self), settings->width > 0 ? settings->width : 1240,
		settings->height > 0 ? settings->height : 800);
	if (settings->maximized)
		gtk_window_maximize(GTK_WINDOW(self));
	self->side_open = settings->side_shown;
	ai_gui_side_restore_state(AI_GUI_SIDE(self->side), (const gchar * const *)settings->panels);
	if (ai_gui_side_get_n_panels(AI_GUI_SIDE(self->side)) == 0)
		self->side_open = FALSE;
	ai_gui_window_arrange(self);

	g_signal_connect_object(ai_gui_hub_get_store(hub), "loaded", G_CALLBACK(on_loaded), self, 0);

	/* The update banner. The background check runs only when
	 * updates.check is true. */
	{
		g_autoptr(AiUpdater) updater = ai_updater_new(ai_gui_hub_get_config(hub));

		self->update = ai_gui_update_new(updater);
		g_signal_connect(self->update, "changed", G_CALLBACK(on_update_changed), self);
		g_signal_connect(self->update, "message", G_CALLBACK(on_update_message), self);
		g_signal_connect(self->update_button, "clicked", G_CALLBACK(on_update_clicked), self);
		ai_gui_update_start(self->update);
		ai_gui_window_update_refresh(self);
	}
	return self;
}

AiGuiWindow *
ai_gui_window_new_for_session(AiGuiWindow *main, AiGuiSession *session)
{
	AiGuiWindow *self;

	g_return_val_if_fail(AI_GUI_IS_WINDOW(main), NULL);
	g_return_val_if_fail(AI_GUI_IS_SESSION(session), NULL);

	self = g_object_new(AI_GUI_TYPE_WINDOW, "application", gtk_window_get_application(GTK_WINDOW(main)), NULL);
	self->hub = g_object_ref(main->hub);
	self->secondary = TRUE;
	build_window(self);
	gtk_window_set_default_size(GTK_WINDOW(self), 760, 720);
	self->restored = TRUE;
	ai_gui_window_arrange(self);
	ai_gui_pane_set_session(self->pane, session, TRUE);
	sync_current(self);
	return self;
}

/* ================================================================
 * GObject boilerplate
 * ================================================================ */

static void
ai_gui_window_dispose(GObject *object)
{
	AiGuiWindow *self = AI_GUI_WINDOW(object);

	ai_gui_window_cancel_decision(self);
	g_clear_object(&self->decision_cancel);
	self->decision_pending = FALSE;
	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	if (self->searching != NULL)
		g_cancellable_cancel(self->searching);
	g_clear_object(&self->searching);
	g_clear_object(&self->cancellable);
	ai_gui_style_remove_changed(on_appearance_changed, self);
	if (self->update != NULL)
	{
		ai_gui_update_shutdown(self->update);
		g_signal_handlers_disconnect_by_data(self->update, self);
		g_clear_object(&self->update);
	}
	{
		AiGuiSession *shown = g_object_get_data(object, "ai-shown");

		if (shown != NULL)
			g_signal_handlers_disconnect_by_data(shown, self);
		g_object_set_data(object, "ai-shown", NULL);
	}
	if (self->panes != NULL)
	{
		guint i;

		for (i = 0; i < self->panes->len; i++)
		{
			g_signal_handlers_disconnect_by_data(g_ptr_array_index(self->panes, i), self);
			ai_gui_pane_set_session(g_ptr_array_index(self->panes, i), NULL, FALSE);
		}
	}
	self->pane = NULL;
	if (self->side != NULL)
		g_signal_handlers_disconnect_by_data(self->side, self);
	self->side = NULL;
	self->sidebar = NULL;
	if (self->menu_popover != NULL)
		gtk_widget_unparent(self->menu_popover);
	g_clear_weak_pointer(&self->menu_popover);
	g_clear_pointer(&self->panes, g_ptr_array_unref);
	g_list_free_full((GList *)g_steal_pointer(&self->targets), g_object_unref);
	if (self->keys != NULL)
		g_signal_handlers_disconnect_by_func(self, G_CALLBACK(on_focus_widget), self);
	g_clear_pointer(&self->keys, ai_gui_keys_free);
	g_clear_pointer(&self->theme_before, g_free);

	G_OBJECT_CLASS(ai_gui_window_parent_class)->dispose(object);
	g_clear_object(&self->model);
	g_clear_object(&self->hub);
}

/* "win.run::ACTION": how a menu reaches an action of the table. */
static void
action_run(GtkWidget *widget, const gchar *name, GVariant *parameter)
{
	ai_actions_run(ai_gui_window_get_actions(AI_GUI_WINDOW(widget)), g_variant_get_string(parameter, NULL));
}

static void
action_show_archived(GtkWidget *widget, const gchar *name, GVariant *parameter)
{
	AiGuiWindow *self = AI_GUI_WINDOW(widget);
	AiGuiSettings *settings = ai_gui_hub_get_settings(self->hub);

	settings->show_archived = !ai_gui_sidebar_model_get_show_archived(self->model);
	ai_gui_sidebar_model_set_show_archived(self->model, settings->show_archived);
	ai_gui_hub_settings_changed(self->hub);
}

static void
ai_gui_window_class_init(AiGuiWindowClass *klass)
{
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_window_dispose;
	gtk_widget_class_install_action(widget_class, "win.run", "s", action_run);
	gtk_widget_class_install_action(widget_class, "win.show-archived", NULL, action_show_archived);
}

static void
ai_gui_window_init(AiGuiWindow *self)
{
}
