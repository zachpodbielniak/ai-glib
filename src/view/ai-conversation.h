/*
 * ai-conversation.h - Drives a provider and folds what happens into blocks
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
#include <gio/gio.h>

#include "view/ai-transcript.h"
#include "convenience/ai-tool-executor.h"
#include "harness/ai-command.h"
#include "core/ai-approval-store.h"
#include "core/ai-config.h"
#include "core/ai-interactive.h"
#include "core/ai-permission-mode.h"
#include "agent/ai-brigade.h"
#include "core/ai-model-catalog.h"
#include "store/ai-text-generator.h"
#include "store/ai-usage-ledger.h"
#include "view/ai-context-meter.h"

G_BEGIN_DECLS

/**
 * AiCompactMethod:
 * @AI_COMPACT_NONE: the history cannot be compacted
 * @AI_COMPACT_NATIVE: the wrapped program compacts its own session
 * @AI_COMPACT_SUMMARY: the model is asked for a summary, which then stands
 *   for the older turns
 *
 * How ai_conversation_compact_async() goes about it.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_COMPACT_NONE = 0,
	AI_COMPACT_NATIVE,
	AI_COMPACT_SUMMARY
} AiCompactMethod;

/**
 * AiRewindMethod:
 * @AI_REWIND_NONE: nothing was rewound
 * @AI_REWIND_HISTORY: the provider keeps no session, so dropping the turns
 *   from the history is all there is to it
 * @AI_REWIND_NATIVE: the wrapped program's session is forked at that point,
 *   with everything it did before it
 * @AI_REWIND_FRESH: a new session is started and given the kept history,
 *   which has the words and not what the program did between them
 *
 * What ai_conversation_rewind_to_turn() did about the provider's session.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_REWIND_NONE = 0,
	AI_REWIND_HISTORY,
	AI_REWIND_NATIVE,
	AI_REWIND_FRESH
} AiRewindMethod;

/**
 * AiHistoryChange:
 * @AI_HISTORY_RESTORED: ai_conversation_set_messages() replaced it
 * @AI_HISTORY_COMPACTED: older turns were replaced with a summary
 * @AI_HISTORY_UNCOMPACTED: a compaction was undone
 * @AI_HISTORY_REWOUND: later turns were dropped
 * @AI_HISTORY_CLEARED: ai_conversation_clear() emptied it
 *
 * Why the history is no longer what it was with a turn added.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_HISTORY_RESTORED = 0,
	AI_HISTORY_COMPACTED,
	AI_HISTORY_UNCOMPACTED,
	AI_HISTORY_REWOUND,
	AI_HISTORY_CLEARED
} AiHistoryChange;

#define AI_TYPE_COMPACT_METHOD (ai_compact_method_get_type())
GType
ai_compact_method_get_type(void) G_GNUC_CONST;

#define AI_TYPE_REWIND_METHOD (ai_rewind_method_get_type())
GType
ai_rewind_method_get_type(void) G_GNUC_CONST;

#define AI_TYPE_HISTORY_CHANGE (ai_history_change_get_type())
GType
ai_history_change_get_type(void) G_GNUC_CONST;

#define AI_TYPE_CONVERSATION (ai_conversation_get_type())

G_DECLARE_FINAL_TYPE(AiConversation, ai_conversation, AI, CONVERSATION, GObject)

AiConversation *
ai_conversation_new(GObject *provider);

AiTranscript *
ai_conversation_get_transcript(AiConversation *self);

AiToolExecutor *
ai_conversation_get_executor(AiConversation *self);

GObject *
ai_conversation_get_provider(AiConversation *self);

gboolean
ai_conversation_set_provider(
    AiConversation  *self,
    GObject         *provider,
    GError         **error
);

gboolean
ai_conversation_get_import_native_context(AiConversation *self);

void
ai_conversation_set_import_native_context(
	AiConversation *self,
	gboolean        enabled
);

guint
ai_conversation_get_native_context_limit(AiConversation *self);

void
ai_conversation_set_native_context_limit(
	AiConversation *self,
	guint           limit
);

const gchar *
ai_conversation_get_carried_context(AiConversation *self);

void
ai_conversation_clear_carried_context(AiConversation *self);

GList *
ai_conversation_get_messages(AiConversation *self);

const gchar *
ai_conversation_get_system_prompt(AiConversation *self);

void
ai_conversation_set_system_prompt(
    AiConversation *self,
    const gchar    *prompt
);

gint
ai_conversation_get_max_tokens(AiConversation *self);

void
ai_conversation_set_max_tokens(
    AiConversation *self,
    gint            max_tokens
);

gboolean
ai_conversation_get_stream(AiConversation *self);

void
ai_conversation_set_stream(
    AiConversation *self,
    gboolean        stream
);

gboolean
ai_conversation_get_local_tools(AiConversation *self);

void
ai_conversation_set_local_tools(
    AiConversation *self,
    gboolean        local_tools
);

gboolean
ai_conversation_get_busy(AiConversation *self);

const gchar *
ai_conversation_get_activity(AiConversation *self);

gint64
ai_conversation_get_activity_elapsed(AiConversation *self);

void
ai_conversation_send_async(
    AiConversation      *self,
    const gchar         *text,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

gboolean
ai_conversation_send_finish(
    AiConversation  *self,
    GAsyncResult    *result,
    GError         **error
);

void
ai_conversation_cancel(AiConversation *self);

void
ai_conversation_clear(AiConversation *self);

void
ai_conversation_send_full_async(
    AiConversation      *self,
    const gchar         *display_text,
    const gchar         *text,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

void
ai_conversation_send_images_async(
	AiConversation *self,
	const gchar *display_text,
	const gchar *text,
	GList *images,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);

void
ai_conversation_send_input_images_async(
	AiConversation *self,
	const gchar *line,
	GList *images,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
);

gboolean
ai_conversation_send_images_finish(
	AiConversation *self,
	GAsyncResult *result,
	GError **error
);

gboolean
ai_conversation_send_input_images_finish(
	AiConversation *self,
	GAsyncResult *result,
	AiCommandResult **out_command,
	GError **error
);

gboolean
ai_conversation_send_full_finish(
    AiConversation  *self,
    GAsyncResult    *result,
    GError         **error
);

void
ai_conversation_set_command_set(
    AiConversation *self,
    AiCommandSet   *commands
);

AiCommandSet *
ai_conversation_get_command_set(AiConversation *self);

void
ai_conversation_set_working_directory(
    AiConversation *self,
    const gchar    *path
);

const gchar *
ai_conversation_get_working_directory(AiConversation *self);

gboolean
ai_conversation_set_tool_endpoint(
    AiConversation        *self,
    const AiAgentEndpoint *endpoint,
    GError               **error
);

const AiAgentEndpoint *
ai_conversation_get_tool_endpoint(AiConversation *self);

void
ai_conversation_set_passthrough_commands(
    AiConversation *self,
    gboolean        passthrough
);

gboolean
ai_conversation_get_passthrough_commands(AiConversation *self);

AiCommandResult *
ai_conversation_resolve_input(
    AiConversation  *self,
    const gchar     *line,
    GCancellable    *cancellable,
    GError         **error
);

void
ai_conversation_send_input_async(
    AiConversation      *self,
    const gchar         *line,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

void
ai_conversation_set_brigade(
    AiConversation *self,
    AiBrigade      *brigade
);

AiBrigade *
ai_conversation_get_brigade(AiConversation *self);

/**
 * ai_conversation_enable_background_agents:
 * @self: an #AiConversation
 * @max_concurrent: how many may run at once, or 0 for no limit
 *
 * The one-line way to turn background agents on.
 *
 * Builds a brigade with an #AiLocalWorker and installs it, which is what
 * `ai-tui` does. An application wanting a store, a price table or a
 * worker of its own assembles the brigade itself and calls
 * ai_conversation_set_brigade().
 *
 * Returns: (transfer none): the brigade now in use.
 */
AiBrigade *
ai_conversation_enable_background_agents(
    AiConversation *self,
    guint           max_concurrent
);

gboolean
ai_conversation_send_input_finish(
    AiConversation   *self,
    GAsyncResult     *result,
    AiCommandResult **out_command,
    GError          **error
);

AiConversation *
ai_conversation_fork(
    AiConversation  *self,
    GObject         *provider,
    GError         **error
);

AiPermissionMode
ai_conversation_get_access_mode(AiConversation *self);

AiPermissionMode
ai_conversation_set_access_mode(
	AiConversation    *self,
	AiPermissionMode   mode,
	gchar            **reason
);

gboolean
ai_conversation_supports_access_mode(
	AiConversation    *self,
	AiPermissionMode   mode,
	gchar            **reason
);

AiApprovalStore *
ai_conversation_get_approval_store(AiConversation *self);

void
ai_conversation_set_approval_store(
	AiConversation  *self,
	AiApprovalStore *store,
	const gchar     *project
);

GList *
ai_conversation_list_interactions(AiConversation *self);

gboolean
ai_conversation_get_plan_mode(AiConversation *self);

gboolean
ai_conversation_set_plan_mode(
	AiConversation *self,
	gboolean        enabled,
	GError        **error
);

/* ---- The context window ---- */

AiContextMeter *
ai_conversation_get_context_meter(AiConversation *self);

AiModelCatalog *
ai_conversation_get_model_catalog(AiConversation *self);

void
ai_conversation_set_model_catalog(
	AiConversation *self,
	AiModelCatalog *catalog
);

AiCompactMethod
ai_conversation_get_compact_method(
	AiConversation  *self,
	gchar          **reason
);

void
ai_conversation_compact_async(
	AiConversation      *self,
	const gchar         *instructions,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_conversation_compact_finish(
	AiConversation  *self,
	GAsyncResult    *result,
	gchar          **message,
	GError         **error
);

gboolean
ai_conversation_can_undo_compaction(AiConversation *self);

gboolean
ai_conversation_undo_compaction(
	AiConversation  *self,
	GError         **error
);

/* ---- The history ---- */

gboolean
ai_conversation_set_messages(
	AiConversation  *self,
	GList           *messages,
	GError         **error
);

guint
ai_conversation_get_n_turns(AiConversation *self);

gboolean
ai_conversation_get_turn(
	AiConversation  *self,
	guint            turn,
	AiViewBlock    **out_block,
	AiMessage      **out_message
);

gint
ai_conversation_find_turn(
	AiConversation *self,
	AiViewBlock    *block
);

gboolean
ai_conversation_rewind_to_turn(
	AiConversation  *self,
	guint            turn,
	AiRewindMethod  *out_method,
	gchar          **message,
	GError         **error
);

/* ---- Any content blocks ---- */

void
ai_conversation_send_blocks_async(
	AiConversation      *self,
	const gchar         *display_text,
	const gchar         *text,
	GList               *blocks,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_conversation_send_blocks_finish(
	AiConversation  *self,
	GAsyncResult    *result,
	GError         **error
);

void
ai_conversation_send_input_blocks_async(
	AiConversation      *self,
	const gchar         *line,
	GList               *blocks,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_conversation_send_input_blocks_finish(
	AiConversation   *self,
	GAsyncResult     *result,
	AiCommandResult **out_command,
	GError          **error
);

/* ---- After every turn ---- */

void
ai_conversation_set_usage_ledger(
	AiConversation *self,
	AiUsageLedger  *ledger,
	const gchar    *thread,
	const gchar    *project
);

AiUsageLedger *
ai_conversation_get_usage_ledger(AiConversation *self);

void
ai_conversation_set_text_generator(
	AiConversation  *self,
	AiTextGenerator *generator
);

AiTextGenerator *
ai_conversation_get_text_generator(AiConversation *self);

const gchar *
ai_conversation_get_suggested_prompt(AiConversation *self);

void
ai_conversation_apply_config(
	AiConversation *self,
	AiConfig       *config
);

G_END_DECLS
