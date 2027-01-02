/*
 * ai-project-worktree.c - A new worktree, ready to be worked in
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The one call behind "start this in a worktree", so that every place that
 * offers it does the same: what .ai-glib.yaml says about new worktrees, one
 * for each repository of the project when that is asked for, the approved
 * scripts that prepare it, and the directory inside that corresponds to the
 * one the person was in.
 *
 * A worktree that was made is a success whatever became of the scripts: it
 * is there, and ai_project_worktree_dup_notice() says what is missing.
 */

#include "vcs/ai-project-worktree.h"
#include "vcs/ai-repository-set-private.h"
#include "vcs/ai-vcs-private.h"

#include <string.h>

struct _AiProjectWorktree
{
	GObject   parent_instance;
	gchar    *directory;
	GList    *worktrees;
	GList    *runs;
	GString  *problems;
};
/**
 * AiProjectWorktree:
 *
 * What ai_project_worktree_create() made, and what became of the scripts
 * that prepare it.
 *
 * Since: 0.33.0
 */
G_DEFINE_TYPE(AiProjectWorktree, ai_project_worktree, G_TYPE_OBJECT)

static void
ai_project_worktree_finalize(GObject *object)
{
	AiProjectWorktree *self = AI_PROJECT_WORKTREE(object);

	g_free(self->directory);
	g_list_free_full(self->worktrees, g_object_unref);
	g_list_free_full(self->runs, g_object_unref);
	g_string_free(self->problems, TRUE);
	G_OBJECT_CLASS(ai_project_worktree_parent_class)->finalize(object);
}

static void
ai_project_worktree_class_init(AiProjectWorktreeClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_project_worktree_finalize;
}

static void
ai_project_worktree_init(AiProjectWorktree *self)
{
	self->problems = g_string_new(NULL);
}

/**
 * ai_project_worktree_get_directory:
 * @self: what was made
 *
 * Returns: (transfer none) (type filename): where a session starts: the same
 *   place inside as the directory it was made from, when that exists there,
 *   else the top
 *
 * Since: 0.33.0
 */
const gchar *
ai_project_worktree_get_directory(AiProjectWorktree *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_WORKTREE(self), NULL);
	return self->directory;
}

/**
 * ai_project_worktree_get_worktree:
 * @self: what was made
 *
 * Returns: (transfer none): the worktree; the first, where there are several
 *
 * Since: 0.33.0
 */
AiWorktree *
ai_project_worktree_get_worktree(AiProjectWorktree *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_WORKTREE(self), NULL);
	return self->worktrees->data;
}

/**
 * ai_project_worktree_get_worktrees:
 * @self: what was made
 *
 * Returns: (transfer none) (element-type AiWorktree): all of them, one for
 *   each repository with #AiWorktreeOptions:all-repositories
 *
 * Since: 0.33.0
 */
GList *
ai_project_worktree_get_worktrees(AiProjectWorktree *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_WORKTREE(self), NULL);
	return self->worktrees;
}

/**
 * ai_project_worktree_get_runs:
 * @self: what was made
 *
 * Returns: (transfer none) (element-type AiProjectRun) (nullable): the
 *   scripts marked `run-on-worktree-create`, and what became of each. Ask
 *   about one that is %AI_PROJECT_RUN_WAITING, approve it with its
 *   ai_project_run_get_file() and run it with ai_project_run_script_async()
 *
 * Since: 0.33.0
 */
GList *
ai_project_worktree_get_runs(AiProjectWorktree *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_WORKTREE(self), NULL);
	return self->runs;
}

/**
 * ai_project_worktree_get_n_waiting:
 * @self: what was made
 *
 * Returns: how many scripts wait for the person's approval
 *
 * Since: 0.33.0
 */
guint
ai_project_worktree_get_n_waiting(AiProjectWorktree *self)
{
	guint n = 0;
	GList *l;

	g_return_val_if_fail(AI_IS_PROJECT_WORKTREE(self), 0);
	for (l = self->runs; l != NULL; l = l->next)
		n += ai_project_run_get_state(l->data) == AI_PROJECT_RUN_WAITING;
	return n;
}

static void
add_problem(AiProjectWorktree *self, const gchar *text)
{
	if (text != NULL && *text != '\0')
		g_string_append_printf(self->problems, "%s%s", self->problems->len > 0 ? "\n" : "", text);
}

/**
 * ai_project_worktree_dup_notice:
 * @self: what was made
 *
 * Returns: (transfer full) (nullable): what the person has to be told,
 *   one line for each thing: a script that waits for approval or failed, a
 *   project file that is not valid, submodules that did not come; %NULL when
 *   everything is as it should be
 *
 * Since: 0.33.0
 */
gchar *
ai_project_worktree_dup_notice(AiProjectWorktree *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_WORKTREE(self), NULL);
	return self->problems->len > 0 ? g_strdup(self->problems->str) : NULL;
}

static gchar *
same_place(const gchar *from, const gchar *top, const gchar *made)
{
	g_autofree gchar *inside = NULL;
	gsize length = strlen(top);

	if (g_str_has_prefix(from, top) && from[length] == '/')
		inside = g_build_filename(made, from + length + 1, NULL);
	/* A directory nobody has committed does not exist over there. */
	if (inside == NULL || !g_file_test(inside, G_FILE_TEST_IS_DIR))
		return g_strdup(made);
	return g_steal_pointer(&inside);
}

/**
 * ai_project_worktree_create:
 * @worktrees: where from, and where worktrees go
 * @options: (nullable): what to make, or %NULL for the defaults
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Makes a worktree the way the project wants it, for whoever starts
 * something in one: the base, submodules and sparse patterns of
 * `.ai-glib.yaml` where @options does not say, a worktree of every
 * repository of the project with #AiWorktreeOptions:all-repositories, and
 * then the scripts marked `run-on-worktree-create`, unless
 * #AiWorktreeOptions:run-scripts is off. A script runs only when the person
 * has approved exactly that command.
 *
 * Blocks for as long as the scripts take, at most ten minutes each.
 *
 * Returns: (transfer full) (nullable): what was made; show
 *   ai_project_worktree_dup_notice(). On an error nothing is left behind
 *
 * Since: 0.33.0
 */
AiProjectWorktree *
ai_project_worktree_create(AiWorktrees *worktrees, AiWorktreeOptions *options, GCancellable *cancellable,
                           GError **error)
{
	g_autoptr(AiProjectWorktree) self = NULL;
	g_autoptr(AiProjectFile) file = NULL;
	g_autoptr(AiWorktreeOptions) chosen = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *directory = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *top = NULL;
	gboolean all = FALSE, run = TRUE;
	GList *l;

	g_return_val_if_fail(AI_IS_WORKTREES(worktrees), NULL);
	g_return_val_if_fail(options == NULL || AI_IS_WORKTREE_OPTIONS(options), NULL);
	self = g_object_new(AI_TYPE_PROJECT_WORKTREE, NULL);
	chosen = ai_worktree_options_copy(options);
	g_object_get(chosen, "all-repositories", &all, "run-scripts", &run, NULL);
	g_object_get(worktrees, "directory", &directory, NULL);
	real = g_canonicalize_filename(directory, NULL);
	top = ai_vcs_find_root(real);

	file = ai_project_file_load(real, cancellable, &local);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	if (file == NULL && !g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
	{
		g_autofree gchar *said = g_strdup_printf("%s was not used: %s", AI_PROJECT_FILE_NAME, local->message);

		add_problem(self, said);
	}

	if (all)
	{
		g_autoptr(AiRepositorySet) set = NULL;
		g_autofree gchar *session = NULL;
		g_autofree gchar *where = NULL;
		g_autofree gchar *prefix = NULL;
		g_autofree gchar *folder = NULL;

		/* From the top of the project, wherever in it the person was. */
		if (top == NULL)
			top = g_strdup(real);
		g_object_get(chosen, "session", &session, NULL);
		g_object_get(worktrees, "root", &where, "branch-prefix", &prefix, NULL);
		set = ai_repository_set_new(top, session, file != NULL ? ai_project_file_get_ignored_repositories(file) : NULL);
		self->worktrees = ai_repository_set_create_worktrees_in(set, chosen, where, prefix, &folder, cancellable, error);
		if (self->worktrees == NULL)
			return NULL;
		self->directory = same_place(real, top, folder);
	}
	else
	{
		AiWorktree *made;

		if (file != NULL)
			ai_project_file_apply_worktree_defaults(file, chosen);
		made = ai_worktrees_create(worktrees, chosen, cancellable, error);
		if (made == NULL)
			return NULL;
		self->worktrees = g_list_prepend(NULL, made);
		self->directory = top != NULL ? same_place(real, top, ai_worktree_get_path(made))
		                              : g_strdup(ai_worktree_get_path(made));
	}

	for (l = self->worktrees; l != NULL; l = l->next)
	{
		const gchar *path = ai_worktree_get_path(l->data);
		g_autoptr(GError) bad = NULL;
		GList *runs;

		add_problem(self, ai_worktree_get_warning(l->data));
		if (!run)
			continue;
		/* The file as it is there, which is what was checked out. */
		runs = ai_project_run_event(path, AI_PROJECT_EVENT_WORKTREE_CREATED, 0, cancellable, &bad);
		/* The project's own bad file was reported above. */
		if (bad != NULL && (all || file != NULL))
			add_problem(self, bad->message);
		self->runs = g_list_concat(self->runs, runs);
	}
	{
		g_autofree gchar *said = ai_project_runs_dup_notice(self->runs);

		add_problem(self, said);
	}
	return g_steal_pointer(&self);
}

/* ================================================================
 * Async
 * ================================================================ */

static gpointer
do_create(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	return ai_project_worktree_create(source, data, cancellable, error);
}

/**
 * ai_project_worktree_create_async:
 * @worktrees: where from, and where worktrees go
 * @options: (nullable): what to make, or %NULL for the defaults
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_project_worktree_create() on a worker.
 *
 * Since: 0.33.0
 */
void
ai_project_worktree_create_async(AiWorktrees *worktrees, AiWorktreeOptions *options, GCancellable *cancellable,
                                 GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_WORKTREES(worktrees));
	g_return_if_fail(options == NULL || AI_IS_WORKTREE_OPTIONS(options));
	/* A copy, so the caller may change its own meanwhile. */
	ai_vcs_run_async(worktrees, ai_project_worktree_create_async, do_create, ai_worktree_options_copy(options),
	                 g_object_unref, g_object_unref, cancellable, callback, user_data);
}

/**
 * ai_project_worktree_create_finish:
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): what was made
 *
 * Since: 0.33.0
 */
AiProjectWorktree *
ai_project_worktree_create_finish(GAsyncResult *result, GError **error)
{
	g_autoptr(GObject) source = NULL;

	g_return_val_if_fail(G_IS_ASYNC_RESULT(result), NULL);
	source = g_async_result_get_source_object(result);
	return ai_vcs_run_finish(source, ai_project_worktree_create_async, result, error);
}
