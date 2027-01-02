/*
 * ai-gui-smoke.h - What a headless run asks the window
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

/**
 * ai_gui_smoke_start:
 * @app: the application
 *
 * With AI_GUI_HEADLESS=1 and AI_GUI_SMOKE=1 in the environment (`make
 * gui-smoke` sets both on a private bus), answers State, Run, Resize,
 * Screenshot and Audit on the session bus.  Otherwise does nothing.
 */
void
ai_gui_smoke_start(GtkApplication *app);

/* The window's state as JSON members: gui/ai-gui-window.c. */
void
ai_gui_window_describe(
	AiGuiWindow *self,
	JsonBuilder *builder
);

G_END_DECLS
