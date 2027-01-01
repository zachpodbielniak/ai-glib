/*
 * ai-thread-private.h - A thread's inbox, as its runner reads it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-thread-private.h is private to ai-glib."
#endif

#include "automation/ai-thread.h"

G_BEGIN_DECLS

typedef struct
{
	gchar       *name;    /* the file, which is also the order */
	AiThreadPost kind;
	gchar       *text;
} AiThreadItem;

void
ai_thread_item_free(AiThreadItem *item);

GList *
ai_thread_read_inbox(
	const gchar *store,
	const gchar *id,
	GHashTable  *seen
);

void
ai_thread_drop_item(
	const gchar *store,
	const gchar *id,
	const gchar *name
);

G_END_DECLS
