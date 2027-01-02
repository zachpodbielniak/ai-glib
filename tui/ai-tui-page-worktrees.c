/*
 * ai-tui-page-worktrees.c - Linked worktrees: whose, in what state, and why kept
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_TREE = 1, ROW_PLAN };

typedef struct
{
	AiTuiBase    base;
	AiWorktrees *worktrees;
	GPtrArray   *trees;       /* AiWorktree */
	GHashTable  *checks;      /* path -> AiWorktreeCheck */
	GPtrArray   *plan;        /* AiWorktreeCheck, of a cleanup */
} WorktreesPage;

/* ---- loading -------------------------------------------------------------------- */

static gpointer
load_trees(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_worktrees_list(job->object, cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static gpointer
check_tree(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return ai_worktrees_check(job->object, job->text, cancellable, error);
}

static void
on_check(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	WorktreesPage *self = page;

	if (error == NULL)
		g_hash_table_insert(self->checks, g_strdup(job->text), g_steal_pointer(result));
	else
		/* one that cannot be looked at is no reason to say nothing about the others */
		ai_tui_set_error(self, NULL);
}

static void
on_trees(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	WorktreesPage *self = page;
	guint i;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->trees, g_ptr_array_unref);
	self->trees = g_steal_pointer(result);
	g_hash_table_remove_all(self->checks);
	/* Each by itself: looking for everything a removal would lose takes a
	 * second in a large repository, and the list need not wait for it. */
	for (i = 0; i < self->trees->len; i++)
	{
		AiWorktree *tree = g_ptr_array_index(self->trees, i);
		AiTuiJob next = { 0 };

		if (ai_worktree_get_is_main(tree) || ai_worktree_get_is_missing(tree))
			continue;
		next.object = self->worktrees;
		next.text = ai_worktree_get_path(tree);
		next.number = i;
		ai_tui_load(self, "what is in each of them", &next, check_tree, g_object_unref, on_check);
	}
}

static void
worktrees_load(gpointer page)
{
	WorktreesPage *self = page;
	AiTuiJob job = { 0 };

	job.object = self->worktrees;
	ai_tui_load(self, "the worktrees", &job, load_trees, (GDestroyNotify)g_ptr_array_unref, on_trees);
}

static void do_clean(gpointer page);

static void
worktrees_start(gpointer page, const gchar *argument)
{
	WorktreesPage *self = page;

	self->worktrees = ai_worktrees_new(ai_tui_directory(self));
	self->checks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	if (g_strcmp0(argument, "clean") == 0)
		do_clean(self);
}

static void
worktrees_clear(gpointer page)
{
	WorktreesPage *self = page;

	g_clear_object(&self->worktrees);
	g_clear_pointer(&self->trees, g_ptr_array_unref);
	g_clear_pointer(&self->checks, g_hash_table_unref);
	g_clear_pointer(&self->plan, g_ptr_array_unref);
}

/* ---- building ------------------------------------------------------------------------ */

static void
build_tree(WorktreesPage *self, AiWorktree *tree)
{
	const gchar *path = ai_worktree_get_path(tree);
	AiWorktreeCheck *check = g_hash_table_lookup(self->checks, path);
	g_autofree gchar *name = g_path_get_basename(path);
	g_autofree gchar *display = g_filename_display_name(name);
	g_autofree gchar *full = g_filename_display_name(path);
	g_autofree gchar *key = g_strconcat("tree ", full, NULL);
	gint64 used = MAX(ai_worktree_get_last_used(tree), ai_worktree_get_created(tree));
	g_autofree gchar *when = ai_tui_ago(used);
	const gchar *session = ai_worktree_get_session(tree);
	gboolean mine = session != NULL && g_strcmp0(session, ai_tui_session(self)) == 0;
	const gchar *state;
	AiStyleTag tag = AI_STYLE_DEFAULT;
	gboolean open = ai_tui_row(self, key, ROW_TREE, g_object_ref(tree), g_object_unref, TRUE);

	if (ai_worktree_get_is_main(tree))
	{
		state = "main";
		tag = AI_STYLE_DIM;
	}
	else if (ai_worktree_get_is_missing(tree))
	{
		state = "gone";
		tag = AI_STYLE_ERROR;
	}
	else if (ai_worktree_get_is_locked(tree))
		state = "locked";
	else if (check == NULL)
	{
		state = "...";
		tag = AI_STYLE_DIM;
	}
	else if (ai_worktree_check_get_has_changes(check))
	{
		state = "changes";
		tag = AI_STYLE_STATUS;
	}
	else if (ai_worktree_check_get_n_unpushed(check) > 0)
	{
		state = "unpushed";
		tag = AI_STYLE_STATUS;
	}
	else if (ai_worktree_check_get_is_merged(check))
	{
		state = "merged";
		tag = AI_STYLE_TOOL_OK;
	}
	else
		state = ai_worktree_check_get_can_remove(check) ? "clean" : "kept";
	ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_TOOL_TARGET, display);
	ai_tui_cell(self, AI_TUI_CELL_LEFT, tag, state);
	ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, ai_worktree_get_branch(tree) != NULL ? ai_worktree_get_branch(tree) : "no branch");
	ai_tui_cell(self, AI_TUI_CELL_DROP_2, mine ? AI_STYLE_MENTION : AI_STYLE_DIM,
	            mine ? "this session" : session != NULL ? "a session" : ai_worktree_get_is_managed(tree) ? "nobody" : ai_worktree_get_is_main(tree) ? "" : "not ours");
	ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, when);
	if (ai_worktree_get_is_settled(tree))
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, "settled");
	if (!open)
		return;
	{
		guint table = self->base.table;

		ai_tui_details(self);
		ai_tui_field(self, "Path", AI_STYLE_TOOL_TARGET, full);
		ai_tui_field(self, "Started from", AI_STYLE_DEFAULT, ai_worktree_get_base(tree));
		ai_tui_field(self, "Commit", AI_STYLE_DIM, ai_worktree_get_head(tree));
		ai_tui_field(self, "Session", AI_STYLE_DIM, session);
		ai_tui_field(self, "Warning", AI_STYLE_STATUS, ai_worktree_get_warning(tree));
		if (check != NULL)
		{
			g_autofree gchar *ignored = ai_worktree_check_get_n_ignored(check) > 0
				? ai_tui_count(ai_worktree_check_get_n_ignored(check), "ignored file would go with it", "ignored files would go with it") : NULL;

			ai_tui_field(self, ai_worktree_check_get_can_remove(check) ? "Removable" : "Kept because",
			             ai_worktree_check_get_can_remove(check) ? AI_STYLE_TOOL_OK : AI_STYLE_STATUS,
			             ai_worktree_check_get_can_remove(check) ? "yes, nothing would be lost" : ai_worktree_check_get_reason(check));
			ai_tui_field(self, "Note", AI_STYLE_DIM, ignored);
		}
		if (!ai_worktree_get_is_managed(tree) && !ai_worktree_get_is_main(tree))
			ai_tui_note(self, AI_STYLE_DIM, "ai-glib did not make this one, so cleaning up leaves it alone. t takes it over.");
		ai_tui_details_end(self);
		self->base.table = table;
	}
}

static void
build_plan(WorktreesPage *self)
{
	guint i, n = 0;

	for (i = 0; i < self->plan->len; i++)
		n += ai_worktree_check_get_can_remove(g_ptr_array_index(self->plan, i));
	ai_tui_section(self, "plan", TRUE, "Cleaning up would remove %u of %u", n, self->plan->len);
	if (self->plan->len == 0)
		ai_tui_note(self, AI_STYLE_DIM, "No worktree that ai-glib made fits.");
	for (i = 0; i < self->plan->len; i++)
	{
		AiWorktreeCheck *check = g_ptr_array_index(self->plan, i);
		gboolean remove = ai_worktree_check_get_can_remove(check);
		g_autofree gchar *path = g_filename_display_name(ai_worktree_get_path(ai_worktree_check_get_worktree(check)));
		g_autofree gchar *key = g_strdup_printf("plan %u", i);

		ai_tui_row(self, key, ROW_PLAN, NULL, NULL, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, remove ? AI_STYLE_REMOVED : AI_STYLE_DIM, remove ? "remove" : "keep");
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_TOOL_TARGET, path);
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, ai_worktree_check_get_reason(check));
	}
	ai_tui_section_end(self);
}

static void
worktrees_build(gpointer page)
{
	WorktreesPage *self = page;
	guint i;

	if (self->plan != NULL)
		build_plan(self);
	if (self->trees == NULL)
		return;
	ai_tui_section(self, "trees", TRUE, "Worktrees (%u)", self->trees->len);
	for (i = 0; i < self->trees->len; i++)
		build_tree(self, g_ptr_array_index(self->trees, i));
	ai_tui_section_end(self);
	if (self->trees->len <= 1)
		ai_tui_note(self, AI_STYLE_DIM, "Only the repository itself. n makes a worktree, so that a second session can work beside this one.");
}

/* ---- making ------------------------------------------------------------------------------- */

static gpointer
create_tree(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	/* Where and under which name, as everywhere a worktree is made. */
	g_autoptr(AiConfig) config = ai_config_new();
	g_autofree gchar *location = ai_config_dup_worktree_location(config);
	g_autoptr(AiWorktrees) worktrees = g_object_new(AI_TYPE_WORKTREES, "directory", job->directory, "root", location,
		"branch-prefix", ai_config_get_worktree_branch_prefix(config), NULL);
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();

	g_object_set(options, "session", job->text3, NULL);
	if (job->text != NULL)
		g_object_set(options, "branch", job->text, NULL);
	if (job->text2 != NULL)
		g_object_set(options, "base", job->text2, NULL);
	g_object_set(options, "all-repositories", job->flag, NULL);
	return ai_project_worktree_create(worktrees, options, cancellable, error);
}

/* Every script whose command was shown. */
static gpointer
allow_scripts(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GList *done = NULL, *l;
	gchar *notice;

	for (l = ai_project_worktree_get_runs(job->object); l != NULL; l = l->next)
	{
		AiProjectFile *file = ai_project_run_get_file(l->data);
		AiProjectScript *script = ai_project_run_get_script(l->data);

		if (ai_project_run_get_state(l->data) != AI_PROJECT_RUN_WAITING)
			continue;
		if (!ai_project_file_approve(file, script, cancellable, error))
		{
			g_list_free_full(done, g_object_unref);
			return NULL;
		}
		done = g_list_append(done, ai_project_run_script(file, script, 0, cancellable));
	}
	notice = ai_project_runs_dup_notice(done);
	g_list_free_full(done, g_object_unref);
	return notice != NULL ? notice : g_strdup("");
}

static void
on_scripts_ran(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	if (error == NULL && *(const gchar *)*result != '\0')
		ai_tui_set_error(page, *result);
}

static void
on_scripts_allowed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Running the project's scripts", "The worktree is ready", job, allow_scripts, g_free, on_scripts_ran);
}

static void
ask_scripts(gpointer page, AiProjectWorktree *made)
{
	g_autoptr(GString) question = g_string_new("The project wants to run this in it. Allow exactly these, now and next time?");
	AiTuiJob job = { 0 };
	GList *l;

	for (l = ai_project_worktree_get_runs(made); l != NULL; l = l->next)
	{
		AiProjectScript *script = ai_project_run_get_script(l->data);
		g_autofree gchar *command = ai_project_script_dup_command_line(script);

		if (ai_project_run_get_state(l->data) == AI_PROJECT_RUN_WAITING)
			g_string_append_printf(question, "\n%s: %s", ai_project_script_get_name(script), command);
	}
	job.object = made;
	ai_tui_confirm(page, question->str, "Yes, allow exactly these, and run them", &job, on_scripts_allowed);
}

static void
on_created(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	WorktreesPage *self = page;
	AiWorktree *tree;
	g_autofree gchar *path = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *notice = NULL;
	guint n;

	(void)job;
	if (error != NULL)
		return;
	tree = ai_project_worktree_get_worktree(*result);
	path = g_filename_display_name(ai_worktree_get_path(tree));
	key = g_strconcat("tree ", path, NULL);
	notice = ai_project_worktree_dup_notice(*result);
	n = g_list_length(ai_project_worktree_get_worktrees(*result));
	if (n > 1)
		ai_tui_say(self, "Made %u in %s on %s", n, ai_project_worktree_get_directory(*result), ai_worktree_get_branch(tree));
	else
		ai_tui_say(self, "Made %s on %s", path, ai_worktree_get_branch(tree));
	ai_tui_select(self, key);
	worktrees_load(self);
	if (notice != NULL)
		ai_tui_set_error(self, notice);
	if (ai_project_worktree_get_n_waiting(*result) > 0)
		ask_scripts(self, *result);
}

static void
on_base(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	next.text2 = *value != '\0' ? value : NULL;
	ai_tui_act(page, "Making a worktree", "", &next, create_tree, g_object_unref, on_created);
}

static void
on_branch(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	next.text = *value != '\0' ? value : NULL;
	ai_tui_ask(page, "worktree-base", "Start from (empty: what is checked out here):", NULL, &next, on_base);
}

static void
ask_new(gpointer page, gboolean all)
{
	WorktreesPage *self = page;
	AiTuiJob job = { 0 };

	job.object = self->worktrees;
	job.directory = ai_tui_directory(self);
	job.text3 = ai_tui_session(self);
	job.flag = all;
	ai_tui_ask(self, "worktree-branch", all ? "Name of the new branch in every repository (empty: one is made up):"
	           : "Name of the new branch (empty: one is made up):", NULL, &job, on_branch);
}

static void
do_new(gpointer page)
{
	ask_new(page, FALSE);
}

static void
do_new_all(gpointer page)
{
	ask_new(page, TRUE);
}

/* ---- removing -------------------------------------------------------------------------------- */

static gpointer
remove_tree(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return ai_worktrees_remove(job->object, job->text, job->flag, cancellable, error);
}

static void
on_removed(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	if (error != NULL)
		return;
	if (ai_worktree_check_get_was_removed(*result))
		ai_tui_say(page, "Removed. %s", ai_worktree_check_get_reason(*result) != NULL ? ai_worktree_check_get_reason(*result) : "");
	else
		ai_tui_set_error(page, ai_worktree_check_get_reason(*result));
	worktrees_load(page);
}

static void
on_remove_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Removing the worktree", "", job, remove_tree, g_object_unref, on_removed);
}

static void
do_remove(gpointer page)
{
	WorktreesPage *self = page;
	AiWorktree *tree = ai_tui_current_item(self, ROW_TREE, "a worktree");
	AiWorktreeCheck *check;
	g_autofree gchar *path = NULL;
	g_autofree gchar *question = NULL;
	AiTuiJob job = { 0 };

	if (tree == NULL)
		return;
	if (ai_worktree_get_is_main(tree))
	{
		ai_tui_say(self, "This is the repository itself");
		return;
	}
	if (ai_worktree_get_is_missing(tree))
	{
		ai_tui_say(self, "Its directory is gone; P forgets it");
		return;
	}
	check = g_hash_table_lookup(self->checks, ai_worktree_get_path(tree));
	if (check == NULL && self->base.n_loading > 0)
	{
		ai_tui_say(self, "Still looking at what is in it");
		return;
	}
	path = g_filename_display_name(ai_worktree_get_path(tree));
	job.object = self->worktrees;
	job.text = ai_worktree_get_path(tree);
	job.flag = check == NULL || !ai_worktree_check_get_can_remove(check);
	question = job.flag
		? g_strdup_printf("Remove %s although something is in it?\n%s Uncommitted files are stored as a checkpoint first; a branch with commits of its own stays.",
		                  path, check != NULL ? ai_worktree_check_get_reason(check) : "It could not be looked at.")
		: g_strdup_printf("Remove %s?\nNothing in it would be lost. %u ignored files go with it.", path, ai_worktree_check_get_n_ignored(check));
	ai_tui_confirm(self, question, job.flag ? "Yes, remove it all the same" : "Yes, remove the worktree", &job, on_remove_confirmed);
}

/* ---- cleaning up ------------------------------------------------------------------------------- */

static gpointer
cleanup(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_worktrees_cleanup(job->object, (AiWorktreePolicy)job->number, job->flag, cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static void
on_cleaned(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	WorktreesPage *self = page;
	GPtrArray *checks = *result;
	guint i, n = 0;

	(void)job;
	if (error != NULL)
		return;
	for (i = 0; i < checks->len; i++)
		n += ai_worktree_check_get_was_removed(g_ptr_array_index(checks, i));
	g_clear_pointer(&self->plan, g_ptr_array_unref);
	ai_tui_say(self, "%u %s removed, %u kept", n, n == 1 ? "worktree" : "worktrees", checks->len - n);
	worktrees_load(self);
}

static void
on_clean_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Cleaning up", "", job, cleanup, (GDestroyNotify)g_ptr_array_unref, on_cleaned);
}

static void
on_plan(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	WorktreesPage *self = page;
	g_autofree gchar *question = NULL;
	g_autofree gchar *count = NULL;
	AiTuiJob next = *job;
	guint i, n = 0;

	if (error != NULL)
		return;
	g_clear_pointer(&self->plan, g_ptr_array_unref);
	self->plan = g_steal_pointer(result);
	for (i = 0; i < self->plan->len; i++)
		n += ai_worktree_check_get_can_remove(g_ptr_array_index(self->plan, i));
	if (n == 0)
	{
		ai_tui_say(self, "There is nothing to clean up");
		return;
	}
	next.flag = FALSE;
	count = ai_tui_count(n, "worktree", "worktrees");
	question = g_strdup_printf("Remove the %s marked \"remove\" above?\nEach is looked at once more before it goes.", count);
	ai_tui_confirm(self, question, "Yes, clean up", &next, on_clean_confirmed);
}

static void
on_policy(gpointer page, const gchar *value, AiTuiJob *job)
{
	job->number = g_ascii_strtoll(value, NULL, 10);
	job->flag = TRUE;
	ai_tui_act(page, "Looking at every worktree", "", job, cleanup, (GDestroyNotify)g_ptr_array_unref, on_plan);
}

static void
do_clean(gpointer page)
{
	WorktreesPage *self = page;
	AiTuiJob job = { 0 };
	GList *list = NULL;
	g_autofree gchar *all = g_strdup_printf("%d", AI_WORKTREE_POLICY_MERGED | AI_WORKTREE_POLICY_IDLE | AI_WORKTREE_POLICY_SETTLED);
	g_autofree gchar *merged = g_strdup_printf("%d", AI_WORKTREE_POLICY_MERGED);
	g_autofree gchar *idle = g_strdup_printf("%d", AI_WORKTREE_POLICY_IDLE);
	g_autofree gchar *settled = g_strdup_printf("%d", AI_WORKTREE_POLICY_SETTLED);

	job.object = self->worktrees;
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Merged", "their work is in the main branch", merged));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Settled", "their session is finished with", settled));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Idle", "not used for two weeks", idle));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Any of these", NULL, all));
	ai_tui_choose(self, "worktree-policy", "Clean up worktrees that are:", list, &job, on_policy);
}

static gpointer
prune(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	gint n = ai_worktrees_prune(job->object, cancellable, error);

	return GINT_TO_POINTER(n + 1);
}

static void
on_pruned(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	if (error != NULL)
		return;
	ai_tui_say(page, "%d forgotten", GPOINTER_TO_INT(*result) - 1);
	worktrees_load(page);
}

static void
do_prune(gpointer page)
{
	AiTuiJob job = { 0 };

	job.object = ((WorktreesPage *)page)->worktrees;
	ai_tui_act(page, "Forgetting worktrees whose directory is gone", "", &job, prune, NULL, on_pruned);
}

/* ---- whose it is ---------------------------------------------------------------------------------- */

static gpointer
mark_tree(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return GINT_TO_POINTER(ai_worktrees_mark(job->object, job->text, job->text2, job->flag, cancellable, error));
}

static void
reload(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	if (error == NULL)
		worktrees_load(page);
}

static void
mark(WorktreesPage *self, const gchar *session, gboolean settled, const gchar *did)
{
	AiWorktree *tree = ai_tui_current_item(self, ROW_TREE, "a worktree");
	AiTuiJob job = { 0 };

	if (tree == NULL)
		return;
	if (ai_worktree_get_is_main(tree))
	{
		ai_tui_say(self, "This is the repository itself");
		return;
	}
	job.object = self->worktrees;
	job.text = ai_worktree_get_path(tree);
	job.text2 = session != NULL ? session : ai_worktree_get_session(tree);
	job.flag = settled;
	ai_tui_act(self, "Writing it down", did, &job, mark_tree, NULL, reload);
}

static void
on_take(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Taking it over", "It belongs to this session now", job, mark_tree, NULL, reload);
}

static void
do_take(gpointer page)
{
	WorktreesPage *self = page;
	AiWorktree *tree = ai_tui_current_item(self, ROW_TREE, "a worktree");
	AiTuiJob job = { 0 };

	if (tree == NULL || ai_worktree_get_is_main(tree))
		return;
	if (ai_tui_session(self) == NULL)
	{
		ai_tui_say(self, "There is no session yet");
		return;
	}
	job.object = self->worktrees;
	job.text = ai_worktree_get_path(tree);
	job.text2 = ai_tui_session(self);
	ai_tui_confirm(self, "Make this worktree this session's?\nFrom then on cleaning up may remove it once nothing in it would be lost.",
	               "Yes, take it over", &job, on_take);
}

static void
do_settle(gpointer page)
{
	AiWorktree *tree = ai_tui_current_item(page, ROW_TREE, "a worktree");

	if (tree != NULL)
		mark(page, NULL, !ai_worktree_get_is_settled(tree), ai_worktree_get_is_settled(tree) ? "In use again" : "Settled: cleaning up may take it");
}

/* ---- going there ------------------------------------------------------------------------------------- */

static void
on_go(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	g_autofree gchar *line = g_strdup_printf("%s %s", value, job->text);

	ai_actions_run(b->host->get_actions(b->host->data), line);
}

static void
worktrees_open(gpointer page, AiTuiRow *row)
{
	WorktreesPage *self = page;
	AiActions *actions = self->base.host->get_actions(self->base.host->data);
	AiTuiJob job = { 0 };
	GList *list = NULL;

	if (row->kind != ROW_TREE)
		return;
	job.text = ai_worktree_get_path(row->item);
	if (ai_actions_has(actions, "open-project"))
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "A new session there", NULL, "open-project"));
	if (ai_actions_has(actions, "change-directory"))
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "This session, moved there", NULL, "change-directory"));
	if (list == NULL)
	{
		g_autofree gchar *key = g_strdup(row->key);

		ai_tui_set_open(self, key, !ai_tui_get_open(self, key, FALSE));
		return;
	}
	ai_tui_choose(self, "worktree-open", "Open it with:", list, &job, on_go);
}

static void
do_diff(gpointer page)
{
	AiTuiBase *b = page;
	AiWorktree *tree = ai_tui_current_item(page, ROW_TREE, "a worktree");
	g_autofree gchar *path = NULL;
	g_autofree gchar *argument = NULL;

	if (tree == NULL)
		return;
	path = g_uri_escape_string(ai_worktree_get_path(tree), "/", FALSE);
	argument = g_strdup_printf("in=%s %s%s", path, ai_worktree_get_is_main(tree) ? "uncommitted" : "branch ",
	                           ai_worktree_get_is_main(tree) || ai_worktree_get_base(tree) == NULL ? "" : ai_worktree_get_base(tree));
	b->host->open_page(b->host->data, "diff", argument);
}

static const AiTuiCommand COMMANDS[] = {
	{ "n", "make a worktree", do_new },
	{ "N", "the same in every repository of the project", do_new_all },
	{ "d", "what was changed in it since it was made", do_diff },
	{ "D", "remove it; asks, and says what it holds", do_remove },
	{ "C", "clean up: shows which would go and asks", do_clean },
	{ "s", "settle it, or take it up again", do_settle },
	{ "t", "make it this session's", do_take },
	{ "P", "forget worktrees whose directory is gone", do_prune },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(WorktreesPage), COMMANDS, worktrees_start, worktrees_load, worktrees_build, worktrees_open, worktrees_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_worktrees, "worktrees", "Worktrees", "worktrees", KIND,
                   "TAB details  RET open  n new  d diff  D remove  C clean up  ? keys")
