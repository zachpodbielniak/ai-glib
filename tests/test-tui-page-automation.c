/*
 * test-tui-page-automation.c - Schedules, threads, loops and goals
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * `ai`, which runs a thread, is a script that writes down how it was
 * called: nothing here ever runs a model.
 */

#include "tui-page-test.h"

static void
set_up_program(PageFixture *f)
{
	static gboolean once = FALSE;
	g_autofree gchar *bin = g_build_filename(f->vcs.root, "bin", NULL);

	vcs_write_script(bin, "ai", "#!/bin/sh\necho \"$@\" >> \"$HOME/ai.log\"\n");
	if (!once)
	{
		g_autofree gchar *path = g_strconcat(bin, ":", g_getenv("PATH"), NULL);

		g_setenv("PATH", path, TRUE);
		once = TRUE;
	}
}

static void
test_schedules(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiScheduler) scheduler = ai_scheduler_new(NULL);
	g_autoptr(AiSchedule) found = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *prompt = NULL;
	GList *list;

	(void)data;
	page_open(f, "schedules", NULL);
	page_wait(f, "Nothing is scheduled");
	page_press(f, "n");
	page_expect_prompt(f, "When");
	page_answer(f, "whenever");
	g_assert_nonnull(f->message);
	g_clear_pointer(&f->message, g_free);
	page_press(f, "n");
	page_answer(f, "daily 07:30");
	page_expect_prompt(f, "What to ask each time");
	page_answer(f, "look at the \x1b[31m news");
	page_expect_prompt(f, "What may it do");
	page_answer(f, "plan");
	page_expect_prompt(f, "Schedule this daily 07:30, plan?");
	page_answer(f, "Yes");
	page_wait(f, "daily 07:30");
	g_assert_true(page_has(f, "Nothing runs them now"));
	g_assert_true(page_has(f, "active"));

	page_press(f, "s");
	page_wait(f, "paused");
	page_press(f, "s");
	page_wait(f, "active");

	page_press(f, "e");
	page_answer(f, "the time or the span");
	page_expect_prompt(f, "New when");
	page_answer(f, "every 2h");
	page_wait(f, "every 2h");
	page_press(f, "e");
	page_answer(f, "a short label");
	page_answer(f, "digest");
	page_wait(f, "digest");
	list = ai_scheduler_list(scheduler, NULL);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	found = g_object_ref(list->data);
	g_list_free_full(list, g_object_unref);
	when = ai_schedule_dup_when(found);
	g_assert_cmpstr(when, ==, "every 2h");
	g_object_get(found, "prompt", &prompt, NULL);
	g_assert_nonnull(strstr(prompt, "look at the"));

	page_press(f, "RET");
	page_wait(f, "It has not run yet");
	page_press(f, "x");
	page_expect_prompt(f, "Run it once now?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "Nothing runs schedules"));
	page_answer(f, "Yes");
	page_until(f, f->message != NULL && strstr(f->message, "It runs as soon as") != NULL);
	page_press(f, "<");
	page_go(f, "digest");
	page_press(f, "D");
	page_confirm(f, "Remove this schedule");
	page_wait(f, "Nothing is scheduled");
}

/* A schedule another program changed meanwhile keeps both changes. */
static void
test_schedule_conflict(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiScheduler) scheduler = ai_scheduler_new(NULL);
	g_autoptr(AiSchedule) schedule = ai_schedule_new("original");
	g_autoptr(AiSchedule) other = NULL;
	g_autoptr(AiSchedule) after = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *prompt = NULL;

	(void)data;
	g_assert_true(ai_schedule_set_when(schedule, "every 3h", g_get_real_time(), &error));
	g_assert_true(ai_scheduler_save(scheduler, schedule, &error));
	page_open(f, "schedules", NULL);
	page_wait(f, "original");
	other = ai_scheduler_find(scheduler, ai_schedule_get_id(schedule), &error);
	g_object_set(other, "prompt", "by another program", NULL);
	g_assert_true(ai_scheduler_save(scheduler, other, &error));
	page_press(f, "e");
	page_answer(f, "a short label");
	page_answer(f, "mine");
	page_wait(f, "mine");
	after = ai_scheduler_find(scheduler, ai_schedule_get_id(schedule), &error);
	g_object_get(after, "prompt", &prompt, NULL);
	g_assert_cmpstr(prompt, ==, "by another program");
	page_press(f, "TAB");
	page_wait(f, "mine");
}

static void
test_threads(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) asks = ai_thread_record_new(f->directory, g_get_real_time());
	g_autoptr(GError) error = NULL;
	g_autofree gchar *log = NULL;
	GList *list;

	(void)data;
	set_up_program(f);
	page_open(f, "threads", NULL);
	page_wait(f, "No threads");
	ai_thread_record_add_message(asks, "user", "tidy the \xe2\x80\xaerepo", g_get_real_time());
	ai_thread_record_set_waiting(asks, "approval", "Use bash?", "bash", "{\"command\":\"rm -r build\"}", g_get_real_time());
	g_assert_true(ai_thread_record_save(asks, NULL, &error));
	page_press(f, "g");
	page_wait(f, "needs you");
	page_press(f, "TAB");
	page_wait(f, "rm -r build");

	/* RET leaves it open; only a choice answers */
	page_press(f, "a");
	page_expect_prompt(f, "Use bash?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "rm -r build"));
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	page_spin();
	g_assert_false(vcs_exists(f->vcs.root, "ai.log"));
	page_press(f, "a");
	page_answer(f, "Allow this once");
	page_until(f, vcs_exists(f->vcs.root, "ai.log"));
	page_until(f, g_strcmp0(f->message, "Answered") == 0);
	log = vcs_read(f->vcs.root, "ai.log");
	g_assert_nonnull(strstr(log, "thread run-detached"));
	g_assert_nonnull(strstr(log, ai_thread_record_get_id(asks)));

	page_press(f, "n");
	page_answer(f, "write a poem");
	page_answer(f, "plan");
	page_expect_prompt(f, "Start a thread, plan, in");
	page_answer(f, "in this directory");
	page_wait(f, "write a poem");
	list = ai_thread_record_list(NULL, NULL);
	g_assert_cmpuint(g_list_length(list), ==, 2);
	g_list_free_full(list, g_object_unref);

	page_go(f, "tidy the");
	page_press(f, "D");
	page_confirm(f, "Remove this thread and its messages for good?");
	page_until(f, !page_has(f, "tidy the"));
}

static void
test_loops(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiLoopRunner) runner = NULL;
	AiLoopSchedule *schedule;
	g_autoptr(GError) error = NULL;

	(void)data;
	page_open(f, "loops", NULL);
	page_wait(f, "Loops are off");
	page_press(f, "n");
	page_answer(f, "5m");
	page_answer(f, "x");
	g_assert_nonnull(strstr(f->message, "off in this session"));

	runner = ai_loop_runner_new();
	g_assert_true(ai_loop_runner_open(runner, NULL, "owner", g_get_real_time(), &error));
	g_assert_no_error(error);
	ai_tui_share(f->conversation, "loop-runner", runner, NULL);
	schedule = ai_loop_runner_get_schedule(runner);
	page_press(f, "g");
	page_wait(f, "Loops (0)");
	page_press(f, "n");
	page_answer(f, "5m");
	page_answer(f, "check the deploy");
	page_wait(f, "Loops (1)");
	g_assert_true(page_has(f, "check the deploy"));
	page_press(f, "N");
	page_answer(f, "the tests pass");
	page_answer(f, "7");
	page_wait(f, "Goals (1)");
	g_assert_cmpuint(ai_loop_schedule_get_n_tasks(schedule), ==, 2);

	page_go(f, "check the deploy");
	page_press(f, "s");
	page_wait(f, "paused");
	page_press(f, "e");
	page_answer(f, "How often");
	page_answer(f, "10m");
	page_press(f, "TAB");
	page_wait(f, "10m");
	page_go(f, "the tests pass");
	page_press(f, "e");
	page_answer(f, "how many turns");
	page_answer(f, "9");
	g_assert_cmpuint(ai_loop_schedule_get_max_turns(schedule, 1), ==, 9);
	page_press(f, "D");
	page_confirm(f, "Delete this goal?");
	page_wait(f, "Goals (0)");
	page_shut(f);
	ai_tui_share(f->conversation, "loop-runner", NULL, NULL);
	ai_loop_runner_close(runner);
}

int
main(int argc, char *argv[])
{
	page_test_init(&argc, &argv);
	PAGE_TEST("/tui-page/schedules/life", test_schedules);
	PAGE_TEST("/tui-page/schedules/conflict", test_schedule_conflict);
	PAGE_TEST("/tui-page/threads/life", test_threads);
	PAGE_TEST("/tui-page/loops/life", test_loops);
	return g_test_run();
}
