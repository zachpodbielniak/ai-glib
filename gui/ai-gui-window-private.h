/*
 * ai-gui-window-private.h - The window, for the two files that are it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * ai-gui-window.c is what is on screen and where; ai-gui-actions.c is
 * what the person can do with it.
 */

#pragma once

#include "ai-gui.h"
#include "ai-gui-hub.h"
#include "ai-gui-keys.h"
#include "ai-gui-pane.h"
#include "ai-gui-panel.h"
#include "ai-gui-side.h"
#include "ai-gui-sidebar.h"
#include "ai-gui-sidebar-model.h"
#include "ai-gui-update.h"

G_BEGIN_DECLS

/* How much fits side by side. */
typedef enum
{
	LAYOUT_WIDE,      /* list, conversation, panel */
	LAYOUT_MEDIUM,    /* list and conversation, or list and panel */
	LAYOUT_NARROW     /* one of them, with a way back */
} WindowLayout;

struct _AiGuiWindow
{
	AdwApplicationWindow parent_instance;

	AiGuiHub          *hub;
	AiGuiKeys         *keys;
	gboolean           secondary;     /* one conversation popped out */

	AiGuiSidebarModel *model;
	GPtrArray         *panes;         /* AiGuiPane, referenced */
	AiGuiPane         *pane;          /* the one with the keyboard, or last */
	GList             *targets;       /* what a context menu is about */

	WindowLayout       layout;
	gboolean           list_open;     /* narrow: the list and not the rest */
	gboolean           side_open;
	gboolean           zen;
	gboolean           placing;       /* the columns are being moved by us */
	gboolean           restored;      /* the list was there; panes are up */
	gboolean           leaving;
	gboolean           left;          /* everything is saved: close for real */

	GtkWidget *toasts;
	GtkWidget *pages;       /* main, welcome, leaving */
	GtkWidget *columns;     /* left | right */
	GtkWidget *left_column;
	GtkWidget *right_column;
	GtkWidget *left_header;
	GtkWidget *right_header;
	GtkWidget *list_title;
	GtkWidget *rail;
	GtkWidget *sidebar;
	GtkWidget *back;
	GtkWidget *list_button;
	GtkWidget *title;
	GtkWidget *mode_badge;
	GtkWidget *attention;
	GtkWidget *side_button;
	GtkWidget *find_button;
	gboolean   asking_to_leave;
	gboolean   no_questions;
	GtkWidget *quota;
	GtkWidget *links_button;
	GtkWidget *links_list;
	GtkWidget *update_button;
	GtkWidget *banner;
	GtkWidget *body;        /* center | side */
	GtkWidget *center;      /* panes, dashboard */
	GtkWidget *splits;      /* the panes, in paneds */
	GtkWidget *dashboard;
	GtkWidget *side;
	GtkWidget *setup;
	GtkWidget *leaving_page;
	GtkWidget *menu_popover;

	AiGuiUpdate *update;

	GCancellable *cancellable;
	GCancellable *searching;       /* a search over every session */
	GCancellable *decision_cancel;
	gboolean      decision_pending;
	guint         decision_generation;
	gboolean      semantic_colours; /* as what is on screen was drawn */
	gchar        *theme_before;    /* while the theme prompt is open */
};

/* ---- ai-gui-window.c ---- */

/* @pane: where, or %NULL for the current one. A session that is on screen
 * already is not shown twice: its pane gets the keyboard. */
void
ai_gui_window_show_session(
	AiGuiWindow  *self,
	AiGuiSession *session,
	gboolean      focus
);

/* A new conversation; %NULL for what the current one or the settings say. */
AiGuiSession *
ai_gui_window_new_session(
	AiGuiWindow *self,
	const gchar *directory,
	const gchar *provider,
	const gchar *model
);

AiGuiPane *
ai_gui_window_split(
	AiGuiWindow    *self,
	GtkOrientation  orientation,
	AiGuiSession   *session
);

void
ai_gui_window_close_pane(
	AiGuiWindow *self,
	AiGuiPane   *pane
);

void
ai_gui_window_focus_pane(
	AiGuiWindow *self,
	AiGuiPane   *pane
);

/* To the next area: list, conversations, panel. */
void
ai_gui_window_focus_next(AiGuiWindow *self);

/* The columns again, after something that decides them changed. */
void
ai_gui_window_arrange(AiGuiWindow *self);

void
ai_gui_window_show_side(
	AiGuiWindow *self,
	gboolean     show
);

void
ai_gui_window_show_list(
	AiGuiWindow *self,
	gboolean     show
);

gboolean
ai_gui_window_get_list_shown(AiGuiWindow *self);

void
ai_gui_window_set_zen(
	AiGuiWindow *self,
	gboolean     zen
);

void
ai_gui_window_show_welcome(
	AiGuiWindow *self,
	gboolean     show
);

/* A toast with Undo; @undo runs when it is pressed. */
void
ai_gui_window_offer_undo(
	AiGuiWindow    *self,
	const gchar    *text,
	GCallback       undo,
	gpointer        user_data,
	GClosureNotify  destroy
);

/* What an action is about: the menu's sessions, several that are selected
 * in the list, else the one on screen.  (transfer full) */
GList *
ai_gui_window_dup_targets(AiGuiWindow *self);

void
ai_gui_window_update_refresh(AiGuiWindow *self);

/* ---- ai-gui-actions.c ---- */

void
ai_gui_window_register_actions(AiGuiWindow *self);

GMenuModel *
ai_gui_window_build_menu(void);

/* For @sessions, which are kept until it closes. */
void
ai_gui_window_popup_session_menu(
	AiGuiWindow *self,
	GtkWidget   *parent,
	gdouble      x,
	gdouble      y,
	GList       *sessions
);

G_END_DECLS
