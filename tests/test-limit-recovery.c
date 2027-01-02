/*
 * test-limit-recovery.c - Going on when a usage limit is over
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every time is a fake clock; nothing waits for a real minute.
 */

#include <ai-glib.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#include <glib/gstdio.h>

#include "core/ai-session-limit.h"

#define SECOND ((gint64)G_USEC_PER_SEC)
#define MINUTE (60 * SECOND)
#define HOUR   (60 * MINUTE)
#define NOW    ((gint64)1800000000 * G_USEC_PER_SEC)

static gchar *sandbox = NULL;

typedef struct
{
	guint    resumed;
	guint    checked;
	gboolean busy;
	gboolean refuse;
	gboolean answers;	/* takes the check, and answers later */
	gchar   *prompt;
} Front;

static gboolean
on_wait(AiLimitRecovery *recovery, gpointer data)
{
	return ((Front *)data)->busy;
}

static gboolean
on_check(AiLimitRecovery *recovery, gpointer data)
{
	Front *front = data;

	front->checked++;
	return front->answers;
}

static gboolean
on_resume(AiLimitRecovery *recovery, const gchar *prompt, gpointer data)
{
	Front *front = data;

	if (front->refuse)
		return FALSE;
	front->resumed++;
	g_free(front->prompt);
	front->prompt = g_strdup(prompt);
	return TRUE;
}

static AiLimitRecovery *
open_recovery(const gchar *owner, Front *front)
{
	AiLimitRecovery *recovery = ai_limit_recovery_new(sandbox, owner);

	g_signal_connect(recovery, "should-wait", G_CALLBACK(on_wait), front);
	g_signal_connect(recovery, "check", G_CALLBACK(on_check), front);
	g_signal_connect(recovery, "resume", G_CALLBACK(on_resume), front);
	return recovery;
}

static void
on_result(GObject *source, GAsyncResult *result, gpointer data)
{
	*(GAsyncResult **)data = g_object_ref(result);
}

static void
flush(AiLimitRecovery *recovery)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	ai_limit_recovery_flush_async(recovery, NULL, on_result, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(ai_limit_recovery_flush_finish(recovery, result, &error));
	g_assert_no_error(error);
}

static void
load(AiLimitRecovery *recovery)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	ai_limit_recovery_load_async(recovery, NULL, on_result, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(ai_limit_recovery_load_finish(recovery, result, &error));
	g_assert_no_error(error);
}

static GError *
limit_error(gint64 reset_us)
{
	g_autofree gchar *sentence = ai_session_limit_format(reset_us / G_USEC_PER_SEC);
	g_autofree gchar *notice = ai_session_limit_notice_new(reset_us / G_USEC_PER_SEC);

	return g_error_new(AI_ERROR, AI_ERROR_SESSION_LIMIT, "%s %s", sentence, notice);
}

static void
test_read_error(void)
{
	g_autoptr(GError) limit = limit_error(NOW + 2 * HOUR);
	g_autoptr(GError) unknown = limit_error(0);
	g_autoptr(GError) words = g_error_new_literal(AI_ERROR, AI_ERROR_SESSION_LIMIT,
		"hit your usage limit. Try again in 3h 20m");
	g_autoptr(GError) rate = g_error_new_literal(AI_ERROR, AI_ERROR_RATE_LIMITED,
		"Rate limited (HTTP 429): try again in 20s");
	g_autoptr(GError) credit = g_error_new_literal(AI_ERROR, AI_ERROR_INSUFFICIENT_QUOTA, "no credit");
	g_autofree gchar *text = NULL;
	g_autofree gchar *none = NULL;
	gint64 reset = -1;

	g_assert_true(ai_limit_read_error(limit, NOW, &reset));
	g_assert_cmpint(reset, ==, NOW + 2 * HOUR);
	g_assert_true(ai_limit_read_error(unknown, NOW, &reset));
	g_assert_cmpint(reset, ==, 0);
	g_assert_true(ai_limit_read_error(words, NOW, &reset));
	g_assert_cmpint(reset, ==, NOW + 200 * MINUTE);
	g_assert_false(ai_limit_read_error(rate, NOW, &reset));
	g_assert_false(ai_limit_read_error(credit, NOW, &reset));
	g_assert_false(ai_limit_read_error(NULL, NOW, &reset));

	text = ai_limit_format(NOW + 2 * HOUR, NOW);
	g_assert_true(g_str_has_prefix(text, "Usage limit reached; it resets in 2h, at "));
	none = ai_limit_format(0, NOW);
	g_assert_cmpstr(none, ==, "Usage limit reached; the provider did not say when it resets.");
}

static void
settle(AiLimitRecovery *recovery)
{
	while (ai_limit_recovery_get_state(recovery) == AI_LIMIT_RECOVERY_CHECKING)
		g_main_context_iteration(NULL, TRUE);
}

static void
test_once(void)
{
	Front front = { 0 };
	g_autoptr(AiLimitRecovery) recovery = open_recovery("once", &front);
	g_autoptr(GError) limit = limit_error(NOW + HOUR);
	g_autoptr(GError) other = g_error_new_literal(AI_ERROR, AI_ERROR_RATE_LIMITED, "slow down");
	g_autoptr(GError) error = NULL;
	gint64 when;

	g_assert_false(ai_limit_recovery_note_error(recovery, other, "claude-code", NOW));
	g_assert_cmpint(ai_limit_recovery_get_state(recovery), ==, AI_LIMIT_RECOVERY_NONE);
	g_assert_false(ai_limit_recovery_accept(recovery, NOW, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	g_assert_true(ai_limit_recovery_note_error(recovery, limit, "claude-code", NOW));
	g_assert_true(ai_limit_recovery_can_accept(recovery));
	g_assert_cmpstr(ai_limit_recovery_get_provider(recovery), ==, "claude-code");

	/* Nothing happens that nobody asked for. */
	g_assert_false(ai_limit_recovery_tick(recovery, NOW + 5 * HOUR));
	g_assert_cmpint(ai_limit_recovery_get_state(recovery), ==, AI_LIMIT_RECOVERY_OFFERED);

	g_assert_true(ai_limit_recovery_accept(recovery, NOW, &error));
	flush(recovery);
	when = ai_limit_recovery_get_resume_us(recovery);
	g_assert_cmpint(when, >=, NOW + HOUR + MINUTE);
	g_assert_cmpint(when, <=, NOW + HOUR + 3 * MINUTE);
	{
		g_autofree gchar *text = ai_limit_recovery_dup_text(recovery, NOW);

		g_assert_nonnull(strstr(text, "Going on by itself in 1h"));
	}

	g_assert_false(ai_limit_recovery_tick(recovery, when - 1));
	front.busy = TRUE;
	g_assert_false(ai_limit_recovery_tick(recovery, when));
	front.busy = FALSE;
	g_assert_true(ai_limit_recovery_tick(recovery, when));
	settle(recovery);
	g_assert_cmpuint(front.resumed, ==, 1);
	g_assert_cmpuint(front.checked, ==, 1);
	g_assert_nonnull(strstr(front.prompt, "Continue where you left off"));
	g_assert_cmpint(ai_limit_recovery_get_state(recovery), ==, AI_LIMIT_RECOVERY_RESUMED);
	g_assert_false(ai_limit_recovery_tick(recovery, when + HOUR));
	g_assert_cmpuint(front.resumed, ==, 1);

	/* The limit again is an offer again, never another round by itself. */
	g_assert_true(ai_limit_recovery_note_error(recovery, limit, "claude-code", when));
	g_assert_false(ai_limit_recovery_tick(recovery, when + 9 * HOUR));
	g_assert_cmpuint(front.resumed, ==, 1);

	/* A turn that went well leaves nothing to recover. */
	ai_limit_recovery_note_error(recovery, NULL, NULL, when);
	g_assert_cmpint(ai_limit_recovery_get_state(recovery), ==, AI_LIMIT_RECOVERY_NONE);
	flush(recovery);
	g_free(front.prompt);
}

static void
test_restart(void)
{
	Front front = { 0 };
	Front second_front = { 0 };
	g_autoptr(GError) limit = limit_error(NOW + HOUR);
	g_autoptr(AiLimitRecovery) first = open_recovery("restart", &front);
	g_autoptr(AiLimitRecovery) second = NULL;
	g_autoptr(AiLimitRecovery) third = NULL;
	g_autoptr(AiLimitRecovery) late = NULL;
	gint64 when;

	g_assert_true(ai_limit_recovery_note_error(first, limit, "codex-cli", NOW));
	g_assert_true(ai_limit_recovery_accept(first, NOW, NULL));
	flush(first);
	when = ai_limit_recovery_get_resume_us(first);

	/* Two programs have the conversation open. One of them goes on. */
	second = open_recovery("restart", &second_front);
	load(second);
	g_assert_cmpint(ai_limit_recovery_get_state(second), ==, AI_LIMIT_RECOVERY_WAITING);
	g_assert_cmpint(ai_limit_recovery_get_resume_us(second), ==, when);
	g_assert_cmpstr(ai_limit_recovery_get_provider(second), ==, "codex-cli");
	g_assert_true(ai_limit_recovery_tick(first, when));
	g_assert_true(ai_limit_recovery_tick(second, when));
	settle(first);
	settle(second);
	g_assert_cmpuint(front.resumed + second_front.resumed, ==, 1);

	/* And not again after another start. */
	third = open_recovery("restart", &second_front);
	load(third);
	g_assert_cmpint(ai_limit_recovery_get_state(third), ==, AI_LIMIT_RECOVERY_RESUMED);
	g_assert_false(ai_limit_recovery_tick(third, when + HOUR));

	/* Long after, it is a question and not an action. */
	late = open_recovery("late", &front);
	g_assert_true(ai_limit_recovery_note_error(late, limit, "codex-cli", NOW));
	g_assert_true(ai_limit_recovery_accept(late, NOW, NULL));
	flush(late);
	g_assert_false(ai_limit_recovery_tick(late, when + 13 * HOUR));
	g_assert_cmpint(ai_limit_recovery_get_state(late), ==, AI_LIMIT_RECOVERY_OFFERED);
	flush(late);
	g_free(front.prompt);
	g_free(second_front.prompt);
}

static void
test_check(void)
{
	Front front = { 0 };
	g_autoptr(GError) limit = limit_error(NOW + HOUR);
	g_autoptr(AiLimitRecovery) recovery = open_recovery("check", &front);
	gint64 when;

	front.answers = TRUE;
	g_assert_true(ai_limit_recovery_note_error(recovery, limit, "claude-code", NOW));
	g_assert_true(ai_limit_recovery_accept(recovery, NOW, NULL));
	flush(recovery);
	when = ai_limit_recovery_get_resume_us(recovery);
	g_assert_true(ai_limit_recovery_tick(recovery, when));
	g_assert_cmpint(ai_limit_recovery_get_state(recovery), ==, AI_LIMIT_RECOVERY_CHECKING);
	g_assert_cmpuint(front.resumed, ==, 0);

	/* Still at it: wait for the time it gives now. */
	ai_limit_recovery_checked(recovery, TRUE, when + 2 * HOUR, when);
	g_assert_cmpint(ai_limit_recovery_get_resume_us(recovery), ==, when + 2 * HOUR + MINUTE);
	flush(recovery);
	when = ai_limit_recovery_get_resume_us(recovery);
	g_assert_true(ai_limit_recovery_tick(recovery, when));
	ai_limit_recovery_checked(recovery, TRUE, 0, when);
	g_assert_cmpint(ai_limit_recovery_get_resume_us(recovery), ==, when + 10 * MINUTE);
	flush(recovery);

	/* No answer is not waited for for ever. */
	when = ai_limit_recovery_get_resume_us(recovery);
	g_assert_true(ai_limit_recovery_tick(recovery, when));
	g_assert_false(ai_limit_recovery_tick(recovery, when + MINUTE));
	g_assert_true(ai_limit_recovery_tick(recovery, when + 3 * MINUTE));
	settle(recovery);
	g_assert_cmpuint(front.resumed, ==, 1);
	g_free(front.prompt);
}

static void
test_cancel(void)
{
	Front front = { 0 };
	g_autoptr(GError) limit = limit_error(NOW + HOUR);
	g_autoptr(GError) unknown = limit_error(0);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiLimitRecovery) recovery = open_recovery("cancel", &front);
	g_autoptr(AiLimitRecovery) again = NULL;
	gint64 when;

	g_assert_true(ai_limit_recovery_note_error(recovery, limit, "claude-code", NOW));
	g_assert_true(ai_limit_recovery_accept(recovery, NOW, NULL));
	flush(recovery);
	when = ai_limit_recovery_get_resume_us(recovery);
	ai_limit_recovery_cancel(recovery);
	flush(recovery);
	g_assert_false(ai_limit_recovery_tick(recovery, when + HOUR));
	again = open_recovery("cancel", &front);
	load(again);
	g_assert_cmpint(ai_limit_recovery_get_state(again), ==, AI_LIMIT_RECOVERY_CANCELLED);

	/* Cancelled while the file is being claimed: it is not sent. */
	g_assert_true(ai_limit_recovery_accept(recovery, NOW, NULL));
	flush(recovery);
	when = ai_limit_recovery_get_resume_us(recovery);
	g_assert_true(ai_limit_recovery_tick(recovery, when));
	ai_limit_recovery_cancel(recovery);
	flush(recovery);
	g_assert_cmpuint(front.resumed, ==, 0);
	g_assert_cmpint(ai_limit_recovery_get_state(recovery), ==, AI_LIMIT_RECOVERY_CANCELLED);

	/* One that could not start is tried again, and is not lost. */
	front.refuse = TRUE;
	g_assert_true(ai_limit_recovery_accept(recovery, NOW, NULL));
	flush(recovery);
	g_assert_true(ai_limit_recovery_tick(recovery, ai_limit_recovery_get_resume_us(recovery)));
	settle(recovery);
	g_assert_cmpint(ai_limit_recovery_get_state(recovery), ==, AI_LIMIT_RECOVERY_WAITING);
	flush(recovery);

	/* Without a time there is nothing to accept. */
	g_assert_true(ai_limit_recovery_note_error(recovery, unknown, "claude-code", NOW));
	g_assert_false(ai_limit_recovery_can_accept(recovery));
	g_assert_false(ai_limit_recovery_accept(recovery, NOW, &error));
	g_assert_nonnull(strstr(error->message, "did not say when"));
	flush(recovery);
}

static gboolean
beat(gpointer data)
{
	(*(guint *)data)++;
	return G_SOURCE_CONTINUE;
}

/* The file's lock is held by somebody: the loop is not. */
static void
test_heartbeat(void)
{
	Front front = { 0 };
	g_autoptr(GError) limit = limit_error(NOW + HOUR);
	g_autoptr(AiLimitRecovery) recovery = open_recovery("stall", &front);
	g_autoptr(GAsyncResult) result = NULL;
	g_autofree gchar *lock = g_build_filename(sandbox, "stall.json.lock", NULL);
	guint beats = 0;
	guint source;
	gint fd;

	fd = g_open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(flock(fd, LOCK_EX), ==, 0);
	source = g_timeout_add(2, beat, &beats);
	g_assert_true(ai_limit_recovery_note_error(recovery, limit, "claude-code", NOW));
	g_assert_true(ai_limit_recovery_accept(recovery, NOW, NULL));
	ai_limit_recovery_flush_async(recovery, NULL, on_result, &result);
	while (beats < 20)
		g_main_context_iteration(NULL, TRUE);
	g_assert_null(result);
	/* Nor does it act on what is not written yet. */
	g_assert_false(ai_limit_recovery_tick(recovery, NOW + 2 * HOUR));
	close(fd);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(ai_limit_recovery_flush_finish(recovery, result, NULL));
	g_source_remove(source);
}

static void
test_damaged(void)
{
	static const gchar * const texts[] = {
		"", "null", "[]", "{\"state\":7}", "{\"version\":1,\"state\":\"waiting\",\"token\":{}}",
		"{\"version\":1,\"state\":\"waiting\",\"token\":\"t\",\"resume_us\":\"soon\"}", "{\"version\":99,\"state\":\"waiting\",\"token\":\"t\"}"
	};
	Front front = { 0 };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(texts); i++)
	{
		g_autofree gchar *path = g_build_filename(sandbox, "damaged.json", NULL);
		g_autoptr(AiLimitRecovery) recovery = open_recovery("damaged", &front);
		g_autoptr(GAsyncResult) result = NULL;

		g_assert_true(g_file_set_contents(path, texts[i], -1, NULL));
		ai_limit_recovery_load_async(recovery, NULL, on_result, &result);
		while (result == NULL)
			g_main_context_iteration(NULL, TRUE);
		ai_limit_recovery_load_finish(recovery, result, NULL);
		g_assert_false(ai_limit_recovery_tick(recovery, NOW));
		g_assert_cmpuint(front.resumed, ==, 0);
	}
	{
		/* A name that is no file name keeps nothing, and works. */
		g_autoptr(AiLimitRecovery) recovery = open_recovery("../escape", &front);
		g_autoptr(GError) limit = limit_error(NOW + HOUR);

		g_assert_true(ai_limit_recovery_note_error(recovery, limit, NULL, NOW));
		g_assert_true(ai_limit_recovery_accept(recovery, NOW, NULL));
		g_assert_true(ai_limit_recovery_tick(recovery, ai_limit_recovery_get_resume_us(recovery)));
		g_assert_cmpuint(front.resumed, ==, 1);
	}
	g_free(front.prompt);
}

int
main(int argc, char *argv[])
{
	gint result;

	sandbox = g_dir_make_tmp("ai-glib-limit-XXXXXX", NULL);
	g_assert_nonnull(sandbox);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_STATE_HOME", sandbox, TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/limit-recovery/read-error", test_read_error);
	g_test_add_func("/limit-recovery/once", test_once);
	g_test_add_func("/limit-recovery/restart", test_restart);
	g_test_add_func("/limit-recovery/check", test_check);
	g_test_add_func("/limit-recovery/cancel", test_cancel);
	g_test_add_func("/limit-recovery/heartbeat", test_heartbeat);
	g_test_add_func("/limit-recovery/damaged", test_damaged);
	result = g_test_run();
	{
		const gchar *rm[] = { "rm", "-rf", "--", sandbox, NULL };

		g_spawn_sync(NULL, (gchar **)rm, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
	}
	g_free(sandbox);
	return result;
}
