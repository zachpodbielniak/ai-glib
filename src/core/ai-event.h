/*
 * ai-event.h - One normalized thing that happened during a turn
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

#include "core/ai-plan.h"
#include "model/ai-usage.h"
#include "model/ai-tool-use.h"
#include "model/ai-tool-result.h"

G_BEGIN_DECLS

/**
 * AI_EVENT_TOOL_OUTPUT_MAX:
 *
 * The most bytes one %AI_EVENT_TOOL_OUTPUT_DELTA carries.  A longer piece
 * keeps its end, which is what a live view shows.
 *
 * Since: 0.32.0
 */
#define AI_EVENT_TOOL_OUTPUT_MAX (65536)

/**
 * AiEventKind:
 * @AI_EVENT_STREAM_START: the provider began producing output
 * @AI_EVENT_TEXT_DELTA: a chunk of assistant prose
 * @AI_EVENT_THINKING_DELTA: a chunk of reasoning, which is not the answer
 * @AI_EVENT_TOOL_STARTED: the model asked for a tool
 * @AI_EVENT_TOOL_INPUT_DELTA: a fragment of a tool's arguments, streamed
 *   before the whole call is known
 * @AI_EVENT_TOOL_FINISHED: that tool produced a result, or failed
 * @AI_EVENT_USAGE: token counts, and cost when the provider reports it
 * @AI_EVENT_STATUS: something worth telling a human, in no fixed vocabulary
 * @AI_EVENT_ERROR: the turn failed
 * @AI_EVENT_STREAM_END: no further events for this turn
 * @AI_EVENT_TURN_CONTINUED: the CLI ended a turn and then started another
 *   one by itself in the same run -- background work it had launched
 *   finished, or a steer arrived after the turn's result -- so what
 *   follows belongs to that later turn.  The text says why.  Since: 0.16.1
 * @AI_EVENT_BACKGROUND_ABANDONED: the CLI ended a turn with background work
 *   still open, and the run stopped waiting for it at
 *   #AiCliClient:background-wait-ms.  The text names the work; its result
 *   was never delivered.  Since: 0.16.1
 * @AI_EVENT_DRAFT_REFUSED: the prose this turn has streamed so far is not
 *   part of the reply: a blocking Stop hook refused it and
 *   #AiClaudeCodeClient:drop-refused-drafts is on.  A consumer that shows
 *   or collects text deltas forgets the turn's text here.  The text is
 *   what the hook said.  Never sent when refused drafts are kept.
 *   Since: 0.25.8
 * @AI_EVENT_TOOL_OUTPUT_DELTA: a running tool wrote something.  The tool
 *   use id says which, the text is the piece, always whole characters, and
 *   ai_event_get_stream() says where it wrote it.  For showing while it
 *   runs: the result in %AI_EVENT_TOOL_FINISHED is what counts, and it
 *   replaces this.  Since: 0.32.0
 * @AI_EVENT_PLAN_PROPOSED: the agent wrote or updated a plan,
 *   ai_event_get_plan().  One with the id of an earlier one replaces it.
 *   Since: 0.32.0
 *
 * What an #AiEvent describes.
 *
 * The set is deliberately small and provider-neutral.  Each provider speaks
 * a different wire format --- Anthropic SSE, Claude Code's NDJSON, opencode's
 * `{type,part}` envelope --- and a consumer that had to learn all of them
 * would gain a new bug every time one changed.  A translator per provider is
 * written once; everything downstream reads only this.
 *
 * The values after %AI_EVENT_STREAM_END are appended rather than placed beside the stream
 * boundaries so that every earlier value keeps its number.
 */
typedef enum
{
    AI_EVENT_STREAM_START,
    AI_EVENT_TEXT_DELTA,
    AI_EVENT_THINKING_DELTA,
    AI_EVENT_TOOL_STARTED,
    AI_EVENT_TOOL_INPUT_DELTA,
    AI_EVENT_TOOL_FINISHED,
    AI_EVENT_USAGE,
    AI_EVENT_STATUS,
    AI_EVENT_ERROR,
    AI_EVENT_STREAM_END,
    AI_EVENT_TURN_CONTINUED,
    AI_EVENT_BACKGROUND_ABANDONED,
    AI_EVENT_DRAFT_REFUSED,
    AI_EVENT_TOOL_OUTPUT_DELTA,
    AI_EVENT_PLAN_PROPOSED
} AiEventKind;

#define AI_TYPE_EVENT (ai_event_get_type())

/**
 * AiEvent:
 *
 * A refcounted boxed type describing one thing that happened during a turn.
 *
 * An event is immutable once constructed.  That is what lets it be handed to
 * several subscribers, queued, and logged without any of them having to copy
 * it defensively.
 */
typedef struct _AiEvent AiEvent;

GType
ai_event_get_type(void) G_GNUC_CONST;

AiEvent *
ai_event_new(AiEventKind kind);

AiEvent *
ai_event_new_text_delta(const gchar *text);

AiEvent *
ai_event_new_thinking_delta(const gchar *text);

AiEvent *
ai_event_new_tool_started(AiToolUse *tool_use);

AiEvent *
ai_event_new_tool_input_delta(
    const gchar *tool_use_id,
    const gchar *fragment
);

AiEvent *
ai_event_new_tool_finished(
    AiToolUse    *tool_use,
    AiToolResult *tool_result
);

AiEvent *
ai_event_new_usage(
    AiUsage *usage,
    gint64   cost_micros
);

AiEvent *
ai_event_new_status(const gchar *text);

AiEvent *
ai_event_new_error(const GError *error);

AiEvent *
ai_event_new_turn_continued(const gchar *reason);

AiEvent *
ai_event_new_background_abandoned(const gchar *text);

AiEvent *
ai_event_new_draft_refused(const gchar *feedback);

AiEvent *
ai_event_new_tool_output_delta(
    const gchar *tool_use_id,
    const gchar *chunk,
    const gchar *stream
);

AiEvent *
ai_event_new_plan_proposed(AiPlan *plan);

AiEvent *
ai_event_ref(AiEvent *self);

void
ai_event_unref(AiEvent *self);

AiEventKind
ai_event_get_kind(const AiEvent *self);

const gchar *
ai_event_get_text(const AiEvent *self);

AiToolUse *
ai_event_get_tool_use(const AiEvent *self);

AiToolResult *
ai_event_get_tool_result(const AiEvent *self);

const gchar *
ai_event_get_tool_use_id(const AiEvent *self);

AiUsage *
ai_event_get_usage(const AiEvent *self);

gint64
ai_event_get_cost_micros(const AiEvent *self);

const gchar *
ai_event_get_stream(const AiEvent *self);

AiPlan *
ai_event_get_plan(const AiEvent *self);

const GError *
ai_event_get_error(const AiEvent *self);

const gchar *
ai_event_get_source(const AiEvent *self);

void
ai_event_set_source(
    AiEvent     *self,
    const gchar *source
);

gint64
ai_event_get_timestamp(const AiEvent *self);

const gchar *
ai_event_kind_to_string(AiEventKind kind);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiEvent, ai_event_unref)

G_END_DECLS
