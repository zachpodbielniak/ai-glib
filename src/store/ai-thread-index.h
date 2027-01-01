/*
 * ai-thread-index.h - Search across every conversation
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

#include "core/ai-cli-client.h"
#include "store/ai-thread-store.h"

G_BEGIN_DECLS

/* ---- One result ---- */

#define AI_TYPE_THREAD_HIT (ai_thread_hit_get_type())
G_DECLARE_FINAL_TYPE(AiThreadHit, ai_thread_hit, AI, THREAD_HIT, GObject)

const gchar *
ai_thread_hit_get_id(AiThreadHit *self);

const gchar *
ai_thread_hit_get_source(AiThreadHit *self);

const gchar *
ai_thread_hit_get_title(AiThreadHit *self);

const gchar *
ai_thread_hit_get_project(AiThreadHit *self);

const gchar *
ai_thread_hit_get_branch(AiThreadHit *self);

const gchar *
ai_thread_hit_get_provider(AiThreadHit *self);

const gchar *
ai_thread_hit_get_path(AiThreadHit *self);

gint64
ai_thread_hit_get_updated(AiThreadHit *self);

const gchar *
ai_thread_hit_get_snippet(AiThreadHit *self);

guint
ai_thread_hit_get_n_snippet_spans(AiThreadHit *self);

gboolean
ai_thread_hit_get_snippet_span(
	AiThreadHit *self,
	guint        index_,
	gsize       *out_start,
	gsize       *out_length
);

guint
ai_thread_hit_get_n_title_spans(AiThreadHit *self);

gboolean
ai_thread_hit_get_title_span(
	AiThreadHit *self,
	guint        index_,
	gsize       *out_start,
	gsize       *out_length
);

/* ---- The index ---- */

#define AI_TYPE_THREAD_INDEX (ai_thread_index_get_type())
G_DECLARE_FINAL_TYPE(AiThreadIndex, ai_thread_index, AI, THREAD_INDEX, GObject)

AiThreadIndex *
ai_thread_index_new(
	AiThreadStore *store,
	const gchar   *path
);

gboolean
ai_thread_index_get_full_text(AiThreadIndex *self);

void
ai_thread_index_add_native_root(
	AiThreadIndex *self,
	const gchar   *provider,
	const gchar   *root
);

gboolean
ai_thread_index_add_native_client(
	AiThreadIndex *self,
	AiCliClient   *client
);

gint
ai_thread_index_update(
	AiThreadIndex  *self,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_thread_index_update_async(
	AiThreadIndex       *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gint
ai_thread_index_update_finish(
	AiThreadIndex  *self,
	GAsyncResult   *result,
	GError        **error
);

GList *
ai_thread_index_search(
	AiThreadIndex  *self,
	const gchar    *query,
	guint           limit,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_thread_index_search_async(
	AiThreadIndex       *self,
	const gchar         *query,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GList *
ai_thread_index_search_finish(
	AiThreadIndex  *self,
	GAsyncResult   *result,
	GError        **error
);

G_END_DECLS
