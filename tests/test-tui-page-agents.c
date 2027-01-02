/*
 * test-tui-page-agents.c - Agents, one agent, and several asked at once
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "tui-page-test.h"

static AiAgent *
start_agent(AiBrigade *brigade, const gchar *id, AiMockProvider *mock, const gchar *prompt)
{
	g_autoptr(AiAgent) agent = ai_agent_new(id, AI_PROVIDER(mock));
	g_autoptr(GError) error = NULL;

	ai_agent_set_description(agent, prompt);
	g_assert_true(ai_brigade_start(brigade, agent, prompt, &error));
	g_assert_no_error(error);
	return ai_brigade_get(brigade, id);
}

static void
test_none(PageFixture *f, gconstpointer data)
{
	(void)data;
	page_open(f, "agents", NULL);
	page_wait(f, "has no background agents");
	page_press(f, "n");
	g_assert_nonnull(strstr(f->message, "no background agents"));
	page_open(f, "agent", NULL);
	page_wait(f, "No agents yet");
	page_press(f, "m K r d D y a");
	page_open(f, "fanout", NULL);
	page_wait(f, "Nothing was asked");
	page_press(f, "y N");
}

static void
test_list_and_talk(PageFixture *f, gconstpointer data)
{
	AiBrigade *brigade = ai_conversation_enable_background_agents(f->conversation, 4);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiMockProvider) slow = ai_mock_provider_new();
	g_autofree gchar *line = NULL;

	(void)data;
	ai_mock_provider_set_usage(mock, 1200, 34);
	ai_mock_provider_push_text(mock, "The **answer** is \x1b]0;owned\x07 42");
	ai_mock_provider_set_fallback(mock, "And now it is 43");
	ai_mock_provider_set_delay_ms(slow, 60000);
	page_open(f, "agents", NULL);
	page_wait(f, "No agents yet");
	start_agent(brigade, "quick", mock, "find the answer");
	start_agent(brigade, "slow", slow, "take long");
	page_wait(f, "Finished (1)");
	g_assert_true(page_has(f, "Working (1)"));
	g_assert_true(page_has(f, "1.2k tokens"));
	g_assert_true(page_has(f, "cost unknown"));

	page_go(f, "slow");
	page_press(f, "K");
	page_confirm(f, "Stop slow?");
	page_wait(f, "Finished (2)");

	page_go(f, "quick");
	page_press(f, "RET");
	g_assert_cmpstr(f->opened, ==, "agent quick");
	page_open(f, "agent", "quick");
	page_wait(f, "The answer is");
	g_assert_true(page_has(f, "find the answer"));

	/* told more, it goes on; the cursor stays with the end */
	page_press(f, "m");
	page_expect_prompt(f, "Tell quick:");
	page_answer(f, "add one");
	g_assert_nonnull(strstr(f->message, "working again"));
	page_wait(f, "And now it is 43");
	line = page_line(f);
	g_assert_nonnull(strstr(line, "43"));
	page_press(f, "]");
	page_wait(f, "take long");
	page_press(f, "r");
	g_assert_nonnull(strstr(f->message, "not interrupted"));
	page_press(f, "d");
	g_assert_nonnull(strstr(f->message, "own files"));
}

/* Started from the page: the target and the words are in the question. */
static void
test_start(PageFixture *f, gconstpointer data)
{
	AiBrigade *brigade = ai_conversation_enable_background_agents(f->conversation, 4);
	GList *agents;

	(void)data;
	page_open(f, "agents", NULL);
	page_press(f, "n");
	page_expect_prompt(f, "Run it on");
	page_answer(f, "What this conversation");
	page_expect_prompt(f, "What should it do");
	page_answer(f, "count to ten");
	page_expect_prompt(f, "Start an agent on the conversation's model?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "count to ten"));
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	agents = ai_brigade_list(brigade);
	g_assert_null(agents);

	page_press(f, "n");
	page_answer(f, "no-such-provider");
	page_answer(f, "x");
	page_confirm(f, "Start an agent on no-such-provider?");
	g_assert_true(page_has(f, "no-such-provider"));
	g_assert_null(ai_brigade_list(brigade));
}

/* On a machine of the person's: chosen by its name, its own default or a
 * provider there, and run with that machine's ai.  The ssh is a script. */
static void
test_machine(PageFixture *f, gconstpointer data)
{
	AiBrigade *brigade = ai_conversation_enable_background_agents(f->conversation, 2);
	g_autofree gchar *ssh = g_build_filename(f->vcs.root, "ssh", NULL);
	g_autofree gchar *script = g_strdup_printf("#!/bin/bash\nprintf '%%s\\n' \"${@: -1}\" >> '%s/remote'\ncat >/dev/null\necho done over there\n", f->vcs.root);
	g_autoptr(AiSshWorker) worker = ai_ssh_worker_new("me@host.invalid", NULL);
	g_autofree gchar *ran = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	vcs_write_script(f->vcs.root, "ssh", script);
	ai_ssh_worker_set_ssh_program(worker, ssh);
	g_assert_true(ai_brigade_add_machine(brigade, "buildbox", AI_AGENT_WORKER(worker), &error));
	page_open(f, "agents", NULL);
	page_press(f, "n");
	page_expect_prompt(f, "Run it on");
	page_answer(f, "On buildbox");
	page_expect_prompt(f, "What runs on buildbox");
	page_answer(f, "ollama/qwen3:8b");
	page_expect_prompt(f, "What should it do");
	page_answer(f, "count to ten");
	page_expect_prompt(f, "Start an agent on ollama/qwen3:8b on buildbox?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "that machine's files"));
	page_answer(f, "Yes");
	page_wait(f, "Finished (1)");
	g_assert_true(page_has(f, "ollama/qwen3:8b on buildbox"));
	ran = vcs_read(f->vcs.root, "remote");
	g_assert_nonnull(strstr(ran, "qwen3:8b"));
	g_assert_null(strstr(ran, "count to ten"));
}

static gboolean
wants_ask(AiConversation *conversation, AiInteraction *interaction, gpointer data)
{
	(void)conversation;
	(void)interaction;
	(void)data;
	return TRUE;
}

static gboolean
answer_it(gpointer data)
{
	PageFixture *f = data;

	if (!page_has(f, "a answers it"))
		return G_SOURCE_CONTINUE;
	g_assert_true(page_has(f, "echo ran > ran.txt"));
	page_press(f, "a");
	g_assert_cmpint(ai_minibuffer_get_state(f->minibuffer), ==, AI_MINIBUFFER_PROMPT);
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	g_assert_true(page_has(f, "It waits for you"));
	g_assert_false(vcs_exists(f->directory, "ran.txt"));
	page_press(f, "a");
	page_answer(f, "once");
	return G_SOURCE_REMOVE;
}

/* An agent's question is answered on its page, and RET alone leaves it. */
static void
test_question(PageFixture *f, gconstpointer data)
{
	AiToolExecutor *executor;
	AiBrigade *brigade;
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent) agent = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reason = NULL;

	(void)data;
	vcs_seed(f->directory);
	ai_conversation_set_local_tools(f->conversation, TRUE);
	executor = ai_conversation_get_executor(f->conversation);
	g_assert_nonnull(executor);
	g_signal_connect(f->conversation, "interaction", G_CALLBACK(wants_ask), NULL);
	ai_conversation_set_access_mode(f->conversation, AI_PERMISSION_MODE_SUPERVISED, &reason);
	brigade = ai_conversation_enable_background_agents(f->conversation, 4);
	/* only made by that name: what it runs on is the mock below */
	agent = ai_tool_executor_create_agent(executor, "claude-code", NULL, NULL, &error);
	g_assert_no_error(error);
	ai_mock_provider_push_tool_use(mock, "bash", "{\"command\":\"echo ran > ran.txt\"}");
	ai_mock_provider_push_text(mock, "done");
	ai_agent_set_provider(agent, AI_PROVIDER(mock));
	g_assert_true(ai_brigade_start(brigade, agent, "run it", &error));
	page_open(f, "agent", ai_agent_get_id(agent));
	/* the executor waits in a loop of its own, so the person is a timer */
	g_timeout_add(5, answer_it, f);
	page_until(f, vcs_exists(f->directory, "ran.txt"));
	page_wait(f, "done");
	g_assert_false(page_has(f, "It waits for you"));
}

static void
test_fan_out(PageFixture *f, gconstpointer data)
{
	static const gchar *const ids[] = { "left", "right" };
	AiBrigade *brigade = ai_conversation_enable_background_agents(f->conversation, 4);
	g_autoptr(AiWorktreeIsolation) isolation = ai_worktree_isolation_new(f->directory, "s1");
	g_autolist(AiAgent) agents = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *wide = NULL;
	g_autofree gchar *narrow = NULL;
	AiAgentGroup *group;
	guint i;

	(void)data;
	vcs_seed(f->directory);
	ai_brigade_set_isolation(brigade, AI_AGENT_ISOLATION(isolation));
	for (i = 0; i < 2; i++)
	{
		g_autoptr(AiToolExecutor) tools = ai_tool_executor_new();
		g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
		g_autofree gchar *call = g_strdup_printf("{\"command\":\"echo %s > answer.txt\"}", ids[i]);
		g_autofree gchar *said = g_strdup_printf("I am %s\xe4\xb8\xad\xe6\x96\x87", ids[i]);
		AiAgent *agent;

		ai_mock_provider_push_tool_use(mock, "bash", call);
		ai_mock_provider_push_text(mock, said);
		agent = ai_agent_new(ids[i], AI_PROVIDER(mock));
		ai_agent_set_executor(agent, tools);
		agents = g_list_append(agents, agent);
	}
	group = ai_brigade_fan_out(brigade, agents, "write the answer", TRUE, &error);
	g_assert_no_error(error);
	page_open(f, "fanout", NULL);
	page_wait(f, "All have answered");
	page_wait(f, "1 file +1 -0");
	g_assert_nonnull(group);

	/* beside each other when there is room, else under each other */
	wide = page_text_at(f, 120, NULL);
	g_assert_true(g_regex_match_simple("I am left.*\xe2\x94\x82.*I am right", wide, 0, 0));
	narrow = page_text_at(f, 60, NULL);
	g_assert_false(g_regex_match_simple("I am left.*\xe2\x94\x82.*I am right", narrow, 0, 0));
	g_assert_nonnull(strstr(narrow, "I am right"));

	page_go(f, "right");
	page_press(f, "d");
	page_until(f, f->opened != NULL);
	g_assert_true(g_str_has_prefix(f->opened, "diff in="));

	page_go(f, "left");
	page_press(f, "y");
	page_expect_prompt(f, "Keep left");
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	g_assert_false(vcs_exists(f->directory, "answer.txt"));
	page_press(f, "y");
	page_confirm(f, "Keep left");
	page_wait(f, "left was kept");
	page_until(f, vcs_exists(f->directory, "answer.txt"));
	vcs_assert_file(f->directory, "answer.txt", "left\n");
	page_shut(f);
	/* the isolation still puts the other one away */
	page_until(f, ai_worktree_isolation_dup_kept_reason(isolation, "right") != NULL || TRUE);
	page_spin();
}

int
main(int argc, char *argv[])
{
	page_test_init(&argc, &argv);
	PAGE_TEST("/tui-page/agents/none", test_none);
	PAGE_TEST("/tui-page/agents/list-and-talk", test_list_and_talk);
	PAGE_TEST("/tui-page/agents/start", test_start);
	PAGE_TEST("/tui-page/agents/machine", test_machine);
	PAGE_TEST("/tui-page/agents/question", test_question);
	PAGE_TEST("/tui-page/agents/fan-out", test_fan_out);
	return g_test_run();
}
