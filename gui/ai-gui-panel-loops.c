/*
 * ai-gui-panel-loops.c - Loops and goals of this conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Arguments: "loop [WHAT /loop TAKES]", "goal [WHAT /goal TAKES]".
 *
 * AiLoopRunner keeps the schedule and its words; everything here is a
 * command to it, the same that /loop and /goal give.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	gchar *soon;
} State;

static void
state_free(gpointer data)
{
	g_free(((State *)data)->soon);
	g_free(data);
}

static AiLoopRunner *
runner_of(AiGuiKit *kit)
{
	return ai_gui_kit_session(kit) != NULL ? ai_gui_session_get_loops(ai_gui_kit_session(kit)) : NULL;
}

/* The place of a row in the schedule now; rows outlive it. */
static gint
index_of(AiGuiKit *kit, AiGuiRow *row)
{
	AiLoopRunner *runner = runner_of(kit);

	return runner != NULL && row != NULL ? ai_loop_schedule_find(ai_loop_runner_get_schedule(runner), row->id) : -1;
}

static void
command(AiGuiKit *kit, const gchar *name, const gchar *arguments)
{
	AiLoopRunner *runner = runner_of(kit);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;

	if (runner == NULL)
		return;
	said = ai_loop_runner_command(runner, name, arguments, g_get_real_time(), &error);
	if (said == NULL)
		ai_gui_kit_show_error(kit, error != NULL ? error->message : _("That did not work"));
	else
	{
		g_autofree gchar *line = ai_gui_plain_line(said);

		ai_gui_kit_say(kit, "%s", line);
	}
	ai_gui_kit_refresh(kit);
}

static void act_loop(AiGuiKit *kit, AiGuiRow *row);
static void act_goal(AiGuiKit *kit, AiGuiRow *row);

static void
on_refresh(AiGuiKit *kit)
{
	State *self = ai_gui_kit_state(kit);
	AiLoopRunner *runner = runner_of(kit);
	AiLoopSchedule *schedule;
	GPtrArray *rows;
	gint64 now = g_get_real_time();
	guint i, n, live = 0;
	g_autofree gchar *caption = NULL;
	g_autofree gchar *soon = g_steal_pointer(&self->soon);

	if (!ai_gui_kit_need_session(kit))
		return;
	if (soon != NULL)
	{
		const gchar *rest = strchr(soon, ' ');
		gboolean goal = g_str_has_prefix(soon, "goal");

		if (rest != NULL)
		{
			command(kit, goal ? "goal" : "loop", rest + 1);
			return;
		}
	}
	schedule = runner != NULL ? ai_loop_runner_get_schedule(runner) : NULL;
	n = schedule != NULL ? ai_loop_schedule_get_n_tasks(schedule) : 0;
	if (n == 0)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "media-playlist-repeat-symbolic", _("No loops and no goals"),
		                      _("A loop asks something again and again; l makes one. A goal goes on until it is reached or its bound is; o makes one."));
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < n; i++)
	{
		gboolean goal = ai_loop_schedule_get_kind(schedule, i) == AI_LOOP_KIND_GOAL;
		AiLoopState state = ai_loop_schedule_get_state(schedule, i);
		g_autofree gchar *excerpt = ai_loop_schedule_dup_excerpt(schedule, i);
		g_autofree gchar *status = ai_loop_schedule_dup_status(schedule, i, now);
		AiGuiRow *row = ai_gui_row_new(ai_loop_schedule_get_id(schedule, i), excerpt, status);

		live += !ai_loop_state_is_final(state);
		row->icon = goal ? "starred-symbolic" : "media-playlist-repeat-symbolic";
		row->dim = ai_loop_state_is_final(state);
		row->tag = goal;
		if (ai_loop_schedule_get_inflight(schedule, i))
			ai_gui_row_set_badge(row, _("running"), AI_GUI_TONE_WORK);
		else
			ai_gui_row_set_badge(row, ai_loop_state_to_string(state), state == AI_LOOP_STATE_ACTIVE || state == AI_LOOP_STATE_MET ? AI_GUI_TONE_OK
			                     : state == AI_LOOP_STATE_FAILED ? AI_GUI_TONE_BAD : AI_GUI_TONE_DIM);
		g_ptr_array_add(rows, row);
	}
	caption = ai_loop_schedule_dup_summary(schedule, now);
	ai_gui_kit_set_caption(kit, caption != NULL ? caption : "");
	ai_gui_kit_take_rows(kit, rows);
	ai_gui_kit_set_interval(kit, live > 0 ? 1 : 0);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	gint index = index_of(kit, row);
	AiLoopSchedule *schedule;
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *details = NULL;

	if (index < 0)
		return page;
	schedule = ai_loop_runner_get_schedule(runner_of(kit));
	details = ai_loop_schedule_dup_details(schedule, (guint)index, g_get_real_time());
	gtk_widget_add_css_class(ai_gui_card_text(card, row->tag ? _("Goal") : _("Loop"), FALSE, FALSE), "heading");
	ai_gui_card_text(card, row->tag ? ai_loop_schedule_get_condition(schedule, (guint)index) : ai_loop_schedule_get_prompt(schedule, (guint)index),
	                 FALSE, FALSE);
	ai_gui_card_details(ai_gui_card_new(page, _("Details")), details);
	return page;
}

/* ---- new ones -------------------------------------------------------------------------------- */

static void
on_loop_prompt(AiGuiKit *kit, const gchar *value, gpointer data)
{
	g_autofree gchar *arguments = g_strdup_printf("%s %s", (const gchar *)data, value);

	g_strstrip(arguments);
	command(kit, "loop", arguments);
}

static void
on_loop_interval(AiGuiKit *kit, const gchar *value, gpointer data)
{
	ai_gui_kit_write(kit, _("What should it ask each time?"), _("A prompt or a /command. Each time is a turn of its own, and is paid for or counted as one."),
	                 NULL, _("Start the loop"), on_loop_prompt, g_strdup(value), g_free);
}

static void
act_loop(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_need_session(kit))
		ai_gui_kit_ask(kit, "panel-loop-interval", _("How often"), "10m", NULL, FALSE, _("5m, 2h, 1d. Empty: the model chooses each time"),
		               on_loop_interval, NULL, NULL);
}

static void
on_goal(AiGuiKit *kit, const gchar *value, gpointer data)
{
	if (*value != '\0')
		command(kit, "goal", value);
}

static void
act_goal(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_need_session(kit))
		ai_gui_kit_write(kit, _("What must be true in the end?"),
		                 _("Turns follow one another until it is, or until the bound on turns or time. Each is paid for or counted as one."), NULL,
		                 _("Work towards it"), on_goal, NULL, NULL);
}

/* ---- changing one ------------------------------------------------------------------------------- */

static void
finish(AiGuiKit *kit, gboolean done, const GError *error)
{
	g_autoptr(GError) problem = NULL;

	if (!done)
		ai_gui_kit_show_error(kit, error->message);
	else if (!ai_loop_runner_save(runner_of(kit), &problem))
		ai_gui_kit_show_error(kit, problem->message);
	ai_gui_kit_refresh(kit);
}

static void
act_pause(AiGuiKit *kit, AiGuiRow *row)
{
	gint index = index_of(kit, row);
	AiLoopSchedule *schedule;
	g_autoptr(GError) error = NULL;
	gboolean done;

	if (index < 0)
		return;
	schedule = ai_loop_runner_get_schedule(runner_of(kit));
	if (ai_loop_schedule_get_state(schedule, (guint)index) == AI_LOOP_STATE_PAUSED)
		done = ai_loop_schedule_resume(schedule, row->id, g_get_real_time(), &error);
	else
		done = ai_loop_schedule_pause(schedule, row->id, &error);
	finish(kit, done, error);
}

static void
act_now(AiGuiKit *kit, AiGuiRow *row)
{
	g_autoptr(GError) error = NULL;

	finish(kit, ai_loop_schedule_run_now(ai_loop_runner_get_schedule(runner_of(kit)), row->id, g_get_real_time(), &error), error);
}

static gchar *
why_loop(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && row->tag ? g_strdup("") : NULL;
}

static void
on_remove(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	AiLoopRunner *runner = runner_of(kit);
	g_autoptr(GError) error = NULL;

	if (runner != NULL)
		finish(kit, ai_loop_schedule_remove(ai_loop_runner_get_schedule(runner), data, &error), error);
}

static void
act_remove(AiGuiKit *kit, AiGuiRow *row)
{
	gint index = index_of(kit, row);
	g_autofree gchar *details = NULL;

	if (index < 0)
		return;
	details = ai_loop_schedule_dup_details(ai_loop_runner_get_schedule(runner_of(kit)), (guint)index, g_get_real_time());
	ai_gui_kit_confirm(kit, row->tag ? _("Give up this goal?") : _("Delete this loop?"), details, row->tag ? _("Give it up") : _("Delete it"), TRUE,
	                   on_remove, g_strdup(row->id), g_free);
}

typedef struct
{
	gchar *id;
	gchar *field;
} Edit;

static void
edit_free(gpointer data)
{
	g_free(((Edit *)data)->id);
	g_free(((Edit *)data)->field);
	g_free(data);
}

static void
on_edit_value(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Edit *edit = data;
	gboolean goal = strcmp(edit->field, "condition") == 0 || strcmp(edit->field, "turns") == 0 || strcmp(edit->field, "time") == 0;
	/* The line that /loop edit and /goal edit take; one place parses it. */
	g_autofree gchar *line = ai_gui_loops_edit_line(edit->id, goal, strcmp(edit->field, "interval") == 0 ? value : NULL,
		strcmp(edit->field, "prompt") == 0 ? value : NULL, strcmp(edit->field, "turns") == 0 ? value : NULL,
		strcmp(edit->field, "time") == 0 ? value : NULL, strcmp(edit->field, "condition") == 0 ? value : NULL);

	command(kit, goal ? "goal" : "loop", line);
}

static void
on_edit_field(AiGuiKit *kit, const gchar *value, gpointer data)
{
	AiLoopRunner *runner = runner_of(kit);
	AiLoopSchedule *schedule = runner != NULL ? ai_loop_runner_get_schedule(runner) : NULL;
	gint index = schedule != NULL ? ai_loop_schedule_find(schedule, data) : -1;
	g_autofree gchar *now = NULL;
	Edit *edit;

	if (index < 0)
		return;
	edit = g_new0(Edit, 1);
	edit->id = g_strdup(data);
	edit->field = g_strdup(value);
	if (strcmp(value, "prompt") == 0 || strcmp(value, "condition") == 0)
	{
		ai_gui_kit_write(kit, strcmp(value, "prompt") == 0 ? _("What it asks") : _("What must be true in the end"), _("Ctrl+Enter saves it."),
		                 strcmp(value, "prompt") == 0 ? ai_loop_schedule_get_prompt(schedule, (guint)index)
		                 : ai_loop_schedule_get_condition(schedule, (guint)index), _("Save"), on_edit_value, edit, edit_free);
		return;
	}
	if (strcmp(value, "interval") == 0)
		now = ai_gui_loops_interval_text(ai_loop_schedule_get_interval_us(schedule, (guint)index));
	else if (strcmp(value, "turns") == 0)
		now = g_strdup_printf("%u", ai_loop_schedule_get_max_turns(schedule, (guint)index));
	else
		now = ai_gui_loops_interval_text(ai_loop_schedule_get_max_duration_us(schedule, (guint)index));
	ai_gui_kit_ask(kit, "panel-loop-value", strcmp(value, "interval") == 0 ? _("How often") : strcmp(value, "turns") == 0 ? _("At most this many turns")
	               : _("At most this long"), now, NULL, FALSE, NULL, on_edit_value, edit, edit_free);
}

static void
act_edit(AiGuiKit *kit, AiGuiRow *row)
{
	GList *candidates = NULL;

	if (row->tag)
	{
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_SETTING, _("What must be true"), NULL, "condition"));
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_SETTING, _("The bound on turns"), NULL, "turns"));
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_SETTING, _("The bound on time"), NULL, "time"));
	}
	else
	{
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_SETTING, _("How often"), NULL, "interval"));
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_SETTING, _("What it asks"), NULL, "prompt"));
	}
	ai_gui_kit_ask(kit, "panel-loop-field", _("Change"), NULL, candidates, TRUE, NULL, on_edit_field, g_strdup(row->id), g_free);
}

static gboolean
is_in(AiGuiKit *kit, AiGuiRow *row, AiLoopState state)
{
	gint index = index_of(kit, row);

	return index >= 0 && ai_loop_schedule_get_state(ai_loop_runner_get_schedule(runner_of(kit)), (guint)index) == state;
}

static gchar *
why_pause(AiGuiKit *kit, AiGuiRow *row)
{
	return is_in(kit, row, AI_LOOP_STATE_ACTIVE) ? NULL : g_strdup("");
}

static gchar *
why_resume(AiGuiKit *kit, AiGuiRow *row)
{
	return is_in(kit, row, AI_LOOP_STATE_PAUSED) ? NULL : g_strdup("");
}

static const AiGuiAct ACTS[] = {
	{ "SPC", N_("Pause"), NULL, AI_GUI_ACT_PRIMARY, act_pause, why_pause },
	{ "SPC", N_("Resume"), NULL, AI_GUI_ACT_PRIMARY, act_pause, why_resume },
	{ "e", N_("Edit"), NULL, AI_GUI_ACT_PRIMARY, act_edit, NULL },
	{ "R", N_("Run now"), NULL, AI_GUI_ACT_PRIMARY, act_now, why_loop },
	{ "x", N_("Delete"), NULL, AI_GUI_ACT_DANGER, act_remove, NULL },
	{ "l", N_("New loop"), "media-playlist-repeat-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_loop, NULL },
	{ "o", N_("New goal"), "starred-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_goal, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	State *self = ai_gui_kit_state(kit);

	g_free(self->soon);
	self->soon = g_strdup(argument);
	ai_gui_kit_refresh(kit);
}

static GtkWidget *
loops_create(AiGuiWindow *window, const gchar *argument)
{
	State *self = g_new0(State, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, state_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_go(kit, "loops", on_go);
	ai_gui_kit_refresh(kit);
	/* After the first look, which has no session yet and would lose it. */
	self->soon = g_strdup(argument);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_loops = {
	"loops", N_("Loops and goals"), "media-playlist-repeat-symbolic", "loops", FALSE,
	loops_create, ai_gui_kit_set_session, ai_gui_kit_key
};
