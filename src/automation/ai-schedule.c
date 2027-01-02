/*
 * ai-schedule.c - One schedule that outlives a session
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiLoopSchedule belongs to a session that is open; this belongs to
 * nobody, so a run is a new process and the whole truth is its file. It
 * is state and rules only: no clock (every function takes now_us), no
 * file, no process. AiScheduler does those.
 *
 * Time. A schedule carries an IANA zone and is read in it, wherever the
 * machine is:
 *
 *  - Fixed times (daily, weekly, cron with a fixed hour and minute) run
 *    exactly once a day. A time the clocks jump over runs at the instant it
 *    would have been without the jump (02:30 reads 03:30 that day); a time
 *    that happens twice runs the first time.
 *  - Spans (every, and cron with a `*` hour or minute) follow real time:
 *    both passes of a repeated hour, none of a skipped one.
 */

#include "config.h"

#include <stdio.h>
#include <stdlib.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-schedule-private.h"
#include "core/ai-error.h"
#include "core/ai-permission-mode.h"
#include "core/ai-json-util.h"
#include "harness/ai-loop.h"

#define MAX_RUNS        50
#define MAX_PENDING     20
#define PROMPT_MAX      (64 * 1024)
#define MIN_EVERY_US    (60 * (gint64)G_USEC_PER_SEC)
#define MAX_EVERY_US    (366 * 86400 * (gint64)G_USEC_PER_SEC)
#define DAY             ((gint64)86400)
/* 1970-01-01 as a GDate julian day. */
#define EPOCH_JULIAN    719163
/* 29 February comes round within this, whatever the century does. */
#define SEARCH_DAYS     (366 * 9)
#define DEFAULT_TURNS   50
#define DEFAULT_TIME_US (60 * 60 * (gint64)G_USEC_PER_SEC)
#define MAX_TIME_US     (7 * 86400 * (gint64)G_USEC_PER_SEC)

typedef struct
{
	gchar            *run_id;
	gchar            *trigger;
	gchar            *thread_id;
	gchar            *detail;
	gint64            slot_us;
	gint64            started_us;
	gint64            ended_us;
	AiScheduleOutcome outcome;
} Run;

typedef struct
{
	gchar *trigger;
	gchar *prompt;
} Pending;

/* The string properties, in one table: get, set, free and the file. */
enum
{
	TEXT_NAME,
	TEXT_PROMPT,
	TEXT_DIRECTORY,
	TEXT_PROVIDER,
	TEXT_MODEL,
	TEXT_PERMISSION,
	TEXT_THREAD_ID,
	TEXT_WATCH_URL,
	TEXT_WATCH_STATE,
	TEXT_HOOK_TOKEN,
	TEXT_HOOK_SECRET,
	TEXT_HOOK_SIGNATURE_HEADER,
	TEXT_HOOK_DEDUPE,
	N_TEXT
};

static const struct
{
	const gchar *name;
	const gchar *blurb;
	gboolean     writable;
} TEXTS[N_TEXT] = {
	{ "name", "A short label", TRUE },
	{ "prompt", "What each run asks", TRUE },
	{ "directory", "The working directory", TRUE },
	{ "provider", "The provider's canonical name; NULL is the saved default", TRUE },
	{ "model", "The model; NULL is the provider's default", TRUE },
	{ "permission", "The permission mode; supervised unless a person chose another", FALSE },
	{ "thread-id", "The thread a `same` schedule continues", TRUE },
	{ "watch-url", "A pull request whose changes start a run", TRUE },
	{ "watch-state", "What the pull request watch last saw", TRUE },
	{ "hook-token", "The unguessable part of the webhook address", FALSE },
	{ "hook-secret", "The HMAC-SHA256 signing secret", FALSE },
	{ "hook-signature-header", "The header carrying the signature", TRUE },
	{ "hook-dedupe", "`header:NAME` or `body.path` naming a delivery's id", TRUE }
};

enum
{
	PROP_WORKTREE = N_TEXT + 1,
	PROP_MISSED,
	PROP_TARGET,
	PROP_MAX_TURNS,
	PROP_MAX_DURATION_US,
	PROP_MAX_COST_MICROS,
	PROP_HOOK_RATE,
	PROP_HOOK_TOLERANCE,
	PROP_ALLOW_NETWORK,
	PROP_RESUME_AT_RESET,
	N_PROPS
};

struct _AiSchedule
{
	GObject          parent_instance;
	gchar           *id;
	gchar           *revision;
	gchar           *text[N_TEXT];
	gchar          **filters;

	AiScheduleKind   kind;
	AiScheduleState  state;
	AiScheduleMissed missed;
	AiScheduleTarget target;
	gboolean         worktree;

	gchar           *zone_id;
	GTimeZone       *zone;
	gint64           at_us;
	gint64           every_us;
	gint64           anchor_us;
	gchar           *cron_text;
	AiCron           cron;
	gboolean         cron_spans;

	gint64           created_us;
	gint64           next_us;
	guint            max_turns;
	gint64           max_duration_us;
	gint64           max_cost_micros;
	guint            hook_rate;
	guint            hook_tolerance;
	gboolean         allow_network;
	gboolean         resume_at_reset;

	gchar           *running_id;
	GPtrArray       *runs;      /* Run, newest first */
	GPtrArray       *pending;   /* Pending, oldest first */
};

static GParamSpec *properties[N_PROPS];

/**
 * AiSchedule:
 *
 * When a prompt runs, what it may do and spend, and its runs so far.
 */
G_DEFINE_FINAL_TYPE(AiSchedule, ai_schedule, G_TYPE_OBJECT)

/* ----------------------------------------------------------------
 * Words
 * ---------------------------------------------------------------- */

static const GEnumValue kind_values[] = {
	{ AI_SCHEDULE_KIND_ONCE, "AI_SCHEDULE_KIND_ONCE", "once" },
	{ AI_SCHEDULE_KIND_EVERY, "AI_SCHEDULE_KIND_EVERY", "every" },
	{ AI_SCHEDULE_KIND_DAILY, "AI_SCHEDULE_KIND_DAILY", "daily" },
	{ AI_SCHEDULE_KIND_WEEKLY, "AI_SCHEDULE_KIND_WEEKLY", "weekly" },
	{ AI_SCHEDULE_KIND_CRON, "AI_SCHEDULE_KIND_CRON", "cron" },
	{ AI_SCHEDULE_KIND_EVENT, "AI_SCHEDULE_KIND_EVENT", "event" },
	{ 0, NULL, NULL }
};

static const GEnumValue state_values[] = {
	{ AI_SCHEDULE_STATE_ACTIVE, "AI_SCHEDULE_STATE_ACTIVE", "active" },
	{ AI_SCHEDULE_STATE_PAUSED, "AI_SCHEDULE_STATE_PAUSED", "paused" },
	{ AI_SCHEDULE_STATE_FINISHED, "AI_SCHEDULE_STATE_FINISHED", "finished" },
	{ 0, NULL, NULL }
};

static const GEnumValue missed_values[] = {
	{ AI_SCHEDULE_MISSED_CATCH_UP, "AI_SCHEDULE_MISSED_CATCH_UP", "catch-up" },
	{ AI_SCHEDULE_MISSED_SKIP, "AI_SCHEDULE_MISSED_SKIP", "skip" },
	{ 0, NULL, NULL }
};

static const GEnumValue target_values[] = {
	{ AI_SCHEDULE_TARGET_NEW, "AI_SCHEDULE_TARGET_NEW", "new" },
	{ AI_SCHEDULE_TARGET_SAME, "AI_SCHEDULE_TARGET_SAME", "same" },
	{ 0, NULL, NULL }
};

static const GEnumValue outcome_values[] = {
	{ AI_SCHEDULE_OUTCOME_RUNNING, "AI_SCHEDULE_OUTCOME_RUNNING", "running" },
	{ AI_SCHEDULE_OUTCOME_NEEDS_YOU, "AI_SCHEDULE_OUTCOME_NEEDS_YOU", "needs-you" },
	{ AI_SCHEDULE_OUTCOME_DONE, "AI_SCHEDULE_OUTCOME_DONE", "done" },
	{ AI_SCHEDULE_OUTCOME_FAILED, "AI_SCHEDULE_OUTCOME_FAILED", "failed" },
	{ AI_SCHEDULE_OUTCOME_STOPPED, "AI_SCHEDULE_OUTCOME_STOPPED", "stopped" },
	{ AI_SCHEDULE_OUTCOME_MISSED, "AI_SCHEDULE_OUTCOME_MISSED", "missed" },
	{ AI_SCHEDULE_OUTCOME_SKIPPED, "AI_SCHEDULE_OUTCOME_SKIPPED", "skipped" },
	{ 0, NULL, NULL }
};

#define DEFINE_ENUM(function, TypeName, values)                              \
GType                                                                        \
function(void)                                                               \
{                                                                            \
	static gsize type = 0;                                                   \
                                                                             \
	if (g_once_init_enter(&type))                                            \
		g_once_init_leave(&type, g_enum_register_static(TypeName, values));  \
                                                                             \
	return (GType)type;                                                      \
}

DEFINE_ENUM(ai_schedule_kind_get_type, "AiScheduleKind", kind_values)
DEFINE_ENUM(ai_schedule_state_get_type, "AiScheduleState", state_values)
DEFINE_ENUM(ai_schedule_missed_get_type, "AiScheduleMissed", missed_values)
DEFINE_ENUM(ai_schedule_target_get_type, "AiScheduleTarget", target_values)
DEFINE_ENUM(ai_schedule_outcome_get_type, "AiScheduleOutcome", outcome_values)

static const gchar *
nick_of(const GEnumValue *values, gint value)
{
	guint i;

	for (i = 0; values[i].value_nick != NULL; i++)
	{
		if (values[i].value == value)
			return values[i].value_nick;
	}

	return "unknown";
}

static gboolean
value_of(const GEnumValue *values, const gchar *nick, gint *value)
{
	guint i;

	for (i = 0; values[i].value_nick != NULL; i++)
	{
		if (g_strcmp0(values[i].value_nick, nick) == 0)
		{
			*value = values[i].value;
			return TRUE;
		}
	}

	return FALSE;
}

/**
 * ai_schedule_kind_to_string:
 * @kind: a kind
 *
 * Returns: (transfer none): the word every frontend shows
 */
const gchar *
ai_schedule_kind_to_string(AiScheduleKind kind)
{
	return nick_of(kind_values, (gint)kind);
}

/**
 * ai_schedule_state_to_string:
 * @state: a state
 *
 * Returns: (transfer none): the word every frontend shows
 */
const gchar *
ai_schedule_state_to_string(AiScheduleState state)
{
	return nick_of(state_values, (gint)state);
}

/**
 * ai_schedule_outcome_to_string:
 * @outcome: an outcome
 *
 * Returns: (transfer none): the word every frontend shows
 */
const gchar *
ai_schedule_outcome_to_string(AiScheduleOutcome outcome)
{
	return nick_of(outcome_values, (gint)outcome);
}

/**
 * ai_schedule_when_help:
 *
 * The ways to say when, one per line, for `--help` and a slash command.
 *
 * Returns: (transfer none): the text
 */
const gchar *
ai_schedule_when_help(void)
{
	return "  once 2027-01-05 09:00     at that local time\n"
	       "  in 30m                    once, that long from now\n"
	       "  every 2h                  every span of real time, one minute or more\n"
	       "  daily 09:00               each day\n"
	       "  weekdays 09:00            Monday to Friday\n"
	       "  weekly mon,thu 09:00      on those days\n"
	       "  cron 0 9 * * 1-5          five cron fields, or @hourly @daily @weekly @monthly\n"
	       "  event                     only when a webhook, a PR change or you start it\n";
}

/* ----------------------------------------------------------------
 * Object
 * ---------------------------------------------------------------- */

static void
run_free(gpointer data)
{
	Run *run = data;

	g_free(run->run_id);
	g_free(run->trigger);
	g_free(run->thread_id);
	g_free(run->detail);
	g_free(run);
}

static void
pending_free(gpointer data)
{
	Pending *pending = data;

	g_free(pending->trigger);
	g_free(pending->prompt);
	g_free(pending);
}

void
ai_schedule_ticket_clear(AiScheduleTicket *ticket)
{
	g_free(ticket->run_id);
	g_free(ticket->trigger);
	g_free(ticket->prompt);
	memset(ticket, 0, sizeof *ticket);
}

static void
ai_schedule_finalize(GObject *object)
{
	AiSchedule *self = AI_SCHEDULE(object);
	guint       i;

	for (i = 0; i < N_TEXT; i++)
		g_free(self->text[i]);

	g_free(self->id);
	g_free(self->revision);
	g_free(self->zone_id);
	g_free(self->cron_text);
	g_free(self->running_id);
	g_strfreev(self->filters);
	g_clear_pointer(&self->zone, g_time_zone_unref);
	g_ptr_array_unref(self->runs);
	g_ptr_array_unref(self->pending);
	G_OBJECT_CLASS(ai_schedule_parent_class)->finalize(object);
}

static void
ai_schedule_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiSchedule *self = AI_SCHEDULE(object);

	if (id >= 1 && id <= N_TEXT)
	{
		g_value_set_string(value, self->text[id - 1]);
		return;
	}

	switch (id)
	{
	case PROP_WORKTREE:
		g_value_set_boolean(value, self->worktree);
		break;
	case PROP_MISSED:
		g_value_set_enum(value, (gint)self->missed);
		break;
	case PROP_TARGET:
		g_value_set_enum(value, (gint)self->target);
		break;
	case PROP_MAX_TURNS:
		g_value_set_uint(value, self->max_turns);
		break;
	case PROP_MAX_DURATION_US:
		g_value_set_int64(value, self->max_duration_us);
		break;
	case PROP_MAX_COST_MICROS:
		g_value_set_int64(value, self->max_cost_micros);
		break;
	case PROP_HOOK_RATE:
		g_value_set_uint(value, self->hook_rate);
		break;
	case PROP_HOOK_TOLERANCE:
		g_value_set_uint(value, self->hook_tolerance);
		break;
	case PROP_ALLOW_NETWORK:
		g_value_set_boolean(value, self->allow_network);
		break;
	case PROP_RESUME_AT_RESET:
		g_value_set_boolean(value, self->resume_at_reset);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
		break;
	}
}

static void
take_text(AiSchedule *self, guint index, gchar *value)
{
	/* An empty string means "not set" for every one of these. */
	if (value != NULL && value[0] == '\0')
		g_clear_pointer(&value, g_free);

	if (g_strcmp0(self->text[index], value) == 0)
	{
		g_free(value);
		return;
	}

	g_free(self->text[index]);
	self->text[index] = value;
	g_object_notify_by_pspec(G_OBJECT(self), properties[index + 1]);
}

static void
ai_schedule_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiSchedule *self = AI_SCHEDULE(object);

	if (id >= 1 && id <= N_TEXT)
	{
		gchar *text = g_value_dup_string(value);

		if (text != NULL && !g_utf8_validate(text, -1, NULL))
		{
			gchar *valid = g_utf8_make_valid(text, -1);

			g_free(text);
			text = valid;
		}

		if (id - 1 == TEXT_NAME && text != NULL)
		{
			gchar *line = ai_automation_clean_line(text, 80);

			g_free(text);
			text = line;
		}

		/* Another pull request is another baseline. */
		if (id - 1 == TEXT_WATCH_URL && g_strcmp0(text, self->text[TEXT_WATCH_URL]) != 0)
			take_text(self, TEXT_WATCH_STATE, NULL);

		take_text(self, id - 1, text);
		return;
	}

	switch (id)
	{
	case PROP_WORKTREE:
		self->worktree = g_value_get_boolean(value);
		break;
	case PROP_MISSED:
		self->missed = (AiScheduleMissed)g_value_get_enum(value);
		break;
	case PROP_TARGET:
		self->target = (AiScheduleTarget)g_value_get_enum(value);
		break;
	case PROP_HOOK_RATE:
		self->hook_rate = g_value_get_uint(value);
		break;
	case PROP_HOOK_TOLERANCE:
		self->hook_tolerance = g_value_get_uint(value);
		break;
	case PROP_ALLOW_NETWORK:
		self->allow_network = g_value_get_boolean(value);
		break;
	case PROP_RESUME_AT_RESET:
		self->resume_at_reset = g_value_get_boolean(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
		return;
	}

	g_object_notify_by_pspec(object, pspec);
}

static void
ai_schedule_class_init(AiScheduleClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	guint         i;

	object_class->finalize = ai_schedule_finalize;
	object_class->get_property = ai_schedule_get_property;
	object_class->set_property = ai_schedule_set_property;

	for (i = 0; i < N_TEXT; i++)
	{
		properties[i + 1] = g_param_spec_string(TEXTS[i].name, TEXTS[i].name, TEXTS[i].blurb, NULL,
			(TEXTS[i].writable ? G_PARAM_READWRITE : G_PARAM_READABLE) |
			G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	}

	/**
	 * AiSchedule:worktree:
	 *
	 * Whether a new thread works in a git worktree of its own.
	 */
	properties[PROP_WORKTREE] = g_param_spec_boolean("worktree", "Worktree",
		"Give each new thread a git worktree of its own", FALSE,
		G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:missed:
	 *
	 * What happens to a slot nothing was there to run.
	 */
	properties[PROP_MISSED] = g_param_spec_enum("missed", "Missed",
		"What happens to a slot that passed", AI_TYPE_SCHEDULE_MISSED, AI_SCHEDULE_MISSED_CATCH_UP,
		G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:target:
	 *
	 * Whether a run starts a thread or continues one.
	 */
	properties[PROP_TARGET] = g_param_spec_enum("target", "Target",
		"A new thread per run, or the same one", AI_TYPE_SCHEDULE_TARGET, AI_SCHEDULE_TARGET_NEW,
		G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:max-turns:
	 *
	 * Model steps one run may take. Set with ai_schedule_set_bounds().
	 */
	properties[PROP_MAX_TURNS] = g_param_spec_uint("max-turns", "Max turns",
		"Model steps one run may take", 1, 1000, DEFAULT_TURNS,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:max-duration-us:
	 *
	 * Working time one run may take, in microseconds. Time spent waiting
	 * for a person is not counted.
	 */
	properties[PROP_MAX_DURATION_US] = g_param_spec_int64("max-duration-us", "Max duration",
		"Microseconds one run may work", MIN_EVERY_US, MAX_TIME_US, DEFAULT_TIME_US,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:max-cost-micros:
	 *
	 * What one run may cost, in millionths of a US dollar; 0 is no bound.
	 * It can only be kept with a provider that reports its cost.
	 */
	properties[PROP_MAX_COST_MICROS] = g_param_spec_int64("max-cost-micros", "Max cost",
		"Micro-dollars one run may cost; 0 is no bound", 0, G_MAXINT64, 0,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:hook-tolerance:
	 *
	 * For a sender that signs the time too (`Stripe-Signature`,
	 * `X-Slack-Signature`): how many seconds that time may be from now.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_HOOK_TOLERANCE] = g_param_spec_uint("hook-tolerance", "Hook tolerance",
		"How old a signed time may be, in seconds", 10, 86400, 300, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:allow-network:
	 *
	 * Whether a run started by somebody else's text, a webhook or a pull
	 * request, keeps the schedule's permission mode. Without it such a
	 * run asks before it runs a command, uses the network or reads
	 * outside its directory, since that text can tell it to send a file
	 * somewhere. It is the schedule's owner who sets this; nothing that
	 * arrives can.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_ALLOW_NETWORK] = g_param_spec_boolean("allow-network", "Allow network",
		"Whether runs started by text from outside keep the permission mode", FALSE,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:resume-at-reset:
	 *
	 * Whether a run that stops at the account's usage limit goes on by
	 * itself, once, when it is over; see #AiThreadRecord:resume-at-reset.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_RESUME_AT_RESET] = g_param_spec_boolean("resume-at-reset", "Resume at reset",
		"Whether a run goes on by itself when a usage limit is over", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiSchedule:hook-rate:
	 *
	 * Webhook deliveries accepted per minute.
	 */
	properties[PROP_HOOK_RATE] = g_param_spec_uint("hook-rate", "Hook rate",
		"Webhook deliveries accepted per minute", 1, 600, 30,
		G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

/* ----------------------------------------------------------------
 * Time
 * ---------------------------------------------------------------- */

static gboolean
install_zone(AiSchedule *self, const gchar *identifier)
{
	GTimeZone *zone = g_time_zone_new_identifier(identifier);

	if (zone == NULL)
		return FALSE;

	g_clear_pointer(&self->zone, g_time_zone_unref);
	self->zone = zone;
	g_free(self->zone_id);
	self->zone_id = g_strdup(identifier);
	return TRUE;
}

static void
ai_schedule_init(AiSchedule *self)
{
	g_autoptr(GTimeZone) local = g_time_zone_new_local();

	self->id = g_strdup_printf("%08x", g_random_int());
	self->kind = AI_SCHEDULE_KIND_EVENT;
	self->runs = g_ptr_array_new_with_free_func(run_free);
	self->pending = g_ptr_array_new_with_free_func(pending_free);
	self->filters = g_new0(gchar *, 1);
	self->max_turns = DEFAULT_TURNS;
	self->max_duration_us = DEFAULT_TIME_US;
	self->hook_rate = 30;
	self->hook_tolerance = 300;
	self->text[TEXT_PERMISSION] = g_strdup("supervised");
	self->text[TEXT_HOOK_SIGNATURE_HEADER] = g_strdup("X-Hub-Signature-256");

	/* Named now, so moving the machine does not move the schedule. */
	if (!install_zone(self, g_time_zone_get_identifier(local)) && !install_zone(self, "UTC"))
		g_assert_not_reached();
}

/**
 * ai_schedule_new:
 * @prompt: what each run asks
 *
 * An event schedule in the machine's time zone, supervised, with a new
 * thread per run. Call ai_schedule_set_when() to give it a time.
 *
 * Returns: (transfer full): a new schedule
 */
AiSchedule *
ai_schedule_new(const gchar *prompt)
{
	g_return_val_if_fail(prompt != NULL, NULL);

	return g_object_new(AI_TYPE_SCHEDULE, "prompt", prompt, NULL);
}

static gint64
offset_at(GTimeZone *zone, gint64 utc)
{
	gint interval = g_time_zone_find_interval(zone, G_TIME_TYPE_UNIVERSAL, utc);

	return interval >= 0 ? g_time_zone_get_offset(zone, interval) : 0;
}

/*
 * The instant a wall-clock reading names. Two offsets can apply around a
 * change; the earliest instant that really reads @local wins, which is the
 * first pass of a repeated hour. When neither does the reading was jumped
 * over, and the offset from before the jump gives the instant it would
 * have been.
 */
static gint64
resolve_local(GTimeZone *zone, gint64 local)
{
	gint64   before = offset_at(zone, local - DAY);
	gint64   after = offset_at(zone, local + DAY);
	gint64   a = local - before;
	gint64   b = local - after;
	gboolean a_reads = offset_at(zone, a) == before;
	gboolean b_reads = offset_at(zone, b) == after;

	if (a_reads && b_reads)
		return MIN(a, b);

	return b_reads && !a_reads ? b : a;
}

static gint64
floor_div(gint64 value, gint64 by)
{
	gint64 result = value / by;

	return value % by < 0 ? result - 1 : result;
}

/* The next instant after @after (seconds) the cron fields name, or 0. */
static gint64
cron_next(AiSchedule *self, gint64 after)
{
	gint64 first = floor_div(after + offset_at(self->zone, after), DAY);
	gint64 day;

	for (day = first; day < first + SEARCH_DAYS; day++)
	{
		GDate     date;
		struct tm when;
		gint64    best = 0;
		gint      hour;
		gint      minute;

		g_date_clear(&date, 1);
		g_date_set_julian(&date, (guint32)(day + EPOCH_JULIAN));
		memset(&when, 0, sizeof when);
		when.tm_mday = g_date_get_day(&date);
		when.tm_mon = (gint)g_date_get_month(&date) - 1;
		when.tm_wday = (gint)g_date_get_weekday(&date) % 7;

		if (self->cron_spans)
		{
			/* Real minutes of this local day, whatever its length. */
			gint64 cursor = MAX(floor_div(after, 60) * 60 + 60, resolve_local(self->zone, day * DAY));
			gint64 end = resolve_local(self->zone, (day + 1) * DAY);

			for (; cursor < end; cursor += 60)
			{
				gint64 local = cursor + offset_at(self->zone, cursor);
				gint64 in_day = local - floor_div(local, DAY) * DAY;

				when.tm_hour = (gint)(in_day / 3600);
				when.tm_min = (gint)(in_day % 3600 / 60);

				if (ai_cron_matches(&self->cron, &when))
					return cursor;
			}

			continue;
		}

		for (hour = 0; hour < 24; hour++)
		{
			for (minute = 0; minute < 60; minute++)
			{
				gint64 at;

				when.tm_hour = hour;
				when.tm_min = minute;

				if (!ai_cron_matches(&self->cron, &when))
					continue;

				at = resolve_local(self->zone, day * DAY + hour * 3600 + minute * 60);

				if (at > after && (best == 0 || at < best))
					best = at;
			}
		}

		if (best != 0)
			return best;
	}

	return 0;
}

/**
 * ai_schedule_compute_next:
 * @self: a schedule
 * @after_us: an instant in microseconds
 *
 * The first slot strictly after @after_us, from the definition alone:
 * nothing is changed and the state is not looked at. Call it with its own
 * answer to preview the slots that follow.
 *
 * Returns: microseconds since the Unix epoch, or 0 when there is none
 */
gint64
ai_schedule_compute_next(AiSchedule *self, gint64 after_us)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), 0);

	switch (self->kind)
	{
	case AI_SCHEDULE_KIND_ONCE:
		return self->at_us > after_us ? self->at_us : 0;

	case AI_SCHEDULE_KIND_EVERY:
		if (after_us < self->anchor_us)
			return self->anchor_us + self->every_us;

		return self->anchor_us + ((after_us - self->anchor_us) / self->every_us + 1) * self->every_us;

	case AI_SCHEDULE_KIND_DAILY:
	case AI_SCHEDULE_KIND_WEEKLY:
	case AI_SCHEDULE_KIND_CRON:
		return cron_next(self, floor_div(after_us, G_USEC_PER_SEC)) * G_USEC_PER_SEC;

	case AI_SCHEDULE_KIND_EVENT:
	default:
		return 0;
	}
}

static const gchar *const DAYS[] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };
static const gchar *const MONTHS[] = {
	"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"
};

/* Names to numbers, and `N-7` to what the field parser can read. */
static gchar *
cron_field_normalize(const gchar *field, const gchar *const *names, guint n_names, guint base)
{
	g_autofree gchar *lower = g_ascii_strdown(field, -1);
	GString          *out = g_string_new(NULL);
	const gchar      *cursor = lower;

	while (*cursor != '\0')
	{
		guint i;

		for (i = 0; i < n_names; i++)
		{
			if (strncmp(cursor, names[i], 3) == 0)
				break;
		}

		if (i < n_names)
		{
			/* Sunday ending a range is 7, or "fri-sun" runs backwards. */
			gboolean ends_range = n_names == 7 && i == 0 && cursor > lower && cursor[-1] == '-';

			g_string_append_printf(out, "%u", ends_range ? 7 : i + base);
			cursor += 3;
		}
		else
			g_string_append_c(out, *cursor++);
	}

	if (n_names == 7)
	{
		g_auto(GStrv) parts = g_strsplit(out->str, ",", -1);
		guint         i;

		for (i = 0; parts[i] != NULL; i++)
		{
			if (g_ascii_isdigit(parts[i][0]) && g_strcmp0(parts[i] + 1, "-7") == 0 && parts[i][0] < '7')
			{
				gchar *fixed = parts[i][0] == '6' ? g_strdup("6,0") : g_strdup_printf("%c-6,0", parts[i][0]);

				g_free(parts[i]);
				parts[i] = fixed;
			}
		}

		g_string_free(out, TRUE);
		return g_strjoinv(",", parts);
	}

	return g_string_free(out, FALSE);
}

/* Install cron text. The text kept is the text given, so it reads back. */
static gboolean
install_cron(AiSchedule *self, const gchar *text, GError **error)
{
	static const struct { const gchar *name; const gchar *fields; } ALIASES[] = {
		{ "@hourly", "0 * * * *" }, { "@daily", "0 0 * * *" }, { "@midnight", "0 0 * * *" },
		{ "@weekly", "0 0 * * 0" }, { "@monthly", "0 0 1 * *" },
		{ "@yearly", "0 0 1 1 *" }, { "@annually", "0 0 1 1 *" }
	};
	g_autoptr(GPtrArray) fields = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv)        words = NULL;
	g_autofree gchar    *joined = NULL;
	AiCron               cron;
	guint                i;

	for (i = 0; i < G_N_ELEMENTS(ALIASES); i++)
	{
		if (g_ascii_strcasecmp(text, ALIASES[i].name) == 0)
			text = ALIASES[i].fields;
	}

	words = g_strsplit_set(text, " \t", -1);

	for (i = 0; words[i] != NULL; i++)
	{
		if (words[i][0] == '\0')
			continue;

		if (fields->len == 3)
			g_ptr_array_add(fields, cron_field_normalize(words[i], MONTHS, 12, 1));
		else if (fields->len == 4)
			g_ptr_array_add(fields, cron_field_normalize(words[i], DAYS, 7, 0));
		else
			g_ptr_array_add(fields, g_strdup(words[i]));
	}

	if (fields->len != 5)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "A cron expression needs five fields: minute hour day month weekday.");
		return FALSE;
	}

	joined = g_strjoin(" ", (gchar *)fields->pdata[0], (gchar *)fields->pdata[1], (gchar *)fields->pdata[2],
	                   (gchar *)fields->pdata[3], (gchar *)fields->pdata[4], NULL);

	if (!ai_cron_parse(&cron, joined, error))
	{
		g_prefix_error(error, "'%s': ", text);
		return FALSE;
	}

	self->cron = cron;
	self->cron_spans = ((gchar *)fields->pdata[0])[0] == '*' || ((gchar *)fields->pdata[1])[0] == '*';
	g_free(self->cron_text);
	self->cron_text = g_strdup(text);
	return TRUE;
}

static gboolean
parse_clock(const gchar *text, gint *hour, gint *minute)
{
	guint  h;
	guint  m;
	gint   used = 0;

	if (text == NULL || sscanf(text, "%2u:%2u%n", &h, &m, &used) != 2 || text[used] != '\0' ||
	    h > 23 || m > 59)
		return FALSE;

	*hour = (gint)h;
	*minute = (gint)m;
	return TRUE;
}

/* "2027-01-05 09:00[:30]", in the schedule's zone unless it has an offset. */
static gint64
parse_moment(AiSchedule *self, const gchar *text)
{
	g_autoptr(GDateTime) exact = g_date_time_new_from_iso8601(text, NULL);
	guint                year, month, day, hour, minute, second = 0;
	gint                 used = 0;
	gint                 n;
	GDate                date;

	if (exact != NULL)
		return g_date_time_to_unix(exact) * G_USEC_PER_SEC;

	n = sscanf(text, "%4u-%2u-%2u%*1[ T]%2u:%2u%n", &year, &month, &day, &hour, &minute, &used);

	if (n != 5)
		return 0;

	if (text[used] == ':')
	{
		gint more = 0;

		if (sscanf(text + used, ":%2u%n", &second, &more) != 1)
			return 0;

		used += more;
	}

	if (text[used] != '\0' || hour > 23 || minute > 59 || second > 59 ||
	    !g_date_valid_dmy((GDateDay)day, (GDateMonth)month, (GDateYear)year))
		return 0;

	g_date_clear(&date, 1);
	g_date_set_dmy(&date, (GDateDay)day, (GDateMonth)month, (GDateYear)year);
	return resolve_local(self->zone, ((gint64)g_date_get_julian(&date) - EPOCH_JULIAN) * DAY +
	                     hour * 3600 + minute * 60 + second) * G_USEC_PER_SEC;
}

/* "every 2h", "every 2 hours", "in 30m" */
static gboolean
parse_span(const gchar *text, gint64 *span_us)
{
	g_autofree gchar *packed = g_strdup(text);
	gchar            *to = packed;
	const gchar      *from;
	gint64            seconds;

	for (from = packed; *from != '\0'; from++)
	{
		if (!g_ascii_isspace(*from))
			*to++ = *from;
	}

	*to = '\0';

	if (!ai_cron_parse_duration(packed, &seconds))
		return FALSE;

	*span_us = seconds * G_USEC_PER_SEC;
	return TRUE;
}

/* The next slot from now, and whether there is anything left to run. */
static void
rearm(AiSchedule *self, gint64 now_us)
{
	self->next_us = ai_schedule_compute_next(self, now_us);

	if (self->kind == AI_SCHEDULE_KIND_ONCE && self->next_us == 0)
		self->state = AI_SCHEDULE_STATE_FINISHED;
	else if (self->state == AI_SCHEDULE_STATE_FINISHED)
		self->state = AI_SCHEDULE_STATE_ACTIVE;
}

/**
 * ai_schedule_set_when:
 * @self: a schedule
 * @when: the time in words; see ai_schedule_when_help()
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Gives the schedule its time, read in its zone: set the zone first. A
 * finished once schedule given a new moment is active again. A time that
 * never comes (`cron 0 0 31 2 *`) or has passed is refused.
 *
 * Returns: %TRUE on success; on failure the schedule is unchanged
 */
gboolean
ai_schedule_set_when(AiSchedule *self, const gchar *when, gint64 now_us, GError **error)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *verb = NULL;
	g_autofree gchar *rest = NULL;
	gchar            *space;
	gint              hour;
	gint              minute;

	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	text = g_strstrip(g_strdup(when != NULL ? when : ""));
	space = strpbrk(text, " \t");
	verb = g_ascii_strdown(text, space != NULL ? space - text : -1);
	rest = g_strstrip(g_strdup(space != NULL ? space : ""));

	if ((g_str_equal(verb, "event") && rest[0] == '\0') ||
	    (g_str_equal(verb, "on") && g_ascii_strcasecmp(rest, "event") == 0))
	{
		self->kind = AI_SCHEDULE_KIND_EVENT;
	}
	else if (g_str_equal(verb, "every") || g_str_equal(verb, "in"))
	{
		gint64 span = 0;

		if (!parse_span(rest, &span) || span < MIN_EVERY_US || span > MAX_EVERY_US)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "'%s' is not a span such as 10m, 2h or 1d (one minute to a year).", rest);
			return FALSE;
		}

		if (verb[0] == 'e')
		{
			self->kind = AI_SCHEDULE_KIND_EVERY;
			self->every_us = span;
			self->anchor_us = now_us;
		}
		else
		{
			self->kind = AI_SCHEDULE_KIND_ONCE;
			self->at_us = now_us + span;
		}
	}
	else if (g_str_equal(verb, "once") || g_str_equal(verb, "at"))
	{
		gint64 at = parse_moment(self, rest);

		if (at == 0)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "'%s' is not a time such as 2027-01-05 09:00.", rest);
			return FALSE;
		}

		if (at <= now_us)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "%s has passed.", rest);
			return FALSE;
		}

		self->kind = AI_SCHEDULE_KIND_ONCE;
		self->at_us = at;
	}
	else if (g_str_equal(verb, "daily") || g_str_equal(verb, "weekdays") || g_str_equal(verb, "weekly"))
	{
		g_autofree gchar *days = NULL;
		g_autofree gchar *cron = NULL;
		const gchar      *clock = rest;

		if (g_str_equal(verb, "weekdays"))
			days = g_strdup("1-5");
		else if (g_str_equal(verb, "weekly"))
		{
			clock = strpbrk(rest, " \t");
			days = g_strndup(rest, clock != NULL ? (gsize)(clock - rest) : strlen(rest));

			while (clock != NULL && g_ascii_isspace(*clock))
				clock++;
		}
		else
			days = g_strdup("*");

		if (!parse_clock(clock, &hour, &minute))
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "'%s %s' needs a 24-hour time%s, such as %s09:00.", verb, rest,
			            g_str_equal(verb, "weekly") ? " after its days" : "",
			            g_str_equal(verb, "weekly") ? "weekly mon,thu " : "");
			return FALSE;
		}

		cron = g_strdup_printf("%d %d * * %s", minute, hour, days);

		if (!install_cron(self, cron, error))
			return FALSE;

		self->kind = g_str_equal(verb, "daily") ? AI_SCHEDULE_KIND_DAILY : AI_SCHEDULE_KIND_WEEKLY;
	}
	else
	{
		/* `cron FIELDS`, or the fields alone. */
		const gchar       *fields = g_str_equal(verb, "cron") ? rest : text;
		g_autofree gchar  *previous = NULL;
		AiCron             cron = self->cron;
		gboolean           spans = self->cron_spans;

		if (!g_str_equal(verb, "cron") && text[0] != '@' && text[0] != '*' && !g_ascii_isdigit(text[0]))
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "'%s' is not a time. Use one of:\n%s", text, ai_schedule_when_help());
			return FALSE;
		}

		previous = g_strdup(self->cron_text);

		if (!install_cron(self, fields, error))
			return FALSE;

		if (cron_next(self, floor_div(now_us, G_USEC_PER_SEC)) == 0)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "'%s' never comes.", fields);
			g_free(self->cron_text);
			self->cron_text = g_steal_pointer(&previous);
			self->cron = cron;
			self->cron_spans = spans;
			return FALSE;
		}

		self->kind = AI_SCHEDULE_KIND_CRON;
	}

	if (self->created_us == 0)
		self->created_us = now_us;

	rearm(self, now_us);
	return TRUE;
}

/**
 * ai_schedule_dup_when:
 * @self: a schedule
 *
 * The time in the words ai_schedule_set_when() reads.
 *
 * Returns: (transfer full): the text
 */
gchar *
ai_schedule_dup_when(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), NULL);

	switch (self->kind)
	{
	case AI_SCHEDULE_KIND_ONCE:
	{
		gint64               at = self->at_us / G_USEC_PER_SEC;
		gint64               local = at + offset_at(self->zone, at);
		g_autoptr(GDateTime) reading = g_date_time_new_from_unix_utc(local);

		return g_date_time_format(reading, local % 60 == 0 ? "once %Y-%m-%d %H:%M" : "once %Y-%m-%d %H:%M:%S");
	}

	case AI_SCHEDULE_KIND_EVERY:
	{
		gint64 minutes = self->every_us / (60 * G_USEC_PER_SEC);

		if (minutes * 60 * G_USEC_PER_SEC != self->every_us)
			return g_strdup_printf("every %" G_GINT64_FORMAT "s", self->every_us / G_USEC_PER_SEC);

		if (minutes % (24 * 60) == 0)
			return g_strdup_printf("every %" G_GINT64_FORMAT "d", minutes / (24 * 60));

		return minutes % 60 == 0
			? g_strdup_printf("every %" G_GINT64_FORMAT "h", minutes / 60)
			: g_strdup_printf("every %" G_GINT64_FORMAT "m", minutes);
	}

	case AI_SCHEDULE_KIND_DAILY:
	case AI_SCHEDULE_KIND_WEEKLY:
	{
		g_auto(GStrv) fields = g_strsplit(self->cron_text, " ", 5);
		gint          hour;
		gint          minute;

		/* A file edited by hand may hold any five fields here. */
		if (g_strv_length(fields) != 5)
			return g_strdup_printf("cron %s", self->cron_text);

		hour = atoi(fields[1]);
		minute = atoi(fields[0]);

		if (self->kind == AI_SCHEDULE_KIND_DAILY)
			return g_strdup_printf("daily %02d:%02d", hour, minute);

		if (g_str_equal(fields[4], "1-5"))
			return g_strdup_printf("weekdays %02d:%02d", hour, minute);

		return g_strdup_printf("weekly %s %02d:%02d", fields[4], hour, minute);
	}

	case AI_SCHEDULE_KIND_CRON:
		return g_strdup_printf("cron %s", self->cron_text);

	case AI_SCHEDULE_KIND_EVENT:
	default:
		return g_strdup("event");
	}
}

/**
 * ai_schedule_get_time_zone:
 * @self: a schedule
 *
 * Returns: (transfer none): the IANA zone its times are read in
 */
const gchar *
ai_schedule_get_time_zone(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), NULL);
	return self->zone_id;
}

/**
 * ai_schedule_set_time_zone:
 * @self: a schedule
 * @identifier: an IANA zone such as `America/New_York`
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Moves daily, weekly and cron slots to that zone's clock. A once
 * schedule keeps its instant.
 *
 * Returns: %FALSE when no such zone is known
 */
gboolean
ai_schedule_set_time_zone(AiSchedule *self, const gchar *identifier, gint64 now_us, GError **error)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	if (identifier == NULL || identifier[0] == '\0' || !install_zone(self, identifier))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "No time zone '%s'. Use a name such as America/New_York.",
		            identifier != NULL ? identifier : "");
		return FALSE;
	}

	if (self->kind != AI_SCHEDULE_KIND_ONCE && self->kind != AI_SCHEDULE_KIND_EVERY)
		rearm(self, now_us);

	return TRUE;
}

/* ----------------------------------------------------------------
 * Settings with a rule
 * ---------------------------------------------------------------- */

/**
 * ai_schedule_get_id:
 * @self: a schedule
 *
 * Returns: (transfer none): eight hex characters
 */
const gchar *
ai_schedule_get_id(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), NULL);
	return self->id;
}

/**
 * ai_schedule_get_kind:
 * @self: a schedule
 *
 * Returns: what makes it due
 */
AiScheduleKind
ai_schedule_get_kind(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), AI_SCHEDULE_KIND_EVENT);
	return self->kind;
}

/**
 * ai_schedule_get_state:
 * @self: a schedule
 *
 * Returns: whether it runs
 */
AiScheduleState
ai_schedule_get_state(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), AI_SCHEDULE_STATE_PAUSED);
	return self->state;
}

/**
 * ai_schedule_get_next_us:
 * @self: a schedule
 *
 * Returns: the next slot in microseconds, or 0 when it is not waiting for
 *   one (paused, finished, or an event schedule)
 */
gint64
ai_schedule_get_next_us(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), 0);
	return self->state == AI_SCHEDULE_STATE_ACTIVE ? self->next_us : 0;
}

static gboolean
permission_is_known(const gchar *mode)
{
	AiPermissionMode known;

	return ai_permission_mode_from_string(mode, &known) && known != AI_PERMISSION_MODE_DEFAULT;
}

/**
 * ai_schedule_set_permission:
 * @self: a schedule
 * @mode: `supervised`, `accept-edits`, `auto`, `full-access` or `plan`
 * @error: (nullable): return location for a #GError
 *
 * What a run may do without asking. This is the only way to loosen a
 * schedule, and only something a person typed may call it: a run nobody
 * is watching otherwise stays supervised, whatever the saved defaults of
 * the provider say.
 *
 * Returns: %FALSE for an unknown mode
 */
gboolean
ai_schedule_set_permission(AiSchedule *self, const gchar *mode, GError **error)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	if (!permission_is_known(mode))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' is not a permission mode. Use supervised, accept-edits, auto, full-access or plan.",
		            mode != NULL ? mode : "");
		return FALSE;
	}

	take_text(self, TEXT_PERMISSION, g_strdup(mode));
	return TRUE;
}

/**
 * ai_schedule_set_bounds:
 * @self: a schedule
 * @max_turns: model steps per run (1 to 1000), or 0 to leave it
 * @max_duration_us: working time per run (one minute to seven days), or 0
 *   to leave it
 * @max_cost_micros: micro-dollars per run, 0 for no bound, or -1 to leave it
 * @error: (nullable): return location for a #GError
 *
 * What one run may spend. Every run has a step and a time bound; there is
 * no unbounded run.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_schedule_set_bounds(
	AiSchedule  *self,
	guint        max_turns,
	gint64       max_duration_us,
	gint64       max_cost_micros,
	GError     **error
){
	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	if (max_turns > 1000)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A run is limited to 1000 turns.");
		return FALSE;
	}

	if (max_duration_us != 0 && (max_duration_us < MIN_EVERY_US || max_duration_us > MAX_TIME_US))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "A run's time bound is one minute to seven days.");
		return FALSE;
	}

	if (max_turns != 0)
		self->max_turns = max_turns;

	if (max_duration_us != 0)
		self->max_duration_us = max_duration_us;

	if (max_cost_micros >= 0)
		self->max_cost_micros = max_cost_micros;

	return TRUE;
}

/**
 * ai_schedule_pause:
 * @self: a schedule
 * @error: (nullable): return location for a #GError
 *
 * Keeps it without running it. A run in progress finishes; deliveries
 * waiting to run are dropped, and a paused schedule refuses new ones.
 *
 * Returns: %FALSE when it has already finished
 */
gboolean
ai_schedule_pause(AiSchedule *self, GError **error)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	if (self->state == AI_SCHEDULE_STATE_FINISHED)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Schedule %s has finished. Give it a new time to use it again.", self->id);
		return FALSE;
	}

	self->state = AI_SCHEDULE_STATE_PAUSED;
	g_ptr_array_set_size(self->pending, 0);
	return TRUE;
}

/**
 * ai_schedule_resume:
 * @self: a schedule
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Runs again from the next slot. Slots that passed while it was paused
 * are not missed, so no policy applies to them.
 *
 * Returns: %FALSE when it has finished
 */
gboolean
ai_schedule_resume(AiSchedule *self, gint64 now_us, GError **error)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	if (self->state == AI_SCHEDULE_STATE_PAUSED)
	{
		self->state = AI_SCHEDULE_STATE_ACTIVE;
		rearm(self, now_us);
	}

	if (self->state == AI_SCHEDULE_STATE_FINISHED)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "Schedule %s has finished. Give it a new time to use it again.", self->id);
		return FALSE;
	}

	return TRUE;
}

/**
 * ai_schedule_trigger:
 * @self: a schedule
 * @trigger: what started it, such as `manual`, `webhook` or `pull-request`
 * @prompt: (nullable): the whole prompt for this run, or %NULL for the
 *   schedule's own
 * @now_us: real time in microseconds
 * @error: (nullable): return location for a #GError
 *
 * Asks for a run now. It waits behind a run in progress: one schedule
 * never runs twice at once. Only `manual` runs a paused or finished
 * schedule, and that leaves its state alone.
 *
 * Returns: %FALSE when it is paused, or 20 runs are already waiting
 */
gboolean
ai_schedule_trigger(AiSchedule *self, const gchar *trigger, const gchar *prompt, gint64 now_us, GError **error)
{
	Pending *pending;

	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);
	g_return_val_if_fail(trigger != NULL, FALSE);
	(void)now_us;

	if (self->state != AI_SCHEDULE_STATE_ACTIVE && g_strcmp0(trigger, "manual") != 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERVICE_UNAVAILABLE, "Schedule %s is %s.", self->id,
		            ai_schedule_state_to_string(self->state));
		return FALSE;
	}

	if (self->pending->len >= MAX_PENDING)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED,
		            "Schedule %s already has %d runs waiting.", self->id, MAX_PENDING);
		return FALSE;
	}

	if (prompt != NULL && strlen(prompt) > 4 * PROMPT_MAX)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "The prompt is too long.");
		return FALSE;
	}

	pending = g_new0(Pending, 1);
	pending->trigger = ai_automation_clean_line(trigger, 40);
	pending->prompt = g_strdup(prompt);
	g_ptr_array_add(self->pending, pending);
	return TRUE;
}

/**
 * ai_schedule_new_hook_secret:
 *
 * Returns: (transfer full): a signing secret, 256 bits from the kernel
 */
gchar *
ai_schedule_new_hook_secret(void)
{
	return ai_automation_new_token();
}

/**
 * ai_schedule_enable_hook:
 * @self: a schedule
 * @secret: (nullable): the HMAC-SHA256 secret the sender signs with, or
 *   %NULL to accept the address alone
 * @error: (nullable): return location for a #GError
 *
 * Gives the schedule a new webhook address. The old one stops working.
 *
 * Returns: %FALSE when @secret is shorter than 16 bytes
 */
gboolean
ai_schedule_enable_hook(AiSchedule *self, const gchar *secret, GError **error)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	if (secret != NULL && (strlen(secret) < 16 || !g_utf8_validate(secret, -1, NULL)))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "A signing secret needs at least 16 bytes of text.");
		return FALSE;
	}

	take_text(self, TEXT_HOOK_TOKEN, ai_automation_new_token());
	take_text(self, TEXT_HOOK_SECRET, g_strdup(secret));
	return TRUE;
}

/**
 * ai_schedule_disable_hook:
 * @self: a schedule
 *
 * Forgets the webhook address and its secret.
 */
void
ai_schedule_disable_hook(AiSchedule *self)
{
	g_return_if_fail(AI_IS_SCHEDULE(self));
	take_text(self, TEXT_HOOK_TOKEN, NULL);
	take_text(self, TEXT_HOOK_SECRET, NULL);
}

/**
 * ai_schedule_set_hook_filters:
 * @self: a schedule
 * @filters: (nullable) (array zero-terminated=1): conditions such as
 *   `body.action=opened`, `body.draft!=true` or `header:X-GitHub-Event=push`
 * @error: (nullable): return location for a #GError
 *
 * A delivery runs only when every condition holds. The right side is
 * compared as text, and may list alternatives with `|`.
 *
 * Returns: %FALSE when a condition cannot be read
 */
gboolean
ai_schedule_set_hook_filters(AiSchedule *self, const gchar *const *filters, GError **error)
{
	guint i;

	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	for (i = 0; filters != NULL && filters[i] != NULL; i++)
	{
		const gchar *equals = strchr(filters[i], '=');

		if (equals == NULL || i >= 20 || strlen(filters[i]) > 1000 ||
		    (!g_str_has_prefix(filters[i], "body.") && !g_str_has_prefix(filters[i], "header:")))
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "'%s' is not a condition such as body.action=opened.", filters[i]);
			return FALSE;
		}
	}

	g_strfreev(self->filters);
	self->filters = filters != NULL ? g_strdupv((gchar **)filters) : g_new0(gchar *, 1);
	return TRUE;
}

/**
 * ai_schedule_dup_hook_filters:
 * @self: a schedule
 *
 * Returns: (transfer full) (array zero-terminated=1): the conditions
 */
gchar **
ai_schedule_dup_hook_filters(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), NULL);
	return g_strdupv(self->filters);
}

/* ----------------------------------------------------------------
 * Runs
 * ---------------------------------------------------------------- */

static Run *
add_run(AiSchedule *self, const gchar *trigger, gint64 slot_us, gint64 now_us, AiScheduleOutcome outcome)
{
	Run *run = g_new0(Run, 1);

	run->run_id = ai_automation_new_revision();
	run->trigger = g_strdup(trigger);
	run->slot_us = slot_us;
	run->started_us = now_us;
	run->outcome = outcome;

	if (outcome != AI_SCHEDULE_OUTCOME_RUNNING)
		run->ended_us = now_us;

	g_ptr_array_insert(self->runs, 0, run);

	while (self->runs->len > MAX_RUNS)
		g_ptr_array_remove_index(self->runs, self->runs->len - 1);

	return run;
}

static Run *
find_run(AiSchedule *self, const gchar *run_id)
{
	guint i;

	for (i = 0; run_id != NULL && i < self->runs->len; i++)
	{
		Run *run = g_ptr_array_index(self->runs, i);

		if (g_strcmp0(run->run_id, run_id) == 0)
			return run;
	}

	return NULL;
}

/* Slots from the armed one up to now: what one record stands for. */
static gchar *
describe_missed(AiSchedule *self, gint64 now_us)
{
	gint64 cursor = self->next_us;
	guint  n = 1;

	while (n < 1000 && (cursor = ai_schedule_compute_next(self, cursor)) != 0 && cursor <= now_us)
		n++;

	return n == 1 ? NULL : g_strdup_printf("%u%s slots", n, n >= 1000 ? " or more" : "");
}

/*
 * What should start now, if anything. Takes it: the slot is advanced and
 * the run recorded before the caller starts a process, so a crash in
 * between loses one run and never repeats one. @changed says whether the
 * schedule has to be saved even when nothing starts.
 */
gboolean
ai_schedule_take_due(AiSchedule *self, gint64 now_us, AiScheduleTicket *ticket, gboolean *changed)
{
	Run *run;

	memset(ticket, 0, sizeof *ticket);
	*changed = FALSE;

	if (self->running_id != NULL)
	{
		/* One at a time. Under `skip` the slot is gone; under
		 * `catch-up` it stays due and fires once when this one ends. */
		if (self->state == AI_SCHEDULE_STATE_ACTIVE && self->next_us != 0 && self->next_us <= now_us &&
		    self->missed == AI_SCHEDULE_MISSED_SKIP)
		{
			g_autofree gchar *detail = describe_missed(self, now_us);

			run = add_run(self, "schedule", self->next_us, now_us, AI_SCHEDULE_OUTCOME_SKIPPED);
			run->detail = g_strconcat("the last run was still going", detail != NULL ? "; " : NULL, detail, NULL);
			rearm(self, now_us);
			*changed = TRUE;
		}

		return FALSE;
	}

	if (self->pending->len > 0)
	{
		Pending *pending = g_ptr_array_index(self->pending, 0);

		run = add_run(self, pending->trigger, now_us, now_us, AI_SCHEDULE_OUTCOME_RUNNING);
		ticket->prompt = g_strdup(pending->prompt != NULL ? pending->prompt : self->text[TEXT_PROMPT]);
		g_ptr_array_remove_index(self->pending, 0);
	}
	else
	{
		gboolean late;
		gint64   slot = self->next_us;

		if (self->state != AI_SCHEDULE_STATE_ACTIVE || slot == 0 || slot > now_us)
			return FALSE;

		late = now_us - slot > AI_SCHEDULE_GRACE_US;

		if (late && self->missed == AI_SCHEDULE_MISSED_SKIP)
		{
			run = add_run(self, "schedule", slot, now_us, AI_SCHEDULE_OUTCOME_MISSED);
			run->detail = describe_missed(self, now_us);
			rearm(self, now_us);
			*changed = TRUE;
			return FALSE;
		}

		run = add_run(self, late ? "catch-up" : "schedule", slot, now_us, AI_SCHEDULE_OUTCOME_RUNNING);
		ticket->prompt = g_strdup(self->text[TEXT_PROMPT]);
		rearm(self, now_us);
	}

	g_free(self->running_id);
	self->running_id = g_strdup(run->run_id);
	ticket->run_id = g_strdup(run->run_id);
	ticket->trigger = g_strdup(run->trigger);
	ticket->slot_us = run->slot_us;
	*changed = TRUE;
	return TRUE;
}

/*
 * How a run stands. Returns whether anything changed, so an unchanged
 * poll writes nothing.
 */
gboolean
ai_schedule_note_run(
	AiSchedule        *self,
	const gchar       *run_id,
	AiScheduleOutcome  outcome,
	const gchar       *thread_id,
	const gchar       *detail,
	gint64             now_us
){
	Run     *run = find_run(self, run_id);
	gboolean final = outcome != AI_SCHEDULE_OUTCOME_RUNNING && outcome != AI_SCHEDULE_OUTCOME_NEEDS_YOU;

	if (run == NULL || run->ended_us != 0)
		return FALSE;

	if (thread_id == NULL)
		thread_id = run->thread_id;

	if (run->outcome == outcome && g_strcmp0(run->thread_id, thread_id) == 0 &&
	    g_strcmp0(run->detail, detail) == 0 && !final)
		return FALSE;

	run->outcome = outcome;

	if (g_strcmp0(run->thread_id, thread_id) != 0)
	{
		g_free(run->thread_id);
		run->thread_id = g_strdup(thread_id);
	}

	g_free(run->detail);
	run->detail = detail != NULL ? ai_automation_clean_line(detail, 300) : NULL;

	if (thread_id != NULL && self->target == AI_SCHEDULE_TARGET_SAME)
		take_text(self, TEXT_THREAD_ID, g_strdup(thread_id));

	if (final)
	{
		run->ended_us = now_us;

		if (g_strcmp0(self->running_id, run_id) == 0)
			g_clear_pointer(&self->running_id, g_free);
	}

	return TRUE;
}

/**
 * ai_schedule_get_n_runs:
 * @self: a schedule
 *
 * Returns: how many runs are remembered, at most 50
 */
guint
ai_schedule_get_n_runs(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), 0);
	return self->runs->len;
}

/**
 * ai_schedule_get_run:
 * @self: a schedule
 * @index: zero-based, newest first
 * @run_id: (out) (optional) (transfer none): the run
 * @trigger: (out) (optional) (transfer none): `schedule`, `catch-up`,
 *   `manual`, `webhook` or `pull-request`
 * @slot_us: (out) (optional): the slot it was for
 * @started_us: (out) (optional): when it started
 * @ended_us: (out) (optional): when it ended, or 0
 * @outcome: (out) (optional): how it stands
 * @thread_id: (out) (optional) (transfer none) (nullable): its thread
 * @detail: (out) (optional) (transfer none) (nullable): a sentence
 *
 * Returns: %FALSE when there is no such run
 */
gboolean
ai_schedule_get_run(
	AiSchedule         *self,
	guint               index,
	const gchar       **run_id,
	const gchar       **trigger,
	gint64             *slot_us,
	gint64             *started_us,
	gint64             *ended_us,
	AiScheduleOutcome  *outcome,
	const gchar       **thread_id,
	const gchar       **detail
){
	Run *run;

	g_return_val_if_fail(AI_IS_SCHEDULE(self), FALSE);

	if (index >= self->runs->len)
		return FALSE;

	run = g_ptr_array_index(self->runs, index);

	if (run_id != NULL)
		*run_id = run->run_id;
	if (trigger != NULL)
		*trigger = run->trigger;
	if (slot_us != NULL)
		*slot_us = run->slot_us;
	if (started_us != NULL)
		*started_us = run->started_us;
	if (ended_us != NULL)
		*ended_us = run->ended_us;
	if (outcome != NULL)
		*outcome = run->outcome;
	if (thread_id != NULL)
		*thread_id = run->thread_id;
	if (detail != NULL)
		*detail = run->detail;

	return TRUE;
}

/**
 * ai_schedule_get_running_id:
 * @self: a schedule
 *
 * Returns: (transfer none) (nullable): the run in progress, or %NULL
 */
const gchar *
ai_schedule_get_running_id(AiSchedule *self)
{
	g_return_val_if_fail(AI_IS_SCHEDULE(self), NULL);
	return self->running_id;
}

/* ----------------------------------------------------------------
 * Saying it
 * ---------------------------------------------------------------- */

/**
 * ai_schedule_dup_status:
 * @self: a schedule
 * @now_us: real time in microseconds
 *
 * "needs you", "running", "active, next in 4m", "paused", "finished".
 *
 * Returns: (transfer full): the text
 */
gchar *
ai_schedule_dup_status(AiSchedule *self, gint64 now_us)
{
	Run              *run;
	g_autofree gchar *relative = NULL;

	g_return_val_if_fail(AI_IS_SCHEDULE(self), NULL);
	run = find_run(self, self->running_id);

	if (run != NULL)
		return g_strdup(run->outcome == AI_SCHEDULE_OUTCOME_NEEDS_YOU ? "needs you" : "running");

	if (self->pending->len > 0)
		return g_strdup("starting");

	if (self->state != AI_SCHEDULE_STATE_ACTIVE || self->next_us == 0)
		return g_strdup(self->state == AI_SCHEDULE_STATE_ACTIVE ? "active, waiting for an event"
		                                                       : ai_schedule_state_to_string(self->state));

	relative = ai_loop_format_relative(self->next_us - now_us);
	return g_strdup_printf("active, next %s", relative);
}

/**
 * ai_schedule_dup_line:
 * @self: a schedule
 * @now_us: real time in microseconds
 *
 * Returns: (transfer full): one line: id, status, time, name or prompt
 */
gchar *
ai_schedule_dup_line(AiSchedule *self, gint64 now_us)
{
	g_autofree gchar *status = ai_schedule_dup_status(self, now_us);
	g_autofree gchar *when = ai_schedule_dup_when(self);
	g_autofree gchar *label = NULL;

	label = ai_automation_clean_line(self->text[TEXT_NAME] != NULL ? self->text[TEXT_NAME]
	                                                              : self->text[TEXT_PROMPT], 60);
	return g_strdup_printf("%s  %s  %s  %s", self->id, status, when, label);
}

/**
 * ai_schedule_dup_details:
 * @self: a schedule
 * @now_us: real time in microseconds
 *
 * Returns: (transfer full): everything about it, over several lines. A
 *   webhook is reported as on or signed; its address and secret are not
 *   in the text
 */
gchar *
ai_schedule_dup_details(AiSchedule *self, gint64 now_us)
{
	GString          *out = g_string_new(NULL);
	g_autofree gchar *status = ai_schedule_dup_status(self, now_us);
	g_autofree gchar *when = ai_schedule_dup_when(self);
	g_autofree gchar *span = ai_loop_format_duration(self->max_duration_us);
	guint             i;

	g_string_append_printf(out, "Schedule %s%s%s\n  Status      %s\n  When        %s (%s)\n", self->id,
	                       self->text[TEXT_NAME] != NULL ? "  " : "",
	                       self->text[TEXT_NAME] != NULL ? self->text[TEXT_NAME] : "", status, when, self->zone_id);

	if (ai_schedule_get_next_us(self) != 0)
	{
		g_autofree gchar *next = ai_automation_format_time(self->next_us, self->zone);

		g_string_append_printf(out, "  Next        %s\n", next);
	}

	g_string_append_printf(out, "  Missed      %s\n  Thread      %s%s%s\n  Directory   %s%s\n  Provider    %s%s%s\n"
	                       "  Permission  %s\n  Bounds      %u turns, %s",
	                       nick_of(missed_values, (gint)self->missed),
	                       self->target == AI_SCHEDULE_TARGET_SAME ? "the same one each time" : "a new one each time",
	                       self->text[TEXT_THREAD_ID] != NULL ? ": " : "",
	                       self->text[TEXT_THREAD_ID] != NULL ? self->text[TEXT_THREAD_ID] : "",
	                       self->text[TEXT_DIRECTORY] != NULL ? self->text[TEXT_DIRECTORY] : "(home)",
	                       self->worktree ? ", in a worktree" : "",
	                       self->text[TEXT_PROVIDER] != NULL ? self->text[TEXT_PROVIDER] : "(saved default)",
	                       self->text[TEXT_MODEL] != NULL ? " / " : "",
	                       self->text[TEXT_MODEL] != NULL ? self->text[TEXT_MODEL] : "",
	                       self->text[TEXT_PERMISSION], self->max_turns, span);

	if (self->max_cost_micros > 0)
		g_string_append_printf(out, ", $%.2f", (gdouble)self->max_cost_micros / 1e6);

	if (self->resume_at_reset)
		g_string_append(out, "; goes on once after a usage limit");

	g_string_append_c(out, '\n');

	if (self->allow_network)
		g_string_append(out, "  Network     allowed, also when text from outside starts a run\n");
	else if (self->text[TEXT_WATCH_URL] != NULL || self->text[TEXT_HOOK_TOKEN] != NULL)
		g_string_append(out, "  Network     a run that text from outside starts asks first, as it does for commands\n");

	if (self->text[TEXT_WATCH_URL] != NULL)
		g_string_append_printf(out, "  Watches     %s\n", self->text[TEXT_WATCH_URL]);

	if (self->text[TEXT_HOOK_TOKEN] != NULL)
		g_string_append_printf(out, "  Webhook     on, %s\n",
		                       self->text[TEXT_HOOK_SECRET] != NULL ? "signed" : "not signed");

	for (i = 0; self->filters[i] != NULL; i++)
		g_string_append_printf(out, "  Only when   %s\n", self->filters[i]);

	g_string_append_printf(out, "  Prompt      %s\n", self->text[TEXT_PROMPT] != NULL ? self->text[TEXT_PROMPT] : "");

	for (i = 0; i < self->runs->len && i < 5; i++)
	{
		Run              *run = g_ptr_array_index(self->runs, i);
		g_autofree gchar *at = ai_automation_format_time(run->started_us, self->zone);

		g_string_append_printf(out, "  %s %s  %s (%s)%s%s%s%s\n", i == 0 ? "Runs       " : "           ", at,
		                       ai_schedule_outcome_to_string(run->outcome), run->trigger,
		                       run->thread_id != NULL ? "  thread " : "",
		                       run->thread_id != NULL ? run->thread_id : "",
		                       run->detail != NULL ? "  " : "", run->detail != NULL ? run->detail : "");
	}

	return g_string_free(out, FALSE);
}

static void
serialize_runs(AiSchedule *self, JsonBuilder *builder)
{
	guint i;

	json_builder_set_member_name(builder, "runs");
	json_builder_begin_array(builder);

	for (i = 0; i < self->runs->len; i++)
	{
		Run *run = g_ptr_array_index(self->runs, i);

		json_builder_begin_object(builder);
		ai_automation_add_string(builder, "id", run->run_id);
		ai_automation_add_string(builder, "trigger", run->trigger);
		ai_automation_add_int(builder, "slot_us", run->slot_us);
		ai_automation_add_int(builder, "started_us", run->started_us);
		ai_automation_add_int(builder, "ended_us", run->ended_us);
		ai_automation_add_string(builder, "outcome", ai_schedule_outcome_to_string(run->outcome));
		ai_automation_add_string(builder, "thread", run->thread_id);
		ai_automation_add_string(builder, "detail", run->detail);
		json_builder_end_object(builder);
	}

	json_builder_end_array(builder);
}

/* What the file and the JSON output have in common. */
static void
serialize_common(AiSchedule *self, JsonBuilder *builder)
{
	g_autofree gchar *when = ai_schedule_dup_when(self);

	ai_automation_add_string(builder, "id", self->id);
	ai_automation_add_string(builder, "name", self->text[TEXT_NAME]);
	ai_automation_add_string(builder, "state", ai_schedule_state_to_string(self->state));
	ai_automation_add_string(builder, "kind", ai_schedule_kind_to_string(self->kind));
	ai_automation_add_string(builder, "when", when);
	ai_automation_add_string(builder, "time_zone", self->zone_id);
	ai_automation_add_string(builder, "prompt", self->text[TEXT_PROMPT]);
	ai_automation_add_string(builder, "directory", self->text[TEXT_DIRECTORY]);
	ai_automation_add_boolean(builder, "worktree", self->worktree);
	ai_automation_add_boolean(builder, "allow_network", self->allow_network);
	ai_automation_add_boolean(builder, "resume_at_reset", self->resume_at_reset);
	ai_automation_add_string(builder, "provider", self->text[TEXT_PROVIDER]);
	ai_automation_add_string(builder, "model", self->text[TEXT_MODEL]);
	ai_automation_add_string(builder, "permission", self->text[TEXT_PERMISSION]);
	ai_automation_add_string(builder, "missed", nick_of(missed_values, (gint)self->missed));
	ai_automation_add_string(builder, "target", nick_of(target_values, (gint)self->target));
	ai_automation_add_string(builder, "thread", self->text[TEXT_THREAD_ID]);
	ai_automation_add_int(builder, "max_turns", self->max_turns);
	ai_automation_add_int(builder, "max_duration_us", self->max_duration_us);
	ai_automation_add_int(builder, "max_cost_micros", self->max_cost_micros);
	ai_automation_add_int(builder, "created_us", self->created_us);
	ai_automation_add_int(builder, "next_us", self->next_us);
	ai_automation_add_string(builder, "running", self->running_id);
	ai_automation_add_string(builder, "watch_url", self->text[TEXT_WATCH_URL]);
	ai_automation_add_strv(builder, "hook_filters", (const gchar *const *)self->filters);
	ai_automation_add_string(builder, "hook_signature_header", self->text[TEXT_HOOK_SIGNATURE_HEADER]);
	ai_automation_add_string(builder, "hook_dedupe", self->text[TEXT_HOOK_DEDUPE]);
	ai_automation_add_int(builder, "hook_rate", self->hook_rate);
	ai_automation_add_int(builder, "hook_tolerance", self->hook_tolerance);
}

/**
 * ai_schedule_dup_json:
 * @self: a schedule
 * @now_us: real time in microseconds
 *
 * Everything about it as one JSON object, with the status text every
 * frontend shows. Its webhook address and secret are left out; `hook` and
 * `hook_signed` say whether there are any.
 *
 * Returns: (transfer full): the JSON
 */
gchar *
ai_schedule_dup_json(AiSchedule *self, gint64 now_us)
{
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode)    root = NULL;
	g_autofree gchar      *status = NULL;

	g_return_val_if_fail(AI_IS_SCHEDULE(self), NULL);

	builder = json_builder_new();
	status = ai_schedule_dup_status(self, now_us);
	json_builder_begin_object(builder);
	serialize_common(self, builder);
	ai_automation_add_string(builder, "status", status);
	ai_automation_add_int(builder, "waiting_runs", self->pending->len);
	ai_automation_add_boolean(builder, "hook", self->text[TEXT_HOOK_TOKEN] != NULL);
	ai_automation_add_boolean(builder, "hook_signed", self->text[TEXT_HOOK_SECRET] != NULL);
	serialize_runs(self, builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	return json_to_string(root, FALSE);
}

/* ----------------------------------------------------------------
 * The file
 * ---------------------------------------------------------------- */

const gchar *
ai_schedule_get_revision(AiSchedule *self)
{
	return self->revision;
}

void
ai_schedule_set_revision(AiSchedule *self, const gchar *revision)
{
	g_free(self->revision);
	self->revision = g_strdup(revision);
}

const AiCron *
ai_schedule_peek_cron(AiSchedule *self)
{
	return &self->cron;
}

gint64
ai_schedule_peek_at_us(AiSchedule *self)
{
	return self->at_us;
}

void
ai_schedule_serialize(AiSchedule *self, JsonBuilder *builder)
{
	guint i;

	json_builder_begin_object(builder);
	ai_automation_add_int(builder, "version", 1);
	ai_automation_add_string(builder, "revision", self->revision);
	serialize_common(self, builder);
	ai_automation_add_int(builder, "at_us", self->at_us);
	ai_automation_add_int(builder, "every_us", self->every_us);
	ai_automation_add_int(builder, "anchor_us", self->anchor_us);
	ai_automation_add_string(builder, "cron", self->cron_text);
	ai_automation_add_string(builder, "watch_state", self->text[TEXT_WATCH_STATE]);
	ai_automation_add_string(builder, "hook_token", self->text[TEXT_HOOK_TOKEN]);
	ai_automation_add_string(builder, "hook_secret", self->text[TEXT_HOOK_SECRET]);
	json_builder_set_member_name(builder, "pending");
	json_builder_begin_array(builder);

	for (i = 0; i < self->pending->len; i++)
	{
		Pending *pending = g_ptr_array_index(self->pending, i);

		json_builder_begin_object(builder);
		ai_automation_add_string(builder, "trigger", pending->trigger);
		ai_automation_add_string(builder, "prompt", pending->prompt);
		json_builder_end_object(builder);
	}

	json_builder_end_array(builder);
	serialize_runs(self, builder);
	json_builder_end_object(builder);
}

static gint
read_enum(JsonObject *object, const gchar *name, const GEnumValue *values, gint fallback)
{
	gint value = fallback;

	value_of(values, ai_json_get_string(object, name, ""), &value);
	return value;
}

/*
 * The file is written by this library and may be edited by a person, so a
 * field of the wrong type falls back to the safe value -- supervised, for
 * a permission it does not know. Only a schedule whose time cannot be read
 * is an error: guessing would run something at a time nobody chose.
 */
AiSchedule *
ai_schedule_deserialize(JsonObject *object, const gchar *id, GError **error)
{
	g_autoptr(AiSchedule) self = NULL;
	const gchar          *prompt = ai_json_get_string(object, "prompt", NULL);
	const gchar          *zone = ai_json_get_string(object, "time_zone", "UTC");
	const gchar          *cron = ai_json_get_string(object, "cron", NULL);
	const gchar          *permission = ai_json_get_string(object, "permission", NULL);
	JsonArray            *array;
	gint                  kind;
	guint                 i;

	if (ai_json_get_int(object, "version", 0) != 1 || prompt == NULL || prompt[0] == '\0' ||
	    !value_of(kind_values, ai_json_get_string(object, "kind", ""), &kind))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR,
		            "Schedule %s has no version 1 definition", id);
		return NULL;
	}

	self = ai_schedule_new(prompt);
	g_free(self->id);
	self->id = g_strdup(id);

	if (!install_zone(self, zone))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR, "Schedule %s names no time zone '%s'", id, zone);
		return NULL;
	}

	self->kind = (AiScheduleKind)kind;
	self->at_us = ai_json_get_int(object, "at_us", 0);
	self->every_us = ai_json_get_int(object, "every_us", 0);
	self->anchor_us = ai_json_get_int(object, "anchor_us", 0);

	if (cron != NULL && !install_cron(self, cron, error))
		return NULL;

	if ((self->kind == AI_SCHEDULE_KIND_ONCE && self->at_us <= 0) ||
	    (self->kind == AI_SCHEDULE_KIND_EVERY && (self->every_us < MIN_EVERY_US || self->every_us > MAX_EVERY_US)) ||
	    (self->kind >= AI_SCHEDULE_KIND_DAILY && self->kind <= AI_SCHEDULE_KIND_CRON && self->cron_text == NULL))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR, "Schedule %s has no usable time", id);
		return NULL;
	}

	self->state = (AiScheduleState)read_enum(object, "state", state_values, AI_SCHEDULE_STATE_PAUSED);
	self->missed = (AiScheduleMissed)read_enum(object, "missed", missed_values, AI_SCHEDULE_MISSED_CATCH_UP);
	self->target = (AiScheduleTarget)read_enum(object, "target", target_values, AI_SCHEDULE_TARGET_NEW);
	self->worktree = ai_json_get_boolean(object, "worktree", FALSE);
	self->created_us = ai_json_get_int(object, "created_us", 0);
	self->next_us = MAX(ai_json_get_int(object, "next_us", 0), 0);
	self->max_turns = (guint)CLAMP(ai_json_get_int(object, "max_turns", DEFAULT_TURNS), 1, 1000);
	self->max_duration_us = CLAMP(ai_json_get_int(object, "max_duration_us", DEFAULT_TIME_US), MIN_EVERY_US, MAX_TIME_US);
	self->max_cost_micros = MAX(ai_json_get_int(object, "max_cost_micros", 0), 0);
	self->allow_network = ai_json_get_boolean(object, "allow_network", FALSE);
	self->resume_at_reset = ai_json_get_boolean(object, "resume_at_reset", FALSE);
	self->hook_tolerance = (guint)CLAMP(ai_json_get_int(object, "hook_tolerance", 300), 10, 86400);
	self->hook_rate = (guint)CLAMP(ai_json_get_int(object, "hook_rate", 30), 1, 600);
	self->revision = g_strdup(ai_json_get_string(object, "revision", NULL));
	self->running_id = g_strdup(ai_json_get_string(object, "running", NULL));

	if (permission_is_known(permission))
		take_text(self, TEXT_PERMISSION, g_strdup(permission));

	take_text(self, TEXT_NAME, ai_automation_clean_line(ai_json_get_string(object, "name", ""), 80));
	take_text(self, TEXT_DIRECTORY, g_strdup(ai_json_get_string(object, "directory", NULL)));
	take_text(self, TEXT_PROVIDER, g_strdup(ai_json_get_string(object, "provider", NULL)));
	take_text(self, TEXT_MODEL, g_strdup(ai_json_get_string(object, "model", NULL)));
	take_text(self, TEXT_THREAD_ID, g_strdup(ai_json_get_string(object, "thread", NULL)));
	take_text(self, TEXT_WATCH_URL, g_strdup(ai_json_get_string(object, "watch_url", NULL)));
	take_text(self, TEXT_WATCH_STATE, g_strdup(ai_json_get_string(object, "watch_state", NULL)));
	take_text(self, TEXT_HOOK_TOKEN, g_strdup(ai_json_get_string(object, "hook_token", NULL)));
	take_text(self, TEXT_HOOK_SECRET, g_strdup(ai_json_get_string(object, "hook_secret", NULL)));
	take_text(self, TEXT_HOOK_DEDUPE, g_strdup(ai_json_get_string(object, "hook_dedupe", NULL)));
	take_text(self, TEXT_HOOK_SIGNATURE_HEADER,
	          g_strdup(ai_json_get_string(object, "hook_signature_header", "X-Hub-Signature-256")));

	g_strfreev(self->filters);
	self->filters = ai_automation_dup_strv(object, "hook_filters", 20);
	array = ai_json_get_array(object, "pending");

	for (i = 0; array != NULL && i < json_array_get_length(array) && i < MAX_PENDING; i++)
	{
		JsonObject *entry = ai_json_array_get_object(array, i);
		Pending    *pending;

		if (entry == NULL)
			continue;

		pending = g_new0(Pending, 1);
		pending->trigger = g_strdup(ai_json_get_string(entry, "trigger", "manual"));
		pending->prompt = g_strdup(ai_json_get_string(entry, "prompt", NULL));
		g_ptr_array_add(self->pending, pending);
	}

	array = ai_json_get_array(object, "runs");

	for (i = 0; array != NULL && i < json_array_get_length(array) && i < MAX_RUNS; i++)
	{
		JsonObject *entry = ai_json_array_get_object(array, i);
		Run        *run;

		if (entry == NULL || ai_json_get_string(entry, "id", NULL) == NULL)
			continue;

		run = g_new0(Run, 1);
		run->run_id = g_strdup(ai_json_get_string(entry, "id", ""));
		run->trigger = g_strdup(ai_json_get_string(entry, "trigger", "schedule"));
		run->thread_id = g_strdup(ai_json_get_string(entry, "thread", NULL));
		run->detail = g_strdup(ai_json_get_string(entry, "detail", NULL));
		run->slot_us = ai_json_get_int(entry, "slot_us", 0);
		run->started_us = ai_json_get_int(entry, "started_us", 0);
		run->ended_us = ai_json_get_int(entry, "ended_us", 0);
		run->outcome = (AiScheduleOutcome)read_enum(entry, "outcome", outcome_values, AI_SCHEDULE_OUTCOME_FAILED);
		g_ptr_array_add(self->runs, run);
	}

	/* A run in progress that its history does not hold cannot end. */
	if (find_run(self, self->running_id) == NULL)
		g_clear_pointer(&self->running_id, g_free);

	return g_steal_pointer(&self);
}
