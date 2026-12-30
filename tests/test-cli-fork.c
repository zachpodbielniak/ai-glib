/*
 * test-cli-fork.c - Resuming a CLI session as a copy (fork-session)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * #AiCliClient:fork-session moved from two subclasses to the base in
 * 0.17.0, with a class datum saying which CLIs can fork at all.  Three
 * things are checked here:
 *
 *   - argv: every CLI class, with the property on and off.  A class that
 *     cannot fork never passes a fork flag; claude-code passes
 *     --fork-session only beside --resume or --continue, opencode --fork
 *     only beside --session or --continue.
 *
 *   - the one-shot: a fake CLI reports a new session id.  After a turn
 *     that succeeds the client holds the new id and fork-session is off
 *     (and said so); after one that fails it holds the original id and
 *     fork-session is still on.  Every way a turn is run -- the
 *     synchronous pipeline, the provider's chat_async, the streamed run --
 *     for both classes that can fork.
 *
 *   - the refusal: setting it on a class that cannot fork warns and
 *     leaves it off.
 *
 * The one-shot cases and the claude-code/opencode argv cases reach the
 * property by name only, which 0.16 also had on those two classes, so
 * they build against the old library too: that is how they are shown
 * failing there.  The rest needs the 0.17 API and is compiled out
 * without it (AI_TYPE_CLI_FORK_SUPPORT).
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include "ai-glib.h"

#define PARENT_ID "11111111-1111-4111-8111-111111111111"
#define FORKED_ID "22222222-2222-4222-8222-222222222222"

/* By name, so the same calls work against 0.16's subclass properties. */
static void
set_fork(AiCliClient *client, gboolean value)
{
	g_object_set(client, "fork-session", value, NULL);
}

static gboolean
get_fork(AiCliClient *client)
{
	gboolean value = FALSE;

	g_object_get(client, "fork-session", &value, NULL);
	return value;
}

/* ------------------------------------------------------------------ */
/* The classes                                                         */
/* ------------------------------------------------------------------ */

typedef AiCliClient *(*ClientNew)(void);

static AiCliClient *new_claude_code(void) { return AI_CLI_CLIENT(ai_claude_code_client_new()); }
static AiCliClient *new_opencode(void) { return AI_CLI_CLIENT(ai_opencode_client_new()); }

#ifdef AI_TYPE_CLI_FORK_SUPPORT
static AiCliClient *new_claude_tmux(void) { return AI_CLI_CLIENT(ai_claude_tmux_client_new()); }
static AiCliClient *new_codex(void) { return AI_CLI_CLIENT(ai_codex_cli_client_new()); }
static AiCliClient *new_cursor(void) { return AI_CLI_CLIENT(ai_cursor_client_new()); }
static AiCliClient *new_grok_build(void) { return AI_CLI_CLIENT(ai_grok_build_client_new()); }
static AiCliClient *new_antigravity(void) { return AI_CLI_CLIENT(ai_antigravity_client_new()); }
static AiCliClient *new_acp(void) { return AI_CLI_CLIENT(ai_acp_client_new()); }

typedef struct
{
	const gchar      *name;
	ClientNew         make;
	AiCliForkSupport  support;
} ForkClass;

/* Every AiCliClient subclass in ai-glib, and what it answers. */
static const ForkClass fork_classes[] = {
	{ "claude-code", new_claude_code, AI_CLI_FORK_SUPPORT_AT_END },
	{ "opencode", new_opencode, AI_CLI_FORK_SUPPORT_AT_END },
	{ "claude-tmux", new_claude_tmux, AI_CLI_FORK_SUPPORT_NONE },
	{ "codex", new_codex, AI_CLI_FORK_SUPPORT_NONE },
	{ "cursor", new_cursor, AI_CLI_FORK_SUPPORT_NONE },
	{ "grok-build", new_grok_build, AI_CLI_FORK_SUPPORT_NONE },
	{ "antigravity", new_antigravity, AI_CLI_FORK_SUPPORT_NONE },
	{ "acp", new_acp, AI_CLI_FORK_SUPPORT_NONE }
};
#endif

/* ------------------------------------------------------------------ */
/* argv                                                                */
/* ------------------------------------------------------------------ */

static gchar **
build_argv_for(AiCliClient *client, gboolean streaming)
{
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiMessage) message = ai_message_new_user("hi");
	GList messages = { message, NULL, NULL };

	g_assert_nonnull(klass->build_argv);
	return klass->build_argv(client, &messages, NULL, 64, streaming);
}

static gint
argv_index_of(gchar **argv, const gchar *arg)
{
	gint i;

	/* "--flag=value" is that flag too. */
	for (i = 0; argv != NULL && argv[i] != NULL; i++)
	{
		if (g_str_has_prefix(argv[i], arg) &&
		    (argv[i][strlen(arg)] == '\0' || argv[i][strlen(arg)] == '='))
			return i;
	}
	return -1;
}

/* Any argument at all that spells a fork, in any CLI's dialect. */
static gboolean
argv_has_fork_flag(gchar **argv)
{
	gint i;

	for (i = 0; argv != NULL && argv[i] != NULL; i++)
	{
		if (g_str_has_prefix(argv[i], "--fork"))
			return TRUE;
	}
	return FALSE;
}

static void
on_fork_notify(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	guint *counter = user_data;

	(void)object;
	(void)pspec;
	(*counter)++;
}

#ifdef AI_TYPE_CLI_FORK_SUPPORT
/* The class datum, read through the API and straight off the class. */
static void
test_class_declares(gconstpointer data)
{
	const ForkClass *fc = data;
	g_autoptr(AiCliClient) client = fc->make();

	g_assert_cmpint(AI_CLI_CLIENT_GET_CLASS(client)->fork_support, ==,
	                fc->support);
	g_assert_cmpint(ai_cli_client_supports_fork(client), ==,
	                fc->support != AI_CLI_FORK_SUPPORT_NONE);
	g_assert_false(ai_cli_client_get_fork_session(client));
}

/*
 * A class that cannot fork refuses the property, and never passes a fork
 * flag -- with a session to resume, streamed or not.  claude-tmux has no
 * build_argv (it drives the TUI through chat_sync); its refusal is
 * checked, and there is no argv to read.
 */
static void
test_none_class(gconstpointer data)
{
	const ForkClass *fc = data;
	g_autoptr(AiCliClient) client = fc->make();
	g_autofree gchar *pattern = NULL;
	gboolean value = TRUE;

	pattern = g_strdup_printf("%s cannot fork a session*",
	                          G_OBJECT_TYPE_NAME(client));

	g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, pattern);
	g_object_set(client, "fork-session", TRUE, NULL);
	g_test_assert_expected_messages();
	g_object_get(client, "fork-session", &value, NULL);
	g_assert_false(value);

	g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, pattern);
	ai_cli_client_set_fork_session(client, TRUE);
	g_test_assert_expected_messages();
	g_assert_false(ai_cli_client_get_fork_session(client));

	/* FALSE is always accepted, silently: callers clear it generically. */
	ai_cli_client_set_fork_session(client, FALSE);
	g_object_set(client, "fork-session", FALSE, NULL);

	if (AI_CLI_CLIENT_GET_CLASS(client)->build_argv == NULL)
		return;

	ai_cli_client_set_session_id(client, PARENT_ID);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_false(argv_has_fork_flag(argv));
	}
	{
		g_auto(GStrv) argv = build_argv_for(client, TRUE);
		g_assert_false(argv_has_fork_flag(argv));
	}
}

/* Setting it on a class that can fork notifies once, and only on change. */
static void
test_notify(void)
{
	g_autoptr(AiCliClient) client = new_claude_code();
	guint notifies = 0;

	g_signal_connect(client, "notify::fork-session",
	                 G_CALLBACK(on_fork_notify), &notifies);

	ai_cli_client_set_fork_session(client, TRUE);
	g_assert_cmpuint(notifies, ==, 1);
	ai_cli_client_set_fork_session(client, TRUE);
	g_assert_cmpuint(notifies, ==, 1);
	g_object_set(client, "fork-session", FALSE, NULL);
	g_assert_cmpuint(notifies, ==, 2);
	ai_cli_client_set_fork_session(client, FALSE);
	g_assert_cmpuint(notifies, ==, 2);
}
#endif

/*
 * claude-code: --fork-session immediately after --resume <id> or
 * --continue, and nowhere else -- not on a fresh session, not when
 * persistence is off (which drops --resume), not when the property is off.
 */
static void
test_argv_claude_code(void)
{
	g_autoptr(AiCliClient) client = new_claude_code();
	gint at;

	/* Off, resuming: no flag. */
	ai_cli_client_set_session_id(client, PARENT_ID);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_cmpint(argv_index_of(argv, "--resume"), >, 0);
		g_assert_false(argv_has_fork_flag(argv));
	}

	/* On, resuming: right after the id, streamed or not. */
	set_fork(client, TRUE);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		at = argv_index_of(argv, "--resume");
		g_assert_cmpint(at, >, 0);
		g_assert_cmpstr(argv[at], ==, "--resume=" PARENT_ID);
		g_assert_cmpstr(argv[at + 1], ==, "--fork-session");
	}
	{
		g_auto(GStrv) argv = build_argv_for(client, TRUE);
		at = argv_index_of(argv, "--resume");
		g_assert_cmpint(at, >, 0);
		g_assert_cmpstr(argv[at + 1], ==, "--fork-session");
	}

	/* On, persistence off: no --resume, so nothing to fork. */
	ai_cli_client_set_session_persistence(client, FALSE);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_cmpint(argv_index_of(argv, "--resume"), ==, -1);
		g_assert_false(argv_has_fork_flag(argv));
	}
	ai_cli_client_set_session_persistence(client, TRUE);

	/* On, fresh session: nothing to fork. */
	ai_cli_client_set_session_id(client, NULL);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_false(argv_has_fork_flag(argv));
	}

	/* On, --continue: right after it. */
	g_object_set(client, "continue-session", TRUE, NULL);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		at = argv_index_of(argv, "--continue");
		g_assert_cmpint(at, >, 0);
		g_assert_cmpstr(argv[at + 1], ==, "--fork-session");
	}

	/* Off, --continue: no flag. */
	set_fork(client, FALSE);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_cmpint(argv_index_of(argv, "--continue"), >, 0);
		g_assert_false(argv_has_fork_flag(argv));
	}
}

/* opencode: --fork beside --session or --continue, never on its own. */
static void
test_argv_opencode(void)
{
	g_autoptr(AiCliClient) client = new_opencode();

	ai_cli_client_set_session_id(client, PARENT_ID);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_cmpint(argv_index_of(argv, "--session"), >, 0);
		g_assert_false(argv_has_fork_flag(argv));
	}

	set_fork(client, TRUE);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_cmpint(argv_index_of(argv, "--session"), >, 0);
		g_assert_cmpint(argv_index_of(argv, "--fork"), >, 0);
	}
	{
		g_auto(GStrv) argv = build_argv_for(client, TRUE);
		g_assert_cmpint(argv_index_of(argv, "--fork"), >, 0);
	}

	ai_cli_client_set_session_id(client, NULL);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_false(argv_has_fork_flag(argv));
	}

	g_object_set(client, "continue-session", TRUE, NULL);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_cmpint(argv_index_of(argv, "--continue"), >, 0);
		g_assert_cmpint(argv_index_of(argv, "--fork"), >, 0);
	}

	set_fork(client, FALSE);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		g_assert_false(argv_has_fork_flag(argv));
	}
}

/* ------------------------------------------------------------------ */
/* The one-shot, against a fake CLI                                    */
/* ------------------------------------------------------------------ */

/*
 * The fake records its argv, reads one line of its stdin (enough for a
 * prompt; it never waits for EOF), prints $d/stdout and exits with
 * $d/exit.  What it prints is what a fork looks like from the outside:
 * the CLI's lines carry the *new* session id.
 */
#define FAKE_CLI                                                    \
	"#!/bin/sh\n"                                                   \
	"d='%s'\n"                                                      \
	"printf '%%s\\n' \"$@\" > \"$d/argv\"\n"                        \
	"IFS= read -r first || true\n"                                  \
	"cat \"$d/stdout\"\n"                                           \
	"exit $(cat \"$d/exit\")\n"

/* claude-code, --output-format json (sync and chat_async). */
#define CC_JSON_OK                                                  \
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false," \
	"\"result\":\"forked\",\"session_id\":\"" FORKED_ID "\"}\n"
#define CC_JSON_FAIL                                                \
	"{\"type\":\"result\",\"subtype\":\"error_during_execution\","  \
	"\"is_error\":true,\"result\":\"boom\","                         \
	"\"session_id\":\"" FORKED_ID "\"}\n"

/* claude-code, --output-format stream-json: the id comes first, on init. */
#define CC_STREAM_INIT                                              \
	"{\"type\":\"system\",\"subtype\":\"init\","                    \
	"\"session_id\":\"" FORKED_ID "\"}\n"
#define CC_STREAM_OK CC_STREAM_INIT                                 \
	"{\"type\":\"assistant\",\"message\":{\"content\":"             \
	"[{\"type\":\"text\",\"text\":\"forked\"}]}}\n"                  \
	CC_JSON_OK
#define CC_STREAM_FAIL CC_STREAM_INIT CC_JSON_FAIL

/* opencode, --format json: every event carries sessionID. */
#define OC_OK                                                       \
	"{\"type\":\"text\",\"sessionID\":\"" FORKED_ID "\","           \
	"\"part\":{\"text\":\"forked\"}}\n"
#define OC_FAIL OC_OK                                               \
	"{\"type\":\"error\",\"sessionID\":\"" FORKED_ID "\","          \
	"\"error\":{\"name\":\"UnknownError\","                          \
	"\"data\":{\"message\":\"boom\"}}}\n"

typedef enum
{
	RUN_SYNC,
	RUN_CHAT,
	RUN_STREAM
} RunMode;

typedef struct
{
	const gchar *path;
	ClientNew    make;
	const gchar *fork_flag;
	RunMode      mode;
	gboolean     succeeds;
	const gchar *stdout_text;
	gint         exit_status;
} OneShot;

static const OneShot one_shots[] = {
	{ "/cli-fork/one-shot/claude-code/sync/ok", new_claude_code,
	  "--fork-session", RUN_SYNC, TRUE, CC_JSON_OK, 0 },
	{ "/cli-fork/one-shot/claude-code/sync/fail", new_claude_code,
	  "--fork-session", RUN_SYNC, FALSE, CC_JSON_FAIL, 1 },
	{ "/cli-fork/one-shot/claude-code/chat/ok", new_claude_code,
	  "--fork-session", RUN_CHAT, TRUE, CC_JSON_OK, 0 },
	{ "/cli-fork/one-shot/claude-code/chat/fail", new_claude_code,
	  "--fork-session", RUN_CHAT, FALSE, CC_JSON_FAIL, 1 },
	{ "/cli-fork/one-shot/claude-code/stream/ok", new_claude_code,
	  "--fork-session", RUN_STREAM, TRUE, CC_STREAM_OK, 0 },
	{ "/cli-fork/one-shot/claude-code/stream/fail", new_claude_code,
	  "--fork-session", RUN_STREAM, FALSE, CC_STREAM_FAIL, 1 },
	{ "/cli-fork/one-shot/opencode/sync/ok", new_opencode,
	  "--fork", RUN_SYNC, TRUE, OC_OK, 0 },
	{ "/cli-fork/one-shot/opencode/sync/fail", new_opencode,
	  "--fork", RUN_SYNC, FALSE, OC_FAIL, 1 },
	{ "/cli-fork/one-shot/opencode/chat/ok", new_opencode,
	  "--fork", RUN_CHAT, TRUE, OC_OK, 0 },
	{ "/cli-fork/one-shot/opencode/chat/fail", new_opencode,
	  "--fork", RUN_CHAT, FALSE, OC_FAIL, 1 },
	{ "/cli-fork/one-shot/opencode/stream/ok", new_opencode,
	  "--fork", RUN_STREAM, TRUE, OC_OK, 0 },
	{ "/cli-fork/one-shot/opencode/stream/fail", new_opencode,
	  "--fork", RUN_STREAM, FALSE, OC_FAIL, 1 }
};

typedef struct
{
	gboolean    done;
	AiResponse *response;
	GError     *error;

	/* What the caller's callback saw: the turn must be settled by then. */
	gchar      *session_at_callback;
	gboolean    fork_at_callback;
} Result;

static void
result_note_callback(Result *result, GObject *source)
{
	result->session_at_callback =
		g_strdup(ai_cli_client_get_session_id(AI_CLI_CLIENT(source)));
	result->fork_at_callback = get_fork(AI_CLI_CLIENT(source));
	result->done = TRUE;
}

static void
on_chat(GObject *source, GAsyncResult *res, gpointer user_data)
{
	Result *result = user_data;

	result->response = ai_provider_chat_finish(AI_PROVIDER(source), res,
	                                           &result->error);
	result_note_callback(result, source);
}

static void
on_stream(GObject *source, GAsyncResult *res, gpointer user_data)
{
	Result *result = user_data;

	result->response = ai_streamable_chat_stream_finish(
		AI_STREAMABLE(source), res, &result->error);
	result_note_callback(result, source);
}

static gboolean
on_deadline(gpointer user_data)
{
	gboolean *expired = user_data;

	*expired = TRUE;
	return G_SOURCE_REMOVE;
}

static void
write_file(const gchar *dir, const gchar *name, const gchar *contents)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents(path, contents, -1, &error);
	g_assert_no_error(error);
}

static gboolean
turn_succeeded(const Result *result)
{
	return result->response != NULL &&
	       ai_response_get_stop_reason(result->response) !=
	           AI_STOP_REASON_ERROR;
}

static void
test_one_shot(gconstpointer data)
{
	const OneShot *os = data;
	g_autofree gchar *dir = g_dir_make_tmp("ai-cli-fork-XXXXXX", NULL);
	g_autofree gchar *cli = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *exit_text = NULL;
	g_autofree gchar *argv_path = NULL;
	g_autofree gchar *argv_text = NULL;
	g_autoptr(AiCliClient) client = os->make();
	g_autoptr(AiMessage) message = ai_message_new_user("branch off");
	GList messages = { message, NULL, NULL };
	Result result = { FALSE, NULL, NULL, NULL, FALSE };
	guint notifies = 0;
	gboolean expired = FALSE;
	guint deadline;

	g_assert_nonnull(dir);
	cli = g_build_filename(dir, "cli", NULL);
	script = g_strdup_printf(FAKE_CLI, dir);
	write_file(dir, "cli", script);
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	write_file(dir, "stdout", os->stdout_text);
	exit_text = g_strdup_printf("%d\n", os->exit_status);
	write_file(dir, "exit", exit_text);

	ai_cli_client_set_executable_path(client, cli);
	ai_cli_client_set_working_directory(client, dir);
	ai_cli_client_set_process_timeout_ms(client, 20000);
	ai_cli_client_set_session_persistence(client, TRUE);
	ai_cli_client_set_session_id(client, PARENT_ID);
	set_fork(client, TRUE);
	g_signal_connect(client, "notify::fork-session",
	                 G_CALLBACK(on_fork_notify), &notifies);

	deadline = g_timeout_add(30000, on_deadline, &expired);
	switch (os->mode)
	{
		case RUN_SYNC:
			result.response = ai_cli_client_chat_sync(client, &messages,
			                                          NULL, &result.error);
			result_note_callback(&result, G_OBJECT(client));
			break;
		case RUN_CHAT:
			ai_provider_chat_async(AI_PROVIDER(client), &messages, NULL, 64,
			                       NULL, NULL, on_chat, &result);
			break;
		case RUN_STREAM:
			ai_streamable_chat_stream_async(AI_STREAMABLE(client), &messages,
			                                NULL, 64, NULL, NULL, on_stream,
			                                &result);
			break;
	}
	while (!result.done && !expired)
		g_main_context_iteration(NULL, TRUE);
	if (!expired)
		g_source_remove(deadline);
	g_assert_false(expired);

	/* The fork was asked for: the turn passed the flag. */
	argv_path = g_build_filename(dir, "argv", NULL);
	g_assert_true(g_file_get_contents(argv_path, &argv_text, NULL, NULL));
	g_assert_nonnull(strstr(argv_text, PARENT_ID "\n"));
	g_assert_nonnull(strstr(argv_text, os->fork_flag));

	g_test_message("%s: %s", os->path,
	               result.error != NULL ? result.error->message
	                                    : "(no error)");

	if (os->succeeds)
	{
		g_assert_no_error(result.error);
		g_assert_true(turn_succeeded(&result));
		/* The copy's id, as the CLI reported it, and the fork spent. */
		g_assert_cmpstr(ai_cli_client_get_session_id(client), ==,
		                FORKED_ID);
		g_assert_false(get_fork(client));
		g_assert_cmpuint(notifies, ==, 1);
		g_assert_cmpstr(result.session_at_callback, ==, FORKED_ID);
		g_assert_false(result.fork_at_callback);
	}
	else
	{
		g_assert_false(turn_succeeded(&result));
		/* Both as they were: the same fork can be tried again. */
		g_assert_cmpstr(ai_cli_client_get_session_id(client), ==,
		                PARENT_ID);
		g_assert_true(get_fork(client));
		g_assert_cmpuint(notifies, ==, 0);
		g_assert_cmpstr(result.session_at_callback, ==, PARENT_ID);
		g_assert_true(result.fork_at_callback);
	}

	g_clear_object(&result.response);
	g_clear_error(&result.error);
	g_free(result.session_at_callback);

	{
		const gchar *names[] = { "cli", "stdout", "exit", "argv", NULL };
		guint i;

		for (i = 0; names[i] != NULL; i++)
		{
			g_autofree gchar *path = g_build_filename(dir, names[i], NULL);
			g_unlink(path);
		}
		g_rmdir(dir);
	}
}

/*
 * The turn after a successful fork continues the copy: it resumes the new
 * id and does not fork again.
 */
static void
test_after_the_fork(void)
{
	g_autoptr(AiCliClient) client = new_claude_code();

	ai_cli_client_set_session_id(client, FORKED_ID);
	set_fork(client, FALSE);
	{
		g_auto(GStrv) argv = build_argv_for(client, FALSE);
		gint at = argv_index_of(argv, "--resume");

		g_assert_cmpint(at, >, 0);
		g_assert_cmpstr(argv[at], ==, "--resume=" FORKED_ID);
		g_assert_false(argv_has_fork_flag(argv));
	}
}

gint
main(
	gint   argc,
	gchar *argv[]
){
	guint i;

	g_test_init(&argc, &argv, NULL);

#ifdef AI_TYPE_CLI_FORK_SUPPORT
	for (i = 0; i < G_N_ELEMENTS(fork_classes); i++)
	{
		g_autofree gchar *path = NULL;

		path = g_strdup_printf("/cli-fork/class/%s", fork_classes[i].name);
		g_test_add_data_func(path, &fork_classes[i], test_class_declares);

		if (fork_classes[i].support == AI_CLI_FORK_SUPPORT_NONE)
		{
			g_autofree gchar *none = NULL;

			none = g_strdup_printf("/cli-fork/none/%s",
			                       fork_classes[i].name);
			g_test_add_data_func(none, &fork_classes[i], test_none_class);
		}
	}

	g_test_add_func("/cli-fork/notify", test_notify);
#endif
	g_test_add_func("/cli-fork/argv/claude-code", test_argv_claude_code);
	g_test_add_func("/cli-fork/argv/opencode", test_argv_opencode);
	g_test_add_func("/cli-fork/argv/after-the-fork", test_after_the_fork);

	for (i = 0; i < G_N_ELEMENTS(one_shots); i++)
		g_test_add_data_func(one_shots[i].path, &one_shots[i], test_one_shot);

	return g_test_run();
}
