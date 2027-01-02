/*
 * ai-gui-setup.h - The first page somebody sees
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_SETUP (ai_gui_setup_get_type())

/**
 * AiGuiSetup:
 *
 * What is installed and signed in, then a provider, a model, what may run
 * without asking, the keys and the theme. Steps, choices and sentences
 * are AiSetupPlan's. ::finished when it was saved or skipped.
 */
G_DECLARE_FINAL_TYPE(AiGuiSetup, ai_gui_setup, AI_GUI, SETUP, GtkWidget)

GtkWidget *
ai_gui_setup_new(AiGuiWindow *window);

G_END_DECLS
