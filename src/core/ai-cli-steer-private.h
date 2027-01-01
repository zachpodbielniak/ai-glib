/*
 * ai-cli-steer-private.h - The open stdin of a steerable CLI stream
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A CLI that can be steered keeps its stdin open for the length of the
 * turn.  The prompt goes in first, then any words a caller steers in, and
 * the pipe closes when the engine says the turn is over.  The channel is
 * that open pipe plus the bookkeeping the tri-state needs: which steers
 * are still queued (refusable), which are on the wire (indeterminate if
 * the run dies) and which are waiting for the engine to acknowledge them.
 *
 * Threads.  A channel lives on the main context its stream run was
 * started on -- for libreclaw, a private context on a worker thread.
 * Everything except the client's registry is touched only there; a steer
 * from another thread finds the channel under the registry lock and hops
 * onto that context with g_main_context_invoke_full().
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include "core/ai-cli-client.h"
#include "core/ai-interaction-private.h"
#include "core/ai-interactive.h"
#include "core/ai-steerable.h"

G_BEGIN_DECLS

typedef struct _AiCliSteerChannel AiCliSteerChannel;

/*
 * Builds the bytes that put @text into the running turn, newline
 * included.  @ack_key, when set, is the key the engine will echo back to
 * confirm it took the words (ai_cli_steer_channel_resolve()); left NULL,
 * a completed write is the confirmation.  Runs on the channel's context.
 *
 * Returning NULL refuses the steer with @error, which should be in the
 * AI_STEER_ERROR domain (NOT_STEERABLE, typically).
 */
typedef gchar * (*AiCliSteerBuildFunc) (AiCliClient        *client,
                                        AiCliSteerChannel  *channel,
                                        const gchar        *text,
                                        gchar             **ack_key,
                                        GError            **error);

/* --- used by the shared stream reader (ai-cli-client.c) ------------- */

/*
 * Whether a stream run of @client keeps stdin open: the class can steer
 * and the instance asked for it with ai_cli_steer_set_open_input().  Both,
 * because an open stdin changes the CLI's contract (a stand-in that reads
 * to EOF would hang), so it is opt-in per client.
 */
gboolean
ai_cli_steer_wants_open_input(AiCliClient *client);

void
ai_cli_steer_set_open_input(AiCliClient *client, gboolean open_input);

/*
 * The CLI speaks a request/response protocol on stdin (ACP's JSON-RPC)
 * and needs the channel's open pipe whether or not it can be steered.
 * The pipe is then the parser's alone: ai_steerable_steer_async() still
 * refuses a client whose class answers can_steer FALSE before any of
 * this is reached, so no caller's words can interleave with protocol
 * lines.  The parser writes with ai_cli_steer_channel_write() and closes
 * the pipe with ai_cli_steer_channel_settle(), as a steerable protocol
 * parser does.
 */
void
ai_cli_steer_set_protocol_input(AiCliClient *client, gboolean protocol);

/*
 * Called once if the prompt itself cannot be written, so the run fails
 * as it did when it wrote stdin alone.  A failed *steer* never calls it:
 * that is the steer's refusal, not the run's.  Never called after
 * ai_cli_steer_channel_end(), so @user_data need only live until then.
 */
typedef void (*AiCliSteerInputFailed) (GError   *error,
                                       gpointer  user_data);

AiCliSteerChannel *
ai_cli_steer_channel_new(
    AiCliClient           *client,
    GOutputStream         *input,
    const gchar           *initial_data,
    AiCliSteerInputFailed  input_failed,
    gpointer               user_data
);

/*
 * For a run that would keep its process for the next turn.  While
 * @drained is set, a settled channel with nothing in flight and nothing
 * awaiting an answer calls it rather than closing stdin.  NULL goes back
 * to closing, from the next ai_cli_steer_channel_settle().  Never called
 * after ai_cli_steer_channel_end().
 */
typedef void (*AiCliSteerDrained) (gpointer user_data);

void
ai_cli_steer_channel_hold_input(
    AiCliSteerChannel *channel,
    AiCliSteerDrained  drained,
    gpointer           user_data
);

/* Whether the turn is settled, with stdin open and nothing pending on it. */
gboolean
ai_cli_steer_channel_is_drained(AiCliSteerChannel *channel);

/* Forgets stdin without closing it, so ending the channel leaves it open. */
void
ai_cli_steer_channel_detach_input(AiCliSteerChannel *channel);

/* The run is over.  Resolves everything still pending and closes stdin. */
void
ai_cli_steer_channel_end(AiCliSteerChannel *channel);

void
ai_cli_steer_channel_unref(AiCliSteerChannel *channel);

/* Brackets one parse call so a parser can find its run's channel. */
void
ai_cli_steer_set_current(AiCliSteerChannel *channel);

/* --- used by parsers (parse_stream_events) -------------------------- */

/*
 * The channel of the line being parsed, or NULL when the line is not
 * from a steerable stream (the synchronous path, a non-steering class).
 */
AiCliSteerChannel *
ai_cli_steer_current(void);

/*
 * The engine finished a turn.  Steers not yet sent are refused, and
 * stdin closes as soon as nothing is in flight or awaiting an answer.
 * New steers are refused from here on.
 */
void
ai_cli_steer_channel_settle(AiCliSteerChannel *channel);

/* The engine answered for the steer sent under @ack_key.  Takes @error. */
void
ai_cli_steer_channel_resolve(
    AiCliSteerChannel *channel,
    const gchar       *ack_key,
    AiSteerResult      result,
    GError            *error
);

/* A line of the parser's own (a protocol request), not a steer. */
void
ai_cli_steer_channel_write(
    AiCliSteerChannel *channel,
    const gchar       *line
);

/* Per-run state a subclass keeps on its channel. */
gpointer
ai_cli_steer_channel_get_data(AiCliSteerChannel *channel);

void
ai_cli_steer_channel_set_data(
    AiCliSteerChannel *channel,
    gpointer           data,
    GDestroyNotify     destroy
);

const gchar *
ai_cli_steer_channel_get_turn_id(AiCliSteerChannel *channel);

/* --- asking a person (AiInteractive) -------------------------------- */

/*
 * Whether a parser should ask at all: somebody listens to
 * #AiInteractive::interaction on the client.  When nobody does, it
 * answers by itself, as it did before there was anybody to ask.
 */
gboolean
ai_cli_steer_channel_can_ask(AiCliSteerChannel *channel);

/*
 * The line that answers the engine.  @interaction says how it ended:
 * ANSWERED, CANCELLED by the person, or WITHDRAWN because the turn is
 * over, for which this is the protocol's own "cancelled".  Anything that
 * is not an allowing choice must come out as a refusal.  NULL writes
 * nothing.  Runs on the channel's context.
 */
typedef gchar * (*AiCliAskReply) (AiCliSteerChannel *channel,
                                  AiInteraction     *interaction,
                                  gpointer           user_data);

/*
 * Puts @interaction (taken) to whoever listens, once the line being
 * parsed has been dealt with.  @key is the engine's id for the request.
 * If nobody takes it, it is denied.  @reply is called once at most.
 */
void
ai_cli_steer_channel_ask(
    AiCliSteerChannel *channel,
    AiInteraction     *interaction,
    const gchar       *key,
    AiCliAskReply      reply,
    gpointer           user_data,
    GDestroyNotify     destroy
);

/* The engine took the request back: it expects no answer. */
void
ai_cli_steer_channel_retract(
    AiCliSteerChannel *channel,
    const gchar       *key
);

/* The engine cancelled it, and still waits for the protocol's "cancelled". */
void
ai_cli_steer_channel_cancel_ask(
    AiCliSteerChannel *channel,
    const gchar       *key
);

/* Every open request gets the protocol's "cancelled". */
void
ai_cli_steer_channel_cancel_asks(AiCliSteerChannel *channel);

/* For the stream reader: emit for what a parse asked. */
void
ai_cli_steer_channel_offer(AiCliSteerChannel *channel);

/*
 * For the stream reader: told when the run begins and stops waiting for a
 * person, so its deadlines do not count that time.  Never called after
 * ai_cli_steer_channel_end().
 */
typedef void (*AiCliAskWaiting) (gboolean waiting,
                                 gpointer user_data);

void
ai_cli_steer_channel_watch_asks(
    AiCliSteerChannel *channel,
    AiCliAskWaiting    waiting,
    gpointer           user_data
);

/* --- used by AiSteerable implementations ---------------------------- */

gchar *
ai_cli_steer_dup_turn_id(AiCliClient *client);

/*
 * A steerable run is being prepared and has no channel yet (VENTURE #291):
 * a steer meanwhile is refused as NOT_STEERABLE, not NO_ACTIVE_TURN.
 * Balanced: every begin is ended once, on the run's own context.
 */
void
ai_cli_steer_starting_begin(AiCliClient *client);

void
ai_cli_steer_starting_end(AiCliClient *client);

/*
 * The whole steer, given how to say it.  @ack_timeout_ms bounds the wait
 * for an acknowledgement (INDETERMINATE when it runs out); 0 waits until
 * the run ends.
 */
void
ai_cli_steer_async(
    AiCliClient         *client,
    const gchar         *turn_id,
    const gchar         *text,
    AiCliSteerBuildFunc  build,
    guint                ack_timeout_ms,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

AiSteerResult
ai_cli_steer_finish(
    AiCliClient   *client,
    GAsyncResult  *result,
    GError       **error
);

G_END_DECLS
