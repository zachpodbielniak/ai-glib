/*
 * ai-gui-panel-agents.h - What the three panels about agents share
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui-panel-kit.h"

G_BEGIN_DECLS

/* NULL when background agents are off. */
AiBrigade *
ai_gui_agents_brigade(AiGuiKit *kit);

/* A row that says everything about an agent in two lines. */
AiGuiRow *
ai_gui_agents_row(AiAgent *agent);

AiGuiTone
ai_gui_agents_tone(AiAgentState state);

/* "running · 2m 5s · 12k tokens · $0.04 · 3 files +20 −4" */
gchar *
ai_gui_agents_dup_line(AiAgent *agent);

/* Sends @text, and says what became of it. */
void
ai_gui_agents_send(AiGuiKit *kit, const gchar *id, const gchar *text);

void
ai_gui_agents_stop(AiGuiKit *kit, AiAgent *agent);

/* Asks before a wrapped or paid run is begun again. */
void
ai_gui_agents_resume(AiGuiKit *kit, AiAgent *agent);

/* Asks, and takes the work of @agent over from its group; NULL: of none. */
void
ai_gui_agents_keep(AiGuiKit *kit, const gchar *group, AiAgent *agent);

/* Follows the brigade of the panel's session: @func on every change, soon
 * after it and never twice in a frame.  Call again when the session changed. */
void
ai_gui_agents_follow(AiGuiKit *kit, AiGuiRefreshFunc func);

/* Provider and model for the minibuffer, as "provider/model" values. */
GList *
ai_gui_agents_targets(AiGuiKit *kit);

/* The machine of a target ("buildbox:claude-code/opus"), or NULL here. */
gchar *
ai_gui_agents_dup_machine(const gchar *target);

/* A target for people: "claude-code/opus on buildbox". */
gchar *
ai_gui_agents_dup_where(const gchar *target);

G_END_DECLS
