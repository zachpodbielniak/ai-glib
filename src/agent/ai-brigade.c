/*
 * ai-brigade.c - Orchestrates a set of agents
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "agent/ai-brigade.h"
#include "agent/ai-brigade-private.h"
#include "agent/ai-agent-private.h"
#include "agent/ai-agent-store-writer-private.h"

#include "core/ai-error.h"
#include "core/ai-event.h"

#include <string.h>

/* Agents whose answer has been collected and that can still be talked to. */
#define COLLECTED_MAX (32)
#define GROUPS_MAX    (16)

/* What an agent is told when it is started again after a crash.  Whether
 * its last command ran is exactly what nobody saw. */
#define RESUME_NOTE \
    "[You were interrupted: the program running you stopped. Anything you " \
    "had begun may or may not have happened, so check before you do it again.]"

typedef enum
{
    SANDBOX_NONE,
    SANDBOX_PREPARING,
    SANDBOX_READY,
    SANDBOX_ENDING
} SandboxPhase;

/*
 * What the brigade knows about an agent that the agent does not.
 */
typedef struct
{
    GString          *mail;      /* words for its next run */
    guint             steering;  /* steers with no outcome yet */
    guint             working;   /* start_async calls not called back */

    SandboxPhase      phase;
    AiAgentIsolation *isolation; /* owned: what prepared the sandbox */
    gboolean          held;      /* kept until somebody chooses */
    gboolean          discard;   /* forget the agent when it has stopped */

    /* A run that waits for its sandbox to be made, or for the last run's
     * to be gone. */
    gboolean          waiting;
    gchar            *waiting_prompt;

    gboolean          reported;  /* its finish has been announced */

    /* A choice made while the work was still being measured: an
     * ai_brigade_keep_async() that goes on when that is done. */
    GTask            *keep_waiting;
    gchar            *keep_group;
    gboolean          keep_running;
} Track;

struct _AiBrigade
{
    GObject parent_instance;

    GHashTable    *agents;        /* id -> AiAgent* (owns a ref) */

    AiAgentHost   *host;
    AiAgentWorker *worker;
    AiAgentStore  *store;
    AiPriceTable  *prices;
    AiBudget      *budget;
    GHashTable    *charged;        /* id -> AiBudget*: what of each agent's
                                    * spending the shared budget has seen */

    guint          max_concurrent;
    gboolean       pumping;
    guint          cancelling;

    /* Agents admitted but not yet started, with the prompt each is
     * waiting to be given.  A queued agent has to keep its prompt
     * somewhere, and the agent itself is deliberately not the place: an
     * agent is one run, not a mailbox. */
    GQueue        *queue;          /* borrowed AiAgent*, in arrival order */
    GHashTable    *queued_prompts; /* id -> gchar* */

    /* Terminal agents whose outcome nothing has collected yet.  This is
     * what makes a notification possible at all: something has to
     * remember that an agent finished until whoever cares next looks. */
    GQueue        *unreported;     /* owned gchar* ids, oldest first */

    guint          next_id;

    GHashTable    *tracks;         /* id -> Track, for every agent below */
    GQueue        *collected;      /* owned AiAgent*, oldest first */
    GPtrArray     *groups;         /* owned AiAgentGroup* */
    GHashTable    *machines;       /* name -> AiAgentWorker* */
    AiAgentIsolation *isolation;

    AiAgentStoreWriter *writer;    /* set with the store */
    GSource       *mail_source;    /* delivers mail from a fresh stack */

    AiBrigadeReviveFunc revive;
    gpointer       revive_data;
    GDestroyNotify revive_data_free;

    gboolean       closing;        /* nothing starts any more */
    GTask         *shutdown;
    GSource       *shutdown_deadline;
};

G_DEFINE_TYPE (AiBrigade, ai_brigade, G_TYPE_OBJECT)

enum
{
    SIGNAL_AGENT_STATE_CHANGED,
    SIGNAL_AGENT_FINISHED,
    SIGNAL_BUDGET_EXCEEDED,
    SIGNAL_IDLE,
    SIGNAL_AGENT_CHANGED,
    SIGNAL_GROUP_SETTLED,
    SIGNAL_FACILITIES_CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static void track_free (gpointer data);
static void brigade_drop_sandboxes (AiBrigade *self);
static void sandbox_maybe_end (AiBrigade *self, AiAgent *agent);
static void keep_go_on (AiBrigade *self, AiAgent *agent);
static void brigade_forget (AiBrigade *self, AiAgent *agent);
static void brigade_schedule_mail (AiBrigade *self);
static void shutdown_check (AiBrigade *self);

static void
source_clear (GSource **source)
{
    if (*source == NULL) return;
    /* By the source: an id means something else in another context. */
    g_source_destroy(*source);
    g_clear_pointer(source, g_source_unref);
}

static void
ai_brigade_finalize (GObject *object)
{
    AiBrigade *self = AI_BRIGADE(object);

    source_clear(&self->mail_source);
    source_clear(&self->shutdown_deadline);
    brigade_drop_sandboxes(self);

    if (self->collected != NULL)
    {
        g_queue_free_full(self->collected, g_object_unref);
        self->collected = NULL;
    }
    g_clear_pointer(&self->tracks, g_hash_table_unref);
    g_clear_pointer(&self->groups, g_ptr_array_unref);
    g_clear_pointer(&self->machines, g_hash_table_unref);
    g_clear_object(&self->isolation);
    /* Whatever is still to be written is written without us. */
    g_clear_pointer(&self->writer, ai_agent_store_writer_unref);
    if (self->revive_data_free != NULL)
        self->revive_data_free(self->revive_data);

    if (self->queue != NULL)
    {
        g_queue_free(self->queue);
        self->queue = NULL;
    }

    if (self->unreported != NULL)
    {
        g_queue_free_full(self->unreported, g_free);
        self->unreported = NULL;
    }

    g_clear_pointer(&self->queued_prompts, g_hash_table_unref);
    g_clear_pointer(&self->agents, g_hash_table_destroy);
    g_clear_pointer(&self->budget, ai_budget_free);
    g_clear_pointer(&self->charged, g_hash_table_unref);
    g_clear_pointer(&self->prices, ai_price_table_free);
    g_clear_object(&self->host);
    g_clear_object(&self->worker);
    g_clear_object(&self->store);

    G_OBJECT_CLASS(ai_brigade_parent_class)->finalize(object);
}

static void
ai_brigade_class_init (AiBrigadeClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = ai_brigade_finalize;

    /**
     * AiBrigade::agent-state-changed:
     * @self: the #AiBrigade
     * @agent_id: which agent
     * @new_state: its new #AiAgentState
     */
    signals[SIGNAL_AGENT_STATE_CHANGED] = g_signal_new(
        "agent-state-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_INT);

    /**
     * AiBrigade::agent-finished:
     * @self: the #AiBrigade
     * @agent_id: which agent
     * @state: the terminal #AiAgentState
     */
    signals[SIGNAL_AGENT_FINISHED] = g_signal_new(
        "agent-finished", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_INT);

    /**
     * AiBrigade::budget-exceeded:
     * @self: the #AiBrigade
     * @reason: which ceiling was hit
     *
     * The brigade-wide budget, not an individual agent's.
     */
    signals[SIGNAL_BUDGET_EXCEEDED] = g_signal_new(
        "budget-exceeded", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * AiBrigade::idle:
     * @self: the #AiBrigade
     *
     * Emitted when the last live agent finishes.
     */
    signals[SIGNAL_IDLE] = g_signal_new(
        "idle", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);

    /**
     * AiBrigade::agent-changed:
     * @self: the #AiBrigade
     * @agent_id: which agent
     *
     * Something a listing shows changed that is not the agent's state: it
     * began or stopped waiting for an approval, its work was measured, a
     * message reached it.
     */
    signals[SIGNAL_AGENT_CHANGED] = g_signal_new(
        "agent-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * AiBrigade::group-settled:
     * @self: the #AiBrigade
     * @group_id: which group
     *
     * The last agent of a group stopped, so its answers can be compared
     * and one of them kept.
     */
    signals[SIGNAL_GROUP_SETTLED] = g_signal_new(
        "group-settled", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * AiBrigade::facilities-changed:
     * @self: the #AiBrigade
     *
     * The sandbox or the machines agents can run in changed.
     */
    signals[SIGNAL_FACILITIES_CHANGED] = g_signal_new(
        "facilities-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_brigade_init (AiBrigade *self)
{
    self->tracks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                         track_free);
    self->collected = g_queue_new();
    self->groups = g_ptr_array_new_with_free_func(g_object_unref);
    self->machines = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           g_object_unref);
    self->agents = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, g_object_unref);
    self->queue = g_queue_new();
    self->queued_prompts = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, g_free);
    self->unreported = g_queue_new();
    self->budget = ai_budget_new();
    self->charged = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                          (GDestroyNotify)ai_budget_free);
    self->max_concurrent = 4;
}

AiBrigade *
ai_brigade_new (void)
{
    return g_object_new(AI_TYPE_BRIGADE, NULL);
}

/* ── Collaborators ───────────────────────────────────────────────── */

/* Written out rather than generated: a macro saves a dozen lines and
 * costs g-ir-scanner the ability to see the annotations, which it needs
 * for every one of these to appear correctly in a binding. */

/**
 * ai_brigade_set_host:
 * @self: an #AiBrigade
 * @host: (transfer none) (nullable): what the application provides
 */
void
ai_brigade_set_host (AiBrigade *self, AiAgentHost *host)
{
    g_return_if_fail(AI_IS_BRIGADE(self));
    g_return_if_fail(host == NULL || AI_IS_AGENT_HOST(host));
    g_clear_object(&self->host);
    if (host != NULL) self->host = g_object_ref(host);
}

/**
 * ai_brigade_get_host:
 * @self: an #AiBrigade
 *
 * Returns: (transfer none) (nullable): the host.
 */
AiAgentHost *
ai_brigade_get_host (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return self->host;
}

/**
 * ai_brigade_set_worker:
 * @self: an #AiBrigade
 * @worker: (transfer none) (nullable): how agents execute
 */
void
ai_brigade_set_worker (AiBrigade *self, AiAgentWorker *worker)
{
    g_return_if_fail(AI_IS_BRIGADE(self));
    g_return_if_fail(worker == NULL || AI_IS_AGENT_WORKER(worker));
    g_clear_object(&self->worker);
    if (worker != NULL) self->worker = g_object_ref(worker);
}

/**
 * ai_brigade_get_worker:
 * @self: an #AiBrigade
 *
 * Returns: (transfer none) (nullable): the worker.
 */
AiAgentWorker *
ai_brigade_get_worker (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return self->worker;
}

/**
 * ai_brigade_set_store:
 * @self: an #AiBrigade
 * @store: (transfer none) (nullable): where records persist
 *
 * Has every agent saved as it changes, on a worker thread.  Nothing is
 * read: call ai_brigade_restore_async() for that, before starting any
 * agent, or a new one may take the name of one on disk.
 */
void
ai_brigade_set_store (AiBrigade *self, AiAgentStore *store)
{
    g_return_if_fail(AI_IS_BRIGADE(self));
    g_return_if_fail(store == NULL || AI_IS_AGENT_STORE(store));
    if (self->store == store) return;

    g_clear_pointer(&self->writer, ai_agent_store_writer_unref);
    g_clear_object(&self->store);
    if (store == NULL) return;
    self->store = g_object_ref(store);
    self->writer = ai_agent_store_writer_new(store);
}

/**
 * ai_brigade_get_store:
 * @self: an #AiBrigade
 *
 * Returns: (transfer none) (nullable): the store.
 */
AiAgentStore *
ai_brigade_get_store (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return self->store;
}

/**
 * ai_brigade_set_price_table:
 * @self: an #AiBrigade
 * @prices: (transfer none) (nullable): the table
 */
void
ai_brigade_set_price_table (AiBrigade *self, AiPriceTable *prices)
{
    g_return_if_fail(AI_IS_BRIGADE(self));
    g_clear_pointer(&self->prices, ai_price_table_free);
    if (prices != NULL) self->prices = ai_price_table_copy(prices);
}

/**
 * ai_brigade_get_price_table:
 * @self: an #AiBrigade
 *
 * Returns: (transfer none) (nullable): the table.
 */
AiPriceTable *
ai_brigade_get_price_table (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return self->prices;
}

void
ai_brigade_set_max_concurrent (AiBrigade *self, guint n)
{
    g_return_if_fail(AI_IS_BRIGADE(self));
    self->max_concurrent = n;
}

guint
ai_brigade_get_max_concurrent (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), 0);
    return self->max_concurrent;
}

/**
 * ai_brigade_get_budget:
 * @self: an #AiBrigade
 *
 * Returns: (transfer none): the brigade-wide budget.
 */
AiBudget *
ai_brigade_get_budget (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return self->budget;
}

/* ── Membership ──────────────────────────────────────────────────── */

static void brigade_pump_queue (AiBrigade *self);

static void
track_free (gpointer data)
{
    Track *track = data;

    if (track->keep_waiting != NULL)
    {
        g_autoptr(GTask) keep = g_steal_pointer(&track->keep_waiting);

        g_task_return_new_error(keep, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                "the agent was removed before its work was kept");
    }
    g_free(track->keep_group);

    if (track->mail != NULL) g_string_free(track->mail, TRUE);
    g_clear_object(&track->isolation);
    g_free(track->waiting_prompt);
    g_free(track);
}

static Track *
track_of (AiBrigade *self, AiAgent *agent)
{
    return g_hash_table_lookup(self->tracks, ai_agent_get_id(agent));
}

static void
mail_add (Track *track, const gchar *text)
{
    if (track->mail == NULL) track->mail = g_string_new(NULL);
    if (track->mail->len > 0) g_string_append(track->mail, "\n\n");
    g_string_append(track->mail, text);
}

static void
mail_drop (Track *track)
{
    if (track->mail == NULL) return;
    g_string_free(track->mail, TRUE);
    track->mail = NULL;
}

static AiAgent *
find_collected (AiBrigade *self, const gchar *id)
{
    GList *iter;

    for (iter = self->collected->head; iter != NULL; iter = iter->next)
        if (g_strcmp0(ai_agent_get_id(iter->data), id) == 0)
            return iter->data;

    return NULL;
}

/* Write the agent down as it is now, off the loop. */
static void
brigade_save (AiBrigade *self, AiAgent *agent)
{
    AiAgentRecordFlags  flags = { 0 };
    Track              *track = track_of(self, agent);
    const gchar        *id = ai_agent_get_id(agent);

    if (self->writer == NULL || track == NULL || track->discard) return;

    flags.collected = find_collected(self, id) != NULL;
    flags.reported  = track->reported;
    flags.isolated  = ai_agent_get_isolated(agent);
    flags.held      = track->held;
    /* One that never began has its prompt here and nowhere else. */
    flags.mail      = ai_agent_get_state(agent) == AI_AGENT_STATE_QUEUED
        ? g_hash_table_lookup(self->queued_prompts, id)
        : track->waiting ? track->waiting_prompt
        : track->mail != NULL ? track->mail->str : NULL;

    ai_agent_store_writer_save(self->writer, id,
                               ai_agent_snapshot_new_internal(agent, &flags));
}

static void
unreported_drop (AiBrigade *self, const gchar *id)
{
    GList *link;

    while ((link = g_queue_find_custom(self->unreported, id,
                                       (GCompareFunc)g_strcmp0)) != NULL)
    {
        g_free(link->data);
        g_queue_delete_link(self->unreported, link);
    }
}

static void
group_check_settled (AiBrigade *self, AiAgent *agent)
{
    AiAgentGroup *group = ai_brigade_get_group(self, ai_agent_get_group(agent));

    if (group != NULL && ai_agent_group_get_kept(group) == NULL &&
        ai_agent_group_is_settled(group))
        g_signal_emit(self, signals[SIGNAL_GROUP_SETTLED], 0,
                      ai_agent_group_get_id(group));
}

static void
on_agent_approval_changed (AiAgent *agent, gpointer user_data)
{
    AiBrigade *self = user_data;

    g_signal_emit(self, signals[SIGNAL_AGENT_CHANGED], 0,
                  ai_agent_get_id(agent));
}

static void
on_agent_state_changed (AiAgent *agent, gint old_state, gint new_state,
                        gpointer user_data)
{
    AiBrigade *self = user_data;
    const gchar *reason = NULL;
    Track *track = track_of(self, agent);

    (void)old_state;

    /* A handler may reap the agent, or drop the brigade. */
    g_object_ref(self);
    g_object_ref(agent);

    if (track != NULL && ai_agent_state_is_settled((AiAgentState)new_state))
    {
        track->waiting = FALSE;
        g_clear_pointer(&track->waiting_prompt, g_free);

        /* Words sent to an agent somebody then stopped, or that has
         * nothing left to spend, are not a reason to start it again. */
        if (new_state == AI_AGENT_STATE_CANCELLED ||
            new_state == AI_AGENT_STATE_OVER_BUDGET)
            mail_drop(track);
        if (ai_agent_state_is_terminal((AiAgentState)new_state))
            track->reported = FALSE;
    }

    /* Before anybody hears of it: what a listener is told has happened is
     * on its way to the disk. */
    brigade_save(self, agent);

    g_signal_emit(self, signals[SIGNAL_AGENT_STATE_CHANGED], 0,
                  ai_agent_get_id(agent), new_state);

    if (ai_agent_state_is_settled((AiAgentState)new_state))
        group_check_settled(self, agent);

    if (ai_agent_state_is_terminal((AiAgentState)new_state))
    {
        /* Remember it finished until somebody collects the news.  A
         * conversation only looks between turns, so without this the
         * fact would be gone by the time anyone could act on it. */
        g_queue_push_tail(self->unreported, g_strdup(ai_agent_get_id(agent)));

        g_signal_emit(self, signals[SIGNAL_AGENT_FINISHED], 0,
                      ai_agent_get_id(agent), new_state);

        /* A slot just freed.  Started before ::idle is considered, so a
         * queued agent taking the slot means the brigade was never idle
         * -- which is the truth. */
        brigade_pump_queue(self);

        if (ai_brigade_count_live(self) == 0)
            g_signal_emit(self, signals[SIGNAL_IDLE], 0);

        /* Not from here: the agent has still to say that it finished. */
        track = track_of(self, agent);
        if (track != NULL && track->mail != NULL) brigade_schedule_mail(self);
        sandbox_maybe_end(self, agent);
    }

    if (ai_budget_exceeded(self->budget, &reason))
        g_signal_emit(self, signals[SIGNAL_BUDGET_EXCEEDED], 0, reason);

    g_object_unref(agent);
    g_object_unref(self);
}

/* Charge the shared budget with what @agent spent since the last look. */
static void
brigade_charge (AiBrigade *self, AiAgent *agent)
{
    AiBudget *now = ai_agent_get_budget(agent);
    AiBudget *seen = g_hash_table_lookup(self->charged,
                                         ai_agent_get_id(agent));
    guint64   input;
    guint64   output;
    gint64    cost;
    guint     turns;

    if (seen == NULL) return;

    input  = ai_budget_get_input_tokens(now) - ai_budget_get_input_tokens(seen);
    output = ai_budget_get_output_tokens(now) - ai_budget_get_output_tokens(seen);
    cost   = ai_budget_get_cost_micros(now) - ai_budget_get_cost_micros(seen);

    /* An API provider reports tokens and no price; the brigade may have
     * been given one. */
    if (cost <= 0 && self->prices != NULL && ai_agent_get_model(agent) != NULL)
    {
        cost = ai_price_table_cost_micros(self->prices,
                                          ai_agent_get_model(agent),
                                          input, output);

        /* The agent's own figure and ceiling too: a price known here is
         * not unknown there. */
        if (cost >= 0) ai_agent_add_cost_internal(agent, cost);
    }

    for (turns = ai_budget_get_turns(seen); turns < ai_budget_get_turns(now);
         turns++)
        ai_budget_add_turn(self->budget);

    ai_budget_add_usage(self->budget, input, output, MAX(cost, 0));

    g_hash_table_replace(self->charged, g_strdup(ai_agent_get_id(agent)),
                         ai_budget_copy(now));
}

static void
on_agent_progress (AiAgent *agent, guint turns, guint64 in_tokens,
                   guint64 out_tokens, gpointer user_data)
{
    AiBrigade *self = user_data;
    const gchar *reason = NULL;

    (void)turns; (void)in_tokens; (void)out_tokens;

    /* The brigade budget is charged from each agent's own accounting
     * rather than tracked separately, so the two cannot disagree about
     * what was spent. */
    brigade_charge(self, agent);
    brigade_save(self, agent);

    if (ai_budget_exceeded(self->budget, &reason))
        g_signal_emit(self, signals[SIGNAL_BUDGET_EXCEEDED], 0, reason);
}

gboolean
ai_brigade_add (AiBrigade *self, AiAgent *agent)
{
    const gchar *id;
    gboolean     was_collected;

    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);
    g_return_val_if_fail(AI_IS_AGENT(agent), FALSE);

    id = ai_agent_get_id(agent);
    g_return_val_if_fail(id != NULL, FALSE);

    if (g_hash_table_contains(self->agents, id)) return FALSE;

    /* A collected agent of that name gives it up, unless it is this one. */
    {
        AiAgent *old = find_collected(self, id);

        if (old != NULL && old != agent) brigade_forget(self, old);
        was_collected = old == agent;
    }

    if (!g_hash_table_contains(self->tracks, id))
        g_hash_table_insert(self->tracks, g_strdup(id), g_new0(Track, 1));

    g_hash_table_insert(self->agents, g_strdup(id), g_object_ref(agent));
    /* After taking a reference of our own: that one may be the last. */
    if (was_collected)
    {
        g_queue_remove(self->collected, agent);
        g_object_unref(agent);
    }
    /* What it spent before it joined was not spent here. */
    g_hash_table_insert(self->charged, g_strdup(id),
                        ai_budget_copy(ai_agent_get_budget(agent)));

    /* Agents can be retained by callers after the brigade is destroyed. */
    g_signal_connect_object(agent, "state-changed",
                            G_CALLBACK(on_agent_state_changed), self, 0);
    g_signal_connect_object(agent, "progress",
                            G_CALLBACK(on_agent_progress), self, 0);
    g_signal_connect_object(agent, "approval-changed",
                            G_CALLBACK(on_agent_approval_changed), self, 0);
    return TRUE;
}

/**
 * ai_brigade_get:
 * @self: an #AiBrigade
 * @id: the agent id
 *
 * Returns: (transfer none) (nullable): the agent, or %NULL.
 */
AiAgent *
ai_brigade_get (AiBrigade *self, const gchar *id)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    if (id == NULL) return NULL;
    return g_hash_table_lookup(self->agents, id);
}

/* Stop listening to an agent and forget everything keyed by it but its
 * track.  A queue entry left behind would be dispatched against an agent
 * nothing tracks any more, and an unreported id would announce the finish
 * of something a caller can no longer look up. */
static void
brigade_detach (AiBrigade *self, AiAgent *agent)
{
    const gchar *id = ai_agent_get_id(agent);

    g_signal_handlers_disconnect_by_data(agent, self);
    g_queue_remove_all(self->queue, agent);
    g_hash_table_remove(self->charged, id);
    g_hash_table_remove(self->queued_prompts, id);
    unreported_drop(self, id);
    g_hash_table_remove(self->agents, id);
}

/**
 * ai_brigade_remove:
 * @self: an #AiBrigade
 * @id: the agent id
 *
 * Forgets an agent, running, finished or collected: its record and its
 * sandbox go too.  It is not stopped; ai_agent_cancel() it first.
 *
 * Returns: %FALSE when there is no such agent
 */
gboolean
ai_brigade_remove (AiBrigade *self, const gchar *id)
{
    AiAgent *agent;

    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);
    if (id == NULL) return FALSE;

    agent = g_hash_table_lookup(self->agents, id);
    if (agent == NULL) agent = find_collected(self, id);
    if (agent == NULL) return FALSE;

    brigade_forget(self, agent);
    return TRUE;
}

/**
 * ai_brigade_list:
 * @self: an #AiBrigade
 *
 * Returns: (transfer container) (element-type AiAgent): every agent.
 */
GList *
ai_brigade_list (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return g_hash_table_get_values(self->agents);
}

/**
 * ai_brigade_list_collected:
 * @self: an #AiBrigade
 *
 * The agents whose answer has been collected with ai_brigade_reap().  They
 * are out of ai_brigade_list() and ai_brigade_get(), so a listing does not
 * grow for ever, but the last 32 of them can still be sent a message, and
 * read.
 *
 * Returns: (transfer container) (element-type AiAgent): the agents, oldest
 *   first
 */
GList *
ai_brigade_list_collected (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return g_list_copy(self->collected->head);
}

guint
ai_brigade_count_live (AiBrigade *self)
{
    GHashTableIter iter;
    gpointer k, v;
    guint n = 0;

    g_return_val_if_fail(AI_IS_BRIGADE(self), 0);

    g_hash_table_iter_init(&iter, self->agents);
    while (g_hash_table_iter_next(&iter, &k, &v))
        if (ai_agent_state_is_live(ai_agent_get_state(AI_AGENT(v)))) n++;

    return n;
}

gboolean
ai_brigade_can_start (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);

    if (self->cancelling != 0 || self->closing) return FALSE;
    if (ai_budget_exceeded(self->budget, NULL)) return FALSE;
    if (self->max_concurrent == 0) return TRUE;
    return ai_brigade_count_live(self) < self->max_concurrent;
}

/* ── Dispatch ────────────────────────────────────────────────────── */

/* For a walk whose callbacks may remove what is being walked. */
static void
hold_agent (gpointer data, gpointer user_data)
{
    (void)user_data;
    g_object_ref(data);
}

/* A call that may come back after the brigade has gone. */
typedef struct
{
    GWeakRef  brigade;
    AiAgent  *agent;     /* owned */
    gchar    *text;
} Call;

static Call *
call_new (AiBrigade *self, AiAgent *agent, const gchar *text)
{
    Call *call = g_new0(Call, 1);

    g_weak_ref_init(&call->brigade, self);
    call->agent = g_object_ref(agent);
    call->text  = g_strdup(text);
    return call;
}

static void
call_free (Call *call)
{
    g_weak_ref_clear(&call->brigade);
    g_object_unref(call->agent);
    g_free(call->text);
    g_free(call);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Call, call_free)

/* ── Sandboxes ───────────────────────────────────────────────────── */

typedef enum
{
    SANDBOX_PREPARE,
    SANDBOX_MEASURE,    /* what did it change; leave it there */
    SANDBOX_END,        /* ...and take it away */
    SANDBOX_KEEP        /* take the work out of it, then take it away */
} SandboxOp;

/* Everything a worker thread needs, and everything it found out. */
typedef struct
{
    SandboxOp         op;
    AiAgentIsolation *isolation;
    AiAgent          *agent;
    gchar            *cwd;
    GHashTable       *env;
    gboolean          measured;
    guint             files;
    guint             added;
    guint             removed;
} SandboxJob;

static void
sandbox_job_free (gpointer data)
{
    SandboxJob *job = data;

    g_object_unref(job->isolation);
    g_object_unref(job->agent);
    g_free(job->cwd);
    g_clear_pointer(&job->env, g_hash_table_unref);
    g_free(job);
}

static void
sandbox_thread (GTask *task, gpointer source, gpointer data,
                GCancellable *cancellable)
{
    SandboxJob *job = data;
    GError     *error = NULL;
    gboolean    ok = TRUE;

    (void)source;
    (void)cancellable;

    if (job->op == SANDBOX_PREPARE)
    {
        ok = ai_agent_isolation_prepare(job->isolation, job->agent, &job->cwd,
                                        &job->env, &error);
        /* A half-made sandbox is exactly what leaks. */
        if (!ok) ai_agent_isolation_teardown(job->isolation, job->agent);
    }
    else
    {
        job->measured = ai_agent_isolation_get_diffstat(
            job->isolation, job->agent, &job->files, &job->added,
            &job->removed);

        if (job->op == SANDBOX_KEEP)
            ok = ai_agent_isolation_keep(job->isolation, job->agent, &error);

        /* Work that could not be taken out stays where it can be found. */
        if (ok && job->op != SANDBOX_MEASURE)
            ai_agent_isolation_teardown(job->isolation, job->agent);
    }

    if (ok)
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_error(task, error != NULL ? error : g_error_new_literal(
            AI_ERROR, AI_ERROR_TOOL_ERROR, "the sandbox gave no reason"));
}

static void
sandbox_run (AiAgentIsolation *isolation, AiAgent *agent, SandboxOp op,
             GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask)  task = g_task_new(NULL, NULL, callback, user_data);
    SandboxJob       *job = g_new0(SandboxJob, 1);

    job->op = op;
    job->isolation = g_object_ref(isolation);
    job->agent = g_object_ref(agent);
    g_task_set_task_data(task, job, sandbox_job_free);
    g_task_run_in_thread(task, sandbox_thread);
}

static void brigade_dispatch (AiBrigade *self, AiAgent *agent,
                              const gchar *prompt);
static void brigade_launch (AiBrigade *self, AiAgent *agent,
                            const gchar *prompt);

static void
brigade_fail (AiAgent *agent, GError *error)
{
    ai_agent_take_error(agent, error);
    ai_agent_set_state(agent, AI_AGENT_STATE_FAILED);
}

/* The sandbox is made, or is not. */
static void
on_sandbox_prepared (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(Call)       call = user_data;
    g_autoptr(AiBrigade)  self = g_weak_ref_get(&call->brigade);
    SandboxJob           *job = g_task_get_task_data(G_TASK(result));
    Track                *track = self != NULL ? track_of(self, call->agent)
                                               : NULL;
    g_autofree gchar     *prompt = NULL;
    GError               *error = NULL;
    gboolean              ok;

    (void)source;

    ok = g_task_propagate_boolean(G_TASK(result), &error);

    /* Nobody is left to run anything in it. */
    if (track == NULL)
    {
        g_clear_error(&error);
        if (ok) sandbox_run(job->isolation, job->agent, SANDBOX_END, NULL, NULL);
        return;
    }

    prompt = g_steal_pointer(&track->waiting_prompt);

    if (!ok)
    {
        gboolean waiting = track->waiting;

        track->waiting = FALSE;
        track->phase = SANDBOX_NONE;
        g_clear_object(&track->isolation);
        g_prefix_error(&error, "no sandbox for agent '%s': ",
                       ai_agent_get_id(call->agent));

        if (waiting) brigade_fail(call->agent, error);
        else g_clear_error(&error);

        if (track_of(self, call->agent) == track && track->discard)
            brigade_forget(self, call->agent);
        shutdown_check(self);
        return;
    }

    track->phase = SANDBOX_READY;
    ai_agent_set_sandbox_internal(call->agent, job->cwd, job->env);

    if (track->waiting && ai_agent_state_is_live(ai_agent_get_state(call->agent)))
    {
        track->waiting = FALSE;
        brigade_launch(self, call->agent, prompt);
    }
    else
    {
        /* Cancelled while it was being made. */
        sandbox_maybe_end(self, call->agent);
    }

    shutdown_check(self);
}

static void
on_sandbox_ended (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(Call)       call = user_data;
    g_autoptr(AiBrigade)  self = g_weak_ref_get(&call->brigade);
    SandboxJob           *job = g_task_get_task_data(G_TASK(result));
    Track                *track = self != NULL ? track_of(self, call->agent)
                                               : NULL;

    (void)source;

    g_task_propagate_boolean(G_TASK(result), NULL);

    if (job->measured)
        ai_agent_set_diffstat_internal(call->agent, job->files, job->added,
                                       job->removed);

    if (track == NULL) return;

    if (job->op == SANDBOX_MEASURE)
    {
        track->phase = SANDBOX_READY;
    }
    else
    {
        track->phase = SANDBOX_NONE;
        g_clear_object(&track->isolation);
        ai_agent_set_sandbox_internal(call->agent, NULL, NULL);
    }

    if (track->discard)
    {
        /* Chosen against while it was being measured. */
        if (track->phase == SANDBOX_READY) sandbox_maybe_end(self, call->agent);
        else brigade_forget(self, call->agent);
        shutdown_check(self);
        return;
    }

    brigade_save(self, call->agent);
    g_signal_emit(self, signals[SIGNAL_AGENT_CHANGED], 0,
                  ai_agent_get_id(call->agent));

    track = track_of(self, call->agent);

    if (track != NULL && track->waiting)
    {
        g_autofree gchar *prompt = g_steal_pointer(&track->waiting_prompt);

        track->waiting = FALSE;
        brigade_dispatch(self, call->agent, prompt);
    }

    keep_go_on(self, call->agent);
    shutdown_check(self);
}

/* What to take a sandbox away with.  A restored agent's was made by
 * another process, and its track does not say. */
static AiAgentIsolation *
sandbox_isolation (AiBrigade *self, AiAgent *agent, Track *track)
{
    if (track->isolation != NULL) return track->isolation;
    if (ai_agent_get_isolation(agent) != NULL)
        return ai_agent_get_isolation(agent);
    return self->isolation;
}

/*
 * The agent's run is over and nothing of it is left running: measure what
 * it did and take the sandbox away, unless it is held for a choice.
 *
 * An interrupted agent keeps its sandbox.  Half-done work is what resuming
 * it goes back to, and its record says where it is, so it is taken away
 * when the agent is done or removed.
 */
static void
sandbox_maybe_end (AiBrigade *self, AiAgent *agent)
{
    Track            *track = track_of(self, agent);
    AiAgentIsolation *isolation;

    if (track == NULL || track->phase != SANDBOX_READY || track->working > 0)
        return;

    if (!track->waiting && !track->discard &&
        !ai_agent_state_is_terminal(ai_agent_get_state(agent)))
        return;

    isolation = sandbox_isolation(self, agent, track);

    if (isolation == NULL)
    {
        g_message("agent '%s' leaves its sandbox behind in %s: nothing here "
                  "can remove it", ai_agent_get_id(agent),
                  ai_agent_get_sandbox_internal(agent));
        track->phase = SANDBOX_NONE;
        ai_agent_set_sandbox_internal(agent, NULL, NULL);
        if (track->discard) brigade_forget(self, agent);
        return;
    }

    track->phase = SANDBOX_ENDING;
    sandbox_run(isolation, agent,
                track->held && !track->discard ? SANDBOX_MEASURE : SANDBOX_END,
                on_sandbox_ended, call_new(self, agent, NULL));
}

/* Without a brigade nobody will ever ask for these again.  One whose agent
 * was interrupted, or that waits for a choice, is in a record. */
static void
brigade_drop_sandboxes (AiBrigade *self)
{
    GHashTableIter iter;
    gpointer       key;
    gpointer       value;

    g_hash_table_iter_init(&iter, self->tracks);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        Track   *track = value;
        AiAgent *agent = g_hash_table_lookup(self->agents, key);

        if (track->phase != SANDBOX_READY || track->isolation == NULL ||
            agent == NULL || track->held ||
            ai_agent_get_state(agent) == AI_AGENT_STATE_INTERRUPTED)
            continue;

        g_cancellable_cancel(ai_agent_get_cancellable(agent));
        sandbox_run(track->isolation, agent, SANDBOX_END, NULL, NULL);
    }
}

/* ── Running ─────────────────────────────────────────────────────── */

static AiAgentWorker *
brigade_worker_for (AiBrigade *self, AiAgent *agent)
{
    if (ai_agent_get_worker(agent) != NULL) return ai_agent_get_worker(agent);
    if (ai_agent_get_machine(agent) != NULL)
        return g_hash_table_lookup(self->machines, ai_agent_get_machine(agent));
    return self->worker;
}

/*
 * Reap the GTask the worker completes.
 *
 * There is nothing to report here: the worker has already moved the
 * agent to a terminal state, which is where an interested caller reads
 * the outcome from.  Not calling start_finish() would leak the task, and
 * a failure logged as anything above g_debug would abort a test run for
 * something that is ordinary operation.
 */
static void
on_worker_started (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(Call)      call = user_data;
    g_autoptr(AiBrigade) self = g_weak_ref_get(&call->brigade);
    g_autoptr(GError)    error = NULL;
    Track               *track;

    if (!ai_agent_worker_start_finish(AI_AGENT_WORKER(source), result, &error))
        g_debug("brigade: agent run ended: %s",
                error != NULL ? error->message : "no reason given");

    track = self != NULL ? track_of(self, call->agent) : NULL;
    if (track == NULL) return;

    if (track->working > 0) track->working--;

    if (track->discard && track->phase == SANDBOX_NONE && track->working == 0)
        brigade_forget(self, call->agent);
    else
    {
        sandbox_maybe_end(self, call->agent);
        keep_go_on(self, call->agent);
    }

    shutdown_check(self);
}

static void
brigade_launch (AiBrigade *self, AiAgent *agent, const gchar *prompt)
{
    AiAgentWorker *worker = brigade_worker_for(self, agent);

    if (worker == NULL)
    {
        brigade_fail(agent, g_error_new(
            AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
            "there is no machine '%s' to run agent '%s' on",
            ai_agent_get_machine(agent), ai_agent_get_id(agent)));
        return;
    }

    track_of(self, agent)->working++;
    ai_agent_worker_start_async(worker, agent, prompt, NULL,
                                on_worker_started, call_new(self, agent, NULL));
}

static void
brigade_dispatch (AiBrigade *self, AiAgent *agent, const gchar *prompt)
{
    Track            *track;
    AiAgentIsolation *isolation;

    /* The shared clock runs from the first agent. */
    if (ai_budget_get_elapsed_ms(self->budget) == 0)
        ai_budget_start(self->budget);

    ai_agent_set_state(agent, AI_AGENT_STATE_STARTING);

    /* Somebody who heard that may have cancelled it, or removed it. */
    track = track_of(self, agent);
    if (track == NULL || ai_agent_get_state(agent) != AI_AGENT_STATE_STARTING)
        return;

    if (!ai_agent_get_isolated(agent) ||
        (track->phase == SANDBOX_READY &&
         (track->held || track->working == 0)))
    {
        brigade_launch(self, agent, prompt);
        return;
    }

    /* The last run's sandbox is on its way out, or this one's is being
     * made already; on_sandbox_*() goes on from there. */
    track->waiting = TRUE;
    g_set_str(&track->waiting_prompt, prompt);
    brigade_save(self, agent);

    if (track->phase != SANDBOX_NONE) return;

    isolation = ai_agent_get_isolation(agent) != NULL
        ? ai_agent_get_isolation(agent) : self->isolation;

    if (isolation == NULL)
    {
        brigade_fail(agent, g_error_new(
            AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
            "agent '%s' was to run in a sandbox and there is none here",
            ai_agent_get_id(agent)));
        return;
    }

    track->phase = SANDBOX_PREPARING;
    g_set_object(&track->isolation, isolation);
    sandbox_run(isolation, agent, SANDBOX_PREPARE, on_sandbox_prepared,
                call_new(self, agent, NULL));
}

/* Everything about an agent, its record and its sandbox included. */
static void
brigade_forget (AiBrigade *self, AiAgent *agent)
{
    g_autoptr(AiAgent)  held = g_object_ref(agent);
    g_autofree gchar   *id = g_strdup(ai_agent_get_id(agent));
    Track              *track = track_of(self, agent);
    AiAgentGroup       *group = ai_brigade_get_group(self,
                                                     ai_agent_get_group(agent));

    if (track != NULL && track->phase == SANDBOX_READY &&
        sandbox_isolation(self, agent, track) != NULL)
        sandbox_run(sandbox_isolation(self, agent, track), agent, SANDBOX_END,
                    NULL, NULL);

    brigade_detach(self, agent);
    if (g_queue_remove(self->collected, agent)) g_object_unref(agent);
    g_hash_table_remove(self->tracks, id);

    /* A group that has been decided keeps its comparison. */
    if (group != NULL && ai_agent_group_get_kept(group) == NULL)
        ai_agent_group_drop_internal(group, id);

    if (self->writer != NULL) ai_agent_store_writer_remove(self->writer, id);
}

/*
 * Start whatever the concurrency limit now has room for.
 *
 * Guarded against re-entry because dispatching changes an agent's state,
 * which lands back in on_agent_state_changed(), which pumps.  An agent
 * that fails the instant it starts -- one with no provider, say -- makes
 * that a same-stack recursion rather than a theoretical one.
 */
static void
brigade_pump_queue (AiBrigade *self)
{
    if (self->pumping || self->cancelling != 0) return;
    self->pumping = TRUE;

    while (!g_queue_is_empty(self->queue) && ai_brigade_can_start(self))
    {
        AiAgent          *agent = g_queue_pop_head(self->queue);
        const gchar      *id    = ai_agent_get_id(agent);
        g_autofree gchar *prompt = NULL;

        prompt = g_strdup(g_hash_table_lookup(self->queued_prompts, id));
        g_hash_table_remove(self->queued_prompts, id);

        /*
         * A queue entry is an intention, not a commitment. An agent
         * cancelled while it waited has already left
         * %AI_AGENT_STATE_QUEUED, and starting it now would restart work
         * somebody explicitly stopped -- from their side, a kill that
         * did nothing but delay.
         */
        if (ai_agent_get_state(agent) != AI_AGENT_STATE_QUEUED)
            continue;

        brigade_dispatch(self, agent, prompt);
    }

    self->pumping = FALSE;
}

/**
 * ai_brigade_start:
 * @self: an #AiBrigade
 * @agent: (transfer none): the agent to run
 * @prompt: what to ask it
 * @error: (out) (optional): return location for a #GError
 *
 * Admits @agent and starts it, or queues it behind the concurrency
 * limit.
 *
 * Returns as soon as the agent has been admitted --- it does not wait for
 * the run.  That is what "background" means here: the outcome arrives
 * later through #AiBrigade::agent-finished, or is found by asking, and
 * the caller carries on in the meantime.
 *
 * A queued agent is %AI_AGENT_STATE_QUEUED and is dispatched, in arrival
 * order, when a slot frees.  Nothing is dropped for want of a slot.
 *
 * Returns: %FALSE if there is no worker, or the id collides with a
 *   different agent already present.
 */
gboolean
ai_brigade_start (AiBrigade *self, AiAgent *agent, const gchar *prompt,
                  GError **error)
{
    const gchar *id;
    AiAgent     *existing;

    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);
    g_return_val_if_fail(AI_IS_AGENT(agent), FALSE);

    if (brigade_worker_for(self, agent) == NULL)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                            "this brigade has no worker, so it cannot run "
                            "anything");
        return FALSE;
    }

    id = ai_agent_get_id(agent);
    existing = id != NULL ? g_hash_table_lookup(self->agents, id) : NULL;

    if (existing != NULL && existing != agent)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "an agent named '%s' is already registered", id);
        return FALSE;
    }

    /* A second run on top of a first would share its executor. */
    if (ai_agent_state_is_live(ai_agent_get_state(agent)) ||
        ai_agent_get_state(agent) == AI_AGENT_STATE_QUEUED || self->closing)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    self->closing ? "agent '%s' cannot start: the agents are "
                                    "being shut down"
                                  : "agent '%s' has not finished what it was "
                                    "given; send it a message instead", id);
        return FALSE;
    }

    if (existing == NULL && !ai_brigade_add(self, agent))
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "could not register agent '%s'", id != NULL ? id : "(null)");
        return FALSE;
    }

    if (ai_brigade_can_start(self))
    {
        brigade_dispatch(self, agent, prompt);
        return TRUE;
    }

    /* The prompt first: the state change is what has the agent saved. */
    g_hash_table_replace(self->queued_prompts, g_strdup(id), g_strdup(prompt));
    g_queue_push_tail(self->queue, agent);
    ai_agent_set_state(agent, AI_AGENT_STATE_QUEUED);

    return TRUE;
}

/**
 * ai_brigade_take_finished:
 * @self: an #AiBrigade
 *
 * Collects the id of one agent that finished since this was last called.
 *
 * The brigade remembers every terminal transition until somebody asks,
 * because the thing that most wants to know --- a conversation, between
 * turns --- is not looking when it happens.  Ids come back oldest first
 * and each is reported exactly once, so a caller draining this in a loop
 * sees every finish in order and none twice.
 *
 * The agent itself stays registered; this reports the news, not the
 * result. Use ai_brigade_reap() to collect that and drop the record.
 *
 * Returns: (transfer full) (nullable): an agent id, or %NULL when there
 *   is nothing new.
 */
gchar *
ai_brigade_take_finished (AiBrigade *self)
{
    gchar   *id;
    AiAgent *agent;

    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);

    id = g_queue_pop_head(self->unreported);
    agent = id != NULL ? g_hash_table_lookup(self->agents, id) : NULL;

    /* Once is once across a restart too. */
    if (agent != NULL)
    {
        track_of(self, agent)->reported = TRUE;
        brigade_save(self, agent);
    }

    return id;
}

/**
 * ai_brigade_reap:
 * @self: an #AiBrigade
 * @id: the agent id
 * @error: (out) (optional): return location for a #GError
 *
 * Collects a finished agent's output and takes it out of the list.  For an
 * agent with an output schema that is the typed output, as JSON.
 *
 * It can still be sent a message, which puts it back: see
 * ai_brigade_list_collected().  ai_brigade_remove() forgets it for good.
 *
 * Refuses an agent that is not ai_brigade_is_settled() rather than waiting: a caller that
 * blocks here has stopped being a caller and become the run.  Check
 * ai_agent_get_state() first, or wait for #AiBrigade::agent-finished.
 *
 * A run that failed still reaps --- its error message is the output ---
 * because "what happened to it" is exactly what the caller asked for.
 *
 * Returns: (transfer full) (nullable): the final text, or %NULL on error.
 */
gchar *
ai_brigade_reap (AiBrigade *self, const gchar *id, GError **error)
{
    AiAgent      *agent;
    const gchar  *result;
    gchar        *out;

    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);

    agent = ai_brigade_get(self, id);

    if (agent == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "no agent named '%s'", id != NULL ? id : "(null)");
        return NULL;
    }

    if (ai_agent_state_is_live(ai_agent_get_state(agent)) ||
        ai_agent_get_state(agent) == AI_AGENT_STATE_QUEUED)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "agent '%s' is still %s", id,
                    ai_agent_state_to_string(ai_agent_get_state(agent)));
        return NULL;
    }

    if (!ai_brigade_is_settled(self, id) &&
        ai_agent_state_is_settled(ai_agent_get_state(agent)))
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "agent '%s' has a message still to answer", id);
        return NULL;
    }

    result = ai_agent_get_output(agent) != NULL ? ai_agent_get_output(agent)
                                                : ai_agent_get_result(agent);

    if (result != NULL)
    {
        out = g_strdup(result);
    }
    else if (ai_agent_get_error(agent) != NULL)
    {
        out = g_strdup_printf("agent '%s' %s: %s", id,
                              ai_agent_state_to_string(ai_agent_get_state(agent)),
                              ai_agent_get_error(agent)->message);
    }
    else
    {
        out = g_strdup_printf("agent '%s' %s and produced no output", id,
                              ai_agent_state_to_string(ai_agent_get_state(agent)));
    }

    /* Out of sight, and still there to be asked about its answer. */
    g_object_ref(agent);
    brigade_detach(self, agent);
    g_queue_push_tail(self->collected, agent);
    track_of(self, agent)->reported = TRUE;
    brigade_save(self, agent);

    while (g_queue_get_length(self->collected) > COLLECTED_MAX)
        brigade_forget(self, g_queue_peek_head(self->collected));

    return out;
}

/**
 * ai_brigade_generate_id:
 * @self: an #AiBrigade
 * @prefix: (nullable): a stem for the name, or %NULL for "agent"
 *
 * Mints an id nothing in this brigade is using.
 *
 * Ids are short and readable (`agent-1`, `reviewer-2`) because they are
 * typed back at a tool and read in a status listing; a UUID would be
 * correct and useless.
 *
 * Returns: (transfer full): a fresh id.
 */
gchar *
ai_brigade_generate_id (AiBrigade *self, const gchar *prefix)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);

    if (prefix == NULL || prefix[0] == '\0') prefix = "agent";

    for (;;)
    {
        g_autofree gchar *candidate = NULL;

        self->next_id++;
        candidate = g_strdup_printf("%s-%u", prefix, self->next_id);

        if (!g_hash_table_contains(self->tracks, candidate))
            return g_steal_pointer(&candidate);
    }
}

guint
ai_brigade_cancel_all (AiBrigade *self)
{
    g_autoptr(GPtrArray) agents = g_ptr_array_new_with_free_func(g_object_unref);
    GHashTableIter iter;
    gpointer value;
    guint i;
    guint n = 0;

    g_return_val_if_fail(AI_IS_BRIGADE(self), 0);

    /* Hold every agent, not just its list node: terminal callbacks can
     * remove other entries as well as their own. Suspend queue dispatch
     * through nested cancellation calls so freeing a slot cannot start
     * work that this very operation is trying to cancel. */
    self->cancelling++;
    g_hash_table_iter_init(&iter, self->agents);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        g_ptr_array_add(agents, g_object_ref(value));
    for (i = 0; i < agents->len; i++)
    {
        AiAgent *a = AI_AGENT(g_ptr_array_index(agents, i));
        AiAgentState state = ai_agent_get_state(a);
        if (ai_agent_state_is_live(state) || state == AI_AGENT_STATE_QUEUED)
        {
            ai_agent_cancel(a);
            n++;
        }
    }
    self->cancelling--;
    /* Discard cancelled queue entries and their prompts; any genuinely
     * new work admitted by a callback may run after this snapshot ends. */
    brigade_pump_queue(self);
    return n;
}

guint
ai_brigade_sweep (AiBrigade *self)
{
    g_autoptr(GList) agents = NULL;
    GList *l;
    guint n = 0;

    g_return_val_if_fail(AI_IS_BRIGADE(self), 0);

    agents = g_hash_table_get_values(self->agents);
    for (l = agents; l != NULL; l = l->next)
    {
        AiAgent *a = AI_AGENT(l->data);
        AiAgentWorker *worker = brigade_worker_for(self, a);
        AiAgentState observed;

        if (worker == NULL || !ai_agent_worker_can_poll(worker)) continue;

        if (!ai_agent_state_is_live(ai_agent_get_state(a))) continue;
        if (!ai_agent_worker_poll_state(worker, a, &observed, NULL))
            continue;
        if (observed != ai_agent_get_state(a))
        {
            ai_agent_set_state(a, observed);
            n++;
        }
    }
    return n;
}

guint
ai_brigade_interrupt_live (AiBrigade *self)
{
    g_autoptr(GList) agents = NULL;
    GList *l;
    guint n = 0;

    g_return_val_if_fail(AI_IS_BRIGADE(self), 0);

    agents = g_hash_table_get_values(self->agents);
    for (l = agents; l != NULL; l = l->next)
    {
        AiAgent *a = AI_AGENT(l->data);
        if (ai_agent_state_is_live(ai_agent_get_state(a)))
        {
            ai_agent_set_state(a, AI_AGENT_STATE_INTERRUPTED);
            n++;
        }
    }
    return n;
}

/* ── Talking to an agent ─────────────────────────────────────────── */

/**
 * ai_brigade_is_settled:
 * @self: an #AiBrigade
 * @id: an agent id
 *
 * Whether an agent has stopped and has nothing waiting for it: no queued
 * run, no message, no steer whose outcome is unknown.
 *
 * Returns: %TRUE when its answer may be collected
 */
gboolean
ai_brigade_is_settled (AiBrigade *self, const gchar *id)
{
    AiAgent *agent;
    Track   *track;

    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);

    agent = ai_brigade_get(self, id);
    if (agent == NULL) return FALSE;

    track = track_of(self, agent);
    return ai_agent_state_is_settled(ai_agent_get_state(agent)) &&
           track->steering == 0 &&
           (track->mail == NULL ||
            ai_agent_get_state(agent) == AI_AGENT_STATE_INTERRUPTED);
}

/* Make a stopped agent runnable, or say why it is not. */
static gboolean
brigade_wake (AiBrigade *self, AiAgent *agent, GError **error)
{
    const gchar *reason = NULL;

    if (self->closing)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                            "the agents are being shut down");
        return FALSE;
    }

    if (ai_budget_would_exceed(ai_agent_get_budget(agent), &reason))
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "agent '%s' has reached its %s and can do no more",
                    ai_agent_get_id(agent), reason);
        return FALSE;
    }

    if (ai_budget_exceeded(self->budget, &reason))
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "the agents have together reached their %s", reason);
        return FALSE;
    }

    /* One on another machine has no tools here to decide about. */
    if (!ai_agent_is_dormant_internal(agent) ||
        ai_agent_get_machine(agent) != NULL)
        return TRUE;

    if (self->revive == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                    "agent '%s' was read back from disk and nothing here can "
                    "give it a provider and its tools", ai_agent_get_id(agent));
        return FALSE;
    }

    return self->revive(self, agent, self->revive_data, error);
}

static gboolean
brigade_follow_up (AiBrigade *self, AiAgent *agent, const gchar *text,
                   GError **error)
{
    Track              *track = track_of(self, agent);
    g_autoptr(GString)  prompt = g_string_new(NULL);

    if (!brigade_wake(self, agent, error)) return FALSE;

    if (ai_agent_get_state(agent) == AI_AGENT_STATE_INTERRUPTED &&
        ai_agent_get_run_count(agent) > 0)
        g_string_append(prompt, RESUME_NOTE);

    if (track->mail != NULL)
    {
        if (prompt->len > 0) g_string_append(prompt, "\n\n");
        g_string_append(prompt, track->mail->str);
        mail_drop(track);
    }

    if (text != NULL && text[0] != '\0')
    {
        if (prompt->len > 0) g_string_append(prompt, "\n\n");
        g_string_append(prompt, text);
    }
    else if (ai_agent_get_state(agent) == AI_AGENT_STATE_INTERRUPTED &&
             ai_agent_get_run_count(agent) > 0)
    {
        g_string_append(prompt, "\n\nGo on from where you were.");
    }

    /* News of its last finish is no longer news. */
    unreported_drop(self, ai_agent_get_id(agent));
    track->reported = TRUE;

    return ai_brigade_start(self, agent, prompt->str, error);
}

static gboolean
on_deliver_mail (gpointer user_data)
{
    AiBrigade        *self = user_data;
    g_autoptr(GList)  agents = NULL;
    GList            *iter;

    g_clear_pointer(&self->mail_source, g_source_unref);
    g_object_ref(self);

    agents = g_hash_table_get_values(self->agents);
    g_list_foreach(agents, hold_agent, NULL);

    for (iter = agents; iter != NULL; iter = iter->next)
    {
        g_autoptr(AiAgent) agent = iter->data;
        g_autoptr(GError)  error = NULL;
        Track             *track = track_of(self, agent);

        if (track == NULL || track->mail == NULL ||
            !ai_agent_state_is_terminal(ai_agent_get_state(agent)))
            continue;

        if (!brigade_follow_up(self, agent, NULL, &error))
        {
            g_autofree gchar   *what = g_strdup_printf(
                "A message was not delivered: %s", error->message);
            g_autoptr(AiEvent)  event = ai_event_new_status(what);

            /* It stays in the transcript, where whoever sent it looks. */
            mail_drop(track);
            ai_agent_publish_event(agent, event);
            g_signal_emit(self, signals[SIGNAL_AGENT_CHANGED], 0,
                          ai_agent_get_id(agent));
        }
    }

    g_object_unref(self);
    return G_SOURCE_REMOVE;
}

static void
brigade_schedule_mail (AiBrigade *self)
{
    if (self->mail_source != NULL || self->closing) return;

    self->mail_source = g_idle_source_new();
    g_source_set_callback(self->mail_source, on_deliver_mail, self, NULL);
    g_source_attach(self->mail_source, g_main_context_get_thread_default());
}

static void
on_steered (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(Call)      call = user_data;
    g_autoptr(AiBrigade) self = g_weak_ref_get(&call->brigade);
    g_autoptr(GError)    error = NULL;
    AiSteerResult        outcome;
    AiAgentState         state;
    Track               *track;

    outcome = ai_agent_worker_steer_finish(AI_AGENT_WORKER(source), result,
                                           &error);

    track = self != NULL ? track_of(self, call->agent) : NULL;
    if (track == NULL) return;

    if (track->steering > 0) track->steering--;

    state = ai_agent_get_state(call->agent);

    /*
     * Refused is provably undelivered, so the words are still to be said:
     * they start its next run.  Anything else may have been read, and
     * saying it twice is the one thing this must not do.
     */
    if (outcome == AI_STEER_REFUSED && state != AI_AGENT_STATE_CANCELLED &&
        state != AI_AGENT_STATE_OVER_BUDGET)
    {
        g_debug("brigade: '%s' did not take the message mid-run (%s); it will "
                "be told next", ai_agent_get_id(call->agent),
                error != NULL ? error->message : "no reason given");
        mail_add(track, call->text);
        if (ai_agent_state_is_terminal(state)) brigade_schedule_mail(self);
    }

    brigade_save(self, call->agent);
    g_signal_emit(self, signals[SIGNAL_AGENT_CHANGED], 0,
                  ai_agent_get_id(call->agent));
}

/**
 * ai_brigade_send:
 * @self: an #AiBrigade
 * @id: the agent
 * @text: what to tell it
 * @error: (out) (optional): return location for a #GError
 *
 * Tells an agent something more.
 *
 * One that is working is given the words where it is, when its worker and
 * its engine can take them mid-run, and otherwise when its run ends, as
 * the start of another.  One that has finished starts working again, on
 * the same history and, for a wrapped CLI, in the same session of its own.
 * That includes one whose answer has been collected (see
 * ai_brigade_list_collected()) and one that was interrupted.
 *
 * Nothing is sent twice and nothing accepted is lost: words an agent
 * provably did not take mid-run start its next one.  Cancelling an agent
 * drops what was waiting for it.
 *
 * What an agent spends adds up over all its runs, and one at a ceiling is
 * refused.
 *
 * Returns: what was done, or %AI_AGENT_SEND_FAILED with @error set
 */
AiAgentSendResult
ai_brigade_send (AiBrigade *self, const gchar *id, const gchar *text,
                 GError **error)
{
    AiAgent      *agent;
    AiAgentState  state;
    Track        *track;

    g_return_val_if_fail(AI_IS_BRIGADE(self), AI_AGENT_SEND_FAILED);

    agent = ai_brigade_get(self, id);
    if (agent == NULL && id != NULL) agent = find_collected(self, id);

    if (agent == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "no agent named '%s'", id != NULL ? id : "(null)");
        return AI_AGENT_SEND_FAILED;
    }

    if (text == NULL || text[0] == '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                            "there is nothing to send");
        return AI_AGENT_SEND_FAILED;
    }

    state = ai_agent_get_state(agent);
    track = track_of(self, agent);

    if (state == AI_AGENT_STATE_QUEUED)
    {
        const gchar *queued = g_hash_table_lookup(self->queued_prompts,
                                                  ai_agent_get_id(agent));

        g_hash_table_replace(self->queued_prompts, g_strdup(id),
                             g_strconcat(queued != NULL ? queued : "", "\n\n",
                                         text, NULL));
        brigade_save(self, agent);
        return AI_AGENT_SEND_QUEUED;
    }

    if (ai_agent_state_is_live(state))
    {
        AiAgentWorker *worker = brigade_worker_for(self, agent);

        /* Not past words already waiting: they would arrive out of order. */
        if (track->mail == NULL && state != AI_AGENT_STATE_STARTING &&
            worker != NULL && ai_agent_worker_can_steer(worker))
        {
            track->steering++;
            ai_agent_worker_steer_async(worker, agent, text, NULL, on_steered,
                                        call_new(self, agent, text));
            return AI_AGENT_SEND_STEERED;
        }

        mail_add(track, text);
        brigade_save(self, agent);
        return AI_AGENT_SEND_QUEUED;
    }

    if (!brigade_follow_up(self, agent, text, error))
        return AI_AGENT_SEND_FAILED;

    return ai_agent_get_state(agent) == AI_AGENT_STATE_QUEUED
        ? AI_AGENT_SEND_QUEUED : AI_AGENT_SEND_STARTED;
}

/**
 * ai_brigade_resume:
 * @self: an #AiBrigade
 * @id: an agent in %AI_AGENT_STATE_INTERRUPTED
 * @text: (nullable): something to add, or %NULL to have it just go on
 * @error: (out) (optional): return location for a #GError
 *
 * Starts an interrupted agent again, where it was: in its CLI's own
 * session when it has one, and from its saved history otherwise.  It is
 * told that it was interrupted.
 *
 * This is the only thing that does so.  Nobody saw how far such an agent
 * got, so whether to go on is for somebody to decide.
 *
 * Returns: %TRUE when it was started or queued
 */
gboolean
ai_brigade_resume (AiBrigade *self, const gchar *id, const gchar *text,
                   GError **error)
{
    AiAgent *agent;

    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);

    agent = ai_brigade_get(self, id);

    if (agent == NULL ||
        ai_agent_get_state(agent) != AI_AGENT_STATE_INTERRUPTED)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    agent == NULL ? "no agent named '%s'"
                                  : "agent '%s' was not interrupted",
                    id != NULL ? id : "(null)");
        return FALSE;
    }

    return brigade_follow_up(self, agent, text, error);
}

/**
 * ai_brigade_read_output:
 * @self: an #AiBrigade
 * @id: an agent id
 *
 * What an agent has written so far, or its answer once it has one, from
 * whichever worker runs it.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL for none
 */
gchar *
ai_brigade_read_output (AiBrigade *self, const gchar *id)
{
    AiAgent       *agent;
    AiAgentWorker *worker;

    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);

    agent = ai_brigade_get(self, id);
    if (agent == NULL) return NULL;
    if (ai_agent_get_result(agent) != NULL)
        return g_strdup(ai_agent_get_result(agent));

    worker = brigade_worker_for(self, agent);
    return worker != NULL ? ai_agent_worker_read_output(worker, agent, NULL)
                          : NULL;
}

/* ── Across a restart ────────────────────────────────────────────── */

static void
restore_thread (GTask *task, gpointer source, gpointer data,
                GCancellable *cancellable)
{
    GError    *error = NULL;
    GPtrArray *loaded = ai_agent_store_writer_load(data, &error);

    (void)source;
    (void)cancellable;

    /* Before the callback, for the reason flush_thread() gives. */
    g_task_set_task_data(task, NULL, NULL);

    if (loaded == NULL)
        g_task_return_error(task, error != NULL ? error : g_error_new_literal(
            AI_ERROR, AI_ERROR_TOOL_ERROR, "the agents could not be read"));
    else
        g_task_return_pointer(task, loaded,
                              (GDestroyNotify)g_ptr_array_unref);
}

/* The group its agents say they were in. */
static void
restore_group (AiBrigade *self, AiAgent *agent)
{
    AiAgentGroup *group;
    const gchar  *id = ai_agent_get_group(agent);

    if (id == NULL) return;

    group = ai_brigade_get_group(self, id);

    if (group == NULL)
    {
        GList            *history = ai_agent_get_history(agent);
        g_autofree gchar *prompt = history != NULL
            ? ai_message_get_text(history->data) : NULL;

        group = ai_agent_group_new_internal(id, prompt);
        g_ptr_array_add(self->groups, group);
    }

    ai_agent_group_add_internal(group, agent);
}

static gint
loaded_compare (gconstpointer a, gconstpointer b)
{
    const AiAgentLoaded *first = *(AiAgentLoaded * const *)a;
    const AiAgentLoaded *second = *(AiAgentLoaded * const *)b;

    return g_strcmp0(ai_agent_get_id(first->agent),
                     ai_agent_get_id(second->agent));
}

static void
on_restored (GObject *source, GAsyncResult *result, gpointer user_data)
{
    AiBrigade            *self = AI_BRIGADE(source);
    g_autoptr(GTask)      outer = user_data;
    g_autoptr(GPtrArray)  loaded = NULL;
    GError               *error = NULL;
    guint                 i;
    gint                  n = 0;

    loaded = g_task_propagate_pointer(G_TASK(result), &error);

    if (loaded == NULL)
    {
        g_task_return_error(outer, error);
        return;
    }

    /* A directory lists in no order; names are at least always the same. */
    g_ptr_array_sort(loaded, loaded_compare);

    for (i = 0; i < loaded->len; i++)
    {
        AiAgentLoaded *one = g_ptr_array_index(loaded, i);
        AiAgent       *agent = one->agent;
        const gchar   *id = ai_agent_get_id(agent);
        AiAgentState   state = ai_agent_get_state(agent);
        Track         *track;

        /* Started before the records were read; it is the one that is
         * running, and has taken the name. */
        if (ai_brigade_get(self, id) != NULL || find_collected(self, id) != NULL)
        {
            g_debug("brigade: not restoring '%s': an agent has that name", id);
            continue;
        }

        /* Nobody saw how this ended. */
        if (ai_agent_state_is_live(state) || state == AI_AGENT_STATE_QUEUED ||
            state == AI_AGENT_STATE_IDLE)
            ai_agent_set_state(agent, AI_AGENT_STATE_INTERRUPTED);

        ai_brigade_add(self, agent);
        track = track_of(self, agent);
        track->held = one->flags.held;
        track->reported = one->flags.reported;
        if (one->mail != NULL) mail_add(track, one->mail);
        if (ai_agent_get_sandbox_internal(agent) != NULL)
            track->phase = SANDBOX_READY;

        restore_group(self, agent);

        if (one->flags.collected)
        {
            brigade_detach(self, agent);
            g_queue_push_tail(self->collected, g_object_ref(agent));
        }
        else if (!track->reported)
        {
            g_queue_push_tail(self->unreported, g_strdup(id));
        }

        brigade_save(self, agent);
        n++;
    }

    while (g_queue_get_length(self->collected) > COLLECTED_MAX)
        brigade_forget(self, g_queue_peek_head(self->collected));

    g_task_return_int(outer, n);
}

/**
 * ai_brigade_restore_async:
 * @self: an #AiBrigade with a store
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the agents are back
 * @user_data: data for @callback
 *
 * Reads back the agents of an earlier process, off the loop.
 *
 * The store is claimed first, and when another process has it nothing is
 * read and nothing will be written.  An agent that was running or queued
 * comes back as %AI_AGENT_STATE_INTERRUPTED and stays so until
 * ai_brigade_resume() or ai_brigade_send() says otherwise; nothing is ever
 * run again by itself.  Finished ones come back with their answer and
 * history.  Each that nobody had been told about is reported by
 * ai_brigade_take_finished(), once.
 *
 * Call it before starting any agent.
 */
void
ai_brigade_restore_async (AiBrigade *self, GCancellable *cancellable,
                          GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) inner = NULL;
    GTask           *outer;

    g_return_if_fail(AI_IS_BRIGADE(self));

    outer = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(outer, ai_brigade_restore_async);

    if (self->writer == NULL)
    {
        g_task_return_int(outer, 0);
        g_object_unref(outer);
        return;
    }

    inner = g_task_new(self, NULL, on_restored, outer);
    g_task_set_task_data(inner, ai_agent_store_writer_ref(self->writer),
                         (GDestroyNotify)ai_agent_store_writer_unref);
    g_task_run_in_thread(inner, restore_thread);
}

/**
 * ai_brigade_restore_finish:
 * @self: an #AiBrigade
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: how many agents came back, or -1 on error, %G_IO_ERROR_BUSY
 *   when another running process has them
 */
gint
ai_brigade_restore_finish (AiBrigade *self, GAsyncResult *result,
                           GError **error)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), -1);
    g_return_val_if_fail(g_task_is_valid(result, self), -1);
    return (gint)g_task_propagate_int(G_TASK(result), error);
}

/**
 * ai_brigade_flush_store:
 * @self: an #AiBrigade
 *
 * Waits until everything saved so far is written.  It blocks, so it is for
 * a program on its way out, whose loop is over;
 * ai_brigade_shutdown_async() is the one to use while there is a loop.
 */
void
ai_brigade_flush_store (AiBrigade *self)
{
    g_return_if_fail(AI_IS_BRIGADE(self));
    if (self->writer != NULL) ai_agent_store_writer_flush(self->writer);
}

/**
 * ai_brigade_dup_store_error:
 * @self: an #AiBrigade
 *
 * Returns: (transfer full) (nullable): why agents are not being saved, or
 *   %NULL while they are
 */
gchar *
ai_brigade_dup_store_error (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return self->writer != NULL ? ai_agent_store_writer_dup_error(self->writer)
                                : NULL;
}

static void
flush_thread (GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    if (data != NULL) ai_agent_store_writer_flush(data);
    /* Let go before saying so: the store's claim goes with the last
     * reference, and a task outlives its callback. */
    g_task_set_task_data(task, NULL, NULL);
    g_task_return_boolean(task, TRUE);
}

static void
shutdown_finish_up (AiBrigade *self)
{
    g_autoptr(GTask) task = g_steal_pointer(&self->shutdown);

    source_clear(&self->shutdown_deadline);

    if (self->writer != NULL)
        g_task_set_task_data(task, ai_agent_store_writer_ref(self->writer),
                             (GDestroyNotify)ai_agent_store_writer_unref);
    g_task_run_in_thread(task, flush_thread);
}

/* Is anything of an agent's still going on? */
static void
shutdown_check (AiBrigade *self)
{
    GHashTableIter iter;
    gpointer       value;

    if (self->shutdown == NULL) return;

    g_hash_table_iter_init(&iter, self->tracks);
    while (g_hash_table_iter_next(&iter, NULL, &value))
    {
        Track *track = value;

        if (track->working > 0 || track->phase == SANDBOX_PREPARING ||
            track->phase == SANDBOX_ENDING)
            return;
    }

    shutdown_finish_up(self);
}

static gboolean
on_shutdown_deadline (gpointer user_data)
{
    AiBrigade *self = user_data;

    g_debug("brigade: not waiting any longer for its agents to stop");
    shutdown_finish_up(self);
    return G_SOURCE_REMOVE;
}

/**
 * ai_brigade_shutdown_async:
 * @self: an #AiBrigade
 * @timeout_ms: how long to wait for runs to unwind, or 0 for five seconds
 * @callback: (scope async): called when it is safe to exit
 * @user_data: data for @callback
 *
 * Stops every agent because the program is ending, and waits for their
 * processes, their sandboxes and their records.
 *
 * Running and queued agents become %AI_AGENT_STATE_INTERRUPTED rather than
 * cancelled: nobody decided against them, and the next process can offer
 * to go on.  Nothing can be started afterwards.
 */
void
ai_brigade_shutdown_async (AiBrigade *self, guint timeout_ms,
                           GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GList) agents = NULL;
    GList           *iter;

    g_return_if_fail(AI_IS_BRIGADE(self));
    g_return_if_fail(self->shutdown == NULL);

    self->closing = TRUE;
    source_clear(&self->mail_source);

    agents = g_hash_table_get_values(self->agents);
    g_list_foreach(agents, hold_agent, NULL);

    for (iter = agents; iter != NULL; iter = iter->next)
    {
        g_autoptr(AiAgent)  agent = iter->data;
        AiAgentState        state = ai_agent_get_state(agent);
        Track              *track = track_of(self, agent);

        if (!ai_agent_state_is_live(state) && state != AI_AGENT_STATE_QUEUED)
            continue;

        /* What it was waiting to be told goes with it. */
        if (track != NULL && state == AI_AGENT_STATE_QUEUED)
        {
            const gchar *prompt = g_hash_table_lookup(self->queued_prompts,
                                                      ai_agent_get_id(agent));

            if (prompt != NULL) mail_add(track, prompt);
        }
        else if (track != NULL && track->waiting &&
                 track->waiting_prompt != NULL)
        {
            mail_add(track, track->waiting_prompt);
        }

        ai_agent_set_state(agent, AI_AGENT_STATE_INTERRUPTED);
        g_cancellable_cancel(ai_agent_get_cancellable(agent));
    }

    g_queue_clear(self->queue);
    g_hash_table_remove_all(self->queued_prompts);

    self->shutdown = g_task_new(self, NULL, callback, user_data);
    g_task_set_source_tag(self->shutdown, ai_brigade_shutdown_async);

    self->shutdown_deadline = g_timeout_source_new(timeout_ms > 0 ? timeout_ms
                                                                  : 5000);
    g_source_set_callback(self->shutdown_deadline, on_shutdown_deadline, self,
                          NULL);
    g_source_attach(self->shutdown_deadline,
                    g_main_context_get_thread_default());

    shutdown_check(self);
}

/**
 * ai_brigade_shutdown_finish:
 * @self: an #AiBrigade
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE
 */
gboolean
ai_brigade_shutdown_finish (AiBrigade *self, GAsyncResult *result,
                            GError **error)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── Where agents run ────────────────────────────────────────────── */

/**
 * ai_brigade_set_isolation:
 * @self: an #AiBrigade
 * @isolation: (transfer none) (nullable): the sandbox agents may ask for
 *
 * Gives isolated agents somewhere to run.  Having one is also what offers
 * `isolate` to a model that spawns agents.
 */
void
ai_brigade_set_isolation (AiBrigade *self, AiAgentIsolation *isolation)
{
    g_return_if_fail(AI_IS_BRIGADE(self));
    g_return_if_fail(isolation == NULL || AI_IS_AGENT_ISOLATION(isolation));

    if (g_set_object(&self->isolation, isolation))
        g_signal_emit(self, signals[SIGNAL_FACILITIES_CHANGED], 0);
}

/**
 * ai_brigade_get_isolation:
 * @self: an #AiBrigade
 *
 * Returns: (transfer none) (nullable): the sandbox, or %NULL
 */
AiAgentIsolation *
ai_brigade_get_isolation (AiBrigade *self)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return self->isolation;
}

/**
 * ai_brigade_add_machine:
 * @self: an #AiBrigade
 * @name: what the person calls it: letters, digits, `.`, `_` and `-`
 * @worker: (transfer none): how agents run there, an #AiSshWorker say
 * @error: (out) (optional): return location for a #GError
 *
 * Makes another machine available to agents by name.
 *
 * Call this with what the person configured and nothing else.  A model may
 * choose among the names; it never supplies an address, because a host it
 * could name is a host it could send the prompt to.
 *
 * Returns: %FALSE when @name cannot be used
 */
gboolean
ai_brigade_add_machine (AiBrigade *self, const gchar *name,
                        AiAgentWorker *worker, GError **error)
{
    const gchar *p;

    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);
    g_return_val_if_fail(AI_IS_AGENT_WORKER(worker), FALSE);

    for (p = name; p != NULL && (g_ascii_isalnum(*p) ||
                                 (p != name && strchr("._-", *p) != NULL &&
                                  *p != '\0')); p++)
        ;

    if (name == NULL || p == name || *p != '\0' || strlen(name) > 64)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "'%s' cannot be the name of a machine",
                    name != NULL ? name : "");
        return FALSE;
    }

    g_hash_table_replace(self->machines, g_strdup(name), g_object_ref(worker));
    g_signal_emit(self, signals[SIGNAL_FACILITIES_CHANGED], 0);
    return TRUE;
}

/**
 * ai_brigade_list_machines:
 * @self: an #AiBrigade
 *
 * Returns: (transfer full) (array zero-terminated=1): the machines' names,
 *   sorted
 */
gchar **
ai_brigade_list_machines (AiBrigade *self)
{
    g_autoptr(GStrvBuilder) names = g_strv_builder_new();
    g_autoptr(GList)        keys = NULL;
    GList                  *iter;

    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);

    keys = g_list_sort(g_hash_table_get_keys(self->machines),
                       (GCompareFunc)g_strcmp0);
    for (iter = keys; iter != NULL; iter = iter->next)
        g_strv_builder_add(names, iter->data);

    return g_strv_builder_end(names);
}

/**
 * ai_brigade_get_machine:
 * @self: an #AiBrigade
 * @name: a machine's name
 *
 * Returns: (transfer none) (nullable): how agents run there, or %NULL when
 *   there is no such machine
 */
AiAgentWorker *
ai_brigade_get_machine (AiBrigade *self, const gchar *name)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    return name != NULL ? g_hash_table_lookup(self->machines, name) : NULL;
}

void
ai_brigade_set_revive_func_internal (AiBrigade *self, AiBrigadeReviveFunc func,
                                     gpointer data, GDestroyNotify data_free)
{
    if (self->revive_data_free != NULL)
        self->revive_data_free(self->revive_data);

    self->revive = func;
    self->revive_data = data;
    self->revive_data_free = data_free;
}

/* ── One prompt, several agents ──────────────────────────────────── */

/**
 * ai_brigade_get_group:
 * @self: an #AiBrigade
 * @id: (nullable): a group id
 *
 * Returns: (transfer none) (nullable): the group, or %NULL
 */
AiAgentGroup *
ai_brigade_get_group (AiBrigade *self, const gchar *id)
{
    guint i;

    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);
    if (id == NULL) return NULL;

    for (i = 0; i < self->groups->len; i++)
    {
        AiAgentGroup *group = g_ptr_array_index(self->groups, i);

        if (g_strcmp0(ai_agent_group_get_id(group), id) == 0) return group;
    }

    return NULL;
}

/**
 * ai_brigade_list_groups:
 * @self: an #AiBrigade
 *
 * Returns: (transfer container) (element-type AiAgentGroup): the groups,
 *   oldest first
 */
GList *
ai_brigade_list_groups (AiBrigade *self)
{
    GList *list = NULL;
    guint  i;

    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);

    for (i = self->groups->len; i > 0; i--)
        list = g_list_prepend(list, g_ptr_array_index(self->groups, i - 1));

    return list;
}

/**
 * ai_brigade_fan_out:
 * @self: an #AiBrigade
 * @agents: (element-type AiAgent): the agents, each on its own provider and
 *   model; ai_tool_executor_create_agent() makes them
 * @prompt: what every one of them is asked
 * @isolate: whether each gets a sandbox of its own
 * @error: (out) (optional): return location for a #GError
 *
 * Asks several agents the same thing.
 *
 * They are ordinary agents, under the same concurrency limit and shared
 * budget, and can be read, sent to and cancelled one by one.  As a group
 * they can be compared, with ai_agent_group_dup_summary(), and decided
 * between, with ai_brigade_keep_async().  Until then a sandbox outlives
 * its run, since the work in it is what there is to choose from.
 *
 * Returns: (transfer none) (nullable): the group, or %NULL with nothing
 *   started
 */
AiAgentGroup *
ai_brigade_fan_out (AiBrigade *self, GList *agents, const gchar *prompt,
                    gboolean isolate, GError **error)
{
    g_autoptr(AiAgentGroup)  group = NULL;
    g_autofree gchar        *id = NULL;
    GList                   *iter;
    guint                    i;

    g_return_val_if_fail(AI_IS_BRIGADE(self), NULL);

    if (agents == NULL || prompt == NULL || prompt[0] == '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                            "a fan-out needs a prompt and at least one agent");
        return NULL;
    }

    for (iter = agents; iter != NULL; iter = iter->next)
    {
        AiAgent *agent = iter->data;

        if (ai_brigade_get(self, ai_agent_get_id(agent)) != NULL ||
            brigade_worker_for(self, agent) == NULL ||
            (isolate && ai_agent_get_machine(agent) == NULL &&
             self->isolation == NULL &&
             ai_agent_get_isolation(agent) == NULL) || self->closing)
        {
            g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                        ai_brigade_get(self, ai_agent_get_id(agent)) != NULL
                            ? "an agent named '%s' is already registered"
                        : brigade_worker_for(self, agent) == NULL
                            ? "there is nothing to run agent '%s' with"
                        : self->closing
                            ? "the agents are being shut down; '%s' cannot start"
                            : "there is no sandbox for agent '%s' to run in",
                        ai_agent_get_id(agent));
            return NULL;
        }
    }

    for (i = self->groups->len + 1; id == NULL; i++)
    {
        g_autofree gchar *candidate = g_strdup_printf("group-%u", i);

        if (ai_brigade_get_group(self, candidate) == NULL)
            id = g_steal_pointer(&candidate);
    }

    group = ai_agent_group_new_internal(id, prompt);

    /* Decided ones make room; an undecided one holds somebody's work. */
    for (i = 0; self->groups->len >= GROUPS_MAX && i < self->groups->len;)
    {
        if (ai_agent_group_get_kept(g_ptr_array_index(self->groups, i)) != NULL)
            g_ptr_array_remove_index(self->groups, i);
        else
            i++;
    }
    g_ptr_array_add(self->groups, g_object_ref(group));

    /* All of them join before any of them starts, so the first to fail
     * cannot make a group of one look settled. */
    for (iter = agents; iter != NULL; iter = iter->next)
    {
        AiAgent *agent = iter->data;
        /* A sandbox is made here, and that one works elsewhere. */
        gboolean own = isolate && ai_agent_get_machine(agent) == NULL;

        ai_agent_set_group_internal(agent, id);
        if (own) ai_agent_set_isolated(agent, TRUE);
        ai_agent_group_add_internal(group, agent);
        ai_brigade_add(self, agent);
        track_of(self, agent)->held = own;
    }

    for (iter = agents; iter != NULL; iter = iter->next)
    {
        g_autoptr(GError) local = NULL;

        if (!ai_brigade_start(self, iter->data, prompt, &local))
            brigade_fail(iter->data, (GError *)g_steal_pointer(&local));
    }

    return ai_brigade_get_group(self, id);
}

/* Done with this one: stop it, and forget it when it has stopped. */
static void
brigade_discard (AiBrigade *self, AiAgent *agent)
{
    Track *track = track_of(self, agent);

    if (track == NULL) return;

    track->discard = TRUE;
    track->waiting = FALSE;
    mail_drop(track);

    if (!ai_agent_state_is_settled(ai_agent_get_state(agent)))
        ai_agent_cancel(agent);

    /* Looked up again: a handler may have removed it. */
    track = track_of(self, agent);
    if (track == NULL || track->working > 0) return;

    if (track->phase == SANDBOX_NONE)
        brigade_forget(self, agent);
    else
        sandbox_maybe_end(self, agent);
}

static void
group_discard_others (AiBrigade *self, AiAgentGroup *group, const gchar *kept)
{
    g_autoptr(GList) agents = ai_agent_group_list_agents(group);
    GList           *iter;

    g_list_foreach(agents, hold_agent, NULL);

    for (iter = agents; iter != NULL; iter = iter->next)
    {
        g_autoptr(AiAgent) agent = iter->data;

        if (g_strcmp0(ai_agent_get_id(agent), kept) != 0)
            brigade_discard(self, agent);
    }
}

typedef struct
{
    AiAgentGroup *group;
    AiAgent      *agent;
} Keep;

static void
keep_free (gpointer data)
{
    Keep *keep = data;

    g_object_unref(keep->group);
    g_object_unref(keep->agent);
    g_free(keep);
}

static void
keep_conclude (AiBrigade *self, Keep *keep)
{
    const gchar *id = ai_agent_get_id(keep->agent);
    Track       *track = track_of(self, keep->agent);

    ai_agent_group_set_kept_internal(keep->group, id);

    /* It goes on, if it is asked to, where its work now is. */
    ai_agent_set_isolated(keep->agent, FALSE);
    if (track != NULL) track->held = FALSE;

    group_discard_others(self, keep->group, id);
    brigade_save(self, keep->agent);
    g_signal_emit(self, signals[SIGNAL_AGENT_CHANGED], 0, id);
}

static void
on_kept (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask)  task = user_data;
    AiBrigade        *self = g_task_get_source_object(task);
    Keep             *keep = g_task_get_task_data(task);
    SandboxJob       *job = g_task_get_task_data(G_TASK(result));
    Track            *track = track_of(self, keep->agent);
    GError           *error = NULL;

    (void)source;

    if (track != NULL) track->keep_running = FALSE;

    if (job->measured)
        ai_agent_set_diffstat_internal(keep->agent, job->files, job->added,
                                       job->removed);

    if (!g_task_propagate_boolean(G_TASK(result), &error))
    {
        /* Nothing was decided and nothing is lost. */
        if (track != NULL) track->phase = SANDBOX_READY;
        g_task_return_error(task, error);
        shutdown_check(self);
        return;
    }

    if (track != NULL)
    {
        track->phase = SANDBOX_NONE;
        g_clear_object(&track->isolation);
        ai_agent_set_sandbox_internal(keep->agent, NULL, NULL);
    }

    keep_conclude(self, keep);
    g_task_return_boolean(task, TRUE);
    shutdown_check(self);
}

/* Decides @group_id, now or when the agent's work has been measured.
 * Takes @task. */
static void
keep_decide (AiBrigade *self, GTask *taken, const gchar *group_id,
             const gchar *agent_id)
{
    g_autoptr(GTask)  task = taken;
    AiAgentGroup     *group;
    AiAgent          *agent = NULL;
    AiAgentIsolation *isolation;
    Track            *track;
    Keep             *keep;

    if (g_task_return_error_if_cancelled(task)) return;

    group = ai_brigade_get_group(self, group_id);

    if (group == NULL || ai_agent_group_get_kept(group) != NULL)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                group == NULL ? "there is no group '%s'"
                                    : "group '%s' has been decided",
                                group_id != NULL ? group_id : "(null)");
        return;
    }

    if (agent_id == NULL)
    {
        group_discard_others(self, group, NULL);
        g_ptr_array_remove(self->groups, group);
        g_task_return_boolean(task, TRUE);
        return;
    }

    agent = ai_brigade_get(self, agent_id);
    if (agent == NULL) agent = find_collected(self, agent_id);

    if (agent == NULL || g_strcmp0(ai_agent_get_group(agent), group_id) != 0 ||
        !ai_agent_state_is_settled(ai_agent_get_state(agent)))
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                agent == NULL ||
                                g_strcmp0(ai_agent_get_group(agent),
                                          group_id) != 0
                                    ? "agent '%s' is not in that group"
                                    : "agent '%s' has not finished",
                                agent_id);
        return;
    }

    track = track_of(self, agent);

    if (track->keep_running || track->keep_waiting != NULL)
    {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_BUSY,
                                "agent '%s' is being kept already", agent_id);
        return;
    }

    /* It has only just stopped and its work is still being measured.  That
     * is over in a moment, and a person who was told that it is done should
     * not be told that it is not. */
    if (track->phase == SANDBOX_ENDING || track->working > 0)
    {
        track->keep_waiting = g_steal_pointer(&task);
        g_free(track->keep_group);
        track->keep_group = g_strdup(group_id);
        return;
    }

    keep = g_new0(Keep, 1);
    keep->group = g_object_ref(group);
    keep->agent = g_object_ref(agent);
    g_task_set_task_data(task, keep, keep_free);

    if (track->phase != SANDBOX_READY)
    {
        keep_conclude(self, keep);
        g_task_return_boolean(task, TRUE);
        return;
    }

    isolation = sandbox_isolation(self, agent, track);

    if (isolation == NULL)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                                "agent '%s' worked in %s and nothing here can "
                                "take its work out", agent_id,
                                ai_agent_get_sandbox_internal(agent));
        return;
    }

    track->phase = SANDBOX_ENDING;
    track->keep_running = TRUE;
    sandbox_run(isolation, agent, SANDBOX_KEEP, on_kept,
                g_steal_pointer(&task));
}

/* The agent's run is over, or its work has been measured: what waited for
 * that is looked at from the start, since the group may have been decided
 * meanwhile. */
static void
keep_go_on (AiBrigade *self, AiAgent *agent)
{
    Track            *track = track_of(self, agent);
    g_autoptr(GTask)  task = NULL;
    g_autofree gchar *group_id = NULL;

    if (track == NULL || track->keep_waiting == NULL || track->working > 0 ||
        track->phase == SANDBOX_ENDING)
        return;

    task = g_steal_pointer(&track->keep_waiting);
    group_id = g_steal_pointer(&track->keep_group);
    keep_decide(self, g_steal_pointer(&task), group_id, ai_agent_get_id(agent));
}

/**
 * ai_brigade_keep_async:
 * @self: an #AiBrigade
 * @group_id: a group from ai_brigade_fan_out()
 * @agent_id: (nullable): the one to keep, or %NULL for none of them
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is done
 * @user_data: data for @callback
 *
 * Decides a group.  The chosen agent's work is taken out of its sandbox
 * (ai_agent_isolation_keep()); then the others are stopped and forgotten,
 * sandboxes and all.  The order matters: when the work cannot be taken
 * out, nothing has been thrown away.
 *
 * An agent that has only just stopped is waited for: what it did is still
 * being measured.
 *
 * The chosen agent stays, and a later message to it works on the kept
 * work, not in a sandbox.  The group stays too, so the comparison can
 * still be shown, except with %NULL, which forgets it.
 */
void
ai_brigade_keep_async (AiBrigade *self, const gchar *group_id,
                       const gchar *agent_id, GCancellable *cancellable,
                       GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task;

    g_return_if_fail(AI_IS_BRIGADE(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, ai_brigade_keep_async);
    keep_decide(self, task, group_id, agent_id);
}

/**
 * ai_brigade_keep_finish:
 * @self: an #AiBrigade
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE when the group was decided; %FALSE with everything as it
 *   was
 */
gboolean
ai_brigade_keep_finish (AiBrigade *self, GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(AI_IS_BRIGADE(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}
