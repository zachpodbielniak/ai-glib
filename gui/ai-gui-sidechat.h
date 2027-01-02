/*
 * ai-gui-sidechat.h - A question beside the work (/btw)
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui-panel.h"

G_BEGIN_DECLS

/* For the table in gui/ai-gui-panels.c. */
extern const AiGuiPanelClass ai_gui_panel_side;

/* (transfer full) (nullable): a client of its own with the settings of
 * @provider and none of its session. */
GObject *
ai_gui_clone_provider(
	GObject      *provider,
	const gchar  *name,
	GError      **error
);

G_END_DECLS
