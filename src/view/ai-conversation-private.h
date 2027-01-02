/*
 * ai-conversation-private.h - What the conversation's two files share
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * ai-conversation.c sends and folds; ai-conversation-history.c is what
 * happens to the history between turns: the context meter, compaction,
 * rewinding, restoring, and what is done with a turn that is over.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include "harness/ai-work-session.h"
#include "view/ai-conversation.h"
#include "view/ai-interaction-desk.h"
#include "view/ai-view-blocks.h"

G_BEGIN_DECLS

struct _AiConversation
{
    GObject         parent_instance;

    GObject        *provider;
    AiTranscript   *transcript;
    AiToolExecutor *executor;
    GList          *messages;         /* AiMessage, owned */

    gchar          *system_prompt;
    AiWorkSession  *work_session;
    GList          *request_messages; /* transient linked context; never history */

    /*
     * The digest of a CLI provider's own transcript, harvested when the
     * conversation moved off that provider.  Prepended to the system
     * prompt on every later turn rather than folded into @messages: it
     * is a text projection, not portable content blocks, and a turn that
     * mixed the two would send the same exchange in two shapes.
     *
     * Kept rather than consumed once, because it stays true --- the new
     * provider needs it on turn nine as much as on turn one, and a CLI
     * target sends only the newest message once it has a session id.
     */
    gchar          *carried_context;
    gboolean        import_native_context;
    guint           native_context_limit;

    gint            max_tokens;
    gboolean        stream;
    gboolean        local_tools;
	gboolean        plan_mode;
	const gchar    *plan_property;
	gchar          *plan_previous;
	gboolean        plan_previous_skip;
	AiPermissionMode plan_previous_mode;

	/* What the host chose; plan_mode lies over it. */
	AiPermissionMode access_mode;
	AiPermissionMode plan_accepted;   /* the mode a plan was accepted into */
	AiInteractionDesk *desk;
	gulong          interaction_id;
	AiAgentWorker  *worker;           /* owned while it is listened to */
	gulong          worker_interaction_id;
	GHashTable     *plan_blocks;      /* plan id -> AiViewBlock */
    gboolean        busy;
	guint           turn_history_length;

    GCancellable   *cancellable;      /* live only during a turn */
    GTask          *task;             /* borrowed; the in-flight send */

    /*
     * The blocks currently being appended to. Cleared when something else
     * interrupts them, which is exactly how a tool group ends a paragraph
     * and starts a new one after it.
     */
    AiViewBlock    *open_text;
    AiViewBlock    *open_thinking;
    AiViewBlock    *open_tools;

    /*
     * The todo block, if the model has written one. Kept so an update
     * mutates it in place rather than appending a ninth copy of a
     * nine-line list.
     */
    AiViewBlock    *todo_block;

    /*
     * The background-agent panel, on the same terms as the todo block:
     * one block that keeps being rewritten, because an agent changes
     * state several times and a transcript is not a log file.
     */
    AiViewBlock    *agent_block;
    AiBrigade      *brigade;

    /* The input pipeline. NULL command_set means slash commands are not
     * resolved here at all, which is what an embedder that only wants a
     * transcript gets. */
    AiCommandSet   *command_set;
    gchar          *working_directory;
    AiAgentEndpoint *tool_endpoint;   /* owned, may be NULL */
    gboolean        passthrough_set;      /* has the caller decided? */
    gboolean        passthrough;

    /*
     * What the turn is doing right now, in words --- "Thinking",
     * "Running bash". NULL when idle. This is model state, not
     * decoration: a frontend spins its own glyph, but neither ncurses nor
     * Emacs should have to work out what the events mean.
     */
    gchar          *activity;
    gint64          activity_started_us;

    gulong          event_id;
    gulong          todos_id;
    gulong          executor_event_id;
    gulong          agent_state_id;
    gulong          agent_finished_id;

	/* ---- ai-conversation-history.c ---- */

	AiContextMeter *meter;
	AiModelCatalog *catalog;
	AiUsageLedger  *ledger;
	gchar          *ledger_thread;
	gchar          *ledger_project;
	AiTextGenerator *generator;
	gchar          *suggested_prompt;
	gboolean        suggest_prompts;
	GCancellable   *suggest_cancel;   /* live while one is being written */

	gdouble         compact_at;       /* share of the window; 0: never */
	gboolean        compact_idle;
	guint           compact_idle_floor;
	guint           compact_keep_turns;
	guint           cache_lifetime;   /* seconds; 0: what is known */
	gchar          *pinned_facts;
	gboolean        history_tools;
	GSource        *idle_source;

	struct _AiCompaction *compaction; /* live only while compacting */
	GTask          *compact_task;     /* of ai_conversation_compact_async() */

	/* What the last compaction replaced, until the next turn. */
	gboolean        undo_ready;
	AiCompactMethod undo_method;
	GList          *undo_messages;    /* AiMessage, owned */
	guint           undo_archive;     /* the archive's length before it */
	gchar          *undo_session;
	gint64          undo_tokens;
	AiContextSource undo_source;

	/* Messages no longer sent, for history_search; oldest first. */
	GPtrArray      *archive;
	guint           next_number;

	AiUsage        *turn_usage;       /* the turn's so far */
	gint64          turn_cost;        /* -1 once one was not priced */
	gboolean        context_said;     /* the meter was told in this turn */
	guint           turn_tools;       /* calls the provider announced */
	gint64          request_us;       /* monotonic; the last request began */
	gboolean        fork_pending;     /* a rewind forked the session */
};

/* Called by ai-conversation.c; each says when. */

void
ai_conversation_history_init(AiConversation *self);

/* A turn begins: @block shows it and @message is what is sent. */
void
ai_conversation_history_turn_begins(
	AiConversation *self,
	AiViewBlock    *block,
	AiMessage      *message
);

/* Before the turn's request: compacts first if it is time to.  @go is
 * called when the request can be made, at once when there is nothing to do. */
typedef void (*AiConversationGo) (AiConversation *self);

void
ai_conversation_history_before_request(
	AiConversation   *self,
	AiConversationGo  go
);

/* One request or, with a wrapped CLI, one turn was accounted for. */
void
ai_conversation_history_note_usage(
	AiConversation *self,
	AiUsage        *usage,
	gint64          cost_micros
);

/* The turn is over, and the conversation idle again. */
void
ai_conversation_history_turn_ended(
	AiConversation *self,
	const GError   *error
);

/* Another provider: @old is on its way out and not yet let go. */
void
ai_conversation_history_provider_changed(AiConversation *self);

/* ai_conversation_clear() did its part. */
void
ai_conversation_history_cleared(AiConversation *self);

/* Messages from a session the conversation leaves. */
void
ai_conversation_history_archive(
	AiConversation *self,
	GList          *messages
);

/* (transfer full): the carried digest, cut to what the model has room for. */
gchar *
ai_conversation_history_dup_digest(AiConversation *self);

gboolean
ai_conversation_history_get_property(
	AiConversation *self,
	const gchar    *name,
	GValue         *value
);

gboolean
ai_conversation_history_set_property(
	AiConversation *self,
	const gchar    *name,
	const GValue   *value
);

/* Installs the properties and signals of ai-conversation-history.c. */
void
ai_conversation_history_class_init(GObjectClass *object_class);

/* In ai-conversation.c. */

gchar *
ai_conversation_dup_effective_prompt_internal(AiConversation *self);

void
ai_conversation_set_activity_internal(
	AiConversation *self,
	const gchar    *activity
);

void
ai_conversation_set_busy_internal(
	AiConversation *self,
	gboolean        busy
);

void
ai_conversation_say_internal(
	AiConversation    *self,
	AiViewStatusKind   kind,
	const gchar       *text
);

void
ai_conversation_history_finalize(AiConversation *self);

G_END_DECLS
