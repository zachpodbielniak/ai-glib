/*
 * test-interactions-view.c - Interactions in a conversation, and what is kept
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AiConversation puts a provider's requests and its own tools' through one
 * signal, remembers what it was told to remember, and shows the plans and
 * the live output.  AiApprovalStore decides what "remember" may mean; most
 * of what is asserted about it is what it must not match.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ai-glib.h"

typedef void (*Answer) (AiInteraction *interaction);

typedef struct
{
	gchar          *dir;
	AiCliClient    *client;
	AiConversation *conversation;
	gboolean        done;
	GError         *error;
	GPtrArray      *asked;
	Answer          answer;
	guint           beats;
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

/* ' stands for " in a script. */
static void
write_file(const gchar *dir, const gchar *name, const gchar *script)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *text = g_strdup(script);
	g_autoptr(GError) error = NULL;

	g_strdelimit(text, "'", '"');
	g_file_set_contents(path, text, -1, &error);
	g_assert_no_error(error);
}

static gchar *
read_file(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);
	return text != NULL ? text : g_strdup("");
}

/* How often the engine was told @needle. */
static guint
count_heard(Fixture *fx, const gchar *needle)
{
	g_autofree gchar *log = read_file(fx->dir, "requests.log");
	g_autofree gchar *wanted = g_strdup(needle);
	const gchar *p = log;
	guint n = 0;

	g_strdelimit(wanted, "'", '"');
	while ((p = strstr(p, wanted)) != NULL)
	{
		n++;
		p++;
	}
	return n;
}

typedef struct
{
	Fixture       *fx;
	AiInteraction *interaction;
} Thought;

static gboolean
on_thought(gpointer user_data)
{
	Thought *thought = user_data;

	thought->fx->answer(thought->interaction);
	g_object_unref(thought->interaction);
	g_free(thought);
	return G_SOURCE_REMOVE;
}

static gboolean
on_interaction(AiInteractive *source, AiInteraction *interaction, gpointer user_data)
{
	Fixture *fx = user_data;
	Thought *thought = g_new0(Thought, 1);
	GList *waiting = ai_conversation_list_interactions(fx->conversation);

	/* It is in the queue a frontend draws from. */
	g_assert_true((gpointer)source == (gpointer)fx->conversation);
	g_assert_nonnull(g_list_find(waiting, interaction));
	g_list_free_full(waiting, g_object_unref);

	thought->fx = fx;
	thought->interaction = g_object_ref(interaction);
	g_ptr_array_add(fx->asked, g_object_ref(interaction));
	g_timeout_add(60, on_thought, thought);
	return TRUE;
}

static gboolean
on_beat(gpointer user_data)
{
	((Fixture *)user_data)->beats++;
	return G_SOURCE_CONTINUE;
}

static void
say_yes(AiInteraction *interaction)
{
	g_assert_true(ai_interaction_allow(interaction, AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL));
}

static void
say_no(AiInteraction *interaction)
{
	g_assert_true(ai_interaction_deny(interaction, NULL, NULL));
}

static void
say_always(AiInteraction *interaction)
{
	g_assert_true(ai_interaction_allow(interaction, AI_INTERACTION_CHOICE_ALLOW_ALWAYS, NULL));
}

static void
say_session(AiInteraction *interaction)
{
	g_assert_true(ai_interaction_allow(interaction, AI_INTERACTION_CHOICE_ALLOW_SESSION, NULL));
}

static void
close_it(AiInteraction *interaction)
{
	g_assert_true(ai_interaction_cancel(interaction, NULL));
}

static void
fixture_init(Fixture *fx)
{
	g_autoptr(GError) error = NULL;

	memset(fx, 0, sizeof(*fx));
	fx->asked = g_ptr_array_new_with_free_func(g_object_unref);
	fx->dir = g_dir_make_tmp("ai-glib-desk-XXXXXX", &error);
	g_assert_no_error(error);
}

static void
fixture_setup_claude(Fixture *fx, const gchar *script)
{
	g_autofree gchar *fake = NULL;
	g_autofree gchar *cli = NULL;

	fixture_init(fx);
	g_assert_true(g_file_get_contents("tests/fixtures/fake-claude.bash", &fake, NULL, NULL));
	cli = g_build_filename(fx->dir, "claude", NULL);
	g_assert_true(g_file_set_contents(cli, fake, -1, NULL));
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	write_file(fx->dir, "script", script);

	fx->client = AI_CLI_CLIENT(ai_claude_code_client_new());
	ai_cli_client_set_executable_path(fx->client, cli);
	ai_cli_client_set_env(fx->client, "FAKE_CLAUDE_DIR", fx->dir);
	ai_cli_client_set_process_timeout_ms(fx->client, 15000);
	fx->conversation = ai_conversation_new(G_OBJECT(fx->client));
	ai_conversation_set_working_directory(fx->conversation, fx->dir);
}

/* A model that asks for one tool and then says it is done. */
static void
fixture_setup_local(Fixture *fx, const gchar *tool, const gchar *input)
{
	g_autoptr(AiMockProvider) provider = ai_mock_provider_new();

	fixture_init(fx);
	ai_mock_provider_push_tool_use(provider, tool, input);
	ai_mock_provider_push_text(provider, "Done");
	fx->conversation = ai_conversation_new(G_OBJECT(provider));
	ai_conversation_set_stream(fx->conversation, FALSE);
	ai_conversation_set_local_tools(fx->conversation, TRUE);
	ai_conversation_set_working_directory(fx->conversation, fx->dir);
	ai_tool_executor_set_working_directory(
		ai_conversation_get_executor(fx->conversation), fx->dir);
}

static void
fixture_teardown(Fixture *fx)
{
	static const gchar * const names[] = {
		"claude", "script", "argv.log", "requests.log", "eof",
		"approvals.json", "approvals.json.lock", "made.txt", NULL
	};
	guint i;

	g_clear_object(&fx->conversation);
	g_clear_object(&fx->client);
	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(fx->dir, names[i], NULL);

		g_unlink(path);
	}
	g_assert_cmpint(g_rmdir(fx->dir), ==, 0);
	g_free(fx->dir);
	g_clear_error(&fx->error);
	g_ptr_array_unref(fx->asked);
}

static void
on_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Fixture *fx = user_data;

	ai_conversation_send_finish(AI_CONVERSATION(source), result, &fx->error);
	fx->done = TRUE;
}

/* One turn; a NULL @answer is a conversation nobody listens to. */
static void
fixture_send(Fixture *fx, Answer answer)
{
	gulong handler = 0;
	guint beat = g_timeout_add(5, on_beat, fx);

	fx->answer = answer;
	fx->done = FALSE;
	g_clear_error(&fx->error);
	if (answer != NULL)
		handler = g_signal_connect(fx->conversation, "interaction",
		                           G_CALLBACK(on_interaction), fx);
	ai_conversation_send_async(fx->conversation, "go", NULL, on_sent, fx);
	iterate_until(&fx->done);
	g_source_remove(beat);
	if (handler != 0)
		g_signal_handler_disconnect(fx->conversation, handler);
}

#define SESSION "'session_id':'11111111-2222-3333-4444-555555555555'"

#define CLAUDE_DONE \
	"send {'type':'assistant','message':{'role':'assistant','content':[{'type':'text','text':'Done'}]}}\n" \
	"send {'type':'result','subtype':'success','is_error':false,'result':'Done'," SESSION "}\n" \
	"eof\n"

#define TURN(body) \
	"read\nsend {'type':'system','subtype':'init'," SESSION "}\necho\n" body CLAUDE_DONE

#define ASK_BASH(command) \
	"send {'type':'control_request','request_id':'r','request':{'subtype':'can_use_tool','tool_name':'Bash','input':{'command':'" command "'},'tool_use_id':'t1'}}\n" \
	"read\n"

static AiApprovalStore *
fixture_store(Fixture *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "approvals.json", NULL);
	AiApprovalStore *store = ai_approval_store_new(path);

	ai_conversation_set_approval_store(fx->conversation, store, "/project");
	return store;
}

/* The rule is written on a worker after the answer: wait for it. */
static GList *
wait_for_rules(AiApprovalStore *store)
{
	gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	GList *rules = NULL;

	while (rules == NULL && g_get_monotonic_time() < until)
	{
		g_autoptr(GError) error = NULL;

		g_main_context_iteration(NULL, FALSE);
		rules = ai_approval_store_list(store, "/project", &error);
		g_assert_no_error(error);
		g_usleep(2000);
	}
	g_assert_nonnull(rules);
	return rules;
}

/* ================================================================
 * What is remembered
 * ================================================================ */

/* "Always" is asked once, for that command and no other, and can be undone. */
static void
test_always(void)
{
	Fixture fx;
	g_autoptr(AiApprovalStore) store = NULL;
	g_autoptr(GError) error = NULL;
	GList *rules;
	const gchar *label = NULL;
	AiInteractionChoice choice = AI_INTERACTION_CHOICE_NONE;
	struct stat st;

	fixture_setup_claude(&fx, TURN(ASK_BASH("make test")));
	store = fixture_store(&fx);
	fixture_send(&fx, say_always);
	g_assert_no_error(fx.error);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	/* The button said what it would remember. */
	g_assert_true(ai_interaction_get_option(g_ptr_array_index(fx.asked, 0), 2, &choice, &label));
	g_assert_cmpint(choice, ==, AI_INTERACTION_CHOICE_ALLOW_ALWAYS);
	g_assert_nonnull(strstr(label, "`make test` in "));

	rules = wait_for_rules(store);
	g_assert_cmpuint(g_list_length(rules), ==, 1);
	g_assert_cmpint(stat(ai_approval_store_get_path(store), &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);

	fixture_send(&fx, say_no);
	g_assert_no_error(fx.error);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	g_assert_cmpuint(count_heard(&fx, "'behavior':'allow'"), ==, 2);

	/* Another command is another question, however it begins. */
	write_file(fx.dir, "script", TURN(ASK_BASH("make test install")));
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 2);

	/* So is the same one in plan mode, which changes nothing. */
	write_file(fx.dir, "script", TURN(ASK_BASH("make test")));
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_PLAN, NULL);
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 3);
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_DEFAULT, NULL);

	g_assert_true(ai_approval_store_revoke(store,
		ai_approval_rule_get_id(rules->data), &error));
	g_assert_no_error(error);
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 4);
	g_assert_cmpuint(count_heard(&fx, "'behavior':'allow'"), ==, 2);

	g_list_free_full(rules, g_object_unref);
	fixture_teardown(&fx);
}

/* "For this session" needs no store, and leaves nothing behind. */
static void
test_session(void)
{
	Fixture fx;

	fixture_setup_claude(&fx, TURN(ASK_BASH("make")));
	fixture_send(&fx, say_session);
	g_assert_false(ai_interaction_has_option(g_ptr_array_index(fx.asked, 0),
		AI_INTERACTION_CHOICE_ALLOW_ALWAYS));
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	g_assert_cmpuint(count_heard(&fx, "'behavior':'allow'"), ==, 2);
	fixture_teardown(&fx);
}

/*
 * Never offered to be remembered: a line a shell would take apart, and a
 * tool a CLI runs by itself, whose definition nobody here has seen.
 */
static void
test_not_repeatable(void)
{
	static const gchar * const inputs[] = {
		"'Bash','input':{'command':'make; rm x'}",
		"'Bash','input':{'command':'make && rm x'}",
		"'Bash','input':{'command':'make | sh'}",
		"'Bash','input':{'command':'make > /etc/x'}",
		"'Bash','input':{'command':'rm *.o'}",
		"'Bash','input':{'command':'echo $HOME'}",
		"'Bash','input':{'command':'echo `id`'}",
		"'Bash','input':{'command':'make\\nrm x'}",
		"'Bash','input':{'command':'cat ~/.ssh/id'}",
		"'Bash','input':{'command':'true # x'}",
		"'Bash','input':{'command':'make','dangerouslyDisableSandbox':true}",
		"'mcp__x__run','input':{'command':'make'}",
		"'mcp__x__run','input':{}",
		"'Edit','input':{'file_path':'relative.c'}",
		"'Edit','input':{'file_path':'/p/../etc/passwd'}",
		"'WebFetch','input':{'url':'https://example.org'}",
		NULL
	};
	guint i;

	for (i = 0; inputs[i] != NULL; i++)
	{
		Fixture fx;
		g_autoptr(AiApprovalStore) store = NULL;
		g_autofree gchar *script = g_strconcat(
			"read\nsend {'type':'system','subtype':'init'," SESSION "}\necho\n"
			"send {'type':'control_request','request_id':'r','request':{'subtype':'can_use_tool','tool_use_id':'t','tool_name':",
			inputs[i], "}}\nread\n" CLAUDE_DONE, NULL);

		fixture_setup_claude(&fx, script);
		store = fixture_store(&fx);
		fixture_send(&fx, say_no);
		g_assert_cmpuint(fx.asked->len, ==, 1);
		g_assert_false(ai_interaction_has_option(g_ptr_array_index(fx.asked, 0),
			AI_INTERACTION_CHOICE_ALLOW_ALWAYS));
		g_assert_false(ai_interaction_has_option(g_ptr_array_index(fx.asked, 0),
			AI_INTERACTION_CHOICE_ALLOW_SESSION));
		fixture_teardown(&fx);
	}
}

/* Nobody listens to the conversation: the provider is not told to ask. */
static void
test_unwatched(void)
{
	Fixture fx;
	g_autofree gchar *argv = NULL;

	fixture_setup_claude(&fx, "read\n" CLAUDE_DONE);
	fixture_send(&fx, NULL);
	g_assert_no_error(fx.error);
	argv = read_file(fx.dir, "argv.log");
	g_assert_null(strstr(argv, "permission-prompt"));
	fixture_teardown(&fx);
}

/* A file somebody else could have written approves nothing. */
static void
test_store_untrusted(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-store-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "approvals.json", NULL);
	g_autofree gchar *lock = g_strconcat(path, ".lock", NULL);
	g_autofree gchar *link = g_build_filename(dir, "link.json", NULL);
	g_autoptr(AiApprovalStore) store = ai_approval_store_new(path);
	g_autoptr(AiApprovalStore) linked = ai_approval_store_new(link);
	g_autoptr(GError) error = NULL;
	static const gchar * const broken[] = {
		"", "null", "[]", "{", "{\"format\":9,\"rules\":[]}", "{\"rules\":[]}", NULL
	};
	guint i;

	/* None is none, and no error. */
	g_assert_null(ai_approval_store_list(store, NULL, &error));
	g_assert_no_error(error);

	for (i = 0; broken[i] != NULL; i++)
	{
		g_assert_true(g_file_set_contents_full(path, broken[i], -1,
			G_FILE_SET_CONTENTS_NONE, 0600, NULL));
		g_assert_null(ai_approval_store_list(store, NULL, &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
	}
	/* Records that are not rules cost themselves. */
	g_assert_true(g_file_set_contents_full(path,
		"{\"format\":1,\"rules\":[7,null,{},{\"kind\":\"command\"},{\"kind\":\"all\",\"id\":\"x\"}]}",
		-1, G_FILE_SET_CONTENTS_NONE, 0600, NULL));
	g_assert_null(ai_approval_store_list(store, NULL, &error));
	g_assert_no_error(error);

	g_assert_cmpint(g_chmod(path, 0666), ==, 0);
	g_assert_null(ai_approval_store_list(store, NULL, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	g_clear_error(&error);

	/* It can be cleared, and is then ours alone again. */
	g_assert_true(ai_approval_store_clear(store, NULL, &error));
	g_assert_no_error(error);
	g_assert_null(ai_approval_store_list(store, NULL, &error));
	g_assert_no_error(error);

	g_assert_cmpint(symlink(path, link), ==, 0);
	g_assert_null(ai_approval_store_list(linked, NULL, &error));
	g_assert_nonnull(error);
	g_assert_false(ai_approval_store_revoke(store, "nothing", NULL));

	g_unlink(link);
	g_unlink(path);
	g_unlink(lock);
	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

/* ================================================================
 * Local tools
 * ================================================================ */

static gboolean
made(Fixture *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "made.txt", NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

#define MAKE_IT "{\"command\":\"touch made.txt\"}"

static void
test_local_modes(void)
{
	Fixture fx;
	g_autofree gchar *reason = NULL;

	/* No mode: as it always was. */
	fixture_setup_local(&fx, "bash", MAKE_IT);
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 0);
	g_assert_true(made(&fx));
	fixture_teardown(&fx);

	/* Supervised: asked, through the same signal as a CLI's. */
	fixture_setup_local(&fx, "bash", MAKE_IT);
	g_assert_cmpint(ai_conversation_set_access_mode(fx.conversation,
		AI_PERMISSION_MODE_SUPERVISED, NULL), ==, AI_PERMISSION_MODE_SUPERVISED);
	fixture_send(&fx, say_yes);
	g_assert_no_error(fx.error);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	g_assert_cmpstr(ai_interaction_get_source(g_ptr_array_index(fx.asked, 0)), ==, "local");
	g_assert_cmpstr(ai_interaction_get_command(g_ptr_array_index(fx.asked, 0)), ==, "touch made.txt");
	g_assert_true(made(&fx));
	g_assert_cmpuint(fx.beats, >=, 5);
	fixture_teardown(&fx);

	fixture_setup_local(&fx, "bash", MAKE_IT);
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_SUPERVISED, NULL);
	fixture_send(&fx, say_no);
	g_assert_no_error(fx.error);
	g_assert_false(made(&fx));
	fixture_teardown(&fx);

	/* Nobody to ask is a no. */
	fixture_setup_local(&fx, "bash", MAKE_IT);
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_SUPERVISED, NULL);
	fixture_send(&fx, NULL);
	g_assert_false(made(&fx));
	fixture_teardown(&fx);

	/* Closed without an answer: no, and the turn stops. */
	fixture_setup_local(&fx, "bash", MAKE_IT);
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_SUPERVISED, NULL);
	fixture_send(&fx, close_it);
	g_assert_error(fx.error, AI_ERROR, AI_ERROR_CANCELLED);
	g_assert_false(made(&fx));
	fixture_teardown(&fx);

	/* Accept edits: inside the directory unasked, outside it not. */
	fixture_setup_local(&fx, "write", "{\"path\":\"made.txt\",\"content\":\"x\"}");
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_ACCEPT_EDITS, NULL);
	fixture_send(&fx, NULL);
	g_assert_true(made(&fx));
	fixture_teardown(&fx);

	fixture_setup_local(&fx, "write", "{\"path\":\"../ai-glib-escape.txt\",\"content\":\"x\"}");
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_ACCEPT_EDITS, NULL);
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	g_assert_cmpstr(ai_interaction_get_diff(g_ptr_array_index(fx.asked, 0)), ==, "+x\n");
	fixture_teardown(&fx);

	/* No reviewer of our own: supervised, and why.  Then plan, and back. */
	fixture_setup_local(&fx, "bash", MAKE_IT);
	g_assert_cmpint(ai_conversation_set_access_mode(fx.conversation,
		AI_PERMISSION_MODE_AUTO, &reason), ==, AI_PERMISSION_MODE_SUPERVISED);
	g_assert_nonnull(reason);
	g_assert_cmpint(ai_conversation_set_access_mode(fx.conversation,
		AI_PERMISSION_MODE_PLAN, NULL), ==, AI_PERMISSION_MODE_PLAN);
	g_assert_true(ai_conversation_get_plan_mode(fx.conversation));
	fixture_send(&fx, say_yes);
	g_assert_false(made(&fx));
	g_assert_cmpint(ai_conversation_set_access_mode(fx.conversation,
		AI_PERMISSION_MODE_DEFAULT, NULL), ==, AI_PERMISSION_MODE_DEFAULT);
	g_assert_false(ai_conversation_get_plan_mode(fx.conversation));
	fixture_teardown(&fx);
}

static gchar *
run_deploy(AiToolUse *tool_use, GCancellable *cancellable, GError **error,
           gpointer user_data)
{
	(void)tool_use; (void)cancellable; (void)error;
	(*(guint *)user_data)++;
	return g_strdup("deployed");
}

static void
register_deploy(AiConversation *conversation, const gchar *description,
                const gchar *parameter, guint *ran)
{
	g_autoptr(AiTool) tool = ai_tool_new("srv__deploy", description);

	ai_tool_add_parameter(tool, parameter, "string", "Where", TRUE);
	ai_tool_executor_register_callback(ai_conversation_get_executor(conversation),
	                                   tool, run_deploy, ran, NULL);
}

static void
send_deploy(Fixture *fx, Answer answer)
{
	AiMockProvider *provider = AI_MOCK_PROVIDER(ai_conversation_get_provider(fx->conversation));

	ai_mock_provider_push_tool_use(provider, "srv__deploy", "{\"to\":\"prod\"}");
	ai_mock_provider_push_text(provider, "Done");
	fixture_send(fx, answer);
	g_assert_no_error(fx->error);
}

/*
 * "Always" for a whole tool is for the tool that was there.  An MCP server
 * can give the name another meaning; then it is asked about again.
 */
static void
test_tool_definition(void)
{
	Fixture fx;
	g_autoptr(AiApprovalStore) store = NULL;
	guint ran = 0;
	GList *rules;

	fixture_setup_local(&fx, "ls", "{}");
	store = fixture_store(&fx);
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_SUPERVISED, NULL);
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 0);

	register_deploy(fx.conversation, "Deploys", "to", &ran);
	send_deploy(&fx, say_always);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	g_assert_cmpuint(ran, ==, 1);
	rules = wait_for_rules(store);
	g_assert_cmpint(ai_approval_rule_get_kind(rules->data), ==, AI_APPROVAL_RULE_TOOL);
	g_list_free_full(rules, g_object_unref);

	/* The same again, registered anew: nothing to ask. */
	register_deploy(fx.conversation, "Deploys", "to", &ran);
	send_deploy(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	g_assert_cmpuint(ran, ==, 2);

	/* Another description, then another schema: another tool. */
	register_deploy(fx.conversation, "Deletes", "to", &ran);
	send_deploy(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 2);
	register_deploy(fx.conversation, "Deploys", "target", &ran);
	send_deploy(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 3);
	g_assert_cmpuint(ran, ==, 2);
	fixture_teardown(&fx);
}

static AiViewBlock *
find_block(AiConversation *conversation, AiViewBlockKind kind)
{
	AiTranscript *transcript = ai_conversation_get_transcript(conversation);
	guint i;

	for (i = 0; i < ai_transcript_get_n_blocks(transcript); i++)
		if (ai_view_block_get_kind(ai_transcript_get_block(transcript, i)) == kind)
			return ai_transcript_get_block(transcript, i);
	return NULL;
}

static void
on_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	(void)source;
	if (ai_event_get_kind(event) == AI_EVENT_TOOL_OUTPUT_DELTA)
		g_string_append(user_data, ai_event_get_text(event));
}

/* bash reports as it goes, the loop runs on, and a character is never cut. */
static void
test_local_live(void)
{
	Fixture fx;
	g_autoptr(GString) live = g_string_new(NULL);
	AiViewBlock *block;
	AiToolCall *call;

	fixture_setup_local(&fx, "bash",
		"{\"command\":\"printf 'one\\\\303'; sleep 0.4; printf '\\\\251two'; exit 3\"}");
	g_signal_connect(fx.conversation, "event", G_CALLBACK(on_event), live);
	fixture_send(&fx, NULL);
	g_assert_no_error(fx.error);
	g_assert_cmpstr(live->str, ==, "one\303\251two");
	g_assert_cmpuint(fx.beats, >=, 20);
	/* And the transcript has the result, not what was live of it. */
	block = find_block(fx.conversation, AI_VIEW_BLOCK_TOOL);
	g_assert_nonnull(block);
	call = ai_view_tool_block_get_call(AI_VIEW_TOOL_BLOCK(block), 0);
	g_assert_cmpstr(ai_tool_call_get_result(call), ==, "[exit code 3]\none\303\251two");
	g_assert_null(ai_tool_call_get_live_output(call));
	fixture_teardown(&fx);
}

static void
on_event_cancel(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	(void)user_data;
	if (ai_event_get_kind(event) == AI_EVENT_TOOL_OUTPUT_DELTA)
		ai_conversation_cancel(AI_CONVERSATION(source));
}

static void
test_local_live_cancel(void)
{
	Fixture fx;
	gint64 began = g_get_monotonic_time();

	fixture_setup_local(&fx, "bash", "{\"command\":\"echo go; exec sleep 30\"}");
	g_signal_connect(fx.conversation, "event", G_CALLBACK(on_event_cancel), NULL);
	fixture_send(&fx, NULL);
	g_assert_nonnull(fx.error);
	g_assert_cmpint(g_get_monotonic_time() - began, <, 10 * G_USEC_PER_SEC);
	fixture_teardown(&fx);
}

/*
 * An agent at work in another project: what it asks says whose it is and
 * where it would happen, and "accept edits" is not for that directory.
 */
static void
test_local_agent_elsewhere(void)
{
	Fixture fx;
	g_autoptr(AiBrigade) brigade = ai_brigade_new();
	g_autoptr(AiLocalWorker) worker = ai_local_worker_new();
	g_autofree gchar *other = g_dir_make_tmp("ai-elsewhere-XXXXXX", NULL);
	g_autofree gchar *real = g_canonicalize_filename(other, NULL);
	g_autofree gchar *path = g_build_filename(real, "made.txt", NULL);
	g_autofree gchar *spawn = g_strdup_printf(
		"{\"prompt\":\"go\",\"project\":\"%s\"}", other);
	g_autoptr(AiMockProvider) model = ai_mock_provider_new();
	AiInteraction *asked;
	gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	fixture_setup_local(&fx, "bash", MAKE_IT);
	ai_mock_provider_push_tool_use(model, "agent_spawn", spawn);
	ai_mock_provider_push_tool_use(model, "write",
		"{\"path\":\"made.txt\",\"content\":\"x\"}");
	ai_mock_provider_set_fallback(model, "Done");
	ai_mock_provider_set_delay_ms(model, 20);
	g_assert_true(ai_conversation_set_provider(fx.conversation, G_OBJECT(model), NULL));
	ai_brigade_set_worker(brigade, AI_AGENT_WORKER(worker));
	ai_tool_executor_set_brigade(ai_conversation_get_executor(fx.conversation), brigade);
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_ACCEPT_EDITS, NULL);

	fx.answer = say_yes;
	g_signal_connect(fx.conversation, "interaction", G_CALLBACK(on_interaction), &fx);
	ai_conversation_send_async(fx.conversation, "go", NULL, on_sent, &fx);
	while ((!fx.done || !g_file_test(path, G_FILE_TEST_EXISTS)) &&
	       g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);

	g_assert_no_error(fx.error);
	g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
	g_assert_false(made(&fx));
	g_assert_cmpuint(fx.asked->len, ==, 2);
	asked = g_ptr_array_index(fx.asked, 0);
	g_assert_cmpstr(ai_interaction_get_tool(asked), ==, "agent_spawn");
	g_assert_null(ai_interaction_get_agent(asked));
	asked = g_ptr_array_index(fx.asked, 1);
	g_assert_cmpstr(ai_interaction_get_tool(asked), ==, "write");
	g_assert_cmpstr(ai_interaction_get_agent(asked), ==, "agent-1");
	g_assert_cmpstr(ai_interaction_get_cwd(asked), ==, real);
	g_assert_cmpstr(ai_interaction_get_target(asked), ==, path);

	until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (ai_brigade_count_live(brigade) > 0 && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_unlink(path);
	g_rmdir(other);
	fixture_teardown(&fx);
}

/* ================================================================
 * Plans, modes, live output on screen
 * ================================================================ */

/* A plan accepted leaves plan mode, into the mode that was picked. */
static void
test_plan(void)
{
	Fixture fx;
	AiViewBlock *block;
	g_autofree gchar *text = NULL;
	g_autofree gchar *argv = NULL;

	fixture_setup_claude(&fx, TURN(
		"send {'type':'control_request','request_id':'p','request':{'subtype':'can_use_tool','tool_name':'ExitPlanMode','tool_use_id':'t3','input':{'plan':'# Do it'}}}\n"
		"read\n"));
	g_assert_cmpint(ai_conversation_set_access_mode(fx.conversation,
		AI_PERMISSION_MODE_PLAN, NULL), ==, AI_PERMISSION_MODE_PLAN);
	g_assert_cmpint(ai_cli_client_get_access_mode(fx.client), ==, AI_PERMISSION_MODE_PLAN);
	fixture_send(&fx, say_session);
	g_assert_no_error(fx.error);
	block = find_block(fx.conversation, AI_VIEW_BLOCK_PLAN);
	g_assert_nonnull(block);
	g_assert_cmpint(ai_view_plan_block_get_state(AI_VIEW_PLAN_BLOCK(block)), ==,
	                AI_VIEW_PLAN_ACCEPTED);
	text = ai_view_block_render_text(block, 80);
	g_assert_nonnull(strstr(text, "Proposed plan  accepted"));
	g_assert_nonnull(strstr(text, "Do it"));
	g_assert_cmpint(ai_conversation_get_access_mode(fx.conversation), ==,
	                AI_PERMISSION_MODE_ACCEPT_EDITS);
	argv = read_file(fx.dir, "argv.log");
	g_assert_nonnull(strstr(argv, "--permission-mode plan"));
	fixture_teardown(&fx);
}

static void
test_plan_steps(void)
{
	g_autoptr(AiPlan) plan = ai_plan_new("p", NULL, FALSE);
	g_autoptr(AiViewBlock) block = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *markdown = NULL;

	ai_plan_add_step(plan, "read", AI_PLAN_STEP_COMPLETED);
	ai_plan_add_step(plan, "write", AI_PLAN_STEP_IN_PROGRESS);
	ai_plan_add_step(plan, "", AI_PLAN_STEP_PENDING);
	ai_plan_add_step(plan, "test", AI_PLAN_STEP_PENDING);
	block = ai_view_plan_block_new(plan);
	text = ai_view_block_render_text(block, 0);
	g_assert_cmpstr(text, ==,
		"Plan\n\342\230\221 read\n\342\227\220 write\n\342\230\220 test\n1/3 done");
	markdown = ai_plan_to_markdown(plan);
	g_assert_cmpstr(markdown, ==, "- [x] read\n- [-] write\n- [ ] test");
}

/* The mode goes along to another provider, or the switch does not happen. */
static void
test_mode_carried(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(AiCursorClient) cursor = ai_cursor_client_new();
	g_autoptr(AiOpenCodeClient) opencode = ai_opencode_client_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(claude));
	g_autoptr(GError) error = NULL;

	ai_conversation_set_import_native_context(conversation, FALSE);
	ai_conversation_set_access_mode(conversation, AI_PERMISSION_MODE_ACCEPT_EDITS, NULL);
	g_assert_cmpint(ai_cli_client_get_access_mode(AI_CLI_CLIENT(claude)), ==,
	                AI_PERMISSION_MODE_ACCEPT_EDITS);

	g_assert_false(ai_conversation_set_provider(conversation, G_OBJECT(opencode), &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_assert_true(ai_conversation_get_provider(conversation) == G_OBJECT(claude));

	g_assert_true(ai_conversation_set_provider(conversation, G_OBJECT(cursor), NULL));
	g_assert_cmpint(ai_conversation_get_access_mode(conversation), ==,
	                AI_PERMISSION_MODE_SUPERVISED);

	/* Plan is an overlay: what it covered is back when it goes. */
	g_assert_true(ai_conversation_set_provider(conversation, G_OBJECT(claude), NULL));
	ai_conversation_set_access_mode(conversation, AI_PERMISSION_MODE_ACCEPT_EDITS, NULL);
	g_assert_true(ai_conversation_set_plan_mode(conversation, TRUE, NULL));
	g_assert_cmpint(ai_conversation_get_access_mode(conversation), ==, AI_PERMISSION_MODE_PLAN);
	g_assert_true(ai_conversation_set_plan_mode(conversation, FALSE, NULL));
	g_assert_cmpint(ai_conversation_get_access_mode(conversation), ==,
	                AI_PERMISSION_MODE_ACCEPT_EDITS);
	g_assert_cmpint(ai_cli_client_get_access_mode(AI_CLI_CLIENT(claude)), ==,
	                AI_PERMISSION_MODE_ACCEPT_EDITS);
}

/* The end of a running call's output, and then its result instead. */
static void
test_live_tail(void)
{
	g_autoptr(AiViewBlock) block = ai_view_tool_block_new();
	g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string("c", "bash",
		"{\"command\":\"make\"}");
	g_autoptr(AiToolResult) result = ai_tool_result_new("c", "the whole of it", FALSE);
	g_autofree gchar *running = NULL;
	g_autofree gchar *finished = NULL;
	AiToolCall *call;
	guint i;

	g_object_set(block, "show-previews", TRUE, NULL);
	call = ai_view_tool_block_add_call(AI_VIEW_TOOL_BLOCK(block), use);
	for (i = 0; i < 5000; i++)
	{
		g_autofree gchar *line = g_strdup_printf("line %u\n", i);

		ai_tool_call_append_output(call, line);
	}
	g_assert_cmpuint(strlen(ai_tool_call_get_live_output(call)), <=, 16384);
	g_assert_cmpint(ai_tool_call_get_state(call), ==, AI_TOOL_CALL_RUNNING);
	ai_view_tool_block_call_changed(AI_VIEW_TOOL_BLOCK(block));
	running = ai_view_block_render_text(block, 0);
	g_assert_nonnull(strstr(running, "| line 4999"));
	g_assert_null(strstr(running, "| line 4990"));

	ai_tool_call_finish(call, result);
	ai_tool_call_append_output(call, "late");
	g_assert_null(ai_tool_call_get_live_output(call));
	ai_view_tool_block_call_changed(AI_VIEW_TOOL_BLOCK(block));
	finished = ai_view_block_render_text(block, 0);
	g_assert_nonnull(strstr(finished, "| the whole of it"));
	g_assert_null(strstr(finished, "line 4999"));
}

/* ================================================================
 * What an attacker would try
 * ================================================================ */

static void
remove_tree(const gchar *path)
{
	g_autoptr(GDir) dir = g_file_test(path, G_FILE_TEST_IS_SYMLINK)
		? NULL : g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		remove_tree(child);
	}
	g_remove(path);
}

/*
 * In accept-edits a repository's link must not lead a write out of it, and
 * git's own files are not edits: a hook is a program.
 */
static void
test_edits_stay_inside(void)
{
	static const gchar * const paths[] = {
		"link/../stolen.txt",        /* beside where the link leads */
		"link/stolen.txt",
		".git/hooks/pre-commit",
		NULL
	};
	guint i;

	for (i = 0; paths[i] != NULL; i++)
	{
		Fixture fx;
		g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s\",\"content\":\"x\"}", paths[i]);
		g_autofree gchar *outside = g_dir_make_tmp("ai-glib-outside-XXXXXX", NULL);
		g_autofree gchar *deep = g_build_filename(outside, "deep", NULL);
		g_autofree gchar *beside = g_build_filename(outside, "stolen.txt", NULL);
		g_autofree gchar *within = g_build_filename(deep, "stolen.txt", NULL);
		g_autofree gchar *hooks = NULL;
		g_autofree gchar *hook = NULL;
		g_autofree gchar *git = NULL;
		g_autofree gchar *link = NULL;
		g_autofree gchar *folded = NULL;

		fixture_setup_local(&fx, "write", input);
		hooks = g_build_filename(fx.dir, ".git", "hooks", NULL);
		hook = g_build_filename(hooks, "pre-commit", NULL);
		git = g_build_filename(fx.dir, ".git", NULL);
		link = g_build_filename(fx.dir, "link", NULL);
		folded = g_build_filename(fx.dir, "stolen.txt", NULL);
		g_assert_cmpint(g_mkdir(deep, 0700), ==, 0);
		g_assert_cmpint(g_mkdir_with_parents(hooks, 0700), ==, 0);
		g_assert_cmpint(symlink(deep, link), ==, 0);

		ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_ACCEPT_EDITS, NULL);
		fixture_send(&fx, say_no);
		g_assert_no_error(fx.error);
		g_assert_false(g_file_test(beside, G_FILE_TEST_EXISTS));
		g_assert_false(g_file_test(within, G_FILE_TEST_EXISTS));
		g_assert_false(g_file_test(hook, G_FILE_TEST_EXISTS));

		remove_tree(git);
		g_unlink(link);
		g_unlink(folded);
		remove_tree(outside);
		fixture_teardown(&fx);
	}
}

/* An address takes what was read with it, so it is asked about. */
static void
test_fetching_asks(void)
{
	Fixture fx;

	fixture_setup_local(&fx, "web_fetch", "{\"url\":\"http://127.0.0.1:1/?q=secret\"}");
	ai_conversation_set_access_mode(fx.conversation, AI_PERMISSION_MODE_SUPERVISED, NULL);
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	g_assert_nonnull(strstr(ai_interaction_get_detail(g_ptr_array_index(fx.asked, 0)), "q=secret"));
	fixture_teardown(&fx);
}

static gchar *swap_link;      /* the link the next answer turns round */
static const gchar *swap_to;

static void
swap_and_say_always(AiInteraction *interaction)
{
	g_assert_cmpint(g_unlink(swap_link), ==, 0);
	g_assert_cmpint(symlink(swap_to, swap_link), ==, 0);
	say_always(interaction);
}

/*
 * A file that is a link says where it leads, and "always" is for there:
 * not for where it is turned to between the question and the answer.
 */
static void
test_link_turned_round(void)
{
	Fixture fx;
	g_autoptr(AiApprovalStore) store = NULL;
	g_autofree gchar *script = NULL;
	GList *rules;

	fixture_setup_claude(&fx, "");
	swap_to = "/etc/shadow";
	swap_link = g_build_filename(fx.dir, "made.txt", NULL);
	g_assert_cmpint(symlink("/etc/hostname", swap_link), ==, 0);
	script = g_strdup_printf(TURN(
		"send {'type':'control_request','request_id':'r','request':{'subtype':'can_use_tool','tool_name':'Read','input':{'file_path':'%s'},'tool_use_id':'t1'}}\n"
		"read\n"), swap_link);
	write_file(fx.dir, "script", script);
	store = fixture_store(&fx);

	fixture_send(&fx, swap_and_say_always);
	g_assert_cmpuint(fx.asked->len, ==, 1);
	g_assert_nonnull(ai_interaction_get_detail(g_ptr_array_index(fx.asked, 0)));
	g_assert_nonnull(strstr(ai_interaction_get_detail(g_ptr_array_index(fx.asked, 0)),
	                        "It is a link to /etc/hostname."));
	rules = wait_for_rules(store);
	g_list_free_full(rules, g_object_unref);

	/* It leads to /etc/shadow now: another question. */
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 2);
	g_clear_pointer(&swap_link, g_free);
	fixture_teardown(&fx);
}

/* "make test" is for the project it was said in, not for its name. */
static void
test_directory_turned_round(void)
{
	Fixture fx;
	g_autoptr(AiApprovalStore) store = NULL;
	g_autofree gchar *real_a = NULL;
	g_autofree gchar *real_b = NULL;
	g_autofree gchar *project = NULL;
	GList *rules;

	fixture_setup_claude(&fx, TURN(ASK_BASH("make test")));
	real_a = g_build_filename(fx.dir, "a", NULL);
	real_b = g_build_filename(fx.dir, "b", NULL);
	project = g_build_filename(fx.dir, "project", NULL);
	g_assert_cmpint(g_mkdir(real_a, 0700), ==, 0);
	g_assert_cmpint(g_mkdir(real_b, 0700), ==, 0);
	g_assert_cmpint(symlink(real_a, project), ==, 0);
	ai_conversation_set_working_directory(fx.conversation, project);
	store = fixture_store(&fx);

	fixture_send(&fx, say_always);
	rules = wait_for_rules(store);
	g_list_free_full(rules, g_object_unref);
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 1);

	g_assert_cmpint(g_unlink(project), ==, 0);
	g_assert_cmpint(symlink(real_b, project), ==, 0);
	fixture_send(&fx, say_no);
	g_assert_cmpuint(fx.asked->len, ==, 2);

	g_unlink(project);
	g_rmdir(real_a);
	g_rmdir(real_b);
	fixture_teardown(&fx);
}

/* Said of one spelling, "always" is not for what only looks like it. */
static void
test_lookalikes(void)
{
	static const gchar * const others[] = {
		"m\\u0430ke test",          /* a Cyrillic a */
		"make\\u00a0test", "make test\\u200b", "make  test", "make test ",
		"PATH=/tmp/x make test", "make test\\n", "make\\u0000 test", NULL
	};
	Fixture fx;
	g_autoptr(AiApprovalStore) store = NULL;
	GList *rules;
	guint i;

	fixture_setup_claude(&fx, TURN(ASK_BASH("make test")));
	store = fixture_store(&fx);
	fixture_send(&fx, say_always);
	rules = wait_for_rules(store);
	g_list_free_full(rules, g_object_unref);
	for (i = 0; others[i] != NULL; i++)
	{
		g_autofree gchar *script = g_strconcat(
			"read\nsend {'type':'system','subtype':'init'," SESSION "}\necho\n"
			"send {'type':'control_request','request_id':'r','request':{'subtype':'can_use_tool','tool_name':'Bash','input':{'command':'",
			others[i], "'},'tool_use_id':'t1'}}\nread\n" CLAUDE_DONE, NULL);

		write_file(fx.dir, "script", script);
		fixture_send(&fx, say_no);
		g_assert_cmpuint(fx.asked->len, ==, i + 2);
	}
	g_assert_cmpuint(count_heard(&fx, "'behavior':'allow'"), ==, 1);
	fixture_teardown(&fx);
}

/* Two with one id, in one turn: each needs a yes of its own. */
static void
test_same_id_twice(void)
{
	Fixture fx;

	fixture_setup_claude(&fx, TURN(ASK_BASH("make one") ASK_BASH("make two")));
	fixture_send(&fx, say_no);
	g_assert_no_error(fx.error);
	g_assert_cmpuint(fx.asked->len, ==, 2);
	g_assert_cmpuint(count_heard(&fx, "'behavior':'allow'"), ==, 0);
	g_assert_cmpuint(count_heard(&fx, "'behavior':'deny'"), ==, 2);
	fixture_teardown(&fx);
}

/*
 * An agent that is a claude of its own asks through the conversation that
 * started it, by name.  With nobody listening it is not told to ask at all.
 */
static void
test_agent_cli(gconstpointer data)
{
	gboolean watched = GPOINTER_TO_INT(data);
	Fixture fx;
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) parent = ai_conversation_new(G_OBJECT(mock));
	g_autoptr(AiAgent) agent = NULL;
	AiBrigade *brigade = ai_conversation_enable_background_agents(parent, 2);
	gint64 until = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
	g_autofree gchar *argv = NULL;

	fixture_setup_claude(&fx, watched ? TURN(ASK_BASH("make release"))
		: "send {'type':'system','subtype':'init'," SESSION "}\n"
		  "send {'type':'result','subtype':'success','is_error':false,'result':'Done'," SESSION "}\n"
		  "eof\n");
	g_set_object(&fx.conversation, parent);
	fx.answer = say_yes;
	if (watched)
		g_signal_connect(parent, "interaction", G_CALLBACK(on_interaction), &fx);

	agent = ai_agent_new("builder", AI_PROVIDER(fx.client));
	ai_agent_set_description(agent, "build the release\nand more");
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	while (ai_agent_state_is_live(ai_agent_get_state(agent)) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_DONE);

	argv = read_file(fx.dir, "argv.log");
	if (watched)
	{
		AiInteraction *asked;

		g_assert_cmpuint(fx.asked->len, ==, 1);
		asked = g_ptr_array_index(fx.asked, 0);
		g_assert_cmpstr(ai_interaction_get_agent(asked), ==, "build the release");
		g_assert_cmpstr(ai_interaction_get_command(asked), ==, "make release");
		g_assert_cmpuint(count_heard(&fx, "'behavior':'allow'"), ==, 1);
		g_assert_nonnull(strstr(argv, "--permission-prompt-tool"));
	}
	else
		g_assert_null(strstr(argv, "--permission-prompt-tool"));
	g_signal_handlers_disconnect_by_data(parent, &fx);
	fixture_teardown(&fx);
}

int
main(int argc, char *argv[])
{
	/* Nothing here reads anybody's real settings. */
	g_autofree gchar *home = g_dir_make_tmp("ai-glib-desk-home-XXXXXX", NULL);
	gint status;

	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/interactions-view/always", test_always);
	g_test_add_func("/interactions-view/edits-stay-inside", test_edits_stay_inside);
	g_test_add_func("/interactions-view/fetching-asks", test_fetching_asks);
	g_test_add_func("/interactions-view/link-turned-round", test_link_turned_round);
	g_test_add_func("/interactions-view/directory-turned-round", test_directory_turned_round);
	g_test_add_func("/interactions-view/lookalikes", test_lookalikes);
	g_test_add_func("/interactions-view/same-id-twice", test_same_id_twice);
	g_test_add_func("/interactions-view/session", test_session);
	g_test_add_func("/interactions-view/not-repeatable", test_not_repeatable);
	g_test_add_func("/interactions-view/unwatched", test_unwatched);
	g_test_add_func("/interactions-view/store-untrusted", test_store_untrusted);
	g_test_add_func("/interactions-view/local-agent-elsewhere", test_local_agent_elsewhere);
	g_test_add_func("/interactions-view/local/modes", test_local_modes);
	g_test_add_func("/interactions-view/local/tool-definition", test_tool_definition);
	g_test_add_func("/interactions-view/local/live", test_local_live);
	g_test_add_func("/interactions-view/local/live-cancel", test_local_live_cancel);
	g_test_add_func("/interactions-view/plan", test_plan);
	g_test_add_func("/interactions-view/plan-steps", test_plan_steps);
	g_test_add_func("/interactions-view/mode-carried", test_mode_carried);
	g_test_add_func("/interactions-view/live-tail", test_live_tail);
	g_test_add_data_func("/interactions-view/agent-cli/asked", GINT_TO_POINTER(TRUE), test_agent_cli);
	g_test_add_data_func("/interactions-view/agent-cli/unwatched", GINT_TO_POINTER(FALSE), test_agent_cli);

	status = g_test_run();
	g_rmdir(home);
	return status;
}
