/*
 * ai-tui-page-scripts.h - Project scripts that run, page or no page
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-tui-page-util.h"

G_BEGIN_DECLS

/* How many scripts started from here still run, for the quit question. */
guint
ai_tui_scripts_count_running(void);

/* Ends all of them: SIGTERM for each and its children. Does not wait. */
void
ai_tui_scripts_stop_all(void);

/* Forgets the ones that ended; for a test's tear-down. */
void
ai_tui_scripts_forget(void);

G_END_DECLS
