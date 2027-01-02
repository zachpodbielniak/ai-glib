/*
 * test-agent-followup.c - Talking to an agent again, and reading it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The claims worth the most: words sent to a running agent arrive once,
 * whichever way they go; a finished agent goes on with what it knew; what
 * it spends adds up; and its transcript is what a conversation's would be.
 */

#include "agent-test-util.h"
#include "test-server.h"

static AiAgent *
start(AiBrigade *brigade, AiMockProvider *mock, const gchar *id,
      const gchar *prompt)
{
	g_autoptr(AiAgent) agent = ai_agent_new(id, AI_PROVIDER(mock));
	g_autoptr(GError)  error = NULL;

	g_assert_true(ai_brigade_start(brigade, agent, prompt, &error));
	g_assert_no_error(error);
	return ai_brigade_get(brigade, id);
}

static void
count_finish(AiBrigade *brigade, const gchar *id, gint state, gpointer data)
{
	(void)brigade; (void)id; (void)state;
	(*(guint *)data)++;
}

/* A finished agent goes on from everything it knew, and finishes again. */
static void
test_after_finish(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autofree gchar         *news = NULL;
	AiAgent                  *agent;
	guint                     finishes = 0;
	GList                    *sent;

	g_signal_connect(brigade, "agent-finished", G_CALLBACK(count_finish),
	                 &finishes);
	ai_mock_provider_push_text(mock, "one");
	ai_mock_provider_push_text(mock, "two");

	agent = start(brigade, mock, "a", "first");
	spin_until(ai_brigade_is_settled(brigade, "a"));
	g_assert_cmpstr(ai_agent_get_result(agent), ==, "one");

	g_assert_cmpint(ai_brigade_send(brigade, "a", "second", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	g_assert_null(ai_agent_get_result(agent));
	spin_until(ai_brigade_is_settled(brigade, "a"));

	g_assert_cmpstr(ai_agent_get_result(agent), ==, "two");
	g_assert_cmpuint(finishes, ==, 2);
	g_assert_cmpuint(ai_agent_get_run_count(agent), ==, 2);

	sent = ai_mock_provider_get_last_messages(mock);
	g_assert_cmpuint(g_list_length(sent), ==, 3);
	assert_message(sent, 0, AI_ROLE_USER, "first");
	assert_message(sent, 1, AI_ROLE_ASSISTANT, "one");
	assert_message(sent, 2, AI_ROLE_USER, "second");

	/* Nobody collected the first finish, and it is not news any more. */
	news = ai_brigade_take_finished(brigade);
	g_assert_cmpstr(news, ==, "a");
	g_assert_null(ai_brigade_take_finished(brigade));
}

/* A collected answer is out of the list and can still be asked about. */
static void
test_after_collecting(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autofree gchar         *answer = NULL;
	g_autofree gchar         *fresh = NULL;
	g_autoptr(GList)          collected = NULL;

	start(brigade, mock, "agent-1", "first");
	spin_until(ai_brigade_is_settled(brigade, "agent-1"));
	answer = ai_brigade_reap(brigade, "agent-1", NULL);
	g_assert_nonnull(answer);
	g_assert_null(ai_brigade_get(brigade, "agent-1"));

	collected = ai_brigade_list_collected(brigade);
	g_assert_cmpuint(g_list_length(collected), ==, 1);

	/* Its name is not given to another. */
	fresh = ai_brigade_generate_id(brigade, "agent");
	g_assert_cmpstr(fresh, !=, "agent-1");

	g_assert_cmpint(ai_brigade_send(brigade, "agent-1", "more", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	g_assert_nonnull(ai_brigade_get(brigade, "agent-1"));
	spin_until(ai_brigade_is_settled(brigade, "agent-1"));
	g_assert_cmpuint(g_list_length(ai_mock_provider_get_last_messages(mock)),
	                 ==, 3);

	/* Removing is the end of it, collected or not. */
	g_free(ai_brigade_reap(brigade, "agent-1", NULL));
	g_assert_true(ai_brigade_remove(brigade, "agent-1"));
	g_assert_cmpint(ai_brigade_send(brigade, "agent-1", "more", NULL), ==,
	                AI_AGENT_SEND_FAILED);
}

/* Only so many: an application that runs for a year does not remember
 * every agent it ever had. */
static void
test_collected_are_bounded(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(GList)          collected = NULL;
	guint                     i;

	for (i = 0; i < 40; i++)
	{
		g_autofree gchar *id = g_strdup_printf("a%02u", i);

		start(brigade, mock, id, "go");
		spin_until(ai_brigade_is_settled(brigade, id));
		g_free(ai_brigade_reap(brigade, id, NULL));
	}

	collected = ai_brigade_list_collected(brigade);
	g_assert_cmpuint(g_list_length(collected), ==, 32);
	g_assert_cmpstr(ai_agent_get_id(collected->data), ==, "a08");
}

/* While its loop is between rounds, words go into the run. */
static void
test_while_running(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	AiAgent                  *agent;
	GList                    *sent;
	g_autofree gchar         *last = NULL;
	g_autofree gchar         *text = NULL;

	ai_mock_provider_set_delay_ms(mock, 30);
	ai_mock_provider_push_tool_use(mock, "nothing", "{}");
	ai_mock_provider_push_text(mock, "done");

	agent = start(brigade, mock, "a", "go");
	g_assert_cmpint(ai_brigade_send(brigade, "a", "use tabs", NULL), ==,
	                AI_AGENT_SEND_STEERED);
	g_assert_false(ai_brigade_is_settled(brigade, "a"));
	spin_until(ai_brigade_is_settled(brigade, "a"));

	/* One run, and the words are in it once. */
	g_assert_cmpuint(ai_agent_get_run_count(agent), ==, 1);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, 2);
	sent = ai_mock_provider_get_last_messages(mock);
	last = ai_message_get_text(g_list_last(sent)->data);
	g_assert_cmpstr(last, ==, "use tabs");
	g_assert_cmpuint(g_list_length(ai_agent_get_history(agent)), ==, 5);

	text = ai_transcript_to_text(ai_agent_get_transcript(agent), 0);
	g_assert_nonnull(strstr(text, "use tabs"));
}

/* Too late for the run that is ending: the next one starts by itself. */
static void
test_too_late_for_this_run(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	AiAgent                  *agent;
	GList                    *sent;

	/* One turn is all a run gets, so nothing can be spliced into it. */
	ai_mock_provider_set_delay_ms(mock, 30);
	ai_mock_provider_push_text(mock, "one");
	ai_mock_provider_push_text(mock, "two");

	{
		g_autoptr(AiAgent) made = ai_agent_new("a", AI_PROVIDER(mock));

		ai_budget_set_max_turns(ai_agent_get_budget(made), 1);
		g_assert_true(ai_brigade_start(brigade, made, "go", NULL));
	}
	agent = ai_brigade_get(brigade, "a");

	g_assert_cmpint(ai_brigade_send(brigade, "a", "and this", NULL), ==,
	                AI_AGENT_SEND_STEERED);
	ai_budget_set_max_turns(ai_agent_get_budget(agent), 5);

	spin_until(ai_agent_get_run_count(agent) == 2 &&
	           ai_brigade_is_settled(brigade, "a"));
	g_assert_cmpstr(ai_agent_get_result(agent), ==, "two");

	sent = ai_mock_provider_get_last_messages(mock);
	assert_message(sent, g_list_length(sent) - 1, AI_ROLE_USER, "and this");
}

/* Nobody collects an answer out from under a message. */
static void
test_not_settled_with_mail(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        waiting = NULL;
	g_autoptr(GError)         error = NULL;
	GList                    *sent;

	ai_brigade_set_max_concurrent(brigade, 1);
	ai_mock_provider_set_delay_ms(mock, 20);
	start(brigade, mock, "a", "go");

	waiting = ai_agent_new("b", AI_PROVIDER(mock));
	g_assert_true(ai_brigade_start(brigade, waiting, "later", NULL));
	g_assert_cmpint(ai_agent_get_state(waiting), ==, AI_AGENT_STATE_QUEUED);

	/* A queued agent has not begun, so it has no answer to collect. */
	g_assert_false(ai_brigade_is_settled(brigade, "b"));
	g_assert_null(ai_brigade_reap(brigade, "b", &error));
	g_assert_nonnull(strstr(error->message, "still queued"));

	g_assert_cmpint(ai_brigade_send(brigade, "b", "with care", NULL), ==,
	                AI_AGENT_SEND_QUEUED);
	spin_until(ai_brigade_is_settled(brigade, "b"));
	sent = ai_mock_provider_get_last_messages(mock);
	assert_message(sent, 0, AI_ROLE_USER, "later\n\nwith care");
}

/* Cancelling an agent is not a pause, and it can be picked up again even
 * while the cancelled run is still coming apart. */
static void
test_cancel_then_send(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	AiAgent                  *agent;
	GList                    *sent;

	ai_mock_provider_set_delay_ms(mock, 30);
	ai_mock_provider_push_text(mock, "never read");
	ai_mock_provider_push_text(mock, "second");

	agent = start(brigade, mock, "a", "go");
	g_assert_cmpint(ai_brigade_send(brigade, "a", "dropped", NULL), ==,
	                AI_AGENT_SEND_STEERED);
	ai_agent_cancel(agent);
	g_assert_cmpint(ai_brigade_send(brigade, "a", "try again", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_agent_get_state(agent) == AI_AGENT_STATE_DONE);
	g_assert_cmpstr(ai_agent_get_result(agent), ==, "second");

	/* The question nobody answered is closed, so the roles alternate. */
	sent = ai_mock_provider_get_last_messages(mock);
	assert_message(sent, 0, AI_ROLE_USER, "go");
	g_assert_cmpint(ai_message_get_role(g_list_nth_data(sent, 1)), ==,
	                AI_ROLE_ASSISTANT);
	spin_for(50);
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_DONE);
}

/* One ceiling over everything an agent does, not one a run. */
static void
test_budget_accumulates(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        agent = ai_agent_new("a", AI_PROVIDER(mock));
	g_autoptr(AiPriceTable)   prices = ai_price_table_new();
	g_autoptr(GError)         error = NULL;
	gint64                    first;

	ai_price_table_set(prices, "m", 10.0, 10.0);
	ai_brigade_set_price_table(brigade, prices);
	ai_mock_provider_set_usage(mock, 100, 10);
	ai_mock_provider_set_delay_ms(mock, 10);
	ai_agent_set_model(agent, "m");
	ai_budget_set_max_input_tokens(ai_agent_get_budget(agent), 200);

	/* Nothing has been spent, and nothing is known: not "free". */
	g_assert_cmpint(ai_agent_get_cost_micros(agent), ==, -1);

	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	spin_until(ai_brigade_is_settled(brigade, "a"));
	first = ai_agent_get_elapsed_ms(agent);
	g_assert_cmpint(ai_agent_get_cost_micros(agent), ==, 1100);

	/* Waiting to be asked is not working. */
	g_usleep(60 * 1000);
	g_assert_cmpint(ai_brigade_send(brigade, "a", "more", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_brigade_is_settled(brigade, "a"));

	g_assert_cmpuint(ai_budget_get_turns(ai_agent_get_budget(agent)), ==, 2);
	g_assert_cmpuint(ai_budget_get_input_tokens(ai_agent_get_budget(agent)),
	                 ==, 200);
	g_assert_cmpuint(ai_budget_get_input_tokens(ai_brigade_get_budget(brigade)),
	                 ==, 200);
	g_assert_cmpint(ai_budget_get_cost_micros(ai_brigade_get_budget(brigade)),
	                ==, 2200);
	g_assert_cmpint(ai_agent_get_elapsed_ms(agent), >=, first);
	g_assert_cmpint(ai_budget_get_elapsed_ms(ai_agent_get_budget(agent)), <,
	                first + 60);

	g_assert_cmpint(ai_brigade_send(brigade, "a", "again", &error), ==,
	                AI_AGENT_SEND_FAILED);
	g_assert_nonnull(strstr(error->message, "input token limit"));
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, 2);
}

/* ----------------------------------------------------------------
 * The tool
 * ---------------------------------------------------------------- */

static gchar *
call_tool(AiToolExecutor *executor, const gchar *name, const gchar *json,
          GError **error)
{
	g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string("t", name, json);

	return ai_tool_executor_execute(executor, use, NULL, error);
}

static void
test_tool(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new();
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *out = NULL;
	g_autofree gchar         *waited = NULL;

	ai_tool_executor_set_brigade(executor, brigade);
	ai_mock_provider_push_text(mock, "one");
	ai_mock_provider_push_text(mock, "two");
	start(brigade, mock, "a", "go");
	spin_until(ai_brigade_is_settled(brigade, "a"));

	g_assert_null(call_tool(executor, "agent_send", "{\"agent_id\":\"a\"}",
	                        &error));
	g_assert_nonnull(strstr(error->message, "message"));
	g_clear_error(&error);
	g_assert_null(call_tool(executor, "agent_send",
	                        "{\"agent_id\":\"b\",\"message\":\"x\"}", &error));
	g_assert_nonnull(strstr(error->message, "known agents: a"));
	g_clear_error(&error);

	out = call_tool(executor, "agent_send",
	                "{\"agent_id\":\"a\",\"message\":\"x\"}", &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(out, "working again"));

	/* Waiting is for the answer to what was just asked. */
	waited = call_tool(executor, "agent_wait", "{\"agent_id\":\"a\"}", &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(waited, "two"));
}

/* ----------------------------------------------------------------
 * Reading one
 * ---------------------------------------------------------------- */

static void
script(AiMockProvider *mock)
{
	ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\"/\"}");
	ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\"/usr\"}");
	ai_mock_provider_push_text(mock, "all done");
}

static void
on_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ai_conversation_send_finish(AI_CONVERSATION(source), result, NULL);
	*(gboolean *)user_data = TRUE;
}

/*
 * The same script through a conversation and through an agent gives the
 * same transcript.  This is what holds the two foldings together.
 */
static void
test_transcript_is_a_conversations(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) one = ai_mock_provider_new();
	g_autoptr(AiMockProvider) two = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = NULL;
	g_autofree gchar         *expected = NULL;
	g_autofree gchar         *actual = NULL;
	gboolean                  done = FALSE;

	script(one);
	script(two);

	conversation = ai_conversation_new(G_OBJECT(one));
	ai_conversation_set_local_tools(conversation, TRUE);
	ai_conversation_send_async(conversation, "look around", NULL, on_sent,
	                           &done);
	spin_until(done);

	{
		g_autoptr(AiAgent) agent = ai_agent_new("a", AI_PROVIDER(two));

		ai_tool_executor_set_stream(ai_agent_get_executor(agent), TRUE);
		g_assert_true(ai_brigade_start(brigade, agent, "look around", NULL));
	}
	spin_until(ai_brigade_is_settled(brigade, "a"));

	expected = ai_transcript_to_text(
		ai_conversation_get_transcript(conversation), 80);
	actual = ai_transcript_to_text(
		ai_agent_get_transcript(ai_brigade_get(brigade, "a")), 80);
	g_assert_cmpstr(actual, ==, expected);
	g_assert_nonnull(strstr(actual, "all done"));
}

typedef struct
{
	guint    asked;
	guint    changes;
	gboolean seen;
} Asking;

static void
on_changed(AiBrigade *brigade, const gchar *id, gpointer user_data)
{
	Asking    *asking = user_data;
	AiAgent   *agent = ai_brigade_get(brigade, id);
	AiToolUse *use = ai_agent_get_pending_approval(agent);

	asking->changes++;
	if (use == NULL) return;

	g_assert_cmpstr(ai_tool_use_get_name(use), ==, "ls");
	g_assert_cmpint(ai_agent_get_state(agent), ==,
	                AI_AGENT_STATE_WAITING_INPUT);
	asking->seen = TRUE;
}

/* A person is asked in a nested loop, as the front-ends do it; the second
 * call is decided without asking anybody. */
static gint
on_ask(AiToolExecutor *executor, AiToolUse *use, gpointer user_data)
{
	Asking *asking = user_data;

	(void)use;
	asking->asked++;
	g_assert_cmpstr(ai_tool_executor_get_approval_agent(executor, NULL), ==,
	                "agent-1");
	if (asking->asked == 1) spin_until(asking->seen);
	return AI_TOOL_APPROVAL_ALLOW;
}

/*
 * An agent that waits for somebody says so, and says for what -- and one
 * whose calls are decided without anybody being asked does not flicker.
 */
static void
test_pending_approval(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiToolExecutor) parent = ai_tool_executor_new();
	g_autoptr(AiAgent)        agent = NULL;
	g_autoptr(GError)         error = NULL;
	Asking                    asking = { 0, 0, FALSE };

	ai_tool_executor_set_brigade(parent, brigade);
	g_signal_connect(parent, "approval-requested", G_CALLBACK(on_ask), &asking);
	g_signal_connect(brigade, "agent-changed", G_CALLBACK(on_changed), &asking);

	agent = ai_tool_executor_create_agent(parent, "ollama", NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_agent_get_id(agent), ==, "agent-1");
	ai_agent_set_provider(agent, AI_PROVIDER(mock));

	ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\"/\"}");
	ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\"/\"}");
	ai_mock_provider_push_text(mock, "done");
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	spin_until(ai_brigade_is_settled(brigade, "agent-1"));

	g_assert_cmpuint(asking.asked, ==, 2);
	g_assert_cmpuint(asking.changes, ==, 2);
	g_assert_null(ai_agent_get_pending_approval(agent));
	g_assert_cmpstr(ai_agent_get_result(agent), ==, "done");
}

/* Handing in a result is not something to ask a person about. */
static void
test_submitting_asks_nobody(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiToolExecutor) parent = ai_tool_executor_new();
	g_autoptr(AiAgent)        agent = NULL;
	Asking                    asking = { 0, 0, FALSE };

	ai_tool_executor_set_brigade(parent, brigade);
	g_signal_connect(parent, "approval-requested", G_CALLBACK(on_ask), &asking);
	agent = ai_tool_executor_create_agent(parent, "ollama", NULL, NULL, NULL);
	ai_agent_set_provider(agent, AI_PROVIDER(mock));
	g_assert_true(ai_agent_set_output_schema(agent, "{\"type\":\"integer\"}",
	                                         NULL));
	ai_mock_provider_push_tool_use(mock, "submit_output", "{\"output\":3}");
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	spin_until(ai_brigade_is_settled(brigade, "agent-1"));
	g_assert_cmpstr(ai_agent_get_output(agent), ==, "3");
	g_assert_cmpuint(asking.asked, ==, 0);
}

/* ----------------------------------------------------------------
 * Typed results
 * ---------------------------------------------------------------- */

#define SCHEMA "{\"type\":\"object\",\"properties\":{\"n\":{\"type\":" \
               "\"integer\",\"minimum\":1}},\"required\":[\"n\"]}"

static AiAgent *
typed(AiProvider *provider, const gchar *schema)
{
	AiAgent           *agent = ai_agent_new("a", provider);
	g_autoptr(GError)  error = NULL;

	g_assert_true(ai_agent_set_output_schema(agent, schema, &error));
	g_assert_no_error(error);
	return agent;
}

/* A result that does not fit is answered with what is wrong with it. */
static void
test_typed(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        agent = typed(AI_PROVIDER(mock), SCHEMA);
	g_autofree gchar         *answer = NULL;
	g_autofree gchar         *text = NULL;

	ai_mock_provider_push_tool_use(mock, "submit_output", "{\"n\":0}");
	ai_mock_provider_push_tool_use(mock, "submit_output", "{\"n\":4}");
	ai_mock_provider_push_text(mock, "handed in");

	g_assert_true(ai_brigade_start(brigade, agent, "count", NULL));
	spin_until(ai_brigade_is_settled(brigade, "a"));

	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_DONE);
	g_assert_cmpstr(ai_agent_get_output(agent), ==, "{\"n\":4}");
	text = ai_transcript_to_text(ai_agent_get_transcript(agent), 0);
	{
		GList            *history = ai_agent_get_history(agent);
		g_autofree gchar *json = NULL;
		g_autoptr(JsonNode) node =
			ai_message_to_json(g_list_nth_data(history, 2));

		json = json_to_string(node, FALSE);
		g_assert_nonnull(strstr(json, "below the minimum of 1"));
	}

	/* Collecting it gives the data, not the remark after it. */
	answer = ai_brigade_reap(brigade, "a", NULL);
	g_assert_cmpstr(answer, ==, "{\"n\":4}");
}

/* A schema for something other than an object, and a model that forgets
 * the tool: it is asked again. */
static void
test_typed_asked_again(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        agent = typed(AI_PROVIDER(mock),
		"{\"type\":\"array\",\"items\":{\"type\":\"string\"}}");

	ai_mock_provider_push_text(mock, "It is a, b and c.");
	ai_mock_provider_push_tool_use(mock, "submit_output",
	                               "{\"output\":[\"a\",\"b\"]}");
	ai_mock_provider_push_text(mock, "done");

	g_assert_true(ai_brigade_start(brigade, agent, "list", NULL));
	spin_until(ai_brigade_is_settled(brigade, "a"));
	g_assert_cmpstr(ai_agent_get_output(agent), ==, "[\"a\",\"b\"]");
	g_assert_cmpuint(ai_agent_get_run_count(agent), ==, 1);
}

/* Prose is never handed back as data. */
static void
test_typed_never(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        agent = typed(AI_PROVIDER(mock), SCHEMA);

	ai_mock_provider_set_fallback(mock, "I would rather not.");
	g_assert_true(ai_brigade_start(brigade, agent, "count", NULL));
	spin_until(ai_brigade_is_settled(brigade, "a"));

	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_FAILED);
	g_assert_null(ai_agent_get_output(agent));
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, 3);
	g_assert_nonnull(strstr(ai_agent_get_error(agent)->message, "schema"));
}

/* ----------------------------------------------------------------
 * Wrapped CLIs
 * ---------------------------------------------------------------- */

/* A `claude` that answers the n-th call with the n-th reply file. */
#define FAKE_CLAUDE \
	"#!/bin/bash\n" \
	"d='%s'\n" \
	"n=$(( $(cat \"$d/n\" 2>/dev/null || echo 0) + 1 )); echo $n > \"$d/n\"\n" \
	"printf '%%s\\n' \"$*\" >> \"$d/argv.log\"\n" \
	"pwd >> \"$d/cwd.log\"\n" \
	"cat > \"$d/stdin.$n\"\n" \
	"r=$(cat \"$d/reply.$n\")\n" \
	"echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-1\"}'\n" \
	"printf '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"%%s\"}]}}\\n' \"$r\"\n" \
	"printf '{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"%%s\",\"session_id\":\"sess-1\",\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}\\n' \"$r\"\n"

static AiClaudeCodeClient *
fake_claude(const gchar *dir, const gchar * const *replies)
{
	AiClaudeCodeClient *client = ai_claude_code_client_new();
	g_autofree gchar   *script_text = g_strdup_printf(FAKE_CLAUDE, dir);
	g_autofree gchar   *path = write_script(dir, "claude", script_text);
	guint               i;

	for (i = 0; replies[i] != NULL; i++)
	{
		g_autofree gchar *name = g_strdup_printf("%s/reply.%u", dir, i + 1);

		g_assert_true(g_file_set_contents(name, replies[i], -1, NULL));
	}

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), path);
	return client;
}

static gchar *
slurp(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar            *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

/* A follow-up to a CLI resumes the CLI's own session, and is not sent the
 * history the session already has. */
static void
test_cli_session(void)
{
	static const gchar * const replies[] = { "one", "two", "three", NULL };
	g_autofree gchar              *dir = g_dir_make_tmp("ai-agent-XXXXXX", NULL);
	g_autofree gchar              *other = g_dir_make_tmp("ai-agent-XXXXXX", NULL);
	g_autoptr(AiClaudeCodeClient)  client = fake_claude(dir, replies);
	g_autoptr(AiBrigade)           brigade = local_brigade();
	g_autoptr(AiAgent)             agent = ai_agent_new("a", AI_PROVIDER(client));
	g_auto(GStrv)                  argv = NULL;
	g_autofree gchar              *log = NULL;
	g_autofree gchar              *second = NULL;
	g_autofree gchar              *third = NULL;

	ai_agent_set_working_directory(agent, dir);
	g_assert_true(ai_brigade_start(brigade, agent, "first", NULL));
	spin_until(ai_brigade_is_settled(brigade, "a"));
	g_assert_cmpstr(ai_agent_get_result(agent), ==, "one");

	g_assert_cmpint(ai_brigade_send(brigade, "a", "second", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_brigade_is_settled(brigade, "a"));
	g_assert_cmpstr(ai_agent_get_result(agent), ==, "two");

	/* Somewhere else there is no such session: it is given the history. */
	ai_agent_set_working_directory(agent, other);
	g_assert_cmpint(ai_brigade_send(brigade, "a", "third", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_brigade_is_settled(brigade, "a"));

	log = slurp(dir, "argv.log");
	argv = g_strsplit(log, "\n", -1);
	g_assert_null(strstr(argv[0], "--resume"));
	g_assert_nonnull(strstr(argv[1], "--resume=sess-1"));
	g_assert_null(strstr(argv[2], "--resume"));
	second = slurp(dir, "stdin.2");
	g_assert_nonnull(strstr(second, "second"));
	g_assert_null(strstr(second, "first"));
	third = slurp(dir, "stdin.3");
	g_assert_nonnull(strstr(third, "first"));
	g_assert_nonnull(strstr(third, "two"));

	remove_tree(dir);
	remove_tree(other);
}

/* A CLI with a schema flag is given it; its reply is checked all the same,
 * and asked for again. */
static void
test_cli_typed(void)
{
	static const gchar * const replies[] = { "no", "{\\\"n\\\":3}", NULL };
	g_autofree gchar              *dir = g_dir_make_tmp("ai-agent-XXXXXX", NULL);
	g_autoptr(AiClaudeCodeClient)  client = fake_claude(dir, replies);
	g_autoptr(AiBrigade)           brigade = local_brigade();
	g_autoptr(AiAgent)             agent = typed(AI_PROVIDER(client), SCHEMA);
	g_autofree gchar              *log = NULL;

	g_assert_true(ai_brigade_start(brigade, agent, "count", NULL));
	spin_until(ai_brigade_is_settled(brigade, "a"));
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_DONE);
	g_assert_cmpstr(ai_agent_get_output(agent), ==, "{\"n\":3}");
	log = slurp(dir, "argv.log");
	g_assert_nonnull(strstr(log, "--json-schema"));
	remove_tree(dir);
}

/* ----------------------------------------------------------------
 * Where it works
 * ---------------------------------------------------------------- */

static void
test_project(void)
{
	g_autofree gchar         *dir = g_dir_make_tmp("ai-agent-XXXXXX", NULL);
	g_autofree gchar         *agents = g_build_filename(dir, ".claude", "agents", NULL);
	g_autofree gchar         *file = g_build_filename(agents, "local.md", NULL);
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiToolExecutor) parent = ai_tool_executor_new();
	g_autoptr(AiResourceRegistry) registry = ai_resource_registry_new();
	g_autoptr(AiAgent)        agent = NULL;
	g_autoptr(AiAgent)        plain = NULL;
	g_autoptr(GError)         error = NULL;
	AiToolExecutor           *child;
	GList                    *tools;
	guint                     n = 0;

	g_assert_cmpint(g_mkdir_with_parents(agents, 0700), ==, 0);
	g_assert_true(g_file_set_contents(file,
		"---\nname: local\ndescription: x\ntools: read, ls\n---\nBe local.\n",
		-1, NULL));

	ai_tool_executor_set_brigade(parent, brigade);
	ai_tool_executor_set_resource_registry(parent, registry);

	/* That project's agent, which this one has never heard of. */
	g_assert_null(ai_tool_executor_create_agent(parent, "ollama/m", "local",
	                                            NULL, &error));
	g_clear_error(&error);
	agent = ai_tool_executor_create_agent(parent, "ollama/m", "local", dir,
	                                      &error);
	g_assert_no_error(error);
	child = ai_agent_get_executor(agent);

	g_assert_cmpstr(ai_tool_executor_get_working_directory(child), ==, dir);
	g_assert_cmpstr(ai_agent_get_project(agent), ==, dir);
	g_assert_cmpstr(ai_agent_get_model(agent), ==, "m");
	g_assert_cmpstr(ai_agent_get_system_prompt(agent), ==, "Be local.\n");
	for (tools = ai_tool_executor_get_tools(child); tools != NULL;
	     tools = tools->next) n++;
	g_assert_cmpuint(n, ==, 2);

	plain = ai_tool_executor_create_agent(parent, "ollama", NULL, dir, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(ai_agent_get_system_prompt(plain), dir));

	g_assert_null(ai_tool_executor_create_agent(parent, "ollama", NULL,
	                                            "/nonexistent/x", &error));
	g_assert_nonnull(strstr(error->message, "not a directory"));
	g_clear_error(&error);
	g_assert_null(ai_tool_executor_create_agent(parent, "ollama", NULL,
	                                            "no-such-project", &error));
	g_assert_nonnull(error);

	remove_tree(dir);
}

typedef struct
{
	AiToolExecutor *executor;
	GCancellable   *cancellable;
	AiAgent        *agent;
} Probe;

static gchar *
on_probe(AiToolUse *use, GCancellable *cancellable, GError **error,
         gpointer user_data)
{
	Probe *probe = user_data;

	(void)use; (void)cancellable;
	g_clear_object(&probe->agent);
	probe->agent = ai_tool_executor_create_agent(probe->executor, NULL, NULL,
	                                             NULL, error);
	g_cancellable_cancel(probe->cancellable);
	return probe->agent != NULL ? g_strdup("ok") : NULL;
}

/* An agent that inherits the conversation's provider gets one like it, not
 * it: both stream, and would read each other's words. */
static void
test_inherited_provider_is_a_copy(void)
{
	TServer                  *server = tserver_new();
	g_autoptr(AiConfig)       config = ai_config_new();
	g_autoptr(AiOllamaClient) ollama = NULL;
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiToolExecutor) parent = ai_tool_executor_new();
	g_autoptr(AiTool)         tool = ai_tool_new("probe", "x");
	g_autoptr(AiMessage)      message = ai_message_new_user("go");
	g_autoptr(GList)          messages = g_list_append(NULL, message);
	g_autoptr(GCancellable)   cancellable = g_cancellable_new();
	g_autoptr(AiConfig)       theirs = NULL;
	Probe                     probe = { parent, cancellable, NULL };
	AiProvider               *own;

	tserver_set_response(server, 200,
		"{\"model\":\"m\",\"message\":{\"role\":\"assistant\",\"content\":"
		"\"\",\"tool_calls\":[{\"id\":\"c1\",\"function\":{\"name\":"
		"\"probe\",\"arguments\":{}}}]},\"done\":true}");
	ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, server->base_url);
	ollama = ai_ollama_client_new_with_config(config);
	ai_client_set_model(AI_CLIENT(ollama), "some-model");

	ai_tool_executor_set_brigade(parent, brigade);
	ai_tool_executor_register_callback(parent, tool, on_probe, &probe, NULL);
	g_free(ai_tool_executor_run(parent, AI_PROVIDER(ollama), messages, NULL, 0,
	                            cancellable, NULL));

	g_assert_nonnull(probe.agent);
	own = ai_agent_get_provider(probe.agent);
	g_assert_true(AI_IS_OLLAMA_CLIENT(own));
	g_assert_true(own != AI_PROVIDER(ollama));
	g_assert_cmpstr(ai_client_get_model(AI_CLIENT(own)), ==, "some-model");
	g_object_get(own, "config", &theirs, NULL);
	g_assert_true(theirs == config);

	g_clear_object(&probe.agent);
	tserver_free(server);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *home = g_dir_make_tmp("ai-agent-home-XXXXXX", NULL);
	gint              status;

	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_unsetenv("CLAUDE_CODE_PATH");
	g_assert_cmpint(g_chdir(home), ==, 0);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/agent-followup/after-finish", test_after_finish);
	g_test_add_func("/ai-glib/agent-followup/after-collecting", test_after_collecting);
	g_test_add_func("/ai-glib/agent-followup/collected-bounded", test_collected_are_bounded);
	g_test_add_func("/ai-glib/agent-followup/while-running", test_while_running);
	g_test_add_func("/ai-glib/agent-followup/too-late", test_too_late_for_this_run);
	g_test_add_func("/ai-glib/agent-followup/queued", test_not_settled_with_mail);
	g_test_add_func("/ai-glib/agent-followup/cancel-then-send", test_cancel_then_send);
	g_test_add_func("/ai-glib/agent-followup/budget", test_budget_accumulates);
	g_test_add_func("/ai-glib/agent-followup/tool", test_tool);
	g_test_add_func("/ai-glib/agent-followup/transcript", test_transcript_is_a_conversations);
	g_test_add_func("/ai-glib/agent-followup/pending-approval", test_pending_approval);
	g_test_add_func("/ai-glib/agent-followup/submitting-asks-nobody", test_submitting_asks_nobody);
	g_test_add_func("/ai-glib/agent-followup/typed", test_typed);
	g_test_add_func("/ai-glib/agent-followup/typed-again", test_typed_asked_again);
	g_test_add_func("/ai-glib/agent-followup/typed-never", test_typed_never);
	g_test_add_func("/ai-glib/agent-followup/cli-session", test_cli_session);
	g_test_add_func("/ai-glib/agent-followup/cli-typed", test_cli_typed);
	g_test_add_func("/ai-glib/agent-followup/project", test_project);
	g_test_add_func("/ai-glib/agent-followup/provider-copied", test_inherited_provider_is_a_copy);

	status = g_test_run();
	g_assert_cmpint(g_chdir("/"), ==, 0);
	remove_tree(home);
	return status;
}
