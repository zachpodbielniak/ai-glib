/*
 * test-cli-spill.c - files a CLI launch writes stay off the caller's thread
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #291.  Claude Code takes its system prompt as a file
 * (--system-prompt-file), and Codex takes images only by path.  On the
 * asynchronous entry points those files used to be written by
 * build_argv on the thread that started the turn -- a daemon's main
 * loop -- so a large prompt or a slow disk stalled it.  These tests
 * hold the write inside a seam (ai_cli_client_set_spill_hook()) and
 * check that the caller's context keeps running meanwhile, that the
 * write is not on the thread that owns that context, that the CLI then
 * sees the file under the path argv names, and that cancelling during
 * the write leaves no file behind.
 *
 * No real CLI: each test runs a shell script that records its argv and
 * what the named files held, and prints one result line.
 */

#include <glib.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <locale.h>
#include <string.h>

#include "providers/ai-claude-code-client.h"
#include "providers/ai-codex-cli-client.h"
#include "core/ai-cli-client.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-provider.h"
#include "core/ai-streamable.h"
#include "core/ai-error.h"
#include "model/ai-message.h"
#include "model/ai-response.h"
#include "model/ai-image-content.h"

/* How long the seam holds a write before giving up waiting for ticks. */
#define SPILL_HOLD_LIMIT_US (3 * G_USEC_PER_SEC)

/* Ticks of the caller's timeout the held write waits to see. */
#define SPILL_TICKS_WANTED (3)

/* The private TMPDIR every spilled file lands in. */
static gchar *spill_tmpdir;

/*
 * A fake claude: records argv one word per line, copies the file named
 * by --system-prompt-file, then answers with one stream-json result.
 */
#define FAKE_CLAUDE                                                     \
	"#!/bin/bash\n"                                                     \
	"dir=%s\n"                                                          \
	"printf '%%s\\n' \"$@\" > \"$dir/argv\"\n"                          \
	"prev=\n"                                                           \
	"for a in \"$@\"; do\n"                                             \
	"    if [[ \"$prev\" == --system-prompt-file ]]; then\n"            \
	"        cat \"$a\" > \"$dir/prompt-seen\"\n"                       \
	"    fi\n"                                                          \
	"    prev=\"$a\"\n"                                                 \
	"done\n"                                                            \
	"cat > /dev/null\n"                                                 \
	"printf '%%s\\n' "                                                  \
	    "'{\"type\":\"result\",\"subtype\":\"success\","                \
	    "\"is_error\":false,\"result\":\"spilled\","                    \
	    "\"session_id\":\"sess-spill\"}'\n"

/*
 * A fake codex: copies each file named by --image and prints nothing
 * useful; the tests read what it saw, not what it answered.
 */
#define FAKE_CODEX                                                      \
	"#!/bin/bash\n"                                                     \
	"dir=%s\n"                                                          \
	"printf '%%s\\n' \"$@\" > \"$dir/argv\"\n"                          \
	"prev=\n"                                                           \
	"n=0\n"                                                             \
	"for a in \"$@\"; do\n"                                             \
	"    if [[ \"$prev\" == --image ]]; then\n"                         \
	"        n=$((n + 1))\n"                                            \
	"        cat \"$a\" > \"$dir/image-seen-$n\"\n"                     \
	"    fi\n"                                                          \
	"    prev=\"$a\"\n"                                                 \
	"done\n"                                                            \
	"cat > /dev/null\n"

/*
 * What the seam saw, shared between the thread writing the file and the
 * test's main loop.  Everything is under @lock.
 */
typedef struct
{
	GMutex        lock;
	GCond         cond;
	GMainContext *caller;          /* the context the turn started on */
	guint         spills;          /* files written */
	gboolean      on_caller;       /* a spill ran on @caller's owner */
	guint         ticks;           /* the caller's timeout, so far */
	guint         ticks_at_start;  /* ...when the held write began */
	guint         ticks_at_end;    /* ...when it was let go */
	gboolean      hold;            /* hold each write until released */
	gboolean      released;        /* the main loop let the write go */
	gboolean      in_spill;        /* a write is being held now */
	gboolean      cancel_in_spill; /* cancel the launch while held */
	gchar        *path;            /* the last file written */
} SpillProbe;

static SpillProbe probe;

static void
probe_reset(gboolean hold)
{
	g_mutex_lock(&probe.lock);
	probe.caller = g_main_context_default();
	probe.spills = 0;
	probe.on_caller = FALSE;
	probe.ticks = 0;
	probe.ticks_at_start = 0;
	probe.ticks_at_end = 0;
	probe.hold = hold;
	probe.released = FALSE;
	probe.in_spill = FALSE;
	probe.cancel_in_spill = FALSE;
	g_clear_pointer(&probe.path, g_free);
	g_mutex_unlock(&probe.lock);
}

/*
 * The seam: runs right after a spilled file is written, on the thread
 * that wrote it.  Notes where that was, then -- when holding -- waits
 * until the main loop has seen SPILL_TICKS_WANTED more ticks and lets it
 * go, or SPILL_HOLD_LIMIT_US passes.  A write on the caller's own thread
 * never sees a tick: its loop is not running while it waits.
 */
static void
spill_hook(const gchar *path, GCancellable *cancellable, gpointer user_data)
{
	gint64 deadline;

	(void)user_data;

	g_mutex_lock(&probe.lock);
	probe.spills++;
	if (g_main_context_is_owner(probe.caller))
		probe.on_caller = TRUE;
	g_free(probe.path);
	probe.path = g_strdup(path);

	if (probe.hold)
	{
		probe.in_spill = TRUE;
		probe.ticks_at_start = probe.ticks;
		deadline = g_get_monotonic_time() + SPILL_HOLD_LIMIT_US;
		while (!probe.released)
		{
			if (!g_cond_wait_until(&probe.cond, &probe.lock, deadline))
				break;
		}
		probe.ticks_at_end = probe.ticks;
		probe.in_spill = FALSE;
	}
	g_mutex_unlock(&probe.lock);

	(void)cancellable;
}

/*
 * The caller's timeout: counts ticks, and lets a held write go once it
 * has seen enough of them -- cancelling the launch first when the test
 * asks for that, so the write ends with the cancel already made.
 */
typedef struct
{
	GCancellable *cancellable;
} TickData;

static gboolean
on_tick(gpointer user_data)
{
	TickData *tick = user_data;
	gboolean release = FALSE;
	gboolean cancel = FALSE;

	g_mutex_lock(&probe.lock);
	probe.ticks++;
	if (probe.in_spill &&
	    probe.ticks - probe.ticks_at_start >= SPILL_TICKS_WANTED)
	{
		release = TRUE;
		cancel = probe.cancel_in_spill;
	}
	g_mutex_unlock(&probe.lock);

	if (cancel && tick->cancellable != NULL)
		g_cancellable_cancel(tick->cancellable);

	if (release)
	{
		g_mutex_lock(&probe.lock);
		probe.released = TRUE;
		g_cond_broadcast(&probe.cond);
		g_mutex_unlock(&probe.lock);
	}

	return G_SOURCE_CONTINUE;
}

/* A turn's outcome, filled by the completion callbacks. */
typedef struct
{
	gboolean    done;
	AiResponse *response;
	GError     *error;
} TurnOutcome;

static void
on_stream_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	TurnOutcome *outcome = user_data;

	outcome->response = ai_cli_client_stream_run_finish(AI_CLI_CLIENT(source),
	                                                    result,
	                                                    &outcome->error);
	outcome->done = TRUE;
}

static void
on_chat_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	TurnOutcome *outcome = user_data;

	outcome->response = ai_provider_chat_finish(AI_PROVIDER(source), result,
	                                            &outcome->error);
	outcome->done = TRUE;
}

/* Finalize's unlink is a worker.  The file is gone once that worker runs. */
static void
wait_until_gone(const gchar *path)
{
	gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

	while (g_file_test(path, G_FILE_TEST_EXISTS) &&
	       g_get_monotonic_time() < deadline)
		g_usleep(1000);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
}

/* Iterate the default context until @outcome is in, with a bound. */
static void
wait_for(TurnOutcome *outcome)
{
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	while (!outcome->done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(outcome->done);
}

/* Write @script as the executable @name in @dir and return its path. */
static gchar *
write_fake_cli(const gchar *dir, const gchar *name, const gchar *script)
{
	g_autoptr(GError) error = NULL;
	gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, script, -1, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	return path;
}

/* Files in the private TMPDIR whose names start with @prefix. */
static guint
count_spills(const gchar *prefix)
{
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	guint n = 0;

	dir = g_dir_open(spill_tmpdir, 0, NULL);
	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL)
		if (g_str_has_prefix(name, prefix))
			n++;
	return n;
}

/* A claude client wired to the fake CLI in a fresh directory. */
static AiClaudeCodeClient *
fake_claude_client(gchar **out_dir, const gchar *prompt)
{
	g_autofree gchar *script = NULL;
	g_autofree gchar *cli = NULL;
	AiClaudeCodeClient *client;
	gchar *dir;

	dir = g_dir_make_tmp("ai-spill-test-XXXXXX", NULL);
	g_assert_nonnull(dir);
	script = g_strdup_printf(FAKE_CLAUDE, dir);
	cli = write_fake_cli(dir, "claude", script);

	client = ai_claude_code_client_new();
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 20000);
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), TRUE);
	ai_cli_client_set_system_prompt(AI_CLI_CLIENT(client), prompt);

	*out_dir = dir;
	return client;
}

/* A system prompt big enough to be worth spilling: ~256 KiB. */
static gchar *
big_prompt(void)
{
	GString *text = g_string_new("You are the spill test. ");

	while (text->len < 256 * 1024)
		g_string_append(text, "Every word of this goes in a file. ");
	return g_string_free(text, FALSE);
}

/* The file the fake CLI was handed held exactly @expected. */
static void
assert_prompt_seen(const gchar *dir, const gchar *expected)
{
	g_autofree gchar *seen_path = g_build_filename(dir, "prompt-seen", NULL);
	g_autofree gchar *seen = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_get_contents(seen_path, &seen, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(seen, ==, expected);
}

/*
 * Starts a turn the way a daemon does -- streamed or as a provider chat
 * -- with the seam holding the prompt file's write, and checks that the
 * caller's context kept ticking through it and that the write was on
 * another thread.  Then the turn completes normally, and the CLI read
 * the prompt from the path in its argv.
 */
static void
run_held_turn(gboolean streamed)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *prompt = big_prompt();
	g_autoptr(AiClaudeCodeClient) client = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("spill");
	g_autofree gchar *text = NULL;
	TurnOutcome outcome = { FALSE, NULL, NULL };
	TickData tick = { NULL };
	GList messages = { NULL, NULL, NULL };
	GSource *timer;

	messages.data = message;
	client = fake_claude_client(&dir, prompt);
	probe_reset(TRUE);
	ai_cli_client_set_spill_hook(spill_hook, NULL);

	timer = g_timeout_source_new(10);
	g_source_set_callback(timer, on_tick, &tick, NULL);
	g_source_attach(timer, g_main_context_default());

	if (streamed)
		ai_cli_client_stream_run_async(AI_CLI_CLIENT(client), &messages,
		                               prompt, 0, NULL, on_stream_done,
		                               &outcome);
	else
		ai_provider_chat_async(AI_PROVIDER(client), &messages, prompt, 0,
		                       NULL, NULL, on_chat_done, &outcome);
	wait_for(&outcome);

	g_source_destroy(timer);
	g_source_unref(timer);
	ai_cli_client_set_spill_hook(NULL, NULL);

	g_test_message("spills %u, on caller %d, ticks while held %u",
	               probe.spills, probe.on_caller,
	               probe.ticks_at_end - probe.ticks_at_start);

	/* The prompt was spilled once, off the caller's thread... */
	g_assert_cmpuint(probe.spills, ==, 1);
	g_assert_false(probe.on_caller);
	/* ...and the caller's context kept running while it was written. */
	g_assert_cmpuint(probe.ticks_at_end - probe.ticks_at_start, >=,
	                 SPILL_TICKS_WANTED);

	g_assert_no_error(outcome.error);
	g_assert_nonnull(outcome.response);
	text = ai_response_get_text(outcome.response);
	g_assert_cmpstr(text, ==, "spilled");
	assert_prompt_seen(dir, prompt);
	g_clear_object(&outcome.response);

	/* The file is the client's until the next turn or finalize. */
	g_assert_true(g_file_test(probe.path, G_FILE_TEST_EXISTS));
	g_clear_object(&client);
	/* Finalize unlinks on a worker and does not wait (VENTURE #322). */
	wait_until_gone(probe.path);
}

static void
test_stream_spill_leaves_loop_running(void)
{
	run_held_turn(TRUE);
}

static void
test_chat_spill_leaves_loop_running(void)
{
	run_held_turn(FALSE);
}

/*
 * Cancelled while the prompt file is being written: the turn answers
 * G_IO_ERROR_CANCELLED, the CLI never starts, and the file is gone by the
 * time the callback runs -- none is left in TMPDIR at all.
 */
static void
run_cancelled_turn(gboolean streamed)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *argv_path = NULL;
	g_autoptr(AiClaudeCodeClient) client = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("spill");
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	TurnOutcome outcome = { FALSE, NULL, NULL };
	TickData tick = { NULL };
	GList messages = { NULL, NULL, NULL };
	GSource *timer;

	messages.data = message;
	client = fake_claude_client(&dir, "a prompt that is cancelled");
	probe_reset(TRUE);
	probe.cancel_in_spill = TRUE;
	tick.cancellable = cancellable;
	ai_cli_client_set_spill_hook(spill_hook, NULL);

	timer = g_timeout_source_new(10);
	g_source_set_callback(timer, on_tick, &tick, NULL);
	g_source_attach(timer, g_main_context_default());

	if (streamed)
		ai_cli_client_stream_run_async(AI_CLI_CLIENT(client), &messages,
		                               "a prompt that is cancelled", 0,
		                               cancellable, on_stream_done,
		                               &outcome);
	else
		ai_provider_chat_async(AI_PROVIDER(client), &messages,
		                       "a prompt that is cancelled", 0, NULL,
		                       cancellable, on_chat_done, &outcome);
	wait_for(&outcome);

	g_source_destroy(timer);
	g_source_unref(timer);
	ai_cli_client_set_spill_hook(NULL, NULL);

	g_assert_cmpuint(probe.spills, ==, 1);
	g_assert_error(outcome.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_null(outcome.response);
	g_clear_error(&outcome.error);

	/* The file written before the cancel was seen is already removed. */
	g_assert_nonnull(probe.path);
	g_assert_false(g_file_test(probe.path, G_FILE_TEST_EXISTS));
	g_assert_cmpuint(count_spills("ai-glib-system-prompt-"), ==, 0);

	/* And the CLI was never started. */
	argv_path = g_build_filename(dir, "argv", NULL);
	g_assert_false(g_file_test(argv_path, G_FILE_TEST_EXISTS));

	/* Nothing for finalize to find either. */
	g_clear_object(&client);
	g_assert_cmpuint(count_spills("ai-glib-system-prompt-"), ==, 0);
}

static void
test_stream_cancel_during_spill(void)
{
	run_cancelled_turn(TRUE);
}

static void
test_chat_cancel_during_spill(void)
{
	run_cancelled_turn(FALSE);
}

/*
 * The synchronous API is blocking by contract and keeps writing the file
 * inline, on the calling thread, before the CLI starts.
 */
static void
test_sync_spills_inline(void)
{
	g_autofree gchar *dir = NULL;
	g_autoptr(AiClaudeCodeClient) client = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("spill");
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	GList messages = { NULL, NULL, NULL };

	messages.data = message;
	client = fake_claude_client(&dir, "a synchronous prompt");
	probe_reset(FALSE);
	probe.caller = g_main_context_new();
	g_main_context_push_thread_default(probe.caller);
	g_assert_true(g_main_context_acquire(probe.caller));
	ai_cli_client_set_spill_hook(spill_hook, NULL);

	response = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), &messages,
	                                   NULL, &error);

	ai_cli_client_set_spill_hook(NULL, NULL);
	g_main_context_release(probe.caller);
	g_main_context_pop_thread_default(probe.caller);
	g_main_context_unref(probe.caller);
	probe.caller = NULL;

	g_assert_no_error(error);
	g_assert_nonnull(response);
	g_assert_cmpuint(probe.spills, ==, 1);
	/* Written while this thread held its own context: inline. */
	g_assert_true(probe.on_caller);
	assert_prompt_seen(dir, "a synchronous prompt");
}

/*
 * Codex takes images by path.  On an asynchronous launch they are
 * written off the caller's thread too, and the CLI finds each one, with
 * its bytes, under the path that replaced the placeholder in argv.
 */
static void
test_codex_images_spill_off_thread(void)
{
	static const guint8 png[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n',
	                              'p', 'i', 'x', 'e', 'l', 's' };
	g_autofree gchar *dir = g_dir_make_tmp("ai-spill-codex-XXXXXX", NULL);
	g_autofree gchar *script = NULL;
	g_autofree gchar *cli = NULL;
	g_autofree gchar *seen_path = NULL;
	g_autofree gchar *argv_path = NULL;
	g_autofree gchar *seen = NULL;
	g_autofree gchar *argv_text = NULL;
	gsize seen_len = 0;
	g_autoptr(AiCodexCliClient) client = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("look");
	g_autoptr(GBytes) bytes = g_bytes_new_static(png, sizeof png);
	g_autoptr(GError) error = NULL;
	TurnOutcome outcome = { FALSE, NULL, NULL };
	TickData tick = { NULL };
	GList messages = { NULL, NULL, NULL };
	GSource *timer;

	g_assert_nonnull(dir);
	script = g_strdup_printf(FAKE_CODEX, dir);
	cli = write_fake_cli(dir, "codex", script);
	ai_message_add_content_block(message,
		AI_CONTENT_BLOCK(ai_image_content_new_from_bytes(bytes, "image/png")));
	messages.data = message;

	client = ai_codex_cli_client_new();
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 20000);

	probe_reset(TRUE);
	ai_cli_client_set_spill_hook(spill_hook, NULL);
	timer = g_timeout_source_new(10);
	g_source_set_callback(timer, on_tick, &tick, NULL);
	g_source_attach(timer, g_main_context_default());

	ai_cli_client_stream_run_async(AI_CLI_CLIENT(client), &messages, NULL, 0,
	                               NULL, on_stream_done, &outcome);
	wait_for(&outcome);

	g_source_destroy(timer);
	g_source_unref(timer);
	ai_cli_client_set_spill_hook(NULL, NULL);
	g_clear_object(&outcome.response);
	g_clear_error(&outcome.error);   /* the fake answers nothing parseable */

	g_assert_cmpuint(probe.spills, ==, 1);
	g_assert_false(probe.on_caller);
	g_assert_cmpuint(probe.ticks_at_end - probe.ticks_at_start, >=,
	                 SPILL_TICKS_WANTED);

	/* argv names the real file, never a placeholder. */
	argv_path = g_build_filename(dir, "argv", NULL);
	g_assert_true(g_file_get_contents(argv_path, &argv_text, NULL, &error));
	g_assert_no_error(error);
	g_assert_null(strstr(argv_text, "@@ai-glib-spill-"));
	g_assert_nonnull(strstr(argv_text, probe.path));

	seen_path = g_build_filename(dir, "image-seen-1", NULL);
	g_assert_true(g_file_get_contents(seen_path, &seen, &seen_len, &error));
	g_assert_no_error(error);
	g_assert_cmpmem(seen, seen_len, png, sizeof png);
	g_assert_true(g_str_has_suffix(probe.path, ".png"));

	/* The client owns the file until its next turn or finalize. */
	g_assert_true(g_file_test(probe.path, G_FILE_TEST_EXISTS));
	g_clear_object(&client);
	/* Finalize unlinks on a worker and does not wait (VENTURE #322). */
	wait_until_gone(probe.path);
}

int
main(int argc, char **argv)
{
	gint status;

	setlocale(LC_ALL, "");

	/* Before anything asks GLib for the temporary directory. */
	spill_tmpdir = g_dir_make_tmp("ai-spill-tmpdir-XXXXXX", NULL);
	g_assert_nonnull(spill_tmpdir);
	g_setenv("TMPDIR", spill_tmpdir, TRUE);
	g_mutex_init(&probe.lock);
	g_cond_init(&probe.cond);

	/*
	 * This thread owns the default context for the whole run, as a
	 * daemon's main thread does, so a write made on it -- inside a call
	 * or inside an iteration -- is seen as made on the caller's thread.
	 */
	g_assert_true(g_main_context_acquire(g_main_context_default()));

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/cli-spill/stream/loop-keeps-running",
	                test_stream_spill_leaves_loop_running);
	g_test_add_func("/cli-spill/chat/loop-keeps-running",
	                test_chat_spill_leaves_loop_running);
	g_test_add_func("/cli-spill/stream/cancel-during-write",
	                test_stream_cancel_during_spill);
	g_test_add_func("/cli-spill/chat/cancel-during-write",
	                test_chat_cancel_during_spill);
	g_test_add_func("/cli-spill/sync/writes-inline",
	                test_sync_spills_inline);
	g_test_add_func("/cli-spill/codex/images-off-thread",
	                test_codex_images_spill_off_thread);

	status = g_test_run();
	g_main_context_release(g_main_context_default());

	/* The private TMPDIR is empty if nothing leaked. */
	g_rmdir(spill_tmpdir);
	g_free(spill_tmpdir);
	return status;
}
