/*
 * ai-gui-panels.c - Every panel ai-gui has
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-panel.h"
#include "ai-gui-sidechat.h"

/* This table is the registration: a panel is one line here. */
static const AiGuiPanelClass * const PANELS[] = {
	&ai_gui_panel_side,
	NULL
};

const AiGuiPanelClass *
ai_gui_panel_find(const gchar *id)
{
	guint i;

	for (i = 0; PANELS[i] != NULL; i++)
		if (g_strcmp0(PANELS[i]->id, id) == 0)
			return PANELS[i];
	return NULL;
}

const AiGuiPanelClass * const *
ai_gui_panel_list(void)
{
	return PANELS;
}
