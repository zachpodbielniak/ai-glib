/*
 * ai-tui-sessions.h - Several conversations in one program, and their store
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A session has one id: its thread's in AiThreadStore, its record's in the
 * registry both dashboards read, its loops' and its agents'.  Opening one
 * reads the thread on a worker and claims "<id>.lock", so no two programs
 * ever run the same conversation.
 */

#pragma once

#include "ai-tui-app.h"

/* How long after the last key the draft is written. */
#define SAVE_DELAY_MS (600)

static const gchar *
work_field(AiWorkSession *work, const gchar *name)
{
	const gchar *value = work != NULL ? ai_work_session_get_field(work, name) : NULL;

	return value != NULL ? value : "";
}

static Session *
session_ref(Session *s)
{
	s->refs++;
	return s;
}

static void
session_unref(Session *s)
{
	if (--s->refs > 0)
		return;
	s->app->alive--;
	g_clear_object(&s->candidates);
	g_clear_object(&s->completion);
	g_clear_object(&s->commands);
	g_clear_object(&s->registry);
	g_clear_object(&s->turns);
	g_clear_pointer(&s->rows, ai_tui_rows_free);
	g_clear_object(&s->conversation);
	g_clear_object(&s->work);
	g_clear_object(&s->thread);
	g_clear_object(&s->queue);
	g_clear_object(&s->checkpoints);
	g_clear_object(&s->mcp);
	g_clear_object(&s->limit);
	g_clear_object(&s->loops);
	g_clear_object(&s->agent_store);
	g_clear_object(&s->cancellable);
	g_clear_object(&s->attach_cancel);
	g_clear_object(&s->capture_cancel);
	g_clear_object(&s->decision_cancel);
	g_clear_pointer(&s->side_questions, g_ptr_array_unref);
	g_clear_list(&s->attachments, g_object_unref);
	g_clear_list(&s->queue_attachments, g_object_unref);
	g_clear_list(&s->pending_images, g_object_unref);
	g_clear_list(&s->held_blocks, g_object_unref);
	ai_tui_composer_clear(&s->draft);
	g_clear_pointer(&s->usage, ai_usage_free);
	g_clear_object(&s->dev_servers);
	g_free(s->holder);
	g_free(s->watch_status);
	g_free(s->watch_question);
	g_free(s->secret_ok);
	g_free(s->queue_draft);
	g_free(s->held_line);
	g_free(s->system_prompt);
	g_free(s->id);
	g_free(s);
}

static Session *
session_find(App *app, const gchar *id)
{
	guint i;

	for (i = 0; i < app->sessions->len; i++)
		if (g_strcmp0(((Session *)g_ptr_array_index(app->sessions, i))->id, id) == 0)
			return g_ptr_array_index(app->sessions, i);
	return NULL;
}

/* ================================================================
 * Writing it down
 * ================================================================ */

static gboolean
session_is_worth_keeping(Session *s)
{
	return ai_thread_get_n_blocks(s->thread) > 0 || ai_thread_get_n_messages(s->thread) > 0 ||
		ai_prompt_queue_get_length(s->queue) > 0 || ai_thread_get_n_stashes(s->thread) > 0 ||
		!ai_tui_composer_is_blank(&s->draft);
}

static void session_save(Session *s);

static void
on_session_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;

	s->saving = FALSE;
	s->app->busy_work--;
	if (!ai_thread_store_save_finish(AI_THREAD_STORE(source), result, &error))
	{
		if (!s->closing && !s->told_unsaved)
			say(s, "This conversation is not being saved: %s", error->message);
		s->told_unsaved = TRUE;
	}
	else
	{
		s->stored = TRUE;
		session_claim(s);
		if (s->save_again)
			session_save(s);
	}
	session_unref(s);
}

static void
session_save(Session *s)
{
	if (!s->app->interactive || s->watching || (!s->stored && !session_is_worth_keeping(s)))
		return;
	if (s->saving)
	{
		s->save_again = TRUE;
		return;
	}
	s->save_again = FALSE;
	s->saving = TRUE;
	/* How it stands, for whoever finds it in the store. */
	ai_thread_set_field(s->thread, "status", asks_count(s->app, s) > 0 ? "INPUT" : app_is_busy(s) ? "WORK"
		: s->failed ? "ERROR" : "DONE");
	s->app->busy_work++;
	ai_thread_store_save_async(s->app->store, s->thread, NULL, on_session_saved, session_ref(s));
}

static gboolean
on_save_due(gpointer user_data)
{
	Session *s = user_data;

	s->save_id = 0;
	ai_thread_set_draft(s->thread, s->queue_edit >= 0 ? s->queue_draft : s->draft.text->str,
		(gint)s->draft.cursor, NULL, g_get_real_time());
	session_save(s);
	return G_SOURCE_REMOVE;
}

static void
session_save_soon(Session *s)
{
	if (!s->app->interactive || s->closing || s->watching)
		return;
	if (s->save_id != 0)
		g_source_remove(s->save_id);
	s->save_id = g_timeout_add(SAVE_DELAY_MS, on_save_due, s);
}

/* The draft changed: written down soon, and the menu is the caller's. */
static void
composer_changed(Session *s)
{
	session_save_soon(s);
	app_schedule_redraw(s->app);
}

/* Provider, model, mode and place, as they are now. */
static void
session_sync_settings(Session *s)
{
	GObject *provider = ai_conversation_get_provider(s->conversation);

	if (s->watching)
		return;
	ai_thread_set_provider(s->thread, AI_PROVIDER(provider));
	ai_thread_set_field(s->thread, "directory", ai_conversation_get_working_directory(s->conversation));
	ai_thread_set_field(s->thread, "project", work_field(s->work, "project"));
	ai_thread_set_field(s->thread, "branch", work_field(s->work, "branch"));
	if (ai_conversation_get_access_mode(s->conversation) != AI_PERMISSION_MODE_DEFAULT)
		ai_thread_set_field(s->thread, "permission-mode",
			ai_permission_mode_to_string(ai_conversation_get_access_mode(s->conversation)));
	session_save_soon(s);
	app_schedule_redraw(s->app);
}

/*
 * New blocks and messages into the thread.  A block is written when it is
 * complete, and whatever it is at the end of a turn (@all).  This
 * program's own lines (/help) are not part of the conversation.
 */
static void
session_flush_thread(Session *s, gboolean all)
{
	AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
	GList *messages = ai_conversation_get_messages(s->conversation);
	gint64 now = g_get_real_time();
	GList *l;

	if (s->watching)
		return;
	for (; s->thread_blocks < ai_transcript_get_n_blocks(transcript); s->thread_blocks++)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, s->thread_blocks);

		if (ai_tui_block_get_local(block))
			continue;
		if (!all && ai_view_block_get_kind(block) != AI_VIEW_BLOCK_TURN && !ai_view_block_get_complete(block))
			break;
		ai_thread_append_block(s->thread, block, ai_view_block_get_created_at(block) > 0
			? ai_view_block_get_created_at(block) : now);
	}
	for (l = g_list_nth(messages, s->thread_messages); l != NULL; l = l->next, s->thread_messages++)
		ai_thread_append_message(s->thread, l->data, now);
	ai_thread_set_provider(s->thread, AI_PROVIDER(ai_conversation_get_provider(s->conversation)));
	session_save(s);
}

/* Something happened in it: it moves up, and is unread unless seen. */
static void
session_touch(Session *s)
{
	gint64 now = g_get_real_time();

	if (s->watching)
		return;
	ai_thread_record_activity(s->thread, now);
	if (s == s->app->s && s->app->focused && !s->app->dashboard)
		ai_thread_mark_seen(s->thread, now);
	session_save(s);
}

/* What is in the transcript for block @index of the thread's own count. */
static guint
session_thread_position(Session *s, guint transcript_index)
{
	AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
	guint i, n = 0;

	for (i = 0; i < transcript_index && i < ai_transcript_get_n_blocks(transcript); i++)
		if (!ai_tui_block_get_local(ai_transcript_get_block(transcript, i)))
			n++;
	return n;
}

/* The transcript or the history was replaced or cut: write all of it. */
static void
session_rewrite_thread(Session *s, guint keep_blocks)
{
	ai_thread_truncate(s->thread, ai_thread_get_n_messages(s->thread), keep_blocks);
	ai_thread_set_messages(s->thread, ai_conversation_get_messages(s->conversation), g_get_real_time());
	s->thread_messages = g_list_length(ai_conversation_get_messages(s->conversation));
	s->thread_blocks = ai_transcript_get_n_blocks(ai_conversation_get_transcript(s->conversation));
	session_save(s);
}

/* ================================================================
 * The transcript
 * ================================================================ */

static void
say(Session *s, const gchar *format, ...)
{
	g_autofree gchar *text = NULL;
	g_autoptr(AiViewBlock) block = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	block = ai_view_status_block_new(AI_VIEW_STATUS_INFO, text);
	ai_tui_block_set_local(block);
	ai_transcript_append(ai_conversation_get_transcript(s->conversation), block);
}

static void
on_block_changed(AiTranscript *transcript, guint position, AiViewBlock *block, gpointer user_data)
{
	Session *s = user_data;

	ai_tui_rows_invalidate(s->rows, position);
	if (s == s->app->s)
		app_schedule_redraw(s->app);
}

static void
on_blocks_changed(AiTranscript *transcript, guint position, guint removed, guint added, gpointer user_data)
{
	Session *s = user_data;
	guint i;

	for (i = position; i < position + added; i++)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i);

		/* The library keeps to the summary line for others by default. */
		if (AI_IS_VIEW_TOOL_BLOCK(block))
			g_object_set(block, "show-previews", TRUE, NULL);
		if (s->pending_images != NULL && ai_view_block_get_kind(block) == AI_VIEW_BLOCK_TURN)
		{
			ai_tui_block_set_images(block, s->pending_images);
			g_clear_list(&s->pending_images, g_object_unref);
		}
	}
	ai_tui_rows_invalidate(s->rows, position);
	if (removed > 0)
		s->thread_blocks = MIN(s->thread_blocks, ai_transcript_get_n_blocks(transcript));
	if (s->selected >= (gint)ai_transcript_get_n_blocks(transcript))
		s->selected = -1;
	if (s == s->app->s)
	{
		/* Flattened rows are now a different document. A live drag keeps
		 * its cells; the button's release copies what they cover. */
		if (!s->app->selecting)
			s->app->sel_anchor_row = -1;
		app_schedule_redraw(s->app);
	}
}

/* What the turn used, for the thread's own sum. */
static void
on_conversation_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	Session *s = user_data;

	if (ai_event_get_kind(event) != AI_EVENT_USAGE || ai_event_get_usage(event) == NULL)
		return;
	g_clear_pointer(&s->usage, ai_usage_free);
	s->usage = ai_usage_copy(ai_event_get_usage(event));
	if (ai_event_get_cost_micros(event) >= 0)
		s->cost = ai_event_get_cost_micros(event);
}

/* The queue and a loop that is due go before compacting an idle session. */
static gboolean
on_hold_compaction(AiConversation *conversation, gpointer user_data)
{
	Session *s = user_data;

	return ai_prompt_queue_get_length(s->queue) > 0 || ai_loop_runner_get_active_id(s->loops) != NULL;
}

/* Which pictures a tool brought, when its result is in. */
static void
on_tool_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	Session *s = user_data;
	AiTranscript *transcript;
	GList *images;
	guint i;

	if (s->mcp == NULL || ai_event_get_kind(event) != AI_EVENT_TOOL_FINISHED)
		return;
	images = ai_mcp_tools_take_images(s->mcp, ai_event_get_tool_use_id(event));
	if (images == NULL)
		return;
	transcript = ai_conversation_get_transcript(s->conversation);
	for (i = ai_transcript_get_n_blocks(transcript); i > 0; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i - 1);

		if (!AI_IS_VIEW_TOOL_BLOCK(block) ||
		    ai_view_tool_block_find_call(AI_VIEW_TOOL_BLOCK(block), ai_event_get_tool_use_id(event)) == NULL)
			continue;
		ai_tui_block_set_images(block, g_list_concat(g_list_copy(ai_tui_block_get_images(block)), images));
		images = NULL;
		ai_view_block_changed(block);
		break;
	}
	g_list_free_full(images, g_object_unref);
}

/* ================================================================
 * Interactions, agents, what else speaks up
 * ================================================================ */

static gboolean on_interaction(AiConversation *conversation, AiInteraction *interaction, gpointer user_data);

static void
on_busy_changed(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	Session *s = user_data;

	if (ai_conversation_get_busy(s->conversation))
		s->awaiting_since = 0;
	ai_turn_index_set_busy(s->turns, ai_conversation_get_busy(s->conversation));
	app_sync_herdr(s);
	app_list_changed(s->app);
	app_schedule_redraw(s->app);
}

static void
on_activity_changed(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	Session *s = user_data;

	if (s == s->app->s)
		app_schedule_redraw(s->app);
}

static void
on_suggestion(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	Session *s = user_data;

	g_free(s->draft.suggestion);
	s->draft.suggestion = ai_tui_clean_line(ai_conversation_get_suggested_prompt(s->conversation));
	app_schedule_redraw(s->app);
}

/* The history is no longer what it was with a turn added. */
static void
on_history_changed(AiConversation *conversation, gint change, gpointer user_data)
{
	Session *s = user_data;

	if (s->loading || change == AI_HISTORY_CLEARED || change == AI_HISTORY_RESTORED)
		return;
	session_rewrite_thread(s, session_thread_position(s, G_MAXUINT));
}

/*
 * A background agent stopped.  The model is told separately, at the next
 * turn; the person watching should not have to send a message to find out.
 */
static void
on_agent_finished(AiConversation *conversation, const gchar *agent_id, gint state, gpointer user_data)
{
	Session *s = user_data;
	AiAgent *agent = ai_brigade_get(ai_conversation_get_brigade(s->conversation), agent_id);
	const gchar *what = agent != NULL ? ai_agent_get_description(agent) : NULL;

	if (s->closing || !s->app->running)
		return;
	say(s, "Agent '%s' %s%s%s", agent_id, ai_agent_state_to_string((AiAgentState)state),
		what != NULL && *what != '\0' ? ": " : ".", what != NULL ? what : "");
	session_notify(s, state == AI_AGENT_STATE_DONE ? AI_NOTIFY_KIND_FINISHED : AI_NOTIFY_KIND_FAILED,
		"A background agent has finished");
}

static void
on_agents_restored(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	gint n = ai_brigade_restore_finish(AI_BRIGADE(source), result, &error);
	guint interrupted = 0;

	if (!s->closing && n < 0 && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY))
		say(s, "Another window has this session's agents; the ones started here are not saved.");
	else if (n > 0 && !s->closing)
	{
		g_autoptr(GList) agents = ai_brigade_list(AI_BRIGADE(source));
		GList *l;

		for (l = agents; l != NULL; l = l->next)
			interrupted += ai_agent_get_state(l->data) == AI_AGENT_STATE_INTERRUPTED;
		if (interrupted > 0)
			say(s, "%u agent%s interrupted when this session was last closed. /running shows %s; nothing goes on by itself.",
				interrupted, interrupted == 1 ? " was" : "s were", interrupted == 1 ? "it" : "them");
	}
	session_unref(s);
}

static gboolean
limit_should_wait(AiLimitRecovery *limit, gpointer user_data)
{
	Session *s = user_data;

	return s->loading || s->moving || app_is_busy(s) || asks_count(s->app, s) > 0 || ai_prompt_queue_get_length(s->queue) > 0 ||
		ai_loop_schedule_get_hold(ai_loop_runner_get_schedule(s->loops), NULL);
}

static gboolean
limit_resume(AiLimitRecovery *limit, const gchar *prompt, gpointer user_data)
{
	Session *s = user_data;

	if (s->closing || app_is_busy(s))
		return FALSE;
	session_notify(s, AI_NOTIFY_KIND_LIMIT_RESET, "The usage limit is over; going on");
	session_send_text(s, prompt, FALSE);
	return TRUE;
}

static void
limit_changed(AiLimitRecovery *limit, gpointer user_data)
{
	app_schedule_redraw(((Session *)user_data)->app);
}

static void
limit_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;

	if (ai_limit_recovery_load_finish(AI_LIMIT_RECOVERY(source), result, NULL) && !s->closing)
		ai_limit_recovery_start(s->limit);
	session_unref(s);
}

/* ---- MCP servers ---- */

static void mcp_ask_pending(Session *s);

static void
on_mcp_changed(AiMcpTools *mcp, gpointer user_data)
{
	Session *s = user_data;

	if (!s->closing && s->app->running)
	{
		mcp_ask_pending(s);
		app_schedule_redraw(s->app);
	}
}

static void
on_mcp_started(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;

	s->app->busy_work--;
	if (!ai_mcp_tools_start_finish(AI_MCP_TOOLS(source), result, &error) && !s->closing &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
		say(s, "MCP servers: %s", error->message);
	if (!s->closing && s->mcp == AI_MCP_TOOLS(source))
		mcp_ask_pending(s);
	session_unref(s);
}

static void
on_mcp_stopped(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;

	ai_mcp_tools_shutdown_finish(AI_MCP_TOOLS(source), result, NULL);
	app->busy_work--;
}

/* A server that was revoked has to stay revoked, so this is waited for. */
static void
session_stop_mcp(Session *s)
{
	if (s->mcp == NULL)
		return;
	g_signal_handlers_disconnect_by_data(s->mcp, s);
	s->app->busy_work++;
	ai_mcp_tools_shutdown_async(s->mcp, NULL, on_mcp_stopped, s->app);
	g_clear_object(&s->mcp);
}

/* What the pages need and only this program has one of. */
static void
session_share(Session *s)
{
	App *app = s->app;
	struct
	{
		const gchar *name;
		gpointer     object;
	} lent[] = {
		{ "mcp-tools", s->mcp }, { "loop-runner", s->loops }, { "dev-servers", s->dev_servers }, { "thread-store", app->store },
		{ "ledger", app->ledger }, { "models", app->catalog }, { "text-generator", app->generator }
	};
	guint i;

	if (!app->interactive)
		return;
	for (i = 0; i < G_N_ELEMENTS(lent); i++)
		ai_tui_share(s->conversation, lent[i].name, lent[i].object != NULL ? g_object_ref(lent[i].object) : NULL,
			lent[i].object != NULL ? g_object_unref : NULL);
	ai_tui_share(s->conversation, "quota", &app->usage, NULL);
}

/* One for a conversation that runs its own tools; a CLI has its own. */
static void
session_start_mcp(Session *s)
{
	session_stop_mcp(s);
	session_share(s);
	if (!ai_conversation_get_local_tools(s->conversation) || s->app->dump_loop != NULL)
		return;
	s->mcp = ai_mcp_tools_new(ai_conversation_get_working_directory(s->conversation));
	ai_mcp_tools_set_executor(s->mcp, ai_conversation_get_executor(s->conversation));
	g_signal_connect(s->mcp, "servers-changed", G_CALLBACK(on_mcp_changed), s);
	session_share(s);
	s->app->busy_work++;
	ai_mcp_tools_start_async(s->mcp, s->app->cancel, on_mcp_started, session_ref(s));
}

/* ================================================================
 * Making one
 * ================================================================ */

static void
session_bind_harness(Session *s, const gchar *directory)
{
	completion_close(s);
	if (s->registry != NULL)
		g_signal_handlers_disconnect_by_data(s->registry, s);
	g_clear_object(&s->completion);
	g_clear_object(&s->commands);
	g_clear_object(&s->registry);
	s->registry = ai_resource_registry_new();
	ai_resource_registry_set_working_directory(s->registry, directory);
	ai_resource_registry_scan(s->registry);
	ai_resource_registry_set_watching(s->registry, TRUE);
	s->commands = ai_command_set_new(s->registry);
	s->completion = ai_completion_context_new(s->commands, directory);
	g_signal_connect(s->registry, "changed", G_CALLBACK(on_resources_changed), s);
	ai_conversation_set_command_set(s->conversation, s->commands);
	if (s->loops != NULL)
		ai_loop_schedule_set_commands(ai_loop_runner_get_schedule(s->loops), s->commands);
}

static void
session_bind_checkpoints(Session *s)
{
	g_clear_object(&s->checkpoints);
	s->no_checkpoints = FALSE;
	if (s->app->dump_loop != NULL || !s->app->running)
		return;
	s->checkpoints = ai_checkpoint_store_new(ai_conversation_get_working_directory(s->conversation), s->id);
	/* On a worker. Nobody waits for it, and outside git it does nothing. */
	if (!s->watching)
		ai_checkpoint_store_tidy_async(s->checkpoints, s->app->config, s->app->cancel, NULL, NULL);
}

/* A conversation with everything of ours connected to it. */
static void
session_connect(Session *s)
{
	AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);

	g_clear_pointer(&s->rows, ai_tui_rows_free);
	g_clear_object(&s->turns);
	s->rows = ai_tui_rows_new(transcript);
	s->turns = ai_turn_index_new(transcript);
	g_signal_connect(transcript, "items-changed", G_CALLBACK(on_blocks_changed), s);
	g_signal_connect(transcript, "block-changed", G_CALLBACK(on_block_changed), s);
	g_signal_connect(s->conversation, "notify::busy", G_CALLBACK(on_busy_changed), s);
	g_signal_connect(s->conversation, "notify::activity", G_CALLBACK(on_activity_changed), s);
	g_signal_connect_swapped(s->conversation, "notify::access-mode", G_CALLBACK(session_sync_settings), s);
	g_signal_connect(s->conversation, "event", G_CALLBACK(on_conversation_event), s);
	g_signal_connect(s->conversation, "hold-compaction", G_CALLBACK(on_hold_compaction), s);
	g_signal_connect(s->conversation, "notify::suggested-prompt", G_CALLBACK(on_suggestion), s);
	g_signal_connect(s->conversation, "history-changed", G_CALLBACK(on_history_changed), s);
	g_signal_connect(ai_conversation_get_executor(s->conversation), "event", G_CALLBACK(on_tool_event), s);
	if (s->app->dump_loop == NULL && s->app->interactive)
		g_signal_connect(s->conversation, "interaction", G_CALLBACK(on_interaction), s);
	if (!opt_no_agents)
	{
		ai_conversation_enable_background_agents(s->conversation, AGENT_MAX_CONCURRENT);
		g_signal_connect(s->conversation, "agent-finished", G_CALLBACK(on_agent_finished), s);
	}
}

#include "ai-tui-watch.h"

/*
 * session_new:
 * @provider: who answers
 * @work: (transfer full): the record, with the id everything goes by
 * @thread: (transfer full) (nullable): what was said before
 * @claims: what it may do; taken.  Without them a session with a person in
 *   front of it is only looked at.
 *
 * Nothing here reads a disk except the harness's own scan; what does was
 * done before, on a worker.
 */
static Session *
session_new(App *app, GObject *provider, AiWorkSession *work, AiThread *thread, Claims *claims)
{
	Session *s = g_new0(Session, 1);
	const gchar *directory = work_field(work, "directory");
	AiPermissionMode mode = app->mode;

	s->app = app;
	app->alive++;
	s->refs = 1;
	s->id = g_strdup(ai_work_session_get_id(work));
	s->work = work;
	s->lock_fd = claims->lock_fd;
	s->claim_fd = claims->claim_fd;
	claims->lock_fd = claims->claim_fd = -1;
	s->watching = app->interactive && s->lock_fd < 0;
	s->stored = thread != NULL;
	s->thread = thread != NULL ? thread : ai_thread_new(s->id);
	s->selected = -1;
	s->follow = TRUE;
	s->queue_edit = -1;
	s->cost = -1;
	s->registered = app->interactive && !app->dashboard && !s->watching;
	s->system_prompt = g_strdup(opt_system);
	s->side_questions = g_ptr_array_new_with_free_func(g_object_unref);
	s->queue = g_object_new(AI_TYPE_PROMPT_QUEUE, "coalesce", !opt_no_coalesce,
		"max-length", (guint)opt_queue_limit, NULL);
	ai_tui_composer_init(&s->draft);

	/* What it starts can be told from what others start. */
	if (AI_IS_CLI_CLIENT(provider) && app->interactive)
		ai_cli_client_set_env(AI_CLI_CLIENT(provider), "AI_GLIB_SESSION", s->id);
	s->conversation = ai_conversation_new(provider);
	g_object_set(s->conversation, "work-session", work, NULL);
	ai_conversation_set_stream(s->conversation, !opt_no_stream);
	ai_conversation_set_max_tokens(s->conversation, opt_max_tokens);
	ai_conversation_set_working_directory(s->conversation, directory);
	if (opt_system != NULL)
		ai_conversation_set_system_prompt(s->conversation, opt_system);
	if (opt_local_tools)
		ai_conversation_set_local_tools(s->conversation, TRUE);
	if (app->catalog != NULL)
		ai_conversation_set_model_catalog(s->conversation, app->catalog);
	session_connect(s);
	session_bind_harness(s, directory);

	s->loops = ai_loop_runner_new();
	ai_loop_schedule_set_commands(ai_loop_runner_get_schedule(s->loops), s->commands);
	ai_loop_runner_set_working_directory(s->loops, directory);
	g_signal_connect(s->loops, "should-wait", G_CALLBACK(loop_should_wait), s);
	g_signal_connect(s->loops, "fire", G_CALLBACK(loop_fire), s);
	g_signal_connect(s->loops, "notice", G_CALLBACK(loop_notice), s);
	g_signal_connect(s->loops, "changed", G_CALLBACK(loop_changed), s);

	if (app->interactive)
	{
		const gchar *saved = ai_thread_get_field(s->thread, "permission-mode");

		if (saved != NULL)
			ai_permission_mode_from_string(saved, &mode);
		ai_conversation_set_approval_store(s->conversation, app->approvals, work_field(work, "project"));
		ai_conversation_set_usage_ledger(s->conversation, app->ledger, s->id, work_field(work, "project"));
		if (app->generator != NULL)
			ai_conversation_set_text_generator(s->conversation, app->generator);
		ai_conversation_apply_config(s->conversation, app->config);
		set_if_any(G_OBJECT(s->conversation), "history-tools", GINT_TO_POINTER(ai_conversation_get_local_tools(s->conversation)));
	}
	/* Nobody chose: with somebody to ask, and an engine that asks, ask. */
	if (mode == AI_PERMISSION_MODE_DEFAULT && app->interactive &&
	    (ai_conversation_get_local_tools(s->conversation) ||
	     ai_interactive_can_ask(AI_INTERACTIVE(s->conversation), AI_INTERACTION_PERMISSION)))
		mode = AI_PERMISSION_MODE_SUPERVISED;
	if (mode != AI_PERMISSION_MODE_DEFAULT)
	{
		g_autofree gchar *reason = NULL;

		session_set_mode(s, mode, &reason);
		if (reason != NULL)
			say(s, "%s: %s", ai_permission_mode_get_label(ai_conversation_get_access_mode(s->conversation)), reason);
	}
	/* Agents' sandboxes are worktrees named after this session, which is
	 * what finds them again after a restart. */
	if (!opt_no_agents && app->interactive && !s->watching)
	{
		AiBrigade *brigade = ai_conversation_get_brigade(s->conversation);
		g_autoptr(AiWorktreeIsolation) isolation = ai_worktree_isolation_new(directory, s->id);
		g_autoptr(GError) error = NULL;

		ai_brigade_set_isolation(brigade, AI_AGENT_ISOLATION(isolation));
		if (ai_ssh_machines_add(brigade, app->config, &error) < 0)
			say(s, "%s", error->message);
		s->agent_store = ai_file_agent_store_new_for_session(s->id);
		if (s->agent_store != NULL)
		{
			ai_brigade_set_store(brigade, AI_AGENT_STORE(s->agent_store));
			if (s->stored)
				ai_brigade_restore_async(brigade, NULL, on_agents_restored, session_ref(s));
		}
	}
	if (app->interactive && !s->watching)
	{
		s->limit = ai_limit_recovery_new(NULL, s->id);
		g_signal_connect(s->limit, "should-wait", G_CALLBACK(limit_should_wait), s);
		g_signal_connect(s->limit, "resume", G_CALLBACK(limit_resume), s);
		g_signal_connect(s->limit, "changed", G_CALLBACK(limit_changed), s);
		ai_limit_recovery_load_async(s->limit, NULL, limit_loaded, session_ref(s));
	}
	if (app->interactive)
		s->dev_servers = ai_dev_servers_new(s->id);
	session_share(s);
	g_ptr_array_add(app->sessions, s);
	return s;
}

static AiViewBlock *
session_dup_block(AiThread *thread, guint index)
{
	AiViewBlock *block = ai_thread_dup_view_block(thread, index);
	const gchar *text = NULL;

	if (block != NULL)
		return block;
	/* A kind this version does not know still has its place, or every count
	 * after it would be off by one. */
	ai_thread_get_block(thread, index, NULL, &text, NULL);
	return ai_view_status_block_new(AI_VIEW_STATUS_INFO, text != NULL ? text : "");
}

/* A prompt as it is shown, without its last line that names the pictures;
 * NULL when it had none. */
static gchar *
prompt_with_pictures(AiViewBlock *block)
{
	const gchar *text = ai_view_block_get_kind(block) == AI_VIEW_BLOCK_TURN
		? ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)) : NULL;
	const gchar *line = text != NULL ? strrchr(text, '\n') : NULL;

	line = line != NULL ? line + 1 : text;
	if (line == NULL || (!g_str_equal(line, "[Images attached]") && !g_str_has_prefix(line, "[Attached: ")))
		return NULL;
	return g_strstrip(g_strndup(text, (gsize)(line - text)));
}

/* The message may have more around it, such as an expanded command. */
static gboolean
prompt_is(const gchar *shown, const gchar *said)
{
	if (said == NULL || *said == '\0' || *shown == '\0')
		return *shown == '\0' && (said == NULL || *said == '\0');
	return strstr(said, shown) != NULL;
}

/*
 * The transcript says that there were pictures and the messages have them,
 * read back from the store's files.  A prompt that failed is on the screen
 * and not among the messages, and a compaction takes messages away, so they
 * are paired from the end: one for one when there are as many, else by what
 * was written.
 */
static void
session_restore_pictures(Session *s)
{
	AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
	g_autoptr(GPtrArray) blocks = g_ptr_array_new();
	g_autoptr(GPtrArray) texts = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) messages = g_ptr_array_new();
	GList *l, *c;
	guint i, k;

	for (l = ai_thread_get_messages(s->thread); l != NULL; l = l->next)
	{
		if (ai_message_get_role(l->data) != AI_ROLE_USER)
			continue;
		for (c = ai_message_get_content_blocks(l->data); c != NULL && !AI_IS_IMAGE_CONTENT(c->data); c = c->next)
			;
		if (c != NULL)
			g_ptr_array_add(messages, l->data);
	}
	if (messages->len == 0)
		return;
	for (i = 0; i < ai_transcript_get_n_blocks(transcript); i++)
	{
		gchar *text = prompt_with_pictures(ai_transcript_get_block(transcript, i));

		if (text == NULL)
			continue;
		g_ptr_array_add(blocks, ai_transcript_get_block(transcript, i));
		g_ptr_array_add(texts, text);
	}
	k = blocks->len;
	for (i = messages->len; i > 0 && k > 0; i--)
	{
		AiMessage *message = g_ptr_array_index(messages, i - 1);
		g_autofree gchar *said = ai_message_get_text(message);
		g_autoptr(GList) images = NULL;
		guint at = k;

		if (blocks->len != messages->len)
			while (at > 0 && !prompt_is(g_ptr_array_index(texts, at - 1), said))
				at--;
		if (at == 0)
			continue;
		k = at - 1;
		for (c = ai_message_get_content_blocks(message); c != NULL; c = c->next)
			if (AI_IS_IMAGE_CONTENT(c->data))
				images = g_list_append(images, c->data);
		ai_tui_block_set_images(g_ptr_array_index(blocks, k), images);
		ai_view_block_changed(g_ptr_array_index(blocks, k));
	}
}

/* What was said before, back into the conversation and on the screen. */
static void
session_restore(Session *s)
{
	AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
	g_autoptr(GError) error = NULL;
	GList *images = NULL, *l;
	gint cursor = 0;
	const gchar *draft, *title;
	guint i;

	s->loading = TRUE;
	for (i = 0; i < ai_thread_get_n_blocks(s->thread); i++)
	{
		g_autoptr(AiViewBlock) block = session_dup_block(s->thread, i);

		ai_transcript_append(transcript, block);
		if (ai_view_block_get_kind(block) == AI_VIEW_BLOCK_TURN)
			ai_tui_composer_remember(&s->draft, ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
	}
	s->thread_blocks = ai_transcript_get_n_blocks(transcript);
	session_restore_pictures(s);
	if (s->watching)
	{
		title = ai_thread_get_field(s->thread, "title");
		g_object_set(s->work, "title", title != NULL ? title : "", NULL);
		s->loading = FALSE;
		watch_look(s);
		return;
	}
	l = ai_thread_get_messages(s->thread);
	if (l != NULL && !ai_conversation_set_messages(s->conversation, l, &error) &&
	    ai_thread_get_field(s->thread, "native-session-id") == NULL)
		say(s, "The model does not know what was said before: %s", error->message);
	s->thread_messages = g_list_length(ai_conversation_get_messages(s->conversation));
	ai_thread_load_queue(s->thread, s->queue);
	draft = ai_thread_get_draft(s->thread, &cursor, &images);
	if (draft != NULL && *draft != '\0')
	{
		ai_tui_composer_set(&s->draft, draft);
		if (cursor >= 0 && (gsize)cursor <= strlen(draft) && ((guchar)draft[cursor] & 0xc0) != 0x80)
			s->draft.cursor = (guint)cursor;
	}
	g_list_free_full(images, g_object_unref);
	title = ai_thread_get_field(s->thread, "title");
	if (title != NULL)
		g_object_set(s->work, "title", title, NULL);
	s->turn = (gint)ai_thread_get_n_checkpoints(s->thread);
	s->loading = FALSE;
}

/* ================================================================
 * Opening one from the store, or a new one in a directory
 * ================================================================ */

typedef struct
{
	App           *app;
	gchar         *id;           /* of a thread, or NULL for a new session */
	gchar         *directory;
	gchar         *title;
	gchar         *provider;     /* what a new one runs on */
	gchar         *model;
	gboolean       quietly;      /* open it, and stay here */
	AiThread      *thread;       /* a fork, not saved yet */
	AiWorkSession *work;
	Claims         claims;
	Session       *replace;      /* the same, as it was looked at */
	gchar         *line;         /* to be sent once it is open */
	AiProjectWorktree *made;     /* the worktree it starts in */
} Open;

static void
open_free(gpointer data)
{
	Open *open = data;

	g_clear_object(&open->thread);
	g_clear_object(&open->work);
	g_clear_object(&open->made);
	claims_clear(&open->claims);
	if (open->replace != NULL)
		session_unref(open->replace);
	g_free(open->line);
	g_free(open->id);
	g_free(open->directory);
	g_free(open->title);
	g_free(open->provider);
	g_free(open->model);
	g_free(open);
}

/* -1 when another program has it, or the file cannot be made. */
static gint
claim_session(const gchar *directory, const gchar *id)
{
	g_autofree gchar *name = g_strconcat(id, ".lock", NULL);
	g_autofree gchar *path = g_build_filename(directory, name, NULL);
	gint fd;

	g_mkdir_with_parents(directory, 0700);
	fd = g_open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0)
	{
		close(fd);
		fd = -1;
	}
	return fd;
}

/* Worker: git, the registry, the lock. */
static void
open_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Open *open = data;
	const gchar *registry = open->app->work_directory;
	g_autolist(AiWorkSession) known = NULL;
	GList *l;

	if (open->id == NULL && open->thread == NULL)
		open->work = ai_work_session_new(open->directory);
	else
	{
		const gchar *id = open->thread != NULL ? ai_thread_get_id(open->thread) : open->id;

		open->work = ai_work_session_new_with_id(open->directory, id);
		/* Links and the schedule's owner are in the record it had. */
		known = ai_work_session_list(registry, NULL);
		for (l = known; l != NULL; l = l->next)
			if (g_strcmp0(ai_work_session_get_id(l->data), id) == 0)
			{
				g_auto(GStrv) links = ai_work_session_dup_links(l->data);
				guint i;

				for (i = 0; links[i] != NULL; i++)
					ai_work_session_add_link_full(open->work, links[i],
						ai_work_session_get_link_relationship(l->data, links[i]), NULL);
				g_object_set(open->work, "loop-owner", ai_work_session_get_field(l->data, "loop-owner"), NULL);
			}
	}
	claims_take(&open->claims, registry, ai_work_session_get_id(open->work), open->id != NULL);
	g_task_return_boolean(task, TRUE);
}

static void work_focus_id(App *app, const gchar *id);
static void session_close(Session *s);

static void
session_opened(Open *open)
{
	App *app = open->app;
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) provider = NULL;
	AiThread *thread = open->thread;
	const gchar *native = thread != NULL ? ai_thread_get_field(thread, "native-session-id") : NULL;
	const gchar *name = thread != NULL && ai_thread_get_field(thread, "provider") != NULL
		? ai_thread_get_field(thread, "provider") : open->provider;
	const gchar *model = thread != NULL && ai_thread_get_field(thread, "provider") != NULL
		? ai_thread_get_field(thread, "model") : open->model;
	gboolean is_fork = thread != NULL && open->id == NULL;
	Session *s;

	/* A terminal of ours that has it is where to go; anything else is
	 * looked at from here. */
	if (open->claims.held && open->id != NULL && g_hash_table_contains(app->elsewhere, open->id) && app->tmux_socket != NULL)
		work_focus_id(app, open->id);
	if (open->claims.held && open->replace != NULL)
	{
		app_message(app, "Somebody else took it");
		watch_look(open->replace);
		return;
	}
	provider = build_provider_named(name, model, FALSE, &error);
	if (provider == NULL)
	{
		app_message(app, "Cannot open it: %s", error->message);
		return;
	}
	if (native != NULL && AI_IS_CLI_CLIENT(provider))
	{
		/* A fork goes on from the CLI's own session where the CLI can
		 * branch one; otherwise from the words alone. */
		if (!is_fork)
			ai_cli_client_set_session_id(AI_CLI_CLIENT(provider), native);
		else if (g_object_class_find_property(G_OBJECT_GET_CLASS(provider), "fork-session") != NULL)
		{
			ai_cli_client_set_session_id(AI_CLI_CLIENT(provider), native);
			set_if_any(provider, "fork-session", GINT_TO_POINTER(TRUE));
		}
	}
	s = session_new(app, provider, g_object_ref(open->work), thread != NULL ? g_object_ref(thread) : NULL, &open->claims);
	s->stored = open->id != NULL;
	if (thread != NULL)
		session_restore(s);
	session_sync_settings(s);
	if (open->title != NULL)
		ai_thread_set_title(s->thread, open->title, AI_THREAD_TITLE_PERSON);
	if (s->watching)
	{
		if (!open->quietly)
			session_switch(app, s);
		watch_look(s);
		app_list_changed(app);
		return;
	}
	session_bind_checkpoints(s);
	session_start_mcp(s);
	loop_open(s);
	ai_loop_runner_start(s->loops);
	if (is_fork)
		session_save(s);
	if (!open->quietly)
		session_switch(app, s);
	if (open->replace != NULL)
		session_close(open->replace);
	if (open->line != NULL)
	{
		ai_tui_composer_set(&s->draft, open->line);
		session_submit(s, FALSE);
	}
	if (ai_prompt_queue_get_length(s->queue) > 0)
		app_message(app, "%u queued message%s from before; Enter on an empty draft sends them",
			ai_prompt_queue_get_length(s->queue), ai_prompt_queue_get_length(s->queue) == 1 ? "" : "s");
	app_list_changed(app);
	if (open->made != NULL)
	{
		g_autofree gchar *notice = ai_project_worktree_dup_notice(open->made);

		scripts_tell(s, ai_project_worktree_get_runs(open->made), notice);
	}
}

static void
on_open_ready(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Open *open = user_data;

	open->app->opening = FALSE;
	open->app->busy_work--;
	if (g_task_propagate_boolean(G_TASK(result), NULL) && open->app->running)
		session_opened(open);
	app_schedule_redraw(open->app);
	open_free(open);
}

static void
open_go_on(Open *open)
{
	g_autoptr(GTask) task = g_task_new(NULL, NULL, on_open_ready, open);

	g_task_set_task_data(task, open, NULL);
	g_task_run_in_thread(task, open_thread);
}

static void
on_thread_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Open *open = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *directory;

	open->thread = ai_thread_store_load_finish(AI_THREAD_STORE(source), result, &error);
	if (open->thread == NULL || !open->app->running)
	{
		if (open->app->running)
			app_message(open->app, "Cannot open it: %s", error->message);
		open->app->opening = FALSE;
		open->app->busy_work--;
		open_free(open);
		return;
	}
	directory = ai_thread_get_field(open->thread, "directory");
	if (directory == NULL || !g_path_is_absolute(directory))
		directory = ai_conversation_get_working_directory(open->app->s->conversation);
	open->directory = g_strdup(directory);
	open_go_on(open);
}

static Open *
open_new(App *app)
{
	Open *open = g_new0(Open, 1);

	open->app = app;
	open->claims.lock_fd = open->claims.claim_fd = -1;
	app->opening = TRUE;
	app->busy_work++;
	return open;
}

/* Opens a thread by its id, or goes to it when it is open. */
static void
session_open(App *app, const gchar *id)
{
	Session *s = session_find(app, id);
	Open *open;

	if (s != NULL)
	{
		session_switch(app, s);
		return;
	}
	if (app->opening)
	{
		app_message(app, "Another session is still being opened");
		return;
	}
	open = open_new(app);
	open->id = g_strdup(id);
	ai_thread_store_load_async(app->store, id, NULL, on_thread_loaded, open);
}

/* The one that was looked at, as this program's own; @line is sent then. */
static void
session_reopen(Session *s, const gchar *line)
{
	App *app = s->app;
	Open *open;

	if (app->opening)
	{
		app_message(app, "Another session is still being opened");
		return;
	}
	open = open_new(app);
	open->id = g_strdup(s->id);
	open->line = g_strdup(line);
	open->replace = session_ref(s);
	ai_thread_store_load_async(app->store, s->id, NULL, on_thread_loaded, open);
}

/* A new one in @directory, on what the present one runs on. */
static void
session_start(App *app, const gchar *directory, const gchar *title)
{
	GObject *provider = ai_conversation_get_provider(app->s->conversation);
	Open *open;

	if (app->opening)
	{
		app_message(app, "Another session is still being opened");
		return;
	}
	open = open_new(app);
	open->directory = g_strdup(directory != NULL ? directory
		: ai_conversation_get_working_directory(app->s->conversation));
	open->title = g_strdup(title);
	open->provider = ai_provider_factory_dup_name(provider);
	open->model = g_strdup(current_model_id(provider));
	open_go_on(open);
}

/* A branch of this one up to block @n_blocks and message @n_messages. */
static void
session_fork(Session *s, guint n_messages, guint n_blocks)
{
	App *app = s->app;
	Open *open;

	if (app->opening)
		return;
	session_flush_thread(s, FALSE);
	open = open_new(app);
	open->thread = ai_thread_fork(s->thread, n_messages, n_blocks);
	open->directory = g_strdup(ai_conversation_get_working_directory(s->conversation));
	open_go_on(open);
}

/* In the worktree that was made for it, with what has to be said of that. */
static void
session_start_made(App *app, AiProjectWorktree *made)
{
	GObject *provider = ai_conversation_get_provider(app->s->conversation);
	Open *open;

	if (app->opening)
	{
		app_message(app, "The worktree is %s; another session is still being opened", ai_project_worktree_get_directory(made));
		return;
	}
	open = open_new(app);
	open->directory = g_strdup(ai_project_worktree_get_directory(made));
	open->made = g_object_ref(made);
	open->provider = ai_provider_factory_dup_name(provider);
	open->model = g_strdup(current_model_id(provider));
	open_go_on(open);
}

/* ================================================================
 * Going from one to another
 * ================================================================ */

static void
session_seen(Session *s)
{
	if (!ai_thread_get_unread(s->thread))
		return;
	ai_thread_mark_seen(s->thread, g_get_real_time());
	session_save_soon(s);
}

static void
preview_clear(App *app)
{
	g_clear_pointer(&app->preview_id, g_free);
	g_clear_pointer(&app->preview_rows, ai_tui_rows_free);
}

static void
session_switch(App *app, Session *s)
{
	preview_clear(app);
	if (app->s != s)
	{
		if (app->s != NULL)
		{
			completion_close(app->s);
			if (app->s->save_id != 0)
			{
				g_source_remove(app->s->save_id);
				on_save_due(app->s);
			}
		}
		app->s = s;
		app->sel_anchor_row = -1;
		app->selecting = FALSE;
		app->ask_focus = FALSE;
		ai_actions_reset(app->actions);
		work_claim_pane(app, s);
		/* Its quota is another's as often as not. */
		ai_quota_refresh(&app->usage, ai_conversation_get_provider(s->conversation), FALSE);
	}
	s->registered = app->interactive && !app->dashboard;
	if (app->notifier != NULL)
	{
		g_object_set(app->notifier, "focused-key", app->focused ? s->id : NULL, NULL);
		ai_notifier_withdraw(app->notifier, s->id);
	}
	session_seen(s);
	asks_show(app);
	app_list_changed(app);
	app_schedule_redraw(app);
}

static void
on_closed_save(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;

	ai_thread_store_save_finish(AI_THREAD_STORE(source), result, NULL);
	app->busy_work--;
}

static void
on_brigade_down(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;

	ai_brigade_shutdown_finish(AI_BRIGADE(source), result, NULL);
	app->busy_work--;
}

static void
on_limit_flushed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;

	ai_limit_recovery_flush_finish(AI_LIMIT_RECOVERY(source), result, NULL);
	app->busy_work--;
}

/*
 * Everything of a session that must stop, be written or be given back.
 * What takes time counts in app->busy_work, which the exit waits for; the
 * Session itself goes with the last answer that holds it.
 */
static void
session_close(Session *s)
{
	App *app = s->app;
	guint i;

	if (s->closing)
		return;
	if (s->save_id != 0)
	{
		g_source_remove(s->save_id);
		s->save_id = 0;
	}
	if (s->queue_edit >= 0)
	{
		ai_tui_composer_set(&s->draft, s->queue_draft);
		s->queue_edit = -1;
	}
	s->closing = TRUE;
	ai_loop_runner_close(s->loops);
	session_stop(s);
	if (s->decision_cancel != NULL)
		g_cancellable_cancel(s->decision_cancel);
	if (s->attach_cancel != NULL)
		g_cancellable_cancel(s->attach_cancel);
	if (s->capture_cancel != NULL)
		g_cancellable_cancel(s->capture_cancel);
	for (i = 0; i < s->side_questions->len; i++)
		ai_conversation_cancel(g_ptr_array_index(s->side_questions, i));
	asks_drop_session(app, s);
	g_signal_handlers_disconnect_by_data(ai_conversation_get_transcript(s->conversation), s);
	g_signal_handlers_disconnect_by_data(ai_conversation_get_executor(s->conversation), s);
	g_signal_handlers_disconnect_by_data(s->conversation, s);
	g_signal_handlers_disconnect_by_data(s->registry, s);
	session_flush_thread(s, TRUE);
	session_stop_mcp(s);
	if (s->limit != NULL)
	{
		ai_limit_recovery_stop(s->limit);
		g_signal_handlers_disconnect_by_data(s->limit, s);
		app->busy_work++;
		ai_limit_recovery_flush_async(s->limit, NULL, on_limit_flushed, app);
	}
	if (ai_conversation_get_brigade(s->conversation) != NULL)
	{
		/* With a store this is what says "interrupted" and not "somebody
		 * decided against it". */
		app->busy_work++;
		ai_brigade_shutdown_async(ai_conversation_get_brigade(s->conversation), 3000, on_brigade_down, app);
	}
	if (app->interactive && app->store != NULL && !s->watching && (s->stored || session_is_worth_keeping(s)))
	{
		ai_thread_set_draft(s->thread, s->draft.text->str, (gint)s->draft.cursor, NULL, g_get_real_time());
		app->busy_work++;
		ai_thread_store_save_async(app->store, s->thread, NULL, on_closed_save, app);
	}
	if (s->registered)
		ai_work_session_save(s->work, app->work_directory, FALSE, NULL);
	if (s->lock_fd >= 0)
		close(s->lock_fd);
	s->lock_fd = -1;
	if (s->claim_fd >= 0)
		close(s->claim_fd);
	s->claim_fd = -1;
	g_ptr_array_remove(app->sessions, s);
	session_unref(s);
}

/* Closes one the person is done looking at; there is always one left. */
static void
session_close_by_person(App *app, Session *s)
{
	guint i;

	if (app->sessions->len == 1)
	{
		app_quit(app);
		return;
	}
	if (app->s == s)
		for (i = 0; i < app->sessions->len; i++)
			if (g_ptr_array_index(app->sessions, i) == s)
			{
				session_switch(app, g_ptr_array_index(app->sessions, i > 0 ? i - 1 : 1));
				break;
			}
	session_close(s);
	app_list_changed(app);
}

/* ================================================================
 * Starting over
 * ================================================================ */

/* What was said stays in the store, as an archived copy, before it goes
 * from here: "clear" means the window, not the record. */
static void
session_archive_copy(Session *s)
{
	App *app = s->app;
	g_autoptr(AiThread) copy = NULL;

	session_flush_thread(s, TRUE);
	if (!app->interactive || ai_thread_get_n_blocks(s->thread) == 0)
		return;
	copy = ai_thread_fork(s->thread, ai_thread_get_n_messages(s->thread), ai_thread_get_n_blocks(s->thread));
	ai_thread_set_lifecycle(copy, AI_THREAD_ARCHIVED, 0, "clear", g_get_real_time());
	app->busy_work++;
	ai_thread_store_save_async(app->store, copy, NULL, on_closed_save, app);
}

/* The next prompt names it again. */
static void
session_forget_title(Session *s)
{
	ai_thread_set_field(s->thread, "title", NULL);
	g_object_set(s->work, "title", "", NULL);
}

static void
session_clear_transcript(Session *s)
{
	s->decision_generation++;
	if (s->decision_cancel != NULL)
		g_cancellable_cancel(s->decision_cancel);
	session_archive_copy(s);
	ai_conversation_clear(s->conversation);
	s->thread_blocks = s->thread_messages = 0;
	ai_thread_truncate(s->thread, 0, 0);
	/* A name somebody gave it stays. */
	if (ai_thread_get_title_source(s->thread) != AI_THREAD_TITLE_PERSON)
		session_forget_title(s);
	s->selected = -1;
	s->follow = TRUE;
	s->app->sel_anchor_row = -1;
	session_save(s);
}

/*
 * Replace session-owned state while keeping the person's settings.  A new
 * conversation also forgets approvals, todos and agents' results.  Old
 * callbacks are detached before anything is cancelled, so none can
 * repopulate the empty screen.
 */
static void
session_reset(Session *s)
{
	App *app = s->app;
	g_autoptr(AiConversation) previous = g_object_ref(s->conversation);
	GObject *provider = ai_conversation_get_provider(previous);
	g_autoptr(AiConversation) fresh = ai_conversation_new(provider);
	g_autoptr(AiBrigade) brigade = NULL;
	AiPermissionMode mode = ai_conversation_get_access_mode(previous);
	guint i;

	g_object_set(fresh, "work-session", s->work, NULL);
	ai_conversation_set_system_prompt(fresh, s->system_prompt != NULL ? s->system_prompt
		: ai_conversation_get_system_prompt(previous));
	ai_conversation_set_working_directory(fresh, ai_conversation_get_working_directory(previous));
	ai_conversation_set_max_tokens(fresh, ai_conversation_get_max_tokens(previous));
	ai_conversation_set_stream(fresh, ai_conversation_get_stream(previous));
	ai_conversation_set_local_tools(fresh, ai_conversation_get_local_tools(previous));
	ai_conversation_set_command_set(fresh, s->commands);
	if (app->mcp_host != NULL && s == g_ptr_array_index(app->sessions, 0))
	{
		g_autoptr(GError) error = NULL;

		/* Bind before discarding anything: a failed write of a config must
		 * leave this session and its MCP clients as they are. */
		if (!ai_mcp_host_bind(app->mcp_host, fresh, mcp_executable, !opt_mcp_no_inject, &error))
		{
			say(s, "Session unchanged: MCP reset failed: %s", error->message);
			return;
		}
	}
	session_archive_copy(s);
	asks_drop_session(app, s);
	g_signal_handlers_disconnect_by_data(previous, s);
	g_signal_handlers_disconnect_by_data(ai_conversation_get_transcript(previous), s);
	g_signal_handlers_disconnect_by_data(ai_conversation_get_executor(previous), s);
	if (ai_conversation_get_brigade(previous) != NULL)
	{
		brigade = g_object_ref(ai_conversation_get_brigade(previous));
		ai_conversation_set_brigade(previous, NULL);
		ai_brigade_cancel_all(brigade);
	}
	/* A missing id alone is insufficient when --continue was selected. */
	if (AI_IS_CLI_CLIENT(provider))
	{
		ai_cli_client_set_session_id(AI_CLI_CLIENT(provider), NULL);
		set_if_any(provider, "continue-session", GINT_TO_POINTER(FALSE));
	}
	if (s->decision_cancel != NULL)
		g_cancellable_cancel(s->decision_cancel);
	s->decision_generation++;
	s->link_generation++;
	s->outcome = NULL;
	if (ai_conversation_get_plan_mode(previous))
		ai_conversation_set_plan_mode(previous, FALSE, NULL);
	for (i = 0; i < s->side_questions->len; i++)
		ai_conversation_cancel(g_ptr_array_index(s->side_questions, i));

	s->thread_blocks = s->thread_messages = 0;
	ai_thread_truncate(s->thread, 0, 0);
	session_forget_title(s);
	g_set_object(&s->conversation, fresh);
	session_connect(s);
	if (app->catalog != NULL)
		ai_conversation_set_model_catalog(s->conversation, app->catalog);
	if (app->interactive)
	{
		ai_conversation_set_approval_store(s->conversation, app->approvals, work_field(s->work, "project"));
		ai_conversation_set_usage_ledger(s->conversation, app->ledger, s->id, work_field(s->work, "project"));
		if (app->generator != NULL)
			ai_conversation_set_text_generator(s->conversation, app->generator);
		ai_conversation_apply_config(s->conversation, app->config);
	}
	if (mode != AI_PERMISSION_MODE_DEFAULT)
		session_set_mode(s, mode, NULL);

	/* Forget drafts and navigation as well as the visible conversation. */
	ai_loop_runner_clear(s->loops);
	ai_prompt_queue_clear(s->queue);
	ai_tui_composer_clear(&s->draft);
	ai_tui_composer_init(&s->draft);
	g_clear_list(&s->attachments, g_object_unref);
	completion_close(s);
	s->completion_dismissed = FALSE;
	s->scroll = 0;
	s->selected = -1;
	s->follow = TRUE;
	s->awaiting_since = 0;
	g_clear_pointer(&app->search, g_free);
	app->sel_anchor_row = -1;
	app->feedback_until = 0;
	app->intro_started = g_get_monotonic_time();
	session_start_mcp(s);
	session_queue_changed(s);
	app_sync_herdr(s);
}

/* ================================================================
 * The list
 * ================================================================ */

static AiTuiMark
session_mark(App *app, Session *s)
{
	if (asks_count(app, s) > 0)
		return AI_TUI_MARK_WAITING;
	if (app_is_busy(s))
		return AI_TUI_MARK_RUNNING;
	if (s->failed)
		return AI_TUI_MARK_FAILED;
	return ai_thread_get_unread(s->thread) && s != app->s ? AI_TUI_MARK_UNREAD : AI_TUI_MARK_NONE;
}

static AiTuiListItem *
item_for(App *app, AiThread *thread, Session *s, gint64 now)
{
	AiTuiListItem *item = ai_tui_list_item_new(ai_thread_get_id(thread));
	const gchar *status = g_hash_table_lookup(app->elsewhere, item->id);

	item->title = g_strdup(ai_thread_get_field(thread, "title"));
	item->project = g_strdup(s != NULL ? work_field(s->work, "project") : ai_thread_get_field(thread, "project"));
	if (item->project == NULL || *item->project == '\0')
	{
		g_free(item->project);
		item->project = g_strdup(ai_thread_get_field(thread, "directory"));
	}
	item->branch = g_strdup(s != NULL ? work_field(s->work, "branch") : ai_thread_get_field(thread, "branch"));
	item->provider = g_strdup(ai_thread_get_field(thread, "provider"));
	/* One nobody has written in yet has no age worth a column. */
	item->updated = s != NULL && !s->stored ? 0 : ai_thread_get_updated(thread);
	item->lifecycle = ai_thread_get_lifecycle(thread, now);
	item->open = s != NULL;
	if (s != NULL)
	{
		item->mark = session_mark(app, s);
		item->draft = !ai_tui_composer_is_blank(&s->draft);
		item->queued = ai_prompt_queue_get_length(s->queue);
	}
	else
	{
		const gchar *draft = ai_thread_get_draft(thread, NULL, NULL);

		g_autoptr(AiThreadRecord) record = ai_thread_record_new_for_thread(thread);
		AiThreadState state = ai_thread_record_get_state(record);

		item->draft = draft != NULL && *draft != '\0';
		item->mark = status != NULL ? (g_str_equal(status, "INPUT") ? AI_TUI_MARK_WAITING : AI_TUI_MARK_ELSEWHERE)
			: state == AI_THREAD_STATE_WAITING ? AI_TUI_MARK_WAITING
			: state == AI_THREAD_STATE_WORKING ? AI_TUI_MARK_RUNNING
			: ai_thread_get_unread(thread) ? AI_TUI_MARK_UNREAD : AI_TUI_MARK_NONE;
	}
	item->outside = thread_is_exposed(thread);
	return item;
}

typedef struct
{
	AiThread *thread;
	Session  *session;
} Listed;

static gint
by_thread(gconstpointer a, gconstpointer b, gpointer data)
{
	return ai_thread_compare(((const Listed *)a)->thread, ((const Listed *)b)->thread, *(gint64 *)data);
}

/* What the left side shows: every open session, and every stored one that
 * is not settled, snoozed or archived. */
static GPtrArray *
app_list_items(App *app, gboolean all)
{
	GPtrArray *items = g_ptr_array_new_with_free_func((GDestroyNotify)ai_tui_list_item_free);
	g_autoptr(GArray) listed = g_array_new(FALSE, FALSE, sizeof(Listed));
	gint64 now = g_get_real_time();
	GList *l;
	guint i;

	for (i = 0; i < app->sessions->len; i++)
	{
		Session *s = g_ptr_array_index(app->sessions, i);
		Listed one = { s->thread, s };

		g_array_append_val(listed, one);
	}
	for (l = app->threads; l != NULL; l = l->next)
	{
		AiThreadLifecycle state = ai_thread_get_lifecycle(l->data, now);
		Listed one = { l->data, NULL };

		if (session_find(app, ai_thread_get_id(l->data)) != NULL ||
		    (!all && state != AI_THREAD_ACTIVE && state != AI_THREAD_PINNED))
			continue;
		g_array_append_val(listed, one);
	}
	g_array_sort_with_data(listed, by_thread, &now);
	for (i = 0; i < listed->len; i++)
	{
		Listed *one = &g_array_index(listed, Listed, i);
		AiTuiListItem *item = item_for(app, one->thread, one->session, now);

		item->order = i;
		g_ptr_array_add(items, item);
	}
	ai_tui_list_sort(items);
	return items;
}

static void
app_list_changed(App *app)
{
	g_clear_pointer(&app->items, g_ptr_array_unref);
	app_schedule_redraw(app);
}

static void
on_threads_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	g_autoptr(GError) error = NULL;
	GList *threads = ai_thread_store_list_finish(AI_THREAD_STORE(source), result, &error);

	app->threads_loading = FALSE;
	app->busy_work--;
	if (error == NULL)
	{
		g_list_free_full(app->threads, g_object_unref);
		app->threads = threads;
	}
	else
		g_debug("listing threads: %s", error->message);
	app_list_changed(app);
}

static gboolean
on_reload_due(gpointer user_data)
{
	App *app = user_data;

	if (app->threads_loading)
		return G_SOURCE_CONTINUE;
	app->threads_id = 0;
	app->threads_loading = TRUE;
	app->busy_work++;
	ai_thread_store_list_async(app->store, app->cancel, on_threads_listed, app);
	return G_SOURCE_REMOVE;
}

/* Many changes at once are one reading. */
static void
app_reload_threads(App *app)
{
	if (app->store != NULL && app->running && app->threads_id == 0)
		app->threads_id = g_timeout_add(250, on_reload_due, app);
}

static void
on_store_changed(AiThreadStore *store, const gchar *id, gpointer user_data)
{
	Session *s = session_find(user_data, id);

	if (s != NULL)
		watch_look(s);
	app_reload_threads(user_data);
}

/* Another program rewrote a thread this one has open: ours goes on as a
 * thread of its own.  The loops and the agents stay under the
 * name they were opened with. */
static void
on_store_split(AiThreadStore *store, AiThread *thread, const gchar *old_id, gpointer user_data)
{
	App *app = user_data;
	Session *s = session_find(app, old_id);

	if (s == NULL)
		return;
	g_free(s->id);
	s->id = g_strdup(ai_thread_get_id(thread));
	if (s->claim_fd >= 0)
		close(s->claim_fd);
	s->claim_fd = -1;
	session_claim(s);
	say(s, "Another program changed this conversation. Both are kept: this one goes on as a copy.");
	app_reload_threads(app);
}

/* ---- a word about one that is not open ---- */

static AiThread *
app_find_thread(App *app, const gchar *id)
{
	Session *s = session_find(app, id);
	GList *l;

	if (s != NULL)
		return s->thread;
	for (l = app->threads; l != NULL; l = l->next)
		if (g_strcmp0(ai_thread_get_id(l->data), id) == 0)
			return l->data;
	return NULL;
}

static void
on_row_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	g_autoptr(GError) error = NULL;

	app->busy_work--;
	if (!ai_thread_store_save_finish(AI_THREAD_STORE(source), result, &error) && app->running)
		app_message(app, "Not saved: %s", error->message);
	app_reload_threads(app);
}

static void
app_save_thread(App *app, AiThread *thread)
{
	Session *s = session_find(app, ai_thread_get_id(thread));

	app_list_changed(app);
	if (s != NULL)
	{
		session_save(s);
		return;
	}
	app->busy_work++;
	ai_thread_store_save_async(app->store, thread, NULL, on_row_saved, app);
}

/* Pin, snooze, settle, archive: or back to active when it is that. */
static void
app_set_lifecycle(App *app, AiThread *thread, AiThreadLifecycle state, gint64 until)
{
	gint64 now = g_get_real_time();
	gboolean back = ai_thread_get_lifecycle(thread, now) == state && until == 0;
	static const gchar * const DONE[] = { "Pinned", "Active again", "Snoozed", "Settled", "Archived" };

	if (!ai_thread_set_lifecycle(thread, back ? AI_THREAD_ACTIVE : state, until, "person", now))
	{
		app_message(app, "Nothing changed");
		return;
	}
	g_free(app->undo_id);
	app->undo_id = g_strdup(ai_thread_get_id(thread));
	app_save_thread(app, thread);
	if (!back && state == AI_THREAD_SETTLED)
		scripts_settle(app, thread);
	{
		g_autofree gchar *undo = how_to(app, "undo-session");

		app_message(app, "%s. %s takes it back", DONE[back ? AI_THREAD_ACTIVE : state], undo);
	}
}

/* ---- who else has one open ---- */

static void
elsewhere_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GHashTable *found = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_autolist(AiWorkSession) rows = ai_work_session_list(data, NULL);
	GList *l;

	for (l = rows; l != NULL; l = l->next)
	{
		const gchar *status = work_field(l->data, "status");

		if (*status != '\0' && !g_str_equal(status, "DISCONNECTED"))
			g_hash_table_insert(found, g_strdup(ai_work_session_get_id(l->data)), g_strdup(status));
	}
	g_task_return_pointer(task, found, (GDestroyNotify)g_hash_table_unref);
}

static void
on_elsewhere(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	GHashTable *found = g_task_propagate_pointer(G_TASK(result), NULL);
	GHashTableIter iter;
	gpointer key, value;
	gboolean changed = FALSE;

	app->elsewhere_loading = FALSE;
	app->busy_work--;
	if (found == NULL)
		return;
	changed = g_hash_table_size(found) != g_hash_table_size(app->elsewhere);
	g_hash_table_iter_init(&iter, found);
	while (!changed && g_hash_table_iter_next(&iter, &key, &value))
		changed = g_strcmp0(g_hash_table_lookup(app->elsewhere, key), value) != 0;
	g_hash_table_unref(app->elsewhere);
	app->elsewhere = found;
	if (changed)
		app_list_changed(app);
}

static void
app_look_elsewhere(App *app)
{
	g_autoptr(GTask) task = NULL;

	if (app->elsewhere_loading || !app->running)
		return;
	app->elsewhere_loading = TRUE;
	app->busy_work++;
	task = g_task_new(NULL, NULL, on_elsewhere, app);
	g_task_set_task_data(task, g_strdup(app->work_directory), g_free);
	g_task_run_in_thread(task, elsewhere_thread);
}

/* ---- looking at one without going to it ---- */

static void
on_preview_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	g_autoptr(AiThread) thread = ai_thread_store_load_finish(AI_THREAD_STORE(source), result, NULL);
	g_autoptr(AiTranscript) transcript = NULL;
	guint i, n;

	app->busy_work--;
	if (thread == NULL || g_strcmp0(ai_thread_get_id(thread), app->preview_id) != 0)
		return;
	transcript = ai_transcript_new();
	n = ai_thread_get_n_blocks(thread);
	/* The end of it is what one recognises it by. */
	for (i = n > 60 ? n - 60 : 0; i < n; i++)
	{
		g_autoptr(AiViewBlock) block = ai_thread_dup_view_block(thread, i);

		if (block != NULL)
			ai_transcript_append(transcript, block);
	}
	g_clear_pointer(&app->preview_rows, ai_tui_rows_free);
	app->preview_rows = ai_tui_rows_new(transcript);
	app_schedule_redraw(app);
}

static void
session_preview(App *app, const gchar *id)
{
	if (g_strcmp0(app->preview_id, id) == 0)
		return;
	preview_clear(app);
	app_schedule_redraw(app);
	if (id == NULL || g_strcmp0(id, app->s->id) == 0)
		return;
	app->preview_id = g_strdup(id);
	if (session_find(app, id) != NULL)
		return;
	app->busy_work++;
	ai_thread_store_load_async(app->store, id, app->cancel, on_preview_loaded, app);
}
