/*
 * ai-worktrees.c - Linked worktrees for sessions and agents
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The layout ai-tui and ai-gui have always used: a worktree of
 * /src/project is /src/.ai-worktrees/project-<id>, on the branch ai/<id>.
 *
 * Who made one and for which session is written beside the worktree's own
 * git data, in <git dir>/ai-glib/worktree.json, so it goes away with the
 * worktree and never shows up in `git status`. Only a worktree that has
 * that record is ever cleaned up by itself.
 *
 * Removing one deletes files for good, so everything that would be lost is
 * looked for first: changes, untracked files, commits that are nowhere
 * else, a submodule's own work, a repository inside an ignored directory,
 * a merge half way, a session still in there.
 */

#include "vcs/ai-worktrees-private.h"
#include "vcs/ai-checkpoint-store.h"
#include "vcs/ai-vcs-snapshot-private.h"

#include "core/ai-json-util.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <unistd.h>

#define DAY_US (24 * 3600 * (gint64)G_USEC_PER_SEC)

/* ================================================================
 * AiWorktree
 * ================================================================ */

struct _AiWorktree
{
	GObject   parent_instance;
	gchar    *path;
	gchar    *branch;
	gchar    *head;
	gchar    *git_dir;
	gchar    *base;          /* commit it was made at */
	gchar    *base_name;     /* what that was called */
	gchar    *own_branch;    /* the one that was made with it */
	gchar    *session;
	gchar    *taken;         /* "<state> <head>" when its work is out */
	gint64    created;
	gint64    last_used;
	gboolean  main;
	gboolean  bare;
	gboolean  managed;
	gboolean  locked;
	gboolean  missing;
	gboolean  settled;
	gchar    *warning;
};
/**
 * AiWorktree:
 *
 * One worktree, as it was when it was listed.
 */
G_DEFINE_TYPE(AiWorktree, ai_worktree, G_TYPE_OBJECT)

static void
ai_worktree_finalize(GObject *object)
{
	AiWorktree *self = AI_WORKTREE(object);

	g_free(self->path);
	g_free(self->branch);
	g_free(self->head);
	g_free(self->git_dir);
	g_free(self->base);
	g_free(self->base_name);
	g_free(self->own_branch);
	g_free(self->session);
	g_free(self->taken);
	g_free(self->warning);
	G_OBJECT_CLASS(ai_worktree_parent_class)->finalize(object);
}

static void
ai_worktree_class_init(AiWorktreeClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_worktree_finalize;
}

static void
ai_worktree_init(AiWorktree *self)
{
	(void)self;
}

/**
 * ai_worktree_get_path:
 * @self: a worktree
 *
 * Returns: (transfer none) (type filename): its directory
 */
const gchar *
ai_worktree_get_path(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), NULL);
	return self->path;
}

/**
 * ai_worktree_get_branch:
 * @self: a worktree
 *
 * Returns: (transfer none) (nullable): its branch, or %NULL when HEAD is
 *   detached
 */
const gchar *
ai_worktree_get_branch(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), NULL);
	return self->branch;
}

/**
 * ai_worktree_get_head:
 * @self: a worktree
 *
 * Returns: (transfer none) (nullable): the commit that is checked out
 */
const gchar *
ai_worktree_get_head(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), NULL);
	return self->head;
}

/**
 * ai_worktree_get_base:
 * @self: a worktree
 *
 * Returns: (transfer none) (nullable): the commit it was made at, when
 *   ai-glib made it
 */
const gchar *
ai_worktree_get_base(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), NULL);
	return self->base;
}

/**
 * ai_worktree_get_session:
 * @self: a worktree
 *
 * Returns: (transfer none) (nullable): the session it belongs to
 */
const gchar *
ai_worktree_get_session(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), NULL);
	return self->session;
}

/**
 * ai_worktree_get_created:
 * @self: a worktree
 *
 * Returns: when it was made, in microseconds since 1970, or 0
 */
gint64
ai_worktree_get_created(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), 0);
	return self->created;
}

/**
 * ai_worktree_get_last_used:
 * @self: a worktree
 *
 * Returns: when it was last marked or its index last written, in
 *   microseconds since 1970, or 0
 */
gint64
ai_worktree_get_last_used(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), 0);
	return self->last_used;
}

/**
 * ai_worktree_get_is_main:
 * @self: a worktree
 *
 * Returns: whether it is the repository's own, which is never removed
 */
gboolean
ai_worktree_get_is_main(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), FALSE);
	return self->main;
}

/**
 * ai_worktree_get_is_managed:
 * @self: a worktree
 *
 * Returns: whether ai-glib made it and may clean it up
 */
gboolean
ai_worktree_get_is_managed(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), FALSE);
	return self->managed;
}

/**
 * ai_worktree_get_is_locked:
 * @self: a worktree
 *
 * Returns: whether somebody ran `git worktree lock` on it
 */
gboolean
ai_worktree_get_is_locked(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), FALSE);
	return self->locked;
}

/**
 * ai_worktree_get_is_missing:
 * @self: a worktree
 *
 * Returns: whether its directory is gone, so that only
 *   ai_worktrees_prune() has anything to do
 */
gboolean
ai_worktree_get_is_missing(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), FALSE);
	return self->missing;
}

/**
 * ai_worktree_get_is_settled:
 * @self: a worktree
 *
 * Returns: whether its session was marked settled
 */
gboolean
ai_worktree_get_is_settled(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), FALSE);
	return self->settled;
}

/**
 * ai_worktree_get_warning:
 * @self: a worktree from ai_worktrees_create()
 *
 * Returns: (transfer none) (nullable): what did not work although the
 *   worktree is usable, such as a submodule that could not be fetched
 */
const gchar *
ai_worktree_get_warning(AiWorktree *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE(self), NULL);
	return self->warning;
}

/* ================================================================
 * AiWorktreeCheck
 * ================================================================ */

struct _AiWorktreeCheck
{
	GObject      parent_instance;
	AiWorktree  *worktree;
	gchar       *reason;
	gchar       *unsaved;      /* what not even force may remove */
	gboolean     can_remove;
	gboolean     has_changes;
	gboolean     taken;
	gboolean     has_submodules;
	guint        unpushed;
	guint        ignored;
	gboolean     merged;
	gint         idle_days;
	gboolean     removed;
};
/**
 * AiWorktreeCheck:
 *
 * What removing a worktree would lose, or what became of it.
 */
G_DEFINE_TYPE(AiWorktreeCheck, ai_worktree_check, G_TYPE_OBJECT)

static void
ai_worktree_check_finalize(GObject *object)
{
	AiWorktreeCheck *self = AI_WORKTREE_CHECK(object);

	g_clear_object(&self->worktree);
	g_free(self->unsaved);
	g_free(self->reason);
	G_OBJECT_CLASS(ai_worktree_check_parent_class)->finalize(object);
}

static void
ai_worktree_check_class_init(AiWorktreeCheckClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_worktree_check_finalize;
}

static void
ai_worktree_check_init(AiWorktreeCheck *self)
{
	self->idle_days = -1;
}

/**
 * ai_worktree_check_get_worktree:
 * @self: a check
 *
 * Returns: (transfer none): what was looked at
 */
AiWorktree *
ai_worktree_check_get_worktree(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), NULL);
	return self->worktree;
}

/**
 * ai_worktree_check_get_can_remove:
 * @self: a check
 *
 * Returns: whether removing it loses nothing
 */
gboolean
ai_worktree_check_get_can_remove(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), FALSE);
	return self->can_remove;
}

/**
 * ai_worktree_check_get_reason:
 * @self: a check
 *
 * Returns: (transfer none) (nullable): why it is kept, or what a forced
 *   removal saved first
 */
const gchar *
ai_worktree_check_get_reason(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), NULL);
	return self->reason;
}

/**
 * ai_worktree_check_get_has_changes:
 * @self: a check
 *
 * Returns: whether anything in it is not committed
 */
gboolean
ai_worktree_check_get_has_changes(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), FALSE);
	return self->has_changes;
}

/**
 * ai_worktree_check_get_n_unpushed:
 * @self: a check
 *
 * Returns: how many of its commits are on no remote and no other branch
 */
guint
ai_worktree_check_get_n_unpushed(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), 0);
	return self->unpushed;
}

/**
 * ai_worktree_check_get_n_ignored:
 * @self: a check
 *
 * Returns: how many ignored files and directories go with it. They never
 *   keep a worktree, but a person who is asked should be told.
 */
guint
ai_worktree_check_get_n_ignored(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), 0);
	return self->ignored;
}

/**
 * ai_worktree_check_get_is_merged:
 * @self: a check
 *
 * Returns: whether it has commits and the main branch has them all, as
 *   they are or squashed into one
 */
gboolean
ai_worktree_check_get_is_merged(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), FALSE);
	return self->merged;
}

/**
 * ai_worktree_check_get_idle_days:
 * @self: a check
 *
 * Returns: whole days since it was last used, or -1 when that is not known
 */
gint
ai_worktree_check_get_idle_days(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), -1);
	return self->idle_days;
}

/**
 * ai_worktree_check_get_was_removed:
 * @self: a check
 *
 * Returns: whether it is gone now
 */
gboolean
ai_worktree_check_get_was_removed(AiWorktreeCheck *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_CHECK(self), FALSE);
	return self->removed;
}

/* ================================================================
 * AiWorktreeOptions
 * ================================================================ */

struct _AiWorktreeOptions
{
	GObject    parent_instance;
	gchar     *name;
	gchar     *base;
	gchar     *branch;
	gchar     *path;
	gchar     *session;
	gboolean   submodules;
	gchar    **sparse;
	gboolean   all_repositories;
	gboolean   run_scripts;
};
/**
 * AiWorktreeOptions:
 *
 * How a new worktree is to be made.
 */
G_DEFINE_TYPE(AiWorktreeOptions, ai_worktree_options, G_TYPE_OBJECT)

enum
{
	OPTION_0,
	OPTION_NAME,
	OPTION_BASE,
	OPTION_BRANCH,
	OPTION_PATH,
	OPTION_SESSION,
	OPTION_SUBMODULES,
	OPTION_SPARSE,
	OPTION_ALL_REPOSITORIES,
	OPTION_RUN_SCRIPTS,
	N_OPTIONS
};
static GParamSpec *option_properties[N_OPTIONS];

static void
ai_worktree_options_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiWorktreeOptions *self = AI_WORKTREE_OPTIONS(object);

	switch (id)
	{
		case OPTION_NAME: g_value_set_string(value, self->name); break;
		case OPTION_BASE: g_value_set_string(value, self->base); break;
		case OPTION_BRANCH: g_value_set_string(value, self->branch); break;
		case OPTION_PATH: g_value_set_string(value, self->path); break;
		case OPTION_SESSION: g_value_set_string(value, self->session); break;
		case OPTION_SUBMODULES: g_value_set_boolean(value, self->submodules); break;
		case OPTION_SPARSE: g_value_set_boxed(value, self->sparse); break;
		case OPTION_ALL_REPOSITORIES: g_value_set_boolean(value, self->all_repositories); break;
		case OPTION_RUN_SCRIPTS: g_value_set_boolean(value, self->run_scripts); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_worktree_options_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiWorktreeOptions *self = AI_WORKTREE_OPTIONS(object);

	switch (id)
	{
		case OPTION_NAME: g_free(self->name); self->name = g_value_dup_string(value); break;
		case OPTION_BASE: g_free(self->base); self->base = g_value_dup_string(value); break;
		case OPTION_BRANCH: g_free(self->branch); self->branch = g_value_dup_string(value); break;
		case OPTION_PATH: g_free(self->path); self->path = g_value_dup_string(value); break;
		case OPTION_SESSION: g_free(self->session); self->session = g_value_dup_string(value); break;
		case OPTION_SUBMODULES: self->submodules = g_value_get_boolean(value); break;
		case OPTION_SPARSE: g_strfreev(self->sparse); self->sparse = g_value_dup_boxed(value); break;
		case OPTION_ALL_REPOSITORIES: self->all_repositories = g_value_get_boolean(value); break;
		case OPTION_RUN_SCRIPTS: self->run_scripts = g_value_get_boolean(value); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_worktree_options_finalize(GObject *object)
{
	AiWorktreeOptions *self = AI_WORKTREE_OPTIONS(object);

	g_free(self->name);
	g_free(self->base);
	g_free(self->branch);
	g_free(self->path);
	g_free(self->session);
	g_strfreev(self->sparse);
	G_OBJECT_CLASS(ai_worktree_options_parent_class)->finalize(object);
}

static void
ai_worktree_options_class_init(AiWorktreeOptionsClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	const GParamFlags flags = G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS;

	object_class->get_property = ai_worktree_options_get_property;
	object_class->set_property = ai_worktree_options_set_property;
	object_class->finalize = ai_worktree_options_finalize;
	/**
	 * AiWorktreeOptions:name:
	 *
	 * The start of the directory's name; %NULL for the project's own.
	 */
	option_properties[OPTION_NAME] = g_param_spec_string("name", "Name", "Start of the directory name", NULL, flags);
	/**
	 * AiWorktreeOptions:base:
	 *
	 * A branch, tag or commit to start from; %NULL for what is checked out
	 * in the directory the worktree is made from.
	 */
	option_properties[OPTION_BASE] = g_param_spec_string("base", "Base", "What to start from", NULL, flags);
	/**
	 * AiWorktreeOptions:branch:
	 *
	 * A name for the new branch; %NULL for the prefix and an id.
	 */
	option_properties[OPTION_BRANCH] = g_param_spec_string("branch", "Branch", "Name of the new branch", NULL, flags);
	/**
	 * AiWorktreeOptions:path:
	 *
	 * Exactly where to make it; %NULL for the usual place.
	 */
	option_properties[OPTION_PATH] = g_param_spec_string("path", "Path", "Where to make it", NULL, flags);
	/**
	 * AiWorktreeOptions:session:
	 *
	 * The session it is for.
	 */
	option_properties[OPTION_SESSION] = g_param_spec_string("session", "Session", "Who it is for", NULL, flags);
	/**
	 * AiWorktreeOptions:submodules:
	 *
	 * Whether to check out submodules too, which may use the network.
	 */
	option_properties[OPTION_SUBMODULES] = g_param_spec_boolean("submodules", "Submodules",
	                                                            "Whether to check out submodules", FALSE, flags);
	/**
	 * AiWorktreeOptions:sparse:
	 *
	 * Directories, or patterns as in .gitignore, to check out; %NULL for
	 * everything. Git turns on per-worktree configuration for this.
	 */
	option_properties[OPTION_SPARSE] = g_param_spec_boxed("sparse", "Sparse", "What to check out", G_TYPE_STRV, flags);
	/**
	 * AiWorktreeOptions:all-repositories:
	 *
	 * For ai_project_worktree_create(): a worktree of every repository of
	 * the project (#AiRepositorySet) in one folder, on branches of the same
	 * name, and not only of the one the directory is in.
	 *
	 * Since: 0.33.0
	 */
	option_properties[OPTION_ALL_REPOSITORIES] = g_param_spec_boolean("all-repositories", "All repositories",
	                                                                  "Whether every repository gets one", FALSE, flags);
	/**
	 * AiWorktreeOptions:run-scripts:
	 *
	 * For ai_project_worktree_create(): whether to run the project's
	 * approved scripts that prepare a new worktree.
	 *
	 * Since: 0.33.0
	 */
	option_properties[OPTION_RUN_SCRIPTS] = g_param_spec_boolean("run-scripts", "Run scripts",
	                                                             "Whether to prepare it", TRUE, flags);
	g_object_class_install_properties(object_class, N_OPTIONS, option_properties);
}

static void
ai_worktree_options_init(AiWorktreeOptions *self)
{
	self->run_scripts = TRUE;
}

/**
 * ai_worktree_options_new:
 *
 * Returns: (transfer full): options that leave everything at its default
 */
AiWorktreeOptions *
ai_worktree_options_new(void)
{
	return g_object_new(AI_TYPE_WORKTREE_OPTIONS, NULL);
}

/**
 * ai_worktree_options_copy:
 * @from: (nullable): options, or %NULL for the defaults
 *
 * Returns: (transfer full): a copy
 *
 * Since: 0.33.0
 */
AiWorktreeOptions *
ai_worktree_options_copy(AiWorktreeOptions *from)
{
	AiWorktreeOptions *self = ai_worktree_options_new();

	if (from != NULL)
	{
		self->name = g_strdup(from->name);
		self->base = g_strdup(from->base);
		self->branch = g_strdup(from->branch);
		self->path = g_strdup(from->path);
		self->session = g_strdup(from->session);
		self->submodules = from->submodules;
		self->sparse = g_strdupv(from->sparse);
		self->all_repositories = from->all_repositories;
		self->run_scripts = from->run_scripts;
	}
	return self;
}

/* ================================================================
 * AiWorktrees
 * ================================================================ */

/* Everything is set once, so a worker may read it. */
struct _AiWorktrees
{
	GObject  parent_instance;
	gchar   *directory;
	gchar   *root;
	gchar   *branch_prefix;
	gchar   *registry;
	guint    idle_days;
};
/**
 * AiWorktrees:
 *
 * Makes, lists, checks and removes a repository's linked worktrees.
 */
G_DEFINE_TYPE(AiWorktrees, ai_worktrees, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_DIRECTORY,
	PROP_ROOT,
	PROP_BRANCH_PREFIX,
	PROP_REGISTRY,
	PROP_IDLE_DAYS,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

static void
ai_worktrees_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiWorktrees *self = AI_WORKTREES(object);

	switch (id)
	{
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_ROOT: g_value_set_string(value, self->root); break;
		case PROP_BRANCH_PREFIX: g_value_set_string(value, self->branch_prefix); break;
		case PROP_REGISTRY: g_value_set_string(value, self->registry); break;
		case PROP_IDLE_DAYS: g_value_set_uint(value, self->idle_days); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_worktrees_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiWorktrees *self = AI_WORKTREES(object);

	switch (id)
	{
		case PROP_DIRECTORY: self->directory = g_value_dup_string(value); break;
		case PROP_ROOT: self->root = g_value_dup_string(value); break;
		case PROP_BRANCH_PREFIX: self->branch_prefix = g_value_dup_string(value); break;
		case PROP_REGISTRY: self->registry = g_value_dup_string(value); break;
		case PROP_IDLE_DAYS: self->idle_days = g_value_get_uint(value); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_worktrees_finalize(GObject *object)
{
	AiWorktrees *self = AI_WORKTREES(object);

	g_free(self->directory);
	g_free(self->root);
	g_free(self->branch_prefix);
	g_free(self->registry);
	G_OBJECT_CLASS(ai_worktrees_parent_class)->finalize(object);
}

static void
ai_worktrees_class_init(AiWorktreesClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	const GParamFlags flags = G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS;

	object_class->get_property = ai_worktrees_get_property;
	object_class->set_property = ai_worktrees_set_property;
	object_class->finalize = ai_worktrees_finalize;
	/**
	 * AiWorktrees:directory:
	 *
	 * Any directory of any worktree of the repository.
	 */
	properties[PROP_DIRECTORY] = g_param_spec_string("directory", "Directory", "A directory of the repository",
	                                                 NULL, flags);
	/**
	 * AiWorktrees:root:
	 *
	 * Where new ones go; %NULL for .ai-worktrees beside the repository.
	 */
	properties[PROP_ROOT] = g_param_spec_string("root", "Root", "Where new worktrees go", NULL, flags);
	/**
	 * AiWorktrees:branch-prefix:
	 *
	 * How a new branch's name starts.
	 */
	properties[PROP_BRANCH_PREFIX] = g_param_spec_string("branch-prefix", "Branch prefix", "Start of a branch name",
	                                                     "ai/", flags);
	/**
	 * AiWorktrees:registry:
	 *
	 * Where #AiWorkSession records are, to see which worktrees are in use;
	 * %NULL for the default.
	 */
	properties[PROP_REGISTRY] = g_param_spec_string("registry", "Registry", "Session registry directory", NULL, flags);
	/**
	 * AiWorktrees:idle-days:
	 *
	 * How long a worktree is unused before %AI_WORKTREE_POLICY_IDLE applies.
	 */
	properties[PROP_IDLE_DAYS] = g_param_spec_uint("idle-days", "Idle days", "Days before a worktree is idle",
	                                               0, 36500, 14, flags);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_worktrees_init(AiWorktrees *self)
{
	(void)self;
}

/**
 * ai_worktrees_new:
 * @directory: (type filename): a directory of a git repository
 *
 * Returns: (transfer full): its worktrees
 */
AiWorktrees *
ai_worktrees_new(const gchar *directory)
{
	g_return_val_if_fail(directory != NULL, NULL);
	return g_object_new(AI_TYPE_WORKTREES, "directory", directory, NULL);
}

/* ---- the record --------------------------------------------------------- */

static gchar *
record_path(const gchar *git_dir)
{
	return g_build_filename(git_dir, "ai-glib", "worktree.json", NULL);
}

static void
record_read(AiWorktree *worktree)
{
	g_autofree gchar *path = record_path(worktree->git_dir);
	g_autoptr(GBytes) bytes = ai_vcs_read_regular(AT_FDCWD, path, 1024 * 1024, NULL);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *index = g_build_filename(worktree->git_dir, "index", NULL);
	g_autofree gchar *text = NULL;
	JsonObject *object;
	GStatBuf st;

	if (g_stat(index, &st) == 0)
		worktree->last_used = (gint64)st.st_mtime * G_USEC_PER_SEC;
	if (bytes == NULL)
		return;
	text = ai_vcs_bytes_text(bytes);
	if (!json_parser_load_from_data(parser, text, -1, NULL) || (object = ai_json_root_object(parser)) == NULL ||
	    ai_json_get_int(object, "version", 0) != 1)
		return;
	worktree->managed = TRUE;
	worktree->session = g_strdup(ai_json_get_string(object, "session", NULL));
	worktree->base = g_strdup(ai_json_get_string(object, "base", NULL));
	if (!ai_vcs_oid_is_valid(worktree->base))
		g_clear_pointer(&worktree->base, g_free);
	worktree->base_name = ai_vcs_unescape_path(ai_json_get_string(object, "base-name", NULL));
	worktree->own_branch = ai_vcs_unescape_path(ai_json_get_string(object, "branch", NULL));
	worktree->taken = g_strdup(ai_json_get_string(object, "taken", NULL));
	worktree->created = ai_json_get_int(object, "created", 0);
	worktree->last_used = MAX(worktree->last_used, ai_json_get_int(object, "used", 0));
	worktree->settled = ai_json_get_boolean(object, "settled", FALSE);
}

static gboolean
record_write(AiWorktree *worktree, GError **error)
{
	g_autofree gchar *path = record_path(worktree->git_dir);
	g_autofree gchar *directory = g_path_get_dirname(path);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "version");
	json_builder_add_int_value(builder, 1);
	if (worktree->session != NULL)
	{
		g_autofree gchar *session = g_utf8_make_valid(worktree->session, -1);

		json_builder_set_member_name(builder, "session");
		json_builder_add_string_value(builder, session);
	}
	if (worktree->base != NULL)
	{
		json_builder_set_member_name(builder, "base");
		json_builder_add_string_value(builder, worktree->base);
	}
	if (worktree->base_name != NULL)
	{
		g_autofree gchar *name = ai_vcs_escape_path(worktree->base_name);

		json_builder_set_member_name(builder, "base-name");
		json_builder_add_string_value(builder, name);
	}
	if (worktree->own_branch != NULL)
	{
		g_autofree gchar *name = ai_vcs_escape_path(worktree->own_branch);

		json_builder_set_member_name(builder, "branch");
		json_builder_add_string_value(builder, name);
	}
	if (worktree->taken != NULL)
	{
		json_builder_set_member_name(builder, "taken");
		json_builder_add_string_value(builder, worktree->taken);
	}
	json_builder_set_member_name(builder, "created");
	json_builder_add_int_value(builder, worktree->created);
	json_builder_set_member_name(builder, "used");
	json_builder_add_int_value(builder, worktree->last_used);
	json_builder_set_member_name(builder, "settled");
	json_builder_add_boolean_value(builder, worktree->settled);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	text = json_generator_to_data(generator, NULL);
	if (g_mkdir_with_parents(directory, 0700) != 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot create %s", directory);
		return FALSE;
	}
	return g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

/* ---- listing --------------------------------------------------------------- */

/* A directory to run git in when the given one may be a bare repository. */
static gchar *
git_directory(AiWorktrees *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(GError) local = NULL;
	g_autofree gchar *common = NULL;

	if (!g_file_test(self->directory, G_FILE_TEST_IS_DIR))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not a directory", self->directory);
		return NULL;
	}
	common = ai_vcs_git_line(self->directory, cancellable, &local, "rev-parse", "--git-common-dir", NULL);
	if (common == NULL)
	{
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_FAILED))
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not in a git repository", self->directory);
		else
			g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}
	return g_strdup(self->directory);
}

static GPtrArray *
list_worktrees(AiWorktrees *self, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = { "worktree", "list", "--porcelain", "-z", NULL };
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
	g_autofree gchar *directory = git_directory(self, cancellable, error);
	g_autoptr(GPtrArray) lines = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	AiWorktree *current = NULL;
	guint i;

	if (directory == NULL)
		return NULL;
	run.cwd = directory;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	lines = ai_vcs_split_nul(out.data);
	for (i = 0; i < lines->len; i++)
	{
		const gchar *line = g_ptr_array_index(lines, i);

		if (g_str_has_prefix(line, "worktree "))
		{
			current = g_object_new(AI_TYPE_WORKTREE, NULL);
			current->path = g_strdup(line + strlen("worktree "));
			current->main = items->len == 0;
			g_ptr_array_add(items, current);
		}
		else if (current == NULL)
			continue;
		else if (g_str_has_prefix(line, "HEAD "))
		{
			/* All zeros is a branch without a commit. */
			if (strspn(line + 5, "0") != strlen(line + 5))
				current->head = g_strdup(line + 5);
		}
		else if (g_str_has_prefix(line, "branch refs/heads/"))
			current->branch = g_strdup(line + strlen("branch refs/heads/"));
		else if (g_str_equal(line, "bare"))
			current->bare = TRUE;
		else if (g_str_has_prefix(line, "locked"))
			current->locked = TRUE;
	}
	for (i = 0; i < items->len; i++)
	{
		current = g_ptr_array_index(items, i);
		current->missing = !g_file_test(current->path, G_FILE_TEST_IS_DIR);
		if (current->missing || current->bare)
			continue;
		current->git_dir = ai_vcs_git_line(current->path, cancellable, NULL, "rev-parse", "--absolute-git-dir", NULL);
		if (current->git_dir == NULL)
			current->missing = TRUE;
		else if (!current->main)
			record_read(current);
	}
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	return g_steal_pointer(&items);
}

static AiWorktree *
find_worktree(GPtrArray *items, const gchar *path, GError **error)
{
	g_autofree gchar *root = g_file_test(path, G_FILE_TEST_IS_DIR) ? ai_vcs_find_root(path) : NULL;
	guint i;

	for (i = 0; i < items->len; i++)
	{
		AiWorktree *item = g_ptr_array_index(items, i);

		if (g_str_equal(item->path, path) || g_strcmp0(item->path, root) == 0)
			return item;
	}
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not a worktree of this repository", path);
	return NULL;
}

/**
 * ai_worktrees_list:
 * @self: the worktrees
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: (transfer full) (element-type AiWorktree) (nullable): every
 *   worktree, the repository's own first
 */
GList *
ai_worktrees_list(AiWorktrees *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) items = NULL;
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_WORKTREES(self), NULL);
	items = list_worktrees(self, cancellable, error);
	for (i = items != NULL ? items->len : 0; i > 0; i--)
		list = g_list_prepend(list, g_object_ref(g_ptr_array_index(items, i - 1)));
	return list;
}

AiWorktree *
ai_worktrees_find_for_session(AiWorktrees *self, const gchar *session, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) items = list_worktrees(self, cancellable, error);
	AiWorktree *found = NULL;
	guint i;

	for (i = 0; items != NULL && i < items->len; i++)
	{
		AiWorktree *item = g_ptr_array_index(items, i);

		if (item->managed && !item->missing && g_strcmp0(item->session, session) == 0 &&
		    (found == NULL || item->created > found->created))
			found = item;
	}
	return found != NULL ? g_object_ref(found) : NULL;
}

gboolean
ai_worktree_set_taken(AiWorktree *self, const gchar *state, const gchar *head, GError **error)
{
	g_free(self->taken);
	self->taken = g_strdup_printf("%s %s", state, head != NULL ? head : "");
	return record_write(self, error);
}

/* ---- making one -------------------------------------------------------------- */

/* A start of a file name out of anything. */
static gchar *
clean_name(const gchar *name)
{
	g_autofree gchar *text = g_strndup(name, 100);
	gchar *p;

	for (p = text; *p != '\0'; p++)
		if (*p == '/' || (guchar)*p < 32)
			*p = '-';
	while (*text == '.' || *text == '-')
		memmove(text, text + 1, strlen(text));
	return *text != '\0' ? g_steal_pointer(&text) : g_strdup("worktree");
}

static gboolean
set_sparse(const gchar *path, gchar **patterns, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = { "sparse-checkout", "set", "--cone", "--stdin", NULL };
	const gchar *checkout[] = { "reset", "-q", "--hard", NULL };
	g_autoptr(GString) text = g_string_new(NULL);
	g_autoptr(GBytes) input = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	gsize i;

	for (i = 0; patterns[i] != NULL; i++)
	{
		if (strchr(patterns[i], '\n') != NULL)
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A pattern is one line");
			return FALSE;
		}
		/* Cone mode takes directories only. */
		if (strpbrk(patterns[i], "*?[!\\") != NULL || *patterns[i] == '/')
			args[2] = "--no-cone";
		g_string_append_printf(text, "%s\n", patterns[i]);
	}
	input = g_bytes_new(text->str, text->len);
	run.cwd = path;
	run.input = input;
	run.timeout_ms = AI_VCS_NETWORK_TIMEOUT_MS;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return FALSE;
	/* The worktree was made empty a moment ago: there is nothing in it for
	 * a hard reset to lose, and this is its first checkout. */
	run.input = NULL;
	return ai_vcs_git(&run, checkout, cancellable, &out, error);
}

/* Undoes a creation that failed half way. The directory and the branch must
 * be ones that create() made itself, and not found. */
static void
abandon(const gchar *directory, const gchar *path, const gchar *branch, const gchar *commit)
{
	g_autofree gchar *ref = g_strconcat("refs/heads/", branch, NULL);

	ai_vcs_git_ok(directory, NULL, "worktree", "remove", "--force", "--force", path, NULL);
	/* Git never got as far as calling it a worktree. */
	g_rmdir(path);
	ai_vcs_git_ok(directory, NULL, "update-ref", "-d", ref, commit, NULL);
}

static AiWorktree *
create(AiWorktrees *self, AiWorktreeOptions *options, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) items = list_worktrees(self, cancellable, error);
	g_autoptr(AiWorktree) made = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GError) local = NULL;
	g_autofree gchar *uuid = g_uuid_string_random();
	g_autofree gchar *commit = NULL;
	g_autofree gchar *spec = NULL;
	g_autofree gchar *branch = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *parent = NULL;
	g_autofree gchar *ref = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	const gchar *main_path;
	gboolean sparse = options->sparse != NULL && options->sparse[0] != NULL;

	if (items == NULL)
		return NULL;
	main_path = ((AiWorktree *)g_ptr_array_index(items, 0))->path;

	spec = g_strconcat(options->base != NULL ? options->base : "HEAD", "^{commit}", NULL);
	commit = ai_vcs_git_line(self->directory, cancellable, NULL, "rev-parse", "--verify", "--quiet",
	                         "--end-of-options", spec, NULL);
	if (commit == NULL)
	{
		if (!g_cancellable_set_error_if_cancelled(cancellable, error))
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
			            options->base != NULL ? "There is no commit called %s to start from"
			                                  : "The repository has no commit to start from%s",
			            options->base != NULL ? options->base : "");
		return NULL;
	}
	branch = options->branch != NULL ? g_strdup(options->branch) : g_strconcat(self->branch_prefix, uuid, NULL);
	ref = g_strconcat("refs/heads/", branch, NULL);
	if (*branch == '-' || !ai_vcs_git_ok(self->directory, cancellable, "check-ref-format", ref, NULL))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "%s is not a valid branch name", branch);
		return NULL;
	}
	if (ai_vcs_git_ok(self->directory, cancellable, "rev-parse", "--verify", "--quiet", ref, NULL))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "The branch %s already exists", branch);
		return NULL;
	}
	if (options->path != NULL)
		path = g_canonicalize_filename(options->path, self->directory);
	else
	{
		g_autofree gchar *project = g_path_get_basename(main_path);
		g_autofree gchar *name = clean_name(options->name != NULL ? options->name : project);
		g_autofree gchar *leaf = g_strdup_printf("%s-%s", name, uuid);
		g_autofree gchar *beside = g_path_get_dirname(main_path);
		g_autofree gchar *root = self->root != NULL ? g_canonicalize_filename(self->root, main_path)
			: g_build_filename(beside, ".ai-worktrees", NULL);

		path = g_build_filename(root, leaf, NULL);
	}
	parent = g_path_get_dirname(path);
	if (g_mkdir_with_parents(parent, 0700) != 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot create %s: %s", parent, g_strerror(errno));
		return NULL;
	}
	/* The directory and the branch are made here, each in a step that fails
	 * when it is there already. Then both are known to be ours, and undoing
	 * a failure cannot take away what another process made meanwhile. */
	if (g_mkdir(path, 0777) != 0)
	{
		gint saved = errno;

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved), saved == EEXIST ? "%s already exists" :
		            "Cannot create %s", path);
		return NULL;
	}
	if (!ai_vcs_git_ok(self->directory, cancellable, "update-ref", ref, commit, "", NULL))
	{
		g_rmdir(path);
		if (!g_cancellable_set_error_if_cancelled(cancellable, error))
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "The branch %s cannot be made; it may exist by now", branch);
		return NULL;
	}

	g_ptr_array_add(argv, (gpointer)"worktree");
	g_ptr_array_add(argv, (gpointer)"add");
	if (sparse)
		g_ptr_array_add(argv, (gpointer)"--no-checkout");
	g_ptr_array_add(argv, path);
	g_ptr_array_add(argv, branch);
	g_ptr_array_add(argv, NULL);
	run.cwd = self->directory;
	run.timeout_ms = AI_VCS_NETWORK_TIMEOUT_MS; /* a large checkout */
	run.flags = AI_VCS_RUN_HOOKS;               /* post-checkout is the user's own */
	if (!ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, &local))
	{
		abandon(self->directory, path, branch, commit);
		g_propagate_prefixed_error(error, g_steal_pointer(&local), "Git could not create a worktree: ");
		return NULL;
	}
	made = g_object_new(AI_TYPE_WORKTREE, NULL);
	made->path = g_strdup(path);
	made->branch = g_strdup(branch);
	made->own_branch = g_strdup(branch);
	made->head = g_strdup(commit);
	made->base = g_strdup(commit);
	made->base_name = options->base != NULL ? g_strdup(options->base) :
		ai_vcs_git_line(self->directory, NULL, NULL, "symbolic-ref", "--quiet", "--short", "HEAD", NULL);
	made->session = g_strdup(options->session);
	made->created = made->last_used = g_get_real_time();
	made->managed = TRUE;
	made->git_dir = ai_vcs_git_line(path, cancellable, error, "rev-parse", "--absolute-git-dir", NULL);
	if (made->git_dir == NULL || !record_write(made, error) ||
	    (sparse && !set_sparse(path, options->sparse, cancellable, error)))
	{
		abandon(self->directory, path, branch, commit);
		return NULL;
	}
	if (options->submodules)
	{
		const gchar *update[] = { "submodule", "update", "--init", "--recursive", NULL };

		run.cwd = path;
		run.flags = AI_VCS_RUN_DEFAULT;
		if (!ai_vcs_git(&run, update, cancellable, &out, &local))
			made->warning = g_strdup_printf("Submodules were not checked out: %s", local->message);
	}
	return g_steal_pointer(&made);
}

/**
 * ai_worktrees_create:
 * @self: the worktrees
 * @options: (nullable): what to make, or %NULL for the defaults
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Makes a worktree on a branch of its own, at a commit: what is not
 * committed stays where it is. On an error nothing is left behind. This is
 * the bare worktree: to start work in one, call
 * ai_project_worktree_create(), which also prepares it. Blocks.
 *
 * Returns: (transfer full) (nullable): the worktree
 */
AiWorktree *
ai_worktrees_create(AiWorktrees *self, AiWorktreeOptions *options, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiWorktreeOptions) copy = NULL;

	g_return_val_if_fail(AI_IS_WORKTREES(self), NULL);
	g_return_val_if_fail(options == NULL || AI_IS_WORKTREE_OPTIONS(options), NULL);
	copy = ai_worktree_options_copy(options);
	return create(self, copy, cancellable, error);
}

/* ---- looking before removing ---------------------------------------------------- */

static void
add_reason(AiWorktreeCheck *check, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

static void
add_reason(AiWorktreeCheck *check, const gchar *format, ...)
{
	g_autofree gchar *text = NULL;
	gchar *joined;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	joined = check->reason != NULL ? g_strconcat(check->reason, "; ", text, NULL) : g_strdup(text);
	g_free(check->reason);
	check->reason = joined;
	check->can_remove = FALSE;
}

/* Why not even force removes it: this cannot be saved first. */
static void
add_unsaved(AiWorktreeCheck *check, const gchar *text)
{
	add_reason(check, "%s", text);
	if (check->unsaved == NULL)
		check->unsaved = g_strdup(text);
}

/*
 * Commits of @tip that nothing else would keep: on no remote, no tag, no
 * other local branch, and not there before the worktree was. -1 when that
 * could not be found out.
 */
static gint
count_unpushed(const gchar *path, const gchar *tip, const gchar *branch, const gchar *base, GCancellable *cancellable)
{
	g_autofree gchar *exclude = g_strdup_printf("--exclude=%s", branch != NULL ? branch : "");
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_auto(AiVcsOutput) out = { 0 };
	g_autofree gchar *text = NULL;
	AiVcsRun run = { 0 };

	g_ptr_array_add(argv, (gpointer)"rev-list");
	g_ptr_array_add(argv, (gpointer)"--count");
	g_ptr_array_add(argv, (gpointer)tip);
	g_ptr_array_add(argv, (gpointer)"--not");
	g_ptr_array_add(argv, (gpointer)"--remotes");
	g_ptr_array_add(argv, (gpointer)"--tags");
	if (branch != NULL)
		g_ptr_array_add(argv, exclude);
	g_ptr_array_add(argv, (gpointer)"--branches");
	if (base != NULL && ai_vcs_git_ok(path, cancellable, "cat-file", "-e", base, NULL))
		g_ptr_array_add(argv, (gpointer)base);
	g_ptr_array_add(argv, NULL);
	run.cwd = path;
	if (!ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, NULL))
		return -1;
	text = ai_vcs_bytes_text(out.data);
	return (gint)g_ascii_strtoll(text, NULL, 10);
}

/*
 * Whether @base has everything HEAD adds to it, even squashed into one
 * commit: a commit made of the whole branch is compared by its patch.
 */
static gboolean
is_merged_into(const gchar *path, const gchar *base, GCancellable *cancellable)
{
	static const gchar *const identity[] = {
		"GIT_AUTHOR_NAME=ai-glib", "GIT_AUTHOR_EMAIL=ai-glib@localhost",
		"GIT_COMMITTER_NAME=ai-glib", "GIT_COMMITTER_EMAIL=ai-glib@localhost", NULL
	};
	const gchar *commit_tree[] = { "commit-tree", "-m", "squashed", "-p", NULL, "HEAD^{tree}", NULL };
	g_autofree gchar *fork = NULL;
	g_autofree gchar *squashed = NULL;
	g_autofree gchar *cherry = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };

	if (ai_vcs_git_ok(path, cancellable, "merge-base", "--is-ancestor", "HEAD", base, NULL))
		return TRUE;
	fork = ai_vcs_git_line(path, cancellable, NULL, "merge-base", base, "HEAD", NULL);
	if (fork == NULL)
		return FALSE;
	commit_tree[4] = fork;
	run.cwd = path;
	run.env = identity;
	if (!ai_vcs_git(&run, commit_tree, cancellable, &out, NULL))
		return FALSE;
	squashed = ai_vcs_bytes_text(out.data);
	g_strstrip(squashed);
	cherry = ai_vcs_git_line(path, cancellable, NULL, "cherry", base, squashed, NULL);
	return cherry != NULL && *cherry == '-';
}

/*
 * A submodule's repository lives in the worktree's git directory and is
 * deleted with it: its commits need a remote of their own.
 */
static void
check_submodules(AiWorktreeCheck *check, const gchar *path, gboolean top, GCancellable *cancellable)
{
	const gchar *args[] = { "ls-files", "-s", "-v", "-z", NULL };
	g_autoptr(GPtrArray) lines = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	gboolean hidden = FALSE;
	guint i;

	run.cwd = path;
	if (!ai_vcs_git(&run, args, cancellable, &out, NULL))
	{
		add_reason(check, "its files could not be listed");
		return;
	}
	lines = ai_vcs_split_nul(out.data);
	for (i = 0; i < lines->len; i++)
	{
		const gchar *line = g_ptr_array_index(lines, i);
		const gchar *tab = strchr(line, '\t');
		g_autofree gchar *text = NULL;
		g_autofree gchar *module = NULL;
		g_autofree gchar *dot = NULL;
		g_autofree gchar *count = NULL;
		g_autofree gchar *status = NULL;
		g_autofree gchar *shown = NULL;

		if (tab == NULL || tab - line < 10)
			continue;
		module = g_build_filename(path, tab + 1, NULL);
		/* Somebody told git not to look at this file, so git said nothing
		 * about it. Whether it changed is not known. A sparse checkout
		 * marks the files that are not there, and those are no question. */
		if (!hidden && (g_ascii_islower(line[0]) || line[0] == 'S') &&
		    (g_file_test(module, G_FILE_TEST_EXISTS) || g_file_test(module, G_FILE_TEST_IS_SYMLINK)))
		{
			hidden = TRUE;
			if (top)
			{
				check->has_changes = TRUE;
				add_reason(check, "it has files marked assume-unchanged or skip-worktree, whose changes git does not report");
			}
			else
				add_unsaved(check, "a submodule has files marked assume-unchanged or skip-worktree");
		}
		if (!g_str_has_prefix(line + 2, "160000 "))
			continue;
		dot = g_build_filename(module, ".git", NULL);
		if (!g_file_test(dot, G_FILE_TEST_EXISTS))
			continue;
		check->has_submodules = TRUE;
		shown = ai_vcs_display_path(tab + 1);
		status = ai_vcs_git_line(module, cancellable, NULL, "status", "--porcelain", "--untracked-files=normal", NULL);
		count = ai_vcs_git_line(module, cancellable, NULL, "rev-list", "--count", "HEAD", "--branches", "--not",
		                        "--remotes", NULL);
		if (status == NULL || *status != '\0')
		{
			check->has_changes = TRUE;
			text = g_strdup_printf("the submodule %s has uncommitted changes", shown);
			add_unsaved(check, text);
		}
		if (count == NULL || !g_str_equal(count, "0"))
		{
			g_free(text);
			text = g_strdup_printf("the submodule %s has commits that were not pushed", shown);
			add_unsaved(check, text);
		}
		check_submodules(check, module, FALSE, cancellable);
	}
}

/*
 * Ignored files are mostly made by programs and can be made again. These
 * names are of files that people write: settings of this machine and keys.
 */
static gboolean
is_written_by_hand(const gchar *name)
{
	static const gchar *const patterns[] = {
		".env", ".env.*", "*.env", ".envrc", "*.local", "*.local.*", "*.pem", "*.key", "*.p12", "*.pfx",
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(patterns); i++)
		if (g_pattern_match_simple(patterns[i], name))
			return TRUE;
	return FALSE;
}

/* Whether the main worktree has the same file at the same place. */
static gboolean
is_copy_of_main(const gchar *main_path, const gchar *path, const gchar *name)
{
	g_autofree gchar *own = g_build_filename(path, name, NULL);
	g_autofree gchar *other = main_path != NULL ? g_build_filename(main_path, name, NULL) : NULL;
	g_autofree gchar *own_hash = NULL;
	g_autofree gchar *other_hash = NULL;
	struct stat st;

	/* A link holds nothing itself. */
	if (g_file_test(own, G_FILE_TEST_IS_SYMLINK))
		return TRUE;
	own_hash = ai_vcs_hash_at(AT_FDCWD, own, TRUE, &st);
	other_hash = other != NULL ? ai_vcs_hash_at(AT_FDCWD, other, TRUE, &st) : NULL;
	return own_hash != NULL && g_strcmp0(own_hash, other_hash) == 0;
}

static void
check_ignored(AiWorktreeCheck *check, const gchar *main_path, const gchar *path, GCancellable *cancellable)
{
	const gchar *args[] = { "ls-files", "-z", "-o", "-i", "--exclude-standard", "--directory", NULL };
	g_autoptr(GPtrArray) items = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	guint i;

	run.cwd = path;
	if (!ai_vcs_git(&run, args, cancellable, &out, NULL))
	{
		add_reason(check, "its ignored files could not be listed");
		return;
	}
	items = ai_vcs_split_nul(out.data);
	check->ignored = items->len;
	for (i = 0; i < items->len; i++)
	{
		g_autofree gchar *dot = g_build_filename(path, g_ptr_array_index(items, i), ".git", NULL);

		if (g_str_has_suffix(g_ptr_array_index(items, i), "/") && g_file_test(dot, G_FILE_TEST_EXISTS))
		{
			g_autofree gchar *shown = ai_vcs_display_path(g_ptr_array_index(items, i));

			g_autofree gchar *text = g_strdup_printf("%s is a repository of its own", shown);

			add_unsaved(check, text);
		}
		else if (!g_str_has_suffix(g_ptr_array_index(items, i), "/"))
		{
			g_autofree gchar *leaf = g_path_get_basename(g_ptr_array_index(items, i));
			g_autofree gchar *shown = NULL;

			if (!is_written_by_hand(leaf) || is_copy_of_main(main_path, path, g_ptr_array_index(items, i)))
				continue;
			shown = ai_vcs_display_path(g_ptr_array_index(items, i));
			add_reason(check, "%s is ignored and is nowhere else", shown);
		}
	}
}

static void
check_operations(AiWorktreeCheck *check, const gchar *git_dir)
{
	static const gchar *const marks[][2] = {
		{ "MERGE_HEAD", "a merge" }, { "CHERRY_PICK_HEAD", "a cherry-pick" }, { "REVERT_HEAD", "a revert" },
		{ "rebase-merge", "a rebase" }, { "rebase-apply", "a rebase" }, { "BISECT_LOG", "a bisect" },
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(marks); i++)
	{
		g_autofree gchar *path = g_build_filename(git_dir, marks[i][0], NULL);

		if (g_file_test(path, G_FILE_TEST_EXISTS))
		{
			add_reason(check, "%s is in progress", marks[i][1]);
			return;
		}
	}
}

static gboolean
contains_path(const gchar *root, const gchar *path)
{
	gsize length = strlen(root);

	return strncmp(root, path, length) == 0 && (path[length] == '\0' || path[length] == '/');
}

/* Whether what is in it now is what was taken out of it. */
static gboolean
is_taken(AiWorktree *worktree, GCancellable *cancellable)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(AiVcsSnapshot) snapshot = NULL;
	g_autofree gchar *now = NULL;
	gint lock;

	if (worktree->taken == NULL)
		return FALSE;
	repo = ai_vcs_repo_open(worktree->path, cancellable, NULL);
	if (repo == NULL || (lock = ai_vcs_repo_lock(repo, cancellable, NULL)) < 0)
		return FALSE;
	snapshot = ai_vcs_snapshot_take(repo, &ai_vcs_default_limits, cancellable, NULL);
	ai_vcs_unlock(lock);
	if (snapshot == NULL || snapshot->skipped->len > 0)
		return FALSE;
	now = g_strdup_printf("%s %s", snapshot->files_tree, worktree->head != NULL ? worktree->head : "");
	return g_str_equal(now, worktree->taken);
}

static AiWorktreeCheck *
check_worktree(AiWorktrees *self, AiWorktree *worktree, const gchar *main_path, GCancellable *cancellable,
               GError **error)
{
	g_autoptr(AiWorktreeCheck) check = g_object_new(AI_TYPE_WORKTREE_CHECK, NULL);
	g_autoptr(GPtrArray) sessions = NULL;
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *here = g_get_current_dir();
	gint unpushed;

	check->worktree = g_object_ref(worktree);
	check->can_remove = TRUE;
	if (worktree->last_used > 0)
		check->idle_days = (gint)(MAX(g_get_real_time() - worktree->last_used, 0) / DAY_US);
	if (worktree->main)
	{
		add_reason(check, "it is the repository's own worktree");
		return g_steal_pointer(&check);
	}
	if (worktree->missing)
	{
		add_reason(check, "its directory is gone; prune it instead");
		return g_steal_pointer(&check);
	}
	if (worktree->locked)
		add_reason(check, "it is locked");
	/* Git would empty what the link points to and then fail. */
	if (g_file_test(worktree->path, G_FILE_TEST_IS_SYMLINK))
		add_unsaved(check, "its path is a symlink by now");
	repo = ai_vcs_repo_open(worktree->path, cancellable, NULL);
	if (contains_path(repo != NULL ? repo->root : worktree->path, here))
		add_reason(check, "this program runs in it");
	sessions = ai_vcs_live_sessions(self->registry, repo != NULL ? repo->root : worktree->path, NULL);
	if (sessions->len > 0)
		add_reason(check, "a session is working in it");

	check->taken = is_taken(worktree, cancellable);
	status = ai_vcs_git_line(worktree->path, cancellable, NULL, "status", "--porcelain", "--untracked-files=normal",
	                         "--ignore-submodules=none", NULL);
	if (status == NULL || *status != '\0')
	{
		check->has_changes = TRUE;
		if (!check->taken)
			add_reason(check, status != NULL ? "it has uncommitted changes" : "its changes could not be listed");
	}
	check_operations(check, worktree->git_dir);
	check_ignored(check, main_path, worktree->path, cancellable);
	check_submodules(check, worktree->path, TRUE, cancellable);

	/* Without a branch nothing is left that holds even what it started from. */
	unpushed = worktree->head != NULL ? count_unpushed(worktree->path, "HEAD", worktree->branch,
	                                                   worktree->branch != NULL ? worktree->base : NULL, cancellable) : 0;
	base = repo != NULL ? ai_vcs_default_base(repo, cancellable, NULL) : NULL;
	if (worktree->head != NULL && g_strcmp0(worktree->head, worktree->base) != 0)
	{
		check->merged = base != NULL && g_strcmp0(base, worktree->branch) != 0 &&
			is_merged_into(worktree->path, base, cancellable);
		if (!check->merged && worktree->base_name != NULL && *worktree->base_name != '-' &&
		    g_strcmp0(worktree->base_name, worktree->branch) != 0)
		{
			g_autofree gchar *name = g_strconcat("refs/heads/", worktree->base_name, NULL);

			check->merged = ai_vcs_git_ok(worktree->path, cancellable, "rev-parse", "--verify", "--quiet", name, NULL) &&
				is_merged_into(worktree->path, name, cancellable);
		}
	}
	if (unpushed < 0)
		add_reason(check, "its commits could not be counted");
	else if (unpushed > 0 && !check->merged)
	{
		check->unpushed = (guint)unpushed;
		if (!check->taken)
			add_reason(check, "it has %d commit%s that %s nowhere else", unpushed, unpushed == 1 ? "" : "s",
		           unpushed == 1 ? "is" : "are");
	}
	/* A cancelled look found nothing out. */
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	return g_steal_pointer(&check);
}

/* The repository's own worktree, or NULL when it has none. */
static const gchar *
main_path_of(GPtrArray *items)
{
	AiWorktree *first = g_ptr_array_index(items, 0);

	return first->bare ? NULL : first->path;
}

/**
 * ai_worktrees_check:
 * @self: the worktrees
 * @path: (type filename): one of them, or a directory inside it
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Looks for everything that removing it would lose, and removes nothing.
 * Blocks.
 *
 * Returns: (transfer full) (nullable): what was found
 */
AiWorktreeCheck *
ai_worktrees_check(AiWorktrees *self, const gchar *path, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) items = NULL;
	AiWorktree *worktree;

	g_return_val_if_fail(AI_IS_WORKTREES(self), NULL);
	g_return_val_if_fail(path != NULL, NULL);
	items = list_worktrees(self, cancellable, error);
	worktree = items != NULL ? find_worktree(items, path, error) : NULL;
	return worktree != NULL ? check_worktree(self, worktree, main_path_of(items), cancellable, error) : NULL;
}

/* ---- removing -------------------------------------------------------------------- */

/* The branch goes too when it is the one that was made with the worktree and
 * nothing on it would be lost, nor the commit it started from. The ref is
 * deleted only while it still is at the commit that was checked. */
static void
delete_branch(const gchar *directory, AiWorktreeCheck *check)
{
	AiWorktree *worktree = check->worktree;
	g_autofree gchar *ref = NULL;
	g_autofree gchar *section = NULL;

	if (!worktree->managed || worktree->branch == NULL || worktree->head == NULL || check->unpushed > 0 ||
	    g_strcmp0(worktree->branch, worktree->own_branch) != 0)
		return;
	if (worktree->base != NULL && count_unpushed(directory, worktree->base, worktree->branch, NULL, NULL) != 0)
		return;
	ref = g_strconcat("refs/heads/", worktree->branch, NULL);
	section = g_strconcat("branch.", worktree->branch, NULL);
	if (ai_vcs_git_ok(directory, NULL, "update-ref", "-d", ref, worktree->head, NULL))
		ai_vcs_git_ok(directory, NULL, "config", "--local", "--remove-section", section, NULL);
}

static gboolean
remove_checked(AiWorktreeCheck *check, const gchar *main_path, gboolean force, GCancellable *cancellable,
               GError **error)
{
	AiWorktree *worktree = check->worktree;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };

	/* What was taken out must still be all there is: git is not asked to
	 * look again itself below. */
	if (!force && check->taken && !is_taken(worktree, cancellable))
	{
		add_reason(check, "it changed a moment ago");
		return TRUE;
	}
	/* Commits that no branch has, and that nothing would name afterwards. */
	if (worktree->branch == NULL && check->unpushed > 0)
	{
		g_autofree gchar *ref = g_strconcat("refs/ai-glib/kept/", worktree->head, NULL);
		g_autofree gchar *done = ai_vcs_git_line(main_path, cancellable, error, "update-ref", ref, worktree->head, NULL);

		if (done == NULL)
			return FALSE;
		add_reason(check, "its commits are kept as %s", ref);
	}
	/* Forced means "I do not need it", which people say too early. What
	 * was not committed is kept as a checkpoint; no branch with commits of
	 * its own is deleted either. */
	if (force && check->has_changes && !check->taken)
	{
		g_autofree gchar *leaf = g_path_get_basename(worktree->path);
		g_autoptr(AiCheckpointStore) store =
			ai_checkpoint_store_new(worktree->path, worktree->session != NULL ? worktree->session : leaf);
		g_autoptr(AiCheckpoint) saved = NULL;
		const gchar *skipped = NULL, *why = NULL;
		guint i;

		/* The limits are for a copy before every turn. This is the last one. */
		g_object_set(store, "max-file-size", (gint64)0, "max-untracked-size", (gint64)0, "max-untracked-files", 0, NULL);
		saved = ai_checkpoint_store_capture(store, AI_CHECKPOINT_SAFETY, -1, "before the worktree was removed",
		                                    cancellable, error);
		if (saved == NULL)
			return FALSE;
		for (i = 0; ai_checkpoint_get_skipped(saved, i, &skipped, &why, NULL); i++)
		{
			g_autofree gchar *shown = NULL;
			g_autofree gchar *text = NULL;

			/* A socket or a device has nothing in it to save. */
			if (g_strcmp0(why, "not a regular file") == 0)
				continue;
			shown = ai_vcs_display_path(skipped);
			text = g_strdup_printf("%s cannot be saved first (%s)", shown, why);
			add_unsaved(check, text);
			return TRUE;
		}
		add_reason(check, "its changes were saved in commit %s", ai_checkpoint_get_commit(saved));
	}
	g_ptr_array_add(argv, (gpointer)"worktree");
	g_ptr_array_add(argv, (gpointer)"remove");
	/* Git looks once more itself, unless it has to be forced: it refuses
	 * any worktree with submodules, changed or not. */
	if (force || check->has_submodules || check->taken)
		g_ptr_array_add(argv, (gpointer)"--force");
	if (force && worktree->locked)
		g_ptr_array_add(argv, (gpointer)"--force");
	g_ptr_array_add(argv, worktree->path);
	g_ptr_array_add(argv, NULL);
	run.cwd = main_path;
	run.timeout_ms = AI_VCS_NETWORK_TIMEOUT_MS;
	if (!ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, error))
		return FALSE;
	check->removed = TRUE;
	delete_branch(main_path, check);
	return TRUE;
}

/**
 * ai_worktrees_remove:
 * @self: the worktrees
 * @path: (type filename): one of them
 * @force: remove it although something would be lost
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Without @force a worktree that holds work is kept:
 * ai_worktree_check_get_was_removed() is then %FALSE and
 * ai_worktree_check_get_reason() says why. Its branch is deleted with it
 * only when ai-glib made it and its commits are elsewhere too.
 *
 * With @force uncommitted files are first saved as a checkpoint, a branch
 * with commits of its own stays, and ignored files are gone. Work that
 * cannot be saved like that keeps it all the same: a repository inside it,
 * a submodule with changes or commits of its own, a file that cannot be
 * read. The repository's own worktree is never removed.
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): what was found and done
 */
AiWorktreeCheck *
ai_worktrees_remove(AiWorktrees *self, const gchar *path, gboolean force, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) items = NULL;
	g_autoptr(AiWorktreeCheck) check = NULL;
	AiWorktree *worktree;

	g_return_val_if_fail(AI_IS_WORKTREES(self), NULL);
	g_return_val_if_fail(path != NULL, NULL);
	items = list_worktrees(self, cancellable, error);
	worktree = items != NULL ? find_worktree(items, path, error) : NULL;
	check = worktree != NULL ? check_worktree(self, worktree, main_path_of(items), cancellable, error) : NULL;
	if (check == NULL)
		return NULL;
	if ((check->can_remove || (force && !worktree->main && !worktree->missing && check->unsaved == NULL)) &&
	    !remove_checked(check, ((AiWorktree *)g_ptr_array_index(items, 0))->path, force, cancellable, error))
		return NULL;
	return g_steal_pointer(&check);
}

/**
 * ai_worktrees_cleanup:
 * @self: the worktrees
 * @policy: which ones may go
 * @dry_run: only say what would happen
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Looks at every worktree ai-glib made and removes those @policy covers and
 * that hold no work. Every one is in the answer, with the reason when it
 * was kept. With @dry_run ai_worktree_check_get_can_remove() says which
 * would go. Blocks.
 *
 * Returns: (transfer full) (element-type AiWorktreeCheck) (nullable): one
 *   check for each
 */
GList *
ai_worktrees_cleanup(AiWorktrees *self, AiWorktreePolicy policy, gboolean dry_run, GCancellable *cancellable,
                     GError **error)
{
	g_autoptr(GPtrArray) items = NULL;
	g_autolist(AiWorktreeCheck) checks = NULL;
	const gchar *main_path;
	guint i;

	g_return_val_if_fail(AI_IS_WORKTREES(self), NULL);
	items = list_worktrees(self, cancellable, error);
	if (items == NULL)
		return NULL;
	main_path = ((AiWorktree *)g_ptr_array_index(items, 0))->path;
	for (i = 0; i < items->len; i++)
	{
		AiWorktree *worktree = g_ptr_array_index(items, i);
		AiWorktreeCheck *check;
		g_autoptr(GError) local = NULL;

		if (!worktree->managed)
			continue;
		check = check_worktree(self, worktree, main_path_of(items), cancellable, error);
		if (check == NULL)
			return NULL;
		checks = g_list_prepend(checks, check);
		if (!check->can_remove)
			continue;
		if (!(((policy & AI_WORKTREE_POLICY_MERGED) != 0 && check->merged) ||
		      ((policy & AI_WORKTREE_POLICY_IDLE) != 0 && check->idle_days >= (gint)self->idle_days) ||
		      ((policy & AI_WORKTREE_POLICY_SETTLED) != 0 && worktree->settled)))
		{
			add_reason(check, "it is still in use");
			continue;
		}
		if (!dry_run && !remove_checked(check, main_path, FALSE, cancellable, &local))
			add_reason(check, "git refused: %s", local->message);
	}
	checks = g_list_reverse(checks);
	return g_steal_pointer(&checks);
}

/**
 * ai_worktrees_prune:
 * @self: the worktrees
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Forgets worktrees whose directory is gone. No file is deleted. One on a
 * disk that is not mounted looks gone too, unless it was locked. Blocks.
 *
 * Returns: how many were forgotten, or -1 with @error set
 */
gint
ai_worktrees_prune(AiWorktrees *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) before = NULL;
	g_autoptr(GPtrArray) after = NULL;
	g_autofree gchar *line = NULL;

	g_return_val_if_fail(AI_IS_WORKTREES(self), -1);
	before = list_worktrees(self, cancellable, error);
	if (before == NULL)
		return -1;
	line = ai_vcs_git_line(self->directory, cancellable, error, "worktree", "prune", "--expire=now", NULL);
	after = line != NULL ? list_worktrees(self, cancellable, error) : NULL;
	return after != NULL ? (gint)before->len - (gint)after->len : -1;
}

/**
 * ai_worktrees_mark:
 * @self: the worktrees
 * @path: (type filename): one of them
 * @session: (nullable): the session it belongs to, or %NULL to leave that
 * @settled: whether its work is done
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Records who a worktree belongs to, whether it is settled, and that it was
 * used now. A worktree that ai-glib did not make becomes one it may clean
 * up. Blocks.
 *
 * Returns: whether it was recorded
 */
gboolean
ai_worktrees_mark(AiWorktrees *self, const gchar *path, const gchar *session, gboolean settled,
                  GCancellable *cancellable, GError **error)
{
	g_autoptr(GPtrArray) items = NULL;
	AiWorktree *worktree;

	g_return_val_if_fail(AI_IS_WORKTREES(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);
	items = list_worktrees(self, cancellable, error);
	worktree = items != NULL ? find_worktree(items, path, error) : NULL;
	if (worktree == NULL)
		return FALSE;
	if (worktree->main || worktree->missing)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Only a linked worktree is managed");
		return FALSE;
	}
	if (session != NULL)
	{
		g_free(worktree->session);
		worktree->session = g_strdup(session);
	}
	worktree->settled = settled;
	worktree->last_used = g_get_real_time();
	return record_write(worktree, error);
}

/* ================================================================
 * Async
 * ================================================================ */

typedef struct
{
	AiWorktreeOptions  *options;
	gchar              *path;
	gchar              *session;
	gboolean            flag;
	AiWorktreePolicy    policy;
} WorktreeJob;

static void
worktree_job_free(gpointer data)
{
	WorktreeJob *job = data;

	g_clear_object(&job->options);
	g_free(job->path);
	g_free(job->session);
	g_free(job);
}

static gpointer
list_or_error(GList *list, GError *local, GError **error)
{
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

static gpointer
do_create(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	return create(source, ((WorktreeJob *)data)->options, cancellable, error);
}

/**
 * ai_worktrees_create_async:
 * @self: the worktrees
 * @options: (nullable): what to make, or %NULL for the defaults
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_worktrees_create() on a worker.
 */
void
ai_worktrees_create_async(AiWorktrees *self, AiWorktreeOptions *options, GCancellable *cancellable,
                          GAsyncReadyCallback callback, gpointer user_data)
{
	WorktreeJob *job;

	g_return_if_fail(AI_IS_WORKTREES(self));
	g_return_if_fail(options == NULL || AI_IS_WORKTREE_OPTIONS(options));
	job = g_new0(WorktreeJob, 1);
	job->options = ai_worktree_options_copy(options);
	ai_vcs_run_async(self, ai_worktrees_create_async, do_create, job, worktree_job_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_worktrees_create_finish:
 * @self: the worktrees
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the worktree
 */
AiWorktree *
ai_worktrees_create_finish(AiWorktrees *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_worktrees_create_async, result, error);
}

static gpointer
do_list(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_worktrees_list(source, cancellable, &local);

	(void)data;
	return list_or_error(list, local, error);
}

/**
 * ai_worktrees_list_async:
 * @self: the worktrees
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_worktrees_list() on a worker.
 */
void
ai_worktrees_list_async(AiWorktrees *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_WORKTREES(self));
	ai_vcs_run_async(self, ai_worktrees_list_async, do_list, NULL, NULL, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_worktrees_list_finish:
 * @self: the worktrees
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiWorktree) (nullable): every
 *   worktree, the repository's own first
 */
GList *
ai_worktrees_list_finish(AiWorktrees *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_worktrees_list_async, result, error));
}

static gpointer
do_check(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	return ai_worktrees_check(source, ((WorktreeJob *)data)->path, cancellable, error);
}

/**
 * ai_worktrees_check_async:
 * @self: the worktrees
 * @path: (type filename): one of them, or a directory inside it
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_worktrees_check() on a worker.
 */
void
ai_worktrees_check_async(AiWorktrees *self, const gchar *path, GCancellable *cancellable,
                         GAsyncReadyCallback callback, gpointer user_data)
{
	WorktreeJob *job;

	g_return_if_fail(AI_IS_WORKTREES(self));
	g_return_if_fail(path != NULL);
	job = g_new0(WorktreeJob, 1);
	job->path = g_strdup(path);
	ai_vcs_run_async(self, ai_worktrees_check_async, do_check, job, worktree_job_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_worktrees_check_finish:
 * @self: the worktrees
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): what was found
 */
AiWorktreeCheck *
ai_worktrees_check_finish(AiWorktrees *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_worktrees_check_async, result, error);
}

static gpointer
do_remove(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	WorktreeJob *job = data;

	return ai_worktrees_remove(source, job->path, job->flag, cancellable, error);
}

/**
 * ai_worktrees_remove_async:
 * @self: the worktrees
 * @path: (type filename): one of them
 * @force: remove it although something would be lost
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_worktrees_remove() on a worker.
 */
void
ai_worktrees_remove_async(AiWorktrees *self, const gchar *path, gboolean force, GCancellable *cancellable,
                          GAsyncReadyCallback callback, gpointer user_data)
{
	WorktreeJob *job;

	g_return_if_fail(AI_IS_WORKTREES(self));
	g_return_if_fail(path != NULL);
	job = g_new0(WorktreeJob, 1);
	job->path = g_strdup(path);
	job->flag = force;
	ai_vcs_run_async(self, ai_worktrees_remove_async, do_remove, job, worktree_job_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_worktrees_remove_finish:
 * @self: the worktrees
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): what was found and done
 */
AiWorktreeCheck *
ai_worktrees_remove_finish(AiWorktrees *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_worktrees_remove_async, result, error);
}

static gpointer
do_cleanup(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	WorktreeJob *job = data;
	GError *local = NULL;
	GList *list = ai_worktrees_cleanup(source, job->policy, job->flag, cancellable, &local);

	return list_or_error(list, local, error);
}

/**
 * ai_worktrees_cleanup_async:
 * @self: the worktrees
 * @policy: which ones may go
 * @dry_run: only say what would happen
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_worktrees_cleanup() on a worker.
 */
void
ai_worktrees_cleanup_async(AiWorktrees *self, AiWorktreePolicy policy, gboolean dry_run, GCancellable *cancellable,
                           GAsyncReadyCallback callback, gpointer user_data)
{
	WorktreeJob *job;

	g_return_if_fail(AI_IS_WORKTREES(self));
	job = g_new0(WorktreeJob, 1);
	job->policy = policy;
	job->flag = dry_run;
	ai_vcs_run_async(self, ai_worktrees_cleanup_async, do_cleanup, job, worktree_job_free, ai_vcs_list_free_objects,
	                 cancellable, callback, user_data);
}

/**
 * ai_worktrees_cleanup_finish:
 * @self: the worktrees
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiWorktreeCheck) (nullable): one
 *   check for each worktree ai-glib made
 */
GList *
ai_worktrees_cleanup_finish(AiWorktrees *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_worktrees_cleanup_async, result, error));
}

static gpointer
do_prune(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	gint count = ai_worktrees_prune(source, cancellable, error);

	(void)data;
	return count < 0 ? NULL : GINT_TO_POINTER(count + 1);
}

/**
 * ai_worktrees_prune_async:
 * @self: the worktrees
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_worktrees_prune() on a worker.
 */
void
ai_worktrees_prune_async(AiWorktrees *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                         gpointer user_data)
{
	g_return_if_fail(AI_IS_WORKTREES(self));
	ai_vcs_run_async(self, ai_worktrees_prune_async, do_prune, NULL, NULL, NULL, cancellable, callback, user_data);
}

/**
 * ai_worktrees_prune_finish:
 * @self: the worktrees
 * @result: the result
 * @error: return location for an error
 *
 * Returns: how many were forgotten, or -1 with @error set
 */
gint
ai_worktrees_prune_finish(AiWorktrees *self, GAsyncResult *result, GError **error)
{
	return GPOINTER_TO_INT(ai_vcs_run_finish(self, ai_worktrees_prune_async, result, error)) - 1;
}

static gpointer
do_mark(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	WorktreeJob *job = data;

	return GINT_TO_POINTER(ai_worktrees_mark(source, job->path, job->session, job->flag, cancellable, error));
}

/**
 * ai_worktrees_mark_async:
 * @self: the worktrees
 * @path: (type filename): one of them
 * @session: (nullable): the session it belongs to, or %NULL to leave that
 * @settled: whether its work is done
 * @cancellable: (nullable): cancellation
 * @callback: (scope async) (nullable): called when done
 * @user_data: data for @callback
 *
 * ai_worktrees_mark() on a worker.
 */
void
ai_worktrees_mark_async(AiWorktrees *self, const gchar *path, const gchar *session, gboolean settled,
                        GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	WorktreeJob *job;

	g_return_if_fail(AI_IS_WORKTREES(self));
	g_return_if_fail(path != NULL);
	job = g_new0(WorktreeJob, 1);
	job->path = g_strdup(path);
	job->session = g_strdup(session);
	job->flag = settled;
	ai_vcs_run_async(self, ai_worktrees_mark_async, do_mark, job, worktree_job_free, NULL, cancellable, callback,
	                 user_data);
}

/**
 * ai_worktrees_mark_finish:
 * @self: the worktrees
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it was recorded
 */
gboolean
ai_worktrees_mark_finish(AiWorktrees *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_worktrees_mark_async, result, error) != NULL;
}
