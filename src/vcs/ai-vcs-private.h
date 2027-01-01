/*
 * ai-vcs-private.h - running git, and touching files without leaving the tree
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-vcs-private.h is an internal header"
#endif

#include <gio/gio.h>
#include <sys/stat.h>

G_BEGIN_DECLS

#define AI_VCS_LOCAL_TIMEOUT_MS (120 * 1000)
#define AI_VCS_NETWORK_TIMEOUT_MS (10 * 60 * 1000)
#define AI_VCS_CONNECTOR_TIMEOUT_MS (30 * 1000)
#define AI_VCS_MAX_OUTPUT (256u * 1024 * 1024)

/* ---- processes --------------------------------------------------- */

typedef enum
{
	AI_VCS_RUN_DEFAULT   = 0,
	/* Output past max_output ends the program and is reported, not an error. */
	AI_VCS_RUN_TRUNCATE  = 1 << 0,
	/* A non-zero exit is an answer: AiVcsOutput:status holds it. */
	AI_VCS_RUN_ANY_EXIT  = 1 << 1,
	/* The program may run the repository's own hooks (commit, push). */
	AI_VCS_RUN_HOOKS     = 1 << 2,
	/* Connector rule: stderr may hold a credential, so never repeat it. */
	AI_VCS_RUN_CONNECTOR = 1 << 3
} AiVcsRunFlags;

typedef struct
{
	GBytes   *data;
	gchar    *err;
	gint      status;
	gboolean  truncated;
} AiVcsOutput;

void ai_vcs_output_clear(AiVcsOutput *self);
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(AiVcsOutput, ai_vcs_output_clear)

typedef struct
{
	const gchar         *cwd;
	const gchar *const  *env;        /* "KEY=VALUE", NULL-terminated */
	GBytes              *input;
	gint                 timeout_ms; /* 0: AI_VCS_LOCAL_TIMEOUT_MS */
	gsize                max_output; /* 0: AI_VCS_MAX_OUTPUT */
	AiVcsRunFlags        flags;
} AiVcsRun;

/* Any program. Blocks; workers only. */
gboolean ai_vcs_exec(
	const AiVcsRun       *run,
	const gchar *const   *argv,
	GCancellable         *cancellable,
	AiVcsOutput          *out,
	GError              **error
);

/* git -C cwd <args>, without hooks, prompts, pagers or optional locks. */
gboolean ai_vcs_git(
	const AiVcsRun       *run,
	const gchar *const   *args,
	GCancellable         *cancellable,
	AiVcsOutput          *out,
	GError              **error
);

/* One answer with its final newline removed, or NULL with @error set. */
gchar *ai_vcs_git_line(
	const gchar   *cwd,
	GCancellable  *cancellable,
	GError       **error,
	...
) G_GNUC_NULL_TERMINATED;

/* Whether git exited 0. Spawn trouble and cancellation are FALSE too. */
gboolean ai_vcs_git_ok(
	const gchar   *cwd,
	GCancellable  *cancellable,
	...
) G_GNUC_NULL_TERMINATED;

/* The bytes as a string, "" when there are none. */
gchar *ai_vcs_bytes_text(GBytes *data);

/* Splits NUL-separated output; the last empty piece is dropped. */
GPtrArray *ai_vcs_split_nul(GBytes *data);

/* Removes user:password@ from every URL in @text. */
gchar *ai_vcs_redact(const gchar *text);

/* ---- repositories ------------------------------------------------ */

typedef struct
{
	gchar *root;       /* top of this worktree, physical path */
	gchar *git_dir;    /* this worktree's own git directory */
	gchar *common_dir; /* shared by every worktree: the project identity */
	gchar *private_dir;/* <git_dir>/ai-glib */
	gboolean sha256;
} AiVcsRepo;

AiVcsRepo *ai_vcs_repo_open(const gchar *directory, GCancellable *cancellable, GError **error);
void ai_vcs_repo_free(AiVcsRepo *self);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiVcsRepo, ai_vcs_repo_free)

/* 40 or 64 zeros. */
const gchar *ai_vcs_repo_zero_oid(AiVcsRepo *self);
gboolean ai_vcs_oid_is_valid(const gchar *oid);

/* The contents of each object id, NULL where it is missing. Objects past
 * @max_each bytes are an error. */
GPtrArray *ai_vcs_repo_read_objects(
	AiVcsRepo     *self,
	GPtrArray     *oids,
	gsize          max_each,
	GCancellable  *cancellable,
	GError       **error
);

/* The size of each object id, -1 where it is missing. */
GArray *ai_vcs_repo_object_sizes(
	AiVcsRepo     *self,
	GPtrArray     *oids,
	GCancellable  *cancellable,
	GError       **error
);

/* origin's default branch, or a local main or master; NULL with @error. */
gchar *ai_vcs_default_base(AiVcsRepo *repo, GCancellable *cancellable, GError **error);

/* Worktree root holding @directory by looking for .git, or NULL. */
gchar *ai_vcs_find_root(const gchar *directory);

/* A lock between processes on private_dir; -1 with @error when not had. */
gint ai_vcs_repo_lock(AiVcsRepo *self, GCancellable *cancellable, GError **error);
void ai_vcs_unlock(gint fd);

/*
 * Ids of live sessions, other than @own_id, whose directory is in @root's
 * worktree. @registry NULL is the default one.
 */
GPtrArray *ai_vcs_live_sessions(const gchar *registry, const gchar *root, const gchar *own_id);

/* ---- files beneath a root ---------------------------------------- */

/* Relative, no empty, "." or ".." component, and never inside .git. */
gboolean ai_vcs_path_is_safe(const gchar *path);

/*
 * The directory that holds @path below @root_fd, opened one component at a
 * time without following a symlink. @leaf is the last component. With
 * @create missing directories are made.
 */
gint ai_vcs_open_parent(
	gint           root_fd,
	const gchar   *path,
	gboolean       create,
	gchar        **leaf,
	GError       **error
);

/* Git's blob id of the file or symlink @leaf; NULL when it is neither. */
gchar *ai_vcs_hash_at(gint dir_fd, const gchar *leaf, gboolean sha256, struct stat *st);

/* A regular file of at most @max bytes, checked on the descriptor. */
GBytes *ai_vcs_read_regular(gint dir_fd, const gchar *name, gsize max, GError **error);

/* Percent-escapes bytes JSON cannot hold, and back. */
gchar *ai_vcs_escape_path(const gchar *path);
gchar *ai_vcs_unescape_path(const gchar *text);

/* A path for people: valid UTF-8 with control characters spelled out. */
gchar *ai_vcs_display_path(const gchar *path);

gchar *ai_vcs_state_dir(const gchar *override, const gchar *leaf);

/* A session id as a ref component: itself when that is safe, else a hash. */
gchar *ai_vcs_ref_component(const gchar *session);

/* ---- blocking functions as async ones ----------------------------- */

/*
 * @func returns what the finish function hands out; NULL means @error is
 * set. Booleans are GINT_TO_POINTER(TRUE).
 */
typedef gpointer (*AiVcsFunc)(
	gpointer       source,
	gpointer       data,
	GCancellable  *cancellable,
	GError       **error
);

void ai_vcs_run_async(
	gpointer             source,
	gpointer             tag,
	AiVcsFunc            func,
	gpointer             data,
	GDestroyNotify       data_free,
	GDestroyNotify       result_free,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gpointer ai_vcs_run_finish(
	gpointer       source,
	gpointer       tag,
	GAsyncResult  *result,
	GError       **error
);

/* What ai_vcs_run_async() was given as @data, in the finish function. */
gpointer ai_vcs_result_data(GAsyncResult *result);

/* For lists, where an empty answer is NULL and not an error. */
typedef struct
{
	GList *list;
} AiVcsList;

AiVcsList *ai_vcs_list_new(GList *list);
void ai_vcs_list_free_objects(gpointer data);
GList *ai_vcs_list_steal(AiVcsList *self);

G_END_DECLS
