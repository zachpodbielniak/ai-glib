/*
 * ai-gui-panel-checkpoints.c - The files as they were, and going back
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Going back is always the same three steps: work out the plan, show all
 * of it, do it.  What was there before is kept as a checkpoint, and that
 * is the undo.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

#define PLAN_LINES (400)

typedef struct
{
	gint undo;       /* number of the safety checkpoint of the last restore */
	gint number;     /* asked for with the panel: a checkpoint, */
	gint turn;       /* or the files as they were before a turn */
} State;

typedef struct
{
	gchar            *directory;
	gchar            *session;
	guint             number;
	gint              turn;       /* in place of a number, when not 0 */
	gchar            *label;
	AiCheckpointPlan *plan;
	gint              flags;
} Ask;

typedef struct
{
	GList *list;
	guint  interrupted;    /* safety checkpoint of a restore that was cut off */
} Listed;

static void
ask_free(gpointer data)
{
	Ask *ask = data;

	g_free(ask->directory);
	g_free(ask->session);
	g_free(ask->label);
	g_clear_object(&ask->plan);
	g_free(ask);
}

static void
listed_free(gpointer data)
{
	g_list_free_full(((Listed *)data)->list, g_object_unref);
	g_free(data);
}

static Ask *
ask_new(AiGuiKit *kit, guint number)
{
	Ask *ask = g_new0(Ask, 1);

	ask->directory = g_strdup(ai_gui_kit_directory(kit));
	ask->session = g_strdup(ai_gui_kit_session_id(kit));
	ask->number = number;
	return ask;
}

static gpointer
do_list(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(ask->directory, ask->session);
	g_autoptr(AiCheckpoint) interrupted = NULL;
	g_autoptr(GError) problem = NULL;
	Listed *listed = g_new0(Listed, 1);

	listed->list = ai_checkpoint_store_list(store, cancellable, &problem);
	if (problem != NULL)
	{
		listed_free(listed);
		g_propagate_error(error, g_steal_pointer(&problem));
		return NULL;
	}
	interrupted = ai_checkpoint_store_get_interrupted(store, cancellable, NULL);
	listed->interrupted = interrupted != NULL ? ai_checkpoint_get_number(interrupted) : 0;
	return listed;
}

static gint
newest_first(gconstpointer a, gconstpointer b)
{
	return (gint)ai_checkpoint_get_number((AiCheckpoint *)b) - (gint)ai_checkpoint_get_number((AiCheckpoint *)a);
}

static gchar *
title_of(AiCheckpoint *checkpoint)
{
	const gchar *label = ai_checkpoint_get_label(checkpoint);

	if (label != NULL && *label != '\0')
		return g_strdup(label);
	switch (ai_checkpoint_get_phase(checkpoint))
	{
		case AI_CHECKPOINT_BEFORE_TURN: return g_strdup_printf(_("Before turn %d"), ai_checkpoint_get_turn(checkpoint));
		case AI_CHECKPOINT_AFTER_TURN: return g_strdup_printf(_("After turn %d"), ai_checkpoint_get_turn(checkpoint));
		case AI_CHECKPOINT_SAFETY: return g_strdup(_("Before going back"));
		case AI_CHECKPOINT_MANUAL:
		default: return g_strdup_printf(_("Checkpoint %u"), ai_checkpoint_get_number(checkpoint));
	}
}

static void restore_from(AiGuiKit *kit, guint number);
static void go_on(AiGuiKit *kit);

static void
on_listed(AiGuiKit *kit, gpointer result, const GError *error)
{
	Listed *listed = result;
	GPtrArray *rows;
	GList *l;
	g_autofree gchar *caption = NULL;

	if (error != NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			ai_gui_kit_show_empty(kit, "document-open-recent-symbolic", _("No repository here"),
			                      _("Checkpoints are kept inside a git repository. `git init` in this folder makes one."));
		else
			ai_gui_kit_show_error(kit, error->message);
		return;
	}
	if (listed->list == NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "document-open-recent-symbolic", _("No checkpoint yet"),
		                      _("One is made before and after every turn. Press m to make one now."));
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	listed->list = g_list_sort(listed->list, newest_first);
	for (l = listed->list; l != NULL; l = l->next)
	{
		AiCheckpoint *checkpoint = l->data;
		g_autofree gchar *id = g_strdup_printf("%u", ai_checkpoint_get_number(checkpoint));
		g_autofree gchar *title = title_of(checkpoint);
		g_autofree gchar *about = g_strdup_printf("%s%s%.9s", ai_checkpoint_get_branch(checkpoint) != NULL ? ai_checkpoint_get_branch(checkpoint) : "",
		                                          ai_checkpoint_get_branch(checkpoint) != NULL ? " \xc2\xb7 " : "",
		                                          ai_checkpoint_get_head(checkpoint) != NULL ? ai_checkpoint_get_head(checkpoint) : "");
		AiGuiRow *row = ai_gui_row_new(id, title, about);

		row->meta = ai_gui_kit_dup_time(ai_checkpoint_get_time(checkpoint));
		row->icon = ai_checkpoint_get_phase(checkpoint) == AI_CHECKPOINT_MANUAL ? "starred-symbolic"
			: ai_checkpoint_get_phase(checkpoint) == AI_CHECKPOINT_SAFETY ? "security-high-symbolic" : "document-open-recent-symbolic";
		if (ai_checkpoint_get_n_skipped(checkpoint) > 0)
			ai_gui_row_set_badge(row, _("incomplete"), AI_GUI_TONE_WARN);
		ai_gui_row_set_data(row, g_object_ref(checkpoint), g_object_unref);
		g_ptr_array_add(rows, row);
	}
	caption = g_strdup_printf(ngettext_gui("%u checkpoint", "%u checkpoints", rows->len), rows->len);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	if (listed->interrupted > 0)
		restore_from(kit, listed->interrupted);
	else
		go_on(kit);
}

static void
on_refresh(AiGuiKit *kit)
{
	if (!ai_gui_kit_need_session(kit))
		return;
	ai_gui_kit_show_loading(kit, _("Reading the checkpoints…"));
	ai_gui_kit_load(kit, do_list, ask_new(kit, 0), ask_free, on_listed, listed_free);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	AiCheckpoint *checkpoint = row->data;
	GtkWidget *page = ai_gui_card_page();
	GtkWidget *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *number = g_strdup_printf("%u", ai_checkpoint_get_number(checkpoint));
	guint i;

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_fact(card, _("Number"), number, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Made"), row->meta, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Branch"), ai_checkpoint_get_branch(checkpoint), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("On commit"), ai_checkpoint_get_head(checkpoint), AI_GUI_TONE_DIM);
	ai_gui_card_fact(card, _("Folder"), ai_checkpoint_get_worktree(checkpoint), AI_GUI_TONE_DIM);
	if (ai_checkpoint_get_n_skipped(checkpoint) > 0)
	{
		card = ai_gui_card_new(page, _("Not in it, so going back leaves these as they are"));
		for (i = 0; i < ai_checkpoint_get_n_skipped(checkpoint) && i < 50; i++)
		{
			const gchar *path, *reason;

			ai_checkpoint_get_skipped(checkpoint, i, &path, &reason, NULL);
			ai_gui_card_fact(card, path, reason, AI_GUI_TONE_WARN);
		}
	}
	return page;
}

/* ---- going back ----------------------------------------------------------------------- */

static gpointer
do_plan(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(ask->directory, ask->session);
	g_autoptr(GError) problem = NULL;
	g_autoptr(AiCheckpoint) target = ask->turn > 0
		? ai_checkpoint_store_get_for_turn(store, ask->turn, AI_CHECKPOINT_BEFORE_TURN, cancellable, &problem)
		: ai_checkpoint_store_get(store, ask->number, cancellable, &problem);

	if (target == NULL && ask->turn > 0 && (problem == NULL || g_error_matches(problem, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)))
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		            _("There is no checkpoint from before turn %d. Old ones go after a while; those that are here are in the list."), ask->turn);
	else if (problem != NULL)
		g_propagate_error(error, g_steal_pointer(&problem));
	return target != NULL ? ai_checkpoint_store_plan_restore(store, target, cancellable, error) : NULL;
}

static gpointer
do_restore(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(ask->directory, ask->session);

	return ai_checkpoint_store_restore(store, ask->plan, (AiCheckpointRestoreFlags)ask->flags, cancellable, error);
}

static void
on_restored(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);
	AiCheckpointPlan *done = result;
	g_autofree gchar *summary = NULL;

	if (error != NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
			ai_gui_kit_show_error(kit, _("The files changed while you were reading. Nothing was done. Go back again to see the new plan."));
		else
			ai_gui_kit_show_error(kit, error->message);
		ai_gui_kit_refresh(kit);
		return;
	}
	summary = ai_checkpoint_plan_dup_summary(done);
	self->undo = ai_checkpoint_plan_get_safety(done) != NULL ? (gint)ai_checkpoint_get_number(ai_checkpoint_plan_get_safety(done)) : 0;
	if (ai_checkpoint_plan_get_n_failed(done) > 0)
		ai_gui_kit_show_error(kit, summary);
	ai_gui_kit_say(kit, _("%s. Press u to undo."), summary);
	ai_gui_kit_refresh(kit);
}

static void
on_restore(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Ask *from = data;
	Ask *ask = ask_new(kit, from->number);
	g_autofree gchar *doing = g_strdup_printf(_("Going back to checkpoint %u"), from->number);

	ask->plan = g_object_ref(from->plan);
	ask->flags = from->flags;
	ai_gui_kit_act(kit, doing, do_restore, ask, ask_free, on_restored, g_object_unref);
}

static void
on_plan(AiGuiKit *kit, gpointer result, const GError *error)
{
	static const gchar *const marks[] = { "+", "~", "\xe2\x88\x92", "=" };
	AiCheckpointPlan *plan = result;
	g_auto(GStrv) others = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	g_autofree gchar *summary = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *name = NULL;
	guint i, n, touched;
	Ask *ask;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	n = ai_checkpoint_plan_get_n_changes(plan);
	touched = n - ai_checkpoint_plan_count(plan, AI_CHECKPOINT_ACTION_KEEP);
	if (touched == 0)
	{
		ai_gui_kit_say(kit, _("The files are as they were then. There is nothing to do."));
		return;
	}
	summary = ai_checkpoint_plan_dup_summary(plan);
	others = ai_checkpoint_plan_dup_other_sessions(plan);
	name = title_of(ai_checkpoint_plan_get_target(plan));
	title = g_strdup_printf(_("Go back to \xe2\x80\x9c%s\xe2\x80\x9d?"), name);
	g_string_append_printf(text, "%s\n\n", summary);
	if (others != NULL && others[0] != NULL)
	{
		g_string_append(text, _("Another conversation works in this folder. Its changes go too: "));
		for (i = 0; others[i] != NULL; i++)
			g_string_append_printf(text, "%s%s", i > 0 ? ", " : "", others[i]);
		g_string_append(text, "\n\n");
	}
	for (i = 0; i < n && i < PLAN_LINES; i++)
	{
		const gchar *path, *detail;
		AiCheckpointAction action;

		ai_checkpoint_plan_get_change(plan, i, &path, &action, &detail, NULL);
		g_string_append_printf(text, "%s %s%s%s\n", marks[MIN((guint)action, G_N_ELEMENTS(marks) - 1)], path,
		                       detail != NULL ? "  \xe2\x80\x94 " : "", detail != NULL ? detail : "");
	}
	if (n > PLAN_LINES)
		g_string_append_printf(text, _("and %u more\n"), n - PLAN_LINES);
	g_string_append(text, _("\n+ comes back, ~ is overwritten, \xe2\x88\x92 is deleted, = stays as it is.\nWhat is there now is kept as a checkpoint first, so this can be undone."));
	ask = ask_new(kit, ai_checkpoint_get_number(ai_checkpoint_plan_get_target(plan)));
	ask->plan = g_object_ref(plan);
	ask->flags = others != NULL && others[0] != NULL ? AI_CHECKPOINT_RESTORE_SHARED : AI_CHECKPOINT_RESTORE_NONE;
	{
		g_autofree gchar *verb = g_strdup_printf(ngettext_gui("Change %u file", "Change %u files", touched), touched);

		ai_gui_kit_confirm(kit, title, text->str, verb, TRUE, on_restore, ask, ask_free);
	}
}

static void
restore_from(AiGuiKit *kit, guint number)
{
	ai_gui_kit_act(kit, _("Working out what would change"), do_plan, ask_new(kit, number), ask_free, on_plan, g_object_unref);
}

/* What the panel was opened for, once the list is there. */
static void
go_on(AiGuiKit *kit)
{
	State *self = ai_gui_kit_state(kit);
	Ask *ask;

	if (self->turn == 0 && self->number == 0)
		return;
	ask = ask_new(kit, (guint)self->number);
	ask->turn = self->turn;
	self->turn = 0;
	self->number = 0;
	ai_gui_kit_act(kit, _("Working out what would change"), do_plan, ask, ask_free, on_plan, g_object_unref);
}

/* "12" is a checkpoint, as in ai-tui; "turn 3" the files before that turn. */
static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	State *self = ai_gui_kit_state(kit);

	self->turn = 0;
	self->number = 0;
	if (argument == NULL)
		return;
	if (g_str_has_prefix(argument, "turn "))
		self->turn = (gint)CLAMP(g_ascii_strtoll(argument + 5, NULL, 10), 0, G_MAXINT);
	else
		self->number = (gint)CLAMP(g_ascii_strtoll(argument, NULL, 10), 0, G_MAXINT);
	ai_gui_kit_refresh(kit);
}

static void
act_restore(AiGuiKit *kit, AiGuiRow *row)
{
	restore_from(kit, ai_checkpoint_get_number(row->data));
}

static void
act_undo(AiGuiKit *kit, AiGuiRow *row)
{
	restore_from(kit, (guint)((State *)ai_gui_kit_state(kit))->undo);
}

static gchar *
why_undo(AiGuiKit *kit, AiGuiRow *row)
{
	return ((State *)ai_gui_kit_state(kit))->undo > 0 ? NULL : g_strdup("");
}

static void
act_diff(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *argument = g_strdup_printf("between %s", ai_checkpoint_get_tree(row->data));

	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "diff", argument);
}

/* ---- making one ------------------------------------------------------------------------- */

static gpointer
do_capture(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(ask->directory, ask->session);

	return ai_checkpoint_store_capture(store, AI_CHECKPOINT_MANUAL, -1, ask->label, cancellable, error);
}

static void
on_captured(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else if (ai_checkpoint_get_n_skipped(result) > 0)
		ai_gui_kit_say(kit, _("Made, without %u files that are too large or too many"), ai_checkpoint_get_n_skipped(result));
	else
		ai_gui_kit_say(kit, _("Checkpoint %u made"), ai_checkpoint_get_number(result));
	ai_gui_kit_refresh(kit);
}

static void
on_label(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Ask *ask = ask_new(kit, 0);

	ask->label = g_strdup(value);
	ai_gui_kit_act(kit, _("Making a checkpoint"), do_capture, ask, ask_free, on_captured, g_object_unref);
}

static void
act_make(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_need_session(kit))
		ai_gui_kit_ask(kit, "panel-checkpoint", _("Name of the checkpoint"), NULL, NULL, FALSE, NULL, on_label, NULL, NULL);
}

static const AiGuiAct ACTS[] = {
	{ "RET", N_("Go back to this"), NULL, AI_GUI_ACT_PRIMARY, act_restore, NULL },
	{ "d", N_("What changed since"), NULL, AI_GUI_ACT_PRIMARY, act_diff, NULL },
	{ "u", N_("Undo going back"), "edit-undo-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_undo, why_undo },
	{ "m", N_("Make a checkpoint"), "list-add-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_make, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
checkpoints_create(AiGuiWindow *window, const gchar *argument)
{
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, g_new0(State, 1), g_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_go(kit, "checkpoints", on_go);
	if (argument != NULL)
		on_go(kit, argument);
	else
		ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_checkpoints = {
	"checkpoints", N_("Checkpoints"), "document-open-recent-symbolic", "rewind-files", FALSE,
	checkpoints_create, ai_gui_kit_set_session, ai_gui_kit_key
};
