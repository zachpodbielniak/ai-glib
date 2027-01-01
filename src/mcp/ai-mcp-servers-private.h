/*
 * ai-mcp-servers-private.h - Which servers are configured, and allowed
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.  Private: not installed.
 *
 * The part of AiMcpTools that reads files: pure functions of their
 * arguments, run on the I/O thread.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-mcp-servers-private.h is an internal header"
#endif

#include <glib.h>

#include "mcp/ai-mcp-link-private.h"

G_BEGIN_DECLS

typedef struct
{
	gchar    *path;
	gboolean  trusted;
	gboolean  project_entry;   /* the `projects` map, not `mcpServers` */
} AiMcpSource;

AiMcpSource *ai_mcp_source_new(const gchar *path, gboolean trusted, gboolean project_entry);
void         ai_mcp_source_free(gpointer source);

/* One server as one file defines it. */
typedef struct
{
	gchar            *name;
	gchar            *source;
	gboolean          trusted;
	gboolean          disabled;       /* in the file */
	gchar            *definition;     /* as written, indented */
	gchar            *summary;
	gchar            *fingerprint;
	gchar            *problem;        /* why it cannot be used, or NULL */

	/* with variables expanded; unset when there is a problem */
	gchar            *expanded;       /* JSON */
	gchar           **argv;
	gchar           **env;
	gchar            *url;
	gchar           **headers;
	gboolean          legacy_sse;

	/* AiMcpTools's */
	AiMcpServerState  state;          /* STOPPED means: may run */
	gboolean          shown;
	AiMcpLink        *link;
} AiMcpDefinition;

void ai_mcp_definition_free(gpointer definition);

/* What the person decided for one project: name -> value. */
typedef struct
{
	GHashTable *approved;   /* fingerprint */
	GHashTable *denied;     /* fingerprint */
	GHashTable *enabled;    /* "true" or "false" */
} AiMcpDecisions;

AiMcpDecisions *ai_mcp_decisions_new(void);
void            ai_mcp_decisions_free(AiMcpDecisions *decisions);

/* A file that cannot be read becomes a definition with a problem, so it
 * is seen and hides nothing. */
GPtrArray      *ai_mcp_definitions_read(GPtrArray *sources, const gchar *project_dir,
                                        const gchar * const *env);

gchar          *ai_mcp_decisions_dup_path(void);
AiMcpDecisions *ai_mcp_decisions_read(const gchar *path, const gchar *project);

/* @value NULL removes it. */
gboolean        ai_mcp_decisions_write(const gchar *path, const gchar *project, const gchar *section,
                                       const gchar *name, const gchar *value, GError **error);

G_END_DECLS
