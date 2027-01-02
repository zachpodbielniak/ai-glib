/*
 * ai-gui-session-store.h - The sessions in the window, over AiThreadStore
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiThreadStore is the only memory; this is the list a window shows of
 * it, and the one place that knows when something has to be written.
 * Nothing here touches the disk on the main loop.
 */

#pragma once

#include <gio/gio.h>

#include "ai-gui-session.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_SESSION_STORE (ai_gui_session_store_get_type())

G_DECLARE_FINAL_TYPE(AiGuiSessionStore, ai_gui_session_store,
                     AI_GUI, SESSION_STORE, GObject)

/**
 * ai_gui_session_store_new:
 * @directory: (nullable): where threads live, or %NULL for the default
 *
 * A directory rather than a fixed path so a test can point the store
 * somewhere of its own.
 *
 * Signals:
 *  - ::loaded (guint): the list is there; how many
 *  - ::notice (AiGuiSession or %NULL, text): one sentence for the person
 *  - ::turn-started, ::turn-finished, ::agent-finished, ::builtin-command:
 *    those of every session, with the session in front
 *
 * Returns: (transfer full): the store
 */
AiGuiSessionStore *
ai_gui_session_store_new(const gchar *directory);

AiThreadStore *
ai_gui_session_store_get_threads(AiGuiSessionStore *self);

/* Made when first asked for. */
AiThreadIndex *
ai_gui_session_store_get_index(AiGuiSessionStore *self);

/**
 * ai_gui_session_store_load:
 * @self: a store
 * @options: the options a restored session inherits
 *
 * Takes over what an older ai-gui kept in files of its own, reads every
 * record and watches for changes by other processes. ::loaded when done.
 * Sessions with loops or goals are opened, so that those run.
 */
void
ai_gui_session_store_load(
	AiGuiSessionStore  *self,
	const AiGuiOptions *options
);

/* What every session gets. Before ai_gui_session_store_load(). */
void
ai_gui_session_store_set_services(
	AiGuiSessionStore *self,
	AiApprovalStore   *approvals,
	AiModelCatalog    *catalog,
	AiUsageLedger     *ledger,
	AiTextGenerator   *generator
);

/**
 * AiGuiInteractionFunc:
 *
 * Returns: %TRUE to take @interaction; see AiGuiSession::interaction
 */
typedef gboolean (*AiGuiInteractionFunc)(
	AiGuiSession  *session,
	AiInteraction *interaction,
	gpointer       user_data
);

/**
 * ai_gui_session_store_set_interaction_func:
 * @func: (nullable): who shows requests, of all sessions and for all
 *   windows
 *
 * With none, agents are told that nobody can be asked.
 */
void
ai_gui_session_store_set_interaction_func(
	AiGuiSessionStore    *self,
	AiGuiInteractionFunc  func,
	gpointer              user_data
);

void
ai_gui_session_store_add(
	AiGuiSessionStore *self,
	AiGuiSession      *session
);

/* Into the trash; ai_gui_session_store_undo_remove() brings it back. */
gboolean
ai_gui_session_store_remove(
	AiGuiSessionStore *self,
	AiGuiSession      *session
);

/* FALSE when nothing was removed. The session arrives with ::items-changed. */
gboolean
ai_gui_session_store_undo_remove(AiGuiSessionStore *self);

gboolean
ai_gui_session_store_find(
	AiGuiSessionStore *self,
	AiGuiSession      *session,
	guint             *out_position
);

AiGuiSession *
ai_gui_session_store_lookup(
	AiGuiSessionStore *self,
	const gchar       *id
);

AiGuiSession *
ai_gui_session_store_get(
	AiGuiSessionStore *self,
	guint              position
);

guint
ai_gui_session_store_get_n_sessions(AiGuiSessionStore *self);

/**
 * ai_gui_session_store_next_waiting:
 * @self: a store
 * @current: (nullable): where the person is
 *
 * Who needs attention next: what asks something, the longest first, then
 * what failed unseen, then what finished unseen.
 *
 * Returns: (transfer none) (nullable): another session than @current, or
 *   %NULL
 */
AiGuiSession *
ai_gui_session_store_next_waiting(
	AiGuiSessionStore *self,
	AiGuiSession      *current
);

/* Soon, in the background; any number of calls become one write. */
void
ai_gui_session_store_save(
	AiGuiSessionStore *self,
	AiGuiSession      *session
);

/**
 * ai_gui_session_store_close_async:
 * @self: a store
 * @timeout_ms: the longest one session may take to end
 *
 * Ends every open session and writes every record that changed. The last
 * thing before leaving.
 */
void
ai_gui_session_store_close_async(
	AiGuiSessionStore   *self,
	guint                timeout_ms,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_gui_session_store_close_finish(
	AiGuiSessionStore *self,
	GAsyncResult      *result,
	GError           **error
);

/* How many sessions ai_gui_session_store_close_async() still waits for. */
guint
ai_gui_session_store_get_n_closing(AiGuiSessionStore *self);

G_END_DECLS
