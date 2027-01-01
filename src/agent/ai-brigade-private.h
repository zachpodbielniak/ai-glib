/*
 * ai-brigade-private.h - AiBrigade internals shared within ai-glib
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-brigade-private.h is an internal header"
#endif

#include "agent/ai-brigade.h"

G_BEGIN_DECLS

/*
 * Gives a dormant agent a provider and an executor.  The executor that
 * has the brigade installs one, because that is whose tools and whose
 * approval its agents have.  @data is a GWeakRef to it.
 */
typedef gboolean (*AiBrigadeReviveFunc)(AiBrigade  *self,
                                        AiAgent    *agent,
                                        gpointer    data,
                                        GError    **error);

void
ai_brigade_set_revive_func_internal(
	AiBrigade           *self,
	AiBrigadeReviveFunc  func,
	gpointer             data,
	GDestroyNotify       data_free
);

AiAgentGroup *
ai_agent_group_new_internal(const gchar *id, const gchar *prompt);

void
ai_agent_group_add_internal(AiAgentGroup *self, AiAgent *agent);

void
ai_agent_group_drop_internal(AiAgentGroup *self, const gchar *id);

void
ai_agent_group_set_kept_internal(AiAgentGroup *self, const gchar *id);

G_END_DECLS
