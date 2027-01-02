/*
 * ai-claude-interact.h - Claude Code's control protocol, as far as it asks
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <json-glib/json-glib.h>

#include "core/ai-cli-client.h"

G_BEGIN_DECLS

/*
 * Deals with a `control_request` or `control_cancel_request` line: puts it
 * to whoever listens for AiInteractive::interaction, or refuses it.
 * Called from a stream parse.  Returns FALSE for any other line.
 */
gboolean
ai_claude_interact_line(
	AiCliClient *client,
	JsonObject  *obj,
	GPtrArray   *events
);

G_END_DECLS
