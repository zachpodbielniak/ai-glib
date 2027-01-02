/*
 * ai-limit-recovery.h - Going on when a usage limit is over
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

G_BEGIN_DECLS

/**
 * AiLimitRecoveryState:
 * @AI_LIMIT_RECOVERY_NONE: no limit was reached, or it has been dealt with
 * @AI_LIMIT_RECOVERY_OFFERED: a limit was reached; nobody has decided yet
 * @AI_LIMIT_RECOVERY_WAITING: it will go on when the limit is over
 * @AI_LIMIT_RECOVERY_CHECKING: the time has come, and it is being asked
 *   whether the limit really is over
 * @AI_LIMIT_RECOVERY_RESUMED: the conversation was resumed
 * @AI_LIMIT_RECOVERY_CANCELLED: somebody decided against it
 *
 * Where a recovery stands.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_LIMIT_RECOVERY_NONE = 0,
	AI_LIMIT_RECOVERY_OFFERED,
	AI_LIMIT_RECOVERY_WAITING,
	AI_LIMIT_RECOVERY_CHECKING,
	AI_LIMIT_RECOVERY_RESUMED,
	AI_LIMIT_RECOVERY_CANCELLED
} AiLimitRecoveryState;

#define AI_TYPE_LIMIT_RECOVERY_STATE (ai_limit_recovery_state_get_type())
GType
ai_limit_recovery_state_get_type(void) G_GNUC_CONST;

gboolean
ai_limit_read_error(
	const GError *error,
	gint64        now_us,
	gint64       *out_reset_us
);

gchar *
ai_limit_format(
	gint64 reset_us,
	gint64 now_us
);

#define AI_TYPE_LIMIT_RECOVERY (ai_limit_recovery_get_type())
G_DECLARE_FINAL_TYPE(AiLimitRecovery, ai_limit_recovery, AI, LIMIT_RECOVERY, GObject)

AiLimitRecovery *
ai_limit_recovery_new(
	const gchar *directory,
	const gchar *owner
);

void
ai_limit_recovery_load_async(
	AiLimitRecovery     *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_limit_recovery_load_finish(
	AiLimitRecovery  *self,
	GAsyncResult     *result,
	GError          **error
);

void
ai_limit_recovery_flush_async(
	AiLimitRecovery     *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_limit_recovery_flush_finish(
	AiLimitRecovery  *self,
	GAsyncResult     *result,
	GError          **error
);

AiLimitRecoveryState
ai_limit_recovery_get_state(AiLimitRecovery *self);

const gchar *
ai_limit_recovery_get_provider(AiLimitRecovery *self);

gint64
ai_limit_recovery_get_reset_us(AiLimitRecovery *self);

gint64
ai_limit_recovery_get_resume_us(AiLimitRecovery *self);

gboolean
ai_limit_recovery_can_accept(AiLimitRecovery *self);

gboolean
ai_limit_recovery_note_error(
	AiLimitRecovery *self,
	const GError    *error,
	const gchar     *provider,
	gint64           now_us
);

gboolean
ai_limit_recovery_accept(
	AiLimitRecovery  *self,
	gint64            now_us,
	GError          **error
);

void
ai_limit_recovery_cancel(AiLimitRecovery *self);

void
ai_limit_recovery_checked(
	AiLimitRecovery *self,
	gboolean         limited,
	gint64           reset_us,
	gint64           now_us
);

gchar *
ai_limit_recovery_dup_text(
	AiLimitRecovery *self,
	gint64           now_us
);

gboolean
ai_limit_recovery_tick(
	AiLimitRecovery *self,
	gint64           now_us
);

void
ai_limit_recovery_start(AiLimitRecovery *self);

void
ai_limit_recovery_stop(AiLimitRecovery *self);

G_END_DECLS
