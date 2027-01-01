/*
 * ai-mcp-app.h - A user interface an MCP server brings for a tool
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The published MCP Apps extension (io.modelcontextprotocol/ui,
 * specification 2026-01-26): a tool names a `ui://` resource, the host
 * shows that HTML in a sandbox, and the two talk JSON-RPC over
 * postMessage.  Everything but the showing is here.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * AI_MCP_APP_MIME_TYPE:
 *
 * The MIME type of an MCP App's document.
 */
#define AI_MCP_APP_MIME_TYPE "text/html;profile=mcp-app"

/**
 * AiMcpAppPermissions:
 * @AI_MCP_APP_PERMISSION_NONE: none
 * @AI_MCP_APP_PERMISSION_CAMERA: the camera
 * @AI_MCP_APP_PERMISSION_MICROPHONE: the microphone
 * @AI_MCP_APP_PERMISSION_GEOLOCATION: where the user is
 * @AI_MCP_APP_PERMISSION_CLIPBOARD_WRITE: writing to the clipboard
 *
 * What an app asks for. Asking is all it is: a host grants none of them
 * unless the person says so.
 */
typedef enum
{
	AI_MCP_APP_PERMISSION_NONE            = 0,
	AI_MCP_APP_PERMISSION_CAMERA          = 1 << 0,
	AI_MCP_APP_PERMISSION_MICROPHONE      = 1 << 1,
	AI_MCP_APP_PERMISSION_GEOLOCATION     = 1 << 2,
	AI_MCP_APP_PERMISSION_CLIPBOARD_WRITE = 1 << 3
} AiMcpAppPermissions;

#define AI_TYPE_MCP_APP (ai_mcp_app_get_type())

G_DECLARE_FINAL_TYPE(AiMcpApp, ai_mcp_app, AI, MCP_APP, GObject)

const gchar *
ai_mcp_app_get_server(AiMcpApp *self);

const gchar *
ai_mcp_app_get_tool(AiMcpApp *self);

const gchar *
ai_mcp_app_get_tool_use_id(AiMcpApp *self);

const gchar *
ai_mcp_app_get_uri(AiMcpApp *self);

const gchar *
ai_mcp_app_get_html(AiMcpApp *self);

const gchar *
ai_mcp_app_get_csp(AiMcpApp *self);

AiMcpAppPermissions
ai_mcp_app_get_permissions(AiMcpApp *self);

gboolean
ai_mcp_app_get_prefers_border(AiMcpApp *self);

const gchar *
ai_mcp_app_get_input_json(AiMcpApp *self);

const gchar *
ai_mcp_app_get_result_json(AiMcpApp *self);

void
ai_mcp_app_set_host_context(
	AiMcpApp    *self,
	const gchar *json
);

void
ai_mcp_app_receive(
	AiMcpApp    *self,
	const gchar *json
);

void
ai_mcp_app_close(
	AiMcpApp    *self,
	const gchar *reason
);

G_END_DECLS
