/*
 * ai-json-schema.c - A small, bounded subset of JSON Schema
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Enough of JSON Schema to say what an agent's answer must look like, and
 * no more: type, properties, required, additionalProperties, items, enum,
 * const, and the minimum/maximum family.  A keyword outside that list is
 * refused when the schema is read rather than skipped when a value is
 * checked: a caller who wrote `pattern` and saw an answer accepted would
 * believe it had been matched.
 *
 * Both sides are untrusted.  The schema comes from a model (the
 * `output_schema` of agent_spawn) or a file, and the value always comes
 * from a model, so each has a size, a depth and a node count it cannot
 * pass, and the depth is measured before json-glib's recursive parser
 * sees the text.
 */

#include "agent/ai-json-schema.h"

#include "core/ai-error.h"
#include "core/ai-json-util.h"

#include <math.h>
#include <string.h>

#define SCHEMA_TEXT_MAX   (64 * 1024)
#define SCHEMA_DEPTH_MAX  (16)
#define SCHEMA_NODES_MAX  (2000)
#define VALUE_TEXT_MAX    (1024 * 1024)
#define VALUE_DEPTH_MAX   (32)
/* A model needs the first few problems to fix an answer, not all of them. */
#define PROBLEMS_MAX      (10)

struct _AiJsonSchema
{
	gatomicrefcount  refs;
	JsonNode        *root;
	gchar           *text;      /* compact */
};

/**
 * AiJsonSchema:
 *
 * A JSON Schema an answer is checked against; a keyword it does not
 * enforce is refused.
 */
G_DEFINE_BOXED_TYPE(AiJsonSchema, ai_json_schema, ai_json_schema_ref,
                    ai_json_schema_unref)

static const gchar * const type_names[] = {
	"object", "array", "string", "number", "integer", "boolean", "null", NULL
};

/* Keywords that describe and do not constrain. */
static const gchar * const annotations[] = {
	"title", "description", "default", "examples", "$schema", "$id",
	"$comment", "format", "deprecated", NULL
};

/* Keywords whose value is a number. */
static const gchar * const numeric_keywords[] = {
	"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum",
	"minLength", "maxLength", "minItems", "maxItems",
	"minProperties", "maxProperties", NULL
};

/* ================================================================
 * Reading text
 * ================================================================ */

/*
 * How deeply @text nests, without parsing it.  json-glib's parser calls
 * itself once per level, so a megabyte of '[' has to be turned away
 * before it gets there.
 */
static gboolean
text_within_depth(const gchar *text, guint limit)
{
	gboolean     quoted = FALSE;
	guint        depth = 0;
	const gchar *p;

	for (p = text; *p != '\0'; p++)
	{
		if (quoted)
		{
			if (*p == '\\' && p[1] != '\0') p++;
			else if (*p == '"') quoted = FALSE;
			continue;
		}

		if (*p == '"') quoted = TRUE;
		else if (*p == '[' || *p == '{')
		{
			if (++depth > limit) return FALSE;
		}
		else if ((*p == ']' || *p == '}') && depth > 0) depth--;
	}

	return TRUE;
}

static JsonNode *
parse_bounded(
	const gchar  *text,
	gsize         max_bytes,
	guint         max_depth,
	const gchar  *what,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError)     local = NULL;
	JsonNode             *root;

	if (text == NULL || text[0] == '\0')
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is empty", what);
		return NULL;
	}

	if (strlen(text) > max_bytes)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is larger than %" G_GSIZE_FORMAT " bytes", what,
		            max_bytes);
		return NULL;
	}

	if (!text_within_depth(text, max_depth))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s nests deeper than %u levels", what, max_depth);
		return NULL;
	}

	parser = json_parser_new();

	if (!json_parser_load_from_data(parser, text, -1, &local))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is not JSON: %s", what, local->message);
		return NULL;
	}

	root = json_parser_get_root(parser);

	if (root == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is not JSON", what);
		return NULL;
	}

	return json_node_copy(root);
}

/* ================================================================
 * Checking a schema
 * ================================================================ */

static gboolean
node_is_number(JsonNode *node)
{
	GType type;

	if (!JSON_NODE_HOLDS_VALUE(node)) return FALSE;
	type = json_node_get_value_type(node);
	return type == G_TYPE_INT64 || type == G_TYPE_INT || type == G_TYPE_DOUBLE;
}

static gboolean
node_is_string(JsonNode *node)
{
	return JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_STRING;
}

static gdouble
node_number(JsonNode *node)
{
	return json_node_get_value_type(node) == G_TYPE_DOUBLE
		? json_node_get_double(node) : (gdouble)json_node_get_int(node);
}

static gboolean
schema_error(GError **error, const gchar *path, const gchar *problem)
{
	g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
	            "output schema at %s: %s", path[0] != '\0' ? path : "/",
	            problem);
	return FALSE;
}

static gboolean
check_type_keyword(JsonNode *node, const gchar *path, GError **error)
{
	JsonArray *array;
	guint      i;

	if (node_is_string(node))
	{
		if (g_strv_contains(type_names, json_node_get_string(node))) return TRUE;
		return schema_error(error, path, "\"type\" names no JSON type");
	}

	if (!JSON_NODE_HOLDS_ARRAY(node) ||
	    json_array_get_length(json_node_get_array(node)) == 0)
		return schema_error(error, path,
		                    "\"type\" must be a type name or a list of them");

	array = json_node_get_array(node);

	for (i = 0; i < json_array_get_length(array); i++)
	{
		JsonNode *item = json_array_get_element(array, i);

		if (!node_is_string(item) ||
		    !g_strv_contains(type_names, json_node_get_string(item)))
			return schema_error(error, path, "\"type\" names no JSON type");
	}

	return TRUE;
}

/* Every keyword known and of the right shape, all the way down. */
static gboolean
check_schema(
	JsonNode     *schema,
	const gchar  *path,
	guint         depth,
	guint        *budget,
	GError      **error
){
	JsonObject     *object;
	JsonObjectIter  iter;
	const gchar    *key;
	JsonNode       *value;

	if (depth > SCHEMA_DEPTH_MAX || *budget == 0)
		return schema_error(error, path, "the schema is too large");

	(*budget)--;

	if (!JSON_NODE_HOLDS_OBJECT(schema))
		return schema_error(error, path, "a schema must be an object");

	object = json_node_get_object(schema);
	json_object_iter_init(&iter, object);

	while (json_object_iter_next(&iter, &key, &value))
	{
		if (g_strv_contains(annotations, key)) continue;

		if (g_str_equal(key, "type"))
		{
			if (!check_type_keyword(value, path, error)) return FALSE;
		}
		else if (g_strv_contains(numeric_keywords, key))
		{
			if (!node_is_number(value))
			{
				g_autofree gchar *why =
					g_strdup_printf("\"%s\" must be a number", key);

				return schema_error(error, path, why);
			}
		}
		else if (g_str_equal(key, "const"))
		{
			continue;
		}
		else if (g_str_equal(key, "enum"))
		{
			if (!JSON_NODE_HOLDS_ARRAY(value) ||
			    json_array_get_length(json_node_get_array(value)) == 0)
				return schema_error(error, path,
				                    "\"enum\" must be a list with something in it");
		}
		else if (g_str_equal(key, "required"))
		{
			JsonArray *array;
			guint      i;

			if (!JSON_NODE_HOLDS_ARRAY(value))
				return schema_error(error, path,
				                    "\"required\" must be a list of names");

			array = json_node_get_array(value);

			for (i = 0; i < json_array_get_length(array); i++)
				if (!node_is_string(json_array_get_element(array, i)))
					return schema_error(error, path,
					                    "\"required\" must be a list of names");
		}
		else if (g_str_equal(key, "properties"))
		{
			JsonObjectIter  members;
			const gchar    *name;
			JsonNode       *member;

			if (!JSON_NODE_HOLDS_OBJECT(value))
				return schema_error(error, path,
				                    "\"properties\" must be an object");

			json_object_iter_init(&members, json_node_get_object(value));

			while (json_object_iter_next(&members, &name, &member))
			{
				g_autofree gchar *below = g_strconcat(path, "/", name, NULL);

				if (!check_schema(member, below, depth + 1, budget, error))
					return FALSE;
			}
		}
		else if (g_str_equal(key, "items"))
		{
			g_autofree gchar *below = g_strconcat(path, "/items", NULL);

			if (!check_schema(value, below, depth + 1, budget, error))
				return FALSE;
		}
		else if (g_str_equal(key, "additionalProperties"))
		{
			g_autofree gchar *below = NULL;

			if (JSON_NODE_HOLDS_VALUE(value) &&
			    json_node_get_value_type(value) == G_TYPE_BOOLEAN)
				continue;

			below = g_strconcat(path, "/*", NULL);

			if (!check_schema(value, below, depth + 1, budget, error))
				return FALSE;
		}
		else
		{
			g_autofree gchar *why = g_strdup_printf(
				"the keyword \"%s\" is not supported", key);

			return schema_error(error, path, why);
		}
	}

	return TRUE;
}

/* ================================================================
 * Checking a value
 * ================================================================ */

typedef struct
{
	GString *text;
	guint    count;
} Problems;

static void
add_problem(Problems *problems, const gchar *path, const gchar *format, ...)
	G_GNUC_PRINTF(3, 4);

static void
add_problem(Problems *problems, const gchar *path, const gchar *format, ...)
{
	g_autofree gchar *what = NULL;
	va_list           args;

	problems->count++;

	if (problems->count == PROBLEMS_MAX + 1)
		g_string_append(problems->text, "\n- and more");

	if (problems->count > PROBLEMS_MAX) return;

	va_start(args, format);
	what = g_strdup_vprintf(format, args);
	va_end(args);

	g_string_append_printf(problems->text, "%s- %s: %s",
	                       problems->text->len > 0 ? "\n" : "",
	                       path[0] != '\0' ? path : "/", what);
}

static const gchar *
node_type_name(JsonNode *node)
{
	if (node == NULL || JSON_NODE_HOLDS_NULL(node)) return "null";
	if (JSON_NODE_HOLDS_OBJECT(node)) return "object";
	if (JSON_NODE_HOLDS_ARRAY(node)) return "array";
	if (node_is_string(node)) return "string";
	if (json_node_get_value_type(node) == G_TYPE_BOOLEAN) return "boolean";
	if (json_node_get_value_type(node) == G_TYPE_DOUBLE) return "number";
	return "integer";
}

static gboolean
node_is_type(JsonNode *node, const gchar *wanted)
{
	const gchar *actual = node_type_name(node);

	if (g_str_equal(actual, wanted)) return TRUE;

	/* An integer is a number, and 3.0 is an integer: JSON has one kind. */
	if (g_str_equal(wanted, "number")) return g_str_equal(actual, "integer");

	if (g_str_equal(wanted, "integer") && g_str_equal(actual, "number"))
	{
		gdouble value = json_node_get_double(node);

		return isfinite(value) && floor(value) == value;
	}

	return FALSE;
}

/* json_node_equal() says 1 and 1.0 differ; JSON does not. */
static gboolean
nodes_equal(JsonNode *a, JsonNode *b)
{
	if (node_is_number(a) && node_is_number(b))
		return node_number(a) == node_number(b);

	return json_node_equal(a, b);
}

static gchar *
node_text(JsonNode *node)
{
	g_autofree gchar *text = json_to_string(node, FALSE);

	if (g_utf8_strlen(text, -1) > 200)
	{
		g_autofree gchar *head = g_utf8_substring(text, 0, 200);

		return g_strconcat(head, "...", NULL);
	}

	return g_steal_pointer(&text);
}

static void
check_bound(
	Problems    *problems,
	const gchar *path,
	JsonObject  *schema,
	const gchar *low,
	const gchar *high,
	gdouble      value,
	const gchar *what
){
	JsonNode *node;

	node = ai_json_get_node(schema, low);
	if (node != NULL && value < node_number(node))
		add_problem(problems, path, "%s is %g, below the minimum of %g", what,
		            value, node_number(node));

	node = ai_json_get_node(schema, high);
	if (node != NULL && value > node_number(node))
		add_problem(problems, path, "%s is %g, above the maximum of %g", what,
		            value, node_number(node));
}

static void check_value(JsonNode *schema, JsonNode *node, const gchar *path,
                        guint depth, Problems *problems);

static void
check_object(
	JsonObject  *schema,
	JsonObject  *object,
	const gchar *path,
	guint        depth,
	Problems    *problems
){
	JsonObject     *properties = ai_json_get_object(schema, "properties");
	JsonArray      *required = ai_json_get_array(schema, "required");
	JsonNode       *additional = ai_json_get_node(schema, "additionalProperties");
	JsonObjectIter  iter;
	const gchar    *key;
	JsonNode       *value;
	guint           i;

	for (i = 0; required != NULL && i < json_array_get_length(required); i++)
	{
		const gchar *name =
			json_node_get_string(json_array_get_element(required, i));

		if (!json_object_has_member(object, name))
			add_problem(problems, path, "\"%s\" is missing", name);
	}

	json_object_iter_init(&iter, object);

	while (json_object_iter_next(&iter, &key, &value))
	{
		g_autofree gchar *below = g_strconcat(path, "/", key, NULL);
		JsonNode         *rule = properties != NULL
			? json_object_get_member(properties, key) : NULL;

		if (rule != NULL)
			check_value(rule, value, below, depth + 1, problems);
		else if (additional == NULL)
			continue;
		else if (JSON_NODE_HOLDS_OBJECT(additional))
			check_value(additional, value, below, depth + 1, problems);
		else if (!json_node_get_boolean(additional))
			add_problem(problems, path, "\"%s\" is not allowed here", key);
	}

	check_bound(problems, path, schema, "minProperties", "maxProperties",
	            json_object_get_size(object), "the number of members");
}

static void
check_value(
	JsonNode    *schema_node,
	JsonNode    *node,
	const gchar *path,
	guint        depth,
	Problems    *problems
){
	JsonObject *schema = json_node_get_object(schema_node);
	JsonNode   *keyword;
	guint       i;

	if (depth > VALUE_DEPTH_MAX)
	{
		add_problem(problems, path, "nests too deeply");
		return;
	}

	/* Nothing past the limit is reported, so nothing past it is looked at. */
	if (problems->count > PROBLEMS_MAX) return;

	keyword = json_object_get_member(schema, "type");

	if (keyword != NULL)
	{
		gboolean          fits = FALSE;
		g_autofree gchar *wanted = NULL;

		if (node_is_string(keyword))
		{
			wanted = g_strdup(json_node_get_string(keyword));
			fits = node_is_type(node, wanted);
		}
		else
		{
			JsonArray *types = json_node_get_array(keyword);

			for (i = 0; i < json_array_get_length(types) && !fits; i++)
				fits = node_is_type(node, json_node_get_string(
				                        json_array_get_element(types, i)));
			wanted = node_text(keyword);
		}

		if (!fits)
		{
			add_problem(problems, path, "expected %s, got %s", wanted,
			            node_type_name(node));
			return;
		}
	}

	keyword = json_object_get_member(schema, "const");

	if (keyword != NULL && !nodes_equal(keyword, node))
	{
		g_autofree gchar *wanted = node_text(keyword);

		add_problem(problems, path, "must be %s", wanted);
	}

	keyword = json_object_get_member(schema, "enum");

	if (keyword != NULL)
	{
		JsonArray *choices = json_node_get_array(keyword);
		gboolean   found = FALSE;

		for (i = 0; i < json_array_get_length(choices) && !found; i++)
			found = nodes_equal(json_array_get_element(choices, i), node);

		if (!found)
		{
			g_autofree gchar *wanted = node_text(keyword);

			add_problem(problems, path, "must be one of %s", wanted);
		}
	}

	if (JSON_NODE_HOLDS_OBJECT(node))
	{
		check_object(schema, json_node_get_object(node), path, depth, problems);
	}
	else if (JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *array = json_node_get_array(node);
		JsonNode  *items = json_object_get_member(schema, "items");

		check_bound(problems, path, schema, "minItems", "maxItems",
		            json_array_get_length(array), "the number of items");

		for (i = 0; items != NULL && i < json_array_get_length(array) &&
		     problems->count <= PROBLEMS_MAX; i++)
		{
			g_autofree gchar *below = g_strdup_printf("%s/%u", path, i);

			check_value(items, json_array_get_element(array, i), below,
			            depth + 1, problems);
		}
	}
	else if (node_is_string(node))
	{
		check_bound(problems, path, schema, "minLength", "maxLength",
		            g_utf8_strlen(json_node_get_string(node), -1),
		            "the length");
	}
	else if (node_is_number(node))
	{
		gdouble value = node_number(node);

		check_bound(problems, path, schema, "minimum", "maximum", value,
		            "the value");

		keyword = json_object_get_member(schema, "exclusiveMinimum");
		if (keyword != NULL && value <= node_number(keyword))
			add_problem(problems, path, "must be more than %g",
			            node_number(keyword));

		keyword = json_object_get_member(schema, "exclusiveMaximum");
		if (keyword != NULL && value >= node_number(keyword))
			add_problem(problems, path, "must be less than %g",
			            node_number(keyword));
	}
}

/* ================================================================
 * Public API
 * ================================================================ */

/**
 * ai_json_schema_new:
 * @text: a JSON Schema document
 * @error: (out) (optional): return location for a #GError
 *
 * Reads a schema, and refuses one this validator could not enforce.
 *
 * Supported: `type` (a name or a list), `properties`, `required`,
 * `additionalProperties` (a boolean or a schema), `items` (one schema),
 * `enum`, `const`, `minimum`, `maximum`, `exclusiveMinimum`,
 * `exclusiveMaximum`, `minLength`, `maxLength`, `minItems`, `maxItems`,
 * `minProperties` and `maxProperties`.  Annotations (`title`,
 * `description`, `default`, `examples`, `format` and the like) are
 * accepted and constrain nothing.  Anything else -- `$ref`, `anyOf`,
 * `pattern` -- is an error that names it.
 *
 * The text may be at most 64 KiB, 16 schemas deep and 2000 schemas in all.
 *
 * Returns: (transfer full) (nullable): the schema, or %NULL
 */
AiJsonSchema *
ai_json_schema_new(const gchar *text, GError **error)
{
	g_autoptr(JsonNode) root = NULL;
	AiJsonSchema       *self;
	guint               budget = SCHEMA_NODES_MAX;

	/* Each schema level is at most two levels of text ("properties"). */
	root = parse_bounded(text, SCHEMA_TEXT_MAX, SCHEMA_DEPTH_MAX * 2 + 2,
	                     "the output schema", error);

	if (root == NULL || !check_schema(root, "", 0, &budget, error))
		return NULL;

	self = g_new0(AiJsonSchema, 1);
	g_atomic_ref_count_init(&self->refs);
	self->text = json_to_string(root, FALSE);
	self->root = (JsonNode *)g_steal_pointer(&root);

	return self;
}

/**
 * ai_json_schema_ref:
 * @self: an #AiJsonSchema
 *
 * Returns: (transfer full): @self
 */
AiJsonSchema *
ai_json_schema_ref(AiJsonSchema *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_ref_count_inc(&self->refs);
	return self;
}

/**
 * ai_json_schema_unref:
 * @self: (transfer full): an #AiJsonSchema
 *
 * Drops a reference.
 */
void
ai_json_schema_unref(AiJsonSchema *self)
{
	g_return_if_fail(self != NULL);

	if (!g_atomic_ref_count_dec(&self->refs)) return;

	json_node_unref(self->root);
	g_free(self->text);
	g_free(self);
}

/**
 * ai_json_schema_get_text:
 * @self: an #AiJsonSchema
 *
 * Returns: (transfer none): the schema as compact JSON
 */
const gchar *
ai_json_schema_get_text(AiJsonSchema *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->text;
}

/**
 * ai_json_schema_get_root:
 * @self: an #AiJsonSchema
 *
 * Returns: (transfer none): the schema document, which must not be changed
 */
JsonNode *
ai_json_schema_get_root(AiJsonSchema *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->root;
}

/**
 * ai_json_schema_validate:
 * @self: an #AiJsonSchema
 * @node: the value to check
 * @error: (out) (optional): return location for a #GError
 *
 * Checks a value.  The error lists up to ten problems, one per line, each
 * with the path of the member it is about, so a model that is shown it can
 * correct the answer.
 *
 * Returns: %TRUE when @node fits
 */
gboolean
ai_json_schema_validate(AiJsonSchema *self, JsonNode *node, GError **error)
{
	g_autoptr(GString) text = g_string_new(NULL);
	Problems           problems = { NULL, 0 };

	g_return_val_if_fail(self != NULL, FALSE);
	g_return_val_if_fail(node != NULL, FALSE);

	problems.text = text;
	check_value(self->root, node, "", 0, &problems);

	if (problems.count == 0) return TRUE;

	g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
	            "the output does not fit its schema:\n%s", text->str);
	return FALSE;
}

/*
 * The JSON in a reply that was asked for nothing else.  Models put it in
 * a code fence anyway, often enough that refusing one would spend a turn
 * on punctuation.  Only a fence around the whole reply is taken off: JSON
 * quoted in the middle of prose is an answer about JSON, not the answer.
 */
static gchar *
unwrap_fence(const gchar *text)
{
	g_autofree gchar *trimmed = g_strstrip(g_strdup(text));
	gchar            *body;
	gsize             length = strlen(trimmed);

	if (length < 7 || !g_str_has_prefix(trimmed, "```") ||
	    !g_str_has_suffix(trimmed, "```"))
		return g_steal_pointer(&trimmed);

	body = strchr(trimmed, '\n');
	if (body == NULL) return g_steal_pointer(&trimmed);

	trimmed[length - 3] = '\0';
	return g_strstrip(g_strdup(body + 1));
}

/**
 * ai_json_schema_read:
 * @self: an #AiJsonSchema
 * @text: a model's reply
 * @error: (out) (optional): return location for a #GError
 *
 * Reads a reply that should be one JSON value and checks it.  A code fence
 * around the whole reply is taken off first.  The text may be at most
 * 1 MiB and 32 levels deep.
 *
 * Returns: (transfer full) (nullable): the value as compact JSON, or %NULL
 *   with @error saying what did not fit
 */
gchar *
ai_json_schema_read(AiJsonSchema *self, const gchar *text, GError **error)
{
	g_autofree gchar    *bare = NULL;
	g_autoptr(JsonNode)  root = NULL;

	g_return_val_if_fail(self != NULL, NULL);

	bare = unwrap_fence(text != NULL ? text : "");
	root = parse_bounded(bare, VALUE_TEXT_MAX, VALUE_DEPTH_MAX, "the output",
	                     error);

	if (root == NULL || !ai_json_schema_validate(self, root, error))
		return NULL;

	return json_to_string(root, FALSE);
}
