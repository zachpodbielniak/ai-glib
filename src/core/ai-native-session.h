/*
 * ai-native-session.h - Read a wrapped CLI's own session transcript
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

#include "core/ai-cli-client.h"

G_BEGIN_DECLS

/**
 * AiNativeSessionKind:
 * @AI_NATIVE_SESSION_UNSUPPORTED: no reader is registered for the provider
 * @AI_NATIVE_SESSION_JSONL: a line-delimited JSON transcript on disk
 * @AI_NATIVE_SESSION_SQLITE: a database that holds every session
 *
 * How a provider's private session store is held.
 *
 * Only stores whose format was confirmed are represented. A partial import
 * is worse than none, because the gap is invisible to the model that
 * receives it. %AI_NATIVE_SESSION_SQLITE needs a build with sqlite3;
 * without it such a provider is %AI_NATIVE_SESSION_UNSUPPORTED.
 */
typedef enum
{
	AI_NATIVE_SESSION_UNSUPPORTED = 0,
	AI_NATIVE_SESSION_JSONL,
	AI_NATIVE_SESSION_SQLITE
} AiNativeSessionKind;

/**
 * AiNativeItemKind:
 * @AI_NATIVE_ITEM_USER: something the person said
 * @AI_NATIVE_ITEM_ASSISTANT: something the model said
 * @AI_NATIVE_ITEM_TOOL_CALL: a tool the model called
 * @AI_NATIVE_ITEM_TOOL_RESULT: what a tool answered
 *
 * What one entry of ai_native_session_get_item() is.
 */
typedef enum
{
	AI_NATIVE_ITEM_USER = 0,
	AI_NATIVE_ITEM_ASSISTANT,
	AI_NATIVE_ITEM_TOOL_CALL,
	AI_NATIVE_ITEM_TOOL_RESULT
} AiNativeItemKind;

#define AI_TYPE_NATIVE_SESSION (ai_native_session_get_type())
G_DECLARE_FINAL_TYPE(AiNativeSession, ai_native_session, AI, NATIVE_SESSION,
                     GObject)

const gchar *
ai_native_session_get_provider(AiNativeSession *self);

const gchar *
ai_native_session_get_session_id(AiNativeSession *self);

const gchar *
ai_native_session_get_path(AiNativeSession *self);

AiNativeSessionKind
ai_native_session_get_kind(AiNativeSession *self);

GList *
ai_native_session_get_messages(AiNativeSession *self);

gboolean
ai_native_session_get_compacted(AiNativeSession *self);

guint
ai_native_session_get_dropped(AiNativeSession *self);

gchar *
ai_native_session_to_context_text(
	AiNativeSession *self,
	gsize            max_bytes
);

gchar *
ai_native_session_to_context_text_full(
	AiNativeSession *self,
	GList           *exclude,
	gsize            max_bytes
);

AiNativeSessionKind
ai_native_session_kind_for_provider(const gchar *provider);

AiNativeSession *
ai_native_session_read_file(
	const gchar  *provider,
	const gchar  *path,
	const gchar  *session_id,
	GError      **error
);

AiNativeSession *
ai_cli_client_read_native_session(
	AiCliClient  *client,
	GError      **error
);

guint
ai_native_session_get_n_items(AiNativeSession *self);

gboolean
ai_native_session_get_item(
	AiNativeSession   *self,
	guint              index_,
	AiNativeItemKind  *out_kind,
	const gchar      **out_text,
	const gchar      **out_name,
	const gchar      **out_id,
	gint64            *out_time_us,
	gboolean          *out_is_error
);

#define AI_TYPE_NATIVE_SESSION_INFO (ai_native_session_info_get_type())
G_DECLARE_FINAL_TYPE(AiNativeSessionInfo, ai_native_session_info, AI,
                     NATIVE_SESSION_INFO, GObject)

const gchar *
ai_native_session_info_get_provider(AiNativeSessionInfo *self);

const gchar *
ai_native_session_info_get_session_id(AiNativeSessionInfo *self);

const gchar *
ai_native_session_info_get_path(AiNativeSessionInfo *self);

const gchar *
ai_native_session_info_get_directory(AiNativeSessionInfo *self);

const gchar *
ai_native_session_info_get_title(AiNativeSessionInfo *self);

gint64
ai_native_session_info_get_updated(AiNativeSessionInfo *self);

guint64
ai_native_session_info_get_size(AiNativeSessionInfo *self);

AiNativeSession *
ai_native_session_info_read(
	AiNativeSessionInfo  *self,
	GError              **error
);

GList *
ai_native_session_list(
	const gchar   *provider,
	const gchar   *root,
	const gchar   *directory,
	guint          limit,
	GCancellable  *cancellable,
	GError       **error
);

gchar *
ai_cli_client_dup_native_session_root(AiCliClient *client);

void
ai_cli_client_list_native_sessions_async(
	AiCliClient         *client,
	const gchar         *directory,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GList *
ai_cli_client_list_native_sessions_finish(
	AiCliClient   *client,
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS
