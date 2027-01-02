/*
 * ai-client.c - Base client class
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-client.h"
#include "core/ai-error.h"
#include "core/ai-http-error.h"
#include "core/ai-http-body-private.h"
#include "core/ai-client-private.h"
#include "core/ai-wire-log-private.h"
#include "core/ai-event-source.h"

/*
 * Private data for AiClient.
 */
typedef struct
{
    AiConfig    *config;
    SoupSession *session;
    gchar       *model;
    gchar       *system_prompt;
    gint         max_tokens;
    gdouble      temperature;
    gchar       *effort_level;  /* NULL: the provider's own default */
    guint64      max_response_bytes;
} AiClientPrivate;

/*
 * As on AiCliClient: the interface carries only the ::event signal, so every
 * HTTP provider becomes observable without touching any of them.
 */
G_DEFINE_TYPE_WITH_CODE(AiClient, ai_client, G_TYPE_OBJECT,
                        G_ADD_PRIVATE(AiClient)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_EVENT_SOURCE, NULL)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STEERABLE, NULL))

/*
 * Property IDs.
 */
enum
{
    PROP_0,
    PROP_CONFIG,
    PROP_MODEL,
    PROP_MAX_TOKENS,
    PROP_TEMPERATURE,
    PROP_SYSTEM_PROMPT,
    PROP_EFFORT_LEVEL,
    PROP_MAX_RESPONSE_BYTES,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
ai_client_finalize(GObject *object)
{
    AiClient *self = AI_CLIENT(object);
    AiClientPrivate *priv = ai_client_get_instance_private(self);

    g_clear_object(&priv->config);
    g_clear_object(&priv->session);
    g_clear_pointer(&priv->model, g_free);
    g_clear_pointer(&priv->system_prompt, g_free);
    g_clear_pointer(&priv->effort_level, g_free);

    G_OBJECT_CLASS(ai_client_parent_class)->finalize(object);
}

static void
ai_client_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiClient *self = AI_CLIENT(object);
    AiClientPrivate *priv = ai_client_get_instance_private(self);

    switch (prop_id)
    {
        case PROP_CONFIG:
            g_value_set_object(value, priv->config);
            break;
        case PROP_MODEL:
            g_value_set_string(value, priv->model);
            break;
        case PROP_MAX_TOKENS:
            g_value_set_int(value, priv->max_tokens);
            break;
        case PROP_TEMPERATURE:
            g_value_set_double(value, priv->temperature);
            break;
        case PROP_SYSTEM_PROMPT:
            g_value_set_string(value, priv->system_prompt);
            break;
        case PROP_EFFORT_LEVEL:
            g_value_set_string(value, priv->effort_level);
            break;
        case PROP_MAX_RESPONSE_BYTES:
            g_value_set_uint64(value, priv->max_response_bytes);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_client_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiClient *self = AI_CLIENT(object);
    AiClientPrivate *priv = ai_client_get_instance_private(self);

    switch (prop_id)
    {
        case PROP_CONFIG:
            g_clear_object(&priv->config);
            priv->config = g_value_dup_object(value);
            break;
        case PROP_MODEL:
            g_clear_pointer(&priv->model, g_free);
            priv->model = g_value_dup_string(value);
            break;
        case PROP_MAX_TOKENS:
            priv->max_tokens = g_value_get_int(value);
            break;
        case PROP_TEMPERATURE:
            priv->temperature = g_value_get_double(value);
            break;
        case PROP_SYSTEM_PROMPT:
            g_clear_pointer(&priv->system_prompt, g_free);
            priv->system_prompt = g_value_dup_string(value);
            break;
        case PROP_EFFORT_LEVEL:
            ai_client_set_effort_level(self, g_value_get_string(value));
            break;
        case PROP_MAX_RESPONSE_BYTES:
            ai_client_set_max_response_bytes(self, g_value_get_uint64(value));
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_client_constructed(GObject *object)
{
    AiClient *self = AI_CLIENT(object);
    AiClientPrivate *priv = ai_client_get_instance_private(self);

    G_OBJECT_CLASS(ai_client_parent_class)->constructed(object);

    /* Create config if not provided */
    if (priv->config == NULL)
    {
        priv->config = ai_config_new();
    }

    /* Create soup session */
    /* A request with a key is never redirected, one without stays on
     * its origin (ai-http-redirect-private.h). */
    priv->session = ai_http_session_new();
    soup_session_set_timeout(priv->session, ai_config_get_timeout(priv->config));
}

static void
ai_client_class_init(AiClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = ai_client_finalize;
    object_class->get_property = ai_client_get_property;
    object_class->set_property = ai_client_set_property;
    object_class->constructed = ai_client_constructed;

    /* Virtual methods default to NULL - subclasses must implement */
    klass->build_request = NULL;
    klass->parse_response = NULL;
    klass->get_endpoint_url = NULL;
    klass->add_auth_headers = NULL;
    klass->parse_stream_chunk = NULL;

    /**
     * AiClient:config:
     *
     * The configuration for this client.
     */
    properties[PROP_CONFIG] =
        g_param_spec_object("config",
                            "Config",
                            "The configuration for this client",
                            AI_TYPE_CONFIG,
                            G_PARAM_READWRITE | G_PARAM_CONSTRUCT |
                            G_PARAM_STATIC_STRINGS);

    /**
     * AiClient:model:
     *
     * The model to use for requests.
     */
    properties[PROP_MODEL] =
        g_param_spec_string("model",
                            "Model",
                            "The model to use for requests",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClient:max-tokens:
     *
     * The default maximum tokens to generate.
     */
    properties[PROP_MAX_TOKENS] =
        g_param_spec_int("max-tokens",
                         "Max Tokens",
                         "The default maximum tokens to generate",
                         1, G_MAXINT, 4096,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClient:temperature:
     *
     * The temperature for response generation.
     */
    properties[PROP_TEMPERATURE] =
        g_param_spec_double("temperature",
                            "Temperature",
                            "The temperature for response generation",
                            0.0, 2.0, 1.0,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClient:system-prompt:
     *
     * The default system prompt.
     */
    properties[PROP_SYSTEM_PROMPT] =
        g_param_spec_string("system-prompt",
                            "System Prompt",
                            "The default system prompt",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClient:effort-level:
     *
     * The reasoning effort to request: "low", "medium", "high", "xhigh",
     * "max", or %NULL to send nothing and let the provider decide.
     *
     * Each provider maps the level onto what its API takes (Ollama
     * `think`, Claude `output_config.effort` or, for its older models,
     * `thinking.budget_tokens`, OpenAI and Grok `reasoning_effort`,
     * Gemini `thinkingConfig.thinkingBudget`).  A level is sent only for
     * a model that
     * ai_provider_get_supported_efforts() says accepts one, because some
     * APIs refuse the field for a model that does not reason.
     *
     * Since: 0.19.0
     */
    properties[PROP_EFFORT_LEVEL] =
        g_param_spec_string("effort-level",
                            "Effort Level",
                            "The reasoning effort to request, or NULL for the provider default",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
                            G_PARAM_STATIC_STRINGS);

    /**
     * AiClient:max-response-bytes:
     *
     * The most of one HTTP response body to keep, counted after
     * decompression.  A larger body fails with
     * %AI_ERROR_RESPONSE_TOO_LARGE instead of being buffered.  0
     * disables the cap, but a body that is not streamed is never longer
     * than 2 GiB.  The default is 64 MiB.
     *
     * Streaming counts the same way: a single line or event, and the
     * text collected from the stream, stop at this many bytes.
     *
     * Since: 0.32.0
     */
    properties[PROP_MAX_RESPONSE_BYTES] =
        g_param_spec_uint64("max-response-bytes",
                            "Max Response Bytes",
                            "The most of one decompressed HTTP response to buffer, or 0 for no cap",
                            0, G_MAXUINT64,
                            (guint64) 64 * 1024 * 1024,
                            G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
                            G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_client_init(AiClient *self)
{
    AiClientPrivate *priv = ai_client_get_instance_private(self);

    priv->config = NULL;
    priv->session = NULL;
    priv->model = NULL;
    priv->system_prompt = NULL;
    priv->max_tokens = 4096;
    priv->temperature = 1.0;
    priv->max_response_bytes = (guint64) 64 * 1024 * 1024;
}

/**
 * ai_client_get_config:
 * @self: an #AiClient
 *
 * Gets the configuration for this client.
 *
 * Returns: (transfer none): the #AiConfig
 */
AiConfig *
ai_client_get_config(AiClient *self)
{
    AiClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLIENT(self), NULL);

    priv = ai_client_get_instance_private(self);
    return priv->config;
}

/**
 * ai_client_get_model:
 * @self: an #AiClient
 *
 * Gets the model name.
 *
 * Returns: (transfer none) (nullable): the model name
 */
const gchar *
ai_client_get_model(AiClient *self)
{
    AiClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLIENT(self), NULL);

    priv = ai_client_get_instance_private(self);
    return priv->model;
}

/**
 * ai_client_set_model:
 * @self: an #AiClient
 * @model: the model name
 *
 * Sets the model to use for requests.
 */
void
ai_client_set_model(
    AiClient    *self,
    const gchar *model
){
    AiClientPrivate *priv;

    g_return_if_fail(AI_IS_CLIENT(self));

    priv = ai_client_get_instance_private(self);
    g_clear_pointer(&priv->model, g_free);
    priv->model = g_strdup(model);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MODEL]);
}

/**
 * ai_client_get_max_tokens:
 * @self: an #AiClient
 *
 * Gets the default max tokens setting.
 *
 * Returns: the max tokens
 */
gint
ai_client_get_max_tokens(AiClient *self)
{
    AiClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLIENT(self), 4096);

    priv = ai_client_get_instance_private(self);
    return priv->max_tokens;
}

/**
 * ai_client_set_max_tokens:
 * @self: an #AiClient
 * @max_tokens: the max tokens
 *
 * Sets the default max tokens for requests.
 */
void
ai_client_set_max_tokens(
    AiClient *self,
    gint      max_tokens
){
    AiClientPrivate *priv;

    g_return_if_fail(AI_IS_CLIENT(self));

    priv = ai_client_get_instance_private(self);
    priv->max_tokens = max_tokens;

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MAX_TOKENS]);
}

/**
 * ai_client_get_max_response_bytes:
 * @self: an #AiClient
 *
 * Gets #AiClient:max-response-bytes.
 *
 * Returns: the cap in bytes, or 0 when the body is not capped
 *
 * Since: 0.32.0
 */
guint64
ai_client_get_max_response_bytes(AiClient *self)
{
    AiClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLIENT(self), (guint64) 64 * 1024 * 1024);

    priv = ai_client_get_instance_private(self);
    return priv->max_response_bytes;
}

/**
 * ai_client_set_max_response_bytes:
 * @self: an #AiClient
 * @max_response_bytes: the cap, or 0 for none
 *
 * Sets #AiClient:max-response-bytes.  The next response is counted
 * against it after decompression.  A body one byte past the cap fails
 * the call; the bytes past the cap are not kept.
 *
 * Since: 0.32.0
 */
void
ai_client_set_max_response_bytes(
    AiClient *self,
    guint64   max_response_bytes
){
    AiClientPrivate *priv;

    g_return_if_fail(AI_IS_CLIENT(self));

    priv = ai_client_get_instance_private(self);

    if (priv->max_response_bytes == max_response_bytes)
        return;

    priv->max_response_bytes = max_response_bytes;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MAX_RESPONSE_BYTES]);
}

/**
 * ai_client_get_temperature:
 * @self: an #AiClient
 *
 * Gets the temperature setting.
 *
 * Returns: the temperature
 */
gdouble
ai_client_get_temperature(AiClient *self)
{
    AiClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLIENT(self), 1.0);

    priv = ai_client_get_instance_private(self);
    return priv->temperature;
}

/**
 * ai_client_set_temperature:
 * @self: an #AiClient
 * @temperature: the temperature (0.0 to 2.0)
 *
 * Sets the temperature for response generation.
 */
void
ai_client_set_temperature(
    AiClient *self,
    gdouble   temperature
){
    AiClientPrivate *priv;

    g_return_if_fail(AI_IS_CLIENT(self));

    priv = ai_client_get_instance_private(self);
    priv->temperature = CLAMP(temperature, 0.0, 2.0);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TEMPERATURE]);
}

/**
 * ai_client_get_system_prompt:
 * @self: an #AiClient
 *
 * Gets the default system prompt.
 *
 * Returns: (transfer none) (nullable): the system prompt
 */
const gchar *
ai_client_get_system_prompt(AiClient *self)
{
    AiClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLIENT(self), NULL);

    priv = ai_client_get_instance_private(self);
    return priv->system_prompt;
}

/**
 * ai_client_set_system_prompt:
 * @self: an #AiClient
 * @system_prompt: (nullable): the system prompt
 *
 * Sets the default system prompt for requests.
 */
void
ai_client_set_system_prompt(
    AiClient    *self,
    const gchar *system_prompt
){
    AiClientPrivate *priv;

    g_return_if_fail(AI_IS_CLIENT(self));

    priv = ai_client_get_instance_private(self);
    g_clear_pointer(&priv->system_prompt, g_free);
    priv->system_prompt = g_strdup(system_prompt);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_SYSTEM_PROMPT]);
}

AiHttpCredentials
ai_client_http_credentials(AiClient *self)
{
    AiClientClass *klass;
    g_autoptr(SoupMessage) probe = NULL;

    g_return_val_if_fail(AI_IS_CLIENT(self), AI_HTTP_CARRIES_CREDENTIALS);

    klass = AI_CLIENT_GET_CLASS(self);
    if (klass->add_auth_headers == NULL)
        return AI_HTTP_NO_CREDENTIALS;

    /*
     * The provider's own add_auth_headers() is the one place its key is
     * attached, so run it on a scratch message and look at the result:
     * no per-provider list of header names to keep in step.  The URL is
     * never sent anywhere.
     */
    probe = ai_http_message_new("GET", "http://ai-glib.invalid/", AI_HTTP_NO_CREDENTIALS);
    if (probe == NULL)
        return AI_HTTP_CARRIES_CREDENTIALS;

    klass->add_auth_headers(self, probe);

    return ai_http_request_has_credentials(soup_message_get_request_headers(probe), NULL)
           ? AI_HTTP_CARRIES_CREDENTIALS
           : AI_HTTP_NO_CREDENTIALS;
}

/**
 * ai_client_get_soup_session:
 * @self: an #AiClient
 *
 * Gets the SoupSession used for HTTP requests.
 *
 * Returns: (transfer none): the #SoupSession
 */
SoupSession *
ai_client_get_soup_session(AiClient *self)
{
    AiClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLIENT(self), NULL);

    priv = ai_client_get_instance_private(self);
    return priv->session;
}

/**
 * ai_client_chat_sync:
 * @self: an #AiClient
 * @messages: (element-type AiMessage): the conversation messages
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * Performs a synchronous chat completion request.
 * This is a convenience method that calls the async methods internally.
 *
 * Returns: (transfer full) (nullable): the #AiResponse, or %NULL on error
 */
AiResponse *
ai_client_chat_sync(
    AiClient      *self,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
){
    AiClientClass *klass;
    AiClientPrivate *priv;
    g_autoptr(JsonNode) request_json = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *request_body = NULL;
    g_autoptr(GBytes) response_bytes = NULL;
    g_autoptr(JsonParser) parser = NULL;
    JsonNode *response_json;
    const gchar *response_data;
    gsize response_len;

    g_return_val_if_fail(AI_IS_CLIENT(self), NULL);

    klass = AI_CLIENT_GET_CLASS(self);
    priv = ai_client_get_instance_private(self);

    g_return_val_if_fail(klass->build_request != NULL, NULL);
    g_return_val_if_fail(klass->parse_response != NULL, NULL);
    g_return_val_if_fail(klass->get_endpoint_url != NULL, NULL);

    /* Build request */
    request_json = klass->build_request(self, messages, priv->system_prompt,
                                        priv->max_tokens, NULL);
    if (request_json == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "Failed to build request");
        return NULL;
    }

    /* Serialize to JSON string */
    {
        g_autoptr(JsonGenerator) gen = json_generator_new();
        json_generator_set_root(gen, request_json);
        request_body = json_generator_to_data(gen, NULL);
    }

    /* Get endpoint URL */
    url = klass->get_endpoint_url(self);
    if (url == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                    "Failed to get endpoint URL");
        return NULL;
    }

    /* Create HTTP request */
    msg = ai_http_message_new("POST", url,
                              ai_client_http_credentials(self));
    if (msg == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "Failed to create HTTP request for URL: %s", url);
        return NULL;
    }

    /* Set headers */
    soup_message_headers_append(soup_message_get_request_headers(msg),
                                "Content-Type", "application/json");

    /* Add auth headers */
    if (klass->add_auth_headers != NULL)
    {
        klass->add_auth_headers(self, msg);
    }

    /* Set request body */
    {
        g_autoptr(GBytes) body_bytes =
            g_bytes_new(request_body, strlen(request_body));

        soup_message_set_request_body_from_bytes(msg, "application/json",
                                                 body_bytes);
        ai_wire_http_request(G_OBJECT(self), msg, body_bytes);
    }

    /*
     * Synchronous on purpose: this is the blocking API.  Async chat goes
     * through the providers' _async paths, which read with
     * ai_http_read_bounded_async() and do not sit on the main loop.
     */
    response_bytes = ai_http_read_bounded_sync(priv->session, msg,
                                               priv->max_response_bytes,
                                               cancellable, error);
    ai_wire_http_response(msg, response_bytes);
    if (response_bytes == NULL)
    {
        return NULL;
    }

    /* Check HTTP status */
    if (!SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(msg)))
    {
        guint status = soup_message_get_status(msg);

        ai_http_error_set_from_bytes(error, NULL, status,
                                     response_bytes);

        return NULL;
    }

    /* Parse response */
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

    if (!json_parser_load_from_data(parser, response_data, response_len, error))
    {
        return NULL;
    }

    response_json = json_parser_get_root(parser);

    return klass->parse_response(self, response_json, error);
}

/**
 * ai_client_get_effort_level:
 * @self: an #AiClient
 *
 * Gets the reasoning effort set with ai_client_set_effort_level().
 *
 * Returns: (transfer none) (nullable): the level name, or %NULL when the
 *   provider's default is used
 *
 * Since: 0.19.0
 */
const gchar *
ai_client_get_effort_level(AiClient *self)
{
    AiClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLIENT(self), NULL);
    priv = ai_client_get_instance_private(self);
    return priv->effort_level;
}

/**
 * ai_client_set_effort_level:
 * @self: an #AiClient
 * @effort_level: (nullable): "low", "medium", "high", "xhigh", "max", or
 *   %NULL (or "" or "default") for the provider's default
 *
 * Sets the reasoning effort requests ask for.  A name that is not one of
 * the levels is refused with a warning and leaves the setting unchanged,
 * since silently falling back to "medium" would send something the caller
 * did not choose.
 *
 * Since: 0.19.0
 */
void
ai_client_set_effort_level(
    AiClient    *self,
    const gchar *effort_level
){
    AiClientPrivate *priv;
    g_autofree gchar *canonical = NULL;

    g_return_if_fail(AI_IS_CLIENT(self));
    priv = ai_client_get_instance_private(self);

    /* "", "default" and NULL all mean: send no effort at all. */
    if (effort_level != NULL && effort_level[0] != '\0' &&
        g_ascii_strcasecmp(effort_level, "default") != 0)
    {
        if (!ai_effort_level_is_valid(effort_level))
        {
            g_warning("ai_client_set_effort_level: unknown effort level '%s'",
                      effort_level);
            return;
        }
        canonical = g_strdup(ai_effort_level_to_string(
            ai_effort_level_from_string(effort_level)));
    }

    if (g_strcmp0(priv->effort_level, canonical) == 0)
        return;

    g_free(priv->effort_level);
    priv->effort_level = g_steal_pointer(&canonical);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_EFFORT_LEVEL]);
}

/**
 * ai_client_get_effort_internal:
 * @self: an #AiClient
 * @level: (out): the level, when one is set
 *
 * For providers' build_request: whether an effort was chosen, and which.
 *
 * Returns: %TRUE when a level is set
 */
gboolean
ai_client_get_effort_internal(
    AiClient      *self,
    AiEffortLevel *level
){
    AiClientPrivate *priv;

    priv = ai_client_get_instance_private(self);
    if (priv->effort_level == NULL)
        return FALSE;
    *level = ai_effort_level_from_string(priv->effort_level);
    return TRUE;
}

/**
 * ai_client_effort_for_request_internal:
 * @self: an #AiClient
 * @model: the model the request goes to
 * @level: (out): the level to send
 *
 * The effort a request to @model should carry: the chosen level when the
 * model accepts it, otherwise the closest level it does accept, rounding
 * up (the lowest one not below the choice, else its highest).  Rounding up
 * is what makes "medium" turn thinking on for a model that only knows on
 * (high) and off (low).  FALSE when no level was chosen or @model takes
 * none, and the request must carry no effort field.
 *
 * Returns: %TRUE when @level is to be sent
 */
gboolean
ai_client_effort_for_request_internal(
    AiClient      *self,
    const gchar   *model,
    AiEffortLevel *level
){
    g_autoptr(GArray) levels = NULL;
    AiEffortLevel chosen;
    gboolean found = FALSE;
    guint i;

    if (!ai_client_get_effort_internal(self, &chosen))
        return FALSE;
    levels = ai_provider_get_supported_efforts(AI_PROVIDER(self), model);
    if (levels->len == 0)
        return FALSE;

    /* The levels are sorted low to high: take the first not below. */
    for (i = 0; i < levels->len && !found; i++)
    {
        AiEffortLevel candidate = g_array_index(levels, AiEffortLevel, i);

        if (candidate >= chosen)
        {
            *level = candidate;
            found = TRUE;
        }
    }
    if (!found)
        *level = g_array_index(levels, AiEffortLevel, levels->len - 1);
    return TRUE;
}
