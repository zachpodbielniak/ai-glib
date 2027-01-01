/*
 * ai-mcp-types-private.h - The layout of the values in ai-mcp-types.h
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.  Private: not installed.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-mcp-types-private.h is an internal header"
#endif

#include "mcp/ai-mcp-types.h"

G_BEGIN_DECLS

struct _AiMcpServer
{
	gchar            *name;
	AiMcpServerState  state;
	gchar            *error;
	guint             n_tools;
	guint             n_skipped_tools;
	gchar            *source;
	gboolean          trusted;
	gchar            *definition;
	gchar            *summary;
	gchar            *fingerprint;
	gchar            *version;
};

typedef struct
{
	gchar    *name;
	gchar    *description;
	gboolean  required;
} AiMcpArgument;

struct _AiMcpItem
{
	AiMcpItemKind  kind;
	gchar         *server;
	gchar         *name;
	gchar         *title;
	gchar         *description;
	gchar         *uri;
	gchar         *mime_type;
	gchar         *command;
	GPtrArray     *arguments;   /* AiMcpArgument */
};

/* Zeroed, one reference, to be filled in by the caller. */
AiMcpServer   *ai_mcp_server_new_internal(void);
AiMcpItem     *ai_mcp_item_new_internal(AiMcpItemKind kind);
AiMcpArgument *ai_mcp_argument_new_internal(const gchar *name, const gchar *description, gboolean required);

/*
 * A name every provider accepts ([A-Za-z_][A-Za-z0-9_-]{0,63}) for @tool
 * of @server: `server__tool` when that is valid and can mean nothing
 * else, otherwise a cleaned and shortened form with eight digits of a
 * hash of the real names.  Depends on nothing but the two names.
 */
gchar         *ai_mcp_exposed_name(const gchar *server, const gchar *tool);

G_END_DECLS
