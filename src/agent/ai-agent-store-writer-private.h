/*
 * ai-agent-store-writer-private.h - Saving agents without stopping a loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-agent-store-writer-private.h is an internal header"
#endif

#include "agent/ai-agent-private.h"
#include "agent/ai-agent-store.h"

G_BEGIN_DECLS

/*
 * One thread's worth of store I/O at a time, in order, and only the newest
 * record of each agent: an agent saved ten times while a slow disk took
 * one is written twice.  Outlives the brigade for as long as there is
 * something to write.
 */
typedef struct _AiAgentStoreWriter AiAgentStoreWriter;

/* One agent read back. */
typedef struct
{
	AiAgent            *agent;
	AiAgentRecordFlags  flags;
	gchar              *mail;
} AiAgentLoaded;

AiAgentStoreWriter *ai_agent_store_writer_new(AiAgentStore *store);
AiAgentStoreWriter *ai_agent_store_writer_ref(AiAgentStoreWriter *self);
void ai_agent_store_writer_unref(AiAgentStoreWriter *self);

/* Takes @snapshot. */
void ai_agent_store_writer_save(AiAgentStoreWriter *self, const gchar *id,
                                AiAgentSnapshot *snapshot);
void ai_agent_store_writer_remove(AiAgentStoreWriter *self, const gchar *id);

/* Blocks until nothing is waiting to be written. */
void ai_agent_store_writer_flush(AiAgentStoreWriter *self);

/* Any thread but the loop's: claims the store and reads all of it. */
GPtrArray *ai_agent_store_writer_load(AiAgentStoreWriter *self,
                                      GError **error);

/* Why nothing is being saved, if nothing is. */
gchar *ai_agent_store_writer_dup_error(AiAgentStoreWriter *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiAgentStoreWriter, ai_agent_store_writer_unref)

G_END_DECLS
