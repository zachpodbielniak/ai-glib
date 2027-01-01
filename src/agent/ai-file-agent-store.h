/*
 * ai-file-agent-store.h - Agent records in a directory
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
#include <gio/gio.h>

#include "agent/ai-agent-store.h"

G_BEGIN_DECLS

#define AI_TYPE_FILE_AGENT_STORE (ai_file_agent_store_get_type())

G_DECLARE_FINAL_TYPE(AiFileAgentStore, ai_file_agent_store, AI,
                     FILE_AGENT_STORE, GObject)

AiFileAgentStore *
ai_file_agent_store_new(const gchar *directory);

AiFileAgentStore *
ai_file_agent_store_new_for_session(const gchar *session_id);

const gchar *
ai_file_agent_store_get_directory(AiFileAgentStore *self);

G_END_DECLS
