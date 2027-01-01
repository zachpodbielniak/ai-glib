/*
 * ai-scheduler.h - Runs schedules that outlive a session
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

#include "automation/ai-schedule.h"

G_BEGIN_DECLS

#define AI_TYPE_SCHEDULER (ai_scheduler_get_type())

G_DECLARE_FINAL_TYPE(AiScheduler, ai_scheduler, AI, SCHEDULER, GObject)

gchar *
ai_scheduler_default_directory(void);

AiScheduler *
ai_scheduler_new(const gchar *directory);

const gchar *
ai_scheduler_get_directory(AiScheduler *self);

GList *
ai_scheduler_list(
	AiScheduler  *self,
	GError      **error
);

AiSchedule *
ai_scheduler_find(
	AiScheduler  *self,
	const gchar  *text,
	GError      **error
);

gboolean
ai_scheduler_save(
	AiScheduler  *self,
	AiSchedule   *schedule,
	GError      **error
);

gboolean
ai_scheduler_remove(
	AiScheduler  *self,
	const gchar  *id,
	GError      **error
);

gboolean
ai_scheduler_pause(
	AiScheduler  *self,
	const gchar  *id,
	GError      **error
);

gboolean
ai_scheduler_resume(
	AiScheduler  *self,
	const gchar  *id,
	gint64        now_us,
	GError      **error
);

gboolean
ai_scheduler_trigger(
	AiScheduler  *self,
	const gchar  *id,
	const gchar  *trigger,
	const gchar  *prompt,
	gint64        now_us,
	GError      **error
);

gint
ai_scheduler_claim(
	AiScheduler  *self,
	GError      **error
);

gboolean
ai_scheduler_is_claimed(AiScheduler *self);

gint
ai_scheduler_poll(
	AiScheduler  *self,
	const gchar  *only_id,
	gint64        now_us,
	gint64       *next_us,
	GError      **error
);

void
ai_scheduler_start(AiScheduler *self);

void
ai_scheduler_stop(AiScheduler *self);

void
ai_scheduler_wake(AiScheduler *self);

gboolean
ai_scheduler_is_polling(AiScheduler *self);

GHashTable *
ai_scheduler_dup_units(
	AiScheduler  *self,
	const gchar  *program,
	gboolean      timers,
	gchar       **notes,
	GError      **error
);

gboolean
ai_scheduler_install_units(
	GHashTable   *units,
	const gchar  *directory,
	GError      **error
);

G_END_DECLS
