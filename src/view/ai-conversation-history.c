/*
 * ai-conversation-history.c - The history between turns
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-error.h"
#include "view/ai-conversation-private.h"

#define DEFINE_ENUM(function, TypeName, values)                              \
GType                                                                        \
function(void)                                                               \
{                                                                            \
	static gsize type_id = 0;                                                \
	if (g_once_init_enter(&type_id))                                         \
		g_once_init_leave(&type_id, g_enum_register_static(TypeName, values)); \
	return type_id;                                                          \
}

static const GEnumValue compact_values[] = {
	{ AI_COMPACT_NONE, "AI_COMPACT_NONE", "none" },
	{ AI_COMPACT_NATIVE, "AI_COMPACT_NATIVE", "native" },
	{ AI_COMPACT_SUMMARY, "AI_COMPACT_SUMMARY", "summary" },
	{ 0, NULL, NULL }
};

static const GEnumValue rewind_values[] = {
	{ AI_REWIND_NONE, "AI_REWIND_NONE", "none" },
	{ AI_REWIND_HISTORY, "AI_REWIND_HISTORY", "history" },
	{ AI_REWIND_NATIVE, "AI_REWIND_NATIVE", "native" },
	{ AI_REWIND_FRESH, "AI_REWIND_FRESH", "fresh" },
	{ 0, NULL, NULL }
};

static const GEnumValue change_values[] = {
	{ AI_HISTORY_RESTORED, "AI_HISTORY_RESTORED", "restored" },
	{ AI_HISTORY_COMPACTED, "AI_HISTORY_COMPACTED", "compacted" },
	{ AI_HISTORY_UNCOMPACTED, "AI_HISTORY_UNCOMPACTED", "uncompacted" },
	{ AI_HISTORY_REWOUND, "AI_HISTORY_REWOUND", "rewound" },
	{ AI_HISTORY_CLEARED, "AI_HISTORY_CLEARED", "cleared" },
	{ 0, NULL, NULL }
};

DEFINE_ENUM(ai_compact_method_get_type, "AiCompactMethod", compact_values)
DEFINE_ENUM(ai_rewind_method_get_type, "AiRewindMethod", rewind_values)
DEFINE_ENUM(ai_history_change_get_type, "AiHistoryChange", change_values)

void
ai_conversation_history_init(AiConversation *self)
{
	self->meter = ai_context_meter_new();
}

void
ai_conversation_history_finalize(AiConversation *self)
{
	g_clear_object(&self->meter);
	g_clear_object(&self->catalog);
	g_clear_object(&self->ledger);
	g_clear_object(&self->generator);
	g_clear_pointer(&self->ledger_thread, g_free);
	g_clear_pointer(&self->ledger_project, g_free);
	g_clear_pointer(&self->suggested_prompt, g_free);
}

/**
 * ai_conversation_get_context_meter:
 * @self: an #AiConversation
 *
 * Returns: (transfer none): how full the context is
 *
 * Since: 0.32.0
 */
AiContextMeter *
ai_conversation_get_context_meter(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->meter;
}

/**
 * ai_conversation_get_model_catalog:
 * @self: an #AiConversation
 *
 * Returns: (transfer none) (nullable): where context windows are looked up
 *
 * Since: 0.32.0
 */
AiModelCatalog *
ai_conversation_get_model_catalog(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->catalog;
}

/**
 * ai_conversation_set_model_catalog:
 * @self: an #AiConversation
 * @catalog: (nullable): the catalog the program shares, or %NULL for the
 *   table ai-glib ships with
 *
 * Since: 0.32.0
 */
void
ai_conversation_set_model_catalog(
	AiConversation *self,
	AiModelCatalog *catalog
){
	g_return_if_fail(AI_IS_CONVERSATION(self));

	g_set_object(&self->catalog, catalog);
}

static void
return_unsupported(
	AiConversation      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

	g_task_return_new_error(task, AI_ERROR, AI_ERROR_NOT_SUPPORTED, "Not built yet");
}

/**
 * ai_conversation_get_compact_method:
 * @self: an #AiConversation
 * @reason: (out) (optional) (nullable) (transfer full): why it cannot
 *
 * Returns: how the history would be compacted now
 *
 * Since: 0.32.0
 */
AiCompactMethod
ai_conversation_get_compact_method(
	AiConversation  *self,
	gchar          **reason
){
	g_return_val_if_fail(AI_IS_CONVERSATION(self), AI_COMPACT_NONE);

	if (reason != NULL)
		*reason = g_strdup("Not built yet");
	return AI_COMPACT_NONE;
}

/**
 * ai_conversation_compact_async:
 * @self: an #AiConversation
 * @instructions: (nullable): what the summary should keep
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is done
 * @user_data: data for @callback
 *
 * Since: 0.32.0
 */
void
ai_conversation_compact_async(
	AiConversation      *self,
	const gchar         *instructions,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(AI_IS_CONVERSATION(self));

	(void)instructions;
	return_unsupported(self, cancellable, callback, user_data);
}

/**
 * ai_conversation_compact_finish:
 * @self: an #AiConversation
 * @result: the #GAsyncResult
 * @message: (out) (optional) (nullable) (transfer full): what happened
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether the history was compacted
 *
 * Since: 0.32.0
 */
gboolean
ai_conversation_compact_finish(
	AiConversation  *self,
	GAsyncResult    *result,
	gchar          **message,
	GError         **error
){
	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	if (message != NULL)
		*message = NULL;
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * ai_conversation_can_undo_compaction:
 * @self: an #AiConversation
 *
 * Returns: whether the last compaction can still be undone
 *
 * Since: 0.32.0
 */
gboolean
ai_conversation_can_undo_compaction(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	return FALSE;
}

/**
 * ai_conversation_undo_compaction:
 * @self: an #AiConversation
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether it was undone
 *
 * Since: 0.32.0
 */
gboolean
ai_conversation_undo_compaction(
	AiConversation  *self,
	GError         **error
){
	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	g_set_error_literal(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED, "Not built yet");
	return FALSE;
}

/**
 * ai_conversation_set_messages:
 * @self: an #AiConversation
 * @messages: (nullable) (element-type AiMessage) (transfer none): the history
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether they were taken
 *
 * Since: 0.32.0
 */
gboolean
ai_conversation_set_messages(
	AiConversation  *self,
	GList           *messages,
	GError         **error
){
	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	(void)messages;
	g_set_error_literal(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED, "Not built yet");
	return FALSE;
}

/**
 * ai_conversation_get_n_turns:
 * @self: an #AiConversation
 *
 * Returns: how many turns can be rewound to
 *
 * Since: 0.32.0
 */
guint
ai_conversation_get_n_turns(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), 0);

	return 0;
}

/**
 * ai_conversation_get_turn:
 * @self: an #AiConversation
 * @turn: which one, from 0
 * @out_block: (out) (optional) (nullable) (transfer none): its first block
 * @out_message: (out) (optional) (nullable) (transfer none): what was sent
 *
 * Returns: %FALSE when there is no such turn
 *
 * Since: 0.32.0
 */
gboolean
ai_conversation_get_turn(
	AiConversation  *self,
	guint            turn,
	AiViewBlock    **out_block,
	AiMessage      **out_message
){
	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	(void)turn;
	if (out_block != NULL)
		*out_block = NULL;
	if (out_message != NULL)
		*out_message = NULL;
	return FALSE;
}

/**
 * ai_conversation_find_turn:
 * @self: an #AiConversation
 * @block: any block of the transcript
 *
 * Returns: the turn @block belongs to, or -1
 *
 * Since: 0.32.0
 */
gint
ai_conversation_find_turn(
	AiConversation *self,
	AiViewBlock    *block
){
	g_return_val_if_fail(AI_IS_CONVERSATION(self), -1);

	(void)block;
	return -1;
}

/**
 * ai_conversation_rewind_to_turn:
 * @self: an #AiConversation
 * @turn: the first turn to drop
 * @out_method: (out) (optional): what became of the provider's session
 * @message: (out) (optional) (nullable) (transfer full): the same in words
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether it was rewound
 *
 * Since: 0.32.0
 */
gboolean
ai_conversation_rewind_to_turn(
	AiConversation  *self,
	guint            turn,
	AiRewindMethod  *out_method,
	gchar          **message,
	GError         **error
){
	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	(void)turn;
	if (out_method != NULL)
		*out_method = AI_REWIND_NONE;
	if (message != NULL)
		*message = NULL;
	g_set_error_literal(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED, "Not built yet");
	return FALSE;
}

/**
 * ai_conversation_send_blocks_async:
 * @self: an #AiConversation
 * @display_text: (nullable): transcript text, or %NULL to display @text
 * @text: (nullable): text to send
 * @blocks: (nullable) (element-type AiContentBlock) (transfer none): what to
 *   send with it
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the turn is over
 * @user_data: data for @callback
 *
 * Since: 0.32.0
 */
void
ai_conversation_send_blocks_async(
	AiConversation      *self,
	const gchar         *display_text,
	const gchar         *text,
	GList               *blocks,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ai_conversation_send_images_async(self, display_text, text, blocks,
	                                  cancellable, callback, user_data);
}

/**
 * ai_conversation_send_blocks_finish:
 * @self: an #AiConversation
 * @result: the #GAsyncResult
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether the turn succeeded
 *
 * Since: 0.32.0
 */
gboolean
ai_conversation_send_blocks_finish(
	AiConversation  *self,
	GAsyncResult    *result,
	GError         **error
){
	return ai_conversation_send_finish(self, result, error);
}

/**
 * ai_conversation_send_input_blocks_async:
 * @self: an #AiConversation
 * @line: what was typed
 * @blocks: (nullable) (element-type AiContentBlock) (transfer none): what to
 *   send with it
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the turn is over
 * @user_data: data for @callback
 *
 * ai_conversation_send_input_async() with any content blocks.
 *
 * Since: 0.32.0
 */
void
ai_conversation_send_input_blocks_async(
	AiConversation      *self,
	const gchar         *line,
	GList               *blocks,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ai_conversation_send_input_images_async(self, line, blocks, cancellable,
	                                        callback, user_data);
}

/**
 * ai_conversation_send_input_blocks_finish:
 * @self: an #AiConversation
 * @result: the #GAsyncResult
 * @out_command: (out) (optional) (nullable) (transfer full): the built-in the
 *   frontend must run, or %NULL when a turn was sent
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether the turn or the command's resolution succeeded
 *
 * Since: 0.32.0
 */
gboolean
ai_conversation_send_input_blocks_finish(
	AiConversation   *self,
	GAsyncResult     *result,
	AiCommandResult **out_command,
	GError          **error
){
	return ai_conversation_send_input_finish(self, result, out_command, error);
}

/**
 * ai_conversation_set_usage_ledger:
 * @self: an #AiConversation
 * @ledger: (nullable): where every turn's usage is written, or %NULL
 * @thread: (nullable): the conversation's id in the ledger
 * @project: (nullable): the project it is for
 *
 * Since: 0.32.0
 */
void
ai_conversation_set_usage_ledger(
	AiConversation *self,
	AiUsageLedger  *ledger,
	const gchar    *thread,
	const gchar    *project
){
	g_return_if_fail(AI_IS_CONVERSATION(self));

	g_set_object(&self->ledger, ledger);
	g_free(self->ledger_thread);
	self->ledger_thread = g_strdup(thread);
	g_free(self->ledger_project);
	self->ledger_project = g_strdup(project);
}

/**
 * ai_conversation_get_usage_ledger:
 * @self: an #AiConversation
 *
 * Returns: (transfer none) (nullable): where usage is written
 *
 * Since: 0.32.0
 */
AiUsageLedger *
ai_conversation_get_usage_ledger(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->ledger;
}

/**
 * ai_conversation_set_text_generator:
 * @self: an #AiConversation
 * @generator: (nullable): who suggests the next prompt, or %NULL for nobody
 *
 * Since: 0.32.0
 */
void
ai_conversation_set_text_generator(
	AiConversation  *self,
	AiTextGenerator *generator
){
	g_return_if_fail(AI_IS_CONVERSATION(self));

	g_set_object(&self->generator, generator);
}

/**
 * ai_conversation_get_text_generator:
 * @self: an #AiConversation
 *
 * Returns: (transfer none) (nullable): who suggests the next prompt
 *
 * Since: 0.32.0
 */
AiTextGenerator *
ai_conversation_get_text_generator(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->generator;
}

/**
 * ai_conversation_get_suggested_prompt:
 * @self: an #AiConversation
 *
 * Returns: (transfer none) (nullable): what could be asked next
 *
 * Since: 0.32.0
 */
const gchar *
ai_conversation_get_suggested_prompt(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->suggested_prompt;
}
