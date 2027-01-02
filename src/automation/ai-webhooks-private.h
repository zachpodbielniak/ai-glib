/*
 * ai-webhooks-private.h - Whether a hook server trusts its address
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-webhooks-private.h is private to ai-glib."
#endif

#include "automation/ai-webhooks.h"

G_BEGIN_DECLS

/* What listening beyond loopback sets; a test sets it without doing so. */
void
ai_webhooks_set_local(
	AiWebhooks *self,
	gboolean    local
);

/* How long a request may take to arrive. */
void
ai_webhooks_set_read_ms(AiWebhooks *self, guint read_ms);

G_END_DECLS
