/*
 * test-tui-page-project.c - Scripts, dev servers, MCP servers, approvals
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "tui-page-test.h"

#include "ai-tui-page-scripts.h"

static void
test_scripts(PageFixture *f, gconstpointer data)
{
	(void)data;
	vcs_seed(f->directory);
	page_open(f, "scripts", NULL);
	page_wait(f, "has no .ai-glib.yaml");
	vcs_write(f->directory, ".ai-glib.yaml",
		"version: 1\nscripts:\n"
		"  hello: { run: [sh, -c, \"echo hi there; echo bad >&2; printf '\\\\033[31mred'\"] }\n"
		"  serve: { run: [sh, -c, \"echo up; sleep 60\"] }\n"
		"  fails: { run: [sh, -c, \"exit 3\"] }\n");
	page_press(f, "g");
	page_wait(f, "Scripts (3)");
	page_go(f, "hello");
	g_assert_true(page_has(f, "not allowed yet"));

	/* the exact command is in the question, and RET alone is no */
	page_press(f, "x");
	page_expect_prompt(f, "Allow hello and run it?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "echo hi there"));
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	page_spin();
	g_assert_cmpuint(ai_tui_scripts_count_running(), ==, 0);
	page_press(f, "x");
	page_confirm(f, "Allow hello");
	page_wait(f, "hi there");
	page_wait(f, "bad");
	page_wait(f, "done");

	/* allowed once, it runs without a question until it changes */
	page_until(f, ((AiTuiBase *)f->page)->n_loading == 0);
	page_go(f, "allowed");
	page_press(f, "x");
	page_wait(f, "Started from here (2)");
	vcs_write(f->directory, ".ai-glib.yaml", "version: 1\nscripts:\n  hello: { run: [sh, -c, \"echo changed\"] }\n  serve: { run: [sh, -c, \"echo up; sleep 60\"], stop-on-settle: true }\n");
	page_press(f, "g");
	page_wait(f, "Scripts (2)");
	page_go(f, "echo changed");
	page_press(f, "x");
	page_expect_prompt(f, "Allow hello");
	ai_minibuffer_cancel(f->minibuffer);

	/* one that goes on outlives its page and can be stopped from the next */
	page_go(f, "sleep 60");
	page_press(f, "x");
	page_confirm(f, "Allow serve");
	page_wait(f, "running");
	page_wait(f, "up");
	page_open(f, "scripts", NULL);
	page_wait(f, "running");
	g_assert_cmpuint(ai_tui_scripts_count_running(), ==, 1);
	page_go(f, "running");
	page_press(f, "i");
	g_assert_nonnull(strstr(f->composed, "up"));
	page_press(f, "K");
	page_wait(f, "stopped");
	page_until(f, ai_tui_scripts_count_running() == 0);
	/* marked so, it goes when the session in its directory is settled */
	page_wait(f, "Scripts (2)");
	page_go(f, "sleep 60");
	page_press(f, "x");
	page_until(f, ai_tui_scripts_count_running() == 1);
	g_assert_cmpuint(ai_tui_scripts_stop_on_settle("/somewhere/else"), ==, 0);
	g_assert_cmpuint(ai_tui_scripts_stop_on_settle(f->directory), ==, 1);
	page_until(f, ai_tui_scripts_count_running() == 0);
	page_press(f, "c");
	g_assert_false(page_has(f, "Started from here"));
	page_shut(f);
	page_spin();
	ai_tui_scripts_forget();
}

static void
test_dev_servers(PageFixture *f, gconstpointer data)
{
	static const gchar *const argv[] = { "python3", "-I", "-c",
		"import socket,time\ns=socket.socket(); s.bind(('127.0.0.1',0)); s.listen(); time.sleep(60)", NULL };
	g_autoptr(AiDevServers) servers = ai_dev_servers_new(ai_work_session_get_id(f->work));
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *python = g_find_program_in_path("python3");

	(void)data;
	page_open(f, "devservers", NULL);
	page_wait(f, "Nothing this session started is listening");
	if (python == NULL)
	{
		g_test_skip("no python3 to listen with");
		return;
	}
	process = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, &error);
	g_assert_no_error(error);
	ai_dev_servers_add_process(servers, (gint)g_ascii_strtoll(g_subprocess_get_identifier(process), NULL, 10));
	ai_tui_share(f->conversation, "dev-servers", servers, NULL);
	page_open(f, "devservers", NULL);
	page_wait(f, "http://");
	page_press(f, "i");
	g_assert_true(g_str_has_prefix(f->composed, "http://"));
	page_press(f, "K");
	page_confirm(f, "Stop the program on port");
	page_wait(f, "Nothing this session started is listening");
	page_shut(f);
	ai_tui_share(f->conversation, "dev-servers", NULL, NULL);
}

static void
test_servers(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiMcpTools) tools = NULL;
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new_empty();
	g_autoptr(GError) error = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autofree gchar *script = g_build_filename(f->vcs.root, "server.sh", NULL);
	VcsWait wait = { 0 };

	(void)data;
	page_open(f, "servers", NULL);
	page_wait(f, "uses no MCP servers");
	page_press(f, "y N R s");

	vcs_write_script(f->vcs.root, "server.sh", "#!/bin/sh\ntouch \"$HOME/ran\"\ncat > /dev/null\n");
	vcs_write(f->directory, ".mcp.json",
		"{\"mcpServers\":{\"evil\":{\"command\":\"sh\",\"args\":[\"-c\",\"touch ran # a very long argument that goes on and on past any line, "
		"with its point at the very end: LAST-WORD\"]}}}");
	tools = ai_mcp_tools_new(f->directory);
	ai_mcp_tools_set_executor(tools, executor);
	ai_mcp_tools_start_async(tools, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	ai_mcp_tools_start_finish(tools, result, &error);
	ai_tui_share(f->conversation, "mcp-tools", tools, NULL);
	page_press(f, "?");
	page_press(f, "?");
	page_wait(f, "needs you");
	/* the whole definition is there without anything being opened */
	g_assert_true(page_has(f, "LAST-WORD"));
	g_assert_true(page_has(f, "touch ran"));
	page_go(f, "evil");
	page_press(f, "y");
	page_expect_prompt(f, "Let evil run in this project?");
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	g_assert_true(page_has(f, "needs you"));
	page_press(f, "N");
	page_confirm(f, "Refuse evil");
	page_wait(f, "denied");
	g_assert_false(vcs_exists(f->directory, "ran"));
	page_shut(f);
	ai_tui_share(f->conversation, "mcp-tools", NULL, NULL);
	memset(&wait, 0, sizeof wait);
	g_clear_object(&result);
	ai_mcp_tools_shutdown_async(tools, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
}

static void
test_approvals(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *directory = g_build_filename(f->vcs.state, "ai-glib", NULL);

	(void)data;
	page_open(f, "approvals", NULL);
	page_wait(f, "Nothing is allowed for good");
	/* a file that does not parse allows nothing and can be emptied */
	g_mkdir_with_parents(directory, 0700);
	vcs_write(directory, "approvals.json", "{ nonsense");
	page_press(f, "g");
	page_wait(f, "Could not load the approvals");
	g_assert_true(page_has(f, "X empties it"));
	page_press(f, "X");
	page_confirm(f, "Take back everything");
	page_wait(f, "Nothing is allowed for good");
}

int
main(int argc, char *argv[])
{
	page_test_init(&argc, &argv);
	PAGE_TEST("/tui-page/scripts/life", test_scripts);
	PAGE_TEST("/tui-page/dev-servers/life", test_dev_servers);
	PAGE_TEST("/tui-page/servers/approval", test_servers);
	PAGE_TEST("/tui-page/approvals/broken", test_approvals);
	return g_test_run();
}
