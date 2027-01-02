/*
 * ai-ssh-machines.h - The machines of the configuration, for a brigade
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

#include "agent/ai-brigade.h"
#include "core/ai-config.h"

G_BEGIN_DECLS

gint
ai_ssh_machines_add(
	AiBrigade  *brigade,
	AiConfig   *config,
	GError    **error
);

G_END_DECLS
