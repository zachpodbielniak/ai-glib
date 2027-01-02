/*
 * test-tui-sessions.c - Several sessions in one ai-tui, and across programs
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "tui-drive.h"

/* New, switch, preview, close: each keeps its words and its draft. */
static void
test_several(void)
{
	drive_begin();
	drive_git();
	drive_start("a", NULL);
	drive_says("first answer");
	drive_send("a", "alpha question");
	drive_see("a", "first answer");
	drive_see("a", "main");

	drive_keys("a", "C-x n");
	drive_see("a", "MAKE SOMETHING WORTH SHIPPING.");
	drive_says("second answer");
	drive_send("a", "beta question");
	drive_see("a", "second answer");
	drive_gone("a", "first answer");
	drive_type("a", "half a thought");

	/* The list finds by words, shows before it goes. */
	drive_keys("a", "C-x b");
	drive_see("a", "accept  ");
	drive_type("a", "alpha");
	drive_see("a", "first answer");
	drive_keys("a", "Escape");
	drive_see("a", "second answer");
	drive_see("a", "half a thought");
	drive_keys("a", "C-x b");
	drive_type("a", "alpha");
	drive_see("a", "first answer");
	drive_keys("a", "Enter");
	drive_gone("a", "half a thought");
	drive_see("a", "draft");
	drive_shot("a", "tui-sessions");

	drive_keys("a", "C-x >");
	drive_see("a", "half a thought");
	drive_quit("a");
	drive_end();
}

/* A draft, the words and the place in the list are there after a restart. */
static void
test_resume(void)
{
	drive_begin();
	drive_start("a", NULL);
	drive_says("kept answer");
	drive_send("a", "a question to keep");
	drive_see("a", "kept answer");
	drive_type("a", "an unfinished line");
	drive_quit("a");

	drive_start("b", "--resume");
	drive_see("b", "kept answer");
	drive_see("b", "an unfinished line");
	/* It goes on in the CLI's own session. */
	drive_keys("b", "C-u");
	drive_send("b", "go on");
	{
		g_autofree gchar *args = g_strconcat(drive_stub, ".args", NULL);

		drive_file_has(args, "--resume=sess-1");
	}
	drive_quit("b");
	drive_end();
}

/* Rename, pin, settle, undo: on the record, seen by the next program. */
static void
test_lifecycle(void)
{
	drive_begin();
	drive_start("a", NULL);
	drive_send("a", "one");
	drive_see("a", "very well");
	drive_keys("a", "C-x n");
	drive_see("a", "MAKE SOMETHING");
	drive_send("a", "two");
	drive_see("a", "very well");
	drive_run("a", "rename-session");
	drive_see("a", "Title:");
	drive_keys("a", "C-u");
	drive_send("a", "a better name");
	drive_see("a", "a better name");
	drive_run("a", "pin-session");
	drive_see("a", "pinned");
	drive_run("a", "undo-session");
	drive_gone("a", "pinned");
	drive_run("a", "archive-session");
	drive_see("a", "rchived");
	drive_quit("a");
	drive_start("b", NULL);
	drive_see("b", "one");
	drive_gone("b", "a better name");
	drive_quit("b");
	drive_end();
}

/* A branch begins with what was said and goes its own way. */
static void
test_fork(void)
{
	drive_begin();
	drive_start("a", NULL);
	drive_says("common ground");
	drive_send("a", "shared");
	drive_see("a", "common ground");
	drive_run("a", "fork-session");
	drive_see("a", "2 ");
	drive_says("only here");
	drive_send("a", "branch off");
	drive_see("a", "only here");
	drive_see("a", "common ground");
	drive_keys("a", "C-x <");
	drive_gone("a", "only here");
	drive_see("a", "common ground");
	drive_quit("a");
	drive_end();
}

static void
test_worktree(void)
{
	g_autofree gchar *list = NULL;

	drive_begin();
	drive_git();
	drive_start("a", NULL);
	drive_run("a", "new-session-worktree");
	drive_see("a", "accept  ");
	drive_keys("a", "C-u");
	drive_send("a", "topic");
	drive_see("a", "topic");
	drive_see("a", "2 ");
	list = drive_sh("git worktree list");
	g_assert_nonnull(strstr(list, "topic"));
	drive_quit("a");
	drive_end();
}

/* The project prepares a new worktree once it is allowed to, and has a word
 * when the session is settled. */
static void
test_project_scripts(void)
{
	g_autofree gchar *list = NULL;
	g_autofree gchar *made = NULL;
	guint i;

	drive_begin();
	drive_git();
	drive_write(".ai-glib.yaml", "version: 1\nscripts:\n"
		"  setup: { run: [sh, -c, \"echo ready > ready.txt\"], run-on-worktree-create: true }\n"
		"  bye: { run: [sh, -c, \"echo gone > bye.txt\"], run-on-settle: true }\n", 0600);
	g_free(drive_sh("git add -A && git -c user.name=t -c user.email=t@example.invalid commit -q -m project"));
	drive_start("a", NULL);
	drive_run("a", "new-session-worktree");
	drive_see("a", "accept  ");
	drive_keys("a", "C-u");
	drive_send("a", "topic");
	drive_see("a", "wants to run setup here");
	drive_see("a", "echo ready > ready.txt");
	drive_shot("a", "tui-project-script");
	made = drive_sh("git worktree list --porcelain | sed -n 's/^worktree //p' | tail -1");
	g_strchomp(made);
	list = drive_sh("ls '%s'", made);
	g_assert_null(strstr(list, "ready.txt"));
	g_usleep(300000);
	drive_type("a", "Yes");
	drive_keys("a", "Enter");
	drive_see("a", "The script 'setup' ran");
	g_free(list);
	list = drive_sh("cat '%s/ready.txt'", made);
	g_assert_cmpstr(list, ==, "ready\n");

	drive_run("a", "settle-session");
	drive_see("a", "wants to run bye here");
	g_usleep(300000);
	drive_type("a", "Yes");
	drive_keys("a", "Enter");
	drive_see("a", "The script 'bye' ran");
	for (i = 0; i < 100 && !g_str_has_prefix(list, "gone"); i++)
	{
		g_usleep(20000);
		g_free(list);
		list = drive_sh("cat '%s/bye.txt'", made);
	}
	g_assert_cmpstr(list, ==, "gone\n");
	drive_quit("a");
	drive_end();
}

/* Words from every saved session, not only the one on the screen. */
static void
test_search(void)
{
	drive_begin();
	drive_start("a", NULL);
	drive_says("the zanzibar constant is 42");
	drive_send("a", "what is it");
	drive_see("a", "zanzibar");
	drive_keys("a", "C-x n");
	drive_see("a", "MAKE SOMETHING");
	g_usleep(600000);
	drive_run("a", "search-sessions");
	drive_type("a", "zanzibar");
	drive_see("a", "what is it");
	g_usleep(300000);
	drive_keys("a", "Enter");
	drive_see("a", "the zanzibar constant is 42");
	drive_quit("a");
	drive_end();
}

/* What Claude Code has of this directory: listed, looked at, gone on with,
 * and the second time the session that was made of it. */
static void
test_import(void)
{
	g_autofree gchar *projects = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *mine = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *count = NULL;

	drive_begin();
	real = g_strchomp(drive_sh("pwd -P"));
	projects = g_strchomp(drive_sh("d=$HOME/.claude/projects/$(pwd -P | sed 's/[^a-zA-Z0-9]/-/g'); mkdir -p \"$d\" \"$HOME/.claude/projects/-elsewhere\"; echo \"$d\""));
	mine = g_strdup_printf("{\"type\":\"user\",\"cwd\":\"%s\",\"sessionId\":\"native-1\",\"message\":{\"role\":\"user\",\"content\":\"where is the parser\"}}\n"
		"{\"type\":\"assistant\",\"cwd\":\"%s\",\"sessionId\":\"native-1\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"It is in parse.c, as ever\"}]}}\n", real, real);
	other = g_strdup("{\"type\":\"user\",\"cwd\":\"/elsewhere\",\"sessionId\":\"native-2\",\"message\":{\"role\":\"user\",\"content\":\"another project\"}}\n");
	{
		g_autofree gchar *first = g_build_filename(projects, "native-1.jsonl", NULL);
		g_autofree gchar *second = g_build_filename(projects, "..", "-elsewhere", "native-2.jsonl", NULL);

		drive_write(first, mine, 0600);
		drive_write(second, other, 0600);
	}
	g_setenv("CLAUDE_CODE_PATH", "/bin/false", TRUE);
	drive_start_sized("a", 100, 34, NULL);
	drive_run("a", "import-sessions");
	drive_see("a", "Of this directory (1)");
	drive_see("a", "where is the parser");
	drive_gone("a", "another project");
	drive_keys("a", "j Tab");
	drive_see("a", "It is in parse.c, as ever");
	drive_shot("a", "tui-import");
	drive_keys("a", "A");
	drive_see("a", "another project");
	drive_keys("a", "A");
	drive_see("a", "Of this directory (1)");
	g_usleep(300000);
	drive_keys("a", "o");
	drive_see("a", "> where is the parser");
	drive_see("a", "Claude Code");
	drive_run("a", "import-sessions");
	drive_see("a", "Of this directory (1)");
	drive_see("a", "  here  ");
	g_usleep(300000);
	drive_keys("a", "j o");
	drive_gone("a", "Of this directory");
	count = drive_sh("ls \"$XDG_STATE_HOME/ai-glib/threads\"/*.json | wc -l");
	g_assert_cmpint(atoi(count), ==, 1);
	drive_quit("a");
	g_unsetenv("CLAUDE_CODE_PATH");
	drive_end();
}

static gchar *
only_thread(void)
{
	/* GLib remembers the directories of the first test. */
	g_autofree gchar *path = g_build_filename(g_getenv("XDG_STATE_HOME"), "ai-glib", "threads", NULL);
	g_autoptr(AiThreadStore) store = ai_thread_store_new(path);
	g_autolist(AiThread) threads = ai_thread_store_list(store, NULL, NULL);

	g_assert_cmpuint(g_list_length(threads), ==, 1);
	return g_strdup(ai_thread_get_id(threads->data));
}

/*
 * One thread, two terminals: the second looks on, says who has it, sends
 * nothing, follows, and may go on once the first has gone.
 */
static void
test_two_programs(void)
{
	g_autofree gchar *id = NULL;
	g_autofree gchar *arguments = NULL;
	g_autofree gchar *in = NULL;
	g_autofree gchar *sent = NULL;

	drive_begin();
	in = g_strconcat(drive_stub, ".in", NULL);
	drive_start("a", NULL);
	drive_says("from the first");
	drive_send("a", "opened here");
	drive_see("a", "from the first");
	g_usleep(800000);
	id = only_thread();
	arguments = g_strdup_printf("--thread %s", id);
	drive_start("b", arguments);
	drive_see("b", "from the first");
	drive_see("b", "read-only: open in ai-tui");
	drive_send("b", "must not go");
	drive_see("b", "Not sent: it is open in ai-tui");
	drive_shot("b", "tui-readonly");

	/* Followed while the first goes on. */
	drive_says("said later");
	drive_send("a", "more");
	drive_see("b", "said later");
	sent = drive_read(in);
	g_assert_null(strstr(sent, "must not go"));

	/* Nobody is thrown out of their own window. */
	drive_run("b", "take-over-session");
	drive_see("b", "Close it there first");
	drive_quit("a");
	drive_gone("b", "open in ai-tui");
	drive_says("now from the second");
	drive_keys("b", "C-u");
	drive_send("b", "my turn");
	drive_see("b", "now from the second");
	drive_gone("b", "read-only");
	drive_see("b", "said later");
	drive_file_has(in, "my turn");
	drive_quit("b");
	drive_end();
}

/* `ai thread` runs it; ai-tui looks on, sends on, stops it and takes it. */
static void
test_beside_headless(void)
{
	g_autofree gchar *id = NULL;
	g_autofree gchar *arguments = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *out = NULL;

	drive_begin();
	drive_hold(TRUE);
	drive_says("headless words");
	out = drive_sh("'%s' thread start -p grok-build --permission full-access 'work alone' 2>&1", drive_ai);
	g_test_message("%s", out);
	id = only_thread();
	arguments = g_strdup_printf("--thread %s", id);
	drive_start("a", arguments);
	drive_see("a", "read-only: running headless");
	drive_see("a", "work alone");
	drive_shot("a", "tui-headless");
	drive_hold(FALSE);
	drive_see("a", "headless words");
	drive_gone("a", "running headless");

	/* Nobody has it: the next message makes it this program's. */
	drive_says("from the window");
	drive_send("a", "and now me");
	drive_see("a", "from the window");
	drive_gone("a", "read-only");

	/* So `ai thread send` may not run a second agent in it. */
	g_free(out);
	out = drive_sh("'%s' thread send %s 'from a script' 2>&1", drive_ai, id);
	g_test_message("%s", out);
	g_assert_nonnull(strstr(out, "ai-tui"));
	drive_quit("a");

	/* A running one is stopped by taking it over. */
	drive_hold(TRUE);
	g_free(out);
	out = drive_sh("'%s' thread send %s 'again alone' 2>&1", drive_ai, id);
	drive_start("b", arguments);
	drive_see("b", "running headless");
	drive_run("b", "take-over-session");
	drive_gone("b", "read-only");
	drive_hold(FALSE);
	drive_says("taken");
	drive_send("b", "mine now");
	drive_see("b", "taken");
	drive_quit("b");
	drive_end();
}

/* Text from outside: marked, and not in a mode where commands run unasked. */
static void
test_outside_text(void)
{
	g_autofree gchar *id = NULL;
	g_autofree gchar *arguments = NULL;
	g_autofree gchar *args = NULL;
	g_autofree gchar *said = NULL;

	drive_begin();
	g_free(drive_sh("'%s' thread start -p grok-build --external --permission full-access 'from a webhook' 2>&1", drive_ai));
	id = only_thread();
	g_free(drive_sh("'%s' thread wait %s 2>&1", drive_ai, id));
	arguments = g_strdup_printf("--thread %s --skip-permissions", id);
	drive_start("a", arguments);
	drive_see("a", "outside text");
	drive_send("a", "go on");
	drive_gone("a", "read-only");
	drive_run("a", "permission-mode");
	drive_see("a", "Access:");
	drive_type("a", "Full");
	g_usleep(100000);
	drive_keys("a", "Enter");
	drive_see("a", "text from outside has reached it");
	args = g_strconcat(drive_stub, ".args", NULL);
	said = drive_read(args);
	g_assert_true(said == NULL || strstr(said, "bypassPermissions") == NULL);
	drive_quit("a");
	drive_end();
}

int
main(int argc, char *argv[])
{
	if (!drive_init(&argc, &argv))
		return 0;
	g_test_add_func("/tui/sessions/several", test_several);
	g_test_add_func("/tui/sessions/resume", test_resume);
	g_test_add_func("/tui/sessions/lifecycle", test_lifecycle);
	g_test_add_func("/tui/sessions/fork", test_fork);
	g_test_add_func("/tui/sessions/worktree", test_worktree);
	g_test_add_func("/tui/sessions/project-scripts", test_project_scripts);
	g_test_add_func("/tui/sessions/search", test_search);
	g_test_add_func("/tui/sessions/import", test_import);
	g_test_add_func("/tui/sessions/two-programs", test_two_programs);
	g_test_add_func("/tui/sessions/beside-headless", test_beside_headless);
	g_test_add_func("/tui/sessions/outside-text", test_outside_text);
	return drive_finish();
}
