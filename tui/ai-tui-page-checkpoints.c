/*
 * ai-tui-page-checkpoints.c - The turns, what each changed, and going back
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Going back is three steps and the second is the person's: a plan is made
 * and drawn on the page, a question names what it does, and only then are
 * files written.  The safety copy the library takes first is what "u"
 * goes back to.
 */

#include "ai-tui-page-diff.h"
#include "ai-tui-pages-list.h"

#include "vcs/ai-vcs-private.h"

#include <string.h>

#define MAX_TURNS (40)      /* whose files are counted */

enum { ROW_TURN = 1, ROW_FILE, ROW_COPY, ROW_LINE };

typedef struct
{
	gint           turn;
	AiCheckpoint  *before;
	AiCheckpoint  *after;
	AiDiff        *diff;
	gchar         *error;
} Turn;

typedef struct
{
	GPtrArray     *turns;       /* Turn, newest first */
	GPtrArray     *copies;      /* AiCheckpoint: manual and safety ones, newest first */
	AiCheckpoint  *interrupted;
} Loaded;

typedef struct
{
	AiTuiBase           base;
	AiCheckpointStore  *store;
	Loaded             *loaded;
	AiCheckpointPlan   *plan;
	AiCheckpoint       *undo;
	AiCheckpointPlan   *done;
} CheckpointsPage;

static void
turn_free(gpointer data)
{
	Turn *turn = data;

	g_clear_object(&turn->before);
	g_clear_object(&turn->after);
	g_clear_object(&turn->diff);
	g_free(turn->error);
	g_free(turn);
}

static void
loaded_free(gpointer data)
{
	Loaded *loaded = data;

	g_ptr_array_unref(loaded->turns);
	g_ptr_array_unref(loaded->copies);
	g_clear_object(&loaded->interrupted);
	g_free(loaded);
}

/* ---- loading ---------------------------------------------------------------------- */

static Turn *
find_turn(Loaded *loaded, gint number)
{
	Turn *turn;
	guint i;

	for (i = 0; i < loaded->turns->len; i++)
	{
		turn = g_ptr_array_index(loaded->turns, i);
		if (turn->turn == number)
			return turn;
	}
	turn = g_new0(Turn, 1);
	turn->turn = number;
	g_ptr_array_add(loaded->turns, turn);
	return turn;
}

static gint
newest_turn_first(gconstpointer a, gconstpointer b)
{
	return (*(Turn *const *)b)->turn - (*(Turn *const *)a)->turn;
}

static gpointer
load_checkpoints(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	AiCheckpointStore *store = job->object;
	GError *local = NULL;
	GList *list = ai_checkpoint_store_list(store, cancellable, &local);
	g_autoptr(AiDiffSource) source = NULL;
	Loaded *loaded;
	gint last;
	gint number;
	GList *l;
	guint i;

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	loaded = g_new0(Loaded, 1);
	loaded->turns = g_ptr_array_new_with_free_func(turn_free);
	loaded->copies = g_ptr_array_new_with_free_func(g_object_unref);
	for (l = list; l != NULL; l = l->next)
	{
		AiCheckpoint *point = l->data;
		AiCheckpointPhase phase = ai_checkpoint_get_phase(point);

		if (phase == AI_CHECKPOINT_MANUAL || phase == AI_CHECKPOINT_SAFETY)
			g_ptr_array_insert(loaded->copies, 0, g_object_ref(point));
	}
	g_list_free_full(list, g_object_unref);
	/* By turn and not from the list: two turns with nothing between them
	 * share one checkpoint under two names. */
	last = ai_checkpoint_store_get_last_turn(store, cancellable, NULL);
	for (number = last; number >= 0 && number > last - 200; number--)
	{
		AiCheckpoint *before = ai_checkpoint_store_get_for_turn(store, number, AI_CHECKPOINT_BEFORE_TURN, cancellable, NULL);
		Turn *turn;

		if (before == NULL)
			continue;
		turn = find_turn(loaded, number);
		turn->before = before;
		turn->after = ai_checkpoint_store_get_for_turn(store, number, AI_CHECKPOINT_AFTER_TURN, cancellable, NULL);
	}
	g_ptr_array_sort(loaded->turns, newest_turn_first);
	source = ai_diff_source_new(ai_checkpoint_store_get_directory(store), ai_checkpoint_store_get_session(store));
	for (i = 0; i < MIN(loaded->turns->len, MAX_TURNS) && !g_cancellable_is_cancelled(cancellable); i++)
	{
		Turn *turn = g_ptr_array_index(loaded->turns, i);
		g_autofree gchar *argument = g_strdup_printf("%d", turn->turn);

		turn->diff = ai_diff_source_load(source, AI_DIFF_KIND_TURN, argument, cancellable, &local);
		if (local != NULL)
			turn->error = g_strdup(local->message);
		g_clear_error(&local);
	}
	loaded->interrupted = ai_checkpoint_store_get_interrupted(store, cancellable, NULL);
	return loaded;
}

static void
on_checkpoints(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	CheckpointsPage *self = page;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->loaded, loaded_free);
	self->loaded = g_steal_pointer(result);
}

static void
checkpoints_load(gpointer page)
{
	CheckpointsPage *self = page;
	AiTuiJob job = { 0 };

	if (self->store == NULL)
		return;
	job.object = self->store;
	ai_tui_load(self, "the checkpoints", &job, load_checkpoints, loaded_free, on_checkpoints);
}

static void
checkpoints_start(gpointer page, const gchar *argument)
{
	CheckpointsPage *self = page;

	if (ai_tui_session(self) != NULL)
		self->store = ai_checkpoint_store_new(ai_tui_directory(self), ai_tui_session(self));
	if (argument != NULL)
	{
		g_autofree gchar *key = g_strdup_printf("turn %s", argument);

		ai_tui_select(self, key);
	}
}

static void
checkpoints_clear(gpointer page)
{
	CheckpointsPage *self = page;

	g_clear_object(&self->store);
	g_clear_pointer(&self->loaded, loaded_free);
	g_clear_object(&self->plan);
	g_clear_object(&self->undo);
	g_clear_object(&self->done);
}

/* ---- building ----------------------------------------------------------------------------- */

static void
build_plan(CheckpointsPage *self, AiCheckpointPlan *plan, const gchar *key, const gchar *title, gboolean only_failed)
{
	static const struct { const gchar *word; AiStyleTag tag; } actions[] = {
		{ "create", AI_STYLE_ADDED }, { "overwrite", AI_STYLE_STATUS }, { "delete", AI_STYLE_REMOVED }, { "keep", AI_STYLE_DIM }
	};
	g_autofree gchar *summary = ai_checkpoint_plan_dup_summary(plan);
	guint i;

	ai_tui_section(self, key, TRUE, "%s", title);
	ai_tui_note(self, AI_STYLE_STATUS, "%s", summary);
	for (i = 0; i < ai_checkpoint_plan_get_n_changes(plan); i++)
	{
		const gchar *path, *detail;
		AiCheckpointAction action;
		gboolean done;
		g_autofree gchar *shown = NULL;
		g_autofree gchar *row = NULL;

		ai_checkpoint_plan_get_change(plan, i, &path, &action, &detail, &done);
		if (only_failed && done)
			continue;
		shown = ai_vcs_display_path(path);
		row = g_strdup_printf("%s %u", key, i);
		ai_tui_row(self, row, ROW_LINE, NULL, NULL, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, actions[MIN(action, 3)].tag, actions[MIN(action, 3)].word);
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_TOOL_TARGET, shown);
		/* why a file is left alone is never left out, however narrow */
		if (action != AI_CHECKPOINT_ACTION_KEEP)
			ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, detail);
		else if (detail != NULL)
		{
			guint table = self->base.table;

			ai_tui_details(self);
			ai_tui_note(self, AI_STYLE_DIM, "%s", detail);
			ai_tui_details_end(self);
			self->base.table = table;
		}
	}
	ai_tui_section_end(self);
}

static void
build_turn(CheckpointsPage *self, Turn *turn)
{
	AiCheckpoint *point = turn->after != NULL ? turn->after : turn->before;
	g_autofree gchar *key = g_strdup_printf("turn %d", turn->turn);
	g_autofree gchar *when = ai_tui_ago(ai_checkpoint_get_time(point));
	guint n = turn->diff != NULL ? ai_diff_get_n_files(turn->diff) : 0;
	gboolean open = ai_tui_row(self, key, ROW_TURN, NULL, NULL, TRUE);
	guint i;

	ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_STRONG, "turn %d", turn->turn);
	if (turn->error != NULL)
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_ERROR, "unreadable");
	else if (turn->diff == NULL)
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "?");
	else if (n == 0)
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "no files");
	else
		ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_DEFAULT, "%u %s", n, n == 1 ? "file" : "files");
	if (n > 0)
	{
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT, AI_STYLE_ADDED, "+%u", ai_diff_get_additions(turn->diff));
		ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_REMOVED, "-%u", ai_diff_get_deletions(turn->diff));
	}
	else
	{
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "");
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "");
	}
	ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_DIM, when);
	ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, ai_checkpoint_get_label(turn->before));
	if (turn->after == NULL)
		ai_tui_cell(self, AI_TUI_CELL_DROP_3, AI_STYLE_STATUS, "not ended");
	if (!open)
		return;
	{
		guint table = self->base.table;

		ai_tui_details(self);
		if (turn->error != NULL)
			ai_tui_note(self, AI_STYLE_ERROR, "%s", turn->error);
		for (i = 0; i < n; i++)
		{
			AiDiffFile *file = ai_diff_get_file(turn->diff, i);
			g_autofree gchar *name = ai_diff_file_dup_display_path(file);
			g_autofree gchar *row = g_strdup_printf("%s %s", key, name);
			const gchar *letter;
			AiStyleTag tag;

			letter = ai_tui_diff_letter(file, &tag);
			ai_tui_row(self, row, ROW_FILE, NULL, NULL, FALSE);
			ai_tui_cell(self, AI_TUI_CELL_LEFT, tag, letter);
			ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_TOOL_TARGET, name);
			ai_tui_diff_counts(self, file);
		}
		for (i = 0; i < ai_checkpoint_get_n_skipped(turn->before); i++)
		{
			const gchar *path, *reason;
			g_autofree gchar *shown = NULL;

			ai_checkpoint_get_skipped(turn->before, i, &path, &reason, NULL);
			shown = ai_vcs_display_path(path);
			ai_tui_note(self, AI_STYLE_DIM, "Not stored: %s (%s)", shown, reason);
		}
		ai_tui_details_end(self);
		self->base.table = table;
	}
}

static void
checkpoints_build(gpointer page)
{
	CheckpointsPage *self = page;
	guint i;

	if (self->store == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "This conversation has no session yet, so nothing was stored.");
		return;
	}
	if (self->plan != NULL)
		build_plan(self, self->plan, "plan", "What going back would do", FALSE);
	if (self->done != NULL)
		build_plan(self, self->done, "done", ai_checkpoint_plan_get_n_failed(self->done) > 0 ? "Not everything went back" : "Done", TRUE);
	if (self->loaded == NULL)
		return;
	if (self->loaded->interrupted != NULL)
		ai_tui_note(self, AI_STYLE_ERROR, "Going back was interrupted half way. i restores the copy from before it, I leaves the files as they are.");
	if (self->undo != NULL)
		ai_tui_note(self, AI_STYLE_STATUS, "u undoes the last going back.");
	if (self->loaded->turns->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "No turn of this session was stored yet.");
		ai_tui_note(self, AI_STYLE_DIM, "Inside a git repository the files are stored before and after every turn. c stores them now.");
	}
	else
	{
		ai_tui_section(self, "turns", TRUE, "Turns (%u)", self->loaded->turns->len);
		for (i = 0; i < self->loaded->turns->len; i++)
			build_turn(self, g_ptr_array_index(self->loaded->turns, i));
		ai_tui_section_end(self);
	}
	if (self->loaded->copies->len > 0)
	{
		ai_tui_section(self, "copies", FALSE, "Other copies (%u)", self->loaded->copies->len);
		for (i = 0; i < self->loaded->copies->len; i++)
		{
			AiCheckpoint *point = g_ptr_array_index(self->loaded->copies, i);
			g_autofree gchar *key = g_strdup_printf("copy %u", ai_checkpoint_get_number(point));
			g_autofree gchar *when = ai_tui_ago(ai_checkpoint_get_time(point));

			ai_tui_row(self, key, ROW_COPY, g_object_ref(point), g_object_unref, FALSE);
			ai_tui_cellf(self, AI_TUI_CELL_RIGHT, AI_STYLE_DIM, "#%u", ai_checkpoint_get_number(point));
			ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DEFAULT,
			            ai_checkpoint_get_phase(point) == AI_CHECKPOINT_SAFETY ? "before going back" : "by hand");
			ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, when);
			ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, ai_checkpoint_get_label(point));
		}
		ai_tui_section_end(self);
	}
}

/* ---- going back -------------------------------------------------------------------------------- */

static Turn *
current_turn(CheckpointsPage *self)
{
	AiTuiRow *row = ai_tui_current(self);
	guint i;

	if (self->loaded == NULL || row == NULL || (row->kind != ROW_TURN && row->kind != ROW_FILE))
		return NULL;
	for (i = 0; i < self->loaded->turns->len; i++)
	{
		Turn *turn = g_ptr_array_index(self->loaded->turns, i);

		if (turn->turn == (gint)g_ascii_strtoll(row->key + strlen("turn "), NULL, 10))
			return turn;
	}
	return NULL;
}

static gpointer
make_plan(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return ai_checkpoint_store_plan_restore(job->object, job->other, cancellable, error);
}

static gpointer
restore(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return ai_checkpoint_store_restore(job->object, job->other, (AiCheckpointRestoreFlags)job->number, cancellable, error);
}

static void ask_plan(CheckpointsPage *self, AiCheckpoint *target, const gchar *where);
static void on_restore_confirmed(gpointer page, const gchar *value, AiTuiJob *job);

static void
on_restored(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	CheckpointsPage *self = page;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY))
	{
		g_auto(GStrv) others = ai_checkpoint_plan_dup_other_sessions(job->other);
		g_autofree gchar *names = others != NULL ? g_strjoinv(", ", others) : g_strdup("another one");
		g_autofree gchar *question = g_strdup_printf("Another session works in these files too. Change them under it?\nIt is %s.", names);
		AiTuiJob next = *job;

		ai_tui_set_error(self, NULL);
		next.number |= AI_CHECKPOINT_RESTORE_SHARED;
		ai_tui_confirm(self, question, "Yes, go back all the same", &next, on_restore_confirmed);
		return;
	}
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
	{
		ask_plan(self, ai_checkpoint_plan_get_target(job->other), job->text);
		/* after it: an act begins with a clean page */
		ai_tui_set_error(self, "The files have changed since the plan was made. Here is a new one.");
		return;
	}
	if (error != NULL)
		return;
	g_clear_object(&self->plan);
	g_set_object(&self->done, AI_CHECKPOINT_PLAN(*result));
	g_set_object(&self->undo, ai_checkpoint_plan_get_safety(*result));
	if (ai_checkpoint_plan_get_n_failed(*result) > 0)
		ai_tui_say(self, "%u files could not be changed; they are named above", ai_checkpoint_plan_get_n_failed(*result));
	else
		ai_tui_say(self, "The files are as they were %s. u undoes this.", job->text);
	checkpoints_load(self);
}

static void
on_restore_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Going back", "", job, restore, g_object_unref, on_restored);
}

static void
on_plan(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	CheckpointsPage *self = page;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *question = NULL;
	AiTuiJob next = *job;

	if (error != NULL)
		return;
	g_set_object(&self->plan, AI_CHECKPOINT_PLAN(*result));
	g_clear_object(&self->done);
	summary = ai_checkpoint_plan_dup_summary(self->plan);
	if (ai_checkpoint_plan_count(self->plan, AI_CHECKPOINT_ACTION_CREATE) + ai_checkpoint_plan_count(self->plan, AI_CHECKPOINT_ACTION_OVERWRITE)
	    + ai_checkpoint_plan_count(self->plan, AI_CHECKPOINT_ACTION_DELETE) == 0)
	{
		ai_tui_say(self, "The files are already as they were %s", job->text);
		return;
	}
	next.other = self->plan;
	question = g_strdup_printf("Put the files back as they were %s?\n%s A copy of how they are now is kept.", job->text, summary);
	ai_tui_confirm(self, question, "Yes, change the files", &next, on_restore_confirmed);
}

static void
ask_plan(CheckpointsPage *self, AiCheckpoint *target, const gchar *where)
{
	AiTuiJob job = { 0 };

	job.object = self->store;
	job.other = target;
	job.text = where;
	ai_tui_act(self, "Looking at what would change", "", &job, make_plan, g_object_unref, on_plan);
}

static void
on_side(gpointer page, const gchar *value, AiTuiJob *job)
{
	CheckpointsPage *self = page;
	gboolean before = strcmp(value, "before") == 0;
	g_autofree gchar *where = g_strdup_printf("%s turn %d", before ? "before" : "after", (gint)job->number);

	ask_plan(self, before ? job->object : job->other, where);
}

static void
do_restore(gpointer page)
{
	CheckpointsPage *self = page;
	AiTuiRow *row = ai_tui_current(self);
	Turn *turn = current_turn(self);
	AiTuiJob job = { 0 };
	g_autofree gchar *prompt = NULL;
	GList *list = NULL;

	if (row != NULL && row->kind == ROW_COPY)
	{
		g_autofree gchar *where = g_strdup_printf("at copy #%u", ai_checkpoint_get_number(row->item));

		ask_plan(self, row->item, where);
		return;
	}
	if (turn == NULL)
	{
		ai_tui_say(self, "Put the cursor on a turn or a copy first");
		return;
	}
	if (turn->after == NULL)
	{
		g_autofree gchar *where = g_strdup_printf("before turn %d", turn->turn);

		ask_plan(self, turn->before, where);
		return;
	}
	job.object = turn->before;
	job.other = turn->after;
	job.number = turn->turn;
	prompt = g_strdup_printf("Go back to the files as they were:");
	{
		g_autofree gchar *first = g_strdup_printf("Before turn %d", turn->turn);
		g_autofree gchar *second = g_strdup_printf("After turn %d", turn->turn);

		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, first, "undoes this turn and every later one", "before"));
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, second, "undoes only the later ones", "after"));
	}
	ai_tui_choose(self, "checkpoint-side", prompt, list, &job, on_side);
}

static void
do_undo(gpointer page)
{
	CheckpointsPage *self = page;

	if (self->undo == NULL)
		ai_tui_say(self, "Nothing was undone from here; the copies below are from earlier times");
	else
		ask_plan(self, self->undo, "before you went back");
}

static void
do_drop_plan(gpointer page)
{
	CheckpointsPage *self = page;

	g_clear_object(&self->plan);
	g_clear_object(&self->done);
	ai_tui_changed(self);
}

/* ---- the rest -------------------------------------------------------------------------------------- */

static void
do_interrupted(gpointer page)
{
	CheckpointsPage *self = page;

	if (self->loaded != NULL && self->loaded->interrupted != NULL)
		ask_plan(self, self->loaded->interrupted, "before it was interrupted");
	else
		ai_tui_say(self, "Nothing was interrupted");
}

static gpointer
forget_interrupted(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return GINT_TO_POINTER(ai_checkpoint_store_clear_interrupted(job->object, cancellable, error));
}

static void
reload(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	if (error == NULL)
		checkpoints_load(page);
}

static void
do_leave_interrupted(gpointer page)
{
	CheckpointsPage *self = page;
	AiTuiJob job = { 0 };

	if (self->loaded == NULL || self->loaded->interrupted == NULL)
		return;
	job.object = self->store;
	ai_tui_act(self, "Forgetting it", "The files stay as they are", &job, forget_interrupted, NULL, reload);
}

static gpointer
capture(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return ai_checkpoint_store_capture(job->object, AI_CHECKPOINT_MANUAL, -1, job->text, cancellable, error);
}

static void
on_captured(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	if (error != NULL)
		return;
	if (ai_checkpoint_get_is_new(*result))
		ai_tui_say(page, "The files are stored as copy #%u", ai_checkpoint_get_number(*result));
	else
		ai_tui_say(page, "Nothing has changed since copy #%u", ai_checkpoint_get_number(*result));
	checkpoints_load(page);
}

static void
on_label(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	next.text = *value != '\0' ? value : NULL;
	ai_tui_set_open(page, "copies", TRUE);
	ai_tui_act(page, "Storing the files", "", &next, capture, g_object_unref, on_captured);
}

static void
do_capture(gpointer page)
{
	CheckpointsPage *self = page;
	AiTuiJob job = { 0 };

	if (self->store == NULL)
		return;
	job.object = self->store;
	ai_tui_ask(self, "checkpoint-label", "A name for this copy (may be empty):", NULL, &job, on_label);
}

static void
show_diff(CheckpointsPage *self)
{
	AiTuiRow *row = ai_tui_current(self);
	Turn *turn = current_turn(self);
	g_autofree gchar *argument = NULL;

	if (turn != NULL)
		argument = g_strdup_printf("turn %d", turn->turn);
	else if (row != NULL && row->kind == ROW_COPY)
		argument = g_strdup_printf("between %s", ai_checkpoint_get_tree(row->item));
	if (argument != NULL)
		self->base.host->open_page(self->base.host->data, "diff", argument);
	else
		ai_tui_say(self, "Put the cursor on a turn or a copy first");
}

static void do_diff(gpointer page) { show_diff(page); }

static void
checkpoints_open(gpointer page, AiTuiRow *row)
{
	if (row->kind != ROW_LINE)
		show_diff(page);
}

static const AiTuiCommand COMMANDS[] = {
	{ "R", "put the files back as they were; shows the plan and asks first", do_restore },
	{ "u", "undo the last going back", do_undo },
	{ "x", "put the plan away", do_drop_plan },
	{ "d", "what the turn changed, or what changed since a copy", do_diff },
	{ "c", "store the files as they are now", do_capture },
	{ "i", "restore the copy from before an interrupted going back", do_interrupted },
	{ "I", "leave the files as they are after one", do_leave_interrupted },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(CheckpointsPage), COMMANDS, checkpoints_start, checkpoints_load, checkpoints_build, checkpoints_open,
	checkpoints_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_checkpoints, "checkpoints", "Checkpoints", "rewind-files", KIND,
                   "TAB files  RET diff  R go back  u undo  c store now  ? keys")
