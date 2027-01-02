/*
 * ai-gui-prefs.h - Everything the command line can say, as a dialog
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"
#include "ai-gui-session.h"

G_BEGIN_DECLS

/**
 * ai_gui_prefs_present:
 * @window: the window
 * @page: (nullable): "general", "providers", "permissions", "keys",
 *   "appearance", "notifications", "writing", "worktrees" or "usage"
 *
 * Every setting there is. What belongs to ai-glib is written to
 * config.yaml, what belongs to this window beside it.
 */
void
ai_gui_prefs_present(
	AiGuiWindow *window,
	const gchar *page
);

G_END_DECLS
