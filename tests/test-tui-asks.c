/*
 * test-tui-asks.c - What waits for an answer, in a real terminal
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The scripted claude, codex and ACP agent of tests/fixtures ask; a person
 * (tmux) answers; what the program wrote back is in requests.log.  The
 * terminal is narrow enough that the panel is not there, so nothing else
 * starts the same program to ask for a quota.
 */

#include "tui-drive.h"

/* ' for ", as in test-interactions.c; ` for '. */
static void
script(const gchar *text)
{
	g_autofree gchar *json = g_strdelimit(g_strdup(text), "'", '"');

	g_strdelimit(json, "`", '\'');
	drive_write("script", json, 0600);
	g_free(drive_sh("rm -f requests.log argv.log eof"));
}

static void
start_fake(const gchar *provider, const gchar *fixture, const gchar *variable, const gchar *more)
{
	g_autofree gchar *from = g_build_filename(drive_fixtures, fixture, NULL);
	g_autofree gchar *text = drive_read(from);
	g_autofree gchar *path = g_build_filename(drive_dir, "..", "bin", "agent", NULL);
	g_autofree gchar *arguments = g_strdup_printf(g_str_equal(provider, "acp") ? "-p %s --set command='%s' %s"
		: "-p %s --set executable-path='%s' %s", provider, path, more != NULL ? more : "");

	g_assert_nonnull(text);
	drive_write(path, text, 0700);
	g_setenv(variable, drive_dir, TRUE);
	drive_start_sized("a", 100, 34, arguments);
}

static void
start_claude(const gchar *more)
{
	start_fake("claude-code", "fake-claude.bash", "FAKE_CLAUDE_DIR", more);
}

/* Everything written back so far has @text, or has not. */
static void
heard(const gchar *text)
{
	g_autofree gchar *json = g_strdelimit(g_strdup(text), "'", '"');

	drive_file_has("requests.log", json);
}

static void
not_heard(const gchar *text)
{
	g_autofree gchar *json = g_strdelimit(g_strdup(text), "'", '"');
	g_autofree gchar *all = drive_read("requests.log");

	if (all != NULL && strstr(all, json) != NULL)
		g_error("heard: %s", all);
}

#define OPEN \
	"read\nsend {'type':'system','subtype':'init','session_id':'11111111-2222-3333-4444-555555555555'}\necho\n"
#define CLOSE \
	"send {'type':'assistant','message':{'role':'assistant','content':[{'type':'text','text':'All done'}]}}\n" \
	"send {'type':'result','subtype':'success','is_error':false,'result':'All done','session_id':'11111111-2222-3333-4444-555555555555'}\n" \
	"eof\n"
#define BASH(id, command) \
	"send {'type':'control_request','request_id':'" id "','request':{'subtype':'can_use_tool','tool_name':'Bash','input':{'command':'" command "','timeout':5},'tool_use_id':'t1','decision_reason':'it writes'}}\nread\n"

/* The whole command, where it runs; one yes is one yes. */
static void
test_allow_once(void)
{
	drive_begin();
	script(OPEN BASH("r1", "make test && echo `quoted` | tee log") CLOSE);
	start_claude(NULL);
	drive_send("a", "run the tests");
	drive_see("a", "NEEDS YOU");
	drive_see("a", "$ make test && echo 'quoted' | tee log");
	drive_see("a", "project");
	g_usleep(500000);
	drive_shot("a", "tui-approval");
	not_heard("'behavior'");
	drive_keys("a", "y");
	heard("'behavior':'allow'");
	drive_see("a", "All done");
	drive_gone("a", "NEEDS YOU");
	drive_quit("a");
	drive_end();
}

/*
 * Keys meant for something else answer nothing: those pressed while the
 * question appears, those of a draft being written, and a key held down.
 */
static void
test_typed_ahead(void)
{
	guint i;

	drive_begin();
	script(OPEN "sleep 0.6\n" BASH("r1", "rm -rf build") CLOSE);
	start_claude(NULL);
	drive_send("a", "clean up");
	/* A hand that leans on the key from before it appears. */
	for (i = 0; i < 40; i++)
		drive_keys("a", "y");
	drive_see("a", "NEEDS YOU");
	for (i = 0; i < 20; i++)
		drive_keys("a", "y");
	not_heard("'behavior'");
	drive_see("a", "yyyy");
	/* Somebody was writing, so the card waits to be given the keyboard. */
	drive_keys("a", "C-u");
	g_usleep(400000);
	not_heard("'behavior'");
	drive_shot("a", "tui-approval-draft");
	drive_keys("a", "M-n");
	heard("'behavior':'deny'");
	drive_see("a", "All done");
	drive_quit("a");
	drive_end();
}

static void
test_deny_with_words(void)
{
	drive_begin();
	script(OPEN BASH("r1", "npm test") CLOSE);
	start_claude(NULL);
	drive_send("a", "test it");
	drive_see("a", "NEEDS YOU");
	g_usleep(500000);
	drive_keys("a", "r");
	drive_see("a", "accept  ");
	drive_send("a", "use make test");
	heard("'behavior':'deny','message':'use make test'");
	drive_see("a", "All done");
	drive_quit("a");
	drive_end();
}

/* What would be hidden is spelled out, and a long command is all there. */
static void
test_nothing_hidden(void)
{
	g_autoptr(GString) command = g_string_new("echo start");
	g_autofree gchar *text = NULL;
	guint i;

	for (i = 0; i < 60; i++)
		g_string_append_printf(command, "\\nstep-%02u --with a long enough line of arguments to fill the card", i);
	g_string_append(command, "\\necho \\u202eevil\\u001b[2J the-last-line");
	text = g_strdup_printf(OPEN "send {'type':'control_request','request_id':'r1','request':{'subtype':'can_use_tool','tool_name':'Bash',"
		"'input':{'command':'%s'},'tool_use_id':'t1'}}\nread\n" CLOSE, command->str);
	drive_begin();
	script(text);
	start_claude(NULL);
	drive_send("a", "long one");
	drive_see("a", "NEEDS YOU");
	drive_see("a", "step-00");
	for (i = 0; i < 12; i++)
		drive_keys("a", "PageDown");
	drive_see("a", "the-last-line");
	drive_see("a", "<U+202E>evil<U+001B>[2J");
	drive_shot("a", "tui-approval-long");
	g_usleep(300000);
	drive_keys("a", "n");
	heard("'behavior':'deny'");
	drive_quit("a");
	drive_end();
}

static void
test_diff(void)
{
	drive_begin();
	drive_write("a.c", "int a;\nint b;\n", 0600);
	script(OPEN
		"send {'type':'control_request','request_id':'r1','request':{'subtype':'can_use_tool','tool_name':'Edit','input':"
		"{'file_path':'/etc/a.c','old_string':'int b;','new_string':'long b;'},'tool_use_id':'t1'}}\nread\n" CLOSE);
	start_claude(NULL);
	drive_send("a", "edit it");
	drive_see("a", "NEEDS YOU");
	drive_see("a", "outside the working directory");
	drive_see("a", "a Always allow: Edit on /etc/a.c");
	drive_see("a", "long b;");
	drive_see("a", "int b;");
	g_usleep(500000);
	drive_shot("a", "tui-approval-diff");
	drive_keys("a", "n");
	heard("'behavior':'deny'");
	drive_quit("a");
	drive_end();
}

static void
test_questions(void)
{
	drive_begin();
	script(OPEN
		"send {'type':'control_request','request_id':'q','request':{'subtype':'can_use_tool','tool_name':'AskUserQuestion','tool_use_id':'t2','input':"
		"{'questions':[{'question':'How long?','header':'Len','multiSelect':false,'options':[{'label':'Short','description':'a page'},{'label':'Long','description':'a book'}]},"
		"{'question':'Which parts?','header':'Parts','multiSelect':true,'options':[{'label':'Intro','description':''},{'label':'Index','description':''}]}]}}}\n"
		"read\n" CLOSE);
	start_claude(NULL);
	drive_send("a", "write it");
	drive_see("a", "How long?");
	drive_see("a", "a book");
	g_usleep(500000);
	drive_shot("a", "tui-question");
	drive_keys("a", "2");
	drive_see("a", "Which parts?");
	g_usleep(500000);
	drive_keys("a", "1 2");
	not_heard("'answers'");
	drive_shot("a", "tui-question-many");
	drive_keys("a", "Enter");
	heard("'answers':{'How long?':'Long','Which parts?':'Intro, Index'}");
	drive_see("a", "All done");
	drive_quit("a");
	drive_end();
}

#define PLAN \
	"send {'type':'control_request','request_id':'p','request':{'subtype':'can_use_tool','tool_name':'ExitPlanMode','tool_use_id':'t3','input':" \
	"{'plan':'# Split the parser\\n\\n1. move the lexer\\n2. test it'}}}\nread\n"

static void
test_plan(void)
{
	drive_begin();
	script(OPEN PLAN CLOSE);
	start_claude("--plan");
	drive_send("a", "plan it");
	drive_see("a", "Split the parser");
	g_usleep(500000);
	drive_shot("a", "tui-plan");
	drive_keys("a", "r");
	drive_see("a", "accept  ");
	drive_send("a", "keep the lexer where it is");
	heard("keep the lexer where it is");
	drive_see("a", "All done");
	drive_quit("a");

	drive_begin();
	script(OPEN PLAN CLOSE);
	start_claude("--plan");
	drive_send("a", "plan it");
	drive_see("a", "Split the parser");
	g_usleep(500000);
	drive_keys("a", "y");
	heard("'behavior':'allow'");
	drive_see("a", "All done");
	drive_quit("a");
	drive_end();
}

/* A question stays when somebody leaves it, and goes with its turn. */
static void
test_later_and_stop(void)
{
	drive_begin();
	script(OPEN BASH("r1", "make") CLOSE);
	start_claude(NULL);
	drive_send("a", "go");
	drive_see("a", "NEEDS YOU");
	g_usleep(500000);
	drive_keys("a", "Escape");
	drive_type("a", "a note to myself");
	drive_see("a", "a note to myself");
	drive_see("a", "NEEDS YOU");
	not_heard("'behavior'");
	/* ^C is the turn's, and the question's with it. */
	drive_keys("a", "C-c");
	drive_gone("a", "NEEDS YOU");
	not_heard("'behavior':'allow'");
	drive_see("a", "a note to myself");
	drive_quit("a");
	drive_end();
}

/* Another session waits: said where one is, and a key goes there. */
static void
test_elsewhere(void)
{
	drive_begin();
	script(OPEN "sleep 1.2\n" BASH("r1", "make") CLOSE);
	start_claude(NULL);
	drive_send("a", "go");
	drive_keys("a", "C-x n");
	drive_see("a", "MAKE SOMETHING");
	drive_type("a", "elsewhere");
	drive_see("a", "1 waiting elsewhere (Alt+J)");
	drive_shot("a", "tui-waiting-elsewhere");
	drive_keys("a", "M-j");
	drive_see("a", "$ make");
	g_usleep(500000);
	drive_keys("a", "y");
	heard("'behavior':'allow'");
	drive_quit("a");
	drive_end();
}

#define CODEX_OPEN \
	"read\nsend {'id':1,'result':{'userAgent':'fake/0','codexHome':'/tmp','platformFamily':'unix','platformOs':'linux'}}\n" \
	"read\nread\nsend {'id':2,'result':{'thread':{'id':'thr-1','items':[]},'model':'m','modelProvider':'openai','cwd':'/tmp','approvalPolicy':'never','approvalsReviewer':'user','sandbox':{'type':'readOnly'}}}\n" \
	"read\nsend {'id':3,'result':{'turn':{'id':'turn-1','items':[],'status':'inProgress'}}}\n" \
	"send {'method':'turn/started','params':{'threadId':'thr-1','turn':{'id':'turn-1','items':[],'status':'inProgress'}}}\n"
#define CODEX_CLOSE \
	"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'turn-1','completedAtMs':3,'item':{'type':'agentMessage','id':'msg-1','text':'All done'}}}\n" \
	"send {'method':'turn/completed','params':{'threadId':'thr-1','turn':{'id':'turn-1','items':[],'status':'completed'}}}\neof\n"

/* codex on its server: a secret is not on the screen, in no history. */
static void
test_codex_secret(void)
{
	g_autofree gchar *saved = NULL;

	drive_begin();
	script(CODEX_OPEN
		"send {'id':9,'method':'item/tool/requestUserInput','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'q','isBlocking':true,'questions':"
		"[{'id':'db','header':'DB','question':'Which?','options':[{'label':'Postgres','description':'big'},{'label':'SQLite','description':'small'}]},"
		"{'id':'pw','header':'PW','question':'Password?','isSecret':true}]}}\nread\n" CODEX_CLOSE);
	start_fake("codex-cli", "fake-codex-app-server.bash", "FAKE_CODEX_DIR", NULL);
	drive_send("a", "connect");
	drive_see("a", "Which?");
	g_usleep(500000);
	drive_keys("a", "1");
	drive_see("a", "Password?");
	g_usleep(500000);
	drive_keys("a", "1");
	drive_see("a", "accept  ");
	drive_type("a", "hunter2");
	g_usleep(200000);
	drive_gone("a", "hunter2");
	drive_shot("a", "tui-secret");
	drive_keys("a", "Enter");
	heard("'answers':{'db':{'answers':['Postgres']},'pw':{'answers':['hunter2']}}");
	drive_see("a", "All done");
	drive_gone("a", "hunter2");
	drive_quit("a");
	saved = drive_sh("grep -rl hunter2 \"$XDG_STATE_HOME\" \"$XDG_DATA_HOME\"");
	g_assert_cmpstr(saved, ==, "");
	drive_end();
}

static void
test_codex_form(void)
{
	drive_begin();
	script(CODEX_OPEN
		"send {'id':9,'method':'mcpServer/elicitation/request','params':{'threadId':'thr-1','turnId':'turn-1','serverName':'cloud','mode':'form','message':'Where?',"
		"'requestedSchema':{'type':'object','properties':{'region':{'type':'string','enum':['eu','us']},'count':{'type':'integer'}},'required':['region']}}}\nread\n"
		CODEX_CLOSE);
	start_fake("codex-cli", "fake-codex-app-server.bash", "FAKE_CODEX_DIR", NULL);
	drive_send("a", "deploy");
	drive_see("a", "Where?");
	drive_see("a", "region");
	g_usleep(500000);
	drive_shot("a", "tui-form");
	drive_keys("a", "Enter");
	drive_see("a", "region");
	drive_end();
}

/* A sign-in that is a program: named whole, run only after a yes, in this
 * terminal, with the agent's own program and what the method adds. */
static void
test_acp_sign_in(void)
{
	g_autofree gchar *ran = NULL;

	drive_begin();
	script("read\nsend {'jsonrpc':'2.0','id':1,'result':{'protocolVersion':1,'authMethods':["
		"{'id':'tty','name':'In a terminal','type':'terminal','args':['--login','two words'],'env':{'LOGIN_KIND':'person'}}]}}\n"
		"read\nsend {'jsonrpc':'2.0','id':2,'error':{'code':-32000,'message':'Authentication required'}}\neof\n");
	start_fake("acp", "fake-acp-agent.bash", "FAKE_ACP_DIR", NULL);
	/* The same program: asked to sign in, it does that and nothing else. */
	g_free(drive_sh("{ echo '#!/bin/bash'; echo '[[ $1 == --login ]] && { echo \"$1 $2 $LOGIN_KIND\" > \"$FAKE_ACP_DIR/signed-in\"; exit 0; }'; "
		"tail -n +2 ../bin/agent; } > ../bin/new && chmod 700 ../bin/new && mv ../bin/new ../bin/agent"));
	drive_send("a", "hello");
	drive_see("a", "Sign in, in this terminal?");
	drive_see("a", "--login 'two words'");
	heard("'auth':{'terminal':true}");
	g_usleep(200000);
	drive_keys("a", "Enter");
	drive_gone("a", "Sign in, in this terminal?");
	g_assert_null(drive_read("signed-in"));
	drive_send("a", "hello again");
	drive_see("a", "Sign in, in this terminal?");
	g_usleep(200000);
	drive_keys("a", "Down Enter");
	drive_see("a", "Signed in. /retry");
	ran = drive_read("signed-in");
	g_assert_cmpstr(ran, ==, "--login two words person\n");
	not_heard("'authenticate'");
	drive_quit("a");
	drive_end();
}

static void
test_acp(void)
{
	drive_begin();
	script("read\nsend {'jsonrpc':'2.0','id':1,'result':{'protocolVersion':1,'agentCapabilities':{'loadSession':true}}}\n"
		"read\nsend {'jsonrpc':'2.0','id':2,'result':{'sessionId':'sess-1'}}\nread\n"
		"send {'jsonrpc':'2.0','id':'perm-1','method':'session/request_permission','params':{'sessionId':'sess-1','toolCall':{'toolCallId':'call-1','title':'Write notes.txt'},"
		"'options':[{'optionId':'always','name':'Always','kind':'allow_always'},{'optionId':'no','name':'Reject','kind':'reject_once'},{'optionId':'yes','name':'Allow','kind':'allow_once'}]}}\nread\n"
		"send {'jsonrpc':'2.0','method':'session/update','params':{'sessionId':'sess-1','update':{'sessionUpdate':'agent_message_chunk','content':{'type':'text','text':'All done'}}}}\n"
		"send {'jsonrpc':'2.0','id':3,'result':{'stopReason':'end_turn'}}\neof\n");
	start_fake("acp", "fake-acp-agent.bash", "FAKE_ACP_DIR", NULL);
	drive_send("a", "take notes");
	drive_see("a", "Write notes.txt");
	drive_see("a", "NEEDS YOU");
	g_usleep(500000);
	drive_keys("a", "y");
	heard("'optionId':'yes'");
	drive_see("a", "All done");
	drive_quit("a");
	drive_end();
}

/*
 * A headless thread asks.  It is seen from here, a key goes to it, and the
 * answer reaches the process that waits for it.
 */
static void
test_headless(void)
{
	g_autofree gchar *from = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *out = NULL;

	drive_begin();
	script(OPEN BASH("r1", "make release") CLOSE);
	from = g_build_filename(drive_fixtures, "fake-claude.bash", NULL);
	text = drive_read(from);
	path = g_build_filename(drive_dir, "..", "bin", "claude", NULL);
	drive_write(path, text, 0700);
	g_setenv("FAKE_CLAUDE_DIR", drive_dir, TRUE);
	g_setenv("CLAUDE_CODE_PATH", path, TRUE);
	out = drive_sh("'%s' thread start -p claude-code --permission supervised 'release it' 2>&1", drive_ai);
	g_test_message("%s", out);
	drive_start_sized("a", 130, 34, NULL);
	drive_see("a", "needs you");
	drive_keys("a", "M-j");
	drive_see("a", "$ make release");
	drive_see("a", "read-only: running headless (needs you");
	g_usleep(500000);
	drive_shot("a", "tui-headless-asks");
	not_heard("'behavior'");
	drive_keys("a", "y");
	heard("'behavior':'allow'");
	drive_see("a", "All done");
	drive_gone("a", "needs you");
	g_unsetenv("CLAUDE_CODE_PATH");
	drive_quit("a");
	drive_end();
}

int
main(int argc, char *argv[])
{
	if (!drive_init(&argc, &argv))
		return 0;
	g_test_add_func("/tui/asks/allow-once", test_allow_once);
	g_test_add_func("/tui/asks/typed-ahead", test_typed_ahead);
	g_test_add_func("/tui/asks/deny-with-words", test_deny_with_words);
	g_test_add_func("/tui/asks/nothing-hidden", test_nothing_hidden);
	g_test_add_func("/tui/asks/diff", test_diff);
	g_test_add_func("/tui/asks/questions", test_questions);
	g_test_add_func("/tui/asks/plan", test_plan);
	g_test_add_func("/tui/asks/later-and-stop", test_later_and_stop);
	g_test_add_func("/tui/asks/elsewhere", test_elsewhere);
	g_test_add_func("/tui/asks/codex-secret", test_codex_secret);
	g_test_add_func("/tui/asks/codex-form", test_codex_form);
	g_test_add_func("/tui/asks/acp", test_acp);
	g_test_add_func("/tui/asks/acp-sign-in", test_acp_sign_in);
	g_test_add_func("/tui/asks/headless", test_headless);
	return drive_finish();
}
