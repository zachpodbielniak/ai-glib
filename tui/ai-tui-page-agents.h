/*
 * ai-tui-page-agents.h - What the three pages about agents share
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-tui-page-util.h"

G_BEGIN_DECLS

/* The conversation's brigade, or NULL. */
AiBrigade *
ai_tui_agents_brigade(gpointer page);

/* (transfer container): all of them, collected ones too, agent-2 before
 * agent-10. */
GList *
ai_tui_agents_list(gpointer page);

/* Redraws the page whenever an agent of it changes. */
void
ai_tui_agents_watch(gpointer page);

/* State, time, tokens, cost and what it changed, as cells. */
void
ai_tui_agents_cells(gpointer page, AiAgent *agent);

AiStyleTag
ai_tui_agents_tag(AiAgent *agent);

/* "42s", "3m 10s"; "-" before its first run. */
gchar *
ai_tui_agents_time(AiAgent *agent);

/* These ask what there is to ask and then do it. */
void
ai_tui_agents_message(gpointer page, AiAgent *agent);

void
ai_tui_agents_stop(gpointer page, AiAgent *agent);

void
ai_tui_agents_resume(gpointer page, AiAgent *agent);

/* Its worktree against what it started from, on the diff page. */
void
ai_tui_agents_diff(gpointer page, AiAgent *agent);

/* Takes its worktree away although there is work in it. */
void
ai_tui_agents_discard(gpointer page, AiAgent *agent);

/* Which target, prompt and sandbox, then a fan-out. */
void
ai_tui_agents_ask_fan_out(gpointer page, const gchar *prompt);

/* Keeps @agent of @group, or nothing with NULL. */
void
ai_tui_agents_keep(gpointer page, AiAgentGroup *group, AiAgent *agent);

G_END_DECLS
