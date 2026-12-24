/*
 * test-cli-stream-end.c - How a CLI run ends when the CLI does not end well
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The end of a turn is the CLI's own word for it -- claude's `result` line,
 * grok's -- and these are the endings that lack it or hide it:
 *
 *   killed    text, then SIGKILL before the result line
 *   silent    a non-zero exit with nothing on either stream
 *   late      a complete answer, then a non-zero exit: still an answer
 *   holder    a complete answer and a clean exit, with a background
 *             process left holding the CLI's stdout and stderr
 *   refused   a reason on stderr and an exit, without reading a prompt
 *             larger than the pipe
 *
 * Each runs a fake CLI, streamed and synchronous, for both wire formats.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>

#include "ai-glib.h"

/* Longer than any wait here, shorter than the suite's patience. */
#define HOLD_SECONDS 25

#define FAKE_CLI                                                              \
	"#!/bin/sh\n"                                                         \
	"d='%s'\n"                                                            \
	"mode=$(cat \"$d/mode\")\n"                                           \
	"wire=$(cat \"$d/wire\")\n"                                           \
	"case \" $* \" in *stream*) stream=1 ;; *) stream= ;; esac\n"          \
	"say() {\n"                                                           \
	"  if [ \"$wire\" = grok ]; then\n"                                    \
	"    echo '{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"PART\"}}}'\n" \
	"  else\n"                                                            \
	"    echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"PART\"}]}}'\n" \
	"  fi\n"                                                              \
	"}\n"                                                                 \
	"result() { echo '{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"PART\",\"session_id\":\"s\"}'; }\n" \
	"case \"$mode\" in\n"                                                 \
	"  killed)  IFS= read -r p || true; say; kill -KILL $$ ;;\n"                  \
	"  silent)  IFS= read -r p || true; exit 3 ;;\n"                              \
	"  late)    IFS= read -r p || true; say; result; exit 3 ;;\n"                 \
	"  holder)  IFS= read -r p || true; [ -n \"$stream\" ] && say; result\n"      \
	"           sleep %d & echo $! > \"$d/holder\"; exit 0 ;;\n"          \
	"  refused) echo \"You've hit your usage limit\" >&2; exit 1 ;;\n"    \
	"esac\n"

typedef struct
{
	const gchar *wire;      /* "claude" or "grok" */
	gboolean     streamed;
	gboolean     steerable;
} EndCase;

typedef struct
{
	gchar       *dir;
	AiCliClient *client;
	gboolean     done;
	AiResponse  *response;
	GError      *error;
} Fixture;

static void
write_file(Fixture *fx, const gchar *name, const gchar *text, gint mode)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents(path, text, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(path, mode), ==, 0);
}

static void
fixture_setup(Fixture *fx, const EndCase *end, const gchar *mode)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *cli = NULL;

	memset(fx, 0, sizeof *fx);
	fx->dir = g_dir_make_tmp("ai-glib-stream-end-XXXXXX", &error);
	g_assert_no_error(error);

	script = g_strdup_printf(FAKE_CLI, fx->dir, HOLD_SECONDS);
	write_file(fx, "cli", script, 0700);
	write_file(fx, "mode", mode, 0600);
	write_file(fx, "wire", end->wire, 0600);

	if (g_str_equal(end->wire, "grok"))
		fx->client = AI_CLI_CLIENT(ai_grok_build_client_new());
	else
		fx->client = AI_CLI_CLIENT(ai_claude_code_client_new());

	if (end->steerable)
		g_object_set(fx->client, "steerable", TRUE, NULL);

	cli = g_build_filename(fx->dir, "cli", NULL);
	ai_cli_client_set_executable_path(fx->client, cli);
	ai_cli_client_set_session_persistence(fx->client, FALSE);
	/* A run that never ends fails here instead of hanging the suite. */
	ai_cli_client_set_process_timeout_ms(fx->client, 60000);
}

static void
fixture_teardown(Fixture *fx)
{
	const gchar *names[] = { "cli", "mode", "wire", "holder", NULL };
	g_autofree gchar *holder = g_build_filename(fx->dir, "holder", NULL);
	g_autofree gchar *pid = NULL;
	guint i;

	/* Ours to stop: it is what the CLI left behind. */
	if (g_file_get_contents(holder, &pid, NULL, NULL))
		(void)kill((pid_t)g_ascii_strtoll(pid, NULL, 10), SIGKILL);

	g_clear_object(&fx->client);
	g_clear_object(&fx->response);
	g_clear_error(&fx->error);

	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(fx->dir, names[i], NULL);
		(void)g_unlink(path);
	}
	g_assert_cmpint(g_rmdir(fx->dir), ==, 0);
	g_free(fx->dir);
}

static void
on_stream(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Fixture *fx = user_data;

	fx->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
	                                                result, &fx->error);
	fx->done = TRUE;
}

static void
fixture_run(Fixture *fx, const EndCase *end, const gchar *prompt)
{
	g_autoptr(AiMessage) message = ai_message_new_user(prompt);
	GList *messages = g_list_append(NULL, message);

	if (end->streamed)
	{
		ai_streamable_chat_stream_async(AI_STREAMABLE(fx->client), messages,
		                                NULL, 0, NULL, NULL, on_stream, fx);
		while (!fx->done)
			g_main_context_iteration(NULL, TRUE);
	}
	else
	{
		fx->response = ai_cli_client_chat_sync(fx->client, messages, NULL,
		                                       &fx->error);
	}
	g_list_free(messages);
}

/* A CLI killed part-way through is a failed run, whatever it had said. */
static void
test_killed(gconstpointer data)
{
	const EndCase *end = data;
	Fixture fx;

	fixture_setup(&fx, end, "killed");
	fixture_run(&fx, end, "go");

	g_assert_null(fx.response);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(fx.error->message, "signal 9"));

	fixture_teardown(&fx);
}

static void
test_silent(gconstpointer data)
{
	const EndCase *end = data;
	Fixture fx;

	fixture_setup(&fx, end, "silent");
	fixture_run(&fx, end, "go");

	g_assert_null(fx.response);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(fx.error->message, "exit 3"));

	fixture_teardown(&fx);
}

/* The other side of the rule: the result line outranks the exit status. */
static void
test_late(gconstpointer data)
{
	const EndCase *end = data;
	g_autofree gchar *text = NULL;
	Fixture fx;

	fixture_setup(&fx, end, "late");
	fixture_run(&fx, end, "go");

	g_assert_no_error(fx.error);
	g_assert_nonnull(fx.response);
	text = ai_response_get_text(fx.response);
	g_assert_cmpstr(text, ==, "PART");

	fixture_teardown(&fx);
}

/* An answer is not held for as long as something the CLI left runs. */
static void
test_holder(gconstpointer data)
{
	const EndCase *end = data;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *pid = NULL;
	gint64 started;
	Fixture fx;

	fixture_setup(&fx, end, "holder");
	started = g_get_monotonic_time();
	fixture_run(&fx, end, "go");
	/* Waiting for the holder's EOF cannot take less than its whole life. */
	g_assert_cmpint(g_get_monotonic_time() - started, <,
	                HOLD_SECONDS * G_USEC_PER_SEC);

	g_assert_no_error(fx.error);
	g_assert_nonnull(fx.response);
	text = ai_response_get_text(fx.response);
	g_assert_cmpstr(text, ==, "PART");

	/* And not by killing what the CLI left running. */
	path = g_build_filename(fx.dir, "holder", NULL);
	g_assert_true(g_file_get_contents(path, &pid, NULL, NULL));
	g_assert_cmpint(kill((pid_t)g_ascii_strtoll(pid, NULL, 10), 0), ==, 0);

	fixture_teardown(&fx);
}

/* The CLI's reason is reported, not the broken pipe it left. */
static void
test_refused(gconstpointer data)
{
	const EndCase *end = data;
	g_autofree gchar *prompt = g_strnfill(300000, 'x');
	Fixture fx;

	fixture_setup(&fx, end, "refused");
	fixture_run(&fx, end, prompt);

	g_assert_null(fx.response);
	g_assert_cmpuint(fx.error->domain, ==, AI_ERROR);
	g_assert_nonnull(strstr(fx.error->message, "hit your usage limit"));
	/* What a caller fails over on; claude says its limits on stdout. */
	if (g_str_equal(end->wire, "grok"))
		g_assert_cmpint(fx.error->code, ==, AI_ERROR_SESSION_LIMIT);

	fixture_teardown(&fx);
}

static const EndCase cases[] = {
	{ "claude", TRUE,  FALSE },
	{ "claude", TRUE,  TRUE  },
	{ "grok",   TRUE,  FALSE },
	{ "claude", FALSE, FALSE },
	{ "grok",   FALSE, FALSE },
};

int
main(int argc, char *argv[])
{
	guint i;

	g_test_init(&argc, &argv, NULL);

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		const EndCase *end = &cases[i];
		g_autofree gchar *base = g_strdup_printf("/ai-glib/stream-end/%s-%s%s",
			end->wire, end->streamed ? "stream" : "sync",
			end->steerable ? "-steerable" : "");
		g_autofree gchar *killed = g_strconcat(base, "/killed", NULL);
		g_autofree gchar *silent = g_strconcat(base, "/silent", NULL);
		g_autofree gchar *late = g_strconcat(base, "/late", NULL);
		g_autofree gchar *holder = g_strconcat(base, "/holder", NULL);
		g_autofree gchar *refused = g_strconcat(base, "/refused", NULL);

		g_test_add_data_func(killed, end, test_killed);
		g_test_add_data_func(silent, end, test_silent);
		if (end->streamed)
			g_test_add_data_func(late, end, test_late);
		/* A steerable CLI's stdin stays open until its result line. */
		if (!end->steerable)
			g_test_add_data_func(holder, end, test_holder);
		g_test_add_data_func(refused, end, test_refused);
	}

	return g_test_run();
}
