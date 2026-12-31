/*
 * test-grok-build-subprocess.c - End-to-end tests for AiGrokBuildClient
 *                                against a stub `grok` binary
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The unit tests in test-grok-build-client.c cover argv/stdin/parse in
 * isolation. These cover the parts only a real subprocess can exercise:
 * that the prompt actually reaches the child through the stdin pipe and
 * is readable as --prompt-file /dev/stdin, that argv[0] is overwritten
 * with the resolved executable without disturbing the rest of argv, that
 * the working directory is applied, that a zero exit status with an error
 * payload is still an error, that the timeout fires, and that the sync,
 * async and streaming paths all agree.
 *
 * The stub is a POSIX shell script whose behaviour is driven by files in
 * its own directory, so each test configures it by writing those files
 * rather than by generating a new script.
 */

#include <glib.h>
#include <glib/gstdio.h>

#include "providers/ai-grok-build-client.h"
#include "core/ai-provider.h"
#include "core/ai-streamable.h"
#include "core/ai-error.h"
#include "core/ai-event-source.h"
#include "model/ai-message.h"
#include "model/ai-text-content.h"
#include "view/ai-conversation.h"
#include "agent/ai-mock-provider.h"

/* ----------------------------------------------------------------
 * Stub harness
 * ---------------------------------------------------------------- */

typedef struct
{
	gchar *dir;    /* scratch directory, removed on teardown */
	gchar *stub;   /* the stub executable */
} Stub;

/*
 * The stub, in full. It records what it was given, optionally stalls or
 * fails, and prints whatever the test staged for this invocation.
 *
 * The invocation counter is what makes the two-call paths testable: the
 * re-prompt after an empty answer, and resuming a captured session.
 *
 * stdin is consumed with `cat` before anything else -- that is both what
 * grok itself does with --prompt-file /dev/stdin and what keeps the
 * parent's write from taking a SIGPIPE.
 *
 * A macro rather than a variable so g_strdup_printf() below sees a string
 * literal and -Wformat-nonliteral stays quiet.
 */
#define STUB_TEMPLATE                                                        \
	"#!/bin/sh\n"                                                        \
	"d='%s'\n"                                                           \
	"n=$(cat \"$d/count\" 2>/dev/null || echo 0)\n"                      \
	"n=$((n+1))\n"                                                       \
	"echo \"$n\" > \"$d/count\"\n"                                       \
	"printf '%%s\\n' \"$*\" >> \"$d/argv.log\"\n"                        \
	"pwd -P >> \"$d/cwd.log\"\n"                                         \
	"cat > \"$d/stdin.$n\"\n"                                            \
	"cat \"$d/stdin.$n\" >> \"$d/stdin.log\"\n"                          \
	"if [ -f \"$d/sleep\" ]; then sleep \"$(cat \"$d/sleep\")\"; fi\n"    \
	"if [ -f \"$d/stderr\" ]; then cat \"$d/stderr\" >&2; fi\n"          \
	"if [ -f \"$d/stdout.$n\" ]; then cat \"$d/stdout.$n\"\n"            \
	"elif [ -f \"$d/stdout\" ]; then cat \"$d/stdout\"; fi\n"            \
	"exit \"$(cat \"$d/exit\" 2>/dev/null || echo 0)\"\n"

static Stub *
stub_new(void)
{
	Stub *stub = g_new0(Stub, 1);
	g_autofree gchar *script = NULL;
	g_autoptr(GError) error = NULL;

	stub->dir = g_dir_make_tmp("ai-glib-grok-XXXXXX", &error);
	g_assert_no_error(error);

	stub->stub = g_build_filename(stub->dir, "grok", NULL);
	script = g_strdup_printf(STUB_TEMPLATE, stub->dir);

	g_file_set_contents(stub->stub, script, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(stub->stub, 0700), ==, 0);

	return stub;
}

/* Stage a file in the stub's directory (stdout, stdout.N, stderr, exit, …). */
static void
stub_set(Stub *stub, const gchar *name, const gchar *contents)
{
	g_autofree gchar *path = g_build_filename(stub->dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents(path, contents, -1, &error);
	g_assert_no_error(error);
}

/* Read back one of the stub's logs, or NULL if it never wrote one. */
static gchar *
stub_read(Stub *stub, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(stub->dir, name, NULL);
	gchar *contents = NULL;

	if (!g_file_get_contents(path, &contents, NULL, NULL))
		return NULL;

	return contents;
}

static void
stub_free(Stub *stub)
{
	const gchar *names[] = {
		"grok", "count", "argv.log", "cwd.log", "stdin.log",
		"stdin.1", "stdin.2", "stdin.3", "sleep",
		"stderr", "stdout", "stdout.1", "stdout.2", "stdout.3", "exit",
		NULL
	};
	gsize i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(stub->dir, names[i], NULL);
		g_remove(path);
	}

	g_rmdir(stub->dir);
	g_free(stub->dir);
	g_free(stub->stub);
	g_free(stub);
}

/* A client wired to the stub. */
static AiGrokBuildClient *
client_for(Stub *stub)
{
	AiGrokBuildClient *client = ai_grok_build_client_new();

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), stub->stub);

	return client;
}

static GList *
one_message(AiMessage **out_msg)
{
	*out_msg = ai_message_new_user("What is 2+2?");

	return g_list_append(NULL, *out_msg);
}

/* A representative --output-format json payload. */
static const gchar *STUB_JSON_OK =
	"{\n"
	"  \"text\": \"4\",\n"
	"  \"stopReason\": \"end_turn\",\n"
	"  \"sessionId\": \"sess-abc\",\n"
	"  \"usage\": {\"input_tokens\": 11, \"output_tokens\": 2},\n"
	"  \"total_cost_usd\": 0.0004\n"
	"}\n";

typedef struct
{
	GMainLoop *loop;
	gboolean   ok;
	GError    *error;
} ConversationRun;

static void
on_conversation_sent(GObject *source, GAsyncResult *result,
                     gpointer user_data)
{
	ConversationRun *run = user_data;

	run->ok = ai_conversation_send_finish(AI_CONVERSATION(source), result,
	                                      &run->error);
	g_main_loop_quit(run->loop);
}

static void
conversation_send(AiConversation *conversation, const gchar *text,
                  ConversationRun *run)
{
	run->loop = g_main_loop_new(NULL, FALSE);
	ai_conversation_send_async(conversation, text, NULL,
	                           on_conversation_sent, run);
	g_main_loop_run(run->loop);
	g_main_loop_unref(run->loop);
	run->loop = NULL;
}

/* ----------------------------------------------------------------
 * Synchronous path
 * ---------------------------------------------------------------- */

static void
test_sync_success(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(AiResponse) resp = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	AiUsage *usage;

	stub_set(stub, "stdout", STUB_JSON_OK);

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(resp);

	text = ai_response_get_text(resp);
	g_assert_cmpstr(text, ==, "4");

	usage = ai_response_get_usage(resp);
	g_assert_nonnull(usage);
	g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, 11);

	g_assert_cmpstr(ai_cli_client_get_session_id(AI_CLI_CLIENT(client)),
	                ==, "sess-abc");

	g_list_free(messages);
	stub_free(stub);
}

/*
 * The load-bearing one: the prompt must arrive on the child's stdin,
 * because that is the only thing --prompt-file /dev/stdin can read. If
 * this breaks, every run still "succeeds" -- against an empty prompt.
 */
static void
test_sync_prompt_reaches_child_stdin(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(AiResponse) resp = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *seen = NULL;

	stub_set(stub, "stdout", STUB_JSON_OK);

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);
	g_assert_no_error(error);

	seen = stub_read(stub, "stdin.log");
	g_assert_nonnull(seen);
	g_assert_nonnull(strstr(seen, "What is 2+2?"));
	/* And the trailer build_stdin appends. */
	g_assert_nonnull(strstr(seen, "plain text response"));

	g_list_free(messages);
	stub_free(stub);
}

/*
 * The cross-provider boundary: history captured from an in-process provider
 * must be projected into the fresh CLI child's stdin, never into --resume.
 */
static void
test_conversation_switch_replays_context_to_child(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiMockProvider) first = ai_mock_provider_new();
	g_autoptr(AiGrokBuildClient) second = client_for(stub);
	g_autoptr(AiConversation) conversation =
		ai_conversation_new(G_OBJECT(first));
	ConversationRun one = { NULL, FALSE, NULL };
	ConversationRun two = { NULL, FALSE, NULL };
	ConversationRun three = { NULL, FALSE, NULL };
	g_autofree gchar *stdin_seen = NULL;
	g_autofree gchar *delta_seen = NULL;
	g_autofree gchar *argv_seen = NULL;
	GError *error = NULL;

	stub_set(stub, "stdout", STUB_JSON_OK);
	ai_conversation_set_stream(conversation, FALSE);
	ai_mock_provider_push_text(first, "Remembered reply: café.");
	conversation_send(conversation, "First question.", &one);
	g_assert_true(one.ok);
	g_assert_no_error(one.error);

	ai_cli_client_set_session_id(AI_CLI_CLIENT(second), "must-not-leak");
	g_assert_true(ai_conversation_set_provider(
		conversation, G_OBJECT(second), &error));
	g_assert_no_error(error);
	conversation_send(conversation, "Second question.", &two);
	g_assert_true(two.ok);
	g_assert_no_error(two.error);

	stdin_seen = stub_read(stub, "stdin.log");
	g_assert_nonnull(strstr(stdin_seen, "First question."));
	g_assert_nonnull(strstr(stdin_seen,
	                        "Previous assistant response: Remembered reply: café."));
	g_assert_nonnull(strstr(stdin_seen, "Second question."));

	argv_seen = stub_read(stub, "argv.log");
	g_assert_null(strstr(argv_seen, "--resume"));
	g_assert_null(strstr(argv_seen, "must-not-leak"));

	conversation_send(conversation, "Third question.", &three);
	g_assert_true(three.ok);
	g_assert_no_error(three.error);
	delta_seen = stub_read(stub, "stdin.2");
	g_assert_nonnull(strstr(delta_seen, "Third question."));
	g_assert_null(strstr(delta_seen, "First question."));
	g_assert_null(strstr(delta_seen, "Remembered reply"));
	g_assert_null(strstr(delta_seen, "Second question."));

	g_clear_error(&one.error);
	g_clear_error(&two.error);
	g_clear_error(&three.error);
	stub_free(stub);
}

/*
 * argv[0] is replaced with the resolved executable at spawn time; the
 * rest of the tail must survive that surgery intact.
 */
static void
test_sync_argv_reaches_child(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(AiResponse) resp = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *seen = NULL;

	stub_set(stub, "stdout", STUB_JSON_OK);
	ai_grok_build_client_set_skip_permissions(client, TRUE);
	ai_cli_client_set_model(AI_CLI_CLIENT(client), "grok-4.5");

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);
	g_assert_no_error(error);

	seen = stub_read(stub, "argv.log");
	g_assert_nonnull(seen);
	g_assert_nonnull(strstr(seen, "--prompt-file /dev/stdin"));
	g_assert_nonnull(strstr(seen, "--output-format json"));
	g_assert_nonnull(strstr(seen, "--model grok-4.5"));
	g_assert_nonnull(strstr(seen, "--permission-mode bypassPermissions"));
	/* The prompt is never an argument. */
	g_assert_null(strstr(seen, "What is 2+2?"));

	g_list_free(messages);
	stub_free(stub);
}

/* working-directory must actually bound the child, not just be stored. */
static void
test_sync_working_directory(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(AiResponse) resp = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *seen = NULL;
	g_autofree gchar *expected = NULL;

	stub_set(stub, "stdout", STUB_JSON_OK);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), stub->dir);

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);
	g_assert_no_error(error);

	seen = stub_read(stub, "cwd.log");
	g_assert_nonnull(seen);
	g_strstrip(seen);
	expected = realpath(stub->dir, NULL);
	g_assert_nonnull(expected);
	g_assert_cmpstr(seen, ==, expected);

	g_list_free(messages);
	stub_free(stub);
}

/*
 * The trap this client exists to avoid: grok reports a rejected argument
 * as a JSON error object on stdout and still exits 0. A run like that must
 * surface as an error, not as a successful empty answer.
 */
static void
test_sync_error_payload_with_zero_exit(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AiResponse *resp;
	g_autoptr(GError) error = NULL;

	stub_set(stub, "stdout",
	         "{\"type\":\"error\",\"message\":"
	         "\"unknown effort level 'bogus'\"}\n");
	stub_set(stub, "exit", "0\n");

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	g_assert_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(error->message, "unknown effort level"));

	g_list_free(messages);
	stub_free(stub);
}

/* A non-zero exit with nothing parseable reports the status and stderr. */
static void
test_sync_nonzero_exit(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AiResponse *resp;
	g_autoptr(GError) error = NULL;

	stub_set(stub, "stderr", "Error: not logged in\n");
	stub_set(stub, "exit", "1\n");

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	g_assert_nonnull(error);
	g_assert_cmpint(error->domain, ==, AI_ERROR);
	g_assert_nonnull(strstr(error->message, "not logged in"));

	g_list_free(messages);
	stub_free(stub);
}

/*
 * A failing CLI usually explains itself in its own format before exiting.
 * The parsed message must win over the exit status, or the caller reads
 * raw JSON -- or an empty stderr -- where a sentence belongs.
 */
static void
test_sync_error_payload_with_nonzero_exit(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AiResponse *resp;
	g_autoptr(GError) error = NULL;

	stub_set(stub, "stdout",
	         "{\"type\":\"error\",\"message\":\"rate limit exceeded\"}\n");
	stub_set(stub, "exit", "1\n");

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	/* grok's own words name a rate limit, so that is the code. */
	g_assert_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED);
	g_assert_nonnull(strstr(error->message, "rate limit exceeded"));
	/* Not the raw payload, and not a bare status line. */
	g_assert_null(strstr(error->message, "\"type\""));
	g_assert_null(strstr(error->message, "exited with status"));

	g_list_free(messages);
	stub_free(stub);
}

/*
 * Output that fails to parse for some other reason must not mask the exit
 * status: the status is all we know, so it is what gets reported.
 */
static void
test_sync_unparseable_output_with_nonzero_exit(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AiResponse *resp;
	g_autoptr(GError) error = NULL;

	stub_set(stub, "stdout", "Segmentation fault\n");
	stub_set(stub, "exit", "139\n");

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	g_assert_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(error->message, "139"));

	g_list_free(messages);
	stub_free(stub);
}

/* Success with an empty stdout is a parse error, not an empty answer. */
static void
test_sync_no_output(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AiResponse *resp;
	g_autoptr(GError) error = NULL;

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	g_assert_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR);

	g_list_free(messages);
	stub_free(stub);
}

/*
 * process-timeout-ms must actually bound the wait. An unbounded
 * communicate() is the hang class that can freeze a caller forever.
 */
static void
test_sync_timeout(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AiResponse *resp;
	g_autoptr(GError) error = NULL;

	stub_set(stub, "stdout", STUB_JSON_OK);
	stub_set(stub, "sleep", "30\n");
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 300);

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	g_assert_error(error, AI_ERROR, AI_ERROR_TIMEOUT);

	g_list_free(messages);
	stub_free(stub);
}

/* A second turn resumes the session the first one captured. */
static void
test_sync_session_resume(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(AiResponse) first = NULL;
	g_autoptr(AiResponse) second = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *seen = NULL;

	stub_set(stub, "stdout", STUB_JSON_OK);
	ai_cli_client_set_system_prompt(AI_CLI_CLIENT(client), "SYSTEM");

	first = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                                NULL, &error);
	g_assert_no_error(error);

	second = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                                 NULL, &error);
	g_assert_no_error(error);

	seen = stub_read(stub, "argv.log");
	g_assert_nonnull(seen);
	/* First turn primes the session, second resumes it. */
	g_assert_nonnull(strstr(seen, "--system-prompt-override SYSTEM"));
	g_assert_nonnull(strstr(seen, "--resume=sess-abc"));

	g_list_free(messages);
	stub_free(stub);
}

/* A missing executable is named, not silently retried. */
static void
test_sync_executable_not_found(void)
{
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AiResponse *resp;
	g_autoptr(GError) error = NULL;

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client),
	                                  "/nonexistent/grok");

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	g_assert_error(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND);

	g_list_free(messages);
	stub_free(stub_new());   /* no-op; keeps the harness symmetric */
}

/* GROK_PATH is honoured when no explicit executable-path is set. */
static void
test_grok_path_env(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *resolved = NULL;

	g_setenv("GROK_PATH", stub->stub, TRUE);
	resolved = ai_cli_client_resolve_executable(AI_CLI_CLIENT(client), &error);
	g_unsetenv("GROK_PATH");

	g_assert_no_error(error);
	g_assert_cmpstr(resolved, ==, stub->stub);

	stub_free(stub);
}

/* ----------------------------------------------------------------
 * Asynchronous path
 * ---------------------------------------------------------------- */

typedef struct
{
	GMainLoop  *loop;
	AiResponse *response;
	GError     *error;
	GString    *deltas;
	gboolean    stream_started;
	gboolean    stream_ended;
} AsyncCtx;

static gboolean
bail_out(gpointer user_data)
{
	(void)user_data;
	g_error("test timed out waiting for the stub subprocess");
	return G_SOURCE_REMOVE;
}

static void
async_ctx_init(AsyncCtx *ctx)
{
	ctx->loop = g_main_loop_new(NULL, FALSE);
	ctx->response = NULL;
	ctx->error = NULL;
	ctx->deltas = g_string_new("");
	ctx->stream_started = FALSE;
	ctx->stream_ended = FALSE;
}

static void
async_ctx_clear(AsyncCtx *ctx)
{
	g_clear_object(&ctx->response);
	g_clear_error(&ctx->error);
	g_string_free(ctx->deltas, TRUE);
	g_main_loop_unref(ctx->loop);
}

static void
async_ctx_run(AsyncCtx *ctx)
{
	guint guard = g_timeout_add_seconds(30, bail_out, NULL);

	g_main_loop_run(ctx->loop);
	g_source_remove(guard);
}

static void
on_chat_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AsyncCtx *ctx = user_data;

	ctx->response = ai_provider_chat_finish(AI_PROVIDER(source), result,
	                                        &ctx->error);
	g_main_loop_quit(ctx->loop);
}

static void
test_async_success(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autofree gchar *text = NULL;
	g_autofree gchar *seen = NULL;
	AsyncCtx ctx;

	stub_set(stub, "stdout", STUB_JSON_OK);
	async_ctx_init(&ctx);

	ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 4096,
	                       NULL, NULL, on_chat_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_no_error(ctx.error);
	g_assert_nonnull(ctx.response);
	text = ai_response_get_text(ctx.response);
	g_assert_cmpstr(text, ==, "4");

	/* Same stdin contract as the sync path. */
	seen = stub_read(stub, "stdin.log");
	g_assert_nonnull(strstr(seen, "What is 2+2?"));

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/* The zero-exit error payload must fail the async path too. */
static void
test_async_error_payload_with_zero_exit(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AsyncCtx ctx;

	stub_set(stub, "stdout", "{\"type\":\"error\",\"message\":\"nope\"}\n");
	async_ctx_init(&ctx);

	ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 4096,
	                       NULL, NULL, on_chat_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_null(ctx.response);
	g_assert_error(ctx.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/*
 * An answer with no text means the model ended on tool calls. With a
 * session to resume, the client re-prompts for a summary and returns that.
 */
static void
test_async_reprompt_on_empty_text(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autofree gchar *text = NULL;
	g_autofree gchar *seen = NULL;
	AsyncCtx ctx;

	/* First call: tool work, no text, but a session id. */
	stub_set(stub, "stdout.1",
	         "{\"text\":\"\",\"sessionId\":\"sess-retry\"}\n");
	/* Second call: the summary the re-prompt asks for. */
	stub_set(stub, "stdout.2",
	         "{\"text\":\"I ran the tests.\",\"sessionId\":\"sess-retry\"}\n");

	async_ctx_init(&ctx);

	ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 4096,
	                       NULL, NULL, on_chat_done, &ctx);
	async_ctx_run(&ctx);
	g_test_assert_expected_messages();

	g_assert_no_error(ctx.error);
	text = ai_response_get_text(ctx.response);
	g_assert_cmpstr(text, ==, "I ran the tests.");

	/* The re-prompt resumed the same session. */
	seen = stub_read(stub, "argv.log");
	g_assert_nonnull(strstr(seen, "--resume=sess-retry"));

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/*
 * With no session there is nothing to resume, so the re-prompt cannot
 * start and the caller gets the placeholder rather than an empty response.
 */
static void
test_async_reprompt_cannot_start(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autofree gchar *text = NULL;
	AsyncCtx ctx;

	stub_set(stub, "stdout", "{\"text\":\"\"}\n");
	async_ctx_init(&ctx);

	ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 4096,
	                       NULL, NULL, on_chat_done, &ctx);
	async_ctx_run(&ctx);
	g_test_assert_expected_messages();

	g_assert_no_error(ctx.error);
	text = ai_response_get_text(ctx.response);
	g_assert_nonnull(strstr(text, "completed tool operations"));

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/* ----------------------------------------------------------------
 * Streaming path
 * ---------------------------------------------------------------- */

static void
on_stream_delta(GObject *source, const gchar *delta, gpointer user_data)
{
	AsyncCtx *ctx = user_data;
	(void)source;
	g_string_append(ctx->deltas, delta);
}

static void
on_stream_start(GObject *source, gpointer user_data)
{
	AsyncCtx *ctx = user_data;
	(void)source;
	ctx->stream_started = TRUE;
}

static void
on_stream_end(GObject *source, AiResponse *response, gpointer user_data)
{
	AsyncCtx *ctx = user_data;
	(void)source;
	(void)response;
	ctx->stream_ended = TRUE;
}

static void
on_stream_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AsyncCtx *ctx = user_data;

	ctx->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
	                                                 result, &ctx->error);
	g_main_loop_quit(ctx->loop);
}

/* The real NDJSON shape, abbreviated: init, thinking, text, result. */
static const gchar *STUB_NDJSON =
	"{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-stream\"}\n"
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
	"\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"hm\"}}}\n"
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
	"\"index\":1,\"delta\":{\"type\":\"text_delta\",\"text\":\"HEL\"}}}\n"
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
	"\"index\":1,\"delta\":{\"type\":\"text_delta\",\"text\":\"LO\"}}}\n"
	"{\"type\":\"assistant\",\"message\":{\"type\":\"message\",\"content\":"
	"[{\"type\":\"text\",\"text\":\"HELLO\"}]}}\n"
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
	"\"result\":\"HELLO\",\"stop_reason\":\"end_turn\","
	"\"usage\":{\"input_tokens\":5,\"output_tokens\":1},"
	"\"total_cost_usd\":0.0001,\"session_id\":\"sess-stream\"}\n";

static void
test_stream_success(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autofree gchar *text = NULL;
	g_autofree gchar *seen = NULL;
	AsyncCtx ctx;

	stub_set(stub, "stdout", STUB_NDJSON);
	async_ctx_init(&ctx);

	g_signal_connect(client, "stream-start",
	                 G_CALLBACK(on_stream_start), &ctx);
	g_signal_connect(client, "delta", G_CALLBACK(on_stream_delta), &ctx);
	g_signal_connect(client, "stream-end", G_CALLBACK(on_stream_end), &ctx);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_no_error(ctx.error);
	g_assert_nonnull(ctx.response);

	g_assert_true(ctx.stream_started);
	g_assert_true(ctx.stream_ended);

	/*
	 * Exactly the text deltas: the thinking delta is dropped and the
	 * whole-message assistant line is not counted a second time.
	 */
	g_assert_cmpstr(ctx.deltas->str, ==, "HELLO");

	text = ai_response_get_text(ctx.response);
	g_assert_cmpstr(text, ==, "HELLO");

	g_assert_cmpstr(ai_cli_client_get_session_id(AI_CLI_CLIENT(client)),
	                ==, "sess-stream");

	/* Streaming asks for the partial-message events. */
	seen = stub_read(stub, "argv.log");
	g_assert_nonnull(strstr(seen, "--output-format streaming-messages-json"));
	g_assert_nonnull(strstr(seen, "--include-partial-messages"));

	/* And the prompt still went down the pipe. */
	g_free(seen);
	seen = stub_read(stub, "stdin.log");
	g_assert_nonnull(strstr(seen, "What is 2+2?"));

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/*
 * A stream that carries no deltas still yields the answer: the result
 * line back-fills it.
 */
static void
test_stream_result_only(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autofree gchar *text = NULL;
	AsyncCtx ctx;

	stub_set(stub, "stdout",
	         "{\"type\":\"result\",\"result\":\"only-final\","
	         "\"session_id\":\"s\"}\n");
	async_ctx_init(&ctx);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_no_error(ctx.error);
	text = ai_response_get_text(ctx.response);
	g_assert_cmpstr(text, ==, "only-final");

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/*
 * The reported shape: a preamble, tool calls, then the answer.
 *
 * grok executes tools inside the subprocess, so libreclaw sees one
 * result for the whole turn and has no message boundary at the gap.
 * The accumulator used to be one string, so these two arrived as one
 * content block holding both -- concatenated with *nothing* between
 * them, because ai_response_get_text() puts its newline between blocks
 * and there was only ever one.  What the operator saw was
 *
 *   ...before confirming.Yes. Live session...
 *
 * and the question was "shouldn't this be multiple messages?"
 */
static const gchar *STUB_NDJSON_TEXT_TOOL_TEXT =
	"{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s\"}\n"
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
	"\"index\":0,\"delta\":{\"type\":\"text_delta\","
	"\"text\":\"I will check first.\"}}}\n"
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_start\","
	"\"index\":1,\"content_block\":{\"type\":\"tool_use\","
	"\"id\":\"t1\",\"name\":\"read\",\"input\":{}}}}\n"
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
	"\"index\":2,\"delta\":{\"type\":\"text_delta\","
	"\"text\":\"Yes. It is agent.\"}}}\n"
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
	"\"result\":\"I will check first.Yes. It is agent.\","
	"\"stop_reason\":\"end_turn\",\"session_id\":\"s\"}\n";

static void
test_stream_text_around_tools_is_two_blocks(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autofree gchar *text = NULL;
	GList *blocks;
	GList *l;
	guint texts = 0;
	AsyncCtx ctx;

	stub_set(stub, "stdout", STUB_NDJSON_TEXT_TOOL_TEXT);
	async_ctx_init(&ctx);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_no_error(ctx.error);
	g_assert_nonnull(ctx.response);

	blocks = ai_response_get_content_blocks(ctx.response);
	g_assert_nonnull(blocks);

	for (l = blocks; l != NULL; l = l->next)
	{
		AiContentBlock *block = l->data;

		if (!AI_IS_TEXT_CONTENT(block))
		{
			continue;
		}

		texts++;

		if (texts == 1)
		{
			g_assert_cmpstr(
				ai_text_content_get_text(AI_TEXT_CONTENT(block)),
				==, "I will check first.");
		}
		else if (texts == 2)
		{
			g_assert_cmpstr(
				ai_text_content_get_text(AI_TEXT_CONTENT(block)),
				==, "Yes. It is agent.");
		}
	}

	/*
	 * Two, which is the whole point.  Asserted on the *count* of blocks
	 * rather than on the joined text, because a fix that merely inserted
	 * a separator would pass a string comparison and still deliver one
	 * message -- and one message is what was reported.
	 */
	g_assert_cmpuint(texts, ==, 2);

	/*
	 * The tail is not lost.  The accumulator is only appended at EOF
	 * when no content block exists yet, which stops a parser that
	 * assembles its own response having the deltas added twice -- and
	 * would drop everything after the last tool call now that a block
	 * exists earlier.
	 */
	text = ai_response_get_text(ctx.response);
	g_assert_cmpstr(text, ==, "I will check first.\nYes. It is agent.");

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/*
 * Control: a turn that is only text still yields exactly one block.
 *
 * Without this the split could be "always two" and the interesting test
 * above would still pass, while every ordinary reply arrived as two
 * messages -- which is the same defect facing the other way.
 */
static void
test_stream_plain_text_is_one_block(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	GList *blocks;
	GList *l;
	guint texts = 0;
	AsyncCtx ctx;

	stub_set(stub, "stdout", STUB_NDJSON);
	async_ctx_init(&ctx);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_no_error(ctx.error);

	blocks = ai_response_get_content_blocks(ctx.response);

	for (l = blocks; l != NULL; l = l->next)
	{
		if (AI_IS_TEXT_CONTENT(l->data))
		{
			texts++;
		}
	}

	g_assert_cmpuint(texts, ==, 1);

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/*
 * Control: a tool-only turn still carries no text at all.
 *
 * A flush that ran unconditionally would add an empty block here, and an
 * empty text block is not nothing -- it is a message with no body, which
 * is worse than the silence a tool-only turn is supposed to produce.
 */
static void
test_stream_tool_only_has_no_text(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autofree gchar *text = NULL;
	GList *blocks;
	GList *l;
	guint texts = 0;
	AsyncCtx ctx;

	stub_set(stub, "stdout",
	         "{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s\"}\n"
	         "{\"type\":\"stream_event\",\"event\":"
	         "{\"type\":\"content_block_start\",\"index\":0,"
	         "\"content_block\":{\"type\":\"tool_use\",\"id\":\"t1\","
	         "\"name\":\"read\",\"input\":{}}}}\n"
	         "{\"type\":\"result\",\"subtype\":\"success\","
	         "\"is_error\":false,\"result\":\"\","
	         "\"stop_reason\":\"tool_use\",\"session_id\":\"s\"}\n");
	async_ctx_init(&ctx);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_no_error(ctx.error);

	blocks = ai_response_get_content_blocks(ctx.response);

	for (l = blocks; l != NULL; l = l->next)
	{
		if (AI_IS_TEXT_CONTENT(l->data))
		{
			texts++;
		}
	}

	g_assert_cmpuint(texts, ==, 0);

	text = ai_response_get_text(ctx.response);
	g_assert_null(text);

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/* An error line mid-stream fails the operation rather than ending empty. */
static void
test_stream_error_line(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AsyncCtx ctx;

	stub_set(stub, "stdout",
	         "{\"type\":\"system\",\"subtype\":\"init\"}\n"
	         "{\"type\":\"error\",\"message\":\"stream blew up\"}\n");
	async_ctx_init(&ctx);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_null(ctx.response);
	g_assert_error(ctx.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(ctx.error->message, "stream blew up"));

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/* ----------------------------------------------------------------
 * The wait for background work runs out
 * ---------------------------------------------------------------- */

#define NDJSON_BACKGROUND_STARTED                                            \
	"{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-bg\"}\n" \
	"{\"type\":\"assistant\",\"message\":{\"type\":\"message\",\"content\":"  \
	"[{\"type\":\"tool_use\",\"id\":\"call-1\","                          \
	"\"name\":\"run_terminal_command\",\"input\":"                        \
	"{\"command\":\"tail -F x.log\",\"block_until_ms\":0}}],"             \
	"\"stop_reason\":\"tool_use\"}}\n"

#define NDJSON_TURN_TEXT                                                     \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\"," \
	"\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"pong\"}}}\n" \
	"{\"type\":\"assistant\",\"message\":{\"type\":\"message\",\"content\":"  \
	"[{\"type\":\"text\",\"text\":\"pong\"}],\"stop_reason\":null}}\n"

#define NDJSON_FAILED_RESULT(errors) NDJSON_FAILED_RESULT_AND(errors, "")

#define NDJSON_FAILED_RESULT_AND(errors, members)                            \
	"{\"type\":\"result\",\"subtype\":\"error_during_execution\","        \
	"\"is_error\":true,\"stop_reason\":null,\"total_cost_usd\":0.05,"     \
	"\"usage\":{\"input_tokens\":22608,\"output_tokens\":116},"           \
	"\"errors\":[" errors "]," members "\"session_id\":\"sess-bg\"}\n"

#define WAIT_RAN_OUT                                                         \
	"the wait for background work ran out after 5s and exit stopped 1 "   \
	"background task (task-1)"
#define WAIT_RAN_OUT_HINT                                                    \
	". Pass --background-wait-timeout <secs> to wait longer, or "         \
	"--no-wait-for-background to exit as soon as the prompt's turn ends"
#define ERROR_WAIT_RAN_OUT "\"" WAIT_RAN_OUT WAIT_RAN_OUT_HINT "\""

static void
record_abandoned(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	GPtrArray *abandoned = user_data;

	(void)source;

	if (ai_event_get_kind(event) == AI_EVENT_BACKGROUND_ABANDONED)
		g_ptr_array_add(abandoned, g_strdup(ai_event_get_text(event)));
}

static AiGrokBuildClient *
stream_with_exit_1(const gchar *ndjson, AsyncCtx *ctx, GPtrArray *abandoned)
{
	Stub *stub = stub_new();
	AiGrokBuildClient *client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);

	stub_set(stub, "stdout", ndjson);
	stub_set(stub, "stderr", "Error: " WAIT_RAN_OUT WAIT_RAN_OUT_HINT "\n");
	stub_set(stub, "exit", "1\n");
	async_ctx_init(ctx);
	g_signal_connect(client, "event", G_CALLBACK(record_abandoned), abandoned);

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, ctx);
	async_ctx_run(ctx);

	g_list_free(messages);
	stub_free(stub);

	return client;
}

static void
test_stream_background_wait_over_keeps_the_answer(void)
{
	g_autoptr(GPtrArray) abandoned = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(AiGrokBuildClient) client = NULL;
	g_autofree gchar *text = NULL;
	const gchar *note = "[ai-glib] This turn ended with background work "
		"still running: " WAIT_RAN_OUT ". Its result was never delivered.";
	g_autofree gchar *expected = g_strconcat("pong\n\n", note, NULL);
	AiUsage *usage;
	AsyncCtx ctx;

	client = stream_with_exit_1(NDJSON_BACKGROUND_STARTED NDJSON_TURN_TEXT
	                            NDJSON_FAILED_RESULT(ERROR_WAIT_RAN_OUT),
	                            &ctx, abandoned);

	g_assert_no_error(ctx.error);
	g_assert_nonnull(ctx.response);

	text = ai_response_get_text(ctx.response);
	g_assert_cmpstr(text, ==, expected);
	g_assert_cmpint(ai_response_get_stop_reason(ctx.response), ==,
	                AI_STOP_REASON_END_TURN);

	g_assert_cmpuint(abandoned->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(abandoned, 0), ==, note);

	usage = ai_response_get_usage(ctx.response);
	g_assert_nonnull(usage);
	g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, 22608);
	g_assert_cmpint(ai_usage_get_output_tokens(usage), ==, 116);
	g_assert_cmpint(ai_response_get_cost_micros(ctx.response), ==, 50000);
	g_assert_cmpstr(ai_cli_client_get_session_id(AI_CLI_CLIENT(client)),
	                ==, "sess-bg");

	async_ctx_clear(&ctx);
}

static void
assert_stream_stays_a_failure(const gchar *ndjson, const gchar *reason)
{
	g_autoptr(GPtrArray) abandoned = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(AiGrokBuildClient) client = NULL;
	AsyncCtx ctx;

	client = stream_with_exit_1(ndjson, &ctx, abandoned);

	g_assert_null(ctx.response);
	g_assert_error(ctx.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(ctx.error->message, reason));
	g_assert_cmpuint(abandoned->len, ==, 0);

	async_ctx_clear(&ctx);
}

static void
test_stream_background_wait_over_without_text_fails(void)
{
	assert_stream_stays_a_failure(
		NDJSON_BACKGROUND_STARTED
		NDJSON_FAILED_RESULT(ERROR_WAIT_RAN_OUT),
		WAIT_RAN_OUT);
}

static void
test_stream_background_wait_over_with_another_error_fails(void)
{
	assert_stream_stays_a_failure(
		NDJSON_TURN_TEXT
		NDJSON_FAILED_RESULT(ERROR_WAIT_RAN_OUT ",\"disk full\""),
		"disk full");
	assert_stream_stays_a_failure(
		NDJSON_TURN_TEXT
		NDJSON_FAILED_RESULT("\"disk full\"," ERROR_WAIT_RAN_OUT),
		"disk full");
}

static void
test_stream_background_wait_over_with_an_error_member_fails(void)
{
	assert_stream_stays_a_failure(
		NDJSON_TURN_TEXT
		NDJSON_FAILED_RESULT_AND(ERROR_WAIT_RAN_OUT,
		                         "\"error\":\"disk full\","),
		"disk full");
	assert_stream_stays_a_failure(
		NDJSON_TURN_TEXT
		NDJSON_FAILED_RESULT_AND(ERROR_WAIT_RAN_OUT,
		                         "\"error\":{\"message\":\"disk full\"},"),
		"disk full");
}

static void
test_stream_background_wait_over_with_a_message_member_fails(void)
{
	assert_stream_stays_a_failure(
		NDJSON_TURN_TEXT
		NDJSON_FAILED_RESULT_AND(ERROR_WAIT_RAN_OUT,
		                         "\"message\":\"disk full\","),
		"disk full");
}

static void
test_stream_other_error_after_text_fails(void)
{
	assert_stream_stays_a_failure(
		NDJSON_TURN_TEXT NDJSON_FAILED_RESULT("\"disk full\""),
		"disk full");
}

/* The one-shot format prints the error in place of the answer. */
static void
test_sync_background_wait_over_fails(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(AiResponse) resp = NULL;
	g_autoptr(GError) error = NULL;

	stub_set(stub, "stdout",
	         "{\"type\":\"error\",\"message\":" ERROR_WAIT_RAN_OUT "}\n");
	stub_set(stub, "exit", "1\n");

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	g_assert_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(error->message, WAIT_RAN_OUT));

	g_list_free(messages);
	stub_free(stub);
}

/* ----------------------------------------------------------------
 * The exit status and the tail of stderr (VENTURE #205)
 * ---------------------------------------------------------------- */

/*
 * The failure every path must report: exit 3, a reason on stderr, and
 * nothing on stdout.
 */
static void
stage_exit_3(Stub *stub)
{
	stub_set(stub, "stderr", "grok: upstream model overloaded\n");
	stub_set(stub, "exit", "3\n");
}

static void
assert_exit_3(const GError *error)
{
	g_assert_nonnull(error);
	g_assert_cmpint(error->domain, ==, AI_ERROR);
	g_assert_nonnull(strstr(error->message, "exit 3"));
	g_assert_nonnull(strstr(error->message, "upstream model overloaded"));
}

static void
test_sync_exit_status_and_stderr(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(GError) error = NULL;
	AiResponse *resp;

	stage_exit_3(stub);
	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	assert_exit_3(error);

	g_list_free(messages);
	stub_free(stub);
}

static void
test_async_exit_status_and_stderr(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AsyncCtx ctx;

	stage_exit_3(stub);
	async_ctx_init(&ctx);
	ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 4096,
	                       NULL, NULL, on_chat_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_null(ctx.response);
	assert_exit_3(ctx.error);

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

static void
test_stream_exit_status_and_stderr(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AsyncCtx ctx;

	stage_exit_3(stub);
	async_ctx_init(&ctx);
	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_null(ctx.response);
	assert_exit_3(ctx.error);

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

/*
 * The error line grok really printed for sandcat's 403, then exit 1 with
 * a note on stderr.  The CLI's own reason leads; the exit status and the
 * stderr tail follow it -- before, a parsed reason dropped both.
 */
static void
test_sync_403_keeps_reason_and_adds_exit(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(GError) error = NULL;
	AiResponse *resp;

	stub_set(stub, "stdout",
	         "{\"type\":\"result\",\"subtype\":\"error_during_execution\","
	         "\"is_error\":true,\"errors\":[\"API error (status 403 "
	         "Forbidden): permission-denied: I'm sorry, I can't help with "
	         "that request.\"],\"session_id\":\"s\"}\n");
	stub_set(stub, "stderr", "turn.terminal_failure error_type=api\n");
	stub_set(stub, "exit", "1\n");

	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "permission-denied: I'm sorry, "
	                                        "I can't help with that request."));
	g_assert_nonnull(strstr(error->message, "(exit 1; stderr: "
	                                        "turn.terminal_failure "
	                                        "error_type=api)"));

	g_list_free(messages);
	stub_free(stub);
}

/*
 * More than 4 KiB of stderr, with the 4 KiB cut landing on the second
 * byte of a two-byte character: only the tail reaches the message, it
 * is at most 4096 bytes, and the message is valid UTF-8.
 *
 * Layout: a marker, 6000 'x', "é" (C3 A9), 4095 'y'.  The last 4096
 * bytes start at A9, a continuation byte, so the tail is the 4095 'y'.
 */
static void
check_bounded_tail(const GError *error)
{
	const gchar *start;
	gsize tail_len;
	gsize i;

	g_assert_nonnull(error);
	g_assert_true(g_utf8_validate(error->message, -1, NULL));
	g_assert_nonnull(strstr(error->message, "exit 3"));
	g_assert_null(strstr(error->message, "HEAD-MARKER"));
	g_assert_null(strstr(error->message, "xx"));

	start = strstr(error->message, "stderr: ");
	g_assert_nonnull(start);
	start += strlen("stderr: ");
	g_assert_true(g_str_has_suffix(start, ")"));
	tail_len = strlen(start) - 1;

	g_assert_cmpuint(tail_len, <=, 4096);
	g_assert_cmpuint(tail_len, ==, 4095);
	for (i = 0; i < tail_len; i++)
		g_assert_cmpint(start[i], ==, 'y');
}

static gchar *
big_stderr(void)
{
	GString *text = g_string_new("HEAD-MARKER\n");
	guint i;

	for (i = 0; i < 6000; i++)
		g_string_append_c(text, 'x');
	g_string_append(text, "\xc3\xa9");
	for (i = 0; i < 4095; i++)
		g_string_append_c(text, 'y');

	return g_string_free(text, FALSE);
}

static void
test_stderr_tail_is_bounded(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autofree gchar *text = big_stderr();
	g_autoptr(GError) error = NULL;
	AiResponse *resp;
	AsyncCtx ctx;

	stub_set(stub, "stderr", text);
	stub_set(stub, "exit", "3\n");

	/* Synchronous. */
	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);
	g_assert_null(resp);
	check_bounded_tail(error);

	/* The class's own chat_async. */
	async_ctx_init(&ctx);
	ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 4096,
	                       NULL, NULL, on_chat_done, &ctx);
	async_ctx_run(&ctx);
	g_assert_null(ctx.response);
	check_bounded_tail(ctx.error);
	async_ctx_clear(&ctx);

	/* The shared streaming reader. */
	async_ctx_init(&ctx);
	ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL,
	                                4096, NULL, NULL, on_stream_done, &ctx);
	async_ctx_run(&ctx);
	g_assert_null(ctx.response);
	check_bounded_tail(ctx.error);
	async_ctx_clear(&ctx);

	g_list_free(messages);
	stub_free(stub);
}

/*
 * A failed prompt in grok's json output: the reason as "error", exit 1.
 * Both paths report it as the CLI's own error -- not as an empty answer,
 * not re-prompted for a summary, and not as the raw object.
 */
#define STUB_JSON_FAILED_PROMPT \
	"{\"sessionId\":\"s\",\"error\":\"API error (status 403 Forbidden): " \
	"permission-denied: I'm sorry, I can't help with that request.\"}\n"

static void
assert_failed_prompt(Stub *stub, const GError *error)
{
	g_autofree gchar *count = stub_read(stub, "count");

	g_assert_nonnull(error);
	g_assert_true(g_str_has_prefix(error->message,
		"CLI error: API error (status 403 Forbidden): permission-denied: "
		"I'm sorry, I can't help with that request."));
	g_assert_nonnull(strstr(error->message, "(exit 1)"));
	g_assert_null(strstr(error->message, "\"error\""));
	g_assert_cmpstr(count, ==, "1\n");
}

static void
test_sync_json_error_member(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	g_autoptr(GError) error = NULL;
	AiResponse *resp;

	stub_set(stub, "stdout", STUB_JSON_FAILED_PROMPT);
	stub_set(stub, "exit", "1\n");
	resp = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages,
	                               NULL, &error);

	g_assert_null(resp);
	assert_failed_prompt(stub, error);

	g_list_free(messages);
	stub_free(stub);
}

static void
test_async_json_error_member(void)
{
	Stub *stub = stub_new();
	g_autoptr(AiGrokBuildClient) client = client_for(stub);
	g_autoptr(AiMessage) msg = NULL;
	GList *messages = one_message(&msg);
	AsyncCtx ctx;

	stub_set(stub, "stdout", STUB_JSON_FAILED_PROMPT);
	stub_set(stub, "exit", "1\n");
	async_ctx_init(&ctx);
	ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 4096,
	                       NULL, NULL, on_chat_done, &ctx);
	async_ctx_run(&ctx);

	g_assert_null(ctx.response);
	assert_failed_prompt(stub, ctx.error);

	async_ctx_clear(&ctx);
	g_list_free(messages);
	stub_free(stub);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/grok-build-subprocess/stream/text-around-tools",
	                test_stream_text_around_tools_is_two_blocks);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/plain-text-one-block",
	                test_stream_plain_text_is_one_block);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/tool-only-no-text",
	                test_stream_tool_only_has_no_text);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/success",
	                test_sync_success);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/prompt-via-stdin",
	                test_sync_prompt_reaches_child_stdin);
	g_test_add_func("/ai-glib/grok-build-subprocess/conversation-switch",
	                test_conversation_switch_replays_context_to_child);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/argv",
	                test_sync_argv_reaches_child);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/working-directory",
	                test_sync_working_directory);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/error-zero-exit",
	                test_sync_error_payload_with_zero_exit);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/nonzero-exit",
	                test_sync_nonzero_exit);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/error-nonzero-exit",
	                test_sync_error_payload_with_nonzero_exit);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/unparseable-nonzero-exit",
	                test_sync_unparseable_output_with_nonzero_exit);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/no-output",
	                test_sync_no_output);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/timeout",
	                test_sync_timeout);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/session-resume",
	                test_sync_session_resume);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/executable-not-found",
	                test_sync_executable_not_found);
	g_test_add_func("/ai-glib/grok-build-subprocess/grok-path-env",
	                test_grok_path_env);

	g_test_add_func("/ai-glib/grok-build-subprocess/async/success",
	                test_async_success);
	g_test_add_func("/ai-glib/grok-build-subprocess/async/error-zero-exit",
	                test_async_error_payload_with_zero_exit);
	g_test_add_func("/ai-glib/grok-build-subprocess/async/reprompt",
	                test_async_reprompt_on_empty_text);
	g_test_add_func("/ai-glib/grok-build-subprocess/async/reprompt-cannot-start",
	                test_async_reprompt_cannot_start);

	g_test_add_func("/ai-glib/grok-build-subprocess/stream/success",
	                test_stream_success);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/result-only",
	                test_stream_result_only);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/error-line",
	                test_stream_error_line);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/background-wait-over",
	                test_stream_background_wait_over_keeps_the_answer);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/background-wait-over-no-text",
	                test_stream_background_wait_over_without_text_fails);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/background-wait-over-another-error",
	                test_stream_background_wait_over_with_another_error_fails);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/background-wait-over-error-member",
	                test_stream_background_wait_over_with_an_error_member_fails);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/background-wait-over-message-member",
	                test_stream_background_wait_over_with_a_message_member_fails);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/other-error-after-text",
	                test_stream_other_error_after_text_fails);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/background-wait-over",
	                test_sync_background_wait_over_fails);

	g_test_add_func("/ai-glib/grok-build-subprocess/sync/exit-status-and-stderr",
	                test_sync_exit_status_and_stderr);
	g_test_add_func("/ai-glib/grok-build-subprocess/async/exit-status-and-stderr",
	                test_async_exit_status_and_stderr);
	g_test_add_func("/ai-glib/grok-build-subprocess/stream/exit-status-and-stderr",
	                test_stream_exit_status_and_stderr);
	g_test_add_func("/ai-glib/grok-build-subprocess/sync/403-reason-and-exit",
	                test_sync_403_keeps_reason_and_adds_exit);
	g_test_add_func("/ai-glib/grok-build-subprocess/stderr-tail-is-bounded",
	                test_stderr_tail_is_bounded);

	g_test_add_func("/ai-glib/grok-build-subprocess/sync/json-error-member",
	                test_sync_json_error_member);
	g_test_add_func("/ai-glib/grok-build-subprocess/async/json-error-member",
	                test_async_json_error_member);

	return g_test_run();
}
