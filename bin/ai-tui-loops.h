/*
 * ai-tui-loops.h - /loop and /goal in a session
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The schedule and the scheduler live in the library (AiLoopRunner, shared
 * with ai-gui).  This file answers "is the session idle", sends what it is
 * handed, and reports how the turn ended.
 */

#pragma once

#include "ai-tui-app.h"

static gchar *
loop_resume_key(Session *s)
{
	g_autofree gchar *name = NULL;
	const gchar *provider;
	const gchar *cwd;

	name = ai_provider_factory_dup_name(ai_conversation_get_provider(s->conversation));
	provider = name;
	cwd = ai_conversation_get_working_directory(s->conversation);
	return g_strdup_printf("%s\n%s", provider != NULL ? provider : "unknown", cwd != NULL ? cwd : "");
}

static void
loop_save(Session *s)
{
	g_autoptr(GError) error = NULL;

	if (s->loops != NULL && !ai_loop_runner_save(s->loops, &error))
	{
		say(s, "Could not save loops and goals: %s", error->message);
	}
}

static gboolean
loop_should_restore(void)
{
	guint i;

	if (opt_continue || opt_workspace_session != NULL)
	{
		return TRUE;
	}

	for (i = 0; opt_set != NULL && opt_set[i] != NULL; i++)
	{
		if (g_strcmp0(opt_set[i], "continue-session") == 0)
		{
			return TRUE;
		}

		if (g_str_has_prefix(opt_set[i], "continue-session="))
		{
			const gchar *value = opt_set[i] + strlen("continue-session=");

			if (g_ascii_strcasecmp(value, "false") != 0 && g_strcmp0(value, "0") != 0)
			{
				return TRUE;
			}
		}

		if (g_str_has_prefix(opt_set[i], "session-id=") && opt_set[i][11] != '\0')
		{
			return TRUE;
		}
	}

	return FALSE;
}

/*
 * Which schedule this process runs. A fresh launch starts its own, keyed
 * by the new session's id. A resumed one takes over the schedule the
 * previous process ran: --workspace-session names it, and -c finds it
 * through the pointer the last run in this directory left. The file is
 * claimed with a lock, so a second window resuming the same session
 * starts without it rather than firing every prompt twice.
 */
static void
loop_open(Session *s)
{
	g_autofree gchar  *store = ai_loop_store_default_directory();
	g_autofree gchar  *key = loop_resume_key(s);
	g_autofree gchar  *owner = NULL;
	g_autofree gchar  *legacy = NULL;
	g_autoptr(GError)  error = NULL;
	const gchar       *work_id = ai_work_session_get_id(s->work);
	gint64             now = g_get_real_time();
	AiLoopSchedule    *schedule = ai_loop_runner_get_schedule(s->loops);
	guint              restored;

	/* A thread that is opened has its own id, and its schedule with it. */
	if (!s->stored && loop_should_restore())
	{
		if (opt_workspace_session != NULL)
		{
			const gchar *recorded = ai_work_session_get_field(s->work, "loop-owner");

			owner = g_strdup(recorded != NULL && recorded[0] != '\0' ? recorded : work_id);
		}
		else if ((owner = ai_loop_store_dup_resume(store, key)) == NULL)
		{
			/* Before the pointer, the resume file was a copy of the
			 * schedule itself. Adopt one of those into this session. */
			g_autofree gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);

			legacy = g_build_filename(store, "resume", sum, NULL);
		}
	}

	if (owner != NULL && !ai_loop_runner_open(s->loops, store, owner, now, &error))
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY))
			say(s, "That session's loops and goals are running in another window; this one starts without them.");
		else
			say(s, "Could not restore loops and goals: %s", error->message);

		g_clear_error(&error);
	}

	if (ai_loop_runner_get_path(s->loops) == NULL &&
		!ai_loop_runner_open(s->loops, store, work_id, now, &error))
	{
		say(s, "Loops and goals will not be saved: %s", error->message);
		return;
	}

	if (legacy != NULL && g_file_test(legacy, G_FILE_TEST_IS_REGULAR) &&
		ai_loop_schedule_get_n_tasks(schedule) == 0)
	{
		if (ai_loop_schedule_load(schedule, legacy, now, &error) < 0)
		{
			say(s, "Could not restore loops: %s", error->message);
			ai_loop_schedule_clear(schedule);
			g_clear_error(&error);
		}

		loop_save(s);
	}

	g_object_set(s->work, "loop-owner", ai_loop_runner_get_owner(s->loops), NULL);
	restored = ai_loop_schedule_count_live(schedule, AI_LOOP_KIND_LOOP) +
			   ai_loop_schedule_count_live(schedule, AI_LOOP_KIND_GOAL);

	if (restored > 0)
	{
		g_autofree gchar *summary = ai_loop_schedule_dup_summary(schedule, now);

		/* This session carries the schedule on; the next -c here finds it. */
		ai_loop_store_set_resume(store, key, ai_loop_runner_get_owner(s->loops), NULL);
		say(s, "Restored %s.", summary);
	}
}

/*
 * The runner asks before every fire. A one-shot --dump has nothing else
 * to wait for, so there only a turn in flight holds it back -- that is
 * what lets `ai-tui --dump "/goal ..."` run a goal to its end.
 */
static gboolean
loop_should_wait(AiLoopRunner *runner, gpointer user_data)
{
	Session *s = user_data;

	if (s->app->dump_loop != NULL)
	{
		return s->sending || ai_conversation_get_busy(s->conversation);
	}

	return !s->app->running || s->loading || app_is_busy(s) || ai_prompt_queue_get_length(s->queue) > 0 ||
		asks_count(s->app, s) > 0 || s->decision_pending || s->attaching || s->queue_edit >= 0 ||
		/* What is being looked at or answered is not to change under it. */
		(s == s->app->s && (s->app->dashboard ||
		 ai_minibuffer_get_state(s->app->minibuffer) == AI_MINIBUFFER_PROMPT)) ||
		s->app->launch_pending > 0;
}

/*
 * A scheduled /command the library judged safe goes through the input
 * pipeline, so a skill expands and a schedulable built-in such as /todos
 * runs. One that is not safe -- a file written before the rule existed,
 * scheduling /clear -- is sent to the model as text instead.
 */
static gboolean
loop_fire(AiLoopRunner *runner, const gchar *id, const gchar *text, gboolean expand, gpointer user_data)
{
	Session *s = user_data;

	s->follow = TRUE;
	ai_loop_runner_set_working_directory(runner, ai_conversation_get_working_directory(s->conversation));
	session_send_text(s, text, expand && !opt_no_expand);

	return app_is_busy(s);
}

static void
loop_notice(AiLoopRunner *runner, const gchar *text, gpointer user_data)
{
	say((Session *)user_data, "%s", text);
}

static void
loop_changed(AiLoopRunner *runner, gpointer user_data)
{
	Session *s = user_data;

	if (s->app->running)
	{
		app_schedule_redraw(s->app);
	}
}

static gchar *
loop_assistant_text(Session *s)
{
	GList *messages = ai_conversation_get_messages(s->conversation);
	GList *last = g_list_last(messages);

	if (last == NULL || !AI_IS_MESSAGE(last->data) ||
		ai_message_get_role(AI_MESSAGE(last->data)) != AI_ROLE_ASSISTANT)
	{
		return NULL;
	}

	return ai_message_get_text(AI_MESSAGE(last->data));
}

static void
loop_after_turn(Session *s, const GError *error)
{
	g_autofree gchar *text = NULL;

	if (s->loops == NULL || ai_loop_runner_get_active_id(s->loops) == NULL)
	{
		return;
	}

	if (send_error_is_cancelled(error))
	{
		ai_loop_runner_turn_cancelled(s->loops, g_get_real_time());
		return;
	}

	if (error == NULL)
	{
		text = loop_assistant_text(s);
	}

	ai_loop_runner_turn_finished(s->loops, text, error != NULL ? error->message : NULL,
								 g_get_real_time());
}

/* A one-shot run stays up while a goal it started still wants turns. */
static gboolean
loop_dump_continues(Session *s)
{
	return s->app->dump_loop != NULL && s->loops != NULL &&
		   ai_loop_runner_has_pending_goal(s->loops);
}

static void
loop_command(Session *s, const gchar *name, const gchar *arguments)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;

	ai_loop_runner_set_working_directory(s->loops,
		ai_conversation_get_working_directory(s->conversation));
	notice = ai_loop_runner_command(s->loops, name, arguments, g_get_real_time(), &error);

	if (notice == NULL)
	{
		say(s, "%s", error != NULL ? error->message : "Could not change the schedule.");
		return;
	}

	say(s, "%s", notice);

	/* Written only by a session that schedules something: the next -c in
	 * this directory resumes the schedule this one is using. */
	if (ai_loop_runner_get_owner(s->loops) != NULL && s->app->dump_loop == NULL)
	{
		g_autofree gchar *store = ai_loop_store_default_directory();
		g_autofree gchar *key = loop_resume_key(s);

		ai_loop_store_set_resume(store, key, ai_loop_runner_get_owner(s->loops), NULL);
	}
}
