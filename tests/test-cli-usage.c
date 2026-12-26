/*
 * test-cli-usage.c - Every run and every turn of a CLI is counted
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One reply can take more than one turn: a claude process whose
 * background work reports back runs another turn before it exits, and a
 * turn that wrote no text is followed by a second run asking for a
 * summary.  Each reports its own tokens only, and only the last used to
 * be recorded (VENTURE #1024).
 */

#include <signal.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "ai-glib.h"

/* Prints stdout.N on its Nth start, and fails when there is no such file. */
#define FAKE_CLI                                                    \
	"#!/bin/sh\n"                                                   \
	"cd '%s' || exit 9\n"                                           \
	"echo run >> runs\n"                                            \
	"n=$(wc -l < runs)\n"                                           \
	"IFS= read -r first || true\n"                                  \
	"[ -f \"stdout.$n\" ] || exit 1\n"                              \
	"cat \"stdout.$n\"\n"

enum { RUN_CHAT, RUN_STREAM, RUN_SYNC };

typedef struct
{
	gboolean    done;
	AiResponse *response;
	GError     *error;
} Result;

static void
chat_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
	Result *result = user_data;

	result->response = ai_provider_chat_finish(AI_PROVIDER(source), res,
	                                           &result->error);
	result->done = TRUE;
}

static void
stream_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
	Result *result = user_data;

	result->response = ai_streamable_chat_stream_finish(
		AI_STREAMABLE(source), res, &result->error);
	result->done = TRUE;
}

static void
write_file(const gchar *dir, const gchar *name, const gchar *text, gint mode)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents(path, text, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(path, mode), ==, 0);
}

/* The reply @client makes of a CLI printing @first, then @second. */
static AiResponse *
reply_of(AiCliClient *client, gint mode, const gchar *first, const gchar *second)
{
	static const gchar * const names[] = { "cli", "runs", "stdout.1", "stdout.2" };
	g_autofree gchar *dir = g_dir_make_tmp("ai-cli-usage-XXXXXX", NULL);
	g_autofree gchar *script = g_strdup_printf(FAKE_CLI, dir);
	g_autofree gchar *cli = g_build_filename(dir, "cli", NULL);
	g_autoptr(AiMessage) message = ai_message_new_user("hello");
	GList messages = { message, NULL, NULL };
	Result result = { FALSE, NULL, NULL };
	guint i;

	write_file(dir, "cli", script, 0700);
	write_file(dir, "stdout.1", first, 0600);
	if (second != NULL)
		write_file(dir, "stdout.2", second, 0600);

	ai_cli_client_set_executable_path(client, cli);
	ai_cli_client_set_working_directory(client, dir);
	ai_cli_client_set_process_timeout_ms(client, 20000);
	ai_cli_client_set_session_persistence(client, TRUE);

	if (mode == RUN_SYNC) {
		result.response = ai_cli_client_chat_sync(client, &messages, NULL,
		                                          &result.error);
		result.done = TRUE;
	} else if (mode == RUN_STREAM)
		ai_streamable_chat_stream_async(AI_STREAMABLE(client), &messages,
		                                NULL, 64, NULL, NULL,
		                                stream_done, &result);
	else
		ai_provider_chat_async(AI_PROVIDER(client), &messages, NULL, 64,
		                       NULL, NULL, chat_done, &result);

	while (!result.done)
		g_main_context_iteration(NULL, TRUE);

	for (i = 0; i < G_N_ELEMENTS(names); i++) {
		g_autofree gchar *path = g_build_filename(dir, names[i], NULL);

		g_unlink(path);
	}
	g_rmdir(dir);

	g_assert_no_error(result.error);
	g_assert_nonnull(result.response);
	return result.response;
}

static void
assert_usage(AiResponse *response, gint input, gint output)
{
	AiUsage *usage = ai_response_get_usage(response);

	g_assert_nonnull(usage);
	g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, input);
	g_assert_cmpint(ai_usage_get_output_tokens(usage), ==, output);
}

/* ------------------------------------------------------------------ */
/* Several turns in one claude process                                 */
/* ------------------------------------------------------------------ */

#define CLAUDE_RESULT(text, cost, usage)                            \
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false," \
	"\"result\":\"" text "\",\"session_id\":\"s-1\","               \
	"\"total_cost_usd\":" cost ",\"usage\":{" usage "}}\n"

static void
on_compaction(AiClaudeCodeClient *client, gint before, gint after, gpointer data)
{
	(void)client;
	*(gint *)data = after;
	g_test_message("compacted %d to %d", before, after);
}

static void
test_claude_turns(gconstpointer data)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(AiResponse) response = NULL;
	g_autofree gchar *text = NULL;
	AiUsage *usage;
	gint compacted_to = -1;

	g_signal_connect(client, "context-compacted", G_CALLBACK(on_compaction),
	                 &compacted_to);

	response = reply_of(AI_CLI_CLIENT(client), GPOINTER_TO_INT(data),
		CLAUDE_RESULT("The report follows.", "0.5",
			"\"input_tokens\":90000,\"output_tokens\":4000,"
			"\"cache_read_input_tokens\":1000,"
			"\"cache_creation_input_tokens\":7")
		"{\"type\":\"system\",\"subtype\":\"compact_boundary\","
		"\"compact_metadata\":{\"trigger\":\"auto\",\"pre_tokens\":95000}}\n"
		CLAUDE_RESULT("It is done.", "0.6",
			"\"input_tokens\":10,\"output_tokens\":20,"
			"\"cache_read_input_tokens\":500")
		CLAUDE_RESULT("And checked.", "0.75",
			"\"input_tokens\":3,\"output_tokens\":4,"
			"\"cache_read_input_tokens\":1"), NULL);

	text = ai_response_get_text(response);
	g_assert_cmpstr(text, ==,
	                "The report follows.\n\nIt is done.\n\nAnd checked.");

	assert_usage(response, 90013, 4024);
	usage = ai_response_get_usage(response);
	g_assert_cmpint(ai_usage_get_cache_read_tokens(usage), ==, 1501);
	/* Two of the three did not say: the sum is unknown, not 7. */
	g_assert_cmpint(ai_usage_get_cache_write_tokens(usage), ==, -1);

	/* The cost is the session's running total: the last one, not a sum. */
	g_assert_cmpint(ai_response_get_session_cost_micros(response), ==, 750000);

	/* A context size is one turn's input, never the sum. */
	g_assert_cmpint(compacted_to, <, 100);
	g_assert_cmpint(compacted_to, >=, 0);
}

/* ------------------------------------------------------------------ */
/* The summary re-prompt                                               */
/* ------------------------------------------------------------------ */

typedef struct
{
	const gchar *name;
	const gchar *silent;   /* a turn that wrote no text */
	const gchar *summary;  /* the re-prompt's answer */
} Reprompt;

static const Reprompt reprompts[] = {
	{ "claude",
	  CLAUDE_RESULT("", "0.5", "\"input_tokens\":900,\"output_tokens\":40"),
	  CLAUDE_RESULT("Did it.", "0.6", "\"input_tokens\":10,\"output_tokens\":2") },
	{ "grok",
	  "{\"text\":\"\",\"sessionId\":\"s-1\",\"total_cost_usd\":0.5,"
	  "\"usage\":{\"input_tokens\":900,\"output_tokens\":40}}\n",
	  "{\"text\":\"Did it.\",\"sessionId\":\"s-1\",\"total_cost_usd\":0.25,"
	  "\"usage\":{\"input_tokens\":10,\"output_tokens\":2}}\n" },
	{ "agy",
	  "{\"conversation_id\":\"s-1\",\"status\":\"SUCCESS\",\"response\":\"\","
	  "\"usage\":{\"input_tokens\":900,\"output_tokens\":40}}\n",
	  "{\"conversation_id\":\"s-1\",\"status\":\"SUCCESS\","
	  "\"response\":\"Did it.\","
	  "\"usage\":{\"input_tokens\":10,\"output_tokens\":2}}\n" }
};

static AiCliClient *
client_for(const gchar *name)
{
	if (g_str_equal(name, "claude"))
		return AI_CLI_CLIENT(ai_claude_code_client_new());
	if (g_str_equal(name, "grok"))
		return AI_CLI_CLIENT(ai_grok_build_client_new());
	if (g_str_equal(name, "cursor"))
		return AI_CLI_CLIENT(ai_cursor_client_new());
	return AI_CLI_CLIENT(ai_antigravity_client_new());
}

static void
test_reprompt(gconstpointer data)
{
	const Reprompt *r = data;
	g_autoptr(AiCliClient) client = client_for(r->name);
	g_autoptr(AiCliClient) again = client_for(r->name);
	g_autoptr(AiResponse) summed = NULL;
	g_autoptr(AiResponse) failed = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *stand_in = NULL;

	summed = reply_of(client, RUN_CHAT, r->silent, r->summary);
	text = ai_response_get_text(summed);
	g_assert_cmpstr(text, ==, "Did it.");
	assert_usage(summed, 910, 42);
	if (g_str_equal(r->name, "grok"))
		g_assert_cmpint(ai_response_get_cost_micros(summed), ==, 750000);

	/* A re-prompt that fails leaves a turn that was paid for. */
	failed = reply_of(again, RUN_CHAT, r->silent, NULL);
	stand_in = ai_response_get_text(failed);
	g_assert_nonnull(strstr(stand_in, "completed tool operations"));
	assert_usage(failed, 900, 40);
	if (g_str_equal(r->name, "grok"))
		g_assert_cmpint(ai_response_get_cost_micros(failed), ==, 500000);
}

/* Answers once without text, then hangs as the re-prompt. */
#define HANGING_CLI                                                 \
	"#!/bin/sh\n"                                                   \
	"cd '%s' || exit 9\n"                                           \
	"IFS= read -r first || true\n"                                  \
	"if [ -f stdout.1 ]; then cat stdout.1; rm stdout.1; exit 0; fi\n" \
	"echo $$ > pid.tmp; mv pid.tmp pid\n"                           \
	"exec sleep 60\n"

/* The re-prompt is still the caller's turn: cancelling it stops the CLI. */
static void
test_reprompt_cancelled(gconstpointer data)
{
	const Reprompt *r = data;
	g_autoptr(AiCliClient) client = client_for(r->name);
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autofree gchar *dir = g_dir_make_tmp("ai-cli-usage-XXXXXX", NULL);
	g_autofree gchar *script = g_strdup_printf(HANGING_CLI, dir);
	g_autofree gchar *cli = g_build_filename(dir, "cli", NULL);
	g_autofree gchar *pid_path = g_build_filename(dir, "pid", NULL);
	g_autofree gchar *pid_text = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("hello");
	GList messages = { message, NULL, NULL };
	Result result = { FALSE, NULL, NULL };
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	gint gone = 0;

	write_file(dir, "cli", script, 0700);
	write_file(dir, "stdout.1", r->silent, 0600);
	ai_cli_client_set_executable_path(client, cli);
	ai_cli_client_set_working_directory(client, dir);
	ai_cli_client_set_session_persistence(client, TRUE);
	ai_provider_chat_async(AI_PROVIDER(client), &messages, NULL, 64, NULL,
	                       cancellable, chat_done, &result);

	while (!result.done && g_get_monotonic_time() < deadline) {
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(2000);
		if (pid_text == NULL &&
		    g_file_get_contents(pid_path, &pid_text, NULL, NULL))
			g_cancellable_cancel(cancellable);
	}

	g_assert_true(result.done);
	g_assert_nonnull(pid_text);
	g_assert_null(result.response);
	g_assert_error(result.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&result.error);

	while (gone == 0 && g_get_monotonic_time() < deadline) {
		g_main_context_iteration(NULL, FALSE);
		gone = kill((pid_t)g_ascii_strtoll(pid_text, NULL, 10), 0);
		g_usleep(2000);
	}
	g_assert_cmpint(gone, ==, -1);

	g_unlink(pid_path);
	g_unlink(cli);
	g_rmdir(dir);
}

static const Reprompt cursor_reprompt = {
	"cursor",
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
	"\"result\":\"\",\"session_id\":\"s-1\"}\n",
	NULL
};

int
main(int argc, char *argv[])
{
	guint i;

	g_test_init(&argc, &argv, NULL);

	g_test_add_data_func("/cli-usage/claude-turns/chat",
	                     GINT_TO_POINTER(RUN_CHAT), test_claude_turns);
	g_test_add_data_func("/cli-usage/claude-turns/stream",
	                     GINT_TO_POINTER(RUN_STREAM), test_claude_turns);
	g_test_add_data_func("/cli-usage/claude-turns/sync",
	                     GINT_TO_POINTER(RUN_SYNC), test_claude_turns);

	for (i = 0; i < G_N_ELEMENTS(reprompts); i++) {
		g_autofree gchar *path = g_strconcat("/cli-usage/re-prompt/",
		                                     reprompts[i].name, NULL);

		g_test_add_data_func(path, &reprompts[i], test_reprompt);
		g_free(path);
		path = g_strconcat("/cli-usage/re-prompt-cancelled/",
		                   reprompts[i].name, NULL);
		g_test_add_data_func(path, &reprompts[i], test_reprompt_cancelled);
	}

	g_test_add_data_func("/cli-usage/re-prompt-cancelled/cursor",
	                     &cursor_reprompt, test_reprompt_cancelled);

	return g_test_run();
}
