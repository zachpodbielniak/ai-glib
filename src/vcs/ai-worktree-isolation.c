/*
 * ai-worktree-isolation.c - Each agent in a worktree of its own
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiAgentIsolation has no asynchronous half, and making a worktree is a
 * checkout: call prepare and teardown on a worker. Both may run for
 * several agents at once, so what is shared is behind a lock.
 */

#include "vcs/ai-worktree-isolation.h"
#include "vcs/ai-vcs-private.h"

#include <string.h>

typedef struct
{
	AiWorktree *worktree;   /* NULL once it was removed */
	gchar      *kept;       /* why teardown left it */
} Place;

struct _AiWorktreeIsolation
{
	GObject      parent_instance;
	gchar       *directory;
	AiWorktrees *worktrees;
	GMutex       lock;
	GHashTable  *places;    /* agent id -> Place */
};

static void ai_worktree_isolation_iface_init(AiAgentIsolationInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiWorktreeIsolation, ai_worktree_isolation, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_AGENT_ISOLATION, ai_worktree_isolation_iface_init))

enum
{
	PROP_0,
	PROP_WORKTREES,
	PROP_DIRECTORY,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

static void
place_free(gpointer data)
{
	Place *place = data;

	g_clear_object(&place->worktree);
	g_free(place->kept);
	g_free(place);
}

static gboolean
ai_worktree_isolation_prepare(AiAgentIsolation *iface, AiAgent *agent, gchar **out_cwd, GHashTable **out_env,
                              GError **error)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(iface);
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autoptr(AiWorktree) worktree = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *real = g_canonicalize_filename(self->directory, NULL);
	g_autofree gchar *cwd = NULL;
	const gchar *id = ai_agent_get_id(agent);
	Place *place;

	g_object_set(options, "session", id, NULL);
	worktree = ai_worktrees_create(self->worktrees, options, ai_agent_get_cancellable(agent), error);
	if (worktree == NULL)
		return FALSE;
	/* The agent starts in the same place inside the tree as its parent. */
	root = ai_vcs_find_root(real);
	if (root != NULL && g_str_has_prefix(real, root) && real[strlen(root)] == '/')
		cwd = g_build_filename(ai_worktree_get_path(worktree), real + strlen(root) + 1, NULL);
	if (cwd == NULL || !g_file_test(cwd, G_FILE_TEST_IS_DIR))
	{
		g_free(cwd);
		cwd = g_strdup(ai_worktree_get_path(worktree));
	}

	place = g_new0(Place, 1);
	place->worktree = g_object_ref(worktree);
	g_mutex_lock(&self->lock);
	g_hash_table_replace(self->places, g_strdup(id), place);
	g_mutex_unlock(&self->lock);
	if (out_cwd != NULL)
		*out_cwd = g_steal_pointer(&cwd);
	if (out_env != NULL)
		*out_env = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	return TRUE;
}

/*
 * Removes the worktree when the agent left nothing in it. Anything it did
 * leave -- a change, a commit -- keeps it, with the reason. Nothing to do
 * for an agent that was never prepared, or was torn down already.
 */
static void
ai_worktree_isolation_teardown(AiAgentIsolation *iface, AiAgent *agent)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(iface);
	const gchar *id = ai_agent_get_id(agent);
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autoptr(AiWorktree) worktree = ai_worktree_isolation_ref_worktree(self, id);
	g_autoptr(GError) error = NULL;
	Place *place;

	if (worktree == NULL)
		return;
	/* Not the agent's cancellable: a cancelled agent is torn down too. */
	check = ai_worktrees_remove(self->worktrees, ai_worktree_get_path(worktree), FALSE, NULL, &error);
	g_mutex_lock(&self->lock);
	place = g_hash_table_lookup(self->places, id);
	if (place != NULL && place->worktree == worktree)
	{
		if (check != NULL && ai_worktree_check_get_was_removed(check))
			g_hash_table_remove(self->places, id);
		else
		{
			g_free(place->kept);
			place->kept = g_strdup(check != NULL ? ai_worktree_check_get_reason(check) : error->message);
		}
	}
	g_mutex_unlock(&self->lock);
}

static gchar *
ai_worktree_isolation_describe(AiAgentIsolation *iface)
{
	(void)iface;
	return g_strdup("git worktree");
}

static void
ai_worktree_isolation_iface_init(AiAgentIsolationInterface *iface)
{
	iface->prepare = ai_worktree_isolation_prepare;
	iface->teardown = ai_worktree_isolation_teardown;
	iface->describe = ai_worktree_isolation_describe;
}

static void
ai_worktree_isolation_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(object);

	switch (id)
	{
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_WORKTREES: g_value_set_object(value, self->worktrees); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_worktree_isolation_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(object);

	switch (id)
	{
		case PROP_DIRECTORY: self->directory = g_value_dup_string(value); break;
		case PROP_WORKTREES: self->worktrees = g_value_dup_object(value); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_worktree_isolation_constructed(GObject *object)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(object);

	G_OBJECT_CLASS(ai_worktree_isolation_parent_class)->constructed(object);
	if (self->directory == NULL && self->worktrees != NULL)
		g_object_get(self->worktrees, "directory", &self->directory, NULL);
	if (self->directory == NULL)
		self->directory = g_strdup(".");
	if (self->worktrees == NULL)
		self->worktrees = ai_worktrees_new(self->directory);
}

static void
ai_worktree_isolation_finalize(GObject *object)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(object);

	g_free(self->directory);
	g_clear_object(&self->worktrees);
	g_hash_table_unref(self->places);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(ai_worktree_isolation_parent_class)->finalize(object);
}

static void
ai_worktree_isolation_class_init(AiWorktreeIsolationClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	const GParamFlags flags = G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS;

	object_class->get_property = ai_worktree_isolation_get_property;
	object_class->set_property = ai_worktree_isolation_set_property;
	object_class->constructed = ai_worktree_isolation_constructed;
	object_class->finalize = ai_worktree_isolation_finalize;
	/**
	 * AiWorktreeIsolation:directory:
	 *
	 * Where the parent works. An agent starts at the same place in its own
	 * worktree, at the commit that is checked out here at that moment.
	 */
	properties[PROP_DIRECTORY] = g_param_spec_string("directory", "Directory", "Where the parent works", NULL, flags);
	/**
	 * AiWorktreeIsolation:worktrees:
	 *
	 * How worktrees are made; %NULL for the defaults.
	 */
	properties[PROP_WORKTREES] = g_param_spec_object("worktrees", "Worktrees", "How worktrees are made",
	                                                 AI_TYPE_WORKTREES, flags);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_worktree_isolation_init(AiWorktreeIsolation *self)
{
	g_mutex_init(&self->lock);
	self->places = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, place_free);
}

/**
 * ai_worktree_isolation_new:
 * @directory: (type filename): where the parent works
 *
 * An #AiAgentIsolation that gives each agent a linked worktree at the
 * parent's commit, and keeps it afterwards if the agent left anything in
 * it. What the parent has not committed is not in there. Preparing and
 * tearing down block: call them on a worker.
 *
 * Returns: (transfer full): an isolation
 */
AiWorktreeIsolation *
ai_worktree_isolation_new(const gchar *directory)
{
	g_return_val_if_fail(directory != NULL, NULL);
	return g_object_new(AI_TYPE_WORKTREE_ISOLATION, "directory", directory, NULL);
}

/**
 * ai_worktree_isolation_get_worktrees:
 * @self: an isolation
 *
 * Returns: (transfer none): how it makes them, and how to remove one that
 *   was kept
 */
AiWorktrees *
ai_worktree_isolation_get_worktrees(AiWorktreeIsolation *self)
{
	g_return_val_if_fail(AI_IS_WORKTREE_ISOLATION(self), NULL);
	return self->worktrees;
}

/**
 * ai_worktree_isolation_ref_worktree:
 * @self: an isolation
 * @agent_id: an agent's id
 *
 * Returns: (transfer full) (nullable): that agent's worktree, until it is
 *   removed
 */
AiWorktree *
ai_worktree_isolation_ref_worktree(AiWorktreeIsolation *self, const gchar *agent_id)
{
	AiWorktree *worktree = NULL;
	Place *place;

	g_return_val_if_fail(AI_IS_WORKTREE_ISOLATION(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);
	g_mutex_lock(&self->lock);
	place = g_hash_table_lookup(self->places, agent_id);
	if (place != NULL)
		worktree = g_object_ref(place->worktree);
	g_mutex_unlock(&self->lock);
	return worktree;
}

/**
 * ai_worktree_isolation_dup_kept_reason:
 * @self: an isolation
 * @agent_id: an agent's id
 *
 * Returns: (transfer full) (nullable): why that agent's worktree is still
 *   there after teardown; %NULL when it is not, or is still in use
 */
gchar *
ai_worktree_isolation_dup_kept_reason(AiWorktreeIsolation *self, const gchar *agent_id)
{
	gchar *reason = NULL;
	Place *place;

	g_return_val_if_fail(AI_IS_WORKTREE_ISOLATION(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);
	g_mutex_lock(&self->lock);
	place = g_hash_table_lookup(self->places, agent_id);
	if (place != NULL)
		reason = g_strdup(place->kept);
	g_mutex_unlock(&self->lock);
	return reason;
}
