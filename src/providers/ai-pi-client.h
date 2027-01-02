/*
 * ai-pi-client.h - Pi coding agent CLI client (pi)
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

#include <glib-object.h>

#include "core/ai-cli-client.h"
#include "core/ai-config.h"

G_BEGIN_DECLS

#define AI_TYPE_PI_CLIENT (ai_pi_client_get_type())

G_DECLARE_FINAL_TYPE(AiPiClient, ai_pi_client, AI, PI_CLIENT, AiCliClient)

/**
 * AI_PI_DEFAULT_MODEL:
 *
 * The default model: pass no `--model`, so Pi uses the one in its own
 * settings.  Pi runs models of many services, so any other default would
 * be a guess about which of them the user signed in to.
 *
 * Since: 0.33.0
 */
#define AI_PI_DEFAULT_MODEL "default"

AiPiClient *
ai_pi_client_new(void);

AiPiClient *
ai_pi_client_new_with_config(AiConfig *config);

G_END_DECLS
