/*
 * ai-agent.c - One agent run
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "agent/ai-agent.h"
#include "agent/ai-agent-private.h"
#include "agent/ai-json-schema.h"
#include "agent/ai-transcript-folder-private.h"
#include "core/ai-cli-client.h"
#include "core/ai-client.h"
#include "core/ai-error.h"
#include "core/ai-session-limit.h"
#include "harness/ai-limit-recovery.h"
#include "core/ai-event-source.h"

#include <string.h>

/* A record of a long agent is rewritten after every turn. */
#define HISTORY_MAX (2000)

struct _AiAgent
{
    GObject parent_instance;

    gchar          *id;
    AiProvider     *provider;
    AiToolExecutor *executor;
    AiBudget       *budget;
    GCancellable   *cancellable;

    gchar          *system_prompt;
    gchar          *model;
    gchar          *description;
    gint            max_tokens;

    AiAgentState    state;
    gchar          *result;
    GError         *error;

    /* Wall clock.  Banked when the agent stops: a finished agent should
     * keep reporting what it took, not go on counting for as long as the
     * record is kept, and a follow-up adds to it. */
    gint64          started_us;
    gint64          banked_us;

    /* Everything said to it and by it, oldest first, and the part of the
     * current run not yet folded in.  Both owned, AiMessage. */
    GList          *history;
    GList          *run_messages;
    GPtrArray      *steered;       /* gchar*: words this run took */
    gboolean        in_run;
    guint           runs;
    AiTranscriptFolder *folder;

    gchar          *provider_name;
    gchar          *working_directory;
    gchar          *project;
    gchar          *machine;
    gchar          *group;
    AiAgentWorker  *worker;        /* NULL: the brigade's */

    AiAgentIsolation *isolation;   /* NULL: the brigade's, if isolated */
    gboolean        isolated;
    gchar          *sandbox;       /* where the run happens instead */
    GHashTable     *sandbox_env;
    gchar          *session_directory;

    gboolean        unpriced;      /* a turn nobody put a price on */
    gboolean        has_diffstat;
    guint           files;
    guint           added;
    guint           removed;

    AiJsonSchema   *schema;
    gchar          *output;        /* JSON that fits it */

    /* The call somebody is being asked about, and the source that says so
     * once the question has outlived the emission that asked it. */
    AiToolUse      *pending_approval;
    GSource        *approval_source;
    gboolean        approval_announced;

    gboolean        dormant;
    gchar         **saved_tools;
    gchar          *saved_session; /* of a provider not built yet */
};

static void
ai_agent_event_source_init (AiEventSourceInterface *iface)
{
    (void)iface;
}

G_DEFINE_TYPE_WITH_CODE (AiAgent, ai_agent, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (AI_TYPE_EVENT_SOURCE,
                                                ai_agent_event_source_init))

enum
{
    SIGNAL_STATE_CHANGED,
    SIGNAL_PROGRESS,
    SIGNAL_TOOL_CALLED,
    SIGNAL_FINISHED,
    SIGNAL_APPROVAL_CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
ai_agent_finalize (GObject *object)
{
    AiAgent *self = AI_AGENT(object);

    g_clear_pointer(&self->id, g_free);
    g_clear_pointer(&self->system_prompt, g_free);
    g_clear_pointer(&self->model, g_free);
    g_clear_pointer(&self->description, g_free);
    g_clear_pointer(&self->result, g_free);
    g_clear_pointer(&self->budget, ai_budget_free);
    g_clear_error(&self->error);
    g_clear_object(&self->provider);
    g_clear_object(&self->executor);
    g_clear_object(&self->cancellable);

    /* By the source, not by its id: this can run on another context. */
    if (self->approval_source != NULL)
    {
        g_source_destroy(self->approval_source);
        g_clear_pointer(&self->approval_source, g_source_unref);
    }
    g_clear_object(&self->pending_approval);
    g_clear_list(&self->history, g_object_unref);
    g_clear_list(&self->run_messages, g_object_unref);
    g_clear_pointer(&self->steered, g_ptr_array_unref);
    g_clear_pointer(&self->folder, ai_transcript_folder_free);
    g_clear_pointer(&self->provider_name, g_free);
    g_clear_pointer(&self->working_directory, g_free);
    g_clear_pointer(&self->project, g_free);
    g_clear_pointer(&self->machine, g_free);
    g_clear_pointer(&self->group, g_free);
    g_clear_object(&self->worker);
    g_clear_object(&self->isolation);
    g_clear_pointer(&self->sandbox, g_free);
    g_clear_pointer(&self->sandbox_env, g_hash_table_unref);
    g_clear_pointer(&self->session_directory, g_free);
    g_clear_pointer(&self->schema, ai_json_schema_unref);
    g_clear_pointer(&self->output, g_free);
    g_clear_pointer(&self->saved_tools, g_strfreev);
    g_clear_pointer(&self->saved_session, g_free);

    G_OBJECT_CLASS(ai_agent_parent_class)->finalize(object);
}

static void
ai_agent_class_init (AiAgentClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = ai_agent_finalize;

    /**
     * AiAgent::state-changed:
     * @self: the #AiAgent
     * @old_state: the previous #AiAgentState
     * @new_state: the current one
     */
    signals[SIGNAL_STATE_CHANGED] = g_signal_new(
        "state-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_INT, G_TYPE_INT);

    /**
     * AiAgent::progress:
     * @self: the #AiAgent
     * @turns: turns completed
     * @in_tokens: cumulative input tokens
     * @out_tokens: cumulative output tokens
     */
    signals[SIGNAL_PROGRESS] = g_signal_new(
        "progress", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 3,
        G_TYPE_UINT, G_TYPE_UINT64, G_TYPE_UINT64);

    /**
     * AiAgent::tool-called:
     * @self: the #AiAgent
     * @tool_name: the tool
     */
    signals[SIGNAL_TOOL_CALLED] = g_signal_new(
        "tool-called", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * AiAgent::finished:
     * @self: the #AiAgent
     * @state: the terminal #AiAgentState
     *
     * Emitted once per run, when it reaches a terminal state: an agent
     * that is given more to do finishes again.  Carries the
     * state rather than a success flag because "cancelled",
     * "over-budget" and "failed" call for different responses from a
     * caller, and collapsing them would throw that away.
     */
    signals[SIGNAL_FINISHED] = g_signal_new(
        "finished", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_INT);

    /**
     * AiAgent::approval-changed:
     * @self: the #AiAgent
     *
     * The agent began waiting for somebody to allow a tool call, or
     * stopped.  ai_agent_get_pending_approval() says which.  Not emitted
     * for a call that was decided without anybody being asked.
     */
    signals[SIGNAL_APPROVAL_CHANGED] = g_signal_new(
        "approval-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_agent_init (AiAgent *self)
{
    self->steered     = g_ptr_array_new_with_free_func(g_free);
    self->folder      = ai_transcript_folder_new();
    self->executor    = ai_tool_executor_new();
    self->budget      = ai_budget_new();
    self->cancellable = g_cancellable_new();
    self->state       = AI_AGENT_STATE_IDLE;
    self->max_tokens  = 4096;
}

AiAgent *
ai_agent_new (const gchar *id, AiProvider *provider)
{
    g_autoptr(AiAgent) self = g_object_new(AI_TYPE_AGENT, NULL);

    self->id = g_strdup(id);
    if (provider != NULL) self->provider = g_object_ref(provider);

    return (AiAgent *)g_steal_pointer(&self);
}

const gchar *
ai_agent_get_id (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->id;
}

/**
 * ai_agent_get_provider:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): the provider turns are sent to.
 */
AiProvider *
ai_agent_get_provider (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->provider;
}

/**
 * ai_agent_get_executor:
 * @self: an #AiAgent
 *
 * Each agent owns its own executor, which is what makes an allowlist
 * structural rather than a check.
 *
 * Returns: (transfer none): the executor.
 */
AiToolExecutor *
ai_agent_get_executor (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->executor;
}

void
ai_agent_set_provider (AiAgent *self, AiProvider *provider)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_return_if_fail(provider == NULL || AI_IS_PROVIDER(provider));

    if (self->provider == provider) return;

    g_clear_object(&self->provider);
    if (provider != NULL) self->provider = g_object_ref(provider);
}

void
ai_agent_set_executor (AiAgent *self, AiToolExecutor *executor)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_return_if_fail(AI_IS_TOOL_EXECUTOR(executor));

    if (self->executor == executor) return;

    g_clear_object(&self->executor);
    self->executor = g_object_ref(executor);
    /* Whoever installs one has decided what this agent may do. */
    self->dormant = FALSE;
}

void
ai_agent_set_description (AiAgent *self, const gchar *description)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_free(self->description);
    self->description = g_strdup(description);
}

/**
 * ai_agent_get_description:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): what this agent was asked to do.
 */
const gchar *
ai_agent_get_description (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->description;
}

gint64
ai_agent_get_elapsed_ms (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), 0);

    return (self->banked_us + (self->started_us != 0
                               ? g_get_monotonic_time() - self->started_us
                               : 0)) / 1000;
}

AiAgentState
ai_agent_get_state (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), AI_AGENT_STATE_IDLE);
    return self->state;
}

/**
 * ai_agent_get_budget:
 * @self: an #AiAgent
 *
 * Returns: (transfer none): this agent's own budget.
 */
AiBudget *
ai_agent_get_budget (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->budget;
}

/**
 * ai_agent_get_cancellable:
 * @self: an #AiAgent
 *
 * Returns: (transfer none): the cancellable for this run.
 */
GCancellable *
ai_agent_get_cancellable (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->cancellable;
}

void
ai_agent_set_system_prompt (AiAgent *self, const gchar *prompt)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_free(self->system_prompt);
    self->system_prompt = g_strdup(prompt);
}

const gchar *
ai_agent_get_system_prompt (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->system_prompt;
}

void
ai_agent_set_model (AiAgent *self, const gchar *model)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_free(self->model);
    self->model = g_strdup(model);
}

const gchar *
ai_agent_get_model (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->model;
}

void
ai_agent_set_max_tokens (AiAgent *self, gint max_tokens)
{
    g_return_if_fail(AI_IS_AGENT(self));
    self->max_tokens = max_tokens;
}

gint
ai_agent_get_max_tokens (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), 0);
    return self->max_tokens;
}

/* Turns are in flight, or are held up by somebody's answer. */
static gboolean
state_is_working (AiAgentState state)
{
    return state == AI_AGENT_STATE_RUNNING ||
           state == AI_AGENT_STATE_WAITING_INPUT ||
           state == AI_AGENT_STATE_BLOCKED;
}

/* A stopped agent is starting again: the last run's outcome is not this
 * one's.  What it said and spent stays. */
static void
agent_forget_outcome (AiAgent *self)
{
    g_clear_pointer(&self->result, g_free);
    g_clear_pointer(&self->output, g_free);
    g_clear_error(&self->error);

    /* Replaced, not reset: a provider may still be unwinding from it. */
    if (g_cancellable_is_cancelled(self->cancellable))
    {
        g_object_unref(self->cancellable);
        self->cancellable = g_cancellable_new();
    }
}

void
ai_agent_set_state (AiAgent *self, AiAgentState state)
{
    AiAgentState old;

    g_return_if_fail(AI_IS_AGENT(self));
    if (self->state == state) return;

    old = self->state;
    self->state = state;

    if (ai_agent_state_is_live(state) && !ai_agent_state_is_live(old) &&
        (ai_agent_state_is_settled(old) ||
         (old == AI_AGENT_STATE_QUEUED && self->runs > 0)))
        agent_forget_outcome(self);

    if (state_is_working(state) && !state_is_working(old))
    {
        ai_budget_start(self->budget);
        self->started_us = g_get_monotonic_time();
    }
    else if (state_is_working(old) && !state_is_working(state))
    {
        ai_budget_stop(self->budget);
        self->banked_us += g_get_monotonic_time() - self->started_us;
        self->started_us = 0;
    }

    g_signal_emit(self, signals[SIGNAL_STATE_CHANGED], 0, (gint)old,
                  (gint)state);

    /* ::finished fires once a run, on entering a terminal state.  Emitting
     * it from here rather than from each call site is what guarantees the
     * "once" -- there is no path into a terminal state that does not go
     * through this function. */
    if (ai_agent_state_is_terminal(state) && !ai_agent_state_is_terminal(old))
        g_signal_emit(self, signals[SIGNAL_FINISHED], 0, (gint)state);
}

void
ai_agent_record_turn (AiAgent *self, guint64 in_tokens, guint64 out_tokens,
                      gint64 cost_micros)
{
    g_return_if_fail(AI_IS_AGENT(self));

    /* Until somebody prices it: see ai_agent_add_cost_internal(). */
    if (cost_micros < 0) self->unpriced = TRUE;

    ai_budget_add_turn(self->budget);
    /* -1 means the model is unpriced.  Adding it would quietly subtract
     * from the total, which is a worse answer than "we do not know". */
    ai_budget_add_usage(self->budget, in_tokens, out_tokens,
                        cost_micros > 0 ? cost_micros : 0);

    g_signal_emit(self, signals[SIGNAL_PROGRESS], 0,
                  ai_budget_get_turns(self->budget),
                  ai_budget_get_input_tokens(self->budget),
                  ai_budget_get_output_tokens(self->budget));
}

void
ai_agent_cancel (AiAgent *self)
{
    g_return_if_fail(AI_IS_AGENT(self));

    g_cancellable_cancel(self->cancellable);
    if (!ai_agent_state_is_settled(self->state))
        ai_agent_set_state(self, AI_AGENT_STATE_CANCELLED);
}

const gchar *
ai_agent_get_result (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->result;
}

void
ai_agent_set_result (AiAgent *self, const gchar *result)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_free(self->result);
    self->result = g_strdup(result);
}

const GError *
ai_agent_get_error (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->error;
}

/**
 * ai_agent_take_error:
 * @self: an #AiAgent
 * @error: (transfer full) (nullable): the failure
 *
 * Records why the run failed, taking ownership of @error.
 */
void
ai_agent_take_error (AiAgent *self, GError *error)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_clear_error(&self->error);
    self->error = error;
}

/* ── The conversation an agent is ────────────────────────────────── */

static void
history_append (AiAgent *self, AiMessage *message)
{
    self->history = g_list_append(self->history, message);
}

/*
 * Some APIs refuse two user messages in a row, and every model reads an
 * unanswered question as the one to answer.  A run that ended without a
 * word leaves one, so the gap is said out loud before anything follows it.
 */
static void
history_close_question (AiAgent *self)
{
    GList *last = g_list_last(self->history);

    if (last == NULL || ai_message_get_role(last->data) != AI_ROLE_USER)
        return;

    history_append(self, ai_message_new_assistant(
        "[That run ended before it answered.]"));
}

/**
 * ai_agent_begin_run:
 * @self: an #AiAgent
 * @prompt: (nullable): what it is asked
 *
 * Opens a run: @prompt joins the history and the transcript.  An
 * #AiAgentWorker calls this first thing in its `start_async`, for a first
 * run and for every follow-up, and then sends ai_agent_get_history().
 */
void
ai_agent_begin_run (AiAgent *self, const gchar *prompt)
{
    g_return_if_fail(AI_IS_AGENT(self));

    if (self->in_run) ai_agent_commit_run_internal(self, NULL);

    history_close_question(self);
    history_append(self, ai_message_new_user(prompt != NULL ? prompt : ""));
    ai_transcript_folder_add_turn(self->folder, prompt != NULL ? prompt : "");

    self->runs++;
    self->in_run = TRUE;
}

void
ai_agent_amend_prompt_internal (AiAgent *self, const gchar *text)
{
    GList            *last = g_list_last(self->history);
    g_autofree gchar *said = NULL;
    g_autofree gchar *all = NULL;

    g_return_if_fail(last != NULL);

    said = ai_message_get_text(last->data);
    all = g_strconcat(said != NULL ? said : "", "\n\n", text, NULL);
    g_object_unref(last->data);
    last->data = ai_message_new_user(all);
}

AiJsonSchema *
ai_agent_get_schema_internal (AiAgent *self)
{
    return self->schema;
}

void
ai_agent_continue_run_internal (AiAgent *self, const gchar *text)
{
    g_autoptr(AiEvent) event = NULL;

    history_close_question(self);
    history_append(self, ai_message_new_user(text));
    self->in_run = TRUE;

    event = ai_event_new_status("The output did not fit its schema; asking again");
    ai_agent_publish_event(self, event);
}

void
ai_agent_add_run_message_internal (AiAgent *self, AiMessage *message)
{
    self->run_messages = g_list_append(self->run_messages, message);
}

static guint
count_blocks (AiMessage *message, GType type)
{
    GList *iter;
    guint  n = 0;

    for (iter = ai_message_get_content_blocks(message); iter != NULL;
         iter = iter->next)
        if (G_TYPE_CHECK_INSTANCE_TYPE(iter->data, type)) n++;

    return n;
}

/*
 * How many of @messages form a complete exchange.  Only the last reply
 * that asked for tools can be short of results, and with one result
 * missing no API accepts it, so it goes with what follows it.
 */
static guint
complete_length (GList *messages)
{
    GList *iter;
    guint  results = 0;
    guint  position = g_list_length(messages);

    for (iter = g_list_last(messages); iter != NULL; iter = iter->prev)
    {
        guint calls = count_blocks(iter->data, AI_TYPE_TOOL_USE);

        position--;

        if (calls > 0)
            return results >= calls ? g_list_length(messages) : position;

        results += count_blocks(iter->data, AI_TYPE_TOOL_RESULT);
    }

    return g_list_length(messages);
}

/* Does anything in @messages already carry @text? */
static gboolean
messages_contain (GList *messages, const gchar *text)
{
    GList *iter;

    for (iter = messages; iter != NULL; iter = iter->next)
    {
        g_autofree gchar *said = NULL;

        if (ai_message_get_role(iter->data) != AI_ROLE_USER) continue;
        said = ai_message_get_text(iter->data);
        if (said != NULL && strstr(said, text) != NULL) return TRUE;
    }

    return FALSE;
}

/* Put @text where it was said: before the last thing the agent answered. */
static GList *
insert_before_answer (GList *messages, const gchar *text)
{
    GList *last = g_list_last(messages);

    if (last == NULL || ai_message_get_role(last->data) != AI_ROLE_ASSISTANT)
        return g_list_append(messages, ai_message_new_user(text));

    return g_list_insert_before(messages, last, ai_message_new_user(text));
}

void
ai_agent_commit_run_internal (AiAgent *self, GList *messages)
{
    guint i;

    if (messages == NULL)
    {
        guint keep = complete_length(self->run_messages);
        GList *tail;

        messages = g_steal_pointer(&self->run_messages);
        tail = g_list_nth(messages, keep);

        if (tail != NULL)
        {
            if (tail->prev != NULL)
            {
                tail->prev->next = NULL;
                tail->prev = NULL;
            }
            else
            {
                messages = NULL;
            }
            g_list_free_full(tail, g_object_unref);
        }
    }

    /* A steer the engine took itself is in nobody's message list. */
    for (i = 0; i < self->steered->len; i++)
    {
        const gchar *text = g_ptr_array_index(self->steered, i);

        if (!messages_contain(messages, text))
            messages = insert_before_answer(messages, text);
    }

    self->history = g_list_concat(self->history, messages);
    g_clear_list(&self->run_messages, g_object_unref);
    g_ptr_array_set_size(self->steered, 0);
    self->in_run = FALSE;
    ai_transcript_folder_close(self->folder);

    /* Oldest first, and never so that an answer is left without its
     * question: a cut falls on something a person said. */
    if (g_list_length(self->history) > HISTORY_MAX)
    {
        guint  drop = g_list_length(self->history) - HISTORY_MAX;
        GList *iter;

        for (iter = g_list_nth(self->history, drop); iter != NULL;
             iter = iter->next)
        {
            if (ai_message_get_role(iter->data) == AI_ROLE_USER &&
                count_blocks(iter->data, AI_TYPE_TOOL_RESULT) == 0)
                break;
            drop++;
        }

        for (; drop > 0 && self->history != NULL; drop--)
        {
            g_object_unref(self->history->data);
            self->history = g_list_delete_link(self->history, self->history);
        }
    }
}

void
ai_agent_note_steered_internal (AiAgent *self, const gchar *text)
{
    ai_transcript_folder_add_turn(self->folder, text);

    if (self->in_run)
        g_ptr_array_add(self->steered, g_strdup(text));
    else if (!messages_contain(self->history, text))
        self->history = insert_before_answer(self->history, text);
}

void
ai_agent_fold_response_internal (AiAgent *self, AiResponse *response,
                                 gboolean with_tools)
{
    ai_transcript_folder_add_response(self->folder, response, with_tools);
}

void
ai_agent_close_transcript_internal (AiAgent *self)
{
    ai_transcript_folder_close(self->folder);
}

/**
 * ai_agent_publish_event:
 * @self: an #AiAgent
 * @event: (transfer none): what happened
 *
 * Folds an event into ai_agent_get_transcript() and republishes it on
 * @self, which is an #AiEventSource.  For an #AiAgentWorker: everything an
 * agent does is told here, whatever it runs on.
 */
void
ai_agent_publish_event (AiAgent *self, AiEvent *event)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_return_if_fail(event != NULL);

    ai_transcript_folder_add_event(self->folder, event);
    ai_event_source_emit(AI_EVENT_SOURCE(self), event);
}

/**
 * ai_agent_get_history:
 * @self: an #AiAgent
 *
 * Everything said to the agent and by it in the runs that have ended, and
 * the prompt of the one that has not.
 *
 * Returns: (transfer none) (element-type AiMessage): the messages, oldest
 *   first
 */
GList *
ai_agent_get_history (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->history;
}

/**
 * ai_agent_get_transcript:
 * @self: an #AiAgent
 *
 * The agent's own transcript, built from its events the way a
 * conversation's is and growing while it works, so a front-end can open an
 * agent and read it.
 *
 * Returns: (transfer none): the transcript
 */
AiTranscript *
ai_agent_get_transcript (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->folder->transcript;
}

/**
 * ai_agent_get_run_count:
 * @self: an #AiAgent
 *
 * Returns: how many times it has been given something to do
 */
guint
ai_agent_get_run_count (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), 0);
    return self->runs;
}

/* ── Waiting for somebody ────────────────────────────────────────── */

/* The question is still there after the emission that asked it: a handler
 * is waiting for a person. */
static gboolean
on_approval_outlived (gpointer user_data)
{
    AiAgent *self = user_data;

    g_clear_pointer(&self->approval_source, g_source_unref);

    if (self->pending_approval == NULL) return G_SOURCE_REMOVE;

    self->approval_announced = TRUE;
    g_object_ref(self);
    if (self->state == AI_AGENT_STATE_RUNNING)
        ai_agent_set_state(self, AI_AGENT_STATE_WAITING_INPUT);
    g_signal_emit(self, signals[SIGNAL_APPROVAL_CHANGED], 0);
    g_object_unref(self);

    return G_SOURCE_REMOVE;
}

void
ai_agent_set_pending_approval_internal (AiAgent *self, AiToolUse *tool_use)
{
    if (self->pending_approval == NULL && tool_use == NULL) return;

    g_set_object(&self->pending_approval, tool_use);

    if (tool_use != NULL)
    {
        /* On the thread-default context: a handler that asks runs a loop
         * there, and nothing else may be turning. */
        if (self->approval_source == NULL)
        {
            self->approval_source = g_idle_source_new();
            g_source_set_callback(self->approval_source, on_approval_outlived,
                                  self, NULL);
            g_source_attach(self->approval_source,
                            g_main_context_get_thread_default());
        }
        return;
    }

    if (self->approval_source != NULL)
    {
        g_source_destroy(self->approval_source);
        g_clear_pointer(&self->approval_source, g_source_unref);
    }

    if (!self->approval_announced) return;

    self->approval_announced = FALSE;
    if (self->state == AI_AGENT_STATE_WAITING_INPUT)
        ai_agent_set_state(self, AI_AGENT_STATE_RUNNING);
    g_signal_emit(self, signals[SIGNAL_APPROVAL_CHANGED], 0);
}

/**
 * ai_agent_get_pending_approval:
 * @self: an #AiAgent
 *
 * The tool call of this agent's that somebody is being asked about.  The
 * answer is given where the question was asked, in the handler of
 * #AiToolExecutor::approval-requested on the conversation's executor.
 *
 * Returns: (transfer none) (nullable): the call, or %NULL when nothing of
 *   this agent's is waiting
 */
AiToolUse *
ai_agent_get_pending_approval (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->pending_approval;
}

/* ── What it runs on, and where ──────────────────────────────────── */

/**
 * ai_agent_set_provider_name:
 * @self: an #AiAgent
 * @name: (nullable): a provider as ai_provider_factory_new_from_string()
 *   spells it
 *
 * Names the provider, for an agent whose #AiProvider is not in this
 * process: one on another machine, or one read back from a store.
 */
void
ai_agent_set_provider_name (AiAgent *self, const gchar *name)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_set_str(&self->provider_name, name);
}

/**
 * ai_agent_dup_provider_name:
 * @self: an #AiAgent
 *
 * The canonical provider name ("claude-code"), not the display name.
 *
 * Returns: (transfer full) (nullable): the name, or %NULL for a provider
 *   the factory cannot make
 */
gchar *
ai_agent_dup_provider_name (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);

    if (self->provider_name != NULL) return g_strdup(self->provider_name);

    if (self->provider != NULL &&
        (AI_IS_CLIENT(self->provider) || AI_IS_CLI_CLIENT(self->provider)))
        return g_strdup(ai_provider_type_to_string(
            ai_provider_get_provider_type(self->provider)));

    return NULL;
}

/**
 * ai_agent_dup_target:
 * @self: an #AiAgent
 *
 * What the agent runs on, for a listing: "claude-code/opus",
 * "ollama on buildbox".
 *
 * Returns: (transfer full): the label
 */
gchar *
ai_agent_dup_target (AiAgent *self)
{
    g_autofree gchar *name = NULL;
    GString          *out;

    g_return_val_if_fail(AI_IS_AGENT(self), NULL);

    name = ai_agent_dup_provider_name(self);
    if (name == NULL && self->provider != NULL)
        name = g_strdup(ai_provider_get_name(self->provider));

    out = g_string_new(name != NULL ? name : "default");
    if (self->model != NULL && self->model[0] != '\0')
        g_string_append_printf(out, "/%s", self->model);
    if (self->machine != NULL)
        g_string_append_printf(out, " on %s", self->machine);

    return g_string_free(out, FALSE);
}

/**
 * ai_agent_dup_session_id:
 * @self: an #AiAgent
 *
 * Returns: (transfer full) (nullable): the wrapped CLI's own session, when
 *   the agent runs on one and it has begun
 */
gchar *
ai_agent_dup_session_id (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);

    if (self->provider != NULL && AI_IS_CLI_CLIENT(self->provider))
        return g_strdup(ai_cli_client_get_session_id(
            AI_CLI_CLIENT(self->provider)));

    return g_strdup(self->saved_session);
}

/**
 * ai_agent_set_working_directory:
 * @self: an #AiAgent
 * @path: (nullable): an absolute directory, or %NULL for its executor's
 *
 * Where the agent works.  A sandbox replaces this for a run; see
 * ai_agent_get_run_directory().
 */
void
ai_agent_set_working_directory (AiAgent *self, const gchar *path)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_set_str(&self->working_directory, path);
}

/**
 * ai_agent_get_working_directory:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): the directory, or %NULL
 */
const gchar *
ai_agent_get_working_directory (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->working_directory;
}

/**
 * ai_agent_get_run_directory:
 * @self: an #AiAgent
 *
 * Where a run started now would happen: the sandbox when it has one, else
 * the working directory.
 *
 * Returns: (transfer none) (nullable): the directory, or %NULL
 */
const gchar *
ai_agent_get_run_directory (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->sandbox != NULL ? self->sandbox : self->working_directory;
}

void
ai_agent_set_sandbox_internal (AiAgent *self, const gchar *directory,
                               GHashTable *env)
{
    g_set_str(&self->sandbox, directory);
    g_clear_pointer(&self->sandbox_env, g_hash_table_unref);
    if (env != NULL) self->sandbox_env = g_hash_table_ref(env);
}

const gchar *
ai_agent_get_sandbox_internal (AiAgent *self)
{
    return self->sandbox;
}

GHashTable *
ai_agent_get_sandbox_env_internal (AiAgent *self)
{
    return self->sandbox_env;
}

const gchar *
ai_agent_get_session_directory_internal (AiAgent *self)
{
    return self->session_directory;
}

void
ai_agent_set_session_directory_internal (AiAgent *self, const gchar *directory)
{
    g_set_str(&self->session_directory, directory);
}

/**
 * ai_agent_set_project:
 * @self: an #AiAgent
 * @project: (nullable): the project's identity, as #AiWorkSession has it
 *
 * Says which project the work belongs to, when it is not the one of
 * whoever asked.  ai_project_label_for_path() names it.
 */
void
ai_agent_set_project (AiAgent *self, const gchar *project)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_set_str(&self->project, project);
}

/**
 * ai_agent_get_project:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): the project, or %NULL
 */
const gchar *
ai_agent_get_project (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->project;
}

/**
 * ai_agent_set_worker:
 * @self: an #AiAgent
 * @worker: (transfer none) (nullable): how this agent runs, or %NULL for
 *   the brigade's own way
 */
void
ai_agent_set_worker (AiAgent *self, AiAgentWorker *worker)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_return_if_fail(worker == NULL || AI_IS_AGENT_WORKER(worker));
    g_set_object(&self->worker, worker);
}

/**
 * ai_agent_get_worker:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): its own worker, or %NULL
 */
AiAgentWorker *
ai_agent_get_worker (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->worker;
}

/**
 * ai_agent_set_machine:
 * @self: an #AiAgent
 * @machine: (nullable): the name the person gave the machine, or %NULL for
 *   this one
 *
 * Labels an agent that runs elsewhere.  It is ai_agent_set_worker() that
 * sends it there; ai_brigade_start() does both for a name registered with
 * ai_brigade_add_machine().
 */
void
ai_agent_set_machine (AiAgent *self, const gchar *machine)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_set_str(&self->machine, machine);
}

/**
 * ai_agent_get_machine:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): the machine, or %NULL for this one
 */
const gchar *
ai_agent_get_machine (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->machine;
}

/**
 * ai_agent_set_isolation:
 * @self: an #AiAgent
 * @isolation: (transfer none) (nullable): the sandbox to run in
 *
 * Gives this agent a sandbox of its own kind, and turns isolation on.
 * Without one, ai_agent_set_isolated() uses the brigade's.
 */
void
ai_agent_set_isolation (AiAgent *self, AiAgentIsolation *isolation)
{
    g_return_if_fail(AI_IS_AGENT(self));
    g_return_if_fail(isolation == NULL || AI_IS_AGENT_ISOLATION(isolation));
    g_set_object(&self->isolation, isolation);
    self->isolated = isolation != NULL;
}

/**
 * ai_agent_get_isolation:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): its own sandbox, or %NULL
 */
AiAgentIsolation *
ai_agent_get_isolation (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->isolation;
}

/**
 * ai_agent_set_isolated:
 * @self: an #AiAgent
 * @isolated: whether it must run in a sandbox
 *
 * An agent that must and cannot, because neither it nor its brigade has an
 * #AiAgentIsolation, fails instead of running in the open.
 */
void
ai_agent_set_isolated (AiAgent *self, gboolean isolated)
{
    g_return_if_fail(AI_IS_AGENT(self));
    self->isolated = isolated;
}

/**
 * ai_agent_get_isolated:
 * @self: an #AiAgent
 *
 * Returns: whether it runs in a sandbox
 */
gboolean
ai_agent_get_isolated (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), FALSE);
    return self->isolated;
}

void
ai_agent_set_group_internal (AiAgent *self, const gchar *group)
{
    g_set_str(&self->group, group);
}

/**
 * ai_agent_get_group:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): the #AiAgentGroup it belongs to
 */
const gchar *
ai_agent_get_group (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->group;
}

/* ── What it cost and changed ────────────────────────────────────── */

void
ai_agent_add_cost_internal (AiAgent *self, gint64 cost_micros)
{
    self->unpriced = FALSE;
    ai_budget_add_usage(self->budget, 0, 0, MAX(cost_micros, 0));
}

/**
 * ai_agent_get_cost_micros:
 * @self: an #AiAgent
 *
 * What the agent has cost, in micro-dollars.
 *
 * Returns: the cost, or -1 when any of its turns had no price: a sum with
 *   an unknown in it would read as a total
 */
gint64
ai_agent_get_cost_micros (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), -1);

    if (self->unpriced || ai_budget_get_turns(self->budget) == 0) return -1;
    return ai_budget_get_cost_micros(self->budget);
}

void
ai_agent_set_diffstat_internal (AiAgent *self, guint files, guint added,
                                guint removed)
{
    self->has_diffstat = TRUE;
    self->files = files;
    self->added = added;
    self->removed = removed;
}

/**
 * ai_agent_get_diffstat:
 * @self: an #AiAgent
 * @out_files: (out) (optional): files changed
 * @out_added: (out) (optional): lines added
 * @out_removed: (out) (optional): lines removed
 *
 * How much the agent changed in its sandbox, as of its last run.
 *
 * Returns: %FALSE when nothing measured it
 */
gboolean
ai_agent_get_diffstat (AiAgent *self, guint *out_files, guint *out_added,
                       guint *out_removed)
{
    g_return_val_if_fail(AI_IS_AGENT(self), FALSE);

    if (!self->has_diffstat) return FALSE;
    if (out_files != NULL) *out_files = self->files;
    if (out_added != NULL) *out_added = self->added;
    if (out_removed != NULL) *out_removed = self->removed;
    return TRUE;
}

/* ── Typed results ───────────────────────────────────────────────── */

/**
 * ai_agent_set_output_schema:
 * @self: an #AiAgent
 * @schema: (nullable): a JSON Schema, in the subset ai_json_schema_new()
 *   reads, or %NULL for a plain answer
 * @error: (out) (optional): return location for a #GError
 *
 * Asks for the answer as JSON of a given shape.  The run does not end well
 * until it has produced some: see ai_agent_get_output().
 *
 * Returns: %FALSE when @schema cannot be used
 */
gboolean
ai_agent_set_output_schema (AiAgent *self, const gchar *schema, GError **error)
{
    AiJsonSchema *parsed = NULL;

    g_return_val_if_fail(AI_IS_AGENT(self), FALSE);

    if (schema != NULL)
    {
        parsed = ai_json_schema_new(schema, error);
        if (parsed == NULL) return FALSE;
    }

    g_clear_pointer(&self->schema, ai_json_schema_unref);
    self->schema = parsed;
    return TRUE;
}

/**
 * ai_agent_get_output_schema:
 * @self: an #AiAgent
 *
 * Returns: (transfer none) (nullable): the schema as JSON, or %NULL
 */
const gchar *
ai_agent_get_output_schema (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->schema != NULL ? ai_json_schema_get_text(self->schema) : NULL;
}

/**
 * ai_agent_submit_output:
 * @self: an #AiAgent with an output schema
 * @json: the output
 * @error: (out) (optional): return location for a #GError
 *
 * Takes the agent's typed answer, if it fits.  What does not fit is listed
 * in @error, in words meant for the model that wrote it.  A later one
 * replaces an earlier.
 *
 * Returns: %TRUE when accepted
 */
gboolean
ai_agent_submit_output (AiAgent *self, const gchar *json, GError **error)
{
    gchar *output;

    g_return_val_if_fail(AI_IS_AGENT(self), FALSE);

    if (self->schema == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "agent '%s' was not asked for typed output", self->id);
        return FALSE;
    }

    output = ai_json_schema_read(self->schema, json, error);
    if (output == NULL) return FALSE;

    g_free(self->output);
    self->output = output;
    return TRUE;
}

/**
 * ai_agent_get_output:
 * @self: an #AiAgent
 *
 * The typed answer of the last run.
 *
 * Returns: (transfer none) (nullable): JSON that fits the schema, or %NULL
 */
const gchar *
ai_agent_get_output (AiAgent *self)
{
    g_return_val_if_fail(AI_IS_AGENT(self), NULL);
    return self->output;
}

/* ── Records ─────────────────────────────────────────────────────── */

gboolean
ai_agent_is_dormant_internal (AiAgent *self)
{
    return self->dormant;
}

const gchar * const *
ai_agent_get_saved_tools_internal (AiAgent *self)
{
    return (const gchar * const *)self->saved_tools;
}

static gpointer
copy_reference (gconstpointer object, gpointer user_data)
{
    (void)user_data;
    return g_object_ref((gpointer)object);
}

GList *
ai_agent_copy_messages_internal (AiAgent *self)
{
    GList *out = g_list_copy_deep(self->history, copy_reference, NULL);
    guint  keep = complete_length(self->run_messages);
    GList *iter;
    guint  i = 0;

    for (iter = self->run_messages; iter != NULL && i < keep;
         iter = iter->next, i++)
        out = g_list_append(out, g_object_ref(iter->data));

    return out;
}

void
ai_agent_restore_internal (AiAgent *self, const AiAgentRestore *from)
{
    GList *iter;

    self->state = from->state;
    self->runs = from->runs;
    self->unpriced = from->unpriced;
    self->banked_us = from->elapsed_ms * 1000;
    g_set_str(&self->result, from->result);
    g_set_str(&self->output, from->output);
    g_set_str(&self->saved_session, from->session_id);
    g_strfreev(self->saved_tools);
    self->saved_tools = g_strdupv((gchar **)from->tools);
    if (from->error != NULL)
        self->error = g_error_new(AI_ERROR, AI_ERROR_TOOL_ERROR, "%s",
                                  from->error);

    self->history = from->history;
    for (iter = self->history; iter != NULL; iter = iter->next)
        ai_transcript_folder_add_message(self->folder, iter->data);
    ai_transcript_folder_close(self->folder);

    self->dormant = TRUE;
}

gboolean
ai_agent_get_unpriced_internal (AiAgent *self)
{
    return self->unpriced;
}

/**
 * ai_agent_get_limit:
 * @self: an #AiAgent
 * @out_reset_us: (out) (optional): when it is over, in real time
 *   microseconds, or 0 when nobody said
 *
 * Whether the agent stopped because its account's usage limit was reached,
 * which is neither its failure nor something to try again at once. The
 * model that started it is told so, with the time.
 *
 * Returns: %TRUE when it did
 *
 * Since: 0.32.0
 */
gboolean
ai_agent_get_limit (
    AiAgent *self,
    gint64  *out_reset_us
){
    const GError *error;
    gint64        reset = 0;

    g_return_val_if_fail (AI_IS_AGENT (self), FALSE);

    if (out_reset_us != NULL) *out_reset_us = 0;

    error = ai_agent_get_error (self);
    if (error == NULL || ai_agent_get_state (self) != AI_AGENT_STATE_FAILED)
        return FALSE;
    if (ai_limit_read_error (error, g_get_real_time (), out_reset_us))
        return TRUE;

    /* One read back from disk has the words and not the code. */
    if (!ai_session_limit_notice_parse (error->message, &reset)) return FALSE;
    if (out_reset_us != NULL) *out_reset_us = reset * G_USEC_PER_SEC;
    return TRUE;
}
