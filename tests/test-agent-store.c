/*
 * test-agent-store.c - Agents across a restart
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What is pinned down: a record on disk is private, whole and one agent's;
 * a second process does not touch the first one's; a run that was going on
 * comes back interrupted and is never started by itself; and none of the
 * disk is waited for on the loop.
 */

#include "agent-test-util.h"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct
{
	gchar            *dir;
	AiFileAgentStore *store;
} Fixture;

static void
setup(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *top = g_dir_make_tmp("ai-agent-store-XXXXXX", NULL);

	(void)data;
	fixture->dir = g_build_filename(top, "session", NULL);
	fixture->store = ai_file_agent_store_new(fixture->dir);
}

static void
teardown(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *top = g_path_get_dirname(fixture->dir);

	(void)data;
	g_clear_object(&fixture->store);
	remove_tree(top);
	g_free(fixture->dir);
}

static GVariant *
record(const gchar *id, const gchar *text)
{
	GVariantBuilder builder;

	g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&builder, "{sv}", "id", g_variant_new_string(id));
	g_variant_builder_add(&builder, "{sv}", "text", g_variant_new_string(text));
	g_variant_builder_add(&builder, "{sv}", "n", g_variant_new_int64(7));
	g_variant_builder_add(&builder, "{sv}", "yes", g_variant_new_boolean(TRUE));
	return g_variant_ref_sink(g_variant_builder_end(&builder));
}

static gchar *
file_of(Fixture *fixture, const gchar *leaf)
{
	return g_build_filename(fixture->dir, leaf, NULL);
}

/* ----------------------------------------------------------------
 * The store alone
 * ---------------------------------------------------------------- */

static void
test_round_trip(Fixture *fixture, gconstpointer data)
{
	static const gchar * const ids[] = {
		"agent-1", "code/reviewer-2", "..", ".hidden", "sp ace%2F\303\245", NULL
	};
	AiAgentStore      *store = AI_AGENT_STORE(fixture->store);
	g_autoptr(GError)  error = NULL;
	g_auto(GStrv)      listed = NULL;
	struct stat        info;
	guint              i;

	(void)data;

	/* A session that never had an agent has none, which is no error. */
	listed = ai_agent_store_list(store, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(listed), ==, 0);
	g_clear_pointer(&listed, g_strfreev);

	for (i = 0; ids[i] != NULL; i++)
	{
		g_autoptr(GVariant) in = record(ids[i], "one \"two\"\n");
		g_autoptr(GVariant) out = NULL;

		g_assert_true(ai_agent_store_save(store, ids[i], in, &error));
		g_assert_no_error(error);
		out = ai_agent_store_load(store, ids[i], &error);
		g_assert_no_error(error);
		g_assert_true(g_variant_is_of_type(out, G_VARIANT_TYPE_VARDICT));
		{
			const gchar *text = NULL;
			gint64       n = 0;
			gboolean     yes = FALSE;

			g_assert_true(g_variant_lookup(out, "text", "&s", &text));
			g_assert_cmpstr(text, ==, "one \"two\"\n");
			g_assert_true(g_variant_lookup(out, "n", "x", &n));
			g_assert_cmpint(n, ==, 7);
			g_assert_true(g_variant_lookup(out, "yes", "b", &yes));
			g_assert_true(yes);
		}
	}

	/* Every id is a file in the directory, and comes back as it was. */
	listed = ai_agent_store_list(store, &error);
	g_assert_cmpuint(g_strv_length(listed), ==, 5);
	for (i = 0; ids[i] != NULL; i++)
		g_assert_true(g_strv_contains((const gchar * const *)listed, ids[i]));

	g_assert_cmpint(stat(fixture->dir, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0700);
	{
		g_autofree gchar *path = file_of(fixture, "agent-1.json");

		g_assert_cmpint(stat(path, &info), ==, 0);
		g_assert_cmpint(info.st_mode & 0777, ==, 0600);
	}

	g_assert_true(ai_agent_store_remove(store, "..", &error));
	g_assert_false(ai_agent_store_remove(store, "..", &error));
	g_assert_no_error(error);
}

static void
test_refusals(Fixture *fixture, gconstpointer data)
{
	AiAgentStore        *store = AI_AGENT_STORE(fixture->store);
	g_autoptr(GVariant)  in = record("a", "x");
	g_autofree gchar    *longest = g_strnfill(200, 'a');
	g_autofree gchar    *path = NULL;
	g_autofree gchar    *link = NULL;
	g_autofree gchar    *fifo = NULL;
	g_autoptr(GError)    error = NULL;

	(void)data;

	g_assert_null(ai_file_agent_store_new_for_session("../x"));
	g_assert_null(ai_file_agent_store_new_for_session(""));
	g_assert_false(ai_agent_store_save(store, longest, in, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_true(ai_agent_store_save(store, "a", in, NULL));

	/* A link may point anywhere, and a fifo would hold the reader. */
	path = file_of(fixture, "a.json");
	link = file_of(fixture, "b.json");
	fifo = file_of(fixture, "c.json");
	g_assert_cmpint(symlink(path, link), ==, 0);
	g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);
	g_assert_null(ai_agent_store_load(store, "b", &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_null(ai_agent_store_load(store, "c", &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	/* A record under another name is not that agent. */
	g_assert_cmpint(g_unlink(link), ==, 0);
	g_assert_cmpint(g_rename(path, link), ==, 0);
	g_assert_null(ai_agent_store_load(store, "b", &error));
	g_assert_nonnull(strstr(error->message, "holds agent 'a'"));
}

/* Two processes with one session: the second leaves it alone. */
static void
test_claim(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiFileAgentStore) second = ai_file_agent_store_new(fixture->dir);
	g_autoptr(AiBrigade)        brigade = local_brigade();
	g_autoptr(GVariant)         in = record("a", "x");
	g_autoptr(GAsyncResult)     result = NULL;
	g_autoptr(GError)           error = NULL;

	(void)data;
	g_assert_true(ai_agent_store_claim(AI_AGENT_STORE(fixture->store), &error));
	g_assert_true(ai_agent_store_claim(AI_AGENT_STORE(fixture->store), &error));
	g_assert_false(ai_agent_store_save(AI_AGENT_STORE(second), "a", in, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
	g_clear_error(&error);

	/* Nor does a brigade think the first one's agents were interrupted. */
	ai_brigade_set_store(brigade, AI_AGENT_STORE(second));
	ai_brigade_restore_async(brigade, NULL, keep_result, &result);
	spin_until(result != NULL);
	g_assert_cmpint(ai_brigade_restore_finish(brigade, result, &error), ==, -1);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);

	g_clear_object(&fixture->store);
	g_assert_true(ai_agent_store_claim(AI_AGENT_STORE(second), NULL));
}

/* ----------------------------------------------------------------
 * A brigade and its store
 * ---------------------------------------------------------------- */

static AiBrigade *
stored_brigade(Fixture *fixture)
{
	AiBrigade *brigade = local_brigade();

	g_clear_object(&fixture->store);
	fixture->store = ai_file_agent_store_new(fixture->dir);
	ai_brigade_set_store(brigade, AI_AGENT_STORE(fixture->store));
	return brigade;
}

static gint
restore(AiBrigade *brigade)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError)       error = NULL;
	gint                    n;

	ai_brigade_restore_async(brigade, NULL, keep_result, &result);
	spin_until(result != NULL);
	n = ai_brigade_restore_finish(brigade, result, &error);
	g_assert_no_error(error);
	return n;
}

static void
shut_down(AiBrigade *brigade)
{
	g_autoptr(GAsyncResult) result = NULL;

	ai_brigade_shutdown_async(brigade, 2000, keep_result, &result);
	spin_until(result != NULL);
	g_assert_true(ai_brigade_shutdown_finish(brigade, result, NULL));
}

/* A finished agent is all there afterwards, and can go on. */
static void
test_finished_survives(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiMockProvider) later = ai_mock_provider_new();
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new_empty();
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *news = NULL;
	g_autofree gchar         *before = NULL;
	g_autofree gchar         *after = NULL;
	AiBrigade                *brigade = stored_brigade(fixture);
	AiAgent                  *agent;
	GList                    *sent;

	(void)data;
	{
		g_autoptr(AiAgent) made = ai_agent_new("a", AI_PROVIDER(mock));

		ai_agent_set_description(made, "look");
		ai_agent_set_system_prompt(made, "be brief");
		ai_budget_set_max_turns(ai_agent_get_budget(made), 9);
		ai_mock_provider_set_usage(mock, 10, 5);
		ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\"/\"}");
		ai_mock_provider_push_text(mock, "found it");
		g_assert_true(ai_brigade_start(brigade, made, "where is it", NULL));
		spin_until(ai_brigade_is_settled(brigade, "a"));
		before = ai_transcript_to_text(ai_agent_get_transcript(made), 80);
	}
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);

	brigade = stored_brigade(fixture);
	g_assert_cmpint(restore(brigade), ==, 1);
	agent = ai_brigade_get(brigade, "a");
	g_assert_nonnull(agent);
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_DONE);
	g_assert_cmpstr(ai_agent_get_result(agent), ==, "found it");
	g_assert_cmpstr(ai_agent_get_description(agent), ==, "look");
	g_assert_cmpuint(ai_budget_get_turns(ai_agent_get_budget(agent)), ==, 2);
	g_assert_cmpuint(ai_budget_get_input_tokens(ai_agent_get_budget(agent)),
	                 ==, 20);
	g_assert_cmpuint(ai_budget_get_max_turns(ai_agent_get_budget(agent)), ==, 9);
	g_assert_cmpuint(g_list_length(ai_agent_get_history(agent)), ==, 4);
	after = ai_transcript_to_text(ai_agent_get_transcript(agent), 80);
	g_assert_cmpstr(after, ==, before);

	/* The news had not been collected, so it still is news -- once. */
	news = ai_brigade_take_finished(brigade);
	g_assert_cmpstr(news, ==, "a");

	/* Without somebody to say what it may do, it may do nothing. */
	g_assert_cmpint(ai_brigade_send(brigade, "a", "more", &error), ==,
	                AI_AGENT_SEND_FAILED);
	g_assert_nonnull(strstr(error->message, "read back from disk"));
	g_clear_error(&error);

	ai_agent_set_provider(agent, AI_PROVIDER(later));
	ai_agent_set_executor(agent, executor);
	g_assert_cmpint(ai_brigade_send(brigade, "a", "more", &error), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_brigade_is_settled(brigade, "a"));
	sent = ai_mock_provider_get_last_messages(later);
	g_assert_cmpuint(g_list_length(sent), ==, 5);
	assert_message(sent, 0, AI_ROLE_USER, "where is it");
	assert_message(sent, 4, AI_ROLE_USER, "more");
	g_assert_cmpstr(ai_mock_provider_get_last_system_prompt(later), ==,
	                "be brief");
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);

	/* And once is once across a restart. */
	brigade = stored_brigade(fixture);
	g_assert_cmpint(restore(brigade), ==, 1);
	g_clear_pointer(&news, g_free);
	news = ai_brigade_take_finished(brigade);
	g_assert_cmpstr(news, ==, "a");
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);
	brigade = stored_brigade(fixture);
	g_assert_cmpint(restore(brigade), ==, 1);
	g_assert_null(ai_brigade_take_finished(brigade));
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);
}

/*
 * A process that is killed: what was running comes back interrupted, with
 * the part of the run it had finished, and stays so.
 */
static void
test_killed(Fixture *fixture, gconstpointer data)
{
	AiBrigade                *brigade;
	g_autoptr(AiMockProvider) later = ai_mock_provider_new();
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new_empty();
	AiAgent                  *agent;
	GList                    *sent;
	pid_t                     pid;
	gint                      status;
	g_autofree gchar         *last = NULL;
	g_autofree gchar         *mark = file_of(fixture, "mark");

	(void)data;
	g_clear_object(&fixture->store);

	pid = fork();
	g_assert_cmpint(pid, >=, 0);

	if (pid == 0)
	{
		AiMockProvider *mock = ai_mock_provider_new();
		AiAgent        *running = ai_agent_new("a", AI_PROVIDER(mock));
		AiAgent        *queued = ai_agent_new("b", AI_PROVIDER(mock));

		brigade = stored_brigade(fixture);
		ai_brigade_set_max_concurrent(brigade, 1);
		ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\"/\"}");
		ai_brigade_start(brigade, running, "first", NULL);
		ai_brigade_start(brigade, queued, "second", NULL);
		spin_until(ai_mock_provider_get_call_count(mock) == 1);
		ai_mock_provider_set_delay_ms(mock, 60000);
		spin_until(ai_mock_provider_get_call_count(mock) == 2);
		ai_brigade_flush_store(brigade);
		_exit(0);
	}

	g_assert_cmpint(waitpid(pid, &status, 0), ==, pid);
	g_assert_cmpint(status, ==, 0);

	brigade = stored_brigade(fixture);
	g_assert_cmpint(restore(brigade), ==, 2);
	agent = ai_brigade_get(brigade, "a");
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_INTERRUPTED);
	g_assert_cmpint(ai_agent_get_state(ai_brigade_get(brigade, "b")), ==,
	                AI_AGENT_STATE_INTERRUPTED);

	/* Nothing starts it but somebody saying so. */
	spin_for(100);
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_INTERRUPTED);
	g_assert_cmpuint(ai_brigade_count_live(brigade), ==, 0);

	ai_agent_set_provider(agent, AI_PROVIDER(later));
	ai_agent_set_executor(agent, executor);
	g_assert_true(ai_brigade_resume(brigade, "a", NULL, NULL));
	g_assert_false(ai_brigade_resume(brigade, "a", NULL, NULL));
	spin_until(ai_brigade_is_settled(brigade, "a"));
	sent = ai_mock_provider_get_last_messages(later);
	assert_message(sent, 0, AI_ROLE_USER, "first");
	last = ai_message_get_text(g_list_last(sent)->data);
	g_assert_nonnull(strstr(last, "interrupted"));

	/* One that never began is asked what it was going to be. */
	agent = ai_brigade_get(brigade, "b");
	ai_agent_set_provider(agent, AI_PROVIDER(later));
	ai_agent_set_executor(agent, executor);
	g_assert_true(ai_brigade_resume(brigade, "b", NULL, NULL));
	spin_until(ai_brigade_is_settled(brigade, "b"));
	sent = ai_mock_provider_get_last_messages(later);
	g_assert_cmpuint(g_list_length(sent), ==, 1);
	assert_message(sent, 0, AI_ROLE_USER, "second");
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);
}

/* Closing the program is not deciding against its agents. */
static void
test_shutdown(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	AiBrigade                *brigade = stored_brigade(fixture);
	g_autoptr(AiAgent)        agent = ai_agent_new("a", AI_PROVIDER(mock));
	g_autoptr(GError)         error = NULL;

	(void)data;
	ai_mock_provider_set_delay_ms(mock, 50);
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	shut_down(brigade);
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_INTERRUPTED);
	g_assert_cmpint(ai_brigade_send(brigade, "a", "x", &error), ==,
	                AI_AGENT_SEND_FAILED);
	/* The reply that comes too late changes nothing. */
	spin_for(80);
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_INTERRUPTED);
	g_object_unref(brigade);

	brigade = stored_brigade(fixture);
	g_assert_cmpint(restore(brigade), ==, 1);
	g_assert_cmpint(ai_agent_get_state(ai_brigade_get(brigade, "a")), ==,
	                AI_AGENT_STATE_INTERRUPTED);
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);
}

/* One bad record costs itself, and is not thrown away. */
static void
test_bad_records(Fixture *fixture, gconstpointer data)
{
	static const gchar * const bad[] = {
		"", "{", "null", "[]", "7", "{}", "{\"version\":1}",
		"{\"version\":99,\"id\":\"x\"}",
		"{\"version\":\"1\",\"id\":7,\"history\":{}}",
		"{\"version\":1,\"id\":\"bad-8\",\"output_schema\":\"{\\\"pattern\\\":1}\"}",
		"\377\376"
	};
	/* Every member of the wrong type, and one good enough to read. */
	static const gchar *const odd =
		"{\"version\":1,\"id\":\"odd\",\"state\":4,\"history\":"
		"\"[1,null,{\\\"role\\\":3,\\\"content\\\":[7,{\\\"type\\\":\\\"text\\\","
		"\\\"text\\\":9}]}]\",\"tools\":[1,null,\"ls\"],\"turns\":-4,"
		"\"max_turns\":99999999999999,\"elapsed_ms\":9223372036854775807,"
		"\"collected\":\"no\",\"result\":null}";
	AiBrigade        *brigade;
	g_autofree gchar *odd_path = NULL;
	guint             i;

	(void)data;
	g_assert_cmpint(g_mkdir_with_parents(fixture->dir, 0700), ==, 0);
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autofree gchar *leaf = g_strdup_printf("bad-%u.json", i);
		g_autofree gchar *path = file_of(fixture, leaf);

		g_assert_true(g_file_set_contents(path, bad[i], -1, NULL));
	}
	odd_path = file_of(fixture, "odd.json");
	g_assert_true(g_file_set_contents(odd_path, odd, -1, NULL));

	brigade = stored_brigade(fixture);
	g_assert_cmpint(restore(brigade), ==, 1);
	g_assert_cmpint(ai_agent_get_state(ai_brigade_get(brigade, "odd")), ==,
	                AI_AGENT_STATE_INTERRUPTED);
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);

	{
		g_autofree gchar *path = file_of(fixture, "bad-7.json");

		g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
	}
}

/* Collecting keeps an agent, removing it does not. */
static void
test_collected_and_removed(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	AiBrigade                *brigade = stored_brigade(fixture);
	g_autoptr(GList)          collected = NULL;
	g_autofree gchar         *fresh = NULL;
	static const gchar *const ids[] = { "agent-1", "agent-2", NULL };
	guint                     i;

	(void)data;
	for (i = 0; ids[i] != NULL; i++)
	{
		g_autoptr(AiAgent) agent = ai_agent_new(ids[i], AI_PROVIDER(mock));

		g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
		spin_until(ai_brigade_is_settled(brigade, ids[i]));
	}
	g_free(ai_brigade_reap(brigade, "agent-1", NULL));
	g_assert_true(ai_brigade_remove(brigade, "agent-2"));
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);

	brigade = stored_brigade(fixture);
	g_assert_cmpint(restore(brigade), ==, 1);
	g_assert_null(ai_brigade_get(brigade, "agent-1"));
	collected = ai_brigade_list_collected(brigade);
	g_assert_cmpuint(g_list_length(collected), ==, 1);
	fresh = ai_brigade_generate_id(brigade, "agent");
	g_assert_cmpstr(fresh, !=, "agent-1");
	ai_brigade_flush_store(brigade);
	g_object_unref(brigade);
}

/*
 * The executor that has the brigade gives a restored agent its tools back:
 * those it had and no more, whatever the record or the agent file says
 * now, and with the person who is watching asked as before.
 */
static gint
deny(AiToolExecutor *executor, AiToolUse *use, gpointer user_data)
{
	(void)executor; (void)use;
	(*(guint *)user_data)++;
	return AI_TOOL_APPROVAL_DENY;
}

static void
test_revived_by_the_executor(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiToolExecutor) before = ai_tool_executor_new();
	g_autoptr(AiToolExecutor) after = ai_tool_executor_new();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	AiBrigade                *brigade = stored_brigade(fixture);
	g_autoptr(GError)         error = NULL;
	AiAgent                  *agent;
	GList                    *iter;
	guint                     asked = 0;
	guint                     n = 0;

	(void)data;
	ai_tool_executor_set_brigade(before, brigade);
	{
		g_autoptr(AiAgent) made = ai_tool_executor_create_agent(
			before, "ollama/m1", NULL, NULL, &error);

		g_assert_no_error(error);
		/* As an agent file that left these out would have. */
		ai_tool_executor_unregister(ai_agent_get_executor(made), "bash");
		ai_tool_executor_unregister(ai_agent_get_executor(made), "write");
		ai_agent_set_provider_name(made, "ollama");
		ai_agent_set_provider(made, AI_PROVIDER(mock));
		g_assert_true(ai_brigade_start(brigade, made, "go", NULL));
		spin_until(ai_brigade_is_settled(brigade, "agent-1"));
	}
	ai_brigade_flush_store(brigade);
	ai_tool_executor_set_brigade(before, NULL);
	g_object_unref(brigade);

	brigade = stored_brigade(fixture);
	ai_tool_executor_unregister(after, "grep");
	ai_tool_executor_set_brigade(after, brigade);
	g_signal_connect(after, "approval-requested", G_CALLBACK(deny), &asked);
	g_assert_cmpint(restore(brigade), ==, 1);
	agent = ai_brigade_get(brigade, "agent-1");
	ai_agent_set_provider(agent, AI_PROVIDER(mock));

	ai_mock_provider_push_tool_use(mock, "bash", "{\"command\":\"id\"}");
	ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\"/\"}");
	g_assert_cmpint(ai_brigade_send(brigade, "agent-1", "more", &error), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_brigade_is_settled(brigade, "agent-1"));
	g_assert_cmpuint(asked, ==, 2);

	for (iter = ai_tool_executor_get_tools(ai_agent_get_executor(agent));
	     iter != NULL; iter = iter->next)
	{
		const gchar *name = ai_tool_get_name(iter->data);

		g_assert_cmpstr(name, !=, "bash");
		g_assert_cmpstr(name, !=, "write");
		g_assert_cmpstr(name, !=, "grep");
		g_assert_cmpstr(name, !=, "agent_spawn");
		g_assert_cmpstr(name, !=, "agent_send");
		n++;
	}
	g_assert_cmpuint(n, >, 3);
	ai_brigade_flush_store(brigade);
	ai_tool_executor_set_brigade(after, NULL);
	g_object_unref(brigade);
}

/* ----------------------------------------------------------------
 * A slow disk
 * ---------------------------------------------------------------- */

#define SLOW_TYPE_STORE (slow_store_get_type())
G_DECLARE_FINAL_TYPE(SlowStore, slow_store, SLOW, STORE, GObject)

struct _SlowStore
{
	GObject parent_instance;
	gint    saves;
	gint    busy;
	gint    overlapped;
};

static void slow_iface_init(AiAgentStoreInterface *iface);

G_DEFINE_TYPE_WITH_CODE(SlowStore, slow_store, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_AGENT_STORE,
                                              slow_iface_init))

static void slow_store_class_init(SlowStoreClass *klass) { (void)klass; }
static void slow_store_init(SlowStore *self) { (void)self; }

static void
stall(SlowStore *self)
{
	if (g_atomic_int_add(&self->busy, 1) != 0)
		g_atomic_int_set(&self->overlapped, 1);
	g_usleep(150 * 1000);
	g_atomic_int_add(&self->busy, -1);
}

static gboolean
slow_save(AiAgentStore *store, const gchar *id, GVariant *value, GError **error)
{
	(void)id; (void)value; (void)error;
	stall(SLOW_STORE(store));
	g_atomic_int_inc(&SLOW_STORE(store)->saves);
	return TRUE;
}

static GVariant *
slow_load(AiAgentStore *store, const gchar *id, GError **error)
{
	(void)store; (void)id; (void)error;
	return NULL;
}

static gchar **
slow_list(AiAgentStore *store, GError **error)
{
	(void)error;
	stall(SLOW_STORE(store));
	return g_new0(gchar *, 1);
}

static gboolean
slow_remove(AiAgentStore *store, const gchar *id, GError **error)
{
	(void)id; (void)error;
	stall(SLOW_STORE(store));
	return TRUE;
}

static void
slow_iface_init(AiAgentStoreInterface *iface)
{
	iface->save = slow_save;
	iface->load = slow_load;
	iface->list = slow_list;
	iface->remove = slow_remove;
}

typedef struct
{
	gint64 last;
	gint64 worst;
} Heartbeat;

static gboolean
beat(gpointer user_data)
{
	Heartbeat *heart = user_data;
	gint64     now = g_get_monotonic_time();

	if (heart->last != 0) heart->worst = MAX(heart->worst, now - heart->last);
	heart->last = now;
	return G_SOURCE_CONTINUE;
}

static void
test_loop_keeps_beating(void)
{
	g_autoptr(SlowStore)      store = g_object_new(SLOW_TYPE_STORE, NULL);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	AiBrigade                *brigade = local_brigade();
	Heartbeat                 heart = { 0, 0 };
	guint                     source = g_timeout_add(5, beat, &heart);
	guint                     i;

	ai_brigade_set_store(brigade, AI_AGENT_STORE(store));
	g_assert_cmpint(restore(brigade), ==, 0);

	for (i = 0; i < 10; i++)
		ai_mock_provider_push_tool_use(mock, "nothing", "{}");
	for (i = 0; i < 3; i++)
	{
		g_autofree gchar  *id = g_strdup_printf("a%u", i);
		g_autoptr(AiAgent) agent = ai_agent_new(id, AI_PROVIDER(mock));

		g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	}
	spin_until(ai_brigade_is_settled(brigade, "a0") &&
	           ai_brigade_is_settled(brigade, "a1") &&
	           ai_brigade_is_settled(brigade, "a2"));
	ai_brigade_remove(brigade, "a1");
	shut_down(brigade);

	/* A single save is 150 ms; three agents' worth of turns is dozens. */
	g_assert_cmpint(heart.worst, <, 100 * 1000);
	g_assert_cmpint(g_atomic_int_get(&store->overlapped), ==, 0);
	g_assert_cmpint(g_atomic_int_get(&store->saves), >=, 2);
	g_assert_cmpint(g_atomic_int_get(&store->saves), <, 12);
	g_source_remove(source);
	g_object_unref(brigade);
}

#define ADD(path, func) \
	g_test_add("/ai-glib/agent-store/" path, Fixture, NULL, setup, func, teardown)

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

	/* First, before this process has a thread to lose by forking. */
	ADD("killed", test_killed);
	ADD("round-trip", test_round_trip);
	ADD("refusals", test_refusals);
	ADD("claim", test_claim);
	ADD("finished-survives", test_finished_survives);
	ADD("shutdown", test_shutdown);
	ADD("bad-records", test_bad_records);
	ADD("collected-and-removed", test_collected_and_removed);
	ADD("revived-by-the-executor", test_revived_by_the_executor);
	g_test_add_func("/ai-glib/agent-store/loop-keeps-beating",
	                test_loop_keeps_beating);

	status = g_test_run();
	g_assert_cmpint(g_chdir("/"), ==, 0);
	remove_tree(home);
	return status;
}
