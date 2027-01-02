/*
 * ai-gui-controls.h - The small buttons inside the message box
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"
#include "ai-gui-session.h"

G_BEGIN_DECLS

/* What runs without asking: says the mode, opens the six with what each
 * means.  A mode the provider cannot keep is there, grey, with its
 * reason. */
GtkWidget *
ai_gui_mode_button_new(void);

/* How full the context window is, as a ring; opens the numbers. */
GtkWidget *
ai_gui_meter_new(void);

/* For either of them; %NULL for none. */
void
ai_gui_control_set_session(
	GtkWidget    *control,
	AiGuiSession *session
);

G_END_DECLS
