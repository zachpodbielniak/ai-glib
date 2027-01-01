/*
 * ai-thread-private.h - The seam between a thread and its store
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.  Private: NOT installed.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include "store/ai-thread.h"

G_BEGIN_DECLS

#define AI_THREAD_FORMAT_VERSION (1)

/*
 * One save, from a copy taken on the owner's thread to what a worker found.
 * The worker touches nothing but this, and the owner touches nothing in it
 * until @done.
 */
typedef struct
{
	grefcount      refs;
	GMutex         lock;
	GCond          finished;
	gboolean       done;
	gboolean       applied;

	/* The copy. */
	gchar         *id;
	JsonNode      *base;         /* what the disk held, or NULL if new */
	JsonNode      *data;
	GPtrArray     *lines;        /* GRefString: to add, or all of them */
	guint          n_entries;    /* how many entries @data covers */
	gboolean       rewrite;
	gchar         *generation;
	goffset        size;
	GHashTable    *files;        /* name -> GBytes */
	gboolean       only_if_new;

	/* The answer. */
	JsonNode      *merged;
	gchar         *new_id;       /* when the record had to be split off */
	gboolean       skipped;      /* @only_if_new, and it was not */
	gboolean       lines_done;   /* even if the record then failed */
	GError        *error;
} AiThreadJob;

AiThreadJob *
ai_thread_job_ref(AiThreadJob *job);

void
ai_thread_job_unref(AiThreadJob *job);

AiThreadJob *
ai_thread_begin_save(AiThread *self);

/* Wait for the job's worker.  Only for a caller that blocks anyway. */
void
ai_thread_job_wait(AiThreadJob *job);

void
ai_thread_finish_save(AiThread *self, AiThreadJob *job);

AiThreadJob *
ai_thread_get_job(AiThread *self);

GQueue *
ai_thread_get_waiting(AiThread *self);

/* @data: the record (taken).  @generation and @size: of the transcript read,
 * or NULL and -1 when it was not. */
AiThread *
ai_thread_new_from_record(const gchar *id, JsonNode *data, gboolean complete);

void
ai_thread_take_files(AiThread *self, GHashTable *files);

/* One transcript line; FALSE when it is not one. */
gboolean
ai_thread_load_line(AiThread *self, const gchar *line, gsize length);

void
ai_thread_set_loaded(AiThread *self, const gchar *generation, goffset size,
                     guint damaged);

JsonObject *
ai_thread_get_data(AiThread *self);

/* The names a record and a transcript use for a block kind. */
const gchar *
ai_thread_block_kind_name(AiViewBlockKind kind);

AiViewBlockKind
ai_thread_block_kind_from_name(const gchar *name);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiThreadJob, ai_thread_job_unref)

G_END_DECLS
