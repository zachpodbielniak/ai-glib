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

/* Sets a mode and says what came of it.  Loosening one says what that
 * means.  (transfer full) (nullable): a sentence for the person. */
gchar *
ai_gui_mode_apply(
	AiGuiSession     *session,
	AiPermissionMode  mode
);

/* ---- how hard it thinks, whatever kind of client it is ---- */

const gchar *
ai_gui_effort_get(GObject *provider);

gboolean
ai_gui_effort_set(
	GObject     *provider,
	const gchar *level
);

G_END_DECLS
