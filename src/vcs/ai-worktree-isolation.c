/*
 * ai-worktree-isolation.c - Each agent in a worktree of its own
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiBrigade calls everything here but the accessors on a worker, and never
 * two at once for one agent. Of the agent only its id is read.
 *
 * An agent's worktree is found by what its record says -- the session and
 * the agent's id -- and not by what this object remembers, so one that was
 * left by an interrupted agent is found after a restart, used again by a
 * follow-up, and taken away in the end.
 *
 * Keeping an agent's work merges three trees: what the agent started from,
 * what it left, and what the parent has now, uncommitted changes and all.
 * It happens among objects, so a conflict is known before any file is
 * touched. The result goes into the parent's files only; its index, HEAD
 * and branch stay as they are, and a safety checkpoint is taken first.
 */

#include "vcs/ai-worktree-isolation.h"
#include "vcs/ai-checkpoint-store-private.h"
#include "vcs/ai-diff-private.h"
#include "vcs/ai-vcs-snapshot-private.h"
#include "vcs/ai-project-run.h"
#include "vcs/ai-worktrees-private.h"

#include <string.h>

struct _AiWorktreeIsolation
{
	GObject      parent_instance;
	gchar       *directory;
	gchar       *session;
	gchar       *scope;      /* eight letters that stand for the session */
	AiWorktrees *worktrees;
	GMutex       lock;
	GHashTable  *places;     /* agent id -> AiWorktree */
	GHashTable  *kept;       /* agent id -> why it is still there */
	GHashTable  *unready;    /* agent id -> what of the project's setup is missing */
};

static void ai_worktree_isolation_iface_init(AiAgentIsolationInterface *iface);

/**
 * AiWorktreeIsolation:
 *
 * The #AiAgentIsolation that gives each agent a worktree of its own.
 */
G_DEFINE_TYPE_WITH_CODE(AiWorktreeIsolation, ai_worktree_isolation, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_AGENT_ISOLATION, ai_worktree_isolation_iface_init))

enum
{
	PROP_0,
	PROP_WORKTREES,
	PROP_DIRECTORY,
	PROP_SESSION,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

/* Two sessions both have an "agent-1". */
static gchar *
owner_of(AiWorktreeIsolation *self, const gchar *id)
{
	g_autofree gchar *valid = g_utf8_make_valid(id, -1);

	return g_strdup_printf("%s/%s", self->session, valid);
}

static AiWorktree *
find_worktree(AiWorktreeIsolation *self, AiAgent *agent, GError **error)
{
	g_autofree gchar *owner = owner_of(self, ai_agent_get_id(agent));

	return ai_worktrees_find_for_session(self->worktrees, owner, NULL, error);
}

static void
remember(AiWorktreeIsolation *self, const gchar *id, AiWorktree *worktree, const gchar *kept)
{
	g_mutex_lock(&self->lock);
	if (worktree != NULL)
		g_hash_table_replace(self->places, g_strdup(id), g_object_ref(worktree));
	else
		g_hash_table_remove(self->places, id);
	if (kept != NULL)
		g_hash_table_replace(self->kept, g_strdup(id), g_strdup(kept));
	else
		g_hash_table_remove(self->kept, id);
	g_mutex_unlock(&self->lock);
}

/* ---- prepare -------------------------------------------------------------- */

static AiWorktree *
create_worktree(AiWorktreeIsolation *self, const gchar *id, GError **error)
{
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autolist(AiWorktree) all = ai_worktrees_list(self->worktrees, NULL, error);
	g_autoptr(GError) local = NULL;
	g_autofree gchar *owner = owner_of(self, id);
	g_autofree gchar *name = NULL;
	g_autofree gchar *project = NULL;
	g_autofree gchar *beside = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *leaf = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *prefix = NULL;
	g_autofree gchar *branch = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *uuid = g_uuid_string_random();
	AiWorktree *made;
	gchar *p;

	if (all == NULL)
		return NULL;
	name = g_strdup_printf("%.64s-%s", id, self->scope);
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			*p = '-';
	while (*name == '-')
		*name = '_';
	project = g_path_get_basename(ai_worktree_get_path(all->data));
	beside = g_path_get_dirname(ai_worktree_get_path(all->data));
	g_object_get(self->worktrees, "root", &root, "branch-prefix", &prefix, NULL);
	leaf = g_strdup_printf("%s-%s", project, name);
	path = root != NULL ? g_build_filename(root, leaf, NULL) : g_build_filename(beside, ".ai-worktrees", leaf, NULL);
	if (root != NULL && !g_path_is_absolute(root))
	{
		gchar *full = g_canonicalize_filename(path, ai_worktree_get_path(all->data));

		g_free(path);
		path = full;
	}
	branch = g_strconcat(prefix, name, NULL);
	g_object_set(options, "session", owner, "path", path, "branch", branch, NULL);
	made = ai_worktrees_create(self->worktrees, options, NULL, &local);
	/* The name is taken: a branch that was kept for its commits, or a
	 * directory nobody has a record of. Neither is ours to reuse. */
	if (made == NULL && g_error_matches(local, G_IO_ERROR, G_IO_ERROR_EXISTS))
	{
		g_clear_error(&local);
		other = g_strdup_printf("%s-%.8s", path, uuid);
		g_free(branch);
		branch = g_strdup_printf("%s%s-%.8s", prefix, name, uuid);
		g_object_set(options, "path", other, "branch", branch, NULL);
		made = ai_worktrees_create(self->worktrees, options, NULL, &local);
	}
	if (made == NULL)
		g_propagate_error(error, g_steal_pointer(&local));
	return made;
}

/* The project's approved scripts for a new worktree. One that waits for the
 * person or fails does not keep the agent from working: they are told. */
static void
set_up(AiWorktreeIsolation *self, const gchar *id, AiWorktree *worktree)
{
	g_autoptr(GError) error = NULL;
	GList *runs = ai_project_run_event(ai_worktree_get_path(worktree), AI_PROJECT_EVENT_WORKTREE_CREATED, 0, NULL, &error);
	g_autofree gchar *notice = error != NULL ? g_strdup(error->message) : ai_project_runs_dup_notice(runs);

	g_list_free_full(runs, g_object_unref);
	g_mutex_lock(&self->lock);
	if (notice != NULL)
		g_hash_table_replace(self->unready, g_strdup(id), g_steal_pointer(&notice));
	else
		g_hash_table_remove(self->unready, id);
	g_mutex_unlock(&self->lock);
}

static gboolean
ai_worktree_isolation_prepare(AiAgentIsolation *iface, AiAgent *agent, gchar **out_cwd, GHashTable **out_env,
                              GError **error)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(iface);
	const gchar *id = ai_agent_get_id(agent);
	g_autoptr(AiWorktree) worktree = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *real = g_canonicalize_filename(self->directory, NULL);
	g_autofree gchar *cwd = NULL;

	/* A follow-up, or an agent that was interrupted, goes on where it was. */
	worktree = find_worktree(self, agent, &local);
	if (local != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}
	if (worktree != NULL)
	{
		g_autofree gchar *owner = owner_of(self, id);

		if (!ai_worktrees_mark(self->worktrees, ai_worktree_get_path(worktree), owner, FALSE, NULL, error))
			return FALSE;
	}
	else if ((worktree = create_worktree(self, id, error)) == NULL)
		return FALSE;
	else
		set_up(self, id, worktree);
	/* The agent starts in the same place inside the tree as its parent. */
	root = ai_vcs_find_root(real);
	if (root != NULL && g_str_has_prefix(real, root) && real[strlen(root)] == '/')
		cwd = g_build_filename(ai_worktree_get_path(worktree), real + strlen(root) + 1, NULL);
	if (cwd == NULL || !g_file_test(cwd, G_FILE_TEST_IS_DIR))
	{
		g_free(cwd);
		cwd = g_strdup(ai_worktree_get_path(worktree));
	}
	remember(self, id, worktree, NULL);
	if (out_cwd != NULL)
		*out_cwd = g_steal_pointer(&cwd);
	if (out_env != NULL)
		*out_env = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	return TRUE;
}

/* ---- teardown --------------------------------------------------------------- */

/*
 * Removes the worktree when nothing in it would be lost: the agent left
 * nothing, or keep has taken it all out. Otherwise it stays, with the
 * reason. Nothing to do for an agent that has none.
 */
static void
ai_worktree_isolation_teardown(AiAgentIsolation *iface, AiAgent *agent)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(iface);
	const gchar *id = ai_agent_get_id(agent);
	g_autoptr(AiWorktreeCheck) check = NULL;
	g_autoptr(AiWorktree) worktree = NULL;
	g_autoptr(GError) error = NULL;

	worktree = find_worktree(self, agent, &error);
	if (worktree != NULL)
		check = ai_worktrees_remove(self->worktrees, ai_worktree_get_path(worktree), FALSE, NULL, &error);
	if (error != NULL)
		remember(self, id, worktree, error->message);
	else if (check == NULL || ai_worktree_check_get_was_removed(check))
		remember(self, id, NULL, NULL);
	else
		remember(self, id, worktree, ai_worktree_check_get_reason(check));
}

/* ---- what it did --------------------------------------------------------------- */

static AiVcsSnapshot *
take_snapshot(AiVcsRepo *repo, GError **error)
{
	AiVcsSnapshot *snapshot;
	gint lock = ai_vcs_repo_lock(repo, NULL, error);

	if (lock < 0)
		return NULL;
	snapshot = ai_vcs_snapshot_take(repo, &ai_vcs_default_limits, NULL, error);
	ai_vcs_unlock(lock);
	return snapshot;
}

static gboolean
ai_worktree_isolation_get_diffstat(AiAgentIsolation *iface, AiAgent *agent, guint *out_files, guint *out_added,
                                   guint *out_removed)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(iface);
	g_autoptr(AiWorktree) worktree = find_worktree(self, agent, NULL);
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(AiVcsSnapshot) snapshot = NULL;
	g_autoptr(AiDiff) diff = NULL;

	if (worktree == NULL || ai_worktree_get_base(worktree) == NULL)
		return FALSE;
	repo = ai_vcs_repo_open(ai_worktree_get_path(worktree), NULL, NULL);
	snapshot = repo != NULL ? take_snapshot(repo, NULL) : NULL;
	diff = snapshot != NULL ? ai_diff_new_from_trees(repo, ai_worktree_get_base(worktree), snapshot->git_tree, NULL,
	                                                 &ai_diff_default_limits, NULL, NULL) : NULL;
	if (diff == NULL)
		return FALSE;
	if (out_files != NULL)
		*out_files = ai_diff_get_n_files(diff);
	if (out_added != NULL)
		*out_added = ai_diff_get_additions(diff);
	if (out_removed != NULL)
		*out_removed = ai_diff_get_deletions(diff);
	return TRUE;
}

/* ---- keep ----------------------------------------------------------------------- */

/* A commit of @tree, for a command that takes only commits. */
static gchar *
commit_of(AiVcsRepo *repo, const gchar *tree, GError **error)
{
	static const gchar *const identity[] = {
		"GIT_AUTHOR_NAME=ai-glib", "GIT_AUTHOR_EMAIL=ai-glib@localhost",
		"GIT_COMMITTER_NAME=ai-glib", "GIT_COMMITTER_EMAIL=ai-glib@localhost", NULL
	};
	const gchar *args[] = { "commit-tree", "-m", "ai-glib", tree, NULL };
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	gchar *oid;

	run.cwd = repo->root;
	run.env = identity;
	if (!ai_vcs_git(&run, args, NULL, &out, error))
		return NULL;
	oid = ai_vcs_bytes_text(out.data);
	return g_strstrip(oid);
}

/* The merged tree, or NULL with an error that names the files in conflict. */
static gchar *
merge_trees(AiVcsRepo *repo, const gchar *base, const gchar *ours, const gchar *theirs, GError **error)
{
	g_autofree gchar *our_commit = commit_of(repo, ours, error);
	g_autofree gchar *their_commit = our_commit != NULL ? commit_of(repo, theirs, error) : NULL;
	g_autofree gchar *merge_base = g_strconcat("--merge-base=", base, NULL);
	const gchar *args[] = {
		"merge-tree", "--write-tree", "-z", "--name-only", "--no-messages", merge_base, our_commit, their_commit, NULL
	};
	g_auto(AiVcsOutput) out = { 0 };
	g_autoptr(GPtrArray) parts = NULL;
	g_autoptr(GString) names = g_string_new(NULL);
	AiVcsRun run = { 0 };
	guint i;

	if (their_commit == NULL)
		return NULL;
	run.cwd = repo->root;
	run.flags = AI_VCS_RUN_ANY_EXIT;
	if (!ai_vcs_git(&run, args, NULL, &out, error))
		return NULL;
	parts = ai_vcs_split_nul(out.data);
	if (out.status == 0 && parts->len > 0 && ai_vcs_oid_is_valid(g_ptr_array_index(parts, 0)))
		return g_strdup(g_ptr_array_index(parts, 0));
	if (out.status != 1)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "git could not merge it: %s", out.err);
		return NULL;
	}
	for (i = 1; i < parts->len && i <= 5; i++)
	{
		g_autofree gchar *shown = ai_vcs_display_path(g_ptr_array_index(parts, i));

		if (*shown != '\0')
			g_string_append_printf(names, "%s%s", names->len > 0 ? ", " : "", shown);
	}
	if (parts->len > 6)
		g_string_append(names, " and more");
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "it conflicts with what is there now in %s",
	            names->len > 0 ? names->str : "some files");
	return NULL;
}

/* "100644 <oid>" of @path in @tree, or NULL. */
static gchar *
entry_in(AiVcsRepo *repo, const gchar *tree, const gchar *path)
{
	g_autofree gchar *line = ai_vcs_git_line(repo->root, NULL, NULL, "ls-tree", "-z", "--full-tree", tree, "--", path, NULL);
	g_auto(GStrv) parts = line != NULL ? g_strsplit_set(line, " \t", 4) : NULL;

	return parts != NULL && g_strv_length(parts) >= 3 ? g_strdup_printf("%s %s", parts[0], parts[2]) : NULL;
}

/* A merged file as it belongs on disk, with the repository's conversions. */
static gchar *
checked_out_bytes(AiVcsRepo *repo, const gchar *path, const gchar *oid, GError **error)
{
	g_autofree gchar *path_arg = g_strconcat("--path=", path, NULL);
	const gchar *args[] = { "cat-file", "--filters", path_arg, oid, NULL };
	const gchar *hash[] = { "hash-object", "-w", "--no-filters", "--stdin", NULL };
	g_auto(AiVcsOutput) out = { 0 };
	g_auto(AiVcsOutput) stored = { 0 };
	AiVcsRun run = { 0 };
	gchar *line;

	run.cwd = repo->root;
	if (!ai_vcs_git(&run, args, NULL, &out, error))
		return NULL;
	run.input = out.data;
	if (!ai_vcs_git(&run, hash, NULL, &stored, error))
		return NULL;
	line = ai_vcs_bytes_text(stored.data);
	return g_strstrip(line);
}

/* What has to change in the parent's files for them to be @merged. */
static GPtrArray *
edits_between(AiVcsRepo *parent, AiVcsSnapshot *ours, AiVcsSnapshot *theirs, const gchar *merged, GError **error)
{
	const gchar *args[] = { "diff-tree", "-r", "-z", "--raw", "--no-abbrev", "--no-renames", ours->git_tree, merged, NULL };
	g_autoptr(GPtrArray) edits = g_ptr_array_new_with_free_func(ai_vcs_edit_free);
	g_autoptr(GPtrArray) parts = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	guint i;

	run.cwd = parent->root;
	if (!ai_vcs_git(&run, args, NULL, &out, error))
		return NULL;
	parts = ai_vcs_split_nul(out.data);
	for (i = 0; i + 1 < parts->len; i += 2)
	{
		const gchar *path = g_ptr_array_index(parts, i + 1);
		g_auto(GStrv) fields = g_strsplit((const gchar *)g_ptr_array_index(parts, i) + 1, " ", 5);
		g_autofree gchar *wanted = NULL;
		g_autofree gchar *theirs_git = NULL;
		AiVcsEdit *edit;

		if (g_strv_length(fields) != 5)
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "git diff-tree gave an invalid answer");
			return NULL;
		}
		if (g_str_equal(fields[0], "160000") || g_str_equal(fields[1], "160000"))
		{
			g_autofree gchar *shown = ai_vcs_display_path(path);

			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "it moved the submodule %s, which is not done here", shown);
			return NULL;
		}
		edit = g_new0(AiVcsEdit, 1);
		edit->path = g_strdup(path);
		g_ptr_array_add(edits, edit);
		if (fields[4][0] == 'D')
			continue;
		edit->mode = g_strdup(fields[1]);
		wanted = g_strdup_printf("%s %s", fields[1], fields[3]);
		theirs_git = entry_in(parent, theirs->git_tree, path);
		if (g_strcmp0(wanted, theirs_git) == 0)
		{
			/* The agent's file as it is: its exact bytes, which git may have
			 * converted for its own tree. */
			g_autofree gchar *exact = entry_in(parent, theirs->files_tree, path);

			if (exact != NULL)
				edit->oid = g_strdup(strchr(exact, ' ') + 1);
			if (fields[4][0] == 'A')
				edit->permissions = GPOINTER_TO_UINT(g_hash_table_lookup(theirs->modes, path));
		}
		if (edit->oid == NULL)
			edit->oid = g_str_equal(fields[1], "120000") ? g_strdup(fields[3]) :
				checked_out_bytes(parent, path, fields[3], error);
		if (edit->oid == NULL)
			return NULL;
	}
	return g_steal_pointer(&edits);
}

static gboolean
keep_worktree(AiWorktreeIsolation *self, AiWorktree *worktree, const gchar *id, GError **error)
{
	g_autoptr(AiVcsRepo) theirs_repo = ai_vcs_repo_open(ai_worktree_get_path(worktree), NULL, error);
	g_autoptr(AiVcsRepo) parent = theirs_repo != NULL ? ai_vcs_repo_open(self->directory, NULL, error) : NULL;
	g_autoptr(AiCheckpointStore) theirs_store = NULL;
	g_autoptr(AiCheckpointStore) parent_store = NULL;
	g_autoptr(AiCheckpoint) saved = NULL;
	g_autoptr(AiVcsSnapshot) theirs = NULL;
	g_autofree gchar *label = g_strdup_printf("before the work of %s was kept", id);
	g_autofree gchar *head = NULL;
	guint attempt;

	if (parent == NULL)
		return FALSE;
	if (ai_worktree_get_base(worktree) == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "what it started from is not recorded");
		return FALSE;
	}
	/* Its uncommitted work is safe in the repository before anything else. */
	theirs_store = ai_checkpoint_store_new(theirs_repo->root, self->session);
	saved = ai_checkpoint_store_capture(theirs_store, AI_CHECKPOINT_SAFETY, -1, label, NULL, error);
	theirs = saved != NULL ? take_snapshot(theirs_repo, error) : NULL;
	if (theirs == NULL)
		return FALSE;
	if (theirs->skipped->len > 0)
	{
		g_autofree gchar *shown = ai_vcs_display_path(((AiVcsSkipped *)g_ptr_array_index(theirs->skipped, 0))->path);

		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%u of its files cannot be taken over, such as %s (%s)",
		            theirs->skipped->len, shown, ((AiVcsSkipped *)g_ptr_array_index(theirs->skipped, 0))->reason);
		return FALSE;
	}
	head = ai_vcs_git_line(theirs_repo->root, NULL, NULL, "rev-parse", "--verify", "--quiet", "HEAD", NULL);

	parent_store = ai_checkpoint_store_new(parent->root, self->session);
	for (attempt = 0; ; attempt++)
	{
		g_autoptr(AiVcsSnapshot) ours = take_snapshot(parent, error);
		g_autofree gchar *unmerged = ai_vcs_git_line(parent->root, NULL, NULL, "ls-files", "-u", NULL);
		g_autofree gchar *merged = NULL;
		g_autoptr(GPtrArray) edits = NULL;
		g_autoptr(GError) local = NULL;

		if (ours == NULL)
			return FALSE;
		if (unmerged == NULL || *unmerged != '\0')
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "a merge with conflicts is unfinished there");
			return FALSE;
		}
		merged = merge_trees(parent, ai_worktree_get_base(worktree), ours->git_tree, theirs->git_tree, error);
		edits = merged != NULL ? edits_between(parent, ours, theirs, merged, error) : NULL;
		if (edits == NULL)
			return FALSE;
		if (edits->len == 0 || ai_checkpoint_store_apply_edits(parent_store, label, ours->files_tree, edits, &local))
			break;
		/* Somebody saved a file in between: merge with that as well. */
		if (!g_error_matches(local, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG) || attempt == 3)
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return FALSE;
		}
	}
	return ai_worktree_set_taken(worktree, theirs->files_tree, head, error);
}

static gboolean
ai_worktree_isolation_keep(AiAgentIsolation *iface, AiAgent *agent, GError **error)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(iface);
	const gchar *id = ai_agent_get_id(agent);
	g_autoptr(GError) local = NULL;
	g_autoptr(AiWorktree) worktree = find_worktree(self, agent, &local);

	if (worktree == NULL)
	{
		if (local != NULL)
			g_propagate_error(error, g_steal_pointer(&local));
		else
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Agent '%s' has no worktree", id);
		return FALSE;
	}
	if (keep_worktree(self, worktree, id, &local))
		return TRUE;
	remember(self, id, worktree, local->message);
	g_set_error(error, local->domain, local->code,
	            "The work of '%s' was not taken over: %s. It is in %s, on the branch %s", id, local->message,
	            ai_worktree_get_path(worktree),
	            ai_worktree_get_branch(worktree) != NULL ? ai_worktree_get_branch(worktree) : "(none)");
	return FALSE;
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
	iface->keep = ai_worktree_isolation_keep;
	iface->get_diffstat = ai_worktree_isolation_get_diffstat;
}

static void
ai_worktree_isolation_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(object);

	switch (id)
	{
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_SESSION: g_value_set_string(value, self->session); break;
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
		case PROP_SESSION: self->session = g_value_dup_string(value); break;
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
	if (self->session == NULL)
		self->session = g_uuid_string_random();
	self->scope = g_compute_checksum_for_string(G_CHECKSUM_SHA256, self->session, -1);
	self->scope[8] = '\0';
}

static void
ai_worktree_isolation_finalize(GObject *object)
{
	AiWorktreeIsolation *self = AI_WORKTREE_ISOLATION(object);

	g_free(self->directory);
	g_free(self->session);
	g_free(self->scope);
	g_clear_object(&self->worktrees);
	g_hash_table_unref(self->places);
	g_hash_table_unref(self->kept);
	g_hash_table_unref(self->unready);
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
	 * AiWorktreeIsolation:session:
	 *
	 * The session whose agents these are. With the same one after a restart
	 * an agent's worktree is found again; without one it never is.
	 */
	properties[PROP_SESSION] = g_param_spec_string("session", "Session", "Whose agents", NULL, flags);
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
	self->places = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->kept = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->unready = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * ai_worktree_isolation_new:
 * @directory: (type filename): where the parent works
 * @session: (nullable): the session whose agents these are, the same one
 *   after a restart; %NULL when nothing is to be found again
 *
 * An #AiAgentIsolation that gives each agent a linked worktree at the
 * parent's commit. What the parent has not committed is not in there.
 *
 * Afterwards a worktree the agent left anything in stays, until the work is
 * kept -- merged into the parent's files when that can be done without a
 * conflict -- or somebody removes it. Preparing, measuring, keeping and
 * tearing down block: #AiBrigade calls them on a worker.
 *
 * Returns: (transfer full): an isolation
 */
AiWorktreeIsolation *
ai_worktree_isolation_new(const gchar *directory, const gchar *session)
{
	g_return_val_if_fail(directory != NULL, NULL);
	return g_object_new(AI_TYPE_WORKTREE_ISOLATION, "directory", directory, "session", session, NULL);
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
	AiWorktree *worktree;

	g_return_val_if_fail(AI_IS_WORKTREE_ISOLATION(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);
	g_mutex_lock(&self->lock);
	worktree = g_hash_table_lookup(self->places, agent_id);
	if (worktree != NULL)
		g_object_ref(worktree);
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
	gchar *reason;

	g_return_val_if_fail(AI_IS_WORKTREE_ISOLATION(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);
	g_mutex_lock(&self->lock);
	reason = g_strdup(g_hash_table_lookup(self->kept, agent_id));
	g_mutex_unlock(&self->lock);
	return reason;
}

/**
 * ai_worktree_isolation_dup_setup_notice:
 * @self: an isolation
 * @agent_id: an agent's id
 *
 * A new worktree runs the project's approved `run-on-worktree-create`
 * scripts before the agent starts.
 *
 * Returns: (transfer full) (nullable): which of them wait for the person's
 *   approval or failed, for that agent's worktree; %NULL when it is ready
 *
 * Since: 0.32.0
 */
gchar *
ai_worktree_isolation_dup_setup_notice(AiWorktreeIsolation *self, const gchar *agent_id)
{
	gchar *notice;

	g_return_val_if_fail(AI_IS_WORKTREE_ISOLATION(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);
	g_mutex_lock(&self->lock);
	notice = g_strdup(g_hash_table_lookup(self->unready, agent_id));
	g_mutex_unlock(&self->lock);
	return notice;
}
