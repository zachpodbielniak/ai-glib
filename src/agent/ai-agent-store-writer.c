/*
 * ai-agent-store-writer.c - Saving agents without stopping a loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "agent/ai-agent-store-writer-private.h"

struct _AiAgentStoreWriter
{
	gatomicrefcount  refs;
	AiAgentStore    *store;

	GMutex           lock;      /* everything below */
	GCond            idle;
	GHashTable      *waiting;   /* id -> AiAgentSnapshot, NULL to remove */
	GQueue           order;     /* the ids of @waiting, oldest first */
	gboolean         running;
	GThread         *thread;    /* the last one started, until joined */
	gchar           *error;

	GMutex           io;        /* held around every call on the store */
	gboolean         refused;   /* another process has it; under @io */
};

static void
snapshot_free0(gpointer data)
{
	ai_agent_snapshot_free_internal(data);
}

AiAgentStoreWriter *
ai_agent_store_writer_new(AiAgentStore *store)
{
	AiAgentStoreWriter *self = g_new0(AiAgentStoreWriter, 1);

	g_atomic_ref_count_init(&self->refs);
	self->store = g_object_ref(store);
	self->waiting = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                      snapshot_free0);
	g_queue_init(&self->order);
	g_mutex_init(&self->lock);
	g_cond_init(&self->idle);
	g_mutex_init(&self->io);

	return self;
}

AiAgentStoreWriter *
ai_agent_store_writer_ref(AiAgentStoreWriter *self)
{
	g_atomic_ref_count_inc(&self->refs);
	return self;
}

void
ai_agent_store_writer_unref(AiAgentStoreWriter *self)
{
	if (self == NULL || !g_atomic_ref_count_dec(&self->refs)) return;

	/* Possibly the thread itself, which cannot wait for itself. */
	if (self->thread != NULL) g_thread_unref(self->thread);
	g_queue_clear_full(&self->order, g_free);
	g_hash_table_unref(self->waiting);
	g_object_unref(self->store);
	g_mutex_clear(&self->lock);
	g_cond_clear(&self->idle);
	g_mutex_clear(&self->io);
	g_free(self->error);
	g_free(self);
}

/*
 * Said once and then kept for whoever asks: a full disk would otherwise
 * say it after every turn of every agent.
 */
static void
note_error(AiAgentStoreWriter *self, const gchar *id, const GError *error)
{
	gboolean first;

	g_mutex_lock(&self->lock);
	first = self->error == NULL;
	g_set_str(&self->error, error != NULL ? error->message : "unknown error");
	g_mutex_unlock(&self->lock);

	if (first)
		g_message("background agents are not being saved (%s): %s", id,
		          error != NULL ? error->message : "unknown error");
}

static void
write_one(AiAgentStoreWriter *self, const gchar *id, AiAgentSnapshot *snapshot)
{
	g_autoptr(GError) error = NULL;

	g_mutex_lock(&self->io);

	if (!self->refused && !ai_agent_store_claim(self->store, &error))
	{
		self->refused = TRUE;
		note_error(self, id, error);
	}
	else if (!self->refused && snapshot == NULL)
	{
		/* Never saved is as good as removed. */
		if (!ai_agent_store_remove(self->store, id, &error) && error != NULL)
			g_debug("agent store: cannot remove '%s': %s", id, error->message);
	}
	else if (!self->refused)
	{
		g_autoptr(GVariant) record =
			ai_agent_snapshot_to_record_internal(snapshot);

		if (!ai_agent_store_save(self->store, id, record, &error))
			note_error(self, id, error);
	}

	g_mutex_unlock(&self->io);
	ai_agent_snapshot_free_internal(snapshot);
}

static gpointer
writer_thread(gpointer data)
{
	AiAgentStoreWriter *self = data;

	g_mutex_lock(&self->lock);

	for (;;)
	{
		g_autofree gchar *id = g_queue_pop_head(&self->order);
		g_autofree gchar *key = NULL;
		gpointer          snapshot = NULL;

		if (id == NULL) break;

		g_hash_table_steal_extended(self->waiting, id, (gpointer *)&key,
		                            &snapshot);
		g_mutex_unlock(&self->lock);

		write_one(self, id, snapshot);

		g_mutex_lock(&self->lock);
	}

	self->running = FALSE;
	g_cond_broadcast(&self->idle);
	g_mutex_unlock(&self->lock);

	ai_agent_store_writer_unref(self);
	return NULL;
}

static void
enqueue(AiAgentStoreWriter *self, const gchar *id, AiAgentSnapshot *snapshot)
{
	g_mutex_lock(&self->lock);

	if (!g_hash_table_contains(self->waiting, id))
		g_queue_push_tail(&self->order, g_strdup(id));
	g_hash_table_replace(self->waiting, g_strdup(id), snapshot);

	if (!self->running)
	{
		/* The last one is past its final look at anything of ours. */
		if (self->thread != NULL) g_thread_join(self->thread);
		self->running = TRUE;
		self->thread = g_thread_new("ai-agent-store", writer_thread,
		                            ai_agent_store_writer_ref(self));
	}

	g_mutex_unlock(&self->lock);
}

void
ai_agent_store_writer_save(
	AiAgentStoreWriter *self,
	const gchar        *id,
	AiAgentSnapshot    *snapshot
){
	enqueue(self, id, snapshot);
}

void
ai_agent_store_writer_remove(AiAgentStoreWriter *self, const gchar *id)
{
	enqueue(self, id, NULL);
}

void
ai_agent_store_writer_flush(AiAgentStoreWriter *self)
{
	GThread *thread;

	g_mutex_lock(&self->lock);
	while (self->running) g_cond_wait(&self->idle, &self->lock);
	thread = g_steal_pointer(&self->thread);
	g_mutex_unlock(&self->lock);

	/* Written is not yet let go of: the thread holds the store, and with
	 * it the claim, a moment longer.  Whoever flushes and then opens the
	 * same session again would be told that it is in use. */
	if (thread != NULL) g_thread_join(thread);
}

gchar *
ai_agent_store_writer_dup_error(AiAgentStoreWriter *self)
{
	gchar *error;

	g_mutex_lock(&self->lock);
	error = g_strdup(self->error);
	g_mutex_unlock(&self->lock);

	return error;
}

static void
loaded_free(gpointer data)
{
	AiAgentLoaded *loaded = data;

	g_clear_object(&loaded->agent);
	g_free(loaded->mail);
	g_free(loaded);
}

GPtrArray *
ai_agent_store_writer_load(AiAgentStoreWriter *self, GError **error)
{
	g_autoptr(GPtrArray) agents = g_ptr_array_new_with_free_func(loaded_free);
	g_auto(GStrv)        ids = NULL;
	guint                i;

	g_mutex_lock(&self->io);

	if (ai_agent_store_claim(self->store, error))
		ids = ai_agent_store_list(self->store, error);
	else
		self->refused = TRUE;

	for (i = 0; ids != NULL && ids[i] != NULL; i++)
	{
		g_autoptr(GError)   local = NULL;
		g_autoptr(GVariant) record = ai_agent_store_load(self->store, ids[i],
		                                                 &local);
		AiAgentLoaded      *loaded = g_new0(AiAgentLoaded, 1);

		if (record != NULL)
			loaded->agent = ai_agent_new_from_record_internal(
				record, &loaded->flags, &loaded->mail, &local);

		/* One bad record costs itself. It is left where it is: a newer
		 * version may read it. */
		if (loaded->agent == NULL)
		{
			g_debug("agent store: skipping '%s': %s", ids[i],
			        local != NULL ? local->message : "unreadable");
			loaded_free(loaded);
			continue;
		}

		/* A sandbox that has gone cannot be gone back to. */
		if (ai_agent_get_sandbox_internal(loaded->agent) != NULL &&
		    !g_file_test(ai_agent_get_sandbox_internal(loaded->agent),
		                 G_FILE_TEST_IS_DIR))
			ai_agent_set_sandbox_internal(loaded->agent, NULL, NULL);

		g_ptr_array_add(agents, loaded);
	}

	g_mutex_unlock(&self->io);

	return ids != NULL ? (GPtrArray *)g_steal_pointer(&agents) : NULL;
}
