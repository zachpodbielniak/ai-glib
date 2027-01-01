/*
 * ai-watch-private.h - What a forge said about a pull request
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-watch-private.h is private to ai-glib."
#endif

#include <gio/gio.h>

#include "automation/ai-watch.h"

G_BEGIN_DECLS

typedef enum
{
	AI_WATCH_CHECK_PENDING,
	AI_WATCH_CHECK_PASSED,
	AI_WATCH_CHECK_FAILED
} AiWatchCheckState;

typedef struct
{
	gchar            *name;
	AiWatchCheckState state;
} AiWatchCheck;

typedef struct
{
	gchar      *id;
	AiWatchKind kind;
	gchar      *author;
	gchar      *verdict;   /* "requested changes", or NULL */
	gchar      *body;
	gboolean    own;
} AiWatchRemark;

/* One read. `unchanged` means the forge said so and the rest is empty. */
typedef struct
{
	gboolean   unchanged;
	gchar     *title;
	gchar     *head;
	gboolean   merged;
	gboolean   closed;
	gint       conflict;   /* 1 yes, 0 no, -1 the forge does not know yet */
	GPtrArray *checks;
	GPtrArray *remarks;
	gchar     *comments_error;
} AiWatchSnapshot;

AiWatchSnapshot *
ai_watch_snapshot_new(void);

void
ai_watch_snapshot_free(AiWatchSnapshot *snapshot);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiWatchSnapshot, ai_watch_snapshot_free)

gboolean
ai_watch_forge_check_url(
	const gchar  *url,
	gchar       **canonical,
	GError      **error
);

AiWatchSnapshot *
ai_watch_forge_read(
	const gchar   *url,
	const gchar   *head,
	GHashTable    *etags,
	GCancellable  *cancellable,
	GError       **error
);

G_END_DECLS
