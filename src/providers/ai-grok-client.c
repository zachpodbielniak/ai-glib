/*
 * ai-grok-client.c - xAI Grok client
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Grok uses an OpenAI-compatible API, so this implementation shares
 * much of the request/response handling with the OpenAI client.
 */

#include "config.h"

#include "providers/ai-grok-client.h"
#include "core/ai-json-util.h"
#include "providers/ai-openai-shared.h"
#include "providers/ai-image-shared.h"
#include "providers/ai-grok-video.h"
#include "core/ai-error.h"
#include "core/ai-http-error.h"
#include "core/ai-event.h"
#include "core/ai-event-source.h"
#include "core/ai-image-generator.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-use.h"
#include "model/ai-image-request.h"
#include "model/ai-generated-image.h"
#include "model/ai-image-response.h"
#include "core/ai-client-private.h"

#define GROK_COMPLETIONS_ENDPOINT "/v1/chat/completions"
#define GROK_IMAGES_ENDPOINT "/v1/images/generations"
#define GROK_MODELS_ENDPOINT "/v1/models"

/*
 * Private structure for AiGrokClient.
 */
struct _AiGrokClient
{
    AiClient parent_instance;
};

/*
 * Interface implementations forward declarations.
 */
static void ai_grok_client_provider_init(AiProviderInterface *iface);
static void ai_grok_client_streamable_init(AiStreamableInterface *iface);
static void ai_grok_client_image_generator_init(AiImageGeneratorInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiGrokClient, ai_grok_client, AI_TYPE_CLIENT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                              ai_grok_client_provider_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE,
                                              ai_grok_client_streamable_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_IMAGE_GENERATOR,
                                              ai_grok_client_image_generator_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_VIDEO_GENERATOR,
                                              ai_grok_video_generator_init))

/*
 * grok_add_reasoning_effort:
 *
 * grok-3-mini takes reasoning_effort "low" or "high"; every other Grok
 * model refuses the field, so it is sent only when the model accepts it.
 */
static void
grok_add_reasoning_effort(
    JsonBuilder *builder,
    AiClient    *client,
    const gchar *model
){
    AiEffortLevel level;

    if (!ai_client_effort_for_request_internal(client, model, &level))
        return;
    json_builder_set_member_name(builder, "reasoning_effort");
    json_builder_add_string_value(builder, level >= AI_EFFORT_HIGH ? "high" : "low");
}

/*
 * Build request uses OpenAI format.
 */
static JsonNode *
ai_grok_client_build_request(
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
        model = AI_GROK_DEFAULT_MODEL;
    }

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "model");
    json_builder_add_string_value(builder, model);

    if (max_tokens > 0)
    {
        json_builder_set_member_name(builder, "max_tokens");
        json_builder_add_int_value(builder, max_tokens);
    }

    /* OpenAI-compatible message serialization (handles tool_calls /
     * role:"tool" correctly). */
    json_builder_set_member_name(builder, "messages");
    json_builder_begin_array(builder);
    ai_openai_shared_serialize_messages_array(builder, messages, system_prompt, AI_OPENAI_SERIALIZE_DEFAULT);
    json_builder_end_array(builder);

    if (tools != NULL)
    {
        json_builder_set_member_name(builder, "tools");
        json_builder_begin_array(builder);

        for (l = tools; l != NULL; l = l->next)
        {
            AiTool *tool = l->data;
            g_autoptr(JsonNode) tool_node = ai_tool_to_json(tool, AI_PROVIDER_GROK);

            json_builder_add_value(builder, g_steal_pointer(&tool_node));
        }

        json_builder_end_array(builder);
    }

    {
        gdouble temp = ai_client_get_temperature(client);
        if (temp != 1.0)
        {
            json_builder_set_member_name(builder, "temperature");
            json_builder_add_double_value(builder, temp);
        }
    }

    grok_add_reasoning_effort(builder, client, model);

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/*
 * Parse response uses OpenAI format.
 */
static AiResponse *
ai_grok_client_parse_response(
    AiClient  *client,
    JsonNode  *json,
    GError   **error
){
    JsonObject *obj;
    const gchar *id;
    const gchar *model;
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
     * Presence, not shape: a server that answers `"error": "boom"` has
     * still said it failed, and reading the message off a NULL object
     * gives the generic wording rather than a pair of criticals.
     */
    if (ai_json_get_node(obj, "error") != NULL)
    {
        JsonObject *err_obj = ai_json_get_object(obj, "error");
        const gchar *err_msg = ai_json_get_string(err_obj, "message",
                                                  "Unknown error");

        g_set_error(error, AI_ERROR, AI_ERROR_SERVER_ERROR, "%s", err_msg);
        return NULL;
    }

    id = ai_json_get_string(obj, "id", "");
    model = ai_json_get_string(obj, "model", "");

    response = ai_response_new(id, model);

    {
        JsonObject *usage_obj = ai_json_get_object(obj, "usage");

        if (usage_obj != NULL)
        {
            gint prompt_tokens = (gint)ai_json_get_int(usage_obj, "prompt_tokens", 0);
            gint completion_tokens = (gint)ai_json_get_int(usage_obj, "completion_tokens", 0);
            g_autoptr(AiUsage) usage = ai_usage_new(prompt_tokens, completion_tokens);

            ai_response_set_usage(response, usage);
        }
    }

    {
        JsonArray  *choices = ai_json_get_array(obj, "choices");
        JsonObject *choice = ai_json_array_get_object(choices, 0);

        if (choice != NULL)
        {
            const gchar *finish_reason =
                ai_json_get_string(choice, "finish_reason", "");
            JsonObject *message = ai_json_get_object(choice, "message");

            ai_response_set_stop_reason(response, ai_stop_reason_from_string(finish_reason));

            if (message != NULL)
            {
                {
                    JsonNode *content_node = ai_json_get_node(message, "content");

                    if (content_node != NULL && JSON_NODE_HOLDS_VALUE(content_node))
                    {
                        const gchar *text = json_node_get_string(content_node);
                        if (text != NULL)
                        {
                            g_autoptr(AiTextContent) content = ai_text_content_new(text);
                            ai_response_add_content_block(response, (AiContentBlock *)g_steal_pointer(&content));
                        }
                    }
                }

                {
                    JsonArray *tool_calls = ai_json_get_array(message, "tool_calls");
                    guint len = tool_calls != NULL ? json_array_get_length(tool_calls) : 0;
                    guint i;

                    for (i = 0; i < len; i++)
                    {
                        JsonObject *tc = ai_json_array_get_object(tool_calls, i);
                        const gchar *tc_id = ai_json_get_string(tc, "id", "");
                        JsonObject *func = ai_json_get_object(tc, "function");
                        const gchar *name;
                        const gchar *args_str;
                        g_autoptr(AiToolUse) tool_use = NULL;

                        if (func != NULL)
                        {
                            name = ai_json_get_string(func, "name", "");
                            args_str = ai_json_get_string(func, "arguments", "{}");

                            tool_use = ai_tool_use_new_from_json_string(tc_id, name, args_str);
                            ai_response_add_content_block(response, (AiContentBlock *)g_steal_pointer(&tool_use));
                        }
                    }
                }
            }
        }
    }

    return (AiResponse *)g_steal_pointer(&response);
}

static gchar *
ai_grok_client_get_endpoint_url(AiClient *client)
{
    AiConfig *config = ai_client_get_config(client);
    const gchar *base_url = ai_config_get_base_url(config, AI_PROVIDER_GROK);

    return g_strconcat(base_url, GROK_COMPLETIONS_ENDPOINT, NULL);
}

static void
ai_grok_client_add_auth_headers(
    AiClient    *client,
    SoupMessage *msg
){
    AiConfig *config = ai_client_get_config(client);
    const gchar *api_key = ai_config_get_api_key(config, AI_PROVIDER_GROK);
    SoupMessageHeaders *headers = soup_message_get_request_headers(msg);
    g_autofree gchar *auth_header = NULL;

    if (api_key != NULL)
    {
        auth_header = g_strdup_printf("Bearer %s", api_key);
        soup_message_headers_append(headers, "Authorization", auth_header);
    }
}

static void
ai_grok_client_class_init(AiGrokClientClass *klass)
{
    AiClientClass *client_class = AI_CLIENT_CLASS(klass);

    client_class->build_request = ai_grok_client_build_request;
    client_class->parse_response = ai_grok_client_parse_response;
    client_class->get_endpoint_url = ai_grok_client_get_endpoint_url;
    client_class->add_auth_headers = ai_grok_client_add_auth_headers;
}

static void
ai_grok_client_init(AiGrokClient *self)
{
    (void)self;
    ai_client_set_model(AI_CLIENT(self), AI_GROK_DEFAULT_MODEL);
}

/*
 * AiProvider interface
 */

static AiProviderType
ai_grok_client_get_provider_type(AiProvider *provider)
{
    (void)provider;
    return AI_PROVIDER_GROK;
}

static const gchar *
ai_grok_client_get_name(AiProvider *provider)
{
    (void)provider;
    return "Grok";
}

static const gchar *
ai_grok_client_get_default_model(AiProvider *provider)
{
    (void)provider;
    return AI_GROK_DEFAULT_MODEL;
}

/*
 * Async chat completion callback data.
 */
typedef struct
{
    AiGrokClient *client;
    GTask        *task;
    SoupMessage  *msg;
} GrokChatAsyncData;

static void
grok_chat_async_data_free(GrokChatAsyncData *data)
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
    g_slice_free(GrokChatAsyncData, data);
}

static void
on_grok_chat_response(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GrokChatAsyncData *data = user_data;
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

    response_bytes = soup_session_send_and_read_finish(
        ai_client_get_soup_session(AI_CLIENT(data->client)), result, &error);

    if (response_bytes == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        grok_chat_async_data_free(data);
        return;
    }

    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(msg)))
    {
        guint status = soup_message_get_status(msg);
        gsize body_len = 0;
        const gchar *body = g_bytes_get_data(response_bytes, &body_len);

        /*
         * g_debug, not g_warning.  A server returning 500 is a runtime
         * condition this function already handles by returning a GError,
         * not a programming mistake -- and as a warning it aborted any
         * program running with G_DEBUG=fatal-warnings, including a GTest
         * suite, on a transient upstream failure.  None of the other four
         * HTTP providers warn on a status code.
         */
        g_debug("xAI API error (HTTP %u): %.*s", status, (int)body_len, body);

        {
            GError *http_error = NULL;

            ai_http_error_set_from_bytes(&http_error, NULL, status,
                                         response_bytes);
            g_task_return_error(data->task, g_steal_pointer(&http_error));
        }

        grok_chat_async_data_free(data);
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
        grok_chat_async_data_free(data);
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

    grok_chat_async_data_free(data);
}

static void
ai_grok_client_chat_async(
    AiProvider          *provider,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiGrokClient *self = AI_GROK_CLIENT(provider);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    g_autoptr(JsonNode) request_json = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *request_body = NULL;
    GrokChatAsyncData *data;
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
        g_debug("xAI request body: %s", request_body);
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
    }

    data = g_slice_new0(GrokChatAsyncData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);

    soup_session_send_and_read_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        G_PRIORITY_DEFAULT,
        cancellable,
        on_grok_chat_response,
        data);
}

static AiResponse *
ai_grok_client_chat_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct
{
    AiGrokClient *client;
    GTask        *task;
    SoupMessage  *msg;
} GrokListModelsData;

static void
grok_list_models_data_free(GrokListModelsData *data)
{
    g_clear_object(&data->client);
    g_clear_object(&data->task);
    g_clear_object(&data->msg);
    g_slice_free(GrokListModelsData, data);
}

static void
on_grok_list_models_response(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GrokListModelsData *data = user_data;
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

    response_bytes = soup_session_send_and_read_finish(
        ai_client_get_soup_session(AI_CLIENT(data->client)), result, &error);

    if (response_bytes == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        grok_list_models_data_free(data);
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

        grok_list_models_data_free(data);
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
        grok_list_models_data_free(data);
        return;
    }

    /* OpenAI-compatible shape: {"data": [{"id": "grok-4", ...}, ...]} */
    root = ai_json_root_object(parser);
    arr = ai_json_get_array(root, "data");

    if (arr == NULL)
    {
        g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                                "Malformed model list response");
        grok_list_models_data_free(data);
        return;
    }

    n = json_array_get_length(arr);
    for (i = 0; i < n; i++)
    {
        JsonObject *entry = ai_json_array_get_object(arr, i);

        if (ai_json_get_string(entry, "id", NULL) != NULL)
        {
            models = g_list_append(models,
                g_strdup(ai_json_get_string(entry, "id", "")));
        }
    }

    g_task_return_pointer(data->task, models, NULL);
    grok_list_models_data_free(data);
}

static void
ai_grok_client_list_models_async(
    AiProvider          *provider,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiGrokClient *self = AI_GROK_CLIENT(provider);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    AiConfig *config = ai_client_get_config(AI_CLIENT(self));
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    GrokListModelsData *data;
    GTask *task;

    task = g_task_new(provider, cancellable, callback, user_data);

    url = g_strconcat(ai_config_get_base_url(config, AI_PROVIDER_GROK),
                      GROK_MODELS_ENDPOINT, NULL);
    msg = ai_http_message_new("GET", url,
                              ai_client_http_credentials(AI_CLIENT(self)));
    klass->add_auth_headers(AI_CLIENT(self), msg);

    data = g_slice_new0(GrokListModelsData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);

    soup_session_send_and_read_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        G_PRIORITY_DEFAULT,
        cancellable,
        on_grok_list_models_response,
        data);
}

static GList *
ai_grok_client_list_models_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_grok_client_provider_init(AiProviderInterface *iface)
{
    iface->get_provider_type = ai_grok_client_get_provider_type;
    iface->get_name = ai_grok_client_get_name;
    iface->get_default_model = ai_grok_client_get_default_model;
    iface->chat_async = ai_grok_client_chat_async;
    iface->chat_finish = ai_grok_client_chat_finish;
    iface->list_models_async = ai_grok_client_list_models_async;
    iface->list_models_finish = ai_grok_client_list_models_finish;
}

/*
 * AiStreamable interface implementation
 *
 * Grok uses OpenAI-compatible SSE streaming format.
 */

typedef struct
{
    AiGrokClient     *client;
    GTask            *task;
    SoupMessage      *msg;
    GInputStream     *input_stream;
    GDataInputStream *data_stream;
    GCancellable     *cancellable;

    AiResponse       *response;
    GString          *current_text;
    GHashTable       *tool_calls;

    gboolean          stream_started;
} GrokStreamData;

typedef struct
{
    gchar   *name;
    GString *arguments;
} GrokToolCall;

static void
grok_tool_call_free(GrokToolCall *tc)
{
    g_free(tc->name);
    if (tc->arguments != NULL)
    {
        g_string_free(tc->arguments, TRUE);
    }
    g_slice_free(GrokToolCall, tc);
}

static void
grok_stream_data_free(GrokStreamData *data)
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
    if (data->tool_calls != NULL)
    {
        g_hash_table_destroy(data->tool_calls);
    }

    g_slice_free(GrokStreamData, data);
}

static void
grok_process_stream_chunk(
    GrokStreamData *data,
    const gchar    *json_str
){
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *root;
    JsonObject *obj;

    if (json_str == NULL || json_str[0] == '\0')
    {
        return;
    }

    if (g_strcmp0(json_str, "[DONE]") == 0)
    {
        if (data->current_text != NULL && data->current_text->len > 0)
        {
            g_autoptr(AiTextContent) content = ai_text_content_new(data->current_text->str);
            ai_response_add_content_block(data->response, (AiContentBlock *)g_steal_pointer(&content));
        }

        if (data->tool_calls != NULL)
        {
            GHashTableIter iter;
            gpointer key, value;

            g_hash_table_iter_init(&iter, data->tool_calls);
            while (g_hash_table_iter_next(&iter, &key, &value))
            {
                const gchar *tc_id = key;
                GrokToolCall *tc = value;
                g_autoptr(AiToolUse) tool_use = ai_tool_use_new_from_json_string(
                    tc_id, tc->name, tc->arguments->str);
                ai_response_add_content_block(data->response, (AiContentBlock *)g_steal_pointer(&tool_use));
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
        const gchar *id = ai_json_get_string(obj, "id", "");
        const gchar *model = ai_json_get_string(obj, "model", "");

        data->response = ai_response_new(id, model);
        data->current_text = g_string_new("");
        data->stream_started = TRUE;

        g_signal_emit_by_name(data->client, "stream-start");
        {
            g_autoptr(AiEvent) event = ai_event_new(AI_EVENT_STREAM_START);
            ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
        }
    }

    {
        JsonArray  *choices = ai_json_get_array(obj, "choices");
        JsonObject *choice = ai_json_array_get_object(choices, 0);

        if (choice != NULL)
        {
            /* A chunk mid-stream sends JSON null here, which the
             * accessor reports as absent. */
            const gchar *finish_reason =
                ai_json_get_string(choice, "finish_reason", NULL);
            JsonObject *delta = ai_json_get_object(choice, "delta");

            if (finish_reason != NULL)
            {
                ai_response_set_stop_reason(data->response,
                    ai_stop_reason_from_string(finish_reason));
            }

            if (delta != NULL)
            {
                {
                    const gchar *content =
                        ai_json_get_string(delta, "content", NULL);

                    if (content != NULL)
                    {
                        g_string_append(data->current_text, content);
                        g_signal_emit_by_name(data->client, "delta", content);
                        {
                            g_autoptr(AiEvent) event = ai_event_new_text_delta(content);
                            ai_event_source_emit(AI_EVENT_SOURCE(data->client), event);
                        }
                    }
                }

                {
                    JsonArray *tool_calls = ai_json_get_array(delta, "tool_calls");
                    guint len = tool_calls != NULL ? json_array_get_length(tool_calls) : 0;
                    guint i;

                    if (len > 0 && data->tool_calls == NULL)
                    {
                        data->tool_calls = g_hash_table_new_full(
                            g_str_hash, g_str_equal,
                            g_free, (GDestroyNotify)grok_tool_call_free);
                    }

                    for (i = 0; i < len; i++)
                    {
                        JsonObject *tc = ai_json_array_get_object(tool_calls, i);
                        gint index = (gint)ai_json_get_int(tc, "index", 0);
                        g_autofree gchar *index_key = g_strdup_printf("%d", index);
                        const gchar *tc_id = ai_json_get_string(tc, "id", NULL);
                        JsonObject *func = ai_json_get_object(tc, "function");
                        GrokToolCall *existing;

                        if (tc == NULL)
                        {
                            continue;
                        }

                        existing = g_hash_table_lookup(data->tool_calls, index_key);
                        if (existing == NULL)
                        {
                            existing = g_slice_new0(GrokToolCall);
                            existing->arguments = g_string_new("");

                            if (tc_id != NULL)
                            {
                                g_free(index_key);
                                index_key = g_strdup(tc_id);
                            }

                            g_hash_table_insert(data->tool_calls, g_strdup(index_key), existing);
                        }

                        if (func != NULL)
                        {
                            const gchar *name = ai_json_get_string(func, "name", NULL);
                            const gchar *args = ai_json_get_string(func, "arguments", NULL);

                            if (name != NULL)
                            {
                                g_free(existing->name);
                                existing->name = g_strdup(name);
                            }

                            if (args != NULL)
                            {
                                g_string_append(existing->arguments, args);
                            }
                        }
                    }
                }
            }
        }
    }

    {
        JsonObject *usage_obj = ai_json_get_object(obj, "usage");

        if (usage_obj != NULL)
        {
            gint prompt_tokens = (gint)ai_json_get_int(usage_obj, "prompt_tokens", 0);
            gint completion_tokens = (gint)ai_json_get_int(usage_obj, "completion_tokens", 0);
            g_autoptr(AiUsage) usage = ai_usage_new(prompt_tokens, completion_tokens);

            ai_response_set_usage(data->response, usage);
        }
    }
}

static void grok_read_next_line(GrokStreamData *data);

static void
on_grok_line_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GrokStreamData *data = user_data;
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
        grok_stream_data_free(data);
        return;
    }

    if (line == NULL)
    {
        if (data->response != NULL)
        {
            g_task_return_pointer(data->task, g_object_ref(data->response), g_object_unref);
        }
        else
        {
            g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                                    "Stream ended without valid response");
        }
        grok_stream_data_free(data);
        return;
    }

    if (g_str_has_prefix(line, "data: "))
    {
        grok_process_stream_chunk(data, line + 6);
    }

    grok_read_next_line(data);
}

static void
grok_read_next_line(GrokStreamData *data)
{
    g_data_input_stream_read_line_async(
        data->data_stream,
        G_PRIORITY_DEFAULT,
        data->cancellable,
        on_grok_line_read,
        data);
}

static void
on_grok_stream_ready(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GrokStreamData *data = user_data;
    g_autoptr(GError) error = NULL;

    data->input_stream = soup_session_send_finish(
        ai_client_get_soup_session(AI_CLIENT(data->client)),
        result,
        &error);

    if (data->input_stream == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        grok_stream_data_free(data);
        return;
    }

    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(data->msg)))
    {
        guint status = soup_message_get_status(data->msg);

        {
            GError *http_error = NULL;

            ai_http_error_set_from_stream(&http_error, NULL, status,
                                          data->input_stream, NULL);
            g_task_return_error(data->task, g_steal_pointer(&http_error));
        }
        grok_stream_data_free(data);
        return;
    }

    data->data_stream = g_data_input_stream_new(data->input_stream);
    g_data_input_stream_set_newline_type(data->data_stream, G_DATA_STREAM_NEWLINE_TYPE_ANY);

    grok_read_next_line(data);
}

static JsonNode *
ai_grok_client_build_stream_request(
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
        model = AI_GROK_DEFAULT_MODEL;
    }

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "model");
    json_builder_add_string_value(builder, model);

    json_builder_set_member_name(builder, "stream");
    json_builder_add_boolean_value(builder, TRUE);

    if (max_tokens > 0)
    {
        json_builder_set_member_name(builder, "max_tokens");
        json_builder_add_int_value(builder, max_tokens);
    }

    json_builder_set_member_name(builder, "messages");
    json_builder_begin_array(builder);
    ai_openai_shared_serialize_messages_array(builder, messages, system_prompt, AI_OPENAI_SERIALIZE_DEFAULT);
    json_builder_end_array(builder);

    if (tools != NULL)
    {
        json_builder_set_member_name(builder, "tools");
        json_builder_begin_array(builder);

        for (l = tools; l != NULL; l = l->next)
        {
            AiTool *tool = l->data;
            g_autoptr(JsonNode) tool_node = ai_tool_to_json(tool, AI_PROVIDER_GROK);
            json_builder_add_value(builder, g_steal_pointer(&tool_node));
        }

        json_builder_end_array(builder);
    }

    {
        gdouble temp = ai_client_get_temperature(client);
        if (temp != 1.0)
        {
            json_builder_set_member_name(builder, "temperature");
            json_builder_add_double_value(builder, temp);
        }
    }

    grok_add_reasoning_effort(builder, client, model);

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

static void
ai_grok_client_chat_stream_async(
    AiStreamable        *streamable,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiGrokClient *self = AI_GROK_CLIENT(streamable);
    AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
    g_autoptr(JsonNode) request_json = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *request_body = NULL;
    gsize request_len;
    GrokStreamData *data;
    GTask *task;

    task = g_task_new(self, cancellable, callback, user_data);

    request_json = ai_grok_client_build_stream_request(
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
    soup_message_headers_append(soup_message_get_request_headers(msg),
                                "Accept", "text/event-stream");

    klass->add_auth_headers(AI_CLIENT(self), msg);

    {
        g_autoptr(GBytes) body_bytes =
            g_bytes_new_take(g_steal_pointer(&request_body), request_len);

        soup_message_set_request_body_from_bytes(msg, "application/json",
                                                 body_bytes);
    }

    data = g_slice_new0(GrokStreamData);
    data->client = g_object_ref(self);
    data->task = task;
    data->msg = g_object_ref(msg);
    data->cancellable = cancellable != NULL ? g_object_ref(cancellable) : NULL;
    data->stream_started = FALSE;

    soup_session_send_async(
        ai_client_get_soup_session(AI_CLIENT(self)),
        msg,
        G_PRIORITY_DEFAULT,
        cancellable,
        on_grok_stream_ready,
        data);
}

static AiResponse *
ai_grok_client_chat_stream_finish(
    AiStreamable  *streamable,
    GAsyncResult  *result,
    GError       **error
){
    (void)streamable;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_grok_client_streamable_init(AiStreamableInterface *iface)
{
    iface->chat_stream_async = ai_grok_client_chat_stream_async;
    iface->chat_stream_finish = ai_grok_client_chat_stream_finish;
}

/*
 * AiImageGenerator interface implementation
 *
 * Imagine generations and edits use JSON requests. The provider projects
 * the shared request onto the selected model's documented capabilities.
 * See docs/specs/xai-imagine-provenance.org for versioned wire references.
 */

typedef struct
{
    AiGrokClient *client;
    GTask        *task;
    gchar        *model;
} GrokImageGenData;

static void
grok_image_gen_data_free(GrokImageGenData *data)
{
    g_clear_object(&data->task);
    g_clear_object(&data->client);
    g_clear_pointer(&data->model, g_free);
    g_slice_free(GrokImageGenData, data);
}

static GList *
ai_grok_client_list_image_models(AiImageGenerator *generator)
{
	GList *models = NULL;
	AiImageModelInfo *info;

	(void)generator;

	/* Current Imagine image models use JSON edits and multi-reference inputs. */
	{
		const gchar *ids[] = { AI_GROK_IMAGE_MODEL_GROK_IMAGINE_2_0,
			AI_GROK_IMAGE_MODEL_GROK_IMAGINE, AI_GROK_IMAGE_MODEL_GROK_IMAGINE_QUALITY };
		const gchar *aspects[] = { "1:1", "3:4", "4:3", "9:16", "16:9", "2:3", "3:2",
			"9:19.5", "19.5:9", "9:20", "20:9", "1:2", "2:1", "21:9", "5:2", "auto", NULL };
		guint i;
		for (i = 0; i < G_N_ELEMENTS(ids); i++) {
			info = ai_image_model_info_new(ids[i], ids[i], AI_PROVIDER_GROK,
				AI_IMAGE_CAP_MULTI_COUNT | AI_IMAGE_CAP_URL_RESPONSE |
				AI_IMAGE_CAP_REFERENCE_IMAGES | AI_IMAGE_CAP_MULTI_REFERENCE |
				AI_IMAGE_CAP_ASPECT_RATIO | AI_IMAGE_CAP_RESOLUTION_TIER |
				(i == 0 ? AI_IMAGE_CAP_QUALITY : 0));
			ai_image_model_info_set_max_count(info, 10);
			ai_image_model_info_set_max_reference_images(info, 5);
			ai_image_model_info_set_aspect_ratios(info, aspects);
			if (i == 0) {
				const gchar *qualities[] = { "auto", "low", "medium", NULL };
				ai_image_model_info_set_qualities(info, qualities);
			}
			ai_image_model_info_set_notes(info, "JSON generation/edit; resolution 1k or 2k");
			models = g_list_append(models, info);
		}
	}

	info = ai_image_model_info_new(
		AI_GROK_IMAGE_MODEL_GROK_2_IMAGE, "Grok 2 Image", AI_PROVIDER_GROK,
		AI_IMAGE_CAP_MULTI_COUNT | AI_IMAGE_CAP_URL_RESPONSE);
	ai_image_model_info_set_max_count(info, 10);
	ai_image_model_info_set_notes(info, "Legacy; no reference images");
	models = g_list_append(models, info);

	return models;
}

static void
on_grok_image_response(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GrokImageGenData *data = user_data;
    g_autoptr(GBytes) response_bytes = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = NULL;
    const gchar *response_data;
    gsize response_len;
    AiImageResponse *response;

    (void)source;

    response_bytes = ai_image_shared_send_finish(result, &error);

    if (response_bytes == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
        grok_image_gen_data_free(data);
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
        grok_image_gen_data_free(data);
        return;
    }

    response = ai_image_shared_parse_openai_response(
        json_parser_get_root(parser), data->model, &error);

    if (response == NULL)
    {
        g_task_return_error(data->task, g_steal_pointer(&error));
    }
    else
    {
        guint count = ai_image_response_get_image_count(response);

        g_signal_emit_by_name(data->client, "image-progress", count, count);

        g_task_return_pointer(data->task, response,
                              (GDestroyNotify)ai_image_response_free);
    }

    grok_image_gen_data_free(data);
}

/* Project exactly the documented Imagine fields; edits use image(s), not multipart. */
static JsonNode *
grok_build_image_json(AiImageRequest *request, const gchar *model, const AiImageModelInfo *info)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autofree gchar *prompt = ai_image_shared_prompt_with_roles(request);
	GList *references = ai_image_request_get_reference_images(request);
	GList *iter;
	AiImageResolution resolution = ai_image_request_get_resolution(request);
	const gchar *aspect = ai_image_request_get_aspect_ratio(request);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "model");
	json_builder_add_string_value(builder, model);
	json_builder_set_member_name(builder, "prompt");
	json_builder_add_string_value(builder, prompt);
	json_builder_set_member_name(builder, "n");
	json_builder_add_int_value(builder, ai_image_request_get_count(request));
	json_builder_set_member_name(builder, "response_format");
	json_builder_add_string_value(builder, ai_image_request_get_response_format(request) == AI_IMAGE_RESPONSE_URL ? "url" : "b64_json");
	if (info != NULL && ai_image_model_info_supports(info, AI_IMAGE_CAP_ASPECT_RATIO) && aspect != NULL) {
		json_builder_set_member_name(builder, "aspect_ratio");
		json_builder_add_string_value(builder, aspect);
	}
	if (info != NULL && ai_image_model_info_supports(info, AI_IMAGE_CAP_RESOLUTION_TIER) && resolution != AI_IMAGE_RESOLUTION_AUTO) {
		json_builder_set_member_name(builder, "resolution");
		json_builder_add_string_value(builder, resolution == AI_IMAGE_RESOLUTION_1K ? "1k" : "2k");
	}
	if (info != NULL && ai_image_model_info_supports(info, AI_IMAGE_CAP_QUALITY)) {
		const gchar *quality = ai_image_quality_to_string(ai_image_request_get_quality(request));
		if (quality != NULL) {
			json_builder_set_member_name(builder, "quality");
			json_builder_add_string_value(builder, quality);
		}
	}
	if (references != NULL && info != NULL && ai_image_model_info_supports(info, AI_IMAGE_CAP_REFERENCE_IMAGES)) {
		json_builder_set_member_name(builder, references->next != NULL ? "images" : "image");
		if (references->next != NULL) json_builder_begin_array(builder);
		for (iter = references; iter != NULL; iter = iter->next) {
			AiImage *image = (AiImage *)iter->data;
			g_autofree gchar *base64 = ai_image_dup_base64(image);
			g_autofree gchar *url = g_strdup_printf("data:%s;base64,%s", ai_image_get_mime_type(image), base64);
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "url");
			json_builder_add_string_value(builder, url);
			json_builder_end_object(builder);
		}
		if (references->next != NULL) json_builder_end_array(builder);
	}
	ai_image_shared_apply_extras(builder, request);
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

static void
ai_grok_client_generate_image_async(
	AiImageGenerator    *generator,
	AiImageRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiGrokClient *self = AI_GROK_CLIENT(generator);
	AiClientClass *klass = AI_CLIENT_GET_CLASS(self);
	g_autoptr(AiImageRequest) projected = ai_image_request_copy(request);
	g_autoptr(JsonNode) request_json = NULL;
	g_autoptr(SoupMessage) msg = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *request_body = NULL;
	g_autoptr(GBytes) body_bytes = NULL;
	g_autoptr(GError) error = NULL;
	const AiImageModelInfo *info;
	gsize request_len = 0;
	AiConfig *config;
	const gchar *base_url;
	const gchar *model;
	GrokImageGenData *data;
	GTask *task;

	/* The shared validator normalizes fields; never mutate caller state. */
	request = projected;
	task = g_task_new(self, cancellable, callback, user_data);

	model = ai_image_request_get_model(request);
	if (model == NULL)
	{
		model = AI_GROK_IMAGE_DEFAULT_MODEL;
	}

	info = ai_image_generator_get_model_info(generator, model);

	if (!ai_image_request_validate(request, info, AI_IMAGE_VALIDATE_NONE,
								   &error))
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	if (ai_image_request_get_resolution(request) == AI_IMAGE_RESOLUTION_4K ||
		(ai_image_request_get_operation(request) == AI_IMAGE_OPERATION_EDIT &&
		 ai_image_request_get_reference_image_count(request) == 0)) {
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"Imagine supports 1k/2k resolution; edits require reference images");
		g_object_unref(task);
		return;
	}
	if (g_strcmp0(model, AI_GROK_IMAGE_MODEL_GROK_IMAGINE_2_0) == 0 &&
		ai_image_request_get_quality(request) != AI_IMAGE_QUALITY_AUTO &&
		ai_image_request_get_quality(request) != AI_IMAGE_QUALITY_LOW &&
		ai_image_request_get_quality(request) != AI_IMAGE_QUALITY_MEDIUM) {
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"Imagine image 2.0 quality must be auto, low or medium");
		g_object_unref(task);
		return;
	}
	if (ai_image_request_get_reference_image_count(request) > 0 &&
		(info == NULL || !ai_image_model_info_supports(info, AI_IMAGE_CAP_REFERENCE_IMAGES))) {
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
			"Selected image model has no registered reference-image support");
		g_object_unref(task);
		return;
	}
	request_json = grok_build_image_json(request, model, info);
	if (request_json == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
								"Failed to build image request");
		g_object_unref(task);
		return;
	}

	{
		g_autoptr(JsonGenerator) gen = json_generator_new();
		json_generator_set_root(gen, request_json);
		request_body = json_generator_to_data(gen, &request_len);
	}

	config = ai_client_get_config(AI_CLIENT(self));
	base_url = ai_config_get_base_url(config, AI_PROVIDER_GROK);
	url = g_strconcat(base_url, ai_image_request_get_reference_image_count(request) > 0 ? "/v1/images/edits" : GROK_IMAGES_ENDPOINT, NULL);

	msg = ai_http_message_new("POST", url,
		ai_client_http_credentials(AI_CLIENT(self)));
	if (msg == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
								"Invalid Grok base URL: %s", base_url);
		g_object_unref(task);
		return;
	}

	body_bytes = g_bytes_new_take(g_steal_pointer(&request_body), request_len);
	soup_message_set_request_body_from_bytes(msg, "application/json", body_bytes);

	klass->add_auth_headers(AI_CLIENT(self), msg);

	data = g_slice_new0(GrokImageGenData);
	data->client = g_object_ref(self);
	data->task = task;
	data->model = g_strdup(model);

	ai_image_shared_send_async(
		ai_client_get_soup_session(AI_CLIENT(self)),
		msg,
		body_bytes,
		ai_config_get_max_retries(config),
		cancellable,
		on_grok_image_response,
		data);
}

static AiImageResponse *
ai_grok_client_generate_image_finish(
    AiImageGenerator  *generator,
    GAsyncResult      *result,
    GError           **error
){
    (void)generator;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static const gchar *
ai_grok_client_get_image_default_model(AiImageGenerator *generator)
{
    (void)generator;
    return AI_GROK_IMAGE_DEFAULT_MODEL;
}

static void
ai_grok_client_image_generator_init(AiImageGeneratorInterface *iface)
{
    iface->generate_image_async = ai_grok_client_generate_image_async;
    iface->generate_image_finish = ai_grok_client_generate_image_finish;
    iface->get_default_model = ai_grok_client_get_image_default_model;
    iface->list_image_models = ai_grok_client_list_image_models;
}

/*
 * Public API
 */

AiGrokClient *
ai_grok_client_new(void)
{
    g_autoptr(AiGrokClient) self = g_object_new(AI_TYPE_GROK_CLIENT, NULL);

    return (AiGrokClient *)g_steal_pointer(&self);
}

AiGrokClient *
ai_grok_client_new_with_config(AiConfig *config)
{
    g_autoptr(AiGrokClient) self = g_object_new(AI_TYPE_GROK_CLIENT,
                                                 "config", config,
                                                 NULL);

    return (AiGrokClient *)g_steal_pointer(&self);
}

AiGrokClient *
ai_grok_client_new_with_key(const gchar *api_key)
{
    g_autoptr(AiConfig) config = ai_config_new();

    ai_config_set_api_key(config, AI_PROVIDER_GROK, api_key);

    return ai_grok_client_new_with_config(config);
}
