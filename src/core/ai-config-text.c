/*
 * ai-config-text.c - Just enough TOML and JSONC to find MCP servers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "core/ai-config-text-private.h"
#include "core/ai-error.h"

/* ------------------------------------------------------------------
 * TOML
 * ------------------------------------------------------------------ */

/*
 * One statement of the file: a table header or a key with its value.
 * @path is the full path, the enclosing table's names included.
 */
typedef void (*TomlStatement) (
	GPtrArray   *path,
	const gchar *value,   /* after the '=', or NULL for a header */
	const gchar *start,
	const gchar *end,
	gpointer     data
);

static const gchar *
skip_blanks(const gchar *p)
{
	while (*p == ' ' || *p == '\t')
		p++;
	return p;
}

static const gchar *
skip_line(const gchar *p)
{
	while (*p != '\0' && *p != '\n')
		p++;
	return p;
}

/* Blanks, line ends and comments: what may sit between statements, and
 * between the items of an array. */
static const gchar *
skip_space(const gchar *p)
{
	for (;;)
	{
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
			p++;
		if (*p != '#')
			return p;
		p = skip_line(p);
	}
}

/*
 * Past the string at @p, or NULL when it does not end.  All four kinds:
 * basic and literal, on one line or many.  Up to two quotes may sit right
 * before the closing three of a multi-line string.
 */
static const gchar *
skip_string(const gchar *p)
{
	gchar quote = *p;

	if (p[1] == quote && p[2] == quote)
	{
		for (p += 3; *p != '\0'; p++)
		{
			if (*p == '\\' && quote == '"' && p[1] != '\0')
			{
				p++;
				continue;
			}
			if (p[0] == quote && p[1] == quote && p[2] == quote)
			{
				p += 3;
				while (*p == quote)
					p++;
				return p;
			}
		}
		return NULL;
	}

	for (p++; *p != '\0' && *p != '\n'; p++)
	{
		if (*p == '\\' && quote == '"' && p[1] != '\0')
			p++;
		else if (*p == quote)
			return p + 1;
	}
	return NULL;
}

/*
 * Past the value at @p: to the end of its line, or, for one that opens a
 * bracket, to where that closes.  With @inline_item, a ',' or a closing
 * bracket of the caller's ends it too.
 */
static const gchar *
skip_value(const gchar *p, gboolean inline_item)
{
	guint depth = 0;

	while (*p != '\0')
	{
		if (*p == '"' || *p == '\'')
		{
			p = skip_string(p);
			if (p == NULL)
				return NULL;
			continue;
		}
		if (*p == '#')
		{
			p = skip_line(p);
			continue;
		}
		if (depth == 0 && *p == '\n')
			return p;
		if (depth == 0 && inline_item && (*p == ',' || *p == '}' || *p == ']'))
			return p;
		if (*p == '[' || *p == '{')
			depth++;
		else if (*p == ']' || *p == '}')
		{
			if (depth == 0)
				return NULL;
			depth--;
		}
		p++;
	}
	return depth == 0 ? p : NULL;
}

/*
 * The dotted key at @p, its names appended to @path.  A quoted name is
 * compiled the way JSON and TOML agree on; anything rarer is kept as it is
 * written.  NULL when there is no key here.
 */
static const gchar *
read_key(const gchar *p, GPtrArray *path)
{
	for (;;)
	{
		const gchar *start;

		p = skip_blanks(p);
		start = p;
		if (*p == '"' || *p == '\'')
		{
			g_autofree gchar *raw = NULL;

			if (p[1] == *p && p[2] == *p)
				return NULL;
			p = skip_string(p);
			if (p == NULL)
				return NULL;
			raw = g_strndup(start + 1, (gsize)(p - start) - 2);
			g_ptr_array_add(path, *start == '"' ? g_strcompress(raw)
			                                    : g_steal_pointer(&raw));
		}
		else
		{
			while (g_ascii_isalnum(*p) || *p == '_' || *p == '-')
				p++;
			if (p == start)
				return NULL;
			g_ptr_array_add(path, g_strndup(start, (gsize)(p - start)));
		}
		p = skip_blanks(p);
		if (*p != '.')
			return p;
		p++;
	}
}

static gboolean
toml_walk(
	const gchar    *text,
	TomlStatement   statement,
	gpointer        data,
	GError        **error
){
	g_autoptr(GPtrArray) table = g_ptr_array_new_with_free_func(g_free);
	const gchar *p = text;

	/* A byte order mark is not part of the first key. */
	if (g_str_has_prefix(p, "\xef\xbb\xbf"))
		p += 3;

	for (p = skip_space(p); *p != '\0'; p = skip_space(p))
	{
		const gchar *start = p;

		if (*p == '[')
		{
			gboolean array = p[1] == '[';

			g_ptr_array_set_size(table, 0);
			p = read_key(p + (array ? 2 : 1), table);
			if (p == NULL || *p != ']' || (array && p[1] != ']'))
				goto invalid;
			p = skip_line(p);
			statement(table, NULL, start, p, data);
		}
		else
		{
			g_autoptr(GPtrArray) path = g_ptr_array_new_with_free_func(g_free);
			const gchar *value;
			guint i;

			for (i = 0; i < table->len; i++)
				g_ptr_array_add(path, g_strdup(g_ptr_array_index(table, i)));
			p = read_key(p, path);
			if (p == NULL || *p != '=')
				goto invalid;
			value = skip_blanks(p + 1);
			p = skip_value(value, FALSE);
			if (p == NULL)
				goto invalid;
			statement(path, value, start, p, data);
		}
	}
	return TRUE;

invalid:
	g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
	                    "the configuration is not TOML that can be followed");
	return FALSE;
}

typedef struct
{
	const gchar * const *roots;
	GString             *out;
	const gchar         *from;    /* not yet copied to @out */
} DropData;

static void
drop_statement(GPtrArray *path, const gchar *value, const gchar *start,
               const gchar *end, gpointer user_data)
{
	DropData *data = user_data;

	(void)value;
	if (!g_strv_contains(data->roots, g_ptr_array_index(path, 0)))
		return;
	g_string_append_len(data->out, data->from, start - data->from);
	data->from = end;
}

gchar *
ai_config_toml_drop(
	const gchar          *text,
	const gchar * const  *roots,
	GError              **error
){
	g_autoptr(GString) out = g_string_new(NULL);
	DropData data;

	data.roots = roots;
	data.out = out;
	data.from = text;
	if (!toml_walk(text, drop_statement, &data, error))
		return NULL;
	g_string_append(out, data.from);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

typedef struct
{
	const gchar *root;
	GPtrArray   *names;
	gboolean     bad;
} NamesData;

static void
names_add(GPtrArray *names, const gchar *name)
{
	if (!g_ptr_array_find_with_equal_func(names, name, g_str_equal, NULL))
		g_ptr_array_add(names, g_strdup(name));
}

static void
names_statement(GPtrArray *path, const gchar *value, const gchar *start,
                const gchar *end, gpointer user_data)
{
	NamesData *data = user_data;
	const gchar *p;

	(void)start;
	(void)end;
	if (!g_str_equal(g_ptr_array_index(path, 0), data->root))
		return;
	if (path->len > 1)
	{
		names_add(data->names, g_ptr_array_index(path, 1));
		return;
	}
	if (value == NULL)
		return;

	/* root = { NAME = ..., NAME.x = ... } */
	if (*value != '{')
	{
		data->bad = TRUE;
		return;
	}
	for (p = skip_space(value + 1); *p != '}'; p = skip_space(p))
	{
		g_autoptr(GPtrArray) key = g_ptr_array_new_with_free_func(g_free);

		p = read_key(p, key);
		if (p == NULL || *p != '=' || (p = skip_value(p + 1, TRUE)) == NULL)
		{
			data->bad = TRUE;
			return;
		}
		names_add(data->names, g_ptr_array_index(key, 0));
		p = skip_space(p);
		if (*p == ',')
			p++;
	}
}

GPtrArray *
ai_config_toml_names(
	const gchar  *text,
	const gchar  *root,
	GError      **error
){
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	NamesData data;

	data.root = root;
	data.names = names;
	data.bad = FALSE;
	if (!toml_walk(text, names_statement, &data, error))
		return NULL;
	if (data.bad)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' in the configuration is not a table", root);
		return NULL;
	}
	return g_steal_pointer(&names);
}

/* ------------------------------------------------------------------
 * JSONC
 * ------------------------------------------------------------------ */

gchar *
ai_config_jsonc_to_json(const gchar *text)
{
	GString *out = g_string_new(NULL);
	gssize comma = -1;    /* where in @out a comma waits for its next item */
	const gchar *p = text;

	if (g_str_has_prefix(p, "\xef\xbb\xbf"))
		p += 3;

	while (*p != '\0')
	{
		if (p[0] == '/' && p[1] == '/')
		{
			p = skip_line(p);
			continue;
		}
		if (p[0] == '/' && p[1] == '*')
		{
			const gchar *close = strstr(p + 2, "*/");

			p = close != NULL ? close + 2 : p + strlen(p);
			g_string_append_c(out, ' ');
			continue;
		}
		if (*p == '"')
		{
			const gchar *start = p;

			for (p++; *p != '\0' && *p != '"'; p++)
			{
				if (*p == '\\' && p[1] != '\0')
					p++;
			}
			if (*p == '"')
				p++;
			g_string_append_len(out, start, p - start);
			comma = -1;
			continue;
		}
		if (*p == ',')
			comma = (gssize)out->len;
		else if (*p == '}' || *p == ']')
		{
			/* The comma before a closing bracket separates nothing. */
			if (comma >= 0)
				out->str[comma] = ' ';
			comma = -1;
		}
		else if (!g_ascii_isspace(*p))
			comma = -1;
		g_string_append_c(out, *p++);
	}
	return g_string_free(out, FALSE);
}
