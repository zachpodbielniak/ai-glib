/*
 * ai-repository-set.c - A project that is several repositories
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A folder with a front end and a back end side by side, or a repository
 * with others inside it. What is looked at is the folder itself, each
 * folder in it, and inside a folder that is no repository one level more.
 *
 * Every repository keeps its own checkpoints and worktrees. This asks each
 * the same question and puts the answers together.
 */

#include "vcs/ai-repository-set.h"
#include "vcs/ai-repository-set-private.h"
#include "vcs/ai-project-file.h"
#include "vcs/ai-diff-private.h"
#include "vcs/ai-vcs-private.h"

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_REPOSITORIES (200)
#define MAX_ENTRIES (20000)

/* ================================================================
 * AiRepository
 * ================================================================ */

struct _AiRepository
{
	GObject   parent_instance;
	gchar    *path;
	gchar    *name;
	gchar    *common_dir;
	gboolean  submodule;
};
/**
 * AiRepository:
 *
 * One repository of an #AiRepositorySet.
 */
G_DEFINE_TYPE(AiRepository, ai_repository, G_TYPE_OBJECT)

static void
ai_repository_finalize(GObject *object)
{
	AiRepository *self = AI_REPOSITORY(object);

	g_free(self->path);
	g_free(self->name);
	g_free(self->common_dir);
	G_OBJECT_CLASS(ai_repository_parent_class)->finalize(object);
}

static void
ai_repository_class_init(AiRepositoryClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_repository_finalize;
}

static void
ai_repository_init(AiRepository *self)
{
	(void)self;
}

/**
 * ai_repository_get_path:
 * @self: a repository
 *
 * Returns: (transfer none) (type filename): the top of its worktree
 */
const gchar *
ai_repository_get_path(AiRepository *self)
{
	g_return_val_if_fail(AI_IS_REPOSITORY(self), NULL);
	return self->path;
}

/**
 * ai_repository_get_name:
 * @self: a repository
 *
 * Returns: (transfer none) (type filename): where it is in the project, or
 *   `.` for the project's own folder
 */
const gchar *
ai_repository_get_name(AiRepository *self)
{
	g_return_val_if_fail(AI_IS_REPOSITORY(self), NULL);
	return self->name;
}

/**
 * ai_repository_get_is_submodule:
 * @self: a repository
 *
 * Returns: whether the project's own repository has it as a submodule
 */
gboolean
ai_repository_get_is_submodule(AiRepository *self)
{
	g_return_val_if_fail(AI_IS_REPOSITORY(self), FALSE);
	return self->submodule;
}

/* ================================================================
 * AiRepositorySet
 * ================================================================ */

struct _AiRepositorySet
{
	GObject   parent_instance;
	gchar    *directory;
	gchar    *session;
	gchar   **ignored;
};
/**
 * AiRepositorySet:
 *
 * A project that is several repositories.
 */
G_DEFINE_TYPE(AiRepositorySet, ai_repository_set, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_DIRECTORY,
	PROP_SESSION,
	PROP_IGNORED,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

static void
ai_repository_set_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiRepositorySet *self = AI_REPOSITORY_SET(object);

	switch (id)
	{
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_SESSION: g_value_set_string(value, self->session); break;
		case PROP_IGNORED: g_value_set_boxed(value, self->ignored); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_repository_set_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiRepositorySet *self = AI_REPOSITORY_SET(object);

	switch (id)
	{
		case PROP_DIRECTORY: self->directory = g_value_dup_string(value); break;
		case PROP_SESSION: self->session = g_value_dup_string(value); break;
		case PROP_IGNORED: self->ignored = g_value_dup_boxed(value); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_repository_set_finalize(GObject *object)
{
	AiRepositorySet *self = AI_REPOSITORY_SET(object);

	g_free(self->directory);
	g_free(self->session);
	g_strfreev(self->ignored);
	G_OBJECT_CLASS(ai_repository_set_parent_class)->finalize(object);
}

static void
ai_repository_set_class_init(AiRepositorySetClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	const GParamFlags flags = G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS;

	object_class->get_property = ai_repository_set_get_property;
	object_class->set_property = ai_repository_set_set_property;
	object_class->finalize = ai_repository_set_finalize;
	/**
	 * AiRepositorySet:directory:
	 *
	 * The project's folder.
	 */
	properties[PROP_DIRECTORY] = g_param_spec_string("directory", "Directory", "The project's folder", NULL, flags);
	/**
	 * AiRepositorySet:session:
	 *
	 * Whose checkpoints are meant.
	 */
	properties[PROP_SESSION] = g_param_spec_string("session", "Session", "Whose checkpoints", NULL, flags);
	/**
	 * AiRepositorySet:ignored:
	 *
	 * Folders, from the project's, that are left out.
	 */
	properties[PROP_IGNORED] = g_param_spec_boxed("ignored", "Ignored", "Folders left out", G_TYPE_STRV, flags);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_repository_set_init(AiRepositorySet *self)
{
	(void)self;
}

/**
 * ai_repository_set_new:
 * @directory: (type filename): the project's folder
 * @session: (nullable): the session whose checkpoints are meant
 * @ignored: (nullable) (array zero-terminated=1): folders to leave out, as
 *   ai_project_file_get_ignored_repositories() gives them
 *
 * Returns: (transfer full): the repositories of a project; they are looked
 *   for again each time
 */
AiRepositorySet *
ai_repository_set_new(const gchar *directory, const gchar *session, const gchar * const *ignored)
{
	g_return_val_if_fail(directory != NULL, NULL);
	return g_object_new(AI_TYPE_REPOSITORY_SET, "directory", directory, "session", session, "ignored", ignored, NULL);
}

/* ---- looking for them --------------------------------------------------- */

static gboolean
is_ignored(AiRepositorySet *self, const gchar *name)
{
	gsize i;

	for (i = 0; self->ignored != NULL && self->ignored[i] != NULL; i++)
	{
		g_autofree gchar *clean = g_strdup(self->ignored[i]);

		while (g_str_has_suffix(clean, "/"))
			clean[strlen(clean) - 1] = '\0';
		if (g_str_equal(clean, name))
			return TRUE;
	}
	return FALSE;
}

static void
add_repository(GPtrArray *found, const gchar *root, const gchar *name, GCancellable *cancellable)
{
	g_autofree gchar *path = g_str_equal(name, ".") ? g_strdup(root) : g_build_filename(root, name, NULL);
	g_autoptr(AiVcsRepo) repo = ai_vcs_repo_open(path, cancellable, NULL);
	AiRepository *item;
	guint i;

	if (repo == NULL || found->len >= MAX_REPOSITORIES)
		return;
	/* A linked worktree of one that is there already is the same project
	 * once more, such as the trees/ folder of this one. */
	for (i = 0; i < found->len; i++)
		if (g_str_equal(((AiRepository *)g_ptr_array_index(found, i))->common_dir, repo->common_dir))
			return;
	item = g_object_new(AI_TYPE_REPOSITORY, NULL);
	item->path = g_strdup(repo->root);
	item->name = g_strdup(name);
	item->common_dir = g_strdup(repo->common_dir);
	if (found->len > 0 && g_str_equal(((AiRepository *)g_ptr_array_index(found, 0))->name, "."))
	{
		g_autofree gchar *entry = ai_vcs_git_line(root, cancellable, NULL, "ls-files", "-s", "--", name, NULL);

		item->submodule = entry != NULL && g_str_has_prefix(entry, "160000 ");
	}
	g_ptr_array_add(found, item);
}

static gint
compare_names(gconstpointer a, gconstpointer b)
{
	return strcmp(*(const gchar *const *)a, *(const gchar *const *)b);
}

/* The folders in one, sorted. Hidden ones and symlinks are not looked into:
 * .ai-worktrees is one, and a link may lead anywhere. */
static GPtrArray *
folders_in(const gchar *root, const gchar *prefix)
{
	GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *path = g_build_filename(root, prefix, NULL);
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;
	guint seen = 0;

	while (dir != NULL && seen++ < MAX_ENTRIES && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *full = g_build_filename(path, name, NULL);
		struct stat st;

		if (*name != '.' && lstat(full, &st) == 0 && S_ISDIR(st.st_mode))
			g_ptr_array_add(names, *prefix != '\0' ? g_build_filename(prefix, name, NULL) : g_strdup(name));
	}
	g_ptr_array_sort(names, compare_names);
	return names;
}

static gboolean
has_git(const gchar *root, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(root, name, ".git", NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

static GPtrArray *
find_repositories(AiRepositorySet *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) found = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) outer = NULL;
	g_autofree gchar *root = g_canonicalize_filename(self->directory, NULL);
	gboolean own;
	guint i, k;

	if (!g_file_test(root, G_FILE_TEST_IS_DIR))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not a directory", root);
		return NULL;
	}
	own = has_git(root, ".");
	if (own)
		add_repository(found, root, ".", cancellable);
	outer = folders_in(root, "");
	for (i = 0; i < outer->len; i++)
	{
		const gchar *name = g_ptr_array_index(outer, i);
		g_autoptr(GPtrArray) inner = NULL;

		if (is_ignored(self, name))
			continue;
		if (has_git(root, name))
		{
			add_repository(found, root, name, cancellable);
			continue;
		}
		inner = folders_in(root, name);
		for (k = 0; k < inner->len; k++)
			if (has_git(root, g_ptr_array_index(inner, k)) && !is_ignored(self, g_ptr_array_index(inner, k)))
				add_repository(found, root, g_ptr_array_index(inner, k), cancellable);
	}
	/* A folder somewhere inside a repository is a project of one. */
	if (found->len == 0)
	{
		g_autoptr(AiVcsRepo) repo = ai_vcs_repo_open(root, cancellable, NULL);

		if (repo != NULL)
			add_repository(found, repo->root, ".", cancellable);
	}
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	if (found->len == 0)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no git repository in %s", root);
		return NULL;
	}
	return g_steal_pointer(&found);
}

/**
 * ai_repository_set_list:
 * @self: the repositories
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: (transfer full) (element-type AiRepository) (nullable): them, the
 *   project's own folder first
 */
GList *
ai_repository_set_list(AiRepositorySet *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) found = NULL;
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_REPOSITORY_SET(self), NULL);
	found = find_repositories(self, cancellable, error);
	for (i = found != NULL ? found->len : 0; i > 0; i--)
		list = g_list_prepend(list, g_object_ref(g_ptr_array_index(found, i - 1)));
	return list;
}

/* ---- asking each of them -------------------------------------------------- */

/**
 * ai_repository_set_diff:
 * @self: the repositories
 * @kind: which diff
 * @argument: (nullable): what @kind needs, if anything
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * The same diff of every repository as one, each path starting with the
 * repository's name. A repository that has no such turn, branch or commit
 * is left out; when none has it that is the error. Blocks.
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_repository_set_diff(AiRepositorySet *self, AiDiffKind kind, const gchar *argument, GCancellable *cancellable,
                       GError **error)
{
	g_autoptr(GPtrArray) found = NULL;
	g_autoptr(AiDiff) all = NULL;
	g_autoptr(GError) missing = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_REPOSITORY_SET(self), NULL);
	found = find_repositories(self, cancellable, error);
	for (i = 0; found != NULL && i < found->len; i++)
	{
		AiRepository *item = g_ptr_array_index(found, i);
		g_autoptr(AiDiffSource) source = ai_diff_source_new(item->path, self->session);
		g_autoptr(GError) local = NULL;
		g_autoptr(AiDiff) one = ai_diff_source_load(source, kind, argument, cancellable, &local);

		if (one == NULL && g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
		{
			if (missing == NULL)
				missing = g_steal_pointer(&local);
			continue;
		}
		if (one == NULL)
		{
			g_propagate_prefixed_error(error, g_steal_pointer(&local), "%s: ", item->name);
			return NULL;
		}
		if (all == NULL)
			all = ai_diff_new_empty(ai_diff_get_title(one));
		ai_diff_take_files(all, one, g_str_equal(item->name, ".") ? NULL : item->name);
	}
	if (all == NULL && missing != NULL)
		g_propagate_error(error, g_steal_pointer(&missing));
	return g_steal_pointer(&all);
}

static gboolean
needs_session(AiRepositorySet *self, GError **error)
{
	if (self->session != NULL)
		return TRUE;
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Checkpoints belong to a session");
	return FALSE;
}

/**
 * ai_repository_set_capture:
 * @self: the repositories
 * @phase: why
 * @turn: the turn it belongs to, or -1
 * @label: (nullable): a label to show
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Takes a checkpoint of each, in the session's name. With @error set the
 * earlier ones may have theirs, which does no harm. Blocks.
 *
 * Returns: (transfer full) (element-type AiCheckpoint) (nullable): one for
 *   each; ai_checkpoint_get_worktree() says whose
 */
GList *
ai_repository_set_capture(AiRepositorySet *self, AiCheckpointPhase phase, gint turn, const gchar *label,
                          GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) found = NULL;
	g_autolist(AiCheckpoint) list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_REPOSITORY_SET(self), NULL);
	found = needs_session(self, error) ? find_repositories(self, cancellable, error) : NULL;
	for (i = 0; found != NULL && i < found->len; i++)
	{
		AiRepository *item = g_ptr_array_index(found, i);
		g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(item->path, self->session);
		AiCheckpoint *one = ai_checkpoint_store_capture(store, phase, turn, label, cancellable, error);

		if (one == NULL)
		{
			g_prefix_error(error, "%s: ", item->name);
			return NULL;
		}
		list = g_list_prepend(list, one);
	}
	list = g_list_reverse(list);
	return g_steal_pointer(&list);
}

/**
 * ai_repository_set_plan_restore:
 * @self: the repositories
 * @turn: a turn
 * @phase: %AI_CHECKPOINT_BEFORE_TURN or %AI_CHECKPOINT_AFTER_TURN
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Works out what going back would change in each. A repository that has no
 * checkpoint of that moment -- it was added later -- is left out. Blocks.
 *
 * Returns: (transfer full) (element-type AiCheckpointPlan) (nullable): one
 *   plan for each, to show and then to pass to ai_repository_set_restore()
 */
GList *
ai_repository_set_plan_restore(AiRepositorySet *self, gint turn, AiCheckpointPhase phase, GCancellable *cancellable,
                               GError **error)
{
	g_autoptr(GPtrArray) found = NULL;
	g_autolist(AiCheckpointPlan) list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_REPOSITORY_SET(self), NULL);
	found = needs_session(self, error) ? find_repositories(self, cancellable, error) : NULL;
	if (found == NULL)
		return NULL;
	for (i = 0; i < found->len; i++)
	{
		AiRepository *item = g_ptr_array_index(found, i);
		g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(item->path, self->session);
		g_autoptr(GError) local = NULL;
		g_autoptr(AiCheckpoint) target = ai_checkpoint_store_get_for_turn(store, turn, phase, cancellable, &local);
		AiCheckpointPlan *plan;

		if (target == NULL && g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			continue;
		plan = target != NULL ? ai_checkpoint_store_plan_restore(store, target, cancellable, &local) : NULL;
		if (plan == NULL)
		{
			g_propagate_prefixed_error(error, g_steal_pointer(&local), "%s: ", item->name);
			return NULL;
		}
		list = g_list_prepend(list, plan);
	}
	if (list == NULL)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no checkpoint for turn %d", turn);
	list = g_list_reverse(list);
	return g_steal_pointer(&list);
}

/**
 * ai_repository_set_restore:
 * @self: the repositories
 * @plan: one of the plans of ai_repository_set_plan_restore()
 * @flags: what the person agreed to
 * @cancellable: (nullable): cancellation, until the first file is changed
 * @error: return location for an error
 *
 * Carries out one plan, in the repository it is for. Repositories are
 * restored one at a time on purpose: when the second one refuses, the
 * caller knows that the first was done and has its safety checkpoint.
 * Blocks.
 *
 * Returns: (transfer full) (nullable): what was done
 */
AiCheckpointPlan *
ai_repository_set_restore(AiRepositorySet *self, AiCheckpointPlan *plan, AiCheckpointRestoreFlags flags,
                          GCancellable *cancellable, GError **error)
{
	g_autoptr(AiCheckpointStore) store = NULL;

	g_return_val_if_fail(AI_IS_REPOSITORY_SET(self), NULL);
	g_return_val_if_fail(AI_IS_CHECKPOINT_PLAN(plan), NULL);
	if (!needs_session(self, error))
		return NULL;
	store = ai_checkpoint_store_new(ai_checkpoint_get_worktree(ai_checkpoint_plan_get_target(plan)), self->session);
	return ai_checkpoint_store_restore(store, plan, flags, cancellable, error);
}

GList *
ai_repository_set_create_worktrees_in(
	AiRepositorySet    *self,
	AiWorktreeOptions  *options,
	const gchar        *where,
	const gchar        *prefix,
	gchar             **out_folder,
	GCancellable       *cancellable,
	GError            **error
){
	g_autoptr(GPtrArray) found = find_repositories(self, cancellable, error);
	g_autolist(AiWorktree) list = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *beside = NULL;
	g_autofree gchar *uuid = g_uuid_string_random();
	g_autofree gchar *leaf = NULL;
	g_autofree gchar *folder = NULL;
	g_autofree gchar *branch = NULL;
	g_autofree gchar *session = NULL;
	guint i;

	if (found == NULL)
		return NULL;
	if (options != NULL)
		g_object_get(options, "session", &session, "branch", &branch, "name", &name, NULL);
	if (branch == NULL)
		branch = g_strconcat(prefix != NULL ? prefix : "ai/", uuid, NULL);
	root = g_canonicalize_filename(self->directory, NULL);
	if (name == NULL || *name == '\0' || *name == '.' || *name == '-' || strchr(name, '/') != NULL)
	{
		g_free(name);
		name = g_path_get_basename(root);
	}
	beside = g_path_get_dirname(root);
	leaf = g_strdup_printf("%s-%s", name, uuid);
	if (where != NULL)
	{
		g_autofree gchar *into = g_canonicalize_filename(where, root);

		folder = g_build_filename(into, leaf, NULL);
	}
	else
		folder = g_build_filename(beside, ".ai-worktrees", leaf, NULL);
	for (i = 0; i < found->len; i++)
	{
		AiRepository *item = g_ptr_array_index(found, i);
		g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(item->path);
		g_autoptr(AiWorktreeOptions) each = ai_worktree_options_copy(options);
		g_autoptr(AiProjectFile) file = NULL;
		g_autofree gchar *path = g_str_equal(item->name, ".") ? g_strdup(folder) :
			g_build_filename(folder, item->name, NULL);
		AiWorktree *made;
		GList *l;

		if (item->submodule)
			continue;
		g_object_set(each, "path", path, "branch", branch, "session", session != NULL ? session : self->session, NULL);
		/* Each is a repository of its own, with a file of its own. */
		file = ai_project_file_load(item->path, cancellable, NULL);
		if (file != NULL)
			ai_project_file_apply_worktree_defaults(file, each);
		made = ai_worktrees_create(worktrees, each, cancellable, error);
		if (made != NULL)
		{
			list = g_list_prepend(list, made);
			continue;
		}
		g_prefix_error(error, "%s: ", item->name);
		/* Newest first, so one inside another goes before it. They were
		 * made a moment ago and hold nothing; without force, in case. */
		for (l = list; l != NULL; l = l->next)
		{
			g_autoptr(AiWorktrees) owner = ai_worktrees_new(ai_worktree_get_path(l->data));
			g_autoptr(AiWorktreeCheck) check = ai_worktrees_remove(owner, ai_worktree_get_path(l->data), FALSE, NULL, NULL);

			if (check == NULL || !ai_worktree_check_get_was_removed(check))
				g_debug("repositories: %s was left behind", ai_worktree_get_path(l->data));
		}
		/* Empty by now, or somebody's. */
		g_rmdir(folder);
		return NULL;
	}
	if (out_folder != NULL)
		*out_folder = g_steal_pointer(&folder);
	list = g_list_reverse(list);
	return g_steal_pointer(&list);
}

/**
 * ai_repository_set_create_worktrees:
 * @self: the repositories
 * @options: (nullable): what to make; its path is not used
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * A worktree of each, laid out as the project is, in one folder beside it
 * and all on branches of the same name. Where @options does not say, each
 * repository's own project file gives the base, submodules and sparse
 * patterns. Submodules come with the repository they belong to. When one
 * cannot be made none are left. Blocks.
 *
 * To start work in them call ai_project_worktree_create() with
 * #AiWorktreeOptions:all-repositories, which also prepares them.
 *
 * Returns: (transfer full) (element-type AiWorktree) (nullable): one for
 *   each
 */
GList *
ai_repository_set_create_worktrees(AiRepositorySet *self, AiWorktreeOptions *options, GCancellable *cancellable,
                                   GError **error)
{
	g_return_val_if_fail(AI_IS_REPOSITORY_SET(self), NULL);
	g_return_val_if_fail(options == NULL || AI_IS_WORKTREE_OPTIONS(options), NULL);
	return ai_repository_set_create_worktrees_in(self, options, NULL, NULL, NULL, cancellable, error);
}

/* ================================================================
 * Async
 * ================================================================ */

typedef struct
{
	gchar    *text[1];
	gchar   **list;
	GObject  *object;
	guint     number[3];
} SetJob;

static void
setjob_free(gpointer data)
{
	SetJob *job = data;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(job->text); i++)
		g_free(job->text[i]);
	g_strfreev(job->list);
	g_clear_object(&job->object);
	g_free(job);
}

static gpointer
do_list(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_repository_set_list(source, cancellable, &local);

	(void)data;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_repository_set_list_async:
 * @self: the repositories
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_repository_set_list() on a worker.
 */
void
ai_repository_set_list_async(
	AiRepositorySet *self,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	g_return_if_fail(AI_IS_REPOSITORY_SET(self));
	ai_vcs_run_async(self, ai_repository_set_list_async, do_list, NULL, NULL, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_repository_set_list_finish:
 * @self: the repositories
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiRepository) (nullable): them
 */
GList *
ai_repository_set_list_finish(AiRepositorySet *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_repository_set_list_async, result, error));
}

static gpointer
do_diff(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	SetJob *job = data;

	return ai_repository_set_diff(source, (AiDiffKind)job->number[0], job->text[0], cancellable, error);
}

/**
 * ai_repository_set_diff_async:
 * @self: the repositories
 * @kind: which diff
 * @argument: (nullable): what @kind needs
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_repository_set_diff() on a worker.
 */
void
ai_repository_set_diff_async(
	AiRepositorySet *self,
	AiDiffKind kind,
	const gchar *argument,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	SetJob *job;

	g_return_if_fail(AI_IS_REPOSITORY_SET(self));
	job = g_new0(SetJob, 1);
	job->number[0] = (guint)kind;
	job->text[0] = g_strdup(argument);
	ai_vcs_run_async(self, ai_repository_set_diff_async, do_diff, job, setjob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_repository_set_diff_finish:
 * @self: the repositories
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): one diff of all of them
 */
AiDiff *
ai_repository_set_diff_finish(AiRepositorySet *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_repository_set_diff_async, result, error);
}

static gpointer
do_capture(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	SetJob *job = data;
	GError *local = NULL;
	GList *list = ai_repository_set_capture(source, (AiCheckpointPhase)job->number[0], (gint)job->number[1], job->text[0], cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_repository_set_capture_async:
 * @self: the repositories
 * @phase: why
 * @turn: the turn it belongs to, or -1
 * @label: (nullable): a label to show
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_repository_set_capture() on a worker.
 */
void
ai_repository_set_capture_async(
	AiRepositorySet *self,
	AiCheckpointPhase phase,
	gint turn,
	const gchar *label,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	SetJob *job;

	g_return_if_fail(AI_IS_REPOSITORY_SET(self));
	job = g_new0(SetJob, 1);
	job->number[0] = (guint)phase;
	job->number[1] = (guint)turn;
	job->text[0] = g_strdup(label);
	ai_vcs_run_async(self, ai_repository_set_capture_async, do_capture, job, setjob_free, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_repository_set_capture_finish:
 * @self: the repositories
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiCheckpoint) (nullable): one for
 *   each
 */
GList *
ai_repository_set_capture_finish(AiRepositorySet *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_repository_set_capture_async, result, error));
}

static gpointer
do_plan_restore(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	SetJob *job = data;
	GError *local = NULL;
	GList *list = ai_repository_set_plan_restore(source, (gint)job->number[0], (AiCheckpointPhase)job->number[1], cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_repository_set_plan_restore_async:
 * @self: the repositories
 * @turn: a turn
 * @phase: before or after it
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_repository_set_plan_restore() on a worker.
 */
void
ai_repository_set_plan_restore_async(
	AiRepositorySet *self,
	gint turn,
	AiCheckpointPhase phase,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	SetJob *job;

	g_return_if_fail(AI_IS_REPOSITORY_SET(self));
	job = g_new0(SetJob, 1);
	job->number[0] = (guint)turn;
	job->number[1] = (guint)phase;
	ai_vcs_run_async(self, ai_repository_set_plan_restore_async, do_plan_restore, job, setjob_free, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_repository_set_plan_restore_finish:
 * @self: the repositories
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiCheckpointPlan) (nullable): one
 *   for each
 */
GList *
ai_repository_set_plan_restore_finish(AiRepositorySet *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_repository_set_plan_restore_async, result, error));
}

static gpointer
do_restore(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	SetJob *job = data;

	return ai_repository_set_restore(source, (AiCheckpointPlan *)job->object, (AiCheckpointRestoreFlags)job->number[0], cancellable, error);
}

/**
 * ai_repository_set_restore_async:
 * @self: the repositories
 * @plan: one of the plans
 * @flags: what the person agreed to
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_repository_set_restore() on a worker.
 */
void
ai_repository_set_restore_async(
	AiRepositorySet *self,
	AiCheckpointPlan *plan,
	AiCheckpointRestoreFlags flags,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	SetJob *job;

	g_return_if_fail(AI_IS_REPOSITORY_SET(self));
	job = g_new0(SetJob, 1);
	job->object = plan != NULL ? G_OBJECT(g_object_ref(plan)) : NULL;
	job->number[0] = (guint)flags;
	ai_vcs_run_async(self, ai_repository_set_restore_async, do_restore, job, setjob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_repository_set_restore_finish:
 * @self: the repositories
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): what was done
 */
AiCheckpointPlan *
ai_repository_set_restore_finish(AiRepositorySet *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_repository_set_restore_async, result, error);
}

static gpointer
do_create_worktrees(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	SetJob *job = data;
	GError *local = NULL;
	GList *list = ai_repository_set_create_worktrees(source, (AiWorktreeOptions *)job->object, cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_repository_set_create_worktrees_async:
 * @self: the repositories
 * @options: (nullable): what to make; do not change it until this is done
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_repository_set_create_worktrees() on a worker.
 */
void
ai_repository_set_create_worktrees_async(
	AiRepositorySet *self,
	AiWorktreeOptions *options,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	SetJob *job;

	g_return_if_fail(AI_IS_REPOSITORY_SET(self));
	job = g_new0(SetJob, 1);
	job->object = options != NULL ? G_OBJECT(g_object_ref(options)) : NULL;
	ai_vcs_run_async(self, ai_repository_set_create_worktrees_async, do_create_worktrees, job, setjob_free, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_repository_set_create_worktrees_finish:
 * @self: the repositories
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiWorktree) (nullable): one for
 *   each
 */
GList *
ai_repository_set_create_worktrees_finish(AiRepositorySet *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_repository_set_create_worktrees_async, result, error));
}
