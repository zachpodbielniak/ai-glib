/*
 * ai-tui-watch.h - A session that somebody else runs
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A thread has one claim, and who holds it runs its turns: this program,
 * a window, or the background process of `ai thread` and of a schedule.
 * Two at once would be two agents in one provider session.  So a session
 * without the claim is only looked at here.  It follows what is written,
 * shows what it asks (and the answer goes to the process that asked), and
 * can be taken over when nobody is at the other end.
 *
 * What is read and posted is files, so all of it is on a worker.
 */

#pragma once

#include "ai-tui-app.h"

/* How long taking over waits for a background process to stop. */
#define TAKE_OVER_MS (15000)

typedef struct
{
	gint     lock_fd;        /* the dashboard's, or -1 */
	gint     claim_fd;       /* the thread's, or -1 */
	gboolean held;           /* somebody else has one of them */
	gboolean waiting;        /* a question of a background turn is open */
} Claims;

static void
claims_clear(Claims *claims)
{
	if (claims->lock_fd >= 0)
		close(claims->lock_fd);
	if (claims->claim_fd >= 0)
		close(claims->claim_fd);
	claims->lock_fd = claims->claim_fd = -1;
}

/*
 * Worker, or before the loop runs.  @stored: the thread is in the store, so
 * somebody else may have it.  A turn that was parked with a question is
 * left to the process that will go on with the answer.
 */
static void
claims_take(Claims *claims, const gchar *registry, const gchar *id, gboolean stored)
{
	g_autoptr(GError) error = NULL;

	claims->claim_fd = -1;
	claims->held = claims->waiting = FALSE;
	claims->lock_fd = claim_session(registry, id);
	if (claims->lock_fd < 0)
		claims->held = TRUE;
	if (!stored)
		return;
	if (!claims->held)
	{
		g_autoptr(AiThreadRecord) record = NULL;

		claims->claim_fd = ai_thread_claim(NULL, id, 250, &error);
		if (claims->claim_fd < 0)
			claims->held = TRUE;
		else
		{
			record = ai_thread_record_load(NULL, id, NULL);
			claims->waiting = record != NULL && ai_thread_record_get_state(record) == AI_THREAD_STATE_WAITING;
		}
	}
	if (claims->held || claims->waiting)
		claims_clear(claims);
}

/* ---- the claim of one that is new ---- */

static void
claim_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_task_return_int(task, ai_thread_claim(NULL, data, 250, NULL));
}

static void
on_claimed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	gint fd = (gint)g_task_propagate_int(G_TASK(result), NULL);

	s->claiming = FALSE;
	s->app->busy_work--;
	if (fd >= 0 && (s->closing || s->claim_fd >= 0))
		close(fd);
	else if (fd >= 0)
		s->claim_fd = fd;
	session_unref(s);
}

/* Once the store has it, others can find it and send to it. */
static void
session_claim(Session *s)
{
	g_autoptr(GTask) task = NULL;

	if (s->claim_fd >= 0 || s->claiming || s->watching || s->closing || !s->app->interactive)
		return;
	s->claiming = TRUE;
	s->app->busy_work++;
	task = g_task_new(NULL, NULL, on_claimed, session_ref(s));
	g_task_set_task_data(task, g_strdup(s->id), g_free);
	g_task_run_in_thread(task, claim_thread);
}

/* ---- what outside text allows ---- */

/* Whether text of somebody unknown has reached it, and its owner did not
 * say that this is all right. */
static gboolean
thread_is_exposed(AiThread *thread)
{
	g_autoptr(AiThreadRecord) record = ai_thread_record_new_for_thread(thread);
	gboolean external = FALSE, allowed = FALSE;

	g_object_get(record, "external-input", &external, "allow-network", &allowed, NULL);
	return external && !allowed;
}

/* The one place a mode is set.  In the looser ones commands run unasked,
 * and a command can send anything anywhere. */
static AiPermissionMode
session_set_mode(Session *s, AiPermissionMode mode, gchar **reason)
{
	gboolean capped = (mode == AI_PERMISSION_MODE_AUTO || mode == AI_PERMISSION_MODE_FULL_ACCESS) && thread_is_exposed(s->thread);
	AiPermissionMode now = ai_conversation_set_access_mode(s->conversation, capped ? AI_PERMISSION_MODE_ACCEPT_EDITS : mode, reason);

	if (capped && reason != NULL && *reason == NULL)
	{
		g_autoptr(AiThreadRecord) record = ai_thread_record_new_for_thread(s->thread);

		g_object_get(record, "permission-note", reason, NULL);
		if (*reason == NULL)
			*reason = g_strdup("text from outside has reached it, so commands and the network are asked about");
	}
	return now;
}

/* ---- looking ---- */

typedef struct
{
	gchar          *id;
	AiThreadRecord *record;
	AiInteraction  *asked;
	gchar          *holder;
	gboolean        running;
} Sight;

static void
look_free(gpointer data)
{
	Sight *look = data;

	g_free(look->id);
	g_clear_object(&look->record);
	g_clear_object(&look->asked);
	g_free(look->holder);
	g_free(look);
}

static void
look_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Sight *look = data;
	GError *error = NULL;

	look->record = ai_thread_peek(NULL, look->id, g_get_real_time(), &error);
	if (look->record == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	look->holder = ai_thread_dup_holder(NULL, look->id);
	look->running = ai_thread_is_running(NULL, look->id);
	g_task_return_boolean(task, TRUE);
}

/* ---- answering ---- */

typedef struct
{
	Session       *session;
	gchar         *id;
	AiInteraction *asked;
	gchar         *text;     /* a message, when there is no question */
} Post;

static void
post_free(gpointer data)
{
	Post *post = data;

	g_clear_object(&post->asked);
	g_free(post->id);
	g_free(post->text);
	g_free(post);
}

static void
post_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Post *post = data;
	GError *error = NULL;
	gint64 now = g_get_real_time();
	gboolean ok = post->asked != NULL ? ai_thread_answer(NULL, post->id, post->asked, now, &error)
		: ai_thread_post(NULL, post->id, AI_THREAD_POST_SEND, post->text, now, &error);

	if (ok && ai_thread_launch(NULL, post->id, NULL, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_posted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	Post *post = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;

	s->app->busy_work--;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		/* Also when it asks something else by now: the next look shows it. */
		if (!s->closing)
		{
			g_clear_pointer(&s->watch_question, g_free);
			say(s, "%s: %s", post->asked != NULL ? "The answer was not taken" : "Not sent", error->message);
			if (post->text != NULL && ai_tui_composer_is_blank(&s->draft))
				ai_tui_composer_set(&s->draft, post->text);
		}
	}
	else if (!s->closing && post->text != NULL)
		app_message(s->app, "Sent: the background process takes it up");
	watch_look(s);
	session_unref(s);
}

static void
watch_post(Session *s, AiInteraction *asked, const gchar *text)
{
	g_autoptr(GTask) task = g_task_new(NULL, NULL, on_posted, session_ref(s));
	Post *post = g_new0(Post, 1);

	post->id = g_strdup(s->id);
	post->asked = asked != NULL ? g_object_ref(asked) : NULL;
	post->text = g_strdup(text);
	g_task_set_task_data(task, post, post_free);
	s->app->busy_work++;
	g_task_run_in_thread(task, post_thread);
}

static void
on_watched_resolved(AiInteraction *interaction, gpointer user_data)
{
	Session *s = user_data;

	/* Put away unanswered is no answer: the turn goes on waiting. */
	if (!s->closing && ai_interaction_get_state(interaction) == AI_INTERACTION_ANSWERED)
		watch_post(s, interaction, NULL);
}

/* What was written since, on the screen; from the first line that differs,
 * so that somebody reading above is left alone. */
static void
watch_show(Session *s, AiThread *thread)
{
	AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
	guint n = ai_thread_get_n_blocks(thread), old = ai_thread_get_n_blocks(s->thread), same, i, local = 0;

	for (same = 0; same < MIN(n, old); same++)
	{
		const gchar *a = NULL, *b = NULL;

		ai_thread_get_block(thread, same, NULL, &a, NULL);
		ai_thread_get_block(s->thread, same, NULL, &b, NULL);
		if (g_strcmp0(a, b) != 0)
			break;
	}
	if (same < old || n > old)
	{
		s->loading = TRUE;
		/* This program's own lines may stand between them. */
		for (i = 0; i < ai_transcript_get_n_blocks(transcript) && i - local < same; i++)
			local += ai_tui_block_get_local(ai_transcript_get_block(transcript, i)) ? 1 : 0;
		ai_transcript_truncate(transcript, i);
		for (i = same; i < n; i++)
		{
			g_autoptr(AiViewBlock) block = session_dup_block(thread, i);

			ai_transcript_append(transcript, block);
		}
		s->loading = FALSE;
	}
	g_set_object(&s->thread, thread);
	s->thread_blocks = ai_transcript_get_n_blocks(transcript);
}

static void
on_looked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	App *app = s->app;
	Sight *look = g_task_get_task_data(G_TASK(result));
	gboolean again = s->look_again;
	g_autoptr(GError) error = NULL;

	app->busy_work--;
	s->looking = s->look_again = FALSE;
	if (s->closing || !s->watching)
	{
		session_unref(s);
		return;
	}
	if (!g_task_propagate_boolean(G_TASK(result), &error))
		g_debug("looking at %s: %s", s->id, error->message);
	else
	{
		const gchar *question;

		watch_show(s, ai_thread_record_get_thread(look->record));
		g_free(s->holder);
		s->holder = g_steal_pointer(&look->holder);
		s->held = look->running;
		g_free(s->watch_status);
		s->watch_status = ai_thread_record_dup_status(look->record);
		/* On the loop: an interaction has signals, and belongs here. */
		look->asked = ai_thread_record_dup_interaction(look->record);
		question = look->asked != NULL ? ai_interaction_get_id(look->asked) : NULL;
		if (g_strcmp0(question, s->watch_question) != 0)
		{
			asks_drop_session(app, s);
			g_free(s->watch_question);
			s->watch_question = g_strdup(question);
			if (look->asked != NULL)
			{
				g_signal_connect(look->asked, "resolved", G_CALLBACK(on_watched_resolved), s);
				ask_add(app, s, ai_tui_ask_new(look->asked, NULL));
			}
		}
		app_list_changed(app);
	}
	if (again)
		watch_look(s);
	session_unref(s);
}

/* One look at a time; what changes during one is another. */
static void
watch_look(Session *s)
{
	g_autoptr(GTask) task = NULL;
	Sight *look;

	if (!s->watching || s->closing || !s->app->running)
		return;
	if (s->looking)
	{
		s->look_again = TRUE;
		return;
	}
	s->looking = TRUE;
	s->app->busy_work++;
	look = g_new0(Sight, 1);
	look->id = g_strdup(s->id);
	task = g_task_new(NULL, NULL, on_looked, session_ref(s));
	g_task_set_task_data(task, look, look_free);
	g_task_run_in_thread(task, look_thread);
}

/* A program that goes away writes nothing, so the watched are looked at now
 * and then as well as when the store says that something changed. */
static void
watch_tick(App *app)
{
	guint i;

	for (i = 0; i < app->sessions->len; i++)
		watch_look(g_ptr_array_index(app->sessions, i));
}

/* Who has it, for the status line. */
static gchar *
watch_dup_words(Session *s)
{
	if (s->taking)
		return g_strdup("Taking it over...");
	if (s->holder != NULL)
		return g_strdup_printf("read-only: open in %s", s->holder);
	if (s->held)
		return g_strdup_printf("read-only: running headless (%s)", s->watch_status != NULL ? s->watch_status : "working");
	return g_strdup_printf("read-only: %s", s->watch_status != NULL ? s->watch_status : "a headless thread");
}

/* ---- taking over ---- */

typedef struct
{
	gchar *id;
	gchar *line;
} Take;

static void
take_free(gpointer data)
{
	Take *take = data;

	g_free(take->id);
	g_free(take->line);
	g_free(take);
}

/* A background process is stopped; a window is not: somebody is there. */
static void
take_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Take *take = data;
	g_autofree gchar *holder = ai_thread_dup_holder(NULL, take->id);
	g_autoptr(AiThreadRecord) record = NULL;
	GError *error = NULL;
	gint fd;

	if (holder != NULL)
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_BUSY, "It is open in %s. Close it there first.", holder);
		return;
	}
	if (ai_thread_is_running(NULL, take->id) &&
	    !ai_thread_post(NULL, take->id, AI_THREAD_POST_STOP, NULL, g_get_real_time(), &error))
	{
		g_task_return_error(task, error);
		return;
	}
	fd = ai_thread_claim(NULL, take->id, TAKE_OVER_MS, &error);
	if (fd < 0)
	{
		g_clear_error(&error);
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_BUSY, "Its background process has not stopped. Try again in a moment.");
		return;
	}
	/* What it asked is no longer asked: nobody waits for the answer. */
	record = ai_thread_record_load(NULL, take->id, NULL);
	if (record != NULL && ai_thread_record_get_state(record) == AI_THREAD_STATE_WAITING)
	{
		ai_thread_record_set_state(record, AI_THREAD_STATE_STOPPED, "taken over in ai-tui", g_get_real_time());
		if (!ai_thread_record_save(record, NULL, &error))
		{
			close(fd);
			g_task_return_error(task, error);
			return;
		}
	}
	close(fd);
	g_task_return_boolean(task, TRUE);
}

static void
on_taken(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	Take *take = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;

	s->app->busy_work--;
	s->taking = FALSE;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		if (!s->closing)
		{
			app_message(s->app, "%s", error->message);
			if (take->line != NULL && ai_tui_composer_is_blank(&s->draft))
				ai_tui_composer_set(&s->draft, take->line);
			watch_look(s);
		}
	}
	else if (!s->closing)
		session_reopen(s, take->line);
	session_unref(s);
}

/* @line: (nullable): what to send once it is this program's. */
static void
session_take_over(Session *s, const gchar *line)
{
	g_autoptr(GTask) task = NULL;
	Take *take;

	if (!s->watching)
	{
		app_message(s->app, "This session is run from here already");
		return;
	}
	if (s->taking)
		return;
	s->taking = TRUE;
	take = g_new0(Take, 1);
	take->id = g_strdup(s->id);
	take->line = g_strdup(line);
	s->app->busy_work++;
	task = g_task_new(NULL, NULL, on_taken, session_ref(s));
	g_task_set_task_data(task, take, take_free);
	g_task_run_in_thread(task, take_thread);
	app_schedule_redraw(s->app);
}

/*
 * Enter in a session that is looked at: to the background process while
 * there is one; to nobody while a person has it open; and when nobody does,
 * it is this program's from now on.
 */
static void
watch_submit(Session *s, const gchar *line)
{
	if (s->taking)
		return;
	if (s->holder != NULL)
	{
		app_message(s->app, "Not sent: it is open in %s", s->holder);
		return;
	}
	if (s->attachments != NULL)
	{
		g_autofree gchar *take = how_to(s->app, "take-over-session");

		app_message(s->app, "Take it over to attach something: %s", take);
		return;
	}
	session_take_draft(s, line);
	if (s->held || s->watch_question != NULL)
		watch_post(s, NULL, line);
	else
		session_take_over(s, line);
}

/* Actions that change the conversation or the process that runs it. */
static gboolean
needs_claim(const gchar *action)
{
	static const gchar * const NEED[] = { "clear-session", "reset-session", "compact", "undo-compaction", "retry",
		"edit-from-here", "rewind-files", "switch-model", "switch-effort", "switch-provider", "change-directory",
		"permission-mode", "cycle-permission-mode", "plan-mode", "loop", "goal", "pop-stash", "stash",
		"edit-queue", "send-now", "interrupt-and-send", "side-question", NULL };

	return g_strv_contains(NEED, action);
}
