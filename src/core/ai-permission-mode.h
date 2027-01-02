/*
 * ai-permission-mode.h - How much an agent may do without asking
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

G_BEGIN_DECLS

/**
 * AiPermissionMode:
 * @AI_PERMISSION_MODE_DEFAULT: no mode was chosen; the provider's own
 *   settings (skip-permissions, permission-mode, sandbox) decide
 * @AI_PERMISSION_MODE_SUPERVISED: anything that changes something is asked
 *   about, and refused when nobody is there to answer
 * @AI_PERMISSION_MODE_ACCEPT_EDITS: files in the workspace may be changed
 *   without asking; anything else is asked about
 * @AI_PERMISSION_MODE_AUTO: the engine's own reviewer decides what is safe
 *   and asks about the rest
 * @AI_PERMISSION_MODE_FULL_ACCESS: nothing is asked
 * @AI_PERMISSION_MODE_PLAN: read and plan; change nothing
 *
 * One vocabulary for what every wrapped CLI spells its own way.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_PERMISSION_MODE_DEFAULT,
	AI_PERMISSION_MODE_SUPERVISED,
	AI_PERMISSION_MODE_ACCEPT_EDITS,
	AI_PERMISSION_MODE_AUTO,
	AI_PERMISSION_MODE_FULL_ACCESS,
	AI_PERMISSION_MODE_PLAN
} AiPermissionMode;

#define AI_TYPE_PERMISSION_MODE (ai_permission_mode_get_type())

GType
ai_permission_mode_get_type(void) G_GNUC_CONST;

const gchar *
ai_permission_mode_to_string(AiPermissionMode mode);

gboolean
ai_permission_mode_from_string(
	const gchar      *text,
	AiPermissionMode *mode
);

const gchar *
ai_permission_mode_get_label(AiPermissionMode mode);

const gchar *
ai_permission_mode_get_description(AiPermissionMode mode);

G_END_DECLS
