/*
 * test-claude-code-client.c - Unit tests for AiClaudeCodeClient
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <glib.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <locale.h>
#include <string.h>
#include <unistd.h>

#include "providers/ai-claude-code-client.h"
#include "providers/ai-claude-code-client-internal.h"
#include "core/ai-session-limit.h"
#include "core/ai-provider.h"
#include "core/ai-streamable.h"
#include "core/ai-config.h"
#include "model/ai-message.h"
#include "core/ai-error.h"
#include "model/ai-response.h"
#include "model/ai-text-content.h"
#include "core/ai-event.h"

/* ----------------------------------------------------------------
 * build_argv helpers (Ollama transport + regression locks)
 * ---------------------------------------------------------------- */

/* Return the index of @needle in NULL-terminated @argv, or -1. */
static gint
argv_index_of(gchar **argv, const gchar *needle)
{
	gsize len = strlen(needle);
	gint i;

	/* "--flag value" and "--flag=value" are the same option. */
	for (i = 0; argv[i] != NULL; i++)
		if (strncmp(argv[i], needle, len) == 0 &&
		    (argv[i][len] == '\0' || argv[i][len] == '='))
			return i;
	return -1;
}

/* Count occurrences of @needle in NULL-terminated @argv. */
static gint
argv_count(gchar **argv, const gchar *needle)
{
	gint i, n = 0;
	for (i = 0; argv[i] != NULL; i++)
		if (g_strcmp0(argv[i], needle) == 0)
			n++;
	return n;
}

/* Build argv for a single-user-message turn with the given model. */
static gchar **
build_argv_for_model(const gchar *model, const gchar *system,
                     gboolean streaming, gboolean skip_perms)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	AiMessage *msg = ai_message_new_user("hi");
	GList *messages = g_list_append(NULL, msg);
	gchar **argv;

	if (model != NULL)
		ai_cli_client_set_model(AI_CLI_CLIENT(client), model);
	ai_claude_code_client_set_skip_permissions(client, skip_perms);

	argv = ai_claude_code_client_build_argv(
		AI_CLI_CLIENT(client), messages, system, 4096, streaming);

	g_list_free_full(messages, g_object_unref);
	g_object_unref(client);
	return argv;
}

/*
 * Ollama model: the argv is wrapped in `ollama launch claude --model
 * <suffix> --` and claude's own --model is omitted.
 */
static void
test_claude_code_build_argv_ollama(void)
{
	g_auto(GStrv) argv = build_argv_for_model("ollama/glm-5.2:cloud",
	                                          NULL, FALSE, FALSE);
	gint dd;

	g_assert_cmpstr(argv[0], ==, "ollama");
	g_assert_cmpstr(argv[1], ==, "launch");
	g_assert_cmpstr(argv[2], ==, "claude");
	g_assert_cmpstr(argv[3], ==, "--model");
	g_assert_cmpstr(argv[4], ==, "glm-5.2:cloud");
	g_assert_cmpstr(argv[5], ==, "--");
	g_assert_cmpstr(argv[6], ==, "--print");

	/* Exactly one --model (the ollama one); no claude --model after --. */
	g_assert_cmpint(argv_count(argv, "--model"), ==, 1);
	dd = argv_index_of(argv, "--");
	g_assert_cmpint(dd, ==, 5);
	g_assert_cmpint(argv_index_of(argv, "--print"), >, dd);
}

/*
 * Plain claude model: the historical behavior (regression lock) -- spawn
 * claude directly with its own --model, no ollama wrapper.
 */
static void
test_claude_code_build_argv_plain(void)
{
	g_auto(GStrv) argv = build_argv_for_model("sonnet", NULL, FALSE, FALSE);
	gint mi;

	g_assert_cmpstr(argv[0], ==, "claude");
	g_assert_cmpstr(argv[1], ==, "--print");
	/* No ollama wrapper. */
	g_assert_cmpint(argv_index_of(argv, "launch"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--"), ==, -1);
	/* claude --model sonnet present. */
	mi = argv_index_of(argv, "--model");
	g_assert_cmpint(mi, >=, 0);
	g_assert_cmpstr(argv[mi + 1], ==, "sonnet");
}

/* Ollama streaming: stream-json + --verbose ride after the --. */
static void
test_claude_code_build_argv_ollama_streaming(void)
{
	g_auto(GStrv) argv = build_argv_for_model("ollama/x", NULL, TRUE, FALSE);
	gint dd = argv_index_of(argv, "--");

	g_assert_cmpint(dd, ==, 5);
	g_assert_cmpint(argv_index_of(argv, "stream-json"), >, dd);
	g_assert_cmpint(argv_index_of(argv, "--verbose"), >, dd);
	g_assert_cmpint(argv_count(argv, "--model"), ==, 1);
}

/*
 * Ollama + skip-permissions + system prompt: all flags ride after the --,
 * still no claude --model.
 */
static void
test_claude_code_build_argv_ollama_skip_and_system(void)
{
	g_auto(GStrv) argv = build_argv_for_model("ollama/foo:bar", "SYS",
	                                          FALSE, TRUE);
	gint dd = argv_index_of(argv, "--");
	gint si;

	g_assert_cmpint(dd, ==, 5);
	g_assert_cmpint(argv_index_of(argv, "--dangerously-skip-permissions"),
	                >, dd);
	/*
	 * The prompt rides after the -- as a file, not as its own argv
	 * word -- see build-argv/no-word-reaches-the-arg-limit for why.
	 * Its contents are not read back here: build_argv_for_model()
	 * drops the client before returning, and the client takes its
	 * spill files with it.
	 */
	si = argv_index_of(argv, "--system-prompt-file");
	g_assert_cmpint(si, >, dd);
	g_assert_nonnull(argv[si + 1]);
	g_assert_cmpint(argv_index_of(argv, "--system-prompt"), ==, -1);
	g_assert_cmpint(argv_count(argv, "--model"), ==, 1);
}

/*
 * Test that a new client can be created.
 */
static void
test_claude_code_client_new(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;

	client = ai_claude_code_client_new();
	g_assert_nonnull(client);
	g_assert_true(AI_IS_CLAUDE_CODE_CLIENT(client));
	g_assert_true(AI_IS_CLI_CLIENT(client));
}

/*
 * Test that the default model is correct.
 */
static void
test_claude_code_client_default_model(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;
	const gchar *model;

	client = ai_claude_code_client_new();
	model = ai_cli_client_get_model(AI_CLI_CLIENT(client));
	g_assert_cmpstr(model, ==, AI_CLAUDE_CODE_DEFAULT_MODEL);
}

/*
 * Test that the client implements the AiProvider interface.
 */
static void
test_claude_code_client_provider_interface(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;
	AiProviderType type;
	const gchar *name;
	const gchar *model;

	client = ai_claude_code_client_new();

	g_assert_true(AI_IS_PROVIDER(client));

	type = ai_provider_get_provider_type(AI_PROVIDER(client));
	g_assert_cmpint(type, ==, AI_PROVIDER_CLAUDE_CODE);

	name = ai_provider_get_name(AI_PROVIDER(client));
	g_assert_cmpstr(name, ==, "Claude Code");

	model = ai_provider_get_default_model(AI_PROVIDER(client));
	g_assert_cmpstr(model, ==, AI_CLAUDE_CODE_DEFAULT_MODEL);
}

/*
 * Test that the client implements the AiStreamable interface.
 */
static void
test_claude_code_client_streamable_interface(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;

	client = ai_claude_code_client_new();

	g_assert_true(AI_IS_STREAMABLE(client));
}

/*
 * Test model setting.
 */
static void
test_claude_code_client_model(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;
	const gchar *model;

	client = ai_claude_code_client_new();

	/* Default model */
	model = ai_cli_client_get_model(AI_CLI_CLIENT(client));
	g_assert_cmpstr(model, ==, AI_CLAUDE_CODE_DEFAULT_MODEL);

	/* Custom model */
	ai_cli_client_set_model(AI_CLI_CLIENT(client), AI_CLAUDE_CODE_MODEL_OPUS);
	model = ai_cli_client_get_model(AI_CLI_CLIENT(client));
	g_assert_cmpstr(model, ==, AI_CLAUDE_CODE_MODEL_OPUS);

	ai_cli_client_set_model(AI_CLI_CLIENT(client), AI_CLAUDE_CODE_MODEL_OPUS_5_5);
	model = ai_cli_client_get_model(AI_CLI_CLIENT(client));
	g_assert_cmpstr(model, ==, "claude-opus-5-5");
}

static void
claude_code_models_done(GObject *source, GAsyncResult *result, gpointer data)
{
	const gchar *expected[] = {
		"fable", "opus", "sonnet", "haiku",
		"claude-fable-5-2", "claude-fable-5-1", "claude-fable-5",
		"claude-opus-5-6", "claude-opus-5-5", "claude-opus-5",
		"claude-sonnet-5-6", "claude-sonnet-5-5", "claude-sonnet-5",
		"claude-haiku-5-5"
	};
	g_autoptr(GError) error = NULL;
	GList *models = ai_provider_list_models_finish(AI_PROVIDER(source), result, &error);
	GList *item;
	guint i = 0;

	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(models), ==, G_N_ELEMENTS(expected));
	for (item = models; item != NULL; item = item->next)
		g_assert_cmpstr(item->data, ==, expected[i++]);
	g_list_free_full(models, g_free);
	g_main_loop_quit(data);
}

static void
test_claude_code_client_lists_opus_5_5(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);

	ai_provider_list_models_async(AI_PROVIDER(client), NULL, claude_code_models_done, loop);
	g_main_loop_run(loop);
}

/*
 * Test session management.
 */
static void
test_claude_code_client_session_management(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;
	const gchar *session_id;
	gboolean persist;

	client = ai_claude_code_client_new();

	/* Default session state */
	session_id = ai_cli_client_get_session_id(AI_CLI_CLIENT(client));
	g_assert_null(session_id);

	/* Default persistence is now TRUE */
	persist = ai_cli_client_get_session_persistence(AI_CLI_CLIENT(client));
	g_assert_true(persist);

	/* Set session ID */
	ai_cli_client_set_session_id(AI_CLI_CLIENT(client), "test-session-123");
	session_id = ai_cli_client_get_session_id(AI_CLI_CLIENT(client));
	g_assert_cmpstr(session_id, ==, "test-session-123");

	/* Disable persistence */
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), FALSE);
	persist = ai_cli_client_get_session_persistence(AI_CLI_CLIENT(client));
	g_assert_false(persist);

	/* Re-enable persistence */
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), TRUE);
	persist = ai_cli_client_get_session_persistence(AI_CLI_CLIENT(client));
	g_assert_true(persist);
}

/*
 * Test executable path setting.
 */
static void
test_claude_code_client_executable_path(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;
	const gchar *path;

	client = ai_claude_code_client_new();

	/* Default path (NULL means search PATH) */
	path = ai_cli_client_get_executable_path(AI_CLI_CLIENT(client));
	g_assert_null(path);

	/* Set custom path */
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), "/usr/local/bin/claude");
	path = ai_cli_client_get_executable_path(AI_CLI_CLIENT(client));
	g_assert_cmpstr(path, ==, "/usr/local/bin/claude");
}

/*
 * Test total cost property.
 */
static void
test_claude_code_client_total_cost(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;
	gdouble cost;

	client = ai_claude_code_client_new();

	/* Default cost is 0 */
	cost = ai_claude_code_client_get_total_cost(client);
	g_assert_cmpfloat(cost, ==, 0.0);
}

/*
 * The inherited process-timeout-ms knob. The default is 0. A positive
 * value is the opt-in bound for a wedged child.
 */
static void
test_claude_code_client_process_timeout(void)
{
	g_autoptr(AiClaudeCodeClient) client = NULL;
	gint v;

	client = ai_claude_code_client_new();

	g_assert_cmpint(
		ai_cli_client_get_process_timeout_ms(AI_CLI_CLIENT(client)),
		==, 0);

	g_object_set(client, "process-timeout-ms", 60000, NULL);
	g_object_get(client, "process-timeout-ms", &v, NULL);
	g_assert_cmpint(v, ==, 60000);

	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 0);
	g_assert_cmpint(
		ai_cli_client_get_process_timeout_ms(AI_CLI_CLIENT(client)),
		==, 0);
}

/*
 * Test GType registration.
 */
static void
test_claude_code_client_gtype(void)
{
	GType type;

	type = ai_claude_code_client_get_type();
	g_assert_true(G_TYPE_IS_OBJECT(type));
	g_assert_cmpstr(g_type_name(type), ==, "AiClaudeCodeClient");
}

/*
 * The CLI emits an Anthropic message whose "type" is "message" and whose
 * text lives in a "content" array of blocks.  The parser used to read
 * message->text, which no event has, so every streamed reply arrived
 * empty while the run itself reported success.
 */
static void
test_claude_code_parse_stream_content_blocks(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiResponse) resp = ai_response_new("test", "test-model");
	g_autofree gchar *delta = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *line =
		"{\"type\":\"assistant\",\"message\":{\"type\":\"message\","
		"\"role\":\"assistant\",\"content\":["
		"{\"type\":\"thinking\",\"thinking\":\"deliberating\"},"
		"{\"type\":\"text\",\"text\":\"Hello\"},"
		"{\"type\":\"text\",\"text\":\"And more\"}]}}";

	g_assert_nonnull(klass->parse_stream_line);
	g_assert_true(klass->parse_stream_line(AI_CLI_CLIENT(client), line,
	                                       resp, &delta, &error));
	g_assert_no_error(error);
	g_assert_nonnull(delta);
	/* Text blocks joined as the reply joins them; the thinking block is
	 * not the answer. */
	g_assert_cmpstr(delta, ==, "Hello\n\nAnd more");
}

/* The older flat shape must keep working. */
static void
test_claude_code_parse_stream_flat_text(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiResponse) resp = ai_response_new("test", "test-model");
	g_autofree gchar *delta = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *line =
		"{\"type\":\"assistant\",\"message\":"
		"{\"type\":\"text\",\"text\":\"flat\"}}";

	g_assert_true(klass->parse_stream_line(AI_CLI_CLIENT(client), line,
	                                       resp, &delta, &error));
	g_assert_cmpstr(delta, ==, "flat");
}

/* A message carrying no text block yields no delta rather than "". */
static void
test_claude_code_parse_stream_no_text_block(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiResponse) resp = ai_response_new("test", "test-model");
	g_autofree gchar *delta = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *line =
		"{\"type\":\"assistant\",\"message\":{\"type\":\"message\","
		"\"content\":[{\"type\":\"thinking\",\"thinking\":\"hm\"}]}}";

	g_assert_true(klass->parse_stream_line(AI_CLI_CLIENT(client), line,
	                                       resp, &delta, &error));
	g_assert_null(delta);
}


/* ----------------------------------------------------------------
 * build_argv: the rest of what `claude --print` accepts
 * ---------------------------------------------------------------- */

static const gchar *
argv_value_after(gchar **argv, const gchar *needle)
{
	gint i = argv_index_of(argv, needle);

	if (i >= 0 && argv[i][strlen(needle)] == '=')
		return argv[i] + strlen(needle) + 1;
	if (i < 0 || argv[i + 1] == NULL)
		return NULL;

	return argv[i + 1];
}

/* Build argv for a one-message turn against @client. */
static gchar **
build_argv_for(AiClaudeCodeClient *client, gboolean streaming)
{
	AiMessage *msg = ai_message_new_user("hi");
	GList *messages = g_list_append(NULL, msg);
	gchar **argv;

	argv = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), messages,
	                                        NULL, 4096, streaming);

	g_list_free_full(messages, g_object_unref);
	return argv;
}

static void
test_cc_argv_agent_and_agents(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client,
	             "agent", "reviewer",
	             "agents-json", "{\"r\":{\"description\":\"d\"}}",
	             NULL);
	argv = build_argv_for(client, FALSE);

	g_assert_cmpstr(argv_value_after(argv, "--agent"), ==, "reviewer");
	g_assert_cmpstr(argv_value_after(argv, "--agents"),
	                ==, "{\"r\":{\"description\":\"d\"}}");
}

/*
 * --append-system-prompt adds to the default prompt, where
 * AiCliClient:system-prompt replaces it. They are separate flags and must
 * both be able to appear.
 */
static void
test_cc_argv_append_system_prompt(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiMessage *msg = ai_message_new_user("hi");
	GList *messages = g_list_append(NULL, msg);
	g_auto(GStrv) argv = NULL;

	g_autofree gchar *system_read = NULL;
	g_autofree gchar *append_read = NULL;

	g_object_set(client, "append-system-prompt", "Be terse.", NULL);
	argv = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), messages,
	                                        "You are helpful.", 4096, FALSE);

	/*
	 * Both go in files rather than in argv, and they are still two
	 * separate flags -- which is the thing this test exists to hold.
	 */
	g_assert_true(g_file_get_contents(
		argv_value_after(argv, "--system-prompt-file"),
		&system_read, NULL, NULL));
	g_assert_cmpstr(system_read, ==, "You are helpful.");

	g_assert_true(g_file_get_contents(
		argv_value_after(argv, "--append-system-prompt-file"),
		&append_read, NULL, NULL));
	g_assert_cmpstr(append_read, ==, "Be terse.");

	g_list_free_full(messages, g_object_unref);
}

/* ----------------------------------------------------------------
 * The kernel's per-argument limit
 * ---------------------------------------------------------------- */

/*
 * MAX_ARG_STRLEN: the kernel caps a *single* argv word at 32 pages.
 *
 * It is not ARG_MAX (the total, megabytes here) and no headroom in the
 * total helps: execve refuses with E2BIG on the one long word. Linux
 * has hard-coded 32 * PAGE_SIZE since 2.6.23 and exports it to
 * userspace nowhere, so it is written out here rather than included.
 */
#define AI_TEST_MAX_ARG_STRLEN (32 * 4096)

/*
 * Comfortably past it, and past it by more than a rounding error, so a
 * fixture that stopped being oversized would be obvious rather than
 * marginal.
 */
#define AI_TEST_HUGE_PROMPT_BYTES (200 * 1024)

static gchar *
huge_prompt(gchar fill)
{
	GString *s = g_string_sized_new(AI_TEST_HUGE_PROMPT_BYTES + 1);

	/*
	 * Not a single repeated byte: the point is to read it back and
	 * know it is the prompt that was asked for, and a run of one
	 * character compares equal to a differently-truncated run of the
	 * same character.
	 */
	g_string_append_printf(s, "%c-BEGIN ", fill);
	while (s->len < AI_TEST_HUGE_PROMPT_BYTES)
		g_string_append_c(s, fill);
	g_string_append_printf(s, " END-%c", fill);

	return g_string_free(s, FALSE);
}

/*
 * No argv word may reach the kernel's per-argument limit -- and this
 * fixture has to reach it, or the test is vacuous.
 *
 * The bug: build_argv() emitted the system prompt as `--system-prompt
 * <text>`, one argv word. An agent's system prompt is assembled by
 * concatenating its identity files, so it grows with the product's own
 * output, and past 131,072 bytes g_subprocess fails E2BIG before claude
 * runs. The agent replies "Failed to execute child process (Argument
 * list too long)" and nothing else, for ever.
 *
 * The user prompt was moved to stdin for exactly this reason and the
 * comment saying so sits nine lines below where this one was: the rule
 * had been applied to the call site somebody noticed rather than to the
 * function.
 *
 * The first assertion is the one that matters. A fixture with a short
 * prompt passes the loop below in a build with the bug still in it, so
 * asserting that the prompts are genuinely oversized is what makes the
 * rest evidence.
 */
static void
test_cc_argv_no_word_reaches_the_arg_limit(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autofree gchar *system = huge_prompt('S');
	g_autofree gchar *append = huge_prompt('A');
	AiMessage *msg = ai_message_new_user("hi");
	GList *messages = g_list_append(NULL, msg);
	g_auto(GStrv) argv = NULL;
	const gchar *system_path;
	const gchar *append_path;
	g_autofree gchar *system_read = NULL;
	g_autofree gchar *append_read = NULL;
	GStatBuf st;
	gint i;

	/* The fixture reaches the limit. Without this the loop proves nothing. */
	g_assert_cmpuint(strlen(system), >=, AI_TEST_MAX_ARG_STRLEN);
	g_assert_cmpuint(strlen(append), >=, AI_TEST_MAX_ARG_STRLEN);

	g_object_set(client, "append-system-prompt", append, NULL);
	argv = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), messages,
	                                        system, 4096, FALSE);
	g_assert_nonnull(argv);

	for (i = 0; argv[i] != NULL; i++) {
		if (strlen(argv[i]) >= AI_TEST_MAX_ARG_STRLEN)
			g_error("argv[%d] is %" G_GSIZE_FORMAT " bytes, at or "
			        "over the kernel's %d-byte limit for one "
			        "argument", i, strlen(argv[i]),
			        AI_TEST_MAX_ARG_STRLEN);
	}

	/*
	 * And the prompt still reaches claude. Staying under the limit by
	 * dropping the prompt would pass the loop above and start every
	 * agent with no identity at all, which is worse than not starting.
	 */
	g_assert_cmpint(argv_index_of(argv, "--system-prompt"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--append-system-prompt"), ==, -1);

	system_path = argv_value_after(argv, "--system-prompt-file");
	append_path = argv_value_after(argv, "--append-system-prompt-file");
	g_assert_nonnull(system_path);
	g_assert_nonnull(append_path);

	g_assert_true(g_file_get_contents(system_path, &system_read, NULL, NULL));
	g_assert_cmpstr(system_read, ==, system);
	g_assert_true(g_file_get_contents(append_path, &append_read, NULL, NULL));
	g_assert_cmpstr(append_read, ==, append);

	/*
	 * Readable by its owner and nobody else. It holds the agent's whole
	 * identity, and it sits in a world-readable directory.
	 */
	g_assert_cmpint(g_stat(system_path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	g_assert_cmpint(g_stat(append_path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);

	g_list_free_full(messages, g_object_unref);
}

/*
 * The kernel accepts the argv this client builds -- and refuses the one
 * it used to build.
 *
 * Every other test here asserts on the *shape* of build_argv()'s
 * output: no word over the limit, the flags present, the files right.
 * None of them proves the limit is what this codebase believes it is,
 * because none of them calls execve.  The bug was not a wrong string,
 * it was a spawn that failed, and a test of the string is a test of our
 * own arithmetic about a number the kernel owns.
 *
 * So this spawns twice, with /bin/true, which does nothing and exits 0:
 * once with a 200KB argument, which must fail with E2BIG, and once with
 * a path to a 200KB file, which must succeed.  The first half is what
 * makes the second mean anything -- without it, a machine whose limit
 * was different, or removed, would pass this test while proving that
 * the fix was never needed.
 */
static void
test_the_kernel_refuses_the_old_shape(void)
{
	g_autofree gchar *huge = huge_prompt('K');
	g_autofree gchar *path = NULL;
	g_autoptr(GError) inline_error = NULL;
	g_autoptr(GError) file_error = NULL;
	g_autoptr(GSubprocess) inline_spawn = NULL;
	g_autoptr(GSubprocess) file_spawn = NULL;
	gint fd;

	g_assert_cmpuint(strlen(huge), >=, AI_TEST_MAX_ARG_STRLEN);

	/* The old shape: the whole prompt as one argv word. */
	inline_spawn = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                                G_SUBPROCESS_FLAGS_STDERR_SILENCE,
	                                &inline_error,
	                                "/bin/true", "--system-prompt", huge,
	                                NULL);

	if (inline_spawn != NULL)
		g_error("the kernel accepted a %" G_GSIZE_FORMAT "-byte argv "
		        "word; this machine's MAX_ARG_STRLEN is not the %d "
		        "this test is written around, so nothing below it is "
		        "evidence", strlen(huge), AI_TEST_MAX_ARG_STRLEN);

	g_assert_nonnull(inline_error);

	/*
	 * The new shape: a path.  Written through the descriptor rather
	 * than by name, the same way the client does it.
	 */
	fd = g_file_open_tmp("ai-glib-argv-limit-XXXXXX", &path, &file_error);
	g_assert_no_error(file_error);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint((gint)write(fd, huge, strlen(huge)), ==,
	                (gint)strlen(huge));
	g_assert_cmpint(close(fd), ==, 0);

	file_spawn = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                              G_SUBPROCESS_FLAGS_STDERR_SILENCE,
	                              &file_error,
	                              "/bin/true", "--system-prompt-file", path,
	                              NULL);

	g_assert_no_error(file_error);
	g_assert_nonnull(file_spawn);
	g_assert_true(g_subprocess_wait(file_spawn, NULL, NULL));

	g_unlink(path);
}

/*
 * The limit this codebase enforces is the limit the kernel enforces --
 * on both sides of it.
 *
 * `AI_CLI_ARG_LIMIT` counts the terminating NUL, so the longest argument
 * that works is one byte short of it.  A check written against the round
 * number rather than the measured one is off by one in the direction
 * that refuses a command line the kernel would have accepted, and
 * nothing would ever have shown that: the only other thing that knows
 * the number is `execve`, which is what this asks.
 *
 * Both halves matter.  Without the accepted case a check that refused
 * everything would pass; without the refused case a check that refused
 * nothing would.
 */
static void
test_the_arg_limit_is_the_kernels(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autofree gchar *just_fits = g_strnfill(AI_CLI_ARG_LIMIT - 1, 'F');
	g_autofree gchar *one_too_many = g_strnfill(AI_CLI_ARG_LIMIT, 'T');
	g_autoptr(GError) fits_error = NULL;
	g_autoptr(GError) over_error = NULL;
	g_autoptr(GError) ours_fits_error = NULL;
	g_autoptr(GError) ours_over_error = NULL;
	g_autoptr(GSubprocess) fits = NULL;
	g_autoptr(GSubprocess) over = NULL;
	g_autoptr(GSubprocess) ours_fits = NULL;
	g_autoptr(GSubprocess) ours_over = NULL;
	const gchar *argv[] = { "/bin/true", NULL, NULL };
	const GSubprocessFlags quiet = G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                               G_SUBPROCESS_FLAGS_STDERR_SILENCE;

	/* What the kernel does. */
	fits = g_subprocess_new(quiet, &fits_error, "/bin/true", just_fits, NULL);

	g_assert_no_error(fits_error);
	g_assert_nonnull(fits);
	g_assert_true(g_subprocess_wait(fits, NULL, NULL));

	over = g_subprocess_new(quiet, &over_error, "/bin/true", one_too_many,
	                        NULL);

	g_assert_null(over);
	g_assert_nonnull(over_error);

	/*
	 * And what we do, on the same two values.
	 *
	 * The accepted half is the one that catches an off-by-one, and it
	 * has to go through ai_cli_client_spawn() to do it: a version that
	 * refused at AI_CLI_ARG_LIMIT - 1 would refuse a command line the
	 * kernel had just accepted, and a test that only spawned directly
	 * would pass while proving nothing about the check.
	 */
	argv[1] = just_fits;
	ours_fits = ai_cli_client_spawn(AI_CLI_CLIENT(client), argv, quiet,
	                                &ours_fits_error);

	g_assert_no_error(ours_fits_error);
	g_assert_nonnull(ours_fits);
	g_assert_true(g_subprocess_wait(ours_fits, NULL, NULL));

	argv[1] = one_too_many;
	ours_over = ai_cli_client_spawn(AI_CLI_CLIENT(client), argv, quiet,
	                                &ours_over_error);

	g_assert_null(ours_over);
	g_assert_error(ours_over_error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

/*
 * An argument the kernel would refuse is refused here first, and the
 * refusal says what the kernel's does not.
 *
 * `execve`'s answer is `Argument list too long`, which names neither the
 * argument, its size, nor the limit -- and GLib reports it as "Failed to
 * execute child process", one layer further away again.  A system prompt
 * is assembled from an agent's identity files, so it grows with what the
 * product itself writes, and the whole thing presents as a broken CLI or
 * a bad install rather than as configuration that has outgrown a limit.
 *
 * The prompts no longer travel as arguments, but a backend with no
 * file-taking flag has nowhere else to put one -- grok-build's
 * `--system-prompt-override` is exactly that -- so the check lives at the
 * one place every backend spawns through.
 */
static void
test_an_oversized_argument_is_refused_by_name(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autofree gchar *huge = huge_prompt('X');
	g_autoptr(GError) error = NULL;
	g_autoptr(GSubprocess) spawned = NULL;
	const gchar *argv[] = { "/bin/true", "--system-prompt-override", NULL,
	                        NULL };

	argv[2] = huge;

	spawned = ai_cli_client_spawn(AI_CLI_CLIENT(client), argv,
	                              G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                              G_SUBPROCESS_FLAGS_STDERR_SILENCE,
	                              &error);

	g_assert_null(spawned);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);

	/*
	 * The flag, the size and the limit: the three things the kernel's
	 * own error names none of.  And the reason the total is no help,
	 * because ARG_MAX is what somebody checks first and it says the
	 * command line is fine.
	 */
	g_assert_nonnull(strstr(error->message, "--system-prompt-override"));
	g_assert_nonnull(strstr(error->message, "131072"));
	g_assert_nonnull(strstr(error->message, "ARG_MAX"));

	/*
	 * And it does not name the *program* when the long word is the first
	 * argument.  argv[i - 1] unconditionally reported "/bin/true is
	 * 131072 bytes", which sends whoever reads it to look at the wrong
	 * thing entirely.
	 */
	{
		g_autoptr(GError) first = NULL;
		g_autoptr(GSubprocess) none = NULL;
		const gchar *bare[] = { "/bin/true", NULL, NULL };

		bare[1] = huge;
		none = ai_cli_client_spawn(AI_CLI_CLIENT(client), bare,
		                           G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
		                           G_SUBPROCESS_FLAGS_STDERR_SILENCE,
		                           &first);

		g_assert_null(none);
		g_assert_nonnull(first);
		g_assert_null(strstr(first->message, "/bin/true"));
		g_assert_nonnull(strstr(first->message, "argument 1"));
	}
}

/*
 * And an ordinary command line still spawns.  A check at the choke point
 * every backend goes through is a check that can break every backend.
 */
static void
test_an_ordinary_argument_still_spawns(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(GSubprocess) spawned = NULL;
	const gchar *argv[] = { "/bin/true", "--model", "opus", NULL };

	spawned = ai_cli_client_spawn(AI_CLI_CLIENT(client), argv,
	                              G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
	                              G_SUBPROCESS_FLAGS_STDERR_SILENCE,
	                              &error);

	g_assert_no_error(error);
	g_assert_nonnull(spawned);
	g_assert_true(g_subprocess_wait(spawned, NULL, NULL));
}

/*
 * The spill files do not outlive the client that made them.
 *
 * They hold the agent's identity and they live in the temporary
 * directory, so a daemon running a fleet for weeks must not leave one
 * behind per agent per restart.
 */
static void
test_cc_argv_prompt_files_go_with_the_client(void)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	AiMessage *msg = ai_message_new_user("hi");
	GList *messages = g_list_append(NULL, msg);
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *system_path = NULL;
	g_autofree gchar *append_path = NULL;

	g_object_set(client, "append-system-prompt", "Be terse.", NULL);
	argv = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), messages,
	                                        "You are helpful.", 4096, FALSE);

	system_path = g_strdup(argv_value_after(argv, "--system-prompt-file"));
	append_path = g_strdup(argv_value_after(argv,
	                                        "--append-system-prompt-file"));
	g_assert_nonnull(system_path);
	g_assert_nonnull(append_path);

	/* Present while the client is: the positive half of the assertion. */
	g_assert_true(g_file_test(system_path, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(append_path, G_FILE_TEST_EXISTS));

	g_object_unref(client);

	/*
	 * Finalize hands the files to a worker and returns (VENTURE #322).
	 * They are gone once that worker has run, not before the unref
	 * returns.
	 */
	{
		gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

		while ((g_file_test(system_path, G_FILE_TEST_EXISTS) ||
		        g_file_test(append_path, G_FILE_TEST_EXISTS)) &&
		       g_get_monotonic_time() < deadline)
			g_usleep(1000);
	}

	g_assert_false(g_file_test(system_path, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(append_path, G_FILE_TEST_EXISTS));

	g_list_free_full(messages, g_object_unref);
}

/*
 * A second turn does not leave the first turn's file behind.
 *
 * One client serves an agent for its whole life, so "cleaned up at
 * finalize" alone would accumulate one file per turn on a process that
 * never exits -- which is every daemon this library is used from.
 */
static void
test_cc_argv_prompt_files_do_not_accumulate(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiMessage *msg = ai_message_new_user("hi");
	GList *messages = g_list_append(NULL, msg);
	g_auto(GStrv) first = NULL;
	g_auto(GStrv) second = NULL;
	g_autofree gchar *first_path = NULL;

	first = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), messages,
	                                         "One.", 4096, FALSE);
	first_path = g_strdup(argv_value_after(first, "--system-prompt-file"));
	g_assert_nonnull(first_path);
	g_assert_true(g_file_test(first_path, G_FILE_TEST_EXISTS));

	second = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), messages,
	                                          "Two.", 4096, FALSE);
	g_assert_nonnull(argv_value_after(second, "--system-prompt-file"));

	g_assert_false(g_file_test(first_path, G_FILE_TEST_EXISTS));

	g_list_free_full(messages, g_object_unref);
}

static void
test_cc_argv_fallback_and_schema(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client,
	             "fallback-model", "haiku,sonnet",
	             "json-schema", "{\"type\":\"object\"}",
	             NULL);
	argv = build_argv_for(client, FALSE);

	g_assert_cmpstr(argv_value_after(argv, "--fallback-model"),
	                ==, "haiku,sonnet");
	g_assert_cmpstr(argv_value_after(argv, "--json-schema"),
	                ==, "{\"type\":\"object\"}");
}

/*
 * The budget must be spelled with a dot regardless of locale: claude
 * parses it as a number, and a locale that formats 1.25 as "1,25" would
 * produce a flag it rejects.
 */
static void
test_cc_argv_max_budget_locale_independent(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;
	const gchar *value;

	/* Best-effort: if the locale is unavailable the C locale still
	 * exercises the formatting path. */
	setlocale(LC_NUMERIC, "de_DE.UTF-8");

	g_object_set(client, "max-budget-usd", 1.25, NULL);
	argv = build_argv_for(client, FALSE);

	value = argv_value_after(argv, "--max-budget-usd");
	g_assert_nonnull(value);
	g_assert_nonnull(strchr(value, '.'));
	g_assert_null(strchr(value, ','));

	setlocale(LC_NUMERIC, "C");
}

/* Zero means "no ceiling", not "--max-budget-usd 0". */
static void
test_cc_argv_max_budget_zero(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = build_argv_for(client, FALSE);

	g_assert_cmpint(argv_index_of(argv, "--max-budget-usd"), ==, -1);
}

static void
test_cc_argv_settings_and_sources(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client,
	             "settings", "/etc/claude/settings.json",
	             "setting-sources", "user,project",
	             "strict-mcp-config", TRUE,
	             NULL);
	argv = build_argv_for(client, FALSE);

	g_assert_cmpstr(argv_value_after(argv, "--settings"),
	                ==, "/etc/claude/settings.json");
	g_assert_cmpstr(argv_value_after(argv, "--setting-sources"),
	                ==, "user,project");
	g_assert_cmpint(argv_index_of(argv, "--strict-mcp-config"), >, 0);
}

/* --tools and --betas take each item as its own argv word. */
static void
test_cc_argv_tools_and_betas(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;
	gint ti;

	g_object_set(client,
	             "tools", "Bash,Edit,Read",
	             "betas", "beta-one,beta-two",
	             NULL);
	argv = build_argv_for(client, FALSE);

	ti = argv_index_of(argv, "--tools");
	g_assert_cmpint(ti, >, 0);
	g_assert_cmpstr(argv[ti + 1], ==, "Bash");
	g_assert_cmpstr(argv[ti + 2], ==, "Edit");
	g_assert_cmpstr(argv[ti + 3], ==, "Read");
	g_assert_cmpint(argv_count(argv, "--tools"), ==, 1);

	g_assert_cmpint(argv_index_of(argv, "beta-one"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "beta-two"), >, 0);
}

/* Plugins accumulate: one flag per path rather than one list. */
static void
test_cc_argv_plugins(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client,
	             "plugin-dirs", "/opt/a, /opt/b",
	             "plugin-urls", "https://example.invalid/p.zip",
	             NULL);
	argv = build_argv_for(client, FALSE);

	g_assert_cmpint(argv_count(argv, "--plugin-dir"), ==, 2);
	g_assert_cmpint(argv_index_of(argv, "/opt/a"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "/opt/b"), >, 0);
	g_assert_cmpint(argv_count(argv, "--plugin-url"), ==, 1);
}

static void
test_cc_argv_isolation_switches(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client,
	             "bare", TRUE,
	             "safe-mode", TRUE,
	             "disable-slash-commands", TRUE,
	             "exclude-dynamic-system-prompt-sections", TRUE,
	             "autocompact", "auto",
	             NULL);
	argv = build_argv_for(client, FALSE);

	g_assert_cmpint(argv_index_of(argv, "--bare"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "--safe-mode"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "--disable-slash-commands"), >, 0);
	g_assert_cmpint(argv_index_of(argv,
	                "--exclude-dynamic-system-prompt-sections"), >, 0);
	g_assert_cmpstr(argv_value_after(argv, "--autocompact"), ==, "auto");
}

/* --debug takes an optional filter; a filter alone is enough to enable it. */
static void
test_cc_argv_debug(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client, "debug", TRUE, NULL);
	argv = build_argv_for(client, FALSE);
	g_assert_cmpint(argv_index_of(argv, "--debug"), >, 0);
	/* No filter, so --debug must not swallow the next flag's value. */
	g_assert_cmpint(argv_index_of(argv, "--model"), >, 0);
	g_strfreev(g_steal_pointer(&argv));

	g_object_set(client, "debug-filter", "api,hooks",
	                     "debug-file", "/tmp/claude.log", NULL);
	argv = build_argv_for(client, FALSE);
	g_assert_cmpstr(argv_value_after(argv, "--debug"), ==, "api,hooks");
	g_assert_cmpstr(argv_value_after(argv, "--debug-file"),
	                ==, "/tmp/claude.log");
}

/*
 * These three are only valid with stream-json, and claude rejects them
 * elsewhere, so they are gated on the output format rather than left to
 * the caller.
 */
static void
test_cc_argv_stream_only_flags(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client,
	             "include-partial-messages", TRUE,
	             "include-hook-events", TRUE,
	             "forward-subagent-text", TRUE,
	             NULL);

	argv = build_argv_for(client, FALSE);
	g_assert_cmpint(argv_index_of(argv, "--include-partial-messages"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--include-hook-events"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--forward-subagent-text"), ==, -1);
	g_strfreev(g_steal_pointer(&argv));

	argv = build_argv_for(client, TRUE);
	g_assert_cmpint(argv_index_of(argv, "--include-partial-messages"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "--include-hook-events"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "--forward-subagent-text"), >, 0);
}

/* --fork-session is only accepted alongside --resume. */
static void
test_cc_argv_fork_session(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client, "fork-session", TRUE, NULL);

	argv = build_argv_for(client, FALSE);
	g_assert_cmpint(argv_index_of(argv, "--fork-session"), ==, -1);
	g_strfreev(g_steal_pointer(&argv));

	ai_cli_client_set_session_id(AI_CLI_CLIENT(client), "sess-1");
	argv = build_argv_for(client, FALSE);
	g_assert_cmpint(argv_index_of(argv, "--resume"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "--fork-session"), >, 0);
}

/*
 * --continue picks up the most recent conversation in the directory when
 * there is no id to resume. The system prompt is not re-sent: the
 * conversation already carries it, same as on a --resume.
 */
static void
test_cc_argv_continue(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiMessage *msg = ai_message_new_user("hi");
	GList *messages = g_list_append(NULL, msg);
	g_auto(GStrv) argv = NULL;

	g_object_set(client, "continue-session", TRUE, NULL);
	argv = ai_claude_code_client_build_argv(AI_CLI_CLIENT(client), messages,
	                                        "SYS", 4096, FALSE);

	g_assert_cmpint(argv_index_of(argv, "--continue"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "--system-prompt"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--resume"), ==, -1);

	g_list_free_full(messages, g_object_unref);
}

/* An explicit session id names a different conversation, and wins. */
static void
test_cc_argv_continue_yields_to_session_id(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client, "continue-session", TRUE, NULL);
	ai_cli_client_set_session_id(AI_CLI_CLIENT(client), "sess-3");
	argv = build_argv_for(client, FALSE);

	g_assert_cmpstr(argv_value_after(argv, "--resume"), ==, "sess-3");
	g_assert_cmpint(argv_index_of(argv, "--continue"), ==, -1);
}

/* claude accepts --fork-session with --continue as well as with --resume. */
static void
test_cc_argv_continue_with_fork(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client, "continue-session", TRUE, "fork-session", TRUE, NULL);
	argv = build_argv_for(client, FALSE);

	g_assert_cmpint(argv_index_of(argv, "--continue"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "--fork-session"), >, 0);
}

/* Persistence off asks for a fresh conversation every time. */
static void
test_cc_argv_continue_needs_persistence(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = NULL;

	g_object_set(client, "continue-session", TRUE, NULL);
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), FALSE);
	argv = build_argv_for(client, FALSE);

	g_assert_cmpint(argv_index_of(argv, "--continue"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--no-session-persistence"), >, 0);
}

/* An unconfigured client must still build the command it always did. */
static void
test_cc_argv_defaults_unchanged(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_auto(GStrv) argv = build_argv_for(client, FALSE);

	g_assert_cmpstr(argv[0], ==, "claude");
	g_assert_cmpstr(argv[1], ==, "--print");
	/*
	 * stream-json, so a non-streaming turn reads every message the turn
	 * wrote and not only the result envelope's last one (ai-glib #23).
	 */
	g_assert_cmpstr(argv_value_after(argv, "--output-format"), ==,
	                "stream-json");
	g_assert_cmpint(argv_index_of(argv, "--verbose"), >, 0);
	g_assert_cmpint(argv_index_of(argv, "--include-partial-messages"), ==, -1);
	g_assert_cmpstr(argv_value_after(argv, "--model"), ==, "sonnet");
	/* Nothing new leaks into the default command line. */
	g_assert_cmpint(argv_index_of(argv, "--agent"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--bare"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--tools"), ==, -1);
	g_assert_cmpint(argv_index_of(argv, "--debug"), ==, -1);
}

static void
test_cc_property_round_trip(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autofree gchar *agent = NULL;
	g_autofree gchar *tools = NULL;
	gdouble budget = 0.0;
	gboolean bare = FALSE;

	g_object_set(client,
	             "agent", "reviewer",
	             "tools", "Bash",
	             "max-budget-usd", 2.5,
	             "bare", TRUE,
	             NULL);

	g_object_get(client,
	             "agent", &agent,
	             "tools", &tools,
	             "max-budget-usd", &budget,
	             "bare", &bare,
	             NULL);

	g_assert_cmpstr(agent, ==, "reviewer");
	g_assert_cmpstr(tools, ==, "Bash");
	g_assert_cmpfloat(budget, ==, 2.5);
	g_assert_true(bare);
}


/* ----------------------------------------------------------------
 * result-event cost
 * ---------------------------------------------------------------- */

/*
 * Feed one NDJSON line through the client's own stream parser.
 *
 * Through the vfunc rather than a copy of the parsing, so this asserts
 * on what the CLI pipeline actually runs.
 */
static void
parse_one_line(AiClaudeCodeClient *client, const gchar *line,
               AiResponse *response)
{
	AiCliClientClass *cli_class = AI_CLI_CLIENT_GET_CLASS(client);
	GPtrArray *events = g_ptr_array_new_with_free_func(
		(GDestroyNotify)ai_event_unref);
	GError *error = NULL;

	g_assert_nonnull(cli_class->parse_stream_events);
	cli_class->parse_stream_events(AI_CLI_CLIENT(client), line, response,
	                               events, &error);
	g_assert_no_error(error);
	g_ptr_array_unref(events);
}

/*
 * What a listener hears of a turn: the text events add up to the reply,
 * with partial messages and without, thinking apart (VENTURE #1047).
 */
#define CC_PIECE(type, member, text) \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\"," \
	"\"delta\":{\"type\":\"" type "\",\"" member "\":\"" text "\"}}}"
#define CC_WHOLE(blocks) \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m\",\"content\":[" \
	blocks "]}}"
#define CC_TEXT(text) "{\"type\":\"text\",\"text\":\"" text "\"}"
#define CC_HOOK \
	"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Stop hook feedback:\\nno\"}]}}"

typedef struct {
	const gchar *path;
	const gchar *lines[12];
	const gchar *text;
	const gchar *thinking;
} HeardTurn;

static const HeardTurn heard_turns[] = {
	{ "partial", {
		CC_PIECE("thinking_delta", "thinking", "Hm"),
		CC_PIECE("thinking_delta", "thinking", "m."),
		CC_WHOLE("{\"type\":\"thinking\",\"thinking\":\"Hmm.\"}"),
		CC_PIECE("text_delta", "text", "One "),
		CC_PIECE("text_delta", "text", "two."),
		CC_WHOLE(CC_TEXT("One two.")) },
	  "One two.", "Hmm." },
	/* The pieces stopped short: the whole has the rest */
	{ "cut-short", {
		CC_PIECE("text_delta", "text", "One"),
		CC_WHOLE(CC_TEXT("One two.") "," CC_TEXT("Three.")) },
	  "One two.\n\nThree.", "" },
	/* One message of a partial turn that came in no pieces */
	{ "no-pieces", {
		CC_PIECE("text_delta", "text", "One."),
		CC_WHOLE(CC_TEXT("One.")),
		CC_WHOLE(CC_TEXT("Two.")) },
	  "One.\n\nTwo.", "" },
	/* What follows a hook joins the answer, as it does in the reply */
	{ "after-hook", {
		CC_WHOLE(CC_TEXT("Yellow.")), CC_HOOK, CC_WHOLE(CC_TEXT("ok")) },
	  "Yellow.\n\nok", "" },
	{ "after-hook-partial", {
		CC_PIECE("text_delta", "text", "Yellow."),
		CC_WHOLE(CC_TEXT("Yellow.")), CC_HOOK,
		CC_PIECE("text_delta", "text", "o"),
		CC_PIECE("text_delta", "text", "k"),
		CC_WHOLE(CC_TEXT("ok")) },
	  "Yellow.\n\nok", "" },
	/* A tool call is a boundary the listener is told of: no blank line */
	{ "tool", {
		CC_WHOLE(CC_TEXT("Look.") ",{\"type\":\"tool_use\",\"id\":\"t\","
		         "\"name\":\"Bash\",\"input\":{}}," CC_TEXT("Done.")) },
	  "Look.Done.", "" },
};

static void
test_turn_is_heard_once(gconstpointer data)
{
	const HeardTurn *turn = data;
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(AiResponse) response = ai_response_new("id", "sonnet");
	AiCliClientClass *cli_class = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(GString) text = g_string_new(NULL);
	g_autoptr(GString) thinking = g_string_new(NULL);
	guint i;
	guint j;

	for (i = 0; turn->lines[i] != NULL; i++)
	{
		g_autoptr(GPtrArray) events = g_ptr_array_new_with_free_func(
			(GDestroyNotify)ai_event_unref);
		g_autoptr(GError) error = NULL;

		g_assert_true(cli_class->parse_stream_events(
			AI_CLI_CLIENT(client), turn->lines[i], response, events,
			&error));
		g_assert_no_error(error);
		for (j = 0; j < events->len; j++)
		{
			AiEvent *event = g_ptr_array_index(events, j);

			/* An event that says nothing is not sent */
			g_assert_cmpstr(ai_event_get_text(event), !=, "");
			if (ai_event_get_kind(event) == AI_EVENT_TEXT_DELTA)
				g_string_append(text, ai_event_get_text(event));
			else if (ai_event_get_kind(event) == AI_EVENT_THINKING_DELTA)
				g_string_append(thinking, ai_event_get_text(event));
		}
	}
	g_assert_cmpstr(text->str, ==, turn->text);
	g_assert_cmpstr(thinking->str, ==, turn->thinking);
}

static void
test_result_cost_is_the_session_total(void)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	AiResponse *response = ai_response_new("id", "sonnet");
	const gchar *line =
		"{\"type\":\"result\",\"result\":\"done\","
		"\"session_id\":\"s1\",\"total_cost_usd\":0.0204,"
		"\"usage\":{\"input_tokens\":8,\"output_tokens\":1555,"
		"\"cache_read_input_tokens\":41233}}";

	parse_one_line(client, line, response);

	g_assert_cmpint(ai_response_get_session_cost_micros(response), ==, 20400);
	g_assert_cmpint(ai_response_get_cost_micros(response), ==, -1);

	g_object_unref(response);
	g_object_unref(client);
}

static void
test_json_result_cost_is_the_session_total(void)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	AiResponse *response;
	GError *error = NULL;

	response = klass->parse_json_output(AI_CLI_CLIENT(client),
		"{\"type\":\"result\",\"result\":\"done\","
		"\"session_id\":\"s1\",\"total_cost_usd\":1.5,"
		"\"usage\":{\"input_tokens\":8,\"output_tokens\":12}}",
		&error);
	g_assert_no_error(error);
	g_assert_nonnull(response);

	g_assert_cmpint(ai_response_get_session_cost_micros(response), ==, 1500000);
	g_assert_cmpint(ai_response_get_cost_micros(response), ==, -1);

	g_object_unref(response);
	g_object_unref(client);
}

/*
 * The response names the model that answered, not the alias the client was
 * given (VENTURE #1082): from the reply's own messages, else from what the
 * result line lists, else the setting.  Both parsers.
 */
static void
test_response_names_the_model_that_answered(void)
{
#define RESULT(more) "{\"type\":\"result\",\"result\":\"done\"," \
	"\"session_id\":\"s1\"" more "}"
#define SAYS(model, more) "{\"type\":\"assistant\"" more ",\"message\":{" \
	"\"role\":\"assistant\",\"model\":\"" model "\",\"content\":[" \
	"{\"type\":\"text\",\"text\":\"done\"}]}}\n"
#define USED ",\"modelUsage\":{" \
	"\"claude-haiku-4-5\":{\"inputTokens\":90,\"outputTokens\":3}," \
	"\"claude-opus-5-6[1m]\":{\"inputTokens\":2,\"outputTokens\":50}}"
	static const struct
	{
		const gchar *output;
		const gchar *model;
	} cases[] = {
		{ SAYS("claude-opus-5-6", "") RESULT(""), "claude-opus-5-6" },
		/* a sub-agent's words are not the reply's */
		{ SAYS("claude-opus-5-6", "")
		  SAYS("claude-haiku-4-5", ",\"parent_tool_use_id\":\"t1\"")
		  RESULT(USED), "claude-opus-5-6" },
		/* nor is a line the CLI made up itself */
		{ SAYS("claude-opus-5-5", "") SAYS("<synthetic>",
		  ",\"error\":\"server_error\"") RESULT(""), "claude-opus-5-5" },
		{ RESULT(USED), "claude-opus-5-6" },
		{ RESULT(",\"modelUsage\":{}"), "opus" },
		{ RESULT(",\"modelUsage\":7"), "opus" },
		{ RESULT(""), "opus" },
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
		AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
		g_autoptr(AiResponse) streamed = ai_response_new("id", "opus");
		g_autoptr(AiResponse) whole = NULL;
		g_auto(GStrv) lines = g_strsplit(cases[i].output, "\n", -1);
		g_autoptr(GError) error = NULL;
		gsize k;

		g_test_message("%s", cases[i].output);
		ai_cli_client_set_model(AI_CLI_CLIENT(client), "opus");

		whole = klass->parse_json_output(AI_CLI_CLIENT(client),
			cases[i].output, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(ai_response_get_model(whole), ==, cases[i].model);

		for (k = 0; lines[k] != NULL; k++)
			parse_one_line(client, lines[k], streamed);
		g_assert_cmpstr(ai_response_get_model(streamed), ==,
			cases[i].model);
		/* what the client asks for next is still the setting */
		g_assert_cmpstr(ai_cli_client_get_model(AI_CLI_CLIENT(client)),
			==, "opus");
	}
#undef RESULT
#undef SAYS
#undef USED
}

/*
 * total_cost_usd is whatever the CLI wrote: 1e400 reads as infinity and
 * 1e300 does not fit a gint64.  Neither may reach a float-to-int cast.
 * Both parsers.
 */
static void
test_result_unusable_cost(void)
{
	static const struct
	{
		const gchar *cost;
		gint64       micros;
	} cases[] = {
		{ "1e400", -1 },
		{ "-1e400", -1 },
		{ "-1.5", -1 },
		{ "1e300", G_MAXINT64 }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(AiClaudeCodeClient) stream_client = ai_claude_code_client_new();
		g_autoptr(AiClaudeCodeClient) json_client = ai_claude_code_client_new();
		AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(json_client);
		g_autoptr(AiResponse) stream_response = ai_response_new("id", "sonnet");
		g_autoptr(AiResponse) json_response = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *line = g_strdup_printf(
			"{\"type\":\"result\",\"result\":\"done\","
			"\"total_cost_usd\":%s}", cases[i].cost);

		parse_one_line(stream_client, line, stream_response);
		json_response = klass->parse_json_output(AI_CLI_CLIENT(json_client),
		                                         line, &error);
		g_assert_no_error(error);
		g_assert_nonnull(json_response);

		g_assert_cmpint(ai_response_get_session_cost_micros(stream_response),
		                ==, cases[i].micros);
		g_assert_cmpint(ai_response_get_session_cost_micros(json_response),
		                ==, cases[i].micros);
		if (cases[i].micros < 0)
		{
			g_assert_cmpfloat(ai_claude_code_client_get_total_cost(stream_client), ==, 0.0);
			g_assert_cmpfloat(ai_claude_code_client_get_total_cost(json_client), ==, 0.0);
		}
	}
}

/*
 * A turn the provider did not price reads as unknown, not as free.
 *
 * Zero would be indistinguishable from a turn that genuinely cost
 * nothing, and a caller summing costs would quietly report a fleet
 * spending nothing at all.
 */
static void
test_result_without_cost_is_unknown(void)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	AiResponse *response = ai_response_new("id", "sonnet");
	const gchar *line =
		"{\"type\":\"result\",\"result\":\"done\","
		"\"usage\":{\"input_tokens\":8,\"output_tokens\":12}}";

	parse_one_line(client, line, response);

	g_assert_cmpint(ai_response_get_cost_micros(response), ==, -1);
	g_assert_cmpint(ai_response_get_session_cost_micros(response), ==, -1);

	g_object_unref(response);
	g_object_unref(client);
}

/*
 * Drive both parsers against one result envelope and assert the
 * response text contains @needle. The json-schema path is the
 * whole-stdout parser as often as the stream one.
 */
static void
assert_structured_output_text(const gchar *line, const gchar *needle)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	AiResponse *stream_response = ai_response_new("id", "sonnet");
	AiResponse *json_response;
	GError *error = NULL;
	g_autofree gchar *stream_text = NULL;
	g_autofree gchar *json_text = NULL;

	parse_one_line(client, line, stream_response);
	stream_text = ai_response_get_text(stream_response);
	g_assert_nonnull(stream_text);
	g_assert_nonnull(strstr(stream_text, needle));

	g_assert_nonnull(klass->parse_json_output);
	json_response = klass->parse_json_output(AI_CLI_CLIENT(client),
	                                         line, &error);
	g_assert_no_error(error);
	g_assert_nonnull(json_response);
	json_text = ai_response_get_text(json_response);
	g_assert_nonnull(json_text);
	g_assert_nonnull(strstr(json_text, needle));

	g_object_unref(json_response);
	g_object_unref(stream_response);
	g_object_unref(client);
}

/*
 * A turn Claude Code itself says failed ends as an error, not a turn.
 *
 * When the login is gone the CLI does not exit before answering: it
 * writes a synthetic assistant message whose text is the failure, then a
 * result line with "is_error": true and "terminal_reason": "api_error",
 * and exits 1. The text was taken as the model's answer and the turn as
 * a normal end, so a consumer had nothing to tell a dead login from a
 * reply. These are the lines a real `claude -p --output-format
 * stream-json` wrote for a login that had reached its time limit (ids
 * and usage trimmed). The result's text is the reason the turn failed.
 */
#define LOGIN_ENDED_TEXT \
	"Failed to authenticate: this login reached its time limit and " \
	"cannot be renewed. Run `claude auth login` to sign in again, or use " \
	"`claude setup-token` and set CLAUDE_CODE_OAUTH_TOKEN for unattended " \
	"jobs"

static const gchar *LOGIN_ENDED_ASSISTANT =
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m1\","
	"\"model\":\"<synthetic>\",\"role\":\"assistant\","
	"\"stop_reason\":\"stop_sequence\",\"type\":\"message\","
	"\"content\":[{\"type\":\"text\",\"text\":\"" LOGIN_ENDED_TEXT "\"}]},"
	"\"session_id\":\"s1\",\"error\":\"authentication_failed\","
	"\"is_api_error_message\":true}";

static const gchar *LOGIN_ENDED_RESULT =
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":true,"
	"\"duration_api_ms\":0,\"stop_reason\":\"stop_sequence\","
	"\"session_id\":\"s1\",\"total_cost_usd\":0,"
	"\"terminal_reason\":\"api_error\",\"api_error_status\":null,"
	"\"result\":\"" LOGIN_ENDED_TEXT "\"}";

/*
 * Parse @line as a streamed line and as --output-format json, and
 * return each path's error.  Both must refuse the line.
 */
static void
parse_failed_result(AiClaudeCodeClient *client, const gchar *line,
                    GError **stream_error, GError **json_error)
{
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiResponse) stream_response = ai_response_new("id", "sonnet");
	g_autoptr(GPtrArray) events = g_ptr_array_new_with_free_func(
		(GDestroyNotify)ai_event_unref);
	AiResponse *json_response;

	g_assert_false(klass->parse_stream_events(AI_CLI_CLIENT(client), line,
	                                          stream_response, events,
	                                          stream_error));

	json_response = klass->parse_json_output(AI_CLI_CLIENT(client), line,
	                                         json_error);
	g_assert_null(json_response);
}

static void
test_result_is_error_ends_the_turn_as_an_error(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(AiResponse) stream_response = ai_response_new("id", "sonnet");
	g_autoptr(GError) stream_error = NULL;
	g_autoptr(GError) json_error = NULL;

	/* streamed: the assistant line is still read as it arrives */
	parse_one_line(client, LOGIN_ENDED_ASSISTANT, stream_response);

	parse_failed_result(client, LOGIN_ENDED_RESULT,
	                    &stream_error, &json_error);
	g_assert_error(stream_error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_cmpstr(stream_error->message, ==,
	                "CLI error: " LOGIN_ENDED_TEXT);
	g_assert_error(json_error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_cmpstr(json_error->message, ==,
	                "CLI error: " LOGIN_ENDED_TEXT);
}

/*
 * Claude Code 2.1.337 ends a run cut off by --max-turns with a result
 * line that has no "result": the reason is in "errors".  Captured from
 * `claude -p --output-format json --max-turns 1` on a prompt that asks
 * for a tool call (usage and stats trimmed).
 */
#define MAX_TURNS_RESULT \
	"{\"duration_api_ms\":1214,\"stop_reason\":\"tool_use\"," \
	"\"session_id\":\"b8794a35-21b8-4dfa-8c30-5a22d3382a7e\"," \
	"\"total_cost_usd\":0.0036157600000000004," \
	"\"permission_denials\":[],\"terminal_reason\":\"max_turns\"," \
	"\"is_error\":true,\"num_turns\":2,\"subtype\":\"error_max_turns\"," \
	"\"errors\":[\"Reached maximum number of turns (1)\"]," \
	"\"type\":\"result\",\"duration_ms\":3891," \
	"\"uuid\":\"797e3fd9-f62e-472e-818d-00f406b6e47c\"}"

static void
test_result_errors_is_the_reason(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(GError) stream_error = NULL;
	g_autoptr(GError) json_error = NULL;

	parse_failed_result(client, MAX_TURNS_RESULT, &stream_error, &json_error);
	g_assert_error(stream_error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_cmpstr(stream_error->message, ==,
	                "CLI error: Reached maximum number of turns (1)");
	g_assert_error(json_error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_cmpstr(json_error->message, ==,
	                "CLI error: Reached maximum number of turns (1)");
}

/* "errors" comes before "result", and every entry is kept. */
static void
test_result_errors_win_over_result(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(GError) stream_error = NULL;
	g_autoptr(GError) json_error = NULL;

	parse_failed_result(client,
		"{\"type\":\"result\",\"subtype\":\"error_during_execution\","
		"\"is_error\":true,\"result\":\"partial\","
		"\"errors\":[\"first\",\"\",\"second\"],\"session_id\":\"s1\"}",
		&stream_error, &json_error);
	g_assert_cmpstr(stream_error->message, ==, "CLI error: first; second");
	g_assert_cmpstr(json_error->message, ==, "CLI error: first; second");
}

/* With neither "errors" nor "result", the subtype is the reason. */
static void
test_result_subtype_is_the_last_reason(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(GError) stream_error = NULL;
	g_autoptr(GError) json_error = NULL;

	parse_failed_result(client,
		"{\"type\":\"result\",\"subtype\":\"error_during_execution\","
		"\"is_error\":true,\"result\":\"\",\"errors\":[],"
		"\"session_id\":\"s1\"}",
		&stream_error, &json_error);
	g_assert_cmpstr(stream_error->message, ==,
	                "CLI error: error_during_execution");
	g_assert_cmpstr(json_error->message, ==,
	                "CLI error: error_during_execution");
}

/* A failed result that names no reason is quoted. */
static void
test_result_without_reason_is_quoted(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(GError) stream_error = NULL;
	g_autoptr(GError) json_error = NULL;

	parse_failed_result(client,
		"{\"type\":\"result\",\"is_error\":true,\"session_id\":\"s1\"}",
		&stream_error, &json_error);
	g_assert_cmpstr(stream_error->message, ==,
		"CLI error: Unknown error: "
		"{\"type\":\"result\",\"is_error\":true,\"session_id\":\"s1\"}");
	g_assert_cmpstr(json_error->message, ==, stream_error->message);
}

/*
 * The whole turn, through a fake claude that prints a canned stdout and
 * exits with a canned status.  Each run appends a line to "runs", so a
 * test can tell whether the empty-result re-prompt ran a second claude.
 */
#define FAKE_CLAUDE                                                 \
	"#!/bin/sh\n"                                                   \
	"d='%s'\n"                                                      \
	"echo run >> \"$d/runs\"\n"                                     \
	"IFS= read -r first || true\n"                                  \
	"cat \"$d/stdout\"\n"                                           \
	"exit $(cat \"$d/exit\")\n"

typedef enum
{
	TURN_SYNC,
	TURN_CHAT,
	TURN_STREAM
} TurnMode;

typedef struct
{
	gboolean    done;
	AiResponse *response;
	GError     *error;
} TurnResult;

static void
on_turn_chat(GObject *source, GAsyncResult *res, gpointer user_data)
{
	TurnResult *result = user_data;

	result->response = ai_provider_chat_finish(AI_PROVIDER(source), res,
	                                           &result->error);
	result->done = TRUE;
}

static void
on_turn_stream(GObject *source, GAsyncResult *res, gpointer user_data)
{
	TurnResult *result = user_data;

	result->response = ai_streamable_chat_stream_finish(
		AI_STREAMABLE(source), res, &result->error);
	result->done = TRUE;
}

static void
write_turn_file(const gchar *dir, const gchar *name, const gchar *contents)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents(path, contents, -1, &error);
	g_assert_no_error(error);
}

/*
 * Run one turn against the fake claude.  Returns how many times claude
 * was started.
 */
static guint
run_fake_turn_on(AiClaudeCodeClient *client, TurnMode mode,
                 const gchar *stdout_text, gint exit_status,
                 TurnResult *result)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-cc-turn-XXXXXX", NULL);
	g_autofree gchar *cli = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *exit_text = NULL;
	g_autofree gchar *runs_path = NULL;
	g_autofree gchar *runs = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("hi");
	GList messages = { message, NULL, NULL };
	gint64 deadline;

	g_assert_nonnull(dir);
	cli = g_build_filename(dir, "claude", NULL);
	script = g_strdup_printf(FAKE_CLAUDE, dir);
	write_turn_file(dir, "claude", script);
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	write_turn_file(dir, "stdout", stdout_text);
	exit_text = g_strdup_printf("%d\n", exit_status);
	write_turn_file(dir, "exit", exit_text);

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 20000);
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), TRUE);

	switch (mode)
	{
		case TURN_SYNC:
			result->response = ai_cli_client_chat_sync(
				AI_CLI_CLIENT(client), &messages, NULL, &result->error);
			result->done = TRUE;
			break;
		case TURN_CHAT:
			ai_provider_chat_async(AI_PROVIDER(client), &messages, NULL, 64,
			                       NULL, NULL, on_turn_chat, result);
			break;
		case TURN_STREAM:
			ai_streamable_chat_stream_async(AI_STREAMABLE(client), &messages,
			                                NULL, 64, NULL, NULL,
			                                on_turn_stream, result);
			break;
	}

	deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (!result->done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(result->done);

	runs_path = g_build_filename(dir, "runs", NULL);
	g_assert_true(g_file_get_contents(runs_path, &runs, NULL, NULL));
	lines = g_strsplit(runs, "\n", -1);
	return g_strv_length(lines) - 1;
}

/* run_fake_turn_on() with a client of its own. */
static guint
run_fake_turn(TurnMode mode, const gchar *stdout_text, gint exit_status,
              TurnResult *result)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();

	return run_fake_turn_on(client, mode, stdout_text, exit_status, result);
}

typedef struct
{
	const gchar *path;
	TurnMode     mode;
	gint         exit_status;
} FailedTurn;

static const FailedTurn failed_turns[] = {
	{ "/ai-glib/claude-code-client/failed-turn/sync", TURN_SYNC, 1 },
	{ "/ai-glib/claude-code-client/failed-turn/chat", TURN_CHAT, 1 },
	{ "/ai-glib/claude-code-client/failed-turn/stream", TURN_STREAM, 1 },
	/*
	 * The result line alone says the turn failed.  With a clean exit its
	 * empty "result" must not be taken for a tool-only answer and
	 * re-prompted for a summary.
	 */
	{ "/ai-glib/claude-code-client/failed-turn/chat-exit-0", TURN_CHAT, 0 }
};

/* A failed turn reports Claude Code's reason, on every path. */
static void
test_failed_turn_reports_the_reason(gconstpointer data)
{
	const FailedTurn *turn = data;
	TurnResult result = { FALSE, NULL, NULL };
	guint runs;

	runs = run_fake_turn(turn->mode, MAX_TURNS_RESULT "\n",
	                     turn->exit_status, &result);

	g_assert_null(result.response);
	g_assert_error(result.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	/*
	 * A non-zero exit adds its status after the reason (VENTURE #205),
	 * except on the stream, which reports the failed line as soon as it
	 * reads it -- before the CLI has exited.
	 */
	if (turn->exit_status != 0 && turn->mode != TURN_STREAM)
		g_assert_cmpstr(result.error->message, ==,
		                "CLI error: Reached maximum number of turns (1) "
		                "(exit 1)");
	else
		g_assert_cmpstr(result.error->message, ==,
		                "CLI error: Reached maximum number of turns (1)");
	g_assert_cmpuint(runs, ==, 1);
	g_clear_error(&result.error);
}

/*
 * A turn that succeeded with no text is still re-prompted for a summary,
 * and answered with the fallback when the re-prompt has none either.
 */
static void
test_empty_result_is_reprompted(void)
{
	TurnResult result = { FALSE, NULL, NULL };
	g_autofree gchar *text = NULL;
	guint runs;

	runs = run_fake_turn(TURN_CHAT,
		"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
		"\"result\":\"\",\"session_id\":\"s1\"}\n", 0, &result);

	g_assert_no_error(result.error);
	g_assert_nonnull(result.response);
	text = ai_response_get_text(result.response);
	g_assert_cmpstr(text, ==,
	                "(completed tool operations \xe2\x80\x94 no text summary was provided)");
	g_assert_cmpuint(runs, ==, 2);
	g_object_unref(result.response);
}

/* And a result that did not fail is still an ordinary end of turn. */
static void
test_result_without_is_error_ends_the_turn(void)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	AiResponse *stream_response = ai_response_new("id", "sonnet");
	AiResponse *json_response;
	GError *error = NULL;
	const gchar *line =
		"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
		"\"session_id\":\"s1\",\"result\":\"fine\"}";

	parse_one_line(client, line, stream_response);
	g_assert_cmpint(ai_response_get_stop_reason(stream_response), ==,
	                AI_STOP_REASON_END_TURN);

	json_response = klass->parse_json_output(AI_CLI_CLIENT(client), line,
	                                         &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_response_get_stop_reason(json_response), ==,
	                AI_STOP_REASON_END_TURN);

	g_object_unref(json_response);
	g_object_unref(stream_response);
	g_object_unref(client);
}

/*
 * With --json-schema the CLI puts the constrained JSON in
 * "structured_output" and leaves "result" empty. A caller who asked
 * for a schema reads the response text and must get that JSON back,
 * not nothing.
 */
static void
test_result_structured_output_is_the_text(void)
{
	assert_structured_output_text(
		"{\"type\":\"result\",\"result\":\"\","
		"\"structured_output\":{\"hawkseer\":1,\"findings\":[{\"id\":1}]},"
		"\"session_id\":\"s1\",\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}",
		"\"hawkseer\"");
}

/*
 * A schema may root an array. Restricting the read to JSON objects
 * would drop that value the same way an empty result does.
 */
static void
test_result_structured_output_array_is_the_text(void)
{
	assert_structured_output_text(
		"{\"type\":\"result\",\"result\":\"\","
		"\"structured_output\":[\"alpha\",\"beta\"]}",
		"\"alpha\"");
}

/*
 * structured_output is the constrained answer even when result also
 * carries prose. Taking result instead would ignore the schema.
 */
static void
test_result_structured_output_wins_over_result(void)
{
	assert_structured_output_text(
		"{\"type\":\"result\",\"result\":\"prose\","
		"\"structured_output\":{\"hawkseer\":1}}",
		"\"hawkseer\"");
}

/*
 * A wrong-typed structured_output must not abort. JSON null is
 * absent; a number is still a node and becomes the text.
 */
static void
test_result_structured_output_wrong_type_does_not_abort(void)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	AiResponse *response = ai_response_new("id", "sonnet");
	g_autofree gchar *text = NULL;

	parse_one_line(client,
		"{\"type\":\"result\",\"result\":\"\","
		"\"structured_output\":null}",
		response);
	g_assert_null(ai_response_get_text(response));

	g_object_unref(response);
	response = ai_response_new("id", "sonnet");
	parse_one_line(client,
		"{\"type\":\"result\",\"result\":\"\","
		"\"structured_output\":7}",
		response);
	text = ai_response_get_text(response);
	g_assert_nonnull(text);
	g_assert_nonnull(strstr(text, "7"));

	g_object_unref(response);
	g_object_unref(client);
}

/*
 * One invocation of the fake claude. Arguments are one per line, stdin is
 * drained before any stdout, and the first run mints a session id the
 * client will pass back as --resume.
 */
#define RESUME_FAKE_CLAUDE                                          \
	"#!/bin/bash\n"                                                 \
	"set -euo pipefail\n"                                           \
	"dir='%s'\n"                                                    \
	"n=0\n"                                                         \
	"if [[ -f \"$dir/count\" ]]; then\n"                            \
	"    n=$(<\"$dir/count\")\n"                                    \
	"fi\n"                                                          \
	"n=$((n + 1))\n"                                                \
	"printf '%%s\\n' \"$n\" > \"$dir/count\"\n"                     \
	"printf '%%s\\n' \"$@\" > \"$dir/argv-$n\"\n"                   \
	"cat > \"$dir/stdin-$n\"\n"                                     \
	"if [[ \"$n\" -eq 1 ]]; then\n"                                 \
	"    printf '%%s\\n' "                                          \
	    "'{\"type\":\"result\",\"subtype\":\"success\","            \
	    "\"is_error\":false,\"result\":\"ready\","                  \
	    "\"session_id\":\"sess-keep-prompt\"}'\n"                   \
	"else\n"                                                        \
	"    printf '%%s\\n' "                                          \
	    "'{\"type\":\"result\",\"subtype\":\"success\","            \
	    "\"is_error\":false,\"result\":\"kept\","                   \
	    "\"session_id\":\"sess-keep-prompt\"}'\n"                   \
	"fi\n"

/* The word after @needle in a file of one argument per line, or NULL. */
static const gchar *
line_after(gchar **lines, const gchar *needle)
{
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		if (g_strcmp0(lines[i], needle) == 0)
			return lines[i + 1];
		if (g_str_has_prefix(lines[i], needle) &&
		    lines[i][strlen(needle)] == '=')
			return lines[i] + strlen(needle) + 1;
	}

	return NULL;
}

/*
 * A resume carries --resume and omits --system-prompt-file.
 *
 * The fake claude records each argv. The first turn starts the session
 * and writes the prompt file. The second is --resume of the id that
 * turn reported. The session already has the prompt, so that command
 * line leaves the flag off. The prompt file is removed at the start of
 * the next build, so its contents are read before the second turn.
 * No real CLI and no API call.
 */
static void
test_resume_does_not_resend_system_prompt(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-cc-resume-XXXXXX", NULL);
	g_autofree gchar *cli = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *argv1_path = NULL;
	g_autofree gchar *argv1_text = NULL;
	g_autofree gchar *argv2_path = NULL;
	g_autofree gchar *argv2_text = NULL;
	g_autofree gchar *prompt_text = NULL;
	g_auto(GStrv) first_lines = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(AiMessage) first_msg = ai_message_new_user("say ready");
	g_autoptr(AiMessage) second_msg = ai_message_new_user("again");
	g_autoptr(AiResponse) first = NULL;
	g_autoptr(AiResponse) second = NULL;
	g_autoptr(GError) error = NULL;
	GList first_messages = { first_msg, NULL, NULL };
	GList second_messages = { second_msg, NULL, NULL };
	const gchar *prompt = "The secret token is resume-token-9f3a.";
	const gchar *flag_path;

	g_assert_nonnull(dir);
	cli = g_build_filename(dir, "claude", NULL);
	script = g_strdup_printf(RESUME_FAKE_CLAUDE, dir);
	write_turn_file(dir, "claude", script);
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 20000);
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), TRUE);
	ai_cli_client_set_system_prompt(AI_CLI_CLIENT(client), prompt);

	first = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), &first_messages,
	                                NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(first);
	g_assert_cmpstr(ai_cli_client_get_session_id(AI_CLI_CLIENT(client)),
	                ==, "sess-keep-prompt");

	argv1_path = g_build_filename(dir, "argv-1", NULL);
	g_assert_true(g_file_get_contents(argv1_path, &argv1_text, NULL, &error));
	g_assert_no_error(error);
	first_lines = g_strsplit(argv1_text, "\n", -1);
	flag_path = line_after(first_lines, "--system-prompt-file");
	g_assert_nonnull(flag_path);
	g_assert_true(g_file_get_contents(flag_path, &prompt_text, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(prompt_text, ==, prompt);

	second = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), &second_messages,
	                                 NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(second);

	argv2_path = g_build_filename(dir, "argv-2", NULL);
	g_assert_true(g_file_get_contents(argv2_path, &argv2_text, NULL, &error));
	g_assert_no_error(error);
	lines = g_strsplit(argv2_text, "\n", -1);
	g_assert_cmpstr(line_after(lines, "--resume"), ==, "sess-keep-prompt");
	g_assert_null(line_after(lines, "--system-prompt-file"));
}

/* TRUE when @text says the CLI has no login. */
static gboolean
text_says_not_logged_in(const gchar *text)
{
	g_autofree gchar *lower = NULL;

	if (text == NULL)
		return FALSE;

	lower = g_ascii_strdown(text, -1);
	return strstr(lower, "not logged") != NULL
	    || strstr(lower, "not signed") != NULL
	    || strstr(lower, "sign in") != NULL
	    || strstr(lower, "login") != NULL
	    || strstr(lower, "log in") != NULL;
}

/*
 * Ask `claude auth status` whether this machine has a login.
 * Unknown output is not a login: the caller skips rather than spending
 * a turn it cannot tell is authenticated.
 */
static gboolean
claude_reports_logged_in(const gchar *claude)
{
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *lower = NULL;
	const gchar *argv[4];

	argv[0] = claude;
	argv[1] = "auth";
	argv[2] = "status";
	argv[3] = NULL;

	proc = g_subprocess_newv((const gchar * const *)argv,
	                         G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                         G_SUBPROCESS_FLAGS_STDERR_PIPE,
	                         &error);
	if (proc == NULL)
		return FALSE;

	if (!g_subprocess_communicate_utf8(proc, NULL, NULL, &out, &err, &error))
		return FALSE;

	lower = g_ascii_strdown(out != NULL ? out : "", -1);
	if (strstr(lower, "\"loggedin\": true") != NULL
	    || strstr(lower, "\"loggedin\":true") != NULL
	    || strstr(lower, "\"logged_in\": true") != NULL
	    || strstr(lower, "\"logged_in\":true") != NULL)
		return TRUE;

	if (text_says_not_logged_in(out) || text_says_not_logged_in(err))
		return FALSE;

	/* A status command this CLI does not have is not a login. */
	return FALSE;
}

/*
 * A real resumed Claude Code session still has the system prompt.
 *
 * The token exists only in the prompt file this client writes. The
 * first turn starts the session; the second resumes it and is asked
 * for the token. This spends API calls, so it does not run unless
 * AI_GLIB_LIVE_TESTS=1. A missing CLI or a missing login is a skip,
 * not a pass and not a failure.
 */
static void
test_resumed_session_keeps_system_prompt(void)
{
	const gchar *live = g_getenv("AI_GLIB_LIVE_TESTS");
	g_autofree gchar *claude = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *prompt = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *reply = NULL;
	g_autoptr(AiClaudeCodeClient) client = NULL;
	g_autoptr(AiMessage) first_msg = NULL;
	g_autoptr(AiMessage) second_msg = NULL;
	g_autoptr(AiResponse) first = NULL;
	g_autoptr(AiResponse) second = NULL;
	g_autoptr(GError) error = NULL;
	GList first_messages;
	GList second_messages;

	if (g_strcmp0(live, "1") != 0)
	{
		g_test_skip("AI_GLIB_LIVE_TESTS=1 is not set; "
		            "this test calls the real claude CLI");
		return;
	}

	claude = g_find_program_in_path("claude");
	if (claude == NULL)
	{
		g_test_skip("claude CLI is not on PATH");
		return;
	}

	if (!claude_reports_logged_in(claude))
	{
		g_test_skip("claude CLI is not logged in");
		return;
	}

	token = g_uuid_string_random();
	prompt = g_strdup_printf(
		"You have one secret token. The token is exactly %s. "
		"If asked for the token, reply with the token and nothing else.",
		token);
	dir = g_dir_make_tmp("ai-cc-live-XXXXXX", NULL);
	g_assert_nonnull(dir);

	client = ai_claude_code_client_new();
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), claude);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 180000);
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), TRUE);
	ai_cli_client_set_system_prompt(AI_CLI_CLIENT(client), prompt);
	g_object_set(client, "bare", TRUE, "tools-disabled", TRUE, NULL);

	first_msg = ai_message_new_user("Reply with the single word ready.");
	first_messages.data = first_msg;
	first_messages.next = NULL;
	first_messages.prev = NULL;
	first = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), &first_messages,
	                                NULL, &error);
	if (error != NULL && text_says_not_logged_in(error->message))
	{
		g_test_skip("claude CLI is not logged in");
		return;
	}
	g_assert_no_error(error);
	g_assert_nonnull(first);
	g_assert_nonnull(ai_cli_client_get_session_id(AI_CLI_CLIENT(client)));

	second_msg = ai_message_new_user(
		"What is the secret token from your system prompt? "
		"Reply with only the token.");
	second_messages.data = second_msg;
	second_messages.next = NULL;
	second_messages.prev = NULL;
	second = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), &second_messages,
	                                 NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(second);
	reply = ai_response_get_text(second);
	g_assert_nonnull(reply);
	g_assert_nonnull(strstr(reply, token));
}


/*
 * A turn's text, every block of it (ai-glib #23).
 *
 * A Claude Code turn writes a sentence, calls a tool, and then writes
 * its answer; the `result` line's "result" holds only that last
 * message.  Every stretch of text the turn wrote is in the response, in
 * order, one block each, on every path.  The fake prints the same
 * stream-json transcript whatever it is asked, so the three paths read
 * the same turn.
 */
#define TURN_TEXT_INIT \
	"{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s23\"}\n"
#define TURN_TEXT_TOOL \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"content\":" \
	"[{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"Read\"," \
	"\"input\":{\"file_path\":\"/x\"}}]}}\n" \
	"{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"tool_result\"," \
	"\"tool_use_id\":\"toolu_1\",\"content\":\"file contents\"}]}}\n"
#define TURN_TEXT_RESULT(text) \
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false," \
	"\"result\":\"" text "\",\"session_id\":\"s23\",\"num_turns\":2," \
	"\"usage\":{\"input_tokens\":3,\"output_tokens\":4}," \
	"\"total_cost_usd\":0.25}\n"

#define TURN_TEXT_SPLIT \
	TURN_TEXT_INIT \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Let me read the file.\"}]}}\n" \
	TURN_TEXT_TOOL \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m2\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"It holds the answer.\"}]}}\n" \
	TURN_TEXT_RESULT("It holds the answer.")

#define TURN_TEXT_NONE \
	TURN_TEXT_INIT \
	TURN_TEXT_TOOL \
	TURN_TEXT_RESULT("Only the result.")

typedef struct
{
	const gchar *path;
	TurnMode     mode;
} TextTurn;

static const TextTurn split_turns[] = {
	{ "/ai-glib/claude-code-client/turn-text/every-block/sync", TURN_SYNC },
	{ "/ai-glib/claude-code-client/turn-text/every-block/chat", TURN_CHAT },
	{ "/ai-glib/claude-code-client/turn-text/every-block/stream", TURN_STREAM }
};

static const TextTurn result_turns[] = {
	{ "/ai-glib/claude-code-client/turn-text/result-when-none/sync", TURN_SYNC },
	{ "/ai-glib/claude-code-client/turn-text/result-when-none/chat", TURN_CHAT },
	{ "/ai-glib/claude-code-client/turn-text/result-when-none/stream", TURN_STREAM }
};

/* The text of each content block of @response, in order. */
static GPtrArray *
response_block_texts(AiResponse *response)
{
	GPtrArray *texts = g_ptr_array_new_with_free_func(g_free);
	GList *l;

	for (l = ai_response_get_content_blocks(response); l != NULL; l = l->next)
	{
		g_assert_true(AI_IS_TEXT_CONTENT(l->data));
		g_ptr_array_add(texts, g_strdup(
			ai_text_content_get_text(AI_TEXT_CONTENT(l->data))));
	}

	return texts;
}

/* Text, a tool call, more text: both stretches, in order, one block each. */
static void
test_turn_text_every_block(gconstpointer data)
{
	const TextTurn *turn = data;
	TurnResult result = { FALSE, NULL, NULL };
	g_autoptr(GPtrArray) texts = NULL;
	guint runs;

	runs = run_fake_turn(turn->mode, TURN_TEXT_SPLIT, 0, &result);

	g_assert_no_error(result.error);
	g_assert_nonnull(result.response);
	texts = response_block_texts(result.response);
	g_assert_cmpuint(texts->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(texts, 0), ==, "Let me read the file.");
	g_assert_cmpstr(g_ptr_array_index(texts, 1), ==, "It holds the answer.");
	/* The envelope is still read for the rest of the response. */
	g_assert_cmpint(ai_response_get_session_cost_micros(result.response), ==,
	                250000);
	g_assert_cmpuint(runs, ==, 1);
	g_object_unref(result.response);
}

/* A turn that wrote no text of its own is still answered by "result". */
static void
test_turn_text_result_when_none(gconstpointer data)
{
	const TextTurn *turn = data;
	TurnResult result = { FALSE, NULL, NULL };
	g_autoptr(GPtrArray) texts = NULL;
	guint runs;

	runs = run_fake_turn(turn->mode, TURN_TEXT_NONE, 0, &result);

	g_assert_no_error(result.error);
	g_assert_nonnull(result.response);
	texts = response_block_texts(result.response);
	g_assert_cmpuint(texts->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(texts, 0), ==, "Only the result.");
	g_assert_cmpuint(runs, ==, 1);
	g_object_unref(result.response);
}

/*
 * A sub-agent's forwarded text (--forward-subagent-text: parent_tool_use_id
 * set) is the sub-agent talking to the model, not the reply.
 */
static void
test_turn_text_skips_subagent_text(void)
{
	TurnResult result = { FALSE, NULL, NULL };
	g_autoptr(GPtrArray) texts = NULL;

	run_fake_turn(TURN_STREAM,
		TURN_TEXT_INIT
		"{\"type\":\"assistant\",\"parent_tool_use_id\":\"toolu_9\","
		"\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"inner\"}]}}\n"
		"{\"type\":\"assistant\",\"parent_tool_use_id\":null,"
		"\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"outer\"}]}}\n"
		TURN_TEXT_RESULT("outer"), 0, &result);

	g_assert_no_error(result.error);
	texts = response_block_texts(result.response);
	g_assert_cmpuint(texts->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(texts, 0), ==, "outer");
	g_object_unref(result.response);
}

/*
 * Text, a tool call, more text, then a blocking Stop hook and its "ok"
 * (Zach, 2026-12-10): a block closes only at a tool call, so the turn is
 * exactly two blocks -- what it said before the tool, and the answer
 * with the "ok" joined to it a blank line apart, as clawtilla VENTURE
 * #231 joined it.  The Stop hook line is the one Claude Code wrote in
 * tests/fixtures/claude-code-stop-hook-block.jsonl.
 */
#define TURN_TEXT_STOP_HOOK \
	TURN_TEXT_INIT \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Looking.\"}]}}\n" \
	TURN_TEXT_TOOL \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m2\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Yellow.\"}]}}\n" \
	"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Stop hook feedback:\\nStop gate: " \
	"reply with just the word ok to confirm.\"}]}}\n" \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m3\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"ok\"}]}}\n" \
	TURN_TEXT_RESULT("ok")

static const TextTurn stop_hook_turns[] = {
	{ "/ai-glib/claude-code-client/turn-text/stop-hook-after-tool/sync", TURN_SYNC },
	{ "/ai-glib/claude-code-client/turn-text/stop-hook-after-tool/chat", TURN_CHAT },
	{ "/ai-glib/claude-code-client/turn-text/stop-hook-after-tool/stream", TURN_STREAM }
};

static void
test_turn_text_stop_hook_after_tool(gconstpointer data)
{
	const TextTurn *turn = data;
	TurnResult result = { FALSE, NULL, NULL };
	g_autoptr(GPtrArray) texts = NULL;

	run_fake_turn(turn->mode, TURN_TEXT_STOP_HOOK, 0, &result);

	g_assert_no_error(result.error);
	g_assert_nonnull(result.response);
	texts = response_block_texts(result.response);
	g_assert_cmpuint(texts->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(texts, 0), ==, "Looking.");
	g_assert_cmpstr(g_ptr_array_index(texts, 1), ==, "Yellow.\n\nok");
	g_object_unref(result.response);
}

#define TURN_STOP_HOOK_LINE(why) \
	"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Stop hook feedback:\\n" why "\"}]}}\n"

#define TURN_TEXT_STOP_HOOK_CITE \
	TURN_TEXT_INIT \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Draft one.\"}]}}\n" \
	TURN_STOP_HOOK_LINE("cite-gate: refused") \
	TURN_TEXT_TOOL \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m2\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Draft two.\"}]}}\n" \
	TURN_STOP_HOOK_LINE("cite-gate: refused") \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m3\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"The answer [1].\"}]}}\n" \
	TURN_TEXT_RESULT("The answer [1].")

#define TURN_TEXT_STOP_HOOK_SILENT \
	TURN_TEXT_INIT \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Draft one.\"}]}}\n" \
	TURN_STOP_HOOK_LINE("cite-gate: refused") \
	TURN_TEXT_RESULT("")

typedef struct
{
	const gchar *path;
	TurnMode     mode;
	const gchar *transcript;
	const gchar *reply;
} DropTurn;

static const DropTurn drop_turns[] = {
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/one/sync", TURN_SYNC,
	  TURN_TEXT_STOP_HOOK, "ok" },
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/one/chat", TURN_CHAT,
	  TURN_TEXT_STOP_HOOK, "ok" },
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/one/stream", TURN_STREAM,
	  TURN_TEXT_STOP_HOOK, "ok" },
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/cite/sync", TURN_SYNC,
	  TURN_TEXT_STOP_HOOK_CITE, "The answer [1]." },
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/cite/chat", TURN_CHAT,
	  TURN_TEXT_STOP_HOOK_CITE, "The answer [1]." },
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/cite/stream", TURN_STREAM,
	  TURN_TEXT_STOP_HOOK_CITE, "The answer [1]." },
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/silent/sync", TURN_SYNC,
	  TURN_TEXT_STOP_HOOK_SILENT, NULL },
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/silent/chat", TURN_CHAT,
	  TURN_TEXT_STOP_HOOK_SILENT,
	  "(completed tool operations — no text summary was provided)" },
	{ "/ai-glib/claude-code-client/turn-text/drop-refused/silent/stream", TURN_STREAM,
	  TURN_TEXT_STOP_HOOK_SILENT, NULL }
};

static void
test_turn_text_drop_refused(gconstpointer data)
{
	const DropTurn *turn = data;
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	TurnResult result = { FALSE, NULL, NULL };
	g_autoptr(GPtrArray) texts = NULL;

	g_object_set(client, "drop-refused-drafts", TRUE, NULL);
	run_fake_turn_on(client, turn->mode, turn->transcript, 0, &result);

	g_assert_no_error(result.error);
	g_assert_nonnull(result.response);
	texts = response_block_texts(result.response);
	if (turn->reply == NULL)
	{
		g_assert_cmpuint(texts->len, ==, 0);
	}
	else
	{
		g_assert_cmpuint(texts->len, ==, 1);
		g_assert_cmpstr(g_ptr_array_index(texts, 0), ==, turn->reply);
	}
	g_object_unref(result.response);
}

/*
 * The hook that refuses every draft: with drafts dropped the turn has no
 * reply, and the non-streaming path says why too.
 */
static void
test_drop_refused_drafts_block_cap_sync(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	TurnResult result = { FALSE, NULL, NULL };
	g_autofree gchar *recording = NULL;

	g_assert_true(g_file_get_contents(
		"tests/fixtures/claude-code-stop-hook-block-cap.jsonl",
		&recording, NULL, NULL));

	g_object_set(client, "drop-refused-drafts", TRUE, NULL);
	g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE,
	                      "*session s-stop-cap*stop-hook-block-cap*");
	run_fake_turn_on(client, TURN_SYNC, recording, 0, &result);
	g_test_assert_expected_messages();

	g_assert_no_error(result.error);
	g_assert_nonnull(result.response);
	g_assert_null(ai_response_get_content_blocks(result.response));
	g_object_unref(result.response);
}

/*
 * The cap is data on the response, on every path (VENTURE #975): a
 * consumer that sends nothing for an empty reply can say why.
 */
typedef struct
{
	const gchar *path;
	TurnMode mode;
	gboolean drop;
} CapTurn;

static const CapTurn cap_turns[] = {
	{ "/ai-glib/claude-code-client/stop-hook-capped/drop/sync", TURN_SYNC, TRUE },
	{ "/ai-glib/claude-code-client/stop-hook-capped/drop/chat", TURN_CHAT, TRUE },
	{ "/ai-glib/claude-code-client/stop-hook-capped/drop/stream", TURN_STREAM, TRUE },
	{ "/ai-glib/claude-code-client/stop-hook-capped/keep/sync", TURN_SYNC, FALSE },
	{ "/ai-glib/claude-code-client/stop-hook-capped/keep/chat", TURN_CHAT, FALSE },
	{ "/ai-glib/claude-code-client/stop-hook-capped/keep/stream", TURN_STREAM, FALSE }
};

static void
test_stop_hook_capped(gconstpointer data)
{
	const CapTurn *turn = data;
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	TurnResult result = { FALSE, NULL, NULL };
	g_autofree gchar *recording = NULL;
	g_autofree gchar *text = NULL;
	guint runs;

	g_assert_true(g_file_get_contents(
		"tests/fixtures/claude-code-stop-hook-block-cap.jsonl",
		&recording, NULL, NULL));

	g_object_set(client, "drop-refused-drafts", turn->drop, NULL);
	runs = run_fake_turn_on(client, turn->mode, recording, 0, &result);

	g_assert_no_error(result.error);
	g_assert_nonnull(result.response);
	g_assert_true(ai_response_get_stop_hook_capped(result.response));

	/* Kept, the drafts are the reply; dropped, there is none, and the
	 * asynchronous path asks for no summary of them (one run). */
	text = ai_response_get_text(result.response);
	if (turn->drop)
		g_assert_null(text);
	else
		g_assert_nonnull(text);
	g_assert_cmpuint(runs, ==, 1);
	g_object_unref(result.response);
}

/*
 * A refusal that was answered is no cap, and neither is a sub-agent's
 * own hook giving up: that is not about this reply.
 */
static void
test_stop_hook_not_capped(gconstpointer data)
{
	const TextTurn *turn = data;
	const gchar *transcripts[] = {
		TURN_TEXT_STOP_HOOK,
		TURN_TEXT_INIT
		"{\"type\":\"system\",\"subtype\":\"notification\","
		"\"key\":\"stop-hook-block-cap\",\"text\":\"inner\","
		"\"parent_tool_use_id\":\"toolu_9\"}\n"
		TURN_TEXT_RESULT("")
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(transcripts); i++)
	{
		g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
		TurnResult result = { FALSE, NULL, NULL };

		g_object_set(client, "drop-refused-drafts", TRUE, NULL);
		run_fake_turn_on(client, turn->mode, transcripts[i], 0, &result);

		g_assert_no_error(result.error);
		g_assert_nonnull(result.response);
		g_assert_false(ai_response_get_stop_hook_capped(result.response));
		g_object_unref(result.response);
	}
}

static const TextTurn not_capped_turns[] = {
	{ "/ai-glib/claude-code-client/stop-hook-capped/not/sync", TURN_SYNC },
	{ "/ai-glib/claude-code-client/stop-hook-capped/not/stream", TURN_STREAM }
};

static void
test_drop_refused_drafts_default(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	gboolean drop = TRUE;

	g_object_get(client, "drop-refused-drafts", &drop, NULL);
	g_assert_false(drop);
}

/*
 * The account's session limit on the non-streaming paths (ai-glib #23).
 * They read stream-json now, so they see the CLI's synthetic limit
 * message the stream parser sees, and report it as
 * AI_ERROR_SESSION_LIMIT -- not as the failed run its exit status and
 * result line make it look like.  The line is the one a real run wrote
 * (tests/test-session-limit.c); the run exits 1.
 */
#define LIMIT_ASSISTANT \
	"{\"type\":\"assistant\",\"message\":{\"model\":\"<synthetic>\"," \
	"\"stop_reason\":\"stop_sequence\",\"stop_sequence\":\"\"," \
	"\"usage\":{\"input_tokens\":0,\"output_tokens\":0," \
	"\"cache_creation_input_tokens\":0,\"cache_read_input_tokens\":0}," \
	"\"content\":[{\"type\":\"text\"," \
	"\"text\":\"You've hit your session limit \xc2\xb7 resets 6:50pm " \
	"(America/New_York)\"}]},\"session_id\":\"s23\"}\n"
#define LIMIT_RESULT \
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":true," \
	"\"session_id\":\"s23\",\"total_cost_usd\":0,\"result\":\"You've " \
	"hit your session limit \xc2\xb7 resets 6:50pm (America/New_York)\"}\n"

typedef struct
{
	const gchar *path;
	TurnMode     mode;
	const gchar *stdout_text;
} LimitTurn;

static const LimitTurn limit_turns[] = {
	{ "/ai-glib/claude-code-client/session-limit/non-stream/sync",
	  TURN_SYNC, TURN_TEXT_INIT LIMIT_ASSISTANT LIMIT_RESULT },
	{ "/ai-glib/claude-code-client/session-limit/non-stream/chat",
	  TURN_CHAT, TURN_TEXT_INIT LIMIT_ASSISTANT LIMIT_RESULT },
	/* Cut off before its result line: still the limit. */
	{ "/ai-glib/claude-code-client/session-limit/non-stream/sync-no-result",
	  TURN_SYNC, TURN_TEXT_INIT LIMIT_ASSISTANT },
	{ "/ai-glib/claude-code-client/session-limit/non-stream/chat-no-result",
	  TURN_CHAT, TURN_TEXT_INIT LIMIT_ASSISTANT }
};

static void
test_session_limit_non_stream(gconstpointer data)
{
	const LimitTurn *turn = data;
	TurnResult result = { FALSE, NULL, NULL };
	guint runs;

	runs = run_fake_turn(turn->mode, turn->stdout_text, 1, &result);

	g_assert_null(result.response);
	g_assert_error(result.error, AI_ERROR, AI_ERROR_SESSION_LIMIT);
	g_assert_nonnull(strstr(result.error->message, "session usage limit"));
	/* The reset was read: the sentence names a time, not "did not say". */
	g_assert_null(strstr(result.error->message, "did not say when"));
	/* A limit is not retried, nor re-prompted for a summary. */
	g_assert_cmpuint(runs, ==, 1);
	g_clear_error(&result.error);
}

/*
 * The same on the streaming path (VENTURE #297).  The base class reads
 * the stream and completes it, so a limit the parser saw has to reach it:
 * otherwise the turn ends as the failed run (AI_ERROR_CLI_EXECUTION), or
 * as a success, and a caller cannot tell a limit from either.
 */
#define LIMIT_RESULT_OK \
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false," \
	"\"session_id\":\"s23\",\"total_cost_usd\":0,\"result\":\"You've " \
	"hit your session limit \xc2\xb7 resets 6:50pm (America/New_York)\"}\n"

typedef struct
{
	const gchar *path;
	const gchar *stdout_text;
	gint         exit_status;
} LimitStream;

static const LimitStream limit_streams[] = {
	{ "/ai-glib/claude-code-client/session-limit/stream/no-result",
	  TURN_TEXT_INIT LIMIT_ASSISTANT, 1 },
	{ "/ai-glib/claude-code-client/session-limit/stream/no-result-exit-0",
	  TURN_TEXT_INIT LIMIT_ASSISTANT, 0 },
	{ "/ai-glib/claude-code-client/session-limit/stream/failed-result",
	  TURN_TEXT_INIT LIMIT_ASSISTANT LIMIT_RESULT, 1 },
	{ "/ai-glib/claude-code-client/session-limit/stream/failed-result-exit-0",
	  TURN_TEXT_INIT LIMIT_ASSISTANT LIMIT_RESULT, 0 },
	{ "/ai-glib/claude-code-client/session-limit/stream/ok-result",
	  TURN_TEXT_INIT LIMIT_ASSISTANT LIMIT_RESULT_OK, 0 },
	{ "/ai-glib/claude-code-client/session-limit/stream/ok-result-exit-1",
	  TURN_TEXT_INIT LIMIT_ASSISTANT LIMIT_RESULT_OK, 1 }
};

static void
test_session_limit_stream(gconstpointer data)
{
	const LimitStream *turn = data;
	TurnResult result = { FALSE, NULL, NULL };
	gint64 reset = 0;
	guint runs;

	runs = run_fake_turn(TURN_STREAM, turn->stdout_text, turn->exit_status,
	                     &result);

	g_assert_null(result.response);
	g_assert_error(result.error, AI_ERROR, AI_ERROR_SESSION_LIMIT);
	g_assert_nonnull(strstr(result.error->message, "session usage limit"));
	g_assert_null(strstr(result.error->message, "did not say when"));
	/* The notice a supervisor matches, with the reset in it. */
	g_assert_true(ai_session_limit_notice_parse(result.error->message,
	                                            &reset));
	g_assert_cmpint(reset, >, 0);
	g_assert_cmpuint(runs, ==, 1);
	g_clear_error(&result.error);
}

/*
 * The reset is the one the CLI's rate_limit_event names (2100-01-01), not
 * the sentence's.  An event about a window with room left, and one whose
 * reset has passed, are not taken; and an event is not a limit by itself.
 */
#define LIMIT_EVENT(status, reset) \
	"{\"type\":\"rate_limit_event\",\"rate_limit_info\":{\"status\":\"" status \
	"\",\"resetsAt\":" reset ",\"rateLimitType\":\"seven_day\"," \
	"\"isUsingOverage\":false},\"session_id\":\"s23\"}\n"

static void
test_session_limit_event_reset(void)
{
	static const struct {
		const gchar *events;
		gboolean     taken;
	} table[] = {
		{ LIMIT_EVENT("rejected", "4102444800"), TRUE },
		{ LIMIT_EVENT("rejected", "4102444800")
		  LIMIT_EVENT("allowed_warning", "4200000000"), TRUE },
		{ LIMIT_EVENT("allowed", "4102444800"), FALSE },
		{ LIMIT_EVENT("rejected", "1000000000"), FALSE },
	};
	TurnMode modes[] = { TURN_SYNC, TURN_CHAT, TURN_STREAM };
	TurnResult fine = { FALSE, NULL, NULL };
	guint i;
	guint m;

	for (i = 0; i < G_N_ELEMENTS(table); i++)
	{
		g_autofree gchar *out = g_strconcat(TURN_TEXT_INIT, table[i].events,
		                                    LIMIT_ASSISTANT, LIMIT_RESULT, NULL);

		for (m = 0; m < G_N_ELEMENTS(modes); m++)
		{
			TurnResult result = { FALSE, NULL, NULL };
			gint64 reset = 0;

			run_fake_turn(modes[m], out, 1, &result);
			g_assert_error(result.error, AI_ERROR, AI_ERROR_SESSION_LIMIT);
			g_assert_true(ai_session_limit_notice_parse(
				result.error->message, &reset));
			g_assert_cmpint(reset, >, 0);
			g_assert_cmpint(reset == G_GINT64_CONSTANT(4102444800), ==,
			                table[i].taken);
			g_clear_error(&result.error);
		}
	}

	run_fake_turn(TURN_STREAM, LIMIT_EVENT("rejected", "4102444800")
	              TURN_TEXT_SPLIT, 0, &fine);
	g_assert_no_error(fine.error);
	g_clear_object(&fine.response);
}

/*
 * The client's session_limited is this run's: set by a limited run on
 * the non-streaming path, and cleared by the next run that was not.
 */
static void
test_session_limit_flag_is_per_run(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiResponse) response = NULL;
	gint64 reset = 0;

	response = klass->parse_json_output(AI_CLI_CLIENT(client),
		TURN_TEXT_INIT LIMIT_ASSISTANT LIMIT_RESULT, &error);
	g_assert_null(response);
	g_assert_error(error, AI_ERROR, AI_ERROR_SESSION_LIMIT);
	g_assert_true(ai_claude_code_client_get_session_limit(
		AI_CLI_CLIENT(client), &reset));
	g_assert_cmpint(reset, >, 0);
	g_clear_error(&error);

	response = klass->parse_json_output(AI_CLI_CLIENT(client),
		TURN_TEXT_SPLIT, &error);
	g_assert_no_error(error);
	g_assert_nonnull(response);
	g_assert_false(ai_claude_code_client_get_session_limit(
		AI_CLI_CLIENT(client), &reset));
	g_assert_cmpint(reset, ==, 0);
}

/*
 * A streamed run starts with no limit standing either (springbok, found
 * during VENTURE #291): only the non-streaming chat_async cleared the
 * flag, so a client whose earlier run hit the limit still reported it
 * from ai_claude_code_client_get_session_limit() after a streamed run
 * that answered normally.
 */
static void
test_session_limit_flag_clears_on_stream(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiResponse) limited = NULL;
	TurnResult result = { FALSE, NULL, NULL };

	/* An earlier run hit the limit: the flag stands. */
	limited = klass->parse_json_output(AI_CLI_CLIENT(client),
		TURN_TEXT_INIT LIMIT_ASSISTANT LIMIT_RESULT, &error);
	g_assert_error(error, AI_ERROR, AI_ERROR_SESSION_LIMIT);

	run_fake_turn_on(client, TURN_STREAM, TURN_TEXT_SPLIT, 0, &result);
	g_assert_no_error(result.error);
	g_clear_object(&result.response);

	g_assert_false(ai_claude_code_client_get_session_limit(
		AI_CLI_CLIENT(client), NULL));
}

/*
 * A login that is gone is not the session limit.  Claude Code writes it
 * in the limit's shape -- a <synthetic> message, every token counter
 * zero -- and says which failure it was only in the line's "error"
 * ("authentication_failed").  Once the non-streaming paths read
 * stream-json (ai-glib #23) they took it for the limit: the turn ended
 * as AI_ERROR_SESSION_LIMIT, "the session usage limit is reached", with
 * the CLI's own words dropped, so everything above parked the agent for
 * a reset that was never coming instead of saying it was signed out.
 * The real lines (LOGIN_ENDED_ASSISTANT/RESULT above), on every path.
 */
typedef struct
{
	const gchar *path;
	TurnMode     mode;
} LoginEndedTurn;

static const LoginEndedTurn login_ended_turns[] = {
	{ "/ai-glib/claude-code-client/login-ended/sync", TURN_SYNC },
	{ "/ai-glib/claude-code-client/login-ended/chat", TURN_CHAT },
	{ "/ai-glib/claude-code-client/login-ended/stream", TURN_STREAM }
};

static void
test_login_ended_is_not_a_session_limit(gconstpointer data)
{
	const LoginEndedTurn *turn = data;
	TurnResult result = { FALSE, NULL, NULL };
	g_autofree gchar *transcript = NULL;
	guint runs;

	transcript = g_strconcat(TURN_TEXT_INIT, LOGIN_ENDED_ASSISTANT, "\n",
	                         LOGIN_ENDED_RESULT, "\n", NULL);
	runs = run_fake_turn(turn->mode, transcript, 1, &result);

	g_assert_null(result.response);
	g_assert_error(result.error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
	g_assert_true(g_str_has_prefix(result.error->message,
	                               "CLI error: " LOGIN_ENDED_TEXT));
	g_assert_null(strstr(result.error->message, "session usage limit"));
	g_assert_cmpuint(runs, ==, 1);
	g_clear_error(&result.error);
}

/*
 * The same, on the parsers alone: neither marks the client limited, so
 * ai_claude_code_client_get_session_limit() does not report a limit a
 * supervisor would wait out.
 */
static void
test_login_ended_leaves_the_flag_clear(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiResponse) stream_response = ai_response_new("id", "sonnet");
	g_autoptr(GError) error = NULL;
	g_autoptr(AiResponse) response = NULL;
	g_autofree gchar *transcript = NULL;
	gint64 reset = -1;

	/* streamed */
	parse_one_line(client, LOGIN_ENDED_ASSISTANT, stream_response);
	g_assert_false(ai_claude_code_client_get_session_limit(
		AI_CLI_CLIENT(client), &reset));

	/* the whole transcript, as the non-streaming paths read it */
	transcript = g_strconcat(TURN_TEXT_INIT, LOGIN_ENDED_ASSISTANT, "\n",
	                         LOGIN_ENDED_RESULT, "\n", NULL);
	response = klass->parse_json_output(AI_CLI_CLIENT(client), transcript,
	                                    &error);
	g_assert_null(response);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
	g_assert_cmpstr(error->message, ==, "CLI error: " LOGIN_ENDED_TEXT);
	g_assert_false(ai_claude_code_client_get_session_limit(
		AI_CLI_CLIENT(client), &reset));
	g_assert_cmpint(reset, ==, 0);
}

int
main(
	int   argc,
	char *argv[]
){
	guint heard;

	g_test_init(&argc, &argv, NULL);

	for (heard = 0; heard < G_N_ELEMENTS(heard_turns); heard++)
	{
		g_autofree gchar *path = g_strconcat(
			"/ai-glib/claude-code-client/heard-once/",
			heard_turns[heard].path, NULL);

		g_test_add_data_func(path, &heard_turns[heard],
		                     test_turn_is_heard_once);
	}
	g_test_add_func("/ai-glib/claude-code-client/new", test_claude_code_client_new);
	g_test_add_func("/ai-glib/claude-code-client/default-model", test_claude_code_client_default_model);
	g_test_add_func("/ai-glib/claude-code-client/provider-interface", test_claude_code_client_provider_interface);
	g_test_add_func("/ai-glib/claude-code-client/streamable-interface", test_claude_code_client_streamable_interface);
	g_test_add_func("/ai-glib/claude-code-client/model", test_claude_code_client_model);
	g_test_add_func("/ai-glib/claude-code-client/lists-opus-5-5", test_claude_code_client_lists_opus_5_5);
	g_test_add_func("/ai-glib/claude-code-client/session-management", test_claude_code_client_session_management);
	g_test_add_func("/ai-glib/claude-code-client/executable-path", test_claude_code_client_executable_path);
	g_test_add_func("/ai-glib/claude-code-client/response-names-the-model-that-answered",
		test_response_names_the_model_that_answered);
	g_test_add_func("/ai-glib/claude-code-client/total-cost", test_claude_code_client_total_cost);
	g_test_add_func("/ai-glib/claude-code-client/process-timeout", test_claude_code_client_process_timeout);
	g_test_add_func("/ai-glib/claude-code-client/gtype", test_claude_code_client_gtype);

	g_test_add_func("/ai-glib/claude-code-client/build-argv-ollama",
	                test_claude_code_build_argv_ollama);
	g_test_add_func("/ai-glib/claude-code-client/build-argv-plain",
	                test_claude_code_build_argv_plain);
	g_test_add_func("/ai-glib/claude-code-client/build-argv-ollama-streaming",
	                test_claude_code_build_argv_ollama_streaming);
	g_test_add_func("/ai-glib/claude-code-client/build-argv-ollama-skip-system",
	                test_claude_code_build_argv_ollama_skip_and_system);

	g_test_add_func("/ai-glib/claude-code-client/build-argv/agent-and-agents",
	                test_cc_argv_agent_and_agents);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/append-system-prompt",
	                test_cc_argv_append_system_prompt);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/no-word-reaches-the-arg-limit",
	                test_cc_argv_no_word_reaches_the_arg_limit);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/the-kernel-refuses-the-old-shape",
	                test_the_kernel_refuses_the_old_shape);
	g_test_add_func("/ai-glib/cli-client/arg-limit-is-the-kernels",
	                test_the_arg_limit_is_the_kernels);
	g_test_add_func("/ai-glib/cli-client/oversized-argument-is-named",
	                test_an_oversized_argument_is_refused_by_name);
	g_test_add_func("/ai-glib/cli-client/ordinary-argument-still-spawns",
	                test_an_ordinary_argument_still_spawns);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/prompt-files-go-with-the-client",
	                test_cc_argv_prompt_files_go_with_the_client);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/prompt-files-do-not-accumulate",
	                test_cc_argv_prompt_files_do_not_accumulate);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/fallback-and-schema",
	                test_cc_argv_fallback_and_schema);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/max-budget-locale",
	                test_cc_argv_max_budget_locale_independent);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/max-budget-zero",
	                test_cc_argv_max_budget_zero);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/settings",
	                test_cc_argv_settings_and_sources);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/tools-and-betas",
	                test_cc_argv_tools_and_betas);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/plugins",
	                test_cc_argv_plugins);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/isolation-switches",
	                test_cc_argv_isolation_switches);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/debug",
	                test_cc_argv_debug);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/stream-only-flags",
	                test_cc_argv_stream_only_flags);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/fork-session",
	                test_cc_argv_fork_session);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/continue",
	                test_cc_argv_continue);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/continue-yields-to-id",
	                test_cc_argv_continue_yields_to_session_id);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/continue-with-fork",
	                test_cc_argv_continue_with_fork);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/continue-needs-persistence",
	                test_cc_argv_continue_needs_persistence);
	g_test_add_func("/ai-glib/claude-code-client/build-argv/defaults-unchanged",
	                test_cc_argv_defaults_unchanged);
	g_test_add_func("/ai-glib/claude-code-client/property-round-trip",
	                test_cc_property_round_trip);

	g_test_add_func("/ai-glib/claude-code-client/parse-stream-content-blocks",
	                test_claude_code_parse_stream_content_blocks);
	g_test_add_func("/ai-glib/claude-code-client/parse-stream-flat-text",
	                test_claude_code_parse_stream_flat_text);
	g_test_add_func("/ai-glib/claude-code-client/parse-stream-no-text-block",
	                test_claude_code_parse_stream_no_text_block);
	g_test_add_func("/ai-glib/claude-code-client/result-cost-is-the-session-total",
	                test_result_cost_is_the_session_total);
	g_test_add_func("/ai-glib/claude-code-client/result-unusable-cost",
	                test_result_unusable_cost);
	g_test_add_func("/ai-glib/claude-code-client/json-result-cost-is-the-session-total",
	                test_json_result_cost_is_the_session_total);
	g_test_add_func("/ai-glib/claude-code-client/result-without-cost-is-unknown",
	                test_result_without_cost_is_unknown);
	g_test_add_func("/ai-glib/claude-code-client/result-is-error-ends-the-turn-as-an-error",
	                test_result_is_error_ends_the_turn_as_an_error);
	g_test_add_func("/ai-glib/claude-code-client/result-without-is-error-ends-the-turn",
	                test_result_without_is_error_ends_the_turn);
	g_test_add_func("/ai-glib/claude-code-client/result-errors-is-the-reason",
	                test_result_errors_is_the_reason);
	g_test_add_func("/ai-glib/claude-code-client/result-errors-win-over-result",
	                test_result_errors_win_over_result);
	g_test_add_func("/ai-glib/claude-code-client/result-subtype-is-the-last-reason",
	                test_result_subtype_is_the_last_reason);
	g_test_add_func("/ai-glib/claude-code-client/result-without-reason-is-quoted",
	                test_result_without_reason_is_quoted);
	{
		gsize i;

		for (i = 0; i < G_N_ELEMENTS(failed_turns); i++)
			g_test_add_data_func(failed_turns[i].path, &failed_turns[i],
			                     test_failed_turn_reports_the_reason);
	}
	g_test_add_func("/ai-glib/claude-code-client/empty-result-is-reprompted",
	                test_empty_result_is_reprompted);
	g_test_add_func("/ai-glib/claude-code-client/result-structured-output-is-the-text",
	                test_result_structured_output_is_the_text);
	g_test_add_func("/ai-glib/claude-code-client/result-structured-output-array-is-the-text",
	                test_result_structured_output_array_is_the_text);
	g_test_add_func("/ai-glib/claude-code-client/result-structured-output-wins-over-result",
	                test_result_structured_output_wins_over_result);
	g_test_add_func("/ai-glib/claude-code-client/result-structured-output-wrong-type-does-not-abort",
	                test_result_structured_output_wrong_type_does_not_abort);
	g_test_add_func("/ai-glib/claude-code-client/resume-does-not-resend-system-prompt",
	                test_resume_does_not_resend_system_prompt);
	g_test_add_func("/ai-glib/claude-code-client/resumed-session-keeps-system-prompt",
	                test_resumed_session_keeps_system_prompt);

	g_test_add_func("/ai-glib/claude-code-client/turn-text/skips-subagent-text",
	                test_turn_text_skips_subagent_text);
	{
		gsize i;

		for (i = 0; i < G_N_ELEMENTS(split_turns); i++)
			g_test_add_data_func(split_turns[i].path, &split_turns[i],
			                     test_turn_text_every_block);
		for (i = 0; i < G_N_ELEMENTS(result_turns); i++)
			g_test_add_data_func(result_turns[i].path, &result_turns[i],
			                     test_turn_text_result_when_none);
		for (i = 0; i < G_N_ELEMENTS(drop_turns); i++)
			g_test_add_data_func(drop_turns[i].path, &drop_turns[i],
			                     test_turn_text_drop_refused);
		g_test_add_func("/ai-glib/claude-code-client/drop-refused-drafts-block-cap-sync",
		                test_drop_refused_drafts_block_cap_sync);
		for (i = 0; i < G_N_ELEMENTS(cap_turns); i++)
			g_test_add_data_func(cap_turns[i].path, &cap_turns[i],
			                     test_stop_hook_capped);
		for (i = 0; i < G_N_ELEMENTS(not_capped_turns); i++)
			g_test_add_data_func(not_capped_turns[i].path,
			                     &not_capped_turns[i],
			                     test_stop_hook_not_capped);
		g_test_add_func("/ai-glib/claude-code-client/drop-refused-drafts-default",
		                test_drop_refused_drafts_default);
		for (i = 0; i < G_N_ELEMENTS(stop_hook_turns); i++)
			g_test_add_data_func(stop_hook_turns[i].path, &stop_hook_turns[i],
			                     test_turn_text_stop_hook_after_tool);
		for (i = 0; i < G_N_ELEMENTS(limit_turns); i++)
			g_test_add_data_func(limit_turns[i].path, &limit_turns[i],
			                     test_session_limit_non_stream);
		for (i = 0; i < G_N_ELEMENTS(limit_streams); i++)
			g_test_add_data_func(limit_streams[i].path, &limit_streams[i],
			                     test_session_limit_stream);
	}
	g_test_add_func("/ai-glib/claude-code-client/session-limit/event-reset",
	                test_session_limit_event_reset);
	g_test_add_func("/ai-glib/claude-code-client/session-limit/flag-is-per-run",
	                test_session_limit_flag_is_per_run);
	g_test_add_func("/ai-glib/claude-code-client/session-limit/flag-clears-on-stream",
	                test_session_limit_flag_clears_on_stream);
	{
		gsize i;

		for (i = 0; i < G_N_ELEMENTS(login_ended_turns); i++)
			g_test_add_data_func(login_ended_turns[i].path,
			                     &login_ended_turns[i],
			                     test_login_ended_is_not_a_session_limit);
	}
	g_test_add_func("/ai-glib/claude-code-client/login-ended-flag-clear",
	                test_login_ended_leaves_the_flag_clear);

	return g_test_run();
}
