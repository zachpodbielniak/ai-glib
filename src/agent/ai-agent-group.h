/*
 * ai-agent-group.h - One prompt, several agents, one to keep
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

#include "agent/ai-agent.h"

G_BEGIN_DECLS

#define AI_TYPE_AGENT_GROUP (ai_agent_group_get_type())

G_DECLARE_FINAL_TYPE(AiAgentGroup, ai_agent_group, AI, AGENT_GROUP, GObject)

const gchar *
ai_agent_group_get_id(AiAgentGroup *self);

const gchar *
ai_agent_group_get_prompt(AiAgentGroup *self);

GList *
ai_agent_group_list_agents(AiAgentGroup *self);

gboolean
ai_agent_group_is_settled(AiAgentGroup *self);

const gchar *
ai_agent_group_get_kept(AiAgentGroup *self);

gchar *
ai_agent_group_dup_summary(AiAgentGroup *self);

G_END_DECLS
