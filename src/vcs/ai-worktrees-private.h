/*
 * ai-worktrees-private.h - what the agents' isolation needs of a worktree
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
#error "ai-worktrees-private.h is an internal header"
#endif

#include "vcs/ai-worktrees.h"

G_BEGIN_DECLS

/* The newest worktree recorded for exactly @session, NULL when there is
 * none; @error only when they could not be listed. */
AiWorktree *ai_worktrees_find_for_session(
	AiWorktrees   *self,
	const gchar   *session,
	GCancellable  *cancellable,
	GError       **error
);

/*
 * Records that everything in the worktree was taken out of it while its
 * exact contents were @state and its commit @head. While that still holds,
 * its changes and commits no longer keep it from being removed; a branch
 * with commits of its own stays even so.
 */
gboolean ai_worktree_set_taken(AiWorktree *self, const gchar *state, const gchar *head, GError **error);

G_END_DECLS
