/*
 * ai-mock-provider.c - A scriptable provider, for tests
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "agent/ai-mock-provider.h"
#include "core/ai-event.h"
#include "core/ai-event-source.h"
#include "core/ai-streamable.h"

#include "core/ai-error.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-use.h"

typedef enum
{
    SCRIPTED_TEXT,
    SCRIPTED_TOOL_USE,
    SCRIPTED_ERROR
} ScriptedKind;

typedef struct
{
    ScriptedKind kind;
    gchar *a;          /* text, tool name, or error message */
    gchar *b;          /* tool input JSON */
} Scripted;

struct _AiMockProvider
{
    GObject parent_instance;

    GQueue *script;      /* Scripted* */
    gchar  *fallback;
    guint   call_count;
    guint   stream_calls;   /* how many went down the streaming path */
    guint   delay_ms;
    gint    input_tokens;   /* both 0: no usage */
    gint    output_tokens;
    GList  *last_messages;  /* AiMessage, owned snapshot */
    gchar  *last_system_prompt;
};

static void ai_mock_provider_provider_init (AiProviderInterface *iface);
static void ai_mock_provider_streamable_init (AiStreamableInterface *iface);

G_DEFINE_TYPE_WITH_CODE (AiMockProvider, ai_mock_provider, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                               ai_mock_provider_provider_init)
                         G_IMPLEMENT_INTERFACE (AI_TYPE_STREAMABLE,
                                               ai_mock_provider_streamable_init)
                         G_IMPLEMENT_INTERFACE (AI_TYPE_EVENT_SOURCE, NULL))

static void
scripted_free (gpointer data)
{
    Scripted *s = data;

    if (s == NULL) return;
    g_free(s->a);
    g_free(s->b);
    g_free(s);
}

static void
ai_mock_provider_finalize (GObject *object)
{
    AiMockProvider *self = AI_MOCK_PROVIDER(object);

    g_queue_free_full(self->script, scripted_free);
    g_free(self->fallback);
    g_clear_pointer(&self->last_system_prompt, g_free);
    g_list_free_full(self->last_messages, g_object_unref);

    G_OBJECT_CLASS(ai_mock_provider_parent_class)->finalize(object);
}

static void
ai_mock_provider_class_init (AiMockProviderClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = ai_mock_provider_finalize;
}

static void
ai_mock_provider_init (AiMockProvider *self)
{
    self->script   = g_queue_new();
    self->fallback = g_strdup("(mock: script exhausted)");
}

AiMockProvider *
ai_mock_provider_new (void)
{
    return g_object_new(AI_TYPE_MOCK_PROVIDER, NULL);
}

static void
push (AiMockProvider *self, ScriptedKind kind, const gchar *a, const gchar *b)
{
    Scripted *s = g_new0(Scripted, 1);

    s->kind = kind;
    s->a = g_strdup(a);
    s->b = g_strdup(b);
    g_queue_push_tail(self->script, s);
}

void
ai_mock_provider_push_text (AiMockProvider *self, const gchar *text)
{
    g_return_if_fail(AI_IS_MOCK_PROVIDER(self));
    push(self, SCRIPTED_TEXT, text, NULL);
}

void
ai_mock_provider_push_tool_use (AiMockProvider *self, const gchar *tool_name,
                                const gchar *input_json)
{
    g_return_if_fail(AI_IS_MOCK_PROVIDER(self));
    push(self, SCRIPTED_TOOL_USE, tool_name, input_json ? input_json : "{}");
}

void
ai_mock_provider_push_error (AiMockProvider *self, const gchar *message)
{
    g_return_if_fail(AI_IS_MOCK_PROVIDER(self));
    push(self, SCRIPTED_ERROR, message, NULL);
}

void
ai_mock_provider_set_fallback (AiMockProvider *self, const gchar *text)
{
    g_return_if_fail(AI_IS_MOCK_PROVIDER(self));
    g_free(self->fallback);
    self->fallback = g_strdup(text);
}

guint
ai_mock_provider_get_call_count (AiMockProvider *self)
{
    g_return_val_if_fail(AI_IS_MOCK_PROVIDER(self), 0);
    return self->call_count;
}

void
ai_mock_provider_set_delay_ms (AiMockProvider *self, guint ms)
{
    g_return_if_fail(AI_IS_MOCK_PROVIDER(self));
    self->delay_ms = ms;
}

void
ai_mock_provider_set_usage (AiMockProvider *self, gint input_tokens,
                            gint output_tokens)
{
    g_return_if_fail(AI_IS_MOCK_PROVIDER(self));
    self->input_tokens = input_tokens;
    self->output_tokens = output_tokens;
}

/* ── AiProvider ──────────────────────────────────────────────────── */

static AiProviderType
mock_get_provider_type (AiProvider *self)
{
    (void)self;
    return AI_PROVIDER_OLLAMA;
}

static const gchar *
mock_get_name (AiProvider *self)
{
    (void)self;
    return "mock";
}

static const gchar *
mock_get_default_model (AiProvider *self)
{
    (void)self;
    return "mock-model";
}

static AiResponse *
build_response (AiMockProvider *self, Scripted *s, GError **error)
{
    g_autoptr(AiResponse) response = ai_response_new("mock-id", "mock-model");

    if (self->input_tokens > 0 || self->output_tokens > 0)
    {
        g_autoptr(AiUsage) usage =
            ai_usage_new(self->input_tokens, self->output_tokens);

        ai_response_set_usage(response, usage);
    }

    if (s == NULL)
    {
        g_autoptr(AiTextContent) text = ai_text_content_new(self->fallback);
        ai_response_add_content_block(response,
            (AiContentBlock *)g_steal_pointer(&text));
        return (AiResponse *)g_steal_pointer(&response);
    }

    switch (s->kind)
    {
        case SCRIPTED_ERROR:
            g_set_error(error, AI_ERROR, AI_ERROR_SERVER_ERROR, "%s", s->a);
            return NULL;

        case SCRIPTED_TOOL_USE:
        {
            g_autoptr(AiToolUse) tu =
                ai_tool_use_new_from_json_string("mock-tool-1", s->a, s->b);
            ai_response_add_content_block(response,
                (AiContentBlock *)g_steal_pointer(&tu));
            break;
        }

        case SCRIPTED_TEXT:
        default:
        {
            g_autoptr(AiTextContent) text = ai_text_content_new(s->a);
            ai_response_add_content_block(response,
                (AiContentBlock *)g_steal_pointer(&text));
            break;
        }
    }

    return (AiResponse *)g_steal_pointer(&response);
}

typedef struct
{
    GTask          *task;
    AiMockProvider *self;
    Scripted       *scripted;
} DeferredReply;

static gboolean
deliver (gpointer user_data)
{
    DeferredReply *d = user_data;
    g_autoptr(GError) error = NULL;
    AiResponse *response;

    response = build_response(d->self, d->scripted, &error);
    if (response == NULL)
        g_task_return_error(d->task, g_steal_pointer(&error));
    else
        g_task_return_pointer(d->task, response, g_object_unref);

    /* g_task_return_* does NOT consume the reference from g_task_new,
     * which is the leak this library has already been bitten by once. */
    g_clear_object(&d->task);
    scripted_free(d->scripted);
    g_object_unref(d->self);
    g_free(d);
    return G_SOURCE_REMOVE;
}

static void
mock_chat_async (AiProvider *provider, GList *messages,
                 const gchar *system_prompt, gint max_tokens, GList *tools,
                 GCancellable *cancellable, GAsyncReadyCallback callback,
                 gpointer user_data)
{
    AiMockProvider *self = AI_MOCK_PROVIDER(provider);
    DeferredReply *d;
    GList *iter;

    (void)max_tokens; (void)tools;

    self->call_count++;
    g_free(self->last_system_prompt);
    self->last_system_prompt = g_strdup(system_prompt);

    g_list_free_full(self->last_messages, g_object_unref);
    self->last_messages = NULL;
    for (iter = messages; iter != NULL; iter = iter->next)
    {
        self->last_messages = g_list_append(
            self->last_messages, g_object_ref(iter->data));
    }

    d = g_new0(DeferredReply, 1);
    d->task     = g_task_new(self, cancellable, callback, user_data);
    d->self     = g_object_ref(self);
    d->scripted = g_queue_pop_head(self->script);

    /* Always deferred, even with no delay: replying synchronously from
     * inside chat_async would let a caller's completion handler run
     * before its own call returned, which no real provider does and
     * which would let a test pass against a re-entrancy bug. */
    if (self->delay_ms > 0)
        g_timeout_add_full(G_PRIORITY_DEFAULT, self->delay_ms, deliver, d, NULL);
    else
        g_idle_add(deliver, d);
}

static AiResponse *
mock_chat_finish (AiProvider *provider, GAsyncResult *result, GError **error)
{
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

/*
 * AiStreamable, so the streaming half of AiToolExecutor can be tested
 * without a network or a subprocess.
 *
 * The scripted reply is delivered whole rather than a character at a time:
 * what the tests need is that the streaming *path* is taken and produces the
 * same response the non-streaming one would, not a simulation of typing.
 * Per-token behaviour belongs to the real providers and is covered against
 * their own wire formats.
 */
static void
mock_stream_deliver_events (AiMockProvider *self, AiResponse *response)
{
    g_autofree gchar *text = NULL;
    GList *tool_uses;
    GList *iter;

    {
        g_autoptr(AiEvent) event = ai_event_new (AI_EVENT_STREAM_START);
        ai_event_source_emit (AI_EVENT_SOURCE (self), event);
    }

    text = ai_response_get_text (response);

    if (text != NULL && text[0] != '\0')
    {
        g_autoptr(AiEvent) event = ai_event_new_text_delta (text);

        g_signal_emit_by_name (self, "delta", text);
        ai_event_source_emit (AI_EVENT_SOURCE (self), event);
    }

    tool_uses = ai_response_get_tool_uses (response);

    for (iter = tool_uses; iter != NULL; iter = iter->next)
    {
        g_autoptr(AiEvent) event = ai_event_new_tool_started (iter->data);
        ai_event_source_emit (AI_EVENT_SOURCE (self), event);
    }

    g_list_free (tool_uses);

    {
        g_autoptr(AiEvent) event = ai_event_new (AI_EVENT_STREAM_END);
        ai_event_source_emit (AI_EVENT_SOURCE (self), event);
    }
}

static void
on_mock_stream_inner_done (
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    AiMockProvider *self = AI_MOCK_PROVIDER (source);
    GTask *task = user_data;
    g_autoptr(AiResponse) response = NULL;
    g_autoptr(GError) error = NULL;

    response = mock_chat_finish (AI_PROVIDER (self), result, &error);

    if (response == NULL)
    {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }

    self->stream_calls++;
    mock_stream_deliver_events (self, response);

    g_task_return_pointer (task, g_steal_pointer (&response), g_object_unref);
    g_object_unref (task);
}

static void
mock_chat_stream_async (AiStreamable *streamable, GList *messages,
                        const gchar *system_prompt, gint max_tokens,
                        GList *tools, GCancellable *cancellable,
                        GAsyncReadyCallback callback, gpointer user_data)
{
    AiMockProvider *self = AI_MOCK_PROVIDER (streamable);
    GTask *task = g_task_new (self, cancellable, callback, user_data);

    /*
     * Reuse the scripted reply machinery rather than duplicating it, so a
     * script behaves identically whichever path a test drives it down.
     */
    mock_chat_async (AI_PROVIDER (self), messages, system_prompt, max_tokens,
                     tools, cancellable, on_mock_stream_inner_done, task);
}

static AiResponse *
mock_chat_stream_finish (AiStreamable *streamable, GAsyncResult *result,
                         GError **error)
{
    (void)streamable;
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
ai_mock_provider_streamable_init (AiStreamableInterface *iface)
{
    iface->chat_stream_async  = mock_chat_stream_async;
    iface->chat_stream_finish = mock_chat_stream_finish;
}

static void
ai_mock_provider_provider_init (AiProviderInterface *iface)
{
    iface->get_provider_type = mock_get_provider_type;
    iface->get_name          = mock_get_name;
    iface->get_default_model = mock_get_default_model;
    iface->chat_async        = mock_chat_async;
    iface->chat_finish       = mock_chat_finish;
}

/**
 * ai_mock_provider_get_stream_call_count:
 * @self: an #AiMockProvider
 *
 * How many turns were driven through ai_streamable_chat_stream_async()
 * rather than ai_provider_chat_async().
 *
 * This is what lets a test assert that a caller actually took the streaming
 * path, rather than that it merely produced the right answer -- the two
 * paths agree on the answer by design, so the answer alone proves nothing.
 *
 * Returns: the number of streamed turns
 */
guint
ai_mock_provider_get_stream_call_count (AiMockProvider *self)
{
    g_return_val_if_fail (AI_IS_MOCK_PROVIDER (self), 0);

    return self->stream_calls;
}

/**
 * ai_mock_provider_get_last_system_prompt:
 * @self: an #AiMockProvider
 *
 * The system prompt of the most recent turn.
 *
 * Captured because the system prompt is where #AiConversation puts
 * carried native context, and a test asserting only on the conversation's
 * own getter would pass against an implementation that harvested
 * perfectly and then never sent it.
 *
 * Returns: (transfer none) (nullable): the prompt, or %NULL
 */
const gchar *
ai_mock_provider_get_last_system_prompt (AiMockProvider *self)
{
    g_return_val_if_fail (AI_IS_MOCK_PROVIDER (self), NULL);

    return self->last_system_prompt;
}

/**
 * ai_mock_provider_get_last_messages:
 * @self: an #AiMockProvider
 *
 * The canonical messages supplied to the most recent request.
 *
 * This makes context handoff and serializer tests observable without a
 * network service. The snapshot is replaced by the next request.
 *
 * Returns: (transfer none) (element-type AiMessage): the last request
 */
GList *
ai_mock_provider_get_last_messages (AiMockProvider *self)
{
    g_return_val_if_fail (AI_IS_MOCK_PROVIDER (self), NULL);

    return self->last_messages;
}
