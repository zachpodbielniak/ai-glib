/*
 * ai-schedule.h - One schedule that outlives a session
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

G_BEGIN_DECLS

/**
 * AiScheduleKind:
 * @AI_SCHEDULE_KIND_ONCE: one run at a moment
 * @AI_SCHEDULE_KIND_EVERY: a run every fixed span of real time
 * @AI_SCHEDULE_KIND_DAILY: a run each day at a local time
 * @AI_SCHEDULE_KIND_WEEKLY: a run on named weekdays at a local time
 * @AI_SCHEDULE_KIND_CRON: five cron fields, read in the schedule's zone
 * @AI_SCHEDULE_KIND_EVENT: never due by itself; a webhook, a pull request
 *   change or a person starts it
 *
 * What makes a schedule due.
 */
typedef enum
{
	AI_SCHEDULE_KIND_ONCE,
	AI_SCHEDULE_KIND_EVERY,
	AI_SCHEDULE_KIND_DAILY,
	AI_SCHEDULE_KIND_WEEKLY,
	AI_SCHEDULE_KIND_CRON,
	AI_SCHEDULE_KIND_EVENT
} AiScheduleKind;

/**
 * AiScheduleState:
 * @AI_SCHEDULE_STATE_ACTIVE: runs when due
 * @AI_SCHEDULE_STATE_PAUSED: kept, not run until resumed
 * @AI_SCHEDULE_STATE_FINISHED: a once schedule whose moment has passed
 *
 * Whether a schedule runs. The words match #AiLoopState where both exist.
 */
typedef enum
{
	AI_SCHEDULE_STATE_ACTIVE,
	AI_SCHEDULE_STATE_PAUSED,
	AI_SCHEDULE_STATE_FINISHED
} AiScheduleState;

/**
 * AiScheduleMissed:
 * @AI_SCHEDULE_MISSED_CATCH_UP: run once as soon as possible, however many
 *   slots went by
 * @AI_SCHEDULE_MISSED_SKIP: record the slot as missed and wait for the next
 *
 * What happens to a slot that passed while nothing was running schedules,
 * or while the previous run was still going.
 */
typedef enum
{
	AI_SCHEDULE_MISSED_CATCH_UP,
	AI_SCHEDULE_MISSED_SKIP
} AiScheduleMissed;

/**
 * AiScheduleTarget:
 * @AI_SCHEDULE_TARGET_NEW: a new thread for every run
 * @AI_SCHEDULE_TARGET_SAME: every run continues one thread
 *
 * Where a run's prompt goes.
 */
typedef enum
{
	AI_SCHEDULE_TARGET_NEW,
	AI_SCHEDULE_TARGET_SAME
} AiScheduleTarget;

/**
 * AiScheduleOutcome:
 * @AI_SCHEDULE_OUTCOME_RUNNING: still going
 * @AI_SCHEDULE_OUTCOME_NEEDS_YOU: parked: it asked a question or needs an
 *   approval, and nobody has answered
 * @AI_SCHEDULE_OUTCOME_DONE: the thread finished its turn
 * @AI_SCHEDULE_OUTCOME_FAILED: it failed, or reached a bound
 * @AI_SCHEDULE_OUTCOME_STOPPED: a person stopped it
 * @AI_SCHEDULE_OUTCOME_MISSED: its slot passed while nothing ran schedules
 * @AI_SCHEDULE_OUTCOME_SKIPPED: its slot came while the last run was going
 *
 * How one run of a schedule ended, or how it stands.
 */
typedef enum
{
	AI_SCHEDULE_OUTCOME_RUNNING,
	AI_SCHEDULE_OUTCOME_NEEDS_YOU,
	AI_SCHEDULE_OUTCOME_DONE,
	AI_SCHEDULE_OUTCOME_FAILED,
	AI_SCHEDULE_OUTCOME_STOPPED,
	AI_SCHEDULE_OUTCOME_MISSED,
	AI_SCHEDULE_OUTCOME_SKIPPED
} AiScheduleOutcome;

#define AI_TYPE_SCHEDULE_KIND (ai_schedule_kind_get_type())
GType
ai_schedule_kind_get_type(void) G_GNUC_CONST;

#define AI_TYPE_SCHEDULE_STATE (ai_schedule_state_get_type())
GType
ai_schedule_state_get_type(void) G_GNUC_CONST;

#define AI_TYPE_SCHEDULE_MISSED (ai_schedule_missed_get_type())
GType
ai_schedule_missed_get_type(void) G_GNUC_CONST;

#define AI_TYPE_SCHEDULE_TARGET (ai_schedule_target_get_type())
GType
ai_schedule_target_get_type(void) G_GNUC_CONST;

#define AI_TYPE_SCHEDULE_OUTCOME (ai_schedule_outcome_get_type())
GType
ai_schedule_outcome_get_type(void) G_GNUC_CONST;

const gchar *
ai_schedule_kind_to_string(AiScheduleKind kind);

const gchar *
ai_schedule_state_to_string(AiScheduleState state);

const gchar *
ai_schedule_outcome_to_string(AiScheduleOutcome outcome);

#define AI_TYPE_SCHEDULE (ai_schedule_get_type())

G_DECLARE_FINAL_TYPE(AiSchedule, ai_schedule, AI, SCHEDULE, GObject)

AiSchedule *
ai_schedule_new(const gchar *prompt);

const gchar *
ai_schedule_get_id(AiSchedule *self);

AiScheduleKind
ai_schedule_get_kind(AiSchedule *self);

AiScheduleState
ai_schedule_get_state(AiSchedule *self);

const gchar *
ai_schedule_get_time_zone(AiSchedule *self);

gboolean
ai_schedule_set_time_zone(
	AiSchedule   *self,
	const gchar  *identifier,
	gint64        now_us,
	GError      **error
);

gboolean
ai_schedule_set_when(
	AiSchedule   *self,
	const gchar  *when,
	gint64        now_us,
	GError      **error
);

gchar *
ai_schedule_dup_when(AiSchedule *self);

const gchar *
ai_schedule_when_help(void);

gint64
ai_schedule_compute_next(
	AiSchedule *self,
	gint64      after_us
);

gint64
ai_schedule_get_next_us(AiSchedule *self);

gboolean
ai_schedule_set_permission(
	AiSchedule   *self,
	const gchar  *mode,
	GError      **error
);

gboolean
ai_schedule_set_bounds(
	AiSchedule   *self,
	guint         max_turns,
	gint64        max_duration_us,
	gint64        max_cost_micros,
	GError      **error
);

gboolean
ai_schedule_pause(
	AiSchedule   *self,
	GError      **error
);

gboolean
ai_schedule_resume(
	AiSchedule   *self,
	gint64        now_us,
	GError      **error
);

gboolean
ai_schedule_trigger(
	AiSchedule   *self,
	const gchar  *trigger,
	const gchar  *prompt,
	gint64        now_us,
	GError      **error
);

gchar *
ai_schedule_new_hook_secret(void);

gboolean
ai_schedule_enable_hook(
	AiSchedule   *self,
	const gchar  *secret,
	GError      **error
);

void
ai_schedule_disable_hook(AiSchedule *self);

gboolean
ai_schedule_set_hook_filters(
	AiSchedule          *self,
	const gchar *const  *filters,
	GError             **error
);

gchar **
ai_schedule_dup_hook_filters(AiSchedule *self);

guint
ai_schedule_get_n_runs(AiSchedule *self);

gboolean
ai_schedule_get_run(
	AiSchedule         *self,
	guint               index,
	const gchar       **run_id,
	const gchar       **trigger,
	gint64             *slot_us,
	gint64             *started_us,
	gint64             *ended_us,
	AiScheduleOutcome  *outcome,
	const gchar       **thread_id,
	const gchar       **detail
);

const gchar *
ai_schedule_get_running_id(AiSchedule *self);

gchar *
ai_schedule_dup_status(
	AiSchedule *self,
	gint64      now_us
);

gchar *
ai_schedule_dup_line(
	AiSchedule *self,
	gint64      now_us
);

gchar *
ai_schedule_dup_details(
	AiSchedule *self,
	gint64      now_us
);

gchar *
ai_schedule_dup_json(
	AiSchedule *self,
	gint64      now_us
);

G_END_DECLS
