/*
 * ai-gui-sidebar.h - The session list
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"
#include "ai-gui-sidebar-model.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_SIDEBAR (ai_gui_sidebar_get_type())

/**
 * AiGuiSidebar:
 *
 * ::session-chosen (session): one was chosen, to be shown
 * ::heading-toggled (key)
 * ::context-menu (x, y): over the sessions that are selected
 * ::session-dropped (session id, heading's key)
 */
G_DECLARE_FINAL_TYPE(AiGuiSidebar, ai_gui_sidebar, AI_GUI, SIDEBAR, GtkWidget)

GtkWidget *
ai_gui_sidebar_new(AiGuiSidebarModel *model);

/* Shows which one is on screen; emits nothing. */
void
ai_gui_sidebar_select(
	AiGuiSidebar *self,
	AiGuiSession *session
);

/* (transfer full) (element-type AiGuiSession): what is selected. */
GList *
ai_gui_sidebar_dup_selected(AiGuiSidebar *self);

/* Edit the title in its row. FALSE when it has none on screen. */
gboolean
ai_gui_sidebar_rename(
	AiGuiSidebar *self,
	AiGuiSession *session
);

void
ai_gui_sidebar_focus_search(AiGuiSidebar *self);

void
ai_gui_sidebar_focus_list(AiGuiSidebar *self);

/* The entry, to type into from outside. */
GtkWidget *
ai_gui_sidebar_get_search_entry(AiGuiSidebar *self);

G_END_DECLS
