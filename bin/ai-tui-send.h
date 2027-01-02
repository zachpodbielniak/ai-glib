/*
 * ai-tui-send.h - From a draft to a turn, and what happens around one
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Enter goes through here whatever it becomes: a command, a turn, a place
 * in the queue, words into the running turn.  Around a turn: the files
 * are saved before and after, pictures are hung on the prompt, the thread
 * is written, and the next queued prompt follows.
 */

#pragma once

#include "ai-tui-app.h"

/* A snapshot that takes longer than this is given up: the prompt goes. */
#define CHECKPOINT_WAIT_S (6)

static gboolean
app_is_busy(Session *s)
{
	return s->sending || ai_conversation_get_busy(s->conversation);
}

/* Publish expansion, provider I/O and approvals through one state mapping.
 * This also runs in dump mode, where there is no screen. */
static void
app_sync_herdr(Session *s)
{
	App *app = s->app;
	gboolean busy = FALSE;
	guint i;

	work_publish(s);
	for (i = 0; i < app->sessions->len; i++)
		busy |= app_is_busy(g_ptr_array_index(app->sessions, i));
	ai_tui_herdr_update(app->herdr, busy, app->asks->len > 0);
}

static gboolean
send_error_is_cancelled(const GError *error)
{
	return error != NULL &&
		(g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
		 g_error_matches(error, AI_ERROR, AI_ERROR_CANCELLED));
}

/* ================================================================
 * Telling somebody who is not looking
 * ================================================================ */

static const gchar *
session_title(Session *s)
{
	const gchar *title = ai_thread_get_field(s->thread, "title");

	return title != NULL && *title != '\0' ? title : "New session";
}

static gboolean
session_is_seen(Session *s)
{
	return s == s->app->s && s->app->focused && !s->app->suspended && !s->app->dashboard;
}

static void
session_notify(Session *s, AiNotifyKind kind, const gchar *text)
{
	App *app = s->app;

	if (app->notifier == NULL || !app->running || session_is_seen(s))
		return;
	ai_notifier_notify(app->notifier, kind, s->id, session_title(s), text, g_get_real_time());
}

/* ================================================================
 * The turn
 * ================================================================ */

static void on_sent(GObject *source, GAsyncResult *result, gpointer user_data);
static void on_input_sent(GObject *source, GAsyncResult *result, gpointer user_data);
static void session_hold_turn(Session *s);

static void
held_clear(Session *s)
{
	g_clear_pointer(&s->held_line, g_free);
	g_clear_list(&s->held_blocks, g_object_unref);
	if (s->held_timeout != 0)
	{
		g_source_remove(s->held_timeout);
		s->held_timeout = 0;
	}
}

static void
session_really_send(Session *s)
{
	g_autofree gchar *line = g_steal_pointer(&s->held_line);
	GList *blocks = g_steal_pointer(&s->held_blocks);
	gboolean expand = s->held_expand;
	g_autofree gchar *instructions = NULL;
	GList *l;

	held_clear(s);
	g_clear_list(&s->pending_images, g_object_unref);
	for (l = blocks; l != NULL; l = l->next)
		if (AI_IS_IMAGE_CONTENT(l->data))
			s->pending_images = g_list_append(s->pending_images, g_object_ref(l->data));

	/* What the MCP servers say about their tools goes with every turn. */
	if (s->mcp != NULL && ai_conversation_get_local_tools(s->conversation))
	{
		instructions = ai_mcp_tools_dup_instructions(s->mcp);
		if (instructions != NULL && *instructions != '\0')
		{
			g_autofree gchar *all = g_strdup_printf("%s%s%s", s->system_prompt != NULL ? s->system_prompt : "",
				s->system_prompt != NULL ? "\n\n" : "", instructions);

			ai_conversation_set_system_prompt(s->conversation, all);
		}
	}

	session_ref(s);
	s->blocks_before = ai_transcript_get_n_blocks(ai_conversation_get_transcript(s->conversation));
	/*
	 * One call for the whole pipeline: this file does not know what a
	 * slash or an @ means, or which of them a wrapped CLI handles itself.
	 */
	if (expand)
		ai_conversation_send_input_blocks_async(s->conversation, line, blocks, s->cancellable, on_input_sent, s);
	else
		ai_conversation_send_blocks_async(s->conversation, NULL, line, blocks, s->cancellable, on_sent, s);
	g_list_free_full(blocks, g_object_unref);
	session_flush_thread(s, FALSE);
}

static void
on_checkpoint_before(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiCheckpoint) checkpoint = ai_checkpoint_store_capture_finish(AI_CHECKPOINT_STORE(source), result, &error);

	s->capturing = FALSE;
	if (s->closing)
	{
		held_clear(s);
		session_unref(s);
		return;
	}
	if (checkpoint != NULL)
	{
		g_autofree gchar *number = g_strdup_printf("%u", ai_checkpoint_get_number(checkpoint));

		s->turn_saved = TRUE;
		session_flush_thread(s, FALSE);
		ai_thread_add_checkpoint(s->thread, number, s->held_line, ai_thread_get_n_messages(s->thread),
			ai_thread_get_n_blocks(s->thread), g_get_real_time());
		if (ai_checkpoint_get_n_skipped(checkpoint) > 0 && !s->told_skipped)
		{
			const gchar *path = NULL, *reason = NULL;

			s->told_skipped = TRUE;
			ai_checkpoint_get_skipped(checkpoint, 0, &path, &reason, NULL);
			say(s, "%u file%s not in this turn's snapshot and cannot be put back: %s (%s)%s",
				ai_checkpoint_get_n_skipped(checkpoint), ai_checkpoint_get_n_skipped(checkpoint) == 1 ? " is" : "s are",
				path, reason, ai_checkpoint_get_n_skipped(checkpoint) > 1 ? ", ..." : "");
		}
	}
	else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
		s->no_checkpoints = TRUE;        /* not a git worktree */
	else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		say(s, "No snapshot of the files before this turn: %s", error->message);
	else if (s->held_line != NULL && !g_cancellable_is_cancelled(s->cancellable))
		say(s, "No snapshot of the files before this turn: it took too long.");

	if (s->held_line != NULL)
	{
		if (g_cancellable_is_cancelled(s->cancellable))
		{
			/* Stopped before it began: the words go back to the draft. */
			if (ai_tui_composer_is_blank(&s->draft))
				ai_tui_composer_set(&s->draft, s->held_line);
			held_clear(s);
			s->sending = FALSE;
			app_sync_herdr(s);
			app_schedule_redraw(s->app);
		}
		else
			session_really_send(s);
	}
	session_unref(s);
}

static gboolean
on_checkpoint_late(gpointer user_data)
{
	Session *s = user_data;

	s->held_timeout = 0;
	g_cancellable_cancel(s->capture_cancel);
	return G_SOURCE_REMOVE;
}

/* The held prompt goes now, or when the files are safe. */
static void
session_hold_turn(Session *s)
{
	if (s->capturing)
	{
		/* The last turn's: its end comes back here, and in time. */
		if (s->held_timeout == 0)
			s->held_timeout = g_timeout_add_seconds(CHECKPOINT_WAIT_S, on_checkpoint_late, s);
		return;
	}
	if (s->checkpoints == NULL || s->no_checkpoints)
	{
		session_really_send(s);
		return;
	}
	/* A turn's number is its checkpoint's place in the thread. */
	s->turn = (gint)ai_thread_get_n_checkpoints(s->thread) + 1;
	s->turn_saved = FALSE;
	s->capturing = TRUE;
	g_clear_object(&s->capture_cancel);
	s->capture_cancel = g_cancellable_new();
	if (s->held_timeout == 0)
		s->held_timeout = g_timeout_add_seconds(CHECKPOINT_WAIT_S, on_checkpoint_late, s);
	ai_checkpoint_store_capture_async(s->checkpoints, AI_CHECKPOINT_BEFORE_TURN, s->turn, s->held_line,
		s->capture_cancel, on_checkpoint_before, session_ref(s));
}

static void
on_checkpoint_after(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiCheckpoint) checkpoint = ai_checkpoint_store_capture_finish(AI_CHECKPOINT_STORE(source), result, &error);

	s->capturing = FALSE;
	if (checkpoint == NULL && !s->closing && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		say(s, "No snapshot of the files after this turn: %s", error->message);
	if (!s->closing && s->held_line != NULL)
		session_hold_turn(s);
	session_unref(s);
}

/* Starts a turn.  @blocks is taken. */
static void
session_begin(Session *s, const gchar *line, GList *blocks, gboolean expand)
{
	s->follow = TRUE;
	s->sending = TRUE;
	s->failed = FALSE;
	s->interrupting = FALSE;
	s->awaiting_since = 0;
	g_clear_object(&s->cancellable);
	s->cancellable = g_cancellable_new();
	held_clear(s);
	s->held_line = g_strdup(line);
	s->held_blocks = blocks;
	s->held_expand = expand;
	g_clear_pointer(&s->draft.suggestion, g_free);
	app_sync_herdr(s);
	session_hold_turn(s);
	app_schedule_redraw(s->app);
}

static void
session_send_text(Session *s, const gchar *text, gboolean expand)
{
	session_begin(s, text, NULL, expand);
}

/* Cancellation is an intentional stop, not a failed operation. */
static void
session_turn_finished(Session *s, const GError *error)
{
	App *app = s->app;
	gboolean stopped = send_error_is_cancelled(error);

	/* However a turn ended, nothing further happens until somebody says
	 * so: all three hand over. */
	s->awaiting_since = g_get_monotonic_time();
	s->outcome = error == NULL ? "DONE" : stopped ? "STOPPED" : "ERROR";
	s->failed = error != NULL && !stopped;
	work_publish(s);

	if (s->limit != NULL)
	{
		g_autofree gchar *name = ai_provider_factory_dup_name(ai_conversation_get_provider(s->conversation));

		/* After every turn: one that went well ends what was waiting. */
		if (ai_limit_recovery_note_error(s->limit, error, name, g_get_real_time()) && ai_limit_recovery_can_accept(s->limit))
		{
			g_autofree gchar *text = ai_limit_recovery_dup_text(s->limit, g_get_real_time());

			say(s, "%s\n/resume-at-reset goes on when it is over.", text != NULL ? text : "The usage limit was reached.");
		}
	}
	if (s->usage != NULL)
		ai_thread_add_usage(s->thread, s->usage, s->cost);
	g_clear_pointer(&s->usage, ai_usage_free);
	s->cost = -1;
	if (s->checkpoints != NULL && s->turn_saved && !s->capturing)
	{
		s->capturing = TRUE;
		s->turn_saved = FALSE;
		g_clear_object(&s->capture_cancel);
		s->capture_cancel = g_cancellable_new();
		ai_checkpoint_store_capture_async(s->checkpoints, AI_CHECKPOINT_AFTER_TURN, s->turn, NULL,
			s->capture_cancel, on_checkpoint_after, session_ref(s));
	}
	if (!stopped)
		session_notify(s, error != NULL ? AI_NOTIFY_KIND_FAILED : AI_NOTIFY_KIND_FINISHED,
			error != NULL ? error->message : "The turn is complete");
	if (s == app->s)
		ui_feedback(app, error == NULL ? "Turn complete" : stopped ? "Turn stopped" : "Turn failed",
			error == NULL ? AI_STYLE_TOOL_OK : stopped ? AI_STYLE_STATUS : AI_STYLE_ERROR);
}

/* ---- an agent that wants its person to sign in ---- */

static void
on_sign_in(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	Session *s = user_data;
	GObject *provider = ai_conversation_get_provider(s->conversation);
	g_auto(GStrv) argv = NULL;
	g_auto(GStrv) environment = NULL;
	g_autoptr(GError) error = NULL;
	gint status = 0;

	if (value == NULL || s->closing || !g_ascii_isdigit(*value) || !AI_IS_ACP_CLIENT(provider) ||
	    !ai_acp_client_get_terminal_login(AI_ACP_CLIENT(provider), (guint)g_ascii_strtoull(value, NULL, 10), NULL, &argv, &environment))
		return;
	if (!term_suspend_with(s->app, (const gchar * const *)argv, (const gchar * const *)environment, &status, &error))
		say(s, "The sign-in did not start: %s", error->message);
	else if (!g_spawn_check_wait_status(status, NULL))
		say(s, "The sign-in did not succeed. The agent's own words are above, in the terminal.");
	else
		say(s, "Signed in. /retry sends the prompt again.");
	app_schedule_redraw(s->app);
}

static void
on_sign_in_gone(gpointer data)
{
	session_unref(data);
}

/* The ways an ACP agent has that are a program to run in a terminal.  The
 * command stands beside each, and the first answer runs nothing. */
static void
session_offer_sign_in(Session *s)
{
	GObject *provider = ai_conversation_get_provider(s->conversation);
	GList *list = NULL;
	guint i;

	if (!s->app->interactive || s != s->app->s || !AI_IS_ACP_CLIENT(provider) ||
	    ai_minibuffer_get_state(s->app->minibuffer) == AI_MINIBUFFER_PROMPT)
		return;
	for (i = 0; i < 9; i++)
	{
		g_autofree gchar *name = NULL;
		g_auto(GStrv) argv = NULL;
		g_autoptr(GString) command = g_string_new(NULL);
		g_autofree gchar *label = NULL;
		g_autofree gchar *shown = NULL;
		g_autofree gchar *value = g_strdup_printf("%u", i);
		guint k;

		if (!ai_acp_client_get_terminal_login(AI_ACP_CLIENT(provider), i, &name, &argv, NULL))
			break;
		for (k = 0; argv[k] != NULL; k++)
		{
			g_autofree gchar *word = g_shell_quote(argv[k]);

			/* Quotes only where they say something. */
			g_string_append_printf(command, "%s%s", k > 0 ? " " : "",
				argv[k][0] != '\0' && argv[k][strspn(argv[k], "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./:=,@%+")] == '\0' ? argv[k] : word);
		}
		label = ai_tui_clean_line(name);
		shown = ai_tui_clean_line(command->str);
		if (list == NULL)
			list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Not now", "nothing is run", "no"));
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, label, shown, value));
		say(s, "The agent can be signed in to with \"%s\": %s", label, shown);
	}
	if (list == NULL)
		return;
	ai_minibuffer_read(s->app->minibuffer, NULL, "Sign in, in this terminal?", NULL, list, TRUE, on_sign_in, session_ref(s), on_sign_in_gone);
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
}

static void
session_end_send(Session *s, const GError *error, gboolean was_turn)
{
	App *app = s->app;

	s->sending = FALSE;
	g_clear_list(&s->pending_images, g_object_unref);
	app_sync_herdr(s);
	loop_after_turn(s, error);
	if (s->closing)
		return;
	if (was_turn)
	{
		s->outcome = NULL;
		session_flush_thread(s, TRUE);
		session_touch(s);
	}

	/* Dump runs never set running; interactive shutdown has no dump loop
	 * and must not start another turn. */
	if (app->running || app->dump_loop != NULL)
	{
		if (was_turn)
			session_turn_finished(s, error);
		/* A cancelled turn leaves the queue in place so Enter can send it,
		 * unless it was stopped to make way. */
		if ((!send_error_is_cancelled(error) || s->interrupting) && session_flush_queue(s))
			return;
		s->interrupting = FALSE;
	}
	if (app->running && g_error_matches(error, AI_ERROR, AI_ERROR_INVALID_API_KEY))
		session_offer_sign_in(s);
	app_list_changed(app);
	app_schedule_redraw(app);
	if (app->dump_loop != NULL && !app->dump_waiting_models && !s->decision_pending && !loop_dump_continues(s))
		g_main_loop_quit(app->dump_loop);
}

static void
on_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;

	ai_conversation_send_blocks_finish(AI_CONVERSATION(source), result, &error);
	session_end_send(s, error, TRUE);
	session_unref(s);
}

/*
 * A line that went through the input pipeline.  It either sent a turn or
 * resolved to a built-in: the conversation cannot know what /clear means
 * to a terminal, so it hands the decision back.
 */
static void
on_input_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	App *app = s->app;
	g_autoptr(AiCommandResult) command = NULL;
	g_autoptr(GError) error = NULL;

	ai_conversation_send_input_blocks_finish(AI_CONVERSATION(source), result, &command, &error);
	if (command == NULL || error != NULL)
	{
		AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
		AiViewBlock *last = ai_transcript_get_last(transcript);

		/* A turn that failed says so itself; a line that became none has
		 * nobody else to say it. */
		if (error != NULL && !s->closing && (ai_transcript_get_n_blocks(transcript) == s->blocks_before ||
		    !AI_IS_VIEW_STATUS_BLOCK(last) ||
		    ai_view_status_block_get_status_kind(AI_VIEW_STATUS_BLOCK(last)) != AI_VIEW_STATUS_ERROR) &&
		    !send_error_is_cancelled(error))
			say(s, "%s", error->message);
		session_end_send(s, error, TRUE);
		session_unref(s);
		return;
	}

	s->sending = FALSE;
	app_sync_herdr(s);
	if (!s->closing)
	{
		handle_builtin(s, ai_command_result_get_name(command), ai_command_result_get_arguments(command));
		/* A schedulable built-in a loop ran has no reply to judge; its turn
		 * is over when it returns. */
		if (s->loops != NULL && ai_loop_runner_get_active_id(s->loops) != NULL && !app_is_busy(s))
			ai_loop_runner_turn_finished(s->loops, NULL, NULL, g_get_real_time());
		/* /quit clears running; dump mode never sets it. */
		if (!(app->running && session_flush_queue(s)))
		{
			app_schedule_redraw(app);
			if (app->dump_loop != NULL && !app->dump_waiting_models && !s->decision_pending && !loop_dump_continues(s))
				g_main_loop_quit(app->dump_loop);
		}
	}
	session_unref(s);
}

static void
session_stop(Session *s)
{
	if (s->decision_pending && !app_is_busy(s))
	{
		g_cancellable_cancel(s->decision_cancel);
		return;
	}
	if (s->cancellable != NULL)
		g_cancellable_cancel(s->cancellable);
	if (s->capturing && s->held_line != NULL)
		g_cancellable_cancel(s->capture_cancel);
	ai_conversation_cancel(s->conversation);
}

/* ================================================================
 * The queue
 * ================================================================ */

static void
session_queue_changed(Session *s)
{
	ai_thread_set_queue(s->thread, s->queue);
	session_save_soon(s);
	app_list_changed(s->app);
}

static gboolean
session_enqueue(Session *s, const gchar *line, GList *blocks)
{
	g_autoptr(GError) error = NULL;

	if (!ai_prompt_queue_push(s->queue, line, blocks, line[0] == '/', &error))
	{
		app_message(s->app, "%s", error->message);
		return FALSE;
	}
	s->follow = TRUE;
	session_queue_changed(s);
	return TRUE;
}

static gboolean
session_takes_pictures(Session *s)
{
	GObject *provider = ai_conversation_get_provider(s->conversation);

	return !AI_IS_CLI_CLIENT(provider) || ai_cli_client_takes_images(AI_CLI_CLIENT(provider));
}

static void session_prepare(Session *s, const gchar *line, GList *attachments, gboolean other, gboolean now);

/* A picture queued for one provider and now due at one that takes none
 * goes as a file it can open. */
static gboolean
pictures_as_files(Session *s, const gchar *line, GList *blocks)
{
	GList *attachments = NULL, *l;

	if (blocks == NULL || session_takes_pictures(s))
		return FALSE;
	for (l = blocks; l != NULL; l = l->next)
		if (AI_IS_IMAGE_CONTENT(l->data))
		{
			AiImage *image = ai_image_content_get_image(l->data);
			g_autofree gchar *name = g_strdup_printf("picture-%u.%s", g_list_length(attachments) + 1,
				strrchr(ai_image_get_mime_type(image), '/') + 1);

			attachments = g_list_append(attachments, ai_attachment_new_from_bytes(ai_image_get_bytes(image), name));
		}
	if (attachments == NULL)
		return FALSE;
	session_prepare(s, line, attachments, FALSE, TRUE);
	return TRUE;
}

/* The next queued prompt, when nothing stands in its way.  Its words and
 * pictures never touch the draft. */
static gboolean
session_flush_queue(Session *s)
{
	GList *blocks = NULL;
	g_autofree gchar *line = NULL;
	const gchar *name_end;

	if (s->watching || app_is_busy(s) || s->loading || s->attaching || s->moving || ai_prompt_queue_get_length(s->queue) == 0 || ai_prompt_queue_get_paused(s->queue))
		return FALSE;
	line = ai_prompt_queue_pop(s->queue, &blocks);
	session_queue_changed(s);
	if (line == NULL)
		return FALSE;
	name_end = line + strcspn(line, " \n");
	if (line[0] == '/' && !opt_no_expand && blocks == NULL)
	{
		g_autofree gchar *name = g_strndup(line + 1, (gsize)(name_end - line - 1));

		/* A command of ours that waited for the turn. */
		if (ai_action_from_slash(name) != NULL)
		{
			handle_builtin(s, name, *name_end != '\0' ? name_end + 1 : NULL);
			return session_flush_queue(s) || app_is_busy(s);
		}
	}
	if (pictures_as_files(s, line, blocks))
	{
		g_list_free_full(blocks, g_object_unref);
		return TRUE;
	}
	session_begin(s, line, blocks, !opt_no_expand);
	return TRUE;
}

/* Out of editing a queued message, with the draft that was there before. */
static void
queue_edit_done(Session *s, gboolean save)
{
	g_autoptr(GError) error = NULL;

	if (s->queue_edit < 0)
		return;
	if (save && !ai_prompt_queue_replace(s->queue, (guint)s->queue_edit, s->draft.text->str,
	                                     s->draft.text->str[0] == '/', &error))
	{
		app_message(s->app, "%s", error->message);
		return;
	}
	ai_tui_composer_set(&s->draft, s->queue_draft);
	s->draft.cursor = MIN(s->queue_cursor, (guint)s->draft.text->len);
	g_clear_pointer(&s->queue_draft, g_free);
	s->attachments = g_steal_pointer(&s->queue_attachments);
	s->queue_edit = -1;
	session_queue_changed(s);
	page_open(s->app, "queue", NULL);
}

/* ================================================================
 * Steering
 * ================================================================ */

static GObject *
session_steerable(Session *s)
{
	GObject *who = ai_conversation_get_local_tools(s->conversation)
		? G_OBJECT(ai_conversation_get_executor(s->conversation)) : ai_conversation_get_provider(s->conversation);

	return AI_IS_STEERABLE(who) && ai_steerable_can_steer(AI_STEERABLE(who)) ? who : NULL;
}

typedef struct
{
	Session *session;
	gchar   *text;
} Steer;

static void
on_steered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Steer *steer = user_data;
	Session *s = steer->session;
	g_autoptr(GError) error = NULL;
	AiSteerResult how = ai_steerable_steer_finish(AI_STEERABLE(source), result, &error);

	s->steering = FALSE;
	if (!s->closing)
	{
		switch (how)
		{
			case AI_STEER_DELIVERED:
			case AI_STEER_INDETERMINATE:
			{
				g_autofree gchar *said = g_strdup_printf("%s: %s", how == AI_STEER_DELIVERED ? "You, during this turn"
					: "You, during this turn (it may not have arrived)", steer->text);
				g_autoptr(AiViewBlock) block = ai_view_status_block_new(AI_VIEW_STATUS_INFO, said);

				/* Never sent a second time: it may well have been heard. */
				ai_transcript_append(ai_conversation_get_transcript(s->conversation), block);
				break;
			}
			case AI_STEER_REFUSED:
			default:
				if (session_enqueue(s, steer->text, NULL))
				{
					app_message(s->app, "Queued instead: %s", error != NULL ? error->message : "the turn takes no words now");
					session_flush_queue(s);
				}
				break;
		}
	}
	session_unref(s);
	g_free(steer->text);
	g_free(steer);
}

static gboolean
session_steer(Session *s, const gchar *line)
{
	GObject *who = session_steerable(s);
	g_autofree gchar *turn = NULL;
	Steer *steer;

	if (who == NULL || s->steering)
		return FALSE;
	turn = ai_steerable_dup_turn_id(AI_STEERABLE(who));
	steer = g_new0(Steer, 1);
	steer->session = session_ref(s);
	steer->text = g_strdup(line);
	s->steering = TRUE;
	ai_steerable_steer_async(AI_STEERABLE(who), turn, line, NULL, on_steered, steer);
	return TRUE;
}

/* ================================================================
 * Enter
 * ================================================================ */

/* What Enter does during a turn; @other is what the other key does. */
static const gchar *
busy_action(Session *s, gboolean other)
{
	const gchar *word = ai_config_get_while_busy(s->app->config, "ai-tui");

	if (!other)
		return g_str_equal(word, "steer") && session_steerable(s) == NULL ? "queue" : word;
	if (!g_str_equal(word, "queue"))
		return "queue";
	return session_steerable(s) != NULL ? "steer" : "interrupt";
}

/* Ready to go: the text with its blocks, which are taken. */
static void
session_dispatch(Session *s, const gchar *line, GList *blocks, gboolean other)
{
	const gchar *title = ai_thread_get_field(s->thread, "title");
	const gchar *how;

	if ((title == NULL || *title == '\0') && line[0] != '/' && line[0] != '\0')
	{
		g_autofree gchar *first = ai_text_generator_local(AI_TEXT_TITLE, line);

		if (first != NULL)
		{
			ai_thread_set_title(s->thread, first, AI_THREAD_TITLE_PROMPT);
			g_object_set(s->work, "title", first, NULL);
		}
	}
	if (s->moving)
	{
		/* It was written for the directory it is on its way to. */
		if (session_enqueue(s, line, blocks))
			ai_prompt_queue_set_paused(s->queue, FALSE);
		g_list_free_full(blocks, g_object_unref);
		return;
	}
	if (!app_is_busy(s))
	{
		/* What waits goes first, unless it is waiting for a person. */
		if (ai_prompt_queue_get_length(s->queue) > 0)
		{
			if (session_enqueue(s, line, blocks))
			{
				ai_prompt_queue_set_paused(s->queue, FALSE);
				session_flush_queue(s);
			}
			g_list_free_full(blocks, g_object_unref);
			return;
		}
		session_begin(s, line, blocks, !opt_no_expand);
		return;
	}
	how = busy_action(s, other);
	if (g_str_equal(how, "steer") && blocks == NULL && line[0] != '/' && session_steer(s, line))
		return;
	if (session_enqueue(s, line, blocks) && g_str_equal(how, "interrupt"))
	{
		s->interrupting = TRUE;
		ai_prompt_queue_set_paused(s->queue, FALSE);
		session_stop(s);
	}
	g_list_free_full(blocks, g_object_unref);
}

typedef struct
{
	Session  *session;
	gchar    *line;
	gboolean  other;
	gboolean  now;            /* it has had its turn in the queue */
	GList    *attachments;
} Prepare;

static void
on_prepared(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Prepare *prepare = user_data;
	Session *s = prepare->session;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	GList *blocks = NULL;
	gboolean ok = ai_attachment_store_prepare_finish(AI_ATTACHMENT_STORE(source), result, &blocks, &text, &error);

	s->attaching = FALSE;
	if (s->closing)
		g_list_free_full(blocks, g_object_unref);
	else if (!ok)
	{
		/* A message does not go without what belongs to it. */
		app_message(s->app, "Not sent: %s", error->message);
		if (ai_tui_composer_is_blank(&s->draft) && s->attachments == NULL)
		{
			ai_tui_composer_set(&s->draft, prepare->line);
			s->attachments = g_steal_pointer(&prepare->attachments);
		}
	}
	else
	{
		g_autofree gchar *line = text != NULL ? g_strdup_printf("%s%s%s", prepare->line,
			*prepare->line != '\0' ? "\n\n" : "", text) : g_strdup(prepare->line);

		if (prepare->now)
			session_begin(s, line, blocks, !opt_no_expand);
		else
			session_dispatch(s, line, blocks, prepare->other);
	}
	app_schedule_redraw(s->app);
	g_list_free_full(prepare->attachments, g_object_unref);
	g_free(prepare->line);
	g_free(prepare);
	session_unref(s);
}

/* @attachments is taken. */
static void
session_prepare(Session *s, const gchar *line, GList *attachments, gboolean other, gboolean now)
{
	Prepare *prepare = g_new0(Prepare, 1);

	prepare->session = session_ref(s);
	prepare->line = g_strdup(line);
	prepare->other = other;
	prepare->now = now;
	prepare->attachments = attachments;
	s->attaching = TRUE;
	ai_attachment_store_prepare_async(s->app->attachments, prepare->attachments,
		AI_PROVIDER(ai_conversation_get_provider(s->conversation)),
		ai_conversation_get_working_directory(s->conversation), NULL, on_prepared, prepare);
}

static void
session_take_draft(Session *s, const gchar *line)
{
	ai_tui_composer_remember(&s->draft, line);
	ai_tui_composer_set(&s->draft, NULL);
	g_clear_pointer(&s->secret_ok, g_free);
	s->completion_dismissed = FALSE;
	completion_close(s);
	composer_changed(s);
}

/* ---- something that looks like a secret ---- */

typedef struct
{
	Session  *session;
	gboolean  other;
	gchar    *text;       /* the draft as it was, while it is put away */
} SecretAsk;

static void
secret_ask_free(gpointer data)
{
	SecretAsk *ask = data;

	session_unref(ask->session);
	ai_secret_wipe(ask->text);
	g_free(ask);
}

/* The secret is in a file by now and the draft names that file. */
static void
on_secret_kept(GObject *source, GAsyncResult *result, gpointer user_data)
{
	SecretAsk *ask = user_data;
	Session *s = ask->session;
	g_autoptr(GError) error = NULL;
	gchar *text = ai_secret_vault_protect_finish(AI_SECRET_VAULT(source), result, &error);

	s->app->busy_work--;
	if (!s->closing && s->app->running)
	{
		if (text == NULL)
			app_message(s->app, "Nothing was sent. %s", error->message);
		else if (g_strcmp0(ask->text, s->draft.text->str) != 0)
			app_message(s->app, "You went on typing, so the draft is as it was");
		else
		{
			ai_tui_composer_set(&s->draft, text);
			g_free(s->secret_ok);
			s->secret_ok = g_strdup(text);
			session_touch(s);
			app_message(s->app, "It is in a file only you can read, for %u minutes. An agent that reads files can read it. Enter sends",
				AI_SECRET_VAULT_DEFAULT_TTL / 60);
		}
		app_schedule_redraw(s->app);
	}
	ai_secret_wipe(text);
	secret_ask_free(ask);
}

static void
on_secret_answer(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	SecretAsk *ask = user_data;
	Session *s = ask->session;

	if (value == NULL || s->closing || g_str_equal(value, "edit"))
		return;
	if (g_str_equal(value, "redact"))
	{
		g_autofree gchar *redacted = ai_secret_redact(s->draft.text->str);

		ai_tui_composer_set(&s->draft, redacted);
	}
	if (g_str_equal(value, "file"))
	{
		SecretAsk *keep = g_new0(SecretAsk, 1);

		/* The files go with the vault, so it is the program's. */
		if (s->app->secrets == NULL)
			s->app->secrets = ai_secret_vault_new(NULL);
		keep->session = session_ref(s);
		keep->text = g_strdup(s->draft.text->str);
		s->app->busy_work++;
		ai_secret_vault_protect_async(s->app->secrets, s->draft.text->str, 0, s->app->cancel, on_secret_kept, keep);
		return;
	}
	g_free(s->secret_ok);
	s->secret_ok = g_strdup(s->draft.text->str);
	session_submit(s, ask->other);
}

/* TRUE when there is a question to be answered first. */
static gboolean
session_ask_about_secrets(Session *s, gboolean other)
{
	GList *found;
	GList *candidates = NULL;
	g_autofree gchar *note = NULL;
	SecretAsk *ask;

	if (g_strcmp0(s->secret_ok, s->draft.text->str) == 0)
		return FALSE;
	found = ai_secret_scan(s->draft.text->str);
	if (found == NULL)
		return FALSE;
	note = g_strdup_printf("This looks like %s%s. It would go to %s and stay in the history.",
		ai_secret_match_get_name(found->data), found->next != NULL ? " and more" : "",
		ai_provider_get_name(AI_PROVIDER(ai_conversation_get_provider(s->conversation))));
	g_list_free_full(found, (GDestroyNotify)ai_secret_match_free);
	/* The harmless answer is the first: it is what Enter takes. */
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PLAIN, "Keep editing", "nothing is sent", "edit"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PLAIN, "Send without it", "the secret is blacked out", "redact"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PLAIN, "Put it in a file and name that instead",
		"for 15 minutes; an agent that reads files can read it", "file"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PLAIN, "Send it as it is", NULL, "send"));
	ask = g_new0(SecretAsk, 1);
	ask->session = session_ref(s);
	ask->other = other;
	ai_minibuffer_read(s->app->minibuffer, NULL, "A secret?", NULL, candidates, TRUE, on_secret_answer, ask, secret_ask_free);
	ai_minibuffer_set_note(s->app->minibuffer, note);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
	return TRUE;
}

/* Whether @line is a command of ours, by its slash name or its own. */
static gchar *
own_command(Session *s, const gchar *line)
{
	g_autofree gchar *name = NULL;
	g_autoptr(AiCommand) known = NULL;

	if (opt_no_expand || line[0] != '/')
		return NULL;
	name = g_strndup(line + 1, strcspn(line + 1, " \t\r\n"));
	if (ai_action_from_slash(name) != NULL)
		return g_strdup(ai_action_from_slash(name));
	/* A skill of that name is the person's own and comes first. */
	known = ai_command_set_lookup(s->commands, name);
	return known == NULL && ai_action_is_known(name) ? g_steal_pointer(&name) : NULL;
}

/* These change what a running turn is made of, so they wait for its end. */
static gboolean
waits_for_turn(const gchar *action)
{
	static const gchar * const WAIT[] = { "clear-session", "reset-session", "switch-model", "switch-provider",
		"switch-effort", "change-directory", "compact", "context", "retry", "rewind-files", "edit-from-here", NULL };

	return g_strv_contains(WAIT, action);
}

static void
session_submit(Session *s, gboolean other)
{
	App *app = s->app;
	g_autofree gchar *line = NULL;
	g_autofree gchar *action = NULL;

	if (s->queue_edit >= 0)
	{
		queue_edit_done(s, TRUE);
		return;
	}
	if (s->loading || s->attaching)
	{
		app_message(app, s->loading ? "This session is still being opened" : "An attachment is still being read");
		return;
	}
	line = g_strstrip(g_strdup(s->draft.text->str));
	if (line[0] == '\0' && s->attachments == NULL)
	{
		ai_tui_composer_set(&s->draft, NULL);
		if (!app_is_busy(s) && ai_prompt_queue_get_length(s->queue) > 0)
		{
			ai_prompt_queue_set_paused(s->queue, FALSE);
			session_flush_queue(s);
		}
		return;
	}

	action = own_command(s, line);
	if (s->watching && action == NULL)
	{
		if (!session_ask_about_secrets(s, other))
			watch_submit(s, line);
		return;
	}
	if (action != NULL)
	{
		const gchar *rest = line + strcspn(line, " \t\r\n");

		if (s->moving || (app_is_busy(s) && waits_for_turn(action)))
		{
			if (session_enqueue(s, line, NULL))
			{
				session_take_draft(s, line);
				if (s->moving)
					ai_prompt_queue_set_paused(s->queue, FALSE);
			}
			return;
		}
		/* A question that is refused keeps its words in the draft. */
		if (g_str_equal(action, "side-question"))
		{
			while (g_ascii_isspace(*rest))
				rest++;
			if (app_side_question(s, rest))
				session_take_draft(s, line);
			return;
		}
		session_take_draft(s, line);
		app->from_slash = TRUE;
		ai_actions_run_slash(app->actions, line);
		app->from_slash = FALSE;
		app_schedule_redraw(app);
		return;
	}
	if (session_ask_about_secrets(s, other))
		return;

	session_take_draft(s, line);
	if (s->attachments == NULL)
	{
		session_dispatch(s, line, NULL, other);
		app_schedule_redraw(app);
		return;
	}
	session_prepare(s, line, g_steal_pointer(&s->attachments), other, FALSE);
	app_schedule_redraw(app);
}

/* ================================================================
 * Attaching
 * ================================================================ */

static void
session_attach(Session *s, AiAttachment *attachment)
{
	g_autofree gchar *what = ai_attachment_dup_description(attachment);

	s->attachments = g_list_append(s->attachments, attachment);
	app_message(s->app, "Attached %s; Enter sends it, clear-draft drops it", what);
	app_schedule_redraw(s->app);
}

static void
on_attachment_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	AiAttachment *attachment = ai_attachment_load_finish(result, &error);

	s->attaching = FALSE;
	if (s->closing)
		g_clear_object(&attachment);
	else if (attachment != NULL)
		session_attach(s, attachment);
	else
		app_message(s->app, "%s", error->message);
	session_unref(s);
}

static void
session_attach_path(Session *s, const gchar *path)
{
	s->attaching = TRUE;
	ai_attachment_load_async(path, NULL, on_attachment_loaded, session_ref(s));
}

/* A completed clipboard read belongs to the draft, never the running turn. */
static void
on_image_pasted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiImageContent) image = g_task_propagate_pointer(G_TASK(result), &error);

	s->attaching = FALSE;
	g_clear_object(&s->attach_cancel);
	if (!s->closing && image != NULL)
	{
		AiImage *picture = ai_image_content_get_image(image);
		g_autofree gchar *name = g_strdup_printf("clipboard-%u.%s", g_list_length(s->attachments) + 1,
			strrchr(ai_image_get_mime_type(picture), '/') + 1);

		session_attach(s, ai_attachment_new_from_bytes(ai_image_get_bytes(picture), name));
	}
	else if (!s->closing)
		app_message(s->app, "%s", error->message);
	app_schedule_redraw(s->app);
	session_unref(s);
}

/* Terminal paste carries text only; this explicitly reads the desktop's
 * image selection, with the original Wayland MIME bytes and an X11 PNG
 * fallback. */
static void
session_paste_image(Session *s)
{
	const gchar *wayland[] = { "wl-paste", "--no-newline", "--type", "image", NULL };
	const gchar *x11[] = { "xclip", "-selection", "clipboard", "-t", "image/png", "-o", NULL };

	if (s->attaching)
		return;
	completion_close(s);
	s->attaching = TRUE;
	s->attach_cancel = g_cancellable_new();
	app_message(s->app, "Reading the clipboard's picture...");
	tui_clipboard_read_async(g_getenv("WAYLAND_DISPLAY") != NULL ? wayland : x11,
	                         s->attach_cancel, 5000, on_image_pasted, session_ref(s));
}

/* A whole paste, at once.  Much text becomes a file beside the message. */
static void
session_paste(Session *s, const gchar *text)
{
	if (strlen(text) > AI_ATTACHMENT_PASTE_LIMIT)
	{
		g_autofree gchar *name = g_strdup_printf("pasted-%u.txt", g_list_length(s->attachments) + 1);

		session_attach(s, ai_attachment_new_from_text(text, name));
		return;
	}
	/* A picture or a file dropped on the terminal arrives as its path. */
	if (s->draft.text->len == 0 && text[0] == '/' && strchr(text, '\n') == NULL && strlen(text) < 4096)
	{
		g_autofree gchar *path = g_strchomp(g_strdup(text));

		if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		{
			session_attach_path(s, path);
			return;
		}
	}
	ai_tui_composer_insert(&s->draft, text);
	s->completion_dismissed = TRUE;
	completion_close(s);
	composer_changed(s);
}
