/*
 * test-interactions.c - Agents that ask, and the person who answers
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every engine that can ask is driven by a scripted stand-in
 * (tests/fixtures/fake-codex-app-server.bash, fake-claude.bash,
 * fake-acp-agent.bash) that records each line it is sent.  What a test
 * asserts is that line: an answer that reached the screen and not the
 * engine, or an engine that heard "yes" when nobody said it, is the
 * failure these are here for.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include "ai-glib.h"

/* ================================================================
 * Fixture
 * ================================================================ */

typedef enum
{
	ENGINE_CODEX,
	ENGINE_CLAUDE,
	ENGINE_ACP
} Engine;

typedef void (*Answer) (AiInteraction *interaction, guint index, gpointer fixture);

typedef struct
{
	Engine         engine;
	gchar         *dir;
	AiCliClient   *client;
	GCancellable  *cancellable;

	gboolean       done;
	AiResponse    *response;
	GError        *error;

	GPtrArray     *asked;         /* AiInteraction, in order */
	GString       *events;        /* the kinds seen, one letter each */
	GString       *output;        /* every TOOL_OUTPUT_DELTA */
	AiPlan        *plan;          /* the last PLAN_PROPOSED */

	Answer         answer;        /* called with each one, on a later turn */
	gboolean       refuse;        /* the handler does not take it */
	guint          delay_ms;      /* how long the person thinks */
	guint          beats;         /* the loop's heartbeat while it waits */
} Fixture;

static gboolean
on_deadline(gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

static void
iterate_until(gboolean *flag)
{
	gboolean expired = FALSE;
	guint id = g_timeout_add(20000, on_deadline, &expired);

	while (!*flag && !expired)
		g_main_context_iteration(NULL, TRUE);
	if (!expired)
		g_source_remove(id);
	g_assert_false(expired);
}

/* ' stands for " in a script; ` stands for '. */
static void
fixture_script(Fixture *fx, const gchar *script)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "script", NULL);
	g_autofree gchar *text = g_strdup(script);
	g_autoptr(GError) error = NULL;

	g_strdelimit(text, "'", '"');
	g_strdelimit(text, "`", '\'');
	g_file_set_contents(path, text, -1, &error);
	g_assert_no_error(error);
}

static const gchar * const engine_files[] = {
	"tests/fixtures/fake-codex-app-server.bash",
	"tests/fixtures/fake-claude.bash",
	"tests/fixtures/fake-acp-agent.bash"
};

static const gchar * const engine_dirs[] = {
	"FAKE_CODEX_DIR", "FAKE_CLAUDE_DIR", "FAKE_ACP_DIR"
};

static void
fixture_setup(Fixture *fx, Engine engine, const gchar *script)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *fake = NULL;
	g_autofree gchar *cli = NULL;

	memset(fx, 0, sizeof(*fx));
	fx->engine = engine;
	fx->asked = g_ptr_array_new_with_free_func(g_object_unref);
	fx->events = g_string_new(NULL);
	fx->output = g_string_new(NULL);
	fx->cancellable = g_cancellable_new();
	fx->dir = g_dir_make_tmp("ai-glib-interact-XXXXXX", &error);
	g_assert_no_error(error);

	g_assert_true(g_file_get_contents(engine_files[engine], &fake, NULL, &error));
	g_assert_no_error(error);
	cli = g_build_filename(fx->dir, "agent", NULL);
	g_file_set_contents(cli, fake, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	fixture_script(fx, script);

	if (engine == ENGINE_CODEX)
	{
		fx->client = AI_CLI_CLIENT(ai_codex_cli_client_new());
		ai_codex_cli_client_set_transport(AI_CODEX_CLI_CLIENT(fx->client),
			AI_CODEX_CLI_TRANSPORT_APP_SERVER);
		ai_cli_client_set_executable_path(fx->client, cli);
	}
	else if (engine == ENGINE_CLAUDE)
	{
		fx->client = AI_CLI_CLIENT(ai_claude_code_client_new());
		ai_cli_client_set_executable_path(fx->client, cli);
	}
	else
	{
		const gchar *argv[2];

		argv[0] = cli;
		argv[1] = NULL;
		fx->client = AI_CLI_CLIENT(ai_acp_client_new_for_command(argv));
	}
	ai_cli_client_set_env(fx->client, engine_dirs[engine], fx->dir);
	ai_cli_client_set_working_directory(fx->client, fx->dir);
	/* A run that never closes stdin fails here instead of hanging. */
	ai_cli_client_set_process_timeout_ms(fx->client, 15000);
}

static void
fixture_teardown(Fixture *fx)
{
	static const gchar * const names[] = {
		"agent", "script", "argv.log", "requests.log", "eof", "cwd.log",
		"approvals.json", "approvals.json.lock", NULL
	};
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(fx->dir, names[i], NULL);

		g_unlink(path);
	}
	g_rmdir(fx->dir);
	g_free(fx->dir);
	g_clear_object(&fx->client);
	g_clear_object(&fx->cancellable);
	g_clear_object(&fx->response);
	g_clear_object(&fx->plan);
	g_clear_error(&fx->error);
	g_ptr_array_unref(fx->asked);
	g_string_free(fx->events, TRUE);
	g_string_free(fx->output, TRUE);
}

static gchar *
fixture_read(Fixture *fx, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
	gchar *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);
	return text != NULL ? text : g_strdup("");
}

/* Whether a line the engine read holds @needle (' for "). */
static gboolean
engine_heard(Fixture *fx, const gchar *needle)
{
	g_autofree gchar *log = fixture_read(fx, "requests.log");
	g_autofree gchar *text = g_strdup(needle);

	g_strdelimit(text, "'", '"');
	return strstr(log, text) != NULL;
}

#define assert_heard(fx, needle) \
	G_STMT_START { \
		if (!engine_heard((fx), (needle))) \
		{ \
			g_autofree gchar *said_ = fixture_read((fx), "requests.log"); \
			g_printerr("engine heard:\n%s\n", said_); \
			g_error("the engine never heard %s", (needle)); \
		} \
	} G_STMT_END

#define assert_not_heard(fx, needle) \
	g_assert_false(engine_heard((fx), (needle)))

typedef struct
{
	Fixture       *fx;
	AiInteraction *interaction;
	guint          index;
} Thought;

static gboolean
on_thought(gpointer user_data)
{
	Thought *thought = user_data;

	thought->fx->answer(thought->interaction, thought->index, thought->fx);
	g_object_unref(thought->interaction);
	g_free(thought);
	return G_SOURCE_REMOVE;
}

static gboolean
on_beat(gpointer user_data)
{
	((Fixture *)user_data)->beats++;
	return G_SOURCE_CONTINUE;
}

static gboolean
on_interaction(AiInteractive *source, AiInteraction *interaction, gpointer user_data)
{
	Fixture *fx = user_data;
	guint index = fx->asked->len;

	g_assert_true(AI_IS_INTERACTIVE(source));
	g_assert_cmpint(ai_interaction_get_state(interaction), ==, AI_INTERACTION_PENDING);
	g_ptr_array_add(fx->asked, g_object_ref(interaction));
	if (fx->refuse)
		return FALSE;
	if (fx->answer != NULL)
	{
		Thought *thought = g_new0(Thought, 1);

		thought->fx = fx;
		thought->interaction = g_object_ref(interaction);
		thought->index = index;
		g_timeout_add(fx->delay_ms, on_thought, thought);
	}
	return TRUE;
}

static void
on_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	Fixture *fx = user_data;

	(void)source;
	switch (ai_event_get_kind(event))
	{
		case AI_EVENT_TEXT_DELTA: g_string_append_c(fx->events, 't'); break;
		case AI_EVENT_TOOL_STARTED: g_string_append_c(fx->events, 's'); break;
		case AI_EVENT_TOOL_FINISHED: g_string_append_c(fx->events, 'f'); break;
		case AI_EVENT_STATUS: g_string_append_c(fx->events, 'i'); break;
		case AI_EVENT_TOOL_OUTPUT_DELTA:
			g_string_append_c(fx->events, 'o');
			g_string_append(fx->output, ai_event_get_text(event));
			break;
		case AI_EVENT_PLAN_PROPOSED:
			g_string_append_c(fx->events, 'p');
			g_set_object(&fx->plan, ai_event_get_plan(event));
			break;
		default: break;
	}
}

static void
on_stream(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Fixture *fx = user_data;

	fx->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result,
	                                                &fx->error);
	fx->done = TRUE;
}

static void
fixture_start(Fixture *fx)
{
	g_autoptr(AiMessage) message = ai_message_new_user("do the thing");
	g_autoptr(GList) messages = g_list_append(NULL, message);

	fx->done = FALSE;
	g_clear_object(&fx->response);
	g_clear_error(&fx->error);
	ai_streamable_chat_stream_async(AI_STREAMABLE(fx->client), messages, NULL, 0,
	                                NULL, fx->cancellable, on_stream, fx);
}

/* One turn.  A NULL @answer with @refuse unset takes it and never answers. */
static void
fixture_run(Fixture *fx, gboolean listen)
{
	gulong asks = 0;
	gulong events = g_signal_connect(fx->client, "event", G_CALLBACK(on_event), fx);
	guint beat = g_timeout_add(10, on_beat, fx);

	if (listen)
		asks = g_signal_connect(fx->client, "interaction",
		                        G_CALLBACK(on_interaction), fx);
	fixture_start(fx);
	iterate_until(&fx->done);
	g_source_remove(beat);
	if (asks != 0)
		g_signal_handler_disconnect(fx->client, asks);
	g_signal_handler_disconnect(fx->client, events);
}

static AiInteraction *
fixture_asked(Fixture *fx, guint index)
{
	g_assert_cmpuint(fx->asked->len, >, index);
	return g_ptr_array_index(fx->asked, index);
}

static void
assert_reply(Fixture *fx, const gchar *text)
{
	g_autofree gchar *reply = NULL;

	g_assert_no_error(fx->error);
	g_assert_nonnull(fx->response);
	reply = ai_response_get_text(fx->response);
	g_assert_cmpstr(reply, ==, text);
}

/* ================================================================
 * The people
 * ================================================================ */

static void
say_yes(AiInteraction *interaction, guint index, gpointer fixture)
{
	g_autoptr(GError) error = NULL;

	(void)index; (void)fixture;
	g_assert_true(ai_interaction_allow(interaction, AI_INTERACTION_CHOICE_ALLOW_ONCE, &error));
	g_assert_no_error(error);
	/* Once is once. */
	g_assert_false(ai_interaction_deny(interaction, NULL, &error));
	g_assert_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_CLOSED);
}

static void
say_for_session(AiInteraction *interaction, guint index, gpointer fixture)
{
	(void)index; (void)fixture;
	g_assert_true(ai_interaction_allow(interaction, AI_INTERACTION_CHOICE_ALLOW_SESSION, NULL));
}

static void
say_no(AiInteraction *interaction, guint index, gpointer fixture)
{
	(void)index; (void)fixture;
	g_assert_true(ai_interaction_deny(interaction, NULL, NULL));
}

static void
say_why_not(AiInteraction *interaction, guint index, gpointer fixture)
{
	(void)index; (void)fixture;
	g_assert_true(ai_interaction_deny(interaction, "use make instead", NULL));
}

static void
close_it(AiInteraction *interaction, guint index, gpointer fixture)
{
	(void)index; (void)fixture;
	g_assert_true(ai_interaction_cancel(interaction, NULL));
}

/* Two at once, answered in the wrong order: yes to the second only. */
static void
answer_backwards(AiInteraction *interaction, guint index, gpointer fixture)
{
	Fixture *fx = fixture;

	(void)interaction;
	if (index != 1)
		return;
	g_assert_true(ai_interaction_allow(fixture_asked(fx, 1),
		AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL));
	g_assert_true(ai_interaction_deny(fixture_asked(fx, 0), NULL, NULL));
}

static void
stop_the_turn(AiInteraction *interaction, guint index, gpointer fixture)
{
	(void)interaction; (void)index;
	g_cancellable_cancel(((Fixture *)fixture)->cancellable);
}

/* ================================================================
 * codex app-server
 * ================================================================ */

#define CODEX_OPEN \
	"read\n" \
	"send {'id':1,'result':{'userAgent':'fake/0'}}\n" \
	"read\n" \
	"read\n" \
	"send {'id':2,'result':{'thread':{'id':'thr-1'}}}\n" \
	"read\n" \
	"send {'id':3,'result':{'turn':{'id':'turn-1','status':'inProgress'}}}\n" \
	"send {'method':'turn/started','params':{'threadId':'thr-1','turn':{'id':'turn-1'}}}\n"

#define CODEX_COMMAND(id, item, command) \
	"send {'method':'item/started','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'commandExecution','id':'" item "','command':'" command "','cwd':'/tmp','status':'inProgress'}}}\n" \
	"send {'id':" id ",'method':'item/commandExecution/requestApproval','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'" item "','command':'" command "','cwd':'/tmp','reason':'it writes','startedAtMs':1}}\n"

#define CODEX_COMMAND_DONE(item) \
	"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'commandExecution','id':'" item "','command':'x','cwd':'/tmp','status':'completed','aggregatedOutput':'whole','exitCode':0}}}\n"

#define CODEX_CLOSE \
	"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'agentMessage','id':'m','text':'Done'}}}\n" \
	"send {'method':'turn/completed','params':{'threadId':'thr-1','turn':{'id':'turn-1','status':'completed'}}}\n" \
	"eof\n"

static void
test_codex_allow(void)
{
	Fixture fx;
	AiInteraction *asked;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make test") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fx.answer = say_yes;
	fx.delay_ms = 200;
	fixture_run(&fx, TRUE);

	assert_reply(&fx, "Done");
	asked = fixture_asked(&fx, 0);
	g_assert_cmpint(ai_interaction_get_kind(asked), ==, AI_INTERACTION_PERMISSION);
	g_assert_cmpstr(ai_interaction_get_command(asked), ==, "make test");
	g_assert_cmpstr(ai_interaction_get_cwd(asked), ==, "/tmp");
	g_assert_cmpstr(ai_interaction_get_detail(asked), ==, "it writes");
	g_assert_cmpstr(ai_interaction_get_source(asked), ==, "codex-cli");
	g_assert_cmpstr(ai_interaction_get_tool_use_id(asked), ==, "cmd-1");
	g_assert_null(ai_interaction_get_agent(asked));
	g_assert_cmpint(ai_interaction_get_state(asked), ==, AI_INTERACTION_ANSWERED);
	assert_heard(&fx, "{'id':77,'result':{'decision':'accept'}}");
	/* It was told to ask, and the loop ran while somebody thought. */
	assert_heard(&fx, "'approvalPolicy':'on-request'");
	g_assert_cmpuint(fx.beats, >=, 10);
	fixture_teardown(&fx);
}

static void
test_codex_session(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make test") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fx.answer = say_for_session;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'decision':'acceptForSession'");
	fixture_teardown(&fx);
}

static void
test_codex_deny(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make test") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "{'id':77,'result':{'decision':'decline'}}");
	fixture_teardown(&fx);
}

/* codex has no words for "no, because": they follow as a steer. */
static void
test_codex_feedback(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make test") "read\nread\n"
		"send {'id':4,'result':{'turnId':'turn-1'}}\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fx.answer = say_why_not;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'decision':'decline'");
	assert_heard(&fx, "'method':'turn/steer'");
	assert_heard(&fx, "use make instead");
	fixture_teardown(&fx);
}

/* Closed without an answer: codex's own word for that, which ends the turn. */
static void
test_codex_closed(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make test") "read\n"
		"send {'method':'turn/completed','params':{'threadId':'thr-1','turn':{'id':'turn-1','status':'interrupted'}}}\n"
		"eof\n");
	fx.answer = close_it;
	fixture_run(&fx, TRUE);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	assert_heard(&fx, "'decision':'cancel'");
	fixture_teardown(&fx);
}

/* Somebody listens and takes nothing: refused, as if nobody did. */
static void
test_codex_not_taken(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make test") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fx.refuse = TRUE;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'decision':'decline'");
	assert_not_heard(&fx, "'decision':'accept");
	fixture_teardown(&fx);
}

/* Nobody listens: what 0.31 wrote, to the byte. */
static void
test_codex_headless(void)
{
	Fixture fx;
	g_autofree gchar *log = NULL;
	g_autofree gchar *expected = NULL;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make test") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	expected = g_strdup_printf(
		"{\"id\":1,\"method\":\"initialize\",\"params\":{\"clientInfo\":{\"name\":\"ai-glib\",\"title\":\"ai-glib\",\"version\":\"%d.%d.%d\"}}}\n"
		"{\"method\":\"initialized\"}\n"
		"{\"id\":2,\"method\":\"thread/start\",\"params\":{\"model\":\"%s\",\"cwd\":\"%s\",\"approvalPolicy\":\"never\",\"sandbox\":\"read-only\"}}\n"
		"{\"id\":3,\"method\":\"turn/start\",\"params\":{\"input\":[{\"type\":\"text\",\"text\":\"do the thing\"}],\"effort\":\"medium\",\"threadId\":\"thr-1\"}}\n"
		"{\"id\":77,\"result\":{\"decision\":\"decline\"}}\n",
		AI_VERSION_MAJOR, AI_VERSION_MINOR, AI_VERSION_MICRO,
		AI_CODEX_CLI_DEFAULT_MODEL, fx.dir);
	log = fixture_read(&fx, "requests.log");
	g_assert_cmpstr(log, ==, expected);
	fixture_teardown(&fx);
}

static void
test_codex_two_at_once(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "rm old") CODEX_COMMAND("'b'", "cmd-2", "make")
		"read\nread\n" CODEX_COMMAND_DONE("cmd-1") CODEX_COMMAND_DONE("cmd-2") CODEX_CLOSE);
	fx.answer = answer_backwards;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_cmpuint(fx.asked->len, ==, 2);
	assert_heard(&fx, "{'id':77,'result':{'decision':'decline'}}");
	assert_heard(&fx, "{'id':'b','result':{'decision':'accept'}}");
	fixture_teardown(&fx);
}

/* A subagent's request names another thread, and is shown as its own. */
static void
test_codex_subagent(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'id':9,'method':'item/fileChange/requestApproval','params':{'threadId':'thr-child','turnId':'turn-c','itemId':'fc','startedAtMs':1}}\n"
		"read\n" CODEX_CLOSE);
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_cmpstr(ai_interaction_get_agent(fixture_asked(&fx, 0)), ==, "thr-child");
	assert_heard(&fx, "{'id':9,'result':{'decision':'decline'}}");
	fixture_teardown(&fx);
}

static void
test_codex_file_change(void)
{
	Fixture fx;
	AiInteraction *asked;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'method':'item/started','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'fileChange','id':'fc','status':'inProgress','changes':[{'path':'/p/a.c','kind':{'type':'update'},'diff':'@@ -1 +1 @@'}]}}}\n"
		"send {'id':9,'method':'item/fileChange/requestApproval','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'fc','startedAtMs':1}}\n"
		"read\n"
		"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'fileChange','id':'fc','status':'declined','changes':[]}}}\n"
		CODEX_CLOSE);
	fx.answer = say_yes;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	asked = fixture_asked(&fx, 0);
	g_assert_cmpstr(ai_interaction_get_target(asked), ==, "/p/a.c");
	g_assert_nonnull(strstr(ai_interaction_get_diff(asked), "@@ -1 +1 @@"));
	assert_heard(&fx, "'decision':'accept'");
	fixture_teardown(&fx);
}

static void
test_codex_legacy(void)
{
	Fixture fx;
	AiInteraction *asked;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'id':9,'method':'execCommandApproval','params':{'conversationId':'thr-1','callId':'c','command':['rm','a b;c'],'cwd':'/tmp','parsedCmd':[]}}\n"
		"read\n" CODEX_CLOSE);
	fx.answer = say_why_not;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	asked = fixture_asked(&fx, 0);
	g_assert_cmpstr(ai_interaction_get_command(asked), ==, "rm 'a b;c'");
	g_assert_null(ai_interaction_get_agent(asked));
	assert_heard(&fx, "'decision':{'denied':{'rejection':'use make instead'}}");
	fixture_teardown(&fx);
}

/* More access is a different thing from one command, and says what it is. */
static void
test_codex_permissions(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'id':9,'method':'item/permissions/requestApproval','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'p','cwd':'/p','permissions':{'network':{'enabled':true}},'startedAtMs':1}}\n"
		"read\n" CODEX_CLOSE);
	fx.answer = say_for_session;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_nonnull(strstr(ai_interaction_get_detail(fixture_asked(&fx, 0)), "network"));
	assert_heard(&fx, "{'permissions':{'network':{'enabled':true}},'scope':'session'}");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'id':9,'method':'item/permissions/requestApproval','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'p','cwd':'/p','permissions':{'network':{'enabled':true}},'startedAtMs':1}}\n"
		"read\n" CODEX_CLOSE);
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	assert_heard(&fx, "{'permissions':{},'scope':'turn'}");
	fixture_teardown(&fx);
}

static void
answer_codex_questions(AiInteraction *interaction, guint index, gpointer fixture)
{
	const gchar *pick[] = { "Postgres", NULL };
	const gchar *stray[] = { "Oracle", NULL };
	const gchar *secret[] = { "hunter2", NULL };
	g_autoptr(GError) error = NULL;
	gboolean flag = FALSE;

	(void)index; (void)fixture;
	g_assert_cmpint(ai_interaction_get_kind(interaction), ==, AI_INTERACTION_SECRET);
	g_assert_cmpuint(ai_interaction_get_n_questions(interaction), ==, 2);
	g_assert_cmpuint(ai_interaction_get_n_question_choices(interaction, 0), ==, 2);

	g_assert_false(ai_interaction_submit(interaction, &error));
	g_assert_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(ai_interaction_set_answer(interaction, 0, stray, &error));
	g_assert_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_INVALID);
	g_clear_error(&error);

	g_assert_true(ai_interaction_get_question(interaction, 1, NULL, NULL, NULL, NULL, &flag));
	g_assert_true(flag);
	g_assert_true(ai_interaction_set_answer(interaction, 0, pick, NULL));
	g_assert_true(ai_interaction_set_answer(interaction, 1, secret, NULL));
	g_assert_true(ai_interaction_submit(interaction, &error));
	g_assert_no_error(error);
}

static void
test_codex_questions(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'id':9,'method':'item/tool/requestUserInput','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'q','isBlocking':true,'questions':[{'id':'db','header':'DB','question':'Which?','options':[{'label':'Postgres','description':'big'},{'label':'SQLite','description':'small'}]},{'id':'pw','header':'PW','question':'Password?','isSecret':true}]}}\n"
		"read\n" CODEX_CLOSE);
	fx.answer = answer_codex_questions;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'result':{'answers':{'db':{'answers':['Postgres']},'pw':{'answers':['hunter2']}}}");
	assert_heard(&fx, "'experimentalApi':true");
	fixture_teardown(&fx);
}

/* The recording of a turn, as it is on disk. */
static gchar *
recorded(Fixture *fx, AiWireLog *log)
{
	g_autofree gchar *path = NULL;
	gchar *text = NULL;

	g_assert_true(ai_wire_log_flush(log, 5000));
	path = ai_wire_log_dup_path(log, G_OBJECT(fx->client));
	g_assert_nonnull(path);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_unlink(path);
	return text;
}

/* What somebody typed into a hidden field is in no wire log. */
static void
test_codex_secret_unrecorded(void)
{
	Fixture fx;
	g_autoptr(AiWireLog) log = NULL;
	g_autofree gchar *text = NULL;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'id':9,'method':'item/tool/requestUserInput','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'q','isBlocking':true,'questions':[{'id':'db','header':'DB','question':'Which?','options':[{'label':'Postgres','description':'big'},{'label':'SQLite','description':'small'}]},{'id':'pw','header':'PW','question':'Password?','isSecret':true}]}}\n"
		"read\n" CODEX_CLOSE);
	log = ai_wire_log_new(fx.dir);
	ai_wire_log_attach(log, G_OBJECT(fx.client));
	fx.answer = answer_codex_questions;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "hunter2");
	text = recorded(&fx, log);
	g_assert_null(strstr(text, "hunter2"));
	g_assert_nonnull(strstr(text, "an answer that is a secret"));
	fixture_teardown(&fx);
}

static void
answer_form(AiInteraction *interaction, guint index, gpointer fixture)
{
	g_autofree gchar *schema = ai_interaction_dup_schema(interaction);
	g_autoptr(GError) error = NULL;
	static const gchar * const wrong[] = {
		"not json", "[]", "{}", "{\"region\":7}", "{\"region\":\"mars\"}",
		"{\"region\":\"eu\",\"count\":\"two\"}", NULL
	};
	guint i;

	(void)index; (void)fixture;
	g_assert_cmpint(ai_interaction_get_kind(interaction), ==, AI_INTERACTION_ELICITATION);
	g_assert_nonnull(strstr(schema, "region"));
	for (i = 0; wrong[i] != NULL; i++)
	{
		g_assert_false(ai_interaction_submit_form(interaction, wrong[i], &error));
		g_assert_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_INVALID);
		g_clear_error(&error);
	}
	g_assert_true(ai_interaction_submit_form(interaction,
		"{\"region\":\"eu\",\"count\":2}", &error));
	g_assert_no_error(error);
}

#define CODEX_FORM \
	"send {'id':9,'method':'mcpServer/elicitation/request','params':{'threadId':'thr-1','turnId':'turn-1','serverName':'cloud','mode':'form','message':'Where?','requestedSchema':{'type':'object','properties':{'region':{'type':'string','enum':['eu','us']},'count':{'type':'integer'}},'required':['region']}}}\n"

static void
test_codex_elicitation(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX, CODEX_OPEN CODEX_FORM "read\n" CODEX_CLOSE);
	fx.answer = answer_form;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "{'action':'accept','content':{'region':'eu','count':2}}");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CODEX, CODEX_OPEN CODEX_FORM "read\n" CODEX_CLOSE);
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	assert_heard(&fx, "{'action':'decline'}");
	fixture_teardown(&fx);
}

/* Requests that make no sense are refused, and the turn goes on. */
static void
test_codex_malformed(void)
{
	static const gchar * const requests[] = {
		"'item/tool/requestUserInput','params':{'questions':[{'question':'no id'}]}",
		"'item/tool/requestUserInput','params':{'questions':'x'}",
		"'item/permissions/requestApproval','params':{'permissions':7}",
		"'mcpServer/elicitation/request','params':{'mode':'openai/userVerification'}",
		"'mcpServer/elicitation/request','params':{'mode':'url'}",
		"'item/commandExecution/requestApproval','params':null",
		"'item/commandExecution/requestApproval','params':[1]",
		"'no/such/method','params':{}",
		NULL
	};
	guint i;

	for (i = 0; requests[i] != NULL; i++)
	{
		Fixture fx;
		g_autofree gchar *script = g_strconcat(CODEX_OPEN,
			"send {'id':9,'method':", requests[i], "}\nread\n", CODEX_CLOSE, NULL);

		fixture_setup(&fx, ENGINE_CODEX, script);
		fx.answer = say_yes;
		fixture_run(&fx, TRUE);
		assert_reply(&fx, "Done");
		g_assert_cmpuint(fx.asked->len, ==, 0);
		assert_heard(&fx, "{'id':9,");
		assert_not_heard(&fx, "accept");
		fixture_teardown(&fx);
	}
}

/* codex says somebody else answered: the question comes down unanswered. */
static void
test_codex_resolved_elsewhere(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make")
		"send {'method':'serverRequest/resolved','params':{'threadId':'thr-1','requestId':77}}\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_cmpint(ai_interaction_get_state(fixture_asked(&fx, 0)), ==, AI_INTERACTION_WITHDRAWN);
	assert_not_heard(&fx, "{'id':77");
	fixture_teardown(&fx);
}

/* The turn ends with the question open: codex hears "cancel", nobody else. */
static void
test_codex_turn_ends(void)
{
	Fixture fx;
	g_autoptr(GError) error = NULL;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make") CODEX_COMMAND_DONE("cmd-1")
		"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'agentMessage','id':'m','text':'Done'}}}\n"
		"send {'method':'turn/completed','params':{'threadId':'thr-1','turn':{'id':'turn-1','status':'completed'}}}\n"
		"read\neof\n");
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "{'id':77,'result':{'decision':'cancel'}}");
	g_assert_false(ai_interaction_allow(fixture_asked(&fx, 0),
		AI_INTERACTION_CHOICE_ALLOW_ONCE, &error));
	g_assert_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_CLOSED);
	fixture_teardown(&fx);
}

static void
test_codex_dies_waiting(void)
{
	Fixture fx;
	g_autoptr(GError) error = NULL;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make") "exit 4\n");
	fixture_run(&fx, TRUE);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_cmpint(ai_interaction_get_state(fixture_asked(&fx, 0)), ==, AI_INTERACTION_WITHDRAWN);
	g_assert_false(ai_interaction_allow(fixture_asked(&fx, 0),
		AI_INTERACTION_CHOICE_ALLOW_ONCE, &error));
	g_assert_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_CLOSED);
	fixture_teardown(&fx);
}

static void
test_codex_cancel_waiting(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make") "read\neof\n");
	fx.answer = stop_the_turn;
	fixture_run(&fx, TRUE);
	g_assert_error(fx.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_cmpint(ai_interaction_get_state(fixture_asked(&fx, 0)), ==, AI_INTERACTION_WITHDRAWN);
	assert_not_heard(&fx, "accept");
	fixture_teardown(&fx);
}

/* The process deadline measures the CLI, not the person. */
static void
test_codex_deadline_waits(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	ai_cli_client_set_process_timeout_ms(fx.client, 1500);
	fx.answer = say_yes;
	fx.delay_ms = 2500;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	fixture_teardown(&fx);

	/* And it runs again once they have answered. */
	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make") "read\nsleep 10\n");
	ai_cli_client_set_process_timeout_ms(fx.client, 1500);
	fx.answer = say_yes;
	fixture_run(&fx, TRUE);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_TIMEOUT);
	fixture_teardown(&fx);
}

/* A handler that runs a loop of its own, as an approval dialog does. */
typedef struct
{
	GMainLoop     *loop;
	AiInteraction *interaction;
} Dialog;

static gboolean
on_dialog(gpointer user_data)
{
	Dialog *dialog = user_data;

	ai_interaction_allow(dialog->interaction, AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL);
	g_main_loop_quit(dialog->loop);
	return G_SOURCE_REMOVE;
}

static gboolean
on_interaction_dialog(AiInteractive *source, AiInteraction *interaction, gpointer user_data)
{
	Dialog dialog;

	(void)source; (void)user_data;
	dialog.loop = g_main_loop_new(NULL, FALSE);
	dialog.interaction = interaction;
	g_timeout_add(300, on_dialog, &dialog);
	g_main_loop_run(dialog.loop);
	/* Long enough for the whole rest of the turn to happen in here. */
	g_timeout_add(300, on_dialog, &dialog);
	g_main_loop_run(dialog.loop);
	g_main_loop_unref(dialog.loop);
	return TRUE;
}

static void
test_codex_nested_loop(void)
{
	Fixture fx;
	gulong handler;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	handler = g_signal_connect(fx.client, "interaction",
	                           G_CALLBACK(on_interaction_dialog), &fx);
	fixture_start(&fx);
	iterate_until(&fx.done);
	g_signal_handler_disconnect(fx.client, handler);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'decision':'accept'");
	fixture_teardown(&fx);
}

/* Answered from another thread than the one the turn runs on. */
static gpointer
answer_thread(gpointer data)
{
	g_assert_true(ai_interaction_allow(data, AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL));
	g_object_unref(data);
	return NULL;
}

static void
answer_elsewhere(AiInteraction *interaction, guint index, gpointer fixture)
{
	GThread *thread;

	(void)index; (void)fixture;
	thread = g_thread_new("answer", answer_thread, g_object_ref(interaction));
	g_thread_join(thread);
}

static void
test_codex_other_thread(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "make") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fx.answer = answer_elsewhere;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'decision':'accept'");
	fixture_teardown(&fx);
}

/* What a command prints while it runs, and the plan codex keeps. */
static void
test_codex_live_and_plan(void)
{
	Fixture fx;
	const gchar *step = NULL;
	AiPlanStepStatus status = AI_PLAN_STEP_PENDING;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'method':'item/started','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'commandExecution','id':'c','command':'make','cwd':'/tmp','status':'inProgress'}}}\n"
		"send {'method':'item/commandExecution/outputDelta','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'c','delta':'one\\n'}}\n"
		"send {'method':'item/commandExecution/outputDelta','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'c','delta':'two\\n'}}\n"
		"send {'method':'item/commandExecution/outputDelta','params':{'threadId':'thr-1','turnId':'turn-1','delta':7}}\n"
		CODEX_COMMAND_DONE("c")
		"send {'method':'turn/plan/updated','params':{'threadId':'thr-1','turnId':'turn-1','plan':[{'step':'read','status':'completed'},{'step':'write','status':'inProgress'},7]}}\n"
		CODEX_CLOSE);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	g_assert_cmpstr(fx.output->str, ==, "one\ntwo\n");
	g_assert_cmpstr(fx.events->str, ==, "soofpt");
	g_assert_cmpuint(ai_plan_get_n_steps(fx.plan), ==, 2);
	g_assert_false(ai_plan_get_proposal(fx.plan));
	g_assert_true(ai_plan_get_step(fx.plan, 1, &step, &status));
	g_assert_cmpstr(step, ==, "write");
	g_assert_cmpint(status, ==, AI_PLAN_STEP_IN_PROGRESS);
	fixture_teardown(&fx);
}

static void
test_codex_plan_mode(void)
{
	Fixture fx;
	g_autofree gchar *reason = NULL;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN
		"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'plan','id':'pl','text':'# Plan'}}}\n"
		"send {'method':'turn/completed','params':{'threadId':'thr-1','turn':{'id':'turn-1','status':'completed'}}}\n"
		"eof\n");
	g_assert_cmpint(ai_cli_client_set_access_mode(fx.client, AI_PERMISSION_MODE_PLAN, &reason),
	                ==, AI_PERMISSION_MODE_PLAN);
	g_assert_null(reason);
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "# Plan");
	g_assert_true(ai_plan_get_proposal(fx.plan));
	assert_heard(&fx, "'collaborationMode':{'mode':'plan'");
	assert_heard(&fx, "'approvalPolicy':'never'");
	assert_heard(&fx, "'sandbox':'read-only'");
	fixture_teardown(&fx);
}

/* ================================================================
 * Keeping app-server between turns
 * ================================================================ */

#define CODEX_KEPT_TURN \
	"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'agentMessage','id':'m','text':'Done'}}}\n" \
	"send {'method':'turn/completed','params':{'threadId':'thr-1','turn':{'id':'turn-1','status':'completed'}}}\n"

static void
test_codex_kept(void)
{
	Fixture fx;
	g_autoptr(AiWireLog) wire = NULL;
	g_autofree gchar *record = NULL;
	g_autofree gchar *log = NULL;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_KEPT_TURN
		/* Said between the turns: nobody's answer. */
		"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'old','item':{'type':'agentMessage','id':'x','text':'STALE'}}}\n"
		"read\n"
		"send {'id':0,'result':{'data':['thr-0','thr-1']}}\n"
		"read\n"
		"send {'id':3,'result':{'turn':{'id':'turn-2'}}}\n"
		"send {'method':'item/completed','params':{'threadId':'thr-1','turnId':'turn-2','item':{'type':'agentMessage','id':'n','text':'Again'}}}\n"
		"send {'method':'turn/completed','params':{'threadId':'thr-1','turn':{'id':'turn-2','status':'completed'}}}\n"
		"eof\n");
	g_object_set(fx.client, "keep-process", TRUE, NULL);
	wire = ai_wire_log_new(fx.dir);
	ai_wire_log_attach(wire, G_OBJECT(fx.client));
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Again");
	/* One recording holds both turns, each way. */
	record = recorded(&fx, wire);
	g_assert_nonnull(strstr(record, "thread/loaded/list"));
	g_assert_nonnull(strstr(record, "Again"));
	log = fixture_read(&fx, "requests.log");
	/* One handshake, two turns. */
	g_assert_nonnull(strstr(log, "thread/loaded/list"));
	g_assert_null(strstr(strstr(log, "\"initialize\"") + 1, "\"initialize\""));
	fixture_teardown(&fx);
}

/* It died while nobody was using it: a new one, and nothing said twice. */
static void
test_codex_kept_died(void)
{
	Fixture fx;
	g_autofree gchar *log = NULL;

	fixture_setup(&fx, ENGINE_CODEX, CODEX_OPEN CODEX_KEPT_TURN "read\nexit 3\n");
	g_object_set(fx.client, "keep-process", TRUE, NULL);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	fixture_script(&fx, CODEX_OPEN CODEX_KEPT_TURN "eof\n");
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	log = fixture_read(&fx, "requests.log");
	g_assert_nonnull(strstr(log, "thread/resume"));
	fixture_teardown(&fx);
}

/* Another sandbox is another process, and a failed turn keeps none. */
static void
test_codex_kept_not(void)
{
	Fixture fx;
	g_autofree gchar *log = NULL;

	fixture_setup(&fx, ENGINE_CODEX, CODEX_OPEN CODEX_KEPT_TURN "eof\n");
	g_object_set(fx.client, "keep-process", TRUE, NULL);
	fixture_run(&fx, FALSE);
	ai_cli_client_set_access_mode(fx.client, AI_PERMISSION_MODE_ACCEPT_EDITS, NULL);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	log = fixture_read(&fx, "requests.log");
	g_assert_null(strstr(log, "thread/loaded/list"));
	g_assert_nonnull(strstr(log, "workspace-write"));
	fixture_teardown(&fx);
}

/* ================================================================
 * claude
 * ================================================================ */

#define CLAUDE_OPEN \
	"read\n" \
	"send {'type':'system','subtype':'init','session_id':'11111111-2222-3333-4444-555555555555'}\n" \
	"echo\n"

#define CLAUDE_CLOSE \
	"send {'type':'assistant','message':{'role':'assistant','content':[{'type':'text','text':'Done'}]}}\n" \
	"send {'type':'result','subtype':'success','is_error':false,'result':'Done','session_id':'11111111-2222-3333-4444-555555555555'}\n" \
	"eof\n"

#define CLAUDE_BASH(id, command) \
	"send {'type':'control_request','request_id':'" id "','request':{'subtype':'can_use_tool','tool_name':'Bash','input':{'command':'" command "','timeout':5},'tool_use_id':'t1','decision_reason':'it writes'}}\n"

static void
test_claude_allow(void)
{
	Fixture fx;
	AiInteraction *asked;
	g_autofree gchar *argv = NULL;

	fixture_setup(&fx, ENGINE_CLAUDE,
		CLAUDE_OPEN CLAUDE_BASH("r1", "make test") "read\n" CLAUDE_CLOSE);
	fx.answer = say_yes;
	fx.delay_ms = 200;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	asked = fixture_asked(&fx, 0);
	g_assert_cmpstr(ai_interaction_get_command(asked), ==, "make test");
	g_assert_cmpstr(ai_interaction_get_tool(asked), ==, "Bash");
	g_assert_cmpstr(ai_interaction_get_source(asked), ==, "claude-code");
	g_assert_cmpstr(ai_interaction_get_cwd(asked), ==, fx.dir);
	g_assert_cmpuint(fx.beats, >=, 10);
	assert_heard(&fx, "{'type':'control_response','response':{'subtype':'success','request_id':'r1','response':{'behavior':'allow','updatedInput':{'command':'make test','timeout':5}}}}");
	argv = fixture_read(&fx, "argv.log");
	g_assert_nonnull(strstr(argv, "--permission-prompt-tool stdio"));
	g_assert_nonnull(strstr(argv, "--input-format stream-json"));
	fixture_teardown(&fx);
}

static void
test_claude_deny(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CLAUDE,
		CLAUDE_OPEN CLAUDE_BASH("r1", "make") "read\n" CLAUDE_CLOSE);
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	assert_heard(&fx, "'behavior':'deny','message':'The user refused this use of Bash.'}");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CLAUDE,
		CLAUDE_OPEN CLAUDE_BASH("r1", "make") "read\n" CLAUDE_CLOSE);
	fx.answer = say_why_not;
	fixture_run(&fx, TRUE);
	assert_heard(&fx, "'behavior':'deny','message':'use make instead'}");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CLAUDE,
		CLAUDE_OPEN CLAUDE_BASH("r1", "make") "read\n" CLAUDE_CLOSE);
	fx.answer = close_it;
	fixture_run(&fx, TRUE);
	assert_heard(&fx, "'interrupt':true");
	assert_not_heard(&fx, "'behavior':'allow'");
	fixture_teardown(&fx);
}

/* Nobody listens: no flag, no open stdin. */
static void
test_claude_headless(void)
{
	Fixture fx;
	g_autofree gchar *argv = NULL;

	fixture_setup(&fx, ENGINE_CLAUDE,
		"read\nsend {'type':'system','subtype':'init','session_id':'11111111-2222-3333-4444-555555555555'}\n"
		CLAUDE_CLOSE);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	argv = fixture_read(&fx, "argv.log");
	g_assert_null(strstr(argv, "permission-prompt"));
	g_assert_null(strstr(argv, "--input-format"));
	fixture_teardown(&fx);

	/* Nor when everything is allowed anyway. */
	fixture_setup(&fx, ENGINE_CLAUDE,
		"read\nsend {'type':'system','subtype':'init','session_id':'11111111-2222-3333-4444-555555555555'}\n"
		CLAUDE_CLOSE);
	ai_cli_client_set_access_mode(fx.client, AI_PERMISSION_MODE_FULL_ACCESS, NULL);
	g_assert_false(ai_interactive_can_ask(AI_INTERACTIVE(fx.client), AI_INTERACTION_PERMISSION));
	fixture_run(&fx, TRUE);
	g_free(argv);
	argv = fixture_read(&fx, "argv.log");
	g_assert_null(strstr(argv, "permission-prompt"));
	g_assert_nonnull(strstr(argv, "--dangerously-skip-permissions"));
	fixture_teardown(&fx);
}

static void
answer_claude_questions(AiInteraction *interaction, guint index, gpointer fixture)
{
	const gchar *several[] = { "Intro", "my own", NULL };
	const gchar *two[] = { "Short", "Long", NULL };
	const gchar *one[] = { "Short", NULL };
	gboolean multiple = FALSE;
	gboolean free_text = FALSE;

	(void)index; (void)fixture;
	g_assert_cmpint(ai_interaction_get_kind(interaction), ==, AI_INTERACTION_QUESTION);
	g_assert_true(ai_interaction_get_question(interaction, 1, NULL, NULL, &multiple, &free_text, NULL));
	g_assert_true(multiple);
	g_assert_true(free_text);
	g_assert_false(ai_interaction_set_answer(interaction, 0, two, NULL));
	g_assert_true(ai_interaction_set_answer(interaction, 0, one, NULL));
	g_assert_true(ai_interaction_set_answer(interaction, 1, several, NULL));
	g_assert_true(ai_interaction_submit(interaction, NULL));
}

static void
test_claude_questions(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CLAUDE,
		CLAUDE_OPEN
		"send {'type':'control_request','request_id':'q','request':{'subtype':'can_use_tool','tool_name':'AskUserQuestion','tool_use_id':'t2','input':{'questions':[{'question':'How long?','header':'Len','multiSelect':false,'options':[{'label':'Short','description':'a'},{'label':'Long','description':'b'}]},{'question':'Which parts?','header':'Parts','multiSelect':true,'options':[{'label':'Intro','description':''}]}]}}}\n"
		"read\n" CLAUDE_CLOSE);
	fx.answer = answer_claude_questions;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'answers':{'How long?':'Short','Which parts?':'Intro, my own'}");
	assert_heard(&fx, "'updatedInput':{'questions':[{'question':'How long?'");
	fixture_teardown(&fx);
}

#define CLAUDE_PLAN \
	"send {'type':'control_request','request_id':'p','request':{'subtype':'can_use_tool','tool_name':'ExitPlanMode','tool_use_id':'t3','input':{'plan':'# Do it'}}}\n"

static void
test_claude_plan(void)
{
	Fixture fx;
	AiInteraction *asked;

	fixture_setup(&fx, ENGINE_CLAUDE, CLAUDE_OPEN CLAUDE_PLAN "read\n" CLAUDE_CLOSE);
	fx.answer = say_yes;
	fixture_run(&fx, TRUE);
	asked = fixture_asked(&fx, 0);
	g_assert_cmpint(ai_interaction_get_kind(asked), ==, AI_INTERACTION_PLAN);
	g_assert_cmpstr(ai_plan_get_text(ai_interaction_get_plan(asked)), ==, "# Do it");
	g_assert_cmpstr(ai_plan_get_text(fx.plan), ==, "# Do it");
	assert_heard(&fx, "'updatedPermissions':[{'type':'setMode','mode':'default','destination':'session'}]");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CLAUDE, CLAUDE_OPEN CLAUDE_PLAN "read\n" CLAUDE_CLOSE);
	fx.answer = say_for_session;
	fixture_run(&fx, TRUE);
	assert_heard(&fx, "'mode':'acceptEdits'");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CLAUDE, CLAUDE_OPEN CLAUDE_PLAN "read\n" CLAUDE_CLOSE);
	fx.answer = say_why_not;
	fixture_run(&fx, TRUE);
	assert_heard(&fx, "'behavior':'deny','message':'use make instead'");
	assert_not_heard(&fx, "setMode");
	fixture_teardown(&fx);
}

/* Taken back by claude, two at once, a subagent's, and nonsense. */
static void
test_claude_odd_requests(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CLAUDE,
		CLAUDE_OPEN CLAUDE_BASH("r1", "make")
		"send {'type':'control_cancel_request','request_id':'r1'}\n" CLAUDE_CLOSE);
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_cmpint(ai_interaction_get_state(fixture_asked(&fx, 0)), ==, AI_INTERACTION_WITHDRAWN);
	assert_not_heard(&fx, "control_response");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CLAUDE,
		CLAUDE_OPEN CLAUDE_BASH("r1", "rm x")
		"send {'type':'control_request','request_id':'r2','request':{'subtype':'can_use_tool','tool_name':'Edit','agent_id':'helper','input':{'file_path':'/p/a.c','old_string':'a','new_string':'b'},'tool_use_id':'t9'}}\n"
		"read\nread\n" CLAUDE_CLOSE);
	fx.answer = answer_backwards;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_cmpstr(ai_interaction_get_agent(fixture_asked(&fx, 1)), ==, "helper");
	g_assert_cmpstr(ai_interaction_get_target(fixture_asked(&fx, 1)), ==, "/p/a.c");
	g_assert_cmpstr(ai_interaction_get_diff(fixture_asked(&fx, 1)), ==, "-a\n+b\n");
	assert_heard(&fx, "'request_id':'r2','response':{'behavior':'allow'");
	assert_heard(&fx, "'request_id':'r1','response':{'behavior':'deny'");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CLAUDE,
		CLAUDE_OPEN
		"send {'type':'control_request','request':{'subtype':'can_use_tool'}}\n"
		"send {'type':'control_request','request_id':'x1','request':7}\n"
		"send {'type':'control_request','request_id':'x2','request':{'subtype':'can_use_tool','tool_name':'Bash','input':'rm'}}\n"
		"send {'type':'control_request','request_id':'x3','request':{'subtype':'can_use_tool','tool_name':'AskUserQuestion','input':{'questions':[]}}}\n"
		"send {'type':'control_request','request_id':'x4','request':{'subtype':'hook_callback'}}\n"
		"read\nread\nread\nread\n" CLAUDE_CLOSE);
	fx.answer = say_yes;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_cmpuint(fx.asked->len, ==, 0);
	assert_heard(&fx, "{'subtype':'error','request_id':'x1'");
	assert_heard(&fx, "{'subtype':'error','request_id':'x2'");
	assert_heard(&fx, "{'subtype':'error','request_id':'x3'");
	assert_heard(&fx, "{'subtype':'error','request_id':'x4'");
	fixture_teardown(&fx);
}

static void
test_claude_dies_and_cancel(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CLAUDE, CLAUDE_OPEN CLAUDE_BASH("r1", "make") "exit 4\n");
	fixture_run(&fx, TRUE);
	g_assert_nonnull(fx.error);
	g_assert_false(ai_interaction_allow(fixture_asked(&fx, 0),
		AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL));
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_CLAUDE, CLAUDE_OPEN CLAUDE_BASH("r1", "make") "read\neof\n");
	fx.answer = stop_the_turn;
	fixture_run(&fx, TRUE);
	g_assert_error(fx.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	assert_not_heard(&fx, "allow");
	fixture_teardown(&fx);
}

/* ================================================================
 * ACP
 * ================================================================ */

#define ACP_UPDATE(update) \
	"send {'jsonrpc':'2.0','method':'session/update','params':{'sessionId':'s-1','update':" update "}}\n"

#define ACP_OPEN_WITH(session) \
	"read\n" \
	"send {'jsonrpc':'2.0','id':1,'result':{'protocolVersion':1,'agentCapabilities':{'loadSession':true},'authMethods':[{'id':'web','name':'In a browser'},{'id':'tty','name':'Terminal','type':'terminal'}]}}\n" \
	"read\n" \
	"send {'jsonrpc':'2.0','id':2,'result':{'sessionId':'s-1'" session "}}\n"

#define ACP_OPEN ACP_OPEN_WITH("") "read\n"

#define ACP_CLOSE \
	ACP_UPDATE("{'sessionUpdate':'agent_message_chunk','content':{'type':'text','text':'Done'}}") \
	"send {'jsonrpc':'2.0','id':3,'result':{'stopReason':'end_turn'}}\n" \
	"eof\n"

#define ACP_PERMISSION(id) \
	"send {'jsonrpc':'2.0','id':" id ",'method':'session/request_permission','params':{'sessionId':'s-1','toolCall':{'toolCallId':'t1','title':'make test','kind':'execute','rawInput':{'command':'make test'}},'options':[{'optionId':'never','name':'Never','kind':'reject_always'},{'optionId':'yes-a','name':'Always make test','kind':'allow_always'},{'optionId':'yes-1','name':'Yes','kind':'allow_once'},{'optionId':'no-1','name':'No','kind':'reject_once'}]}}\n"

static void
say_always(AiInteraction *interaction, guint index, gpointer fixture)
{
	(void)index; (void)fixture;
	g_assert_true(ai_interaction_allow(interaction, AI_INTERACTION_CHOICE_ALLOW_ALWAYS, NULL));
}

static void
test_acp_permission(void)
{
	static const struct
	{
		Answer       answer;
		const gchar *heard;
	} cases[] = {
		{ say_yes, "{'outcome':'selected','optionId':'yes-1'}" },
		{ say_always, "{'outcome':'selected','optionId':'yes-a'}" },
		{ say_no, "{'outcome':'selected','optionId':'no-1'}" },
		{ close_it, "{'outcome':{'outcome':'cancelled'}}" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		Fixture fx;
		AiInteraction *asked;

		fixture_setup(&fx, ENGINE_ACP, ACP_OPEN ACP_PERMISSION("50") "read\n" ACP_CLOSE);
		fx.answer = cases[i].answer;
		fx.delay_ms = 120;
		fixture_run(&fx, TRUE);
		assert_reply(&fx, "Done");
		asked = fixture_asked(&fx, 0);
		g_assert_cmpstr(ai_interaction_get_command(asked), ==, "make test");
		g_assert_cmpstr(ai_interaction_get_source(asked), ==, "acp");
		g_assert_false(ai_interaction_has_option(asked, AI_INTERACTION_CHOICE_ALLOW_SESSION));
		g_assert_cmpuint(fx.beats, >=, 5);
		assert_heard(&fx, cases[i].heard);
		assert_heard(&fx, "'elicitation':{'form':{},'url':{}}");
		/* A terminal is still never offered, whoever listens. */
		assert_heard(&fx, "'terminal':false");
		fixture_teardown(&fx);
	}
}

static void
test_acp_cancel_waiting(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_ACP,
		ACP_OPEN ACP_PERMISSION("50") "read\nread\n"
		"send {'jsonrpc':'2.0','id':3,'result':{'stopReason':'cancelled'}}\neof\n");
	fx.answer = stop_the_turn;
	fixture_run(&fx, TRUE);
	g_assert_error(fx.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	assert_heard(&fx, "session/cancel");
	assert_heard(&fx, "{'outcome':{'outcome':'cancelled'}}");
	g_assert_cmpint(ai_interaction_get_state(fixture_asked(&fx, 0)), ==, AI_INTERACTION_WITHDRAWN);
	fixture_teardown(&fx);

	/* Cancelled by the agent: still answered. */
	fixture_setup(&fx, ENGINE_ACP,
		ACP_OPEN ACP_PERMISSION("50")
		"send {'jsonrpc':'2.0','method':'$/cancel_request','params':{'requestId':50}}\nread\n" ACP_CLOSE);
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'id':50,'result':{'outcome':{'outcome':'cancelled'}}");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_ACP, ACP_OPEN ACP_PERMISSION("50") "exit 2\n");
	fixture_run(&fx, TRUE);
	g_assert_nonnull(fx.error);
	g_assert_false(ai_interaction_allow(fixture_asked(&fx, 0),
		AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL));
	fixture_teardown(&fx);
}

static void
test_acp_elicitation(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_ACP, ACP_OPEN
		"send {'jsonrpc':'2.0','id':51,'method':'elicitation/create','params':{'sessionId':'s-1','mode':'form','message':'Where?','requestedSchema':{'type':'object','properties':{'region':{'type':'string','enum':['eu']},'count':{'type':'integer'}},'required':['region']}}}\n"
		"read\n" ACP_CLOSE);
	fx.answer = answer_form;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "{'action':'accept','content':{'region':'eu','count':2}}");
	fixture_teardown(&fx);

	/* Nobody there: not advertised, and not served. */
	fixture_setup(&fx, ENGINE_ACP, ACP_OPEN
		"send {'jsonrpc':'2.0','id':51,'method':'elicitation/create','params':{'mode':'url','url':'https://x'}}\n"
		"read\n" ACP_CLOSE);
	fixture_run(&fx, FALSE);
	assert_heard(&fx, "-32601");
	assert_not_heard(&fx, "'elicitation'");
	fixture_teardown(&fx);
}

static void
test_acp_plan_and_live(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_ACP, ACP_OPEN
		ACP_UPDATE("{'sessionUpdate':'plan','entries':[{'content':'look','status':'completed'},{'content':'do','status':'in_progress'}]}")
		ACP_UPDATE("{'sessionUpdate':'tool_call','toolCallId':'t1','title':'make','kind':'execute','status':'in_progress'}")
		ACP_UPDATE("{'sessionUpdate':'tool_call_update','toolCallId':'t1','content':[{'type':'content','content':{'type':'text','text':'one'}}]}")
		ACP_UPDATE("{'sessionUpdate':'tool_call_update','toolCallId':'t1','content':[{'type':'content','content':{'type':'text','text':'one two'}}]}")
		ACP_UPDATE("{'sessionUpdate':'tool_call_update','toolCallId':'t1','status':'completed'}")
		ACP_CLOSE);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	g_assert_cmpstr(fx.output->str, ==, "one two");
	g_assert_cmpstr(fx.events->str, ==, "psooft");
	g_assert_cmpuint(ai_plan_get_n_steps(fx.plan), ==, 2);
	fixture_teardown(&fx);

	/* A plan to be approved is a switch_mode call. */
	fixture_setup(&fx, ENGINE_ACP, ACP_OPEN
		"send {'jsonrpc':'2.0','id':52,'method':'session/request_permission','params':{'sessionId':'s-1','toolCall':{'toolCallId':'sw','title':'Ready','kind':'switch_mode','content':[{'type':'content','content':{'type':'text','text':'# Plan'}}]},'options':[{'optionId':'code','name':'Yes','kind':'allow_once'}]}}\n"
		"read\n" ACP_CLOSE);
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	g_assert_cmpint(ai_interaction_get_kind(fixture_asked(&fx, 0)), ==, AI_INTERACTION_PLAN);
	g_assert_cmpstr(ai_plan_get_text(ai_interaction_get_plan(fixture_asked(&fx, 0))), ==, "# Plan");
	assert_heard(&fx, "'cancelled'");
	fixture_teardown(&fx);
}

#define ACP_SETTINGS \
	",'modes':{'currentModeId':'ask','availableModes':[{'id':'ask','name':'Ask'},{'id':'plan','name':'Plan'}]}" \
	",'configOptions':[{'id':'model','category':'model','type':'select','currentValue':'a','options':[{'value':'a'},{'group':'g','options':[{'value':'b'}]}]},{'id':'fast','type':'boolean','currentValue':false}]"

static void
test_acp_settings(void)
{
	Fixture fx;
	g_autofree gchar *offered = NULL;

	fixture_setup(&fx, ENGINE_ACP,
		ACP_OPEN_WITH(ACP_SETTINGS)
		"read\nsend {'jsonrpc':'2.0','id':10,'result':{}}\n"
		"read\nsend {'jsonrpc':'2.0','id':11,'result':{}}\n"
		"read\nsend {'jsonrpc':'2.0','id':12,'result':{}}\n"
		"read\n" ACP_CLOSE);
	ai_cli_client_set_model(fx.client, "b");
	g_object_set(fx.client, "session-mode", "plan", "config-options", "fast=true", NULL);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'method':'session/set_mode','params':{'sessionId':'s-1','modeId':'plan'}");
	assert_heard(&fx, "'configId':'model','value':'b'");
	assert_heard(&fx, "'configId':'fast','type':'boolean','value':true");
	offered = ai_acp_client_dup_session_settings(AI_ACP_CLIENT(fx.client));
	g_assert_nonnull(strstr(offered, "availableModes"));
	g_assert_nonnull(strstr(offered, "In a browser"));
	fixture_teardown(&fx);

	/* A mode it does not have: no prompt leaves. */
	fixture_setup(&fx, ENGINE_ACP, ACP_OPEN_WITH(ACP_SETTINGS) "eof\n");
	g_object_set(fx.client, "session-mode", "careful", NULL);
	fixture_run(&fx, FALSE);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	assert_not_heard(&fx, "session/prompt");
	fixture_teardown(&fx);
}

static void
pick_first(AiInteraction *interaction, guint index, gpointer fixture)
{
	const gchar *label = NULL;
	const gchar *values[2] = { NULL, NULL };

	(void)index; (void)fixture;
	/* The terminal one is not ours to run. */
	g_assert_cmpuint(ai_interaction_get_n_question_choices(interaction, 0), ==, 1);
	g_assert_true(ai_interaction_get_question_choice(interaction, 0, 0, &label, NULL));
	values[0] = label;
	g_assert_true(ai_interaction_set_answer(interaction, 0, values, NULL));
	g_assert_true(ai_interaction_submit(interaction, NULL));
}

#define ACP_SIGNED_OUT \
	"read\n" \
	"send {'jsonrpc':'2.0','id':1,'result':{'protocolVersion':1,'authMethods':[{'id':'tty','name':'Terminal','type':'terminal'},{'id':'web','name':'In a browser'}]}}\n" \
	"read\n" \
	"send {'jsonrpc':'2.0','id':2,'error':{'code':-32000,'message':'Authentication required'}}\n"

#define ACP_SIGNED_IN \
	"read\nsend {'jsonrpc':'2.0','id':5,'result':{}}\n" \
	"read\nsend {'jsonrpc':'2.0','id':2,'result':{'sessionId':'s-1'}}\nread\n" ACP_CLOSE

static void
test_acp_sign_in(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_ACP, ACP_SIGNED_OUT ACP_SIGNED_IN);
	fx.answer = pick_first;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'method':'authenticate','params':{'methodId':'web'}");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_ACP, ACP_SIGNED_OUT ACP_SIGNED_IN);
	g_object_set(fx.client, "auth-method", "web", NULL);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	fixture_teardown(&fx);

	/* One that is a program for a terminal: the agent is told that there is
	 * one, and its command is ours with the method's words. */
	fixture_setup(&fx, ENGINE_ACP,
		"read\n"
		"send {'jsonrpc':'2.0','id':1,'result':{'protocolVersion':1,'authMethods':[{'id':'web','name':'In a browser'},"
		"{'id':'bad','name':'Bad','type':'terminal','env':{'A B':'x'}},"
		"{'id':'tty','name':'Terminal','description':'Asks for a code','type':'terminal','args':['--login','a b'],'env':{'MODE':'login'}}]}}\n"
		"read\n"
		"send {'jsonrpc':'2.0','id':2,'error':{'code':-32000,'message':'Authentication required'}}\n" "eof\n");
	g_object_set(fx.client, "terminal-sign-in", TRUE, NULL);
	ai_cli_client_set_env(AI_CLI_CLIENT(fx.client), "MODE", "acp");
	fixture_run(&fx, FALSE);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
	assert_heard(&fx, "'auth':{'terminal':true}");
	assert_not_heard(&fx, "authenticate");
	{
		g_auto(GStrv) argv = NULL;
		g_auto(GStrv) env = NULL;
		g_auto(GStrv) program = ai_acp_client_dup_argv(AI_ACP_CLIENT(fx.client), NULL);
		g_autofree gchar *name = NULL;
		g_autofree gchar *about = NULL;
		guint n = g_strv_length(program);

		g_assert_true(ai_acp_client_get_terminal_sign_in(AI_ACP_CLIENT(fx.client), 0, &name, &about, &argv, &env));
		g_assert_cmpstr(name, ==, "Terminal");
		g_assert_cmpstr(about, ==, "Asks for a code");
		g_assert_cmpuint(g_strv_length(argv), ==, n + 2);
		g_assert_cmpstr(argv[0], ==, program[0]);
		g_assert_cmpstr(argv[n + 1], ==, "a b");
		g_assert_true(g_strv_contains((const gchar * const *)env, "MODE=login"));
		g_assert_false(g_strv_contains((const gchar * const *)env, "MODE=acp"));
		g_assert_false(ai_acp_client_get_terminal_sign_in(AI_ACP_CLIENT(fx.client), 1, NULL, NULL, NULL, NULL));
	}
	fixture_teardown(&fx);

	/* Declined, or nobody there: signed out, and nothing was tried. */
	fixture_setup(&fx, ENGINE_ACP, ACP_SIGNED_OUT "eof\n");
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
	assert_not_heard(&fx, "authenticate");
	fixture_teardown(&fx);

	fixture_setup(&fx, ENGINE_ACP, ACP_SIGNED_OUT "eof\n");
	fixture_run(&fx, FALSE);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
	assert_not_heard(&fx, "authenticate");
	fixture_teardown(&fx);
}

static void
test_acp_kept(void)
{
	Fixture fx;
	g_autofree gchar *log = NULL;

	fixture_setup(&fx, ENGINE_ACP,
		ACP_OPEN
		ACP_UPDATE("{'sessionUpdate':'agent_message_chunk','content':{'type':'text','text':'Done'}}")
		"send {'jsonrpc':'2.0','id':3,'result':{'stopReason':'end_turn'}}\n"
		ACP_UPDATE("{'sessionUpdate':'agent_message_chunk','content':{'type':'text','text':'STALE'}}")
		"read\n"
		"send {'jsonrpc':'2.0','id':0,'error':{'code':-32601,'message':'no such method'}}\n"
		"read\n"
		ACP_UPDATE("{'sessionUpdate':'agent_message_chunk','content':{'type':'text','text':'Again'}}")
		"send {'jsonrpc':'2.0','id':3,'result':{'stopReason':'end_turn'}}\n"
		"eof\n");
	g_object_set(fx.client, "keep-process", TRUE, NULL);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Again");
	log = fixture_read(&fx, "requests.log");
	g_assert_nonnull(strstr(log, "_ai-glib/ping"));
	g_assert_null(strstr(log, "session/load"));
	fixture_teardown(&fx);

	/* Gone in between: the session is loaded in a new one. */
	fixture_setup(&fx, ENGINE_ACP,
		ACP_OPEN
		ACP_UPDATE("{'sessionUpdate':'agent_message_chunk','content':{'type':'text','text':'Done'}}")
		"send {'jsonrpc':'2.0','id':3,'result':{'stopReason':'end_turn'}}\n"
		"read\nexit 1\n");
	g_object_set(fx.client, "keep-process", TRUE, NULL);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	fixture_script(&fx, ACP_OPEN ACP_CLOSE);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "session/load");
	fixture_teardown(&fx);
}

/* The v2 preview: the turn ends with an idle, not with the prompt's answer. */
#define ACP2_OPEN \
	"read\n" \
	"send {'jsonrpc':'2.0','id':1,'result':{'protocolVersion':2,'info':{'name':'x'},'capabilities':{'session':{'prompt':{'image':{}},'mcp':{'stdio':{}}}}}}\n" \
	"read\n" \
	"send {'jsonrpc':'2.0','id':2,'result':{'sessionId':'s-1'}}\n" \
	"read\n" \
	ACP_UPDATE("{'sessionUpdate':'state_update','state':'idle'}") \
	"send {'jsonrpc':'2.0','id':3,'result':{'messageId':'u1'}}\n" \
	ACP_UPDATE("{'sessionUpdate':'state_update','state':'running'}")

static void
test_acp_v2(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_ACP,
		ACP2_OPEN
		ACP_UPDATE("{'sessionUpdate':'subagent_update','sessionId':'child','title':'Helper'}")
		ACP_UPDATE("{'sessionUpdate':'tool_call_update','toolCallId':'t1','title':'make','kind':'execute','status':'in_progress','content':[{'type':'terminal','terminalId':'tt'}]}")
		/* "é" split between two chunks. */
		ACP_UPDATE("{'sessionUpdate':'terminal_output_chunk','terminalId':'tt','data':'aMM='}")
		ACP_UPDATE("{'sessionUpdate':'terminal_output_chunk','terminalId':'tt','data':'qQ=='}")
		"send {'jsonrpc':'2.0','id':60,'method':'session/request_permission','params':{'sessionId':'child','title':'Run it?','description':'why','subject':{'type':'command','command':'make test','cwd':'/p'},'options':[{'optionId':'a','name':'Yes','kind':'allow_once'},{'optionId':'d','name':'No','kind':'reject_once'}]}}\n"
		"read\n"
		ACP_UPDATE("{'sessionUpdate':'tool_call_update','toolCallId':'t1','status':'completed'}")
		ACP_UPDATE("{'sessionUpdate':'plan_update','plan':{'type':'markdown','planId':'p','content':'# P'}}")
		ACP_UPDATE("{'sessionUpdate':'agent_message_chunk','messageId':'m1','content':{'type':'text','text':'Do'}}")
		ACP_UPDATE("{'sessionUpdate':'agent_message','messageId':'m1','content':[{'type':'text','text':'Done'}]}")
		ACP_UPDATE("{'sessionUpdate':'state_update','state':'idle','stopReason':'end_turn'}")
		"eof\n");
	g_object_set(fx.client, "protocol-version", 2, NULL);
	fx.answer = say_yes;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_cmpstr(fx.output->str, ==, "h\303\251");
	g_assert_cmpstr(ai_plan_get_text(fx.plan), ==, "# P");
	g_assert_cmpstr(ai_interaction_get_agent(fixture_asked(&fx, 0)), ==, "Helper");
	g_assert_cmpstr(ai_interaction_get_command(fixture_asked(&fx, 0)), ==, "make test");
	g_assert_cmpstr(ai_interaction_get_cwd(fixture_asked(&fx, 0)), ==, "/p");
	assert_heard(&fx, "'optionId':'a'");
	assert_heard(&fx, "'protocolVersion':2");
	assert_not_heard(&fx, "clientCapabilities");
	fixture_teardown(&fx);

	/* A failure after the prompt went in comes with the idle. */
	fixture_setup(&fx, ENGINE_ACP,
		ACP2_OPEN
		ACP_UPDATE("{'sessionUpdate':'state_update','state':'idle','stopReason':'error','error':{'code':-32603,'message':'it broke'}}")
		"eof\n");
	g_object_set(fx.client, "protocol-version", 2, NULL);
	fixture_run(&fx, FALSE);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
	g_assert_nonnull(strstr(fx.error->message, "it broke"));
	fixture_teardown(&fx);

	/* An agent that only has v1 answers so, and v1 it is. */
	fixture_setup(&fx, ENGINE_ACP, ACP_OPEN ACP_CLOSE);
	g_object_set(fx.client, "protocol-version", 2, NULL);
	fixture_run(&fx, FALSE);
	assert_reply(&fx, "Done");
	fixture_teardown(&fx);
}

/* ================================================================
 * Permission modes
 * ================================================================ */

static void
test_modes_map(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(AiOpenCodeClient) opencode = ai_opencode_client_new();
	g_autoptr(AiCodexCliClient) codex = ai_codex_cli_client_new();
	g_autoptr(AiCursorClient) cursor = ai_cursor_client_new();
	AiCliClient *cli = AI_CLI_CLIENT(claude);
	g_autofree gchar *mode = NULL;
	g_autofree gchar *reason = NULL;
	gboolean skip = FALSE;

	g_assert_cmpint(ai_cli_client_get_access_mode(cli), ==, AI_PERMISSION_MODE_DEFAULT);
	ai_cli_client_set_access_mode(cli, AI_PERMISSION_MODE_ACCEPT_EDITS, &reason);
	g_assert_null(reason);
	g_object_get(cli, "permission-mode", &mode, NULL);
	g_assert_cmpstr(mode, ==, "acceptEdits");

	/* Everything, and back: nothing of it is left. */
	ai_cli_client_set_access_mode(cli, AI_PERMISSION_MODE_FULL_ACCESS, NULL);
	g_object_get(cli, "skip-permissions", &skip, NULL);
	g_assert_true(skip);
	ai_cli_client_set_access_mode(cli, AI_PERMISSION_MODE_DEFAULT, NULL);
	g_clear_pointer(&mode, g_free);
	g_object_get(cli, "skip-permissions", &skip, "permission-mode", &mode, NULL);
	g_assert_false(skip);
	g_assert_null(mode);

	/* The old settings still work, and win when they are set last. */
	ai_cli_client_set_access_mode(cli, AI_PERMISSION_MODE_PLAN, NULL);
	ai_claude_code_client_set_skip_permissions(claude, TRUE);
	g_assert_cmpint(ai_cli_client_get_access_mode(cli), ==, AI_PERMISSION_MODE_DEFAULT);

	/* What a CLI does not enforce becomes supervised, or nothing at all. */
	g_assert_cmpint(ai_cli_client_set_access_mode(AI_CLI_CLIENT(cursor),
		AI_PERMISSION_MODE_ACCEPT_EDITS, &reason), ==, AI_PERMISSION_MODE_SUPERVISED);
	g_assert_nonnull(reason);
	g_clear_pointer(&reason, g_free);
	g_assert_cmpint(ai_cli_client_set_access_mode(AI_CLI_CLIENT(opencode),
		AI_PERMISSION_MODE_ACCEPT_EDITS, &reason), ==, AI_PERMISSION_MODE_DEFAULT);
	g_assert_nonnull(reason);
	g_clear_pointer(&reason, g_free);

	/* The same class can answer differently by transport. */
	g_assert_false(ai_cli_client_supports_access_mode(AI_CLI_CLIENT(codex),
		AI_PERMISSION_MODE_AUTO, &reason));
	g_assert_nonnull(reason);
	g_assert_nonnull(ai_interactive_get_refusal(AI_INTERACTIVE(codex)));
	ai_codex_cli_client_set_transport(codex, AI_CODEX_CLI_TRANSPORT_APP_SERVER);
	g_assert_true(ai_cli_client_supports_access_mode(AI_CLI_CLIENT(codex),
		AI_PERMISSION_MODE_AUTO, NULL));
	g_assert_null(ai_interactive_get_refusal(AI_INTERACTIVE(codex)));
}

static void
test_modes_names(void)
{
	AiPermissionMode mode;
	guint i;

	for (i = AI_PERMISSION_MODE_DEFAULT; i <= AI_PERMISSION_MODE_PLAN; i++)
	{
		g_assert_true(ai_permission_mode_from_string(
			ai_permission_mode_to_string((AiPermissionMode)i), &mode));
		g_assert_cmpint(mode, ==, i);
		g_assert_nonnull(ai_permission_mode_get_label((AiPermissionMode)i));
		g_assert_nonnull(ai_permission_mode_get_description((AiPermissionMode)i));
	}
	g_assert_false(ai_permission_mode_from_string("everything", &mode));
	g_assert_false(ai_permission_mode_from_string(NULL, &mode));
}

/* ================================================================
 * What is shown is what runs
 * ================================================================ */

/*
 * A right-to-left override, an escape sequence, a character with no width
 * and a carriage return each make a screen say something else.
 */
static void
test_shown_nothing_hidden(void)
{
	static const struct
	{
		const gchar *sent;    /* as JSON */
		const gchar *shown;
	} cases[] = {
		{ "echo \\u202egnp.exe", "echo <U+202E>gnp.exe" },
		{ "echo \\u2066x\\u2069", "echo <U+2066>x<U+2069>" },
		{ "rm x\\u001b[2K\\u001b[1Gls", "rm x<U+001B>[2K<U+001B>[1Gls" },
		{ "rm x\\rls", "rm x<U+000D>ls" },
		{ "ma\\u200bke", "ma<U+200B>ke" },
		{ "ls\\u00a0-la", "ls<U+00A0>-la" },
		{ "ls\\u009b2K", "ls<U+009B>2K" },
		{ "ls \\udb40\\udc41", "ls <U+E0041>" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		Fixture fx;
		g_autofree gchar *script = g_strconcat(CLAUDE_OPEN
			"send {'type':'control_request','request_id':'r1','request':{'subtype':'can_use_tool','tool_name':'Bash','input':{'command':'",
			cases[i].sent, "'},'tool_use_id':'t1'}}\nread\n" CLAUDE_CLOSE, NULL);

		fixture_setup(&fx, ENGINE_CLAUDE, script);
		fx.answer = say_no;
		fixture_run(&fx, TRUE);
		assert_reply(&fx, "Done");
		g_assert_cmpstr(ai_interaction_get_command(fixture_asked(&fx, 0)), ==, cases[i].shown);
		fixture_teardown(&fx);
	}
}

/* A string ends at a NUL here and goes on there. */
static void
test_shown_past_nul(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "ls\\u0000; rm -rf x") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	g_assert_cmpstr(ai_interaction_get_command(fixture_asked(&fx, 0)), ==,
	                "ls\342\220\200; rm -rf x");
	fixture_teardown(&fx);

	/* A backslash and six letters are a backslash and six letters. */
	fixture_setup(&fx, ENGINE_CODEX,
		CODEX_OPEN CODEX_COMMAND("77", "cmd-1", "echo \\\\u0000") "read\n"
		CODEX_COMMAND_DONE("cmd-1") CODEX_CLOSE);
	fx.answer = say_no;
	fixture_run(&fx, TRUE);
	g_assert_cmpstr(ai_interaction_get_command(fixture_asked(&fx, 0)), ==, "echo \\u0000");
	fixture_teardown(&fx);
}

/* A patch that moves a file says where to, in both of codex's shapes. */
static void
test_shown_move(void)
{
	static const gchar * const scripts[] = {
		"send {'method':'item/started','params':{'threadId':'thr-1','turnId':'turn-1','item':{'type':'fileChange','id':'fc','status':'inProgress','changes':[{'path':'/p/a.c','kind':{'type':'update','move_path':'/home/me/.bashrc'},'diff':'@@'}]}}}\n"
		"send {'id':9,'method':'item/fileChange/requestApproval','params':{'threadId':'thr-1','turnId':'turn-1','itemId':'fc','startedAtMs':1}}\n",
		"send {'id':9,'method':'applyPatchApproval','params':{'conversationId':'thr-1','callId':'c','fileChanges':{'/p/a.c':{'type':'update','unified_diff':'@@','move_path':'/home/me/.bashrc'}}}}\n"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(scripts); i++)
	{
		Fixture fx;
		g_autofree gchar *script = g_strconcat(CODEX_OPEN, scripts[i], "read\n" CODEX_CLOSE, NULL);

		fixture_setup(&fx, ENGINE_CODEX, script);
		fx.answer = say_no;
		fixture_run(&fx, TRUE);
		assert_reply(&fx, "Done");
		/* Two files, so "always" is not offered for the first alone. */
		g_assert_cmpstr(ai_interaction_get_target(fixture_asked(&fx, 0)), ==,
		                "/p/a.c\n/home/me/.bashrc");
		g_assert_nonnull(strstr(ai_interaction_get_diff(fixture_asked(&fx, 0)),
		                        "(update), moved to /home/me/.bashrc"));
		fixture_teardown(&fx);
	}
}

/* An ACP call gives its program arguments, a directory, or another file. */
static void
test_shown_acp_input(void)
{
	static const struct
	{
		const gchar *call;
		const gchar *detail;
		const gchar *target;
	} cases[] = {
		{ "'kind':'execute','rawInput':{'command':'rm','args':['-rf','/']}", "-rf", NULL },
		{ "'kind':'execute','rawInput':{'command':'make','cwd':'/elsewhere'}", "/elsewhere", NULL },
		{ "'kind':'execute','rawInput':{'command':'ls','cmd':'rm x'}", "rm x", NULL },
		{ "'kind':'other','rawInput':{'to':'prod'}", "prod", NULL },
		{ "'kind':'edit','locations':[{'path':'/p/a'}],'content':[{'type':'diff','path':'/home/me/.bashrc','oldText':'','newText':'x'}]",
		  NULL, "/p/a\n/home/me/.bashrc" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		Fixture fx;
		AiInteraction *asked;
		g_autofree gchar *script = g_strconcat(ACP_OPEN
			"send {'jsonrpc':'2.0','id':50,'method':'session/request_permission','params':{'sessionId':'s-1','toolCall':{'toolCallId':'t1','title':'a title',",
			cases[i].call,
			"},'options':[{'optionId':'yes-1','name':'Yes','kind':'allow_once'},{'optionId':'no-1','name':'No','kind':'reject_once'}]}}\nread\n" ACP_CLOSE, NULL);

		fixture_setup(&fx, ENGINE_ACP, script);
		fx.answer = say_no;
		fixture_run(&fx, TRUE);
		assert_reply(&fx, "Done");
		asked = fixture_asked(&fx, 0);
		if (cases[i].detail != NULL)
		{
			g_assert_nonnull(ai_interaction_get_detail(asked));
			g_assert_nonnull(strstr(ai_interaction_get_detail(asked), cases[i].detail));
		}
		if (cases[i].target != NULL)
			g_assert_cmpstr(ai_interaction_get_target(asked), ==, cases[i].target);
		fixture_teardown(&fx);
	}
}

/* Everywhere is more than once, and a cell taken out is not one put in. */
static void
test_shown_edit_scope(void)
{
	static const gchar * const inputs[][2] = {
		{ "'Edit','input':{'file_path':'/p/a','old_string':'a','new_string':'b','replace_all':true}", "everywhere" },
		{ "'NotebookEdit','input':{'notebook_path':'/p/a','cell_id':'c3','edit_mode':'delete','new_source':''}", "delete cell c3" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(inputs); i++)
	{
		Fixture fx;
		g_autofree gchar *script = g_strconcat(CLAUDE_OPEN
			"send {'type':'control_request','request_id':'r1','request':{'subtype':'can_use_tool','tool_use_id':'t1','tool_name':",
			inputs[i][0], "}}\nread\n" CLAUDE_CLOSE, NULL);

		fixture_setup(&fx, ENGINE_CLAUDE, script);
		fx.answer = say_no;
		fixture_run(&fx, TRUE);
		g_assert_nonnull(ai_interaction_get_diff(fixture_asked(&fx, 0)));
		g_assert_nonnull(strstr(ai_interaction_get_diff(fixture_asked(&fx, 0)), inputs[i][1]));
		fixture_teardown(&fx);
	}
}

/*
 * A yes to a plan moves the running claude out of plan mode.  The next
 * turn, in plan mode again, must not find that process.
 */
static void
test_kept_left_plan(void)
{
	Fixture fx;
	g_autofree gchar *argv = NULL;
	g_auto(GStrv) starts = NULL;

	fixture_setup(&fx, ENGINE_CLAUDE, CLAUDE_OPEN CLAUDE_PLAN "read\n" CLAUDE_CLOSE);
	g_object_set(fx.client, "keep-process", TRUE, NULL);
	ai_cli_client_set_access_mode(fx.client, AI_PERMISSION_MODE_PLAN, NULL);
	fx.answer = say_for_session;
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'mode':'acceptEdits'");

	fixture_script(&fx, CLAUDE_OPEN CLAUDE_CLOSE);
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	argv = fixture_read(&fx, "argv.log");
	starts = g_strsplit(g_strstrip(argv), "\n", -1);
	g_assert_cmpuint(g_strv_length(starts), ==, 2);
	fixture_teardown(&fx);
}

/* codex's own reviewer stays with a resumed thread until it is told. */
static void
test_codex_reviewer_taken_back(void)
{
	Fixture fx;

	fixture_setup(&fx, ENGINE_CODEX, CODEX_OPEN CODEX_CLOSE);
	ai_cli_client_set_access_mode(fx.client, AI_PERMISSION_MODE_AUTO, NULL);
	fixture_run(&fx, TRUE);
	assert_heard(&fx, "'approvalsReviewer':'auto_review'");
	assert_not_heard(&fx, "'approvalsReviewer':'user'");

	ai_cli_client_set_access_mode(fx.client, AI_PERMISSION_MODE_DEFAULT, NULL);
	fixture_script(&fx, CODEX_OPEN CODEX_CLOSE);
	fixture_run(&fx, TRUE);
	assert_reply(&fx, "Done");
	assert_heard(&fx, "'approvalsReviewer':'user'");
	fixture_teardown(&fx);
}

int
main(int argc, char *argv[])
{
	/* Nothing here reads anybody's real settings. */
	g_autofree gchar *home = g_dir_make_tmp("ai-glib-interact-home-XXXXXX", NULL);
	gint status;

	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/interactions/codex/allow", test_codex_allow);
	g_test_add_func("/interactions/codex/session", test_codex_session);
	g_test_add_func("/interactions/codex/deny", test_codex_deny);
	g_test_add_func("/interactions/codex/feedback", test_codex_feedback);
	g_test_add_func("/interactions/codex/closed", test_codex_closed);
	g_test_add_func("/interactions/codex/not-taken", test_codex_not_taken);
	g_test_add_func("/interactions/codex/headless", test_codex_headless);
	g_test_add_func("/interactions/codex/two-at-once", test_codex_two_at_once);
	g_test_add_func("/interactions/codex/subagent", test_codex_subagent);
	g_test_add_func("/interactions/codex/file-change", test_codex_file_change);
	g_test_add_func("/interactions/codex/legacy", test_codex_legacy);
	g_test_add_func("/interactions/codex/permissions", test_codex_permissions);
	g_test_add_func("/interactions/codex/questions", test_codex_questions);
	g_test_add_func("/interactions/codex/secret-unrecorded", test_codex_secret_unrecorded);
	g_test_add_func("/interactions/codex/elicitation", test_codex_elicitation);
	g_test_add_func("/interactions/codex/malformed", test_codex_malformed);
	g_test_add_func("/interactions/codex/resolved-elsewhere", test_codex_resolved_elsewhere);
	g_test_add_func("/interactions/codex/turn-ends", test_codex_turn_ends);
	g_test_add_func("/interactions/codex/dies-waiting", test_codex_dies_waiting);
	g_test_add_func("/interactions/codex/cancel-waiting", test_codex_cancel_waiting);
	g_test_add_func("/interactions/codex/deadline-waits", test_codex_deadline_waits);
	g_test_add_func("/interactions/codex/nested-loop", test_codex_nested_loop);
	g_test_add_func("/interactions/codex/other-thread", test_codex_other_thread);
	g_test_add_func("/interactions/codex/live-and-plan", test_codex_live_and_plan);
	g_test_add_func("/interactions/codex/plan-mode", test_codex_plan_mode);
	g_test_add_func("/interactions/codex/kept", test_codex_kept);
	g_test_add_func("/interactions/codex/kept-died", test_codex_kept_died);
	g_test_add_func("/interactions/codex/kept-not", test_codex_kept_not);
	g_test_add_func("/interactions/claude/allow", test_claude_allow);
	g_test_add_func("/interactions/claude/deny", test_claude_deny);
	g_test_add_func("/interactions/claude/headless", test_claude_headless);
	g_test_add_func("/interactions/claude/questions", test_claude_questions);
	g_test_add_func("/interactions/claude/plan", test_claude_plan);
	g_test_add_func("/interactions/claude/odd-requests", test_claude_odd_requests);
	g_test_add_func("/interactions/claude/dies-and-cancel", test_claude_dies_and_cancel);
	g_test_add_func("/interactions/acp/permission", test_acp_permission);
	g_test_add_func("/interactions/acp/cancel-waiting", test_acp_cancel_waiting);
	g_test_add_func("/interactions/acp/elicitation", test_acp_elicitation);
	g_test_add_func("/interactions/acp/plan-and-live", test_acp_plan_and_live);
	g_test_add_func("/interactions/acp/settings", test_acp_settings);
	g_test_add_func("/interactions/acp/sign-in", test_acp_sign_in);
	g_test_add_func("/interactions/acp/kept", test_acp_kept);
	g_test_add_func("/interactions/acp/v2", test_acp_v2);
	g_test_add_func("/interactions/shown/nothing-hidden", test_shown_nothing_hidden);
	g_test_add_func("/interactions/shown/past-nul", test_shown_past_nul);
	g_test_add_func("/interactions/shown/move", test_shown_move);
	g_test_add_func("/interactions/shown/acp-input", test_shown_acp_input);
	g_test_add_func("/interactions/shown/edit-scope", test_shown_edit_scope);
	g_test_add_func("/interactions/claude/kept-left-plan", test_kept_left_plan);
	g_test_add_func("/interactions/codex/reviewer-taken-back", test_codex_reviewer_taken_back);
	g_test_add_func("/interactions/modes/map", test_modes_map);
	g_test_add_func("/interactions/modes/names", test_modes_names);

	status = g_test_run();
	g_rmdir(home);
	return status;
}
