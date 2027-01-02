/*
 * ai-checkpoint-store-private.h - changing files with a way back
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
#error "ai-checkpoint-store-private.h is an internal header"
#endif

#include "vcs/ai-checkpoint-store.h"

G_BEGIN_DECLS

typedef struct
{
	gchar *path;
	gchar *mode;         /* git's: 100644, 100755, 120000 */
	gchar *oid;          /* the exact bytes; NULL deletes the file */
	guint  permissions;  /* 0 for the usual ones */
} AiVcsEdit;

void ai_vcs_edit_free(gpointer data);

/*
 * Makes @edits to the store's worktree the way a restore does: after a
 * safety checkpoint, each file only while it is what that holds. Fails with
 * G_IO_ERROR_WRONG_ETAG when the worktree's exact contents are no longer
 * @expected_state. All or nothing: when one file cannot be changed the
 * others are put back. On failure the files are as they were, or @error
 * names the checkpoint that has them.
 */
gboolean ai_checkpoint_store_apply_edits(
	AiCheckpointStore  *self,
	const gchar        *label,
	const gchar        *expected_state,
	GPtrArray          *edits,
	GError            **error
);

/*
 * For a deleted thread: removes the checkpoints of @session from the
 * repository of each directory in @places that is still there, whether or
 * not its worktree is. Blocks. What cannot be removed stays and is not an
 * error: the thread is gone either way.
 */
gint ai_checkpoints_forget_session(const gchar *const *places, const gchar *session, GCancellable *cancellable);

G_END_DECLS
