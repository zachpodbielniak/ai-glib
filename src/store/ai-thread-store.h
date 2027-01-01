/*
 * ai-thread-store.h - Every conversation, in one place for every frontend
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

#include "store/ai-thread.h"

G_BEGIN_DECLS

#define AI_TYPE_THREAD_STORE (ai_thread_store_get_type())
G_DECLARE_FINAL_TYPE(AiThreadStore, ai_thread_store, AI, THREAD_STORE, GObject)

gchar *
ai_thread_store_default_directory(void);

AiThreadStore *
ai_thread_store_new(const gchar *directory);

const gchar *
ai_thread_store_get_directory(AiThreadStore *self);

gboolean
ai_thread_store_watch(
	AiThreadStore  *self,
	GError        **error
);

/* ---- One thread ---- */

AiThread *
ai_thread_store_load(
	AiThreadStore  *self,
	const gchar    *id,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_thread_store_load_async(
	AiThreadStore       *self,
	const gchar         *id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

AiThread *
ai_thread_store_load_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
);

gboolean
ai_thread_store_save(
	AiThreadStore  *self,
	AiThread       *thread,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_thread_store_save_async(
	AiThreadStore       *self,
	AiThread            *thread,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_thread_store_save_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
);

/* ---- All of them ---- */

GList *
ai_thread_store_list(
	AiThreadStore  *self,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_thread_store_list_async(
	AiThreadStore       *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GList *
ai_thread_store_list_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
);

/* ---- Removing ---- */

gboolean
ai_thread_store_remove(
	AiThreadStore  *self,
	const gchar    *id,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_thread_store_remove_async(
	AiThreadStore       *self,
	const gchar         *id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_thread_store_remove_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
);

gboolean
ai_thread_store_restore(
	AiThreadStore  *self,
	const gchar    *id,
	GCancellable   *cancellable,
	GError        **error
);

guint
ai_thread_store_prune(
	AiThreadStore  *self,
	gint64          older_than_us,
	GCancellable   *cancellable,
	GError        **error
);

/* ---- From before there was a store ---- */

guint
ai_thread_store_import_gui_sessions(
	AiThreadStore  *self,
	const gchar    *directory,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_thread_store_import_gui_sessions_async(
	AiThreadStore       *self,
	const gchar         *directory,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gint
ai_thread_store_import_gui_sessions_finish(
	AiThreadStore  *self,
	GAsyncResult   *result,
	GError        **error
);

G_END_DECLS
