/*
 * ai-mcp-servers.c - Which servers are configured, and allowed
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-json-util.h"
#include "core/ai-visible-text-private.h"
#include "mcp/ai-mcp-servers-private.h"

#define DECISIONS_MAX_BYTES (4 * 1024 * 1024)

AiMcpSource *
ai_mcp_source_new(
	const gchar *path,
	gboolean     trusted,
	gboolean     project_entry
){
	AiMcpSource *source = g_new0(AiMcpSource, 1);

	source->path = g_strdup(path);
	source->trusted = trusted;
	source->project_entry = project_entry;
	return source;
}

void
ai_mcp_source_free(gpointer data)
{
	AiMcpSource *source = (AiMcpSource *)data;

	g_free(source->path);
	g_free(source);
}

void
ai_mcp_definition_free(gpointer data)
{
	AiMcpDefinition *definition = (AiMcpDefinition *)data;

	g_free(definition->name);
	g_free(definition->source);
	g_free(definition->definition);
	g_free(definition->summary);
	g_free(definition->fingerprint);
	g_free(definition->problem);
	g_free(definition->expanded);
	g_strfreev(definition->argv);
	g_strfreev(definition->env);
	g_free(definition->url);
	g_strfreev(definition->headers);
	g_clear_pointer(&definition->link, ai_mcp_link_unref);
	g_free(definition);
}

/* ------------------------------------------------------------------
 * The fingerprint
 * ------------------------------------------------------------------ */

static gint
compare_names(
	gconstpointer a,
	gconstpointer b
){
	return strcmp((const gchar *)a, (const gchar *)b);
}

/* @node as text that depends on what it says and not on key order or
 * white space, so moving a line does not ask the question again. */
static void
canonical(
	JsonNode *node,
	GString  *out
){
	if (JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject      *object = json_node_get_object(node);
		g_autoptr(GList) names = g_list_sort(json_object_get_members(object), compare_names);
		GList           *l;

		g_string_append_c(out, '{');
		for (l = names; l != NULL; l = l->next)
		{
			g_autoptr(JsonNode) key = json_node_new(JSON_NODE_VALUE);
			g_autofree gchar   *text = NULL;

			json_node_set_string(key, (const gchar *)l->data);
			text = json_to_string(key, FALSE);
			g_string_append_printf(out, "%s:", text);
			canonical(json_object_get_member(object, (const gchar *)l->data), out);
			g_string_append_c(out, ',');
		}
		g_string_append_c(out, '}');
	}
	else if (JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *array = json_node_get_array(node);
		guint      i;

		g_string_append_c(out, '[');
		for (i = 0; i < json_array_get_length(array); i++)
		{
			canonical(json_array_get_element(array, i), out);
			g_string_append_c(out, ',');
		}
		g_string_append_c(out, ']');
	}
	else
	{
		g_autofree gchar *text = json_to_string(node, FALSE);

		g_string_append(out, text);
	}
}

static gchar *
fingerprint(
	const gchar *name,
	JsonNode    *node
){
	g_autoptr(GString)   text = g_string_new(NULL);
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);

	canonical(node, text);
	g_checksum_update(sum, (const guchar *)name, (gssize)strlen(name) + 1);
	g_checksum_update(sum, (const guchar *)text->str, (gssize)text->len);
	return g_strdup(g_checksum_get_string(sum));
}

/* ------------------------------------------------------------------
 * One definition
 * ------------------------------------------------------------------ */

/* The command line or URL, every control character made visible: it is
 * shown in a question about whether to run it. */
static gchar *
summarise(JsonObject *object)
{
	g_autoptr(GString) out = g_string_new(NULL);
	/* `make` with an LD_PRELOAD is not `make`; a header is what is sent. */
	JsonObject        *also = ai_json_get_object(object,
		ai_json_get_string(object, "command", NULL) != NULL ? "env" : "headers");
	g_autoptr(GList)   names = also != NULL ? json_object_get_members(also) : NULL;
	GList             *l;
	const gchar       *command = ai_json_get_string(object, "command", NULL);
	JsonArray         *args = ai_json_get_array(object, "args");
	guint              i;

	g_string_append(out, command != NULL ? command : ai_json_get_string(object, "url", "(nothing to run)"));
	for (i = 0; command != NULL && args != NULL && i < json_array_get_length(args); i++)
	{
		const gchar      *arg = ai_json_array_get_string(args, i, "");
		gsize             plain = strspn(arg, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-./:=@%+,");
		g_autofree gchar *quoted = g_shell_quote(arg);

		g_string_append_printf(out, " %s", *arg != '\0' && arg[plain] == '\0' ? arg : quoted);
	}
	for (l = names; l != NULL; l = l->next)
		g_string_append_printf(out, "%s%s%s", l == names ? " (with " : ", ", (const gchar *)l->data,
		                       l->next == NULL ? " set)" : "");
	return g_strescape(out->str, "\"\\");
}

static gboolean
read_command(
	AiMcpDefinition      *definition,
	JsonObject           *object,
	const gchar          *command,
	const gchar * const  *env
){
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	JsonArray           *args = ai_json_get_array(object, "args");
	JsonObject          *extra = ai_json_get_object(object, "env");
	g_autoptr(GList)     names = extra != NULL ? json_object_get_members(extra) : NULL;
	gchar              **child = g_strdupv((gchar **)env);
	GList               *l;
	guint                i;

	g_ptr_array_add(argv, g_strdup(command));
	for (i = 0; args != NULL && i < json_array_get_length(args); i++)
	{
		const gchar *arg = ai_json_array_get_string(args, i, NULL);

		if (arg == NULL)
		{
			g_strfreev(child);
			definition->problem = g_strdup("args must be a list of strings");
			return FALSE;
		}
		g_ptr_array_add(argv, g_strdup(arg));
	}
	g_ptr_array_add(argv, NULL);

	for (l = names; l != NULL; l = l->next)
	{
		const gchar *name = (const gchar *)l->data;
		const gchar *value = ai_json_get_string(extra, name, NULL);

		if (value == NULL || *name == '\0' || strchr(name, '=') != NULL)
		{
			g_strfreev(child);
			definition->problem = g_strdup("env must map names to strings");
			return FALSE;
		}
		child = g_environ_setenv(child, name, value, TRUE);
	}

	definition->argv = (gchar **)g_ptr_array_free((GPtrArray *)g_steal_pointer(&argv), FALSE);
	definition->env = child;
	return TRUE;
}

static gboolean
read_url(
	AiMcpDefinition *definition,
	JsonObject      *object,
	const gchar     *url
){
	g_autoptr(GPtrArray) headers = g_ptr_array_new_with_free_func(g_free);
	JsonObject          *map = ai_json_get_object(object, "headers");
	g_autoptr(GList)     names = map != NULL ? json_object_get_members(map) : NULL;
	GList               *l;

	for (l = names; l != NULL; l = l->next)
	{
		const gchar *name = (const gchar *)l->data;
		const gchar *value = ai_json_get_string(map, name, NULL);

		/* A line break in a value would be a second header. */
		if (value == NULL || *name == '\0' || strpbrk(name, " \t\r\n:") != NULL || strpbrk(value, "\r\n") != NULL)
		{
			definition->problem = g_strdup("headers must map header names to one-line strings");
			return FALSE;
		}
		g_ptr_array_add(headers, g_strdup(name));
		g_ptr_array_add(headers, g_strdup(value));
	}
	g_ptr_array_add(headers, NULL);

	definition->url = g_strdup(url);
	definition->headers = (gchar **)g_ptr_array_free((GPtrArray *)g_steal_pointer(&headers), FALSE);
	definition->legacy_sse = g_ascii_strcasecmp(ai_json_get_string(object, "type", ""), "sse") == 0;
	return TRUE;
}

static AiMcpDefinition *
read_definition(
	AiMcpSource          *source,
	const gchar          *name,
	JsonNode             *node,
	const gchar * const  *env
){
	AiMcpDefinition       *definition = g_new0(AiMcpDefinition, 1);
	g_autofree gchar      *written = json_to_string(node, TRUE);
	g_autoptr(JsonObject)  expanded = NULL;
	g_autoptr(JsonNode)    expanded_node = NULL;
	g_autoptr(GError)      error = NULL;
	const gchar           *command;
	const gchar           *url;
	const gchar           *type;

	definition->name = g_strdup(name);
	definition->source = g_strdup(source->path);
	definition->trusted = source->trusted;
	/* Shown in the question whether to run it, so nothing hides in it. */
	definition->definition = ai_visible_text(written, AI_VISIBLE_PROSE, NULL);
	definition->fingerprint = fingerprint(name, node);

	if (!JSON_NODE_HOLDS_OBJECT(node) || *name == '\0' || strlen(name) > 128)
	{
		definition->summary = g_strdup("(not a server definition)");
		definition->problem = g_strdup("it is not a server definition");
		return definition;
	}

	definition->summary = summarise(json_node_get_object(node));
	definition->disabled = ai_json_get_boolean(json_node_get_object(node), "disabled", FALSE);

	expanded = ai_mcp_config_expand_server(json_node_get_object(node), env, &error);
	if (expanded == NULL)
	{
		definition->problem = g_strdup(error->message);
		return definition;
	}

	command = ai_json_get_string(expanded, "command", NULL);
	url = ai_json_get_string(expanded, "url", NULL);
	type = ai_json_get_string(expanded, "type", NULL);
	if (type != NULL && g_ascii_strcasecmp(type, "stdio") != 0 && g_ascii_strcasecmp(type, "http") != 0 &&
	    g_ascii_strcasecmp(type, "streamable-http") != 0 && g_ascii_strcasecmp(type, "sse") != 0)
	{
		definition->problem = g_strdup("its type is not stdio, http or sse");
		return definition;
	}
	if (command != NULL && *command != '\0')
	{
		if (!read_command(definition, expanded, command, env))
			return definition;
	}
	else if (url != NULL && *url != '\0')
	{
		if (!read_url(definition, expanded, url))
			return definition;
	}
	else
	{
		definition->problem = g_strdup("it has neither a command nor a url");
		return definition;
	}

	json_object_remove_member(expanded, "disabled");
	expanded_node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(expanded_node, expanded);
	definition->expanded = json_to_string(expanded_node, FALSE);
	return definition;
}

GPtrArray *
ai_mcp_definitions_read(
	GPtrArray            *sources,
	const gchar          *project_dir,
	const gchar * const  *env
){
	GPtrArray *found = g_ptr_array_new_with_free_func(ai_mcp_definition_free);
	guint      i;

	for (i = 0; i < sources->len; i++)
	{
		AiMcpSource           *source = (AiMcpSource *)g_ptr_array_index(sources, i);
		const gchar           *paths[] = { source->path, NULL };
		g_autoptr(JsonObject)  servers = NULL;
		g_autoptr(GList)       names = NULL;
		g_autoptr(GError)      error = NULL;
		GList                 *l;

		if (source->project_entry)
			servers = ai_mcp_config_load_project_servers(source->path, project_dir, &error);
		else
			servers = ai_mcp_config_load_servers(paths, &error);

		if (servers == NULL)
		{
			AiMcpDefinition *broken;

			/* The plain read of the same file has said so already. */
			if (source->project_entry)
				continue;
			broken = g_new0(AiMcpDefinition, 1);
			broken->name = g_path_get_basename(source->path);
			broken->source = g_strdup(source->path);
			broken->trusted = source->trusted;
			broken->definition = g_strdup("");
			broken->summary = g_strdup("(unreadable configuration)");
			broken->fingerprint = g_strdup("");
			broken->problem = g_strdup(error->message);
			g_ptr_array_add(found, broken);
			continue;
		}

		names = json_object_get_members(servers);
		for (l = names; l != NULL; l = l->next)
			g_ptr_array_add(found, read_definition(source, (const gchar *)l->data,
				json_object_get_member(servers, (const gchar *)l->data), env));
	}
	return found;
}

/* ------------------------------------------------------------------
 * Decisions
 * ------------------------------------------------------------------ */

AiMcpDecisions *
ai_mcp_decisions_new(void)
{
	AiMcpDecisions *decisions = g_new0(AiMcpDecisions, 1);

	decisions->approved = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	decisions->denied = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	decisions->enabled = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	return decisions;
}

void
ai_mcp_decisions_free(AiMcpDecisions *decisions)
{
	if (decisions == NULL)
		return;
	g_hash_table_unref(decisions->approved);
	g_hash_table_unref(decisions->denied);
	g_hash_table_unref(decisions->enabled);
	g_free(decisions);
}

/* Not in the project: a project that could write its own approval would
 * not need one. */
gchar *
ai_mcp_decisions_dup_path(void)
{
	return g_build_filename(g_get_user_state_dir(), "ai-glib", "mcp", "decisions.json", NULL);
}

/* The root object, or a new one. Anything unreadable counts as no
 * decision, which asks again rather than runs. */
static JsonObject *
decisions_root(const gchar *path)
{
	g_autofree gchar      *text = NULL;
	g_autoptr(JsonParser)  parser = json_parser_new();
	gsize                  length = 0;
	JsonObject            *root;

	if (!g_file_get_contents(path, &text, &length, NULL) || length > DECISIONS_MAX_BYTES ||
	    !json_parser_load_from_data(parser, text, (gssize)length, NULL) ||
	    (root = ai_json_root_object(parser)) == NULL)
		return json_object_new();
	return json_object_ref(root);
}

static void
read_section(
	JsonObject  *entry,
	const gchar *name,
	GHashTable  *into
){
	JsonObject      *section = ai_json_get_object(entry, name);
	g_autoptr(GList) names = section != NULL ? json_object_get_members(section) : NULL;
	GList           *l;

	for (l = names; l != NULL; l = l->next)
	{
		const gchar *value = ai_json_get_string(section, (const gchar *)l->data, NULL);

		if (value != NULL)
			g_hash_table_replace(into, g_strdup((const gchar *)l->data), g_strdup(value));
	}
}

AiMcpDecisions *
ai_mcp_decisions_read(
	const gchar *path,
	const gchar *project
){
	AiMcpDecisions        *decisions = ai_mcp_decisions_new();
	g_autoptr(JsonObject)  root = decisions_root(path);
	JsonObject            *entry = ai_json_get_object(ai_json_get_object(root, "projects"), project);

	read_section(entry, "approved", decisions->approved);
	read_section(entry, "denied", decisions->denied);
	read_section(entry, "enabled", decisions->enabled);
	return decisions;
}

static JsonObject *
ensure_object(
	JsonObject  *parent,
	const gchar *name
){
	JsonObject *child = ai_json_get_object(parent, name);

	if (child == NULL)
	{
		child = json_object_new();
		json_object_set_object_member(parent, name, child);
	}
	return child;
}

gboolean
ai_mcp_decisions_write(
	const gchar  *path,
	const gchar  *project,
	const gchar  *section,
	const gchar  *name,
	const gchar  *value,
	GError      **error
){
	g_autofree gchar      *directory = g_path_get_dirname(path);
	g_autofree gchar      *lock = g_strconcat(path, ".lock", NULL);
	g_autofree gchar      *text = NULL;
	g_autoptr(JsonObject)  root = NULL;
	g_autoptr(JsonNode)    node = NULL;
	JsonObject            *target;
	gboolean               written;
	gint                   fd;

	if (g_mkdir_with_parents(directory, 0700) != 0 ||
	    (fd = g_open(lock, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
	{
		gint saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved), "%s: %s", path, g_strerror(saved));
		return FALSE;
	}

	/* Another frontend may be deciding about another project. */
	while (flock(fd, LOCK_EX) != 0 && errno == EINTR)
		;
	root = decisions_root(path);
	json_object_set_int_member(root, "version", 1);
	target = ensure_object(ensure_object(ensure_object(root, "projects"), project), section);
	if (value != NULL)
		json_object_set_string_member(target, name, value);
	else if (json_object_has_member(target, name))
		json_object_remove_member(target, name);

	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, root);
	text = json_to_string(node, TRUE);
	written = g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
	close(fd);
	return written;
}
