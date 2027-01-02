/*
 * ai-ollama-client.c - Ollama client (local)
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "providers/ai-ollama-client.h"
#include "core/ai-client-private.h"
#include "core/ai-wire-log-private.h"

#include <string.h>
#include "core/ai-json-util.h"
#include "providers/ai-openai-shared.h"
#include "core/ai-error.h"
#include "core/ai-http-error.h"
#include "core/ai-http-body-private.h"
#include "core/ai-event.h"
#include "core/ai-event-source.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-use.h"
#include "core/ai-embedder.h"
#include "core/ai-decider.h"
#include "providers/ai-embedding-shared.h"
#include "providers/ai-image-shared.h"
#include "providers/ai-systemone.h"
#include "core/ai-client-private.h"

#define OLLAMA_CHAT_ENDPOINT "/api/chat"
#define OLLAMA_TAGS_ENDPOINT "/api/tags"
#define OLLAMA_EMBED_ENDPOINT "/api/embed"

/*
 * Private structure for AiOllamaClient.
 */
struct _AiOllamaClient
{
    AiClient parent_instance;
    gchar *decision_model;
    guint decision_timeout_ms;
};

static void ai_ollama_client_provider_init(AiProviderInterface *iface);
static void ai_ollama_client_streamable_init(AiStreamableInterface *iface);
static void ai_ollama_client_embedder_init(AiEmbedderInterface *iface);
static void ai_ollama_client_decider_init(AiDeciderInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiOllamaClient, ai_ollama_client, AI_TYPE_CLIENT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                              ai_ollama_client_provider_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE,
                                              ai_ollama_client_streamable_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_EMBEDDER,
                                              ai_ollama_client_embedder_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_DECIDER,
                                              ai_ollama_client_decider_init))

enum
{
    PROP_DECISION_MODEL = 1,
    PROP_DECISION_TIMEOUT_MS
};

/*
 * ollama_add_think:
 *
 * Ollama's reasoning switch, `think`: gpt-oss takes a level ("low",
 * "medium", "high"); the other thinking models take a boolean, where low
 * means off and anything above means on.  Nothing is written unless an
 * effort was chosen and the model thinks at all, because Ollama refuses
 * `think` for a model that cannot.
 */
static void
ollama_add_think(
    JsonBuilder *builder,
    AiClient    *client,
    const gchar *model
){
    AiEffortLevel level;

    if (!ai_client_effort_for_request_internal(client, model, &level))
        return;

    json_builder_set_member_name(builder, "think");
    if (g_ascii_strncasecmp(model, "gpt-oss", 7) == 0 ||
        (strrchr(model, '/') != NULL &&
         g_ascii_strncasecmp(strrchr(model, '/') + 1, "gpt-oss", 7) == 0))
        json_builder_add_string_value(builder, ai_effort_level_to_string(level));
    else
        json_builder_add_boolean_value(builder, level > AI_EFFORT_LOW);
}

/*
 * Build Ollama API request.
 */
static JsonNode *
ai_ollama_client_build_request(
    AiClient    *client,
    GList       *messages,
    const gchar *system_prompt,
    gint         max_tokens,
    GList       *tools
){
    g_autoptr(JsonBuilder) builder = json_builder_new();
    const gchar *model;
    GList *l;

    model = ai_client_get_model(client);
    if (model == NULL)
    {
        model = AI_OLLAMA_DEFAULT_MODEL;
    }

    json_builder_begin_object(builder);

    /* Model */
    json_builder_set_member_name(builder, "model");
    json_builder_add_string_value(builder, model);

    /* Messages — Ollama's /api/chat is OpenAI-compatible for tools, so we
     * share the OpenAI serializer (role:"tool" results, tool_calls on
     * assistant messages). */
    json_builder_set_member_name(builder, "messages");
    json_builder_begin_array(builder);
    ai_openai_shared_serialize_messages_array(builder, messages, system_prompt, AI_OPENAI_SERIALIZE_ARGS_AS_OBJECT | AI_OPENAI_SERIALIZE_OLLAMA_IMAGES);
    json_builder_end_array(builder);

    /* Tools — Ollama accepts the OpenAI tool definition shape. */
    if (tools != NULL)
    {
        json_builder_set_member_name(builder, "tools");
        json_builder_begin_array(builder);

        for (l = tools; l != NULL; l = l->next)
        {
            AiTool *tool = l->data;
            g_autoptr(JsonNode) tool_node = ai_tool_to_json(tool, AI_PROVIDER_OPENAI);

            json_builder_add_value(builder, g_steal_pointer(&tool_node));
        }

        json_builder_end_array(builder);
    }

    ollama_add_think(builder, client, model);

    /* Disable streaming for sync requests */
    json_builder_set_member_name(builder, "stream");
    json_builder_add_boolean_value(builder, FALSE);

    /* Options */
    json_builder_set_member_name(builder, "options");
    json_builder_begin_object(builder);

    if (max_tokens > 0)
    {
        json_builder_set_member_name(builder, "num_predict");
        json_builder_add_int_value(builder, max_tokens);
    }

    {
        gdouble temp = ai_client_get_temperature(client);
        if (temp != 1.0)
        {
            json_builder_set_member_name(builder, "temperature");
            json_builder_add_double_value(builder, temp);
        }
    }

    json_builder_end_object(builder);

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/*
 * Parse Ollama response.
 */
static AiResponse *
ai_ollama_client_parse_response(
    AiClient  *client,
    JsonNode  *json,
    GError   **error
){
    JsonObject *obj;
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
     * Check for an error.  Presence, not shape: ollama spells this one
     * as a string, and a build that spells it as an object has still
     * said it failed.
     */
    if (ai_json_get_node(obj, "error") != NULL)
    {
        const gchar *err_msg = ai_json_get_string(obj, "error", "Unknown error");

        g_set_error(error, AI_ERROR, AI_ERROR_SERVER_ERROR, "%s", err_msg);
        return NULL;
    }

    response = ai_response_new("", ai_client_get_model(client));

    /* Parse done status */
    if (ai_json_get_boolean(obj, "done", FALSE))
    {
        const gchar *done_reason =
            ai_json_get_string(obj, "done_reason", "");

        if (g_strcmp0(done_reason, "length") == 0)
        {
            ai_response_set_stop_reason(response, AI_STOP_REASON_MAX_TOKENS);
        }
        else
        {
            ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
        }
    }

    /* Parse message */
    {
        JsonObject  *message = ai_json_get_object(obj, "message");
        const gchar *content = ai_json_get_string(message, "content", "");

        if (content[0] != '\0')
        {
            g_autoptr(AiTextContent) text_content = ai_text_content_new(content);
            ai_response_add_content_block(response, (AiContentBlock *)g_steal_pointer(&text_content));
        }

        /* Tool calls — Ollama returns them in the same shape as OpenAI,
         * except `arguments` arrives as a parsed JSON object rather than
         * a string. Handle both shapes. */
        {
            JsonArray *tool_calls = ai_json_get_array(message, "tool_calls");
            guint len = tool_calls != NULL ? json_array_get_length(tool_calls) : 0;
            guint i;
            static guint synthetic_id_counter = 0;

            for (i = 0; i < len; i++)
            {
                JsonObject *tc = ai_json_array_get_object(tool_calls, i);
                const gchar *tc_id = ai_json_get_string(tc, "id", NULL);
                JsonObject *func = ai_json_get_object(tc, "function");
                JsonNode *args_node;
                const gchar *name;
                g_autoptr(AiToolUse) tool_use = NULL;
                g_autofree gchar *synthetic_id = NULL;

                if (func == NULL)
                {
                    continue;
                }

                name = ai_json_get_string(func, "name", "");
                args_node = ai_json_get_node(func, "arguments");

                if (tc_id == NULL || tc_id[0] == '\0')
                {
                    synthetic_id = g_strdup_printf("call_ollama_%u",
                                                    ++synthetic_id_counter);
                    tc_id = synthetic_id;
                }

                if (args_node == NULL)
                {
                    tool_use = ai_tool_use_new(tc_id, name, NULL);
                }
                else if (JSON_NODE_HOLDS_VALUE(args_node))
                {
                    const gchar *args_str = json_node_get_string(args_node);
                    tool_use = ai_tool_use_new_from_json_string(
                        tc_id, name, args_str);
                }
                else
                {
                    tool_use = ai_tool_use_new(tc_id, name, args_node);
                }

                ai_response_add_content_block(response,
                    (AiContentBlock *)g_steal_pointer(&tool_use));
            }

            if (len > 0)
            {
                ai_response_set_stop_reason(response, AI_STOP_REASON_TOOL_USE);
            }
        }
    }

    /* Parse usage */
    {
        gint prompt_tokens = (gint)ai_json_get_int(obj, "prompt_eval_count", 0);
        gint output_tokens = (gint)ai_json_get_int(obj, "eval_count", 0);

        if (prompt_tokens > 0 || output_tokens > 0)
        {
            g_autoptr(AiUsage) usage = ai_usage_new(prompt_tokens, output_tokens);
            ai_response_set_usage(response, usage);
        }
    }

    return (AiResponse *)g_steal_pointer(&response);
}

static gchar *
ai_ollama_client_get_endpoint_url(AiClient *client)
{
    AiConfig *config = ai_client_get_config(client);
    const gchar *base_url = ai_config_get_base_url(config, AI_PROVIDER_OLLAMA);

    return g_strconcat(base_url, OLLAMA_CHAT_ENDPOINT, NULL);
}

static void
ai_ollama_client_add_auth_headers(
    AiClient    *client,
    SoupMessage *msg
){
    /* Ollama doesn't require authentication */
    (void)client;
    (void)msg;
}

static void
ai_ollama_client_finalize(GObject *object)
{
    AiOllamaClient *self = AI_OLLAMA_CLIENT(object);

    g_free(self->decision_model);
    G_OBJECT_CLASS(ai_ollama_client_parent_class)->finalize(object);
}

static void
ai_ollama_client_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
    AiOllamaClient *self = AI_OLLAMA_CLIENT(object);

    switch (prop_id)
    {
        case PROP_DECISION_MODEL:
            g_value_set_string(value, self->decision_model);
            break;
        case PROP_DECISION_TIMEOUT_MS:
            g_value_set_uint(value, self->decision_timeout_ms);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_ollama_client_set_property(GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
    AiOllamaClient *self = AI_OLLAMA_CLIENT(object);

    switch (prop_id)
    {
        case PROP_DECISION_MODEL:
            g_free(self->decision_model);
            self->decision_model = g_value_dup_string(value);
            break;
        case PROP_DECISION_TIMEOUT_MS:
            self->decision_timeout_ms = g_value_get_uint(value);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_ollama_client_class_init(AiOllamaClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    AiClientClass *client_class = AI_CLIENT_CLASS(klass);

    object_class->finalize = ai_ollama_client_finalize;
    object_class->get_property = ai_ollama_client_get_property;
    object_class->set_property = ai_ollama_client_set_property;
    client_class->build_request = ai_ollama_client_build_request;
    client_class->parse_response = ai_ollama_client_parse_response;
    client_class->get_endpoint_url = ai_ollama_client_get_endpoint_url;
    client_class->add_auth_headers = ai_ollama_client_add_auth_headers;

    /**
     * AiOllamaClient:decision-model:
     *
     * Model for AiDecider. Independent of the chat model. Defaults to tev1.
     */
    g_object_class_install_property(object_class, PROP_DECISION_MODEL,
        g_param_spec_string("decision-model", NULL, NULL,
            AI_OLLAMA_MODEL_TEV1, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
    /**
     * AiOllamaClient:decision-timeout-ms:
     *
     * Whole-operation deadline for a decision, in milliseconds.
     */
    g_object_class_install_property(object_class, PROP_DECISION_TIMEOUT_MS,
        g_param_spec_uint("decision-timeout-ms", NULL, NULL,
            1, G_MAXUINT, 30000, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
}

static void
ai_ollama_client_init(AiOllamaClient *self)
{
    self->decision_model = g_strdup(AI_OLLAMA_MODEL_TEV1);
    self->decision_timeout_ms = 30000;
    ai_client_set_model(AI_CLIENT(self), AI_OLLAMA_DEFAULT_MODEL);
}

static void
ollama_decide_async(AiDecider *decider, AiDecisionRequest *request,
    GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
    AiOllamaClient *self = AI_OLLAMA_CLIENT(decider);
    AiConfig *config = ai_client_get_config(AI_CLIENT(self));
    AiSystemOneTarget target;

    target.kind = AI_SYSTEMONE_OLLAMA;
    target.base_url = ai_config_get_base_url(config, AI_PROVIDER_OLLAMA);
    target.model = self->decision_model;
    target.api_key = ai_config_get_api_key(config, AI_PROVIDER_OLLAMA);
    target.timeout_ms = self->decision_timeout_ms;
    target.long_context = FALSE;
    ai_systemone_decide_async(G_OBJECT(self), &target, request, cancellable,
        callback, user_data, ollama_decide_async);
}

static AiDecisionResponse *
ollama_decide_finish(AiDecider *self, GAsyncResult *result, GError **error)
{
    return ai_systemone_decide_finish(G_OBJECT(self), result, ollama_decide_async, error);
}

static void
ai_ollama_client_decider_init(AiDeciderInterface *iface)
{
    iface->decide_async = ollama_decide_async;
    iface->decide_finish = ollama_decide_finish;
}

/*
 * AiProvider interface
 */

static AiProviderType
ai_ollama_client_get_provider_type(AiProvider *provider)
{
    (void)provider;
    return AI_PROVIDER_OLLAMA;
}

static const gchar *
ai_ollama_client_get_name(AiProvider *provider)
{
    (void)provider;
    return "Ollama";
}

static const gchar *
ai_ollama_client_get_default_model(AiProvider *provider)
{
    (void)provider;
    return AI_OLLAMA_DEFAULT_MODEL;
}

/*
 * Async chat completion callback data.
 */
typedef struct
{
    AiOllamaClient *client;
    GTask          *task;
    SoupMessage    *msg;
} OllamaChatAsyncData;

static void
ollama_chat_async_data_free(OllamaChatAsyncData *data)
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
    g_slice_free(OllamaChatAsyncData, data);
}

static void
on_ollama_chat_response(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    OllamaChatAsyncData *data = user_data;
    g_autoptr(GBytes) response_bytes = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = NULL;
    SoupMessage *msg = data->msg;
    const gchar *response_data;
    gsize response_len;
    JsonNode *response_json;
    AiClientClass *klass;
    AiResponse *response;

    (void)source;

    response_bytes = ai_http_read_bounded_finish(result, &error);
    ai_wire_http_response(data->msg, response_bytes);

    if (response_bytes == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        ollama_chat_async_data_free(data);
        return;
    }

    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(msg)))
    {
        guint status = soup_message_get_status(msg);

        {
            GError *http_error = NULL;

            ai_http_error_set_from_bytes(&http_error, NULL, status,
                                         response_bytes);
            g_task_return_error(data->task, g_steal_pointer(&http_error));
        }

        ollama_chat_async_data_free(data);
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
        ollama_chat_async_data_free(data);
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

    ollama_chat_async_data_free(data);
}

static void
ai_ollama_client_chat_async(
    AiProvider          *provider,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiOllamaClient *self = AI_OLLAMA_CLIENT(provider);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    g_autoptr(JsonNode) request_json = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *request_body = NULL;
    OllamaChatAsyncData *data;
    GTask *task;

    task = g_task_new(self, cancellable, callback, user_data);

    request_json = klass->build_request(AI_CLIENT(self), messages, system_prompt,
                                        max_tokens, tools);
    if (request_json == NULL)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "Failed to build request");
        g_object_unref(task);
        return;
    }

    {
        g_autoptr(JsonGenerator) gen = json_generator_new();
        json_generator_set_root(gen, request_json);
        request_body = json_generator_to_data(gen, NULL);
    }

    url = klass->get_endpoint_url(AI_CLIENT(self));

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

    data = g_slice_new0(OllamaChatAsyncData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);

    ai_http_read_bounded_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        ai_client_get_max_response_bytes(AI_CLIENT(self)),
        cancellable,
        on_ollama_chat_response,
        data);
}

static AiResponse *
ai_ollama_client_chat_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct
{
    AiOllamaClient *client;
    GTask          *task;
    SoupMessage    *msg;
} OllamaListModelsData;

static void
ollama_list_models_data_free(OllamaListModelsData *data)
{
    g_clear_object(&data->client);
    g_clear_object(&data->task);
    g_clear_object(&data->msg);
    g_slice_free(OllamaListModelsData, data);
}

static void
on_ollama_list_models_response(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    OllamaListModelsData *data = user_data;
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
        ollama_list_models_data_free(data);
        return;
    }

    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(data->msg)))
    {
        g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_NETWORK_ERROR,
                                "Model listing failed (HTTP %u)",
                                soup_message_get_status(data->msg));
        ollama_list_models_data_free(data);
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
        ollama_list_models_data_free(data);
        return;
    }

    /* /api/tags: {"models": [{"name": "llama3.2:latest", ...}, ...]} */
    root = ai_json_root_object(parser);
    arr = ai_json_get_array(root, "models");

    if (arr == NULL)
    {
        g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                                "Malformed model list response");
        ollama_list_models_data_free(data);
        return;
    }

    n = json_array_get_length(arr);
    for (i = 0; i < n; i++)
    {
        JsonObject *entry = ai_json_array_get_object(arr, i);

        if (ai_json_get_string(entry, "name", NULL) != NULL)
        {
            models = g_list_append(models,
                g_strdup(ai_json_get_string(entry, "name", "")));
        }
    }

    g_task_return_pointer(data->task, models, NULL);
    ollama_list_models_data_free(data);
}

static void
ai_ollama_client_list_models_async(
    AiProvider          *provider,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiOllamaClient *self = AI_OLLAMA_CLIENT(provider);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    AiConfig *config = ai_client_get_config(AI_CLIENT(self));
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    OllamaListModelsData *data;
    GTask *task;

    task = g_task_new(provider, cancellable, callback, user_data);

    /* Query the local Ollama daemon for what is actually pulled. */
    url = g_strconcat(ai_config_get_base_url(config, AI_PROVIDER_OLLAMA),
                      OLLAMA_TAGS_ENDPOINT, NULL);
    msg = ai_http_message_new("GET", url,
                              ai_client_http_credentials(AI_CLIENT(self)));
    klass->add_auth_headers(AI_CLIENT(self), msg);

    data = g_slice_new0(OllamaListModelsData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);

    ai_http_read_bounded_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        ai_client_get_max_response_bytes(AI_CLIENT(self)),
        cancellable,
        on_ollama_list_models_response,
        data);
}

static GList *
ai_ollama_client_list_models_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_ollama_client_provider_init(AiProviderInterface *iface)
{
    iface->get_provider_type = ai_ollama_client_get_provider_type;
    iface->get_name = ai_ollama_client_get_name;
    iface->get_default_model = ai_ollama_client_get_default_model;
    iface->chat_async = ai_ollama_client_chat_async;
    iface->chat_finish = ai_ollama_client_chat_finish;
    iface->list_models_async = ai_ollama_client_list_models_async;
    iface->list_models_finish = ai_ollama_client_list_models_finish;
}

/*
 * AiStreamable interface implementation
 *
 * Ollama uses NDJSON (newline-delimited JSON) streaming.
 * Each line is a complete JSON object with message.content delta.
 * Last message has done: true
 */

typedef struct
{
    AiOllamaClient   *client;
    GTask            *task;
    SoupMessage      *msg;
    GInputStream     *input_stream;
    GDataInputStream *data_stream;
    GCancellable     *cancellable;

    AiResponse       *response;
    GString          *current_text;
    GPtrArray        *tool_uses;  /* AiToolUse, in arrival order */

    gboolean          stream_started;
    gboolean          done;
} OllamaStreamData;

static void
ollama_stream_data_free(OllamaStreamData *data)
{
    g_clear_object(&data->task);
    g_clear_object(&data->client);
    g_clear_object(&data->msg);
    g_clear_object(&data->input_stream);
    g_clear_object(&data->data_stream);
    g_clear_object(&data->cancellable);
    g_clear_object(&data->response);
    g_clear_pointer(&data->tool_uses, g_ptr_array_unref);

    if (data->current_text != NULL)
    {
        g_string_free(data->current_text, TRUE);
    }

    g_slice_free(OllamaStreamData, data);
}

/*
 * Tool calls can arrive in any chunk. Current Ollama sends them in a chunk
 * of their own and then ends the stream with an empty `done` message;
 * older builds put them on the final message. Reading only the final one
 * lost the call outright: the turn ended with neither text nor a tool, and
 * a voice caller heard nothing at all. An id seen twice is kept once.
 */
static void
ollama_collect_tool_calls(
    OllamaStreamData *data,
    JsonObject       *message
){
    static guint synthetic_id_counter = 0;
    JsonArray *tool_calls = ai_json_get_array(message, "tool_calls");
    guint len = tool_calls != NULL ? json_array_get_length(tool_calls) : 0;
    guint i;

    for (i = 0; i < len; i++)
    {
        JsonObject *tc = ai_json_array_get_object(tool_calls, i);
        const gchar *tc_id = ai_json_get_string(tc, "id", NULL);
        JsonObject *func = ai_json_get_object(tc, "function");
        JsonNode *args_node;
        const gchar *name;
        AiToolUse *tool_use;
        g_autofree gchar *synthetic_id = NULL;
        guint j;
        gboolean seen = FALSE;

        if (func == NULL)
        {
            continue;
        }

        if (tc_id != NULL && tc_id[0] != '\0')
        {
            for (j = 0; j < data->tool_uses->len && !seen; j++)
            {
                seen = g_strcmp0(ai_tool_use_get_id(
                    g_ptr_array_index(data->tool_uses, j)), tc_id) == 0;
            }

            if (seen)
            {
                continue;
            }
        }

        name = ai_json_get_string(func, "name", "");
        args_node = ai_json_get_node(func, "arguments");

        if (tc_id == NULL || tc_id[0] == '\0')
        {
            synthetic_id = g_strdup_printf("call_ollama_%u", ++synthetic_id_counter);
            tc_id = synthetic_id;
        }

        if (args_node == NULL)
        {
            tool_use = ai_tool_use_new(tc_id, name, NULL);
        }
        else if (JSON_NODE_HOLDS_VALUE(args_node))
        {
            tool_use = ai_tool_use_new_from_json_string(
                tc_id, name, json_node_get_string(args_node));
        }
        else
        {
            tool_use = ai_tool_use_new(tc_id, name, args_node);
        }

        g_ptr_array_add(data->tool_uses, tool_use);
    }
}

static void
ollama_process_stream_chunk(
    OllamaStreamData *data,
    const gchar      *json_str
){
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *root;
    JsonObject *obj;

    if (json_str == NULL || json_str[0] == '\0')
    {
        return;
    }

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, json_str, -1, &error))
    {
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

    if (!data->stream_started)
    {
        const gchar *model = ai_json_get_string(obj, "model", "");

        data->response = ai_response_new("", model);
        data->current_text = g_string_new("");
        data->tool_uses = g_ptr_array_new_with_free_func(g_object_unref);
        data->stream_started = TRUE;

        g_signal_emit_by_name(data->client, "stream-start");
        {
            g_autoptr(AiEvent) event = ai_event_new(AI_EVENT_STREAM_START);
            ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
        }
    }

    /* Parse message content delta */
    {
        JsonObject  *message = ai_json_get_object(obj, "message");
        const gchar *content = ai_json_get_string(message, "content", "");

        ollama_collect_tool_calls(data, message);

        if (content[0] != '\0')
        {
            g_string_append(data->current_text, content);
            g_signal_emit_by_name(data->client, "delta", content);
            {
                g_autoptr(AiEvent) event = ai_event_new_text_delta(content);
                ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
            }
        }
    }

    /* Check if done */
    if (ai_json_get_boolean(obj, "done", FALSE))
    {
        const gchar *done_reason =
            ai_json_get_string(obj, "done_reason", "");
        gboolean tool_use_present = FALSE;

        data->done = TRUE;
        if (g_strcmp0(done_reason, "length") == 0)
        {
            ai_response_set_stop_reason(data->response, AI_STOP_REASON_MAX_TOKENS);
        }
        else
        {
            ai_response_set_stop_reason(data->response, AI_STOP_REASON_END_TURN);
        }

        /* Parse usage from final message */
        {
            gint prompt_tokens = (gint)ai_json_get_int(obj, "prompt_eval_count", 0);
            gint output_tokens = (gint)ai_json_get_int(obj, "eval_count", 0);

            if (prompt_tokens > 0 || output_tokens > 0)
            {
                g_autoptr(AiUsage) usage = ai_usage_new(prompt_tokens, output_tokens);
                ai_response_set_usage(data->response, usage);
            }
        }

        /* Finalize response: text content first */
        if (data->current_text != NULL && data->current_text->len > 0)
        {
            g_autoptr(AiTextContent) text_content = ai_text_content_new(data->current_text->str);
            ai_response_add_content_block(data->response, (AiContentBlock *)g_steal_pointer(&text_content));
        }

        /* Then every tool call the stream carried, in arrival order */
        {
            guint i;

            for (i = 0; i < data->tool_uses->len; i++)
            {
                ai_response_add_content_block(data->response,
                    g_object_ref(g_ptr_array_index(data->tool_uses, i)));
                tool_use_present = TRUE;
            }

            if (tool_use_present)
            {
                ai_response_set_stop_reason(data->response, AI_STOP_REASON_TOOL_USE);
            }
        }

        {
            AiUsage *final_usage = ai_response_get_usage(data->response);
        
            if (final_usage != NULL)
            {
                g_autoptr(AiEvent) event = ai_event_new_usage(final_usage, -1);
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

static void ollama_read_next_line(OllamaStreamData *data);

static void
on_ollama_line_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    OllamaStreamData *data = user_data;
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
        ollama_stream_data_free(data);
        return;
    }

    if (line == NULL)
    {
        /* The line with "done" is what completes an answer; without it the
         * stream was cut, and the text so far is only a piece of one. */
        if (data->response != NULL && !data->done)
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
                                    "Stream ended without valid response");
        }
        ollama_stream_data_free(data);
        return;
    }

    /* Ollama uses NDJSON - each line is a complete JSON object */
    if (length > 0)
    {
        if (ai_http_error_set_from_event(&error, line))
        {
            g_task_return_error(data->task, g_steal_pointer(&error));
            ollama_stream_data_free(data);
            return;
        }
        ollama_process_stream_chunk(data, line);
        if (!ai_http_collected_ok(AI_CLIENT(data->client),
                                  data->current_text != NULL
                                  ? data->current_text->len : 0,
                                  &error))
        {
            g_task_return_error(data->task, g_steal_pointer(&error));
            ollama_stream_data_free(data);
            return;
        }
    }

    ollama_read_next_line(data);
}

static void
ollama_read_next_line(OllamaStreamData *data)
{
    g_data_input_stream_read_line_async(
        data->data_stream,
        G_PRIORITY_DEFAULT,
        data->cancellable,
        on_ollama_line_read,
        data);
}

static void
on_ollama_stream_ready(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    OllamaStreamData *data = user_data;
    g_autoptr(GError) error = NULL;

    data->input_stream = soup_session_send_finish(
        ai_client_get_soup_session(AI_CLIENT(data->client)),
        result,
        &error);
    ai_wire_http_stream(data->msg, &data->input_stream);

    if (data->input_stream == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        ollama_stream_data_free(data);
        return;
    }

    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(data->msg)))
    {
        ai_http_error_return_from_stream(data->task,
                                         soup_message_get_status(data->msg),
                                         data->msg, data->input_stream,
                                         data->cancellable);
        ollama_stream_data_free(data);
        return;
    }

    {
        GInputStream *limited;

        limited = ai_http_limit_stream_new(
            data->input_stream,
            ai_client_get_max_response_bytes(AI_CLIENT(data->client)));
        data->data_stream = g_data_input_stream_new(limited);
        g_object_unref(limited);
    }
    g_data_input_stream_set_newline_type(data->data_stream, G_DATA_STREAM_NEWLINE_TYPE_ANY);

    ollama_read_next_line(data);
}

static JsonNode *
ai_ollama_client_build_stream_request(
    AiClient    *client,
    GList       *messages,
    const gchar *system_prompt,
    gint         max_tokens,
    GList       *tools
){
    g_autoptr(JsonBuilder) builder = json_builder_new();
    const gchar *model;
    GList *l;

    model = ai_client_get_model(client);
    if (model == NULL)
    {
        model = AI_OLLAMA_DEFAULT_MODEL;
    }

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "model");
    json_builder_add_string_value(builder, model);

    json_builder_set_member_name(builder, "messages");
    json_builder_begin_array(builder);
    ai_openai_shared_serialize_messages_array(builder, messages, system_prompt, AI_OPENAI_SERIALIZE_ARGS_AS_OBJECT | AI_OPENAI_SERIALIZE_OLLAMA_IMAGES);
    json_builder_end_array(builder);

    if (tools != NULL)
    {
        json_builder_set_member_name(builder, "tools");
        json_builder_begin_array(builder);

        for (l = tools; l != NULL; l = l->next)
        {
            AiTool *tool = l->data;
            g_autoptr(JsonNode) tool_node = ai_tool_to_json(tool, AI_PROVIDER_OPENAI);

            json_builder_add_value(builder, g_steal_pointer(&tool_node));
        }

        json_builder_end_array(builder);
    }

    ollama_add_think(builder, client, model);

    /* Enable streaming */
    json_builder_set_member_name(builder, "stream");
    json_builder_add_boolean_value(builder, TRUE);

    /* Options */
    json_builder_set_member_name(builder, "options");
    json_builder_begin_object(builder);

    if (max_tokens > 0)
    {
        json_builder_set_member_name(builder, "num_predict");
        json_builder_add_int_value(builder, max_tokens);
    }

    {
        gdouble temp = ai_client_get_temperature(client);
        if (temp != 1.0)
        {
            json_builder_set_member_name(builder, "temperature");
            json_builder_add_double_value(builder, temp);
        }
    }

    json_builder_end_object(builder);

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

static void
ai_ollama_client_chat_stream_async(
    AiStreamable        *streamable,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiOllamaClient *self = AI_OLLAMA_CLIENT(streamable);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    g_autoptr(JsonNode) request_json = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *request_body = NULL;
    gsize request_len;
    OllamaStreamData *data;
    GTask *task;

    task = g_task_new(self, cancellable, callback, user_data);

    request_json = ai_ollama_client_build_stream_request(
        AI_CLIENT(self), messages, system_prompt, max_tokens, tools);

    if (request_json == NULL)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "Failed to build request");
        g_object_unref(task);
        return;
    }

    {
        g_autoptr(JsonGenerator) gen = json_generator_new();
        json_generator_set_root(gen, request_json);
        request_body = json_generator_to_data(gen, &request_len);
    }

    url = klass->get_endpoint_url(AI_CLIENT(self));

    msg = ai_http_message_new("POST", url,
                              ai_client_http_credentials(AI_CLIENT(self)));
    soup_message_headers_append(soup_message_get_request_headers(msg),
                                "Content-Type", "application/json");

    {
        g_autoptr(GBytes) body_bytes =
            g_bytes_new_take(g_steal_pointer(&request_body), request_len);

        soup_message_set_request_body_from_bytes(msg, "application/json",
                                                 body_bytes);
        ai_wire_http_request(G_OBJECT(self), msg, body_bytes);
    }

    data = g_slice_new0(OllamaStreamData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);
    data->cancellable = cancellable != NULL ? g_object_ref(cancellable) : NULL;
    data->stream_started = FALSE;

    ai_http_message_hold(msg);
    soup_session_send_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        G_PRIORITY_DEFAULT,
        cancellable,
        on_ollama_stream_ready,
        data);
}

static AiResponse *
ai_ollama_client_chat_stream_finish(
    AiStreamable  *streamable,
    GAsyncResult  *result,
    GError       **error
){
    (void)streamable;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_ollama_client_streamable_init(AiStreamableInterface *iface)
{
    iface->chat_stream_async = ai_ollama_client_chat_stream_async;
    iface->chat_stream_finish = ai_ollama_client_chat_stream_finish;
}

/*
 * Public API
 */

AiOllamaClient *
ai_ollama_client_new(void)
{
    g_autoptr(AiOllamaClient) self = g_object_new(AI_TYPE_OLLAMA_CLIENT, NULL);

    return (AiOllamaClient *)g_steal_pointer(&self);
}

AiOllamaClient *
ai_ollama_client_new_with_config(AiConfig *config)
{
    g_autoptr(AiOllamaClient) self = g_object_new(AI_TYPE_OLLAMA_CLIENT,
                                                   "config", config,
                                                   NULL);

    return (AiOllamaClient *)g_steal_pointer(&self);
}

AiOllamaClient *
ai_ollama_client_new_with_host(const gchar *host)
{
    g_autoptr(AiConfig) config = ai_config_new();

    ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, host);

    return ai_ollama_client_new_with_config(config);
}

/*
 * Embeddings
 *
 * ollama serves these from /api/embed with its own response shape. Which
 * models a given host actually has is a property of that host rather than
 * of this library, so the table below lists the ones worth naming a default
 * from and nothing here refuses a model it does not recognise -- an
 * unlisted model is passed through and the server decides.
 */

static const AiEmbeddingModelInfo ollama_embedding_models[] = {
    {
        AI_OLLAMA_MODEL_NOMIC_EMBED,
        768,
        8192,
        TRUE,
        "Runs locally; 768 dimensions. A good default when the corpus "
        "should not leave the machine."
    },
    {
        "mxbai-embed-large",
        1024,
        2048,
        TRUE,
        "1024 dimensions; larger and slower than nomic-embed-text."
    },
    {
        "all-minilm",
        384,
        1024,
        TRUE,
        "384 dimensions. Small and quick, and noticeably weaker."
    }
};

typedef struct
{
    GTask *task;
    gchar *model;
    gsize  expected;
} OllamaEmbedData;

static void
ollama_embed_data_free(OllamaEmbedData *data)
{
    g_clear_pointer(&data->model, g_free);
    g_slice_free(OllamaEmbedData, data);
}

static void
on_ollama_embed_response(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    OllamaEmbedData *data = user_data;
    g_autoptr(GTask) task = data->task;
    g_autoptr(GBytes) body = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = NULL;
    AiEmbedding *embedding;
    const gchar *text;
    gsize length = 0;

    (void)source;

    body = ai_image_shared_send_finish(result, &error);

    if (NULL == body)
    {
        g_task_return_error(task, g_steal_pointer(&error));
        ollama_embed_data_free(data);
        return;
    }

    text = g_bytes_get_data(body, &length);
    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, text, (gssize)length, &error))
    {
        g_task_return_error(task, g_steal_pointer(&error));
        ollama_embed_data_free(data);
        return;
    }

    embedding = ai_embedding_shared_parse(AI_EMBEDDING_WIRE_OLLAMA,
                                          json_parser_get_root(parser),
                                          data->model, data->expected,
                                          &error);

    if (NULL == embedding)
        g_task_return_error(task, g_steal_pointer(&error));
    else
        g_task_return_pointer(task, embedding,
                              (GDestroyNotify)ai_embedding_unref);

    ollama_embed_data_free(data);
}

static void
ai_ollama_client_embed_async(
    AiEmbedder          *embedder,
    const gchar *const  *texts,
    const gchar         *model,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiOllamaClient *self = AI_OLLAMA_CLIENT(embedder);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    g_autoptr(SoupMessage) msg = NULL;
    g_autoptr(JsonNode) request_json = NULL;
    g_autoptr(GBytes) body_bytes = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *request_body = NULL;
    OllamaEmbedData *data;
    AiConfig *config;
    const gchar *base_url;
    gsize request_len = 0;
    gsize count = 0;
    GTask *task;

    task = g_task_new(self, cancellable, callback, user_data);

    if (NULL == model)
        model = AI_OLLAMA_MODEL_NOMIC_EMBED;

    while (NULL != texts[count])
        count++;

    if (0 == count)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "There is nothing to embed");
        g_object_unref(task);
        return;
    }

    config = ai_client_get_config(AI_CLIENT(self));
    base_url = ai_config_get_base_url(config, AI_PROVIDER_OLLAMA);

    request_json = ai_embedding_shared_build_request(texts, model);

    {
        g_autoptr(JsonGenerator) gen = json_generator_new();

        json_generator_set_root(gen, request_json);
        request_body = json_generator_to_data(gen, &request_len);
    }

    url = g_strconcat(base_url, OLLAMA_EMBED_ENDPOINT, NULL);
    msg = ai_http_message_new("POST", url,
                              ai_client_http_credentials(AI_CLIENT(self)));

    if (NULL == msg)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "Invalid Ollama base URL: %s", base_url);
        g_object_unref(task);
        return;
    }

    body_bytes = g_bytes_new_take(g_steal_pointer(&request_body), request_len);
    soup_message_set_request_body_from_bytes(msg, "application/json",
                                             body_bytes);

    klass->add_auth_headers(AI_CLIENT(self), msg);

    data = g_slice_new0(OllamaEmbedData);
    data->task = task;
    data->model = g_strdup(model);
    data->expected = count;

    /*
     * The sender is shared with image generation rather than duplicated.
     * Its name says "image" because that is what first needed retry with
     * backoff and a replayable body, but nothing in it is image-specific,
     * and a second copy would be a second place for the 429 handling to
     * drift.
     */
    ai_image_shared_send_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        body_bytes,
        ai_config_get_max_retries(config),
        cancellable,
        on_ollama_embed_response,
        data);
}

static AiEmbedding *
ai_ollama_client_embed_finish(
    AiEmbedder    *embedder,
    GAsyncResult  *result,
    GError       **error
){
    (void)embedder;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static const gchar *
ai_ollama_client_get_default_embedding_model(AiEmbedder *embedder)
{
    (void)embedder;
    return AI_OLLAMA_MODEL_NOMIC_EMBED;
}

static GList *
ai_ollama_client_list_embedding_models(AiEmbedder *embedder)
{
    GList *out = NULL;
    gsize i;

    (void)embedder;

    for (i = G_N_ELEMENTS(ollama_embedding_models); i > 0; i--)
        out = g_list_prepend(out,
            (gpointer)&ollama_embedding_models[i - 1]);

    return out;
}

static void
ai_ollama_client_embedder_init(AiEmbedderInterface *iface)
{
    iface->embed_async = ai_ollama_client_embed_async;
    iface->embed_finish = ai_ollama_client_embed_finish;
    iface->get_default_embedding_model =
        ai_ollama_client_get_default_embedding_model;
    iface->list_embedding_models = ai_ollama_client_list_embedding_models;
}
