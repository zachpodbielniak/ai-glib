/*
 * test-cli-kept.c - One claude process for several turns
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiClaudeCodeClient:keep-process, driven against a stand-in that takes
 * one prompt after another on stdin the way claude's stream-json input
 * does.  What matters is told from outside the client: which process
 * answered, how many there have been, and that none is left behind.
 */

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-steerable.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-cli-kept-private.h"

/*
 * Answers every line it reads with "PID:N", N counting this process's own
 * turns, until its stdin closes.  A word in the prompt asks for something
 * else:
 *
 *   DIE-UNTAKEN   a process on its second turn or later exits without
 *                 saying it took the prompt; a new one answers
 *   DIE-WHEN-TOLD the same, but only once the file "die" is there
 *   DIE-TAKEN     exits after saying so
 *   SLOW          answers after thirty seconds
 *   LEFTOVER      writes another whole turn after the result
 *   MUTE          answers without saying it took the prompt
 *   BACKGROUND    ends the turn with a task still open, and another turn
 *                 when that is done
 *   LATE          reads a second line and ends the turn before saying it
 *                 took it, then answers that too
 *   STUBBORN      stays when its stdin closes
 */
#define FAKE_CLAUDE \
	"#!/bin/sh\n" \
	"d='%s'\n" \
	"echo $$ >> \"$d/pids\"\n" \
	"printf '%%s leak=%%s\\n' \"$$\" \"$AI_GLIB_TEST_LEAK\" >> \"$d/env.log\"\n" \
	"printf '%%s\\n' \"$*\" >> \"$d/argv.log\"\n" \
	"stubborn=\n" \
	"n=0\n" \
	"uuid_of() { printf '%%s' \"$1\" | sed -n 's/.*\"uuid\":\"\\([^\"]*\\)\".*/\\1/p'; }\n" \
	"took() { printf '{\"type\":\"user\",\"isReplay\":true,\"uuid\":\"%%s\",\"message\":{\"role\":\"user\",\"content\":\"x\"}}\\n' \"$(uuid_of \"$1\")\"; }\n" \
	"says() { printf '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"%%s\"}]}}\\n' \"$1\"; }\n" \
	"result() { printf '{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"%%s\",\"session_id\":\"s-1\",\"usage\":{\"input_tokens\":10,\"output_tokens\":2}}\\n' \"$1\"; }\n" \
	"while IFS= read -r line || [ -n \"$line\" ]; do\n" \
	"  n=$((n + 1))\n" \
	"  printf '%%s\\n' \"$line\" >> \"$d/stdin.log\"\n" \
	"  case \"$line\" in *DIE-UNTAKEN*) [ $n -gt 1 ] && exit 3 ;; esac\n" \
	"  case \"$line\" in *DIE-WHEN-TOLD*) [ \"$n\" -gt 1 ] && { echo ready > \"$d/ready\"; until [ -e \"$d/die\" ]; do sleep 0.05; done; exit 3; } ;; esac\n" \
	"  echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s-1\"}'\n" \
	"  case \"$line\" in *MUTE*) ;; *) took \"$line\" ;; esac\n" \
	"  case \"$line\" in\n" \
	"    *DIE-TAKEN*) exit 3 ;;\n" \
	"    *SLOW*) sleep 30 ;;\n" \
	"    *STUBBORN*) stubborn=yes ;;\n" \
	"    *BACKGROUND*)\n" \
	"      echo '{\"type\":\"system\",\"subtype\":\"task_started\",\"task_id\":\"b1\",\"description\":\"job\"}'\n" \
	"      says started; result started\n" \
	"      echo '{\"type\":\"system\",\"subtype\":\"task_notification\",\"task_id\":\"b1\",\"status\":\"completed\"}'\n" \
	"      ;;\n" \
	"    *LATE*)\n" \
	"      echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"Bash\",\"input\":{}}]}}'\n" \
	"      IFS= read -r late\n" \
	"      says first; result first\n" \
	"      sleep 0.2\n" \
	"      took \"$late\" ;;\n" \
	"  esac\n" \
	"  says \"$$:$n\"; result \"$$:$n\"\n" \
	"  case \"$line\" in *LEFTOVER*) says leftover; result leftover ;; esac\n" \
	"done\n" \
	"echo $$ >> \"$d/eof\"\n" \
	"[ -n \"$stubborn\" ] && exec sleep 60\n" \
	"exit 0\n"

typedef struct
{
	gchar              *dir;
	AiClaudeCodeClient *client;
	GCancellable       *cancellable;

	gboolean            done;
	AiResponse         *response;
	GError             *error;

	/* The late steer. */
	gboolean            steer;
	gboolean            steer_done;
	AiSteerResult       steer_result;
	GError             *steer_error;
} Fixture;

static gchar *
fixture_read(Fixture *fx, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
	gchar *contents = NULL;

	if (!g_file_get_contents(path, &contents, NULL, NULL))
		return g_strdup("");
	return contents;
}

/* The lines of one of the stand-in's files, without the last empty one. */
static gchar **
fixture_lines(Fixture *fx, const gchar *name)
{
	g_autofree gchar *contents = fixture_read(fx, name);

	return g_strsplit(g_strchomp(contents), "\n", -1);
}

/* How many processes there have been. */
static guint
processes(Fixture *fx)
{
	g_auto(GStrv) pids = fixture_lines(fx, "pids");

	return g_strv_length(pids);
}

static gint
pid_of(Fixture *fx, guint nth)
{
	g_auto(GStrv) pids = fixture_lines(fx, "pids");

	g_assert_cmpuint(nth, <, g_strv_length(pids));
	return (gint)g_ascii_strtoll(pids[nth], NULL, 10);
}

/* Until GLib has reaped it too; a zombie still answers kill(). */
static void
wait_gone(gint pid)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (kill(pid, 0) == 0)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_usleep(5000);
	}
	g_assert_cmpint(errno, ==, ESRCH);
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cli = NULL;
	g_autofree gchar *script = NULL;

	(void)data;

	fx->dir = g_dir_make_tmp("ai-glib-kept-XXXXXX", &error);
	g_assert_no_error(error);
	cli = g_build_filename(fx->dir, "claude", NULL);
	script = g_strdup_printf(FAKE_CLAUDE, fx->dir);
	g_file_set_contents(cli, script, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

	fx->client = ai_claude_code_client_new();
	g_object_set(fx->client, "keep-process", TRUE, NULL);
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(fx->client), cli);
	/* A run that waits for an exit that never comes fails here. */
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(fx->client), 15000);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
	const gchar *names[] = {
		"claude", "pids", "argv.log", "stdin.log", "eof", "env.log", "ready",
		"die"
	};
	g_auto(GStrv) pids = fixture_lines(fx, "pids");
	guint i;

	(void)data;

	g_clear_object(&fx->client);

	/* Every test: when the client is gone, so is every process. */
	for (i = 0; pids[i] != NULL; i++)
		if (pids[i][0] != '\0')
			wait_gone((gint)g_ascii_strtoll(pids[i], NULL, 10));

	ai_cli_kept_set_linger_ms(0);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *path = g_build_filename(fx->dir, names[i], NULL);

		g_unlink(path);
	}
	g_assert_cmpint(g_rmdir(fx->dir), ==, 0);
	g_free(fx->dir);
	g_clear_object(&fx->cancellable);
	g_clear_object(&fx->response);
	g_clear_error(&fx->error);
	g_clear_error(&fx->steer_error);
}

static void
on_turn(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Fixture *fx = user_data;

	fx->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
	                                                result, &fx->error);
	fx->done = TRUE;
}

static gboolean
on_deadline(gpointer user_data)
{
	(void)user_data;
	g_error("the turn never ended");
	return G_SOURCE_REMOVE;
}

/* One streamed turn, on the calling thread's own main context. */
static void
turn_start(Fixture *fx, const gchar *prompt)
{
	g_autoptr(AiMessage) message = ai_message_new_user(prompt);
	g_autoptr(GList) messages = g_list_append(NULL, message);

	fx->done = FALSE;
	g_clear_object(&fx->response);
	g_clear_error(&fx->error);
	ai_streamable_chat_stream_async(AI_STREAMABLE(fx->client), messages,
	                                "You are a test.", 0, NULL,
	                                fx->cancellable, on_turn, fx);
}

static void
turn_wait(Fixture *fx, gboolean *flag)
{
	GMainContext *context = g_main_context_get_thread_default();
	g_autoptr(GSource) deadline = g_timeout_source_new_seconds(30);

	(void)fx;
	g_source_set_callback(deadline, on_deadline, NULL, NULL);
	g_source_attach(deadline, context);
	while (!*flag)
		g_main_context_iteration(context, TRUE);
	g_source_destroy(deadline);
}

static void
turn(Fixture *fx, const gchar *prompt)
{
	turn_start(fx, prompt);
	turn_wait(fx, &fx->done);
}

/* The last turn was answered by the @nth process, as its @count-th. */
static void
assert_answered_by(Fixture *fx, guint nth, guint count)
{
	g_autofree gchar *expected = g_strdup_printf("%d:%u", pid_of(fx, nth),
	                                             count);
	g_autofree gchar *text = NULL;

	g_assert_no_error(fx->error);
	g_assert_nonnull(fx->response);
	text = ai_response_get_text(fx->response);
	g_assert_cmpstr(text, ==, expected);
}

static void
assert_kept(Fixture *fx, gboolean expected)
{
	g_assert_cmpint(ai_claude_code_client_has_kept_process(fx->client), ==,
	                expected);
}

/* ---- One process ------------------------------------------------------ */

static void
test_two_turns_one_process(Fixture *fx, gconstpointer data)
{
	g_auto(GStrv) lines = NULL;
	AiUsage *usage;

	(void)data;

	turn(fx, "one");
	assert_answered_by(fx, 0, 1);
	assert_kept(fx, TRUE);

	turn(fx, "two");
	assert_answered_by(fx, 0, 2);
	turn(fx, "three");
	assert_answered_by(fx, 0, 3);
	g_assert_cmpuint(processes(fx), ==, 1);

	/* Each prompt went in once, and each turn has its own tokens. */
	lines = fixture_lines(fx, "stdin.log");
	g_assert_cmpuint(g_strv_length(lines), ==, 3);
	g_assert_nonnull(strstr(lines[1], "two"));
	usage = ai_response_get_usage(fx->response);
	g_assert_nonnull(usage);
	g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, 10);
}

static void
test_off_by_default(Fixture *fx, gconstpointer data)
{
	g_autoptr(AiClaudeCodeClient) plain = ai_claude_code_client_new();
	gboolean keep = TRUE;

	(void)data;

	g_object_get(plain, "keep-process", &keep, NULL);
	g_assert_false(keep);
	assert_kept(fx, FALSE);

	g_object_set(fx->client, "keep-process", FALSE, "steerable", TRUE, NULL);
	turn(fx, "one");
	assert_kept(fx, FALSE);
	turn(fx, "two");
	assert_answered_by(fx, 1, 1);
}

/* Keeping the process opens stdin, which is not consent to be steered. */
static void
test_keeping_is_not_steerable(Fixture *fx, gconstpointer data);

/* The next turn started from the last one's callback finds the process. */
static void
on_first_of_two(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Fixture *fx = user_data;
	g_autoptr(AiResponse) response = NULL;

	response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result,
	                                            &fx->error);
	g_assert_no_error(fx->error);
	turn_start(fx, "two");
}

static void
test_next_turn_from_the_callback(Fixture *fx, gconstpointer data)
{
	g_autoptr(AiMessage) message = ai_message_new_user("one");
	g_autoptr(GList) messages = g_list_append(NULL, message);

	(void)data;

	ai_streamable_chat_stream_async(AI_STREAMABLE(fx->client), messages, NULL,
	                                0, NULL, NULL, on_first_of_two, fx);
	turn_wait(fx, &fx->done);
	assert_answered_by(fx, 0, 2);
}

/* Each turn on a context of its own that is gone afterwards. */
static gpointer
turn_on_a_thread(gpointer user_data)
{
	Fixture *fx = user_data;
	g_autoptr(GMainContext) context = g_main_context_new();

	g_main_context_push_thread_default(context);
	turn(fx, "from a thread");
	g_main_context_pop_thread_default(context);

	return NULL;
}

static void
test_every_turn_on_its_own_context(Fixture *fx, gconstpointer data)
{
	guint i;

	(void)data;

	for (i = 1; i <= 3; i++)
	{
		g_thread_join(g_thread_new("turn", turn_on_a_thread, fx));
		assert_answered_by(fx, 0, i);
	}
}

/* What the last turn left in the pipe is not this turn's answer. */
static void
test_leftovers_are_not_the_answer(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "LEFTOVER");
	assert_answered_by(fx, 0, 1);
	turn(fx, "two");
	assert_answered_by(fx, 0, 2);
}

/* ---- A process that dies --------------------------------------------- */

static void
test_killed_between_turns(Fixture *fx, gconstpointer data)
{
	g_auto(GStrv) argv = NULL;
	gint pid;

	(void)data;

	turn(fx, "one");
	pid = pid_of(fx, 0);
	g_assert_cmpint(kill(pid, SIGKILL), ==, 0);
	wait_gone(pid);
	assert_kept(fx, FALSE);

	/* Nobody is told: the turn runs in a new one, on the same session. */
	turn(fx, "two");
	assert_answered_by(fx, 1, 1);
	argv = fixture_lines(fx, "argv.log");
	g_assert_null(strstr(argv[0], "--resume"));
	g_assert_nonnull(strstr(argv[1], "--resume=s-1"));
	assert_kept(fx, TRUE);
}

/* It read the prompt and died without taking it: that turn starts over. */
static void
test_died_with_the_prompt_untaken(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "one");
	turn(fx, "DIE-UNTAKEN");
	assert_answered_by(fx, 1, 1);
	g_assert_cmpuint(processes(fx), ==, 2);
	assert_kept(fx, TRUE);
	turn(fx, "three");
	assert_answered_by(fx, 1, 2);
}

/* It took the prompt, so it may have acted on it: not said again. */
static void
test_died_with_the_prompt_taken(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "one");
	turn(fx, "DIE-TAKEN");
	g_assert_error(fx->error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_cmpuint(processes(fx), ==, 1);
	assert_kept(fx, FALSE);

	turn(fx, "three");
	assert_answered_by(fx, 1, 1);
}

static gboolean
cancel_it(gpointer user_data)
{
	g_cancellable_cancel(user_data);
	return G_SOURCE_REMOVE;
}

static void
test_cancelled_turn_is_not_kept(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "one");
	fx->cancellable = g_cancellable_new();
	g_timeout_add(200, cancel_it, fx->cancellable);
	turn(fx, "SLOW");
	g_assert_error(fx->error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_cmpuint(processes(fx), ==, 1);
	assert_kept(fx, FALSE);
	wait_gone(pid_of(fx, 0));

	g_clear_object(&fx->cancellable);
	turn(fx, "three");
	assert_answered_by(fx, 1, 1);
}

/* ---- When it may not be used ------------------------------------------ */

typedef void (*ChangeFunc) (Fixture *fx);

static void change_model(Fixture *fx)
{ ai_cli_client_set_model(AI_CLI_CLIENT(fx->client), "claude-haiku-5-5"); }
static void change_effort(Fixture *fx)
{ ai_cli_client_set_effort_level(AI_CLI_CLIENT(fx->client), "low"); }
static void change_env(Fixture *fx)
{ ai_cli_client_set_env(AI_CLI_CLIENT(fx->client), "ROOM", "other"); }
static void change_directory(Fixture *fx)
{ ai_cli_client_set_working_directory(AI_CLI_CLIENT(fx->client), g_get_tmp_dir()); }
static void change_appended(Fixture *fx)
{ g_object_set(fx->client, "append-system-prompt", "Speak up.", NULL); }
static void change_session(Fixture *fx)
{ ai_cli_client_set_session_id(AI_CLI_CLIENT(fx->client), "s-2"); }
static void change_fork(Fixture *fx)
{ ai_cli_client_set_fork_session(AI_CLI_CLIENT(fx->client), TRUE); }

static void
change_base_environ(Fixture *fx)
{
	g_autofree gchar *path = g_strdup_printf("PATH=%s", g_getenv("PATH"));
	const gchar *envp[] = { path, NULL };

	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(fx->client), envp, NULL));
}

static const struct
{
	const gchar *name;
	ChangeFunc   change;
} changes[] = {
	{ "model", change_model },
	{ "effort", change_effort },
	{ "environment", change_env },
	{ "base-environment", change_base_environ },
	{ "directory", change_directory },
	{ "appended-prompt", change_appended },
	{ "session", change_session },
	{ "fork", change_fork },
};

static void
test_change_starts_another(Fixture *fx, gconstpointer data)
{
	ChangeFunc change = changes[GPOINTER_TO_UINT(data)].change;

	ai_cli_client_set_env(AI_CLI_CLIENT(fx->client), "ROOM", "one");
	g_object_set(fx->client, "append-system-prompt", "Be brief.", NULL);
	turn(fx, "one");

	/* A file written anew each turn is not a change by itself. */
	turn(fx, "two");
	assert_answered_by(fx, 0, 2);

	change(fx);
	turn(fx, "three");
	assert_answered_by(fx, 1, 1);
	wait_gone(pid_of(fx, 0));
	turn(fx, "four");
	assert_answered_by(fx, 1, 2);
}

/* A turn that is not streamed moves the conversation on elsewhere. */
static void
on_chat(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiResponse) response = NULL;

	response = ai_provider_chat_finish(AI_PROVIDER(source), result, NULL);
	*(gboolean *)user_data = TRUE;
}

static void
test_unstreamed_turn_ends_it(Fixture *fx, gconstpointer data)
{
	g_autoptr(AiMessage) message = ai_message_new_user("plain");
	g_autoptr(GList) messages = g_list_append(NULL, message);
	gboolean done = FALSE;

	(void)data;

	turn(fx, "one");
	ai_provider_chat_async(AI_PROVIDER(fx->client), messages, NULL, 0, NULL,
	                       NULL, on_chat, &done);
	turn_wait(fx, &done);
	assert_kept(fx, FALSE);
	wait_gone(pid_of(fx, 0));
	turn(fx, "three");
	assert_answered_by(fx, 2, 1);
}

/* claude counts a budget over the process, so one turn is one process. */
static void
test_budget_is_per_turn(Fixture *fx, gconstpointer data)
{
	(void)data;

	g_object_set(fx->client, "max-budget-usd", 1.0, NULL);
	turn(fx, "one");
	assert_kept(fx, FALSE);
	turn(fx, "two");
	assert_answered_by(fx, 1, 1);
}

static void
test_needs_a_session(Fixture *fx, gconstpointer data)
{
	(void)data;

	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(fx->client), FALSE);
	turn(fx, "one");
	assert_kept(fx, FALSE);
	turn(fx, "two");
	assert_answered_by(fx, 1, 1);
}

/* Without the echo the next turn could not tell its output from this. */
static void
test_needs_the_echo(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "MUTE");
	assert_answered_by(fx, 0, 1);
	assert_kept(fx, FALSE);
	turn(fx, "two");
	assert_answered_by(fx, 1, 1);
}

/* Background work is waited for, as ever, and its process then goes. */
static void
test_background_work_is_not_kept(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *text = NULL;

	(void)data;

	turn(fx, "BACKGROUND");
	g_assert_no_error(fx->error);
	text = ai_response_get_text(fx->response);
	g_assert_true(g_str_has_prefix(text, "started"));
	g_assert_nonnull(strstr(text, ":1"));
	assert_kept(fx, FALSE);
	turn(fx, "two");
	assert_answered_by(fx, 1, 1);
}

/* ---- Steering --------------------------------------------------------- */

static void
on_steered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Fixture *fx = user_data;

	fx->steer_result = ai_steerable_steer_finish(AI_STEERABLE(source), result,
	                                             &fx->steer_error);
	fx->steer_done = TRUE;
}

static void
on_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	Fixture *fx = user_data;

	if (!fx->steer || ai_event_get_kind(event) != AI_EVENT_TOOL_STARTED)
		return;
	fx->steer = FALSE;
	ai_steerable_steer_async(AI_STEERABLE(source), NULL, "and this", NULL,
	                         on_steered, fx);
}

/*
 * Words taken after the turn's result are a turn of their own in the same
 * run, which must not end, or hand its process on, before that is done.
 */
static void
test_late_steer_is_answered_first(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *text = NULL;

	(void)data;

	g_object_set(fx->client, "steerable", TRUE, NULL);
	g_signal_connect(fx->client, "event", G_CALLBACK(on_event), fx);
	fx->steer = TRUE;
	turn(fx, "LATE");
	turn_wait(fx, &fx->steer_done);

	g_assert_no_error(fx->error);
	g_assert_cmpint(fx->steer_result, ==, AI_STEER_DELIVERED);
	text = ai_response_get_text(fx->response);
	g_assert_true(g_str_has_prefix(text, "first"));
	g_assert_nonnull(strstr(text, ":1"));

	assert_kept(fx, TRUE);
	turn(fx, "two");
	assert_answered_by(fx, 0, 2);
}

static void
test_keeping_is_not_steerable(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "one");
	ai_steerable_steer_async(AI_STEERABLE(fx->client), NULL, "words", NULL,
	                         on_steered, fx);
	turn_wait(fx, &fx->steer_done);
	g_assert_cmpint(fx->steer_result, ==, AI_STEER_REFUSED);
	g_assert_error(fx->steer_error, AI_STEER_ERROR,
	               AI_STEER_ERROR_NOT_STEERABLE);
}

/* ---- Letting go ------------------------------------------------------- */

static void
test_idle_limit(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *eof = NULL;

	(void)data;

	g_object_set(fx->client, "keep-process-idle-ms", 100u, NULL);
	turn(fx, "one");
	wait_gone(pid_of(fx, 0));
	assert_kept(fx, FALSE);

	/* It was told by its input closing, not killed. */
	eof = fixture_read(fx, "eof");
	g_assert_cmpstr(eof, !=, "");

	turn(fx, "two");
	assert_answered_by(fx, 1, 1);
}

static void
test_end_it(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *eof = NULL;

	(void)data;

	/* Harmless with nothing to end. */
	ai_claude_code_client_end_kept_process(fx->client);

	turn(fx, "one");
	ai_claude_code_client_end_kept_process(fx->client);
	assert_kept(fx, FALSE);
	wait_gone(pid_of(fx, 0));
	eof = fixture_read(fx, "eof");
	g_assert_cmpstr(eof, !=, "");

	turn(fx, "two");
	assert_kept(fx, TRUE);
	g_object_set(fx->client, "keep-process", FALSE, NULL);
	wait_gone(pid_of(fx, 1));
}

static void
test_end_it_during_a_turn(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "one");
	g_object_set(fx->client, "steerable", TRUE, NULL);
	turn_start(fx, "two");
	/* The launch is prepared on a worker; the turn starts after this. */
	while (processes(fx) == 1 && ai_claude_code_client_has_kept_process(fx->client))
		g_main_context_iteration(NULL, TRUE);
	ai_claude_code_client_end_kept_process(fx->client);
	turn_wait(fx, &fx->done);
	assert_answered_by(fx, 0, 2);
	assert_kept(fx, FALSE);
	wait_gone(pid_of(fx, 0));
}

/* One that stays after its input closed is killed. */
static void
test_stubborn_process_is_killed(Fixture *fx, gconstpointer data)
{
	(void)data;

	ai_cli_kept_set_linger_ms(100);
	turn(fx, "STUBBORN");
	assert_kept(fx, TRUE);
	ai_claude_code_client_end_kept_process(fx->client);
	wait_gone(pid_of(fx, 0));
}

/* The parent carries a variable the base environment does not. Set
 * before any thread exists: g_setenv() is not safe after that. */
static void __attribute__((constructor))
parent_keeps_a_leak(void)
{
	setenv("AI_GLIB_TEST_LEAK", "parent", 1);
}

static void
set_clean_base(Fixture *fx)
{
	g_autofree gchar *path = g_strdup_printf("PATH=%s", g_getenv("PATH"));
	const gchar *envp[] = { path, NULL };

	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(fx->client), envp, NULL));
}

static void
inherit_base(Fixture *fx)
{
	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(fx->client), NULL, NULL));
}

static void
set_empty_base(Fixture *fx)
{
	const gchar *envp[] = { NULL };

	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(fx->client), envp, NULL));
}

static void
set_env_first(Fixture *fx)
{
	ai_cli_client_set_env(AI_CLI_CLIENT(fx->client), "AI_GLIB_TEST_LEAK",
	                      "first");
}

static void
set_env_second(Fixture *fx)
{
	ai_cli_client_set_env(AI_CLI_CLIENT(fx->client), "AI_GLIB_TEST_LEAK",
	                      "second");
}

static void
unset_env(Fixture *fx)
{
	ai_cli_client_unset_env(AI_CLI_CLIENT(fx->client), "AI_GLIB_TEST_LEAK");
}

static void
set_environment_second(Fixture *fx)
{
	g_autoptr(GHashTable) env = g_hash_table_new(g_str_hash, g_str_equal);

	g_hash_table_insert(env, "AI_GLIB_TEST_LEAK", "second");
	ai_cli_client_set_environment(AI_CLI_CLIENT(fx->client), env);
}

static AiAgentEndpoint *
endpoint_with_env(void)
{
	AiAgentEndpoint *endpoint = ai_agent_endpoint_new(AI_ENDPOINT_KIND_ENV,
	                                                  NULL);

	ai_agent_endpoint_set_env(endpoint, "AI_GLIB_TEST_LEAK", "endpoint");
	return endpoint;
}

static void
apply_endpoint(Fixture *fx)
{
	g_autoptr(AiAgentEndpoint) endpoint = endpoint_with_env();
	g_autoptr(GError) error = NULL;

	ai_tool_endpoint_consumer_apply(AI_TOOL_ENDPOINT_CONSUMER(fx->client),
	                                endpoint, &error);
	g_assert_no_error(error);
}

static gboolean
prepare_nothing_async(AiCliClient *client, const AiAgentEndpoint *endpoint,
                      GCancellable *cancellable, GAsyncReadyCallback callback,
                      gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(client, cancellable, callback,
	                                   user_data);

	(void)endpoint;

	g_task_return_boolean(task, TRUE);
	return TRUE;
}

static gboolean
prepare_nothing_finish(AiCliClient *client, GAsyncResult *result,
                       GError **error)
{
	(void)client;

	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
on_endpoint_applied(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	ai_tool_endpoint_consumer_apply_finish(AI_TOOL_ENDPOINT_CONSUMER(source),
	                                       result, &error);
	g_assert_no_error(error);
	*(gboolean *)user_data = TRUE;
}

static void
give_claude_a_prepare_hook(Fixture *fx)
{
	ai_cli_client_class_set_endpoint_prepare(
		AI_CLI_CLIENT_GET_CLASS(fx->client), prepare_nothing_async,
		prepare_nothing_finish);
}

static void
apply_endpoint_with_prepare_hook(Fixture *fx)
{
	g_autoptr(AiAgentEndpoint) endpoint = endpoint_with_env();
	gboolean applied = FALSE;

	give_claude_a_prepare_hook(fx);
	ai_tool_endpoint_consumer_apply_async(
		AI_TOOL_ENDPOINT_CONSUMER(fx->client), endpoint, NULL,
		on_endpoint_applied, &applied);
	turn_wait(fx, &applied);
}

static void
assert_answered_with_leak(Fixture *fx, const gchar *expected)
{
	g_autofree gchar *envlog = fixture_read(fx, "env.log");
	g_autofree gchar *text = NULL;
	g_autofree gchar *pid = NULL;
	g_autofree gchar *line_start = NULL;
	g_autofree gchar *leak = NULL;
	const gchar *line;

	g_assert_no_error(fx->error);
	text = ai_response_get_text(fx->response);
	g_assert_nonnull(text);
	pid = g_strndup(text, strcspn(text, ":"));
	line_start = g_strdup_printf("%s leak=", pid);
	line = strstr(envlog, line_start);
	g_assert_nonnull(line);
	line += strlen(line_start);
	leak = g_strndup(line, strcspn(line, "\n"));
	g_assert_cmpstr(leak, ==, expected);
}

static void
kept_process_dies_in_a_turn_after(Fixture *fx, ChangeFunc change)
{
	g_autofree gchar *ready = g_build_filename(fx->dir, "ready", NULL);
	g_autofree gchar *die = g_build_filename(fx->dir, "die", NULL);
	GMainContext *context = g_main_context_get_thread_default();
	g_autoptr(GError) error = NULL;
	gint64 deadline;

	turn(fx, "one");
	assert_answered_by(fx, 0, 1);
	assert_kept(fx, TRUE);

	turn_start(fx, "DIE-WHEN-TOLD");
	deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	while (!g_file_test(ready, G_FILE_TEST_EXISTS))
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(context, FALSE);
		g_usleep(1000);
	}
	change(fx);
	g_file_set_contents(die, "", 0, &error);
	g_assert_no_error(error);
	turn_wait(fx, &fx->done);
	assert_answered_by(fx, 1, 1);
}

static void
test_restart_after_base_returns_does_not_keep_the_parent(Fixture *fx,
                                                        gconstpointer data)
{
	(void)data;

	set_clean_base(fx);
	kept_process_dies_in_a_turn_after(fx, inherit_base);
	assert_answered_with_leak(fx, "parent");

	set_clean_base(fx);
	turn(fx, "three");
	assert_answered_with_leak(fx, "");
}

static void
test_restart_after_set_env_is_not_used_for_the_old_value(Fixture *fx,
                                                        gconstpointer data)
{
	(void)data;

	set_env_first(fx);
	kept_process_dies_in_a_turn_after(fx, set_env_second);
	assert_answered_with_leak(fx, "second");

	set_env_first(fx);
	turn(fx, "three");
	assert_answered_with_leak(fx, "first");
}

static void
test_restart_after_unset_env_is_not_used_for_the_old_value(Fixture *fx,
                                                          gconstpointer data)
{
	(void)data;

	set_env_first(fx);
	kept_process_dies_in_a_turn_after(fx, unset_env);
	assert_answered_with_leak(fx, "parent");

	set_env_first(fx);
	turn(fx, "three");
	assert_answered_with_leak(fx, "first");
}

static void
test_restart_after_set_environment_is_not_used_for_the_old_value(
	Fixture *fx, gconstpointer data)
{
	(void)data;

	set_env_first(fx);
	kept_process_dies_in_a_turn_after(fx, set_environment_second);
	assert_answered_with_leak(fx, "second");

	set_env_first(fx);
	turn(fx, "three");
	assert_answered_with_leak(fx, "first");
}

static void
assert_restart_after_endpoint_is_not_kept(Fixture *fx, ChangeFunc apply)
{
	kept_process_dies_in_a_turn_after(fx, apply);
	assert_answered_with_leak(fx, "endpoint");
	assert_kept(fx, FALSE);

	turn(fx, "three");
	assert_answered_with_leak(fx, "endpoint");

	ai_tool_endpoint_consumer_apply(AI_TOOL_ENDPOINT_CONSUMER(fx->client),
	                                NULL, NULL);
	turn(fx, "four");
	assert_answered_with_leak(fx, "parent");
}

static void
test_restart_after_endpoint_is_not_kept(Fixture *fx, gconstpointer data)
{
	(void)data;

	assert_restart_after_endpoint_is_not_kept(fx, apply_endpoint);
}

static void
test_restart_after_prepared_endpoint_is_not_kept(Fixture *fx,
                                                 gconstpointer data)
{
	(void)data;

	assert_restart_after_endpoint_is_not_kept(
		fx, apply_endpoint_with_prepare_hook);
}

static void
test_empty_base_is_not_an_inherited_one(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "one");
	assert_answered_with_leak(fx, "parent");

	set_empty_base(fx);
	turn(fx, "two");
	assert_answered_with_leak(fx, "");
}

/* fixture_teardown() checks that the process goes with the client. */
static void
test_client_goes(Fixture *fx, gconstpointer data)
{
	(void)data;

	turn(fx, "STUBBORN");
	assert_kept(fx, TRUE);
}

int
main(int argc, char *argv[])
{
	guint i;

	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add("/cli-kept/" path, Fixture, NULL, fixture_setup, func, \
	           fixture_teardown)

	ADD("two-turns-one-process", test_two_turns_one_process);
	ADD("off-by-default", test_off_by_default);
	ADD("next-turn-from-the-callback", test_next_turn_from_the_callback);
	ADD("every-turn-on-its-own-context", test_every_turn_on_its_own_context);
	ADD("leftovers-are-not-the-answer", test_leftovers_are_not_the_answer);
	ADD("killed-between-turns", test_killed_between_turns);
	ADD("died-with-the-prompt-untaken", test_died_with_the_prompt_untaken);
	ADD("died-with-the-prompt-taken", test_died_with_the_prompt_taken);
	ADD("cancelled-turn-is-not-kept", test_cancelled_turn_is_not_kept);
	ADD("unstreamed-turn-ends-it", test_unstreamed_turn_ends_it);
	ADD("budget-is-per-turn", test_budget_is_per_turn);
	ADD("needs-a-session", test_needs_a_session);
	ADD("needs-the-echo", test_needs_the_echo);
	ADD("background-work-is-not-kept", test_background_work_is_not_kept);
	ADD("late-steer-is-answered-first", test_late_steer_is_answered_first);
	ADD("keeping-is-not-steerable", test_keeping_is_not_steerable);
	ADD("idle-limit", test_idle_limit);
	ADD("end-it", test_end_it);
	ADD("end-it-during-a-turn", test_end_it_during_a_turn);
	ADD("stubborn-process-is-killed", test_stubborn_process_is_killed);
	ADD("client-goes", test_client_goes);
	ADD("restart-after-base-returns-does-not-keep-the-parent",
	    test_restart_after_base_returns_does_not_keep_the_parent);
	ADD("restart-after-set-env-is-not-used-for-the-old-value",
	    test_restart_after_set_env_is_not_used_for_the_old_value);
	ADD("restart-after-unset-env-is-not-used-for-the-old-value",
	    test_restart_after_unset_env_is_not_used_for_the_old_value);
	ADD("restart-after-set-environment-is-not-used-for-the-old-value",
	    test_restart_after_set_environment_is_not_used_for_the_old_value);
	ADD("restart-after-endpoint-is-not-kept",
	    test_restart_after_endpoint_is_not_kept);
	ADD("restart-after-prepared-endpoint-is-not-kept",
	    test_restart_after_prepared_endpoint_is_not_kept);
	ADD("empty-base-is-not-an-inherited-one",
	    test_empty_base_is_not_an_inherited_one);

	for (i = 0; i < G_N_ELEMENTS(changes); i++)
	{
		g_autofree gchar *path = g_strconcat("/cli-kept/change/",
		                                     changes[i].name, NULL);

		g_test_add(path, Fixture, GUINT_TO_POINTER(i), fixture_setup,
		           test_change_starts_another, fixture_teardown);
	}

	return g_test_run();
}
