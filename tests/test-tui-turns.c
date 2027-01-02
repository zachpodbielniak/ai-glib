/*
 * test-tui-turns.c - Writing, queueing, selecting, going back, in a terminal
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "tui-drive.h"
#include "test-server.h"

static gchar *
sent(void)
{
	g_autofree gchar *path = g_strconcat(drive_stub, ".in", NULL);
	gchar *text = drive_read(path);

	return text != NULL ? text : g_strdup("");
}

static gchar *
clipboard(void)
{
	return drive_tmux("show-buffer", NULL);
}

static void
check_clipboard(const gchar *text)
{
	gint64 deadline = g_get_monotonic_time() + DRIVE_WAIT_US;
	g_autofree gchar *now = NULL;

	do
	{
		g_free(now);
		now = clipboard();
		if (now != NULL && strstr(now, text) != NULL)
			return;
		g_usleep(20000);
	} while (g_get_monotonic_time() < deadline);
	g_error("on the clipboard: %s", now);
}

static void
config(const gchar *text)
{
	g_autofree gchar *path = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "ai-glib", "config.yaml", NULL);

	drive_write(path, text, 0600);
}

/* Enter during a turn queues; the queue is edited, sorted, sent, kept. */
static void
test_queue(void)
{
	g_autofree gchar *all = NULL;

	drive_begin();
	drive_start("a", "--no-coalesce");
	drive_hold(TRUE);
	drive_send("a", "the first");
	drive_see("a", "waiting for turn");
	drive_send("a", "two");
	drive_see("a", "QUEUED 1");
	drive_send("a", "three");
	drive_see("a", "QUEUED 2");
	drive_send("a", "four");
	drive_see("a", "QUEUED 3");
	drive_keys("a", "M-q");
	drive_see("a", "QUEUED MESSAGES");
	drive_shot("a", "tui-queue");
	/* four before two; three goes. */
	drive_keys("a", "j j K K");
	drive_see("a", ">  1. four");
	drive_keys("a", "j j");
	drive_see("a", ">  3. three");
	drive_keys("a", "d");
	drive_gone("a", "three");
	drive_keys("a", "k Enter");
	drive_see("a", "EDIT QUEUED MESSAGE");
	drive_keys("a", "C-u");
	drive_send("a", "four, better");
	/* Back in the list, which holds the queue until it is closed. */
	drive_see("a", ">  1. four, better");
	drive_keys("a", "q");
	drive_hold(FALSE);
	drive_see("a", "> two");
	drive_gone("a", "QUEUED");
	g_usleep(300000);
	all = sent();
	g_assert_nonnull(strstr(all, "four, better"));
	g_assert_true(strstr(all, "four, better") < g_strrstr(all, "two"));
	g_assert_null(strstr(all, "three"));
	drive_quit("a");
	drive_end();
}

/* A queue is there after a restart, and waits to be let go. */
static void
test_queue_kept(void)
{
	g_autofree gchar *all = NULL;

	drive_begin();
	drive_start("a", NULL);
	drive_hold(TRUE);
	drive_send("a", "the first");
	drive_see("a", "waiting for turn");
	drive_send("a", "left for later");
	drive_see("a", "QUEUED 1");
	g_usleep(700000);
	g_free(drive_tmux("send-keys", "-t", "a", "C-x", NULL));
	drive_keys("a", "C-p");
	drive_keys("a", "C-p");
	drive_type("a", "quit");
	g_usleep(100000);
	drive_keys("a", "Enter");
	drive_see("a", "LEFT 0");
	drive_hold(FALSE);
	drive_start("b", "--resume");
	drive_see("b", "QUEUED 1");
	g_usleep(300000);
	all = sent();
	g_assert_null(strstr(all, "left for later"));
	drive_keys("b", "Enter");
	drive_see("b", "> left for later");
	drive_see("b", "very well");
	drive_quit("b");
	drive_end();
}

/* interrupt as the configured way: the running turn makes way. */
static void
test_interrupt_first(void)
{
	drive_begin();
	config("ui:\n  while-busy: interrupt\n");
	drive_start("a", NULL);
	drive_hold(TRUE);
	drive_send("a", "the slow one");
	drive_see("a", "waiting for turn");
	drive_type("a", "this instead");
	drive_see("a", "Enter interrupt");
	drive_keys("a", "Enter");
	drive_see("a", "> this instead");
	drive_hold(FALSE);
	drive_see("a", "very well");
	drive_quit("a");
	drive_end();
}

/* Steered into a running claude: the words are in its open input. */
static void
test_steer(void)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *arguments = NULL;
	g_autofree gchar *all = NULL;

	drive_begin();
	path = g_build_filename(drive_dir, "..", "claude", NULL);
	drive_write(path, "#!/bin/bash\n"
		"[[ \" $* \" == *' --input-format '* ]] || exit 1\n"
		"echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"11111111-2222-3333-4444-555555555555\"}'\n"
		"n=0\nwhile IFS= read -r line; do\n"
		"  printf '%s\\n' \"$line\" >> heard.log\n"
		"  [[ $line == *'\"type\":\"user\"'* ]] || continue\n"
		"  printf '%s\\n' \"${line%\\}},\\\"isReplay\\\":true}\"\n  n=$((n + 1))\n"
		"  if ((n == 2)); then\n"
		"    echo '{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"heard both\"}]}}'\n"
		"    echo '{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"result\":\"heard both\",\"session_id\":\"11111111-2222-3333-4444-555555555555\"}'\n"
		"  fi\ndone\n", 0700);
	arguments = g_strdup_printf("-p claude-code --set executable-path='%s'", path);
	drive_start_sized("a", 100, 34, arguments);
	drive_send("a", "start with this");
	drive_see("a", "waiting for turn");
	drive_file_has("heard.log", "start with this");
	drive_type("a", "and mind that");
	drive_see("a", "Tab steer");
	drive_keys("a", "Tab");
	drive_see("a", "heard both");
	drive_see("a", "and mind that");
	all = drive_read("heard.log");
	g_assert_nonnull(strstr(all, "and mind that"));
	drive_quit("a");
	drive_end();
}

static void
test_stash_and_editor(void)
{
	g_autofree gchar *editor = NULL;

	drive_begin();
	editor = g_build_filename(drive_dir, "..", "ed", NULL);
	drive_write(editor, "#!/bin/bash\nread -r first < \"$1\"\nprintf '%s\\nsecond line' \"$first and more\" > \"$1\"\n", 0700);
	g_setenv("VISUAL", editor, TRUE);
	drive_start("a", NULL);
	g_unsetenv("VISUAL");
	drive_type("a", "words");
	drive_keys("a", "C-g");
	drive_see("a", "words and more");
	drive_see("a", "second line");
	drive_keys("a", "M-s");
	drive_gone("a", "words and more");
	drive_type("a", "something else");
	drive_keys("a", "C-u");
	drive_run("a", "pop-stash");
	drive_see("a", "words and more");
	drive_keys("a", "C-c");
	drive_quit("a");
	drive_end();
}

/* A key in the draft is asked about before it goes anywhere. */
static void
test_secret(void)
{
	g_autofree gchar *all = NULL;

	drive_begin();
	drive_start("a", NULL);
	drive_send("a", "use ghp_0123456789abcdefghijABCDEFGHIJ012345 for it");
	drive_see("a", "A secret?");
	drive_see("a", "Keep editing");
	drive_shot("a", "tui-pasted-secret");
	drive_keys("a", "Enter");
	drive_gone("a", "A secret?");
	drive_see("a", "ghp_0123");
	all = sent();
	g_assert_cmpstr(all, ==, "");
	drive_keys("a", "Enter");
	drive_see("a", "A secret?");
	drive_keys("a", "Down Enter");
	drive_see("a", "very well");
	g_free(all);
	all = sent();
	g_assert_nonnull(strstr(all, "for it"));
	g_assert_null(strstr(all, "ghp_0123"));
	drive_quit("a");
	drive_end();
}

/* In a file instead: the message names it, the value is nowhere in what is
 * sent or kept, and the file goes with the program. */
static void
test_secret_file(void)
{
	g_autofree gchar *before = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	g_autofree gchar *runtime = NULL;
	g_autofree gchar *all = NULL;
	g_autofree gchar *files = NULL;
	g_autofree gchar *kept = NULL;

	drive_begin();
	runtime = g_build_filename(g_getenv("HOME"), "run", NULL);
	g_assert_cmpint(g_mkdir_with_parents(runtime, 0700), ==, 0);
	g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
	drive_start("a", NULL);
	drive_send("a", "use ghp_0123456789abcdefghijABCDEFGHIJ012345 for it");
	drive_see("a", "A secret?");
	drive_keys("a", "Down Down Enter");
	drive_see("a", "An agent that reads files can read it");
	drive_gone("a", "ghp_0123");
	all = sent();
	g_assert_cmpstr(all, ==, "");
	files = drive_sh("cat '%s'/ai-glib/secrets/*", runtime);
	g_assert_cmpstr(g_strchomp(files), ==, "ghp_0123456789abcdefghijABCDEFGHIJ012345");
	drive_keys("a", "Enter");
	drive_see("a", "very well");
	g_free(all);
	all = sent();
	g_assert_null(strstr(all, "ghp_0123"));
	g_assert_nonnull(strstr(all, "/ai-glib/secrets/"));
	drive_quit("a");
	kept = drive_sh("ls '%s'/ai-glib/secrets | wc -l; grep -rl ghp_0123 '%s' | wc -l", runtime, g_getenv("XDG_STATE_HOME"));
	g_assert_cmpstr(kept, ==, "0\n0\n");
	if (before != NULL)
		g_setenv("XDG_RUNTIME_DIR", before, TRUE);
	else
		g_unsetenv("XDG_RUNTIME_DIR");
	drive_end();
}

static void
test_attach(void)
{
	g_autofree gchar *all = NULL;

	drive_begin();
	drive_write("notes.txt", "remember the milk\n", 0600);
	drive_start("a", NULL);
	drive_run("a", "find-file");
	drive_see("a", "notes.txt");
	drive_type("a", "notes");
	drive_see("a", "notes.txt");
	g_usleep(100000);
	drive_keys("a", "Enter");
	drive_see("a", "Attached");
	drive_see("a", "notes.txt");
	drive_send("a", "what does it say");
	drive_see("a", "very well");
	all = sent();
	g_assert_nonnull(strstr(all, "notes.txt"));
	drive_quit("a");
	drive_end();
}

/* Blocks by key: select, fold, copy, quote, go by turns. */
static void
test_select(void)
{
	drive_begin();
	config("ui:\n  keymap: doom\n");
	drive_start("a", NULL);
	drive_reply(DRIVE_RICH);
	drive_send("a", "first question");
	drive_see("a", "the docs");
	drive_says("plain second");
	drive_send("a", "second question");
	drive_see("a", "plain second");
	drive_keys("a", "Escape");
	drive_see("a", "NORMAL");
	drive_keys("a", "g g");
	g_usleep(100000);
	drive_shot("a", "tui-selection");
	drive_keys("a", "y");
	check_clipboard("first question");
	drive_keys("a", "j y");
	check_clipboard("**lookahead**");
	drive_keys("a", "Y");
	check_clipboard("int main(void)");
	/* Two turns down, by a count. */
	drive_keys("a", "g g 1 }");
	drive_keys("a", "y");
	check_clipboard("second question");
	drive_keys("a", ">");
	drive_see("a", "> second question");
	drive_see("a", "COMPOSE");
	drive_keys("a", "C-c C-u C-x C-c");
	drive_see("a", "LEFT 0");
	drive_end();
}

/* Retry, edit from here with the files, and the files alone. */
static void
test_go_back(void)
{
	g_autofree gchar *now = NULL;
	g_autofree gchar *before = NULL;

	drive_begin();
	drive_git();
	before = g_strconcat(drive_stub, ".before", NULL);
	drive_start("a", NULL);
	drive_says("first answer");
	drive_send("a", "question one");
	drive_see("a", "first answer");
	drive_gone("a", "^C to stop");
	g_usleep(500000);
	drive_write(before, "echo two > a.txt; echo new > made.txt\n", 0600);
	drive_says("second answer");
	drive_send("a", "question two");
	drive_see("a", "second answer");
	drive_gone("a", "^C to stop");
	g_usleep(700000);
	g_unlink(before);
	now = drive_read("a.txt");
	g_assert_cmpstr(now, ==, "two\n");

	drive_run("a", "edit-from-here");
	drive_see("a", "a.txt");
	drive_see("a", "made.txt");
	drive_shot("a", "tui-rewind");
	g_usleep(500000);
	drive_keys("a", "y");
	drive_gone("a", "second answer");
	drive_see("a", "│ question two");
	g_free(now);
	now = drive_read("a.txt");
	g_assert_cmpstr(now, ==, "one\n");
	g_assert_null(drive_read("made.txt"));
	drive_says("another answer");
	drive_send("a", ", asked anew");
	drive_see("a", "another answer");
	drive_see("a", "question two, asked anew");
	drive_gone("a", "^C to stop");
	g_usleep(300000);
	drive_says("third time");
	drive_run("a", "retry");
	drive_see("a", "third time");
	drive_gone("a", "another answer");
	drive_quit("a");
	drive_end();
}

/* Opening a session again lets go of its old snapshots. */
static void
test_old_snapshots(void)
{
	g_autofree gchar *count = NULL;
	guint i;

	drive_begin();
	drive_git();
	drive_start("a", NULL);
	for (i = 1; i < 4; i++)
	{
		g_autofree gchar *asked = g_strdup_printf("question %u", i);
		g_autofree gchar *says = g_strdup_printf("answer number %u", i);

		g_free(drive_sh("echo %u >> a.txt", i));
		drive_says(says);
		drive_send("a", asked);
		drive_see("a", says);
		drive_gone("a", "^C to stop");
		g_usleep(500000);
	}
	drive_quit("a");
	count = drive_sh("git for-each-ref refs/ai-glib/checkpoints | wc -l");
	g_assert_cmpint(atoi(count), >, 2);
	drive_config("checkpoints: {keep: 2}\n");
	drive_start("b", "--resume");
	drive_see("b", "answer number 3");
	for (i = 0; i < 200 && atoi(count) != 2; i++)
	{
		g_usleep(20000);
		g_free(count);
		count = drive_sh("git for-each-ref refs/ai-glib/checkpoints | wc -l");
	}
	g_assert_cmpint(atoi(count), ==, 2);
	drive_quit("b");
	drive_end();
}

/* The mouse: a block, a folded one, a path, the list, the wheel; dragging
 * goes on being a copy. */
static void
test_mouse(void)
{
	gint x, y, to;
	g_autofree gchar *drag = NULL;

	drive_begin();
	drive_start_sized("a", 130, 24, NULL);
	drive_reply(DRIVE_RICH);
	drive_send("a", "first question");
	drive_see("a", "the docs");
	drive_says("plain second");
	drive_send("a", "second question");
	drive_see("a", "plain second");
	drive_find("a", "plain second", &x, &y);
	drive_click("a", x + 2, y);
	drive_see("a", "Up/Down block");
	drive_keys("a", "Escape");

	/* Wheel over the list leaves the transcript, over the transcript not. */
	drag = g_strdup_printf("\033[<64;%d;%dM\033[<64;%d;%dM", x, 6, x, 6);
	drive_type("a", drag);
	drive_see("a", "[scrolled]");
	drive_keys("a", "C-l");
	drive_gone("a", "[scrolled]");

	/* Press, move, release: the words between are copied. */
	g_usleep(600000);
	to = x + 4;
	g_free(drag);
	drag = g_strdup_printf("\033[<0;%d;%dM\033[<32;%d;%dM\033[<0;%d;%dm", x, y, to, y, to, y);
	drive_type("a", drag);
	check_clipboard("plain");

	/* A row of the session list. */
	drive_keys("a", "Escape");
	drive_keys("a", "C-x n");
	drive_see("a", "MAKE SOMETHING");
	g_usleep(300000);
	drive_find("a", "first question", &x, &y);
	drive_click("a", x + 2, y);
	drive_see("a", "plain second");
	drive_quit("a");
	drive_end();
}

/* A path that is clicked twice opens on the files page, in the directory;
 * and a link to a prompt has the prompt and not the directory. */
static void
test_path_and_link(void)
{
	gint x, y;

	drive_begin();
	drive_git();
	g_free(drive_sh("mkdir -p src; printf 'alpha line\\nbeta line\\n' > src/deep.c"));
	drive_start("a", NULL);
	/* The summary says "deep.c"; which one is in the call. */
	drive_reply("{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"Read\","
		"\"input\":{\"file_path\":\"src/deep.c\",\"offset\":2}}]}}\n"
		"{\"type\":\"result\",\"result\":\"Done.\",\"sessionId\":\"sess-1\",\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}\n");
	drive_send("a", "look at @src/deep.c please");
	drive_see("a", "Read deep.c");
	drive_gone("a", "^C to stop");
	drive_find("a", "Read deep.c", &x, &y);
	x += 5;
	drive_click("a", x + 3, y);
	drive_see("a", "src/deep.c:2  (click again to open)");
	g_usleep(700000);
	drive_click("a", x + 3, y);
	drive_click("a", x + 3, y);
	drive_see("a", "beta line");
	drive_shot("a", "tui-path-clicked");
	drive_keys("a", "q");
	drive_gone("a", "beta line");
	drive_run("a", "copy-prompt-link");
	drive_see("a", "opens this prompt as a draft");
	check_clipboard("ai-glib://new?prompt=look%20at%20%40src%2Fdeep.c%20please&provider=grok-build");
	drive_quit("a");
	drive_end();
}

/* A tool of this program's own: what it prints is seen while it runs. */
static void
test_live_output(void)
{
	TServer *api = tserver_new();

	drive_begin();
	g_setenv("OPENAI_API_KEY", "test-key", TRUE);
	g_setenv("OPENAI_BASE_URL", api->base_url, TRUE);
	tserver_set_response(api, 200, "{\"id\":\"t\",\"choices\":[{\"message\":{\"role\":\"assistant\",\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
		"\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"for i in 1 2 3; do echo build-step-$i; done; while [ ! -f go ]; do sleep 0.05; done; echo finished-late\\\"}\"}}]},"
		"\"finish_reason\":\"tool_calls\"}]}");
	drive_start("a", "-p openai --local-tools --yes --no-stream");
	g_unsetenv("OPENAI_API_KEY");
	g_unsetenv("OPENAI_BASE_URL");
	drive_send("a", "build it");
	drive_see("a", "build-step-3");
	drive_gone("a", "| finished-late");
	/* However long the command, how to stop it is there. */
	drive_see("a", "^C to stop");
	drive_shot("a", "tui-live-output");
	tserver_set_response(api, 200, "{\"id\":\"t\",\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"It is built\"},\"finish_reason\":\"stop\"}]}");
	drive_write("go", "", 0600);
	drive_see("a", "It is built");
	drive_quit("a");
	drive_end();
	tserver_free(api);
}

/* What the model is offered for an agent: a worktree, and the machines of
 * the configuration by name, never by address. */
static void
test_agents_have_places(void)
{
	TServer *api = tserver_new();
	g_autofree gchar *sent = NULL;

	drive_begin();
	config("agents:\n  machines:\n    buildbox:\n      host: me@secret-host.invalid\n");
	g_setenv("OPENAI_API_KEY", "test-key", TRUE);
	g_setenv("OPENAI_BASE_URL", api->base_url, TRUE);
	tserver_set_response(api, 200, "{\"id\":\"t\",\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"I see them\"},\"finish_reason\":\"stop\"}]}");
	drive_start("a", "-p openai --local-tools --no-stream");
	g_unsetenv("OPENAI_API_KEY");
	g_unsetenv("OPENAI_BASE_URL");
	drive_send("a", "who can help");
	drive_see("a", "I see them");
	sent = tserver_dup_last_body(api);
	g_assert_nonnull(strstr(sent, "\"buildbox\""));
	g_assert_nonnull(strstr(sent, "\"isolate\""));
	g_assert_null(strstr(sent, "secret-host"));
	drive_quit("a");
	drive_end();
	tserver_free(api);
}

/* A service's answer: two seconds of silence, as docs/voice.org has it. */
static void
answer_with_silence(TServer *server)
{
	static const gchar START[] = "SR=24000\n\0\1\x77\0";
	g_autofree gchar *data = g_malloc0(13 + 96000 + 4);

	memcpy(data, START, 13);
	tserver_set_response_bytes(server, "application/octet-stream", data, 13 + 96000 + 4);
}

/* Spoken into the draft and not sent; an answer read out; and neither when
 * nothing is set up. */
static void
test_voice(void)
{
	TServer *ears = tserver_new();
	TServer *mouth = tserver_new();
	g_autofree gchar *heard = NULL;
	g_autofree gchar *all = NULL;

	drive_begin();
	drive_start("a", NULL);
	drive_keys("a", "C-p");
	drive_type("a", "dictate");
	drive_see("a", "Needs voice.stt_url");
	drive_keys("a", "Escape");
	drive_quit("a");

	g_setenv("AI_VOICE_STT_URL", ears->base_url, TRUE);
	g_setenv("AI_VOICE_TTS_URL", mouth->base_url, TRUE);
	g_setenv("AI_TUI_MICROPHONE", "audiotestsrc is-live=true wave=sine freq=440 volume=0.5", TRUE);
	g_setenv("AI_TUI_SPEAKER", "fakesink sync=true", TRUE);
	tserver_set_response(ears, 200, "{\"text\":\"spoken words\"}");
	answer_with_silence(mouth);
	drive_start("b", NULL);
	g_unsetenv("AI_VOICE_STT_URL");
	g_unsetenv("AI_VOICE_TTS_URL");
	g_unsetenv("AI_TUI_MICROPHONE");
	g_unsetenv("AI_TUI_SPEAKER");
	drive_says("An answer to hear. With `code`.");
	drive_send("b", "say it");
	drive_see("b", "An answer to hear");
	g_assert_cmpuint(tserver_hits(ears), ==, 0);
	drive_type("b", "typed");
	drive_run("b", "dictate");
	drive_see("b", "RECORDING");
	drive_shot("b", "tui-dictate");
	g_usleep(500000);
	drive_run("b", "dictate");
	drive_see("b", "typed spoken words");
	drive_gone("b", "RECORDING");
	all = sent();
	g_assert_null(strstr(all, "spoken words"));

	/* Dropped: nothing is written down. */
	drive_keys("b", "C-u");
	drive_run("b", "dictate");
	drive_see("b", "RECORDING");
	drive_keys("b", "Escape");
	drive_gone("b", "RECORDING");
	drive_gone("b", "spoken words");

	drive_run("b", "read-aloud");
	drive_see("b", "eading aloud");
	{
		gint64 deadline = g_get_monotonic_time() + DRIVE_WAIT_US;

		while (tserver_hits(mouth) == 0 && g_get_monotonic_time() < deadline)
			g_usleep(20000);
	}
	heard = tserver_dup_last_body(mouth);
	g_assert_nonnull(strstr(heard, "An answer to hear. With code."));
	/* The same again stops it. */
	drive_see("b", " reading aloud");
	drive_run("b", "read-aloud");
	drive_gone("b", " reading aloud");
	drive_quit("b");
	drive_end();
	tserver_free(ears);
	tserver_free(mouth);
}

int
main(int argc, char *argv[])
{
	if (!drive_init(&argc, &argv))
		return 0;
	g_test_add_func("/tui/turns/queue", test_queue);
	g_test_add_func("/tui/turns/queue-kept", test_queue_kept);
	g_test_add_func("/tui/turns/interrupt-first", test_interrupt_first);
	g_test_add_func("/tui/turns/steer", test_steer);
	g_test_add_func("/tui/turns/stash-and-editor", test_stash_and_editor);
	g_test_add_func("/tui/turns/secret", test_secret);
	g_test_add_func("/tui/turns/secret-file", test_secret_file);
	g_test_add_func("/tui/turns/attach", test_attach);
	g_test_add_func("/tui/turns/select", test_select);
	g_test_add_func("/tui/turns/go-back", test_go_back);
	g_test_add_func("/tui/turns/old-snapshots", test_old_snapshots);
	g_test_add_func("/tui/turns/mouse", test_mouse);
	g_test_add_func("/tui/turns/path-and-link", test_path_and_link);
	g_test_add_func("/tui/turns/live-output", test_live_output);
	g_test_add_func("/tui/turns/agents-have-places", test_agents_have_places);
	g_test_add_func("/tui/turns/voice", test_voice);
	return drive_finish();
}
