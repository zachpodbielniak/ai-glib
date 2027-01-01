/*
 * ai-schedule-units.c - systemd user units that run schedules
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Text only. Nothing here talks to systemd: units are printed, or written
 * when the person says so, and starting them is theirs to do.
 *
 * Two shapes. One service that keeps `ai schedule run` going is the whole
 * feature: every kind, webhooks, pull request watches. A timer per
 * schedule keeps no process around between runs; the timer only wakes
 * `ai schedule run ID --once`, and whether the slot is due is still
 * decided by the schedule's file, so an early, late or doubled wake is
 * harmless.
 *
 * KillMode=process in both: a run is a process of its own that outlives
 * the program that started it, and the default would end it together with
 * the unit.
 */

#include "config.h"

#include <string.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-schedule-private.h"
#include "automation/ai-scheduler.h"
#include "automation/ai-thread.h"
#include "core/ai-error.h"

/* One word of ExecStart: quoted, with systemd's `%` and `$` made plain. */
static gchar *
exec_word(const gchar *word)
{
	GString     *out = g_string_new("\"");
	const gchar *cursor;

	for (cursor = word; *cursor != '\0'; cursor++)
	{
		if (*cursor == '%' || *cursor == '$')
			g_string_append_c(out, *cursor);
		else if (*cursor == '"' || *cursor == '\\')
			g_string_append_c(out, '\\');

		g_string_append_c(out, *cursor);
	}

	return g_string_free(g_string_append_c(out, '"'), FALSE);
}

static gchar *
field_list(const AiCronField *field, gint low, gint high, const gchar *const *names)
{
	GString *out;
	gint     value;

	if (field->any)
		return g_strdup("*");

	out = g_string_new(NULL);

	for (value = low; value <= high; value++)
	{
		if (!field->on[value])
			continue;

		if (out->len > 0)
			g_string_append_c(out, ',');

		if (names != NULL)
			g_string_append(out, names[value]);
		else
			g_string_append_printf(out, "%02d", value);
	}

	return g_string_free(out, FALSE);
}

/* The OnCalendar= lines of a schedule with a clock. */
static gchar *
calendar_lines(AiSchedule *schedule)
{
	static const gchar *const DAYS[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
	const AiCron     *cron = ai_schedule_peek_cron(schedule);
	const gchar      *zone = ai_schedule_get_time_zone(schedule);
	g_autofree gchar *days = NULL;
	g_autofree gchar *dates = NULL;
	g_autofree gchar *months = NULL;
	g_autofree gchar *hours = NULL;
	g_autofree gchar *minutes = NULL;

	days = field_list(&cron->dow, 0, 6, DAYS);
	dates = field_list(&cron->dom, 1, 31, NULL);
	months = field_list(&cron->month, 1, 12, NULL);
	hours = field_list(&cron->hour, 0, 23, NULL);
	minutes = field_list(&cron->minute, 0, 59, NULL);

	/* Cron means either day when both are given; two lines mean that. */
	if (!cron->dow.any && !cron->dom.any)
		return g_strdup_printf("OnCalendar=%s *-%s-* %s:%s:00 %s\nOnCalendar=*-%s-%s %s:%s:00 %s\n",
		                       days, months, hours, minutes, zone, months, dates, hours, minutes, zone);

	if (!cron->dow.any)
		return g_strdup_printf("OnCalendar=%s *-%s-* %s:%s:00 %s\n", days, months, hours, minutes, zone);

	return g_strdup_printf("OnCalendar=*-%s-%s %s:%s:00 %s\n", months, dates, hours, minutes, zone);
}

static gchar *
timer_text(AiSchedule *schedule, const gchar *label)
{
	g_autofree gchar *lines = NULL;
	AiScheduleMissed  missed;

	switch (ai_schedule_get_kind(schedule))
	{
	case AI_SCHEDULE_KIND_ONCE:
	{
		g_autoptr(GDateTime) at = g_date_time_new_from_unix_utc(ai_schedule_peek_at_us(schedule) / G_USEC_PER_SEC);

		lines = g_date_time_format(at, "OnCalendar=%Y-%m-%d %H:%M:%S UTC\n");
		break;
	}
	case AI_SCHEDULE_KIND_EVERY:
		/* No calendar expression counts from a moment, so look every
		 * minute and let the file say whether it is time. */
		lines = g_strdup("OnCalendar=*-*-* *:*:00\n");
		break;
	case AI_SCHEDULE_KIND_DAILY:
	case AI_SCHEDULE_KIND_WEEKLY:
	case AI_SCHEDULE_KIND_CRON:
		lines = calendar_lines(schedule);
		break;
	case AI_SCHEDULE_KIND_EVENT:
	default:
		return NULL;
	}

	g_object_get(schedule, "missed", &missed, NULL);
	return g_strdup_printf("[Unit]\nDescription=ai schedule %s: %s\n\n[Timer]\n%sPersistent=%s\nAccuracySec=1s\n\n"
	                       "[Install]\nWantedBy=timers.target\n", ai_schedule_get_id(schedule), label, lines,
	                       missed == AI_SCHEDULE_MISSED_CATCH_UP ? "true" : "false");
}

/**
 * ai_scheduler_dup_units:
 * @self: a scheduler
 * @program: (nullable): the `ai` program, or %NULL to find it
 * @timers: %TRUE for a timer and a service per schedule, %FALSE for one
 *   service that runs them all
 * @notes: (out) (optional) (transfer full) (nullable): what the units
 *   leave out, over several lines
 * @error: (nullable): return location for a #GError
 *
 * systemd user units, as text. It reads the schedules, so it blocks.
 *
 * Returns: (transfer full) (element-type utf8 utf8) (nullable): file names
 *   and contents
 */
GHashTable *
ai_scheduler_dup_units(AiScheduler *self, const gchar *program, gboolean timers, gchar **notes, GError **error)
{
	g_autoptr(GHashTable) units = NULL;
	g_autofree gchar     *found = NULL;
	g_autofree gchar     *standard = NULL;
	g_autofree gchar     *exec = NULL;
	g_autofree gchar     *directory = NULL;
	GString              *out_notes = g_string_new(NULL);
	GList                *schedules;
	GList                *l;

	g_return_val_if_fail(AI_IS_SCHEDULER(self), NULL);

	if (notes != NULL)
		*notes = NULL;

	if (program == NULL)
	{
		program = found = ai_thread_find_program(error);

		if (program == NULL)
		{
			g_string_free(out_notes, TRUE);
			return NULL;
		}
	}

	units = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	exec = exec_word(program);
	standard = ai_scheduler_default_directory();

	/* Only a store that is not the default has to be named. */
	if (g_strcmp0(standard, ai_scheduler_get_directory(self)) != 0)
	{
		g_autofree gchar *word = exec_word(ai_scheduler_get_directory(self));

		directory = g_strconcat(" --directory ", word, NULL);
	}

	if (!timers)
	{
		g_hash_table_insert(units, g_strdup("ai-schedule.service"),
			g_strdup_printf("[Unit]\nDescription=ai schedules\n\n[Service]\nExecStart=%s schedule run%s\n"
			                "Restart=on-failure\nRestartSec=30\nKillMode=process\n\n[Install]\n"
			                "WantedBy=default.target\n", exec, directory != NULL ? directory : ""));
		g_string_free(out_notes, TRUE);
		return g_steal_pointer(&units);
	}

	schedules = ai_scheduler_list(self, NULL);

	for (l = schedules; l != NULL; l = l->next)
	{
		AiSchedule       *schedule = l->data;
		const gchar      *id = ai_schedule_get_id(schedule);
		g_autofree gchar *name = NULL;
		g_autofree gchar *prompt = NULL;
		g_autofree gchar *label = NULL;
		gchar            *timer;

		if (ai_schedule_get_state(schedule) == AI_SCHEDULE_STATE_FINISHED)
			continue;

		g_object_get(schedule, "name", &name, "prompt", &prompt, NULL);
		label = ai_automation_clean_line(name != NULL ? name : prompt, 60);

		/* `%` starts a specifier in a Description too. */
		g_strdelimit(label, "%", ' ');
		timer = timer_text(schedule, label);

		if (timer == NULL)
		{
			g_string_append_printf(out_notes, "%s (%s) waits for an event, which a timer cannot. It needs the service.\n",
			                       id, label);
			continue;
		}

		g_hash_table_insert(units, g_strdup_printf("ai-schedule-%s.timer", id), timer);
		g_hash_table_insert(units, g_strdup_printf("ai-schedule-%s.service", id),
			g_strdup_printf("[Unit]\nDescription=ai schedule %s: %s\n\n[Service]\nType=oneshot\n"
			                "ExecStart=%s schedule run %s --once%s\nSuccessExitStatus=2\n"
			                "KillMode=process\n", id, label, exec, id,
			                directory != NULL ? directory : ""));
	}

	g_list_free_full(schedules, g_object_unref);

	if (notes != NULL && out_notes->len > 0)
		*notes = g_string_free(out_notes, FALSE);
	else
		g_string_free(out_notes, TRUE);

	return g_steal_pointer(&units);
}

/**
 * ai_scheduler_install_units:
 * @units: (element-type utf8 utf8): from ai_scheduler_dup_units()
 * @directory: (nullable): where to, or %NULL for the user's own
 *   `$XDG_CONFIG_HOME/systemd/user`
 * @error: (nullable): return location for a #GError
 *
 * Writes the files and nothing else: no unit is reloaded, enabled or
 * started. Files of the same name are replaced.
 *
 * Returns: %TRUE when all were written
 */
gboolean
ai_scheduler_install_units(GHashTable *units, const gchar *directory, GError **error)
{
	g_autofree gchar *standard = g_build_filename(g_get_user_config_dir(), "systemd", "user", NULL);
	GHashTableIter    iter;
	gpointer          name;
	gpointer          text;

	g_return_val_if_fail(units != NULL, FALSE);
	g_hash_table_iter_init(&iter, units);

	while (g_hash_table_iter_next(&iter, &name, &text))
	{
		g_autofree gchar *path = g_build_filename(directory != NULL ? directory : standard, name, NULL);

		if (!ai_automation_write(path, text, -1, error))
			return FALSE;
	}

	return TRUE;
}
