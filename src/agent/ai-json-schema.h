/*
 * ai-json-schema.h - A small, bounded subset of JSON Schema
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

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

#define AI_TYPE_JSON_SCHEMA (ai_json_schema_get_type())

typedef struct _AiJsonSchema AiJsonSchema;

GType
ai_json_schema_get_type(void) G_GNUC_CONST;

AiJsonSchema *
ai_json_schema_new(
	const gchar  *text,
	GError      **error
);

AiJsonSchema *
ai_json_schema_ref(AiJsonSchema *self);

void
ai_json_schema_unref(AiJsonSchema *self);

const gchar *
ai_json_schema_get_text(AiJsonSchema *self);

JsonNode *
ai_json_schema_get_root(AiJsonSchema *self);

gboolean
ai_json_schema_validate(
	AiJsonSchema  *self,
	JsonNode      *node,
	GError       **error
);

gchar *
ai_json_schema_read(
	AiJsonSchema  *self,
	const gchar   *text,
	GError       **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiJsonSchema, ai_json_schema_unref)

G_END_DECLS
