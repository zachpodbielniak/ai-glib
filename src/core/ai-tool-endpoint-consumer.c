/*
 * ai-tool-endpoint-consumer.c - A provider that can be handed tools
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "core/ai-tool-endpoint-consumer.h"
#include "core/ai-error.h"

G_DEFINE_INTERFACE (AiToolEndpointConsumer, ai_tool_endpoint_consumer,
                    G_TYPE_OBJECT)

static void
ai_tool_endpoint_consumer_default_init (
    AiToolEndpointConsumerInterface *iface
){
    (void)iface;
}

/**
 * ai_tool_endpoint_consumer_get_supported_kinds:
 * @self: an #AiToolEndpointConsumer
 *
 * The #AiAgentEndpoint kinds @self can be handed.
 *
 * A host asks this before minting anything, so that a credential is
 * never created for a provider that cannot receive it -- a live token
 * nothing consumes is a secret with no purpose.
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): the
 *   kinds, or %NULL if this consumer accepts none
 */
const gchar * const *
ai_tool_endpoint_consumer_get_supported_kinds (AiToolEndpointConsumer *self)
{
    AiToolEndpointConsumerInterface *iface;

    g_return_val_if_fail(AI_IS_TOOL_ENDPOINT_CONSUMER(self), NULL);

    iface = AI_TOOL_ENDPOINT_CONSUMER_GET_IFACE(self);
    if (iface->get_supported_kinds == NULL)
    {
        return NULL;
    }

    return iface->get_supported_kinds(self);
}

/**
 * ai_tool_endpoint_consumer_supports_kind:
 * @self: an #AiToolEndpointConsumer
 * @kind: an endpoint kind
 *
 * Returns: whether @self accepts an endpoint of @kind
 */
gboolean
ai_tool_endpoint_consumer_supports_kind (
    AiToolEndpointConsumer *self,
    const gchar            *kind
){
    const gchar * const *kinds;
    gsize i;

    g_return_val_if_fail(AI_IS_TOOL_ENDPOINT_CONSUMER(self), FALSE);
    g_return_val_if_fail(kind != NULL, FALSE);

    kinds = ai_tool_endpoint_consumer_get_supported_kinds(self);
    if (kinds == NULL)
    {
        return FALSE;
    }

    for (i = 0; kinds[i] != NULL; i++)
    {
        if (g_strcmp0(kinds[i], kind) == 0)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/**
 * ai_tool_endpoint_consumer_apply:
 * @self: an #AiToolEndpointConsumer
 * @endpoint: (nullable): the endpoint, or %NULL to revoke
 * @error: return location for a #GError
 *
 * Points @self at the tools @endpoint describes.
 *
 * A %NULL @endpoint revokes: an implementation must undo there exactly
 * what it did on apply, so that a provisioned credential leaves no trace
 * once the run that owned it is over.
 *
 * Applying is the only operation, and there is deliberately no property
 * setter for it: it can fail -- an unsupported kind, a temporary
 * directory that could not be created -- and a property setter has
 * nowhere to put a #GError.  Watch `notify::tool-endpoint` for changes.
 *
 * This blocks: a consumer may read the endpoint's file, or build and
 * remove a directory, before it returns (ACP, Codex and Grok Build do,
 * on a worker this call waits for).  Never call it from a thread running
 * a main loop that must keep dispatching -- a daemon's, a window's; use
 * ai_tool_endpoint_consumer_apply_async() there.  It is for programs and
 * threads that may wait.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_tool_endpoint_consumer_apply (
    AiToolEndpointConsumer *self,
    const AiAgentEndpoint  *endpoint,
    GError                **error
){
    AiToolEndpointConsumerInterface *iface;

    g_return_val_if_fail(AI_IS_TOOL_ENDPOINT_CONSUMER(self), FALSE);
    g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

    iface = AI_TOOL_ENDPOINT_CONSUMER_GET_IFACE(self);
    if (iface->apply_endpoint == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "%s cannot be handed a tool endpoint",
                    G_OBJECT_TYPE_NAME(self));
        return FALSE;
    }

    return iface->apply_endpoint(self, endpoint, error);
}

/* Fallback for an implementation with no asynchronous apply: it does no
 * I/O to apply, so its synchronous apply runs here on the caller and the
 * answer is delivered from the caller's context like any async result. */
static void
apply_inline (
    AiToolEndpointConsumer *self,
    const AiAgentEndpoint  *endpoint,
    GTask                  *task
){
    AiToolEndpointConsumerInterface *iface;
    GError *error = NULL;

    iface = AI_TOOL_ENDPOINT_CONSUMER_GET_IFACE(self);
    if (iface->apply_endpoint == NULL)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "%s cannot be handed a tool endpoint",
                                G_OBJECT_TYPE_NAME(self));
        return;
    }
    if (!iface->apply_endpoint(self, endpoint, &error))
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
}

/**
 * ai_tool_endpoint_consumer_apply_async:
 * @self: an #AiToolEndpointConsumer
 * @endpoint: (nullable): the endpoint, or %NULL to revoke
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (closure user_data): called when the endpoint
 *   is applied or refused
 * @user_data: data for @callback
 *
 * Does what ai_tool_endpoint_consumer_apply() does without blocking the
 * caller: whatever file I/O the consumer needs runs on a worker, and the
 * consumer's state changes -- the endpoint in force, `notify::tool-endpoint`
 * -- happen on the caller's thread-default context, when @callback runs.
 * This is the form a main loop calls.
 *
 * @endpoint is copied; it need not outlive this call.  Until @callback
 * runs the previous endpoint stays in force.  Start one apply at a time
 * on a consumer, and finish it before starting a turn that should see it.
 * A cancel stops work that has not started; work already done is still
 * reported, so the answer always matches the consumer's state.
 *
 * Since: 0.22.3
 */
void
ai_tool_endpoint_consumer_apply_async (
    AiToolEndpointConsumer *self,
    const AiAgentEndpoint  *endpoint,
    GCancellable           *cancellable,
    GAsyncReadyCallback     callback,
    gpointer                user_data
){
    AiToolEndpointConsumerInterface *iface;
    GTask *task;

    g_return_if_fail(AI_IS_TOOL_ENDPOINT_CONSUMER(self));
    g_return_if_fail(cancellable == NULL || G_IS_CANCELLABLE(cancellable));

    iface = AI_TOOL_ENDPOINT_CONSUMER_GET_IFACE(self);
    if (iface->apply_endpoint_async != NULL && iface->apply_endpoint_finish != NULL)
    {
        iface->apply_endpoint_async(self, endpoint, cancellable, callback, user_data);
        return;
    }

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, ai_tool_endpoint_consumer_apply_async);
    g_task_set_check_cancellable(task, FALSE);
    apply_inline(self, endpoint, task);
    g_object_unref(task);
}

/**
 * ai_tool_endpoint_consumer_apply_finish:
 * @self: an #AiToolEndpointConsumer
 * @result: the #GAsyncResult passed to the callback
 * @error: return location for a #GError
 *
 * Finishes ai_tool_endpoint_consumer_apply_async().  On failure no
 * endpoint is in force, as with ai_tool_endpoint_consumer_apply(): a
 * half-applied grant is worse than none.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.22.3
 */
gboolean
ai_tool_endpoint_consumer_apply_finish (
    AiToolEndpointConsumer *self,
    GAsyncResult           *result,
    GError                **error
){
    AiToolEndpointConsumerInterface *iface;

    g_return_val_if_fail(AI_IS_TOOL_ENDPOINT_CONSUMER(self), FALSE);
    g_return_val_if_fail(G_IS_ASYNC_RESULT(result), FALSE);
    g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

    if (g_async_result_is_tagged(result, ai_tool_endpoint_consumer_apply_async))
        return g_task_propagate_boolean(G_TASK(result), error);

    iface = AI_TOOL_ENDPOINT_CONSUMER_GET_IFACE(self);
    g_return_val_if_fail(iface->apply_endpoint_finish != NULL, FALSE);
    return iface->apply_endpoint_finish(self, result, error);
}

/**
 * ai_tool_endpoint_consumer_clear:
 * @self: an #AiToolEndpointConsumer
 * @error: return location for a #GError
 *
 * Revokes whatever endpoint is in force.  Equivalent to
 * ai_tool_endpoint_consumer_apply() with %NULL, and named because a
 * revoke reads badly as an apply of nothing.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_tool_endpoint_consumer_clear (
    AiToolEndpointConsumer *self,
    GError                **error
){
    return ai_tool_endpoint_consumer_apply(self, NULL, error);
}

/**
 * ai_tool_endpoint_consumer_get_endpoint:
 * @self: an #AiToolEndpointConsumer
 *
 * Returns: (transfer none) (nullable): the endpoint in force, or %NULL
 */
const AiAgentEndpoint *
ai_tool_endpoint_consumer_get_endpoint (AiToolEndpointConsumer *self)
{
    AiToolEndpointConsumerInterface *iface;

    g_return_val_if_fail(AI_IS_TOOL_ENDPOINT_CONSUMER(self), NULL);

    iface = AI_TOOL_ENDPOINT_CONSUMER_GET_IFACE(self);
    if (iface->get_endpoint == NULL)
    {
        return NULL;
    }

    return iface->get_endpoint(self);
}
