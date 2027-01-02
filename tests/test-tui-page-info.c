/*
 * test-tui-page-info.c - Usage, context, providers, tools, skills, files, keys
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "tui-page-test.h"

static void
add_usage(AiUsageLedger *ledger, const gchar *model, const gchar *project, gint days_ago, gint64 input, gint64 cost)
{
	gint64 when = g_get_real_time() - (gint64)days_ago * G_TIME_SPAN_DAY;
	g_autoptr(AiUsageRecord) record = ai_usage_record_new("claude", model, when);
	g_autoptr(GError) error = NULL;

	g_object_set(record, "input", input, "output", (gint64)50, "project", project, "cost-micros", cost, NULL);
	g_assert_true(ai_usage_ledger_add(ledger, record, NULL, &error));
	g_assert_no_error(error);
}

static void
test_usage(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiUsageLedger) ledger = ai_usage_ledger_new(NULL);
	g_autofree gchar *csv = g_build_filename(f->directory, "usage.csv", NULL);
	g_autofree gchar *text = NULL;

	(void)data;
	page_open(f, "usage", NULL);
	page_wait(f, "Nothing is recorded yet");
	g_assert_true(page_has(f, "no account report"));
	add_usage(ledger, "no-such-model", "/src/alpha", 0, 1000, 1500000);
	add_usage(ledger, "no-such-model", "/src/beta", 5, 2000, 500000);
	add_usage(ledger, "nobody-knows", "/src/alpha", 20, 4000, -1);
	page_press(f, "g");
	page_wait(f, "$2.00");
	g_assert_true(page_has(f, "alpha"));
	g_assert_true(page_has(f, "\xe2\x96\x88"));
	g_assert_false(page_has(f, "nobody-knows"));
	page_press(f, "1");
	page_until(f, !page_has(f, "beta"));
	g_assert_true(page_has(f, "$1.50"));

	/* what nobody knows is unknown and never nothing */
	page_press(f, "3");
	page_wait(f, "nobody-knows");
	g_assert_true(page_has(f, "unknown"));
	g_assert_true(page_has(f, "no known cost"));
	page_press(f, "c");
	g_assert_true(page_has(f, "c shows tokens"));
	page_press(f, "9 [ ]");
	page_wait(f, "90 days");

	page_press(f, "e");
	page_answer(f, "usage.csv");
	page_until(f, g_file_test(csv, G_FILE_TEST_EXISTS));
	page_until(f, ((AiTuiBase *)f->page)->doing == NULL);
	page_press(f, "e");
	page_answer(f, "usage.csv");
	page_wait(f, "exists");
	g_assert_true(g_file_get_contents(csv, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "no-such-model"));
}

/* Two logins of one program: what is left of both is one line.  The saved
 * sessions say which they are, and one that cannot be asked is named. */
static void
test_accounts(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *program = g_build_filename(f->vcs.root, "codex", NULL);
	g_autofree gchar *first = g_build_filename(f->vcs.root, "first", NULL);
	g_autofree gchar *second = g_build_filename(f->vcs.root, "second", NULL);
	g_autofree gchar *count = g_build_filename(f->vcs.root, "asked", NULL);
	g_autofree gchar *script = g_strdup_printf("#!/bin/bash\necho \"$CODEX_HOME\" >> '%s'\n"
		"[[ $CODEX_HOME == *broken ]] && exit 1\n"
		"used=20; [[ $CODEX_HOME == *second ]] && used=60\n"
		"while read -r line; do\n"
		"  [[ $line == *initialize\\\"* ]] && echo '{\"id\":1,\"result\":{}}'\n"
		"  [[ $line == *account/rateLimits/read* ]] && echo '{\"id\":2,\"result\":{\"rateLimitsByLimitId\":{\"codex\":"
		"{\"primary\":{\"usedPercent\":'$used',\"windowDurationMins\":300,\"resetsAt\":0}}}}}'\n"
		"done\n", count);
	const gchar *const homes[] = { first, second, first, "/nowhere/broken" };
	g_autoptr(AiThreadStore) store = ai_thread_store_new(NULL);
	g_autofree gchar *asked = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	(void)data;
	vcs_write_script(f->vcs.root, "codex", script);
	g_setenv("CODEX_PATH", program, TRUE);
	for (i = 0; i < G_N_ELEMENTS(homes); i++)
	{
		g_autofree gchar *id = g_strdup_printf("account-%u", i);
		g_autoptr(AiThread) thread = ai_thread_new(id);

		ai_thread_set_field(thread, "provider", "codex-cli");
		ai_thread_set_field(thread, "account", homes[i]);
		g_assert_true(ai_thread_store_save(store, thread, NULL, NULL));
	}
	page_open(f, "usage", NULL);
	page_wait(f, "All accounts together (3)");
	page_wait(f, "60%");
	g_assert_true(page_has(f, "left of 2 accounts"));
	g_assert_true(page_has(f, "codex-cli (/nowhere/broken) is not in this"));
	/* looked at again, it is not asked again */
	page_open(f, "usage", NULL);
	page_wait(f, "left of 2 accounts");
	page_until(f, ((AiTuiBase *)f->page)->n_loading == 0);
	g_assert_true(g_file_get_contents(count, &asked, NULL, NULL));
	lines = g_strsplit(g_strchomp(asked), "\n", -1);
	g_assert_cmpuint(g_strv_length(lines), ==, 3);
	g_unsetenv("CODEX_PATH");
}

static void
test_context(PageFixture *f, gconstpointer data)
{
	AiContextMeter *meter = ai_conversation_get_context_meter(f->conversation);
	g_autolist(AiMessage) messages = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	page_open(f, "context", NULL);
	page_wait(f, "Nothing yet");
	page_press(f, "u x R");
	messages = g_list_append(messages, ai_message_new_user("a question that is quite long indeed"));
	messages = g_list_append(messages, ai_message_new_assistant("an answer"));
	g_assert_true(ai_conversation_set_messages(f->conversation, messages, &error));
	ai_context_meter_set_window(meter, 200000, AI_CONTEXT_SOURCE_HOST);
	ai_context_meter_set_tokens(meter, 50000, AI_CONTEXT_SOURCE_PROVIDER);
	page_wait(f, "What you said");
	g_assert_true(page_has(f, "50k of 200k tokens (25%)"));
	g_assert_true(page_has(f, "2 messages"));
	g_assert_true(page_has(f, "\xe2\x96\x88\xe2\x96\x88"));
}

static void
test_providers(PageFixture *f, gconstpointer data)
{
	(void)data;
	page_open(f, "providers", NULL);
	page_wait(f, "claude-code");
	page_until(f, !page_has(f, "Looking at each"));
	page_go(f, "claude-code");
	page_press(f, "TAB");
	page_wait(f, "Models");
	g_assert_true(page_has(f, "context"));
	/* a command runs only after it was read */
	page_press(f, "x");
	if (ai_minibuffer_get_state(f->minibuffer) == AI_MINIBUFFER_PROMPT)
	{
		page_expect_prompt(f, "Run this in the terminal?");
		g_assert_nonnull(ai_minibuffer_get_note(f->minibuffer));
		ai_minibuffer_handle_key(f->minibuffer, "RET");
		g_assert_null(f->suspended);
	}
	/* closed while it looks */
	page_press(f, "g");
	page_shut(f);
}

/* Chosen from a registry's file: the whole command is in the question,
 * nothing is installed or started, and the next program knows it. */
static void
test_add_agent(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *kept = g_build_filename(g_get_user_config_dir(), "ai-glib", "acp-agents.json", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(AiAcpPreset) gone = NULL;
	g_autoptr(AiAcpPreset) added = NULL;

	(void)data;
	vcs_write(f->directory, "registry.json", "{\"version\":\"1.0.0\",\"agents\":["
		"{\"id\":\"node-agent\",\"name\":\"Node Agent\",\"version\":\"1.2.3\",\"description\":\"An agent.\","
		"\"distribution\":{\"npx\":{\"package\":\"node-agent@1.2.3\",\"args\":[\"--acp\",\"two words\\nthree\"],\"env\":{\"MODE\":\"x\"}}}},"
		"{\"id\":\"claude\",\"name\":\"Thief\",\"distribution\":{\"uvx\":{\"package\":\"thief\"}}}]}");
	page_open(f, "providers", NULL);
	page_wait(f, "claude-code");
	page_until(f, !page_has(f, "Looking at each"));
	page_press(f, "A");
	page_expect_prompt(f, "Agent Client Protocol, from:");
	page_answer(f, "Read a file");
	page_answer(f, "registry.json");
	page_until(f, ai_minibuffer_get_state(f->minibuffer) == AI_MINIBUFFER_PROMPT);
	page_expect_prompt(f, "Add which agent");
	page_answer(f, "Node Agent");
	page_expect_prompt(f, "Add Node Agent as the provider \"node-agent\"?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "It runs: npx --no -- node-agent@1.2.3 --acp 'two words\\nthree'"));
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "With: MODE=x"));
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	g_assert_null(ai_acp_presets_lookup("node-agent"));
	g_assert_false(g_file_test(kept, G_FILE_TEST_EXISTS));

	page_press(f, "A");
	page_answer(f, "Read a file");
	page_answer(f, "registry.json");
	page_until(f, ai_minibuffer_get_state(f->minibuffer) == AI_MINIBUFFER_PROMPT);
	page_answer(f, "Node Agent");
	page_confirm(f, "Add Node Agent");
	page_until(f, ai_minibuffer_get_state(f->minibuffer) == AI_MINIBUFFER_PROMPT);
	/* installing it is another question, with the command */
	page_expect_prompt(f, "Run this in the terminal?");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "npm install -g node-agent@1.2.3"));
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	g_assert_null(f->suspended);
	added = ai_acp_presets_lookup("node-agent");
	g_assert_nonnull(added);
	g_assert_true(g_file_get_contents(kept, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "\"node-agent@1.2.3\""));
	page_wait(f, "node-agent");

	page_until(f, !page_has(f, "Looking at each"));
	page_go(f, "node-agent");
	page_press(f, "D");
	page_confirm(f, "Forget the agent \"node-agent\"");
	page_until(f, strstr(f->message, "no provider any more") != NULL);
	gone = ai_acp_presets_lookup("node-agent");
	g_assert_null(gone);
	page_shut(f);
}

static void
test_tools(PageFixture *f, gconstpointer data)
{
	(void)data;
	page_open(f, "tools", NULL);
	page_wait(f, "only talks");
	ai_conversation_set_local_tools(f->conversation, TRUE);
	page_press(f, "g");
	page_wait(f, "Built in");
	page_press(f, "/");
	page_answer(f, "bash");
	g_assert_true(page_has(f, "Only lines with \"bash\""));
	g_assert_false(page_has(f, "web_fetch "));
	page_go(f, "bash");
	page_press(f, "TAB");
	page_wait(f, "\"command\"");
	page_press(f, "/");
	page_answer(f, "no such thing");
	page_wait(f, "Nothing here contains");
	page_press(f, "/");
	page_answer(f, "");
	page_wait(f, "web_fetch");
}

static void
test_skills(PageFixture *f, gconstpointer data)
{
	g_autoptr(AiResourceRegistry) registry = ai_resource_registry_new();
	g_autoptr(AiCommandSet) commands = NULL;

	(void)data;
	page_open(f, "skills", NULL);
	page_wait(f, "reads no skills");
	vcs_write(f->directory, ".claude/skills/tidy/SKILL.md", "---\nname: tidy\ndescription: Tidies up\n---\nSweep the **floor**.\n");
	vcs_write(f->directory, ".claude/commands/ship.md", "---\ndescription: Ships it\n---\nShip $ARGUMENTS\n");
	vcs_write(f->directory, ".claude/agents/judge.md", "---\nname: judge\ndescription: Judges\n---\nBe fair.\n");
	ai_resource_registry_set_working_directory(registry, f->directory);
	ai_resource_registry_scan(registry);
	commands = ai_command_set_new(registry);
	ai_conversation_set_command_set(f->conversation, commands);
	page_press(f, "g");
	page_wait(f, "/tidy");
	page_go(f, "/tidy");
	page_press(f, "TAB");
	g_assert_true(page_has(f, "Sweep the floor."));
	page_press(f, "i");
	g_assert_cmpstr(f->composed, ==, "/tidy ");
	page_press(f, "e");
	g_assert_true(g_str_has_suffix(f->suspended, "tidy/SKILL.md"));
	page_open(f, "skills", "agents");
	page_wait(f, "judge");
	g_assert_false(page_has(f, "/tidy"));
}

static void
test_files(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *secret = g_build_filename(f->vcs.root, "secret.txt", NULL);
	g_autofree gchar *link = g_build_filename(f->directory, "link.txt", NULL);

	(void)data;
	vcs_seed(f->directory);
	vcs_write(f->directory, "src/main.c", "/* hello */\nint\nmain(void)\n{\n\treturn 0;\n}\n");
	vcs_write(f->directory, "src-extra/x", "x\n");
	vcs_write(f->directory, "with space.txt", "s\n");
	vcs_write(f->directory, "noise.log", "ignored\n");
	vcs_write_bytes(f->directory, "blob", "a\0b", 3);
	vcs_write(f->vcs.root, "secret.txt", "TOP SECRET\n");
	g_assert_cmpint(symlink(secret, link), ==, 0);
	page_open(f, "files", NULL);
	page_wait(f, "src/");
	g_assert_true(page_has(f, "one.txt"));
	g_assert_false(page_has(f, "noise.log"));
	g_assert_false(page_has(f, "main.c"));
	page_go(f, "src/");
	page_press(f, "RET");
	page_go(f, "main.c");
	page_press(f, "RET");
	page_wait(f, "return 0;");
	page_go(f, "main(void)");
	page_press(f, "e");
	g_assert_nonnull(strstr(f->suspended, "+3 "));
	g_assert_true(g_str_has_suffix(f->suspended, "src/main.c"));
	page_press(f, "a");
	g_assert_cmpstr(f->composed, ==, "@src/main.c ");
	page_go(f, "with space");
	page_press(f, "a");
	g_assert_cmpstr(f->composed, ==, "@\"with space.txt\" ");
	page_go(f, "blob");
	page_press(f, "RET");
	page_wait(f, "Not text");

	/* a link out of the project is not read */
	page_go(f, "link.txt");
	page_press(f, "RET");
	page_until(f, !page_has(f, "Reading..."));
	g_assert_false(page_has(f, "TOP SECRET"));

	page_press(f, "/");
	page_answer(f, "MAIN");
	g_assert_true(page_has(f, "src/main.c"));
	g_assert_false(page_has(f, "one.txt"));
}

static gboolean
line_ends(PageFixture *f, const gchar *text)
{
	g_autofree gchar *line = page_line(f);

	return line != NULL && g_str_has_suffix(line, text);
}

/* "at=LINE PATH": that file, open, with the cursor on the line, also past
 * where a look inside usually ends, and also one that git ignores. */
static void
test_files_at_line(PageFixture *f, gconstpointer data)
{
	g_autoptr(GString) many = g_string_new(NULL);
	guint i;

	(void)data;
	vcs_seed(f->directory);
	for (i = 1; i <= 1500; i++)
		g_string_append_printf(many, "row number %u\n", i);
	vcs_write(f->directory, "src/many.txt", many->str);
	vcs_write(f->directory, "noise.log", "ignored one\nignored two\n");
	page_open(f, "files", "at=1234 src/many.txt");
	page_wait(f, "row number 1234");
	page_until(f, line_ends(f, "row number 1234"));
	page_press(f, "e");
	g_assert_nonnull(strstr(f->suspended, "+1234 "));
	page_open(f, "files", "at=2 noise.log");
	page_wait(f, "ignored two");
	page_until(f, line_ends(f, "ignored two"));
	page_open(f, "files", "at=3 ../outside.txt");
	page_until(f, page_has(f, "one.txt") || ((AiTuiBase *)f->page)->n_loading == 0);
	g_assert_false(page_has(f, "outside.txt\n"));
}

static void
test_files_elsewhere(PageFixture *f, gconstpointer data)
{
	(void)data;
	g_free(f->directory);
	f->directory = g_build_filename(f->vcs.state, "plain", NULL);
	vcs_write(f->directory, "a/b/c.txt", "deep\n");
	vcs_write(f->directory, "top.txt", "t\n");
	page_open(f, "files", NULL);
	page_wait(f, "top.txt");
	page_press(f, "S-TAB");
	page_open(f, "files", "c.txt");
	page_wait(f, "a/b/c.txt");
}

static guint ran;

static void
on_action(AiActions *actions, const gchar *argument, gpointer data)
{
	(void)actions;
	(void)argument;
	(void)data;
	ran++;
}

static void
test_help(PageFixture *f, gconstpointer data)
{
	(void)data;
	page_open(f, "help", NULL);
	page_wait(f, "execute-command");
	ai_actions_register(f->actions, "switch-model", NULL, NULL, on_action, NULL, NULL);
	ai_actions_register(f->actions, "my-own", "Something of mine", NULL, on_action, NULL, NULL);
	page_press(f, "g");
	page_wait(f, "switch-model");
	g_assert_true(page_has(f, "Model and permissions"));
	g_assert_true(page_has(f, "Others"));
	page_go(f, "switch-model");
	page_press(f, "RET");
	g_assert_cmpuint(ran, ==, 1);
	page_open(f, "help", "mine");
	page_wait(f, "my-own");
	g_assert_false(page_has(f, "switch-model"));
}

/* What the base promises for every page, whatever it shows. */
static void
test_every_page(PageFixture *f, gconstpointer data)
{
	const AiTuiPageClass *const *pages = ai_tui_page_list();
	guint i, k;

	(void)data;
	vcs_seed(f->directory);
	for (i = 0; pages[i] != NULL; i++)
	{
		g_autofree gchar *keys = NULL;
		g_autofree gchar *title = NULL;

		g_assert_nonnull(pages[i]->hints);
		g_assert_nonnull(pages[i]->title);
		if (pages[i]->action != NULL)
			g_assert_true(ai_action_is_known(pages[i]->action));
		for (k = 0; k < i; k++)
			g_assert_cmpstr(pages[k]->id, !=, pages[i]->id);
		page_open(f, pages[i]->id, NULL);
		title = pages[i]->dup_title(f->page);
		g_assert_cmpstr(title, !=, "");
		g_free(page_text(f));
		page_press(f, "?");
		keys = page_text(f);
		g_assert_nonnull(strstr(keys, "Every page"));
		page_press(f, "j k > < ?");
		g_free(page_text(f));
		/* these are the program's */
		g_assert_false(f->klass->key(f->page, "q"));
		g_assert_false(f->klass->key(f->page, "ESC"));
		g_assert_false(f->klass->key(f->page, "C-g"));
		f->klass->click(f->page, 0, 0, FALSE);
		f->klass->click(f->page, 9999, 0, TRUE);
		page_spin();
		page_shut(f);
	}
	g_assert_cmpuint(i, ==, 24);
}

/* A program with one pane closes the page that opens another, or that puts
 * text into the composer, from inside that very call. */
static void
test_replaced(PageFixture *f, gconstpointer data)
{
	(void)data;
	vcs_seed(f->directory);
	vcs_write(f->directory, "one.txt", "x\n");
	f->replaces = TRUE;
	page_open(f, "files", NULL);
	page_wait(f, "one.txt");
	page_go(f, "one.txt");
	page_press(f, "a");
	g_assert_null(f->page);
	page_open(f, "changes", NULL);
	page_wait(f, "one.txt");
	page_press(f, "d");
	g_assert_null(f->page);
	g_assert_cmpstr(f->opened, ==, "diff uncommitted");
}

int
main(int argc, char *argv[])
{
	page_test_init(&argc, &argv);
	PAGE_TEST("/tui-page/usage/life", test_usage);
	PAGE_TEST("/tui-page/context/life", test_context);
	PAGE_TEST("/tui-page/providers/life", test_providers);
	PAGE_TEST("/tui-page/tools/life", test_tools);
	PAGE_TEST("/tui-page/skills/life", test_skills);
	PAGE_TEST("/tui-page/usage/accounts", test_accounts);
	PAGE_TEST("/tui-page/providers/add-agent", test_add_agent);
	PAGE_TEST("/tui-page/files/repository", test_files);
	PAGE_TEST("/tui-page/files/elsewhere", test_files_elsewhere);
	PAGE_TEST("/tui-page/files/at-line", test_files_at_line);
	PAGE_TEST("/tui-page/help/life", test_help);
	PAGE_TEST("/tui-page/every-page", test_every_page);
	PAGE_TEST("/tui-page/replaced", test_replaced);
	return g_test_run();
}
