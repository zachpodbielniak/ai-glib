/*
 * ai-mcp-tools.h - MCP servers as tools of an AiToolExecutor
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A wrapped CLI runs MCP servers by itself.  A provider spoken to over
 * HTTP has nobody to do that, so this does: it reads the configuration,
 * starts the servers, and registers what they offer on an executor, where
 * a call is approved, shown and answered like any other tool call.
 *
 * |[<!-- language="C" -->
 * g_autoptr(AiMcpTools) mcp = ai_mcp_tools_new ("/home/me/project");
 *
 * ai_mcp_tools_set_executor (mcp, executor);
 * ai_mcp_tools_start_async (mcp, NULL, on_started, NULL);
 * ]|
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "convenience/ai-tool-executor.h"
#include "mcp/ai-mcp-app.h"
#include "mcp/ai-mcp-types.h"

G_BEGIN_DECLS

#define AI_TYPE_MCP_TOOLS (ai_mcp_tools_get_type())

G_DECLARE_FINAL_TYPE(AiMcpTools, ai_mcp_tools, AI, MCP_TOOLS, GObject)

AiMcpTools *
ai_mcp_tools_new(const gchar *project_dir);

void
ai_mcp_tools_add_file(
	AiMcpTools  *self,
	const gchar *path,
	gboolean     trusted
);

void
ai_mcp_tools_set_environ(
	AiMcpTools          *self,
	const gchar * const *environ_
);

void
ai_mcp_tools_set_executor(
	AiMcpTools     *self,
	AiToolExecutor *executor
);

/* Reading the configuration */

gboolean
ai_mcp_tools_load(
	AiMcpTools  *self,
	GError     **error
);

void
ai_mcp_tools_load_async(
	AiMcpTools          *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_mcp_tools_load_finish(
	AiMcpTools    *self,
	GAsyncResult  *result,
	GError       **error
);

/* Running the servers */

gboolean
ai_mcp_tools_start(
	AiMcpTools    *self,
	GCancellable  *cancellable,
	GError       **error
);

void
ai_mcp_tools_start_async(
	AiMcpTools          *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_mcp_tools_start_finish(
	AiMcpTools    *self,
	GAsyncResult  *result,
	GError       **error
);

void
ai_mcp_tools_shutdown_async(
	AiMcpTools          *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_mcp_tools_shutdown_finish(
	AiMcpTools    *self,
	GAsyncResult  *result,
	GError       **error
);

gboolean
ai_mcp_tools_restart_server(
	AiMcpTools  *self,
	const gchar *name
);

/* What there is */

GList *
ai_mcp_tools_list_servers(AiMcpTools *self);

GList *
ai_mcp_tools_list_pending(AiMcpTools *self);

gboolean
ai_mcp_tools_approve(
	AiMcpTools   *self,
	AiMcpServer  *server,
	GError      **error
);

gboolean
ai_mcp_tools_deny(
	AiMcpTools   *self,
	AiMcpServer  *server,
	GError      **error
);

void
ai_mcp_tools_set_server_enabled(
	AiMcpTools  *self,
	const gchar *name,
	gboolean     enabled
);

gchar *
ai_mcp_tools_dup_instructions(AiMcpTools *self);

JsonObject *
ai_mcp_tools_dup_server_map(AiMcpTools *self);

/* Tools, for the permission question and the transcript */

gboolean
ai_mcp_tools_lookup_tool(
	AiMcpTools   *self,
	const gchar  *tool_name,
	gchar       **out_server,
	gchar       **out_tool,
	AiMcpHints   *out_hints
);

gchar *
ai_mcp_tools_dup_hint_text(
	AiMcpTools  *self,
	const gchar *tool_name
);

gboolean
ai_mcp_tools_get_searching(AiMcpTools *self);

GList *
ai_mcp_tools_take_images(
	AiMcpTools  *self,
	const gchar *tool_use_id
);

/* Prompts and resources */

GList *
ai_mcp_tools_list_prompts(AiMcpTools *self);

GList *
ai_mcp_tools_list_resources(AiMcpTools *self);

void
ai_mcp_tools_get_prompt_async(
	AiMcpTools          *self,
	AiMcpItem           *prompt,
	const gchar * const *arguments,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
ai_mcp_tools_get_prompt_finish(
	AiMcpTools    *self,
	GAsyncResult  *result,
	GError       **error
);

void
ai_mcp_tools_read_resource_async(
	AiMcpTools          *self,
	AiMcpItem           *resource,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
ai_mcp_tools_read_resource_finish(
	AiMcpTools    *self,
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS
