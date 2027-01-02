/*
 * ai-repository-set-private.h - worktrees of a set, where they were asked for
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
#error "ai-repository-set-private.h is an internal header"
#endif

#include "vcs/ai-repository-set.h"

G_BEGIN_DECLS

/*
 * ai_repository_set_create_worktrees() with AiWorktrees' root and prefix,
 * each %NULL for the usual, and where the folder that holds them goes.
 */
GList *ai_repository_set_create_worktrees_in(
	AiRepositorySet    *self,
	AiWorktreeOptions  *options,
	const gchar        *where,
	const gchar        *prefix,
	gchar             **out_folder,
	GCancellable       *cancellable,
	GError            **error
);

G_END_DECLS
