/*
 * ai-tool.c - Tool/function definition
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "model/ai-tool.h"
#include "core/ai-json-util.h"

/*
 * Structure for storing parameter information.
 */
typedef struct
{
    gchar    *name;
    gchar    *type;
    gchar    *description;
    gchar   **enum_values;
    JsonNode *item_schema;  /* array element schema, or NULL */
    gboolean  required;
} AiToolParameter;

/*
 * Private structure for AiTool.
 */
struct _AiTool
{
    GObject parent_instance;

    gchar *name;
    gchar *description;
    GList *parameters;      /* List of AiToolParameter */
    GList *required_params; /* List of required parameter names (borrowed) */
    JsonNode *input_schema; /* a whole schema, used instead of parameters */
};

G_DEFINE_TYPE(AiTool, ai_tool, G_TYPE_OBJECT)

/*
 * Property IDs.
 */
enum
{
    PROP_0,
    PROP_NAME,
    PROP_DESCRIPTION,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

/*
 * Free a tool parameter structure.
 */
static void
ai_tool_parameter_free(AiToolParameter *param)
{
    if (param == NULL)
    {
        return;
    }

    g_free(param->name);
    g_free(param->type);
    g_free(param->description);
    g_strfreev(param->enum_values);
    g_clear_pointer(&param->item_schema, json_node_unref);
    g_slice_free(AiToolParameter, param);
}

static void
ai_tool_finalize(GObject *object)
{
    AiTool *self = AI_TOOL(object);

    g_clear_pointer(&self->name, g_free);
    g_clear_pointer(&self->description, g_free);
    g_list_free_full(self->parameters, (GDestroyNotify)ai_tool_parameter_free);
    g_list_free(self->required_params);
    g_clear_pointer(&self->input_schema, json_node_unref);

    G_OBJECT_CLASS(ai_tool_parent_class)->finalize(object);
}

static void
ai_tool_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiTool *self = AI_TOOL(object);

    switch (prop_id)
    {
        case PROP_NAME:
            g_value_set_string(value, self->name);
            break;
        case PROP_DESCRIPTION:
            g_value_set_string(value, self->description);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_tool_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiTool *self = AI_TOOL(object);

    switch (prop_id)
    {
        case PROP_NAME:
            g_clear_pointer(&self->name, g_free);
            self->name = g_value_dup_string(value);
            break;
        case PROP_DESCRIPTION:
            g_clear_pointer(&self->description, g_free);
            self->description = g_value_dup_string(value);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_tool_class_init(AiToolClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = ai_tool_finalize;
    object_class->get_property = ai_tool_get_property;
    object_class->set_property = ai_tool_set_property;

    /**
     * AiTool:name:
     *
     * The tool name.
     */
    properties[PROP_NAME] =
        g_param_spec_string("name",
                            "Name",
                            "The tool name",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
                            G_PARAM_STATIC_STRINGS);

    /**
     * AiTool:description:
     *
     * The tool description.
     */
    properties[PROP_DESCRIPTION] =
        g_param_spec_string("description",
                            "Description",
                            "The tool description",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
                            G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_tool_init(AiTool *self)
{
    self->parameters = NULL;
    self->required_params = NULL;
}

/**
 * ai_tool_new:
 * @name: the tool name
 * @description: the tool description
 *
 * Creates a new #AiTool with the given name and description.
 *
 * Returns: (transfer full): a new #AiTool
 */
AiTool *
ai_tool_new(
    const gchar *name,
    const gchar *description
){
    g_autoptr(AiTool) self = g_object_new(AI_TYPE_TOOL,
                                          "name", name,
                                          "description", description,
                                          NULL);

    return (AiTool *)g_steal_pointer(&self);
}

/**
 * ai_tool_get_name:
 * @self: an #AiTool
 *
 * Gets the tool name.
 *
 * Returns: (transfer none): the tool name
 */
const gchar *
ai_tool_get_name(AiTool *self)
{
    g_return_val_if_fail(AI_IS_TOOL(self), NULL);

    return self->name;
}

/**
 * ai_tool_get_description:
 * @self: an #AiTool
 *
 * Gets the tool description.
 *
 * Returns: (transfer none): the tool description
 */
const gchar *
ai_tool_get_description(AiTool *self)
{
    g_return_val_if_fail(AI_IS_TOOL(self), NULL);

    return self->description;
}

/**
 * ai_tool_add_parameter:
 * @self: an #AiTool
 * @name: the parameter name
 * @type: the parameter type (e.g., "string", "number", "boolean", "object", "array")
 * @description: the parameter description
 * @required: whether the parameter is required
 *
 * Adds a parameter to the tool's input schema.
 */
void
ai_tool_add_parameter(
    AiTool      *self,
    const gchar *name,
    const gchar *type,
    const gchar *description,
    gboolean     required
){
    AiToolParameter *param;

    g_return_if_fail(AI_IS_TOOL(self));
    g_return_if_fail(name != NULL);
    g_return_if_fail(type != NULL);

    param = g_slice_new0(AiToolParameter);
    param->name = g_strdup(name);
    param->type = g_strdup(type);
    param->description = g_strdup(description);
    param->enum_values = NULL;
    param->required = required;

    self->parameters = g_list_append(self->parameters, param);

    if (required)
    {
        self->required_params = g_list_append(self->required_params, param->name);
    }
}

/**
 * ai_tool_add_enum_parameter:
 * @self: an #AiTool
 * @name: the parameter name
 * @description: the parameter description
 * @enum_values: (array zero-terminated=1): array of allowed values
 * @required: whether the parameter is required
 *
 * Adds an enumeration parameter to the tool's input schema.
 */
void
ai_tool_add_enum_parameter(
    AiTool       *self,
    const gchar  *name,
    const gchar  *description,
    const gchar **enum_values,
    gboolean      required
){
    AiToolParameter *param;

    g_return_if_fail(AI_IS_TOOL(self));
    g_return_if_fail(name != NULL);
    g_return_if_fail(enum_values != NULL);

    param = g_slice_new0(AiToolParameter);
    param->name = g_strdup(name);
    param->type = g_strdup("string");
    param->description = g_strdup(description);
    param->enum_values = g_strdupv((gchar **)enum_values);
    param->required = required;

    self->parameters = g_list_append(self->parameters, param);

    if (required)
    {
        self->required_params = g_list_append(self->required_params, param->name);
    }
}

/**
 * ai_tool_add_array_parameter:
 * @self: an #AiTool
 * @name: the parameter name
 * @description: (nullable): the parameter description
 * @item_schema: a JSON object describing one element, e.g.
 *   `{"type":"object","properties":{"path":{"type":"string"}}}`
 * @required: whether the parameter is required
 *
 * Adds an array parameter whose elements have a schema.
 *
 * This exists because `{"type":"array"}` on its own is not a schema any
 * provider can act on --- Gemini rejects it outright, and the others
 * simply guess. A tool that takes a list of edits or a list of todos
 * needs to say what one of them looks like.
 *
 * @item_schema that does not parse is dropped with a #g_message and the
 * parameter is still added as a bare array: a malformed schema in a
 * caller's tool definition should degrade, not take the tool away.
 */
void
ai_tool_add_array_parameter(
    AiTool      *self,
    const gchar *name,
    const gchar *description,
    const gchar *item_schema,
    gboolean     required
){
    AiToolParameter      *param;
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError)     local_error = NULL;

    g_return_if_fail(AI_IS_TOOL(self));
    g_return_if_fail(name != NULL);

    param = g_slice_new0(AiToolParameter);
    param->name = g_strdup(name);
    param->type = g_strdup("array");
    param->description = g_strdup(description);
    param->enum_values = NULL;
    param->required = required;

    if (item_schema != NULL)
    {
        parser = json_parser_new();

        if (json_parser_load_from_data(parser, item_schema, -1, &local_error) &&
            json_parser_get_root(parser) != NULL)
        {
            param->item_schema = json_node_ref(json_parser_get_root(parser));
        }
        else
        {
            g_message("ai_tool_add_array_parameter: item schema for '%s' "
                      "did not parse (%s); the parameter will be an "
                      "untyped array", name,
                      local_error != NULL ? local_error->message : "empty");
        }
    }

    self->parameters = g_list_append(self->parameters, param);

    if (required)
    {
        self->required_params = g_list_append(self->required_params,
                                              param->name);
    }
}

/**
 * ai_tool_set_input_schema:
 * @self: an #AiTool
 * @schema: (nullable): a JSON Schema object, or %NULL to go back to the
 *   parameters added one at a time
 *
 * Gives the tool a complete JSON Schema for its input, in place of the
 * parameters added with ai_tool_add_parameter() and its siblings.
 *
 * It is for a definition that came from elsewhere -- an MCP server, an
 * OpenAPI document -- where nesting, `anyOf`, `$defs` and defaults have
 * no equivalent in the parameter functions and would be lost. The schema
 * is copied. `"type": "object"` and an empty `properties` are added when
 * they are missing, because every provider refuses a tool without them.
 * Anything but a JSON object is ignored with a debug message.
 */
void
ai_tool_set_input_schema(
    AiTool   *self,
    JsonNode *schema
){
    g_autoptr(JsonObject) root = NULL;
    g_autoptr(GList) members = NULL;
    JsonObject *source;
    GList *l;

    g_return_if_fail(AI_IS_TOOL(self));

    g_clear_pointer(&self->input_schema, json_node_unref);

    if (schema == NULL)
    {
        return;
    }

    if (!JSON_NODE_HOLDS_OBJECT(schema) ||
        (source = json_node_get_object(schema)) == NULL)
    {
        g_debug("ai_tool_set_input_schema: the schema of '%s' is not an "
                "object", self->name);
        return;
    }

    /* A new top level, so the caller's own object is not changed. */
    root = json_object_new();
    members = json_object_get_members(source);

    for (l = members; l != NULL; l = l->next)
    {
        const gchar *name = (const gchar *)l->data;

        json_object_set_member(root, name,
            json_node_copy(json_object_get_member(source, name)));
    }

    if (g_strcmp0(ai_json_get_string(root, "type", NULL), "object") != 0)
    {
        json_object_set_string_member(root, "type", "object");
    }

    if (ai_json_get_object(root, "properties") == NULL)
    {
        json_object_set_object_member(root, "properties", json_object_new());
    }

    self->input_schema = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(self->input_schema, root);
}

/**
 * ai_tool_has_input_schema:
 * @self: an #AiTool
 *
 * Returns: %TRUE when ai_tool_set_input_schema() gave the tool a schema
 */
gboolean
ai_tool_has_input_schema(AiTool *self)
{
    g_return_val_if_fail(AI_IS_TOOL(self), FALSE);

    return self->input_schema != NULL;
}

/*
 * The schema as the Messages and OpenAI-style APIs accept it: both refuse
 * a request when any tool has oneOf, anyOf or allOf at the top level, and
 * one such tool would fail every turn. Nested ones are fine. Takes
 * ownership of @schema.
 */
static JsonNode *
without_top_level_combinators(JsonNode *schema)
{
    static const gchar * const refused[] = { "oneOf", "anyOf", "allOf", NULL };
    g_autoptr(JsonNode) owned = schema;
    g_autoptr(JsonObject) copy = NULL;
    g_autoptr(GList) members = NULL;
    JsonObject *root;
    GList *l;
    JsonNode *result;

    root = json_node_get_object(owned);

    if (!json_object_has_member(root, refused[0]) &&
        !json_object_has_member(root, refused[1]) &&
        !json_object_has_member(root, refused[2]))
    {
        return (JsonNode *)g_steal_pointer(&owned);
    }

    copy = json_object_new();
    members = json_object_get_members(root);

    for (l = members; l != NULL; l = l->next)
    {
        const gchar *name = (const gchar *)l->data;

        if (!g_strv_contains(refused, name))
        {
            json_object_set_member(copy, name,
                json_node_copy(json_object_get_member(root, name)));
        }
    }

    result = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(result, copy);

    return result;
}

/**
 * ai_tool_get_parameters_json:
 * @self: an #AiTool
 *
 * Gets the parameters schema as a JSON node: the one given to
 * ai_tool_set_input_schema(), or else one built from the parameters.
 *
 * Returns: (transfer full) (nullable): the parameters schema
 */
JsonNode *
ai_tool_get_parameters_json(AiTool *self)
{
    g_autoptr(JsonBuilder) builder = NULL;
    GList *l;

    g_return_val_if_fail(AI_IS_TOOL(self), NULL);

    if (self->input_schema != NULL)
    {
        return json_node_copy(self->input_schema);
    }

    builder = json_builder_new();

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "type");
    json_builder_add_string_value(builder, "object");

    /* Properties */
    json_builder_set_member_name(builder, "properties");
    json_builder_begin_object(builder);

    for (l = self->parameters; l != NULL; l = l->next)
    {
        AiToolParameter *param = l->data;

        json_builder_set_member_name(builder, param->name);
        json_builder_begin_object(builder);

        json_builder_set_member_name(builder, "type");
        json_builder_add_string_value(builder, param->type);

        if (param->description != NULL)
        {
            json_builder_set_member_name(builder, "description");
            json_builder_add_string_value(builder, param->description);
        }

        if (param->item_schema != NULL)
        {
            json_builder_set_member_name(builder, "items");
            json_builder_add_value(builder,
                                   json_node_ref(param->item_schema));
        }

        if (param->enum_values != NULL)
        {
            gint i;

            json_builder_set_member_name(builder, "enum");
            json_builder_begin_array(builder);

            for (i = 0; param->enum_values[i] != NULL; i++)
            {
                json_builder_add_string_value(builder, param->enum_values[i]);
            }

            json_builder_end_array(builder);
        }

        json_builder_end_object(builder);
    }

    json_builder_end_object(builder);

    /* Required parameters */
    if (self->required_params != NULL)
    {
        json_builder_set_member_name(builder, "required");
        json_builder_begin_array(builder);

        for (l = self->required_params; l != NULL; l = l->next)
        {
            json_builder_add_string_value(builder, (const gchar *)l->data);
        }

        json_builder_end_array(builder);
    }

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/**
 * ai_tool_to_json:
 * @self: an #AiTool
 * @provider: the target provider (affects output format)
 *
 * Serializes the tool definition to JSON for the specified provider.
 * Different providers have slightly different tool schemas:
 * - Claude: { "name", "description", "input_schema" }
 * - OpenAI/Grok: { "type": "function", "function": { "name", "description", "parameters" } }
 * - Gemini: Similar to OpenAI
 *
 * Returns: (transfer full): the tool definition as JSON
 */
JsonNode *
ai_tool_to_json(
    AiTool         *self,
    AiProviderType  provider
){
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode) params_node = NULL;

    g_return_val_if_fail(AI_IS_TOOL(self), NULL);

    builder = json_builder_new();
    params_node = ai_tool_get_parameters_json(self);

    if (self->input_schema != NULL && provider != AI_PROVIDER_GEMINI)
    {
        params_node = without_top_level_combinators(g_steal_pointer(&params_node));
    }

    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            /* Claude format: { name, description, input_schema } */
            json_builder_begin_object(builder);

            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, self->name);

            json_builder_set_member_name(builder, "description");
            json_builder_add_string_value(builder,
                self->description != NULL ? self->description : "");

            json_builder_set_member_name(builder, "input_schema");
            json_builder_add_value(builder, g_steal_pointer(&params_node));

            json_builder_end_object(builder);
            break;

        case AI_PROVIDER_OPENAI_COMPATIBLE:
        case AI_PROVIDER_OPENAI:
        case AI_PROVIDER_GROK:
        case AI_PROVIDER_OLLAMA:
            /* OpenAI format: { type: "function", function: { name, description, parameters } } */
            json_builder_begin_object(builder);

            json_builder_set_member_name(builder, "type");
            json_builder_add_string_value(builder, "function");

            json_builder_set_member_name(builder, "function");
            json_builder_begin_object(builder);

            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, self->name);

            json_builder_set_member_name(builder, "description");
            json_builder_add_string_value(builder,
                self->description != NULL ? self->description : "");

            json_builder_set_member_name(builder, "parameters");
            json_builder_add_value(builder, g_steal_pointer(&params_node));

            json_builder_end_object(builder);
            json_builder_end_object(builder);
            break;

        case AI_PROVIDER_GEMINI:
            /* Gemini format: similar structure to OpenAI */
            json_builder_begin_object(builder);

            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, self->name);

            json_builder_set_member_name(builder, "description");
            json_builder_add_string_value(builder,
                self->description != NULL ? self->description : "");

            /*
             * `parameters` takes only Gemini's own subset and answers 400
             * to $schema, $ref, additionalProperties and the rest;
             * `parametersJsonSchema` is the field for a real JSON Schema
             * (ai.google.dev/api/caching#FunctionDeclaration).
             */
            json_builder_set_member_name(builder,
                self->input_schema != NULL ? "parametersJsonSchema"
                                           : "parameters");
            json_builder_add_value(builder, g_steal_pointer(&params_node));

            json_builder_end_object(builder);
            break;

        default:
            /* Default to Claude format */
            json_builder_begin_object(builder);

            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, self->name);

            json_builder_set_member_name(builder, "description");
            json_builder_add_string_value(builder,
                self->description != NULL ? self->description : "");

            json_builder_set_member_name(builder, "input_schema");
            json_builder_add_value(builder, g_steal_pointer(&params_node));

            json_builder_end_object(builder);
            break;
    }

    return json_builder_get_root(builder);
}
