/*
 * ai-scheduler-private.h - Changing a schedule's file safely
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-scheduler-private.h is private to ai-glib."
#endif

#include "automation/ai-scheduler.h"

G_BEGIN_DECLS

/* Returns whether to write the schedule back. */
typedef gboolean (*AiSchedulerEdit) (AiSchedule *schedule, gpointer data, GError **error);

gboolean
ai_scheduler_edit(
	AiScheduler      *self,
	const gchar      *id,
	AiSchedulerEdit   edit,
	gpointer          data,
	GError          **error
);

G_END_DECLS
