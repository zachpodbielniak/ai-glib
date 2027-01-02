/*
 * ai-thread-record.h - An AiThread as `ai thread` and the scheduler see it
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

#include <gio/gio.h>

#include "core/ai-interaction.h"
#include "store/ai-thread-store.h"

G_BEGIN_DECLS

/**
 * AiThreadState:
 * @AI_THREAD_STATE_QUEUED: has something to do and has not started
 * @AI_THREAD_STATE_WORKING: a turn is running
 * @AI_THREAD_STATE_WAITING: parked until a person answers
 * @AI_THREAD_STATE_DONE: its last turn finished
 * @AI_THREAD_STATE_FAILED: its last turn failed or reached a bound
 * @AI_THREAD_STATE_STOPPED: a person stopped it
 *
 * How a headless thread stands.
 */
typedef enum
{
	AI_THREAD_STATE_QUEUED,
	AI_THREAD_STATE_WORKING,
	AI_THREAD_STATE_WAITING,
	AI_THREAD_STATE_DONE,
	AI_THREAD_STATE_FAILED,
	AI_THREAD_STATE_STOPPED
} AiThreadState;

#define AI_TYPE_THREAD_STATE (ai_thread_state_get_type())
GType
ai_thread_state_get_type(void) G_GNUC_CONST;

const gchar *
ai_thread_state_to_string(AiThreadState state);

#define AI_TYPE_THREAD_RECORD (ai_thread_record_get_type())

G_DECLARE_FINAL_TYPE(AiThreadRecord, ai_thread_record, AI, THREAD_RECORD, GObject)

AiThreadRecord *
ai_thread_record_new(
	const gchar *directory,
	gint64       now_us
);

AiThreadRecord *
ai_thread_record_new_for_thread(AiThread *thread);

AiThread *
ai_thread_record_get_thread(AiThreadRecord *self);

gchar *
ai_thread_record_default_store(void);

AiThreadRecord *
ai_thread_record_load(
	const gchar  *store,
	const gchar  *id,
	GError      **error
);

AiThreadRecord *
ai_thread_record_find(
	const gchar  *store,
	const gchar  *text,
	GError      **error
);

GList *
ai_thread_record_list(
	const gchar  *store,
	GError      **error
);

gboolean
ai_thread_record_save(
	AiThreadRecord  *self,
	const gchar     *store,
	GError         **error
);

gboolean
ai_thread_record_delete(
	const gchar  *store,
	const gchar  *id,
	GError      **error
);

const gchar *
ai_thread_record_get_id(AiThreadRecord *self);

AiThreadState
ai_thread_record_get_state(AiThreadRecord *self);

void
ai_thread_record_set_state(
	AiThreadRecord *self,
	AiThreadState   state,
	const gchar    *detail,
	gint64          now_us
);

void
ai_thread_record_set_waiting(
	AiThreadRecord *self,
	const gchar    *kind,
	const gchar    *text,
	const gchar    *tool,
	const gchar    *input_json,
	gint64          now_us
);

void
ai_thread_record_set_request(
	AiThreadRecord *self,
	AiInteraction  *interaction,
	gint64          now_us
);

AiInteraction *
ai_thread_record_dup_interaction(AiThreadRecord *self);

void
ai_thread_record_add_message(
	AiThreadRecord *self,
	const gchar    *role,
	const gchar    *text,
	gint64          now_us
);

guint
ai_thread_record_get_n_messages(AiThreadRecord *self);

gboolean
ai_thread_record_get_message(
	AiThreadRecord  *self,
	guint            index,
	const gchar    **role,
	const gchar    **text,
	gint64          *at_us
);

const gchar *
ai_thread_record_get_reply(AiThreadRecord *self);

void
ai_thread_record_start_fresh(AiThreadRecord *self);

GList *
ai_thread_record_list_history(AiThreadRecord *self);

gboolean
ai_thread_record_configure(
	AiThreadRecord  *self,
	const gchar     *name,
	const gchar     *value,
	GError         **error
);

gchar **
ai_thread_record_dup_allowed_tools(AiThreadRecord *self);

void
ai_thread_record_allow_tool(
	AiThreadRecord *self,
	const gchar    *tool
);

gchar *
ai_thread_record_dup_status(AiThreadRecord *self);

gchar *
ai_thread_record_dup_line(
	AiThreadRecord *self,
	gint64          now_us
);

gchar *
ai_thread_record_dup_details(AiThreadRecord *self);

gchar *
ai_thread_record_dup_json(
	AiThreadRecord *self,
	gboolean        messages
);

G_END_DECLS
