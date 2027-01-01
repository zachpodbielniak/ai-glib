/*
 * ai-mcp-app-private.h - Making an AiMcpApp
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.  Private: not installed.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-mcp-app-private.h is an internal header"
#endif

#include "mcp/ai-mcp-app.h"
#include "mcp/ai-mcp-link-private.h"

G_BEGIN_DECLS

typedef struct
{
	gchar               *html;
	gchar               *csp;
	AiMcpAppPermissions  permissions;
	gboolean             prefers_border;
} AiMcpAppDocument;

void      ai_mcp_app_document_free(gpointer document);

/* An AiMcpConvert for resources/read: validates and bounds the document. */
gpointer  ai_mcp_app_document_convert(JsonNode *result, gpointer data, GError **error);

/* Takes @document.  @input and @result are JSON texts. */
AiMcpApp *ai_mcp_app_new_internal(AiMcpLink *link, const gchar *tool, const gchar *tool_use_id,
                                  const gchar *uri, const gchar *input, const gchar *result,
                                  guint call_timeout_ms, AiMcpAppDocument *document);

G_END_DECLS
