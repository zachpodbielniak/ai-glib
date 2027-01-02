/*
 * test-wire-log.c - What a recording holds, and what it must never hold
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The secrets here are invented and planted everywhere a real one has
 * been seen: argv, the environment, a header, a URL, a prompt, an answer,
 * stderr, a JSON document inside a JSON string.  The assertion is on the
 * bytes of the file, not on a parsed view of it.
 */

#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-wire-log-private.h"
#include "test-server.h"

#define ENV_SECRET    "envsecretvalue-0123456789"
#define CONFIG_SECRET "plain.config.credential"
#define ANTHROPIC     "sk-ant-api03-AAAABBBBCCCCDDDDEEEE1111"
#define JWT           "eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.c2lnbmF0dXJl"

static gchar *home;

/* ── Helpers ──────────────────────────────────────────────────────── */

typedef struct
{
	gboolean    done;
	AiResponse *response;
	GError     *error;
} Answer;

static void
on_streamed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Answer *answer = user_data;

	answer->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result,
	                                                    &answer->error);
	answer->done = TRUE;
}

static void
on_chatted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Answer *answer = user_data;

	answer->response = ai_provider_chat_finish(AI_PROVIDER(source), result,
	                                           &answer->error);
	answer->done = TRUE;
}

static gboolean
on_late(gpointer user_data)
{
	(void)user_data;
	g_error("no answer in 20 s");
	return G_SOURCE_REMOVE;
}

static void
ask(GObject *client, const gchar *prompt, gboolean stream, Answer *answer)
{
	g_autoptr(AiMessage) message = ai_message_new_user(prompt);
	GList *messages = g_list_append(NULL, message);
	guint late = g_timeout_add_seconds(20, on_late, NULL);

	memset(answer, 0, sizeof *answer);
	if (stream)
		ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, NULL, 100,
		                                NULL, NULL, on_streamed, answer);
	else
		ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 100, NULL, NULL,
		                       on_chatted, answer);
	while (!answer->done)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(late);
	g_list_free(messages);
}

static void
answer_clear(Answer *answer)
{
	g_clear_object(&answer->response);
	g_clear_error(&answer->error);
}

/* A script in the sandbox that is run as a CLI. */
static gchar *
write_script(const gchar *name, const gchar *body)
{
	gchar *path = g_build_filename(home, name, NULL);

	g_assert_true(g_file_set_contents_full(path, body, -1, G_FILE_SET_CONTENTS_NONE,
	                                       0700, NULL));
	return path;
}

/* The one recording in @directory. */
static gchar *
only_file(const gchar *directory)
{
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	const gchar *name;
	gchar *path = NULL;

	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_assert_null(path);
		path = g_build_filename(directory, name, NULL);
	}
	g_assert_nonnull(path);

	return path;
}

static void
assert_absent(const gchar *data, const gchar *secret)
{
	if (strstr(data, secret) != NULL)
		g_error("the recording holds \"%s\": %s", secret, data);
}

static guint
count_kind(AiWireRecording *recording, AiWireKind kind)
{
	guint n = 0;
	guint i;

	for (i = 0; i < ai_wire_recording_get_n_records(recording); i++)
	{
		AiWireKind other;

		ai_wire_recording_get_record(recording, i, &other, NULL, NULL, NULL);
		n += other == kind;
	}

	return n;
}

/* ── Redaction ────────────────────────────────────────────────────── */

static void
test_redact(void)
{
	static const struct { const gchar *text; const gchar *want; } cases[] = {
		{ "{\"api_key\":\"short\"}", "{\"api_key\":\"[redacted]\"}" },
		{ "{\"x\":\"{\\\"password\\\": \\\"p w\\\"}\"}",
		  "{\"x\":\"{\\\"password\\\": \\\"[redacted]\\\"}\"}" },
		{ "{\"client_secret\" : \"a\\\"b\",\"n\":1}",
		  "{\"client_secret\" : \"[redacted]\",\"n\":1}" },
		{ "Authorization: Token abcdef", "Authorization: [redacted]" },
		{ "\"Authorization: Bearer abcdefgh\"", "\"Authorization: [redacted]\"" },
		{ "use " ANTHROPIC " now", "use [redacted] now" },
		{ "ghp_abcdefghijklmnopqrstuvwxyz012345", "[redacted]" },
		{ "glpat-abcdefghij0123456789", "[redacted]" },
		{ "AKIAABCDEFGHIJKLMNOP", "[redacted]" },
		{ JWT, "[redacted]" },
		{ "https://bob:hunter2@example.org/x?key=abc&b=1",
		  "https://[redacted]@example.org/x?key=[redacted]&b=1" },
		{ "MY_API_KEY=abc123 make", "MY_API_KEY=[redacted] make" },
		{ "someone@corp.example.org wrote", "user@example.com wrote" },
		{ "/home/alice/src /Users/Alice/x", "/home/user/src /home/user/x" },
		{ "-----BEGIN RSA PRIVATE KEY-----\\nMIIE\\n-----END RSA PRIVATE KEY-----.",
		  "[redacted]." },
		/* What only looks like one is left alone. */
		{ "{\"input_tokens\":12,\"max_tokens\":4}", "{\"input_tokens\":12,\"max_tokens\":4}" },
		{ "{\"type\":\"token_count\",\"text\":\"a token here\"}",
		  "{\"type\":\"token_count\",\"text\":\"a token here\"}" },
		{ "task-orchestration-of-things-in-general", "task-orchestration-of-things-in-general" },
		{ "/tmp/ai-glib-prompt-abcdefghijklmnop", "/tmp/ai-glib-prompt-abcdefghijklmnop" },
		{ "toolu_01AbCdEfGhIjKlMnOpQrStUv", "toolu_01AbCdEfGhIjKlMnOpQrStUv" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *once = ai_wire_log_redact(cases[i].text, NULL);
		g_autofree gchar *twice = ai_wire_log_redact(once, NULL);

		g_assert_cmpstr(once, ==, cases[i].want);
		/* Cleaning what is clean changes nothing. */
		g_assert_cmpstr(twice, ==, once);
	}
}

/* Strings only the caller knows are secret, and invalid UTF-8. */
static void
test_redact_given(void)
{
	const gchar *secrets[] = { "codename bluebird", "aa/b\"c", "ab", NULL };
	g_autofree gchar *a = ai_wire_log_redact("codename bluebird ab", secrets);
	g_autofree gchar *b = ai_wire_log_redact("{\"q\":\"aa/b\\\"c\"} aa%2Fb%22c", secrets);
	g_autofree gchar *c = ai_wire_log_redact("x\xff" ANTHROPIC "y", NULL);

	/* Too short to be a secret: it would eat the text. */
	g_assert_cmpstr(a, ==, "[redacted] ab");
	g_assert_cmpstr(b, ==, "{\"q\":\"[redacted]\"} [redacted]");
	g_assert_true(g_utf8_validate(c, -1, NULL));
}

/* This machine's user, host and home, whatever they are here. */
static void
test_redact_identity(void)
{
	const gchar *user = g_get_user_name();
	g_autofree gchar *text = g_strdup_printf("%s/x and -%s- and %s", g_get_home_dir(),
	                                         user, g_get_host_name());
	g_autofree gchar *clean = ai_wire_log_redact(text, NULL);

	g_assert_null(strstr(clean, g_get_home_dir()));
	if (strlen(user) >= 3 && strcmp(user, "root") != 0 && strcmp(user, "user") != 0)
		g_assert_nonnull(strstr(clean, "-user-"));
}

/* ── A CLI ────────────────────────────────────────────────────────── */

/* Everything the fake writes that must not reach the file. */
#define LEAKY_CLI \
	"#!/bin/sh\n" \
	"cat > /dev/null\n" \
	"echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":" \
	"\"key " ANTHROPIC " home '\"$HOME\"' env " ENV_SECRET "\"}]}}'\n" \
	"echo '{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"tool_result\"," \
	"\"tool_use_id\":\"t\",\"content\":\"{\\\"refresh_token\\\":\\\"qqq\\\"}\"}]}}'\n" \
	"echo 'login as someone@corp.example.org with " JWT "' >&2\n" \
	"printf 'no newline " CONFIG_SECRET "' >&2\n" \
	"echo '{\"type\":\"result\",\"result\":\"done\",\"session_id\":\"s1\",\"is_error\":false," \
	"\"stop_reason\":\"end_turn\",\"usage\":{\"input_tokens\":1,\"output_tokens\":2}}'\n"

static void
run_leaky(gboolean stream)
{
	g_autofree gchar *cli = write_script("leaky", LEAKY_CLI);
	g_autofree gchar *dir = g_strdup_printf("%s/log-%d", home, stream);
	g_autofree gchar *path = NULL;
	g_autofree gchar *data = NULL;
	g_autofree gchar *mine = NULL;
	g_autoptr(AiWireLog) log = ai_wire_log_new(dir);
	g_autoptr(AiWireRecording) recording = NULL;
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	static const gchar *const planted[] = {
		ENV_SECRET, CONFIG_SECRET, ANTHROPIC, JWT, "qqq", "corp.example.org",
		"hush-hush", "promptsecret", NULL
	};
	Answer answer;
	GStatBuf info;
	guint i;
	AiWireKind kind;
	const gchar *text;

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), home);
	/* One secret in the process's environment, one only this client has. */
	ai_cli_client_set_env(AI_CLI_CLIENT(client), "SOME_SERVICE_TOKEN", CONFIG_SECRET);
	g_object_set(client, "settings", "{\"env\":{\"DB_PASSWORD\":\"hush-hush\"}}", NULL);
	ai_wire_log_attach(log, G_OBJECT(client));
	g_assert_null(ai_wire_log_dup_path(log, G_OBJECT(client)));

	ask(G_OBJECT(client), "my token=promptsecret1 is " ENV_SECRET, stream, &answer);
	g_assert_no_error(answer.error);
	answer_clear(&answer);
	g_assert_true(ai_wire_log_flush(log, 5000));

	path = only_file(dir);
	mine = ai_wire_log_dup_path(log, G_OBJECT(client));
	g_assert_cmpstr(path, ==, mine);
	g_assert_cmpint(g_stat(path, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);
	g_assert_cmpint(g_stat(dir, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0700);

	g_assert_true(g_file_get_contents(path, &data, NULL, NULL));
	for (i = 0; planted[i] != NULL; i++)
		assert_absent(data, planted[i]);
	assert_absent(data, home);

	/* And what is not secret is there, in order, as lines. */
	recording = ai_wire_recording_new_from_file(path, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_wire_recording_get_provider(recording), ==, "claude-code");
	g_assert_cmpuint(ai_wire_recording_get_n_exchanges(recording), ==, 1);
	g_assert_true(ai_wire_recording_get_record(recording, 0, &kind, NULL, NULL, &text));
	g_assert_cmpint(kind, ==, AI_WIRE_SPAWN);
	g_assert_true(g_str_has_prefix(text, "leaky --print"));
	g_assert_cmpuint(count_kind(recording, AI_WIRE_STDOUT), ==, 3);
	g_assert_cmpuint(count_kind(recording, AI_WIRE_STDERR), ==, 2);
	g_assert_cmpuint(count_kind(recording, AI_WIRE_STDIN_EOF), ==, 1);
	g_assert_cmpuint(count_kind(recording, AI_WIRE_EXIT), ==, 1);
	g_assert_cmpuint(count_kind(recording, AI_WIRE_STDIN), >=, 1);
}

static void
test_cli_stream(void)
{
	run_leaky(TRUE);
}

static void
test_cli_chat(void)
{
	run_leaky(FALSE);
}

/* ── HTTP ─────────────────────────────────────────────────────────── */

static void
run_http(gboolean stream)
{
	g_autofree gchar *dir = g_strdup_printf("%s/http-%d", home, stream);
	g_autofree gchar *path = NULL;
	g_autofree gchar *data = NULL;
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(AiClaudeClient) client = NULL;
	g_autoptr(AiWireLog) log = ai_wire_log_new(dir);
	g_autoptr(AiWireRecording) recording = NULL;
	g_autoptr(GError) error = NULL;
	TServer *server = tserver_new();
	Answer answer;
	guint i;
	gboolean request = FALSE;

	ai_config_set_api_key(config, AI_PROVIDER_CLAUDE, CONFIG_SECRET);
	ai_config_set_base_url(config, AI_PROVIDER_CLAUDE, server->base_url);
	client = ai_claude_client_new_with_config(config);
	/* A server that says the key back, in the middle of a cut stream. */
	tserver_set_response_full(server, 200, stream ? "text/event-stream" : "application/json",
		stream ? "event: message_start\ndata: {\"type\":\"message_start\",\"message\":"
		         "{\"id\":\"" CONFIG_SECRET "\"}}\n\nevent: mess"
		       : "{\"id\":\"m\",\"content\":[{\"type\":\"text\",\"text\":\"" CONFIG_SECRET
		         "\"}],\"stop_reason\":\"end_turn\"}");
	ai_wire_log_attach(log, G_OBJECT(client));
	ask(G_OBJECT(client), "hi " CONFIG_SECRET, stream, &answer);
	g_assert_true((answer.error != NULL) == stream);
	answer_clear(&answer);
	g_assert_true(ai_wire_log_flush(log, 5000));

	path = only_file(dir);
	g_assert_true(g_file_get_contents(path, &data, NULL, NULL));
	assert_absent(data, CONFIG_SECRET);
	assert_absent(data, "127.0.0.1");

	recording = ai_wire_recording_new_from_file(path, &error);
	g_assert_no_error(error);
	for (i = 0; i < ai_wire_recording_get_n_records(recording); i++)
	{
		AiWireKind kind;

		ai_wire_recording_get_record(recording, i, &kind, NULL, NULL, NULL);
		if (kind != AI_WIRE_REQUEST)
			continue;
		request = TRUE;
		g_assert_cmpstr(ai_wire_recording_get_record_field(recording, i, "path"), ==,
		                "/v1/messages");
	}
	g_assert_true(request);
	g_assert_cmpuint(count_kind(recording, AI_WIRE_RESPONSE), ==, 1);
	g_assert_cmpuint(count_kind(recording, AI_WIRE_END), ==, 1);
	if (stream)
	{
		guint last = ai_wire_recording_get_n_records(recording) - 2;

		/* The stream stopped inside a line, and the recording says so. */
		g_assert_cmpstr(ai_wire_recording_get_record_field(recording, last, "text"), ==,
		                "event: mess");
		g_assert_cmpint(ai_wire_recording_get_record_number(recording, last, "partial", 0),
		                ==, 1);
	}
	tserver_free(server);
}

static void
test_http_stream(void)
{
	run_http(TRUE);
}

static void
test_http_chat(void)
{
	run_http(FALSE);
}

/*
 * A key that comes as lines, on stdin and on stderr, and a secret that lies
 * across the place a long text is cut at once other secrets in it have made
 * it shorter.
 */
static void
test_cli_lines(void)
{
	g_autofree gchar *cli = write_script("lines",
		"#!/bin/bash\ncat > /dev/null\n"
		"printf -- '-----BEGIN OPENSSH PRIVATE KEY-----\\nstderrkeyline1\\n-----END OPENSSH PRIVATE KEY-----\\nafter\\n' >&2\n"
		"for ((i = 0; i < 2000; i++)); do printf '%s ' \"$SOME_SERVICE_TOKEN\"; done\n"
		"printf '%0*d' $((256 * 1024 + 4096 - 2000 * (${#SOME_SERVICE_TOKEN} + 1) - 10)) 0\n"
		"printf '%s\\n' \"$SOME_SERVICE_TOKEN\"\n");
	g_autofree gchar *dir = g_build_filename(home, "lines-log", NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *data = NULL;
	g_autofree gchar *half = g_strndup(CONFIG_SECRET, 10);
	g_autoptr(AiWireLog) log = ai_wire_log_new(dir);
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	Answer answer;

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_cli_client_set_env(AI_CLI_CLIENT(client), "SOME_SERVICE_TOKEN", CONFIG_SECRET);
	ai_wire_log_attach(log, G_OBJECT(client));
	ask(G_OBJECT(client),
	    "use this:\n-----BEGIN RSA PRIVATE KEY-----\nstdinkeyline1\nstdinkeyline2\n"
	    "-----END RSA PRIVATE KEY-----\nand go on", FALSE, &answer);
	answer_clear(&answer);
	g_assert_true(ai_wire_log_flush(log, 10000));

	path = only_file(dir);
	g_assert_true(g_file_get_contents(path, &data, NULL, NULL));
	assert_absent(data, "stdinkeyline");
	assert_absent(data, "stderrkeyline");
	g_assert_nonnull(strstr(data, "and go on"));
	g_assert_nonnull(strstr(data, "after"));
	if (strstr(data, half) != NULL)
		g_error("the recording holds the first half of a secret");
}

/* ── Bounds ───────────────────────────────────────────────────────── */

static void
test_bounded(void)
{
	g_autofree gchar *cli = write_script("chatty",
		"#!/bin/sh\ncat > /dev/null\n"
		"i=0; while [ $i -lt 400 ]; do echo \"{\\\"type\\\":\\\"x\\\",\\\"n\\\":$i}\"; i=$((i+1)); done\n");
	g_autofree gchar *dir = g_build_filename(home, "bounded", NULL);
	g_autofree gchar *path = NULL;
	g_autoptr(AiWireLog) log = ai_wire_log_new(dir);
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	g_autoptr(AiGrokBuildClient) other = ai_grok_build_client_new();
	g_autoptr(AiWireRecording) recording = NULL;
	Answer answer;
	GStatBuf info;
	AiWireKind kind;

	g_object_set(log, "max-bytes", (gint64)4096, "max-files", 1, NULL);
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(other), cli);
	ai_wire_log_attach(log, G_OBJECT(client));
	ask(G_OBJECT(client), "hi", TRUE, &answer);
	answer_clear(&answer);
	g_assert_true(ai_wire_log_flush(log, 5000));

	path = only_file(dir);
	g_assert_cmpint(g_stat(path, &info), ==, 0);
	g_assert_cmpint(info.st_size, <, 4096 + 128);
	recording = ai_wire_recording_new_from_file(path, NULL);
	g_assert_nonnull(recording);
	g_assert_true(ai_wire_recording_get_record(recording,
		ai_wire_recording_get_n_records(recording) - 1, &kind, NULL, NULL, NULL));
	g_assert_cmpint(kind, ==, AI_WIRE_DROPPED);

	/* The directory is full: the next client is answered, not recorded. */
	ai_wire_log_attach(log, G_OBJECT(other));
	ask(G_OBJECT(other), "hi", TRUE, &answer);
	answer_clear(&answer);
	g_assert_true(ai_wire_log_flush(log, 5000));
	g_free(path);
	path = only_file(dir);
}

/* A file that is there already, or a link in its place, is left alone. */
static void
test_never_overwrites(void)
{
	g_autofree gchar *cli = write_script("quiet", "#!/bin/sh\ncat > /dev/null\n");
	g_autofree gchar *target = g_build_filename(home, "target", NULL);
	g_autofree gchar *link_path = g_build_filename(home, "link.jsonl", NULL);
	g_autofree gchar *data = NULL;
	g_autoptr(AiWireLog) log = ai_wire_log_new_for_file(link_path);
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	Answer answer;

	g_assert_true(g_file_set_contents(target, "mine", -1, NULL));
	g_assert_cmpint(symlink(target, link_path), ==, 0);
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_wire_log_attach(log, G_OBJECT(client));
	ask(G_OBJECT(client), "hi", TRUE, &answer);
	answer_clear(&answer);
	g_assert_true(ai_wire_log_flush(log, 5000));
	g_assert_true(g_file_get_contents(target, &data, NULL, NULL));
	g_assert_cmpstr(data, ==, "mine");
}

/* ── Off ──────────────────────────────────────────────────────────── */

/* With nothing asked for, nothing is attached, made or written. */
static void
test_off_by_default(void)
{
	g_autofree gchar *cli = write_script("plain", "#!/bin/sh\ncat > /dev/null\n");
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	Answer answer;

	g_assert_null(ai_wire_log_get_default());
	g_assert_null(ai_trace_get_default());
	g_assert_cmpint(ai_wire_state(), ==, 0);
	g_assert_cmpint(ai_wire_clock(), ==, 0);
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ask(G_OBJECT(client), "hi", TRUE, &answer);
	answer_clear(&answer);
	g_assert_null(g_object_get_qdata(G_OBJECT(client),
	                                 g_quark_from_static_string("ai-wire-recorder")));
}

/* The variable alone is enough. */
static void
test_environment(void)
{
	g_autofree gchar *dir = g_build_filename(home, "from-env", NULL);
	g_autofree gchar *path = NULL;

	if (g_test_subprocess())
	{
		g_autofree gchar *cli = write_script("env-cli", "#!/bin/sh\ncat > /dev/null\n");
		g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
		Answer answer;

		g_assert_nonnull(ai_wire_log_get_default());
		ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
		ask(G_OBJECT(client), "hi", TRUE, &answer);
		answer_clear(&answer);
		/* No flush: what is queued is written as the process exits. */
		return;
	}

	g_setenv("AI_GLIB_WIRE_LOG", dir, TRUE);
	g_test_trap_subprocess(NULL, 20 * G_USEC_PER_SEC, G_TEST_SUBPROCESS_DEFAULT);
	g_unsetenv("AI_GLIB_WIRE_LOG");
	g_test_trap_assert_passed();
	path = only_file(dir);
	g_assert_nonnull(path);
}

/* ── Sanitising a file ────────────────────────────────────────────── */

static void
test_sanitize(void)
{
	g_autofree gchar *path = g_build_filename(home, "dirty.jsonl", NULL);
	g_autofree gchar *data = NULL;
	g_autoptr(AiWireRecording) recording = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *secrets[] = { "project nightjar", NULL };
	GStatBuf info;

	g_assert_true(g_file_set_contents(path,
		"{\"wire\":1,\"provider\":\"claude\",\"settings\":{\"api-key\":\"zz\"}}\n"
		"{\"n\":1,\"t\":0,\"kind\":\"spawn\",\"argv\":[\"x\",\"" ANTHROPIC "\"]}\n"
		"{\"n\":1,\"t\":1,\"kind\":\"stdout\",\"text\":\"about project nightjar\"}\n"
		"{\"n\":1,\"t\":2,\"kind\":\"stdout\",\"text\":\"nothing here\"}\n", -1, NULL));
	recording = ai_wire_recording_new_from_file(path, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_wire_recording_sanitize(recording, secrets), ==, 3);
	g_assert_cmpuint(ai_wire_recording_sanitize(recording, secrets), ==, 0);
	g_assert_true(ai_wire_recording_save(recording, path, &error));
	g_assert_true(g_file_get_contents(path, &data, NULL, NULL));
	assert_absent(data, "zz");
	assert_absent(data, ANTHROPIC);
	assert_absent(data, "nightjar");
	g_assert_nonnull(strstr(data, "nothing here"));
	g_assert_cmpint(g_stat(path, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);
}

int
main(int argc, char *argv[])
{
	gboolean child = g_getenv("AI_WIRE_LOG_TEST_HOME") != NULL;
	gint status;

	/* The child of test_environment() shares its parent's sandbox. */
	home = child ? g_strdup(g_getenv("AI_WIRE_LOG_TEST_HOME"))
	             : g_dir_make_tmp("ai-wire-log-XXXXXX", NULL);
	g_assert_nonnull(home);
	g_setenv("AI_WIRE_LOG_TEST_HOME", home, TRUE);
	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_setenv("DEPLOY_SECRET", ENV_SECRET, TRUE);
	if (!child)
		g_unsetenv("AI_GLIB_WIRE_LOG");
	g_unsetenv("AI_GLIB_TRACE");
	g_test_init(&argc, &argv, NULL);

	/* First, while nothing has been turned on. */
	g_test_add_func("/wire-log/off-by-default", test_off_by_default);
	g_test_add_func("/wire-log/environment", test_environment);
	g_test_add_func("/wire-log/redact/shapes", test_redact);
	g_test_add_func("/wire-log/redact/given", test_redact_given);
	g_test_add_func("/wire-log/redact/identity", test_redact_identity);
	g_test_add_func("/wire-log/planted/cli-stream", test_cli_stream);
	g_test_add_func("/wire-log/planted/cli-chat", test_cli_chat);
	g_test_add_func("/wire-log/planted/cli-lines", test_cli_lines);
	g_test_add_func("/wire-log/planted/http-stream", test_http_stream);
	g_test_add_func("/wire-log/planted/http-chat", test_http_chat);
	g_test_add_func("/wire-log/bounded", test_bounded);
	g_test_add_func("/wire-log/never-overwrites", test_never_overwrites);
	g_test_add_func("/wire-log/sanitize", test_sanitize);

	status = g_test_run();
	if (!child)
	{
		g_autofree gchar *quoted = g_shell_quote(home);
		g_autofree gchar *command = g_strdup_printf("rm -rf -- %s", quoted);

		if (system(command) != 0)
			g_printerr("could not remove %s\n", home);
	}
	g_free(home);

	return status;
}
