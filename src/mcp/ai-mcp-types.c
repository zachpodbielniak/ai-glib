/*
 * ai-mcp-types.c - What an MCP server looks like to a frontend
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "mcp/ai-mcp-types-private.h"

/* What OpenAI takes; the others take at least as much. */
#define MCP_NAME_MAX (64)

/**
 * ai_mcp_server_state_to_string:
 * @state: an #AiMcpServerState
 *
 * The one wording for a state, so two frontends do not invent two.
 *
 * Returns: (transfer none): a short phrase, such as "needs approval"
 */
const gchar *
ai_mcp_server_state_to_string(AiMcpServerState state)
{
	switch (state)
	{
		case AI_MCP_SERVER_STOPPED:        return "stopped";
		case AI_MCP_SERVER_STARTING:       return "starting";
		case AI_MCP_SERVER_READY:          return "ready";
		case AI_MCP_SERVER_FAILED:         return "failed";
		case AI_MCP_SERVER_DISABLED:       return "disabled";
		case AI_MCP_SERVER_NEEDS_APPROVAL: return "needs approval";
		case AI_MCP_SERVER_DENIED:         return "denied";
		case AI_MCP_SERVER_SKIPPED:        return "skipped";
		default:                           return "unknown";
	}
}

/* ------------------------------------------------------------------
 * AiMcpServer
 * ------------------------------------------------------------------ */

G_DEFINE_BOXED_TYPE(AiMcpServer, ai_mcp_server, ai_mcp_server_ref, ai_mcp_server_unref)

AiMcpServer *
ai_mcp_server_new_internal(void)
{
	return g_atomic_rc_box_new0(AiMcpServer);
}

/**
 * ai_mcp_server_ref: (skip)
 * @self: an #AiMcpServer
 *
 * Returns: (transfer full): @self with another reference
 */
AiMcpServer *
ai_mcp_server_ref(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return g_atomic_rc_box_acquire(self);
}

static void
server_clear(gpointer data)
{
	AiMcpServer *self = (AiMcpServer *)data;

	g_free(self->name);
	g_free(self->error);
	g_free(self->source);
	g_free(self->definition);
	g_free(self->summary);
	g_free(self->fingerprint);
	g_free(self->version);
}

/**
 * ai_mcp_server_unref: (skip)
 * @self: (transfer full): an #AiMcpServer
 *
 * Drops a reference.
 */
void
ai_mcp_server_unref(AiMcpServer *self)
{
	if (self != NULL)
		g_atomic_rc_box_release_full(self, server_clear);
}

/**
 * ai_mcp_server_get_name:
 * @self: an #AiMcpServer
 *
 * Returns: (transfer none): the name it is configured under
 */
const gchar *
ai_mcp_server_get_name(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->name;
}

/**
 * ai_mcp_server_get_state:
 * @self: an #AiMcpServer
 *
 * Returns: where it stood when the snapshot was taken
 */
AiMcpServerState
ai_mcp_server_get_state(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, AI_MCP_SERVER_STOPPED);

	return self->state;
}

/**
 * ai_mcp_server_get_error:
 * @self: an #AiMcpServer
 *
 * Why it failed or was skipped. Part of the text may be the server's own
 * last words on stderr: show it, never act on it.
 *
 * Returns: (transfer none) (nullable): the reason, or %NULL
 */
const gchar *
ai_mcp_server_get_error(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->error;
}

/**
 * ai_mcp_server_get_n_tools:
 * @self: an #AiMcpServer
 *
 * Returns: how many tools it offers the model
 */
guint
ai_mcp_server_get_n_tools(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->n_tools;
}

/**
 * ai_mcp_server_get_n_skipped_tools:
 * @self: an #AiMcpServer
 *
 * Returns: how many of its tools were left out because no provider would
 *   accept their definition
 */
guint
ai_mcp_server_get_n_skipped_tools(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->n_skipped_tools;
}

/**
 * ai_mcp_server_get_source:
 * @self: an #AiMcpServer
 *
 * Returns: (transfer none): the file it is configured in
 */
const gchar *
ai_mcp_server_get_source(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->source;
}

/**
 * ai_mcp_server_get_trusted:
 * @self: an #AiMcpServer
 *
 * Returns: %TRUE when it comes from the person's own configuration,
 *   %FALSE when a project brought it
 */
gboolean
ai_mcp_server_get_trusted(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, FALSE);

	return self->trusted;
}

/**
 * ai_mcp_server_get_definition:
 * @self: an #AiMcpServer
 *
 * The definition as it stands in the file, `${VARIABLES}` not expanded,
 * indented JSON. This is what an approval is for, so an approval question
 * shows it.
 *
 * Returns: (transfer none): the definition
 */
const gchar *
ai_mcp_server_get_definition(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->definition;
}

/**
 * ai_mcp_server_get_summary:
 * @self: an #AiMcpServer
 *
 * Returns: (transfer none): the command line or the URL, on one line,
 *   variables not expanded, and the names of the variables or headers it sets
 */
const gchar *
ai_mcp_server_get_summary(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->summary;
}

/**
 * ai_mcp_server_get_fingerprint:
 * @self: an #AiMcpServer
 *
 * Returns: (transfer none): the SHA-256 an approval is recorded under; it
 *   changes when anything in the definition does
 */
const gchar *
ai_mcp_server_get_fingerprint(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->fingerprint;
}

/**
 * ai_mcp_server_get_version:
 * @self: an #AiMcpServer
 *
 * Returns: (transfer none) (nullable): the name and version the running
 *   server gives itself
 */
const gchar *
ai_mcp_server_get_version(AiMcpServer *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->version;
}

/* ------------------------------------------------------------------
 * AiMcpItem
 * ------------------------------------------------------------------ */

G_DEFINE_BOXED_TYPE(AiMcpItem, ai_mcp_item, ai_mcp_item_ref, ai_mcp_item_unref)

static void
argument_free(gpointer data)
{
	AiMcpArgument *argument = (AiMcpArgument *)data;

	g_free(argument->name);
	g_free(argument->description);
	g_free(argument);
}

AiMcpArgument *
ai_mcp_argument_new_internal(
	const gchar *name,
	const gchar *description,
	gboolean     required
){
	AiMcpArgument *argument = g_new0(AiMcpArgument, 1);

	argument->name = g_strdup(name);
	argument->description = g_strdup(description);
	argument->required = required;

	return argument;
}

AiMcpItem *
ai_mcp_item_new_internal(AiMcpItemKind kind)
{
	AiMcpItem *self = g_atomic_rc_box_new0(AiMcpItem);

	self->kind = kind;
	self->arguments = g_ptr_array_new_with_free_func(argument_free);

	return self;
}

/**
 * ai_mcp_item_ref: (skip)
 * @self: an #AiMcpItem
 *
 * Returns: (transfer full): @self with another reference
 */
AiMcpItem *
ai_mcp_item_ref(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return g_atomic_rc_box_acquire(self);
}

static void
item_clear(gpointer data)
{
	AiMcpItem *self = (AiMcpItem *)data;

	g_free(self->server);
	g_free(self->name);
	g_free(self->title);
	g_free(self->description);
	g_free(self->uri);
	g_free(self->mime_type);
	g_free(self->command);
	g_ptr_array_unref(self->arguments);
}

/**
 * ai_mcp_item_unref: (skip)
 * @self: (transfer full): an #AiMcpItem
 *
 * Drops a reference.
 */
void
ai_mcp_item_unref(AiMcpItem *self)
{
	if (self != NULL)
		g_atomic_rc_box_release_full(self, item_clear);
}

/**
 * ai_mcp_item_get_kind:
 * @self: an #AiMcpItem
 *
 * Returns: whether it is a prompt or a resource
 */
AiMcpItemKind
ai_mcp_item_get_kind(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, AI_MCP_ITEM_PROMPT);

	return self->kind;
}

/**
 * ai_mcp_item_get_server:
 * @self: an #AiMcpItem
 *
 * Returns: (transfer none): the server that offers it
 */
const gchar *
ai_mcp_item_get_server(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->server;
}

/**
 * ai_mcp_item_get_name:
 * @self: an #AiMcpItem
 *
 * Returns: (transfer none): its name on that server
 */
const gchar *
ai_mcp_item_get_name(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->name;
}

/**
 * ai_mcp_item_get_title:
 * @self: an #AiMcpItem
 *
 * Returns: (transfer none): what to show a person: the title, or the name
 *   when it has none
 */
const gchar *
ai_mcp_item_get_title(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->title != NULL ? self->title : self->name;
}

/**
 * ai_mcp_item_get_description:
 * @self: an #AiMcpItem
 *
 * Returns: (transfer none) (nullable): the server's description
 */
const gchar *
ai_mcp_item_get_description(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->description;
}

/**
 * ai_mcp_item_get_uri:
 * @self: an #AiMcpItem
 *
 * Returns: (transfer none) (nullable): a resource's URI, %NULL for a prompt
 */
const gchar *
ai_mcp_item_get_uri(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->uri;
}

/**
 * ai_mcp_item_get_mime_type:
 * @self: an #AiMcpItem
 *
 * Returns: (transfer none) (nullable): a resource's MIME type
 */
const gchar *
ai_mcp_item_get_mime_type(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->mime_type;
}

/**
 * ai_mcp_item_get_command:
 * @self: an #AiMcpItem
 *
 * The name a harness lists the prompt under after the slash:
 * `mcp__SERVER__PROMPT`, cleaned the way tool names are.
 *
 * Returns: (transfer none) (nullable): the command name, %NULL for a
 *   resource
 */
const gchar *
ai_mcp_item_get_command(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->command;
}

/**
 * ai_mcp_item_get_n_arguments:
 * @self: an #AiMcpItem
 *
 * Returns: how many arguments a prompt takes
 */
guint
ai_mcp_item_get_n_arguments(AiMcpItem *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->arguments->len;
}

/**
 * ai_mcp_item_get_argument:
 * @self: an #AiMcpItem
 * @index: which argument, from 0
 * @out_name: (out) (transfer none) (optional): its name
 * @out_description: (out) (transfer none) (nullable) (optional): what it is
 * @out_required: (out) (optional): whether the prompt needs it
 *
 * Returns: %FALSE when there is no such argument
 */
gboolean
ai_mcp_item_get_argument(
	AiMcpItem    *self,
	guint         index,
	const gchar **out_name,
	const gchar **out_description,
	gboolean     *out_required
){
	AiMcpArgument *argument;

	g_return_val_if_fail(self != NULL, FALSE);

	if (index >= self->arguments->len)
		return FALSE;

	argument = (AiMcpArgument *)g_ptr_array_index(self->arguments, index);
	if (out_name != NULL)
		*out_name = argument->name;
	if (out_description != NULL)
		*out_description = argument->description;
	if (out_required != NULL)
		*out_required = argument->required;
	return TRUE;
}

/* ------------------------------------------------------------------
 * Names
 * ------------------------------------------------------------------ */

gchar *
ai_mcp_exposed_name(
	const gchar *server,
	const gchar *tool
){
	g_autofree gchar *joined = g_strdup_printf("%s__%s", server, tool);
	g_autofree gchar *digest = NULL;
	g_autoptr(GChecksum) sum = NULL;
	gsize    server_length = strlen(server);
	gboolean changed;
	gchar   *p;

	/*
	 * `a__b` + `c` and `a` + `b__c` join to the same text, and so do
	 * `a_` + `b` and `a` + `_b`.  The server's side of each pair always
	 * gets the hash, so a plain name has exactly one reading.
	 */
	changed = server_length == 0 || tool[0] == '\0' ||
	          strstr(server, "__") != NULL || server[server_length - 1] == '_';

	for (p = joined; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-')
		{
			*p = '_';
			changed = TRUE;
		}
	}

	/* Gemini wants a letter or an underscore first. */
	if (!g_ascii_isalpha(joined[0]) && joined[0] != '_')
	{
		joined[0] = '_';
		changed = TRUE;
	}

	if (!changed && strlen(joined) <= MCP_NAME_MAX)
		return g_strdup(joined);

	sum = g_checksum_new(G_CHECKSUM_SHA256);
	g_checksum_update(sum, (const guchar *)server, (gssize)server_length + 1);
	g_checksum_update(sum, (const guchar *)tool, -1);
	digest = g_strndup(g_checksum_get_string(sum), 8);

	return g_strdup_printf("%.*s_%s", MCP_NAME_MAX - 9, joined, digest);
}
