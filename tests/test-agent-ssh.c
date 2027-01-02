/*
 * test-agent-ssh.c - Running an agent on another machine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The ssh here is a script that writes down its arguments and runs the
 * remote command in a shell of its own, which is what sshd does, with an
 * `ai` that is a script too.  Nothing leaves this machine.
 */

#include "agent-test-util.h"

#define FAKE_SSH \
	"#!/bin/bash\n" \
	"d='%s'\n" \
	"printf '%%s\\n' \"$@\" > \"$d/argv\"\n" \
	"if [[ -f \"$d/refuse\" ]]; then echo 'Host key verification failed.' >&2; exit 255; fi\n" \
	"PATH=\"$d:$PATH\" exec /bin/sh -c \"${@: -1}\"\n"

#define FAKE_AI \
	"#!/bin/bash\n" \
	"d='%s'\n" \
	"printf '%%s\\n' \"$@\" > \"$d/ai-argv\"\n" \
	"pwd > \"$d/ai-cwd\"\n" \
	"cat > \"$d/ai-stdin\"\n" \
	"if [[ -f \"$d/hang\" ]]; then printf 'so far'; exec sleep 60; fi\n" \
	"if [[ -f \"$d/fail\" ]]; then echo 'no such model' >&2; exit 3; fi\n" \
	"cat \"$d/reply\"\n"

typedef struct
{
	gchar       *dir;
	AiSshWorker *worker;
	AiBrigade   *brigade;
} Fixture;

static void
put(Fixture *fixture, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(fixture->dir, name, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gchar *
got(Fixture *fixture, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fixture->dir, name, NULL);
	gchar            *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

static void
setup(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *ssh_text = NULL;
	g_autofree gchar *ai_text = NULL;
	g_autofree gchar *ssh = NULL;
	g_autofree gchar *ai = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	fixture->dir = g_dir_make_tmp("ai-agent-ssh-XXXXXX", NULL);
	ssh_text = g_strdup_printf(FAKE_SSH, fixture->dir);
	ai_text = g_strdup_printf(FAKE_AI, fixture->dir);
	ssh = write_script(fixture->dir, "ssh", ssh_text);
	ai = write_script(fixture->dir, "ai", ai_text);
	put(fixture, "reply", "h\303\251llo from there\n");

	fixture->worker = ai_ssh_worker_new("zach@buildbox", &error);
	g_assert_no_error(error);
	ai_ssh_worker_set_ssh_program(fixture->worker, ssh);
	fixture->brigade = ai_brigade_new();
	g_assert_true(ai_brigade_add_machine(fixture->brigade, "box",
	                                     AI_AGENT_WORKER(fixture->worker),
	                                     NULL));
}

static void
teardown(Fixture *fixture, gconstpointer data)
{
	(void)data;
	g_object_unref(fixture->brigade);
	g_object_unref(fixture->worker);
	remove_tree(fixture->dir);
	g_free(fixture->dir);
}

static AiAgent *
start(Fixture *fixture, const gchar *provider, const gchar *model,
      const gchar *prompt)
{
	g_autoptr(AiAgent) agent = ai_agent_new("a", NULL);
	g_autoptr(GError)  error = NULL;

	ai_agent_set_machine(agent, "box");
	ai_agent_set_provider_name(agent, provider);
	ai_agent_set_model(agent, model);
	ai_agent_set_working_directory(agent, fixture->dir);
	g_assert_true(ai_brigade_start(fixture->brigade, agent, prompt, &error));
	g_assert_no_error(error);
	return ai_brigade_get(fixture->brigade, "a");
}

/* What ssh could take for an option, and what a shell would look at. */
static void
test_hosts(void)
{
	static const gchar * const good[] = {
		"buildbox", "zach@10.0.0.2", "zach@build-box.example.com", "[::1]",
		"fe80::1", NULL
	};
	static const gchar * const bad[] = {
		"", "-oProxyCommand=id", "zach@-oProxyCommand=id", "a b", "a;id",
		"$(id)", "a@b@c", "zach@", "a%h", "a\nb", "ssh://x/y", NULL
	};
	guint i;

	for (i = 0; good[i] != NULL; i++)
	{
		g_autoptr(AiSshWorker) worker = ai_ssh_worker_new(good[i], NULL);

		g_assert_nonnull(worker);
		g_assert_cmpstr(ai_ssh_worker_get_host(worker), ==, good[i]);
	}
	for (i = 0; bad[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_null(ai_ssh_worker_new(bad[i], &error));
		g_assert_nonnull(error);
	}
}

static void
test_runs_there(Fixture *fixture, gconstpointer data)
{
	AiAgent          *agent = start(fixture, "claude-code", "opus; id",
	                                "say $(id) `id` 'hi'\n@/etc/passwd");
	g_autofree gchar *argv = NULL;
	g_autofree gchar *there = NULL;
	g_autofree gchar *where = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *text = NULL;
	g_auto(GStrv)     words = NULL;

	(void)data;
	spin_until(ai_brigade_is_settled(fixture->brigade, "a"));
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_DONE);
	g_assert_cmpstr(ai_agent_get_result(agent), ==,
	                "h\303\251llo from there\n");

	argv = got(fixture, "argv");
	g_assert_nonnull(strstr(argv, "BatchMode=yes\n"));
	g_assert_nonnull(strstr(argv, "ForwardAgent=no\n"));
	g_assert_nonnull(strstr(argv, "ForwardX11=no\n"));
	g_assert_nonnull(strstr(argv, "ClearAllForwardings=yes\n"));
	g_assert_nonnull(strstr(argv, "\n--\nzach@buildbox\n"));
	/* The prompt is on stdin, as it was written. */
	g_assert_null(strstr(argv, "passwd"));
	input = got(fixture, "ai-stdin");
	g_assert_cmpstr(input, ==, "say $(id) `id` 'hi'\n@/etc/passwd");

	/* One word each, whatever is in them; and nothing that would let it
	 * act without asking there. */
	there = got(fixture, "ai-argv");
	words = g_strsplit(there, "\n", -1);
	g_assert_true(g_strv_contains((const gchar * const *)words,
	                              "--model=opus; id"));
	g_assert_true(g_strv_contains((const gchar * const *)words,
	                              "--provider=claude-code"));
	g_assert_true(g_strv_contains((const gchar * const *)words, "--no-expand"));
	g_assert_null(strstr(there, "permissions"));
	where = got(fixture, "ai-cwd");
	g_assert_true(g_str_has_prefix(where, fixture->dir));

	target = ai_agent_dup_target(agent);
	g_assert_cmpstr(target, ==, "claude-code/opus; id on box");
	text = ai_transcript_to_text(ai_agent_get_transcript(agent), 0);
	g_assert_nonnull(strstr(text, "llo from there"));
	/* `ai` does not say what it spent. */
	g_assert_cmpint(ai_agent_get_cost_micros(agent), ==, -1);
}

/* It remembers nothing there, so a follow-up takes the conversation along. */
static void
test_follow_up(Fixture *fixture, gconstpointer data)
{
	AiAgent          *agent = start(fixture, NULL, NULL, "first question");
	g_autofree gchar *input = NULL;
	g_autofree gchar *there = NULL;

	(void)data;
	g_assert_cmpint(ai_brigade_send(fixture->brigade, "a", "second question",
	                                NULL), ==, AI_AGENT_SEND_QUEUED);
	spin_until(ai_agent_get_run_count(agent) == 2 &&
	           ai_brigade_is_settled(fixture->brigade, "a"));
	input = got(fixture, "ai-stdin");
	g_assert_nonnull(strstr(input, "User: first question"));
	g_assert_nonnull(strstr(input, "llo from there"));
	g_assert_true(g_str_has_suffix(input, "second question"));
	there = got(fixture, "ai-argv");
	g_assert_null(strstr(there, "--provider"));
}

static void
test_failures(Fixture *fixture, gconstpointer data)
{
	AiAgent *agent;

	(void)data;
	put(fixture, "refuse", "");
	agent = start(fixture, NULL, NULL, "x");
	spin_until(ai_brigade_is_settled(fixture->brigade, "a"));
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_FAILED);
	g_assert_nonnull(strstr(ai_agent_get_error(agent)->message,
	                        "cannot reach zach@buildbox: Host key"));
	{
		g_autofree gchar *path = g_build_filename(fixture->dir, "refuse", NULL);

		g_unlink(path);
	}

	put(fixture, "fail", "");
	g_assert_cmpint(ai_brigade_send(fixture->brigade, "a", "y", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_brigade_is_settled(fixture->brigade, "a"));
	g_assert_nonnull(strstr(ai_agent_get_error(agent)->message, "status 3"));
	g_assert_nonnull(strstr(ai_agent_get_error(agent)->message,
	                        "no such model"));

	/* A directory that is not there is not "here". */
	ai_agent_set_working_directory(agent, "/nonexistent/it's");
	g_assert_cmpint(ai_brigade_send(fixture->brigade, "a", "z", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_brigade_is_settled(fixture->brigade, "a"));
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_FAILED);
}

static void
test_cancel(Fixture *fixture, gconstpointer data)
{
	AiAgent          *agent;
	g_autofree gchar *peek = NULL;
	gint64            began;

	(void)data;
	put(fixture, "hang", "");
	agent = start(fixture, NULL, NULL, "x");
	while (peek == NULL)
	{
		g_main_context_iteration(NULL, TRUE);
		peek = ai_brigade_read_output(fixture->brigade, "a");
	}
	g_assert_cmpstr(peek, ==, "so far");

	began = g_get_monotonic_time();
	ai_agent_cancel(agent);
	spin_until(ai_agent_get_result(agent) != NULL);
	g_assert_cmpint(g_get_monotonic_time() - began, <, 5 * G_USEC_PER_SEC);
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_CANCELLED);
	g_assert_cmpstr(ai_agent_get_result(agent), ==, "so far");
}

static void
test_typed(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiAgent) agent = ai_agent_new("a", NULL);

	(void)data;
	put(fixture, "reply", "```json\n{\"n\": 3}\n```\n");
	ai_agent_set_machine(agent, "box");
	g_assert_true(ai_agent_set_output_schema(agent, "{\"type\":\"object\","
		"\"required\":[\"n\"]}", NULL));
	g_assert_true(ai_brigade_start(fixture->brigade, agent, "count", NULL));
	spin_until(ai_brigade_is_settled(fixture->brigade, "a"));
	g_assert_cmpstr(ai_agent_get_output(agent), ==, "{\"n\":3}");
}

/* From the tool: a name the person gave, and the agent runs there. */
static void
test_spawned(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new();
	g_autoptr(AiToolUse)      use = ai_tool_use_new_from_json_string("t",
		"agent_spawn", "{\"prompt\":\"go\",\"machine\":\"box\"}");
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *out = NULL;

	(void)data;
	ai_tool_executor_set_brigade(executor, fixture->brigade);
	out = ai_tool_executor_execute(executor, use, NULL, &error);
	g_assert_no_error(error);
	spin_until(ai_brigade_is_settled(fixture->brigade, "agent-1"));
	g_assert_cmpstr(ai_agent_get_machine(ai_brigade_get(fixture->brigade,
	                                                    "agent-1")), ==, "box");
}

#define ADD(path, func) \
	g_test_add("/ai-glib/agent-ssh/" path, Fixture, NULL, setup, func, teardown)

/* "box:" in front of a target is the machine, and a colon in a model is
 * none; in a comparison with sandboxes it has none and the others do. */
static void
test_targets(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new();
	g_autoptr(AiAgent) plain = NULL;
	g_autoptr(AiAgent) whole = NULL;
	g_autoptr(AiAgent) here = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *local = NULL;
	const gchar *const both[] = { "box:", "box:ollama/qwen3:8b", NULL };
	g_autoptr(GList) agents = NULL;
	AiAgentGroup *group;
	GList *l;

	(void)data;
	ai_tool_executor_set_brigade(executor, fixture->brigade);
	plain = ai_tool_executor_create_agent(executor, "box:", NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_agent_get_machine(plain), ==, "box");
	whole = ai_tool_executor_create_agent(executor, "box:ollama/qwen3:8b", NULL, NULL, &error);
	g_assert_no_error(error);
	shown = ai_agent_dup_target(whole);
	g_assert_cmpstr(shown, ==, "ollama/qwen3:8b on box");
	here = ai_tool_executor_create_agent(executor, "ollama/qwen3:8b", NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_null(ai_agent_get_machine(here));
	local = ai_agent_dup_target(here);
	g_assert_cmpstr(local, ==, "ollama/qwen3:8b");
	g_assert_null(ai_tool_executor_create_agent(executor, "elsewhere:ollama", NULL, NULL, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);

	/* There is no sandbox at all here, and none is missing. */
	group = ai_tool_executor_fan_out(executor, "hello", both, TRUE, &error);
	g_assert_no_error(error);
	agents = ai_agent_group_list_agents(group);
	g_assert_cmpuint(g_list_length(agents), ==, 2);
	for (l = agents; l != NULL; l = l->next)
		while (!ai_agent_state_is_settled(ai_agent_get_state(l->data)))
			g_main_context_iteration(NULL, TRUE);
	for (l = agents; l != NULL; l = l->next)
		g_assert_cmpint(ai_agent_get_state(l->data), ==, AI_AGENT_STATE_DONE);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *home = g_dir_make_tmp("ai-agent-home-XXXXXX", NULL);
	gint              status;

	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_assert_cmpint(g_chdir(home), ==, 0);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/agent-ssh/hosts", test_hosts);
	ADD("runs-there", test_runs_there);
	ADD("targets", test_targets);
	ADD("follow-up", test_follow_up);
	ADD("failures", test_failures);
	ADD("cancel", test_cancel);
	ADD("typed", test_typed);
	ADD("spawned", test_spawned);

	status = g_test_run();
	g_assert_cmpint(g_chdir("/"), ==, 0);
	remove_tree(home);
	return status;
}
