/*
 * ai-gui-panel.h - A panel of the right-hand side: diff, files, an agent
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The window owns the tabs, the keyboard and the width; a panel owns one
 * widget.  The table in gui/ai-gui-panels.c is the registration.
 */

#pragma once

#include <adwaita.h>
#include <ai-glib.h>

#include "ai-gui.h"

G_BEGIN_DECLS

/**
 * AiGuiPanelClass:
 * @id: a stable name ("diff", "files", "agent", "usage")
 * @title: the tab's title
 * @icon: a symbolic icon name
 * @action: (nullable): the action that opens it (src/keys/ai-action-table.c)
 * @several: whether more than one may be open (two agents, two files)
 * @create: (transfer floating): makes the widget.  @argument is what
 *   followed the action's name.  A change of title is the widget's
 *   "panel-title" object data plus g_object_notify() on nothing else:
 *   call ai_gui_window_panel_changed()
 * @set_session: another conversation is on screen; %NULL for none
 * @key: (nullable): a key by its name ("j", "RET") while the panel has the
 *   keyboard and no text entry in it does
 *
 * One kind of panel.  No I/O on the main loop in any of them.
 */
typedef struct
{
	const gchar  *id;
	const gchar  *title;
	const gchar  *icon;
	const gchar  *action;
	gboolean      several;
	GtkWidget  *(*create)     (AiGuiWindow *window, const gchar *argument);
	void        (*set_session)(GtkWidget *panel, AiGuiSession *session);
	gboolean    (*key)        (GtkWidget *panel, const gchar *key);
} AiGuiPanelClass;

const AiGuiPanelClass *
ai_gui_panel_find(const gchar *id);

/* NULL-terminated, in the order the "+" menu shows them. */
const AiGuiPanelClass * const *
ai_gui_panel_list(void);

/* What a panel may ask of its window (gui/ai-gui-window.c). */
AiMinibuffer *
ai_gui_window_get_minibuffer(AiGuiWindow *self);

AiActions *
ai_gui_window_get_actions(AiGuiWindow *self);

AiGuiSession *
ai_gui_window_get_session(AiGuiWindow *self);

gboolean
ai_gui_window_open_panel(AiGuiWindow *self, const gchar *id, const gchar *argument);

void
ai_gui_window_close_panel(AiGuiWindow *self, GtkWidget *panel);

void
ai_gui_window_panel_changed(AiGuiWindow *self, GtkWidget *panel, const gchar *title);

/* The conversation that goes on with a session of the program @provider. */
AiGuiSession *
ai_gui_window_find_native(
	AiGuiWindow *self,
	const gchar *provider,
	const gchar *native_id
);

/* Into the list and the store; with @show it is opened as well. */
void
ai_gui_window_adopt_thread(
	AiGuiWindow *self,
	AiThread    *thread,
	gboolean     show
);

void
ai_gui_window_go_to_session(
	AiGuiWindow  *self,
	AiGuiSession *session
);

/* A new conversation in a worktree of its own, linked to @url and with
 * @draft in its box; the branch is named after @title. */
void
ai_gui_window_work_in_worktree(
	AiGuiWindow *self,
	const gchar *title,
	const gchar *url,
	const gchar *draft
);

/* Whether this build has a terminal. */
gboolean
ai_gui_terminal_is_built(void);

/* Runs @argv with @env (NAME=value) over the environment, in a terminal
 * panel where the person can type, and says what came of it.  Only a
 * command the person has seen and agreed to. */
void
ai_gui_terminal_run(
	AiGuiWindow         *window,
	const gchar * const *argv,
	const gchar * const *env
);

/* Text at the composer's cursor, and the keyboard with it. */
void
ai_gui_window_compose(AiGuiWindow *self, const gchar *text);

G_END_DECLS
