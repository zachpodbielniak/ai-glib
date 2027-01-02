/*
 * ai-gui-registry.h - An agent from the public list, after seeing its command
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

/* Those that were chosen, and a way to the list, on @page of the
 * preferences.  Nothing is fetched before that is asked for, and nothing is
 * installed at all. */
void
ai_gui_registry_add_group(
	AdwPreferencesPage *page,
	AiGuiWindow        *window
);

G_END_DECLS
