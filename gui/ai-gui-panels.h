/*
 * ai-gui-panels.h - The panels, and what the window calls of them
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui-panel.h"

G_BEGIN_DECLS

/* The stylesheet of every panel: colours by name only. */
const gchar *
ai_gui_panels_css(void);

/* Registers every action that opens a panel, in the window's table. */
void
ai_gui_panels_register(AiGuiWindow *window);

/* Another argument for a panel that is open; FALSE when it is not, or takes
 * none.  (gui/ai-gui-panel-kit.c) */
gboolean
ai_gui_panel_go(AiGuiWindow *window, const gchar *id, const gchar *argument);

/* The MCP servers of a conversation, or NULL: the session's own, else what
 * is on it as "ai-mcp-tools" (tests). */
AiMcpTools *
ai_gui_panels_get_mcp(AiGuiSession *session);

extern const AiGuiPanelClass ai_gui_panel_diff;
extern const AiGuiPanelClass ai_gui_panel_files;
extern const AiGuiPanelClass ai_gui_panel_changes;
extern const AiGuiPanelClass ai_gui_panel_pr;
extern const AiGuiPanelClass ai_gui_panel_issues;
extern const AiGuiPanelClass ai_gui_panel_checkpoints;
extern const AiGuiPanelClass ai_gui_panel_worktrees;
extern const AiGuiPanelClass ai_gui_panel_agents;
extern const AiGuiPanelClass ai_gui_panel_agent;
extern const AiGuiPanelClass ai_gui_panel_fanout;
extern const AiGuiPanelClass ai_gui_panel_terminal;
extern const AiGuiPanelClass ai_gui_panel_scripts;
extern const AiGuiPanelClass ai_gui_panel_devservers;
extern const AiGuiPanelClass ai_gui_panel_usage;
extern const AiGuiPanelClass ai_gui_panel_context;
extern const AiGuiPanelClass ai_gui_panel_schedules;
extern const AiGuiPanelClass ai_gui_panel_threads;
extern const AiGuiPanelClass ai_gui_panel_import;
extern const AiGuiPanelClass ai_gui_panel_loops;
extern const AiGuiPanelClass ai_gui_panel_mcp;
extern const AiGuiPanelClass ai_gui_panel_approvals;
extern const AiGuiPanelClass ai_gui_panel_providers;

G_END_DECLS
