/*
 * ai-local-worker.c - Running an agent in this process
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "agent/ai-local-worker.h"
#include "convenience/ai-tool-executor-private.h"

#include "agent/ai-agent.h"
#include "agent/ai-agent-private.h"
#include "agent/ai-json-schema.h"
#include "core/ai-cli-client.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-error.h"
#include "core/ai-event.h"
#include "core/ai-event-source.h"
#include "core/ai-interaction-private.h"
#include "core/ai-interactive.h"
#include "core/ai-json-util.h"
#include "core/ai-steerable-private.h"
#include "core/ai-streamable.h"
#include "model/ai-message.h"
#include "model/ai-usage.h"

#include <string.h>

/* How often an agent is asked again for output that fits its schema. */
#define OUTPUT_TRIES_MAX (3)
#define SUBMIT_TOOL      "submit_output"

/*
 * One run in flight.
 *
 * Kept in a table on the worker rather than passed around, because
 * ai_agent_worker_cancel() and ai_agent_worker_read_output() arrive
 * later with nothing but the agent and have to find it again.
 */
typedef struct
{
    AiLocalWorker  *worker;      /* borrowed; outlives the run */
    AiAgent        *agent;       /* owned */
    AiToolExecutor *executor;    /* owned: the agent may be given another */
    GTask          *task;        /* owned */
    GCancellable   *cancellable; /* owned: the agent's, for this run */
    GString        *output;      /* whatever has been produced so far */
    gulong          event_id;    /* on the executor */
    gulong          approval_id;
    gulong          interaction_id; /* on a CLI's client; see run_watch() */
    const gchar    *over;        /* static; the ceiling that stopped it */
    gboolean        cli;         /* the provider runs its own tools */
    gboolean        native;      /* ...and holds itself to the schema */
    gboolean        saw_events;  /* this reply was streamed */
    guint           tries;       /* of typed output */

    /* A new run asked for while a cancelled one is still unwinding.  One
     * executor does one run at a time, so it starts when this is over, and
     * this one no longer speaks for the agent. */
    gboolean        superseded;
    GTask          *next_task;
    gchar          *next_prompt;
} Run;

struct _AiLocalWorker
{
    GObject parent_instance;

    GHashTable *runs;   /* agent id -> Run */
};

static void ai_local_worker_worker_init (AiAgentWorkerInterface *iface);
static void ai_local_worker_interactive_init (AiInteractiveInterface *iface);
static void run_launch (Run *run);
static void worker_begin (AiLocalWorker *self, AiAgent *agent,
                          const gchar *prompt, GTask *task);

G_DEFINE_TYPE_WITH_CODE (AiLocalWorker, ai_local_worker, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (AI_TYPE_AGENT_WORKER,
                                                ai_local_worker_worker_init)
                         G_IMPLEMENT_INTERFACE (AI_TYPE_INTERACTIVE,
                                                ai_local_worker_interactive_init))

/* Stop listening: what the executor says from here is not this run's. */
static void
run_detach (Run *run)
{
    if (run->event_id != 0)
    {
        g_signal_handler_disconnect (run->executor, run->event_id);
        ai_tool_executor_set_turn_func (run->executor, NULL, NULL);
        run->event_id = 0;
    }

    if (run->approval_id != 0)
    {
        g_signal_handler_disconnect (run->executor, run->approval_id);
        run->approval_id = 0;
    }

    if (run->interaction_id != 0)
    {
        g_signal_handler_disconnect (ai_agent_get_provider (run->agent),
                                     run->interaction_id);
        run->interaction_id = 0;
    }
}

static void
run_free (gpointer data)
{
    Run *run = data;

    if (run == NULL) return;

    run_detach (run);

    g_clear_object (&run->executor);
    g_clear_object (&run->agent);
    g_clear_object (&run->task);
    g_clear_object (&run->cancellable);
    g_clear_object (&run->next_task);
    g_free (run->next_prompt);
    if (run->output != NULL) g_string_free (run->output, TRUE);
    g_free (run);
}

static void
ai_local_worker_finalize (GObject *object)
{
    AiLocalWorker *self = AI_LOCAL_WORKER (object);

    g_clear_pointer (&self->runs, g_hash_table_unref);

    G_OBJECT_CLASS (ai_local_worker_parent_class)->finalize (object);
}

static void
ai_local_worker_class_init (AiLocalWorkerClass *klass)
{
    G_OBJECT_CLASS (klass)->finalize = ai_local_worker_finalize;
}

static void
ai_local_worker_init (AiLocalWorker *self)
{
    self->runs = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                        run_free);
}

AiLocalWorker *
ai_local_worker_new (void)
{
    return g_object_new (AI_TYPE_LOCAL_WORKER, NULL);
}

/* ================================================================
 * Typed output
 *
 * A provider whose tools run here is given a tool to hand its result in
 * with, and a submission that does not fit is answered with what is wrong.
 * A CLI's tools are its own, so it is held to the schema by its own flag
 * where it has one, and told in words where it has not; either way its
 * reply is checked here, and asked for again when it does not fit.
 * ================================================================ */

static void
weak_agent_free (gpointer data)
{
    g_weak_ref_clear (data);
    g_free (data);
}

/* A tool's arguments are an object.  A schema for anything else has its
 * value under "output". */
static gboolean
schema_is_object (AiJsonSchema *schema)
{
    JsonObject *root = json_node_get_object (ai_json_schema_get_root (schema));

    return g_strcmp0 (ai_json_get_string (root, "type", NULL), "object") == 0;
}

/* An error here goes back to the model as the tool's result, which is how
 * it learns what did not fit. */
static gchar *
on_submit_output (
    AiToolUse     *tool_use,
    GCancellable  *cancellable,
    GError       **error,
    gpointer       user_data
){
    g_autoptr(AiAgent)  agent = g_weak_ref_get (user_data);
    g_autofree gchar   *text = NULL;
    AiJsonSchema       *schema;
    JsonNode           *input = ai_tool_use_get_input (tool_use);

    (void)cancellable;

    schema = agent != NULL ? ai_agent_get_schema_internal (agent) : NULL;

    if (schema == NULL)
    {
        g_set_error_literal (error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                             "no typed output is wanted");
        return NULL;
    }

    if (input != NULL && !schema_is_object (schema))
        input = JSON_NODE_HOLDS_OBJECT (input)
            ? json_object_get_member (json_node_get_object (input), "output")
            : NULL;

    if (input == NULL)
    {
        g_set_error_literal (error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                             SUBMIT_TOOL ": the output is missing");
        return NULL;
    }

    text = json_to_string (input, FALSE);

    if (!ai_agent_submit_output (agent, text, error)) return NULL;

    return g_strdup ("Accepted. End with one short sentence saying you are "
                     "done; do not repeat the output.");
}

/*
 * One argument of the tool.
 *
 * The providers each take their own dialect of JSON Schema and refuse
 * what they do not know, so the argument says only its type, its choices
 * and its items.  The whole schema is in the tool's description, and it is
 * on_submit_output() that enforces it.
 */
static void
add_output_argument (
    AiTool      *tool,
    const gchar *name,
    JsonNode    *rule_node,
    gboolean     required
){
    JsonObject  *rule = json_node_get_object (rule_node);
    JsonArray   *choices = ai_json_get_array (rule, "enum");
    const gchar *what = ai_json_get_string (rule, "description", NULL);
    const gchar *type = ai_json_get_string (rule, "type", NULL);

    if (type == NULL)
        type = ai_json_array_get_string (ai_json_get_array (rule, "type"), 0,
                                         "string");

    if (g_str_equal (type, "string") && choices != NULL)
    {
        g_autoptr(GStrvBuilder) builder = g_strv_builder_new ();
        g_auto(GStrv)           values = NULL;
        guint                   i;

        for (i = 0; i < json_array_get_length (choices); i++)
        {
            const gchar *value = ai_json_array_get_string (choices, i, NULL);

            if (value != NULL) g_strv_builder_add (builder, value);
        }

        values = g_strv_builder_end (builder);
        ai_tool_add_enum_parameter (tool, name, what, (const gchar **)values,
                                    required);
    }
    else if (g_str_equal (type, "array"))
    {
        JsonNode         *items = ai_json_get_node (rule, "items");
        g_autofree gchar *text = items != NULL ? json_to_string (items, FALSE)
                                               : g_strdup ("{}");

        ai_tool_add_array_parameter (tool, name, what, text, required);
    }
    else
    {
        ai_tool_add_parameter (tool, name, type, what, required);
    }
}

static AiTool *
build_submit_tool (AiJsonSchema *schema)
{
    JsonObject       *root = json_node_get_object (ai_json_schema_get_root (schema));
    g_autofree gchar *what = NULL;
    AiTool           *tool;

    what = g_strdup_printf (
        "Hand in your result. Call it once, when the work is done; nothing "
        "you write outside it is read. %s must fit this JSON Schema: %s",
        schema_is_object (schema) ? "The arguments" : "The \"output\" argument",
        ai_json_schema_get_text (schema));
    tool = ai_tool_new (SUBMIT_TOOL, what);

    if (schema_is_object (schema))
    {
        JsonObject     *properties = ai_json_get_object (root, "properties");
        JsonArray      *required = ai_json_get_array (root, "required");
        JsonObjectIter  iter;
        const gchar    *name;
        JsonNode       *rule;

        if (properties == NULL) return tool;

        json_object_iter_init (&iter, properties);
        while (json_object_iter_next (&iter, &name, &rule))
        {
            gboolean needed = FALSE;
            guint    i;

            for (i = 0; required != NULL &&
                        i < json_array_get_length (required); i++)
                needed = needed || g_strcmp0 (name,
                    ai_json_array_get_string (required, i, NULL)) == 0;

            add_output_argument (tool, name, rule, needed);
        }
        return tool;
    }

    add_output_argument (tool, "output", ai_json_schema_get_root (schema), TRUE);
    return tool;
}

/* Get the provider ready to answer in the schema's shape. */
static void
run_prepare_output (Run *run)
{
    AiJsonSchema *schema = ai_agent_get_schema_internal (run->agent);
    AiProvider   *provider = ai_agent_get_provider (run->agent);

    if (run->cli)
    {
        GParamSpec *flag = g_object_class_find_property (
            G_OBJECT_GET_CLASS (provider), "json-schema");

        /* Cleared as well as set: the agent may have had one last time. */
        if (flag != NULL && flag->value_type == G_TYPE_STRING)
        {
            g_object_set (provider, "json-schema",
                          schema != NULL ? ai_json_schema_get_text (schema)
                                         : NULL, NULL);
            run->native = schema != NULL;
        }
        return;
    }

    if (schema != NULL)
    {
        g_autoptr(AiTool) tool = build_submit_tool (schema);
        GWeakRef         *agent = g_new0 (GWeakRef, 1);

        g_weak_ref_init (agent, run->agent);
        ai_tool_executor_register_callback (run->executor, tool,
                                            on_submit_output, agent,
                                            weak_agent_free);
    }
}

/* What the model is told, when its prompt alone would not say it. */
static gchar *
output_instruction (Run *run)
{
    AiJsonSchema *schema = ai_agent_get_schema_internal (run->agent);

    if (schema == NULL || run->native) return NULL;

    if (!run->cli)
        return g_strdup ("When you are done, hand in your result with the "
                         SUBMIT_TOOL " tool.");

    return g_strdup_printf (
        "When you are done, reply with one JSON value and nothing else: no "
        "prose, no code fence. It must fit this JSON Schema:\n%s",
        ai_json_schema_get_text (schema));
}

/*
 * The run answered; is the answer what was asked for?
 *
 * Returns: %TRUE when it is, or nothing typed was asked for.  %FALSE with
 * @problem set to what to tell the model
 */
static gboolean
run_accept_output (Run *run, const gchar *text, gchar **problem)
{
    g_autoptr(GError) error = NULL;

    if (ai_agent_get_schema_internal (run->agent) == NULL) return TRUE;
    if (ai_agent_get_output (run->agent) != NULL) return TRUE;

    /* A model that wrote the value instead of calling the tool has still
     * answered. */
    if (ai_agent_submit_output (run->agent, text, &error)) return TRUE;

    *problem = run->cli
        ? g_strdup_printf ("%s\n\nReply again with one JSON value that fits "
                           "the schema, and nothing else.", error->message)
        : g_strdup_printf ("You have not handed in your result: call "
                           SUBMIT_TOOL " with it.");
    return FALSE;
}

/* ================================================================
 * Listening
 * ================================================================ */

/*
 * Everything the agent's executor says, as it says it.
 *
 * Text deltas are accumulated so read_output() can show a partial answer
 * while the run is still going -- "peek at what it has written so far" is
 * most of what checking on a background agent means.
 */
static void
on_agent_event (
    AiEventSource *source,
    AiEvent       *event,
    gpointer       user_data
){
    Run *run = user_data;

    (void)source;

    if (event == NULL) return;

    switch (ai_event_get_kind (event))
    {
        case AI_EVENT_TEXT_DELTA:
        {
            const gchar *text = ai_event_get_text (event);

            run->saw_events = TRUE;
            if (text != NULL) g_string_append (run->output, text);
            break;
        }

        case AI_EVENT_THINKING_DELTA:
            run->saw_events = TRUE;
            break;

        case AI_EVENT_TOOL_STARTED:
            /* The executor asks, then announces the call: whatever it was
             * waiting to hear, it has heard. */
            ai_agent_set_pending_approval_internal (run->agent, NULL);
            if (run->cli) run->saw_events = TRUE;
            break;

        case AI_EVENT_TOOL_FINISHED:
        {
            AiToolResult *result = ai_event_get_tool_result (event);
            AiToolUse    *use = ai_event_get_tool_use (event);

            /* A CLI's own calls are in its own session, and mean nothing
             * to an API that did not make them. */
            if (!run->cli && result != NULL && use != NULL)
                ai_agent_add_run_message_internal (
                    run->agent,
                    ai_message_new_tool_result_with_name (
                        ai_tool_use_get_id (use), ai_tool_use_get_name (use),
                        ai_tool_result_get_content (result),
                        ai_tool_result_get_is_error (result)));
            break;
        }

        default:
            break;
    }

    ai_agent_publish_event (run->agent, event);
}

/*
 * One reply of the agent's. What it used is charged to the agent's budget,
 * and through ::progress to the brigade's, from the reply itself: a usage
 * event only comes of a provider that streams one.
 *
 * Returns: %FALSE once a ceiling is reached, so no further turn is paid for
 */
static gboolean
on_agent_turn (
    AiToolExecutor *executor,
    AiResponse     *response,
    gpointer        user_data
){
    Run     *run   = user_data;
    AiUsage *usage = ai_response_get_usage (response);

    (void)executor;

    if (ai_response_get_content_blocks (response) != NULL)
        ai_agent_add_run_message_internal (
            run->agent, ai_message_new_from_response (response));

    /* A provider that does not stream says nothing until now.  Its tool
     * calls are announced by the executor, unless it ran them itself. */
    if (!run->saw_events)
        ai_agent_fold_response_internal (run->agent, response, run->cli);
    run->saw_events = FALSE;

    ai_agent_record_turn (run->agent,
                          usage != NULL
                              ? (guint64)MAX (ai_usage_get_input_tokens (usage), 0) : 0,
                          usage != NULL
                              ? (guint64)MAX (ai_usage_get_output_tokens (usage), 0) : 0,
                          ai_response_get_cost_micros (response));

    return !ai_budget_would_exceed (ai_agent_get_budget (run->agent),
                                    &run->over);
}

/*
 * The agent's executor asks here before it asks its parent's watcher.
 * This never has an opinion, except that handing in a result is not
 * something to ask a person about; it notes that a question is open, so
 * whoever looks at the agent sees what it is waiting for.
 */
static gint
on_agent_approval (
    AiToolExecutor *executor,
    AiToolUse      *tool_use,
    gpointer        user_data
){
    Run *run = user_data;

    (void)executor;

    if (g_strcmp0 (ai_tool_use_get_name (tool_use), SUBMIT_TOOL) == 0 &&
        ai_agent_get_schema_internal (run->agent) != NULL)
        return AI_TOOL_APPROVAL_ALLOW;

    ai_agent_set_pending_approval_internal (run->agent, tool_use);
    return AI_TOOL_APPROVAL_DEFAULT;
}

/*
 * An agent that is a CLI asks through its own client, and nobody but this
 * is connected to that.  It goes to whoever listens to the worker, with the
 * agent's name on it; a handler that does not take it leaves it to the
 * client, which refuses.
 */
static gboolean
on_agent_interaction (
    AiInteractive *provider,
    AiInteraction *interaction,
    gpointer       user_data
){
    Run              *run = user_data;
    const gchar      *what = ai_agent_get_description (run->agent);
    g_autofree gchar *line = g_strdup (what != NULL ? what : "");
    gboolean          taken = FALSE;

    (void)provider;

    /* One line of it: this is a name on a card. */
    line[strcspn (line, "\r\n")] = '\0';
    if (ai_interaction_get_agent (interaction) == NULL)
        ai_interaction_set_text_internal (interaction, AI_INTERACTION_TEXT_AGENT,
                                          line[0] != '\0'
                                              ? line
                                              : ai_agent_get_id (run->agent));

    if (ai_interactive_has_handler (AI_INTERACTIVE (run->worker)))
        taken = ai_interactive_offer (AI_INTERACTIVE (run->worker), interaction);

    return taken;
}

/* Before each launch: a CLI is told to ask, or not to, as it starts. */
static void
run_watch (Run *run)
{
    AiProvider *provider = ai_agent_get_provider (run->agent);
    gboolean    wanted = run->cli && AI_IS_INTERACTIVE (provider) &&
        ai_interactive_has_handler (AI_INTERACTIVE (run->worker));

    if (wanted && run->interaction_id == 0)
    {
        run->interaction_id = g_signal_connect (provider, "interaction",
                                                G_CALLBACK (on_agent_interaction),
                                                run);
    }
    else if (!wanted && run->interaction_id != 0)
    {
        g_signal_handler_disconnect (provider, run->interaction_id);
        run->interaction_id = 0;
    }
}

/* It asks nothing itself; what it can pass on is the agent's to say. */
static gboolean
ai_local_worker_can_ask (AiInteractive *self, AiInteractionKind kind)
{
    (void)self;
    (void)kind;
    return TRUE;
}

static void
ai_local_worker_interactive_init (AiInteractiveInterface *iface)
{
    iface->can_ask = ai_local_worker_can_ask;
}

/* ================================================================
 * Running
 * ================================================================ */

static void
return_cancelled (GTask *task, AiAgent *agent)
{
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                             "agent '%s' was cancelled",
                             ai_agent_get_id (agent));
}

/* Drop the run, and start the one that waited for it, if any. */
static void
run_end (Run *run)
{
    g_autoptr(AiLocalWorker) worker = g_object_ref (run->worker);
    g_autoptr(AiAgent)       agent = g_object_ref (run->agent);
    g_autoptr(GTask)         next = g_steal_pointer (&run->next_task);
    g_autofree gchar        *prompt = g_steal_pointer (&run->next_prompt);

    g_hash_table_remove (worker->runs, ai_agent_get_id (agent));

    if (next == NULL) return;

    /* Cancelled again while it waited. */
    if (!ai_agent_state_is_live (ai_agent_get_state (agent)))
    {
        return_cancelled (next, agent);
        return;
    }

    worker_begin (worker, agent, prompt, next);
}

static void
on_run_done (
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    Run                 *run = user_data;
    g_autofree gchar    *text = NULL;
    g_autofree gchar    *problem = NULL;
    g_autoptr(GError)    error = NULL;
    g_autoptr(AiAgent)   agent = g_object_ref (run->agent);
    g_autoptr(GTask)     task = g_object_ref (run->task);
    GList               *messages = NULL;
    gboolean             settled;

    text = ai_tool_executor_run_full_finish (AI_TOOL_EXECUTOR (source), result,
                                             &messages, &error);

    if (run->superseded)
    {
        /* The agent is on its next run already, and this one's share of
         * the history was put away when that was asked for. */
        g_list_free_full (messages, g_object_unref);
        return_cancelled (task, agent);
        run_end (run);
        return;
    }

    run_detach (run);
    ai_agent_set_pending_approval_internal (agent, NULL);
    ai_agent_commit_run_internal (agent, messages);

    /* Somebody has already said how this ended: cancelled it, or closed
     * the program around it.  A late answer does not overrule them. */
    settled = ai_agent_state_is_settled (ai_agent_get_state (agent));

    if (text != NULL && !settled)
    {
        if (!run_accept_output (run, text, &problem))
        {
            run->tries++;

            if (run->tries < OUTPUT_TRIES_MAX &&
                !ai_budget_would_exceed (ai_agent_get_budget (agent),
                                         &run->over))
            {
                ai_agent_continue_run_internal (agent, problem);
                g_string_truncate (run->output, 0);
                run_launch (run);
                return;
            }

            ai_agent_set_result (agent, text);
            ai_agent_take_error (agent,
                g_error_new (AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                             "agent '%s' gave no output that fits its schema",
                             ai_agent_get_id (agent)));
            ai_agent_set_state (agent, AI_AGENT_STATE_FAILED);
            g_task_return_new_error (task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                                     "%s", ai_agent_get_error (agent)->message);
            run_end (run);
            return;
        }

        ai_agent_set_result (agent, text);
        ai_agent_set_state (agent, AI_AGENT_STATE_DONE);
        g_task_return_boolean (task, TRUE);
    }
    else
    {
        /*
         * A cancelled run is not a failed one. The distinction survives
         * all the way to the status listing, where "cancelled" says
         * somebody stopped it and "failed" says it broke -- and a caller
         * deciding whether to retry needs to know which.
         */
        gboolean cancelled = settled || text != NULL ||
            g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
            g_error_matches (error, AI_ERROR, AI_ERROR_CANCELLED) ||
            g_cancellable_is_cancelled (run->cancellable);

        /* Whatever it managed to say before it stopped is kept: a
         * half-finished answer is worth more than an empty one. */
        if (run->output->len > 0 && ai_agent_get_result (agent) == NULL)
            ai_agent_set_result (agent, run->output->str);

        /* The run loop only knows it was stopped; this knows by what.
         * Somebody who cancelled it as well has already said so. */
        if (run->over != NULL && error != NULL && !settled)
        {
            ai_agent_take_error (agent,
                                 g_error_new (AI_ERROR, AI_ERROR_CANCELLED,
                                              "agent '%s' stopped at its %s",
                                              ai_agent_get_id (agent),
                                              run->over));
            ai_agent_set_state (agent, AI_AGENT_STATE_OVER_BUDGET);
        }
        else
        {
            if (error != NULL)
                ai_agent_take_error (agent, g_steal_pointer (&error));

            if (!settled)
                ai_agent_set_state (agent, cancelled ? AI_AGENT_STATE_CANCELLED
                                                     : AI_AGENT_STATE_FAILED);
        }

        /* The GTask reports the same outcome the agent already records,
         * so a caller may wait on either. */
        if (cancelled)
            return_cancelled (task, agent);
        else
            g_task_return_new_error (
                task, AI_ERROR, AI_ERROR_TOOL_ERROR, "agent '%s' failed: %s",
                ai_agent_get_id (agent),
                ai_agent_get_error (agent) != NULL
                    ? ai_agent_get_error (agent)->message
                    : "no reason given");
    }

    /* The run is over; drop the accumulated state and the executor
     * subscription with it.  The agent itself is kept by the brigade. */
    run_end (run);
}

/* Point the executor and the provider at where this run happens. */
static void
run_place (Run *run)
{
    AiProvider  *provider = ai_agent_get_provider (run->agent);
    const gchar *directory = ai_agent_get_run_directory (run->agent);
    g_autofree gchar *here = NULL;
    GHashTable  *env = ai_agent_get_sandbox_env_internal (run->agent);

    if (directory != NULL)
        ai_tool_executor_set_working_directory (run->executor, directory);

    if (!run->cli) return;

    if (directory != NULL)
        ai_cli_client_set_working_directory (AI_CLI_CLIENT (provider),
                                             directory);

    if (env != NULL)
    {
        GHashTableIter iter;
        gpointer       key;
        gpointer       value;

        g_hash_table_iter_init (&iter, env);
        while (g_hash_table_iter_next (&iter, &key, &value))
            ai_cli_client_set_env (AI_CLI_CLIENT (provider), key, value);
    }

    /* A CLI files its sessions by directory and finds none from another,
     * so a run that moved starts a session and is given the history.  No
     * directory is this process's, which a restart may have changed. */
    here = directory != NULL ? g_strdup (directory) : g_get_current_dir ();
    if (ai_cli_client_get_session_id (AI_CLI_CLIENT (provider)) != NULL &&
        ai_agent_get_run_count (run->agent) > 1 &&
        g_strcmp0 (ai_agent_get_session_directory_internal (run->agent),
                   here) != 0)
        ai_cli_client_set_session_id (AI_CLI_CLIENT (provider), NULL);

    ai_agent_set_session_directory_internal (run->agent, here);

    /* With a session it is sent only what is new; without one, all of it. */
    ai_cli_client_mark_portable_context (AI_CLI_CLIENT (provider));
}

/* Send what the agent has been told so far, and listen. */
static void
run_launch (Run *run)
{
    AiBudget *budget = ai_agent_get_budget (run->agent);
    guint     limit = ai_budget_get_max_turns (budget);
    guint     spent = ai_budget_get_turns (budget);

    if (run->event_id == 0)
    {
        run->event_id = g_signal_connect (run->executor, "event",
                                          G_CALLBACK (on_agent_event), run);
        run->approval_id = g_signal_connect (run->executor,
                                             "approval-requested",
                                             G_CALLBACK (on_agent_approval),
                                             run);
        ai_tool_executor_set_turn_func (run->executor, on_agent_turn, run);
    }

    run_watch (run);

    /* The ceiling is on everything the agent does, so a later run gets
     * what the earlier ones left. */
    if (limit > 0) limit = limit > spent ? limit - spent : 1;

    /* A CLI takes words mid-turn only in a turn that streams.  For an API
     * it is the executor's own setting: some endpoints cannot. */
    if (run->cli)
        ai_tool_executor_set_stream (run->executor, TRUE);

    /*
     * The agent's own cancellable, not the caller's. Cancelling an agent
     * has to work from ai_agent_cancel() -- which is what the
     * agent_cancel tool and a /kill both reach -- and threading the
     * caller's here instead would leave those with nothing to cancel.
     */
    ai_tool_executor_run_full_async (run->executor,
                                     ai_agent_get_provider (run->agent),
                                     ai_agent_get_history (run->agent),
                                     ai_agent_get_system_prompt (run->agent),
                                     ai_agent_get_max_tokens (run->agent),
                                     (gint)limit, run->cancellable,
                                     on_run_done, run);
}

/* @task is borrowed. */
static void
worker_begin (
    AiLocalWorker *self,
    AiAgent       *agent,
    const gchar   *prompt,
    GTask         *task
){
    AiProvider       *provider = ai_agent_get_provider (agent);
    g_autofree gchar *instruction = NULL;
    Run              *run;

    ai_agent_begin_run (agent, prompt);

    if (provider == NULL)
    {
        ai_agent_commit_run_internal (agent, NULL);
        ai_agent_take_error (agent,
                             g_error_new (AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                                          "agent '%s' has no provider",
                                          ai_agent_get_id (agent)));
        ai_agent_set_state (agent, AI_AGENT_STATE_FAILED);
        g_task_return_new_error (task, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                                 "agent '%s' has no provider",
                                 ai_agent_get_id (agent));
        return;
    }

    run              = g_new0 (Run, 1);
    run->worker      = self;
    run->agent       = g_object_ref (agent);
    run->executor    = g_object_ref (ai_agent_get_executor (agent));
    run->task        = g_object_ref (task);
    run->output      = g_string_new (NULL);
    run->cli         = AI_IS_CLI_CLIENT (provider);

    g_hash_table_insert (self->runs, g_strdup (ai_agent_get_id (agent)), run);

    /* First: leaving a stopped state is what renews the cancellable. */
    ai_agent_set_state (agent, AI_AGENT_STATE_RUNNING);
    run->cancellable = g_object_ref (ai_agent_get_cancellable (agent));

    run_place (run);
    run_prepare_output (run);

    instruction = output_instruction (run);
    if (instruction != NULL) ai_agent_amend_prompt_internal (agent, instruction);

    run_launch (run);
}

static void
ai_local_worker_start_async (
    AiAgentWorker       *worker,
    AiAgent             *agent,
    const gchar         *prompt,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiLocalWorker    *self = AI_LOCAL_WORKER (worker);
    g_autoptr(GTask)  task = NULL;
    Run              *old;

    task = g_task_new (worker, cancellable, callback, user_data);
    g_task_set_source_tag (task, ai_local_worker_start_async);

    old = g_hash_table_lookup (self->runs, ai_agent_get_id (agent));

    if (old == NULL)
    {
        worker_begin (self, agent, prompt, task);
        return;
    }

    /* A run is still unwinding, its agent already stopped.  Put away what
     * it did and take its place when it is gone. */
    if (!old->superseded)
    {
        run_detach (old);
        ai_agent_set_pending_approval_internal (agent, NULL);
        ai_agent_commit_run_internal (agent, NULL);
        old->superseded = TRUE;
        g_cancellable_cancel (old->cancellable);
    }

    if (old->next_task != NULL) return_cancelled (old->next_task, agent);
    g_set_object (&old->next_task, task);
    g_set_str (&old->next_prompt, prompt);
}
static gboolean
ai_local_worker_start_finish (
    AiAgentWorker  *worker,
    GAsyncResult   *result,
    GError        **error
){
    g_return_val_if_fail (g_task_is_valid (result, worker), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

static gchar *
ai_local_worker_read_output (
    AiAgentWorker  *worker,
    AiAgent        *agent,
    GError        **error
){
    AiLocalWorker *self = AI_LOCAL_WORKER (worker);
    Run           *run;

    (void)error;

    /*
     * The finished answer wins over the partial one. They differ when a
     * run produced no text deltas at all -- a non-streaming provider
     * produces none -- in which case the accumulated buffer is empty and
     * the result is the only thing there is.
     */
    if (ai_agent_get_result (agent) != NULL)
        return g_strdup (ai_agent_get_result (agent));

    run = g_hash_table_lookup (self->runs, ai_agent_get_id (agent));

    if (run != NULL && run->output->len > 0)
        return g_strdup (run->output->str);

    return NULL;
}

static gboolean
ai_local_worker_cancel (
    AiAgentWorker  *worker,
    AiAgent        *agent,
    GError        **error
){
    (void)worker;
    (void)error;

    /* Always allowed, and idempotent: a caller who wants an agent stopped
     * must never be refused, including one who asks twice. */
    ai_agent_cancel (agent);
    return TRUE;
}

/* ================================================================
 * Steering
 * ================================================================ */

typedef struct
{
    AiAgent *agent;
    gchar   *text;
} Steer;

static void
steer_free (gpointer data)
{
    Steer *steer = data;

    g_object_unref (steer->agent);
    g_free (steer->text);
    g_free (steer);
}

static void
on_steered (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask)  task = user_data;
    g_autoptr(GError) error = NULL;
    Steer            *steer = g_task_get_task_data (task);
    AiSteerResult     outcome;

    outcome = ai_steerable_steer_finish (AI_STEERABLE (source), result, &error);

    if (outcome != AI_STEER_REFUSED)
        ai_agent_note_steered_internal (steer->agent, steer->text);

    ai_steer_task_return (task, outcome, outcome == AI_STEER_REFUSED
                                             ? g_steal_pointer (&error) : NULL);
}

/* The executor knows how: straight into the engine when that takes words
 * mid-turn, and otherwise at the top of the next round. */
static void
ai_local_worker_steer_async (
    AiAgentWorker       *worker,
    AiAgent             *agent,
    const gchar         *text,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiLocalWorker *self = AI_LOCAL_WORKER (worker);
    Run           *run = g_hash_table_lookup (self->runs,
                                              ai_agent_get_id (agent));
    Steer         *steer;
    GTask         *task;

    task = ai_steer_task_new (worker, cancellable, callback, user_data);

    if (run == NULL || run->superseded)
    {
        ai_steer_task_return (task, AI_STEER_REFUSED,
            g_error_new_literal (AI_STEER_ERROR, AI_STEER_ERROR_NO_ACTIVE_TURN,
                                 "the agent's run has not begun or is over"));
        g_object_unref (task);
        return;
    }

    steer = g_new0 (Steer, 1);
    steer->agent = g_object_ref (agent);
    steer->text  = g_strdup (text);
    g_task_set_task_data (task, steer, steer_free);

    ai_steerable_steer_async (AI_STEERABLE (run->executor), NULL, text,
                              cancellable, on_steered, task);
}

static AiSteerResult
ai_local_worker_steer_finish (
    AiAgentWorker  *worker,
    GAsyncResult   *result,
    GError        **error
){
    g_return_val_if_fail (g_task_is_valid (result, worker), AI_STEER_REFUSED);
    return ai_steer_task_propagate (G_TASK (result), error);
}

guint
ai_local_worker_get_pending_count (AiLocalWorker *self)
{
	g_return_val_if_fail(AI_IS_LOCAL_WORKER(self), 0);
	/* Terminal agent state precedes completion of asynchronous cancellation. */
	return g_hash_table_size(self->runs);
}

static void
ai_local_worker_worker_init (AiAgentWorkerInterface *iface)
{
    iface->start_async  = ai_local_worker_start_async;
    iface->start_finish = ai_local_worker_start_finish;
    iface->read_output  = ai_local_worker_read_output;
    iface->cancel       = ai_local_worker_cancel;
    iface->steer_async  = ai_local_worker_steer_async;
    iface->steer_finish = ai_local_worker_steer_finish;

    /* poll_state stays NULL: this worker pushes.  ai_brigade_sweep()
     * checks ai_agent_worker_can_poll() and skips us entirely. */
}
