/*
 * ai-tool-executor-private.h - AiToolExecutor internals shared within ai-glib
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include <glib.h>
#include "convenience/ai-tool-executor.h"

G_BEGIN_DECLS

/*
 * How many provider calls this executor's asynchronous runs have made
 * whose reply has not come back yet -- including calls a cancelled run
 * abandoned (run_context_cancelled_idle()), whose replies still arrive,
 * on the context the run was started on, and are dropped there.
 *
 * Whoever owns that context must keep iterating it until this is 0
 * before letting the context go: a reply that completes onto a context
 * nobody holds any more attaches its GTask completion to it, and the
 * context, the source and the task then hold each other for ever
 * (VENTURE #837).  Any thread.
 */
guint ai_tool_executor_get_pending_replies(AiToolExecutor *self);

/*
 * Told of every reply a run gets, streamed or not, before its tools run.
 * FALSE refuses the turn that would follow: a reply asking for tools ends
 * the run as cancelled, with none of them run or offered for approval. A
 * final answer is delivered whatever this says.
 */
typedef gboolean (*AiToolExecutorTurnFunc)(AiToolExecutor *self,
                                           AiResponse     *response,
                                           gpointer        user_data);

/*
 * What answers `history_search` and `history_read`: the conversation the
 * executor belongs to.  Offered while this is set and
 * %AI_TOOL_FEATURE_HISTORY is on.  @tool_use is either of them; an error
 * goes back to the model.
 */
typedef gchar *(*AiToolExecutorHistoryFunc)(AiToolUse  *tool_use,
                                            gpointer    user_data,
                                            GError    **error);

void ai_tool_executor_set_history_func(AiToolExecutor            *self,
                                       AiToolExecutorHistoryFunc  func,
                                       gpointer                   user_data);

void ai_tool_executor_set_turn_func(AiToolExecutor         *self,
                                    AiToolExecutorTurnFunc  func,
                                    gpointer                user_data);

/*
 * Inside a handler of ::approval-requested: the executor the call about
 * @name would run in, whose tools and working directory are the ones
 * asked about.  An agent's own, which may be in another project, or the
 * parent's for a tool the agent has from there.  Transfer full.
 */
AiToolExecutor *
ai_tool_executor_dup_asking_internal (
    AiToolExecutor *self,
    const gchar    *name
);

G_END_DECLS
