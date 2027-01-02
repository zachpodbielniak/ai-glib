/*
 * ai-tool-digest-private.h - Whether a tool is still the tool it was
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A tool from an MCP server can change what its name does while the name
 * stays the same.  An approval that is to outlast one call is given to
 * the definition somebody saw, and this is how it is recognised.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <string.h>

#include <json-glib/json-glib.h>

#include "model/ai-tool.h"

G_BEGIN_DECLS

/*
 * ai_tool_dup_digest_internal:
 * @tool: (nullable): a tool
 *
 * SHA-256 of its name, description and input schema, each preceded by its
 * length so that no two tools spell the same bytes.
 *
 * Returns: (transfer full) (nullable): the digest, or %NULL for no tool
 */
static inline gchar *
ai_tool_dup_digest_internal(AiTool *tool)
{
	g_autoptr(GChecksum) sum = NULL;
	g_autoptr(JsonNode) schema = NULL;
	g_autofree gchar *json = NULL;
	const gchar *parts[3];
	guint i;

	if (tool == NULL)
		return NULL;
	schema = ai_tool_get_parameters_json(tool);
	json = schema != NULL ? json_to_string(schema, FALSE) : g_strdup("");
	parts[0] = ai_tool_get_name(tool);
	parts[1] = ai_tool_get_description(tool);
	parts[2] = json;

	sum = g_checksum_new(G_CHECKSUM_SHA256);
	for (i = 0; i < G_N_ELEMENTS(parts); i++)
	{
		const gchar *part = parts[i] != NULL ? parts[i] : "";
		g_autofree gchar *length = g_strdup_printf("%" G_GSIZE_FORMAT ":", strlen(part));

		g_checksum_update(sum, (const guchar *)length, -1);
		g_checksum_update(sum, (const guchar *)part, -1);
	}
	return g_strdup(g_checksum_get_string(sum));
}

G_END_DECLS
