/*
 * ai-claude-client.c - Anthropic Claude client
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "providers/ai-claude-client.h"
#include "core/ai-json-util.h"
#include "core/ai-error.h"
#include "core/ai-http-error.h"
#include "core/ai-http-body-private.h"
#include "core/ai-event.h"
#include "core/ai-event-source.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-use.h"
#include "core/ai-client-private.h"
#include "core/ai-wire-log-private.h"

#define CLAUDE_MESSAGES_ENDPOINT "/v1/messages"
#define CLAUDE_MODELS_ENDPOINT "/v1/models?limit=100"

/*
 * Private structure for AiClaudeClient.
 */
struct _AiClaudeClient
{
    AiClient parent_instance;

    gchar *api_version;
    guint  cache_lifetime;
};

/*
 * Interface implementations forward declarations.
 */
static void ai_claude_client_provider_init(AiProviderInterface *iface);
static void ai_claude_client_streamable_init(AiStreamableInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiClaudeClient, ai_claude_client, AI_TYPE_CLIENT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                              ai_claude_client_provider_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE,
                                              ai_claude_client_streamable_init))

/*
 * Property IDs.
 */
enum
{
    PROP_0,
    PROP_API_VERSION,
    PROP_CACHE_LIFETIME,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
ai_claude_client_finalize(GObject *object)
{
    AiClaudeClient *self = AI_CLAUDE_CLIENT(object);

    g_clear_pointer(&self->api_version, g_free);

    G_OBJECT_CLASS(ai_claude_client_parent_class)->finalize(object);
}

static void
ai_claude_client_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiClaudeClient *self = AI_CLAUDE_CLIENT(object);

    switch (prop_id)
    {
        case PROP_API_VERSION:
            g_value_set_string(value, self->api_version);
            break;
        case PROP_CACHE_LIFETIME:
            g_value_set_uint(value, self->cache_lifetime);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_claude_client_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiClaudeClient *self = AI_CLAUDE_CLIENT(object);

    switch (prop_id)
    {
        case PROP_API_VERSION:
            g_clear_pointer(&self->api_version, g_free);
            self->api_version = g_value_dup_string(value);
            break;
        case PROP_CACHE_LIFETIME:
            /* The service has two; anything between is the nearer longer. */
            self->cache_lifetime = g_value_get_uint(value) == 0 ? 0
                : g_value_get_uint(value) <= 300 ? 300 : 3600;
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

/* The most output tokens an adaptive-thinking model may be asked for. */
#define CLAUDE_ADAPTIVE_MAX_TOKENS (128000)

/*
 * claude_model_is_adaptive:
 *
 * Whether @model decides for itself how much to think.  Claude Opus 4.7
 * and 4.8 and every model of the Claude 5 generation take an effort level
 * and refuse, with a 400, both `thinking.budget_tokens` and a temperature
 * other than 1.  The models up to 4.6 take a budget.
 *
 * The older models are the ones listed, so a Claude released after this
 * was written is treated as a new one.  A name that is not Claude's (a
 * compatible server behind another base URL) keeps the budget.
 */
static gboolean
claude_model_is_adaptive(const gchar *model)
{
    static const gchar *const budget_models[] = {
        "claude-2", "claude-instant", "claude-3",
        "claude-opus-4", "claude-sonnet-4", "claude-haiku-4", NULL
    };
    const gchar *name;
    guint i;

    /* A gateway may put something in front: "anthropic/claude-...". */
    name = model != NULL ? strstr(model, "claude-") : NULL;
    if (name == NULL)
        return FALSE;
    if (g_str_has_prefix(name, "claude-opus-4-7") ||
        g_str_has_prefix(name, "claude-opus-4-8"))
        return TRUE;
    for (i = 0; budget_models[i] != NULL; i++)
    {
        if (g_str_has_prefix(name, budget_models[i]))
            return FALSE;
    }
    return TRUE;
}

/*
 * claude_thinking_tokens:
 *
 * How many tokens of thinking to allow for at an effort level: the
 * `thinking.budget_tokens` of a model that takes one, and the room left
 * for thinking in max_tokens for every model.  The API's floor for a
 * budget is 1024.
 */
static gint
claude_thinking_tokens(AiEffortLevel level)
{
    switch (level)
    {
        case AI_EFFORT_LOW:    return 1024;
        case AI_EFFORT_MEDIUM: return 4096;
        case AI_EFFORT_HIGH:   return 16000;
        case AI_EFFORT_XHIGH:  return 32000;
        case AI_EFFORT_MAX:    return 64000;
        default:               return 4096;
    }
}

/*
 * claude_add_max_tokens_and_thinking:
 *
 * Writes max_tokens and, when an effort applies to @model, how hard to
 * think: `thinking.budget_tokens` for the older models, adaptive thinking
 * with `output_config.effort` for the newer ones.  Thinking is spent out
 * of max_tokens on both, so with an effort max_tokens is the answer the
 * caller asked for plus room to think.  Returns whether an effort was
 * sent.
 */
static gboolean
claude_add_max_tokens_and_thinking(
    JsonBuilder *builder,
    AiClient    *client,
    const gchar *model,
    gint         max_tokens
){
    AiEffortLevel level;
    gboolean adaptive;
    gint answer;
    gint room;

    answer = max_tokens > 0 ? max_tokens : 4096;
    if (!ai_client_effort_for_request_internal(client, model, &level))
    {
        json_builder_set_member_name(builder, "max_tokens");
        json_builder_add_int_value(builder, answer);
        return FALSE;
    }

    adaptive = claude_model_is_adaptive(model);
    room = claude_thinking_tokens(level);
    json_builder_set_member_name(builder, "max_tokens");
    /* Never past the model's limit, unless the caller already was. */
    if (adaptive && room > CLAUDE_ADAPTIVE_MAX_TOKENS - answer)
        json_builder_add_int_value(builder, MAX(answer, CLAUDE_ADAPTIVE_MAX_TOKENS));
    else
        json_builder_add_int_value(builder, room + answer);

    json_builder_set_member_name(builder, "thinking");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "type");
    json_builder_add_string_value(builder, adaptive ? "adaptive" : "enabled");
    if (adaptive)
    {
        /* Left out, the thinking arrives as empty text. */
        json_builder_set_member_name(builder, "display");
        json_builder_add_string_value(builder, "summarized");
    }
    else
    {
        json_builder_set_member_name(builder, "budget_tokens");
        json_builder_add_int_value(builder, room);
    }
    json_builder_end_object(builder);

    if (adaptive)
    {
        json_builder_set_member_name(builder, "output_config");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "effort");
        json_builder_add_string_value(builder, ai_effort_level_to_string(level));
        json_builder_end_object(builder);
    }
    return TRUE;
}

/*
 * claude_add_temperature:
 *
 * Writes the temperature when the request may carry one: not beside a
 * thinking budget, and never to an adaptive model.
 */
static void
claude_add_temperature(
    JsonBuilder *builder,
    AiClient    *client,
    const gchar *model,
    gboolean     thinking
){
    gdouble temperature;

    temperature = ai_client_get_temperature(client);
    if (temperature == 1.0 || thinking || claude_model_is_adaptive(model))
        return;
    json_builder_set_member_name(builder, "temperature");
    json_builder_add_double_value(builder, temperature);
}

/*
 * {"type":"ephemeral"} is the five minutes, and "ttl":"1h" the hour.  At
 * most four marks are allowed in a request; this makes two.
 * https://platform.claude.com/docs/en/build-with-claude/prompt-caching
 */
static JsonNode *
claude_cache_control(AiClaudeClient *self)
{
	JsonObject *object = json_object_new();
	JsonNode *node = json_node_new(JSON_NODE_OBJECT);

	json_object_set_string_member(object, "type", "ephemeral");
	if (self->cache_lifetime > 300)
		json_object_set_string_member(object, "ttl", "1h");
	json_node_take_object(node, object);
	return node;
}

/*
 * Marks the last block of @message that can carry a mark: not reasoning,
 * and not an empty text, both of which the service refuses.  Content that
 * is a plain string becomes the one block it stands for.
 */
static void
claude_mark_message(AiClaudeClient *self, JsonObject *message)
{
	JsonArray *content = ai_json_get_array(message, "content");
	const gchar *text = ai_json_get_string(message, "content", NULL);
	guint i;

	if (content == NULL)
	{
		JsonObject *block;

		if (text == NULL || text[0] == '\0')
			return;
		block = json_object_new();
		json_object_set_string_member(block, "type", "text");
		json_object_set_string_member(block, "text", text);
		json_object_set_member(block, "cache_control", claude_cache_control(self));
		content = json_array_new();
		json_array_add_object_element(content, block);
		json_object_set_array_member(message, "content", content);
		return;
	}
	for (i = json_array_get_length(content); i > 0; i--)
	{
		JsonObject *block = ai_json_array_get_object(content, i - 1);
		const gchar *type = ai_json_get_string(block, "type", "");

		if (block == NULL || g_str_has_suffix(type, "thinking") ||
		    (g_str_equal(type, "text") &&
		     ai_json_get_string(block, "text", "")[0] == '\0'))
			continue;
		json_object_set_member(block, "cache_control", claude_cache_control(self));
		return;
	}
}

/*
 * Build the JSON request body for Claude's Messages API.
 */
static JsonNode *
ai_claude_client_build_request(
    AiClient    *client,
    GList       *messages,
    const gchar *system_prompt,
    gint         max_tokens,
    GList       *tools
){
    AiClaudeClient *self = AI_CLAUDE_CLIENT(client);
    g_autoptr(JsonBuilder) builder = json_builder_new();
    const gchar *model;
    gboolean thinking;
    GList *l;

    model = ai_client_get_model(client);
    if (model == NULL)
    {
        model = AI_CLAUDE_DEFAULT_MODEL;
    }

    json_builder_begin_object(builder);

    /* Model */
    json_builder_set_member_name(builder, "model");
    json_builder_add_string_value(builder, model);

    /* Max tokens, and how hard to think when an effort applies */
    thinking = claude_add_max_tokens_and_thinking(builder, client, model, max_tokens);

    /* System prompt */
    if (system_prompt != NULL && system_prompt[0] != '\0')
    {
        json_builder_set_member_name(builder, "system");
        if (self->cache_lifetime == 0)
            json_builder_add_string_value(builder, system_prompt);
        else
        {
            /* A mark covers everything before it, and tools come first. */
            json_builder_begin_array(builder);
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "type");
            json_builder_add_string_value(builder, "text");
            json_builder_set_member_name(builder, "text");
            json_builder_add_string_value(builder, system_prompt);
            json_builder_set_member_name(builder, "cache_control");
            json_builder_add_value(builder, claude_cache_control(self));
            json_builder_end_object(builder);
            json_builder_end_array(builder);
        }
    }

    /* Messages */
    json_builder_set_member_name(builder, "messages");
    json_builder_begin_array(builder);

    for (l = messages; l != NULL; l = l->next)
    {
        AiMessage *msg = l->data;
        g_autoptr(JsonNode) msg_node = ai_message_to_json(msg);

        if (l->next == NULL && self->cache_lifetime > 0 &&
            JSON_NODE_HOLDS_OBJECT(msg_node))
            claude_mark_message(self, json_node_get_object(msg_node));
        json_builder_add_value(builder, g_steal_pointer(&msg_node));
    }

    json_builder_end_array(builder);

    /* Tools */
    if (tools != NULL)
    {
        json_builder_set_member_name(builder, "tools");
        json_builder_begin_array(builder);

        for (l = tools; l != NULL; l = l->next)
        {
            AiTool *tool = l->data;
            g_autoptr(JsonNode) tool_node = ai_tool_to_json(tool, AI_PROVIDER_CLAUDE);

            /* Without a system prompt the tools end what never changes. */
            if (l->next == NULL && self->cache_lifetime > 0 &&
                (system_prompt == NULL || system_prompt[0] == '\0') &&
                JSON_NODE_HOLDS_OBJECT(tool_node))
                json_object_set_member(json_node_get_object(tool_node),
                                       "cache_control", claude_cache_control(self));
            json_builder_add_value(builder, g_steal_pointer(&tool_node));
        }

        json_builder_end_array(builder);
    }

    claude_add_temperature(builder, client, model, thinking);

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/*
 * The counts of a usage object.  Anthropic's input_tokens leaves out what
 * was read from the prompt cache and written to it, which are the two other
 * counts; all three together are the request.
 * https://platform.claude.com/docs/en/build-with-claude/prompt-caching
 * @before: (nullable): what message_start said.  message_delta repeats the
 *   input counts only in newer API versions
 */
static AiUsage *
claude_read_usage(JsonObject *object, const AiUsage *before)
{
	AiUsage *usage = ai_usage_new(
		(gint)CLAMP(ai_json_get_int(object, "input_tokens",
			before != NULL ? ai_usage_get_input_tokens(before) : 0), 0, G_MAXINT),
		(gint)CLAMP(ai_json_get_int(object, "output_tokens", 0), 0, G_MAXINT));
	gint64 read = ai_json_get_int(object, "cache_read_input_tokens",
		before != NULL ? ai_usage_get_cache_read_tokens(before) : -1);
	gint64 written = ai_json_get_int(object, "cache_creation_input_tokens",
		before != NULL ? ai_usage_get_cache_write_tokens(before) : -1);

	ai_usage_set_cache_tokens(usage, (gint)CLAMP(read, -1, G_MAXINT),
	                          (gint)CLAMP(written, -1, G_MAXINT));
	/* One request: what it was given and what it answered. */
	ai_usage_set_context(usage, (gint64)ai_usage_get_input_tokens(usage)
		+ ai_usage_get_output_tokens(usage) + MAX(read, 0) + MAX(written, 0), -1);
	return usage;
}

/*
 * Parse Claude's response JSON into an AiResponse.
 */
static AiResponse *
ai_claude_client_parse_response(
    AiClient  *client,
    JsonNode  *json,
    GError   **error
){
    JsonObject *obj;
    const gchar *id;
    const gchar *model;
    const gchar *stop_reason_str;
    g_autoptr(AiResponse) response = NULL;

    (void)client;

    /*
     * NULL is reachable: json_parser_get_root() answers it for an empty
     * document, which a 200 with no body produces.  JSON_NODE_HOLDS_OBJECT()
     * would dereference it -- a critical, and fatal under
     * G_DEBUG=fatal-warnings -- so the NULL check comes first.
     */
    if (json == NULL || !JSON_NODE_HOLDS_OBJECT(json))
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                    "Expected JSON object in response");
        return NULL;
    }

    obj = json_node_get_object(json);

    /*
     * Check for an error response.  Presence, not shape: a server that
     * answers `"error": "boom"` has still said it failed, and the
     * accessors below fall back to the generic wording rather than
     * criticalling their way to it.
     */
    if (ai_json_get_node(obj, "error") != NULL)
    {
        JsonObject *err_obj = ai_json_get_object(obj, "error");
        const gchar *err_msg = ai_json_get_string(err_obj, "message",
                                                  "Unknown error");
        const gchar *err_type = ai_json_get_string(err_obj, "type", "error");

        if (g_strcmp0(err_type, "authentication_error") == 0)
        {
            g_set_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY, "%s", err_msg);
        }
        else if (g_strcmp0(err_type, "rate_limit_error") == 0)
        {
            g_set_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED, "%s", err_msg);
        }
        else
        {
            g_set_error(error, AI_ERROR, AI_ERROR_SERVER_ERROR, "%s", err_msg);
        }

        return NULL;
    }

    id = ai_json_get_string(obj, "id", "");
    model = ai_json_get_string(obj, "model", "");
    stop_reason_str = ai_json_get_string(obj, "stop_reason", "");

    response = ai_response_new(id, model);
    ai_response_set_stop_reason(response, ai_stop_reason_from_string(stop_reason_str));

    /* Parse usage */
    {
        JsonObject *usage_obj = ai_json_get_object(obj, "usage");

        if (usage_obj != NULL)
        {
            g_autoptr(AiUsage) usage = claude_read_usage(usage_obj, NULL);

            ai_response_set_usage(response, usage);
        }
    }

    /* Parse content */
    {
        JsonArray *content_arr = ai_json_get_array(obj, "content");
        guint len = content_arr != NULL ? json_array_get_length(content_arr) : 0;
        guint i;

        for (i = 0; i < len; i++)
        {
            JsonObject *block_obj = ai_json_array_get_object(content_arr, i);
            const gchar *type;

            /* An element that is not an object describes no block. */
            if (block_obj == NULL)
            {
                continue;
            }

            type = ai_json_get_string(block_obj, "type", "text");

            if (g_strcmp0(type, "text") == 0)
            {
                const gchar *text = ai_json_get_string(block_obj, "text", "");
                g_autoptr(AiTextContent) content = ai_text_content_new(text);

                ai_response_add_content_block(response, (AiContentBlock *)g_steal_pointer(&content));
            }
            else if (g_strcmp0(type, "tool_use") == 0)
            {
                const gchar *tool_id = ai_json_get_string(block_obj, "id", "");
                const gchar *name = ai_json_get_string(block_obj, "name", "");
                JsonNode *input = ai_json_get_node(block_obj, "input");
                g_autoptr(AiToolUse) tool_use = ai_tool_use_new(tool_id, name, input);

                ai_response_add_content_block(response, (AiContentBlock *)g_steal_pointer(&tool_use));
            }
        }
    }

    return (AiResponse *)g_steal_pointer(&response);
}

/*
 * Get the Claude Messages API endpoint URL.
 */
static gchar *
ai_claude_client_get_endpoint_url(AiClient *client)
{
    AiConfig *config = ai_client_get_config(client);
    const gchar *base_url = ai_config_get_base_url(config, AI_PROVIDER_CLAUDE);

    return g_strconcat(base_url, CLAUDE_MESSAGES_ENDPOINT, NULL);
}

/*
 * Add Claude-specific authentication headers.
 */
static void
ai_claude_client_add_auth_headers(
    AiClient    *client,
    SoupMessage *msg
){
    AiClaudeClient *self = AI_CLAUDE_CLIENT(client);
    AiConfig *config = ai_client_get_config(client);
    const gchar *api_key = ai_config_get_api_key(config, AI_PROVIDER_CLAUDE);
    SoupMessageHeaders *headers = soup_message_get_request_headers(msg);

    if (api_key != NULL)
    {
        soup_message_headers_append(headers, "x-api-key", api_key);
    }

    soup_message_headers_append(headers, "anthropic-version",
        self->api_version != NULL ? self->api_version : AI_CLAUDE_API_VERSION);
}

static void
ai_claude_client_class_init(AiClaudeClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    AiClientClass *client_class = AI_CLIENT_CLASS(klass);

    object_class->finalize = ai_claude_client_finalize;
    object_class->get_property = ai_claude_client_get_property;
    object_class->set_property = ai_claude_client_set_property;

    /* Override virtual methods */
    client_class->build_request = ai_claude_client_build_request;
    client_class->parse_response = ai_claude_client_parse_response;
    client_class->get_endpoint_url = ai_claude_client_get_endpoint_url;
    client_class->add_auth_headers = ai_claude_client_add_auth_headers;

    /**
     * AiClaudeClient:api-version:
     *
     * The Anthropic API version to use.
     */
    properties[PROP_API_VERSION] =
        g_param_spec_string("api-version",
                            "API Version",
                            "The Anthropic API version to use",
                            AI_CLAUDE_API_VERSION,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeClient:cache-lifetime:
     *
     * How long, in seconds, the service keeps the start of a request so
     * that the next one need not pay for it again: 300, which is the
     * default, 3600, which costs more to write, or 0 to send no
     * `cache_control` at all.  Other values become one of these.
     *
     * Two places are marked: the end of the tools and the system prompt,
     * which every turn repeats, and the end of the conversation, which the
     * next turn repeats.  A prompt below the model's minimum is not cached,
     * and that is no error.  A server at another address that speaks this
     * protocol and refuses the member wants 0.
     *
     * Since: 0.33.0
     */
    properties[PROP_CACHE_LIFETIME] =
        g_param_spec_uint("cache-lifetime", "Cache lifetime",
                          "Seconds the start of a request is cached: 0, 300 or 3600",
                          0, 3600, 300,
                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_claude_client_init(AiClaudeClient *self)
{
    self->api_version = g_strdup(AI_CLAUDE_API_VERSION);
    self->cache_lifetime = 300;

    /* Set default model */
    ai_client_set_model(AI_CLIENT(self), AI_CLAUDE_DEFAULT_MODEL);
}

/*
 * AiProvider interface implementation
 */

static AiProviderType
ai_claude_client_get_provider_type(AiProvider *provider)
{
    (void)provider;
    return AI_PROVIDER_CLAUDE;
}

static const gchar *
ai_claude_client_get_name(AiProvider *provider)
{
    (void)provider;
    return "Claude";
}

static const gchar *
ai_claude_client_get_default_model(AiProvider *provider)
{
    (void)provider;
    return AI_CLAUDE_DEFAULT_MODEL;
}

/*
 * Async chat completion callback data.
 */
typedef struct
{
    AiClaudeClient *client;
    GTask          *task;
    SoupMessage    *msg;
} ChatAsyncData;

static void
chat_async_data_free(ChatAsyncData *data)
{
    /*
     * g_task_return_*() does NOT consume the reference the async function
     * took from g_task_new(); it owns that until the operation is finished
     * with.  The early-error paths unref directly, so only the completion
     * paths -- the ones that hand the task to `data` -- reach here, and
     * every one of them leaked a GTask and everything it referenced: the
     * task holds the source object, so a leaked task leaked the client, its
     * config, and their strings.
     *
     * Safe against the retry hand-off, which sets data->task to NULL before
     * freeing precisely so the task survives into the second attempt.
     */
    g_clear_object(&data->task);
    g_clear_object(&data->client);
    g_clear_object(&data->msg);
    g_slice_free(ChatAsyncData, data);
}

static void
on_chat_response(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ChatAsyncData *data = user_data;
    g_autoptr(GBytes) response_bytes = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = NULL;
    SoupMessage *msg = data->msg;
    const gchar *response_data;
    gsize response_len;
    JsonNode *response_json;
    AiClientClass *klass;
    AiResponse *response;

    (void)source;  /* source is SoupSession, we use data->msg instead */

    response_bytes = ai_http_read_bounded_finish(result, &error);
    ai_wire_http_response(data->msg, response_bytes);

    if (response_bytes == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        chat_async_data_free(data);
        return;
    }

    /* Check HTTP status */
    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(msg)))
    {
        guint status = soup_message_get_status(msg);

        {
            GError *http_error = NULL;

            ai_http_error_set_from_bytes(&http_error, NULL, status,
                                         response_bytes);
            g_task_return_error(data->task, g_steal_pointer(&http_error));
        }

        chat_async_data_free(data);
        return;
    }

    response_data = g_bytes_get_data(response_bytes, &response_len);

    /*
     * A 200 with an empty body: g_bytes_get_data() answers NULL for
     * zero-length bytes, and json_parser_load_from_data() asserts on a NULL
     * pointer -- a critical, and fatal under G_DEBUG=fatal-warnings.  An
     * empty document is a normal parse failure, so hand it one and let the
     * existing error path report it.
     */
    if (response_data == NULL)
    {
        response_data = "";
        response_len = 0;
    }
    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, response_data, response_len, &error))
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        chat_async_data_free(data);
        return;
    }

    response_json = json_parser_get_root(parser);
    klass = AI_CLIENT_GET_CLASS(data->client);

    response = klass->parse_response(AI_CLIENT(data->client), response_json, &error);
    if (response == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
    }
    else
    {
        g_task_return_pointer(data->task, response, g_object_unref);
    }

    chat_async_data_free(data);
}

static void
ai_claude_client_chat_async(
    AiProvider          *provider,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiClaudeClient *self = AI_CLAUDE_CLIENT(provider);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    g_autoptr(JsonNode) request_json = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *request_body = NULL;
    ChatAsyncData *data;
    GTask *task;

    task = g_task_new(self, cancellable, callback, user_data);

    /* Build request */
    request_json = klass->build_request(AI_CLIENT(self), messages, system_prompt,
                                        max_tokens, tools);
    if (request_json == NULL)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "Failed to build request");
        g_object_unref(task);
        return;
    }

    /* Serialize to JSON string */
    {
        g_autoptr(JsonGenerator) gen = json_generator_new();
        json_generator_set_root(gen, request_json);
        request_body = json_generator_to_data(gen, NULL);
    }

    /* Get endpoint URL */
    url = klass->get_endpoint_url(AI_CLIENT(self));

    /* Create HTTP request */
    msg = ai_http_message_new("POST", url,
                              ai_client_http_credentials(AI_CLIENT(self)));
    soup_message_headers_append(soup_message_get_request_headers(msg),
                                "Content-Type", "application/json");

    klass->add_auth_headers(AI_CLIENT(self), msg);

    {
        gsize body_len = strlen(request_body);
        g_autoptr(GBytes) body_bytes =
            g_bytes_new_take(g_steal_pointer(&request_body), body_len);

        soup_message_set_request_body_from_bytes(msg, "application/json",
                                                 body_bytes);
        ai_wire_http_request(G_OBJECT(self), msg, body_bytes);
    }

    /* Set up callback data */
    data = g_slice_new0(ChatAsyncData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);

    /* Send request */
    ai_http_read_bounded_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        ai_client_get_max_response_bytes(AI_CLIENT(self)),
        cancellable,
        on_chat_response,
        data);
}

static AiResponse *
ai_claude_client_chat_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct
{
    AiClaudeClient *client;
    GTask          *task;
    SoupMessage    *msg;
} ClaudeListModelsData;

static void
claude_list_models_data_free(ClaudeListModelsData *data)
{
    g_clear_object(&data->client);
    g_clear_object(&data->task);
    g_clear_object(&data->msg);
    g_slice_free(ClaudeListModelsData, data);
}

static void
on_claude_list_models_response(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ClaudeListModelsData *data = user_data;
    g_autoptr(GBytes) response_bytes = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = NULL;
    const gchar *response_data;
    gsize response_len;
    JsonObject *root;
    JsonArray *arr;
    GList *models = NULL;
    guint i, n;

    (void)source;

    response_bytes = ai_http_read_bounded_finish(result, &error);

    if (response_bytes == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        claude_list_models_data_free(data);
        return;
    }

    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(data->msg)))
    {
        guint status = soup_message_get_status(data->msg);

        {
            GError *http_error = NULL;

            ai_http_error_set_from_bytes(&http_error, NULL, status,
                                         response_bytes);
            g_task_return_error(data->task, g_steal_pointer(&http_error));
        }

        claude_list_models_data_free(data);
        return;
    }

    response_data = g_bytes_get_data(response_bytes, &response_len);

    /*
     * A 200 with an empty body: g_bytes_get_data() answers NULL for
     * zero-length bytes, and json_parser_load_from_data() asserts on a NULL
     * pointer -- a critical, and fatal under G_DEBUG=fatal-warnings.  An
     * empty document is a normal parse failure, so hand it one and let the
     * existing error path report it.
     */
    if (response_data == NULL)
    {
        response_data = "";
        response_len = 0;
    }
    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, response_data, response_len, &error))
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        claude_list_models_data_free(data);
        return;
    }

    /* {"data": [{"type": "model", "id": "claude-...", ...}, ...]} */
    root = ai_json_root_object(parser);
    arr = ai_json_get_array(root, "data");

    if (arr == NULL)
    {
        g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                                "Malformed model list response");
        claude_list_models_data_free(data);
        return;
    }

    n = json_array_get_length(arr);
    for (i = 0; i < n; i++)
    {
        JsonObject  *entry = ai_json_array_get_object(arr, i);
        const gchar *id = ai_json_get_string(entry, "id", NULL);

        if (id != NULL)
        {
            models = g_list_append(models, g_strdup(id));
        }
    }

    g_task_return_pointer(data->task, models, NULL);
    claude_list_models_data_free(data);
}

static void
ai_claude_client_list_models_async(
    AiProvider          *provider,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiClaudeClient *self = AI_CLAUDE_CLIENT(provider);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    AiConfig *config = ai_client_get_config(AI_CLIENT(self));
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    ClaudeListModelsData *data;
    GTask *task;

    task = g_task_new(provider, cancellable, callback, user_data);

    url = g_strconcat(ai_config_get_base_url(config, AI_PROVIDER_CLAUDE),
                      CLAUDE_MODELS_ENDPOINT, NULL);
    msg = ai_http_message_new("GET", url,
                              ai_client_http_credentials(AI_CLIENT(self)));
    klass->add_auth_headers(AI_CLIENT(self), msg);

    data = g_slice_new0(ClaudeListModelsData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);

    ai_http_read_bounded_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        ai_client_get_max_response_bytes(AI_CLIENT(self)),
        cancellable,
        on_claude_list_models_response,
        data);
}

static GList *
ai_claude_client_list_models_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_claude_client_provider_init(AiProviderInterface *iface)
{
    iface->get_provider_type = ai_claude_client_get_provider_type;
    iface->get_name = ai_claude_client_get_name;
    iface->get_default_model = ai_claude_client_get_default_model;
    iface->chat_async = ai_claude_client_chat_async;
    iface->chat_finish = ai_claude_client_chat_finish;
    iface->list_models_async = ai_claude_client_list_models_async;
    iface->list_models_finish = ai_claude_client_list_models_finish;
}

/*
 * AiStreamable interface implementation
 *
 * Claude uses Server-Sent Events (SSE) for streaming. Event types:
 * - message_start: Initial message structure with id, model, usage
 * - content_block_start: Start of a content block (text or tool_use)
 * - content_block_delta: Text delta or tool input delta
 * - content_block_stop: End of a content block
 * - message_delta: Final updates (stop_reason, usage)
 * - message_stop: End of message
 */

typedef struct
{
    AiClaudeClient  *client;
    GTask           *task;
    SoupMessage     *msg;
    GInputStream    *input_stream;
    GDataInputStream *data_stream;
    GCancellable    *cancellable;

    /* Response being built */
    AiResponse      *response;
    GString         *current_text;
    gchar           *current_tool_id;
    gchar           *current_tool_name;
    GString         *current_tool_input;

    /* SSE parsing state */
    gchar           *current_event_type;
    GString         *current_event_data;

    /* State tracking */
    gboolean         stream_started;
    gboolean         in_text_block;
    gboolean         in_tool_block;
    gboolean         message_done;   /* stop_reason or message_stop came */
} StreamAsyncData;

/*
 * Forgets the content block being assembled, if any: a block that is
 * stopped has been handed on already, and one that is not is dropped.
 */
static void
stream_clear_block(StreamAsyncData *data)
{
    if (data->current_text != NULL)
    {
        g_string_free(data->current_text, TRUE);
        data->current_text = NULL;
    }
    if (data->current_tool_input != NULL)
    {
        g_string_free(data->current_tool_input, TRUE);
        data->current_tool_input = NULL;
    }
    g_clear_pointer(&data->current_tool_id, g_free);
    g_clear_pointer(&data->current_tool_name, g_free);
    data->in_text_block = FALSE;
    data->in_tool_block = FALSE;
}

static void
stream_async_data_free(StreamAsyncData *data)
{
    g_clear_object(&data->task);
    g_clear_object(&data->client);
    g_clear_object(&data->msg);
    g_clear_object(&data->input_stream);
    g_clear_object(&data->data_stream);
    g_clear_object(&data->cancellable);
    g_clear_object(&data->response);

    if (data->current_text != NULL)
    {
        g_string_free(data->current_text, TRUE);
    }
    if (data->current_tool_input != NULL)
    {
        g_string_free(data->current_tool_input, TRUE);
    }
    if (data->current_event_data != NULL)
    {
        g_string_free(data->current_event_data, TRUE);
    }
    g_clear_pointer(&data->current_tool_id, g_free);
    g_clear_pointer(&data->current_tool_name, g_free);
    g_clear_pointer(&data->current_event_type, g_free);

    g_slice_free(StreamAsyncData, data);
}

/*
 * The response under construction.
 *
 * Created on demand rather than only by message_start: every branch of
 * process_stream_event() writes into it, and a stream whose
 * message_start is missing -- or whose `message` member is not an object,
 * which is what a type check turns from a critical into a NULL -- would
 * otherwise reach ai_response_get_usage(NULL) at message_stop.
 */
static AiResponse *
stream_response(StreamAsyncData *data)
{
    if (data->response == NULL)
    {
        data->response = ai_response_new("", "");
    }

    return data->response;
}

/*
 * Process a single SSE event from the stream.
 */
static void
process_stream_event(
    StreamAsyncData *data,
    const gchar     *event_type,
    const gchar     *event_data
){
    g_autoptr(JsonParser) parser = NULL;
    JsonNode *root;
    JsonObject *obj;
    g_autoptr(GError) error = NULL;

    if (event_data == NULL || event_data[0] == '\0')
    {
        return;
    }

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, event_data, -1, &error))
    {
        g_debug("Failed to parse SSE event: %s", error->message);
        return;
    }

    root = json_parser_get_root(parser);

    /*
     * A bare `null` payload parses fine and yields a NULL root, which
     * JSON_NODE_HOLDS_OBJECT() would dereference -- a critical, and fatal
     * under G_DEBUG=fatal-warnings. Server output is untrusted, so the NULL
     * check comes first.
     */
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
    {
        return;
    }

    obj = json_node_get_object(root);

    if (g_strcmp0(event_type, "message_start") == 0)
    {
        /*
         * Extract message info and create the response object.  Not
         * conditional on `message` being there: this event is the start
         * of the response whatever it carries, and leaving it NULL is
         * what made a malformed one abort five branches later.
         */
        {
            JsonObject *msg_obj = ai_json_get_object(obj, "message");
            const gchar *id = ai_json_get_string(msg_obj, "id", "");
            const gchar *model = ai_json_get_string(msg_obj, "model", "");
            JsonObject *usage_obj = ai_json_get_object(msg_obj, "usage");

            g_clear_object(&data->response);
            data->response = ai_response_new(id, model);

            /* Parse initial usage if present */
            if (usage_obj != NULL)
            {
                g_autoptr(AiUsage) usage = claude_read_usage(usage_obj, NULL);

                ai_response_set_usage(data->response, usage);
            }
        }

        /* Emit stream-start signal */
        if (!data->stream_started)
        {
            g_autoptr(AiEvent) event = ai_event_new(AI_EVENT_STREAM_START);

            data->stream_started = TRUE;
            g_signal_emit_by_name(data->client, "stream-start");
            ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
        }
    }
    else if (g_strcmp0(event_type, "content_block_start") == 0)
    {
        /*
         * Start of a new content block.  One that was never stopped is
         * dropped here: overwriting its state leaked it (VENTURE #913).
         */
        stream_clear_block(data);
        {
            JsonObject *block_obj = ai_json_get_object(obj, "content_block");
            const gchar *type = ai_json_get_string(block_obj, "type", "");

            if (g_strcmp0(type, "text") == 0)
            {
                data->in_text_block = TRUE;
                data->current_text = g_string_new("");
            }
            else if (g_strcmp0(type, "tool_use") == 0)
            {
                g_autoptr(AiToolUse) starting = NULL;
                g_autoptr(AiEvent) event = NULL;

                data->in_tool_block = TRUE;
                data->current_tool_id =
                    g_strdup(ai_json_get_string(block_obj, "id", ""));
                data->current_tool_name =
                    g_strdup(ai_json_get_string(block_obj, "name", ""));
                data->current_tool_input = g_string_new("");

                /*
                 * Announce the call now, with an empty input: the arguments
                 * arrive as input_json_delta fragments and a frontend should
                 * not have to wait for the last one to say what is running.
                 * A second TOOL_STARTED follows at content_block_stop with
                 * the assembled input; consumers key on the id and update.
                 */
                starting = ai_tool_use_new(data->current_tool_id,
                                           data->current_tool_name, NULL);
                event = ai_event_new_tool_started(starting);
                ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
            }
        }
    }
    else if (g_strcmp0(event_type, "content_block_delta") == 0)
    {
        /* Delta update to a content block */
        {
            JsonObject *delta_obj = ai_json_get_object(obj, "delta");
            const gchar *type = ai_json_get_string(delta_obj, "type", "");

            if (g_strcmp0(type, "text_delta") == 0)
            {
                const gchar *text = ai_json_get_string(delta_obj, "text", "");

                if (data->current_text != NULL)
                {
                    g_string_append(data->current_text, text);
                }

                /* Emit delta signal */
                g_signal_emit_by_name(data->client, "delta", text);

                {
                    g_autoptr(AiEvent) event = ai_event_new_text_delta(text);
                    ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
                }
            }
            else if (g_strcmp0(type, "thinking_delta") == 0)
            {
                /*
                 * Extended thinking was previously not decoded at all, so a
                 * reasoning model appeared to stall between tool calls. It
                 * is reported under its own kind: not part of the answer,
                 * but worth showing.
                 */
                const gchar *thinking =
                    ai_json_get_string(delta_obj, "thinking", "");

                if (thinking[0] != '\0')
                {
                    g_autoptr(AiEvent) event =
                        ai_event_new_thinking_delta(thinking);
                    ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
                }
            }
            else if (g_strcmp0(type, "input_json_delta") == 0)
            {
                const gchar *partial =
                    ai_json_get_string(delta_obj, "partial_json", "");

                if (data->current_tool_input != NULL)
                {
                    g_string_append(data->current_tool_input, partial);
                }

                if (partial[0] != '\0')
                {
                    g_autoptr(AiEvent) event = ai_event_new_tool_input_delta(
                        data->current_tool_id, partial);
                    ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
                }
            }
        }
    }
    else if (g_strcmp0(event_type, "content_block_stop") == 0)
    {
        /* End of a content block - add it to the response */
        if (data->in_text_block && data->current_text != NULL)
        {
            g_autoptr(AiTextContent) content = ai_text_content_new(data->current_text->str);
            ai_response_add_content_block(stream_response(data), (AiContentBlock *)g_steal_pointer(&content));

            g_string_free(data->current_text, TRUE);
            data->current_text = NULL;
            data->in_text_block = FALSE;
        }
        else if (data->in_tool_block && data->current_tool_input != NULL)
        {
            g_autoptr(AiToolUse) tool_use = ai_tool_use_new_from_json_string(
                data->current_tool_id,
                data->current_tool_name,
                data->current_tool_input->str);
            /*
             * Emit before stealing, which is what the note left here for a
             * long time said would be needed and never did.
             */
            {
                g_autoptr(AiEvent) event = ai_event_new_tool_started(tool_use);

                g_signal_emit_by_name(data->client, "tool-use", tool_use);
                ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
            }

            ai_response_add_content_block(stream_response(data), (AiContentBlock *)g_steal_pointer(&tool_use));

            g_string_free(data->current_tool_input, TRUE);
            data->current_tool_input = NULL;
            g_clear_pointer(&data->current_tool_id, g_free);
            g_clear_pointer(&data->current_tool_name, g_free);
            data->in_tool_block = FALSE;
        }
    }
    else if (g_strcmp0(event_type, "message_delta") == 0)
    {
        /* Final message updates */
        {
            JsonObject *delta_obj = ai_json_get_object(obj, "delta");
            const gchar *stop_reason =
                ai_json_get_string(delta_obj, "stop_reason", "");

            if (stop_reason[0] != '\0')
            {
                ai_response_set_stop_reason(stream_response(data),
                                            ai_stop_reason_from_string(stop_reason));
                data->message_done = TRUE;
            }
        }

        /* Update usage with final values */
        {
            JsonObject *usage_obj = ai_json_get_object(obj, "usage");

            if (usage_obj != NULL)
            {
                g_autoptr(AiUsage) usage = claude_read_usage(usage_obj,
                    ai_response_get_usage(stream_response(data)));

                ai_response_set_usage(data->response, usage);
            }
        }
    }
    else if (g_strcmp0(event_type, "message_stop") == 0)
    {
        /* End of message - emit stream-end signal */
        data->message_done = TRUE;
        {
            AiUsage *usage = ai_response_get_usage(stream_response(data));

            if (usage != NULL)
            {
                g_autoptr(AiEvent) event = ai_event_new_usage(usage, -1);
                ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
            }
        }

        {
            g_autoptr(AiEvent) event = ai_event_new(AI_EVENT_STREAM_END);
            ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
        }

        g_signal_emit_by_name(data->client, "stream-end", data->response);
    }
}

static void read_next_line(StreamAsyncData *data);

static void
on_line_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    StreamAsyncData *data = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = NULL;
    gsize length;

    (void)source;

    line = g_data_input_stream_read_line_finish(data->data_stream, result, &length, &error);

    if (error != NULL)
    {
        /* A cancelled read must still complete the task.  ai-glib calls
         * neither g_task_set_return_on_cancel nor
         * g_task_set_check_cancellable anywhere, so a handler that
         * returns without completing leaves the GTask pending for the
         * life of the process: the caller's callback never runs, an
         * AiConversation never clears :busy, and every later turn is
         * refused by a conversation that looks permanently in flight.
         *
         * Returning the G_IO_ERROR_CANCELLED is what the caller expects
         * -- g_task_return_error completes even on a cancelled
         * cancellable, and ai_*_finish reports the cancellation. */
        g_task_return_error(data->task, g_steal_pointer(&error));
        stream_async_data_free(data);
        return;
    }

    if (line == NULL)
    {
        /* EOF, and an answer only if the message said it had ended: a
         * stream cut before that holds a piece of one. */
        if (data->response != NULL && !data->message_done)
        {
            g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                                    "Stream ended before the answer was complete");
        }
        else if (data->response != NULL)
        {
            g_task_return_pointer(data->task, g_object_ref(data->response), g_object_unref);
        }
        else
        {
            g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                                    "Stream ended without a valid response");
        }

        stream_async_data_free(data);
        return;
    }

    /* Parse SSE format:
     * event: <event-type>
     * data: <json-data>
     * <blank line>
     */
    /*
     * A field's value follows its colon and at most one space, and the
     * data lines of one event are joined with a newline (the SSE spec, as
     * the OpenAI parser reads it).  `data:` with no space was ignored and
     * multi-line data was run together (VENTURE #913).
     */
    if (g_str_has_prefix(line, "event:"))
    {
        const gchar *value = line + 6;

        if (*value == ' ')
            value++;
        g_clear_pointer(&data->current_event_type, g_free);
        data->current_event_type = g_strdup(value);
    }
    else if (g_str_has_prefix(line, "data:"))
    {
        const gchar *value = line + 5;

        if (*value == ' ')
            value++;
        if (data->current_event_data == NULL)
        {
            data->current_event_data = g_string_new(value);
        }
        else
        {
            g_string_append_c(data->current_event_data, '\n');
            g_string_append(data->current_event_data, value);
        }
    }
    else if (length == 0 || line[0] == '\0')
    {
        /* Empty line marks end of event */
        if (data->current_event_data != NULL &&
            ai_http_error_set_from_event(&error, data->current_event_data->str))
        {
            g_task_return_error(data->task, g_steal_pointer(&error));
            stream_async_data_free(data);
            return;
        }
        if (data->current_event_type != NULL && data->current_event_data != NULL)
        {
            process_stream_event(data, data->current_event_type, data->current_event_data->str);
            {
                gsize used = 0;

                if (data->current_text != NULL)
                    used = data->current_text->len;
                if (data->current_tool_input != NULL &&
                    data->current_tool_input->len > used)
                    used = data->current_tool_input->len;
                if (!ai_http_collected_ok(AI_CLIENT(data->client), used, &error))
                {
                    g_task_return_error(data->task, g_steal_pointer(&error));
                    stream_async_data_free(data);
                    return;
                }
            }
        }

        g_clear_pointer(&data->current_event_type, g_free);
        if (data->current_event_data != NULL)
        {
            g_string_free(data->current_event_data, TRUE);
            data->current_event_data = NULL;
        }
    }

    /* Read next line */
    read_next_line(data);
}

static void
read_next_line(StreamAsyncData *data)
{
    g_data_input_stream_read_line_async(
        data->data_stream,
        G_PRIORITY_DEFAULT,
        data->cancellable,
        on_line_read,
        data);
}

static void
on_stream_ready(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    StreamAsyncData *data = user_data;
    g_autoptr(GError) error = NULL;

    data->input_stream = soup_session_send_finish(
        ai_client_get_soup_session(AI_CLIENT(data->client)),
        result,
        &error);
    ai_wire_http_stream(data->msg, &data->input_stream);

    if (data->input_stream == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        stream_async_data_free(data);
        return;
    }

    /* Check HTTP status */
    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(data->msg)))
    {
        ai_http_error_return_from_stream(data->task,
                                         soup_message_get_status(data->msg),
                                         data->msg, data->input_stream,
                                         data->cancellable);

        stream_async_data_free(data);
        return;
    }

    /* Wrap in a data input stream for line-by-line reading */
    {
        GInputStream *limited;

        limited = ai_http_limit_stream_new(
            data->input_stream,
            ai_client_get_max_response_bytes(AI_CLIENT(data->client)));
        data->data_stream = g_data_input_stream_new(limited);
        g_object_unref(limited);
    }
    g_data_input_stream_set_newline_type(data->data_stream, G_DATA_STREAM_NEWLINE_TYPE_ANY);

    /* Start reading lines */
    read_next_line(data);
}

/*
 * Build a streaming request: the same one, with "stream": true.  One
 * builder, or the cache marks of the two would part and each would miss
 * what the other had written.
 */
static JsonNode *
ai_claude_client_build_stream_request(
    AiClient    *client,
    GList       *messages,
    const gchar *system_prompt,
    gint         max_tokens,
    GList       *tools
){
    JsonNode *request = ai_claude_client_build_request(client, messages,
                                                       system_prompt, max_tokens,
                                                       tools);

    json_object_set_boolean_member(json_node_get_object(request), "stream", TRUE);
    return request;
}

static void
ai_claude_client_chat_stream_async(
    AiStreamable        *streamable,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiClaudeClient *self = AI_CLAUDE_CLIENT(streamable);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    g_autoptr(JsonNode) request_json = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *request_body = NULL;
    gsize request_len;
    StreamAsyncData *data;
    GTask *task;

    task = g_task_new(self, cancellable, callback, user_data);

    /* Build streaming request */
    request_json = ai_claude_client_build_stream_request(
        AI_CLIENT(self), messages, system_prompt, max_tokens, tools);

    if (request_json == NULL)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "Failed to build request");
        g_object_unref(task);
        return;
    }

    /* Serialize to JSON string */
    {
        g_autoptr(JsonGenerator) gen = json_generator_new();
        json_generator_set_root(gen, request_json);
        request_body = json_generator_to_data(gen, &request_len);
    }

    /* Get endpoint URL */
    url = klass->get_endpoint_url(AI_CLIENT(self));

    /* Create HTTP request */
    msg = ai_http_message_new("POST", url,
                              ai_client_http_credentials(AI_CLIENT(self)));
    soup_message_headers_append(soup_message_get_request_headers(msg),
                                "Content-Type", "application/json");
    soup_message_headers_append(soup_message_get_request_headers(msg),
                                "Accept", "text/event-stream");

    klass->add_auth_headers(AI_CLIENT(self), msg);

    {
        g_autoptr(GBytes) body_bytes =
            g_bytes_new_take(g_steal_pointer(&request_body), request_len);

        soup_message_set_request_body_from_bytes(msg, "application/json",
                                                 body_bytes);
        ai_wire_http_request(G_OBJECT(self), msg, body_bytes);
    }

    /* Set up callback data */
    data = g_slice_new0(StreamAsyncData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);
    data->cancellable = cancellable != NULL ? g_object_ref(cancellable) : NULL;
    data->stream_started = FALSE;
    data->in_text_block = FALSE;
    data->in_tool_block = FALSE;

    /* Send request - use send_async to get the input stream */
    ai_http_message_hold(msg);
    soup_session_send_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        G_PRIORITY_DEFAULT,
        cancellable,
        on_stream_ready,
        data);
}

static AiResponse *
ai_claude_client_chat_stream_finish(
    AiStreamable  *streamable,
    GAsyncResult  *result,
    GError       **error
){
    (void)streamable;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_claude_client_streamable_init(AiStreamableInterface *iface)
{
    iface->chat_stream_async = ai_claude_client_chat_stream_async;
    iface->chat_stream_finish = ai_claude_client_chat_stream_finish;
}

/*
 * Public API
 */

/**
 * ai_claude_client_new:
 *
 * Creates a new #AiClaudeClient using the default configuration.
 * The API key will be read from the ANTHROPIC_API_KEY environment variable.
 *
 * Returns: (transfer full): a new #AiClaudeClient
 */
AiClaudeClient *
ai_claude_client_new(void)
{
    g_autoptr(AiClaudeClient) self = g_object_new(AI_TYPE_CLAUDE_CLIENT, NULL);

    return (AiClaudeClient *)g_steal_pointer(&self);
}

/**
 * ai_claude_client_new_with_config:
 * @config: an #AiConfig
 *
 * Creates a new #AiClaudeClient with the specified configuration.
 *
 * Returns: (transfer full): a new #AiClaudeClient
 */
AiClaudeClient *
ai_claude_client_new_with_config(AiConfig *config)
{
    g_autoptr(AiClaudeClient) self = g_object_new(AI_TYPE_CLAUDE_CLIENT,
                                                   "config", config,
                                                   NULL);

    return (AiClaudeClient *)g_steal_pointer(&self);
}

/**
 * ai_claude_client_new_with_key:
 * @api_key: the Anthropic API key
 *
 * Creates a new #AiClaudeClient with the specified API key.
 *
 * Returns: (transfer full): a new #AiClaudeClient
 */
AiClaudeClient *
ai_claude_client_new_with_key(const gchar *api_key)
{
    g_autoptr(AiConfig) config = ai_config_new();

    ai_config_set_api_key(config, AI_PROVIDER_CLAUDE, api_key);

    return ai_claude_client_new_with_config(config);
}

/**
 * ai_claude_client_get_api_version:
 * @self: an #AiClaudeClient
 *
 * Gets the Anthropic API version being used.
 *
 * Returns: (transfer none): the API version string
 */
const gchar *
ai_claude_client_get_api_version(AiClaudeClient *self)
{
    g_return_val_if_fail(AI_IS_CLAUDE_CLIENT(self), NULL);

    return self->api_version;
}

/**
 * ai_claude_client_set_api_version:
 * @self: an #AiClaudeClient
 * @version: the API version string
 *
 * Sets the Anthropic API version to use.
 */
void
ai_claude_client_set_api_version(
    AiClaudeClient *self,
    const gchar    *version
){
    g_return_if_fail(AI_IS_CLAUDE_CLIENT(self));

    g_clear_pointer(&self->api_version, g_free);
    self->api_version = g_strdup(version);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_API_VERSION]);
}
