/*
 * ai-mcp-link-private.h - One connection to one MCP server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 *
 * All MCP work -- spawning, reading, parsing, HTTP -- happens on one I/O
 * thread per AiMcpTools with a main context of its own (AiMcpIo), for two
 * reasons.  The main loop never waits on a server; and a tool call made
 * from ai_tool_executor_run(), which spins a *private* context, is still
 * answered, which a transport attached to the default context would not
 * be.  Everything that crosses between the threads is a string, a GBytes
 * or an immutable struct, never a JsonNode.
 *
 * The transports are mcp-glib's (stdio) and ours (HTTP, ai-mcp-http.c).
 * The JSON-RPC session is ours rather than McpClient, because McpClient
 * drops a tool's _meta (MCP Apps live there), reads only the first page
 * of a list, cannot announce an extension, never sends
 * notifications/cancelled, and warns -- fatally under fatal-warnings --
 * about what the peer sent.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-mcp-link-private.h is an internal header"
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <mcp.h>

#include "mcp/ai-mcp-types.h"

G_BEGIN_DECLS

/* ------------------------------------------------------------------ */

typedef struct _AiMcpIo AiMcpIo;

AiMcpIo *ai_mcp_io_new(void);
AiMcpIo *ai_mcp_io_ref(AiMcpIo *io);
void     ai_mcp_io_unref(AiMcpIo *io);
void     ai_mcp_io_quit(AiMcpIo *io);

/*
 * Runs @func(@data) on the I/O thread, in the order posted.  FALSE, with
 * @data not touched, once ai_mcp_io_quit() was called.
 */
gboolean ai_mcp_io_post(AiMcpIo *io, GSourceFunc func, gpointer data);

/* ------------------------------------------------------------------ */

typedef struct
{
	gchar    *name;           /* as the server spells it */
	gchar    *title;
	gchar    *description;
	gchar    *schema;         /* inputSchema, JSON text */
	AiMcpHints hints;
	gchar    *ui_uri;         /* MCP Apps, or NULL */
	gboolean  for_model;
	gboolean  for_app;
} AiMcpToolInfo;

/* What a link looks like from outside.  Immutable once published. */
typedef struct
{
	AiMcpServerState  state;
	gchar            *error;
	gchar            *instructions;
	gchar            *server_name;
	gchar            *server_version;
	GPtrArray        *tools;       /* AiMcpToolInfo; NULL until first listed */
	GPtrArray        *prompts;     /* AiMcpItem */
	GPtrArray        *resources;   /* AiMcpItem */
	guint             skipped_tools;
} AiMcpSnapshot;

AiMcpSnapshot *ai_mcp_snapshot_ref(AiMcpSnapshot *snapshot);
void           ai_mcp_snapshot_unref(AiMcpSnapshot *snapshot);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiMcpSnapshot, ai_mcp_snapshot_unref)

const AiMcpToolInfo *ai_mcp_snapshot_find_tool(AiMcpSnapshot *snapshot, const gchar *name);

/* ------------------------------------------------------------------ */

typedef struct
{
	gchar       *name;
	gchar      **argv;          /* stdio */
	gchar      **env;           /* the whole child environment */
	gchar       *cwd;           /* nullable */
	gchar       *url;           /* HTTP */
	gchar      **headers;       /* name, value, name, value, ..., NULL */
	gboolean     legacy_sse;
	gchar       *root_dir;      /* answered to roots/list, nullable */
	guint        start_timeout_ms;
	gboolean     apps;          /* announce MCP Apps */
} AiMcpLinkConfig;

void ai_mcp_link_config_free(AiMcpLinkConfig *config);

typedef struct _AiMcpLink AiMcpLink;

/* Called on the I/O thread whenever the snapshot changed. */
typedef void (*AiMcpPoke)(gpointer data);

/* Takes @config; @data is released with @data_free. */
AiMcpLink *ai_mcp_link_new(AiMcpIo *io, AiMcpLinkConfig *config,
                           AiMcpPoke poke, gpointer data, GDestroyNotify data_free);
AiMcpLink *ai_mcp_link_ref(AiMcpLink *link);
void       ai_mcp_link_unref(AiMcpLink *link);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiMcpLink, ai_mcp_link_unref)

const gchar   *ai_mcp_link_get_name(AiMcpLink *link);
AiMcpSnapshot *ai_mcp_link_dup_snapshot(AiMcpLink *link);

/*
 * Starts the server if it is not running.  Completes when it is ready or
 * has failed, on the caller's thread-default context.
 */
void     ai_mcp_link_start_async(AiMcpLink *link, GCancellable *cancellable,
                                 GAsyncReadyCallback callback, gpointer user_data);
gboolean ai_mcp_link_start_finish(GAsyncResult *result, GError **error);

/* Stops for good.  Completes when the process tree is gone. */
void     ai_mcp_link_stop_async(AiMcpLink *link, GAsyncReadyCallback callback,
                                gpointer user_data);
gboolean ai_mcp_link_stop_finish(GAsyncResult *result);

/* Drops the run and starts a new one, backoff forgotten. */
void     ai_mcp_link_restart(AiMcpLink *link);

/*
 * Turns the `result` of an answer into what the caller wants.  Runs on
 * the I/O thread, so a large answer is parsed and mapped off the loop.
 */
typedef gpointer (*AiMcpConvert)(JsonNode *result, gpointer data, GError **error);

/*
 * One request.  Starts the server when it is down.  @params is JSON text
 * or NULL.  @convert_data is released with @convert_free, and what
 * @convert returned with @result_free when nobody takes it.
 */
void     ai_mcp_link_request_async(AiMcpLink *link, const gchar *method,
                                   const gchar *params, guint timeout_ms,
                                   AiMcpConvert convert, gpointer convert_data,
                                   GDestroyNotify convert_free, GDestroyNotify result_free,
                                   GCancellable *cancellable,
                                   GAsyncReadyCallback callback, gpointer user_data);
gpointer ai_mcp_link_request_finish(GAsyncResult *result, GError **error);

/* ------------------------------------------------------------------ */

/* What a CallToolResult was mapped to. */
typedef struct
{
	gchar     *text;      /* never NULL, bounded, valid UTF-8 */
	gboolean   is_error;
	GPtrArray *images;    /* AiMcpImage */
	gchar     *raw;       /* the result as JSON, only when asked for */
} AiMcpCallResult;

typedef struct
{
	GBytes *bytes;
	gchar  *mime_type;
} AiMcpImage;

/* An AiMcpConvert.  @data is GINT_TO_POINTER(TRUE) to keep the raw JSON. */
gpointer ai_mcp_call_result_convert(JsonNode *result, gpointer data, GError **error);
void     ai_mcp_call_result_free(gpointer result);

/* `{"contents": [...]}` and `{"messages": [...]}` as text. */
gpointer ai_mcp_contents_convert(JsonNode *result, gpointer data, GError **error);
gpointer ai_mcp_messages_convert(JsonNode *result, gpointer data, GError **error);

/* Base64 with a size bound checked before decoding. */
GBytes  *ai_mcp_decode_base64(const gchar *text, gsize max_bytes);

/* @text cut to @max_bytes on a character boundary, with a note. */
gchar   *ai_mcp_bounded_text(const gchar *text, gsize max_bytes);

/* ------------------------------------------------------------------
 * The streamable HTTP transport, and the older HTTP+SSE one
 * ------------------------------------------------------------------ */

#define AI_TYPE_MCP_HTTP (ai_mcp_http_get_type())
G_DECLARE_FINAL_TYPE(AiMcpHttp, ai_mcp_http, AI, MCP_HTTP, GObject)

/* @headers: name, value, ..., NULL */
AiMcpHttp *ai_mcp_http_new(const gchar *url, const gchar * const *headers,
                           gboolean legacy_sse, gsize max_bytes);

/* After initialize: names the version on every request and opens the
 * stream the server sends its own messages on. */
void       ai_mcp_http_ready(AiMcpHttp *self, const gchar *protocol_version);

G_END_DECLS
