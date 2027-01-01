/*
 * ai-vcs-snapshot-private.h - what is on disk right now, as git trees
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
#error "ai-vcs-snapshot-private.h is an internal header"
#endif

#include "vcs/ai-vcs-private.h"

G_BEGIN_DECLS

typedef struct
{
	gchar *path;
	gchar *reason;
	gint64 size;
} AiVcsSkipped;

typedef struct
{
	gchar    *path;
	gchar    *commit;
	gboolean  dirty;
} AiVcsSubmodule;

typedef struct
{
	gint64  max_file;        /* an untracked file larger than this is skipped */
	gint64  max_total;       /* of all untracked files together */
	guint   max_untracked;   /* how many of them */
} AiVcsSnapshotLimits;

/*
 * Two trees of one moment.
 *
 * files_tree holds the exact bytes on disk: no end-of-line conversion, no
 * clean filter. It is what a restore writes back, so a file with mixed line
 * endings returns with mixed line endings.
 *
 * git_tree holds what `git add` would store, so it can be compared with any
 * commit. The two are the same tree in a repository without conversions.
 */
typedef struct
{
	gchar      *files_tree;
	gchar      *git_tree;
	GPtrArray  *skipped;     /* AiVcsSkipped */
	GPtrArray  *submodules;  /* AiVcsSubmodule */
	GPtrArray  *ignored;     /* paths; a whole directory ends in "/" */
	gboolean    ignored_complete;
	guint       base_mode;   /* 0644 or 0664, whichever is usual here */
	GHashTable *modes;       /* path -> permission bits, when unusual */
} AiVcsSnapshot;

void ai_vcs_snapshot_free(AiVcsSnapshot *self);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiVcsSnapshot, ai_vcs_snapshot_free)

/*
 * Writes objects, and temporary files in the repository's private
 * directory; never the index, HEAD, a branch or a file in the worktree.
 * The caller holds ai_vcs_repo_lock().
 */
AiVcsSnapshot *ai_vcs_snapshot_take(
	AiVcsRepo                  *repo,
	const AiVcsSnapshotLimits  *limits,
	GCancellable               *cancellable,
	GError                    **error
);

/* The same under the lock, for callers that only want git_tree. */
gchar *ai_vcs_snapshot_git_tree(AiVcsRepo *repo, GCancellable *cancellable, GError **error);

extern const AiVcsSnapshotLimits ai_vcs_default_limits;

G_END_DECLS
