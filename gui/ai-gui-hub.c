/*
 * ai-gui-hub.c - What all windows of one ai-gui share
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <glib/gstdio.h>

#include "ai-gui-hub.h"

#define HUB_SETTINGS_DELAY_MS (800)
/* The longest one session may take to end when the application does. */
#define HUB_CLOSE_TIMEOUT_MS  (5000)

struct _AiGuiHub
{
	GObject parent_instance;

	AiGuiOptions            *options;
	AiConfig                *config;
	AiGuiSettings           *settings;
	AiGuiSessionStore       *store;
	AiApprovalStore         *approvals;
	AiModelCatalog          *catalog;
	AiUsageLedger           *ledger;
	AiTextGenerator         *generator;
	AiNotifier              *notifier;
	AiProviderHealthMonitor *health;
	AiGuiSession            *focused;
	GHashTable              *waiting;       /* sessions that were said to wait */
	GSource                 *settings_due;
	GCancellable            *cancellable;
	gboolean                 down;
};

G_DEFINE_FINAL_TYPE(AiGuiHub, ai_gui_hub, G_TYPE_OBJECT)

enum
{
	SIGNAL_CONFIG_CHANGED,
	SIGNAL_SETTINGS_CHANGED,
	SIGNAL_OPEN_SESSION,
	SIGNAL_ATTENTION,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ================================================================
 * Questions
 * ================================================================ */

/* gui/ai-gui-waiting.h, when it was linked in: the one queue of
 * everything that waits for an answer. */
gpointer ai_gui_waiting_get_default(void) __attribute__((weak));
void ai_gui_waiting_watch(gpointer waiting, AiInteractive *source, GObject *owner) __attribute__((weak));

static void
on_open_changed(AiGuiSession *session, GParamSpec *pspec, gpointer user_data)
{
	if (!ai_gui_session_get_open(session) || ai_gui_waiting_get_default == NULL || ai_gui_waiting_watch == NULL)
		return;
	/* before the first turn: that is when an agent is told it may ask */
	ai_gui_session_note_interactions(session);
	ai_gui_waiting_watch(ai_gui_waiting_get_default(),
		AI_INTERACTIVE(ai_gui_session_get_conversation(session)), G_OBJECT(session));
}

/* ================================================================
 * Notifications
 * ================================================================ */

static void
hub_configure_notifier(AiGuiHub *self)
{
	ai_notifier_configure(self->notifier, self->config);
	g_object_set(self->notifier, "app-name", "ai-gui", NULL);
}

static void
on_notification_opened(AiNotifier *notifier, const gchar *key, gpointer user_data)
{
	AiGuiHub *self = user_data;
	AiGuiSession *session = key != NULL && *key != '\0' ? ai_gui_session_store_lookup(self->store, key) : NULL;

	/* about several: the one that waits longest */
	if (session == NULL)
		session = ai_gui_session_store_next_waiting(self->store, NULL);
	g_signal_emit(self, signals[SIGNAL_OPEN_SESSION], 0, session);
}

static void
hub_check_waiting(AiGuiHub *self, AiGuiSession *session)
{
	gboolean waits = ai_gui_session_get_state(session) == AI_GUI_SESSION_WAITING;
	gboolean known = g_hash_table_contains(self->waiting, session);

	if (waits == known)
		return;
	if (waits)
	{
		const gchar *what = ai_gui_session_get_activity(session);

		g_hash_table_add(self->waiting, g_object_ref(session));
		ai_notifier_notify(self->notifier, AI_NOTIFY_KIND_NEEDS_YOU, ai_gui_session_get_id(session),
			ai_gui_session_get_title(session), what, g_get_real_time());
	}
	else
	{
		/* answered here: nothing to be told about any more */
		ai_notifier_withdraw(self->notifier, ai_gui_session_get_id(session));
		g_hash_table_remove(self->waiting, session);
	}
	g_signal_emit(self, signals[SIGNAL_ATTENTION], 0);
}

static void
on_state_changed(AiGuiSession *session, GParamSpec *pspec, gpointer user_data)
{
	hub_check_waiting(user_data, session);
}

static void
on_sessions_changed(GListModel *store, guint position, guint removed, guint added, gpointer user_data)
{
	AiGuiHub *self = user_data;
	guint i;

	for (i = position; i < position + added; i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(self->store, i);

		g_signal_handlers_disconnect_by_func(session, G_CALLBACK(on_state_changed), self);
		g_signal_connect_object(session, "notify::state", G_CALLBACK(on_state_changed), self, 0);
		g_signal_handlers_disconnect_by_func(session, G_CALLBACK(on_open_changed), self);
		g_signal_connect_object(session, "notify::open", G_CALLBACK(on_open_changed), self, 0);
		on_open_changed(session, NULL, self);
	}
	if (removed > 0)
	{
		GHashTableIter iter;
		gpointer session;
		gboolean gone = FALSE;

		g_hash_table_iter_init(&iter, self->waiting);
		while (g_hash_table_iter_next(&iter, &session, NULL))
		{
			if (ai_gui_session_store_find(self->store, session, NULL))
				continue;
			ai_notifier_withdraw(self->notifier, ai_gui_session_get_id(session));
			g_hash_table_iter_remove(&iter);
			gone = TRUE;
		}
		if (gone)
			g_signal_emit(self, signals[SIGNAL_ATTENTION], 0);
	}
}

static void
on_turn_finished(AiGuiSessionStore *store, AiGuiSession *session, gboolean ok, const gchar *message, gpointer user_data)
{
	AiGuiHub *self = user_data;

	/* It is on screen and the window in front: that was the telling. */
	if (session == self->focused)
	{
		ai_gui_session_mark_seen(session);
		return;
	}
	/* stopped by the person: no news */
	if (!ok && message == NULL)
		return;
	/* more is to come: the last one says it */
	if (ok && ai_gui_session_get_queued(session) > 0)
		return;
	ai_notifier_notify(self->notifier, ok ? AI_NOTIFY_KIND_FINISHED : AI_NOTIFY_KIND_FAILED,
		ai_gui_session_get_id(session), ai_gui_session_get_title(session),
		ok ? ai_gui_session_get_field(session, "preview") : message, g_get_real_time());
}

void
ai_gui_hub_set_focused(AiGuiHub *self, AiGuiSession *session)
{
	g_return_if_fail(AI_GUI_IS_HUB(self));

	if (self->down)
		return;
	g_set_object(&self->focused, session);
	g_object_set(self->notifier, "focused-key", session != NULL ? ai_gui_session_get_id(session) : NULL, NULL);
	if (session != NULL)
	{
		ai_gui_session_mark_seen(session);
		ai_notifier_withdraw(self->notifier, ai_gui_session_get_id(session));
	}
}

guint
ai_gui_hub_get_n_waiting(AiGuiHub *self)
{
	g_return_val_if_fail(AI_GUI_IS_HUB(self), 0);
	return g_hash_table_size(self->waiting);
}

/* ================================================================
 * config.yaml
 * ================================================================ */

static void
generator_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GError *error = NULL;
	AiTextGenerator *generator = ai_text_generator_new_from_config(NULL, &error);

	if (generator != NULL)
		g_task_return_pointer(task, generator, g_object_unref);
	else
		g_task_return_error(task, error);
}

static void
on_generator(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiHub) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiTextGenerator) generator = g_task_propagate_pointer(G_TASK(result), &error);

	if (self->down)
		return;
	if (generator == NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;
		/* worth saying, and titles are worked out here meanwhile */
		g_signal_emit_by_name(self->store, "notice", NULL, error->message);
		generator = ai_text_generator_new(NULL);
	}
	g_set_object(&self->generator, generator);
	ai_gui_session_store_set_services(self->store, self->approvals, self->catalog, self->ledger, self->generator);
}

static void
hub_make_generator(AiGuiHub *self)
{
	g_autoptr(GTask) task = g_task_new(NULL, self->cancellable, on_generator, g_object_ref(self));

	g_task_run_in_thread(task, generator_thread);
}

static void
config_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_task_return_pointer(task, ai_config_new(), g_object_unref);
}

static void
on_config_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiHub) self = user_data;
	g_autoptr(AiConfig) config = g_task_propagate_pointer(G_TASK(result), NULL);
	guint i;

	if (config == NULL || self->down)
		return;
	g_set_object(&self->config, config);
	hub_configure_notifier(self);
	hub_make_generator(self);
	for (i = 0; i < ai_gui_session_store_get_n_sessions(self->store); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(self->store, i);

		if (ai_gui_session_get_open(session))
			ai_conversation_apply_config(ai_gui_session_get_conversation(session), config);
	}
	g_signal_emit(self, signals[SIGNAL_CONFIG_CHANGED], 0);
}

void
ai_gui_hub_reload_config(AiGuiHub *self)
{
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(AI_GUI_IS_HUB(self));
	task = g_task_new(NULL, self->cancellable, on_config_read, g_object_ref(self));
	g_task_run_in_thread(task, config_thread);
}

/*
 * Saves are made on workers, and two of them would finish in any order: the
 * first of two quick choices could be the one that stays. Each takes a number
 * on the main loop and waits for those before it. They cannot wait for one
 * that never comes: none of these tasks is cancellable, and the pool starts
 * them in order.
 */
static GMutex turn_lock;
static GCond  turn_cond;
static guint  turn_next;
static guint  turn_now;

static guint
turn_take(void)
{
	guint turn;

	g_mutex_lock(&turn_lock);
	turn = turn_next++;
	g_mutex_unlock(&turn_lock);
	return turn;
}

static void
turn_wait(guint turn)
{
	g_mutex_lock(&turn_lock);
	while (turn_now != turn)
		g_cond_wait(&turn_cond, &turn_lock);
	g_mutex_unlock(&turn_lock);
}

static void
turn_done(void)
{
	g_mutex_lock(&turn_lock);
	turn_now++;
	g_cond_broadcast(&turn_cond);
	g_mutex_unlock(&turn_lock);
}

typedef struct
{
	gboolean  shared;
	gchar    *name;      /* of a list, or NULL */
	gchar   **values;
	guint  turn;
} SaveJob;

static void
save_job_free(gpointer data)
{
	SaveJob *job = data;

	g_free(job->name);
	g_strfreev(job->values);
	g_free(job);
}

static void
save_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	SaveJob *job = data;
	g_autoptr(AiConfig) config = ai_config_new_empty();
	const gchar *app = job->shared ? NULL : "ai-gui";
	GError *error = NULL;
	gboolean ok;

	turn_wait(job->turn);
	ok = job->name != NULL
		? ai_config_save_setting_list(config, app, job->name, (const gchar * const *)job->values, &error)
		: ai_config_save_settings(config, app, (const gchar * const *)job->values, &error);
	turn_done();

	if (ok)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiGuiHub *self = AI_GUI_HUB(source);
	g_autoptr(GTask) outer = user_data;
	GError *error = NULL;

	if (g_task_propagate_boolean(G_TASK(result), &error))
	{
		ai_gui_hub_reload_config(self);
		g_task_return_boolean(outer, TRUE);
	}
	else
		g_task_return_error(outer, error);
}

static void
hub_save(AiGuiHub *self, SaveJob *job, GAsyncReadyCallback callback, gpointer user_data)
{
	GTask *outer = g_task_new(self, NULL, callback, user_data);
	g_autoptr(GTask) task = g_task_new(self, NULL, on_saved, outer);

	job->turn = turn_take();
	g_task_set_task_data(task, job, save_job_free);
	g_task_run_in_thread(task, save_thread);
}

void
ai_gui_hub_save_settings_async(AiGuiHub *self, gboolean shared, const gchar * const *settings, GAsyncReadyCallback callback, gpointer user_data)
{
	SaveJob *job;

	g_return_if_fail(AI_GUI_IS_HUB(self));

	job = g_new0(SaveJob, 1);
	job->shared = shared;
	job->values = g_strdupv((gchar **)settings);
	hub_save(self, job, callback, user_data);
}

void
ai_gui_hub_save_setting_list_async(AiGuiHub *self, gboolean shared, const gchar *name, const gchar * const *items, GAsyncReadyCallback callback, gpointer user_data)
{
	SaveJob *job;

	g_return_if_fail(AI_GUI_IS_HUB(self));
	g_return_if_fail(name != NULL);

	job = g_new0(SaveJob, 1);
	job->shared = shared;
	job->name = g_strdup(name);
	job->values = g_strdupv((gchar **)items);
	hub_save(self, job, callback, user_data);
}

gboolean
ai_gui_hub_save_settings_finish(AiGuiHub *self, GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ================================================================
 * The window's own settings
 * ================================================================ */

typedef struct
{
	gchar *path;
	gchar *text;
	guint  turn;
} SettingsWrite;

static void
settings_write_free(gpointer data)
{
	SettingsWrite *job = data;

	g_free(job->path);
	g_free(job->text);
	g_free(job);
}

static void
settings_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	SettingsWrite *job = data;
	g_autofree gchar *parent = g_path_get_dirname(job->path);
	GError *error = NULL;
	gboolean ok;

	turn_wait(job->turn);
	g_mkdir_with_parents(parent, 0700);
	ok = g_file_set_contents_full(job->path, job->text, -1,
		G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, &error);
	turn_done();
	if (ok)
		g_task_return_boolean(task, TRUE);
	else
	{
		/* a directory that takes no write is the machine, not a bug here,
		 * and only this choice does not survive the next start */
		g_debug("ai-gui: settings not saved: %s", error->message);
		g_task_return_error(task, error);
	}
}

static void
hub_write_settings(AiGuiHub *self, GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(NULL, NULL, callback, user_data);
	SettingsWrite *job = g_new0(SettingsWrite, 1);

	job->path = ai_gui_settings_dup_path(NULL);
	job->text = ai_gui_settings_to_data(self->settings);
	job->turn = turn_take();
	g_task_set_task_data(task, job, settings_write_free);
	g_task_run_in_thread(task, settings_thread);
}

static gboolean
on_settings_due(gpointer user_data)
{
	AiGuiHub *self = user_data;

	g_clear_pointer(&self->settings_due, g_source_unref);
	hub_write_settings(self, NULL, NULL);
	return G_SOURCE_REMOVE;
}

/* Those of them that the sessions follow. */
static void
hub_apply_settings(AiGuiHub *self)
{
	guint i;

	ai_view_text_block_set_semantic_highlight(self->settings->semantic_colours);
	ai_gui_session_set_keep_process(NULL, self->settings->keep_process);
	for (i = 0; i < ai_gui_session_store_get_n_sessions(self->store); i++)
		ai_gui_session_set_keep_process(ai_gui_session_store_get(self->store, i), self->settings->keep_process);
}

void
ai_gui_hub_settings_changed(AiGuiHub *self)
{
	g_return_if_fail(AI_GUI_IS_HUB(self));

	hub_apply_settings(self);

	g_signal_emit(self, signals[SIGNAL_SETTINGS_CHANGED], 0);
	if (self->settings_due != NULL || self->down)
		return;
	self->settings_due = g_timeout_source_new(HUB_SETTINGS_DELAY_MS);
	g_source_set_callback(self->settings_due, on_settings_due, self, NULL);
	g_source_attach(self->settings_due, g_main_context_get_thread_default());
}

/* ================================================================
 * Start and end
 * ================================================================ */

static void
on_catalog_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiHub) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_model_catalog_load_finish(AI_MODEL_CATALOG(source), result, &error) && !self->down &&
		!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_signal_emit_by_name(self->store, "notice", NULL, error->message);
}

void
ai_gui_hub_start(AiGuiHub *self)
{
	g_return_if_fail(AI_GUI_IS_HUB(self));

	ai_gui_session_store_set_services(self->store, self->approvals, self->catalog, self->ledger, self->generator);
	ai_gui_session_store_load(self->store, self->options);
	ai_model_catalog_load_async(self->catalog, self->cancellable, on_catalog_loaded, g_object_ref(self));
	hub_make_generator(self);
}

static void
on_settings_written(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) outer = user_data;

	g_task_return_boolean(outer, TRUE);
}

static void
on_store_closed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GTask *outer = user_data;

	hub_write_settings(g_task_get_source_object(outer), on_settings_written, outer);
}

void
ai_gui_hub_shutdown_async(AiGuiHub *self, GAsyncReadyCallback callback, gpointer user_data)
{
	GTask *outer;

	g_return_if_fail(AI_GUI_IS_HUB(self));
	g_return_if_fail(!self->down);

	self->down = TRUE;
	g_cancellable_cancel(self->cancellable);
	if (self->settings_due != NULL)
	{
		g_source_destroy(self->settings_due);
		g_clear_pointer(&self->settings_due, g_source_unref);
	}
	outer = g_task_new(self, NULL, callback, user_data);
	ai_gui_session_store_close_async(self->store, HUB_CLOSE_TIMEOUT_MS, on_store_closed, outer);
}

gboolean
ai_gui_hub_shutdown_finish(AiGuiHub *self, GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ================================================================
 * Getters
 * ================================================================ */

const AiGuiOptions *
ai_gui_hub_get_options(AiGuiHub *self)
{
	return self->options;
}

AiConfig *
ai_gui_hub_get_config(AiGuiHub *self)
{
	return self->config;
}

AiGuiSettings *
ai_gui_hub_get_settings(AiGuiHub *self)
{
	return self->settings;
}

AiGuiSessionStore *
ai_gui_hub_get_store(AiGuiHub *self)
{
	return self->store;
}

AiApprovalStore *
ai_gui_hub_get_approvals(AiGuiHub *self)
{
	return self->approvals;
}

AiModelCatalog *
ai_gui_hub_get_catalog(AiGuiHub *self)
{
	return self->catalog;
}

AiUsageLedger *
ai_gui_hub_get_ledger(AiGuiHub *self)
{
	return self->ledger;
}

AiNotifier *
ai_gui_hub_get_notifier(AiGuiHub *self)
{
	return self->notifier;
}

AiTextGenerator *
ai_gui_hub_get_text_generator(AiGuiHub *self)
{
	return self->generator;
}

AiProviderHealthMonitor *
ai_gui_hub_get_health(AiGuiHub *self)
{
	if (self->health == NULL)
		self->health = ai_provider_health_monitor_new(self->config);
	return self->health;
}

AiGuiHub *
ai_gui_hub_new(const AiGuiOptions *options)
{
	AiGuiHub *self;

	g_return_val_if_fail(options != NULL, NULL);

	self = g_object_new(AI_GUI_TYPE_HUB, NULL);
	self->options = ai_gui_options_copy(options);
	return self;
}

static void
ai_gui_hub_dispose(GObject *object)
{
	AiGuiHub *self = AI_GUI_HUB(object);

	self->down = TRUE;
	g_cancellable_cancel(self->cancellable);
	if (self->settings_due != NULL)
	{
		g_source_destroy(self->settings_due);
		g_clear_pointer(&self->settings_due, g_source_unref);
	}
	if (self->store != NULL)
		g_signal_handlers_disconnect_by_data(self->store, self);
	if (self->notifier != NULL)
		g_signal_handlers_disconnect_by_data(self->notifier, self);
	g_hash_table_remove_all(self->waiting);
	g_clear_object(&self->focused);
	g_clear_object(&self->health);
	g_clear_object(&self->store);
	g_clear_object(&self->approvals);
	g_clear_object(&self->catalog);
	g_clear_object(&self->ledger);
	g_clear_object(&self->generator);
	g_clear_object(&self->notifier);
	g_clear_object(&self->config);
	G_OBJECT_CLASS(ai_gui_hub_parent_class)->dispose(object);
}

static void
ai_gui_hub_finalize(GObject *object)
{
	AiGuiHub *self = AI_GUI_HUB(object);

	g_hash_table_unref(self->waiting);
	g_clear_object(&self->cancellable);
	g_clear_pointer(&self->settings, ai_gui_settings_free);
	g_clear_pointer(&self->options, ai_gui_options_free);
	G_OBJECT_CLASS(ai_gui_hub_parent_class)->finalize(object);
}

static void
ai_gui_hub_class_init(AiGuiHubClass *klass)
{
	GType type = G_TYPE_FROM_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_hub_dispose;
	G_OBJECT_CLASS(klass)->finalize = ai_gui_hub_finalize;
	signals[SIGNAL_CONFIG_CHANGED] = g_signal_new("config-changed", type, G_SIGNAL_RUN_LAST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 0);
	signals[SIGNAL_SETTINGS_CHANGED] = g_signal_new("settings-changed", type, G_SIGNAL_RUN_LAST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 0);
	signals[SIGNAL_OPEN_SESSION] = g_signal_new("open-session", type, G_SIGNAL_RUN_LAST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 1, AI_GUI_TYPE_SESSION);
	signals[SIGNAL_ATTENTION] = g_signal_new("attention", type, G_SIGNAL_RUN_LAST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_gui_hub_init(AiGuiHub *self)
{
	self->cancellable = g_cancellable_new();
	self->waiting = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
	self->config = ai_config_new();
	self->settings = ai_gui_settings_load(NULL);
	self->store = ai_gui_session_store_new(NULL);
	self->approvals = ai_approval_store_new(NULL);
	self->catalog = ai_model_catalog_new();
	self->ledger = ai_usage_ledger_new(NULL);
	self->generator = ai_text_generator_new(NULL);
	self->notifier = ai_notifier_new();
	hub_configure_notifier(self);
	hub_apply_settings(self);
	g_signal_connect(self->notifier, "activated", G_CALLBACK(on_notification_opened), self);
	g_signal_connect(self->store, "items-changed", G_CALLBACK(on_sessions_changed), self);
	g_signal_connect(self->store, "turn-finished", G_CALLBACK(on_turn_finished), self);
}
