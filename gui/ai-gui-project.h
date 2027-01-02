/*
 * ai-gui-project.h - Worktrees for conversations, and the project's own scripts
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include <ai-glib.h>

#include "ai-gui.h"

G_BEGIN_DECLS

/* What a conversation begins with, in a worktree that is made for it. */
typedef struct
{
	gchar *branch;      /* NULL for a generated name */
	gchar *url;         /* an issue it is about, or NULL */
	gchar *title;       /* what the issue is called */
	gchar *draft;
} AiGuiStart;

void
ai_gui_start_free(AiGuiStart *start);

/* A worktree of the repository at @directory, or of every repository of the
 * project when the person says so, prepared as the project has it, and a
 * conversation in it.  Takes @start. */
void
ai_gui_project_start(
	AiGuiWindow *window,
	const gchar *directory,
	AiGuiStart  *start
);

/* @session was settled: what the project runs then, and what it stops. */
void
ai_gui_project_settled(
	AiGuiWindow  *window,
	AiGuiSession *session
);

/* gui/ai-gui-panel-scripts.c: ends the scripts that are marked for it, and
 * says how many. */
guint
ai_gui_scripts_stop_on_settle(AiGuiSession *session);

G_END_DECLS
