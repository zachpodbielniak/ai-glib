/*
 * ai-permission-mode.c - How much an agent may do without asking
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-permission-mode.h"

/* One row per mode, in enum order.  Every frontend prints these words. */
static const struct
{
	const gchar *name;
	const gchar *label;
	const gchar *description;
} permission_modes[] = {
	{ "default", "Default",
	  "The provider's own settings decide" },
	{ "supervised", "Supervised",
	  "Asks before anything that changes something" },
	{ "accept-edits", "Accept edits",
	  "Edits files in the workspace; asks about the rest" },
	{ "auto", "Auto",
	  "The agent's own reviewer decides what is safe; asks about the rest" },
	{ "full-access", "Full access",
	  "Runs everything without asking" },
	{ "plan", "Plan",
	  "Reads and plans; changes nothing" }
};

GType
ai_permission_mode_get_type(void)
{
	static GType mode_type = 0;

	if (g_once_init_enter(&mode_type))
	{
		static const GEnumValue values[] = {
			{ AI_PERMISSION_MODE_DEFAULT,
			  "AI_PERMISSION_MODE_DEFAULT", "default" },
			{ AI_PERMISSION_MODE_SUPERVISED,
			  "AI_PERMISSION_MODE_SUPERVISED", "supervised" },
			{ AI_PERMISSION_MODE_ACCEPT_EDITS,
			  "AI_PERMISSION_MODE_ACCEPT_EDITS", "accept-edits" },
			{ AI_PERMISSION_MODE_AUTO,
			  "AI_PERMISSION_MODE_AUTO", "auto" },
			{ AI_PERMISSION_MODE_FULL_ACCESS,
			  "AI_PERMISSION_MODE_FULL_ACCESS", "full-access" },
			{ AI_PERMISSION_MODE_PLAN,
			  "AI_PERMISSION_MODE_PLAN", "plan" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("AiPermissionMode", values);

		g_once_init_leave(&mode_type, type);
	}

	return mode_type;
}

/**
 * ai_permission_mode_to_string:
 * @mode: an #AiPermissionMode
 *
 * The stable name of @mode, as configuration and command lines spell it.
 *
 * Returns: (transfer none): the name; "default" for an unknown value
 *
 * Since: 0.33.0
 */
const gchar *
ai_permission_mode_to_string(AiPermissionMode mode)
{
	return permission_modes[(guint)mode < G_N_ELEMENTS(permission_modes)
	                        ? (guint)mode : 0].name;
}

/**
 * ai_permission_mode_from_string:
 * @text: (nullable): a name from ai_permission_mode_to_string()
 * @mode: (out): the mode
 *
 * Reads a mode's name.  An unknown name sets nothing: a typing error must
 * not choose a mode.
 *
 * Returns: whether @text named one
 *
 * Since: 0.33.0
 */
gboolean
ai_permission_mode_from_string(
	const gchar      *text,
	AiPermissionMode *mode
){
	guint i;

	g_return_val_if_fail(mode != NULL, FALSE);

	for (i = 0; text != NULL && i < G_N_ELEMENTS(permission_modes); i++)
	{
		if (g_str_equal(text, permission_modes[i].name))
		{
			*mode = (AiPermissionMode)i;
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * ai_permission_mode_get_label:
 * @mode: an #AiPermissionMode
 *
 * Returns: (transfer none): two words at most for a menu
 *
 * Since: 0.33.0
 */
const gchar *
ai_permission_mode_get_label(AiPermissionMode mode)
{
	return permission_modes[(guint)mode < G_N_ELEMENTS(permission_modes)
	                        ? (guint)mode : 0].label;
}

/**
 * ai_permission_mode_get_description:
 * @mode: an #AiPermissionMode
 *
 * Returns: (transfer none): one sentence on what @mode allows
 *
 * Since: 0.33.0
 */
const gchar *
ai_permission_mode_get_description(AiPermissionMode mode)
{
	return permission_modes[(guint)mode < G_N_ELEMENTS(permission_modes)
	                        ? (guint)mode : 0].description;
}
