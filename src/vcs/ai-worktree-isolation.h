/*
 * ai-worktree-isolation.h - Each agent in a worktree of its own
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include "agent/ai-agent.h"
#include "agent/ai-agent-isolation.h"
#include "vcs/ai-worktrees.h"

G_BEGIN_DECLS

#define AI_TYPE_WORKTREE_ISOLATION (ai_worktree_isolation_get_type())
G_DECLARE_FINAL_TYPE(AiWorktreeIsolation, ai_worktree_isolation, AI, WORKTREE_ISOLATION, GObject)

AiWorktreeIsolation *ai_worktree_isolation_new(const gchar *directory, const gchar *session);

AiWorktrees         *ai_worktree_isolation_get_worktrees(AiWorktreeIsolation *self);
AiWorktree          *ai_worktree_isolation_ref_worktree(AiWorktreeIsolation *self, const gchar *agent_id);
gchar               *ai_worktree_isolation_dup_setup_notice(AiWorktreeIsolation *self, const gchar *agent_id);
gchar               *ai_worktree_isolation_dup_kept_reason(AiWorktreeIsolation *self, const gchar *agent_id);

G_END_DECLS
