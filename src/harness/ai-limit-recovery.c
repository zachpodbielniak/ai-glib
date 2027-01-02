/*
 * ai-limit-recovery.c - Going on when a usage limit is over
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One conversation that stopped because the account's usage limit was
 * reached, and what was decided about it.  Nothing goes on by itself: it is
 * offered, somebody accepts, and then it happens once.
 *
 * The decision outlives the program, so it is in a file, one per
 * conversation.  Files are read and written on a worker thread; the loop
 * only ever hands it a finished text.  Going on is claimed in that file
 * under a lock first, so two programs that have the conversation open do
 * not both send.
 */

#include "config.h"

#include <string.h>

#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-session-limit.h"
#include "harness/ai-limit-recovery.h"
#include "harness/ai-loop.h"
#include "store/ai-store-private.h"

#define RECOVERY_FILE_MAX   (64 * 1024)
#define RECOVERY_VERSION    1
/* Past the minute the limit ends at, and not everybody in the same second. */
#define RECOVERY_MARGIN_SEC 60
#define RECOVERY_JITTER_SEC 120
#define RECOVERY_RETRY_US   ((gint64)60 * G_USEC_PER_SEC)
#define RECOVERY_CHECK_US   ((gint64)2 * 60 * G_USEC_PER_SEC)
#define RECOVERY_AGAIN_US   ((gint64)10 * 60 * G_USEC_PER_SEC)
/* Later than this nobody expects it any more, and it is offered again. */
#define RECOVERY_LATE_US    ((gint64)12 * 60 * 60 * G_USEC_PER_SEC)
#define RECOVERY_CHECKS_MAX 12

static const gchar RESUME_PROMPT[] =
	"The usage limit that stopped the last turn is over. Continue where you left off.";

struct _AiLimitRecovery
{
	GObject               parent_instance;
	gchar                *path;
	AiLimitRecoveryState  state;
	gchar                *token;		/* which limit this is about */
	gchar                *provider;
	gint64                reset_us;
	gint64                resume_us;
	gint64                check_since_us;
	guint                 checks;
	GSource              *source;

	/* The one writer: what is being written, and what to write after it. */
	gboolean              writing;
	gchar                *next_text;
	gboolean              claiming;
	GError               *write_error;
	GList                *flushes;		/* GTask */
};

enum { PROP_0, PROP_STATE, N_PROPS };
enum { SIGNAL_CHANGED, SIGNAL_SHOULD_WAIT, SIGNAL_CHECK, SIGNAL_RESUME, N_SIGNALS };

static GParamSpec *properties[N_PROPS];
static guint       signals[N_SIGNALS];

/**
 * AiLimitRecovery:
 *
 * Goes on once after a usage limit, when somebody said so.
 */
G_DEFINE_FINAL_TYPE(AiLimitRecovery, ai_limit_recovery, G_TYPE_OBJECT)

GType
ai_limit_recovery_state_get_type(void)
{
	static gsize type_id = 0;

	if (g_once_init_enter(&type_id))
	{
		static const GEnumValue values[] = {
			{ AI_LIMIT_RECOVERY_NONE, "AI_LIMIT_RECOVERY_NONE", "none" },
			{ AI_LIMIT_RECOVERY_OFFERED, "AI_LIMIT_RECOVERY_OFFERED", "offered" },
			{ AI_LIMIT_RECOVERY_WAITING, "AI_LIMIT_RECOVERY_WAITING", "waiting" },
			{ AI_LIMIT_RECOVERY_CHECKING, "AI_LIMIT_RECOVERY_CHECKING", "checking" },
			{ AI_LIMIT_RECOVERY_RESUMED, "AI_LIMIT_RECOVERY_RESUMED", "resumed" },
			{ AI_LIMIT_RECOVERY_CANCELLED, "AI_LIMIT_RECOVERY_CANCELLED", "cancelled" },
			{ 0, NULL, NULL }
		};

		g_once_init_leave(&type_id,
			g_enum_register_static("AiLimitRecoveryState", values));
	}

	return type_id;
}

/* ----------------------------------------------------------------
 * The words
 * ---------------------------------------------------------------- */

/**
 * ai_limit_read_error:
 * @error: (nullable): why a turn failed
 * @now_us: real time in microseconds
 * @out_reset_us: (out) (optional): when the limit is over, in real time
 *   microseconds, or 0 when it does not say
 *
 * Whether @error is the account's usage limit: %AI_ERROR_SESSION_LIMIT and
 * nothing else.  A rate limit is over in moments and is retried; an account
 * out of credit does not get better by waiting.
 *
 * Returns: %TRUE for a usage limit
 *
 * Since: 0.33.0
 */
gboolean
ai_limit_read_error(
	const GError *error,
	gint64        now_us,
	gint64       *out_reset_us
){
	gint64 now = now_us / G_USEC_PER_SEC;
	gint64 reset = 0;

	if (out_reset_us != NULL)
		*out_reset_us = 0;
	if (!g_error_matches(error, AI_ERROR, AI_ERROR_SESSION_LIMIT))
		return FALSE;

	if (!ai_session_limit_notice_parse(error->message, &reset) || reset <= 0)
	{
		reset = 0;
		if (!ai_session_limit_parse_reset(error->message, now, &reset))
			reset = 0;
	}

	if (out_reset_us != NULL && reset > 0 && reset < G_MAXINT64 / G_USEC_PER_SEC)
		*out_reset_us = reset * G_USEC_PER_SEC;
	return TRUE;
}

/**
 * ai_limit_format:
 * @reset_us: when the limit is over, in real time microseconds, or 0
 * @now_us: real time in microseconds
 *
 * The sentence every frontend, loop and agent says it with.
 *
 * Returns: (transfer full): such as "Usage limit reached; it resets in 2h
 *   5m, at 18:50."
 *
 * Since: 0.33.0
 */
gchar *
ai_limit_format(
	gint64 reset_us,
	gint64 now_us
){
	g_autoptr(GDateTime) when = NULL;
	g_autoptr(GDateTime) today = NULL;
	g_autofree gchar *stamp = NULL;
	g_autofree gchar *wait = NULL;

	if (reset_us > 0)
	{
		when = g_date_time_new_from_unix_local(reset_us / G_USEC_PER_SEC);
		today = g_date_time_new_from_unix_local(now_us / G_USEC_PER_SEC);
	}
	if (when == NULL || today == NULL)
		return g_strdup("Usage limit reached; the provider did not say when it resets.");
	if (reset_us <= now_us)
		return g_strdup("Usage limit reached; it should be over by now.");

	stamp = g_date_time_format(when,
		g_date_time_get_day_of_year(when) == g_date_time_get_day_of_year(today) &&
		g_date_time_get_year(when) == g_date_time_get_year(today)
			? "%H:%M" : "%H:%M on %A %-d %B");
	wait = ai_loop_format_duration(reset_us - now_us);
	return g_strdup_printf("Usage limit reached; it resets in %s, at %s.", wait, stamp);
}

/* ----------------------------------------------------------------
 * The file
 * ---------------------------------------------------------------- */

static const gchar *
state_word(AiLimitRecoveryState state)
{
	GEnumClass *klass = g_type_class_ref(AI_TYPE_LIMIT_RECOVERY_STATE);
	GEnumValue *value = g_enum_get_value(klass, (gint)state);
	const gchar *word = value != NULL ? value->value_nick : "none";

	g_type_class_unref(klass);
	return word;
}

static gchar *
recovery_text(AiLimitRecovery *self)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	JsonObject *object = json_object_new();

	json_node_take_object(node, object);
	json_object_set_int_member(object, "version", RECOVERY_VERSION);
	/* A check belongs to the program that is making it. */
	json_object_set_string_member(object, "state", state_word(
		self->state == AI_LIMIT_RECOVERY_CHECKING ? AI_LIMIT_RECOVERY_WAITING
		                                          : self->state));
	ai_store_json_set_string(object, "token", self->token);
	ai_store_json_set_string(object, "provider", self->provider);
	json_object_set_int_member(object, "reset_us", self->reset_us);
	json_object_set_int_member(object, "resume_us", self->resume_us);
	json_object_set_int_member(object, "checks", self->checks);
	return ai_store_json_text(node, TRUE);
}

typedef struct
{
	gchar *path;
	gchar *text;
	gchar *token;	/* for a claim: what the file must still be about */
} FileJob;

static void
file_job_free(gpointer data)
{
	FileJob *job = data;

	g_free(job->path);
	g_free(job->text);
	g_free(job->token);
	g_free(job);
}

/* On the worker.  The lock is a file of its own, as the record is replaced. */
static void
file_job_write(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	FileJob *job = data;
	g_autofree gchar *directory = g_path_get_dirname(job->path);
	g_autofree gchar *lock_path = g_strconcat(job->path, ".lock", NULL);
	g_autoptr(GError) error = NULL;
	gboolean ok = TRUE;
	gint lock;

	(void)source;
	if (!ai_store_make_directory(directory, &error) ||
	    (lock = ai_store_lock(lock_path, TRUE, cancellable, &error)) < 0)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}

	if (job->token != NULL)
	{
		g_autoptr(JsonNode) node = ai_store_read_json(job->path, RECOVERY_FILE_MAX, NULL);
		JsonObject *object = node != NULL && JSON_NODE_HOLDS_OBJECT(node)
			? json_node_get_object(node) : NULL;

		ok = g_strcmp0(ai_json_get_string(object, "token", NULL), job->token) == 0 &&
		     g_strcmp0(ai_json_get_string(object, "state", NULL), "waiting") == 0;
	}
	if (ok && !ai_store_write_file(job->path, job->text, -1, &error))
	{
		ai_store_unlock(lock);
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	ai_store_unlock(lock);
	g_task_return_boolean(task, ok);
}

static void recovery_write_next(AiLimitRecovery *self);

static void
recovery_flushed(AiLimitRecovery *self)
{
	GList *done = g_steal_pointer(&self->flushes);
	GList *l;

	for (l = done; l != NULL; l = l->next)
	{
		if (self->write_error != NULL)
			g_task_return_error(l->data, g_error_copy(self->write_error));
		else
			g_task_return_boolean(l->data, TRUE);
	}
	g_list_free_full(done, g_object_unref);
}

static void
on_written(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiLimitRecovery *self = AI_LIMIT_RECOVERY(source);

	(void)user_data;
	self->writing = FALSE;
	g_clear_error(&self->write_error);
	if (!g_task_propagate_boolean(G_TASK(result), &self->write_error))
		g_debug("limit recovery not saved: %s",
		        self->write_error != NULL ? self->write_error->message : "refused");
	recovery_write_next(self);
}

static void
recovery_write_next(AiLimitRecovery *self)
{
	g_autoptr(GTask) task = NULL;
	FileJob *job;

	if (self->writing || self->claiming)
		return;
	if (self->next_text == NULL)
	{
		recovery_flushed(self);
		return;
	}
	self->writing = TRUE;
	job = g_new0(FileJob, 1);
	job->path = g_strdup(self->path);
	job->text = g_steal_pointer(&self->next_text);
	task = g_task_new(self, NULL, on_written, NULL);
	g_task_set_task_data(task, job, file_job_free);
	g_task_run_in_thread(task, file_job_write);
}

/* Something was decided: say so, and write it down. */
static void
recovery_changed(AiLimitRecovery *self)
{
	if (self->path != NULL)
	{
		g_free(self->next_text);
		self->next_text = recovery_text(self);
		recovery_write_next(self);
	}
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_STATE]);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* ----------------------------------------------------------------
 * The object
 * ---------------------------------------------------------------- */

static void
ai_limit_recovery_dispose(GObject *object)
{
	ai_limit_recovery_stop(AI_LIMIT_RECOVERY(object));
	G_OBJECT_CLASS(ai_limit_recovery_parent_class)->dispose(object);
}

static void
ai_limit_recovery_finalize(GObject *object)
{
	AiLimitRecovery *self = AI_LIMIT_RECOVERY(object);

	g_free(self->path);
	g_free(self->token);
	g_free(self->provider);
	g_free(self->next_text);
	g_clear_error(&self->write_error);
	G_OBJECT_CLASS(ai_limit_recovery_parent_class)->finalize(object);
}

static void
ai_limit_recovery_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	if (id == PROP_STATE)
		g_value_set_enum(value, AI_LIMIT_RECOVERY(object)->state);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
ai_limit_recovery_class_init(AiLimitRecoveryClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = ai_limit_recovery_dispose;
	object_class->finalize = ai_limit_recovery_finalize;
	object_class->get_property = ai_limit_recovery_get_property;

	/**
	 * AiLimitRecovery:state:
	 *
	 * Where it stands.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_STATE] = g_param_spec_enum("state", "State", "Where it stands",
		AI_TYPE_LIMIT_RECOVERY_STATE, AI_LIMIT_RECOVERY_NONE,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiLimitRecovery::changed:
	 * @self: the recovery
	 *
	 * Draw it again: ai_limit_recovery_dup_text().
	 *
	 * Since: 0.33.0
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/**
	 * AiLimitRecovery::should-wait:
	 * @self: the recovery
	 *
	 * Asked when the time has come.
	 *
	 * Returns: %TRUE while the conversation is busy or a draft is being
	 *   sent; it is asked again a second later
	 *
	 * Since: 0.33.0
	 */
	signals[SIGNAL_SHOULD_WAIT] = g_signal_new("should-wait", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, g_signal_accumulator_true_handled, NULL, NULL,
		G_TYPE_BOOLEAN, 0);

	/**
	 * AiLimitRecovery::check:
	 * @self: the recovery
	 *
	 * Look whether the limit really is over, such as with the provider's
	 * usage report, and say so with ai_limit_recovery_checked(), now or
	 * later.  With no handler, or no answer in two minutes, it goes on as
	 * if it were: the turn itself finds out.
	 *
	 * Returns: %TRUE if ai_limit_recovery_checked() will be called
	 *
	 * Since: 0.33.0
	 */
	signals[SIGNAL_CHECK] = g_signal_new("check", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, g_signal_accumulator_true_handled, NULL, NULL,
		G_TYPE_BOOLEAN, 0);

	/**
	 * AiLimitRecovery::resume:
	 * @self: the recovery
	 * @prompt: what to send
	 *
	 * Start the turn.  This happens once for a limit that was accepted.
	 *
	 * Returns: %TRUE if a turn was started; otherwise it is tried again in
	 *   a minute
	 *
	 * Since: 0.33.0
	 */
	signals[SIGNAL_RESUME] = g_signal_new("resume", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, g_signal_accumulator_true_handled, NULL, NULL,
		G_TYPE_BOOLEAN, 1, G_TYPE_STRING);
}

static void
ai_limit_recovery_init(AiLimitRecovery *self)
{
	self->state = AI_LIMIT_RECOVERY_NONE;
}

/**
 * ai_limit_recovery_new:
 * @directory: (nullable): where the files are, or %NULL for
 *   `$XDG_STATE_HOME/ai-glib/sessions/limits`
 * @owner: (nullable): the conversation's id, or %NULL to keep nothing
 *
 * One conversation's recovery.  Nothing is read until
 * ai_limit_recovery_load_async().  An @owner that is no plain identifier
 * keeps nothing either.
 *
 * Returns: (transfer full): a new #AiLimitRecovery
 *
 * Since: 0.33.0
 */
AiLimitRecovery *
ai_limit_recovery_new(
	const gchar *directory,
	const gchar *owner
){
	AiLimitRecovery *self = g_object_new(AI_TYPE_LIMIT_RECOVERY, NULL);

	if (owner != NULL && ai_store_id_is_valid(owner))
	{
		g_autofree gchar *name = g_strconcat(owner, ".json", NULL);

		self->path = directory != NULL
			? g_build_filename(directory, name, NULL)
			: g_build_filename(g_get_user_state_dir(), "ai-glib", "sessions",
			                   "limits", name, NULL);
	}
	return self;
}

static void
load_in_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_autoptr(GError) error = NULL;
	JsonNode *node;

	(void)source;
	(void)cancellable;
	node = ai_store_read_json(data, RECOVERY_FILE_MAX, &error);
	if (node == NULL && error != NULL &&
	    !g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, node, (GDestroyNotify)json_node_unref);
}

/**
 * ai_limit_recovery_load_async:
 * @self: an #AiLimitRecovery
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is read
 * @user_data: data for @callback
 *
 * Reads what was decided before the program was closed.  One that should
 * have gone on more than twelve hours ago is offered again instead.
 *
 * Since: 0.33.0
 */
void
ai_limit_recovery_load_async(
	AiLimitRecovery     *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(AI_IS_LIMIT_RECOVERY(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_limit_recovery_load_async);
	if (self->path == NULL)
	{
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	g_task_set_task_data(task, g_strdup(self->path), g_free);
	g_task_run_in_thread(task, load_in_thread);
}

/**
 * ai_limit_recovery_load_finish:
 * @self: an #AiLimitRecovery
 * @result: the #GAsyncResult
 * @error: (nullable): return location for a #GError
 *
 * Returns: %FALSE when there is a file that cannot be read
 *
 * Since: 0.33.0
 */
gboolean
ai_limit_recovery_load_finish(
	AiLimitRecovery  *self,
	GAsyncResult     *result,
	GError          **error
){
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) local_error = NULL;
	JsonObject *object;
	GEnumClass *klass;
	GEnumValue *value;

	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	node = g_task_propagate_pointer(G_TASK(result), &local_error);
	if (local_error != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&local_error));
		return FALSE;
	}
	/* Something happened here meanwhile, and that is newer. */
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node) ||
	    self->state != AI_LIMIT_RECOVERY_NONE)
		return TRUE;

	object = json_node_get_object(node);
	klass = g_type_class_ref(AI_TYPE_LIMIT_RECOVERY_STATE);
	value = g_enum_get_value_by_nick(klass, ai_json_get_string(object, "state", "none"));
	if (value != NULL && ai_json_get_int(object, "version", 0) == RECOVERY_VERSION &&
	    ai_json_get_string(object, "token", NULL) != NULL)
	{
		self->state = (AiLimitRecoveryState)value->value;
		g_free(self->token);
		self->token = g_strdup(ai_json_get_string(object, "token", NULL));
		g_free(self->provider);
		self->provider = g_strdup(ai_json_get_string(object, "provider", NULL));
		self->reset_us = MAX(ai_json_get_int(object, "reset_us", 0), 0);
		self->resume_us = MAX(ai_json_get_int(object, "resume_us", 0), 0);
		self->checks = (guint)CLAMP(ai_json_get_int(object, "checks", 0), 0,
		                            RECOVERY_CHECKS_MAX);
		if (self->state == AI_LIMIT_RECOVERY_CHECKING ||
		    (self->state == AI_LIMIT_RECOVERY_WAITING && self->resume_us == 0))
			self->state = AI_LIMIT_RECOVERY_OFFERED;
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_STATE]);
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	}
	g_type_class_unref(klass);
	return TRUE;
}

/**
 * ai_limit_recovery_flush_async:
 * @self: an #AiLimitRecovery
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when everything is written
 * @user_data: data for @callback
 *
 * Waits for what was decided to be on disk: before quitting.
 *
 * Since: 0.33.0
 */
void
ai_limit_recovery_flush_async(
	AiLimitRecovery     *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(AI_IS_LIMIT_RECOVERY(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_limit_recovery_flush_async);
	self->flushes = g_list_append(self->flushes, task);
	recovery_write_next(self);
}

/**
 * ai_limit_recovery_flush_finish:
 * @self: an #AiLimitRecovery
 * @result: the #GAsyncResult
 * @error: (nullable): return location for a #GError
 *
 * Returns: %FALSE when the last of it could not be written
 *
 * Since: 0.33.0
 */
gboolean
ai_limit_recovery_flush_finish(
	AiLimitRecovery  *self,
	GAsyncResult     *result,
	GError          **error
){
	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * ai_limit_recovery_get_state:
 * @self: an #AiLimitRecovery
 *
 * Returns: where it stands
 *
 * Since: 0.33.0
 */
AiLimitRecoveryState
ai_limit_recovery_get_state(AiLimitRecovery *self)
{
	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), AI_LIMIT_RECOVERY_NONE);

	return self->state;
}

/**
 * ai_limit_recovery_get_provider:
 * @self: an #AiLimitRecovery
 *
 * Returns: (nullable): whose limit it is, as note_error() was told
 *
 * Since: 0.33.0
 */
const gchar *
ai_limit_recovery_get_provider(AiLimitRecovery *self)
{
	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), NULL);

	return self->provider;
}

/**
 * ai_limit_recovery_get_reset_us:
 * @self: an #AiLimitRecovery
 *
 * Returns: when the limit is over, or 0 when nobody said
 *
 * Since: 0.33.0
 */
gint64
ai_limit_recovery_get_reset_us(AiLimitRecovery *self)
{
	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), 0);

	return self->reset_us;
}

/**
 * ai_limit_recovery_get_resume_us:
 * @self: an #AiLimitRecovery
 *
 * Returns: when it goes on, which is a little after the reset, or 0 when it
 *   does not
 *
 * Since: 0.33.0
 */
gint64
ai_limit_recovery_get_resume_us(AiLimitRecovery *self)
{
	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), 0);

	return self->state == AI_LIMIT_RECOVERY_WAITING ||
	       self->state == AI_LIMIT_RECOVERY_CHECKING ? self->resume_us : 0;
}

/**
 * ai_limit_recovery_can_accept:
 * @self: an #AiLimitRecovery
 *
 * Returns: whether "go on when it resets" can be offered: a limit was
 *   reached and it said when it is over
 *
 * Since: 0.33.0
 */
gboolean
ai_limit_recovery_can_accept(AiLimitRecovery *self)
{
	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), FALSE);

	return self->reset_us > 0 && (self->state == AI_LIMIT_RECOVERY_OFFERED ||
	                              self->state == AI_LIMIT_RECOVERY_CANCELLED);
}

/**
 * ai_limit_recovery_note_error:
 * @self: an #AiLimitRecovery
 * @error: (nullable): how a turn ended; %NULL when it went well
 * @provider: (nullable): the provider's name, for the person
 * @now_us: real time in microseconds
 *
 * Call it at the end of every turn.  A usage limit becomes an offer; a turn
 * that went well withdraws one, since there is nothing left to recover.
 * Any other error changes nothing.
 *
 * Returns: %TRUE when a usage limit was noted: show
 *   ai_limit_recovery_dup_text(), and the offer when
 *   ai_limit_recovery_can_accept()
 *
 * Since: 0.33.0
 */
gboolean
ai_limit_recovery_note_error(
	AiLimitRecovery *self,
	const GError    *error,
	const gchar     *provider,
	gint64           now_us
){
	gint64 reset_us = 0;

	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), FALSE);

	if (error == NULL)
	{
		if (self->state != AI_LIMIT_RECOVERY_NONE)
		{
			self->state = AI_LIMIT_RECOVERY_NONE;
			self->reset_us = 0;
			self->resume_us = 0;
			recovery_changed(self);
		}
		return FALSE;
	}
	if (!ai_limit_read_error(error, now_us, &reset_us))
		return FALSE;

	self->state = AI_LIMIT_RECOVERY_OFFERED;
	self->reset_us = reset_us;
	self->resume_us = 0;
	self->checks = 0;
	g_free(self->token);
	self->token = g_uuid_string_random();
	g_set_str(&self->provider, provider);
	recovery_changed(self);
	return TRUE;
}

/**
 * ai_limit_recovery_accept:
 * @self: an #AiLimitRecovery
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Somebody wants it to go on by itself, once, when the limit is over.  The
 * time is one to three minutes after the reset, so that a clock that is
 * ahead does not meet the limit again, nor everybody at once.
 *
 * Returns: %FALSE when there is nothing to accept, or no time to wait for
 *
 * Since: 0.33.0
 */
gboolean
ai_limit_recovery_accept(
	AiLimitRecovery  *self,
	gint64            now_us,
	GError          **error
){
	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), FALSE);

	if (!ai_limit_recovery_can_accept(self))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			self->state == AI_LIMIT_RECOVERY_OFFERED
				? "The provider did not say when the limit resets, so there is no time to go on at."
				: self->state == AI_LIMIT_RECOVERY_WAITING ||
				  self->state == AI_LIMIT_RECOVERY_CHECKING
					? "It goes on by itself already."
					: "No usage limit is waiting to be over.");
		return FALSE;
	}

	self->state = AI_LIMIT_RECOVERY_WAITING;
	self->resume_us = MAX(self->reset_us, now_us) + G_USEC_PER_SEC *
		(gint64)(RECOVERY_MARGIN_SEC + g_random_int_range(0, RECOVERY_JITTER_SEC + 1));
	recovery_changed(self);
	return TRUE;
}

/**
 * ai_limit_recovery_cancel:
 * @self: an #AiLimitRecovery
 *
 * Declines the offer, or takes back an acceptance.
 *
 * Since: 0.33.0
 */
void
ai_limit_recovery_cancel(AiLimitRecovery *self)
{
	g_return_if_fail(AI_IS_LIMIT_RECOVERY(self));

	if (self->state != AI_LIMIT_RECOVERY_OFFERED &&
	    self->state != AI_LIMIT_RECOVERY_WAITING &&
	    self->state != AI_LIMIT_RECOVERY_CHECKING)
		return;
	self->state = AI_LIMIT_RECOVERY_CANCELLED;
	self->resume_us = 0;
	recovery_changed(self);
}

/* The file is ours to act on: send. */
static void
recovery_resume(AiLimitRecovery *self)
{
	gboolean started = FALSE;

	self->state = AI_LIMIT_RECOVERY_RESUMED;
	self->resume_us = 0;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_STATE]);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	g_signal_emit(self, signals[SIGNAL_RESUME], 0, RESUME_PROMPT, &started);

	if (!started && self->state == AI_LIMIT_RECOVERY_RESUMED)
	{
		self->state = AI_LIMIT_RECOVERY_WAITING;
		self->resume_us = g_get_real_time() + RECOVERY_RETRY_US;
		recovery_changed(self);
	}
}

static void
on_claimed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiLimitRecovery *self = AI_LIMIT_RECOVERY(source);
	g_autoptr(GError) error = NULL;
	gboolean ours = g_task_propagate_boolean(G_TASK(result), &error);
	gboolean wanted = self->state == AI_LIMIT_RECOVERY_CHECKING;

	(void)user_data;
	self->claiming = FALSE;

	/* Cancelled while it was being claimed: that is written over it. */
	if (wanted && ours)
		recovery_resume(self);
	else if (wanted && error != NULL)
	{
		/* Nothing on disk says that it was done, so it is not done. */
		g_debug("limit recovery: %s", error->message);
		self->state = AI_LIMIT_RECOVERY_WAITING;
		self->resume_us = g_get_real_time() + RECOVERY_RETRY_US;
		recovery_changed(self);
	}
	else if (wanted)
	{
		/* Another program did it, or decided something else. */
		self->state = AI_LIMIT_RECOVERY_NONE;
		self->resume_us = 0;
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_STATE]);
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	}
	recovery_write_next(self);
}

/* Says in the file that it was done, if nobody else has, before doing it. */
static void
recovery_claim(AiLimitRecovery *self)
{
	g_autoptr(GTask) task = NULL;
	AiLimitRecoveryState state = self->state;
	FileJob *job;

	if (self->path == NULL)
	{
		recovery_resume(self);
		return;
	}
	self->claiming = TRUE;
	job = g_new0(FileJob, 1);
	job->path = g_strdup(self->path);
	job->token = g_strdup(self->token);
	self->state = AI_LIMIT_RECOVERY_RESUMED;
	job->text = recovery_text(self);
	self->state = state;
	task = g_task_new(self, NULL, on_claimed, NULL);
	g_task_set_task_data(task, job, file_job_free);
	g_task_run_in_thread(task, file_job_write);
}

/**
 * ai_limit_recovery_checked:
 * @self: an #AiLimitRecovery
 * @limited: whether the account still is at its limit
 * @reset_us: when that is over, or 0 when it does not say
 * @now_us: real time in microseconds
 *
 * The answer to #AiLimitRecovery::check.  Still limited waits for the new
 * time, or ten minutes without one, and is offered again rather than asked
 * for ever.  Without a question open it does nothing.
 *
 * Since: 0.33.0
 */
void
ai_limit_recovery_checked(
	AiLimitRecovery *self,
	gboolean         limited,
	gint64           reset_us,
	gint64           now_us
){
	g_return_if_fail(AI_IS_LIMIT_RECOVERY(self));

	if (self->state != AI_LIMIT_RECOVERY_CHECKING || self->claiming)
		return;
	if (!limited)
	{
		recovery_claim(self);
		return;
	}

	self->checks++;
	if (reset_us > now_us)
		self->reset_us = reset_us;
	if (self->checks >= RECOVERY_CHECKS_MAX)
	{
		self->state = AI_LIMIT_RECOVERY_OFFERED;
		self->resume_us = 0;
	}
	else
	{
		self->state = AI_LIMIT_RECOVERY_WAITING;
		self->resume_us = reset_us > now_us
			? reset_us + RECOVERY_MARGIN_SEC * G_USEC_PER_SEC
			: now_us + RECOVERY_AGAIN_US;
	}
	recovery_changed(self);
}

/**
 * ai_limit_recovery_dup_text:
 * @self: an #AiLimitRecovery
 * @now_us: real time in microseconds
 *
 * Returns: (transfer full) (nullable): the line to show, or %NULL when there
 *   is nothing to say
 *
 * Since: 0.33.0
 */
gchar *
ai_limit_recovery_dup_text(
	AiLimitRecovery *self,
	gint64           now_us
){
	g_autofree gchar *limit = NULL;
	g_autofree gchar *wait = NULL;

	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), NULL);

	switch (self->state)
	{
	case AI_LIMIT_RECOVERY_OFFERED:
	case AI_LIMIT_RECOVERY_CANCELLED:
		return ai_limit_format(self->reset_us, now_us);
	case AI_LIMIT_RECOVERY_WAITING:
		limit = ai_limit_format(self->reset_us, now_us);
		if (self->resume_us <= now_us)
			return g_strdup("The usage limit should be over; going on as soon as the conversation is free.");
		wait = ai_loop_format_duration(self->resume_us - now_us);
		return g_strdup_printf("%s Going on by itself in %s.", limit, wait);
	case AI_LIMIT_RECOVERY_CHECKING:
		return g_strdup("Checking whether the usage limit is over.");
	case AI_LIMIT_RECOVERY_RESUMED:
		return g_strdup("The usage limit is over; the conversation went on by itself.");
	case AI_LIMIT_RECOVERY_NONE:
	default:
		return NULL;
	}
}

/**
 * ai_limit_recovery_tick:
 * @self: an #AiLimitRecovery
 * @now_us: real time in microseconds; tests pass a fake clock
 *
 * One look at the clock.  ai_limit_recovery_start() does this every second.
 *
 * Returns: %TRUE if it was time
 *
 * Since: 0.33.0
 */
gboolean
ai_limit_recovery_tick(
	AiLimitRecovery *self,
	gint64           now_us
){
	gboolean wait = FALSE;
	gboolean handled = FALSE;

	g_return_val_if_fail(AI_IS_LIMIT_RECOVERY(self), FALSE);

	if (self->state == AI_LIMIT_RECOVERY_CHECKING && !self->claiming &&
	    now_us - self->check_since_us > RECOVERY_CHECK_US)
	{
		recovery_claim(self);
		return TRUE;
	}
	if (self->state != AI_LIMIT_RECOVERY_WAITING || now_us < self->resume_us)
		return FALSE;
	/* The claim reads the file, so the decision has to be in it. */
	if (self->writing || self->next_text != NULL)
		return FALSE;
	if (now_us - self->resume_us > RECOVERY_LATE_US)
	{
		self->state = AI_LIMIT_RECOVERY_OFFERED;
		self->resume_us = 0;
		recovery_changed(self);
		return FALSE;
	}

	g_signal_emit(self, signals[SIGNAL_SHOULD_WAIT], 0, &wait);
	if (wait || self->state != AI_LIMIT_RECOVERY_WAITING)
		return FALSE;

	self->state = AI_LIMIT_RECOVERY_CHECKING;
	self->check_since_us = now_us;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_STATE]);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	g_signal_emit(self, signals[SIGNAL_CHECK], 0, &handled);
	if (!handled && self->state == AI_LIMIT_RECOVERY_CHECKING && !self->claiming)
		recovery_claim(self);
	return TRUE;
}

static gboolean
on_recovery_tick(gpointer user_data)
{
	g_autoptr(AiLimitRecovery) self = g_object_ref(user_data);

	ai_limit_recovery_tick(self, g_get_real_time());
	return G_SOURCE_CONTINUE;
}

/**
 * ai_limit_recovery_start:
 * @self: an #AiLimitRecovery
 *
 * Looks at the clock once a second, on the thread-default context.
 *
 * Since: 0.33.0
 */
void
ai_limit_recovery_start(AiLimitRecovery *self)
{
	g_return_if_fail(AI_IS_LIMIT_RECOVERY(self));

	if (self->source != NULL)
		return;
	self->source = g_timeout_source_new_seconds(1);
	g_source_set_callback(self->source, on_recovery_tick, self, NULL);
	g_source_attach(self->source, g_main_context_get_thread_default());
}

/**
 * ai_limit_recovery_stop:
 * @self: an #AiLimitRecovery
 *
 * Nothing goes on by itself after this.
 *
 * Since: 0.33.0
 */
void
ai_limit_recovery_stop(AiLimitRecovery *self)
{
	g_return_if_fail(AI_IS_LIMIT_RECOVERY(self));

	if (self->source != NULL)
	{
		g_source_destroy(self->source);
		g_clear_pointer(&self->source, g_source_unref);
	}
}
