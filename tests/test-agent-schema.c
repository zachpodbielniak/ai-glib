/*
 * test-agent-schema.c - The JSON Schema subset typed results use
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <ai-glib.h>
#include <string.h>

typedef struct
{
	const gchar *name;
	const gchar *schema;
	const gchar *value;
	const gchar *problem;      /* NULL: fits */
} Case;

static const Case cases[] = {
	{ "type", "{\"type\":\"string\"}", "\"a\"", NULL },
	{ "type-wrong", "{\"type\":\"string\"}", "1", "expected string, got integer" },
	{ "type-list", "{\"type\":[\"string\",\"null\"]}", "null", NULL },
	{ "type-list-wrong", "{\"type\":[\"string\",\"null\"]}", "true", "got boolean" },
	{ "integer-is-number", "{\"type\":\"number\"}", "3", NULL },
	{ "whole-double-is-integer", "{\"type\":\"integer\"}", "3.0", NULL },
	{ "fraction-is-not", "{\"type\":\"integer\"}", "3.5", "expected integer" },
	{ "required", "{\"type\":\"object\",\"required\":[\"a\"]}", "{}", "\"a\" is missing" },
	{ "nested-path",
	  "{\"properties\":{\"a\":{\"items\":{\"type\":\"integer\"}}}}",
	  "{\"a\":[1,\"x\"]}", "/a/1: expected integer" },
	{ "additional-allowed", "{\"properties\":{}}", "{\"b\":1}", NULL },
	{ "additional-refused", "{\"additionalProperties\":false}", "{\"b\":1}", "\"b\" is not allowed" },
	{ "additional-schema", "{\"additionalProperties\":{\"type\":\"string\"}}",
	  "{\"b\":1}", "/b: expected string" },
	{ "enum", "{\"enum\":[\"a\",2]}", "2.0", NULL },
	{ "enum-wrong", "{\"enum\":[\"a\",2]}", "\"b\"", "must be one of" },
	{ "const", "{\"const\":{\"a\":1}}", "{\"a\":1}", NULL },
	{ "const-wrong", "{\"const\":1}", "2", "must be 1" },
	{ "minimum", "{\"minimum\":1,\"maximum\":3}", "1", NULL },
	{ "minimum-wrong", "{\"minimum\":1}", "0.5", "below the minimum" },
	{ "maximum-wrong", "{\"maximum\":3}", "4", "above the maximum" },
	{ "exclusive", "{\"exclusiveMinimum\":1}", "1", "more than 1" },
	{ "exclusive-max", "{\"exclusiveMaximum\":1}", "1", "less than 1" },
	{ "length-in-characters", "{\"maxLength\":3}", "\"\303\245\303\245\303\245\"", NULL },
	{ "length-wrong", "{\"minLength\":2}", "\"a\"", "the length is 1" },
	{ "items-count", "{\"minItems\":1}", "[]", "the number of items is 0" },
	{ "max-properties", "{\"maxProperties\":1}", "{\"a\":1,\"b\":2}", "the number of members" },
	{ "annotations", "{\"title\":\"t\",\"format\":\"email\",\"default\":1}", "\"x\"", NULL },
	{ "fence", "{\"type\":\"object\"}", "```json\n{\"a\":1}\n```", NULL },
	{ "prose", "{\"type\":\"object\"}", "Here it is: {\"a\":1}", "not JSON" },
	{ "empty", "{}", "", "empty" },
	{ "null-document", "{\"type\":\"object\"}", "null", "got null" }
};

static void
test_case(gconstpointer data)
{
	const Case              *one = data;
	g_autoptr(GError)        error = NULL;
	g_autoptr(AiJsonSchema)  schema = ai_json_schema_new(one->schema, &error);
	g_autofree gchar        *out = NULL;

	g_assert_no_error(error);
	out = ai_json_schema_read(schema, one->value, &error);

	if (one->problem == NULL)
	{
		g_assert_no_error(error);
		g_assert_nonnull(out);
		return;
	}

	g_assert_null(out);
	g_assert_nonnull(error);
	if (strstr(error->message, one->problem) == NULL)
		g_error("expected \"%s\" in \"%s\"", one->problem, error->message);
}

/* What could not be enforced is refused when it is read: an answer that
 * was accepted must have been checked. */
static void
test_schema_refused(void)
{
	static const gchar * const bad[][2] = {
		{ "{\"pattern\":\"a\"}", "\"pattern\" is not supported" },
		{ "{\"properties\":{\"a\":{\"$ref\":\"#\"}}}", "/a: the keyword \"$ref\"" },
		{ "{\"type\":\"text\"}", "no JSON type" },
		{ "{\"type\":[]}", "type name or a list" },
		{ "{\"required\":[1]}", "list of names" },
		{ "{\"minimum\":\"1\"}", "must be a number" },
		{ "{\"items\":[{}]}", "must be an object" },
		{ "{\"enum\":[]}", "something in it" },
		{ "[]", "must be an object" },
		{ "{", "not JSON" },
		{ "null", "not JSON" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_null(ai_json_schema_new(bad[i][0], &error));
		g_assert_nonnull(error);
		if (strstr(error->message, bad[i][1]) == NULL &&
		    strstr(error->message, "must be an object") == NULL)
			g_error("%s: %s", bad[i][0], error->message);
	}
}

/* Both sides are somebody else's text. */
static void
test_bounds(void)
{
	g_autoptr(AiJsonSchema)  any = ai_json_schema_new("{}", NULL);
	g_autoptr(GString)       deep = g_string_new(NULL);
	g_autoptr(GString)       many = g_string_new("[");
	g_autoptr(AiJsonSchema)  strings = NULL;
	g_autoptr(GError)        error = NULL;
	guint                    lines = 0;
	const gchar             *p;
	guint                    i;

	/* Would be a hundred thousand frames of json-glib's parser. */
	for (i = 0; i < 100000; i++) g_string_append_c(deep, '[');
	g_assert_null(ai_json_schema_read(any, deep->str, &error));
	g_assert_nonnull(strstr(error->message, "nests deeper"));
	g_clear_error(&error);
	g_assert_null(ai_json_schema_new(deep->str, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	g_string_set_size(deep, 2 * 1024 * 1024);
	memset(deep->str, '1', deep->len);
	g_assert_null(ai_json_schema_read(any, deep->str, &error));
	g_assert_nonnull(strstr(error->message, "larger than"));
	g_clear_error(&error);

	/* A bracket in a string is not nesting. */
	g_string_assign(deep, "\"");
	for (i = 0; i < 100; i++) g_string_append(deep, "[\\\"");
	g_string_append_c(deep, '"');
	{
		g_autofree gchar *out = ai_json_schema_read(any, deep->str, &error);

		g_assert_no_error(error);
		g_assert_nonnull(out);
	}

	/* A thousand mistakes are not a thousand lines. */
	strings = ai_json_schema_new("{\"items\":{\"type\":\"string\"}}", NULL);
	for (i = 0; i < 1000; i++) g_string_append(many, i == 0 ? "1" : ",1");
	g_string_append_c(many, ']');
	g_assert_null(ai_json_schema_read(strings, many->str, &error));
	for (p = error->message; *p != '\0'; p++) lines += *p == '\n';
	g_assert_cmpuint(lines, <=, 12);
	g_assert_nonnull(strstr(error->message, "and more"));
}

int
main(int argc, char *argv[])
{
	guint i;

	g_test_init(&argc, &argv, NULL);

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *path = g_strconcat("/ai-glib/agent-schema/value/",
		                                     cases[i].name, NULL);

		g_test_add_data_func(path, &cases[i], test_case);
	}

	g_test_add_func("/ai-glib/agent-schema/refused", test_schema_refused);
	g_test_add_func("/ai-glib/agent-schema/bounds", test_bounds);

	return g_test_run();
}
