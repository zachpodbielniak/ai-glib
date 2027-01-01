/*
 * ai-yaml-edit-private.h - Change one key of a YAML file a person wrote
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-yaml-edit-private.h is private to ai-glib."
#endif

#include <glib.h>

G_BEGIN_DECLS

/* What to put at a key: a scalar, or a list of strings when @scalar is NULL. */
typedef struct
{
	const gchar        *scalar;
	gboolean            literal;   /* @scalar or the items are words YAML may type: true, 250, off */
	const gchar *const *list;
} AiYamlValue;

gchar *
ai_yaml_edit_set(
	const gchar        *text,
	const gchar *const *path,
	const AiYamlValue  *value,
	GError            **error
);

G_END_DECLS
