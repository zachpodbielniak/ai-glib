/*
 * ai-tui-page-schedules.c - Prompts at a time, and what became of them
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every schedule is a file that other programs change too, so each act goes
 * through AiScheduler on a worker and the page reads again afterwards.  The
 * page runs nothing by itself: when nobody does, it says so.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_SCHEDULE = 1, ROW_RUN };

typedef struct
{
	AiTuiBase    base;
	AiScheduler *scheduler;
	GPtrArray   *schedules;
	gboolean     claimed;
} SchedulesPage;

typedef struct
{
	GPtrArray *schedules;
	gboolean   claimed;
} Loaded;

static void
loaded_free(gpointer data)
{
	Loaded *loaded = data;

	g_clear_pointer(&loaded->schedules, g_ptr_array_unref);
	g_free(loaded);
}

static gpointer
load_schedules(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_scheduler_list(job->object, &local);
	Loaded *loaded;

	(void)cancellable;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	loaded = g_new0(Loaded, 1);
	loaded->schedules = ai_tui_take_list(list);
	loaded->claimed = ai_scheduler_is_claimed(job->object);
	return loaded;
}

static void
on_schedules(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	SchedulesPage *self = page;
	Loaded *loaded = *result;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->schedules, g_ptr_array_unref);
	self->schedules = g_steal_pointer(&loaded->schedules);
	self->claimed = loaded->claimed;
}

static void
schedules_load(gpointer page)
{
	SchedulesPage *self = page;
	AiTuiJob job = { 0 };

	job.object = self->scheduler;
	ai_tui_load(self, "the schedules", &job, load_schedules, loaded_free, on_schedules);
}

static void
schedules_start(gpointer page, const gchar *argument)
{
	SchedulesPage *self = page;

	self->scheduler = ai_scheduler_new(NULL);
	if (argument != NULL)
	{
		g_autofree gchar *key = g_strconcat("schedule ", argument, NULL);

		ai_tui_set_open(self, key, TRUE);
		ai_tui_select(self, key);
	}
}

static void
schedules_clear(gpointer page)
{
	SchedulesPage *self = page;

	g_clear_object(&self->scheduler);
	g_clear_pointer(&self->schedules, g_ptr_array_unref);
}

/* ---- building ---------------------------------------------------------------------- */

static void
build_runs(SchedulesPage *self, AiSchedule *schedule, const gchar *key)
{
	static const AiStyleTag tags[] = {
		AI_STYLE_TOOL_PENDING, AI_STYLE_ERROR, AI_STYLE_TOOL_OK, AI_STYLE_TOOL_FAILED, AI_STYLE_DIM, AI_STYLE_STATUS, AI_STYLE_DIM
	};
	guint n = ai_schedule_get_n_runs(schedule);
	guint i;

	if (n == 0)
		ai_tui_note(self, AI_STYLE_DIM, "It has not run yet.");
	else
		ai_tui_note(self, AI_STYLE_SUBHEADING, "Runs");
	for (i = 0; i < MIN(n, 20); i++)
	{
		const gchar *run_id, *trigger, *thread_id, *detail;
		gint64 slot, started, ended;
		AiScheduleOutcome outcome;
		g_autofree gchar *row = NULL;
		g_autofree gchar *when = NULL;

		ai_schedule_get_run(schedule, i, &run_id, &trigger, &slot, &started, &ended, &outcome, &thread_id, &detail);
		row = g_strdup_printf("%s run %s", key, run_id);
		when = ai_tui_ago(started > 0 ? started : slot);
		ai_tui_row(self, row, ROW_RUN, g_strdup(thread_id), g_free, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, tags[MIN((guint)outcome, G_N_ELEMENTS(tags) - 1)], ai_schedule_outcome_to_string(outcome));
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, when);
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, trigger);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, detail);
	}
}

static void
schedules_build(gpointer page)
{
	SchedulesPage *self = page;
	gint64 now = g_get_real_time();
	guint i;

	if (self->schedules == NULL)
		return;
	if (self->schedules->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "Nothing is scheduled.");
		ai_tui_note(self, AI_STYLE_DIM, "n schedules a prompt: once, every few hours, each morning, or when a pull request changes. Each run is a thread of its own.");
		return;
	}
	if (!self->claimed)
		ai_tui_note(self, AI_STYLE_STATUS, "Nothing runs them now. `ai schedule run` does, or the systemd units `ai schedule units` writes.");
	for (i = 0; i < self->schedules->len; i++)
	{
		AiSchedule *schedule = g_ptr_array_index(self->schedules, i);
		g_autofree gchar *key = g_strconcat("schedule ", ai_schedule_get_id(schedule), NULL);
		g_autofree gchar *status = ai_schedule_dup_status(schedule, now);
		g_autofree gchar *when = ai_schedule_dup_when(schedule);
		g_autofree gchar *name = NULL;
		g_autofree gchar *prompt = NULL;
		AiScheduleState state = ai_schedule_get_state(schedule);
		gboolean open = ai_tui_row(self, key, ROW_SCHEDULE, g_object_ref(schedule), g_object_unref, TRUE);

		g_object_get(schedule, "name", &name, "prompt", &prompt, NULL);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, state == AI_SCHEDULE_STATE_ACTIVE ? AI_STYLE_TOOL_OK : AI_STYLE_DIM, status);
		ai_tui_cell(self, AI_TUI_CELL_DROP_3, AI_STYLE_STATUS, when);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, name != NULL ? name : prompt);
		if (open)
		{
			guint table = self->base.table;
			g_autofree gchar *details = ai_schedule_dup_details(schedule, now);

			ai_tui_details(self);
			ai_tui_text(self, AI_STYLE_DEFAULT, details, 0);
			build_runs(self, schedule, key);
			ai_tui_details_end(self);
			self->base.table = table;
		}
	}
}

/* ---- acting --------------------------------------------------------------------------- */

static void
reload(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	(void)error;
	schedules_load(page);
}

static AiSchedule *
current(gpointer page)
{
	return ai_tui_current_item(page, ROW_SCHEDULE, "a schedule");
}

/* job: text what, text2 id */
static gpointer
change_schedule(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	gint64 now = g_get_real_time();

	(void)cancellable;
	if (strcmp(job->text, "pause") == 0)
		return GINT_TO_POINTER(ai_scheduler_pause(job->object, job->text2, error));
	if (strcmp(job->text, "resume") == 0)
		return GINT_TO_POINTER(ai_scheduler_resume(job->object, job->text2, now, error));
	if (strcmp(job->text, "run") == 0)
		return GINT_TO_POINTER(ai_scheduler_trigger(job->object, job->text2, "manual", NULL, now, error));
	return GINT_TO_POINTER(ai_scheduler_remove(job->object, job->text2, error));
}

static void
change(SchedulesPage *self, AiSchedule *schedule, const gchar *what, const gchar *doing, const gchar *did)
{
	AiTuiJob job = { 0 };

	job.object = self->scheduler;
	job.text = what;
	job.text2 = ai_schedule_get_id(schedule);
	ai_tui_act(self, doing, did, &job, change_schedule, NULL, reload);
}

static void
do_pause(gpointer page)
{
	AiSchedule *schedule = current(page);

	if (schedule == NULL)
		return;
	if (ai_schedule_get_state(schedule) == AI_SCHEDULE_STATE_ACTIVE)
		change(page, schedule, "pause", "Pausing", "Paused");
	else
		change(page, schedule, "resume", "Resuming", "Active again");
}

static void
on_change_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	gboolean run = strcmp(job->text, "run") == 0;

	(void)value;
	ai_tui_act(page, run ? "Asking for a run" : "Removing the schedule", run ? "It runs as soon as whoever runs schedules sees it" : "Removed",
	           job, change_schedule, NULL, reload);
}

static void
ask_change(gpointer page, const gchar *what)
{
	SchedulesPage *self = page;
	AiSchedule *schedule = current(page);
	g_autofree gchar *prompt = NULL;
	g_autofree gchar *question = NULL;
	AiTuiJob job = { 0 };
	gboolean run = strcmp(what, "run") == 0;

	if (schedule == NULL)
		return;
	g_object_get(schedule, "prompt", &prompt, NULL);
	job.object = self->scheduler;
	job.text = what;
	job.text2 = ai_schedule_get_id(schedule);
	question = run ? g_strdup_printf("Run it once now?\n\"%s\"  It costs what a run costs.%s", prompt,
	                                 self->claimed ? "" : " Nothing runs schedules at the moment, so it waits for that.")
	               : g_strdup_printf("Remove this schedule and its history?\n\"%s\"  The threads it started stay.", prompt);
	ai_tui_confirm(page, question, run ? "Yes, run it now" : "Yes, remove it", &job, on_change_confirmed);
}

static void do_run(gpointer page) { ask_change(page, "run"); }
static void do_remove(gpointer page) { ask_change(page, "remove"); }

/* ---- making and editing ----------------------------------------------------------------- */

static GList *
mode_candidates(void)
{
	GList *list = NULL;

	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "supervised", "whatever must be allowed waits for you", "supervised"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "plan", "only reads and proposes", "plan"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "accept-edits", "may change files without asking", "accept-edits"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "auto", "the provider decides what is harmless", "auto"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "full-access", "does anything, with nobody watching", "full-access"));
	return list;
}

static GList *
when_candidates(void)
{
	static const gchar *const examples[][2] = {
		{ "in 30m", "once, that long from now" }, { "every 2h", NULL }, { "daily 09:00", NULL }, { "weekdays 09:00", "Monday to Friday" },
		{ "weekly mon,thu 09:00", NULL }, { "once 2027-01-05 09:00", "at that local time" }, { "cron 0 9 * * 1-5", "five cron fields" },
		{ "event", "only when something starts it" }
	};
	GList *list = NULL;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(examples); i++)
		list = g_list_prepend(list, ai_candidate_new(AI_CANDIDATE_SETTING, examples[i][0], examples[i][1], examples[i][0]));
	return g_list_reverse(list);
}

static gpointer
save_schedule(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)cancellable;
	return GINT_TO_POINTER(ai_scheduler_save(job->object, job->other, error));
}

static void
on_saved(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	g_autofree gchar *key = g_strconcat("schedule ", ai_schedule_get_id(job->other), NULL);

	(void)result;
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
		ai_tui_set_error(page, "Another program changed this schedule meanwhile. It is read again; make the change once more.");
	else if (error == NULL)
		ai_tui_select(page, key);
	schedules_load(page);
}

static void
save(SchedulesPage *self, AiSchedule *schedule, const gchar *did)
{
	AiTuiJob job = { 0 };

	job.object = self->scheduler;
	job.other = schedule;
	ai_tui_act(self, "Saving the schedule", did, &job, save_schedule, NULL, on_saved);
}

static void
on_new_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	save(page, job->other, "Scheduled");
}

static void
on_new_mode(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiSchedule *schedule = job->other;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *prompt = NULL;
	g_autofree gchar *directory = NULL;
	g_autofree gchar *question = NULL;

	if (!ai_schedule_set_permission(schedule, value, &error))
	{
		ai_tui_say(page, "%s", error->message);
		return;
	}
	when = ai_schedule_dup_when(schedule);
	g_object_get(schedule, "prompt", &prompt, "directory", &directory, NULL);
	question = g_strdup_printf("Schedule this %s, %s?\n\"%s\"  In %s. Every run costs what its turns cost.", when, value, prompt, directory);
	ai_tui_confirm(page, question, "Yes, schedule it", job, on_new_confirmed);
}

static void
on_new_prompt(gpointer page, const gchar *value, AiTuiJob *job)
{
	if (*value == '\0')
		return;
	g_object_set(job->other, "prompt", value, NULL);
	ai_tui_choose(page, "schedule-mode", "What may it do with nobody there:", mode_candidates(), job, on_new_mode);
}

static void
on_new_when(gpointer page, const gchar *value, AiTuiJob *job)
{
	SchedulesPage *self = page;
	g_autoptr(AiSchedule) schedule = ai_schedule_new("");
	g_autoptr(GError) error = NULL;
	AiTuiJob next = { 0 };

	(void)job;
	if (!ai_schedule_set_when(schedule, value, g_get_real_time(), &error))
	{
		ai_tui_say(self, "%s", error->message);
		return;
	}
	g_object_set(schedule, "directory", ai_tui_directory(self), NULL);
	next.other = schedule;
	ai_tui_ask(self, "schedule-prompt", "What to ask each time:", NULL, &next, on_new_prompt);
}

static void
do_new(gpointer page)
{
	ai_tui_choose_or_type(page, "schedule-when", "When (pick one and change it, or type):", when_candidates(), NULL, on_new_when);
}

/*
 * One field of the schedule as it is on disk now: what the page draws may
 * be older, and another program's change to another field stays.
 */
static gpointer
edit_schedule(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiSchedule) schedule = ai_scheduler_find(job->object, job->text2, error);
	gint64 now = g_get_real_time();

	(void)cancellable;
	if (schedule == NULL)
		return NULL;
	if (strcmp(job->text, "when") == 0)
	{
		if (!ai_schedule_set_when(schedule, job->text3, now, error))
			return NULL;
	}
	else if (strcmp(job->text, "permission") == 0)
	{
		if (!ai_schedule_set_permission(schedule, job->text3, error))
			return NULL;
	}
	else if (strcmp(job->text, "time-zone") == 0)
	{
		if (!ai_schedule_set_time_zone(schedule, job->text3, now, error))
			return NULL;
	}
	else if (strcmp(job->text, "max-turns") == 0)
	{
		gint64 duration = 0, cost = 0;

		g_object_get(schedule, "max-duration-us", &duration, "max-cost-micros", &cost, NULL);
		if (!ai_schedule_set_bounds(schedule, (guint)g_ascii_strtoull(job->text3, NULL, 10), duration, cost, error))
			return NULL;
	}
	else if (strcmp(job->text, "allow-network") == 0 || strcmp(job->text, "resume-at-reset") == 0)
		g_object_set(schedule, job->text, strcmp(job->text3, "yes") == 0, NULL);
	else
		g_object_set(schedule, job->text, *job->text3 != '\0' ? job->text3 : NULL, NULL);
	return GINT_TO_POINTER(ai_scheduler_save(job->object, schedule, error));
}

static void
on_edit_value(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	if (strcmp(job->text, "prompt") == 0 && *value == '\0')
		return;
	next.object = ((SchedulesPage *)page)->scheduler;
	next.text2 = ai_schedule_get_id(job->other);
	next.text3 = value;
	ai_tui_act(page, "Changing the schedule", "Changed", &next, edit_schedule, NULL, reload);
}

/* A switch: what it means is in the question, off is always one of the two. */
static void
ask_switch(gpointer page, const AiTuiJob *job)
{
	gboolean network = strcmp(job->text, "allow-network") == 0;
	GList *list = NULL;

	if (network)
	{
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "No, let such a run ask", "the default", "no"));
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "Yes, it keeps the permission mode", NULL, "yes"));
		ai_tui_choose(page, NULL,
			"May runs that somebody else's text starts work without asking?\n"
			"A webhook or a pull request can tell the model to send a file somewhere. Without this such a run asks before it runs a "
			"command, uses the network or reads outside its directory.", list, job, on_edit_value);
		return;
	}
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "No, it stops there", "the default", "no"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "Yes, it goes on once by itself", NULL, "yes"));
	ai_tui_choose(page, NULL, "When a run stops at the account's usage limit, may it go on when that is over?", list, job, on_edit_value);
}

static void
on_edit_field(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;
	g_autofree gchar *now = NULL;
	g_autofree gchar *prompt = g_strdup_printf("New %s:", value);

	next.text = value;
	if (strcmp(value, "permission") == 0)
	{
		ai_tui_choose(page, "schedule-mode", "What may it do with nobody there:", mode_candidates(), &next, on_edit_value);
		return;
	}
	if (strcmp(value, "allow-network") == 0 || strcmp(value, "resume-at-reset") == 0)
	{
		ask_switch(page, &next);
		return;
	}
	if (strcmp(value, "when") == 0)
		now = ai_schedule_dup_when(job->other);
	else if (strcmp(value, "time-zone") == 0)
		now = g_strdup(ai_schedule_get_time_zone(job->other));
	else if (strcmp(value, "max-turns") == 0)
	{
		guint turns = 0;

		g_object_get(job->other, "max-turns", &turns, NULL);
		now = g_strdup_printf("%u", turns);
	}
	else
		g_object_get(job->other, value, &now, NULL);
	if (strcmp(value, "prompt") == 0 && now != NULL && strchr(now, '\n') != NULL)
		ai_tui_ask_editor(page, "schedule", now, "What to ask each time.", &next, on_edit_value);
	else
		ai_tui_ask(page, "schedule-value", prompt, now, &next, on_edit_value);
}

static void
do_edit(gpointer page)
{
	static const gchar *const fields[][2] = {
		{ "when", "the time or the span" }, { "prompt", "what is asked" }, { "permission", "what it may do" }, { "name", "a short label" },
		{ "directory", "where it works" }, { "provider", "empty: the saved default" }, { "model", "empty: the provider's own" },
		{ "time-zone", "what its times are in" }, { "max-turns", "when a run is stopped" }, { "allow-network", "whether outside text may make it act without asking" },
		{ "resume-at-reset", "whether it goes on when a usage limit is over" }
	};
	AiSchedule *schedule = current(page);
	AiTuiJob job = { 0 };
	GList *list = NULL;
	gsize i;

	if (schedule == NULL)
		return;
	for (i = 0; i < G_N_ELEMENTS(fields); i++)
		list = g_list_prepend(list, ai_candidate_new(AI_CANDIDATE_SETTING, fields[i][0], fields[i][1], fields[i][0]));
	job.other = schedule;
	ai_tui_choose(page, "schedule-field", "Change what:", g_list_reverse(list), &job, on_edit_field);
}

static void
schedules_open(gpointer page, AiTuiRow *row)
{
	AiTuiBase *b = page;
	g_autofree gchar *key = g_strdup(row->key);

	if (row->kind == ROW_SCHEDULE)
		ai_tui_set_open(page, key, !ai_tui_get_open(page, key, FALSE));
	else if (row->item != NULL)
		b->host->open_page(b->host->data, "threads", row->item);
	else
		ai_tui_say(page, "This run never became a thread");
}

static const AiTuiCommand COMMANDS[] = {
	{ "n", "schedule a prompt", do_new },
	{ "e", "change one: when, what, what it may do", do_edit },
	{ "s", "pause it, or go on with it", do_pause },
	{ "x", "run it once now", do_run },
	{ "D", "remove it", do_remove },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(SchedulesPage), COMMANDS, schedules_start, schedules_load, schedules_build, schedules_open, schedules_clear, NULL,
	schedules_load, 10
};

AI_TUI_DEFINE_PAGE(ai_tui_page_schedules, "schedules", "Schedules", "schedules", KIND,
                   "RET history  n new  e change  s pause  x run now  D remove  ? keys")
