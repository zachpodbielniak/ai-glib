/*
 * test-thread-cli.c - `ai thread` and `ai schedule`, the built programs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The real `ai` binary, its real detached processes and a stub `grok` and
 * `claude`, in a sandboxed HOME. systemd is never spoken to: a stub
 * `systemctl` on PATH records being called, and it must not be.
 */

#include <ai-glib.h>

#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>
#include <libsoup/soup.h>

static gchar  *ai_binary = NULL;
static gchar  *sandbox = NULL;
static gchar  *work = NULL;
static gchar **environment = NULL;

static gchar *
file(const gchar *name)
{
	return g_build_filename(sandbox, name, NULL);
}

static void
stage(const gchar *name, const gchar *text)
{
	g_autofree gchar *path = file(name);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* Run `ai ARGS...` with @input, and return standard output. */
static gchar *
ai_full(const gchar *input, gint expect, gchar **err, const gchar *first, va_list args)
{
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_autoptr(GPtrArray)           argv = g_ptr_array_new();
	g_autoptr(GSubprocess)         child = NULL;
	g_autoptr(GError)              error = NULL;
	g_autofree gchar              *out = NULL;
	g_autofree gchar              *errout = NULL;
	const gchar                   *word;

	g_ptr_array_add(argv, ai_binary);

	for (word = first; word != NULL; word = va_arg(args, const gchar *))
		g_ptr_array_add(argv, (gpointer)word);

	g_ptr_array_add(argv, NULL);
	g_subprocess_launcher_set_environ(launcher, environment);
	g_subprocess_launcher_set_cwd(launcher, work);
	child = g_subprocess_launcher_spawnv(launcher, (const gchar *const *)argv->pdata, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(child, input, NULL, &out, &errout, &error));
	g_assert_no_error(error);
	g_assert_true(g_subprocess_get_if_exited(child));

	if (g_subprocess_get_exit_status(child) != expect)
		g_error("ai %s %s exited %d, expected %d\nstdout: %s\nstderr: %s", first, argv->len > 2
		        ? (gchar *)argv->pdata[2] : "", g_subprocess_get_exit_status(child), expect, out, errout);

	if (err != NULL)
		*err = g_steal_pointer(&errout);

	return g_steal_pointer(&out);
}

static gchar *
ai(gint expect, const gchar *first, ...) G_GNUC_NULL_TERMINATED;

static gchar *
ai(gint expect, const gchar *first, ...)
{
	va_list args;
	gchar  *out;

	va_start(args, first);
	out = ai_full("", expect, NULL, first, args);
	va_end(args);
	return out;
}

static gchar *
ai_err(gint expect, const gchar *first, ...) G_GNUC_NULL_TERMINATED;

static gchar *
ai_err(gint expect, const gchar *first, ...)
{
	va_list args;
	gchar  *err = NULL;

	va_start(args, first);
	g_free(ai_full("", expect, &err, first, args));
	va_end(args);
	return err;
}

static gchar *
ai_in(const gchar *input, gint expect, const gchar *first, ...) G_GNUC_NULL_TERMINATED;

static gchar *
ai_in(const gchar *input, gint expect, const gchar *first, ...)
{
	va_list args;
	gchar  *out;

	va_start(args, first);
	out = ai_full(input, expect, NULL, first, args);
	va_end(args);
	return out;
}

static void
write_program(const gchar *name, const gchar *body)
{
	g_autofree gchar *path = file(name);

	g_assert_true(g_file_set_contents(path, body, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
}

static void
set_env(const gchar *name, const gchar *value)
{
	environment = g_environ_setenv(environment, name, value, TRUE);

	/* The library is used here too, on the same sandbox. */
	g_setenv(name, value, TRUE);
}

static JsonParser *
parsed(const gchar *text)
{
	JsonParser       *parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	json_parser_load_from_data(parser, text, -1, &error);
	g_assert_no_error(error);
	return parser;
}

static gchar *
field(const gchar *text, const gchar *object, const gchar *name)
{
	g_autoptr(JsonParser) parser = parsed(text);
	JsonObject           *root = json_node_get_object(json_parser_get_root(parser));

	return g_strdup(json_object_get_string_member(json_object_get_object_member(root, object), name));
}

static void
set_reply(const gchar *text)
{
	g_autofree gchar *out = g_strdup_printf("{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"%s\"}}}\n"
		"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"result\":\"%s\",\"session_id\":\"g-1\"}\n", text, text);

	stage("grok.out", out);
}

static gchar *
chomped(gchar *text)
{
	return g_strchomp(text);
}

static void
test_help(void)
{
	static const gchar *const NOUNS[] = { "thread", "schedule", "checkpoint", "worktree", "usage" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(NOUNS); i++)
	{
		g_autofree gchar *help = ai(0, NOUNS[i], "--help", NULL);
		g_autofree gchar *license = ai(0, NOUNS[i], "--license", NULL);
		g_autofree gchar *wrong = ai_err(64, NOUNS[i], "frobnicate", "x", NULL);
		g_autofree gchar *option = ai_err(64, NOUNS[i], "--frobnicate", NULL);

		g_assert_nonnull(strstr(help, "Examples:"));
		g_assert_nonnull(strstr(license, "Affero"));
		g_assert_nonnull(strstr(wrong, "--help"));
		g_assert_nonnull(option);
	}
}

static void
test_start_and_send(void)
{
	g_autofree gchar *reply = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *stdin_seen = NULL;
	g_autofree gchar *seen_path = file("grok.stdin");
	g_autofree gchar *projects = NULL;
	g_autofree gchar *settled = NULL;
	g_autofree gchar *all = NULL;
	g_autofree gchar *argv = NULL;
	g_autofree gchar *argv_path = file("grok.argv");

	set_reply("four");
	reply = ai(0, "thread", "start", "-p", "grok-build", "two and two?", "--wait", NULL);
	g_assert_cmpstr(reply, ==, "four\n");

	json = ai_in("from a pipe\n", 0, "thread", "start", "-p", "grok-build", "--title", "piped", "--wait", "--json",
	             ".", "-", NULL);
	id = field(json, "thread", "id");
	state = field(json, "thread", "state");
	g_assert_cmpstr(state, ==, "done");
	g_assert_true(g_file_get_contents(seen_path, &stdin_seen, NULL, NULL));
	g_assert_nonnull(strstr(stdin_seen, "from a pipe"));

	/* The next message goes on in the provider's own session. */
	set_reply("five");
	second = ai(0, "thread", "send", id, "plus one", "--wait", NULL);
	g_assert_cmpstr(second, ==, "five\n");
	g_assert_true(g_file_get_contents(argv_path, &argv, NULL, NULL));
	g_assert_nonnull(strstr(argv, "g-1"));
	g_assert_nonnull(strstr(argv, "--permission-mode\ndefault"));

	{
		g_autofree gchar *prefix = g_strndup(id, 6);

		shown = ai(0, "thread", "show", prefix, NULL);
	}

	g_assert_nonnull(strstr(shown, "piped"));
	g_assert_nonnull(strstr(shown, "five"));
	list = ai(0, "thread", "list", NULL);
	g_assert_nonnull(strstr(list, "piped"));

	/* Both are where the dashboards look. */
	projects = ai(0, "project", "show", ".", NULL);
	g_assert_nonnull(strstr(projects, "piped"));

	g_free(ai(0, "thread", "settle", id, NULL));
	settled = ai(0, "thread", "list", NULL);
	g_assert_null(strstr(settled, "piped"));
	all = ai(0, "thread", "list", "--all", "--json", NULL);
	g_assert_nonnull(strstr(all, id));
	g_free(ai(0, "thread", "reopen", id, NULL));
	g_free(ai(0, "thread", "configure", id, "--permission", "accept-edits", "--max-time", "10m", NULL));
	g_free(ai_err(1, "thread", "configure", id, "--permission", "root", NULL));
	g_free(ai_err(64, "thread", "configure", id, NULL));
	g_free(ai_err(1, "thread", "answer", id, "yes", NULL));
	g_free(ai_err(64, "thread", "answer", id, NULL));
	g_free(ai_err(1, "thread", "show", "zzzz", NULL));
	g_free(ai_err(64, "thread", "start", NULL));
	g_free(ai_err(64, "thread", "start", "/nonexistent", "x", NULL));
	g_free(ai(0, "thread", "rm", id, NULL));
	g_free(ai_err(1, "thread", "show", id, NULL));
	g_free(ai(0, "thread", "restore", id, NULL));
	g_free(ai(0, "thread", "show", id, NULL));
}

static void
test_failed(void)
{
	g_autofree gchar *err = NULL;

	stage("grok.out", "{\"type\":\"error\",\"message\":\"no such effort\"}\n");
	err = ai_err(1, "thread", "start", "-p", "grok-build", "x", "--wait", NULL);
	g_assert_nonnull(strstr(err, "failed"));
	g_assert_nonnull(strstr(err, "no such effort"));
}

#define CLAUDE_SAYS(text) "send {'type':'assistant','message':{'role':'assistant','content':[{'type':'text','text':'" text "'}]}}\n" \
	"send {'type':'result','subtype':'success','is_error':false,'result':'" text "'," \
	"'session_id':'11111111-2222-3333-4444-555555555555'}\neof\n"
#define CLAUDE_OPEN "read\nsend {'type':'system','subtype':'init','session_id':'11111111-2222-3333-4444-555555555555'}\necho\n"
#define CLAUDE_ASKS(id, tool, input) "send {'type':'control_request','request_id':'" id "','request':{'subtype':'can_use_tool'," \
	"'tool_name':'" tool "','input':" input ",'tool_use_id':'t1'}}\nread\n"

/* What claude plays at its next start; see tests/fixtures. ' is ". */
static void
stage_claude(const gchar *script)
{
	g_autofree gchar *text = g_strdelimit(g_strdup(script), "'", '"');
	g_autofree gchar *heard = file("requests.log");

	g_unlink(heard);
	stage("script", text);
}

static gchar *
claude_heard(void)
{
	g_autofree gchar *path = file("requests.log");
	gchar            *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

static void
test_waiting(void)
{
	g_autofree gchar *json = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *wrong = NULL;
	g_autofree gchar *answered = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *heard = NULL;
	g_autofree gchar *more = NULL;

	stage_claude(CLAUDE_OPEN CLAUDE_ASKS("q", "AskUserQuestion", "{'questions':[{'question':'Which?','header':'W',"
	             "'multiSelect':false,'options':[{'label':'left','description':'the sunny one'},{'label':'right',"
	             "'description':''}]},{'question':'What too?','header':'P','multiSelect':true,'options':[{'label':'a',"
	             "'description':''},{'label':'b','description':''}]}]}") CLAUDE_SAYS("that one"));
	json = ai(2, "thread", "start", "-p", "claude-code", "pick", "--wait", "--json", NULL);
	id = field(json, "thread", "id");
	g_assert_nonnull(strstr(json, "Which?"));
	g_free(ai_err(2, "thread", "wait", id, NULL));
	shown = ai(2, "thread", "show", id, NULL);
	g_assert_nonnull(strstr(shown, "left: the sunny one"));
	g_assert_nonnull(strstr(shown, "ANSWER-1 ANSWER-2"));

	/* Its process is still there, waiting; deleting is refused. */
	g_free(ai_err(1, "thread", "rm", id, NULL));
	wrong = ai_err(64, "thread", "answer", id, "left", NULL);
	g_assert_nonnull(strstr(wrong, "2 questions"));
	answered = ai(0, "thread", "answer", id, "left", "a, b", "--wait", NULL);
	g_assert_cmpstr(answered, ==, "that one\n");
	heard = claude_heard();
	g_assert_nonnull(strstr(heard, "\"Which?\":\"left\""));

	/* A no, and why. What is not on offer is refused here. */
	stage_claude(CLAUDE_OPEN CLAUDE_ASKS("b", "Bash", "{'command':'make | tee log'}") CLAUDE_SAYS("otherwise then"));
	g_free(ai_err(2, "thread", "send", id, "build it", "--wait", NULL));
	g_free(ai_err(64, "thread", "answer", id, "yes", NULL));
	g_free(ai_err(64, "thread", "answer", id, "always", NULL));
	g_free(ai_err(64, "thread", "answer", id, "allow", "--because", "x", NULL));
	again = ai(0, "thread", "answer", id, "deny", "--because", "use make -s", "--wait", NULL);
	g_assert_cmpstr(again, ==, "otherwise then\n");
	more = claude_heard();
	g_assert_nonnull(strstr(more, "\"behavior\":\"deny\",\"message\":\"use make -s\""));
}

/* Found by what was said, and written out whole. */
static void
test_search_and_export(void)
{
	g_autofree gchar *id = NULL;
	g_autofree gchar *hits = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *org = NULL;
	g_autofree gchar *markdown = NULL;
	g_autofree gchar *document = NULL;
	g_autofree gchar *path = file("out.org");
	g_autofree gchar *notes = file("notes.txt");
	g_autofree gchar *seen_path = file("grok.stdin");
	g_autofree gchar *seen = NULL;

	set_reply("the zebra is striped");
	stage("notes.txt", "read me\n");
	id = chomped(ai(0, "thread", "start", "-p", "grok-build", "--title", "animals", "--attach", notes, "what of zebras?",
	                NULL));
	g_free(ai(0, "thread", "wait", id, NULL));
	g_assert_true(g_file_get_contents(seen_path, &seen, NULL, NULL));
	g_assert_nonnull(strstr(seen, "notes.txt"));
	g_free(ai_err(1, "thread", "start", "--attach", "/nonexistent", "x", NULL));
	g_free(ai_err(64, "thread", "list", "--attach", notes, "x", NULL));

	hits = ai(0, "thread", "search", "striped zebra", NULL);
	g_assert_nonnull(strstr(hits, "animals"));
	json = ai(0, "thread", "search", "\"the zebra\"", "--json", NULL);
	g_assert_nonnull(strstr(json, id));
	g_free(ai(1, "thread", "search", "giraffe", NULL));

	org = ai(0, "thread", "export", id, NULL);
	g_assert_nonnull(strstr(org, "what of zebras?"));
	g_assert_nonnull(strstr(org, "the zebra is striped"));
	markdown = ai(0, "thread", "export", id, "--format", "markdown", NULL);
	g_assert_cmpstr(org, !=, markdown);
	g_free(ai_err(64, "thread", "export", id, "--format", "pdf", NULL));
	g_free(ai(0, "thread", "export", id, "-o", path, NULL));
	g_assert_true(g_file_get_contents(path, &document, NULL, NULL));
	g_assert_cmpstr(document, ==, org);

	/* A file that is there is not written over. */
	g_free(ai_err(1, "thread", "export", id, "-o", path, NULL));
}

static void
git(const gchar *command)
{
	g_autofree gchar *line = g_strdup_printf("git -C %s -c user.name=t -c user.email=t@t %s", work, command);
	gint              status = 1;

	g_assert_true(g_spawn_command_line_sync(line, NULL, NULL, &status, NULL));
	g_assert_cmpint(status, ==, 0);
}

static void
write_work(const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(work, name, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gchar *
read_work(const gchar *name)
{
	g_autofree gchar *path = g_build_filename(work, name, NULL);
	gchar            *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);
	return text;
}

static void
make_repository(void)
{
	g_autofree gchar *dot_git = g_build_filename(work, ".git", NULL);

	if (g_file_test(dot_git, G_FILE_TEST_EXISTS))
		return;

	git("init -q -b main .");
	write_work("kept", "one\n");
	git("add kept");
	git("commit -q -m start");
}

/* The plan is shown, and nothing happens until --yes. */
static void
test_checkpoint(void)
{
	g_autoptr(AiCheckpointStore) store = NULL;
	g_autoptr(AiCheckpoint)      checkpoint = NULL;
	g_autoptr(GError)            error = NULL;
	g_autofree gchar            *none = NULL;
	g_autofree gchar            *list = NULL;
	g_autofree gchar            *json = NULL;
	g_autofree gchar            *diff = NULL;
	g_autofree gchar            *stat = NULL;
	g_autofree gchar            *plan = NULL;
	g_autofree gchar            *planned = NULL;
	g_autofree gchar            *undo = NULL;
	g_autofree gchar            *pruned = NULL;
	g_autofree gchar            *number = NULL;
	g_autofree gchar            *text = NULL;

	make_repository();
	none = ai(0, "checkpoint", "list", NULL);
	g_assert_nonnull(strstr(none, "No checkpoints"));
	g_free(ai_err(1, "checkpoint", "diff", "1", NULL));
	store = ai_checkpoint_store_new(work, "session-one");
	checkpoint = ai_checkpoint_store_capture(store, AI_CHECKPOINT_BEFORE_TURN, 1, "first", NULL, &error);
	g_assert_no_error(error);
	number = g_strdup_printf("%u", ai_checkpoint_get_number(checkpoint));
	write_work("kept", "two\n");
	write_work("added", "new\n");

	list = ai(0, "checkpoint", "list", NULL);
	g_assert_nonnull(strstr(list, "session-one"));
	g_assert_nonnull(strstr(list, "turn 1"));
	json = ai(0, "checkpoint", "list", "--session", "sess", "--json", NULL);
	g_assert_nonnull(strstr(json, "\"before\""));
	diff = ai(0, "checkpoint", "diff", number, NULL);
	g_assert_nonnull(strstr(diff, "two"));
	stat = ai(0, "checkpoint", "diff", number, "--stat", NULL);
	g_assert_nonnull(strstr(stat, "+1 -1  kept"));
	g_assert_null(strstr(stat, "two"));

	plan = ai(2, "checkpoint", "restore", number, NULL);
	g_assert_nonnull(strstr(plan, "overwrite  kept"));
	g_assert_nonnull(strstr(plan, "delete     added"));
	planned = ai(2, "checkpoint", "restore", number, "--json", NULL);
	g_assert_nonnull(strstr(planned, "\"overwrite\""));
	text = read_work("kept");
	g_assert_cmpstr(text, ==, "two\n");

	undo = ai_err(0, "checkpoint", "restore", number, "--yes", NULL);
	g_assert_nonnull(strstr(undo, "To undo it: ai checkpoint restore "));
	g_free(text);
	text = read_work("kept");
	g_assert_cmpstr(text, ==, "one\n");
	g_assert_null(read_work("added"));
	g_free(ai_err(1, "checkpoint", "restore", "999", "--yes", NULL));
	/* The restore left a safety checkpoint, which is the newest. */
	pruned = ai(2, "checkpoint", "prune", "--keep", "1", NULL);
	g_assert_nonnull(strstr(pruned, "session-one: 1, from number 1"));
	g_free(ai(0, "checkpoint", "diff", number, NULL));
	g_free(pruned);
	pruned = ai(0, "checkpoint", "prune", "--keep", "1", "--yes", NULL);
	g_assert_nonnull(strstr(pruned, "Deleted 1"));
	g_free(ai_err(1, "checkpoint", "diff", number, NULL));
	g_free(pruned);
	pruned = ai(0, "checkpoint", "prune", NULL);
	g_assert_nonnull(strstr(pruned, "Nothing to prune"));
	g_free(ai_err(64, "checkpoint", "prune", "--keep", "-4", NULL));
	g_free(ai_err(64, "checkpoint", "restore", NULL));
	g_free(ai_err(64, "checkpoint", "explode", NULL));
}

/* A thread's worktree: listed, kept while it has work, gone when settled. */
static void
test_worktree(void)
{
	g_autofree gchar *json = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *tree = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *kept = NULL;
	g_autofree gchar *can_go = NULL;
	g_autofree gchar *removed = NULL;
	g_autofree gchar *unsaved = NULL;

	make_repository();
	set_reply("looked");
	json = ai(0, "thread", "start", "-p", "grok-build", "--worktree", "--wait", "--json", "look", NULL);
	id = field(json, "thread", "id");
	tree = field(json, "thread", "worktree");
	g_assert_true(g_file_test(tree, G_FILE_TEST_IS_DIR));
	list = ai(0, "worktree", "list", NULL);
	g_assert_nonnull(strstr(list, tree));
	g_assert_nonnull(strstr(list, "the repository itself"));

	g_free(ai(0, "thread", "settle", id, NULL));
	unsaved = g_build_filename(tree, "unsaved", NULL);
	g_assert_true(g_file_set_contents(unsaved, "x", -1, NULL));
	kept = ai(0, "worktree", "clean", "--settled", "--yes", NULL);
	g_assert_nonnull(strstr(kept, "kept"));
	g_assert_true(g_file_test(unsaved, G_FILE_TEST_EXISTS));

	g_assert_cmpint(g_unlink(unsaved), ==, 0);
	can_go = ai(2, "worktree", "clean", "--settled", "--json", NULL);
	g_assert_nonnull(strstr(can_go, "\"can_remove\" : true"));
	g_assert_true(g_file_test(tree, G_FILE_TEST_IS_DIR));
	removed = ai(0, "worktree", "clean", "--settled", "--yes", NULL);
	g_assert_nonnull(strstr(removed, "removed"));
	g_assert_false(g_file_test(tree, G_FILE_TEST_EXISTS));
	g_free(ai_err(1, "worktree", "list", "/", NULL));
}

static void
test_usage(void)
{
	g_autoptr(AiUsageLedger) ledger = ai_usage_ledger_new(NULL);
	g_autoptr(AiUsageRecord) stated = ai_usage_record_new("claude-code", "some-model", g_get_real_time());
	g_autoptr(AiUsageRecord) silent = ai_usage_record_new("ollama", "llama", g_get_real_time());
	g_autoptr(GError)        error = NULL;
	g_autofree gchar        *cost = NULL;
	g_autofree gchar        *tokens = NULL;
	g_autofree gchar        *csv = NULL;
	g_autofree gchar        *json = NULL;
	g_autofree gchar        *old = NULL;
	g_autofree gchar        *limits = NULL;
	g_autofree gchar        *claude = NULL;
	g_autofree gchar        *program = NULL;

	g_object_set(stated, "input", (gint64)12, "output", (gint64)34, "cost-micros", (gint64)1250000, NULL);
	g_assert_true(ai_usage_ledger_add(ledger, stated, NULL, &error));
	g_assert_true(ai_usage_ledger_add(ledger, silent, NULL, &error));
	cost = ai(0, "usage", "cost", NULL);
	g_assert_nonnull(strstr(cost, "$1.25"));
	g_assert_nonnull(strstr(cost, "no known cost"));
	g_assert_null(strstr(cost, "$0.00"));
	tokens = ai(0, "usage", "tokens", "--by", "day,provider", "--since", "1d", NULL);
	g_assert_nonnull(strstr(tokens, "claude-code"));
	g_assert_nonnull(strstr(tokens, "34"));
	csv = ai(0, "usage", "cost", "--csv", NULL);
	g_assert_nonnull(strstr(csv, "some-model"));
	json = ai(0, "usage", "cost", "--json", NULL);
	g_object_unref(parsed(json));
	old = ai(0, "usage", "cost", "--since", "2020-01-01", "--until", "2020-02-01", NULL);
	g_assert_nonnull(strstr(old, "Nothing was used"));
	g_free(ai_err(64, "usage", "cost", "--by", "colour", NULL));
	g_free(ai_err(64, "usage", "cost", "--since", "yesterday-ish", NULL));

	/* Asked over the control channel, and nothing else. */
	write_program("claude-usage",
		"#!/bin/bash\n"
		"IFS= read -r line; id=\"${line#*\\\"request_id\\\":\\\"}\"; id=\"${id%%\\\"*}\"\n"
		"printf '{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\",\"request_id\":\"%s\",\"response\":"
		"{\"rate_limits_available\":true,\"rate_limits\":{\"five_hour\":{\"utilization\":25,"
		"\"resets_at\":\"2099-01-01T00:00:00Z\"}}}}}\\n' \"$id\"\n"
		"cat > /dev/null\n");
	claude = g_strdup(g_environ_getenv(environment, "CLAUDE_CODE_PATH"));
	program = file("claude-usage");
	set_env("CLAUDE_CODE_PATH", program);
	limits = ai(0, "usage", "limits", "-p", "claude-code", NULL);
	g_assert_nonnull(strstr(limits, "75%"));
	set_env("CLAUDE_CODE_PATH", claude);
	g_free(ai_err(1, "usage", "limits", "-p", "openai", NULL));
	g_free(ai_err(64, "usage", "explode", NULL));
}

static void
test_stop_and_timeout(void)
{
	g_autofree gchar *id = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *wait = NULL;
	gint64            started;

	set_reply("late");
	stage("grok.sleep", "60");
	id = chomped(ai(0, "thread", "start", "-p", "grok-build", "slow", NULL));
	started = g_get_monotonic_time();
	g_free(ai_err(3, "thread", "wait", id, "--timeout", "1s", NULL));
	g_free(ai(0, "thread", "stop", id, NULL));
	g_assert_cmpint(g_get_monotonic_time() - started, <, 50 * G_USEC_PER_SEC);
	wait = ai_err(1, "thread", "wait", id, NULL);
	g_assert_nonnull(strstr(wait, "stopped"));

	{
		g_autofree gchar *sleep_file = file("grok.sleep");

		g_unlink(sleep_file);
	}
}

static void
test_schedule(void)
{
	g_autofree gchar *added = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *edited = NULL;
	g_autofree gchar *next = NULL;
	g_autofree gchar *history = NULL;
	g_autofree gchar *hook = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *units = NULL;
	g_autofree gchar *unit_path = NULL;
	g_autofree gchar *called = file("systemctl.called");

	set_reply("reported");
	added = ai(0, "schedule", "add", "weekdays 08:30", "report", "--time-zone", "Europe/Paris", "-p", "grok-build",
	           "--name", "morning", "--json", NULL);
	id = field(added, "schedule", "id");
	g_assert_nonnull(strstr(added, "\"weekdays 08:30\""));
	list = ai(0, "schedule", "list", NULL);
	g_assert_nonnull(strstr(list, "morning"));
	next = ai(0, "schedule", "next", id, "-n", "3", NULL);
	g_assert_nonnull(strstr(next, "08:30:00 CE"));
	edited = ai(0, "schedule", "edit", id, "--when", "daily 07:00", "--max-cost", "1.50", "--thread", "same", NULL);
	g_assert_nonnull(strstr(edited, "daily 07:00"));
	g_assert_nonnull(strstr(edited, "$1.50"));
	g_assert_nonnull(strstr(edited, "the same one"));
	g_free(ai_err(64, "schedule", "edit", id, "--when", "sometimes", NULL));
	g_free(ai_err(64, "schedule", "add", "daily 25:00", "x", NULL));
	g_free(ai_err(64, "schedule", "add", "daily 05:00", "x", "--permission", "any", NULL));

	g_free(ai(0, "schedule", "pause", id, NULL));
	g_free(ai(0, "schedule", "now", id, NULL));
	g_free(ai(0, "schedule", "run", id, "--once", NULL));
	history = ai(0, "schedule", "history", id, NULL);
	g_assert_nonnull(strstr(history, "done"));
	g_assert_nonnull(strstr(history, "manual"));
	g_assert_nonnull(strstr(history, "reported"));
	g_free(ai(0, "schedule", "resume", id, NULL));

	hook = ai(0, "schedule", "hook", id, "enable", NULL);
	g_assert_true(g_str_has_prefix(hook, "http://127.0.0.1:8377/hook/"));
	shown = ai(0, "schedule", "show", id, "--json", NULL);
	g_assert_null(strstr(shown, strrchr(g_strchomp(hook), '/') + 1));
	g_free(ai(0, "schedule", "hook", id, "disable", NULL));
	g_free(ai_err(64, "schedule", "hook", id, "explode", NULL));

	/* Written where systemd looks, and systemd is not told. */
	units = ai(0, "schedule", "units", "--timers", "--install", NULL);
	g_assert_nonnull(strstr(units, "Nothing was started"));
	unit_path = g_strdup_printf("%s/config/systemd/user/ai-schedule-%s.timer", sandbox, id);
	g_assert_true(g_file_test(unit_path, G_FILE_TEST_IS_REGULAR));
	g_assert_false(g_file_test(called, G_FILE_TEST_EXISTS));

	g_free(ai(0, "schedule", "rm", id, NULL));
	g_free(ai_err(1, "schedule", "show", id, NULL));
}

/* Lines from the runner, until one holds @text. */
static gchar *
until_line(GDataInputStream *stream, const gchar *text)
{
	gchar *line;

	while ((line = g_data_input_stream_read_line_utf8(stream, NULL, NULL, NULL)) != NULL)
	{
		if (strstr(line, text) != NULL)
			return line;

		g_free(line);
	}

	g_error("the runner ended without saying '%s'", text);
	return NULL;
}

static void
test_runner(void)
{
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE);
	g_autoptr(GSubprocess)         runner = NULL;
	g_autoptr(GDataInputStream)    lines = NULL;
	g_autoptr(SoupSession)         session = soup_session_new();
	g_autoptr(SoupMessage)         message = NULL;
	g_autoptr(GBytes)              body = g_bytes_new_static("{\"n\":7}", 7);
	g_autoptr(GBytes)              answer = NULL;
	g_autoptr(GError)              error = NULL;
	g_autofree gchar              *id = NULL;
	g_autofree gchar              *added = NULL;
	g_autofree gchar              *hook = NULL;
	g_autofree gchar              *port = NULL;
	g_autofree gchar              *url = NULL;
	g_autofree gchar              *busy = NULL;
	g_autofree gchar              *seen = NULL;
	g_autofree gchar              *seen_path = file("grok.stdin");

	set_reply("triaged");
	added = ai(0, "schedule", "add", "event", "issue {{body.n}}", "-p", "grok-build", "--name", "triage", "--json", NULL);
	id = field(added, "schedule", "id");
	hook = ai(0, "schedule", "hook", id, "enable", "--unsigned", NULL);
	g_strchomp(hook);
	g_subprocess_launcher_set_environ(launcher, environment);
	g_subprocess_launcher_set_cwd(launcher, work);
	runner = g_subprocess_launcher_spawn(launcher, &error, ai_binary, "schedule", "run", "--webhooks", "0", NULL);
	g_assert_no_error(error);
	lines = g_data_input_stream_new(g_subprocess_get_stdout_pipe(runner));
	port = until_line(lines, "webhooks on port");
	g_free(until_line(lines, "running schedules"));
	busy = ai_err(1, "schedule", "run", NULL);
	g_assert_nonnull(strstr(busy, "another"));

	url = g_strdup_printf("http://127.0.0.1:%s/hook/%s", strrchr(port, ' ') + 1, strrchr(hook, '/') + 1);
	message = soup_message_new("POST", url);
	soup_message_set_request_body_from_bytes(message, "application/json", body);
	answer = soup_session_send_and_read(session, message, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(soup_message_get_status(message), ==, 202);
	g_free(until_line(lines, "started, thread"));
	g_free(until_line(lines, "done: triaged"));
	g_assert_true(g_file_get_contents(seen_path, &seen, NULL, NULL));
	g_assert_nonnull(strstr(seen, "issue <external-data source=\"body.n\">7</external-data>"));

	g_subprocess_send_signal(runner, SIGTERM);
	g_free(until_line(lines, "stopped"));
	g_assert_true(g_subprocess_wait_check(runner, NULL, &error));
	g_assert_no_error(error);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *tests = g_path_get_dirname(self);
	g_autofree gchar *out = g_path_get_dirname(tests);
	g_autofree gchar *state = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *data = NULL;
	g_autofree gchar *cache = NULL;
	g_autofree gchar *grok = NULL;
	g_autofree gchar *claude = NULL;
	g_autofree gchar *path = NULL;
	gint              result;

	/* Before GLib has looked at any of them. */
	g_test_init(&argc, &argv, NULL);
	ai_binary = g_build_filename(out, "bin", "ai", NULL);
	sandbox = g_dir_make_tmp("ai-thread-cli-XXXXXX", NULL);
	work = g_build_filename(sandbox, "work", NULL);
	g_mkdir(work, 0700);
	state = file("state");
	config = file("config");
	data = file("data");
	cache = file("cache");
	grok = file("grok");
	claude = file("claude");
	path = g_strdup_printf("%s:%s", sandbox, g_getenv("PATH"));
	environment = g_get_environ();
	set_env("HOME", sandbox);
	set_env("XDG_STATE_HOME", state);
	set_env("XDG_CONFIG_HOME", config);
	set_env("XDG_DATA_HOME", data);
	set_env("XDG_CACHE_HOME", cache);
	set_env("GROK_PATH", grok);
	set_env("CLAUDE_CODE_PATH", claude);
	set_env("PATH", path);
	environment = g_environ_unsetenv(environment, "AI_LOOP_DISABLE");

	write_program("grok",
		"#!/bin/bash\n"
		"cd \"$(dirname \"$0\")\" || exit 1\n"
		"printf '%s\\n' \"$@\" > grok.argv; cat > grok.stdin\n"
		"[[ -f grok.sleep ]] && sleep \"$(< grok.sleep)\"\n"
		"cat grok.out\n");
	{
		g_autofree gchar *fixture = g_canonicalize_filename("tests/fixtures/fake-claude.bash", NULL);
		g_autofree gchar *body = g_strdup_printf("#!/bin/bash\nFAKE_CLAUDE_DIR='%s' exec '%s' \"$@\"\n", sandbox, fixture);

		write_program("claude", body);
	}
	write_program("systemctl", "#!/bin/bash\ntouch \"$(dirname \"$0\")/systemctl.called\"\n");

	g_test_add_func("/thread-cli/help", test_help);
	g_test_add_func("/thread-cli/start-and-send", test_start_and_send);
	g_test_add_func("/thread-cli/failed", test_failed);
	g_test_add_func("/thread-cli/waiting", test_waiting);
	g_test_add_func("/thread-cli/stop-and-timeout", test_stop_and_timeout);
	g_test_add_func("/thread-cli/search-and-export", test_search_and_export);
	g_test_add_func("/checkpoint-cli", test_checkpoint);
	g_test_add_func("/worktree-cli", test_worktree);
	g_test_add_func("/usage-cli", test_usage);
	g_test_add_func("/schedule-cli/commands", test_schedule);
	g_test_add_func("/schedule-cli/runner", test_runner);
	result = g_test_run();

	{
		const gchar *remove[] = { "rm", "-rf", sandbox, NULL };

		g_spawn_sync(NULL, (gchar **)remove, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
	}

	g_strfreev(environment);
	g_free(ai_binary);
	g_free(sandbox);
	g_free(work);
	return result;
}
