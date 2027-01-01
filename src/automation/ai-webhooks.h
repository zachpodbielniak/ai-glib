/*
 * ai-webhooks.h - Starts schedules from HTTP deliveries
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

#include "automation/ai-scheduler.h"

G_BEGIN_DECLS

#define AI_TYPE_WEBHOOKS (ai_webhooks_get_type())

G_DECLARE_FINAL_TYPE(AiWebhooks, ai_webhooks, AI, WEBHOOKS, GObject)

AiWebhooks *
ai_webhooks_new(AiScheduler *scheduler);

gboolean
ai_webhooks_start(
	AiWebhooks   *self,
	GError      **error
);

void
ai_webhooks_stop(AiWebhooks *self);

guint
ai_webhooks_get_port(AiWebhooks *self);

gchar *
ai_webhooks_dup_url(
	AiWebhooks  *self,
	const gchar *token
);

gchar *
ai_webhooks_render_prompt(
	const gchar *template_text,
	const gchar *body
);

gchar *
ai_webhooks_dup_deliveries(
	AiScheduler  *scheduler,
	const gchar  *schedule_id,
	GError      **error
);

G_END_DECLS
