/*
 * ai-thread.h - One conversation, as every frontend keeps it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <gio/gio.h>

#include "core/ai-native-session.h"
#include "core/ai-provider.h"
#include "model/ai-message.h"
#include "model/ai-usage.h"
#include "view/ai-prompt-queue.h"
#include "view/ai-view-block.h"

G_BEGIN_DECLS

/**
 * AiThreadLifecycle:
 * @AI_THREAD_PINNED: kept at the top until somebody unpins it
 * @AI_THREAD_ACTIVE: in use
 * @AI_THREAD_SNOOZED: out of the way until a time, or until something happens
 * @AI_THREAD_SETTLED: finished, still searchable, and back on new activity
 * @AI_THREAD_ARCHIVED: put away, and only a person takes it out again
 *
 * Where a thread is in the list. The order is the order of the groups.
 */
typedef enum
{
	AI_THREAD_PINNED = 0,
	AI_THREAD_ACTIVE,
	AI_THREAD_SNOOZED,
	AI_THREAD_SETTLED,
	AI_THREAD_ARCHIVED
} AiThreadLifecycle;

/**
 * AiThreadTitleSource:
 * @AI_THREAD_TITLE_NONE: there is no title
 * @AI_THREAD_TITLE_PROMPT: taken from the first prompt
 * @AI_THREAD_TITLE_MODEL: written by a model
 * @AI_THREAD_TITLE_PERSON: typed by somebody, and never replaced
 *
 * Who named a thread. A title only gives way to a later one of these.
 */
typedef enum
{
	AI_THREAD_TITLE_NONE = 0,
	AI_THREAD_TITLE_PROMPT,
	AI_THREAD_TITLE_MODEL,
	AI_THREAD_TITLE_PERSON
} AiThreadTitleSource;

#define AI_TYPE_THREAD (ai_thread_get_type())
G_DECLARE_FINAL_TYPE(AiThread, ai_thread, AI, THREAD, GObject)

AiThread *
ai_thread_new(const gchar *id);

AiThread *
ai_thread_new_from_native_session(
	AiNativeSession *session,
	const gchar     *directory,
	const gchar     *title
);

AiThread *
ai_thread_fork(
	AiThread *self,
	guint     n_messages,
	guint     n_blocks
);

const gchar *
ai_thread_get_id(AiThread *self);

gboolean
ai_thread_get_complete(AiThread *self);

gboolean
ai_thread_get_dirty(AiThread *self);

guint
ai_thread_get_damaged(AiThread *self);

const gchar *
ai_thread_get_field(
	AiThread    *self,
	const gchar *field
);

gboolean
ai_thread_set_field(
	AiThread    *self,
	const gchar *field,
	const gchar *value
);

void
ai_thread_set_provider(
	AiThread   *self,
	AiProvider *provider
);

/* ---- Title ---- */

gboolean
ai_thread_set_title(
	AiThread            *self,
	const gchar         *title,
	AiThreadTitleSource  source
);

AiThreadTitleSource
ai_thread_get_title_source(AiThread *self);

/* ---- Time, unread, lifecycle ---- */

gint64
ai_thread_get_created(AiThread *self);

gint64
ai_thread_get_updated(AiThread *self);

gboolean
ai_thread_record_activity(
	AiThread *self,
	gint64    now_us
);

void
ai_thread_mark_seen(
	AiThread *self,
	gint64    now_us
);

void
ai_thread_mark_unread(AiThread *self);

gboolean
ai_thread_get_unread(AiThread *self);

gboolean
ai_thread_set_lifecycle(
	AiThread          *self,
	AiThreadLifecycle  lifecycle,
	gint64             until_us,
	const gchar       *who,
	gint64             now_us
);

AiThreadLifecycle
ai_thread_get_lifecycle(
	AiThread *self,
	gint64    now_us
);

AiThreadLifecycle
ai_thread_get_lifecycle_details(
	AiThread     *self,
	gint64       *out_since_us,
	gint64       *out_until_us,
	const gchar **out_who
);

gboolean
ai_thread_can_undo_lifecycle(AiThread *self);

gboolean
ai_thread_undo_lifecycle(AiThread *self);

gboolean
ai_thread_can_settle(
	AiThread *self,
	gint64    idle_us,
	gint64    now_us
);

gint
ai_thread_compare(
	AiThread *a,
	AiThread *b,
	gint64    now_us
);

/* ---- The conversation ---- */

void
ai_thread_append_message(
	AiThread  *self,
	AiMessage *message,
	gint64     time_us
);

void
ai_thread_set_messages(
	AiThread *self,
	GList    *messages,
	gint64    time_us
);

GList *
ai_thread_get_messages(AiThread *self);

guint
ai_thread_get_n_messages(AiThread *self);

void
ai_thread_append_block(
	AiThread    *self,
	AiViewBlock *block,
	gint64       time_us
);

void
ai_thread_append_text_block(
	AiThread        *self,
	AiViewBlockKind  kind,
	const gchar     *text,
	gint64           time_us
);

guint
ai_thread_get_n_blocks(AiThread *self);

gboolean
ai_thread_get_block(
	AiThread         *self,
	guint             index_,
	AiViewBlockKind  *out_kind,
	const gchar     **out_text,
	gint64           *out_time_us
);

AiViewBlock *
ai_thread_dup_view_block(
	AiThread *self,
	guint     index_
);

void
ai_thread_truncate(
	AiThread *self,
	guint     n_messages,
	guint     n_blocks
);

/* ---- Queue, draft and stashes ---- */

void
ai_thread_set_queue(
	AiThread      *self,
	AiPromptQueue *queue
);

guint
ai_thread_load_queue(
	AiThread      *self,
	AiPromptQueue *queue
);

void
ai_thread_set_draft(
	AiThread    *self,
	const gchar *text,
	gint         cursor,
	GList       *images,
	gint64       now_us
);

const gchar *
ai_thread_get_draft(
	AiThread  *self,
	gint      *out_cursor,
	GList    **out_images
);

gchar *
ai_thread_add_stash(
	AiThread    *self,
	const gchar *name,
	const gchar *text,
	GList       *images,
	gint64       now_us
);

guint
ai_thread_get_n_stashes(AiThread *self);

gboolean
ai_thread_get_stash(
	AiThread     *self,
	guint         index_,
	const gchar **out_name,
	const gchar **out_text,
	GList       **out_images,
	gint64       *out_time_us
);

gboolean
ai_thread_remove_stash(
	AiThread    *self,
	const gchar *name
);

/* ---- Links, checkpoints and usage ---- */

gboolean
ai_thread_add_link(
	AiThread    *self,
	const gchar *url,
	const gchar *relationship,
	const gchar *title,
	const gchar *state
);

gboolean
ai_thread_remove_link(
	AiThread    *self,
	const gchar *url
);

guint
ai_thread_get_n_links(AiThread *self);

gboolean
ai_thread_get_link(
	AiThread     *self,
	guint         index_,
	const gchar **out_url,
	const gchar **out_relationship,
	const gchar **out_title,
	const gchar **out_state
);

void
ai_thread_add_checkpoint(
	AiThread    *self,
	const gchar *checkpoint,
	const gchar *label,
	guint        n_messages,
	guint        n_blocks,
	gint64       time_us
);

guint
ai_thread_get_n_checkpoints(AiThread *self);

gboolean
ai_thread_get_checkpoint(
	AiThread     *self,
	guint         index_,
	const gchar **out_checkpoint,
	const gchar **out_label,
	guint        *out_n_messages,
	guint        *out_n_blocks,
	gint64       *out_time_us
);

void
ai_thread_add_usage(
	AiThread *self,
	AiUsage  *usage,
	gint64    cost_micros
);

guint
ai_thread_get_usage(
	AiThread *self,
	gint64   *out_input,
	gint64   *out_output,
	gint64   *out_cache_read,
	gint64   *out_cache_write,
	gint64   *out_cost_micros,
	guint    *out_unpriced
);

G_END_DECLS
