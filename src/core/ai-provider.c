/*
 * ai-provider.c - Provider interface
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-provider.h"
#include "core/ai-client.h"
#include "core/ai-config.h"

#include <string.h>

G_DEFINE_INTERFACE(AiProvider, ai_provider, G_TYPE_OBJECT)

static void
ai_provider_default_init(AiProviderInterface *iface)
{
    /* Default implementations are NULL - subclasses must implement */
    (void)iface;
}

/**
 * ai_provider_get_provider_type:
 * @self: an #AiProvider
 *
 * Gets the provider type enumeration value for this provider.
 *
 * Returns: the #AiProviderType
 */
AiProviderType
ai_provider_get_provider_type(AiProvider *self)
{
    AiProviderInterface *iface;

    g_return_val_if_fail(AI_IS_PROVIDER(self), AI_PROVIDER_CLAUDE);

    iface = AI_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->get_provider_type != NULL, AI_PROVIDER_CLAUDE);

    return iface->get_provider_type(self);
}

/**
 * ai_provider_get_name:
 * @self: an #AiProvider
 *
 * Gets the human-readable provider name (e.g., "Claude", "OpenAI").
 *
 * Returns: (transfer none): the provider name
 */
const gchar *
ai_provider_get_name(AiProvider *self)
{
    AiProviderInterface *iface;

    g_return_val_if_fail(AI_IS_PROVIDER(self), NULL);

    iface = AI_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->get_name != NULL, NULL);

    return iface->get_name(self);
}

/**
 * ai_provider_get_default_model:
 * @self: an #AiProvider
 *
 * Gets the default model name for this provider.
 *
 * Returns: (transfer none) (nullable): the default model name, or %NULL
 *   if the caller must choose a model
 */
const gchar *
ai_provider_get_default_model(AiProvider *self)
{
    AiProviderInterface *iface;

    g_return_val_if_fail(AI_IS_PROVIDER(self), NULL);

    iface = AI_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->get_default_model != NULL, NULL);

    return iface->get_default_model(self);
}

/**
 * ai_provider_chat_async:
 * @self: an #AiProvider
 * @messages: (element-type AiMessage): the conversation messages
 * @system_prompt: (nullable): system prompt to use
 * @max_tokens: maximum tokens to generate
 * @tools: (nullable) (element-type AiTool): tools available to the model
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): callback to call when done
 * @user_data: user data for the callback
 *
 * Starts an asynchronous chat completion request.
 * Call ai_provider_chat_finish() from the callback to get the result.
 */
void
ai_provider_chat_async(
    AiProvider          *self,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiProviderInterface *iface;

    g_return_if_fail(AI_IS_PROVIDER(self));

    iface = AI_PROVIDER_GET_IFACE(self);
    g_return_if_fail(iface->chat_async != NULL);

    iface->chat_async(self, messages, system_prompt, max_tokens, tools,
                      cancellable, callback, user_data);
}

/**
 * ai_provider_chat_finish:
 * @self: an #AiProvider
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Finishes an asynchronous chat completion request started with
 * ai_provider_chat_async().
 *
 * Returns: (transfer full) (nullable): the #AiResponse, or %NULL on error
 */
AiResponse *
ai_provider_chat_finish(
    AiProvider    *self,
    GAsyncResult  *result,
    GError       **error
){
    AiProviderInterface *iface;

    g_return_val_if_fail(AI_IS_PROVIDER(self), NULL);

    iface = AI_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->chat_finish != NULL, NULL);

    return iface->chat_finish(self, result, error);
}

/**
 * ai_provider_list_models_async:
 * @self: an #AiProvider
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): callback to call when done
 * @user_data: user data for the callback
 *
 * Lists available models from the provider.
 */
void
ai_provider_list_models_async(
    AiProvider          *self,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiProviderInterface *iface;

    g_return_if_fail(AI_IS_PROVIDER(self));

    iface = AI_PROVIDER_GET_IFACE(self);
    g_return_if_fail(iface->list_models_async != NULL);

    iface->list_models_async(self, cancellable, callback, user_data);
}

/**
 * ai_provider_list_models_finish:
 * @self: an #AiProvider
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Finishes listing available models.
 *
 * Returns: (transfer full) (element-type utf8) (nullable): list of model names
 */
GList *
ai_provider_list_models_finish(
    AiProvider    *self,
    GAsyncResult  *result,
    GError       **error
){
    AiProviderInterface *iface;

    g_return_val_if_fail(AI_IS_PROVIDER(self), NULL);

    iface = AI_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->list_models_finish != NULL, NULL);

    return iface->list_models_finish(self, result, error);
}

/*
 * model_has_prefix:
 *
 * Whether @model (case-insensitively) starts with any of @prefixes, after
 * an optional "vendor/" prefix as gateways write it ("openai/o3").
 */
static gboolean
model_has_prefix(
    const gchar        *model,
    const gchar *const *prefixes
){
    const gchar *slash;
    guint i;

    if (model == NULL)
        return FALSE;
    slash = strrchr(model, '/');
    if (slash != NULL)
        model = slash + 1;
    for (i = 0; prefixes[i] != NULL; i++)
    {
        if (g_ascii_strncasecmp(model, prefixes[i], strlen(prefixes[i])) == 0)
            return TRUE;
    }
    return FALSE;
}

/*
 * efforts_add_range:
 *
 * Appends every level from @first to @last inclusive.
 */
static void
efforts_add_range(
    GArray        *levels,
    AiEffortLevel  first,
    AiEffortLevel  last
){
    gint level;

    for (level = (gint)first; level <= (gint)last; level++)
        g_array_append_val(levels, level);
}

/**
 * ai_provider_get_supported_efforts:
 * @self: an #AiProvider
 * @model: (nullable): the model to ask about, or %NULL for the provider's
 *   current or default model
 *
 * Which #AiEffortLevel values a request to @model may carry.  An empty
 * array means the model takes no effort at all, and a host should not
 * offer one (some APIs refuse the field for a model that does not reason).
 *
 * The answer comes from the model's name, not from the provider's API,
 * so it costs nothing and works offline:
 *
 * - Ollama: `gpt-oss` takes low, medium and high; the other thinking
 *   families (`qwen3`, `deepseek-r1`, `qwq`, `magistral`, `cogito`,
 *   `phi4-reasoning`, `granite3.3`, `deepseek-v3.1`) take low (thinking
 *   off) and high (thinking on); anything else takes none.
 * - Claude: every model from `claude-3-7` on takes low to max, as a
 *   thinking budget up to 4.6 and as `output_config.effort` from Opus 4.7
 *   on; older models take none.
 * - OpenAI: the `o1`, `o3`, `o4` and `gpt-5` families take low, medium
 *   and high; other models take none.
 * - Grok: `grok-3-mini` takes low and high; other models take none.
 * - Gemini: `gemini-2.5` and later take low to max, as a thinking budget.
 * - OpenAI-compatible: none, since the server behind it is unknown.
 * - The CLI agents: Claude Code and claude-tmux low to max, OpenCode low to
 *   max (`--variant`), Grok Build low to xhigh, Antigravity low to high;
 *   the others none.
 *
 * |[<!-- language="C" -->
 * g_autoptr(GArray) levels = ai_provider_get_supported_efforts(provider, "gpt-oss:20b");
 * guint i;
 *
 * for (i = 0; i < levels->len; i++)
 *     g_print("%s\n", ai_effort_level_to_string(g_array_index(levels, AiEffortLevel, i)));
 * ]|
 *
 * Returns: (transfer full) (element-type AiEffortLevel): the levels, low
 *   to high
 *
 * Since: 0.19.0
 */
GArray *
ai_provider_get_supported_efforts(
    AiProvider  *self,
    const gchar *model
){
    static const gchar *const ollama_levels[] = { "gpt-oss", NULL };
    static const gchar *const ollama_think[] = {
        "qwen3", "deepseek-r1", "qwq", "magistral", "cogito",
        "phi4-reasoning", "granite3.3", "deepseek-v3.1", NULL
    };
    static const gchar *const claude_old[] = {
        "claude-2", "claude-instant", "claude-3-opus", "claude-3-sonnet",
        "claude-3-haiku", "claude-3-5", NULL
    };
    static const gchar *const openai_reasoning[] = {
        "o1", "o3", "o4", "gpt-5", NULL
    };
    static const gchar *const grok_reasoning[] = { "grok-3-mini", NULL };
    static const gchar *const gemini_thinking[] = {
        "gemini-2.5", "gemini-3", "gemini-flash-latest", "gemini-pro-latest", NULL
    };
    GArray *levels;

    g_return_val_if_fail(AI_IS_PROVIDER(self), NULL);

    levels = g_array_new(FALSE, FALSE, sizeof(AiEffortLevel));
    if (model == NULL && AI_IS_CLIENT(self))
        model = ai_client_get_model(AI_CLIENT(self));
    if (model == NULL)
        model = ai_provider_get_default_model(self);

    switch (ai_provider_get_provider_type(self))
    {
        case AI_PROVIDER_OLLAMA:
            if (model_has_prefix(model, ollama_levels))
                efforts_add_range(levels, AI_EFFORT_LOW, AI_EFFORT_HIGH);
            else if (model_has_prefix(model, ollama_think))
            {
                AiEffortLevel low = AI_EFFORT_LOW;
                AiEffortLevel high = AI_EFFORT_HIGH;

                g_array_append_val(levels, low);
                g_array_append_val(levels, high);
            }
            break;
        case AI_PROVIDER_CLAUDE:
            if (model != NULL && !model_has_prefix(model, claude_old))
                efforts_add_range(levels, AI_EFFORT_LOW, AI_EFFORT_MAX);
            break;
        case AI_PROVIDER_OPENAI:
            if (model_has_prefix(model, openai_reasoning))
                efforts_add_range(levels, AI_EFFORT_LOW, AI_EFFORT_HIGH);
            break;
        case AI_PROVIDER_GROK:
            if (model_has_prefix(model, grok_reasoning))
            {
                AiEffortLevel low = AI_EFFORT_LOW;
                AiEffortLevel high = AI_EFFORT_HIGH;

                g_array_append_val(levels, low);
                g_array_append_val(levels, high);
            }
            break;
        case AI_PROVIDER_GEMINI:
            if (model_has_prefix(model, gemini_thinking))
                efforts_add_range(levels, AI_EFFORT_LOW, AI_EFFORT_MAX);
            break;
        case AI_PROVIDER_CLAUDE_CODE:
        case AI_PROVIDER_CLAUDE_TMUX:
        case AI_PROVIDER_OPENCODE:
            efforts_add_range(levels, AI_EFFORT_LOW, AI_EFFORT_MAX);
            break;
        case AI_PROVIDER_GROK_BUILD:
        case AI_PROVIDER_PI:
            /* Both take max as another word for xhigh. */
            efforts_add_range(levels, AI_EFFORT_LOW, AI_EFFORT_XHIGH);
            break;
        case AI_PROVIDER_ANTIGRAVITY:
            efforts_add_range(levels, AI_EFFORT_LOW, AI_EFFORT_HIGH);
            break;
        default:
            break;
    }
    return levels;
}

/**
 * ai_url_is_loopback:
 * @url: (nullable): a URL such as "http://localhost:11434"
 *
 * Whether @url names this machine: the host is `localhost`, a name under
 * `.localhost`, an address in 127.0.0.0/8, or `::1`.  No name is
 * resolved, so a hostname that happens to resolve to a loopback address
 * still counts as remote -- the safe direction to be wrong in.
 *
 * Returns: %TRUE for a loopback URL
 *
 * Since: 0.19.0
 */
gboolean
ai_url_is_loopback(const gchar *url)
{
    g_autoptr(GUri) uri = NULL;
    g_autoptr(GInetAddress) address = NULL;
    g_autofree gchar *host = NULL;
    const gchar *raw;
    gsize len;

    if (url == NULL || url[0] == '\0')
        return FALSE;
    uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
    if (uri == NULL)
        return FALSE;
    raw = g_uri_get_host(uri);
    if (raw == NULL || raw[0] == '\0')
        return FALSE;

    /* GUri keeps an IPv6 literal's brackets off already; be sure. */
    len = strlen(raw);
    if (raw[0] == '[' && len > 2 && raw[len - 1] == ']')
        host = g_strndup(raw + 1, len - 2);
    else
        host = g_ascii_strdown(raw, -1);

    if (g_strcmp0(host, "localhost") == 0 || g_str_has_suffix(host, ".localhost"))
        return TRUE;
    address = g_inet_address_new_from_string(host);
    return address != NULL && g_inet_address_get_is_loopback(address);
}

/**
 * ai_provider_is_local:
 * @self: an #AiProvider
 *
 * Whether a request from @self stays on this machine.  Only an Ollama or
 * OpenAI-compatible provider whose base URL is a loopback address (see
 * ai_url_is_loopback()) is local, and for Ollama not with one of its cloud
 * models (ai_model_is_cloud()), which the local server forwards to
 * ollama.com.  Every hosted API is remote, and so is
 * every CLI agent, since the agent sends the conversation to its vendor.
 *
 * A host that warns before sending data off the machine asks this.
 *
 * Returns: %TRUE when nothing leaves the machine
 *
 * Since: 0.19.0
 */
gboolean
ai_provider_is_local(AiProvider *self)
{
    AiProviderType type;
    AiConfig *config;

    g_return_val_if_fail(AI_IS_PROVIDER(self), FALSE);

    type = ai_provider_get_provider_type(self);
    if (type != AI_PROVIDER_OLLAMA && type != AI_PROVIDER_OPENAI_COMPATIBLE)
        return FALSE;
    if (!AI_IS_CLIENT(self))
        return FALSE;
    /*
     * Ollama's cloud models ("kimi-k3:cloud", "gemma4:31b-cloud") are
     * forwarded by the local server to ollama.com: remote, whatever the
     * address.
     */
    if (type == AI_PROVIDER_OLLAMA && ai_model_is_cloud(ai_client_get_model(AI_CLIENT(self))))
        return FALSE;
    config = ai_client_get_config(AI_CLIENT(self));
    if (config == NULL)
        return FALSE;
    return ai_url_is_loopback(ai_config_get_base_url(config, type));
}

/**
 * ai_model_is_cloud:
 * @model: (nullable): an Ollama model name
 *
 * Whether @model is one of Ollama's cloud models: a name ending in
 * ":cloud" or "-cloud" ("kimi-k3:cloud", "gemma4:31b-cloud").  The local
 * Ollama server sends their prompts on to ollama.com, so
 * ai_provider_is_local() answers %FALSE for them.
 *
 * Returns: %TRUE for a cloud model
 *
 * Since: 0.19.1
 */
gboolean
ai_model_is_cloud(const gchar *model)
{
    g_autofree gchar *lower = NULL;

    if (model == NULL || model[0] == '\0')
        return FALSE;
    lower = g_ascii_strdown(model, -1);
    return g_str_has_suffix(lower, ":cloud") || g_str_has_suffix(lower, "-cloud");
}
