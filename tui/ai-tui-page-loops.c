/*
 * ai-tui-page-loops.c - This session's loops and goals
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiLoopRunner is the one scheduler and has the one vocabulary: every act
 * here is the line somebody could have typed after /loop or /goal, and
 * every state is the library's sentence.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_TASK = 1 };

typedef struct
{
	AiTuiBase  base;
} LoopsPage;

static AiLoopRunner *
runner_of(gpointer page)
{
	gpointer runner = ai_tui_shared(page, "loop-runner");

	return runner != NULL && AI_IS_LOOP_RUNNER(runner) ? runner : NULL;
}

/* ---- building ---------------------------------------------------------------------- */

static void
build_kind(LoopsPage *self, AiLoopSchedule *schedule, AiLoopKind kind, const gchar *title, const gchar *none)
{
	gint64 now = g_get_real_time();
	guint n = ai_loop_schedule_get_n_tasks(schedule);
	guint i, shown = 0;

	for (i = 0; i < n; i++)
		shown += ai_loop_schedule_get_kind(schedule, i) == kind;
	ai_tui_section(self, title, TRUE, "%s (%u)", title, shown);
	if (shown == 0)
		ai_tui_note(self, AI_STYLE_DIM, "%s", none);
	for (i = 0; i < n; i++)
	{
		AiLoopState state = ai_loop_schedule_get_state(schedule, i);
		const gchar *id = ai_loop_schedule_get_id(schedule, i);
		g_autofree gchar *key = g_strconcat("task ", id, NULL);
		g_autofree gchar *status = ai_loop_schedule_dup_status(schedule, i, now);
		g_autofree gchar *excerpt = ai_loop_schedule_dup_excerpt(schedule, i);
		gboolean open;

		if (ai_loop_schedule_get_kind(schedule, i) != kind)
			continue;
		open = ai_tui_row(self, key, ROW_TASK, g_strdup(id), g_free, TRUE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_MENTION, id);
		ai_tui_cell(self, AI_TUI_CELL_LEFT,
		            state == AI_LOOP_STATE_ACTIVE ? AI_STYLE_TOOL_OK : state == AI_LOOP_STATE_FAILED || state == AI_LOOP_STATE_EXPIRED
		            ? AI_STYLE_TOOL_FAILED : state == AI_LOOP_STATE_MET ? AI_STYLE_ADDED : AI_STYLE_DIM, status);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, excerpt);
		if (open)
		{
			guint table = self->base.table;
			g_autofree gchar *details = ai_loop_schedule_dup_details(schedule, i, now);

			ai_tui_details(self);
			ai_tui_text(self, AI_STYLE_DEFAULT, details, 0);
			ai_tui_details_end(self);
			self->base.table = table;
		}
	}
	ai_tui_section_end(self);
}

static void
loops_build(gpointer page)
{
	LoopsPage *self = page;
	AiLoopRunner *runner = runner_of(self);

	if (runner == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "Loops are off in this session (--no-loops, or another window runs them).");
		return;
	}
	ai_tui_connect(self, runner, "changed", NULL);
	build_kind(self, ai_loop_runner_get_schedule(runner), AI_LOOP_KIND_LOOP, "Loops",
	           "None. n repeats a prompt or a /command every few minutes while this session is open.");
	build_kind(self, ai_loop_runner_get_schedule(runner), AI_LOOP_KIND_GOAL, "Goals",
	           "None. N takes turns until something holds, and stops at a bound you give.");
	ai_tui_note(self, AI_STYLE_DIM, "Schedules run without this session: see that page.");
}

/* ---- acting --------------------------------------------------------------------------- */

static void
command(gpointer page, const gchar *name, const gchar *arguments)
{
	AiLoopRunner *runner = runner_of(page);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;

	if (runner == NULL)
	{
		ai_tui_say(page, "Loops are off in this session");
		return;
	}
	notice = ai_loop_runner_command(runner, name, arguments, g_get_real_time(), &error);
	if (notice == NULL)
		ai_tui_set_error(page, error != NULL ? error->message : "That did not work.");
	else
	{
		ai_tui_set_error(page, NULL);
		ai_tui_say(page, "%s", notice);
	}
	ai_tui_changed(page);
}

/* The task under the cursor: its index, and its kind's name. */
static gint
current(gpointer page, const gchar **name)
{
	AiLoopRunner *runner = runner_of(page);
	const gchar *id = runner != NULL ? ai_tui_current_item(page, ROW_TASK, "a loop or a goal") : NULL;
	gint index = id != NULL ? ai_loop_schedule_find(ai_loop_runner_get_schedule(runner), id) : -1;

	if (index >= 0)
		*name = ai_loop_schedule_get_kind(ai_loop_runner_get_schedule(runner), (guint)index) == AI_LOOP_KIND_GOAL ? "goal" : "loop";
	return index;
}

static void
command_on_current(gpointer page, const gchar *verb)
{
	const gchar *name;
	gint index = current(page, &name);
	g_autofree gchar *line = NULL;

	if (index < 0)
		return;
	line = g_strdup_printf("%s %s", verb, ai_loop_schedule_get_id(ai_loop_runner_get_schedule(runner_of(page)), (guint)index));
	command(page, name, line);
}

static void
do_pause(gpointer page)
{
	const gchar *name;
	gint index = current(page, &name);

	if (index >= 0)
		command_on_current(page, ai_loop_schedule_get_state(ai_loop_runner_get_schedule(runner_of(page)), (guint)index)
		                   == AI_LOOP_STATE_ACTIVE ? "pause" : "resume");
}

static void do_run(gpointer page) { command_on_current(page, "run"); }

static void
on_delete(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *line = g_strdup_printf("delete %s", job->text2);

	(void)value;
	command(page, job->text, line);
}

static void
do_delete(gpointer page)
{
	const gchar *name;
	gint index = current(page, &name);
	AiLoopSchedule *schedule;
	g_autofree gchar *excerpt = NULL;
	g_autofree gchar *question = NULL;
	AiTuiJob job = { 0 };

	if (index < 0)
		return;
	schedule = ai_loop_runner_get_schedule(runner_of(page));
	excerpt = ai_loop_schedule_dup_excerpt(schedule, (guint)index);
	job.text = name;
	job.text2 = ai_loop_schedule_get_id(schedule, (guint)index);
	question = g_strdup_printf("Delete this %s?\n\"%s\"", name, excerpt);
	ai_tui_confirm(page, question, "Yes, delete it", &job, on_delete);
}

static void
on_loop_prompt(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *line = NULL;

	if (*value == '\0')
		return;
	line = *job->text != '\0' ? g_strdup_printf("%s %s", job->text, value) : g_strdup(value);
	command(page, "loop", line);
}

static void
on_interval(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = { 0 };

	(void)job;
	next.text = strcmp(value, "self") == 0 ? "" : value;
	ai_tui_ask(page, "loop-prompt", "Repeat (a prompt or a /command; each time costs a turn):", NULL, &next, on_loop_prompt);
}

static void
do_new_loop(gpointer page)
{
	static const gchar *const spans[] = { "5m", "15m", "30m", "1h", "1d" };
	GList *list = NULL;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(spans); i++)
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, spans[i], NULL, spans[i]));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "Let the model choose", "it picks each next time", "self"));
	ai_tui_choose_or_type(page, "loop-interval", "Every:", list, NULL, on_interval);
}

static void
on_goal_turns(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *line = *value != '\0' ? g_strdup_printf("%s --turns %s", job->text, value) : g_strdup(job->text);

	command(page, "goal", line);
}

static void
on_goal(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = { 0 };

	(void)job;
	if (*value == '\0')
		return;
	next.text = value;
	ai_tui_ask(page, "goal-turns", "At most how many turns (each costs one):", "20", &next, on_goal_turns);
}

static void
do_new_goal(gpointer page)
{
	ai_tui_ask(page, "goal-condition", "Go on until this holds:", NULL, NULL, on_goal);
}

static void
on_edit_value(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *line = NULL;

	if (*value == '\0')
		return;
	line = g_strdup_printf("edit %s %s %s", job->text2, job->text3, value);
	command(page, job->text, line);
}

static void
on_edit_field(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiLoopSchedule *schedule = ai_loop_runner_get_schedule(runner_of(page));
	gint index = ai_loop_schedule_find(schedule, job->text2);
	AiTuiJob next = *job;
	const gchar *now = NULL;

	if (index < 0)
		return;
	next.text3 = value;
	if (strcmp(value, "--prompt") == 0)
		now = ai_loop_schedule_get_prompt(schedule, (guint)index);
	else if (strcmp(value, "--condition") == 0)
		now = ai_loop_schedule_get_condition(schedule, (guint)index);
	ai_tui_ask(page, "loop-value", "New value:", now, &next, on_edit_value);
}

static void
do_edit(gpointer page)
{
	const gchar *name;
	gint index = current(page, &name);
	AiTuiJob job = { 0 };
	GList *list = NULL;

	if (index < 0)
		return;
	job.text = name;
	job.text2 = ai_loop_schedule_get_id(ai_loop_runner_get_schedule(runner_of(page)), (guint)index);
	if (strcmp(name, "loop") == 0)
	{
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "How often", "5m, 2h", "--every"));
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "What is asked", NULL, "--prompt"));
	}
	else
	{
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "What has to hold", NULL, "--condition"));
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "At most how many turns", NULL, "--turns"));
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_SETTING, "At most how long", "30m, 4h", "--time"));
	}
	ai_tui_choose(page, "loop-field", "Change what:", list, &job, on_edit_field);
}

static const AiTuiCommand COMMANDS[] = {
	{ "n", "repeat a prompt", do_new_loop },
	{ "N", "set a goal: turns until something holds", do_new_goal },
	{ "s", "pause it, or go on with it", do_pause },
	{ "x", "do it now", do_run },
	{ "e", "change it", do_edit },
	{ "D", "delete it", do_delete },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(LoopsPage), COMMANDS, NULL, NULL, loops_build, NULL, NULL, NULL, NULL, 1
};

AI_TUI_DEFINE_PAGE(ai_tui_page_loops, "loops", "Loops and goals", "loops", KIND,
                   "TAB details  n loop  N goal  s pause  x now  e change  D delete  ? keys")
