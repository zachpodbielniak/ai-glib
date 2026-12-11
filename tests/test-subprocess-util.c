/*
 * test-subprocess-util.c - Unit tests for the bounded subprocess helper
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * ai_subprocess_communicate_utf8_bounded() exists so that no wedged
 * child (or fd-inheriting grandchild) can ever block a caller
 * forever — the regression these tests lock in is the libreclaw
 * incident where one hung tmux invocation froze a session for hours.
 * Each hang test asserts both the error code AND that the call
 * returned promptly.
 */

#include <glib.h>
#include <string.h>
#include <gio/gio.h>

#include "core/ai-subprocess-util.h"
#include "core/ai-error.h"

/*
 * Generous wall-clock ceiling for "returned promptly": far above the
 * deadlines used below (with their 2 s pipe-drain grace), far below
 * the sleeps the stuck children would take.
 */
#define PROMPT_RETURN_US (10 * G_USEC_PER_SEC)

static GSubprocess *
spawn_argv(const gchar * const *argv)
{
	g_autoptr(GError) error = NULL;
	GSubprocess *sub;

	sub = g_subprocess_newv(argv,
	                        G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                        G_SUBPROCESS_FLAGS_STDERR_PIPE,
	                        &error);
	g_assert_no_error(error);
	g_assert_nonnull(sub);
	return sub;
}

/*
 * Happy path: a fast command completes well inside the deadline and
 * its output comes through untouched.
 */
static void
test_bounded_fast_command(void)
{
	const gchar *argv[] = { "sh", "-c", "echo out; echo err >&2", NULL };
	g_autoptr(GSubprocess) sub = spawn_argv(argv);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	gboolean ok;

	ok = ai_subprocess_communicate_utf8_bounded(sub, NULL, 30000, NULL,
	                                            &out, &err, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_true(g_subprocess_get_successful(sub));
	g_assert_cmpstr(out, ==, "out\n");
	g_assert_cmpstr(err, ==, "err\n");
}

/*
 * stdin is piped through to the child.
 */
static void
test_bounded_stdin_roundtrip(void)
{
	const gchar *argv[] = { "cat", NULL };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	GSubprocess *sub;
	gboolean ok;

	sub = g_subprocess_newv(argv,
	                        G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                        G_SUBPROCESS_FLAGS_STDOUT_PIPE,
	                        &error);
	g_assert_no_error(error);

	ok = ai_subprocess_communicate_utf8_bounded(sub, "hello bound",
	                                            30000, NULL,
	                                            &out, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_cmpstr(out, ==, "hello bound");
	g_object_unref(sub);
}

/*
 * The deadline fires: the child is killed, AI_ERROR_TIMEOUT comes
 * back, and the call returns promptly instead of after the child's
 * 100 s sleep.
 */
static void
test_bounded_timeout_kills_child(void)
{
	const gchar *argv[] = { "sleep", "100", NULL };
	g_autoptr(GSubprocess) sub = spawn_argv(argv);
	g_autoptr(GError) error = NULL;
	gint64 start = g_get_monotonic_time();
	gboolean ok;

	ok = ai_subprocess_communicate_utf8_bounded(sub, NULL, 200, NULL,
	                                            NULL, NULL, &error);
	g_assert_false(ok);
	g_assert_error(error, AI_ERROR, AI_ERROR_TIMEOUT);
	g_assert_cmpint(g_get_monotonic_time() - start, <, PROMPT_RETURN_US);

	/* The child must actually be dead — killed, not exited. */
	g_assert_true(g_subprocess_get_if_signaled(sub));
}

/*
 * An already-cancelled cancellable aborts immediately with
 * AI_ERROR_CANCELLED.
 */
static void
test_bounded_precancelled(void)
{
	const gchar *argv[] = { "sleep", "100", NULL };
	g_autoptr(GSubprocess) sub = spawn_argv(argv);
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	gint64 start = g_get_monotonic_time();
	gboolean ok;

	g_cancellable_cancel(cancellable);

	ok = ai_subprocess_communicate_utf8_bounded(sub, NULL, 0,
	                                            cancellable,
	                                            NULL, NULL, &error);
	g_assert_false(ok);
	g_assert_error(error, AI_ERROR, AI_ERROR_CANCELLED);
	g_assert_cmpint(g_get_monotonic_time() - start, <, PROMPT_RETURN_US);
}

static gpointer
cancel_after_100ms(gpointer data)
{
	g_usleep(100 * 1000);
	g_cancellable_cancel(G_CANCELLABLE(data));
	return NULL;
}

/*
 * Cancellation from another thread mid-wait unblocks the call and
 * kills the child.  This is the !stop / watchdog path.
 */
static void
test_bounded_cancel_unblocks(void)
{
	const gchar *argv[] = { "sleep", "100", NULL };
	g_autoptr(GSubprocess) sub = spawn_argv(argv);
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	gint64 start = g_get_monotonic_time();
	GThread *thread;
	gboolean ok;

	thread = g_thread_new("canceller", cancel_after_100ms, cancellable);

	ok = ai_subprocess_communicate_utf8_bounded(sub, NULL, 0,
	                                            cancellable,
	                                            NULL, NULL, &error);
	g_thread_join(thread);

	g_assert_false(ok);
	g_assert_error(error, AI_ERROR, AI_ERROR_CANCELLED);
	g_assert_cmpint(g_get_monotonic_time() - start, <, PROMPT_RETURN_US);
	g_assert_true(g_subprocess_get_if_signaled(sub));
}

/*
 * The nasty case that plain kill-on-timeout does NOT cure: a
 * grandchild inherited the pipes and keeps them open after the
 * direct child dies, so EOF never arrives.  The grace escalation
 * must abandon the pipes and return anyway.
 */
static void
test_bounded_grandchild_holds_pipe(void)
{
	const gchar *argv[] = {
		"sh", "-c", "sleep 30 & exec sleep 30", NULL
	};
	g_autoptr(GSubprocess) sub = spawn_argv(argv);
	g_autoptr(GError) error = NULL;
	gint64 start = g_get_monotonic_time();
	gboolean ok;

	ok = ai_subprocess_communicate_utf8_bounded(sub, NULL, 200, NULL,
	                                            NULL, NULL, &error);
	g_assert_false(ok);
	g_assert_error(error, AI_ERROR, AI_ERROR_TIMEOUT);
	g_assert_cmpint(g_get_monotonic_time() - start, <, PROMPT_RETURN_US);
}

/*
 * A failing-but-fast command is NOT the helper's business: it
 * returns TRUE (communication completed) and the caller reads the
 * exit status, exactly like the GLib original.
 */
static void
test_bounded_nonzero_exit_is_not_an_error(void)
{
	const gchar *argv[] = { "sh", "-c", "exit 7", NULL };
	g_autoptr(GSubprocess) sub = spawn_argv(argv);
	g_autoptr(GError) error = NULL;
	gboolean ok;

	ok = ai_subprocess_communicate_utf8_bounded(sub, NULL, 30000, NULL,
	                                            NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_false(g_subprocess_get_successful(sub));
	g_assert_cmpint(g_subprocess_get_exit_status(sub), ==, 7);
}

/* ── The stderr tail (VENTURE #205) ─────────────────────────────── */

/* Short input comes back whole. */
static void
test_tail_short(void)
{
	g_autofree gchar *tail = ai_subprocess_utf8_tail("abc", -1, 10);

	g_assert_cmpstr(tail, ==, "abc");
	g_assert_null(ai_subprocess_utf8_tail(NULL, -1, 10));
}

/* A cut on the second byte of "é" steps past it. */
static void
test_tail_cut_in_two_byte(void)
{
	g_autofree gchar *tail = ai_subprocess_utf8_tail("a\xc3\xa9" "bc", -1, 3);

	g_assert_cmpstr(tail, ==, "bc");
}

/* Cuts on every continuation byte of a four-byte character. */
static void
test_tail_cut_in_four_byte(void)
{
	const gchar *text = "x\xf0\x9f\x98\x80yz";
	g_autofree gchar *t4 = ai_subprocess_utf8_tail(text, -1, 4);
	g_autofree gchar *t5 = ai_subprocess_utf8_tail(text, -1, 5);
	g_autofree gchar *t6 = ai_subprocess_utf8_tail(text, -1, 6);
	g_autofree gchar *t3 = ai_subprocess_utf8_tail(text, -1, 3);

	g_assert_cmpstr(t3, ==, "yz");
	g_assert_cmpstr(t4, ==, "yz");
	g_assert_cmpstr(t5, ==, "yz");
	g_assert_cmpstr(t6, ==, "\xf0\x9f\x98\x80yz");
}

/*
 * Bytes that are not UTF-8 become U+FFFD, three bytes for one; the
 * result is trimmed back under the bound a whole character at a time.
 */
static void
test_tail_invalid_bytes_stay_bounded(void)
{
	g_autofree gchar *tail = ai_subprocess_utf8_tail("\xff\xfe\xff\xfe", 4, 4);

	g_assert_true(g_utf8_validate(tail, -1, NULL));
	g_assert_cmpuint(strlen(tail), <=, 4);
	g_assert_cmpstr(tail, ==, "\xef\xbf\xbd");
}

/* The rolling buffer keeps exactly the last @max bytes, never more. */
static void
test_tail_append_rolls(void)
{
	g_autoptr(GString) tail = g_string_new(NULL);
	g_autoptr(GString) all = g_string_new(NULL);
	gchar chunk[100];
	guint i;

	for (i = 0; i < 100; i++)
	{
		memset(chunk, 'a' + (gchar)(i % 26), sizeof chunk);
		g_string_append_len(all, chunk, sizeof chunk);
		ai_subprocess_tail_append(tail, chunk, sizeof chunk, 4096);
		g_assert_cmpuint(tail->len, <=, 4096);
	}

	g_assert_cmpuint(tail->len, ==, 4096);
	g_assert_cmpmem(tail->str, tail->len,
	                all->str + all->len - 4096, 4096);
}

/*
 * The bounded communicate keeps only the tail of a large stderr, and
 * stdout whole.
 */
static void
test_bounded_stderr_is_a_tail(void)
{
	const gchar *argv[] = {
		"sh", "-c",
		"yes 0123456789 | head -c 100000 >&2; printf TAIL-END >&2; "
		"yes o | head -c 20000 | tr -d '\\n'; exit 3",
		NULL
	};
	g_autoptr(GSubprocess) sub = spawn_argv(argv);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;

	g_assert_true(ai_subprocess_communicate_utf8_bounded(sub, NULL, 30000,
	                                                     NULL, &out, &err,
	                                                     &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_subprocess_get_exit_status(sub), ==, 3);
	g_assert_cmpuint(strlen(out), ==, 10000);
	g_assert_cmpuint(strlen(err), ==, AI_SUBPROCESS_STDERR_TAIL_MAX);
	g_assert_true(g_str_has_suffix(err, "TAIL-END"));
}

typedef struct
{
	GMainLoop *loop;
	gboolean   ok;
	gchar     *out;
	gchar     *err;
	GError    *error;
} TailRun;

static void
on_tail_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	TailRun *run = user_data;

	run->ok = ai_subprocess_communicate_tail_finish(G_SUBPROCESS(source),
	                                                result, &run->out,
	                                                &run->err, &run->error);
	g_main_loop_quit(run->loop);
}

/*
 * The asynchronous form, on the caller's own loop: stdin reaches the
 * child, stdout comes back whole, stderr as its tail.
 */
static void
test_tail_async_roundtrip(void)
{
	const gchar *argv[] = {
		"sh", "-c",
		"cat; yes e | head -c 9000 >&2; printf LAST >&2; exit 2",
		NULL
	};
	g_autoptr(GSubprocess) sub = NULL;
	g_autoptr(GError) error = NULL;
	TailRun run = { NULL, };

	sub = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                        G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                        G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
	g_assert_no_error(error);

	run.loop = g_main_loop_new(NULL, FALSE);
	ai_subprocess_communicate_tail_async(sub, "prompt text", NULL,
	                                     on_tail_done, &run);
	g_main_loop_run(run.loop);

	g_assert_no_error(run.error);
	g_assert_true(run.ok);
	g_assert_cmpstr(run.out, ==, "prompt text");
	g_assert_cmpuint(strlen(run.err), ==, AI_SUBPROCESS_STDERR_TAIL_MAX);
	g_assert_true(g_str_has_suffix(run.err, "LAST"));
	g_assert_cmpint(g_subprocess_get_exit_status(sub), ==, 2);

	g_free(run.out);
	g_free(run.err);
	g_main_loop_unref(run.loop);
}

/* Invalid UTF-8 on stdout is refused, as the GLib original does. */
static void
test_tail_async_invalid_stdout(void)
{
	const gchar *argv[] = { "sh", "-c", "printf '\\377\\376'", NULL };
	g_autoptr(GSubprocess) sub = spawn_argv(argv);
	TailRun run = { NULL, };

	run.loop = g_main_loop_new(NULL, FALSE);
	ai_subprocess_communicate_tail_async(sub, NULL, NULL, on_tail_done, &run);
	g_main_loop_run(run.loop);

	g_assert_false(run.ok);
	g_assert_error(run.error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_assert_null(run.out);

	g_clear_error(&run.error);
	g_main_loop_unref(run.loop);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/bounded-communicate/fast-command",
	                test_bounded_fast_command);
	g_test_add_func("/ai-glib/bounded-communicate/stdin-roundtrip",
	                test_bounded_stdin_roundtrip);
	g_test_add_func("/ai-glib/bounded-communicate/timeout-kills-child",
	                test_bounded_timeout_kills_child);
	g_test_add_func("/ai-glib/bounded-communicate/precancelled",
	                test_bounded_precancelled);
	g_test_add_func("/ai-glib/bounded-communicate/cancel-unblocks",
	                test_bounded_cancel_unblocks);
	g_test_add_func("/ai-glib/bounded-communicate/grandchild-holds-pipe",
	                test_bounded_grandchild_holds_pipe);
	g_test_add_func("/ai-glib/bounded-communicate/nonzero-exit-not-error",
	                test_bounded_nonzero_exit_is_not_an_error);

	g_test_add_func("/ai-glib/stderr-tail/utf8-tail/short",
	                test_tail_short);
	g_test_add_func("/ai-glib/stderr-tail/utf8-tail/cut-in-two-byte",
	                test_tail_cut_in_two_byte);
	g_test_add_func("/ai-glib/stderr-tail/utf8-tail/cut-in-four-byte",
	                test_tail_cut_in_four_byte);
	g_test_add_func("/ai-glib/stderr-tail/utf8-tail/invalid-bytes-bounded",
	                test_tail_invalid_bytes_stay_bounded);
	g_test_add_func("/ai-glib/stderr-tail/utf8-tail/append-rolls",
	                test_tail_append_rolls);
	g_test_add_func("/ai-glib/stderr-tail/bounded/stderr-is-a-tail",
	                test_bounded_stderr_is_a_tail);
	g_test_add_func("/ai-glib/stderr-tail/tail-async/roundtrip",
	                test_tail_async_roundtrip);
	g_test_add_func("/ai-glib/stderr-tail/tail-async/invalid-stdout",
	                test_tail_async_invalid_stdout);

	return g_test_run();
}
