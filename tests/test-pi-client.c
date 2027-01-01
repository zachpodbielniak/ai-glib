/*
 * test-pi-client.c - AiPiClient: the command line, the events and a real
 *                    child process
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The events are those pi 0.73.1 documents (docs/json.md); no model is run.
 */

#include "test-sandbox.h"

#include "ai-glib.h"
#include "core/ai-cli-client-private.h"
#include "providers/ai-pi-client-internal.h"

#define SESSION "{\"type\":\"session\",\"version\":3,\"id\":\"0199-abc\",\"cwd\":\"/\"}\n"
#define ASSISTANT(stop, text) \
	"{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":" \
	"[{\"type\":\"thinking\",\"thinking\":\"hm\"},{\"type\":\"text\",\"text\":\"" text "\"}]," \
	"\"usage\":{\"input\":10,\"output\":5,\"cacheRead\":3,\"cacheWrite\":2," \
	"\"cost\":{\"total\":0.25}},\"stopReason\":\"" stop "\"}}\n"
#define DELTA(kind, text) \
	"{\"type\":\"message_update\",\"message\":{},\"assistantMessageEvent\":" \
	"{\"type\":\"" kind "\",\"contentIndex\":0,\"delta\":\"" text "\"}}\n"

static const gchar PLAIN_TURN[] =
	SESSION
	"{\"type\":\"agent_start\"}\n{\"type\":\"turn_start\"}\n"
	"{\"type\":\"message_start\",\"message\":{\"role\":\"assistant\"}}\n"
	DELTA("thinking_delta", "hm")
	DELTA("text_delta", "fo")
	DELTA("text_delta", "ur")
	ASSISTANT("stop", "four")
	"{\"type\":\"turn_end\"}\n{\"type\":\"agent_end\",\"messages\":[]}\n";

/* ---- the command line ------------------------------------------------ */

static gchar *
build(AiPiClient *client, const gchar *system)
{
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_auto(GStrv) argv = klass->build_argv(AI_CLI_CLIENT(client), NULL, system, 0, TRUE);

	return argv != NULL ? g_strjoinv(" ", argv) : NULL;
}

static void
test_argv(void)
{
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autofree gchar *plain = build(client, NULL);
	g_autofree gchar *full = NULL;
	g_autofree gchar *off = NULL;

	g_assert_cmpstr(plain, ==, "pi --mode json --thinking medium");

	ai_cli_client_set_model(AI_CLI_CLIENT(client), "anthropic/claude-sonnet-5-6");
	g_object_set(client, "effort-level", "max", "tools", "read,grep",
	             "skills", "a, b", "no-context-files", TRUE, "offline", TRUE, NULL);
	ai_cli_client_set_session_id(AI_CLI_CLIENT(client), "0199-abc");
	full = build(client, NULL);
	g_assert_cmpstr(full, ==,
		"pi --mode json --model anthropic/claude-sonnet-5-6 --thinking xhigh "
		"--session 0199-abc --tools read,grep --skill a --skill b "
		"--no-context-files --offline");

	ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(client), TRUE);
	off = build(client, NULL);
	g_assert_nonnull(strstr(off, "--no-tools --no-extensions"));
	g_assert_null(strstr(off, "--tools read"));
}

static void
test_session_args(void)
{
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	AiCliClient *cli = AI_CLI_CLIENT(client);
	g_autofree gchar *newest = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *forked = NULL;
	g_autofree gchar *none = NULL;

	g_object_set(client, "continue-session", TRUE, NULL);
	newest = build(client, NULL);
	g_assert_cmpstr(newest, ==, "pi --mode json --thinking medium --continue");

	/* pi refuses --fork with --continue: say so, never append instead. */
	ai_cli_client_set_fork_session(cli, TRUE);
	refused = build(client, NULL);
	g_assert_null(refused);

	ai_cli_client_set_session_id(cli, "0199-abc");
	forked = build(client, NULL);
	g_assert_cmpstr(forked, ==, "pi --mode json --thinking medium --fork 0199-abc");

	ai_cli_client_set_session_persistence(cli, FALSE);
	none = build(client, NULL);
	g_assert_cmpstr(none, ==, "pi --mode json --thinking medium --no-session");
}

static void
test_classes(void)
{
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	AiCliClient *cli = AI_CLI_CLIENT(client);

	g_assert_cmpint(ai_provider_get_provider_type(AI_PROVIDER(client)), ==, AI_PROVIDER_PI);
	g_assert_cmpstr(ai_provider_type_to_string(AI_PROVIDER_PI), ==, "pi");
	g_assert_cmpint(ai_provider_type_from_string("Pi"), ==, AI_PROVIDER_PI);
	g_assert_true(ai_cli_client_can_disable_tools(cli));
	g_assert_false(ai_cli_client_can_confine_tools(cli));
	g_assert_nonnull(ai_cli_client_get_confine_tools_refusal(cli));
	g_assert_true(ai_cli_client_supports_fork(cli));
	g_assert_true(ai_cli_client_set_config_dir(cli, test_sandbox.home, NULL));
	g_assert_cmpstr(ai_cli_client_lookup_env(cli, "PI_CODING_AGENT_DIR"), ==,
	                test_sandbox.home);
}

static void
test_model_table(void)
{
	GList *models = ai_pi_client_parse_model_table(
		"provider        model            context  max-out  thinking  images\n"
		"github-copilot  claude-opus-4.6  1M       64K      yes       yes   \n"
		"ollama          gemma4:31b       128K     16K      no        no\n\n");
	GList *none = ai_pi_client_parse_model_table(
		"No models available. Use /login to log into a provider\n");

	g_assert_cmpuint(g_list_length(models), ==, 2);
	g_assert_cmpstr(models->data, ==, "github-copilot/claude-opus-4.6");
	g_assert_cmpstr(models->next->data, ==, "ollama/gemma4:31b");
	g_assert_null(none);
	g_list_free_full(models, g_free);
}

/* ---- the events ------------------------------------------------------- */

static AiResponse *
parse(AiPiClient *client, const gchar *text, GError **error)
{
	return AI_CLI_CLIENT_GET_CLASS(client)->parse_json_output(
		AI_CLI_CLIENT(client), text, error);
}

static void
test_parse_turn(void)
{
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(AiResponse) response = parse(client, PLAIN_TURN, &error);
	g_autofree gchar *text = NULL;
	AiUsage *usage;

	g_assert_no_error(error);
	text = ai_response_get_text(response);
	g_assert_cmpstr(text, ==, "four");
	g_assert_cmpint(ai_response_get_stop_reason(response), ==, AI_STOP_REASON_END_TURN);
	g_assert_cmpstr(ai_cli_client_get_session_id(AI_CLI_CLIENT(client)), ==, "0199-abc");
	usage = ai_response_get_usage(response);
	g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, 10);
	g_assert_cmpint(ai_usage_get_cache_read_tokens(usage), ==, 3);
	g_assert_cmpint(ai_response_get_cost_micros(response), ==, 250000);
}

/* Exit status 0, and the request was refused all the same. */
static void
test_parse_error(void)
{
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autoptr(GError) error = NULL;
	AiResponse *response = parse(client,
		SESSION "{\"type\":\"agent_start\"}\n"
		"{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":[],"
		"\"stopReason\":\"error\",\"errorMessage\":\"529 overloaded\"}}\n"
		"{\"type\":\"agent_end\",\"messages\":[]}\n", &error);

	g_assert_null(response);
	g_assert_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(error->message, "529 overloaded"));
}

/* A failed attempt pi retried is not the turn's outcome. */
static void
test_parse_retry(void)
{
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(AiResponse) response = parse(client,
		SESSION "{\"type\":\"agent_start\"}\n"
		"{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":[],"
		"\"stopReason\":\"error\",\"errorMessage\":\"529 overloaded\"}}\n"
		"{\"type\":\"agent_end\",\"messages\":[]}\n"
		"{\"type\":\"auto_retry_start\",\"attempt\":1,\"errorMessage\":\"529 overloaded\"}\n"
		"{\"type\":\"agent_start\"}\n"
		ASSISTANT("stop", "fine")
		"{\"type\":\"agent_end\",\"messages\":[]}\n", &error);

	g_assert_no_error(error);
	text = ai_response_get_text(response);
	g_assert_cmpstr(text, ==, "fine");
}

/* Every shape a member could wrongly have; most of it is still running. */
static void
test_parse_malformed(void)
{
	static const gchar * const lines[] = {
		"null\n", "[]\n", "7\n", "not json\n", "{}\n", "{\"type\":7}\n",
		"{\"type\":\"session\",\"id\":7}\n",
		"{\"type\":\"message_update\"}\n",
		"{\"type\":\"message_update\",\"assistantMessageEvent\":[]}\n",
		"{\"type\":\"message_update\",\"assistantMessageEvent\":{\"type\":\"text_delta\",\"delta\":{}}}\n",
		"{\"type\":\"message_end\"}\n", "{\"type\":\"message_end\",\"message\":null}\n",
		"{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":{},\"usage\":[],\"stopReason\":9}}\n",
		"{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":[null,7,{\"type\":\"text\",\"text\":3}],"
		"\"usage\":{\"input\":\"x\",\"output\":-4,\"cost\":{\"total\":1e400}}}}\n",
		"{\"type\":\"tool_execution_start\"}\n",
		"{\"type\":\"tool_execution_start\",\"toolCallId\":\"a\",\"toolName\":\"bash\",\"args\":7}\n",
		"{\"type\":\"tool_execution_end\",\"toolCallId\":\"a\",\"toolName\":\"bash\",\"result\":[]}\n",
		"{\"type\":\"auto_retry_start\",\"errorMessage\":[]}\n"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(lines); i++)
	{
		g_autoptr(AiPiClient) client = ai_pi_client_new();
		g_autoptr(AiResponse) response = NULL;
		g_autoptr(GError) error = NULL;

		g_test_message("%s", lines[i]);
		response = parse(client, lines[i], &error);
		g_assert_null(response);
		g_assert_nonnull(error);
	}
}

/* ---- a real child ----------------------------------------------------- */

typedef struct
{
	GString *text;
	GString *thinking;
	guint    started;
	guint    finished;
} Seen;

static void
on_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	Seen *seen = user_data;

	(void)source;
	switch (ai_event_get_kind(event))
	{
		case AI_EVENT_TEXT_DELTA:
			g_string_append(seen->text, ai_event_get_text(event));
			break;
		case AI_EVENT_THINKING_DELTA:
			g_string_append(seen->thinking, ai_event_get_text(event));
			break;
		case AI_EVENT_TOOL_STARTED:
			seen->started++;
			break;
		case AI_EVENT_TOOL_FINISHED:
			g_assert_cmpstr(ai_tool_result_get_content(
				ai_event_get_tool_result(event)), ==, "a.c");
			seen->finished++;
			break;
		default:
			break;
	}
}

static AiResponse *
run(AiPiClient *client, GError **error)
{
	g_autoptr(AiMessage) message = ai_message_new_user("What is 2+2?");
	g_autoptr(GList) messages = g_list_append(NULL, message);
	TestWait wait = { NULL, NULL, 0 };
	AiResponse *response;

	ai_provider_chat_async(AI_PROVIDER(client), messages, "Be brief.", 0, NULL,
	                       NULL, test_wait_done, &wait);
	response = ai_provider_chat_finish(AI_PROVIDER(client), test_wait_for(&wait), error);
	test_wait_clear(&wait);

	return response;
}

static void
test_child(void)
{
	g_autofree gchar *turn = test_sandbox_write("turn",
		SESSION "{\"type\":\"agent_start\"}\n"
		"{\"type\":\"tool_execution_start\",\"toolCallId\":\"t1\",\"toolName\":\"ls\",\"args\":{\"path\":\".\"}}\n"
		"{\"type\":\"tool_execution_end\",\"toolCallId\":\"t1\",\"toolName\":\"ls\","
		"\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"a.c\"}]},\"isError\":false}\n"
		"{\"type\":\"message_start\",\"message\":{\"role\":\"assistant\"}}\n"
		DELTA("thinking_delta", "hm") DELTA("text_delta", "four")
		ASSISTANT("stop", "four") "{\"type\":\"agent_end\",\"messages\":[]}\n");
	g_autofree gchar *program = test_sandbox_program("pi",
		"cat > \"$S/stdin\"\n"
		"while [ $# -gt 0 ]; do [ \"$1\" = --append-system-prompt ] && cat \"$2\" > \"$S/system\"; shift; done\n"
		"cat \"$S/turn\"");
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *system = NULL;
	g_autofree gchar *argv = NULL;
	g_autofree gchar *text = NULL;
	Seen seen = { g_string_new(NULL), g_string_new(NULL), 0, 0 };

	g_signal_connect(client, "event", G_CALLBACK(on_event), &seen);
	response = run(client, &error);
	g_assert_no_error(error);
	text = ai_response_get_text(response);
	g_assert_cmpstr(text, ==, "four");
	g_assert_cmpstr(seen.text->str, ==, "four");
	g_assert_cmpstr(seen.thinking->str, ==, "hm");
	g_assert_cmpuint(seen.started, ==, 1);
	g_assert_cmpuint(seen.finished, ==, 1);

	/* The prompt is on stdin and nowhere a process list would show it. */
	input = test_sandbox_read("stdin");
	g_assert_nonnull(strstr(input, "What is 2+2?"));
	system = test_sandbox_read("system");
	g_assert_cmpstr(system, ==, "Be brief.");
	argv = test_sandbox_read("pi.log");
	g_assert_null(strstr(argv, "2+2"));
	g_assert_null(strstr(argv, "Be brief"));

	g_string_free(seen.text, TRUE);
	g_string_free(seen.thinking, TRUE);
}

/* A failure reaches the async path, and is classified by its words. */
static void
test_child_refused(void)
{
	g_autofree gchar *program = test_sandbox_program("pi",
		"cat > /dev/null\n"
		"echo '{\"type\":\"agent_start\"}'\n"
		"echo '{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":[],"
		"\"stopReason\":\"error\",\"errorMessage\":\"429 rate_limit_error\"}}'\n"
		"echo '{\"type\":\"agent_end\",\"messages\":[]}'");
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autoptr(GError) error = NULL;

	g_assert_null(run(client, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_RATE_LIMITED);
}

static void
test_child_signed_out(void)
{
	g_autofree gchar *program = test_sandbox_program("pi",
		"cat > /dev/null\necho 'No API key found for anthropic.' >&2\nexit 1");
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autoptr(GError) error = NULL;

	g_assert_null(run(client, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
}

static void
test_child_lists(void)
{
	g_autofree gchar *program = test_sandbox_program("pi",
		"{ echo 'Warning: x'; echo 'provider  model  context'\necho 'openai  gpt-6-luna  1M'; } >&2");
	g_autoptr(AiPiClient) client = ai_pi_client_new();
	g_autoptr(GError) error = NULL;
	TestWait wait = { NULL, NULL, 0 };
	GList *models;

	ai_provider_list_models_async(AI_PROVIDER(client), NULL, test_wait_done, &wait);
	models = ai_provider_list_models_finish(AI_PROVIDER(client), test_wait_for(&wait), &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(models), ==, 1);
	g_assert_cmpstr(models->data, ==, "openai/gpt-6-luna");
	g_list_free_full(models, g_free);
	test_wait_clear(&wait);
}

int
main(int argc, char *argv[])
{
	int status;

	test_sandbox_enter();
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/pi/argv", test_argv);
	g_test_add_func("/pi/session-args", test_session_args);
	g_test_add_func("/pi/classes", test_classes);
	g_test_add_func("/pi/model-table", test_model_table);
	g_test_add_func("/pi/parse/turn", test_parse_turn);
	g_test_add_func("/pi/parse/error", test_parse_error);
	g_test_add_func("/pi/parse/retry", test_parse_retry);
	g_test_add_func("/pi/parse/malformed", test_parse_malformed);
	g_test_add_func("/pi/child/turn", test_child);
	g_test_add_func("/pi/child/refused", test_child_refused);
	g_test_add_func("/pi/child/signed-out", test_child_signed_out);
	g_test_add_func("/pi/child/lists", test_child_lists);
	status = g_test_run();
	test_sandbox_leave();

	return status;
}
