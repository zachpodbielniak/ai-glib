/*
 * ai-gui-rail.h - The projects, as a narrow column of avatars
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui-keys.h"
#include "ai-gui-sidebar-model.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_RAIL (ai_gui_rail_get_type())

/**
 * AiGuiRail:
 *
 * ::project-selected (path or %NULL for all)
 * ::project-dropped (path of what was dragged, path it was dropped before)
 * ::session-dropped (session id, project's path)
 */
G_DECLARE_FINAL_TYPE(AiGuiRail, ai_gui_rail, AI_GUI, RAIL, GtkWidget)

GtkWidget *
ai_gui_rail_new(
	AiGuiSidebarModel *model,
	AiGuiKeys         *keys
);

/* An avatar: initials on a colour of their own.  @size in pixels. */
GtkWidget *
ai_gui_avatar_new(
	const gchar *name,
	gint         size
);

G_END_DECLS
