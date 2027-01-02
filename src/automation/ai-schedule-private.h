/*
 * ai-schedule-private.h - The transitions only the scheduler makes
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-schedule-private.h is private to ai-glib."
#endif

#include <json-glib/json-glib.h>

#include "automation/ai-schedule.h"
#include "harness/ai-cron-private.h"

G_BEGIN_DECLS

/* A slot this late is still the slot, not a missed one. */
#define AI_SCHEDULE_GRACE_US (90 * (gint64)G_USEC_PER_SEC)

/* A run that is about to start. */
typedef struct
{
	gchar *run_id;
	gchar *trigger;
	gchar *prompt;
	gint64 slot_us;
} AiScheduleTicket;

void
ai_schedule_ticket_clear(AiScheduleTicket *ticket);

gboolean
ai_schedule_take_due(
	AiSchedule       *self,
	gint64            now_us,
	AiScheduleTicket *ticket,
	gboolean         *changed
);

gboolean
ai_schedule_note_run(
	AiSchedule        *self,
	const gchar       *run_id,
	AiScheduleOutcome  outcome,
	const gchar       *thread_id,
	const gchar       *detail,
	gint64             now_us
);

const gchar *
ai_schedule_get_revision(AiSchedule *self);

void
ai_schedule_set_revision(
	AiSchedule  *self,
	const gchar *revision
);

void
ai_schedule_serialize(
	AiSchedule  *self,
	JsonBuilder *builder
);

AiSchedule *
ai_schedule_deserialize(
	JsonObject   *object,
	const gchar  *id,
	GError      **error
);

const AiCron *
ai_schedule_peek_cron(AiSchedule *self);

gint64
ai_schedule_peek_at_us(AiSchedule *self);

G_END_DECLS
