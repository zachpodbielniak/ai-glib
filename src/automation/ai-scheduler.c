/*
 * ai-scheduler.c - Runs schedules that outlive a session
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Each schedule is one file, and the file is the truth. Every change is
 * made the same way -- lock it, read it, change it, write it with a new
 * revision, unlock -- so a shell, a window, a webhook and two runners can
 * all touch one schedule and no slot fires twice: a slot is taken by
 * writing it down.
 *
 * A run is a thread (ai-thread.c), which is a process of its own. That is
 * what makes this small: starting a run is launching it, and knowing how
 * it went is reading its record on a later poll. Nothing here has to
 * survive for a run to finish, and a scheduler that starts again finds
 * out what happened while it was away.
 *
 * This is not a second scheduler for /loop and /goal. Those belong to an
 * open session, fire into its conversation and are AiLoopRunner's.
 *
 * ai_scheduler_poll() does one pass and blocks; ai_scheduler_start() runs
 * it on a worker from a timer, so the loop it is attached to never waits.
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-schedule-private.h"
#include "automation/ai-scheduler-private.h"
#include "automation/ai-thread.h"
#include "automation/ai-watch.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "harness/ai-loop.h"

#define LOCK_WAIT_MS   5000
#define MAX_SCHEDULES  500
/* How long a launched thread may leave its message unread. */
#define PICKUP_US      (120 * (gint64)G_USEC_PER_SEC)
#define IDLE_US        (5 * (gint64)G_USEC_PER_SEC)
#define BUSY_US        (1 * (gint64)G_USEC_PER_SEC)
#define MIN_DELAY_US   (200 * (gint64)1000)

struct _AiScheduler
{
	GObject     parent_instance;
	gchar      *directory;
	gchar      *program;
	gchar      *thread_store;
	gboolean    watches_enabled;

	GSource    *source;
	gboolean    started;
	gboolean    polling;
	gboolean    again;
	gint        woken;        /* atomic: wake_all() ran for this start */
	GHashTable *watches;      /* schedule id -> AiWatch */
};

enum
{
	PROP_0,
	PROP_DIRECTORY,
	PROP_PROGRAM,
	PROP_THREAD_STORE,
	PROP_WATCHES,
	N_PROPS
};

enum
{
	SIGNAL_RUN_STARTED,
	SIGNAL_RUN_CHANGED,
	SIGNAL_NOTICE,
	N_SIGNALS
};

static GParamSpec *properties[N_PROPS];
static guint       signals[N_SIGNALS];

/**
 * AiScheduler:
 *
 * Keeps the schedules in files and starts what is due.
 */
G_DEFINE_FINAL_TYPE(AiScheduler, ai_scheduler, G_TYPE_OBJECT)

static void
ai_scheduler_dispose(GObject *object)
{
	AiScheduler *self = AI_SCHEDULER(object);

	ai_scheduler_stop(self);
	g_clear_pointer(&self->watches, g_hash_table_unref);
	G_OBJECT_CLASS(ai_scheduler_parent_class)->dispose(object);
}

static void
ai_scheduler_finalize(GObject *object)
{
	AiScheduler *self = AI_SCHEDULER(object);

	g_free(self->directory);
	g_free(self->program);
	g_free(self->thread_store);
	G_OBJECT_CLASS(ai_scheduler_parent_class)->finalize(object);
}

static void
ai_scheduler_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiScheduler *self = AI_SCHEDULER(object);

	switch (id)
	{
	case PROP_DIRECTORY:
		g_value_set_string(value, self->directory);
		break;
	case PROP_PROGRAM:
		g_value_set_string(value, self->program);
		break;
	case PROP_THREAD_STORE:
		g_value_set_string(value, self->thread_store);
		break;
	case PROP_WATCHES:
		g_value_set_boolean(value, self->watches_enabled);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
		break;
	}
}

static void
ai_scheduler_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiScheduler *self = AI_SCHEDULER(object);

	switch (id)
	{
	case PROP_DIRECTORY:
		self->directory = g_value_dup_string(value);

		if (self->directory == NULL)
			self->directory = ai_scheduler_default_directory();
		break;
	case PROP_PROGRAM:
		g_free(self->program);
		self->program = g_value_dup_string(value);
		break;
	case PROP_THREAD_STORE:
		g_free(self->thread_store);
		self->thread_store = g_value_dup_string(value);
		break;
	case PROP_WATCHES:
		self->watches_enabled = g_value_get_boolean(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
		break;
	}
}

static void
ai_scheduler_class_init(AiSchedulerClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = ai_scheduler_dispose;
	object_class->finalize = ai_scheduler_finalize;
	object_class->get_property = ai_scheduler_get_property;
	object_class->set_property = ai_scheduler_set_property;

	/**
	 * AiScheduler:directory:
	 *
	 * Where the schedules are.
	 */
	properties[PROP_DIRECTORY] = g_param_spec_string("directory", "Directory", "Where the schedules are", NULL,
		G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

	/**
	 * AiScheduler:program:
	 *
	 * The `ai` program that runs a thread, or %NULL to find it. Set it
	 * before ai_scheduler_start(): a worker reads it.
	 */
	properties[PROP_PROGRAM] = g_param_spec_string("program", "Program", "The ai program that runs a thread", NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiScheduler:thread-store:
	 *
	 * Where the threads are, or %NULL for the default. Set it before
	 * ai_scheduler_start().
	 */
	properties[PROP_THREAD_STORE] = g_param_spec_string("thread-store", "Thread store", "Where the threads are", NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiScheduler:watches:
	 *
	 * Whether a started scheduler watches the pull requests its
	 * schedules name. Only one process should.
	 */
	properties[PROP_WATCHES] = g_param_spec_boolean("watches", "Watches",
		"Whether to watch the pull requests schedules name", TRUE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiScheduler::run-started:
	 * @self: the scheduler
	 * @schedule_id: the schedule
	 * @label: its name, or the start of its prompt
	 * @run_id: the run
	 * @thread_id: the thread it is in
	 */
	signals[SIGNAL_RUN_STARTED] = g_signal_new("run-started", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		0, NULL, NULL, NULL, G_TYPE_NONE, 4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);

	/**
	 * AiScheduler::run-changed:
	 * @self: the scheduler
	 * @schedule_id: the schedule
	 * @label: its name, or the start of its prompt
	 * @run_id: the run
	 * @outcome: how it stands now
	 * @detail: (nullable): a sentence
	 *
	 * A run needs the person, goes on after an answer, or ended.
	 */
	signals[SIGNAL_RUN_CHANGED] = g_signal_new("run-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		0, NULL, NULL, NULL, G_TYPE_NONE, 5, G_TYPE_STRING, G_TYPE_STRING,
		G_TYPE_STRING, AI_TYPE_SCHEDULE_OUTCOME, G_TYPE_STRING);

	/**
	 * AiScheduler::notice:
	 * @self: the scheduler
	 * @text: a line for the person: a slot was missed, a file cannot be
	 *   read, a watch ended
	 */
	signals[SIGNAL_NOTICE] = g_signal_new("notice", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
ai_scheduler_init(AiScheduler *self)
{
	self->watches_enabled = TRUE;
	self->watches = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
}

/**
 * ai_scheduler_default_directory:
 *
 * Returns: (transfer full): `$XDG_STATE_HOME/ai-glib/schedules`
 */
gchar *
ai_scheduler_default_directory(void)
{
	return g_build_filename(g_get_user_state_dir(), "ai-glib", "schedules", NULL);
}

/**
 * ai_scheduler_new:
 * @directory: (nullable): where the schedules are, or %NULL for the default
 *
 * Everything but start, stop, wake and the signals may block on files and
 * can be called from any thread.
 *
 * Returns: (transfer full): a scheduler that is not running yet
 */
AiScheduler *
ai_scheduler_new(const gchar *directory)
{
	return g_object_new(AI_TYPE_SCHEDULER, "directory", directory, NULL);
}

/**
 * ai_scheduler_get_directory:
 * @self: a scheduler
 *
 * Returns: (transfer none): where its schedules are
 */
const gchar *
ai_scheduler_get_directory(AiScheduler *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULER(self), NULL);
	return self->directory;
}

/* ----------------------------------------------------------------
 * The store
 * ---------------------------------------------------------------- */

static gchar *
file_for(AiScheduler *self, const gchar *id, const gchar *suffix)
{
	g_autofree gchar *name = g_strconcat(id, suffix, NULL);

	return g_build_filename(self->directory, name, NULL);
}

static AiSchedule *
load(AiScheduler *self, const gchar *id, GError **error)
{
	g_autofree gchar     *path = file_for(self, id, ".json");
	g_autoptr(JsonParser) parser = ai_automation_read_json(path, error);

	return parser != NULL ? ai_schedule_deserialize(ai_json_root_object(parser), id, error) : NULL;
}

/* With the lock held. */
static gboolean
store(AiScheduler *self, AiSchedule *schedule, GError **error)
{
	g_autofree gchar      *path = file_for(self, ai_schedule_get_id(schedule), ".json");
	g_autofree gchar      *previous = g_strdup(ai_schedule_get_revision(schedule));
	g_autofree gchar      *revision = ai_automation_new_revision();
	g_autoptr(JsonBuilder) builder = json_builder_new();

	ai_schedule_set_revision(schedule, revision);
	ai_schedule_serialize(schedule, builder);

	if (ai_automation_write_builder(path, builder, error))
		return TRUE;

	ai_schedule_set_revision(schedule, previous);
	return FALSE;
}

static gint
lock(AiScheduler *self, const gchar *id, GError **error)
{
	g_autofree gchar *path = NULL;

	if (!ai_automation_id_is_valid(id))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A schedule id must be a plain identifier.");
		return -1;
	}

	path = file_for(self, id, ".lock");
	return ai_automation_lock(path, LOCK_WAIT_MS, error);
}

gboolean
ai_scheduler_edit(AiScheduler *self, const gchar *id, AiSchedulerEdit edit, gpointer data, GError **error)
{
	g_autoptr(AiSchedule) schedule = NULL;
	g_autoptr(GError)     local = NULL;
	gint                  fd = lock(self, id, error);
	gboolean              ok = FALSE;

	if (fd < 0)
		return FALSE;

	schedule = load(self, id, &local);

	if (schedule != NULL)
	{
		if (edit(schedule, data, &local))
			ok = store(self, schedule, &local);
		else
			ok = local == NULL;
	}

	close(fd);

	if (local != NULL)
		g_propagate_error(error, g_steal_pointer(&local));

	return ok;
}

static GList *
list_ids(AiScheduler *self)
{
	g_autoptr(GDir)  dir = g_dir_open(self->directory, 0, NULL);
	GList           *ids = NULL;
	const gchar     *name;
	guint            n = 0;

	while (dir != NULL && n < MAX_SCHEDULES && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *id = NULL;

		if (!g_str_has_suffix(name, ".json"))
			continue;

		id = g_strndup(name, strlen(name) - 5);

		if (ai_automation_id_is_valid(id))
		{
			ids = g_list_prepend(ids, g_steal_pointer(&id));
			n++;
		}
	}

	return g_list_sort(ids, (GCompareFunc)g_strcmp0);
}

static gint
compare_next(gconstpointer a, gconstpointer b)
{
	gint64 first = ai_schedule_get_next_us((AiSchedule *)a);
	gint64 second = ai_schedule_get_next_us((AiSchedule *)b);

	if (first != second)
	{
		if (first == 0 || second == 0)
			return first == 0 ? 1 : -1;

		return first < second ? -1 : 1;
	}

	return g_strcmp0(ai_schedule_get_id((AiSchedule *)a), ai_schedule_get_id((AiSchedule *)b));
}

/**
 * ai_scheduler_list:
 * @self: a scheduler
 * @error: (nullable): return location for a #GError
 *
 * Every schedule, the next to run first. One that cannot be read costs
 * itself only.
 *
 * Returns: (transfer full) (element-type AiSchedule) (nullable): them
 */
GList *
ai_scheduler_list(AiScheduler *self, GError **error)
{
	GList *ids;
	GList *schedules = NULL;
	GList *l;

	g_return_val_if_fail(AI_IS_SCHEDULER(self), NULL);
	(void)error;
	ids = list_ids(self);

	for (l = ids; l != NULL; l = l->next)
	{
		g_autoptr(GError) local = NULL;
		AiSchedule       *schedule = load(self, l->data, &local);

		if (schedule == NULL)
			g_debug("schedules: skipping %s: %s", (gchar *)l->data, local->message);
		else
			schedules = g_list_prepend(schedules, schedule);
	}

	g_list_free_full(ids, g_free);
	return g_list_sort(schedules, compare_next);
}

/**
 * ai_scheduler_find:
 * @self: a scheduler
 * @text: an id, or an unambiguous prefix of three or more characters
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the schedule; a typo is an error
 *   that names the ids that exist
 */
AiSchedule *
ai_scheduler_find(AiScheduler *self, const gchar *text, GError **error)
{
	GList            *ids;
	g_autofree gchar *id = NULL;

	g_return_val_if_fail(AI_IS_SCHEDULER(self), NULL);
	ids = list_ids(self);
	id = ai_automation_resolve_id(ids, text, "schedule", error);
	g_list_free_full(ids, g_free);
	return id != NULL ? load(self, id, error) : NULL;
}

/**
 * ai_scheduler_save:
 * @self: a scheduler
 * @schedule: a new schedule, or one from ai_scheduler_find()
 * @error: (nullable): return location for a #GError
 *
 * Writes it. When another program has changed it since it was read -- a
 * run started, somebody paused it -- nothing is written and the error is
 * %G_IO_ERROR_WRONG_ETAG: read it again and make the change on that.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_scheduler_save(AiScheduler *self, AiSchedule *schedule, GError **error)
{
	g_autoptr(AiSchedule) now = NULL;
	const gchar          *id;
	const gchar          *revision;
	gint                  fd;
	gboolean              ok;

	g_return_val_if_fail(AI_IS_SCHEDULER(self), FALSE);
	g_return_val_if_fail(AI_IS_SCHEDULE(schedule), FALSE);

	id = ai_schedule_get_id(schedule);
	revision = ai_schedule_get_revision(schedule);
	fd = lock(self, id, error);

	if (fd < 0)
		return FALSE;

	now = load(self, id, NULL);

	if (g_strcmp0(now != NULL ? ai_schedule_get_revision(now) : NULL, revision) != 0)
	{
		close(fd);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
		            "Schedule %s was changed or removed by another program.", id);
		return FALSE;
	}

	ok = store(self, schedule, error);
	close(fd);
	return ok;
}

/**
 * ai_scheduler_remove:
 * @self: a scheduler
 * @id: a whole id
 * @error: (nullable): return location for a #GError
 *
 * Deletes the schedule and its delivery log. A run in progress goes on,
 * and the threads it made stay.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_scheduler_remove(AiScheduler *self, const gchar *id, GError **error)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *log = NULL;
	gint              fd;
	gboolean          ok = TRUE;

	g_return_val_if_fail(AI_IS_SCHEDULER(self), FALSE);
	fd = lock(self, id, error);

	if (fd < 0)
		return FALSE;

	path = file_for(self, id, ".json");
	log = file_for(self, id, ".deliveries");

	if (g_unlink(path) != 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno), "Cannot delete %s: %s", path,
		            g_strerror(errno));
		ok = FALSE;
	}
	else
		g_unlink(log);

	close(fd);
	return ok;
}

static gboolean
edit_pause(AiSchedule *schedule, gpointer data, GError **error)
{
	(void)data;
	return ai_schedule_pause(schedule, error);
}

/**
 * ai_scheduler_pause:
 * @self: a scheduler
 * @id: a whole id
 * @error: (nullable): return location for a #GError
 *
 * ai_schedule_pause() on the stored schedule.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_scheduler_pause(AiScheduler *self, const gchar *id, GError **error)
{
	g_return_val_if_fail(AI_IS_SCHEDULER(self), FALSE);
	return ai_scheduler_edit(self, id, edit_pause, NULL, error);
}

static gboolean
edit_resume(AiSchedule *schedule, gpointer data, GError **error)
{
	return ai_schedule_resume(schedule, *(gint64 *)data, error);
}

/**
 * ai_scheduler_resume:
 * @self: a scheduler
 * @id: a whole id
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * ai_schedule_resume() on the stored schedule.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_scheduler_resume(AiScheduler *self, const gchar *id, gint64 now_us, GError **error)
{
	g_return_val_if_fail(AI_IS_SCHEDULER(self), FALSE);
	return ai_scheduler_edit(self, id, edit_resume, &now_us, error);
}

typedef struct
{
	const gchar *trigger;
	const gchar *prompt;
	const gchar *watch_state;
	gint64       now_us;
} Trigger;

static gboolean
edit_trigger(AiSchedule *schedule, gpointer data, GError **error)
{
	Trigger *request = data;

	if (request->watch_state != NULL)
		g_object_set(schedule, "watch-state", request->watch_state, NULL);

	return ai_schedule_trigger(schedule, request->trigger, request->prompt, request->now_us, error);
}

/**
 * ai_scheduler_trigger:
 * @self: a scheduler
 * @id: a whole id
 * @trigger: what started it; see ai_schedule_trigger()
 * @prompt: (nullable): the whole prompt for this run
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Asks for a run. Whoever is running schedules starts it on its next
 * poll, within five seconds; nothing is started here.
 *
 * Returns: %TRUE once it is written down
 */
gboolean
ai_scheduler_trigger(
	AiScheduler  *self,
	const gchar  *id,
	const gchar  *trigger,
	const gchar  *prompt,
	gint64        now_us,
	GError      **error
){
	Trigger request = { trigger, prompt, NULL, now_us };

	g_return_val_if_fail(AI_IS_SCHEDULER(self), FALSE);
	g_return_val_if_fail(trigger != NULL, FALSE);
	return ai_scheduler_edit(self, id, edit_trigger, &request, error);
}

/**
 * ai_scheduler_claim:
 * @self: a scheduler
 * @error: (nullable): return location for a #GError
 *
 * Says this process is the one running these schedules. Two would not
 * fire a slot twice, but both would watch the same pull requests. Close
 * the descriptor to stop saying it.
 *
 * Returns: a descriptor, or -1 (%G_IO_ERROR_BUSY when another process is)
 */
gint
ai_scheduler_claim(AiScheduler *self, GError **error)
{
	g_autofree gchar *path = NULL;

	g_return_val_if_fail(AI_IS_SCHEDULER(self), -1);
	path = g_build_filename(self->directory, "runner.lock", NULL);
	return ai_automation_lock(path, 250, error);
}

/**
 * ai_scheduler_is_claimed:
 * @self: a scheduler
 *
 * Returns: whether some process is running these schedules
 */
gboolean
ai_scheduler_is_claimed(AiScheduler *self)
{
	g_autofree gchar *path = NULL;
	gint              fd;

	g_return_val_if_fail(AI_IS_SCHEDULER(self), FALSE);
	path = g_build_filename(self->directory, "runner.lock", NULL);

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return FALSE;

	fd = ai_automation_lock(path, 20, NULL);

	if (fd < 0)
		return TRUE;

	close(fd);
	return FALSE;
}

/* ----------------------------------------------------------------
 * One pass
 * ---------------------------------------------------------------- */

typedef struct
{
	guint             signal;
	gchar            *schedule_id;
	gchar            *label;
	gchar            *run_id;
	gchar            *text;
	AiScheduleOutcome outcome;
} Event;

typedef struct
{
	gchar *id;
	gchar *url;
	gchar *state;
} WatchWanted;

/* What a pass found out. */
typedef struct
{
	GList   *events;
	GList   *watches;
	gint64   next_us;
	gint     started;
	gchar   *label;     /* of the schedule being looked at */
} Pass;

static void
event_free(gpointer data)
{
	Event *event = data;

	g_free(event->schedule_id);
	g_free(event->label);
	g_free(event->run_id);
	g_free(event->text);
	g_free(event);
}

static void
watch_wanted_free(gpointer data)
{
	WatchWanted *wanted = data;

	g_free(wanted->id);
	g_free(wanted->url);
	g_free(wanted->state);
	g_free(wanted);
}

static void
pass_free(Pass *pass)
{
	g_list_free_full(pass->events, event_free);
	g_list_free_full(pass->watches, watch_wanted_free);
	g_free(pass->label);
	g_free(pass);
}

/* Takes @text. */
static void
add_event(Pass *pass, guint signal, const gchar *schedule_id, const gchar *run_id, AiScheduleOutcome outcome, gchar *text)
{
	Event *event = g_new0(Event, 1);

	event->signal = signal;
	event->schedule_id = g_strdup(schedule_id);
	event->label = g_strdup(pass->label);
	event->run_id = g_strdup(run_id);
	event->outcome = outcome;
	event->text = text;
	pass->events = g_list_append(pass->events, event);
}

static void
wake_at(Pass *pass, gint64 when_us)
{
	if (when_us > 0 && (pass->next_us == 0 || when_us < pass->next_us))
		pass->next_us = when_us;
}

static gchar *
label_of(AiSchedule *schedule)
{
	g_autofree gchar *name = NULL;
	g_autofree gchar *prompt = NULL;

	g_object_get(schedule, "name", &name, "prompt", &prompt, NULL);
	return ai_automation_clean_line(name != NULL ? name : prompt, 60);
}

/*
 * A thread that was waiting for a usage limit when its process, or the
 * machine, went down. Its decision is on disk, and it is carried out once
 * whoever starts it.
 */
static gboolean
wake_from_limit(AiScheduler *self, const gchar *thread_id)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GError)         error = NULL;
	gint64                    resume_us = 0;

	if (ai_thread_is_running(self->thread_store, thread_id) ||
	    (record = ai_thread_record_load(self->thread_store, thread_id, NULL)) == NULL)
		return FALSE;

	g_object_get(record, "resume-us", &resume_us, NULL);

	if (resume_us == 0 || ai_thread_record_get_state(record) != AI_THREAD_STATE_QUEUED)
		return FALSE;

	if (!ai_thread_launch(self->thread_store, thread_id, self->program, &error))
	{
		g_message("schedules: cannot start thread %.8s again: %s", thread_id, error->message);
		return FALSE;
	}

	return TRUE;
}

/* How the run in progress stands, from its thread. */
static gboolean
reconcile(AiScheduler *self, AiSchedule *schedule, gint64 now_us, Pass *pass)
{
	g_autofree gchar         *run_id = g_strdup(ai_schedule_get_running_id(schedule));
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *detail = NULL;
	const gchar              *this_run = NULL;
	const gchar              *thread_id = NULL;
	AiScheduleOutcome         before = AI_SCHEDULE_OUTCOME_RUNNING;
	AiScheduleOutcome         outcome;
	gint64                    started_us = 0;
	gint64                    resume_us = 0;
	guint                     i;

	if (run_id == NULL)
		return FALSE;

	for (i = 0; ai_schedule_get_run(schedule, i, &this_run, NULL, NULL, &started_us, NULL, &before, &thread_id, NULL); i++)
	{
		if (g_strcmp0(this_run, run_id) == 0)
			break;
	}

	if (thread_id == NULL)
	{
		/* Taken and never launched: launching happens under the lock we
		 * hold, so whoever took it is gone. */
		outcome = AI_SCHEDULE_OUTCOME_FAILED;
		detail = g_strdup("the scheduler ended before the run started");
	}
	else
	{
		wake_from_limit(self, thread_id);
		record = ai_thread_peek(self->thread_store, thread_id, now_us, NULL);

		switch (record != NULL ? ai_thread_record_get_state(record) : AI_THREAD_STATE_STOPPED)
		{
		case AI_THREAD_STATE_QUEUED:
			outcome = AI_SCHEDULE_OUTCOME_RUNNING;
			g_object_get(record, "resume-us", &resume_us, NULL);

			if (resume_us > 0)
				break;

			/* Started, and nobody came. Not launched again: what kept
			 * the first from starting is still there. */
			if (now_us - started_us > PICKUP_US && !ai_thread_is_running(self->thread_store, thread_id))
			{
				outcome = AI_SCHEDULE_OUTCOME_FAILED;
				detail = g_strdup("no process picked up its message; see the thread's log");
			}
			break;
		case AI_THREAD_STATE_WORKING:
			outcome = AI_SCHEDULE_OUTCOME_RUNNING;
			break;
		case AI_THREAD_STATE_WAITING:
			outcome = AI_SCHEDULE_OUTCOME_NEEDS_YOU;
			g_object_get(record, "waiting-text", &detail, NULL);
			break;
		case AI_THREAD_STATE_DONE:
			outcome = AI_SCHEDULE_OUTCOME_DONE;
			detail = ai_automation_clean_line(ai_thread_record_get_reply(record), 200);
			break;
		case AI_THREAD_STATE_FAILED:
			outcome = AI_SCHEDULE_OUTCOME_FAILED;
			g_object_get(record, "detail", &detail, NULL);
			break;
		case AI_THREAD_STATE_STOPPED:
		default:
			outcome = AI_SCHEDULE_OUTCOME_STOPPED;
			detail = g_strdup(record == NULL ? "its thread was deleted" : NULL);
			break;
		}
	}

	if (!ai_schedule_note_run(schedule, run_id, outcome, NULL, detail, now_us))
		return FALSE;

	if (outcome != before)
		add_event(pass, SIGNAL_RUN_CHANGED, ai_schedule_get_id(schedule), run_id, outcome, g_steal_pointer(&detail));

	return TRUE;
}

static gboolean
configure_thread(AiScheduler *self, AiSchedule *schedule, const gchar *thread_id, gint64 now_us, GError **error)
{
	static const gchar *const NUMBERS[] = { "max-turns", "max-duration-us", "max-cost-micros" };
	g_autofree gchar *permission = NULL;
	guint             i;

	/* The schedule's limits, not whatever the thread was last left with. */
	g_object_get(schedule, "permission", &permission, NULL);

	if (!ai_thread_configure(self->thread_store, thread_id, "permission", permission, now_us, error))
		return FALSE;

	for (i = 0; i < G_N_ELEMENTS(NUMBERS); i++)
	{
		g_auto(GValue)    value = G_VALUE_INIT;
		g_auto(GValue)    number = G_VALUE_INIT;
		g_autofree gchar *text = NULL;

		g_object_get_property(G_OBJECT(schedule), NUMBERS[i], &value);
		g_value_init(&number, G_TYPE_INT64);
		g_value_transform(&value, &number);
		text = g_strdup_printf("%" G_GINT64_FORMAT, g_value_get_int64(&number));

		if (!ai_thread_configure(self->thread_store, thread_id, NUMBERS[i], text, now_us, error))
			return FALSE;
	}

	return TRUE;
}

/* Whether the run has somebody else's text in it. What is not known to be
 * the schedule's own or a person's is. */
static gboolean
is_external(const AiScheduleTicket *ticket)
{
	static const gchar *const OWN[] = { "schedule", "catch-up", "manual", NULL };

	return !g_strv_contains(OWN, ticket->trigger);
}

/* Start @ticket's run. Returns the thread's id. */
static gchar *
launch(AiScheduler *self, AiSchedule *schedule, const AiScheduleTicket *ticket, gint64 now_us, GError **error)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *directory = NULL;
	g_autofree gchar         *provider = NULL;
	g_autofree gchar         *model = NULL;
	g_autofree gchar         *permission = NULL;
	g_autofree gchar         *thread_id = NULL;
	g_autofree gchar         *label = label_of(schedule);
	AiScheduleTarget          target;
	gboolean                  worktree;
	gboolean                  allow_network;
	gboolean                  resume;
	guint                     max_turns;
	gint64                    max_duration_us;
	gint64                    max_cost_micros;

	g_object_get(schedule, "directory", &directory, "provider", &provider, "model", &model,
	             "permission", &permission, "thread-id", &thread_id, "target", &target, "worktree", &worktree,
	             "max-turns", &max_turns, "max-duration-us", &max_duration_us,
	             "max-cost-micros", &max_cost_micros, "allow-network", &allow_network,
	             "resume-at-reset", &resume, NULL);

	if (target == AI_SCHEDULE_TARGET_SAME && thread_id != NULL)
	{
		g_autoptr(AiThreadRecord) existing = ai_thread_record_load(self->thread_store, thread_id, NULL);

		/* One that was deleted is started again below. */
		if (existing != NULL)
		{
			if (!configure_thread(self, schedule, thread_id, now_us, error) ||
			    !ai_thread_configure(self->thread_store, thread_id, "allow-network", allow_network ? "true" : "false",
			                         now_us, error) ||
			    !ai_thread_configure(self->thread_store, thread_id, "resume-at-reset", resume ? "true" : "false", now_us,
			                         error) ||
			    (is_external(ticket) &&
			     !ai_thread_configure(self->thread_store, thread_id, "external-input", "true", now_us, error)) ||
			    !ai_thread_post(self->thread_store, thread_id, AI_THREAD_POST_SEND, ticket->prompt, now_us, error) ||
			    !ai_thread_launch(self->thread_store, thread_id, self->program, error))
				return NULL;

			return g_steal_pointer(&thread_id);
		}
	}

	if (directory == NULL)
		directory = g_strdup(g_get_home_dir());

	if (!g_file_test(directory, G_FILE_TEST_IS_DIR))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "%s is not a directory", directory);
		return NULL;
	}

	record = ai_thread_record_new(directory, now_us);
	g_object_set(record, "title", label, "provider", provider, "model", model, "permission", permission,
	             "schedule-id", ai_schedule_get_id(schedule), "max-turns", (gint64)max_turns,
	             "max-duration-us", max_duration_us, "max-cost-micros", max_cost_micros,
	             "external-input", is_external(ticket), "allow-network", allow_network,
	             "resume-at-reset", resume, NULL);

	if (worktree && !ai_thread_create_worktree(record, error))
		return NULL;

	if (!ai_thread_start(record, self->thread_store, ticket->prompt, self->program, now_us, error))
		return NULL;

	return g_strdup(ai_thread_record_get_id(record));
}

static void
note_newest(AiSchedule *schedule, const gchar *label, Pass *pass)
{
	AiScheduleOutcome outcome;
	const gchar      *detail = NULL;
	const gchar      *run_id = NULL;

	/* A slot that did not run is a run too, and the person is told. */
	if (ai_schedule_get_run(schedule, 0, &run_id, NULL, NULL, NULL, NULL, &outcome, NULL, &detail) &&
	    (outcome == AI_SCHEDULE_OUTCOME_MISSED || outcome == AI_SCHEDULE_OUTCOME_SKIPPED))
		add_event(pass, SIGNAL_NOTICE, ai_schedule_get_id(schedule), run_id, outcome,
		          g_strdup_printf("%s %s its slot%s%s", label, ai_schedule_outcome_to_string(outcome),
		                          detail != NULL ? ": " : "", detail != NULL ? detail : ""));
}

static void
pass_one(AiScheduler *self, const gchar *id, gint64 now_us, Pass *pass)
{
	g_autoptr(AiSchedule) schedule = NULL;
	g_autoptr(GError)     error = NULL;
	g_autofree gchar     *label = NULL;
	g_autofree gchar     *url = NULL;
	AiScheduleTicket      ticket;
	gboolean              dirty;
	gboolean              changed = FALSE;
	gboolean              due = FALSE;
	gint                  fd = lock(self, id, &error);

	if (fd < 0)
	{
		add_event(pass, SIGNAL_NOTICE, id, NULL, AI_SCHEDULE_OUTCOME_FAILED, g_strdup(error->message));
		wake_at(pass, now_us + BUSY_US);
		return;
	}

	memset(&ticket, 0, sizeof ticket);
	schedule = load(self, id, &error);

	if (schedule == NULL)
	{
		/* Removed between the listing and the lock is not worth a word. */
		if (!g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
			g_debug("schedules: %s", error->message);

		close(fd);
		return;
	}

	label = label_of(schedule);
	g_free(pass->label);
	pass->label = g_strdup(label);
	dirty = reconcile(self, schedule, now_us, pass);

	if (!ai_loop_schedule_is_disabled())
	{
		due = ai_schedule_take_due(schedule, now_us, &ticket, &changed);

		if (changed && !due)
			note_newest(schedule, label, pass);
	}

	/* Written before it is launched: a slot is taken by this line. */
	if ((dirty || changed) && !store(self, schedule, &error))
	{
		add_event(pass, SIGNAL_NOTICE, id, NULL, AI_SCHEDULE_OUTCOME_FAILED,
		          g_strdup_printf("%s cannot be saved, so it was not run: %s", label, error->message));
		ai_schedule_ticket_clear(&ticket);
		close(fd);
		wake_at(pass, now_us + IDLE_US);
		return;
	}

	if (due)
	{
		g_autofree gchar *thread_id = launch(self, schedule, &ticket, now_us, &error);

		if (thread_id != NULL)
		{
			ai_schedule_note_run(schedule, ticket.run_id, AI_SCHEDULE_OUTCOME_RUNNING, thread_id, NULL, now_us);
			add_event(pass, SIGNAL_RUN_STARTED, id, ticket.run_id, AI_SCHEDULE_OUTCOME_RUNNING, g_strdup(thread_id));
			pass->started++;
		}
		else
		{
			ai_schedule_note_run(schedule, ticket.run_id, AI_SCHEDULE_OUTCOME_FAILED, NULL, error->message, now_us);
			add_event(pass, SIGNAL_RUN_CHANGED, id, ticket.run_id, AI_SCHEDULE_OUTCOME_FAILED, g_strdup(error->message));
			g_clear_error(&error);
		}

		if (!store(self, schedule, &error))
			g_message("schedules: cannot record the run of %s: %s", id, error->message);

		ai_schedule_ticket_clear(&ticket);
	}

	close(fd);

	if (ai_schedule_get_running_id(schedule) != NULL)
		wake_at(pass, now_us + BUSY_US);
	else if (ai_schedule_get_next_us(schedule) != 0 && !ai_loop_schedule_is_disabled())
		wake_at(pass, MAX(ai_schedule_get_next_us(schedule), now_us));

	g_object_get(schedule, "watch-url", &url, NULL);

	if (url != NULL && ai_schedule_get_state(schedule) == AI_SCHEDULE_STATE_ACTIVE)
	{
		WatchWanted *wanted = g_new0(WatchWanted, 1);

		wanted->id = g_strdup(id);
		wanted->url = g_steal_pointer(&url);
		g_object_get(schedule, "watch-state", &wanted->state, NULL);
		pass->watches = g_list_prepend(pass->watches, wanted);
	}
}

static Pass *
run_pass(AiScheduler *self, const gchar *only_id, gint64 now_us)
{
	Pass  *pass = g_new0(Pass, 1);
	GList *ids = only_id != NULL ? g_list_prepend(NULL, g_strdup(only_id)) : list_ids(self);
	GList *l;

	for (l = ids; l != NULL; l = l->next)
		pass_one(self, l->data, now_us, pass);

	g_list_free_full(ids, g_free);
	return pass;
}

static void
emit_events(AiScheduler *self, Pass *pass)
{
	GList *l;

	for (l = pass->events; l != NULL; l = l->next)
	{
		Event *event = l->data;

		if (event->signal == SIGNAL_RUN_STARTED)
			g_signal_emit(self, signals[SIGNAL_RUN_STARTED], 0, event->schedule_id, event->label, event->run_id,
			              event->text);
		else if (event->signal == SIGNAL_RUN_CHANGED)
			g_signal_emit(self, signals[SIGNAL_RUN_CHANGED], 0, event->schedule_id, event->label, event->run_id,
			              event->outcome, event->text);
		else
			g_signal_emit(self, signals[SIGNAL_NOTICE], 0, event->text);
	}
}

/**
 * ai_scheduler_poll:
 * @self: a scheduler
 * @only_id: (nullable): one schedule, or %NULL for all
 * @now_us: real time in microseconds
 * @next_us: (out) (optional): when to call again at the latest, or 0 when
 *   nothing is waiting
 * @error: (nullable): return location for a #GError
 *
 * One pass: learn how the runs in progress went, and start what is due.
 * It blocks; the signals are emitted from this call, on this thread. With
 * %AI_LOOP_DISABLE set nothing is started.
 *
 * Returns: how many runs started, or -1 when @only_id is not an id
 */
gint
ai_scheduler_poll(AiScheduler *self, const gchar *only_id, gint64 now_us, gint64 *next_us, GError **error)
{
	Pass *pass;
	gint  started;

	g_return_val_if_fail(AI_IS_SCHEDULER(self), -1);

	if (only_id != NULL && !ai_automation_id_is_valid(only_id))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A schedule id must be a plain identifier.");
		return -1;
	}

	pass = run_pass(self, only_id, now_us);
	started = pass->started;

	if (next_us != NULL)
		*next_us = pass->next_us;

	g_object_ref(self);
	emit_events(self, pass);
	g_object_unref(self);
	pass_free(pass);
	return started;
}

/* ----------------------------------------------------------------
 * On a loop
 * ---------------------------------------------------------------- */

static void
arm(AiScheduler *self, gint64 delay_us);

/* One edit of a schedule on a worker: a pull request changed, a watch has
 * read something, or it ended. */
typedef struct
{
	gchar   *id;
	gchar   *prompt;
	gchar   *watch_state;
	gboolean over;
} WatchNews;

static void
watch_news_free(WatchNews *news)
{
	g_free(news->id);
	g_free(news->prompt);
	g_free(news->watch_state);
	g_free(news);
}

static gboolean
edit_watch(AiSchedule *schedule, gpointer data, GError **error)
{
	WatchNews *news = data;

	g_object_set(schedule, "watch-state", news->watch_state, NULL);

	if (news->prompt != NULL)
	{
		g_autofree gchar *own = NULL;
		g_autofree gchar *whole = NULL;

		g_object_get(schedule, "prompt", &own, NULL);
		whole = g_strconcat(own, "\n\n", news->prompt, NULL);

		/* A full queue loses this one; the next change says it again. */
		if (!ai_schedule_trigger(schedule, "pull-request", whole, g_get_real_time(), error))
			return FALSE;
	}

	/* It is over. What is waiting to run still does: the last change --
	 * it was merged -- is usually in there. */
	if (news->over)
		g_object_set(schedule, "watch-url", NULL, NULL);

	return TRUE;
}

static void
watch_news_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	WatchNews        *news = data;
	g_autoptr(GError) error = NULL;

	(void)cancellable;

	if (!ai_scheduler_edit(source, news->id, edit_watch, news, &error))
		g_debug("schedules: cannot record a change for %s: %s", news->id, error != NULL ? error->message : "");

	g_task_return_boolean(task, TRUE);
}

static void
on_watch_news_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	(void)user_data;
	g_task_propagate_boolean(G_TASK(result), NULL);
	ai_scheduler_wake(AI_SCHEDULER(source));
}

/* Takes @prompt. */
static void
send_watch_news(AiScheduler *self, AiWatch *watch, gchar *prompt, gboolean over)
{
	g_autoptr(GTask) task = g_task_new(self, NULL, on_watch_news_done, NULL);
	WatchNews       *news = g_new0(WatchNews, 1);

	news->id = g_strdup(g_object_get_data(G_OBJECT(watch), "schedule-id"));
	news->prompt = prompt;
	news->watch_state = ai_watch_dup_state(watch);
	news->over = over;
	g_task_set_task_data(task, news, (GDestroyNotify)watch_news_free);
	g_task_run_in_thread(task, watch_news_thread);
}

static void
on_watch_changed(AiWatch *watch, gpointer user_data)
{
	GList *changes = ai_watch_take_changes(watch);

	send_watch_news(user_data, watch, ai_watch_dup_prompt(watch, changes), FALSE);
	g_list_free_full(changes, g_object_unref);
}

static void
on_watch_polled(AiWatch *watch, const gchar *error_text, gpointer user_data)
{
	if (error_text != NULL)
		g_debug("schedules: %s: %s", ai_watch_get_url(watch), error_text);
	else if (!ai_watch_has_changes(watch))
		send_watch_news(user_data, watch, NULL, FALSE);
}

static void
on_watch_finished(AiWatch *watch, const gchar *reason, gpointer user_data)
{
	g_autofree gchar *text = g_strdup_printf("No longer watching %s: %s", ai_watch_get_url(watch), reason);

	send_watch_news(user_data, watch, NULL, TRUE);
	g_signal_emit(user_data, signals[SIGNAL_NOTICE], 0, text);
}

static void
watch_drop(gpointer watch)
{
	ai_watch_stop(watch);
}

/* Make the running watches the ones the schedules ask for. */
static void
sync_watches(AiScheduler *self, Pass *pass)
{
	g_autoptr(GHashTable) wanted_ids = g_hash_table_new(g_str_hash, g_str_equal);
	GHashTableIter        iter;
	gpointer              key;
	gpointer              value;
	GList                *l;

	for (l = self->watches_enabled ? pass->watches : NULL; l != NULL; l = l->next)
	{
		WatchWanted       *wanted = l->data;
		AiWatch           *running = g_hash_table_lookup(self->watches, wanted->id);
		g_autoptr(AiWatch) watch = NULL;
		g_autoptr(GError)  error = NULL;

		watch = ai_watch_new(wanted->url, &error);

		if (watch == NULL)
		{
			g_debug("schedules: %s: %s", wanted->id, error->message);
			continue;
		}

		g_hash_table_add(wanted_ids, wanted->id);

		if (running != NULL && g_strcmp0(ai_watch_get_url(running), ai_watch_get_url(watch)) == 0)
			continue;

		if (running != NULL)
			watch_drop(running);

		ai_watch_restore_state(watch, wanted->state);
		g_object_set_data_full(G_OBJECT(watch), "schedule-id", g_strdup(wanted->id), g_free);
		g_signal_connect_object(watch, "changed", G_CALLBACK(on_watch_changed), self, G_CONNECT_DEFAULT);
		g_signal_connect_object(watch, "polled", G_CALLBACK(on_watch_polled), self, G_CONNECT_DEFAULT);
		g_signal_connect_object(watch, "finished", G_CALLBACK(on_watch_finished), self, G_CONNECT_DEFAULT);
		ai_watch_start(watch);
		g_hash_table_replace(self->watches, g_strdup(wanted->id), g_steal_pointer(&watch));
	}

	g_hash_table_iter_init(&iter, self->watches);

	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		if (!g_hash_table_contains(wanted_ids, key))
		{
			watch_drop(value);
			g_hash_table_iter_remove(&iter);
		}
	}
}

/* Every thread that was waiting for a usage limit, whoever started it:
 * after a reboot this is the one program that is there. */
static void
wake_all(AiScheduler *self)
{
	g_autolist(AiThreadRecord) records = ai_thread_record_list(self->thread_store, NULL);
	GList                     *l;

	for (l = records; l != NULL; l = l->next)
	{
		gint64 resume_us = 0;

		g_object_get(l->data, "resume-us", &resume_us, NULL);

		if (resume_us > 0)
			wake_from_limit(self, ai_thread_record_get_id(l->data));
	}
}

static void
poll_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	(void)data;
	(void)cancellable;

	if (!ai_loop_schedule_is_disabled() && g_atomic_int_compare_and_exchange(&((AiScheduler *)source)->woken, 0, 1))
		wake_all(source);

	g_task_return_pointer(task, run_pass(source, NULL, g_get_real_time()), (GDestroyNotify)pass_free);
}

static void
on_polled(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiScheduler *self = AI_SCHEDULER(source);
	Pass        *pass = g_task_propagate_pointer(G_TASK(result), NULL);
	gint64       delay;

	(void)user_data;
	self->polling = FALSE;

	/* Runs that started are on disk and are found next time; only the
	 * telling is lost. */
	if (!self->started)
	{
		pass_free(pass);
		return;
	}

	emit_events(self, pass);

	if (self->started)
	{
		sync_watches(self, pass);
		delay = pass->next_us == 0 ? IDLE_US : CLAMP(pass->next_us - g_get_real_time(), MIN_DELAY_US, IDLE_US);
		arm(self, self->again ? 0 : delay);
	}

	self->again = FALSE;
	pass_free(pass);
}

static gboolean
on_due(gpointer user_data)
{
	AiScheduler     *self = user_data;
	g_autoptr(GTask) task = NULL;

	g_clear_pointer(&self->source, g_source_unref);

	if (self->polling)
	{
		self->again = TRUE;
		return G_SOURCE_REMOVE;
	}

	self->polling = TRUE;
	task = g_task_new(self, NULL, on_polled, NULL);
	g_task_set_source_tag(task, on_due);
	g_task_run_in_thread(task, poll_thread);
	return G_SOURCE_REMOVE;
}

static void
arm(AiScheduler *self, gint64 delay_us)
{
	if (self->source != NULL)
	{
		g_source_destroy(self->source);
		g_clear_pointer(&self->source, g_source_unref);
	}

	self->source = g_timeout_source_new((guint)(delay_us / 1000));
	g_source_set_callback(self->source, on_due, self, NULL);
	g_source_attach(self->source, g_main_context_get_thread_default());
}

/**
 * ai_scheduler_start:
 * @self: a scheduler
 *
 * Polls from the thread-default main context, on a worker: at every slot,
 * once a second while something runs, and every five seconds otherwise to
 * pick up what other programs asked for. Also watches pull requests,
 * unless #AiScheduler:watches is off. Take ai_scheduler_claim() first.
 */
void
ai_scheduler_start(AiScheduler *self)
{
	g_return_if_fail(AI_IS_SCHEDULER(self));

	if (self->started)
		return;

	self->started = TRUE;
	g_atomic_int_set(&self->woken, 0);
	arm(self, 0);
}

/**
 * ai_scheduler_stop:
 * @self: a scheduler
 *
 * Starts nothing more and emits nothing more. Runs in progress are
 * processes of their own and go on. A poll that is out finishes by
 * itself; ai_scheduler_is_polling() says when it has.
 */
void
ai_scheduler_stop(AiScheduler *self)
{
	GHashTableIter iter;
	gpointer       value;

	g_return_if_fail(AI_IS_SCHEDULER(self));
	self->started = FALSE;
	self->again = FALSE;

	if (self->source != NULL)
	{
		g_source_destroy(self->source);
		g_clear_pointer(&self->source, g_source_unref);
	}

	if (self->watches == NULL)
		return;

	g_hash_table_iter_init(&iter, self->watches);

	while (g_hash_table_iter_next(&iter, NULL, &value))
		watch_drop(value);

	g_hash_table_remove_all(self->watches);
}

/**
 * ai_scheduler_wake:
 * @self: a scheduler
 *
 * Polls now instead of at the next time, when this process has just
 * changed something. Does nothing unless it is started.
 */
void
ai_scheduler_wake(AiScheduler *self)
{
	g_return_if_fail(AI_IS_SCHEDULER(self));

	if (!self->started)
		return;

	if (self->polling)
		self->again = TRUE;
	else
		arm(self, 0);
}

/**
 * ai_scheduler_is_polling:
 * @self: a scheduler
 *
 * Returns: whether a poll is out on a worker
 */
gboolean
ai_scheduler_is_polling(AiScheduler *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULER(self), FALSE);
	return self->polling;
}
