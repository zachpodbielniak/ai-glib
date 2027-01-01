/*
 * ai-diff-source.c - The diffs a session is asked for
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every diff is made between two trees. "The files on disk" become a tree
 * first, so lines that are loaded minutes later still belong to the list
 * that was shown, whatever has been written since.
 */

#include "vcs/ai-diff-source.h"
#include "vcs/ai-checkpoint-store.h"
#include "vcs/ai-diff-private.h"
#include "vcs/ai-vcs-snapshot-private.h"

#include <string.h>

/* ---- AiDiffCommit ------------------------------------------------------ */

struct _AiDiffCommit
{
	GObject  parent_instance;
	gchar   *id;
	gchar   *subject;
	gchar   *author;
	gint64   time;
};
G_DEFINE_TYPE(AiDiffCommit, ai_diff_commit, G_TYPE_OBJECT)

static void
ai_diff_commit_finalize(GObject *object)
{
	AiDiffCommit *self = AI_DIFF_COMMIT(object);

	g_free(self->id);
	g_free(self->subject);
	g_free(self->author);
	G_OBJECT_CLASS(ai_diff_commit_parent_class)->finalize(object);
}

static void
ai_diff_commit_class_init(AiDiffCommitClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_diff_commit_finalize;
}

static void
ai_diff_commit_init(AiDiffCommit *self)
{
	(void)self;
}

/**
 * ai_diff_commit_get_id:
 * @self: a commit
 *
 * Returns: (transfer none): its full id
 */
const gchar *
ai_diff_commit_get_id(AiDiffCommit *self)
{
	g_return_val_if_fail(AI_IS_DIFF_COMMIT(self), NULL);
	return self->id;
}

/**
 * ai_diff_commit_get_subject:
 * @self: a commit
 *
 * Returns: (transfer none): the first line of its message
 */
const gchar *
ai_diff_commit_get_subject(AiDiffCommit *self)
{
	g_return_val_if_fail(AI_IS_DIFF_COMMIT(self), NULL);
	return self->subject;
}

/**
 * ai_diff_commit_get_author:
 * @self: a commit
 *
 * Returns: (transfer none): its author's name
 */
const gchar *
ai_diff_commit_get_author(AiDiffCommit *self)
{
	g_return_val_if_fail(AI_IS_DIFF_COMMIT(self), NULL);
	return self->author;
}

/**
 * ai_diff_commit_get_time:
 * @self: a commit
 *
 * Returns: when it was committed, in seconds since 1970
 */
gint64
ai_diff_commit_get_time(AiDiffCommit *self)
{
	g_return_val_if_fail(AI_IS_DIFF_COMMIT(self), 0);
	return self->time;
}

/* ---- AiDiffSource ------------------------------------------------------ */

struct _AiDiffSource
{
	GObject   parent_instance;
	gchar    *directory;
	gchar    *session;
	guint     context_lines;
	gboolean  ignore_whitespace;
	gint64    max_file_size;
};
G_DEFINE_TYPE(AiDiffSource, ai_diff_source, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_DIRECTORY,
	PROP_SESSION,
	PROP_CONTEXT_LINES,
	PROP_IGNORE_WHITESPACE,
	PROP_MAX_FILE_SIZE,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

static void
ai_diff_source_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiDiffSource *self = AI_DIFF_SOURCE(object);

	switch (id)
	{
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_SESSION: g_value_set_string(value, self->session); break;
		case PROP_CONTEXT_LINES: g_value_set_uint(value, self->context_lines); break;
		case PROP_IGNORE_WHITESPACE: g_value_set_boolean(value, self->ignore_whitespace); break;
		case PROP_MAX_FILE_SIZE: g_value_set_int64(value, self->max_file_size); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_diff_source_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiDiffSource *self = AI_DIFF_SOURCE(object);

	switch (id)
	{
		case PROP_DIRECTORY: self->directory = g_value_dup_string(value); break;
		case PROP_SESSION: self->session = g_value_dup_string(value); break;
		case PROP_CONTEXT_LINES: self->context_lines = g_value_get_uint(value); break;
		case PROP_IGNORE_WHITESPACE: self->ignore_whitespace = g_value_get_boolean(value); break;
		case PROP_MAX_FILE_SIZE: self->max_file_size = g_value_get_int64(value); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_diff_source_finalize(GObject *object)
{
	AiDiffSource *self = AI_DIFF_SOURCE(object);

	g_free(self->directory);
	g_free(self->session);
	G_OBJECT_CLASS(ai_diff_source_parent_class)->finalize(object);
}

static void
ai_diff_source_class_init(AiDiffSourceClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	const GParamFlags once = G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS;
	const GParamFlags flags = G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS;

	object_class->get_property = ai_diff_source_get_property;
	object_class->set_property = ai_diff_source_set_property;
	object_class->finalize = ai_diff_source_finalize;
	/**
	 * AiDiffSource:directory:
	 *
	 * Any directory of the worktree.
	 */
	properties[PROP_DIRECTORY] = g_param_spec_string("directory", "Directory", "A directory of the worktree",
	                                                 NULL, once);
	/**
	 * AiDiffSource:session:
	 *
	 * Whose turns are meant; %NULL when only git's own diffs are wanted.
	 */
	properties[PROP_SESSION] = g_param_spec_string("session", "Session", "The session with the turns", NULL, once);
	/**
	 * AiDiffSource:context-lines:
	 *
	 * Unchanged lines around each change.
	 */
	properties[PROP_CONTEXT_LINES] = g_param_spec_uint("context-lines", "Context lines", "Unchanged lines shown",
	                                                   0, 1000000, 3, flags);
	/**
	 * AiDiffSource:ignore-whitespace:
	 *
	 * Whether lines that differ only in blanks are equal.
	 */
	properties[PROP_IGNORE_WHITESPACE] = g_param_spec_boolean("ignore-whitespace", "Ignore whitespace",
	                                                          "Whether blanks matter", FALSE, flags);
	/**
	 * AiDiffSource:max-file-size:
	 *
	 * A file with a side larger than this is listed but its lines are not read.
	 */
	properties[PROP_MAX_FILE_SIZE] = g_param_spec_int64("max-file-size", "Maximum file size",
	                                                    "Largest file whose lines are read", 1, G_MAXINT32,
	                                                    8 * 1024 * 1024, flags);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_diff_source_init(AiDiffSource *self)
{
	(void)self;
}

/**
 * ai_diff_source_new:
 * @directory: (type filename): a directory of a git worktree
 * @session: (nullable): the session whose turns may be asked for
 *
 * Returns: (transfer full): a source
 */
AiDiffSource *
ai_diff_source_new(const gchar *directory, const gchar *session)
{
	g_return_val_if_fail(directory != NULL, NULL);
	return g_object_new(AI_TYPE_DIFF_SOURCE, "directory", directory, "session", session, NULL);
}

/* What a job needs, copied: properties may change while it runs. */
typedef struct
{
	gchar         *directory;
	gchar         *session;
	AiDiffLimits   limits;
	AiDiffKind     kind;
	gchar         *argument;
	gchar         *other;
	gchar         *title;
	guint          count;
} Request;

static Request *
request_new(AiDiffSource *self)
{
	Request *request = g_new0(Request, 1);

	request->directory = g_strdup(self->directory);
	request->session = g_strdup(self->session);
	request->limits = ai_diff_default_limits;
	request->limits.context_lines = self->context_lines;
	request->limits.ignore_whitespace = self->ignore_whitespace;
	request->limits.max_file_size = (gsize)self->max_file_size;
	return request;
}

static void
request_free(gpointer data)
{
	Request *request = data;

	g_free(request->directory);
	g_free(request->session);
	g_free(request->argument);
	g_free(request->other);
	g_free(request->title);
	g_free(request);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Request, request_free)

static gchar *
empty_tree(AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	return ai_vcs_git_line(repo->root, cancellable, error, "hash-object", "-w", "-t", "tree", "/dev/null", NULL);
}

static gchar *
resolve_commit(AiVcsRepo *repo, const gchar *name, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *spec = g_strconcat(name, "^{commit}", NULL);
	gchar *oid = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet",
	                             "--end-of-options", spec, NULL);

	if (oid == NULL && !g_cancellable_set_error_if_cancelled(cancellable, error))
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no commit called %s", name);
	return oid;
}

/*
 * What a branch is usually compared with: the remote's default branch, then
 * a local main or master.
 */
static gchar *
default_base(AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	static const gchar *const names[] = { "origin/main", "origin/master", "main", "master" };
	gchar *name = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet",
	                              "--abbrev-ref", "origin/HEAD", NULL);
	guint i;

	if (name != NULL && *name != '\0' && !g_str_equal(name, "origin/HEAD"))
		return name;
	g_free(name);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		if (ai_vcs_git_ok(repo->root, cancellable, "rev-parse", "--verify", "--quiet", names[i], NULL))
			return g_strdup(names[i]);
	if (!g_cancellable_set_error_if_cancelled(cancellable, error))
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                    "No main branch was found to compare with; name one");
	return NULL;
}

static AiDiff *
load_turn(Request *request, AiVcsRepo *repo, gint turn, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiCheckpointStore) store = NULL;
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpoint) after = NULL;
	g_autofree gchar *now = NULL;
	g_autofree gchar *title = NULL;

	if (request->session == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A turn belongs to a session");
		return NULL;
	}
	store = ai_checkpoint_store_new(request->directory, request->session);
	if (turn < 0)
	{
		GError *local = NULL;

		turn = ai_checkpoint_store_get_last_turn(store, cancellable, &local);
		if (local != NULL)
		{
			g_propagate_error(error, local);
			return NULL;
		}
		if (turn < 0)
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No turn has a checkpoint yet");
			return NULL;
		}
	}
	before = ai_checkpoint_store_get_for_turn(store, turn, AI_CHECKPOINT_BEFORE_TURN, cancellable, error);
	if (before == NULL)
		return NULL;
	after = ai_checkpoint_store_get_for_turn(store, turn, AI_CHECKPOINT_AFTER_TURN, cancellable, NULL);
	/* A turn that is still running has no end yet: up to now, then. */
	if (after == NULL && (now = ai_vcs_snapshot_git_tree(repo, cancellable, error)) == NULL)
		return NULL;
	title = g_strdup_printf(after != NULL ? "Turn %d" : "Turn %d, so far", turn);
	return ai_diff_new_from_trees(repo, ai_checkpoint_get_tree(before),
	                              after != NULL ? ai_checkpoint_get_tree(after) : now, title, &request->limits,
	                              cancellable, error);
}

static AiDiff *
load_kind(Request *request, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = ai_vcs_repo_open(request->directory, cancellable, error);
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;
	g_autofree gchar *title = NULL;

	if (repo == NULL)
		return NULL;
	switch (request->kind)
	{
		case AI_DIFF_KIND_LATEST_TURN:
			return load_turn(request, repo, -1, cancellable, error);
		case AI_DIFF_KIND_TURN:
		{
			gchar *end = NULL;
			guint64 turn = request->argument != NULL ? g_ascii_strtoull(request->argument, &end, 10) : 0;

			if (end == NULL || end == request->argument || *end != '\0' || turn > G_MAXINT)
			{
				g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A turn is a number");
				return NULL;
			}
			return load_turn(request, repo, (gint)turn, cancellable, error);
		}
		case AI_DIFF_KIND_BRANCH:
		{
			g_autofree gchar *base = request->argument != NULL ? g_strdup(request->argument)
				: default_base(repo, cancellable, error);
			g_autofree gchar *base_commit = base != NULL ? resolve_commit(repo, base, cancellable, error) : NULL;

			if (base_commit == NULL)
				return NULL;
			from = ai_vcs_git_line(repo->root, cancellable, NULL, "merge-base", base_commit, "HEAD", NULL);
			if (from == NULL)
			{
				if (!g_cancellable_set_error_if_cancelled(cancellable, error))
					g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
					            "This branch and %s have no commit in common", base);
				return NULL;
			}
			to = ai_vcs_snapshot_git_tree(repo, cancellable, error);
			title = g_strdup_printf("Since %s", base);
			break;
		}
		case AI_DIFF_KIND_COMMIT:
		{
			g_autofree gchar *parent = NULL;
			g_autofree gchar *short_id = NULL;

			if (request->argument == NULL)
			{
				g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Name a commit");
				return NULL;
			}
			to = resolve_commit(repo, request->argument, cancellable, error);
			if (to == NULL)
				return NULL;
			parent = g_strconcat(to, "^1", NULL);
			from = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet", parent, NULL);
			if (from == NULL)
				from = empty_tree(repo, cancellable, error);
			short_id = g_strndup(to, 10);
			title = g_strdup_printf("Commit %s", short_id);
			break;
		}
		case AI_DIFF_KIND_UNCOMMITTED:
		default:
			from = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet", "HEAD", NULL);
			if (from == NULL)
				from = empty_tree(repo, cancellable, error);
			if (from == NULL)
				return NULL;
			to = ai_vcs_snapshot_git_tree(repo, cancellable, error);
			title = g_strdup("Uncommitted changes");
			break;
	}
	if (from == NULL || to == NULL)
		return NULL;
	return ai_diff_new_from_trees(repo, from, to, title, &request->limits, cancellable, error);
}

/**
 * ai_diff_source_load:
 * @self: a source
 * @kind: which diff
 * @argument: (nullable): what @kind needs, if anything
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Lists the files. Their lines are read by ai_diff_file_load(). Blocks.
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_diff_source_load(AiDiffSource *self, AiDiffKind kind, const gchar *argument, GCancellable *cancellable,
                    GError **error)
{
	g_autoptr(Request) request = NULL;

	g_return_val_if_fail(AI_IS_DIFF_SOURCE(self), NULL);
	request = request_new(self);
	request->kind = kind;
	request->argument = g_strdup(argument);
	return load_kind(request, cancellable, error);
}

static gpointer
do_load(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	(void)source;
	return load_kind(data, cancellable, error);
}

/**
 * ai_diff_source_load_async:
 * @self: a source
 * @kind: which diff
 * @argument: (nullable): what @kind needs, if anything
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_diff_source_load() on a worker.
 */
void
ai_diff_source_load_async(
	AiDiffSource         *self,
	AiDiffKind            kind,
	const gchar          *argument,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	Request *request;

	g_return_if_fail(AI_IS_DIFF_SOURCE(self));
	request = request_new(self);
	request->kind = kind;
	request->argument = g_strdup(argument);
	ai_vcs_run_async(self, ai_diff_source_load_async, do_load, request, request_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_diff_source_load_finish:
 * @self: a source
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_diff_source_load_finish(AiDiffSource *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_diff_source_load_async, result, error);
}

/* A tree or a commit, by name or id; NULL is the files on disk. */
static gchar *
resolve_tree(AiVcsRepo *repo, const gchar *name, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *spec = NULL;
	gchar *oid;

	if (name == NULL)
		return ai_vcs_snapshot_git_tree(repo, cancellable, error);
	spec = g_strconcat(name, "^{tree}", NULL);
	oid = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet", "--end-of-options",
	                      spec, NULL);
	if (oid == NULL && !g_cancellable_set_error_if_cancelled(cancellable, error))
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no commit or tree called %s", name);
	return oid;
}

static gpointer
do_between(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	Request *request = data;
	g_autoptr(AiVcsRepo) repo = ai_vcs_repo_open(request->directory, cancellable, error);
	g_autofree gchar *from = repo != NULL ? resolve_tree(repo, request->argument, cancellable, error) : NULL;
	g_autofree gchar *to = from != NULL ? resolve_tree(repo, request->other, cancellable, error) : NULL;

	(void)source;
	return to != NULL ? ai_diff_new_from_trees(repo, from, to, request->title, &request->limits, cancellable, error)
	                  : NULL;
}

/**
 * ai_diff_source_between:
 * @self: a source
 * @from: (nullable): a commit, a branch or ai_checkpoint_get_tree(); %NULL
 *   for the files on disk
 * @to: (nullable): the same
 * @title: (nullable): a heading
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Compares any two moments. Blocks.
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_diff_source_between(AiDiffSource *self, const gchar *from, const gchar *to, const gchar *title,
                       GCancellable *cancellable, GError **error)
{
	g_autoptr(Request) request = NULL;

	g_return_val_if_fail(AI_IS_DIFF_SOURCE(self), NULL);
	request = request_new(self);
	request->argument = g_strdup(from);
	request->other = g_strdup(to);
	request->title = g_strdup(title);
	return do_between(self, request, cancellable, error);
}

/**
 * ai_diff_source_between_async:
 * @self: a source
 * @from: (nullable): as for ai_diff_source_between()
 * @to: (nullable): as for ai_diff_source_between()
 * @title: (nullable): a heading
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_diff_source_between() on a worker.
 */
void
ai_diff_source_between_async(
	AiDiffSource         *self,
	const gchar          *from,
	const gchar          *to,
	const gchar          *title,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	Request *request;

	g_return_if_fail(AI_IS_DIFF_SOURCE(self));
	request = request_new(self);
	request->argument = g_strdup(from);
	request->other = g_strdup(to);
	request->title = g_strdup(title);
	ai_vcs_run_async(self, ai_diff_source_between_async, do_between, request, request_free, g_object_unref,
	                 cancellable, callback, user_data);
}

/**
 * ai_diff_source_between_finish:
 * @self: a source
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_diff_source_between_finish(AiDiffSource *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_diff_source_between_async, result, error);
}

/* ---- commits -------------------------------------------------------------- */

static gpointer
do_commits(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	Request *request = data;
	g_autoptr(AiVcsRepo) repo = ai_vcs_repo_open(request->directory, cancellable, error);
	g_autofree gchar *count = g_strdup_printf("-n%u", request->count);
	const gchar *args[] = {
		"log", "-z", "--no-show-signature", "--no-color", "--encoding=UTF-8", "--format=%H%n%ct%n%an%n%s", count,
		"HEAD", "--", NULL
	};
	g_autoptr(GPtrArray) records = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	GList *list = NULL;
	guint i;

	(void)source;
	if (repo == NULL)
		return NULL;
	if (!ai_vcs_git_ok(repo->root, cancellable, "rev-parse", "--verify", "--quiet", "HEAD", NULL))
		return g_cancellable_set_error_if_cancelled(cancellable, error) ? NULL : ai_vcs_list_new(NULL);
	run.cwd = repo->root;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	records = ai_vcs_split_nul(out.data);
	for (i = 0; i < records->len; i++)
	{
		g_auto(GStrv) fields = g_strsplit(g_ptr_array_index(records, i), "\n", 4);
		AiDiffCommit *commit;

		if (g_strv_length(fields) != 4)
			continue;
		commit = g_object_new(AI_TYPE_DIFF_COMMIT, NULL);
		commit->id = g_strdup(fields[0]);
		commit->time = g_ascii_strtoll(fields[1], NULL, 10);
		commit->author = ai_vcs_display_path(fields[2]);
		commit->subject = ai_vcs_display_path(fields[3]);
		list = g_list_prepend(list, commit);
	}
	return ai_vcs_list_new(g_list_reverse(list));
}

/**
 * ai_diff_source_list_commits:
 * @self: a source
 * @limit: how many at most; 0 for 100
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * For a list to pick an %AI_DIFF_KIND_COMMIT from. Blocks.
 *
 * Returns: (transfer full) (element-type AiDiffCommit) (nullable): the
 *   newest commits of HEAD, newest first; %NULL without @error when there
 *   are none
 */
GList *
ai_diff_source_list_commits(AiDiffSource *self, guint limit, GCancellable *cancellable, GError **error)
{
	g_autoptr(Request) request = NULL;

	g_return_val_if_fail(AI_IS_DIFF_SOURCE(self), NULL);
	request = request_new(self);
	request->count = limit != 0 ? limit : 100;
	return ai_vcs_list_steal(do_commits(self, request, cancellable, error));
}

/**
 * ai_diff_source_list_commits_async:
 * @self: a source
 * @limit: how many at most; 0 for 100
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_diff_source_list_commits() on a worker.
 */
void
ai_diff_source_list_commits_async(AiDiffSource *self, guint limit, GCancellable *cancellable,
                                  GAsyncReadyCallback callback, gpointer user_data)
{
	Request *request;

	g_return_if_fail(AI_IS_DIFF_SOURCE(self));
	request = request_new(self);
	request->count = limit != 0 ? limit : 100;
	ai_vcs_run_async(self, ai_diff_source_list_commits_async, do_commits, request, request_free,
	                 ai_vcs_list_free_objects, cancellable, callback, user_data);
}

/**
 * ai_diff_source_list_commits_finish:
 * @self: a source
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiDiffCommit) (nullable): the
 *   commits, newest first
 */
GList *
ai_diff_source_list_commits_finish(AiDiffSource *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_diff_source_list_commits_async, result, error));
}

/**
 * ai_diff_source_dup_default_base:
 * @self: a source
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): what %AI_DIFF_KIND_BRANCH compares with
 *   when it is not told, such as `origin/main`
 */
gchar *
ai_diff_source_dup_default_base(AiDiffSource *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;

	g_return_val_if_fail(AI_IS_DIFF_SOURCE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	return repo != NULL ? default_base(repo, cancellable, error) : NULL;
}
