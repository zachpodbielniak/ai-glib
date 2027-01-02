/*
 * ai-provider-health.h - Whether a provider can be used, and what to do
 *                        when it cannot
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

#include <gio/gio.h>

#include "core/ai-config.h"
#include "core/ai-enums.h"

G_BEGIN_DECLS

/**
 * AiHealthState:
 * @AI_HEALTH_UNKNOWN: nothing is known to be wrong, and something that
 *   matters could not be told -- most often whether it is signed in
 * @AI_HEALTH_OK: it can be used, as far as can be told without using it
 * @AI_HEALTH_WARNING: it may work, and something should be looked at
 * @AI_HEALTH_ERROR: it cannot be used as it is
 *
 * The one-word answer.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_HEALTH_UNKNOWN = 0,
	AI_HEALTH_OK,
	AI_HEALTH_WARNING,
	AI_HEALTH_ERROR
} AiHealthState;

GType ai_health_state_get_type(void);
#define AI_TYPE_HEALTH_STATE (ai_health_state_get_type())

const gchar *
ai_health_state_to_string(AiHealthState state);

#define AI_TYPE_PROVIDER_HEALTH (ai_provider_health_get_type())

typedef struct _AiProviderHealth AiProviderHealth;

GType
ai_provider_health_get_type(void) G_GNUC_CONST;

AiProviderHealth *
ai_provider_health_ref(AiProviderHealth *self);

void
ai_provider_health_unref(AiProviderHealth *self);

const gchar *
ai_provider_health_get_provider(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_name(const AiProviderHealth *self);

AiHealthState
ai_provider_health_get_state(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_message(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_fix_command(const AiProviderHealth *self);

gboolean
ai_provider_health_get_is_program(const AiProviderHealth *self);

AiTriState
ai_provider_health_get_installed(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_executable(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_version(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_minimum_version(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_checked_version(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_latest_version(const AiProviderHealth *self);

AiTriState
ai_provider_health_get_update_available(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_update_command(const AiProviderHealth *self);

AiTriState
ai_provider_health_get_signed_in(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_account(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_login_command(const AiProviderHealth *self);

gboolean
ai_provider_health_get_has_api_key(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_api_key_source(const AiProviderHealth *self);

const gchar *
ai_provider_health_get_endpoint(const AiProviderHealth *self);

AiTriState
ai_provider_health_get_reachable(const AiProviderHealth *self);

gint64
ai_provider_health_get_checked_at(const AiProviderHealth *self);

void
ai_provider_health_check_async(
	GObject             *provider,
	guint                timeout_ms,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

AiProviderHealth *
ai_provider_health_check_finish(
	GAsyncResult  *result,
	GError       **error
);

#define AI_TYPE_PROVIDER_HEALTH_MONITOR (ai_provider_health_monitor_get_type())

G_DECLARE_FINAL_TYPE(AiProviderHealthMonitor, ai_provider_health_monitor,
                     AI, PROVIDER_HEALTH_MONITOR, GObject)

AiProviderHealthMonitor *
ai_provider_health_monitor_new(AiConfig *config);

void
ai_provider_health_monitor_set_provider(
	AiProviderHealthMonitor *self,
	const gchar             *name,
	GObject                 *provider
);

AiProviderHealth *
ai_provider_health_monitor_get(
	AiProviderHealthMonitor *self,
	const gchar             *name
);

GList *
ai_provider_health_monitor_list(AiProviderHealthMonitor *self);

gboolean
ai_provider_health_monitor_is_checking(AiProviderHealthMonitor *self);

void
ai_provider_health_monitor_check_async(
	AiProviderHealthMonitor *self,
	const gchar             *name,
	GCancellable            *cancellable,
	GAsyncReadyCallback      callback,
	gpointer                 user_data
);

AiProviderHealth *
ai_provider_health_monitor_check_finish(
	AiProviderHealthMonitor  *self,
	GAsyncResult             *result,
	GError                  **error
);

void
ai_provider_health_monitor_check_all_async(
	AiProviderHealthMonitor *self,
	GCancellable            *cancellable,
	GAsyncReadyCallback      callback,
	gpointer                 user_data
);

GList *
ai_provider_health_monitor_check_all_finish(
	AiProviderHealthMonitor  *self,
	GAsyncResult             *result,
	GError                  **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiProviderHealth, ai_provider_health_unref)

G_END_DECLS
