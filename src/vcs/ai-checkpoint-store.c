/*
 * ai-checkpoint-store.c - Snapshots of a worktree, and going back to one
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A checkpoint is a commit nobody sees, at
 * refs/ai-glib/checkpoints/<session>/<n>. Its tree has three entries:
 *
 *   files  the exact bytes on disk, which is what a restore writes back
 *   git    what `git add` would have stored, which is what a diff compares
 *   meta   JSON: when, why, and everything that could NOT be stored
 *
 * refs/ai-glib/turns/<session>/<turn>/<before|after> points at the
 * checkpoint of that moment. A turn that changed nothing gets a second name
 * for an existing checkpoint rather than a second checkpoint.
 *
 * Rules that keep somebody's work:
 *
 *  - A restore first stores what is there (a safety checkpoint), and only
 *    then changes anything.
 *  - Before a file is replaced or removed its contents are hashed once more
 *    and must be what the safety checkpoint holds.
 *  - A file is deleted only when the target checkpoint proves it did not
 *    exist: it is in neither the tree, nor the list of files that were
 *    skipped, nor the list of what was ignored.
 *  - Anything on disk that could not be stored is never touched.
 *  - The index, HEAD, branches and hooks are never touched at all.
 */

#include "vcs/ai-checkpoint-store-private.h"
#include "vcs/ai-vcs-snapshot-private.h"

#include "core/ai-json-util.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <unistd.h>

#define REF_ROOT "refs/ai-glib/checkpoints/"
#define TURN_ROOT "refs/ai-glib/turns/"
#define MAX_META (16 * 1024 * 1024)
#define MAX_SKIPPED_NAMED (1000)
#define NUMBER_ATTEMPTS (20)
#define MAX_RESTORE_FILE (2ul * 1024 * 1024 * 1024 - 1)
#define WRITE_BATCH (64 * 1024 * 1024)

/* ================================================================
 * AiCheckpoint
 * ================================================================ */

struct _AiCheckpoint
{
	GObject            parent_instance;
	guint              number;
	gchar             *session;
	AiCheckpointPhase  phase;
	gint               turn;
	gint64             time;
	gchar             *label;
	gchar             *head;
	gchar             *branch;
	gchar             *worktree;
	gchar             *commit;
	gchar             *files_tree;
	gchar             *git_tree;
	gboolean           is_new;
	GPtrArray         *skipped;
	GPtrArray         *submodules;
	GHashTable        *ignored;       /* set of paths, directories end in "/" */
	gboolean           ignored_complete;
	guint              base_mode;
	GHashTable        *modes;
	gchar             *fingerprint;   /* of the skipped and ignored lists */
};
/**
 * AiCheckpoint:
 *
 * One snapshot, and what could not be stored in it.
 */
G_DEFINE_TYPE(AiCheckpoint, ai_checkpoint, G_TYPE_OBJECT)

static void
skipped_free(gpointer data)
{
	AiVcsSkipped *skipped = data;

	g_free(skipped->path);
	g_free(skipped->reason);
	g_free(skipped);
}

static void
submodule_free(gpointer data)
{
	AiVcsSubmodule *module = data;

	g_free(module->path);
	g_free(module->commit);
	g_free(module);
}

static void
ai_checkpoint_finalize(GObject *object)
{
	AiCheckpoint *self = AI_CHECKPOINT(object);

	g_free(self->session);
	g_free(self->label);
	g_free(self->head);
	g_free(self->branch);
	g_free(self->worktree);
	g_free(self->commit);
	g_free(self->files_tree);
	g_free(self->git_tree);
	g_free(self->fingerprint);
	g_ptr_array_unref(self->skipped);
	g_ptr_array_unref(self->submodules);
	g_hash_table_unref(self->ignored);
	g_hash_table_unref(self->modes);
	G_OBJECT_CLASS(ai_checkpoint_parent_class)->finalize(object);
}

static void
ai_checkpoint_class_init(AiCheckpointClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_checkpoint_finalize;
}

static void
ai_checkpoint_init(AiCheckpoint *self)
{
	self->turn = -1;
	self->base_mode = 0644;
	self->skipped = g_ptr_array_new_with_free_func(skipped_free);
	self->submodules = g_ptr_array_new_with_free_func(submodule_free);
	self->ignored = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->modes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/**
 * ai_checkpoint_get_number:
 * @self: a checkpoint
 *
 * Returns: its number in the session, from 1
 */
guint
ai_checkpoint_get_number(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), 0);
	return self->number;
}

/**
 * ai_checkpoint_get_session:
 * @self: a checkpoint
 *
 * Returns: (transfer none): the session it belongs to
 */
const gchar *
ai_checkpoint_get_session(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), NULL);
	return self->session;
}

/**
 * ai_checkpoint_get_phase:
 * @self: a checkpoint
 *
 * Returns: why it was taken, the first time
 */
AiCheckpointPhase
ai_checkpoint_get_phase(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), AI_CHECKPOINT_MANUAL);
	return self->phase;
}

/**
 * ai_checkpoint_get_turn:
 * @self: a checkpoint
 *
 * Returns: the turn it was first taken for, or -1
 */
gint
ai_checkpoint_get_turn(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), -1);
	return self->turn;
}

/**
 * ai_checkpoint_get_time:
 * @self: a checkpoint
 *
 * Returns: when it was taken, in microseconds since 1970
 */
gint64
ai_checkpoint_get_time(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), 0);
	return self->time;
}

/**
 * ai_checkpoint_get_label:
 * @self: a checkpoint
 *
 * Returns: (transfer none): the caller's label, possibly empty
 */
const gchar *
ai_checkpoint_get_label(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), NULL);
	return self->label;
}

/**
 * ai_checkpoint_get_head:
 * @self: a checkpoint
 *
 * Returns: (transfer none) (nullable): the commit that was checked out, or
 *   %NULL in a repository without commits
 */
const gchar *
ai_checkpoint_get_head(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), NULL);
	return self->head;
}

/**
 * ai_checkpoint_get_branch:
 * @self: a checkpoint
 *
 * Returns: (transfer none) (nullable): the branch that was checked out, or
 *   %NULL when HEAD was detached
 */
const gchar *
ai_checkpoint_get_branch(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), NULL);
	return self->branch;
}

/**
 * ai_checkpoint_get_worktree:
 * @self: a checkpoint
 *
 * Returns: (transfer none) (type filename): the worktree it was taken of
 */
const gchar *
ai_checkpoint_get_worktree(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), NULL);
	return self->worktree;
}

/**
 * ai_checkpoint_get_commit:
 * @self: a checkpoint
 *
 * Returns: (transfer none): the hidden commit that holds it
 */
const gchar *
ai_checkpoint_get_commit(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), NULL);
	return self->commit;
}

/**
 * ai_checkpoint_get_tree:
 * @self: a checkpoint
 *
 * The tree to compare with a commit or with another checkpoint.
 *
 * Returns: (transfer none): a tree id
 */
const gchar *
ai_checkpoint_get_tree(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), NULL);
	return self->git_tree;
}

/**
 * ai_checkpoint_get_is_new:
 * @self: a checkpoint from ai_checkpoint_store_capture()
 *
 * Returns: %FALSE when nothing had changed and an earlier checkpoint was
 *   returned instead of a new one
 */
gboolean
ai_checkpoint_get_is_new(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), FALSE);
	return self->is_new;
}

/**
 * ai_checkpoint_get_n_skipped:
 * @self: a checkpoint
 *
 * Returns: how many files could not be stored
 */
guint
ai_checkpoint_get_n_skipped(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), 0);
	return self->skipped->len;
}

/**
 * ai_checkpoint_get_skipped:
 * @self: a checkpoint
 * @index_: which one
 * @path: (out) (optional) (transfer none) (type filename): its path
 * @reason: (out) (optional) (transfer none): why it was not stored
 * @size: (out) (optional): its size in bytes, 0 when that means nothing
 *
 * A skipped file is in no later restore either: it is neither written,
 * replaced nor deleted.
 *
 * Returns: %FALSE when @index_ is out of range
 */
gboolean
ai_checkpoint_get_skipped(AiCheckpoint *self, guint index_, const gchar **path, const gchar **reason, gint64 *size)
{
	AiVcsSkipped *skipped;

	g_return_val_if_fail(AI_IS_CHECKPOINT(self), FALSE);
	if (index_ >= self->skipped->len)
		return FALSE;
	skipped = g_ptr_array_index(self->skipped, index_);
	if (path != NULL)
		*path = skipped->path;
	if (reason != NULL)
		*reason = skipped->reason;
	if (size != NULL)
		*size = skipped->size;
	return TRUE;
}

/**
 * ai_checkpoint_get_n_submodules:
 * @self: a checkpoint
 *
 * Returns: how many checked-out submodules there were
 */
guint
ai_checkpoint_get_n_submodules(AiCheckpoint *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT(self), 0);
	return self->submodules->len;
}

/**
 * ai_checkpoint_get_submodule:
 * @self: a checkpoint
 * @index_: which one
 * @path: (out) (optional) (transfer none) (type filename): its path
 * @commit: (out) (optional) (transfer none): the commit it was at
 * @dirty: (out) (optional): whether it had changes of its own, which this
 *   checkpoint does not hold
 *
 * A submodule is noted, never stored or restored. Use a store of its own,
 * or #AiRepositorySet, to have its files too.
 *
 * Returns: %FALSE when @index_ is out of range
 */
gboolean
ai_checkpoint_get_submodule(AiCheckpoint *self, guint index_, const gchar **path, const gchar **commit,
                            gboolean *dirty)
{
	AiVcsSubmodule *module;

	g_return_val_if_fail(AI_IS_CHECKPOINT(self), FALSE);
	if (index_ >= self->submodules->len)
		return FALSE;
	module = g_ptr_array_index(self->submodules, index_);
	if (path != NULL)
		*path = module->path;
	if (commit != NULL)
		*commit = module->commit;
	if (dirty != NULL)
		*dirty = module->dirty;
	return TRUE;
}

/*
 * Why @path, absent from the checkpoint's tree, may have existed anyway;
 * NULL when the checkpoint proves it did not.
 */
static const gchar *
checkpoint_may_have_had(AiCheckpoint *self, const gchar *path)
{
	g_autofree gchar *prefix = g_strdup(path);
	gchar *slash;
	guint i;

	for (i = 0; i < self->skipped->len; i++)
	{
		const AiVcsSkipped *skipped = g_ptr_array_index(self->skipped, i);

		if (g_str_equal(skipped->path, path) ||
		    (g_str_has_suffix(skipped->path, "/") && g_str_has_prefix(path, skipped->path)))
			return "it existed then but was not stored";
	}
	if (!self->ignored_complete)
		return "the checkpoint does not know everything that existed";
	if (g_hash_table_contains(self->ignored, path))
		return "it existed then and was ignored";
	while ((slash = strrchr(prefix, '/')) != NULL)
	{
		slash[1] = '\0';
		if (g_hash_table_contains(self->ignored, prefix))
			return "its directory existed then and was ignored";
		*slash = '\0';
	}
	for (i = 0; i < self->submodules->len; i++)
	{
		const AiVcsSubmodule *module = g_ptr_array_index(self->submodules, i);
		gsize length = strlen(module->path);

		if (strncmp(path, module->path, length) == 0 && path[length] == '/')
			return "it was inside a submodule then";
	}
	return NULL;
}

/* ================================================================
 * AiCheckpointPlan
 * ================================================================ */

typedef struct
{
	gchar              *path;
	AiCheckpointAction  action;
	gchar              *detail;
	gboolean            done;
	gchar              *old_oid;   /* what the safety checkpoint holds */
	gchar              *new_oid;   /* what the target holds */
	gchar              *new_mode;
} Change;

struct _AiCheckpointPlan
{
	GObject        parent_instance;
	AiCheckpoint  *target;
	AiCheckpoint  *safety;
	gchar         *state;      /* files tree the plan was made against */
	GPtrArray     *changes;
	GPtrArray     *others;
	guint          n_failed;
	gboolean       applied;
};
/**
 * AiCheckpointPlan:
 *
 * What a restore would do, or what it did.
 */
G_DEFINE_TYPE(AiCheckpointPlan, ai_checkpoint_plan, G_TYPE_OBJECT)

static void
change_free(gpointer data)
{
	Change *change = data;

	g_free(change->path);
	g_free(change->detail);
	g_free(change->old_oid);
	g_free(change->new_oid);
	g_free(change->new_mode);
	g_free(change);
}

static void
ai_checkpoint_plan_finalize(GObject *object)
{
	AiCheckpointPlan *self = AI_CHECKPOINT_PLAN(object);

	g_clear_object(&self->target);
	g_clear_object(&self->safety);
	g_free(self->state);
	g_ptr_array_unref(self->changes);
	g_ptr_array_unref(self->others);
	G_OBJECT_CLASS(ai_checkpoint_plan_parent_class)->finalize(object);
}

static void
ai_checkpoint_plan_class_init(AiCheckpointPlanClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_checkpoint_plan_finalize;
}

static void
ai_checkpoint_plan_init(AiCheckpointPlan *self)
{
	self->changes = g_ptr_array_new_with_free_func(change_free);
	self->others = g_ptr_array_new_with_free_func(g_free);
}

/**
 * ai_checkpoint_plan_get_target:
 * @self: a plan
 *
 * Returns: (transfer none): the checkpoint to go back to
 */
AiCheckpoint *
ai_checkpoint_plan_get_target(AiCheckpointPlan *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(self), NULL);
	return self->target;
}

/**
 * ai_checkpoint_plan_get_safety:
 * @self: a plan
 *
 * Returns: (transfer none) (nullable): after a restore, the checkpoint that
 *   holds what was there before it; restoring that one undoes the restore
 */
AiCheckpoint *
ai_checkpoint_plan_get_safety(AiCheckpointPlan *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(self), NULL);
	return self->safety;
}

/**
 * ai_checkpoint_plan_get_n_changes:
 * @self: a plan
 *
 * Returns: how many paths differ, including those that are kept
 */
guint
ai_checkpoint_plan_get_n_changes(AiCheckpointPlan *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(self), 0);
	return self->changes->len;
}

/**
 * ai_checkpoint_plan_get_change:
 * @self: a plan
 * @index_: which one
 * @path: (out) (optional) (transfer none) (type filename): its path
 * @action: (out) (optional): what happens to it
 * @detail: (out) (optional) (transfer none) (nullable): why it is kept, or
 *   why changing it failed
 * @done: (out) (optional): after a restore, whether it was changed
 *
 * Returns: %FALSE when @index_ is out of range
 */
gboolean
ai_checkpoint_plan_get_change(AiCheckpointPlan *self, guint index_, const gchar **path, AiCheckpointAction *action,
                              const gchar **detail, gboolean *done)
{
	Change *change;

	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(self), FALSE);
	if (index_ >= self->changes->len)
		return FALSE;
	change = g_ptr_array_index(self->changes, index_);
	if (path != NULL)
		*path = change->path;
	if (action != NULL)
		*action = change->action;
	if (detail != NULL)
		*detail = change->detail;
	if (done != NULL)
		*done = change->done;
	return TRUE;
}

/**
 * ai_checkpoint_plan_count:
 * @self: a plan
 * @action: an action
 *
 * Returns: how many paths have it
 */
guint
ai_checkpoint_plan_count(AiCheckpointPlan *self, AiCheckpointAction action)
{
	guint i, count = 0;

	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(self), 0);
	for (i = 0; i < self->changes->len; i++)
		if (((Change *)g_ptr_array_index(self->changes, i))->action == action)
			count++;
	return count;
}

/**
 * ai_checkpoint_plan_get_n_failed:
 * @self: a plan
 *
 * Returns: after a restore, how many changes could not be made; each says
 *   why in its detail, and the file is as it was
 */
guint
ai_checkpoint_plan_get_n_failed(AiCheckpointPlan *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(self), 0);
	return self->n_failed;
}

/**
 * ai_checkpoint_plan_dup_other_sessions:
 * @self: a plan
 *
 * Live sessions that work in the same worktree. With any, a restore needs
 * %AI_CHECKPOINT_RESTORE_SHARED: their changes go back too.
 *
 * Returns: (transfer full) (array zero-terminated=1): session ids
 */
gchar **
ai_checkpoint_plan_dup_other_sessions(AiCheckpointPlan *self)
{
	gchar **ids;
	guint i;

	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(self), NULL);
	ids = g_new0(gchar *, self->others->len + 1);
	for (i = 0; i < self->others->len; i++)
		ids[i] = g_strdup(g_ptr_array_index(self->others, i));
	return ids;
}

/**
 * ai_checkpoint_plan_dup_summary:
 * @self: a plan
 *
 * Returns: (transfer full): one sentence, the same in every frontend
 */
gchar *
ai_checkpoint_plan_dup_summary(AiCheckpointPlan *self)
{
	guint create, overwrite, del, keep;
	GString *text;

	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(self), NULL);
	create = ai_checkpoint_plan_count(self, AI_CHECKPOINT_ACTION_CREATE);
	overwrite = ai_checkpoint_plan_count(self, AI_CHECKPOINT_ACTION_OVERWRITE);
	del = ai_checkpoint_plan_count(self, AI_CHECKPOINT_ACTION_DELETE);
	keep = ai_checkpoint_plan_count(self, AI_CHECKPOINT_ACTION_KEEP);
	text = g_string_new(NULL);
	if (create + overwrite + del == 0)
		g_string_append(text, "No file changes");
	else
		g_string_append_printf(text, "%s %u, bring back %u, delete %u", self->applied ? "Restored" : "Restore",
		                       overwrite, create, del);
	if (keep > 0)
		g_string_append_printf(text, "; %u left alone", keep);
	if (self->n_failed > 0)
		g_string_append_printf(text, "; %u failed", self->n_failed);
	return g_string_free(text, FALSE);
}

/* ================================================================
 * AiCheckpointStore
 * ================================================================ */

struct _AiCheckpointStore
{
	GObject  parent_instance;
	gchar   *directory;
	gchar   *session;
	gchar   *registry;
	guint    max_count;
	guint    max_age_days;
	gint64   max_file_size;
	gint64   max_untracked_size;
	guint    max_untracked_files;
};
/**
 * AiCheckpointStore:
 *
 * Takes, lists, prunes and restores the checkpoints of one session in one
 * worktree.
 */
G_DEFINE_TYPE(AiCheckpointStore, ai_checkpoint_store, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_DIRECTORY,
	PROP_SESSION,
	PROP_REGISTRY,
	PROP_MAX_COUNT,
	PROP_MAX_AGE_DAYS,
	PROP_MAX_FILE_SIZE,
	PROP_MAX_UNTRACKED_SIZE,
	PROP_MAX_UNTRACKED_FILES,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

static void
store_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiCheckpointStore *self = AI_CHECKPOINT_STORE(object);

	switch (id)
	{
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_SESSION: g_value_set_string(value, self->session); break;
		case PROP_REGISTRY: g_value_set_string(value, self->registry); break;
		case PROP_MAX_COUNT: g_value_set_uint(value, self->max_count); break;
		case PROP_MAX_AGE_DAYS: g_value_set_uint(value, self->max_age_days); break;
		case PROP_MAX_FILE_SIZE: g_value_set_int64(value, self->max_file_size); break;
		case PROP_MAX_UNTRACKED_SIZE: g_value_set_int64(value, self->max_untracked_size); break;
		case PROP_MAX_UNTRACKED_FILES: g_value_set_uint(value, self->max_untracked_files); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
store_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiCheckpointStore *self = AI_CHECKPOINT_STORE(object);

	switch (id)
	{
		case PROP_DIRECTORY: self->directory = g_value_dup_string(value); break;
		case PROP_SESSION: self->session = g_value_dup_string(value); break;
		case PROP_REGISTRY: self->registry = g_value_dup_string(value); break;
		case PROP_MAX_COUNT: self->max_count = g_value_get_uint(value); break;
		case PROP_MAX_AGE_DAYS: self->max_age_days = g_value_get_uint(value); break;
		case PROP_MAX_FILE_SIZE: self->max_file_size = g_value_get_int64(value); break;
		case PROP_MAX_UNTRACKED_SIZE: self->max_untracked_size = g_value_get_int64(value); break;
		case PROP_MAX_UNTRACKED_FILES: self->max_untracked_files = g_value_get_uint(value); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
store_finalize(GObject *object)
{
	AiCheckpointStore *self = AI_CHECKPOINT_STORE(object);

	g_free(self->directory);
	g_free(self->session);
	g_free(self->registry);
	G_OBJECT_CLASS(ai_checkpoint_store_parent_class)->finalize(object);
}

static void
ai_checkpoint_store_class_init(AiCheckpointStoreClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	const GParamFlags once = G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS;
	const GParamFlags flags = G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS;

	object_class->get_property = store_get_property;
	object_class->set_property = store_set_property;
	object_class->finalize = store_finalize;

	/**
	 * AiCheckpointStore:directory:
	 *
	 * Any directory of the worktree.
	 */
	properties[PROP_DIRECTORY] = g_param_spec_string("directory", "Directory", "A directory of the worktree",
	                                                 NULL, once);
	/**
	 * AiCheckpointStore:session:
	 *
	 * The session the checkpoints belong to.
	 */
	properties[PROP_SESSION] = g_param_spec_string("session", "Session", "The owning session", NULL, once);
	/**
	 * AiCheckpointStore:registry:
	 *
	 * Where #AiWorkSession records are, to find other sessions in the same
	 * worktree; %NULL for the default.
	 */
	properties[PROP_REGISTRY] = g_param_spec_string("registry", "Registry", "Session registry directory",
	                                                NULL, once);
	/**
	 * AiCheckpointStore:max-count:
	 *
	 * How many checkpoints ai_checkpoint_store_prune() leaves; 0 for all.
	 */
	properties[PROP_MAX_COUNT] = g_param_spec_uint("max-count", "Maximum count", "Checkpoints kept",
	                                               0, G_MAXUINT, 200, flags);
	/**
	 * AiCheckpointStore:max-age-days:
	 *
	 * How old a checkpoint ai_checkpoint_store_prune() leaves; 0 for any.
	 */
	properties[PROP_MAX_AGE_DAYS] = g_param_spec_uint("max-age-days", "Maximum age", "Days a checkpoint is kept",
	                                                  0, 36500, 30, flags);
	/**
	 * AiCheckpointStore:max-file-size:
	 *
	 * An untracked file larger than this is named in the checkpoint but not
	 * stored; 0 for no limit.
	 */
	properties[PROP_MAX_FILE_SIZE] = g_param_spec_int64("max-file-size", "Maximum file size",
	                                                    "Largest untracked file stored", 0, G_MAXINT64,
	                                                    32 * 1024 * 1024, flags);
	/**
	 * AiCheckpointStore:max-untracked-size:
	 *
	 * The same for all untracked files together.
	 */
	properties[PROP_MAX_UNTRACKED_SIZE] = g_param_spec_int64("max-untracked-size", "Maximum untracked size",
	                                                         "Bytes of untracked files stored", 0, G_MAXINT64,
	                                                         512 * 1024 * 1024, flags);
	/**
	 * AiCheckpointStore:max-untracked-files:
	 *
	 * The same for their number.
	 */
	properties[PROP_MAX_UNTRACKED_FILES] = g_param_spec_uint("max-untracked-files", "Maximum untracked files",
	                                                         "Untracked files stored", 0, G_MAXUINT, 20000, flags);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_checkpoint_store_init(AiCheckpointStore *self)
{
	(void)self;
}

/**
 * ai_checkpoint_store_new:
 * @directory: (type filename): a directory of a git worktree
 * @session: the session the checkpoints belong to
 *
 * Creates a store. Nothing is read or written until it is used. Every
 * function without `_async` in its name blocks, and belongs on a worker.
 *
 * Returns: (transfer full): a store
 */
AiCheckpointStore *
ai_checkpoint_store_new(const gchar *directory, const gchar *session)
{
	g_return_val_if_fail(directory != NULL, NULL);
	g_return_val_if_fail(session != NULL && *session != '\0', NULL);

	return g_object_new(AI_TYPE_CHECKPOINT_STORE, "directory", directory, "session", session, NULL);
}

/**
 * ai_checkpoint_store_get_directory:
 * @self: a store
 *
 * Returns: (transfer none) (type filename): the directory it was made with
 */
const gchar *
ai_checkpoint_store_get_directory(AiCheckpointStore *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	return self->directory;
}

/**
 * ai_checkpoint_store_get_session:
 * @self: a store
 *
 * Returns: (transfer none): the session it was made with
 */
const gchar *
ai_checkpoint_store_get_session(AiCheckpointStore *self)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	return self->session;
}

/* ---- metadata ------------------------------------------------------ */

static const gchar *
phase_name(AiCheckpointPhase phase)
{
	switch (phase)
	{
		case AI_CHECKPOINT_BEFORE_TURN: return "before";
		case AI_CHECKPOINT_AFTER_TURN: return "after";
		case AI_CHECKPOINT_SAFETY: return "safety";
		case AI_CHECKPOINT_MANUAL:
		default: return "manual";
	}
}

static AiCheckpointPhase
phase_from_name(const gchar *name)
{
	gint i;

	for (i = AI_CHECKPOINT_MANUAL; i <= AI_CHECKPOINT_SAFETY; i++)
		if (g_strcmp0(phase_name((AiCheckpointPhase)i), name) == 0)
			return (AiCheckpointPhase)i;
	return AI_CHECKPOINT_MANUAL;
}

static void
add_escaped(JsonBuilder *builder, const gchar *name, const gchar *path)
{
	g_autofree gchar *escaped = ai_vcs_escape_path(path);

	if (name != NULL)
		json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, escaped);
}

static gint
compare_strings(gconstpointer a, gconstpointer b)
{
	return strcmp(*(const gchar *const *)a, *(const gchar *const *)b);
}

/* What is not in the trees but still decides what a restore may delete. */
static gchar *
fingerprint(AiVcsSnapshot *snapshot)
{
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	GHashTableIter iter;
	gpointer key, value;
	g_autoptr(GPtrArray) modes = g_ptr_array_new_with_free_func(g_free);
	guint i;

	for (i = 0; i < snapshot->skipped->len; i++)
	{
		const gchar *path = ((AiVcsSkipped *)g_ptr_array_index(snapshot->skipped, i))->path;

		g_checksum_update(sum, (const guchar *)path, (gssize)strlen(path) + 1);
	}
	g_checksum_update(sum, (const guchar *)(snapshot->ignored_complete ? "\1" : "\2"), 1);
	for (i = 0; i < snapshot->ignored->len; i++)
	{
		const gchar *path = g_ptr_array_index(snapshot->ignored, i);

		g_checksum_update(sum, (const guchar *)path, (gssize)strlen(path) + 1);
	}
	g_ptr_array_add(modes, g_strdup_printf("%o", snapshot->base_mode));
	g_hash_table_iter_init(&iter, snapshot->modes);
	while (g_hash_table_iter_next(&iter, &key, &value))
		g_ptr_array_add(modes, g_strdup_printf("%o %s", GPOINTER_TO_UINT(value), (const gchar *)key));
	g_ptr_array_sort(modes, compare_strings);
	for (i = 0; i < modes->len; i++)
	{
		const gchar *line = g_ptr_array_index(modes, i);

		g_checksum_update(sum, (const guchar *)line, (gssize)strlen(line) + 1);
	}
	return g_strdup(g_checksum_get_string(sum));
}

static GBytes *
meta_to_bytes(AiCheckpoint *self, AiVcsSnapshot *snapshot)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	GHashTableIter iter;
	gpointer key, value;
	gchar *text;
	gsize length;
	guint i;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "version");
	json_builder_add_int_value(builder, 1);
	json_builder_set_member_name(builder, "session");
	json_builder_add_string_value(builder, self->session);
	json_builder_set_member_name(builder, "phase");
	json_builder_add_string_value(builder, phase_name(self->phase));
	json_builder_set_member_name(builder, "turn");
	json_builder_add_int_value(builder, self->turn);
	json_builder_set_member_name(builder, "time");
	json_builder_add_int_value(builder, self->time);
	json_builder_set_member_name(builder, "label");
	json_builder_add_string_value(builder, self->label);
	if (self->head != NULL)
	{
		json_builder_set_member_name(builder, "head");
		json_builder_add_string_value(builder, self->head);
	}
	if (self->branch != NULL)
		add_escaped(builder, "branch", self->branch);
	add_escaped(builder, "worktree", self->worktree);
	json_builder_set_member_name(builder, "fingerprint");
	json_builder_add_string_value(builder, self->fingerprint);

	json_builder_set_member_name(builder, "skipped");
	json_builder_begin_array(builder);
	for (i = 0; i < snapshot->skipped->len; i++)
	{
		const AiVcsSkipped *skipped = g_ptr_array_index(snapshot->skipped, i);

		json_builder_begin_object(builder);
		add_escaped(builder, "path", skipped->path);
		json_builder_set_member_name(builder, "reason");
		json_builder_add_string_value(builder, skipped->reason);
		json_builder_set_member_name(builder, "size");
		json_builder_add_int_value(builder, skipped->size);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	json_builder_set_member_name(builder, "submodules");
	json_builder_begin_array(builder);
	for (i = 0; i < snapshot->submodules->len; i++)
	{
		const AiVcsSubmodule *module = g_ptr_array_index(snapshot->submodules, i);

		json_builder_begin_object(builder);
		add_escaped(builder, "path", module->path);
		json_builder_set_member_name(builder, "commit");
		json_builder_add_string_value(builder, module->commit);
		json_builder_set_member_name(builder, "dirty");
		json_builder_add_boolean_value(builder, module->dirty);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	json_builder_set_member_name(builder, "ignored-complete");
	json_builder_add_boolean_value(builder, snapshot->ignored_complete);
	json_builder_set_member_name(builder, "ignored");
	json_builder_begin_array(builder);
	for (i = 0; i < snapshot->ignored->len; i++)
		add_escaped(builder, NULL, g_ptr_array_index(snapshot->ignored, i));
	json_builder_end_array(builder);

	json_builder_set_member_name(builder, "base-mode");
	json_builder_add_int_value(builder, snapshot->base_mode);
	json_builder_set_member_name(builder, "modes");
	json_builder_begin_object(builder);
	g_hash_table_iter_init(&iter, snapshot->modes);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		g_autofree gchar *escaped = ai_vcs_escape_path(key);

		json_builder_set_member_name(builder, escaped);
		json_builder_add_int_value(builder, GPOINTER_TO_UINT(value));
	}
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	text = json_generator_to_data(generator, &length);
	return g_bytes_new_take(text, length);
}

/* A checkpoint whose metadata cannot be read cannot prove anything, so it
 * is not one. */
static gboolean
meta_from_bytes(AiCheckpoint *self, GBytes *bytes)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *object, *modes;
	JsonArray *array;
	gsize length;
	const gchar *data = g_bytes_get_data(bytes, &length);
	guint i;

	if (!json_parser_load_from_data(parser, data, (gssize)length, NULL) ||
	    (object = ai_json_root_object(parser)) == NULL || ai_json_get_int(object, "version", 0) != 1)
		return FALSE;
	self->session = g_strdup(ai_json_get_string(object, "session", ""));
	self->phase = phase_from_name(ai_json_get_string(object, "phase", NULL));
	self->turn = (gint)ai_json_get_int(object, "turn", -1);
	self->time = ai_json_get_int(object, "time", 0);
	self->label = g_strdup(ai_json_get_string(object, "label", ""));
	self->head = g_strdup(ai_json_get_string(object, "head", NULL));
	self->branch = ai_vcs_unescape_path(ai_json_get_string(object, "branch", NULL));
	self->worktree = ai_vcs_unescape_path(ai_json_get_string(object, "worktree", NULL));
	self->fingerprint = g_strdup(ai_json_get_string(object, "fingerprint", ""));
	if (self->worktree == NULL)
		return FALSE;

	array = ai_json_get_array(object, "skipped");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *item = ai_json_array_get_object(array, i);
		AiVcsSkipped *skipped = g_new0(AiVcsSkipped, 1);

		skipped->path = ai_vcs_unescape_path(ai_json_get_string(item, "path", NULL));
		skipped->reason = g_strdup(ai_json_get_string(item, "reason", ""));
		skipped->size = ai_json_get_int(item, "size", 0);
		g_ptr_array_add(self->skipped, skipped);
		if (skipped->path == NULL)
			return FALSE;
	}
	array = ai_json_get_array(object, "submodules");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *item = ai_json_array_get_object(array, i);
		AiVcsSubmodule *module = g_new0(AiVcsSubmodule, 1);

		module->path = ai_vcs_unescape_path(ai_json_get_string(item, "path", NULL));
		module->commit = g_strdup(ai_json_get_string(item, "commit", ""));
		module->dirty = ai_json_get_boolean(item, "dirty", FALSE);
		g_ptr_array_add(self->submodules, module);
		if (module->path == NULL)
			return FALSE;
	}
	self->ignored_complete = ai_json_get_boolean(object, "ignored-complete", FALSE);
	array = ai_json_get_array(object, "ignored");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		gchar *path = ai_vcs_unescape_path(ai_json_array_get_string(array, i, NULL));

		if (path == NULL)
			return FALSE;
		g_hash_table_add(self->ignored, path);
	}
	self->base_mode = (guint)ai_json_get_int(object, "base-mode", 0644) & 0666;
	modes = ai_json_get_object(object, "modes");
	if (modes != NULL)
	{
		g_autoptr(GList) members = json_object_get_members(modes);
		GList *l;

		for (l = members; l != NULL; l = l->next)
		{
			gchar *path = ai_vcs_unescape_path(l->data);

			if (path != NULL)
				g_hash_table_insert(self->modes, path,
				                    GUINT_TO_POINTER((guint)ai_json_get_int(modes, l->data, 0644) & 07777));
		}
	}
	return TRUE;
}

/* ---- refs ------------------------------------------------------------ */

static gchar *
session_prefix(AiCheckpointStore *self, const gchar *root)
{
	g_autofree gchar *component = ai_vcs_ref_component(self->session);

	return g_strconcat(root, component, "/", NULL);
}

/* "<object> <name>" of each ref below @prefix. */
static GPtrArray *
list_refs(AiVcsRepo *repo, const gchar *prefix, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = { "for-each-ref", "--format=%(objectname) %(refname)", prefix, NULL };
	g_autoptr(GPtrArray) refs = g_ptr_array_new_with_free_func(g_free);
	g_auto(AiVcsOutput) out = { 0 };
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *text = NULL;
	AiVcsRun run = { 0 };
	guint i;

	run.cwd = repo->root;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	text = ai_vcs_bytes_text(out.data);
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
		if (*lines[i] != '\0')
			g_ptr_array_add(refs, g_strdup(lines[i]));
	return g_steal_pointer(&refs);
}

/* Several ref changes as one transaction. */
static gboolean
update_refs(AiVcsRepo *repo, GString *commands, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = { "update-ref", "--stdin", NULL };
	g_autoptr(GBytes) input = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };

	if (commands->len == 0)
		return TRUE;
	input = g_bytes_new(commands->str, commands->len);
	run.cwd = repo->root;
	run.input = input;
	return ai_vcs_git(&run, args, cancellable, &out, error);
}

/* The highest number that is taken, also by a checkpoint that cannot be read. */
static gboolean
last_number(AiVcsRepo *repo, const gchar *prefix, guint *last, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) refs = list_refs(repo, prefix, cancellable, error);
	guint i;

	*last = 0;
	for (i = 0; refs != NULL && i < refs->len; i++)
	{
		const gchar *space = strchr(g_ptr_array_index(refs, i), ' ');
		guint64 number = space != NULL && g_str_has_prefix(space + 1, prefix)
			? g_ascii_strtoull(space + 1 + strlen(prefix), NULL, 10) : 0;

		if (number < G_MAXUINT)
			*last = MAX(*last, (guint)number);
	}
	return refs != NULL;
}

static gint
compare_numbers(gconstpointer a, gconstpointer b)
{
	guint left = (*(AiCheckpoint *const *)a)->number;
	guint right = (*(AiCheckpoint *const *)b)->number;

	return left < right ? -1 : left > right;
}

/*
 * The session's checkpoints, oldest first. One that cannot be read costs
 * itself and nothing else. Only @only is read when that is not 0.
 */
static GPtrArray *
load_checkpoints(AiCheckpointStore *self, AiVcsRepo *repo, guint only, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *prefix = session_prefix(self, REF_ROOT);
	g_autoptr(GPtrArray) refs = list_refs(repo, prefix, cancellable, error);
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) contents = NULL;
	g_autoptr(GPtrArray) result = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	if (refs == NULL)
		return NULL;
	for (i = 0; i < refs->len; i++)
	{
		const gchar *line = g_ptr_array_index(refs, i);
		const gchar *space = strchr(line, ' ');
		gchar *end = NULL;
		guint64 number;
		AiCheckpoint *item;

		if (space == NULL || !g_str_has_prefix(space + 1, prefix))
			continue;
		number = g_ascii_strtoull(space + 1 + strlen(prefix), &end, 10);
		if (number == 0 || number > G_MAXUINT || *end != '\0' || (only != 0 && number != only))
			continue;
		item = g_object_new(AI_TYPE_CHECKPOINT, NULL);
		item->number = (guint)number;
		item->commit = g_strndup(line, (gsize)(space - line));
		g_ptr_array_add(items, item);
		g_ptr_array_add(names, g_strdup_printf("%s^{tree}", item->commit));
		g_ptr_array_add(names, g_strdup_printf("%s:meta", item->commit));
	}
	contents = ai_vcs_repo_read_objects(repo, names, MAX_META, cancellable, error);
	if (contents == NULL)
		return NULL;
	for (i = 0; i < items->len; i++)
	{
		AiCheckpoint *item = g_ptr_array_index(items, i);
		GBytes *tree = g_ptr_array_index(contents, 2 * i);
		GBytes *meta = g_ptr_array_index(contents, 2 * i + 1);
		const guint8 *p, *end;
		gsize length, width = repo->sha256 ? 32 : 20;

		if (tree == NULL || meta == NULL || !meta_from_bytes(item, meta))
		{
			g_debug("checkpoint %u of %s is not readable", item->number, self->session);
			continue;
		}
		/* A tree object: "<mode> <name>\0<raw id>", repeated. */
		p = g_bytes_get_data(tree, &length);
		end = p + length;
		while (p < end)
		{
			const guint8 *nul = memchr(p, '\0', (gsize)(end - p));
			const gchar *name = nul != NULL ? strchr((const gchar *)p, ' ') : NULL;
			g_autoptr(GString) hex = g_string_new(NULL);
			gsize k;

			if (name == NULL || (gsize)(end - nul) < width + 1)
				break;
			for (k = 0; k < width; k++)
				g_string_append_printf(hex, "%02x", nul[1 + k]);
			if (g_str_equal(name + 1, "files"))
				item->files_tree = g_strdup(hex->str);
			else if (g_str_equal(name + 1, "git"))
				item->git_tree = g_strdup(hex->str);
			p = nul + 1 + width;
		}
		if (item->files_tree != NULL && item->git_tree != NULL)
			g_ptr_array_add(result, g_object_ref(item));
	}
	g_ptr_array_sort(result, compare_numbers);
	return g_steal_pointer(&result);
}

/* ---- capture ---------------------------------------------------------- */

static gchar *
store_bytes(AiVcsRepo *repo, const gchar *const *args, GBytes *input, const gchar *const *env,
            GCancellable *cancellable, GError **error)
{
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	gchar *line;

	run.cwd = repo->root;
	run.input = input;
	run.env = env;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	line = ai_vcs_bytes_text(out.data);
	return g_strstrip(line);
}

static void
fill_from_snapshot(AiCheckpoint *item, AiVcsSnapshot *snapshot)
{
	guint i;
	GHashTableIter iter;
	gpointer key, value;

	item->files_tree = g_strdup(snapshot->files_tree);
	item->git_tree = g_strdup(snapshot->git_tree);
	item->ignored_complete = snapshot->ignored_complete;
	item->base_mode = snapshot->base_mode;
	for (i = 0; i < snapshot->ignored->len; i++)
		g_hash_table_add(item->ignored, g_strdup(g_ptr_array_index(snapshot->ignored, i)));
	for (i = 0; i < snapshot->skipped->len; i++)
	{
		const AiVcsSkipped *from = g_ptr_array_index(snapshot->skipped, i);
		AiVcsSkipped *to = g_new0(AiVcsSkipped, 1);

		to->path = g_strdup(from->path);
		to->reason = g_strdup(from->reason);
		to->size = from->size;
		g_ptr_array_add(item->skipped, to);
	}
	for (i = 0; i < snapshot->submodules->len; i++)
	{
		const AiVcsSubmodule *from = g_ptr_array_index(snapshot->submodules, i);
		AiVcsSubmodule *to = g_new0(AiVcsSubmodule, 1);

		to->path = g_strdup(from->path);
		to->commit = g_strdup(from->commit);
		to->dirty = from->dirty;
		g_ptr_array_add(item->submodules, to);
	}
	g_hash_table_iter_init(&iter, snapshot->modes);
	while (g_hash_table_iter_next(&iter, &key, &value))
		g_hash_table_insert(item->modes, g_strdup(key), value);
}

static void
append_turn_ref(AiCheckpointStore *self, GString *commands, AiCheckpointPhase phase, gint turn, const gchar *commit)
{
	g_autofree gchar *prefix = session_prefix(self, TURN_ROOT);

	if (turn >= 0 && (phase == AI_CHECKPOINT_BEFORE_TURN || phase == AI_CHECKPOINT_AFTER_TURN))
		g_string_append_printf(commands, "update %s%d/%s %s\n", prefix, turn, phase_name(phase), commit);
}

/*
 * More could not be stored than can be listed. The first of them stay
 * named, and the checkpoint says that it proves nothing about the rest, so
 * that a restore deletes no file.
 */
static void
shorten_skipped(AiVcsSnapshot *snapshot)
{
	if (snapshot->skipped->len > MAX_SKIPPED_NAMED)
		g_ptr_array_set_size(snapshot->skipped, MAX_SKIPPED_NAMED);
	g_ptr_array_set_size(snapshot->ignored, 0);
	snapshot->ignored_complete = FALSE;
}

/* Takes a checkpoint. The caller holds the lock. */
static AiCheckpoint *
capture_locked(
	AiCheckpointStore   *self,
	AiVcsRepo           *repo,
	AiCheckpointPhase    phase,
	gint                 turn,
	const gchar         *label,
	GCancellable        *cancellable,
	GError             **error
){
	static const gchar *const identity[] = {
		"GIT_AUTHOR_NAME=ai-glib", "GIT_AUTHOR_EMAIL=ai-glib@localhost",
		"GIT_COMMITTER_NAME=ai-glib", "GIT_COMMITTER_EMAIL=ai-glib@localhost", NULL
	};
	const gchar *hash[] = { "hash-object", "-w", "--no-filters", "--stdin", NULL };
	const gchar *mktree[] = { "mktree", NULL };
	const gchar *commit_tree[] = { "commit-tree", "-F", "-", NULL, NULL };
	AiVcsSnapshotLimits limits;
	g_autoptr(AiVcsSnapshot) snapshot = NULL;
	g_autoptr(GPtrArray) existing = NULL;
	g_autoptr(AiCheckpoint) item = NULL;
	g_autoptr(GString) commands = g_string_new(NULL);
	g_autoptr(GBytes) meta = NULL;
	g_autoptr(GBytes) tree_input = NULL;
	g_autoptr(GBytes) message = NULL;
	g_autofree gchar *meta_oid = NULL;
	g_autofree gchar *tree = NULL;
	g_autofree gchar *print = NULL;
	g_autofree gchar *prefix = session_prefix(self, REF_ROOT);
	AiCheckpoint *last;
	guint attempt;

	limits.max_file = self->max_file_size;
	limits.max_total = self->max_untracked_size;
	limits.max_untracked = self->max_untracked_files;
	snapshot = ai_vcs_snapshot_take(repo, &limits, cancellable, error);
	if (snapshot == NULL)
		return NULL;
	existing = load_checkpoints(self, repo, 0, cancellable, error);
	if (existing == NULL)
		return NULL;
	print = fingerprint(snapshot);

	/* Nothing changed: another name for the last one is enough. */
	last = existing->len > 0 ? g_ptr_array_index(existing, existing->len - 1) : NULL;
	if (last != NULL && g_str_equal(last->files_tree, snapshot->files_tree) &&
	    g_str_equal(last->git_tree, snapshot->git_tree) && g_strcmp0(last->fingerprint, print) == 0 &&
	    g_strcmp0(last->worktree, repo->root) == 0)
	{
		append_turn_ref(self, commands, phase, turn, last->commit);
		if (!update_refs(repo, commands, cancellable, error))
			return NULL;
		return g_object_ref(last);
	}

	item = g_object_new(AI_TYPE_CHECKPOINT, NULL);
	item->session = g_strdup(self->session);
	item->phase = phase;
	item->turn = turn >= 0 ? turn : -1;
	item->time = g_get_real_time();
	item->label = g_utf8_make_valid(label != NULL ? label : "", -1);
	item->head = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet", "HEAD", NULL);
	item->branch = ai_vcs_git_line(repo->root, cancellable, NULL, "symbolic-ref", "--quiet", "--short", "HEAD", NULL);
	item->worktree = g_strdup(repo->root);
	item->fingerprint = g_steal_pointer(&print);
	item->is_new = TRUE;
	meta = meta_to_bytes(item, snapshot);
	if (g_bytes_get_size(meta) > MAX_META)
	{
		shorten_skipped(snapshot);
		g_bytes_unref(meta);
		meta = meta_to_bytes(item, snapshot);
	}
	if (g_bytes_get_size(meta) > MAX_META)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "Too much to note about these files");
		return NULL;
	}
	fill_from_snapshot(item, snapshot);
	meta_oid = store_bytes(repo, hash, meta, NULL, cancellable, error);
	if (meta_oid == NULL)
		return NULL;
	{
		g_autofree gchar *text = g_strdup_printf("040000 tree %s\tfiles\n040000 tree %s\tgit\n100644 blob %s\tmeta\n",
		                                         item->files_tree, item->git_tree, meta_oid);

		tree_input = g_bytes_new(text, strlen(text));
	}
	tree = store_bytes(repo, mktree, tree_input, NULL, cancellable, error);
	if (tree == NULL)
		return NULL;
	message = g_bytes_new_static("ai-glib checkpoint\n", strlen("ai-glib checkpoint\n"));
	commit_tree[3] = tree;
	item->commit = store_bytes(repo, commit_tree, message, identity, cancellable, error);
	if (item->commit == NULL)
		return NULL;
	/* "create" fails when the number is taken rather than replacing it. The
	 * lock is of this worktree, and an agent's has the same session, so
	 * somebody else may take the number in between. */
	for (attempt = 0; ; attempt++)
	{
		g_autoptr(GError) local = NULL;
		guint taken, now;

		if (!last_number(repo, prefix, &taken, cancellable, error))
			return NULL;
		item->number = taken + 1;
		g_string_truncate(commands, 0);
		g_string_append_printf(commands, "create %s%u %s\n", prefix, item->number, item->commit);
		append_turn_ref(self, commands, phase, turn, item->commit);
		if (update_refs(repo, commands, cancellable, &local))
			return g_steal_pointer(&item);
		if (attempt == NUMBER_ATTEMPTS || g_cancellable_is_cancelled(cancellable) ||
		    !last_number(repo, prefix, &now, cancellable, NULL) || now == taken)
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return NULL;
		}
	}
}

/**
 * ai_checkpoint_store_capture:
 * @self: a store
 * @phase: why
 * @turn: the turn it belongs to, or -1
 * @label: (nullable): a label to show
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Stores every tracked and untracked file that is not ignored. The index,
 * HEAD, branches, hooks and the files themselves are untouched. When
 * nothing changed since the last checkpoint that one is returned, and the
 * turn is recorded against it. Files that could not be stored are named by
 * ai_checkpoint_get_skipped().
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): the checkpoint
 */
AiCheckpoint *
ai_checkpoint_store_capture(
	AiCheckpointStore   *self,
	AiCheckpointPhase    phase,
	gint                 turn,
	const gchar         *label,
	GCancellable        *cancellable,
	GError             **error
){
	g_autoptr(AiVcsRepo) repo = NULL;
	AiCheckpoint *item;
	gint lock;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL || (lock = ai_vcs_repo_lock(repo, cancellable, error)) < 0)
		return NULL;
	item = capture_locked(self, repo, phase, turn, label, cancellable, error);
	ai_vcs_unlock(lock);
	return item;
}

/* ---- reading ------------------------------------------------------------ */

/**
 * ai_checkpoint_store_list:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: (transfer full) (element-type AiCheckpoint) (nullable): the
 *   session's checkpoints, oldest first; %NULL without @error when there
 *   are none
 */
GList *
ai_checkpoint_store_list(AiCheckpointStore *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) items = NULL;
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	items = repo != NULL ? load_checkpoints(self, repo, 0, cancellable, error) : NULL;
	for (i = items != NULL ? items->len : 0; i > 0; i--)
		list = g_list_prepend(list, g_object_ref(g_ptr_array_index(items, i - 1)));
	return list;
}

/**
 * ai_checkpoint_store_get:
 * @self: a store
 * @number: a checkpoint number
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): that checkpoint
 */
AiCheckpoint *
ai_checkpoint_store_get(AiCheckpointStore *self, guint number, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) items = NULL;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	items = repo != NULL ? load_checkpoints(self, repo, MAX(number, 1), cancellable, error) : NULL;
	if (items == NULL)
		return NULL;
	if (number == 0 || items->len == 0)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no checkpoint %u", number);
		return NULL;
	}
	return g_object_ref(g_ptr_array_index(items, 0));
}

/**
 * ai_checkpoint_store_get_for_turn:
 * @self: a store
 * @turn: a turn number
 * @phase: %AI_CHECKPOINT_BEFORE_TURN or %AI_CHECKPOINT_AFTER_TURN
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): what the worktree held at that moment
 */
AiCheckpoint *
ai_checkpoint_store_get_for_turn(
	AiCheckpointStore   *self,
	gint                 turn,
	AiCheckpointPhase    phase,
	GCancellable        *cancellable,
	GError             **error
){
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) items = NULL;
	g_autofree gchar *prefix = NULL;
	g_autofree gchar *ref = NULL;
	g_autofree gchar *commit = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	prefix = session_prefix(self, TURN_ROOT);
	ref = g_strdup_printf("%s%d/%s", prefix, turn, phase_name(phase));
	commit = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet", ref, NULL);
	items = commit != NULL ? load_checkpoints(self, repo, 0, cancellable, error) : NULL;
	if (commit != NULL && items == NULL)
		return NULL;
	for (i = 0; items != NULL && i < items->len; i++)
		if (g_str_equal(((AiCheckpoint *)g_ptr_array_index(items, i))->commit, commit))
			return g_object_ref(g_ptr_array_index(items, i));
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no checkpoint %s turn %d", phase_name(phase), turn);
	return NULL;
}

/* The turn a line of list_refs() names, or -1. */
static gint
turn_of_ref(const gchar *line, const gchar *prefix)
{
	const gchar *space = strchr(line, ' ');
	gchar *end = NULL;
	guint64 turn;

	if (space == NULL || !g_str_has_prefix(space + 1, prefix) || !g_ascii_isdigit(space[1 + strlen(prefix)]))
		return -1;
	turn = g_ascii_strtoull(space + 1 + strlen(prefix), &end, 10);
	return *end == '/' && turn <= G_MAXINT ? (gint)turn : -1;
}

/**
 * ai_checkpoint_store_get_last_turn:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: the highest turn with a checkpoint, or -1 when there is none or
 *   @error is set
 */
gint
ai_checkpoint_store_get_last_turn(AiCheckpointStore *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) refs = NULL;
	g_autofree gchar *prefix = NULL;
	gint last = -1;
	guint i;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), -1);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return -1;
	prefix = session_prefix(self, TURN_ROOT);
	refs = list_refs(repo, prefix, cancellable, error);
	for (i = 0; refs != NULL && i < refs->len; i++)
		last = MAX(last, turn_of_ref(g_ptr_array_index(refs, i), prefix));
	return last;
}

/**
 * ai_checkpoint_store_forget_turns_after:
 * @self: a store
 * @turn: the last turn that still counts
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * For a conversation that was rewound: later turns no longer exist, and
 * their numbers will be used again. The checkpoints themselves stay.
 *
 * Blocks.
 *
 * Returns: whether it worked
 */
gboolean
ai_checkpoint_store_forget_turns_after(AiCheckpointStore *self, gint turn, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) refs = NULL;
	g_autoptr(GString) commands = g_string_new(NULL);
	g_autofree gchar *prefix = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), FALSE);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return FALSE;
	prefix = session_prefix(self, TURN_ROOT);
	refs = list_refs(repo, prefix, cancellable, error);
	if (refs == NULL)
		return FALSE;
	for (i = 0; i < refs->len; i++)
	{
		const gchar *line = g_ptr_array_index(refs, i);

		if (turn_of_ref(line, prefix) > turn)
			g_string_append_printf(commands, "delete %s\n", strchr(line, ' ') + 1);
	}
	return update_refs(repo, commands, cancellable, error);
}

/* ---- planning ------------------------------------------------------------ */

typedef struct
{
	gchar *mode;
	gchar *oid;
} TreeEntry;

static void
tree_entry_free(gpointer data)
{
	TreeEntry *entry = data;

	g_free(entry->mode);
	g_free(entry->oid);
	g_free(entry);
}

static GHashTable *
read_tree(AiVcsRepo *repo, const gchar *tree, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = { "ls-tree", "-r", "-z", "--full-tree", tree, NULL };
	g_autoptr(GHashTable) entries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, tree_entry_free);
	g_autoptr(GPtrArray) lines = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	guint i;

	run.cwd = repo->root;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	lines = ai_vcs_split_nul(out.data);
	for (i = 0; i < lines->len; i++)
	{
		/* "100644 blob <oid>\tpath" */
		const gchar *line = g_ptr_array_index(lines, i);
		const gchar *tab = strchr(line, '\t');
		g_auto(GStrv) parts = NULL;
		g_autofree gchar *head = NULL;
		TreeEntry *entry;

		if (tab == NULL)
			continue;
		head = g_strndup(line, (gsize)(tab - line));
		parts = g_strsplit(head, " ", 3);
		if (g_strv_length(parts) != 3)
			continue;
		entry = g_new0(TreeEntry, 1);
		entry->mode = g_strdup(parts[0]);
		entry->oid = g_strdup(parts[2]);
		g_hash_table_insert(entries, g_strdup(tab + 1), entry);
	}
	return g_steal_pointer(&entries);
}

static Change *
add_change(AiCheckpointPlan *plan, const gchar *path, AiCheckpointAction action, const gchar *detail)
{
	Change *change = g_new0(Change, 1);

	change->path = g_strdup(path);
	change->action = action;
	change->detail = g_strdup(detail);
	g_ptr_array_add(plan->changes, change);
	return change;
}

static gint
compare_changes(gconstpointer a, gconstpointer b)
{
	return strcmp((*(Change *const *)a)->path, (*(Change *const *)b)->path);
}

static guint
mode_of(AiCheckpoint *item, const gchar *path, const gchar *git_mode)
{
	gpointer known = g_hash_table_lookup(item->modes, path);

	return known != NULL ? GPOINTER_TO_UINT(known) :
		g_str_equal(git_mode, "100755") ? item->base_mode | 0111 : item->base_mode;
}

/* What is on disk at @path although @current does not hold it. */
static gboolean
something_in_the_way(AiVcsRepo *repo, const gchar *path)
{
	g_autofree gchar *leaf = NULL;
	struct stat st;
	gint root_fd = open(repo->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	/* Not through a symlink: what is behind one is not in this tree. */
	gint fd = root_fd >= 0 ? ai_vcs_open_parent(root_fd, path, FALSE, &leaf, NULL) : -1;
	gboolean there = fd >= 0 && fstatat(fd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISDIR(st.st_mode);

	if (fd >= 0)
		close(fd);
	if (root_fd >= 0)
		close(root_fd);
	return there;
}

/* Compares @target with @current, which was taken a moment ago. */
static AiCheckpointPlan *
make_plan(
	AiCheckpointStore   *self,
	AiVcsRepo           *repo,
	AiCheckpoint        *target,
	AiCheckpoint        *current,
	GCancellable        *cancellable,
	GError             **error
){
	g_autoptr(AiCheckpointPlan) plan = g_object_new(AI_TYPE_CHECKPOINT_PLAN, NULL);
	g_autoptr(GHashTable) wanted = NULL;
	g_autoptr(GHashTable) present = NULL;
	GHashTableIter iter;
	gpointer key, value;
	guint i;

	plan->target = g_object_ref(target);
	plan->state = g_strdup(current->files_tree);
	g_ptr_array_unref(plan->others);
	plan->others = ai_vcs_live_sessions(self->registry, repo->root, self->session);
	wanted = read_tree(repo, target->files_tree, cancellable, error);
	present = wanted != NULL ? read_tree(repo, current->files_tree, cancellable, error) : NULL;
	if (present == NULL)
		return NULL;

	g_hash_table_iter_init(&iter, wanted);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		const TreeEntry *to = value;
		const TreeEntry *from = g_hash_table_lookup(present, key);
		Change *change;

		if (from == NULL)
		{
			if (something_in_the_way(repo, key))
			{
				add_change(plan, key, AI_CHECKPOINT_ACTION_KEEP,
				           "what is there now is ignored or could not be stored first");
				continue;
			}
			change = add_change(plan, key, AI_CHECKPOINT_ACTION_CREATE, NULL);
		}
		else if (!g_str_equal(from->oid, to->oid) || !g_str_equal(from->mode, to->mode) ||
		         (!g_str_equal(to->mode, "120000") &&
		          mode_of(target, key, to->mode) != mode_of(current, key, from->mode)))
		{
			change = add_change(plan, key, AI_CHECKPOINT_ACTION_OVERWRITE, NULL);
			change->old_oid = g_strdup(from->oid);
		}
		else
			continue;
		change->new_oid = g_strdup(to->oid);
		change->new_mode = g_strdup(to->mode);
	}
	g_hash_table_iter_init(&iter, present);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		const gchar *doubt;

		if (g_hash_table_contains(wanted, key))
			continue;
		doubt = checkpoint_may_have_had(target, key);
		if (doubt != NULL)
			add_change(plan, key, AI_CHECKPOINT_ACTION_KEEP, doubt);
		else
			add_change(plan, key, AI_CHECKPOINT_ACTION_DELETE, NULL)->old_oid =
				g_strdup(((const TreeEntry *)value)->oid);
	}
	/* Submodules are reported, never moved. */
	for (i = 0; i < target->submodules->len; i++)
	{
		const AiVcsSubmodule *then = g_ptr_array_index(target->submodules, i);
		guint k;

		for (k = 0; k < current->submodules->len; k++)
		{
			const AiVcsSubmodule *now = g_ptr_array_index(current->submodules, k);

			if (g_str_equal(now->path, then->path) &&
			    (!g_str_equal(now->commit, then->commit) || now->dirty || then->dirty))
				add_change(plan, then->path, AI_CHECKPOINT_ACTION_KEEP, "a submodule is not restored");
		}
	}
	g_ptr_array_sort(plan->changes, compare_changes);
	return g_steal_pointer(&plan);
}

static gboolean
check_target(AiCheckpointStore *self, AiVcsRepo *repo, AiCheckpoint *target, GError **error)
{
	if (g_strcmp0(target->session, self->session) == 0 && g_strcmp0(target->worktree, repo->root) == 0)
		return TRUE;
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
	            "Checkpoint %u was taken of another worktree or session (%s)", target->number, target->worktree);
	return FALSE;
}

/**
 * ai_checkpoint_store_plan_restore:
 * @self: a store
 * @target: the checkpoint to go back to
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Works out exactly what ai_checkpoint_store_restore() would do, and does
 * none of it: show this before asking. The plan only holds while the
 * worktree stays as it is.
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): the plan
 */
AiCheckpointPlan *
ai_checkpoint_store_plan_restore(
	AiCheckpointStore  *self,
	AiCheckpoint       *target,
	GCancellable       *cancellable,
	GError            **error
){
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(AiVcsSnapshot) snapshot = NULL;
	g_autoptr(AiCheckpoint) current = NULL;
	AiVcsSnapshotLimits limits;
	gint lock;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	g_return_val_if_fail(AI_IS_CHECKPOINT(target), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL || !check_target(self, repo, target, error) ||
	    (lock = ai_vcs_repo_lock(repo, cancellable, error)) < 0)
		return NULL;
	limits.max_file = self->max_file_size;
	limits.max_total = self->max_untracked_size;
	limits.max_untracked = self->max_untracked_files;
	snapshot = ai_vcs_snapshot_take(repo, &limits, cancellable, error);
	ai_vcs_unlock(lock);
	if (snapshot == NULL)
		return NULL;
	current = g_object_new(AI_TYPE_CHECKPOINT, NULL);
	fill_from_snapshot(current, snapshot);
	return make_plan(self, repo, target, current, cancellable, error);
}

/* ---- restoring ------------------------------------------------------------ */

static gchar *
journal_path(AiVcsRepo *repo)
{
	return g_build_filename(repo->private_dir, "restore-in-progress", NULL);
}

/*
 * Written before the first change and removed after the last. One that is
 * still there means a restore stopped half way, and names the checkpoint
 * that holds what was there before it.
 */
static gboolean
journal_write(AiCheckpointStore *self, AiVcsRepo *repo, AiCheckpoint *safety, AiCheckpoint *target, GError **error)
{
	g_autofree gchar *path = journal_path(repo);
	g_autofree gchar *component = ai_vcs_ref_component(self->session);
	g_autofree gchar *text = g_strdup_printf("%s %u %u\n", component, safety->number, target->number);

	return g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
	                                0600, error);
}

/* The safety checkpoint the journal at @path names and what was being
 * restored, 0 when it is not ours or absent. */
static guint
journal_read_at(AiCheckpointStore *self, const gchar *path, guint *target)
{
	g_autoptr(GBytes) bytes = ai_vcs_read_regular(AT_FDCWD, path, 4096, NULL);
	g_autofree gchar *component = ai_vcs_ref_component(self->session);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) parts = NULL;

	if (bytes == NULL)
		return 0;
	text = ai_vcs_bytes_text(bytes);
	parts = g_strsplit(text, " ", -1);
	if (g_strv_length(parts) != 3 || g_strcmp0(parts[0], component) != 0)
		return 0;
	if (target != NULL)
		*target = (guint)g_ascii_strtoull(parts[2], NULL, 10);
	return (guint)g_ascii_strtoull(parts[1], NULL, 10);
}

static guint
journal_read(AiCheckpointStore *self, AiVcsRepo *repo)
{
	g_autofree gchar *path = journal_path(repo);

	return journal_read_at(self, path, NULL);
}

/*
 * The checkpoints that interrupted restores still need.  The checkpoints of
 * a session are in every worktree of the repository, and a journal is in
 * one, so all of them are asked.
 */
static GHashTable *
journals_read(AiCheckpointStore *self, AiVcsRepo *repo)
{
	GHashTable *needed = g_hash_table_new(NULL, NULL);
	g_autofree gchar *linked = g_build_filename(repo->common_dir, "worktrees", NULL);
	g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDir) dir = g_dir_open(linked, 0, NULL);
	const gchar *name;
	guint i;

	g_ptr_array_add(paths, g_build_filename(repo->common_dir, "ai-glib", "restore-in-progress", NULL));
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		g_ptr_array_add(paths, g_build_filename(linked, name, "ai-glib", "restore-in-progress", NULL));
	for (i = 0; i < paths->len; i++)
	{
		guint target = 0;
		guint safety = journal_read_at(self, g_ptr_array_index(paths, i), &target);

		if (safety == 0)
			continue;
		g_hash_table_add(needed, GUINT_TO_POINTER(safety));
		g_hash_table_add(needed, GUINT_TO_POINTER(target));
	}
	return needed;
}

static void
change_failed(AiCheckpointPlan *plan, Change *change, const gchar *why)
{
	g_free(change->detail);
	change->detail = g_strdup(why);
	change->done = FALSE;
	plan->n_failed++;
}

/* The file is still what the safety checkpoint holds, or is still absent. */
static gboolean
still_as_stored(AiVcsRepo *repo, gint dir_fd, const gchar *leaf, const gchar *oid, struct stat *st)
{
	g_autofree gchar *now = NULL;

	if (oid == NULL)
		return fstatat(dir_fd, leaf, st, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT;
	now = ai_vcs_hash_at(dir_fd, leaf, repo->sha256, st);
	return g_strcmp0(now, oid) == 0;
}

/* Directories a deletion emptied. rmdir() refuses any that is not empty. */
static void
remove_empty_parents(gint root_fd, const gchar *path)
{
	g_autofree gchar *dir = g_path_get_dirname(path);

	while (!g_str_equal(dir, "."))
	{
		g_autofree gchar *leaf = NULL;
		gint fd = ai_vcs_open_parent(root_fd, dir, FALSE, &leaf, NULL);
		gchar *up;
		gboolean removed;

		if (fd < 0)
			return;
		removed = unlinkat(fd, leaf, AT_REMOVEDIR) == 0;
		close(fd);
		if (!removed)
			return;
		up = g_path_get_dirname(dir);
		g_free(dir);
		dir = up;
	}
}

static void
apply_delete(AiVcsRepo *repo, gint root_fd, AiCheckpointPlan *plan, Change *change)
{
	g_autofree gchar *leaf = NULL;
	g_autoptr(GError) local = NULL;
	struct stat st;
	gint fd = ai_vcs_open_parent(root_fd, change->path, FALSE, &leaf, &local);

	if (fd < 0)
	{
		change_failed(plan, change, local->message);
		return;
	}
	if (!still_as_stored(repo, fd, leaf, change->old_oid, &st))
		change_failed(plan, change, "it changed while the restore ran, so it was left alone");
	else if (unlinkat(fd, leaf, 0) != 0)
		change_failed(plan, change, g_strerror(errno));
	else
		change->done = TRUE;
	close(fd);
	if (change->done)
		remove_empty_parents(root_fd, change->path);
}

static gboolean
write_all(gint fd, const guint8 *data, gsize length)
{
	while (length > 0)
	{
		gssize n = write(fd, data, length);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return FALSE;
		data += n;
		length -= (gsize)n;
	}
	return TRUE;
}

/*
 * The new contents go to a file beside the old one and replace it in one
 * step, so nobody ever sees half a file and a full disk costs nothing.
 */
static void
apply_write(AiVcsRepo *repo, gint root_fd, AiCheckpointPlan *plan, Change *change, GBytes *contents)
{
	g_autofree gchar *leaf = NULL;
	g_autofree gchar *uuid = g_uuid_string_random();
	g_autofree gchar *temporary = g_strconcat(".ai-glib-", uuid, NULL);
	g_autoptr(GError) local = NULL;
	struct stat st = { 0 };
	gsize length;
	const guint8 *data = g_bytes_get_data(contents, &length);
	gint fd = ai_vcs_open_parent(root_fd, change->path, TRUE, &leaf, &local);
	gboolean written = FALSE;

	if (fd < 0)
	{
		change_failed(plan, change, local->message);
		return;
	}
	if (g_str_equal(change->new_mode, "120000"))
	{
		g_autofree gchar *link = g_strndup((const gchar *)data, length);

		written = symlinkat(link, fd, temporary) == 0;
	}
	else
	{
		gint file = openat(fd, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);

		if (file >= 0)
		{
			written = write_all(file, data, length) &&
				fchmod(file, mode_of(plan->target, change->path, change->new_mode)) == 0;
			written = close(file) == 0 && written;
		}
	}
	if (!written)
		change_failed(plan, change, g_strerror(errno));
	else if (fstatat(fd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode))
		change_failed(plan, change, "a directory with files of its own is in its place");
	else if (!still_as_stored(repo, fd, leaf, change->old_oid, &st))
		change_failed(plan, change, "it changed while the restore ran, so it was left alone");
	else if (renameat(fd, temporary, fd, leaf) != 0)
		change_failed(plan, change, g_strerror(errno));
	else
		change->done = TRUE;
	if (!change->done)
		unlinkat(fd, temporary, 0);
	close(fd);
}

/* Every object the plan writes, checked before the first change. */
static GArray *
preflight(AiVcsRepo *repo, AiCheckpointPlan *plan, GPtrArray *writes, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) oids = g_ptr_array_new();
	g_autoptr(GArray) sizes = NULL;
	guint i;

	for (i = 0; i < plan->changes->len; i++)
	{
		Change *change = g_ptr_array_index(plan->changes, i);

		if (change->new_oid == NULL)
			continue;
		g_ptr_array_add(writes, change);
		g_ptr_array_add(oids, change->new_oid);
	}
	sizes = ai_vcs_repo_object_sizes(repo, oids, cancellable, error);
	for (i = 0; sizes != NULL && i < sizes->len; i++)
	{
		gint64 size = g_array_index(sizes, gint64, i);

		if (size < 0 || size > (gint64)MAX_RESTORE_FILE)
		{
			g_autofree gchar *shown = ai_vcs_display_path(((Change *)g_ptr_array_index(writes, i))->path);

			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			            "The checkpoint cannot give back %s; nothing was changed", shown);
			return NULL;
		}
	}
	return g_steal_pointer(&sizes);
}

/* Changes files. From here on nothing stops it: half a restore is worse
 * than a late one, so the cancellable is no longer looked at. */
static void
apply_plan(AiVcsRepo *repo, AiCheckpointPlan *plan, GPtrArray *writes, GArray *sizes)
{
	gint root_fd = open(repo->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	guint i, start = 0;

	/* Deletions first, last path first: a file may be where a directory
	 * has to be, and the reverse. */
	for (i = plan->changes->len; i > 0; i--)
	{
		Change *change = g_ptr_array_index(plan->changes, i - 1);

		if (change->action == AI_CHECKPOINT_ACTION_DELETE)
			apply_delete(repo, root_fd, plan, change);
	}
	while (start < writes->len)
	{
		g_autoptr(GPtrArray) oids = g_ptr_array_new();
		g_autoptr(GPtrArray) contents = NULL;
		g_autoptr(GError) local = NULL;
		gint64 total = 0;
		guint end = start;

		do
		{
			total += g_array_index(sizes, gint64, end);
			g_ptr_array_add(oids, ((Change *)g_ptr_array_index(writes, end))->new_oid);
			end++;
		}
		while (end < writes->len && total + g_array_index(sizes, gint64, end) < WRITE_BATCH);
		contents = ai_vcs_repo_read_objects(repo, oids, MAX_RESTORE_FILE, NULL, &local);
		for (i = start; i < end; i++)
		{
			Change *change = g_ptr_array_index(writes, i);
			GBytes *bytes = contents != NULL ? g_ptr_array_index(contents, i - start) : NULL;

			if (bytes == NULL)
				change_failed(plan, change, local != NULL ? local->message : "its contents are missing");
			else
				apply_write(repo, root_fd, plan, change, bytes);
		}
		start = end;
	}
	close(root_fd);
}

/**
 * ai_checkpoint_store_restore:
 * @self: a store
 * @plan: what ai_checkpoint_store_plan_restore() said would happen
 * @flags: what the person agreed to
 * @cancellable: (nullable): cancellation, until the first file is changed
 * @error: return location for an error
 *
 * Takes a safety checkpoint of what is there, then puts the files back.
 * With @error set nothing was changed. Otherwise the returned plan is what
 * was done, and every path that could not be changed says why.
 *
 * Refused with %G_IO_ERROR_BUSY while another live session works in the
 * worktree, unless %AI_CHECKPOINT_RESTORE_SHARED; and with
 * %G_IO_ERROR_WRONG_ETAG when the worktree is no longer what @plan
 * described, unless %AI_CHECKPOINT_RESTORE_CHANGED.
 *
 * Only files change. The index and HEAD stay where they are, and ignored
 * files and files that could not be stored are never touched.
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): what was done
 */
AiCheckpointPlan *
ai_checkpoint_store_restore(
	AiCheckpointStore         *self,
	AiCheckpointPlan          *plan,
	AiCheckpointRestoreFlags   flags,
	GCancellable              *cancellable,
	GError                   **error
){
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(AiCheckpoint) safety = NULL;
	g_autoptr(AiCheckpointPlan) result = NULL;
	g_autoptr(GPtrArray) writes = g_ptr_array_new();
	g_autoptr(GArray) sizes = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *journal = NULL;
	gint lock;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(plan), NULL);
	if (plan->applied)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "This plan was already carried out");
		return NULL;
	}
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL || !check_target(self, repo, plan->target, error) ||
	    (lock = ai_vcs_repo_lock(repo, cancellable, error)) < 0)
		return NULL;

	label = g_strdup_printf("before restoring %u", plan->target->number);
	safety = capture_locked(self, repo, AI_CHECKPOINT_SAFETY, -1, label, cancellable, error);
	if (safety == NULL)
		goto out;
	if ((flags & AI_CHECKPOINT_RESTORE_CHANGED) == 0 && g_strcmp0(plan->state, safety->files_tree) != 0)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
		                    "Files changed since this was planned; nothing was restored");
		goto out;
	}
	result = make_plan(self, repo, plan->target, safety, cancellable, error);
	if (result == NULL)
		goto out;
	if (result->others->len > 0 && (flags & AI_CHECKPOINT_RESTORE_SHARED) == 0)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
		            "%u other live session(s) work in this worktree; restoring would undo their changes too",
		            result->others->len);
		g_clear_object(&result);
		goto out;
	}
	sizes = preflight(repo, result, writes, cancellable, error);
	if (sizes == NULL || g_cancellable_set_error_if_cancelled(cancellable, error) ||
	    !journal_write(self, repo, safety, plan->target, error))
	{
		g_clear_object(&result);
		goto out;
	}
	result->safety = g_object_ref(safety);
	apply_plan(repo, result, writes, sizes);
	result->applied = TRUE;
	journal = journal_path(repo);
	g_unlink(journal);
out:
	ai_vcs_unlock(lock);
	return g_steal_pointer(&result);
}

void
ai_vcs_edit_free(gpointer data)
{
	AiVcsEdit *edit = data;

	g_free(edit->path);
	g_free(edit->mode);
	g_free(edit->oid);
	g_free(edit);
}

/* The plan that makes @edits, with @safety's contents as what is there. */
static AiCheckpointPlan *
plan_edits(AiVcsRepo *repo, AiCheckpoint *safety, GPtrArray *edits, GError **error)
{
	g_autoptr(AiCheckpointPlan) plan = g_object_new(AI_TYPE_CHECKPOINT_PLAN, NULL);
	g_autoptr(GHashTable) present = read_tree(repo, safety->files_tree, NULL, error);
	guint i;

	if (present == NULL)
		return NULL;
	plan->target = g_object_new(AI_TYPE_CHECKPOINT, NULL);
	plan->target->base_mode = safety->base_mode;
	for (i = 0; i < edits->len; i++)
	{
		const AiVcsEdit *edit = g_ptr_array_index(edits, i);
		const TreeEntry *from = g_hash_table_lookup(present, edit->path);
		gpointer usual = g_hash_table_lookup(safety->modes, edit->path);
		Change *change;

		if (from == NULL && edit->oid == NULL)
			continue;
		if (from == NULL && something_in_the_way(repo, edit->path))
		{
			g_autofree gchar *shown = ai_vcs_display_path(edit->path);

			g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
			            "%s is there already and is ignored or could not be stored first", shown);
			return NULL;
		}
		change = add_change(plan, edit->path, edit->oid == NULL ? AI_CHECKPOINT_ACTION_DELETE :
		                    from == NULL ? AI_CHECKPOINT_ACTION_CREATE : AI_CHECKPOINT_ACTION_OVERWRITE, NULL);
		change->old_oid = from != NULL ? g_strdup(from->oid) : NULL;
		change->new_oid = g_strdup(edit->oid);
		change->new_mode = g_strdup(edit->mode);
		/* A file keeps permissions of its own, unless they are the change. */
		if (edit->permissions != 0)
			g_hash_table_insert(plan->target->modes, g_strdup(edit->path), GUINT_TO_POINTER(edit->permissions));
		else if (usual != NULL && from != NULL && g_strcmp0(from->mode, edit->mode) == 0)
			g_hash_table_insert(plan->target->modes, g_strdup(edit->path), usual);
		else if (usual != NULL && from != NULL && edit->mode != NULL)
		{
			/* It became a program, or stopped being one. Who may read it
			 * stays as it was, and they may run it. */
			guint mode = GPOINTER_TO_UINT(usual);

			mode = g_str_equal(edit->mode, "100755") ? mode | ((mode & 0444) >> 2) : mode & ~0111u;
			g_hash_table_insert(plan->target->modes, g_strdup(edit->path), GUINT_TO_POINTER(mode));
		}
	}
	g_ptr_array_sort(plan->changes, compare_changes);
	return g_steal_pointer(&plan);
}

gboolean
ai_checkpoint_store_apply_edits(
	AiCheckpointStore  *self,
	const gchar        *label,
	const gchar        *expected_state,
	GPtrArray          *edits,
	GError            **error
){
	g_autoptr(AiVcsRepo) repo = ai_vcs_repo_open(self->directory, NULL, error);
	g_autoptr(AiCheckpoint) safety = NULL;
	g_autoptr(AiCheckpointPlan) plan = NULL;
	g_autoptr(AiCheckpointPlan) back = NULL;
	g_autoptr(AiCheckpointPlan) undone = NULL;
	g_autoptr(GPtrArray) writes = g_ptr_array_new();
	g_autoptr(GArray) sizes = NULL;
	g_autofree gchar *journal = NULL;
	g_autofree gchar *why = NULL;
	gboolean ok = FALSE;
	gint lock;
	guint i;

	if (repo == NULL || (lock = ai_vcs_repo_lock(repo, NULL, error)) < 0)
		return FALSE;
	safety = capture_locked(self, repo, AI_CHECKPOINT_SAFETY, -1, label, NULL, error);
	if (safety == NULL)
		goto out;
	if (g_strcmp0(safety->files_tree, expected_state) != 0)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG, "Files changed meanwhile; nothing was touched");
		goto out;
	}
	plan = plan_edits(repo, safety, edits, error);
	if (plan == NULL)
		goto out;
	sizes = preflight(repo, plan, writes, NULL, error);
	if (sizes == NULL || !journal_write(self, repo, safety, safety, error))
		goto out;
	apply_plan(repo, plan, writes, sizes);
	ok = plan->n_failed == 0;
	if (ok)
	{
		journal = journal_path(repo);
		g_unlink(journal);
	}
out:
	ai_vcs_unlock(lock);
	if (ok || plan == NULL || plan->n_failed == 0)
		return ok;

	/* Some files were changed and some would not be: put the first back.
	 * The note of an unfinished restore stays until that has worked. */
	for (i = 0; i < plan->changes->len && why == NULL; i++)
	{
		const Change *change = g_ptr_array_index(plan->changes, i);
		g_autofree gchar *shown = ai_vcs_display_path(change->path);

		if (!change->done && change->detail != NULL)
			why = g_strdup_printf("%s: %s", shown, change->detail);
	}
	back = ai_checkpoint_store_plan_restore(self, safety, NULL, NULL);
	undone = back != NULL ? ai_checkpoint_store_restore(self, back, AI_CHECKPOINT_RESTORE_SHARED, NULL, NULL) : NULL;
	if (undone != NULL && undone->n_failed == 0)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s; the files were put back", why);
	else
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s; what was there before is checkpoint %u", why, safety->number);
	return FALSE;
}

/**
 * ai_checkpoint_store_get_interrupted:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * A restore that never finished -- the process was killed, the machine
 * went down -- left files of two moments. This is the checkpoint of what
 * was there before it; offer to restore it, then call
 * ai_checkpoint_store_clear_interrupted(). A finished restore clears it.
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): that checkpoint; %NULL without
 *   @error when no restore was interrupted
 */
AiCheckpoint *
ai_checkpoint_store_get_interrupted(AiCheckpointStore *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	AiCheckpoint *item;
	guint number;
	gint lock;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	/* Under the lock, so a restore that is running is not taken for one
	 * that died. */
	lock = ai_vcs_repo_lock(repo, cancellable, error);
	if (lock < 0)
		return NULL;
	number = journal_read(self, repo);
	item = number != 0 ? ai_checkpoint_store_get(self, number, cancellable, NULL) : NULL;
	ai_vcs_unlock(lock);
	return item;
}

/**
 * ai_checkpoint_store_clear_interrupted:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * The person has dealt with an interrupted restore.
 *
 * Blocks.
 *
 * Returns: whether it worked
 */
gboolean
ai_checkpoint_store_clear_interrupted(AiCheckpointStore *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autofree gchar *path = NULL;
	gint lock;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), FALSE);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL || (lock = ai_vcs_repo_lock(repo, cancellable, error)) < 0)
		return FALSE;
	path = journal_path(repo);
	if (journal_read(self, repo) != 0)
		g_unlink(path);
	ai_vcs_unlock(lock);
	return TRUE;
}

/* ---- pruning ------------------------------------------------------------ */

/* Every ref of the session, of unreadable checkpoints too. */
static gint
delete_all_locked(AiCheckpointStore *self, AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	static const gchar *const roots[] = { REF_ROOT, TURN_ROOT };
	g_autoptr(GString) commands = g_string_new(NULL);
	gint count = 0;
	guint i, k;

	for (k = 0; k < G_N_ELEMENTS(roots); k++)
	{
		g_autofree gchar *prefix = session_prefix(self, roots[k]);
		g_autoptr(GPtrArray) refs = list_refs(repo, prefix, cancellable, error);

		if (refs == NULL)
			return -1;
		for (i = 0; i < refs->len; i++)
			g_string_append_printf(commands, "delete %s\n", strchr(g_ptr_array_index(refs, i), ' ') + 1);
		if (k == 0)
			count = (gint)refs->len;
	}
	return update_refs(repo, commands, cancellable, error) ? count : -1;
}

/*
 * What pruning takes, oldest first.  Three kinds always stay: the newest,
 * which the next turn is compared with; what an interrupted restore needs;
 * and the newest safety checkpoint, which is how the last restore is undone.
 */
static GPtrArray *
find_prunable(AiCheckpointStore *self, AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) items = load_checkpoints(self, repo, 0, cancellable, error);
	g_autoptr(GPtrArray) chosen = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GHashTable) needed = journals_read(self, repo);
	gint64 oldest = g_get_real_time() - (gint64)self->max_age_days * 24 * 3600 * G_USEC_PER_SEC;
	guint i;

	if (items == NULL)
		return NULL;
	for (i = items->len; i > 0; i--)
	{
		AiCheckpoint *item = g_ptr_array_index(items, i - 1);

		if (item->phase != AI_CHECKPOINT_SAFETY)
			continue;
		g_hash_table_add(needed, GUINT_TO_POINTER(item->number));
		break;
	}
	for (i = 0; i + 1 < items->len; i++)
	{
		AiCheckpoint *item = g_ptr_array_index(items, i);

		if (g_hash_table_contains(needed, GUINT_TO_POINTER(item->number)))
			continue;
		if ((self->max_count != 0 && items->len - i > self->max_count) ||
		    (self->max_age_days != 0 && item->time < oldest))
			g_ptr_array_add(chosen, g_object_ref(item));
	}
	return g_steal_pointer(&chosen);
}

static gint
prune_locked(AiCheckpointStore *self, AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *prefix = session_prefix(self, REF_ROOT);
	g_autofree gchar *turns = session_prefix(self, TURN_ROOT);
	g_autoptr(GPtrArray) chosen = find_prunable(self, repo, cancellable, error);
	g_autoptr(GPtrArray) turn_refs = NULL;
	g_autoptr(GHashTable) dropped = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GString) commands = g_string_new(NULL);
	guint i;

	if (chosen == NULL)
		return -1;
	if (chosen->len == 0)
		return 0;
	/* Each with the commit it was seen with, so that git refuses the whole
	 * when somebody changed one meanwhile. */
	for (i = 0; i < chosen->len; i++)
	{
		AiCheckpoint *item = g_ptr_array_index(chosen, i);

		g_hash_table_add(dropped, item->commit);
		g_string_append_printf(commands, "delete %s%u %s\n", prefix, item->number, item->commit);
	}
	turn_refs = list_refs(repo, turns, cancellable, error);
	if (turn_refs == NULL)
		return -1;
	for (i = 0; i < turn_refs->len; i++)
	{
		const gchar *line = g_ptr_array_index(turn_refs, i);
		const gchar *space = strchr(line, ' ');
		g_autofree gchar *commit = g_strndup(line, (gsize)(space - line));

		if (g_hash_table_contains(dropped, commit))
			g_string_append_printf(commands, "delete %s %s\n", space + 1, commit);
	}
	return update_refs(repo, commands, cancellable, error) ? (gint)chosen->len : -1;
}

static gint
prune_any(AiCheckpointStore *self, gboolean all, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = ai_vcs_repo_open(self->directory, cancellable, error);
	gint lock, count;

	if (repo == NULL || (lock = ai_vcs_repo_lock(repo, cancellable, error)) < 0)
		return -1;
	count = all ? delete_all_locked(self, repo, cancellable, error) : prune_locked(self, repo, cancellable, error);
	ai_vcs_unlock(lock);
	return count;
}

gint
ai_checkpoints_forget_session(const gchar *const *places, const gchar *session, GCancellable *cancellable)
{
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(AiCheckpointStore) store = g_object_new(AI_TYPE_CHECKPOINT_STORE, "session", session, NULL);
	gint total = 0;
	guint i;

	for (i = 0; places[i] != NULL; i++)
	{
		g_autoptr(AiVcsRepo) repo = g_new0(AiVcsRepo, 1);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *common = NULL;
		gint count, lock;

		if (!g_path_is_absolute(places[i]) || !g_file_test(places[i], G_FILE_TEST_IS_DIR))
			continue;
		common = ai_vcs_git_line(places[i], cancellable, NULL, "rev-parse", "--git-common-dir", NULL);
		if (common == NULL)
			continue;
		/* The refs are the repository's. git lists and deletes them from
		 * inside its own directory, with no worktree left at all. */
		repo->common_dir = g_canonicalize_filename(common, places[i]);
		repo->root = g_strdup(repo->common_dir);
		repo->git_dir = g_strdup(repo->common_dir);
		repo->private_dir = g_build_filename(repo->common_dir, "ai-glib", NULL);
		if (!g_hash_table_add(seen, g_strdup(repo->common_dir)))
			continue;
		lock = ai_vcs_repo_lock(repo, cancellable, &error);
		count = lock >= 0 ? delete_all_locked(store, repo, cancellable, &error) : -1;
		if (lock >= 0)
			ai_vcs_unlock(lock);
		if (count < 0)
			g_debug("checkpoints of %s stay in %s: %s", session, repo->common_dir, error->message);
		else
			total += count;
	}
	return total;
}

/**
 * ai_checkpoint_store_prune:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Removes the session's checkpoints past #AiCheckpointStore:max-count and
 * #AiCheckpointStore:max-age-days. The newest one, what an interrupted
 * restore needs, and the newest safety checkpoint, which undoes the last
 * restore, always stay. Only this session's are looked at. Git frees the
 * space when it next collects garbage.
 *
 * Blocks.
 *
 * Returns: how many were removed, or -1 with @error set
 */
gint
ai_checkpoint_store_prune(AiCheckpointStore *self, GCancellable *cancellable, GError **error)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), -1);
	return prune_any(self, FALSE, cancellable, error);
}

/**
 * ai_checkpoint_store_plan_prune:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * What ai_checkpoint_store_prune() would remove now. Nothing changes.
 *
 * Blocks.
 *
 * Returns: (transfer full) (element-type AiCheckpoint) (nullable): those
 *   checkpoints, oldest first; %NULL for none, or with @error set
 *
 * Since: 0.33.0
 */
GList *
ai_checkpoint_store_plan_prune(AiCheckpointStore *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) chosen = NULL;
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL || (chosen = find_prunable(self, repo, cancellable, error)) == NULL)
		return NULL;
	for (i = chosen->len; i > 0; i--)
		list = g_list_prepend(list, g_object_ref(g_ptr_array_index(chosen, i - 1)));
	return list;
}

/**
 * ai_checkpoint_store_apply_config:
 * @self: a store
 * @config: whose settings
 *
 * Sets #AiCheckpointStore:max-count and #AiCheckpointStore:max-age-days from
 * `checkpoints.keep` and `checkpoints.keep-days`. Nothing is removed yet.
 *
 * Since: 0.33.0
 */
void
ai_checkpoint_store_apply_config(AiCheckpointStore *self, AiConfig *config)
{
	g_return_if_fail(AI_IS_CHECKPOINT_STORE(self));
	g_return_if_fail(AI_IS_CONFIG(config));
	g_object_set(self, "max-count", ai_config_get_checkpoints_keep(config),
	             "max-age-days", ai_config_get_checkpoints_keep_days(config), NULL);
}

/**
 * ai_checkpoint_store_delete_all:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * For a deleted session: removes all of its checkpoints. No file changes.
 *
 * Blocks.
 *
 * Returns: how many were removed, or -1 with @error set
 */
gint
ai_checkpoint_store_delete_all(AiCheckpointStore *self, GCancellable *cancellable, GError **error)
{
	g_return_val_if_fail(AI_IS_CHECKPOINT_STORE(self), -1);
	return prune_any(self, TRUE, cancellable, error);
}

/* ================================================================
 * Async
 * ================================================================ */

typedef struct
{
	AiCheckpointPhase         phase;
	gint                      turn;
	gchar                    *label;
	GObject                  *object;
	AiCheckpointRestoreFlags  flags;
} StoreJob;

static void
store_job_free(gpointer data)
{
	StoreJob *job = data;

	g_free(job->label);
	g_clear_object(&job->object);
	g_free(job);
}

static gpointer
do_capture(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	StoreJob *job = data;

	return ai_checkpoint_store_capture(source, job->phase, job->turn, job->label, cancellable, error);
}

/**
 * ai_checkpoint_store_capture_async:
 * @self: a store
 * @phase: why
 * @turn: the turn it belongs to, or -1
 * @label: (nullable): a label to show
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_checkpoint_store_capture() on a worker.
 */
void
ai_checkpoint_store_capture_async(
	AiCheckpointStore    *self,
	AiCheckpointPhase     phase,
	gint                  turn,
	const gchar          *label,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	StoreJob *job;

	g_return_if_fail(AI_IS_CHECKPOINT_STORE(self));
	job = g_new0(StoreJob, 1);
	job->phase = phase;
	job->turn = turn;
	job->label = g_strdup(label);
	ai_vcs_run_async(self, ai_checkpoint_store_capture_async, do_capture, job, store_job_free, g_object_unref,
	                 cancellable, callback, user_data);
}

/**
 * ai_checkpoint_store_capture_finish:
 * @self: a store
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the checkpoint
 */
AiCheckpoint *
ai_checkpoint_store_capture_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_checkpoint_store_capture_async, result, error);
}

static gpointer
do_list(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_checkpoint_store_list(source, cancellable, &local);

	(void)data;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_checkpoint_store_list_async:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_checkpoint_store_list() on a worker.
 */
void
ai_checkpoint_store_list_async(AiCheckpointStore *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                               gpointer user_data)
{
	g_return_if_fail(AI_IS_CHECKPOINT_STORE(self));
	ai_vcs_run_async(self, ai_checkpoint_store_list_async, do_list, NULL, NULL, ai_vcs_list_free_objects,
	                 cancellable, callback, user_data);
}

/**
 * ai_checkpoint_store_list_finish:
 * @self: a store
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiCheckpoint) (nullable): the
 *   checkpoints, oldest first
 */
GList *
ai_checkpoint_store_list_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_checkpoint_store_list_async, result, error));
}

static gpointer
do_plan(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	return ai_checkpoint_store_plan_restore(source, AI_CHECKPOINT(((StoreJob *)data)->object), cancellable, error);
}

/**
 * ai_checkpoint_store_plan_restore_async:
 * @self: a store
 * @target: the checkpoint to go back to
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_checkpoint_store_plan_restore() on a worker.
 */
void
ai_checkpoint_store_plan_restore_async(
	AiCheckpointStore    *self,
	AiCheckpoint         *target,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	StoreJob *job;

	g_return_if_fail(AI_IS_CHECKPOINT_STORE(self));
	g_return_if_fail(AI_IS_CHECKPOINT(target));
	job = g_new0(StoreJob, 1);
	job->object = G_OBJECT(g_object_ref(target));
	ai_vcs_run_async(self, ai_checkpoint_store_plan_restore_async, do_plan, job, store_job_free, g_object_unref,
	                 cancellable, callback, user_data);
}

/**
 * ai_checkpoint_store_plan_restore_finish:
 * @self: a store
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the plan
 */
AiCheckpointPlan *
ai_checkpoint_store_plan_restore_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_checkpoint_store_plan_restore_async, result, error);
}

static gpointer
do_restore(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	StoreJob *job = data;

	return ai_checkpoint_store_restore(source, AI_CHECKPOINT_PLAN(job->object), job->flags, cancellable, error);
}

/**
 * ai_checkpoint_store_restore_async:
 * @self: a store
 * @plan: the plan the person agreed to
 * @flags: what else they agreed to
 * @cancellable: (nullable): cancellation, until the first file is changed
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_checkpoint_store_restore() on a worker.
 */
void
ai_checkpoint_store_restore_async(
	AiCheckpointStore         *self,
	AiCheckpointPlan          *plan,
	AiCheckpointRestoreFlags   flags,
	GCancellable              *cancellable,
	GAsyncReadyCallback        callback,
	gpointer                   user_data
){
	StoreJob *job;

	g_return_if_fail(AI_IS_CHECKPOINT_STORE(self));
	g_return_if_fail(AI_IS_CHECKPOINT_PLAN(plan));
	job = g_new0(StoreJob, 1);
	job->object = G_OBJECT(g_object_ref(plan));
	job->flags = flags;
	ai_vcs_run_async(self, ai_checkpoint_store_restore_async, do_restore, job, store_job_free, g_object_unref,
	                 cancellable, callback, user_data);
}

/**
 * ai_checkpoint_store_restore_finish:
 * @self: a store
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): what was done
 */
AiCheckpointPlan *
ai_checkpoint_store_restore_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_checkpoint_store_restore_async, result, error);
}

/* A count travels as count + 1, since a NULL result means an error. */
static gpointer
do_prune(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	gint count = prune_any(source, GPOINTER_TO_INT(data), cancellable, error);

	return count < 0 ? NULL : GINT_TO_POINTER(count + 1);
}

/**
 * ai_checkpoint_store_prune_async:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_checkpoint_store_prune() on a worker.
 */
void
ai_checkpoint_store_prune_async(AiCheckpointStore *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                                gpointer user_data)
{
	g_return_if_fail(AI_IS_CHECKPOINT_STORE(self));
	ai_vcs_run_async(self, ai_checkpoint_store_prune_async, do_prune, GINT_TO_POINTER(FALSE), NULL, NULL,
	                 cancellable, callback, user_data);
}

/**
 * ai_checkpoint_store_tidy_async:
 * @self: a store
 * @config: whose settings
 * @cancellable: (nullable): cancellation
 * @callback: (scope async) (nullable): called when done
 * @user_data: data for @callback
 *
 * ai_checkpoint_store_apply_config() and then ai_checkpoint_store_prune() on
 * a worker: the one thing a client does when it opens a session, so that a
 * repository does not fill up with snapshots nobody will go back to. Nobody
 * has to wait for it: outside a git worktree there is nothing to remove and
 * the error says so.
 *
 * Since: 0.33.0
 */
void
ai_checkpoint_store_tidy_async(AiCheckpointStore *self, AiConfig *config, GCancellable *cancellable,
                               GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_CHECKPOINT_STORE(self));
	g_return_if_fail(AI_IS_CONFIG(config));
	ai_checkpoint_store_apply_config(self, config);
	ai_checkpoint_store_prune_async(self, cancellable, callback, user_data);
}

/**
 * ai_checkpoint_store_tidy_finish:
 * @self: a store
 * @result: the result
 * @error: return location for an error
 *
 * Returns: how many were removed, or -1 with @error set
 *
 * Since: 0.33.0
 */
gint
ai_checkpoint_store_tidy_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error)
{
	return ai_checkpoint_store_prune_finish(self, result, error);
}

/**
 * ai_checkpoint_store_prune_finish:
 * @self: a store
 * @result: the result
 * @error: return location for an error
 *
 * Returns: how many were removed, or -1 with @error set
 */
gint
ai_checkpoint_store_prune_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error)
{
	return GPOINTER_TO_INT(ai_vcs_run_finish(self, ai_checkpoint_store_prune_async, result, error)) - 1;
}

/**
 * ai_checkpoint_store_delete_all_async:
 * @self: a store
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_checkpoint_store_delete_all() on a worker.
 */
void
ai_checkpoint_store_delete_all_async(AiCheckpointStore *self, GCancellable *cancellable,
                                     GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_CHECKPOINT_STORE(self));
	ai_vcs_run_async(self, ai_checkpoint_store_delete_all_async, do_prune, GINT_TO_POINTER(TRUE), NULL, NULL,
	                 cancellable, callback, user_data);
}

/**
 * ai_checkpoint_store_delete_all_finish:
 * @self: a store
 * @result: the result
 * @error: return location for an error
 *
 * Returns: how many were removed, or -1 with @error set
 */
gint
ai_checkpoint_store_delete_all_finish(AiCheckpointStore *self, GAsyncResult *result, GError **error)
{
	return GPOINTER_TO_INT(ai_vcs_run_finish(self, ai_checkpoint_store_delete_all_async, result, error)) - 1;
}
