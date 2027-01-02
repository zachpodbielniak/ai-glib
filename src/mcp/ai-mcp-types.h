/*
 * ai-mcp-types.h - What an MCP server looks like to a frontend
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

G_BEGIN_DECLS

/**
 * AiMcpServerState:
 * @AI_MCP_SERVER_STOPPED: configured and allowed, not started yet
 * @AI_MCP_SERVER_STARTING: being started, or waiting to be tried again
 * @AI_MCP_SERVER_READY: running, its tools are known
 * @AI_MCP_SERVER_FAILED: could not be started, or died; see the error
 * @AI_MCP_SERVER_DISABLED: switched off by the person or in its definition
 * @AI_MCP_SERVER_NEEDS_APPROVAL: a project asks for it and nobody has
 *   allowed this exact definition yet
 * @AI_MCP_SERVER_DENIED: a project asks for it and the person said no
 * @AI_MCP_SERVER_SKIPPED: its definition cannot be used; see the error
 *
 * Where one configured server stands.
 */
typedef enum
{
	AI_MCP_SERVER_STOPPED = 0,
	AI_MCP_SERVER_STARTING,
	AI_MCP_SERVER_READY,
	AI_MCP_SERVER_FAILED,
	AI_MCP_SERVER_DISABLED,
	AI_MCP_SERVER_NEEDS_APPROVAL,
	AI_MCP_SERVER_DENIED,
	AI_MCP_SERVER_SKIPPED
} AiMcpServerState;

const gchar *
ai_mcp_server_state_to_string(AiMcpServerState state);

/**
 * AiMcpHints:
 * @AI_MCP_HINT_NONE: the server says nothing
 * @AI_MCP_HINT_READ_ONLY: it says the tool changes nothing
 * @AI_MCP_HINT_DESTRUCTIVE: it says the tool may destroy something
 * @AI_MCP_HINT_IDEMPOTENT: it says calling twice does no more than once
 * @AI_MCP_HINT_OPEN_WORLD: it says the tool reaches outside services
 *
 * What a server *claims* about one of its tools. The claim comes from a
 * program that may be wrong or lying, so it is something to show beside a
 * permission question and never a reason to skip it.
 */
typedef enum
{
	AI_MCP_HINT_NONE        = 0,
	AI_MCP_HINT_READ_ONLY   = 1 << 0,
	AI_MCP_HINT_DESTRUCTIVE = 1 << 1,
	AI_MCP_HINT_IDEMPOTENT  = 1 << 2,
	AI_MCP_HINT_OPEN_WORLD  = 1 << 3
} AiMcpHints;

/* ------------------------------------------------------------------ */

/**
 * AiMcpServer:
 *
 * A snapshot of one configured server: what it is, where it was
 * configured and how it is doing. It does not change after it was taken.
 */
typedef struct _AiMcpServer AiMcpServer;

#define AI_TYPE_MCP_SERVER (ai_mcp_server_get_type())

GType
ai_mcp_server_get_type(void);

AiMcpServer *
ai_mcp_server_ref(AiMcpServer *self);

void
ai_mcp_server_unref(AiMcpServer *self);

const gchar *
ai_mcp_server_get_name(AiMcpServer *self);

AiMcpServerState
ai_mcp_server_get_state(AiMcpServer *self);

const gchar *
ai_mcp_server_get_error(AiMcpServer *self);

guint
ai_mcp_server_get_n_tools(AiMcpServer *self);

guint
ai_mcp_server_get_n_skipped_tools(AiMcpServer *self);

const gchar *
ai_mcp_server_get_source(AiMcpServer *self);

gboolean
ai_mcp_server_get_trusted(AiMcpServer *self);

const gchar *
ai_mcp_server_get_definition(AiMcpServer *self);

const gchar *
ai_mcp_server_get_summary(AiMcpServer *self);

const gchar *
ai_mcp_server_get_fingerprint(AiMcpServer *self);

const gchar *
ai_mcp_server_get_version(AiMcpServer *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiMcpServer, ai_mcp_server_unref)

/* ------------------------------------------------------------------ */

/**
 * AiMcpItemKind:
 * @AI_MCP_ITEM_PROMPT: a prompt template, which reads as a command
 * @AI_MCP_ITEM_RESOURCE: something that can be read by its URI
 *
 * What an #AiMcpItem is.
 */
typedef enum
{
	AI_MCP_ITEM_PROMPT = 0,
	AI_MCP_ITEM_RESOURCE
} AiMcpItemKind;

/**
 * AiMcpItem:
 *
 * One prompt or resource a server offers. Immutable.
 */
typedef struct _AiMcpItem AiMcpItem;

#define AI_TYPE_MCP_ITEM (ai_mcp_item_get_type())

GType
ai_mcp_item_get_type(void);

AiMcpItem *
ai_mcp_item_ref(AiMcpItem *self);

void
ai_mcp_item_unref(AiMcpItem *self);

AiMcpItemKind
ai_mcp_item_get_kind(AiMcpItem *self);

const gchar *
ai_mcp_item_get_server(AiMcpItem *self);

const gchar *
ai_mcp_item_get_name(AiMcpItem *self);

const gchar *
ai_mcp_item_get_title(AiMcpItem *self);

const gchar *
ai_mcp_item_get_description(AiMcpItem *self);

const gchar *
ai_mcp_item_get_uri(AiMcpItem *self);

const gchar *
ai_mcp_item_get_mime_type(AiMcpItem *self);

const gchar *
ai_mcp_item_get_command(AiMcpItem *self);

guint
ai_mcp_item_get_n_arguments(AiMcpItem *self);

gboolean
ai_mcp_item_get_argument(
	AiMcpItem    *self,
	guint         index,
	const gchar **out_name,
	const gchar **out_description,
	gboolean     *out_required
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiMcpItem, ai_mcp_item_unref)

G_END_DECLS
