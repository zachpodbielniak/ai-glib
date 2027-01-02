/*
 * ai-gui-claim.h - Who runs the turns of a conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * ai_thread_claim(), off the main loop. One program at a time has a
 * thread: this window, ai-tui, or a process without one. GTK-free.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

typedef struct
{
	gint      fd;       /* ours while it is open; -1 when somebody else's */
	gchar    *holder;   /* that program's name; NULL: one without a window */
	gboolean  asks;     /* nobody runs it, and it waits for an answer */
	gchar    *error;    /* it could not be found out; not ours then */
} AiGuiClaim;

void
ai_gui_claim_free(AiGuiClaim *claim);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiGuiClaim, ai_gui_claim_free)

/* Takes claim->fd; what is freed after this does not close it. */
gint
ai_gui_claim_steal_fd(AiGuiClaim *claim);

/* A sentence for a window that may only read; NULL when it is ours. */
gchar *
ai_gui_claim_dup_reason(const AiGuiClaim *claim);

/**
 * ai_gui_claim_async:
 * @store: (nullable): the thread store's directory
 * @id: the thread
 * @stop: ask the one that has it to stop, and wait for that
 * @wait_ms: how long to wait for it
 *
 * Without @stop, a thread that stopped to ask something is not taken: its
 * answer is carried out by a process of its own, which needs the claim.
 * With it, the question is dropped.
 */
void
ai_gui_claim_async(
	const gchar         *store,
	const gchar         *id,
	gboolean             stop,
	guint                wait_ms,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* NULL only when it was cancelled. */
AiGuiClaim *
ai_gui_claim_finish(
	GAsyncResult  *result,
	GError       **error
);

/* Gives @interaction's answer to the thread it was asked in and lets it go
 * on. An error names what is asked instead by now. */
void
ai_gui_claim_answer_async(
	const gchar         *store,
	const gchar         *id,
	AiInteraction       *interaction,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_gui_claim_answer_finish(
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS
