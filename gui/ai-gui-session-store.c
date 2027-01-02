/*
 * ai-gui-session-store.c - The sessions in the window, over AiThreadStore
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-session-store.h"
#include "ai-gui-i18n.h"

/* A burst of changes is one write. */
#define STORE_SAVE_DELAY_MS   (500)
/* One save of another process announces itself several times. */
#define STORE_RELIST_DELAY_MS (700)

/* What the store keeps about one of its sessions. */
typedef struct
{
	AiGuiSessionStore *store;      /* borrowed: it owns the entry */
	AiGuiSession      *session;
	GSource           *save;       /* a write that is due */
	gboolean           on_disk;    /* there is a record of it */
} StoreEntry;

struct _AiGuiSessionStore
{
	GObject parent_instance;

	AiThreadStore   *threads;
	AiThreadIndex   *index;
	AiGuiOptions    *options;
	GPtrArray       *entries;      /* StoreEntry, newest first */
	GCancellable    *cancellable;
	GSource         *relist;
	GSource         *wake;         /* the next snooze that ends */
	gchar           *removed;      /* the id of the last one removed */
	gboolean         loaded;
	gboolean         listing;
	gboolean         list_again;

	AiApprovalStore *approvals;
	AiModelCatalog  *catalog;
	AiUsageLedger   *ledger;
	AiTextGenerator *generator;

	AiGuiInteractionFunc interaction;
	gpointer             interaction_data;

	GTask *closing;
	guint  n_closing;
};

static void ai_gui_session_store_list_model_init(GListModelInterface *iface);
static void store_list(AiGuiSessionStore *self);

G_DEFINE_FINAL_TYPE_WITH_CODE(AiGuiSessionStore, ai_gui_session_store,
	G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL,
	                      ai_gui_session_store_list_model_init))

enum
{
	SIGNAL_LOADED,
	SIGNAL_NOTICE,
	SIGNAL_TURN_STARTED,
	SIGNAL_TURN_FINISHED,
	SIGNAL_AGENT_FINISHED,
	SIGNAL_BUILTIN,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ================================================================
 * GListModel
 * ================================================================ */

static GType
store_get_item_type(GListModel *model)
{
	return AI_GUI_TYPE_SESSION;
}

static guint
store_get_n_items(GListModel *model)
{
	return AI_GUI_SESSION_STORE(model)->entries->len;
}

static gpointer
store_get_item(
	GListModel *model,
	guint       position
){
	AiGuiSession *session = ai_gui_session_store_get(AI_GUI_SESSION_STORE(model), position);

	return session != NULL ? g_object_ref(session) : NULL;
}

static void
ai_gui_session_store_list_model_init(GListModelInterface *iface)
{
	iface->get_item_type = store_get_item_type;
	iface->get_n_items = store_get_n_items;
	iface->get_item = store_get_item;
}

static void
clear_source(GSource **source)
{
	if (*source == NULL)
		return;
	g_source_destroy(*source);
	g_clear_pointer(source, g_source_unref);
}

static StoreEntry *
store_entry(AiGuiSessionStore *self, AiGuiSession *session, guint *out_position)
{
	guint i;

	for (i = 0; i < self->entries->len; i++)
	{
		StoreEntry *entry = g_ptr_array_index(self->entries, i);

		if (entry->session == session)
		{
			if (out_position != NULL)
				*out_position = i;
			return entry;
		}
	}
	return NULL;
}

/* ================================================================
 * Writing
 * ================================================================ */

static void
store_notice(AiGuiSessionStore *self, AiGuiSession *session, const gchar *text)
{
	g_signal_emit(self, signals[SIGNAL_NOTICE], 0, session, text);
}

/* Somebody opened it, looked, and said nothing: not worth a file. */
static gboolean
session_is_blank(AiGuiSession *session)
{
	AiThread *thread = ai_gui_session_get_thread(session);

	return ai_thread_get_complete(thread) && ai_thread_get_n_messages(thread) == 0 &&
		ai_thread_get_n_blocks(thread) == 0 && ai_thread_get_draft(thread, NULL, NULL) == NULL &&
		ai_thread_get_title_source(thread) == AI_THREAD_TITLE_NONE && ai_thread_get_n_links(thread) == 0 &&
		ai_gui_session_get_queued(session) == 0 &&
		!ai_gui_session_has_loops(session);
}

static void
on_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) session = user_data;
	g_autoptr(GError) error = NULL;
	AiGuiSessionStore *self = g_object_get_data(G_OBJECT(session), "ai-gui-store");

	if (ai_thread_store_save_finish(AI_THREAD_STORE(source), result, &error))
		return;
	if (self != NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_autofree gchar *text = g_strdup_printf(_("This conversation could not be saved: %s"), error->message);

		store_notice(self, session, text);
	}
}

static void
entry_write(StoreEntry *entry)
{
	AiGuiSessionStore *self = entry->store;

	clear_source(&entry->save);
	ai_gui_session_sync_thread(entry->session);
	if (!entry->on_disk && session_is_blank(entry->session))
		return;
	entry->on_disk = TRUE;
	ai_thread_store_save_async(self->threads, ai_gui_session_get_thread(entry->session), NULL,
		on_saved, g_object_ref(entry->session));
}

static gboolean
on_save_due(gpointer user_data)
{
	StoreEntry *entry = user_data;

	g_clear_pointer(&entry->save, g_source_unref);
	entry_write(entry);
	return G_SOURCE_REMOVE;
}

void
ai_gui_session_store_save(AiGuiSessionStore *self, AiGuiSession *session)
{
	StoreEntry *entry;

	g_return_if_fail(AI_GUI_IS_SESSION_STORE(self));
	g_return_if_fail(AI_GUI_IS_SESSION(session));

	entry = store_entry(self, session, NULL);
	if (entry == NULL || entry->save != NULL)
		return;
	entry->save = g_timeout_source_new(STORE_SAVE_DELAY_MS);
	g_source_set_callback(entry->save, on_save_due, entry, NULL);
	g_source_attach(entry->save, g_main_context_get_thread_default());
}

/* ================================================================
 * One signal for all of them
 * ================================================================ */

static void
on_session_save(AiGuiSession *session, gpointer user_data)
{
	ai_gui_session_store_save(user_data, session);
}

static void
on_session_notice(AiGuiSession *session, const gchar *text, gpointer user_data)
{
	store_notice(user_data, session, text);
}

static void
on_session_turn_started(AiGuiSession *session, gpointer user_data)
{
	g_signal_emit(user_data, signals[SIGNAL_TURN_STARTED], 0, session);
}

static void
on_session_turn_finished(AiGuiSession *session, gboolean ok, const gchar *message, gpointer user_data)
{
	g_signal_emit(user_data, signals[SIGNAL_TURN_FINISHED], 0, session, ok, message);
}

static void
on_session_agent_finished(AiGuiSession *session, const gchar *agent, gint state, gpointer user_data)
{
	g_signal_emit(user_data, signals[SIGNAL_AGENT_FINISHED], 0, session, agent, state);
}

static void
on_session_builtin(AiGuiSession *session, AiCommandResult *command, gpointer user_data)
{
	g_signal_emit(user_data, signals[SIGNAL_BUILTIN], 0, session, command);
}

static gboolean
on_session_interaction(AiGuiSession *session, AiInteraction *interaction, gpointer user_data)
{
	AiGuiSessionStore *self = user_data;

	return self->interaction != NULL && self->interaction(session, interaction, self->interaction_data);
}

static void store_schedule_wake(AiGuiSessionStore *self);

static void
on_session_lifecycle(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	store_schedule_wake(user_data);
}

static void
entry_connect(StoreEntry *entry)
{
	AiGuiSessionStore *self = entry->store;
	AiGuiSession *session = entry->session;

	g_object_set_data(G_OBJECT(session), "ai-gui-store", self);
	ai_gui_session_set_thread_store(session, self->threads);
	g_signal_connect(session, "save", G_CALLBACK(on_session_save), self);
	g_signal_connect(session, "notice", G_CALLBACK(on_session_notice), self);
	g_signal_connect(session, "turn-started", G_CALLBACK(on_session_turn_started), self);
	g_signal_connect(session, "turn-finished", G_CALLBACK(on_session_turn_finished), self);
	g_signal_connect(session, "agent-finished", G_CALLBACK(on_session_agent_finished), self);
	g_signal_connect(session, "builtin-command", G_CALLBACK(on_session_builtin), self);
	g_signal_connect(session, "notify::lifecycle", G_CALLBACK(on_session_lifecycle), self);
	if (self->interaction != NULL)
		g_signal_connect(session, "interaction", G_CALLBACK(on_session_interaction), self);
	ai_gui_session_set_approval_store(session, self->approvals);
	ai_gui_session_set_model_catalog(session, self->catalog);
	ai_gui_session_set_usage_ledger(session, self->ledger);
	ai_gui_session_set_text_generator(session, self->generator);
}

static void
entry_free(gpointer data)
{
	StoreEntry *entry = data;

	clear_source(&entry->save);
	g_signal_handlers_disconnect_by_data(entry->session, entry->store);
	g_object_set_data(G_OBJECT(entry->session), "ai-gui-store", NULL);
	g_object_unref(entry->session);
	g_free(entry);
}

static StoreEntry *
entry_new(AiGuiSessionStore *self, AiGuiSession *session)
{
	StoreEntry *entry = g_new0(StoreEntry, 1);

	entry->store = self;
	entry->session = g_object_ref(session);
	entry_connect(entry);
	return entry;
}

void
ai_gui_session_store_set_interaction_func(AiGuiSessionStore *self, AiGuiInteractionFunc func, gpointer user_data)
{
	guint i;

	g_return_if_fail(AI_GUI_IS_SESSION_STORE(self));

	for (i = 0; i < self->entries->len; i++)
	{
		StoreEntry *entry = g_ptr_array_index(self->entries, i);

		if (self->interaction == NULL && func != NULL)
			g_signal_connect(entry->session, "interaction", G_CALLBACK(on_session_interaction), self);
		else if (self->interaction != NULL && func == NULL)
			g_signal_handlers_disconnect_by_func(entry->session, G_CALLBACK(on_session_interaction), self);
	}
	self->interaction = func;
	self->interaction_data = user_data;
}

void
ai_gui_session_store_set_services(AiGuiSessionStore *self, AiApprovalStore *approvals, AiModelCatalog *catalog, AiUsageLedger *ledger, AiTextGenerator *generator)
{
	guint i;

	g_return_if_fail(AI_GUI_IS_SESSION_STORE(self));

	g_set_object(&self->approvals, approvals);
	g_set_object(&self->catalog, catalog);
	g_set_object(&self->ledger, ledger);
	g_set_object(&self->generator, generator);
	for (i = 0; i < self->entries->len; i++)
	{
		AiGuiSession *session = ((StoreEntry *)g_ptr_array_index(self->entries, i))->session;

		ai_gui_session_set_approval_store(session, approvals);
		ai_gui_session_set_model_catalog(session, catalog);
		ai_gui_session_set_usage_ledger(session, ledger);
		ai_gui_session_set_text_generator(session, generator);
	}
}

/* ================================================================
 * Snooze
 * ================================================================ */

static gboolean
on_wake(gpointer user_data)
{
	AiGuiSessionStore *self = user_data;
	guint i;

	g_clear_pointer(&self->wake, g_source_unref);
	/* The state follows the clock by itself; the list has to be told. */
	for (i = 0; i < self->entries->len; i++)
	{
		StoreEntry *entry = g_ptr_array_index(self->entries, i);

		if (ai_thread_get_lifecycle_details(ai_gui_session_get_thread(entry->session), NULL, NULL, NULL)
			== AI_THREAD_SNOOZED && ai_gui_session_get_lifecycle(entry->session) != AI_THREAD_SNOOZED)
		{
			g_object_notify(G_OBJECT(entry->session), "pinned");
			g_object_notify(G_OBJECT(entry->session), "lifecycle");
		}
	}
	store_schedule_wake(self);
	return G_SOURCE_REMOVE;
}

static void
store_schedule_wake(AiGuiSessionStore *self)
{
	gint64 now = g_get_real_time();
	gint64 next = 0;
	guint i;

	for (i = 0; i < self->entries->len; i++)
	{
		StoreEntry *entry = g_ptr_array_index(self->entries, i);
		gint64 until = 0;

		if (ai_thread_get_lifecycle_details(ai_gui_session_get_thread(entry->session), NULL, &until, NULL)
			== AI_THREAD_SNOOZED && until > now && (next == 0 || until < next))
			next = until;
	}
	clear_source(&self->wake);
	if (next == 0)
		return;
	self->wake = g_timeout_source_new_seconds((guint)CLAMP((next - now) / G_USEC_PER_SEC + 1, 1, 86400));
	g_source_set_callback(self->wake, on_wake, self, NULL);
	g_source_attach(self->wake, g_main_context_get_thread_default());
}

/* ================================================================
 * Membership
 * ================================================================ */

void
ai_gui_session_store_add(
	AiGuiSessionStore *self,
	AiGuiSession      *session
){
	g_return_if_fail(AI_GUI_IS_SESSION_STORE(self));
	g_return_if_fail(AI_GUI_IS_SESSION(session));

	if (store_entry(self, session, NULL) != NULL)
		return;
	/* Newest first: the sidebar reads top to bottom and a session just
	 * created is the one somebody is about to type into. */
	g_ptr_array_insert(self->entries, 0, entry_new(self, session));
	g_list_model_items_changed(G_LIST_MODEL(self), 0, 0, 1);
	ai_gui_session_store_save(self, session);
}

gboolean
ai_gui_session_store_find(
	AiGuiSessionStore *self,
	AiGuiSession      *session,
	guint             *out_position
){
	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), FALSE);
	return store_entry(self, session, out_position) != NULL;
}

AiGuiSession *
ai_gui_session_store_lookup(AiGuiSessionStore *self, const gchar *id)
{
	guint i;

	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), NULL);

	for (i = 0; i < self->entries->len; i++)
	{
		AiGuiSession *session = ((StoreEntry *)g_ptr_array_index(self->entries, i))->session;

		if (g_strcmp0(ai_gui_session_get_id(session), id) == 0)
			return session;
	}
	return NULL;
}

AiGuiSession *
ai_gui_session_store_get(
	AiGuiSessionStore *self,
	guint              position
){
	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), NULL);

	if (position >= self->entries->len)
		return NULL;
	return ((StoreEntry *)g_ptr_array_index(self->entries, position))->session;
}

guint
ai_gui_session_store_get_n_sessions(AiGuiSessionStore *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), 0);
	return self->entries->len;
}

static void
on_removed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSessionStore) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_thread_store_remove_finish(AI_THREAD_STORE(source), result, &error) &&
		!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
	{
		g_autofree gchar *text = g_strdup_printf(_("The conversation could not be removed: %s"), error->message);

		store_notice(self, NULL, text);
	}
}

static void
on_removed_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) session = user_data;
	AiGuiSessionStore *self = g_object_get_data(G_OBJECT(session), "ai-gui-removing");

	ai_thread_store_save_finish(AI_THREAD_STORE(source), result, NULL);
	ai_thread_store_remove_async(AI_THREAD_STORE(source), ai_gui_session_get_id(session), NULL, on_removed,
		g_object_ref(self));
}

static void
on_removed_closed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSessionStore) self = user_data;
	AiGuiSession *session = AI_GUI_SESSION(source);

	/* A deleted session's loops and goals go with it: nothing it
	 * scheduled may fire later, here or from a resumed ai-tui. */
	ai_gui_session_forget_loops(session);
	if (g_object_get_data(G_OBJECT(session), "ai-gui-removing") == NULL)
		return;
	/* What was said last belongs in the trash as well, and a write that is
	 * still going on must not bring the record back after it was removed. */
	ai_thread_store_save_async(self->threads, ai_gui_session_get_thread(session), NULL, on_removed_saved,
		g_object_ref(session));
}

gboolean
ai_gui_session_store_remove(
	AiGuiSessionStore *self,
	AiGuiSession      *session
){
	g_autoptr(AiGuiSession) hold = g_object_ref(session);
	StoreEntry *entry;
	guint position = 0;
	gboolean on_disk;

	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), FALSE);
	g_return_val_if_fail(AI_GUI_IS_SESSION(session), FALSE);

	entry = store_entry(self, session, &position);
	if (entry == NULL)
		return FALSE;
	on_disk = entry->on_disk;
	if (on_disk)
	{
		g_free(self->removed);
		self->removed = g_strdup(ai_gui_session_get_id(session));
		g_object_set_data_full(G_OBJECT(session), "ai-gui-removing", g_object_ref(self), g_object_unref);
	}
	g_ptr_array_remove_index(self->entries, position);
	g_list_model_items_changed(G_LIST_MODEL(self), position, 1, 0);

	/* Cancelled and ended before it is dropped: a turn in flight would
	 * otherwise go on, and be paid for, with nobody to read it. */
	ai_gui_session_close_async(session, 3000, on_removed_closed, g_object_ref(self));
	return TRUE;
}

static void
restore_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GError *error = NULL;

	if (ai_thread_store_restore(source, data, cancellable, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_restored(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSessionStore) self = user_data;
	g_autoptr(GError) error = NULL;

	if (g_task_propagate_boolean(G_TASK(result), &error))
		store_list(self);
	else
		store_notice(self, NULL, error->message);
}

gboolean
ai_gui_session_store_undo_remove(AiGuiSessionStore *self)
{
	g_autoptr(GTask) task = NULL;

	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), FALSE);

	if (self->removed == NULL)
		return FALSE;
	task = g_task_new(self->threads, self->cancellable, on_restored, g_object_ref(self));
	g_task_set_task_data(task, g_steal_pointer(&self->removed), g_free);
	g_task_run_in_thread(task, restore_thread);
	return TRUE;
}

/* ================================================================
 * Attention
 * ================================================================ */

static guint
attention_rank(AiGuiSession *session)
{
	AiThreadLifecycle lifecycle = ai_gui_session_get_lifecycle(session);

	switch (ai_gui_session_get_state(session))
	{
		case AI_GUI_SESSION_WAITING:
			return 3;
		case AI_GUI_SESSION_FAILED:
			if (ai_gui_session_get_unread(session) && lifecycle != AI_THREAD_ARCHIVED)
				return 2;
			return 0;
		case AI_GUI_SESSION_WORKING:
			return 0;
		case AI_GUI_SESSION_IDLE:
		default:
			/* put away on purpose: it can wait */
			return ai_gui_session_get_unread(session) && lifecycle != AI_THREAD_ARCHIVED &&
				lifecycle != AI_THREAD_SNOOZED ? 1 : 0;
	}
}

AiGuiSession *
ai_gui_session_store_next_waiting(AiGuiSessionStore *self, AiGuiSession *current)
{
	AiGuiSession *best = NULL;
	guint best_rank = 0;
	guint i;

	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), NULL);

	for (i = 0; i < self->entries->len; i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(self, i);
		guint rank = session != current ? attention_rank(session) : 0;

		if (rank == 0 || rank < best_rank)
			continue;
		/* the longest first: whoever asked an hour ago is stuck for one */
		if (rank > best_rank || ai_gui_session_get_updated_at(session) < ai_gui_session_get_updated_at(best))
		{
			best = session;
			best_rank = rank;
		}
	}
	return best;
}

/* ================================================================
 * Reading
 * ================================================================ */

typedef struct
{
	GList      *threads;
	GHashTable *loops;     /* id to "2 loops, next in 4m" */
} Listing;

static void
listing_free(gpointer data)
{
	Listing *listing = data;

	g_list_free_full(listing->threads, g_object_unref);
	g_hash_table_unref(listing->loops);
	g_free(listing);
}

static void
list_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Listing *listing = g_new0(Listing, 1);
	g_auto(GStrv) owners = NULL;
	GError *error = NULL;
	GList *iter;
	guint i;

	listing->loops = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	listing->threads = ai_thread_store_list(source, cancellable, &error);
	if (error != NULL)
	{
		listing_free(listing);
		g_task_return_error(task, error);
		return;
	}
	/* One that says it works, and whose process is gone. */
	for (iter = listing->threads; iter != NULL; iter = iter->next)
	{
		g_autoptr(AiThreadRecord) record = ai_thread_record_new_for_thread(iter->data);
		g_autoptr(AiThreadRecord) seen = NULL;

		if (ai_thread_record_get_state(record) != AI_THREAD_STATE_WORKING &&
			ai_thread_record_get_state(record) != AI_THREAD_STATE_QUEUED)
			continue;
		seen = ai_thread_peek(ai_thread_store_get_directory(source), ai_thread_get_id(iter->data), g_get_real_time(), NULL);
		if (seen != NULL && ai_thread_record_get_state(seen) != ai_thread_record_get_state(record))
			g_set_object((AiThread **)&iter->data, ai_thread_record_get_thread(seen));
	}
	/* What has to run although nobody looks at it. */
	owners = ai_loop_store_list_owners(NULL);
	for (i = 0; owners != NULL && owners[i] != NULL; i++)
	{
		gchar *summary = ai_loop_store_dup_summary(NULL, owners[i], g_get_real_time());

		if (summary != NULL)
			g_hash_table_insert(listing->loops, g_strdup(owners[i]), summary);
	}
	g_task_return_pointer(task, listing, listing_free);
}

static gint
compare_entries(gconstpointer a, gconstpointer b)
{
	const StoreEntry *first = *(StoreEntry * const *)a;
	const StoreEntry *second = *(StoreEntry * const *)b;

	return ai_thread_compare(ai_gui_session_get_thread(first->session),
		ai_gui_session_get_thread(second->session), g_get_real_time());
}

static void
on_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSessionStore) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) fresh = g_ptr_array_new();
	g_autoptr(GHashTable) present = NULL;
	Listing *listing = g_task_propagate_pointer(G_TASK(result), &error);
	GList *iter;
	guint i;

	self->listing = FALSE;
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (listing == NULL)
		store_notice(self, NULL, error->message);
	present = g_hash_table_new(g_str_hash, g_str_equal);
	for (iter = listing != NULL ? listing->threads : NULL; iter != NULL; iter = iter->next)
	{
		AiGuiSession *session = ai_gui_session_store_lookup(self, ai_thread_get_id(iter->data));
		StoreEntry *entry;

		g_hash_table_add(present, (gpointer)ai_thread_get_id(iter->data));
		if (session == NULL)
		{
			session = ai_gui_session_new_for_thread(iter->data, self->options);
			entry = entry_new(self, session);
			entry->on_disk = TRUE;
			g_ptr_array_add(fresh, entry);
			g_object_unref(session);
			continue;
		}
		entry = store_entry(self, session, NULL);
		entry->on_disk = TRUE;
		/* An open one merges when it is saved; one that is about to be
		 * written here knows better than the disk. */
		if (!ai_gui_session_get_open(session) && entry->save == NULL &&
			ai_thread_get_updated(iter->data) != ai_thread_get_updated(ai_gui_session_get_thread(session)))
			ai_gui_session_take_thread(session, iter->data);
	}
	/* Removed elsewhere, and not open here. */
	for (i = self->entries->len; listing != NULL && i > 0; i--)
	{
		StoreEntry *entry = g_ptr_array_index(self->entries, i - 1);

		if (!entry->on_disk || ai_gui_session_get_open(entry->session) || entry->save != NULL ||
			g_hash_table_contains(present, ai_gui_session_get_id(entry->session)))
			continue;
		g_ptr_array_remove_index(self->entries, i - 1);
		g_list_model_items_changed(G_LIST_MODEL(self), i - 1, 1, 0);
	}
	if (fresh->len > 0)
	{
		guint at = self->entries->len;

		g_ptr_array_sort(fresh, compare_entries);
		for (i = 0; i < fresh->len; i++)
			g_ptr_array_add(self->entries, g_ptr_array_index(fresh, i));
		g_list_model_items_changed(G_LIST_MODEL(self), at, 0, fresh->len);
	}
	store_schedule_wake(self);
	if (listing != NULL && !self->loaded)
	{
		for (i = 0; i < self->entries->len; i++)
		{
			AiGuiSession *session = ai_gui_session_store_get(self, i);

			if (g_hash_table_contains(listing->loops, ai_gui_session_get_id(session)))
				ai_gui_session_open_async(session, self->threads, NULL, NULL, NULL);
		}
	}
	if (!self->loaded)
	{
		self->loaded = TRUE;
		g_signal_emit(self, signals[SIGNAL_LOADED], 0, self->entries->len);
	}
	g_clear_pointer(&listing, listing_free);
	if (self->list_again)
	{
		self->list_again = FALSE;
		store_list(self);
	}
}

static void
store_list(AiGuiSessionStore *self)
{
	g_autoptr(GTask) task = NULL;

	if (self->listing)
	{
		self->list_again = TRUE;
		return;
	}
	self->listing = TRUE;
	task = g_task_new(self->threads, self->cancellable, on_listed, g_object_ref(self));
	g_task_run_in_thread(task, list_thread);
}

static gboolean
on_relist_due(gpointer user_data)
{
	AiGuiSessionStore *self = user_data;

	g_clear_pointer(&self->relist, g_source_unref);
	store_list(self);
	return G_SOURCE_REMOVE;
}

static void
on_thread_changed(AiThreadStore *threads, const gchar *id, gpointer user_data)
{
	AiGuiSessionStore *self = user_data;
	AiGuiSession *session = ai_gui_session_store_lookup(self, id);

	if (session != NULL)
		ai_gui_session_follow(session);
	/* our own writes, mostly */
	if (self->relist != NULL || (session != NULL && ai_gui_session_get_open(session)))
		return;
	self->relist = g_timeout_source_new(STORE_RELIST_DELAY_MS);
	g_source_set_callback(self->relist, on_relist_due, self, NULL);
	g_source_attach(self->relist, g_main_context_get_thread_default());
}

static void
on_thread_split(AiThreadStore *threads, AiThread *thread, const gchar *old_id, gpointer user_data)
{
	AiGuiSessionStore *self = user_data;

	store_notice(self, ai_gui_session_store_lookup(self, ai_thread_get_id(thread)),
		_("Another program changed this conversation in a way that cannot be joined with what was done here. "
		"Both are kept: this one is a conversation of its own now."));
	store_list(self);
}

static void
on_imported(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSessionStore) self = user_data;
	g_autoptr(GError) error = NULL;
	gint n = ai_thread_store_import_gui_sessions_finish(AI_THREAD_STORE(source), result, &error);

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (n < 0 && error != NULL)
		g_debug("ai-gui: sessions of an older version: %s", error->message);
	store_list(self);
}

void
ai_gui_session_store_load(
	AiGuiSessionStore  *self,
	const AiGuiOptions *options
){
	g_autoptr(GError) error = NULL;

	g_return_if_fail(AI_GUI_IS_SESSION_STORE(self));
	g_return_if_fail(options != NULL);

	g_clear_pointer(&self->options, ai_gui_options_free);
	self->options = ai_gui_options_new_conversation(options);
	if (!ai_thread_store_watch(self->threads, &error))
		g_debug("ai-gui: changes by other programs are not seen: %s", error->message);
	ai_thread_store_import_gui_sessions_async(self->threads, NULL, self->cancellable, on_imported,
		g_object_ref(self));
}

AiThreadStore *
ai_gui_session_store_get_threads(AiGuiSessionStore *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), NULL);
	return self->threads;
}

AiThreadIndex *
ai_gui_session_store_get_index(AiGuiSessionStore *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), NULL);

	if (self->index == NULL)
		self->index = ai_thread_index_new(self->threads, NULL);
	return self->index;
}

/* ================================================================
 * Leaving
 * ================================================================ */

static void
close_one_less(AiGuiSessionStore *self)
{
	if (--self->n_closing > 0)
		return;
	{
		g_autoptr(GTask) task = g_steal_pointer(&self->closing);

		g_task_return_boolean(task, TRUE);
	}
}

static void
on_closed_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSessionStore) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_thread_store_save_finish(AI_THREAD_STORE(source), result, &error))
		g_message("ai-gui: a conversation was not saved: %s", error->message);
	close_one_less(self);
}

static void
on_session_closed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSessionStore) self = user_data;
	AiGuiSession *session = AI_GUI_SESSION(source);
	StoreEntry *entry = store_entry(self, session, NULL);

	if (entry == NULL || (!entry->on_disk && session_is_blank(session)))
	{
		close_one_less(self);
		return;
	}
	clear_source(&entry->save);
	ai_thread_store_save_async(self->threads, ai_gui_session_get_thread(session), NULL, on_closed_saved,
		g_object_ref(self));
}

void
ai_gui_session_store_close_async(AiGuiSessionStore *self, guint timeout_ms, GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GPtrArray) ending = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	g_return_if_fail(AI_GUI_IS_SESSION_STORE(self));
	g_return_if_fail(self->closing == NULL);

	g_cancellable_cancel(self->cancellable);
	clear_source(&self->relist);
	clear_source(&self->wake);
	self->closing = g_task_new(self, NULL, callback, user_data);
	for (i = 0; i < self->entries->len; i++)
	{
		StoreEntry *entry = g_ptr_array_index(self->entries, i);

		if (ai_gui_session_get_open(entry->session) || entry->save != NULL)
			g_ptr_array_add(ending, g_object_ref(entry->session));
	}
	/* one for ourselves, so that it is not over before all have begun */
	self->n_closing = ending->len + 1;
	for (i = 0; i < ending->len; i++)
		ai_gui_session_close_async(g_ptr_array_index(ending, i), timeout_ms, on_session_closed,
			g_object_ref(self));
	close_one_less(self);
}

gboolean
ai_gui_session_store_close_finish(AiGuiSessionStore *self, GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

guint
ai_gui_session_store_get_n_closing(AiGuiSessionStore *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(self), 0);
	return self->n_closing;
}

/* ================================================================
 * GObject boilerplate
 * ================================================================ */

AiGuiSessionStore *
ai_gui_session_store_new(const gchar *directory)
{
	AiGuiSessionStore *self = g_object_new(AI_GUI_TYPE_SESSION_STORE, NULL);

	self->threads = ai_thread_store_new(directory);
	g_signal_connect(self->threads, "thread-changed", G_CALLBACK(on_thread_changed), self);
	g_signal_connect(self->threads, "thread-split", G_CALLBACK(on_thread_split), self);
	return self;
}

static void
ai_gui_session_store_dispose(GObject *object)
{
	AiGuiSessionStore *self = AI_GUI_SESSION_STORE(object);

	g_cancellable_cancel(self->cancellable);
	clear_source(&self->relist);
	clear_source(&self->wake);
	g_ptr_array_set_size(self->entries, 0);
	if (self->threads != NULL)
		g_signal_handlers_disconnect_by_data(self->threads, self);
	g_clear_object(&self->index);
	g_clear_object(&self->threads);
	g_clear_object(&self->approvals);
	g_clear_object(&self->catalog);
	g_clear_object(&self->ledger);
	g_clear_object(&self->generator);

	G_OBJECT_CLASS(ai_gui_session_store_parent_class)->dispose(object);
}

static void
ai_gui_session_store_finalize(GObject *object)
{
	AiGuiSessionStore *self = AI_GUI_SESSION_STORE(object);

	g_clear_pointer(&self->entries, g_ptr_array_unref);
	g_clear_pointer(&self->options, ai_gui_options_free);
	g_clear_object(&self->cancellable);
	g_free(self->removed);

	G_OBJECT_CLASS(ai_gui_session_store_parent_class)->finalize(object);
}

static void
ai_gui_session_store_class_init(AiGuiSessionStoreClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GType type = G_TYPE_FROM_CLASS(klass);

	object_class->dispose = ai_gui_session_store_dispose;
	object_class->finalize = ai_gui_session_store_finalize;

	signals[SIGNAL_LOADED] = g_signal_new("loaded", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_UINT);
	signals[SIGNAL_NOTICE] = g_signal_new("notice", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 2, AI_GUI_TYPE_SESSION, G_TYPE_STRING);
	signals[SIGNAL_TURN_STARTED] = g_signal_new("turn-started", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, AI_GUI_TYPE_SESSION);
	signals[SIGNAL_TURN_FINISHED] = g_signal_new("turn-finished", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 3, AI_GUI_TYPE_SESSION, G_TYPE_BOOLEAN, G_TYPE_STRING);
	signals[SIGNAL_AGENT_FINISHED] = g_signal_new("agent-finished", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 3, AI_GUI_TYPE_SESSION, G_TYPE_STRING, G_TYPE_INT);
	signals[SIGNAL_BUILTIN] = g_signal_new("builtin-command", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 2, AI_GUI_TYPE_SESSION, AI_TYPE_COMMAND_RESULT);
}

static void
ai_gui_session_store_init(AiGuiSessionStore *self)
{
	self->entries = g_ptr_array_new_with_free_func(entry_free);
	self->cancellable = g_cancellable_new();
}
