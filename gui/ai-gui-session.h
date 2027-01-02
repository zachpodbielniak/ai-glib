/*
 * ai-gui-session.h - One conversation, plus everything the window shows about it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * An #AiConversation knows how to drive a provider.  It does not know
 * what a person called this conversation, when they last touched it, or
 * that three more prompts are waiting behind the one in flight.  That is
 * what this adds, and it is deliberately the only place the GUI keeps
 * per-session state: the sidebar, the chat pane and the preferences
 * dialog all read the same object, so two of them cannot disagree about
 * which model is answering.
 */

#pragma once

#include <gio/gio.h>
#include <glib-object.h>

#include <ai-glib.h>

#include "ai-gui-util.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_SESSION (ai_gui_session_get_type())

G_DECLARE_FINAL_TYPE(AiGuiSession, ai_gui_session, AI_GUI, SESSION, GObject)

AiGuiSession *
ai_gui_session_new(
	const AiGuiOptions  *options,
	const gchar         *provider_name,
	const gchar         *model,
	GError             **error
);

/**
 * ai_gui_session_new_for_thread:
 * @thread: (transfer none): a record from the #AiThreadStore
 * @options: what this run was started with
 *
 * A row in the list and nothing more: no provider, no conversation and no
 * process. ai_gui_session_open_async() makes it a live one, which is done
 * when somebody looks at it.
 *
 * Returns: (transfer full): the session, closed
 */
AiGuiSession *
ai_gui_session_new_for_thread(
	AiThread           *thread,
	const AiGuiOptions *options
);

/**
 * ai_gui_session_open_async:
 * @self: a session
 * @threads: (nullable): where its record is read from
 *
 * Reads what was said, makes the provider and the conversation, and puts
 * the transcript, the draft and the queue back. Calls in the meantime
 * wait for the same answer. Does nothing for one that is open.
 */
void
ai_gui_session_open_async(
	AiGuiSession        *self,
	AiThreadStore       *threads,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_gui_session_open_finish(
	AiGuiSession  *self,
	GAsyncResult  *result,
	GError       **error
);

/**
 * ai_gui_session_close_async:
 * @self: a session
 * @timeout_ms: the longest it may take
 *
 * Stops what runs and waits for what must be finished: MCP servers that
 * have to hear that they are not wanted any more, and the agents' store.
 * Afterwards the session is a row again. The record is not saved here:
 * ai_gui_session_store_save_async() does it.
 */
void
ai_gui_session_close_async(
	AiGuiSession        *self,
	guint                timeout_ms,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* The functions below that answer with the conversation or something in it
 * answer %NULL for a session that is not open. */
gboolean
ai_gui_session_get_open(AiGuiSession *self);

AiThread *
ai_gui_session_get_thread(AiGuiSession *self);

/* Another process wrote the record of a session that is not open here. */
void
ai_gui_session_take_thread(
	AiGuiSession *self,
	AiThread     *thread
);

/* Everything the record should have by now, before it is saved. */
void
ai_gui_session_sync_thread(AiGuiSession *self);

/**
 * AiGuiSessionState:
 * @AI_GUI_SESSION_IDLE: nothing runs
 * @AI_GUI_SESSION_WORKING: a turn runs, or messages are queued behind it
 * @AI_GUI_SESSION_WAITING: it asks for permission or an answer
 * @AI_GUI_SESSION_FAILED: the last turn failed
 *
 * What a row's mark says. A #GParamSpec-free enumeration: `state` is an
 * int property.
 */
typedef enum
{
	AI_GUI_SESSION_IDLE = 0,
	AI_GUI_SESSION_WORKING,
	AI_GUI_SESSION_WAITING,
	AI_GUI_SESSION_FAILED
} AiGuiSessionState;

AiGuiSessionState
ai_gui_session_get_state(AiGuiSession *self);

/* "Working", "Needs you", "Failed" or NULL. */
const gchar *
ai_gui_session_state_label(AiGuiSessionState state);

gboolean
ai_gui_session_get_unread(AiGuiSession *self);

/* It is on screen and the window is in front. */
void
ai_gui_session_mark_seen(AiGuiSession *self);

void
ai_gui_session_mark_unread(AiGuiSession *self);

AiThreadLifecycle
ai_gui_session_get_lifecycle(AiGuiSession *self);

/* @until_us for %AI_THREAD_SNOOZED, else 0. */
void
ai_gui_session_set_lifecycle(
	AiGuiSession      *self,
	AiThreadLifecycle  lifecycle,
	gint64             until_us
);

/* Takes the last change of it back. */
gboolean
ai_gui_session_undo_lifecycle(AiGuiSession *self);

/* A thread's field (ai_thread_get_field()): "branch", "preview", ... */
const gchar *
ai_gui_session_get_field(
	AiGuiSession *self,
	const gchar  *field
);

/* The draft nobody has sent yet. @images are #AiContentBlock. */
void
ai_gui_session_set_draft(
	AiGuiSession *self,
	const gchar  *text,
	gint          cursor,
	GList        *images
);

const gchar *
ai_gui_session_get_draft(
	AiGuiSession  *self,
	gint          *out_cursor,
	GList        **out_images
);

/**
 * ai_gui_session_fork:
 * @self: an open session
 * @n_messages: how many messages to take, %G_MAXUINT for all
 * @n_blocks: how many blocks
 *
 * Returns: (transfer full): a closed session that goes on from there
 */
AiGuiSession *
ai_gui_session_fork(
	AiGuiSession *self,
	guint         n_messages,
	guint         n_blocks
);

/**
 * ai_gui_session_steer:
 * @self: a session with a turn running
 * @text: what to put into it
 *
 * What the engine refuses is queued, and ::notice says so. What may have
 * arrived is not sent again.
 */
void
ai_gui_session_steer(
	AiGuiSession *self,
	const gchar  *text
);

gboolean
ai_gui_session_can_steer(AiGuiSession *self);

/* Stops the turn that runs and goes on with what is queued. */
void
ai_gui_session_interrupt(AiGuiSession *self);

/**
 * ai_gui_session_set_keep_process:
 * @self: (nullable): an open session, or %NULL for those opened from now on
 * @keep: whether a wrapped CLI stays between turns
 *
 * With it the next turn does not wait for the program to start. The library
 * ends one that had nothing to do for five minutes, and starts another when
 * a turn needs other settings. A `--set keep-process=` of the command line
 * wins.
 */
void
ai_gui_session_set_keep_process(
	AiGuiSession *self,
	gboolean      keep
);

/**
 * ai_gui_session_set_access_mode:
 * @self: an open session
 * @mode: what may run without asking
 * @reason: (out) (optional) (nullable) (transfer full): why it is another
 *
 * Returns: the mode now in force, which need not be @mode
 */
AiPermissionMode
ai_gui_session_set_access_mode(
	AiGuiSession      *self,
	AiPermissionMode   mode,
	gchar            **reason
);

AiPermissionMode
ai_gui_session_get_access_mode(AiGuiSession *self);

const gchar *
ai_gui_session_get_effort(AiGuiSession *self);

gboolean
ai_gui_session_set_effort(
	AiGuiSession  *self,
	const gchar   *effort,
	GError       **error
);

/* NULL outside a git repository. */
AiCheckpointStore *
ai_gui_session_get_checkpoints(AiGuiSession *self);

/* NULL unless tools run in this process (HTTP providers). */
AiMcpTools *
ai_gui_session_get_mcp(AiGuiSession *self);

/*
 * One program at a time runs a conversation's turns (ai_thread_claim()).
 * It is taken when a session opens, or before a new one's first turn, and
 * let go when it closes. While somebody else has it the session is open to
 * read: it follows what they write, shows what they ask, and becomes ours
 * by itself when they let go.
 */

/* (nullable): the sentence of :read-only, or NULL when it may send. */
const gchar *
ai_gui_session_get_read_only(AiGuiSession *self);

/* (transfer full) (nullable): what it needs somebody for, in a line. */
gchar *
ai_gui_session_dup_waiting_text(AiGuiSession *self);

/* Whether the other one is a process without a window, which
 * ai_gui_session_take_over() stops. */
gboolean
ai_gui_session_can_take_over(AiGuiSession *self);

void
ai_gui_session_take_over(AiGuiSession *self);

/* Reads the record again, for one that is read along. */
void
ai_gui_session_follow(AiGuiSession *self);

/* The person's own system prompt: what the conversation is given has the
 * words of its MCP servers after it. */
const gchar *
ai_gui_session_get_system(AiGuiSession *self);

void
ai_gui_session_set_system(
	AiGuiSession *self,
	const gchar  *text
);

/* Where others find it. */
void
ai_gui_session_set_thread_store(
	AiGuiSession  *self,
	AiThreadStore *threads
);

/* :external: somebody else's words started it, so that commands and the
 * network are asked about. */
gboolean
ai_gui_session_get_external(AiGuiSession *self);

/* In words: the mode's label, or what applies where no mode was chosen.
 * @out_detail says what that means, and why it is not the mode somebody
 * asked for. */
gchar *
ai_gui_session_dup_access(
	AiGuiSession      *self,
	AiPermissionMode  *out_mode,
	gchar            **out_detail
);

/* Like the conversation's, and with the bound of an external one. */
gboolean
ai_gui_session_supports_access_mode(
	AiGuiSession      *self,
	AiPermissionMode   mode,
	gchar            **reason
);

/* A usage limit that was reached: ai_limit_recovery_dup_text() is the
 * line, and resume-at-reset the action. ::limits-changed. */
AiLimitRecovery *
ai_gui_session_get_limits(AiGuiSession *self);

/* "always" answers are kept in @store; before the session is opened. */
void
ai_gui_session_set_approval_store(
	AiGuiSession    *self,
	AiApprovalStore *store
);

void
ai_gui_session_set_model_catalog(
	AiGuiSession   *self,
	AiModelCatalog *catalog
);

void
ai_gui_session_set_usage_ledger(
	AiGuiSession  *self,
	AiUsageLedger *ledger
);

void
ai_gui_session_set_text_generator(
	AiGuiSession    *self,
	AiTextGenerator *generator
);

/* A provider's name for people, for one of the factory's. */
const gchar *
ai_gui_provider_label(const gchar *provider);

const gchar *
ai_gui_session_get_id(AiGuiSession *self);

const gchar *
ai_gui_session_get_title(AiGuiSession *self);

void
ai_gui_session_set_title(
	AiGuiSession *self,
	const gchar  *title
);

const gchar *
ai_gui_session_get_provider_name(AiGuiSession *self);

/**
 * ai_gui_session_get_provider_id:
 * @self: a session
 *
 * The factory's name for the provider, not the display name.
 *
 * Returns: (transfer none): e.g. `claude-code`, never "Claude Code"
 */
const gchar *
ai_gui_session_get_provider_id(AiGuiSession *self);

const gchar *
ai_gui_session_get_model(AiGuiSession *self);

const gchar *
ai_gui_session_get_working_directory(AiGuiSession *self);

/**
 * ai_gui_session_get_project:
 * @self: a session
 *
 * The project this session is chatting in — the identity the sidebar
 * groups by and the dashboard heads its rows with.
 *
 * Never %NULL and never empty. Until the asynchronous registration lands
 * this is the working directory, which is what somebody typed and groups
 * correctly on its own; once #AiWorkSession has answered it becomes the
 * canonical Git common directory, so two worktrees of one repository
 * collapse into one group instead of sitting apart.
 *
 * Returns: (transfer none): the project identity
 */
const gchar *
ai_gui_session_get_project(AiGuiSession *self);

/**
 * ai_gui_session_dup_subtitle:
 * @self: a session
 *
 * The window subtitle: the project, named by ai_project_label_for_path()
 * so it matches the sidebar heading and `ai project`, then the provider
 * and the model.
 *
 * Returns: (transfer full): e.g. "ai-glib · Claude Code · opus"
 */
gchar *
ai_gui_session_dup_subtitle(AiGuiSession *self);

gint64
ai_gui_session_get_updated_at(AiGuiSession *self);

gboolean
ai_gui_session_get_pinned(AiGuiSession *self);

void
ai_gui_session_set_pinned(
	AiGuiSession *self,
	gboolean      pinned
);

gboolean
ai_gui_session_get_busy(AiGuiSession *self);

const gchar *
ai_gui_session_get_activity(AiGuiSession *self);

guint
ai_gui_session_get_queued(AiGuiSession *self);

AiConversation *
ai_gui_session_get_conversation(AiGuiSession *self);

AiTranscript *
ai_gui_session_get_transcript(AiGuiSession *self);

AiCompletionContext *
ai_gui_session_get_completion(AiGuiSession *self);

AiCommandSet *
ai_gui_session_get_commands(AiGuiSession *self);

GObject *
ai_gui_session_get_provider(AiGuiSession *self);

gboolean
ai_gui_session_switch_provider(
	AiGuiSession  *self,
	const gchar   *provider_name,
	const gchar   *model,
	GError       **error
);

void
ai_gui_session_set_working_directory(
	AiGuiSession *self,
	const gchar  *path
);

gboolean
ai_gui_session_send(
	AiGuiSession  *self,
	const gchar   *text,
	GList         *images,
	GError       **error
);

void
ai_gui_session_cancel(AiGuiSession *self);

void
ai_gui_session_clear(AiGuiSession *self);

void
ai_gui_session_clear_queue(AiGuiSession *self);

gboolean
ai_gui_session_get_approve_all(AiGuiSession *self);

void
ai_gui_session_set_approve_all(
	AiGuiSession *self,
	gboolean      approve_all
);

AiGuiOptions *
ai_gui_session_get_options(AiGuiSession *self);

/**
 * ai_gui_session_get_loops:
 * @self: a session
 *
 * The runner behind /loop and /goal here: the same one ai-tui drives,
 * with its schedule keyed by this session's id, so the loops and goals
 * come back when the application is opened again.
 *
 * Returns: (transfer none): the runner
 */
AiLoopRunner *
ai_gui_session_get_loops(AiGuiSession *self);

/**
 * ai_gui_session_forget_loops:
 * @self: a session
 *
 * Stops the runner and deletes the schedule file. Called when a session
 * is deleted, so nothing it scheduled can fire later from anywhere.
 */
void
ai_gui_session_forget_loops(AiGuiSession *self);

/**
 * ai_gui_session_dup_loop_summary:
 * @self: a session
 *
 * Returns: (transfer full) (nullable): "2 loops, 1 goal, next in 4m", or
 *   %NULL when nothing is scheduled
 */
gchar *
ai_gui_session_dup_loop_summary(AiGuiSession *self);

/**
 * ai_gui_session_get_work:
 * @self: a session
 *
 * The dashboard record for this session.
 *
 * %NULL until registration finishes: ai_work_session_new() runs git off
 * the main thread, so a caller must handle its absence the way ai-tui
 * does rather than assume it is there.
 *
 * Returns: (transfer none) (nullable): the record
 */
AiWorkSession *
ai_gui_session_get_work(AiGuiSession *self);

/**
 * ai_gui_session_publish_work:
 * @self: a session
 *
 * Writes this session's current state into the shared registry.
 *
 * Called on every state change and on a heartbeat, because a record
 * whose heartbeat stops for fifteen seconds is shown as DISCONNECTED —
 * which for a window that is merely idle would be a lie.
 */
void
ai_gui_session_publish_work(AiGuiSession *self);

/**
 * ai_gui_session_release_work:
 * @self: a session
 *
 * Records a normal exit: metadata is preserved, liveness is not.
 */
void
ai_gui_session_release_work(AiGuiSession *self);

/**
 * ai_gui_session_set_work_directory:
 * @self: a session
 * @directory: (nullable): the registry, or %NULL for the default
 *
 * A test points this somewhere of its own; nothing else should.
 */
void
ai_gui_session_set_work_directory(
	AiGuiSession *self,
	const gchar  *directory
);

/**
 * ai_gui_session_adopt_work:
 * @self: a session
 * @work: (transfer none): a record read back from the registry
 * @error: (out) (optional): where a refused claim goes
 *
 * Takes over a disconnected record rather than starting a new identity,
 * so a resumed session keeps its links, title and history in the
 * dashboard instead of appearing beside its own corpse.
 *
 * Returns: %TRUE when the advisory lock was granted
 */
gboolean
ai_gui_session_adopt_work(
	AiGuiSession  *self,
	AiWorkSession *work,
	GError       **error
);

gchar *
ai_gui_session_export(
	AiGuiSession   *self,
	AiExportFormat  format
);

/* For a queue that connects to the conversation's own ::interaction
 * (gui/ai-gui-waiting.h): call this first, and the session knows that it
 * waits without taking the request. */
void
ai_gui_session_note_interactions(AiGuiSession *self);

/* Whether anything is scheduled here. */
gboolean
ai_gui_session_has_loops(AiGuiSession *self);

AiPromptQueue *
ai_gui_session_get_queue(AiGuiSession *self);

void
ai_gui_session_resume_queue(AiGuiSession *self);

G_END_DECLS
