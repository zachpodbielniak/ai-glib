/*
 * ai-git-changes.c - What is staged and what is not, file by file
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The one part of src/vcs that writes the person's index, because that is
 * what staging is, and only for the files they named.  Discarding writes the
 * files too, after a checkpoint that has them.  Names reach git as
 * literal paths and come back NUL-separated.
 */

#include "config.h"

#include "vcs/ai-git-changes.h"
#include "vcs/ai-vcs-private.h"

#include <string.h>

#define MAX_PATCH (8u * 1024 * 1024)

struct _AiGitChange
{
	GObject      parent_instance;
	gchar       *path;
	gchar       *old_path;
	gboolean     staged;
	const gchar *state;
};
G_DEFINE_TYPE(AiGitChange, ai_git_change, G_TYPE_OBJECT)

static void
ai_git_change_finalize(GObject *object)
{
	AiGitChange *self = AI_GIT_CHANGE(object);

	g_free(self->path);
	g_free(self->old_path);
	G_OBJECT_CLASS(ai_git_change_parent_class)->finalize(object);
}

static void
ai_git_change_class_init(AiGitChangeClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_git_change_finalize;
}

static void
ai_git_change_init(AiGitChange *self)
{
	self->state = "modified";
}

/**
 * ai_git_change_get_path:
 * @self: a changed file
 *
 * Returns: (transfer none) (type filename): its path from the top of the
 *   worktree
 */
const gchar *
ai_git_change_get_path(AiGitChange *self)
{
	g_return_val_if_fail(AI_IS_GIT_CHANGE(self), NULL);
	return self->path;
}

/**
 * ai_git_change_get_old_path:
 * @self: a changed file
 *
 * Returns: (transfer none) (nullable) (type filename): what it was called
 *   before, when it was renamed
 */
const gchar *
ai_git_change_get_old_path(AiGitChange *self)
{
	g_return_val_if_fail(AI_IS_GIT_CHANGE(self), NULL);
	return self->old_path;
}

/**
 * ai_git_change_dup_display_path:
 * @self: a changed file
 *
 * Returns: (transfer full): the path as text, `old -> new` for a rename
 */
gchar *
ai_git_change_dup_display_path(AiGitChange *self)
{
	g_autofree gchar *now = NULL;
	g_autofree gchar *then = NULL;

	g_return_val_if_fail(AI_IS_GIT_CHANGE(self), NULL);
	now = ai_vcs_display_path(self->path);
	if (self->old_path == NULL)
		return g_steal_pointer(&now);
	then = ai_vcs_display_path(self->old_path);
	return g_strdup_printf("%s -> %s", then, now);
}

/**
 * ai_git_change_get_staged:
 * @self: a changed file
 *
 * A file that is staged and was changed again is there twice.
 *
 * Returns: whether this is what the next commit takes
 */
gboolean
ai_git_change_get_staged(AiGitChange *self)
{
	g_return_val_if_fail(AI_IS_GIT_CHANGE(self), FALSE);
	return self->staged;
}

/**
 * ai_git_change_get_state:
 * @self: a changed file
 *
 * Returns: (transfer none): `modified`, `new`, `deleted`, `renamed`,
 *   `copied`, `type changed`, `untracked` or `conflict`
 */
const gchar *
ai_git_change_get_state(AiGitChange *self)
{
	g_return_val_if_fail(AI_IS_GIT_CHANGE(self), NULL);
	return self->state;
}

struct _AiGitChanges
{
	GObject  parent_instance;
	gchar   *directory;
};

/**
 * AiGitChanges:
 *
 * The files of a worktree that differ from its last commit, which of them
 * are staged, and staging them.
 *
 * Since: 0.32.0
 */
G_DEFINE_TYPE(AiGitChanges, ai_git_changes, G_TYPE_OBJECT)

static void
ai_git_changes_finalize(GObject *object)
{
	g_free(AI_GIT_CHANGES(object)->directory);
	G_OBJECT_CLASS(ai_git_changes_parent_class)->finalize(object);
}

static void
ai_git_changes_class_init(AiGitChangesClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_git_changes_finalize;
}

static void
ai_git_changes_init(AiGitChanges *self)
{
	(void)self;
}

/**
 * ai_git_changes_new:
 * @directory: (type filename): a directory of a git worktree
 *
 * Returns: (transfer full): what changed there
 */
AiGitChanges *
ai_git_changes_new(const gchar *directory)
{
	AiGitChanges *self;

	g_return_val_if_fail(directory != NULL, NULL);
	self = g_object_new(AI_TYPE_GIT_CHANGES, NULL);
	self->directory = g_strdup(directory);
	return self;
}

/**
 * ai_git_changes_get_directory:
 * @self: what changed
 *
 * Returns: (transfer none) (type filename): the directory it was made with
 */
const gchar *
ai_git_changes_get_directory(AiGitChanges *self)
{
	g_return_val_if_fail(AI_IS_GIT_CHANGES(self), NULL);
	return self->directory;
}

static const gchar *
state_word(gchar letter)
{
	switch (letter)
	{
		case 'A': return "new";
		case 'D': return "deleted";
		case 'R': return "renamed";
		case 'C': return "copied";
		case 'T': return "type changed";
		case '?': return "untracked";
		default:  return "modified";
	}
}

static AiGitChange *
change_new(const gchar *path, const gchar *old_path, gboolean staged, const gchar *state)
{
	AiGitChange *change = g_object_new(AI_TYPE_GIT_CHANGE, NULL);

	change->path = g_strdup(path);
	change->old_path = g_strdup(old_path);
	change->staged = staged;
	change->state = state;
	return change;
}

/**
 * ai_git_changes_list:
 * @self: what changed
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Every file that is staged, changed, untracked or in conflict. What is
 * ignored is left out. Blocks.
 *
 * Returns: (transfer full) (element-type AiGitChange) (nullable): them, in
 *   git's order; %NULL without @error when there are none
 */
GList *
ai_git_changes_list(AiGitChanges *self, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = { "status", "--porcelain", "-z", "--untracked-files=all", NULL };
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_GIT_CHANGES(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	run.cwd = repo->root;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	lines = ai_vcs_split_nul(out.data);
	for (i = 0; i < lines->len; i++)
	{
		const gchar *line = g_ptr_array_index(lines, i);
		const gchar *old_path = NULL;
		const gchar *path;
		gchar x, y;

		if (strlen(line) < 4)
			continue;
		x = line[0];
		y = line[1];
		path = line + 3;
		/* a rename has its old path behind it */
		if ((x == 'R' || x == 'C' || y == 'R' || y == 'C') && i + 1 < lines->len)
			old_path = g_ptr_array_index(lines, ++i);
		if (x == 'U' || y == 'U' || (x == 'A' && y == 'A') || (x == 'D' && y == 'D'))
		{
			list = g_list_prepend(list, change_new(path, NULL, FALSE, "conflict"));
			continue;
		}
		if (x == '?')
		{
			list = g_list_prepend(list, change_new(path, NULL, FALSE, state_word('?')));
			continue;
		}
		if (x != ' ')
			list = g_list_prepend(list, change_new(path, x == 'R' || x == 'C' ? old_path : NULL, TRUE, state_word(x)));
		if (y != ' ')
			list = g_list_prepend(list, change_new(path, y == 'R' || y == 'C' ? old_path : NULL, FALSE, state_word(y)));
	}
	return g_list_reverse(list);
}

/**
 * ai_git_changes_stage:
 * @self: what changed
 * @paths: (array zero-terminated=1): files from the top of the worktree
 * @stage: whether to stage them or to take them out of the next commit
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Changes the index for these files and nothing else; the files themselves
 * stay as they are. Names are names and never patterns. Blocks.
 *
 * Returns: whether it was done
 */
gboolean
ai_git_changes_stage(AiGitChanges *self, const gchar * const *paths, gboolean stage, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	gsize i;

	g_return_val_if_fail(AI_IS_GIT_CHANGES(self), FALSE);
	g_return_val_if_fail(paths != NULL, FALSE);
	if (paths[0] == NULL)
		return TRUE;
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return FALSE;
	g_ptr_array_add(argv, g_strdup(stage ? "add" : "reset"));
	g_ptr_array_add(argv, g_strdup(stage ? "-A" : "-q"));
	g_ptr_array_add(argv, g_strdup("--"));
	for (i = 0; paths[i] != NULL; i++)
	{
		if (!ai_vcs_path_is_safe(paths[i]))
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "A path is inside the worktree");
			return FALSE;
		}
		g_ptr_array_add(argv, g_strdup(paths[i]));
	}
	g_ptr_array_add(argv, NULL);
	run.cwd = repo->root;
	/* ai_vcs_git() makes git take every path literally */
	return ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, error);
}

/* ---- discarding ------------------------------------------------------------- */

static gboolean
discard_is_allowed(AiGitChange *change, GError **error)
{
	if (!ai_vcs_path_is_safe(change->path))
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "A path is inside the worktree");
	else if (g_str_equal(change->state, "conflict"))
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s is in conflict: settle that first", change->path);
	else if (g_str_has_suffix(change->path, "/"))
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s is a repository of its own", change->path);
	else
		return TRUE;
	return FALSE;
}

/* What the checkpoint does not have cannot be brought back. */
static gboolean
discard_is_kept(AiCheckpoint *checkpoint, GList *changes, GError **error)
{
	guint i;

	for (i = 0; i < ai_checkpoint_get_n_skipped(checkpoint); i++)
	{
		const gchar *path = NULL;
		const gchar *reason = NULL;
		GList *l;

		ai_checkpoint_get_skipped(checkpoint, i, &path, &reason, NULL);
		for (l = changes; l != NULL; l = l->next)
			if (g_strcmp0(path, ((AiGitChange *)l->data)->path) == 0)
			{
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
				            "No copy of %s can be kept (%s), so nothing was discarded", path, reason);
				return FALSE;
			}
	}
	return TRUE;
}

static gboolean
discard_run(AiVcsRepo *repo, GPtrArray *argv, guint words, GCancellable *cancellable, GError **error)
{
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };

	if (argv->len == words)
		return TRUE;
	g_ptr_array_add(argv, NULL);
	run.cwd = repo->root;
	return ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, error);
}

/**
 * ai_git_changes_discard:
 * @self: what changed
 * @changes: (element-type AiGitChange): which of it
 * @session: whose checkpoint it is, as ai_checkpoint_store_new() takes it
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Throws changes away. A staged file goes back to the last commit, with what
 * was changed since it was staged; another one goes back to what is staged,
 * or to the last commit; an untracked one is deleted. Names are names and
 * never patterns.
 *
 * Everything is kept as a checkpoint first, and when a file cannot be, for
 * its size, nothing is discarded. A file in conflict is refused. Blocks.
 *
 * Returns: (transfer full) (nullable): the checkpoint that has them
 *
 * Since: 0.32.0
 */
AiCheckpoint *
ai_git_changes_discard(AiGitChanges *self, GList *changes, const gchar *session, GCancellable *cancellable, GError **error)
{
	static const gchar *const back[] = { "restore", "--source=HEAD", "--staged", "--worktree", "--" };
	static const gchar *const undo[] = { "restore", "--worktree", "--" };
	static const gchar *const clean[] = { "clean", "-f", "-q", "--" };
	g_autoptr(GPtrArray) committed = g_ptr_array_new();
	g_autoptr(GPtrArray) staged = g_ptr_array_new();
	g_autoptr(GPtrArray) gone = g_ptr_array_new();
	g_autoptr(GHashTable) whole = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(AiCheckpointStore) store = NULL;
	g_autoptr(AiCheckpoint) checkpoint = NULL;
	g_autofree gchar *label = NULL;
	GList *l;
	gsize i;

	g_return_val_if_fail(AI_IS_GIT_CHANGES(self), NULL);
	g_return_val_if_fail(changes != NULL, NULL);
	g_return_val_if_fail(session != NULL, NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(back); i++)
		g_ptr_array_add(committed, (gpointer)back[i]);
	for (i = 0; i < G_N_ELEMENTS(undo); i++)
		g_ptr_array_add(staged, (gpointer)undo[i]);
	for (i = 0; i < G_N_ELEMENTS(clean); i++)
		g_ptr_array_add(gone, (gpointer)clean[i]);
	for (l = changes; l != NULL; l = l->next)
	{
		AiGitChange *change = l->data;

		if (!discard_is_allowed(change, error))
			return NULL;
		if (!change->staged)
			continue;
		g_hash_table_add(whole, change->path);
		g_ptr_array_add(committed, change->path);
		if (change->old_path != NULL && g_str_equal(change->state, "renamed"))
			g_ptr_array_add(committed, change->old_path);
	}
	for (l = changes; l != NULL; l = l->next)
	{
		AiGitChange *change = l->data;

		if (!change->staged && !g_hash_table_contains(whole, change->path))
			g_ptr_array_add(g_str_equal(change->state, "untracked") ? gone : staged, change->path);
	}

	label = changes->next == NULL ? g_strdup_printf("Before discarding %s", ((AiGitChange *)changes->data)->path)
		: g_strdup_printf("Before discarding %u files", g_list_length(changes));
	store = ai_checkpoint_store_new(repo->root, session);
	checkpoint = ai_checkpoint_store_capture(store, AI_CHECKPOINT_MANUAL, -1, label, cancellable, error);
	if (checkpoint == NULL || !discard_is_kept(checkpoint, changes, error) ||
	    !discard_run(repo, committed, G_N_ELEMENTS(back), cancellable, error) ||
	    !discard_run(repo, staged, G_N_ELEMENTS(undo), cancellable, error) ||
	    !discard_run(repo, gone, G_N_ELEMENTS(clean), cancellable, error))
		return NULL;
	return g_steal_pointer(&checkpoint);
}

/**
 * ai_git_changes_diff:
 * @self: what changed
 * @change: one of its files
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * What the next commit takes of a staged file, or what it does not take
 * yet of another. Blocks.
 *
 * Returns: (transfer full) (nullable): the change, loaded
 */
AiDiff *
ai_git_changes_diff(AiGitChanges *self, AiGitChange *change, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	const gchar *data;
	gsize length = 0;

	g_return_val_if_fail(AI_IS_GIT_CHANGES(self), NULL);
	g_return_val_if_fail(AI_IS_GIT_CHANGE(change), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	run.cwd = repo->root;
	run.max_output = MAX_PATCH;
	run.flags = AI_VCS_RUN_ANY_EXIT;
	g_ptr_array_add(argv, g_strdup("diff"));
	g_ptr_array_add(argv, g_strdup("--no-ext-diff"));
	g_ptr_array_add(argv, g_strdup("--no-textconv"));
	g_ptr_array_add(argv, g_strdup("--no-color"));
	g_ptr_array_add(argv, g_strdup("--no-relative"));
	g_ptr_array_add(argv, g_strdup("--src-prefix=a/"));
	g_ptr_array_add(argv, g_strdup("--dst-prefix=b/"));
	if (g_str_equal(change->state, "untracked"))
	{
		g_ptr_array_add(argv, g_strdup("--no-index"));
		g_ptr_array_add(argv, g_strdup("--"));
		g_ptr_array_add(argv, g_strdup("/dev/null"));
		g_ptr_array_add(argv, g_strdup(change->path));
	}
	else
	{
		if (change->staged)
			g_ptr_array_add(argv, g_strdup("--cached"));
		g_ptr_array_add(argv, g_strdup("-M"));
		g_ptr_array_add(argv, g_strdup("--"));
		if (change->old_path != NULL)
			g_ptr_array_add(argv, g_strdup(change->old_path));
		g_ptr_array_add(argv, g_strdup(change->path));
	}
	g_ptr_array_add(argv, NULL);
	if (!ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, error))
		return NULL;
	/* --no-index answers 1 for "they differ" */
	if (out.status > 1)
	{
		g_autofree gchar *why = ai_vcs_redact(out.err);

		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "git diff: %s", g_strchomp(why));
		return NULL;
	}
	data = g_bytes_get_data(out.data, &length);
	return ai_diff_new_from_patch(data != NULL ? data : "", (gssize)length, error);
}

/**
 * ai_git_changes_dup_staged_patch:
 * @self: what changed
 * @max_bytes: where to stop, 0 for 64 KiB
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * What the next commit takes, as the text a commit message can be written
 * from. Blocks.
 *
 * Returns: (transfer full) (nullable): the patch, valid UTF-8, cut when it
 *   is longer
 */
gchar *
ai_git_changes_dup_staged_patch(AiGitChanges *self, gsize max_bytes, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = {
		"diff", "--cached", "--no-ext-diff", "--no-textconv", "--no-color", "--stat", "--patch", "-M", NULL
	};
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autofree gchar *text = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };

	g_return_val_if_fail(AI_IS_GIT_CHANGES(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	run.cwd = repo->root;
	run.max_output = max_bytes > 0 ? max_bytes : 64 * 1024;
	run.flags = AI_VCS_RUN_TRUNCATE;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	text = ai_vcs_bytes_text(out.data);
	return g_utf8_make_valid(text, -1);
}

/* ---- async ----------------------------------------------------------------- */

typedef struct
{
	gchar       **paths;
	gboolean      stage;
	AiGitChange  *change;
	GList        *changes;
	gchar        *session;
} ChangesJob;

static void
changesjob_free(gpointer data)
{
	ChangesJob *job = data;

	g_strfreev(job->paths);
	g_clear_object(&job->change);
	g_list_free_full(job->changes, g_object_unref);
	g_free(job->session);
	g_free(job);
}

static gpointer
do_list(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_git_changes_list(source, cancellable, &local);

	(void)data;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_git_changes_list_async:
 * @self: what changed
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_git_changes_list() on a worker.
 */
void
ai_git_changes_list_async(AiGitChanges *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_GIT_CHANGES(self));
	ai_vcs_run_async(self, ai_git_changes_list_async, do_list, NULL, NULL, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_git_changes_list_finish:
 * @self: what changed
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiGitChange) (nullable): them
 */
GList *
ai_git_changes_list_finish(AiGitChanges *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_git_changes_list_async, result, error));
}

static gpointer
do_stage(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ChangesJob *job = data;

	return GINT_TO_POINTER(ai_git_changes_stage(source, (const gchar *const *)job->paths, job->stage, cancellable, error));
}

/**
 * ai_git_changes_stage_async:
 * @self: what changed
 * @paths: (array zero-terminated=1): files from the top of the worktree
 * @stage: whether to stage them or to take them out of the next commit
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_git_changes_stage() on a worker.
 */
void
ai_git_changes_stage_async(
	AiGitChanges         *self,
	const gchar * const  *paths,
	gboolean              stage,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	ChangesJob *job;

	g_return_if_fail(AI_IS_GIT_CHANGES(self));
	g_return_if_fail(paths != NULL);
	job = g_new0(ChangesJob, 1);
	job->paths = g_strdupv((gchar **)paths);
	job->stage = stage;
	ai_vcs_run_async(self, ai_git_changes_stage_async, do_stage, job, changesjob_free, NULL, cancellable,
	                 callback, user_data);
}

/**
 * ai_git_changes_stage_finish:
 * @self: what changed
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it was done
 */
gboolean
ai_git_changes_stage_finish(AiGitChanges *self, GAsyncResult *result, GError **error)
{
	return GPOINTER_TO_INT(ai_vcs_run_finish(self, ai_git_changes_stage_async, result, error));
}

static gpointer
do_discard(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ChangesJob *job = data;

	return ai_git_changes_discard(source, job->changes, job->session, cancellable, error);
}

/**
 * ai_git_changes_discard_async:
 * @self: what changed
 * @changes: (element-type AiGitChange): which of it
 * @session: whose checkpoint it is
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_git_changes_discard() on a worker.
 *
 * Since: 0.32.0
 */
void
ai_git_changes_discard_async(
	AiGitChanges         *self,
	GList                *changes,
	const gchar          *session,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	ChangesJob *job;

	g_return_if_fail(AI_IS_GIT_CHANGES(self));
	g_return_if_fail(changes != NULL);
	g_return_if_fail(session != NULL);
	job = g_new0(ChangesJob, 1);
	job->changes = g_list_copy_deep(changes, (GCopyFunc)(gpointer)g_object_ref, NULL);
	job->session = g_strdup(session);
	ai_vcs_run_async(self, ai_git_changes_discard_async, do_discard, job, changesjob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_git_changes_discard_finish:
 * @self: what changed
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the checkpoint that has what is gone
 *
 * Since: 0.32.0
 */
AiCheckpoint *
ai_git_changes_discard_finish(AiGitChanges *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_git_changes_discard_async, result, error);
}

static gpointer
do_diff(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ChangesJob *job = data;

	return ai_git_changes_diff(source, job->change, cancellable, error);
}

/**
 * ai_git_changes_diff_async:
 * @self: what changed
 * @change: one of its files
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_git_changes_diff() on a worker.
 */
void
ai_git_changes_diff_async(
	AiGitChanges         *self,
	AiGitChange          *change,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	ChangesJob *job;

	g_return_if_fail(AI_IS_GIT_CHANGES(self));
	g_return_if_fail(AI_IS_GIT_CHANGE(change));
	job = g_new0(ChangesJob, 1);
	job->change = g_object_ref(change);
	ai_vcs_run_async(self, ai_git_changes_diff_async, do_diff, job, changesjob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_git_changes_diff_finish:
 * @self: what changed
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the change, loaded
 */
AiDiff *
ai_git_changes_diff_finish(AiGitChanges *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_git_changes_diff_async, result, error);
}
