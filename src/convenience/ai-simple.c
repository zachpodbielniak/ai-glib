/*
 * ai-simple.c - Simple convenience API for ai-glib
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-glib.h"

#include "core/ai-client.h"
#include "core/ai-cli-client.h"
#include "core/ai-config.h"
#include "core/ai-enums.h"
#include "core/ai-provider.h"
#include "model/ai-message.h"
#include "model/ai-response.h"

#include "convenience/ai-provider-factory.h"
#include "convenience/ai-simple.h"

struct _AiSimple
{
    GObject     parent_instance;

    AiConfig   *config;         /* owned reference */
    GObject    *provider;       /* owned — concrete provider (AiClient or AiCliClient subclass) */
    GList      *history;        /* element-type AiMessage, owned */
    gchar      *system_prompt;  /* owned, nullable */
};

G_DEFINE_TYPE(AiSimple, ai_simple, G_TYPE_OBJECT)

/*
 * ai_simple_create_provider:
 * @config: an #AiConfig
 * @name: (nullable): the provider to instantiate, an #AiAcpPreset's included
 * @model: (nullable): model override, or NULL for provider default
 *
 * Returns: (transfer full): a new provider as GObject, which is Ollama for
 *   a name nobody knows
 */
static GObject *
ai_simple_create_provider(
    AiConfig    *config,
    const gchar *name,
    const gchar *model
){
    GObject *provider = ai_provider_factory_new_with_model(name, model, NULL, config, NULL);

    if (provider == NULL)
        provider = ai_provider_factory_new_with_model("ollama", model, NULL, config, NULL);

    return provider;
}

/*
 * ai_simple_do_chat_sync:
 * @self: an #AiSimple
 * @messages: (element-type AiMessage): the messages to send
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * Internal helper that dispatches chat_sync to the correct base class
 * depending on whether the provider is an AiClient or AiCliClient.
 * Also sets the system prompt on the underlying provider before calling.
 *
 * Returns: (transfer full) (nullable): the #AiResponse
 */
static AiResponse *
ai_simple_do_chat_sync(
    AiSimple      *self,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
){
    /* Set system prompt on the underlying provider */
    if (AI_IS_CLIENT(self->provider))
    {
        ai_client_set_system_prompt(
            AI_CLIENT(self->provider), self->system_prompt);
        return ai_client_chat_sync(
            AI_CLIENT(self->provider), messages, cancellable, error);
    }
    else if (AI_IS_CLI_CLIENT(self->provider))
    {
        ai_cli_client_set_system_prompt(
            AI_CLI_CLIENT(self->provider), self->system_prompt);
        return ai_cli_client_chat_sync(
            AI_CLI_CLIENT(self->provider), messages, cancellable, error);
    }

    g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                        "Unknown provider type in AiSimple");
    return NULL;
}

static void
ai_simple_finalize(GObject *object)
{
    AiSimple *self = AI_SIMPLE(object);

    g_clear_object(&self->config);
    g_clear_object(&self->provider);
    g_list_free_full(self->history, g_object_unref);
    self->history = NULL;
    g_clear_pointer(&self->system_prompt, g_free);

    G_OBJECT_CLASS(ai_simple_parent_class)->finalize(object);
}

static void
ai_simple_class_init(AiSimpleClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = ai_simple_finalize;
}

static void
ai_simple_init(AiSimple *self)
{
    self->config = NULL;
    self->provider = NULL;
    self->history = NULL;
    self->system_prompt = NULL;
}

AiSimple *
ai_simple_new(void)
{
    g_autoptr(AiConfig) config = ai_config_new();

    return ai_simple_new_with_config(config);
}

AiSimple *
ai_simple_new_with_provider(
    AiProviderType  provider_type,
    const gchar    *model
){
    AiSimple *self;
    g_autoptr(AiConfig) config = NULL;

    self = g_object_new(AI_TYPE_SIMPLE, NULL);

    config = ai_config_new();
    self->config = (AiConfig *)g_steal_pointer(&config);
    self->provider = ai_simple_create_provider(
        self->config, ai_provider_type_to_string(provider_type), model);

    return self;
}

AiSimple *
ai_simple_new_with_config(AiConfig *config)
{
    AiSimple *self;
    g_autofree gchar *name = NULL;

    g_return_val_if_fail(config != NULL, NULL);

    self = g_object_new(AI_TYPE_SIMPLE, NULL);

    self->config = g_object_ref(config);
    name = ai_config_dup_default_provider_name(config);
    self->provider = ai_simple_create_provider(
        self->config, name, ai_config_get_default_model(config));

    return self;
}

gchar *
ai_simple_prompt(
    AiSimple      *self,
    const gchar   *prompt,
    GCancellable  *cancellable,
    GError       **error
){
    g_autoptr(AiMessage) msg = NULL;
    g_autoptr(AiResponse) response = NULL;
    GList *messages;

    g_return_val_if_fail(AI_IS_SIMPLE(self), NULL);
    g_return_val_if_fail(prompt != NULL, NULL);

    /* Build a single-message list */
    msg = ai_message_new_user(prompt);
    messages = g_list_append(NULL, msg);

    /* Send to the provider */
    response = ai_simple_do_chat_sync(self, messages, cancellable, error);
    g_list_free(messages);

    if (response == NULL)
        return NULL;

    return ai_response_get_text(response);
}

gchar *
ai_simple_chat(
    AiSimple      *self,
    const gchar   *prompt,
    GCancellable  *cancellable,
    GError       **error
){
    AiMessage *user_msg;
    g_autoptr(AiResponse) response = NULL;
    gchar *text;

    g_return_val_if_fail(AI_IS_SIMPLE(self), NULL);
    g_return_val_if_fail(prompt != NULL, NULL);

    /* Append user message to history */
    user_msg = ai_message_new_user(prompt);
    self->history = g_list_append(self->history, user_msg);

    /* Send the full history to the provider */
    response = ai_simple_do_chat_sync(
        self, self->history, cancellable, error);

    if (response == NULL)
        return NULL;

    /* Extract text and append assistant message to history */
    text = ai_response_get_text(response);
    if (text != NULL)
    {
        AiMessage *assistant_msg = ai_message_new_assistant(text);
        self->history = g_list_append(self->history, assistant_msg);
    }

    return text;
}

void
ai_simple_set_system_prompt(
    AiSimple    *self,
    const gchar *system_prompt
){
    g_return_if_fail(AI_IS_SIMPLE(self));

    g_free(self->system_prompt);
    self->system_prompt = g_strdup(system_prompt);
}

const gchar *
ai_simple_get_system_prompt(AiSimple *self)
{
    g_return_val_if_fail(AI_IS_SIMPLE(self), NULL);

    return self->system_prompt;
}

void
ai_simple_clear_history(AiSimple *self)
{
    g_return_if_fail(AI_IS_SIMPLE(self));

    g_list_free_full(self->history, g_object_unref);
    self->history = NULL;
}

AiProvider *
ai_simple_get_provider(AiSimple *self)
{
    g_return_val_if_fail(AI_IS_SIMPLE(self), NULL);

    return AI_PROVIDER(self->provider);
}

void
ai_simple_set_working_directory(
    AiSimple    *self,
    const gchar *dir
){
    g_return_if_fail(AI_IS_SIMPLE(self));

    if (AI_IS_CLI_CLIENT(self->provider))
        ai_cli_client_set_working_directory(AI_CLI_CLIENT(self->provider), dir);
}

void
ai_simple_set_effort_level(
    AiSimple    *self,
    const gchar *effort_level
){
    g_return_if_fail(AI_IS_SIMPLE(self));

    if (AI_IS_CLI_CLIENT(self->provider))
        ai_cli_client_set_effort_level(AI_CLI_CLIENT(self->provider), effort_level);
}

const gchar *
ai_simple_get_effort_level(AiSimple *self)
{
    g_return_val_if_fail(AI_IS_SIMPLE(self), "medium");

    if (AI_IS_CLI_CLIENT(self->provider))
        return ai_cli_client_get_effort_level(AI_CLI_CLIENT(self->provider));

    return "medium";
}
