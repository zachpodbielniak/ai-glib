/*
 * test-agent-group.c - Sandboxes, and one prompt to several agents
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The sandbox here is a mock that makes a directory and writes down what
 * is asked of it.  What matters is the book-keeping: every sandbox that is
 * made is taken away exactly once whichever way its agent ended, never
 * while the agent is still in it, and never on the loop; and deciding a
 * group loses nothing until the choice is safe.
 */

#include "agent-test-util.h"

/* ----------------------------------------------------------------
 * A sandbox
 * ---------------------------------------------------------------- */

#define MOCK_TYPE_SANDBOX (mock_sandbox_get_type())
G_DECLARE_FINAL_TYPE(MockSandbox, mock_sandbox, MOCK, SANDBOX, GObject)

struct _MockSandbox
{
	GObject parent_instance;

	GMutex    lock;
	gchar    *top;
	GString  *log;             /* "prepare a\n" ... */
	GThread  *loop;
	guint     slow_ms;
	gboolean  fail_prepare;
	gboolean  fail_keep;
	guint     made;
	guint     open;            /* made and not taken away */
};

static void sandbox_iface_init(AiAgentIsolationInterface *iface);

G_DEFINE_TYPE_WITH_CODE(MockSandbox, mock_sandbox, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_AGENT_ISOLATION,
                                              sandbox_iface_init))

static void
mock_sandbox_finalize(GObject *object)
{
	MockSandbox *self = MOCK_SANDBOX(object);

	remove_tree(self->top);
	g_free(self->top);
	g_string_free(self->log, TRUE);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(mock_sandbox_parent_class)->finalize(object);
}

static void
mock_sandbox_class_init(MockSandboxClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = mock_sandbox_finalize;
}

static void
mock_sandbox_init(MockSandbox *self)
{
	g_mutex_init(&self->lock);
	self->top = g_dir_make_tmp("ai-agent-sandbox-XXXXXX", NULL);
	self->log = g_string_new(NULL);
	self->loop = g_thread_self();
}

static gchar *
place(MockSandbox *self, AiAgent *agent)
{
	return g_build_filename(self->top, ai_agent_get_id(agent), NULL);
}

static void
note(MockSandbox *self, const gchar *what, AiAgent *agent)
{
	/* The whole point of a worker thread. */
	g_assert_true(g_thread_self() != self->loop);
	if (self->slow_ms > 0) g_usleep(self->slow_ms * 1000);
	g_mutex_lock(&self->lock);
	g_string_append_printf(self->log, "%s %s\n", what, ai_agent_get_id(agent));
	g_mutex_unlock(&self->lock);
}

static gboolean
sandbox_prepare(AiAgentIsolation *isolation, AiAgent *agent, gchar **cwd,
                GHashTable **env, GError **error)
{
	MockSandbox      *self = MOCK_SANDBOX(isolation);
	g_autofree gchar *path = place(self, agent);

	note(self, "prepare", agent);
	if (self->fail_prepare)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_TOOL_ERROR, "no room");
		return FALSE;
	}

	g_assert_cmpint(g_mkdir(path, 0700), ==, 0);
	g_atomic_int_inc(&self->made);
	g_atomic_int_inc(&self->open);
	*cwd = g_steal_pointer(&path);
	*env = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(*env, g_strdup("IN_SANDBOX"), g_strdup("yes"));
	return TRUE;
}

static void
sandbox_teardown(AiAgentIsolation *isolation, AiAgent *agent)
{
	MockSandbox      *self = MOCK_SANDBOX(isolation);
	g_autofree gchar *path = place(self, agent);

	note(self, "teardown", agent);
	if (!g_file_test(path, G_FILE_TEST_IS_DIR)) return;
	remove_tree(path);
	g_atomic_int_add(&self->open, -1);
}

static gboolean
sandbox_keep(AiAgentIsolation *isolation, AiAgent *agent, GError **error)
{
	MockSandbox *self = MOCK_SANDBOX(isolation);

	note(self, "keep", agent);
	if (self->fail_keep)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_TOOL_ERROR, "conflict");
		return FALSE;
	}
	return TRUE;
}

static gboolean
sandbox_diffstat(AiAgentIsolation *isolation, AiAgent *agent, guint *files,
                 guint *added, guint *removed)
{
	note(MOCK_SANDBOX(isolation), "measure", agent);
	*files = 2;
	*added = 21;
	*removed = 6;
	return TRUE;
}

static void
sandbox_iface_init(AiAgentIsolationInterface *iface)
{
	iface->prepare = sandbox_prepare;
	iface->teardown = sandbox_teardown;
	iface->keep = sandbox_keep;
	iface->get_diffstat = sandbox_diffstat;
}

static gchar *
log_of(MockSandbox *self)
{
	gchar *log;

	g_mutex_lock(&self->lock);
	log = g_strdup(self->log->str);
	g_mutex_unlock(&self->lock);
	return log;
}

static guint
count(MockSandbox *self, const gchar *what)
{
	g_autofree gchar *log = log_of(self);
	const gchar      *p = log;
	guint             n = 0;

	while ((p = strstr(p, what)) != NULL)
	{
		n++;
		p++;
	}
	return n;
}

static AiBrigade *
sandboxed_brigade(MockSandbox **out)
{
	AiBrigade *brigade = local_brigade();

	*out = g_object_new(MOCK_TYPE_SANDBOX, NULL);
	ai_brigade_set_isolation(brigade, AI_AGENT_ISOLATION(*out));
	return brigade;
}

/* ----------------------------------------------------------------
 * One agent
 * ---------------------------------------------------------------- */

/* Made before the run, used by it, measured and gone after it; and again
 * for a follow-up. */
static void
test_around_a_run(void)
{
	g_autoptr(MockSandbox)    sandbox = NULL;
	g_autoptr(AiBrigade)      brigade = sandboxed_brigade(&sandbox);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        agent = ai_agent_new("a", AI_PROVIDER(mock));
	g_autofree gchar         *path = place(sandbox, agent);
	g_autofree gchar         *log = NULL;
	guint                     files = 0;
	guint                     added = 0;
	GList                    *sent;
	g_autofree gchar         *json = NULL;

	ai_agent_set_isolated(agent, TRUE);
	ai_mock_provider_push_tool_use(mock, "bash", "{\"command\":\"pwd\"}");
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_STARTING);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, 0);

	spin_until(ai_agent_get_state(agent) == AI_AGENT_STATE_DONE &&
	           g_atomic_int_get(&sandbox->open) == 0 &&
	           ai_agent_get_diffstat(agent, &files, &added, NULL));
	g_assert_cmpuint(files, ==, 2);
	g_assert_cmpuint(added, ==, 21);
	log = log_of(sandbox);
	g_assert_cmpstr(log, ==, "prepare a\nmeasure a\nteardown a\n");

	/* Its tools ran there. */
	sent = ai_mock_provider_get_last_messages(mock);
	{
		g_autoptr(JsonNode) node = ai_message_to_json(g_list_last(sent)->data);

		json = json_to_string(node, FALSE);
		g_assert_nonnull(strstr(json, path));
	}

	g_assert_cmpint(ai_brigade_send(brigade, "a", "more", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(count(sandbox, "teardown a") == 2);
	g_assert_cmpuint(count(sandbox, "prepare a"), ==, 2);
	g_assert_cmpuint(ai_agent_get_run_count(agent), ==, 2);
	spin_for(20);
}

/* A follow-up that comes while the last sandbox is being taken away waits
 * for that, and for its own. */
static void
test_follow_up_during_teardown(void)
{
	g_autoptr(MockSandbox)    sandbox = NULL;
	g_autoptr(AiBrigade)      brigade = sandboxed_brigade(&sandbox);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        agent = ai_agent_new("a", AI_PROVIDER(mock));
	g_autofree gchar         *log = NULL;

	sandbox->slow_ms = 20;
	ai_agent_set_isolated(agent, TRUE);
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	spin_until(ai_agent_get_state(agent) == AI_AGENT_STATE_DONE);
	g_assert_cmpint(ai_brigade_send(brigade, "a", "more", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_agent_get_run_count(agent) == 2 &&
	           ai_agent_get_state(agent) == AI_AGENT_STATE_DONE);
	spin_until(count(sandbox, "teardown a") == 2);
	log = log_of(sandbox);
	g_assert_cmpstr(log, ==,
		"prepare a\nmeasure a\nteardown a\nprepare a\nmeasure a\nteardown a\n");
	spin_for(20);
}

typedef enum { FAIL_PREPARE, CANCEL_EARLY, CANCEL_LATE, PROVIDER_ERROR,
               DROP_BRIGADE, REMOVE } Exit;

/* Whichever way it ends. */
static void
test_exits(gconstpointer data)
{
	Exit                      how = GPOINTER_TO_INT(data);
	MockSandbox              *sandbox = NULL;
	AiBrigade                *brigade = sandboxed_brigade(&sandbox);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        agent = ai_agent_new("a", AI_PROVIDER(mock));

	sandbox->slow_ms = 10;
	sandbox->fail_prepare = how == FAIL_PREPARE;
	ai_mock_provider_set_delay_ms(mock, 30);
	if (how == PROVIDER_ERROR) ai_mock_provider_push_error(mock, "no");

	ai_agent_set_isolated(agent, TRUE);
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));

	if (how == CANCEL_EARLY) ai_agent_cancel(agent);
	if (how == CANCEL_LATE || how == DROP_BRIGADE || how == REMOVE)
		spin_until(ai_agent_get_state(agent) == AI_AGENT_STATE_RUNNING);
	if (how == CANCEL_LATE) ai_agent_cancel(agent);
	if (how == REMOVE)
	{
		ai_agent_cancel(agent);
		g_assert_true(ai_brigade_remove(brigade, "a"));
	}
	if (how == DROP_BRIGADE) g_clear_object(&brigade);

	spin_until(count(sandbox, "teardown a") == 1);
	spin_until(g_atomic_int_get(&sandbox->open) == 0);
	g_assert_cmpuint(count(sandbox, "prepare a"), ==, 1);

	if (how == FAIL_PREPARE)
	{
		spin_until(ai_agent_get_state(agent) == AI_AGENT_STATE_FAILED);
		g_assert_nonnull(strstr(ai_agent_get_error(agent)->message, "no room"));
		g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, 0);
	}
	if (how == CANCEL_EARLY)
		g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, 0);

	spin_for(60);
	g_assert_cmpuint(count(sandbox, "teardown a"), ==, 1);
	g_clear_object(&brigade);
	spin_for(20);
	g_object_unref(sandbox);
}

/* An agent that was to be kept apart is not run in the open. */
static void
test_no_sandbox_is_a_failure(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgent)        agent = ai_agent_new("a", AI_PROVIDER(mock));

	ai_agent_set_isolated(agent, TRUE);
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	g_assert_cmpint(ai_agent_get_state(agent), ==, AI_AGENT_STATE_FAILED);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, 0);
}

/* ----------------------------------------------------------------
 * Several
 * ---------------------------------------------------------------- */

static void
on_settled(AiBrigade *brigade, const gchar *id, gpointer user_data)
{
	(void)brigade;
	g_assert_cmpstr(id, ==, "group-1");
	(*(guint *)user_data)++;
}

static AiAgentGroup *
fan_out(AiBrigade *brigade, AiMockProvider *mock, gboolean isolate)
{
	g_autolist(AiAgent) agents = NULL;
	g_autoptr(GError)   error = NULL;
	AiAgentGroup       *group;
	guint               i;

	for (i = 0; i < 3; i++)
	{
		g_autofree gchar *id = g_strdup_printf("a%u", i);
		AiAgent          *agent = ai_agent_new(id, AI_PROVIDER(mock));

		ai_agent_set_model(agent, i == 0 ? "big" : NULL);
		agents = g_list_append(agents, agent);
	}

	group = ai_brigade_fan_out(brigade, agents, "write it", isolate, &error);
	g_assert_no_error(error);
	return group;
}

static gboolean
keep(AiBrigade *brigade, const gchar *group, const gchar *agent,
     GError **error)
{
	g_autoptr(GAsyncResult) result = NULL;

	ai_brigade_keep_async(brigade, group, agent, NULL, keep_result, &result);
	spin_until(result != NULL);
	return ai_brigade_keep_finish(brigade, result, error);
}

static void
test_compare_and_keep(void)
{
	g_autoptr(MockSandbox)    sandbox = NULL;
	g_autoptr(AiBrigade)      brigade = sandboxed_brigade(&sandbox);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiPriceTable)   prices = ai_price_table_new();
	g_autoptr(AiAgentGroup)   group = NULL;
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *summary = NULL;
	g_autofree gchar         *after = NULL;
	g_auto(GStrv)             lines = NULL;
	AiAgent                  *winner;
	guint                     settled = 0;

	g_signal_connect(brigade, "group-settled", G_CALLBACK(on_settled), &settled);
	ai_price_table_set(prices, "big", 100.0, 100.0);
	ai_brigade_set_price_table(brigade, prices);
	ai_brigade_set_max_concurrent(brigade, 2);
	ai_mock_provider_set_usage(mock, 90, 10);

	group = g_object_ref(fan_out(brigade, mock, TRUE));
	g_assert_false(ai_agent_group_is_settled(group));
	g_assert_false(keep(brigade, "group-1", "a1", &error));
	g_assert_nonnull(strstr(error->message, "not finished"));
	g_clear_error(&error);

	spin_until(settled == 1);
	spin_until(count(sandbox, "measure") == 3);
	spin_for(20);

	/* What there is to choose from is still there. */
	g_assert_cmpuint(count(sandbox, "teardown"), ==, 0);
	g_assert_cmpint(g_atomic_int_get(&sandbox->open), ==, 3);

	summary = ai_agent_group_dup_summary(group);
	lines = g_strsplit(summary, "\n", -1);
	g_assert_cmpuint(g_strv_length(lines), ==, 5);
	g_assert_true(g_str_has_prefix(lines[0], "  agent  target"));
	g_assert_nonnull(strstr(lines[1], "mock/big"));
	g_assert_nonnull(strstr(lines[1], "done"));
	g_assert_nonnull(strstr(lines[1], "90/10"));
	g_assert_nonnull(strstr(lines[1], "$0.0100"));
	g_assert_nonnull(strstr(lines[1], "2 files +21-6"));
	/* No price is not no cost. */
	g_assert_nonnull(strstr(lines[2], " -  "));
	g_assert_null(strstr(lines[2], "$"));

	/* A choice that cannot be carried out changes nothing. */
	sandbox->fail_keep = TRUE;
	g_assert_false(keep(brigade, "group-1", "a1", &error));
	g_assert_nonnull(strstr(error->message, "conflict"));
	g_clear_error(&error);
	g_assert_cmpuint(count(sandbox, "teardown"), ==, 0);
	g_assert_null(ai_agent_group_get_kept(group));
	g_assert_nonnull(ai_brigade_get(brigade, "a0"));

	sandbox->fail_keep = FALSE;
	g_assert_true(keep(brigade, "group-1", "a1", &error));
	g_assert_no_error(error);
	spin_until(g_atomic_int_get(&sandbox->open) == 0);
	spin_until(ai_brigade_get(brigade, "a0") == NULL &&
	           ai_brigade_get(brigade, "a2") == NULL);
	g_assert_cmpuint(count(sandbox, "teardown"), ==, 3);
	g_assert_cmpuint(count(sandbox, "keep a1"), ==, 2);

	/* The comparison outlives the ones that lost. */
	g_assert_cmpstr(ai_agent_group_get_kept(group), ==, "a1");
	after = ai_agent_group_dup_summary(group);
	g_assert_nonnull(strstr(after, "* a1"));
	g_assert_nonnull(strstr(after, "  a0"));
	g_assert_false(keep(brigade, "group-1", "a1", &error));
	g_assert_nonnull(strstr(error->message, "has been decided"));

	/* And the one that won goes on where its work went. */
	winner = ai_brigade_get(brigade, "a1");
	g_assert_false(ai_agent_get_isolated(winner));
	g_assert_cmpint(ai_brigade_send(brigade, "a1", "polish it", NULL), ==,
	                AI_AGENT_SEND_STARTED);
	spin_until(ai_brigade_is_settled(brigade, "a1"));
	g_assert_cmpuint(count(sandbox, "prepare a1"), ==, 1);
	g_assert_cmpuint(settled, ==, 1);
}

/* None of them, and while they are still at it. */
static void
test_keep_none(void)
{
	g_autoptr(MockSandbox)    sandbox = NULL;
	g_autoptr(AiBrigade)      brigade = sandboxed_brigade(&sandbox);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(GError)         error = NULL;

	ai_mock_provider_set_delay_ms(mock, 30);
	fan_out(brigade, mock, TRUE);
	spin_until(ai_mock_provider_get_call_count(mock) == 3);
	g_assert_true(keep(brigade, "group-1", NULL, &error));
	g_assert_null(ai_brigade_list_groups(brigade));
	spin_until(g_atomic_int_get(&sandbox->open) == 0);
	spin_until(ai_brigade_get(brigade, "a0") == NULL &&
	           ai_brigade_get(brigade, "a1") == NULL &&
	           ai_brigade_get(brigade, "a2") == NULL);
	g_assert_cmpuint(count(sandbox, "teardown"), ==, 3);
	g_assert_false(keep(brigade, "group-1", NULL, &error));
	spin_for(50);
}

static void
keep_done(GObject *source, GAsyncResult *result, gpointer data)
{
	(void)source;
	*(GAsyncResult **)data = g_object_ref(result);
}

/* "Everybody has answered" is said before the work has been measured.  A
 * choice made then is carried out a moment later and not refused; one that is
 * taken back, or whose agent goes, throws nothing away. */
static void
test_keep_at_once(gconstpointer data)
{
	gint                      mode = GPOINTER_TO_INT(data);   /* 0 plain, 1 cancelled, 2 removed */
	g_autoptr(MockSandbox)    sandbox = NULL;
	g_autoptr(AiBrigade)      brigade = sandboxed_brigade(&sandbox);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiAgentGroup)   group = NULL;
	g_autoptr(GCancellable)   cancel = g_cancellable_new();
	g_autoptr(GAsyncResult)   first = NULL;
	g_autoptr(GAsyncResult)   second = NULL;
	g_autoptr(GError)         error = NULL;
	guint                     settled = 0;

	sandbox->slow_ms = 150;
	g_signal_connect(brigade, "group-settled", G_CALLBACK(on_settled), &settled);
	group = g_object_ref(fan_out(brigade, mock, TRUE));
	spin_until(settled == 1);
	ai_brigade_keep_async(brigade, "group-1", "a1", cancel, keep_done, &first);
	ai_brigade_keep_async(brigade, "group-1", "a1", NULL, keep_done, &second);
	spin_until(second != NULL);
	g_assert_false(ai_brigade_keep_finish(brigade, second, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
	g_clear_error(&error);
	g_assert_null(first);
	g_assert_cmpuint(count(sandbox, "keep"), ==, 0);

	if (mode == 1)
		g_cancellable_cancel(cancel);
	else if (mode == 2)
		ai_brigade_remove(brigade, "a1");
	spin_until(first != NULL);
	if (mode == 0)
	{
		g_assert_true(ai_brigade_keep_finish(brigade, first, &error));
		g_assert_no_error(error);
		g_assert_cmpstr(ai_agent_group_get_kept(group), ==, "a1");
		g_assert_cmpuint(count(sandbox, "keep"), ==, 1);
		spin_until(g_atomic_int_get(&sandbox->open) == 0);
	}
	else
	{
		g_assert_false(ai_brigade_keep_finish(brigade, first, &error));
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
		g_assert_null(ai_agent_group_get_kept(group));
		g_assert_cmpuint(count(sandbox, "keep"), ==, 0);
		g_assert_nonnull(ai_brigade_get_group(brigade, "group-1"));
	}
	spin_for(400);
}

/* Everything that can be checked is checked before anybody is asked. */
static void
test_targets(void)
{
	static const gchar * const good[] = {
		"ollama/llama3.2", "claude-code/ollama/qwen3", NULL
	};
	static const gchar * const bad[] = { "ollama", "gpt5", NULL };
	static const gchar * const many[] = {
		"ollama", "ollama", "ollama", "ollama", "ollama", "ollama", "ollama",
		"ollama", "ollama", NULL
	};
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new();
	g_autoptr(GError)         error = NULL;
	AiAgentGroup             *group;
	g_autoptr(GList)          agents = NULL;
	g_autofree gchar         *one = NULL;
	g_autofree gchar         *two = NULL;

	g_assert_null(ai_tool_executor_fan_out(executor, "x", good, FALSE, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	ai_tool_executor_set_brigade(executor, brigade);
	g_assert_null(ai_tool_executor_fan_out(executor, "x", bad, FALSE, &error));
	g_assert_nonnull(strstr(error->message, "gpt5"));
	g_clear_error(&error);
	g_assert_null(ai_brigade_list(brigade));
	g_assert_null(ai_tool_executor_fan_out(executor, "x", many, FALSE, &error));
	g_assert_nonnull(strstr(error->message, "at most"));
	g_clear_error(&error);
	g_assert_null(ai_tool_executor_fan_out(executor, "x", good, TRUE, &error));
	g_assert_nonnull(strstr(error->message, "no sandbox"));
	g_clear_error(&error);

	/* Held back, so that nothing here calls anybody. */
	{
		g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
		g_autoptr(AiAgent)        first = ai_agent_new("first", AI_PROVIDER(mock));

		ai_mock_provider_set_delay_ms(mock, 20);
		ai_brigade_set_max_concurrent(brigade, 1);
		g_assert_true(ai_brigade_start(brigade, first, "go", NULL));
		group = ai_tool_executor_fan_out(executor, "x", good, FALSE, &error);
		g_assert_no_error(error);
		agents = ai_agent_group_list_agents(group);
		one = ai_agent_dup_target(agents->data);
		two = ai_agent_dup_target(agents->next->data);
		g_assert_cmpstr(one, ==, "ollama/llama3.2");
		g_assert_cmpstr(two, ==, "claude-code/ollama/qwen3");
		ai_brigade_cancel_all(brigade);
		spin_for(40);
	}
}

/* ----------------------------------------------------------------
 * What is offered
 * ---------------------------------------------------------------- */

static gchar *
spawn_schema(AiToolExecutor *executor)
{
	GList *iter;

	for (iter = ai_tool_executor_get_tools(executor); iter != NULL;
	     iter = iter->next)
	{
		if (g_strcmp0(ai_tool_get_name(iter->data), "agent_spawn") == 0)
		{
			g_autoptr(JsonNode) node = ai_tool_get_parameters_json(iter->data);

			return json_to_string(node, FALSE);
		}
	}
	return g_strdup("");
}

static gchar *
host_spawn(AiToolUse *use, GCancellable *cancellable, GError **error,
           gpointer user_data)
{
	(void)use; (void)cancellable; (void)error; (void)user_data;
	return g_strdup("the host's");
}

/* A model is offered a sandbox or a machine only where there is one, and a
 * host's own say over the tool survives the change. */
static void
test_offered_where_there_is_one(void)
{
	g_autoptr(AiBrigade)      brigade = local_brigade();
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new();
	g_autoptr(MockSandbox)    sandbox = g_object_new(MOCK_TYPE_SANDBOX, NULL);
	g_autoptr(AiLocalWorker)  other = ai_local_worker_new();
	g_autoptr(AiTool)         tool = ai_tool_new("agent_spawn", "mine");
	g_autoptr(AiToolUse)      use = NULL;
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *plain = NULL;
	g_autofree gchar         *full = NULL;
	g_autofree gchar         *gone = NULL;
	g_autofree gchar         *out = NULL;

	ai_tool_executor_set_brigade(executor, brigade);
	plain = spawn_schema(executor);
	g_assert_null(strstr(plain, "isolate"));
	g_assert_null(strstr(plain, "machine"));

	ai_brigade_set_isolation(brigade, AI_AGENT_ISOLATION(sandbox));
	g_assert_false(ai_brigade_add_machine(brigade, "-oProxyCommand=x",
	                                      AI_AGENT_WORKER(other), &error));
	g_clear_error(&error);
	g_assert_true(ai_brigade_add_machine(brigade, "build-box",
	                                     AI_AGENT_WORKER(other), &error));
	full = spawn_schema(executor);
	g_assert_nonnull(strstr(full, "isolate"));
	g_assert_nonnull(strstr(full, "build-box"));

	/* A machine is one the person named, never an address. */
	use = ai_tool_use_new_from_json_string("t", "agent_spawn",
		"{\"prompt\":\"x\",\"machine\":\"evil.example.com\"}");
	g_assert_null(ai_tool_executor_execute(executor, use, NULL, &error));
	g_assert_nonnull(strstr(error->message, "Available: build-box"));
	g_clear_error(&error);

	ai_tool_executor_register_callback(executor, tool, host_spawn, NULL, NULL);
	ai_brigade_set_isolation(brigade, NULL);
	out = ai_tool_executor_execute(executor, use, NULL, &error);
	g_assert_cmpstr(out, ==, "the host's");
	ai_tool_executor_unregister(executor, "agent_spawn");
	ai_brigade_set_isolation(brigade, AI_AGENT_ISOLATION(sandbox));
	gone = spawn_schema(executor);
	g_assert_cmpstr(gone, ==, "");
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

	g_test_add_func("/ai-glib/agent-sandbox/around-a-run", test_around_a_run);
	g_test_add_func("/ai-glib/agent-sandbox/follow-up-during-teardown", test_follow_up_during_teardown);
	g_test_add_data_func("/ai-glib/agent-sandbox/exit/prepare-fails", GINT_TO_POINTER(FAIL_PREPARE), test_exits);
	g_test_add_data_func("/ai-glib/agent-sandbox/exit/cancelled-early", GINT_TO_POINTER(CANCEL_EARLY), test_exits);
	g_test_add_data_func("/ai-glib/agent-sandbox/exit/cancelled-late", GINT_TO_POINTER(CANCEL_LATE), test_exits);
	g_test_add_data_func("/ai-glib/agent-sandbox/exit/provider-error", GINT_TO_POINTER(PROVIDER_ERROR), test_exits);
	g_test_add_data_func("/ai-glib/agent-sandbox/exit/brigade-dropped", GINT_TO_POINTER(DROP_BRIGADE), test_exits);
	g_test_add_data_func("/ai-glib/agent-sandbox/exit/removed", GINT_TO_POINTER(REMOVE), test_exits);
	g_test_add_func("/ai-glib/agent-sandbox/none-is-a-failure", test_no_sandbox_is_a_failure);
	g_test_add_func("/ai-glib/agent-group/compare-and-keep", test_compare_and_keep);
	g_test_add_func("/ai-glib/agent-group/keep-none", test_keep_none);
	g_test_add_data_func("/ai-glib/agent-group/keep-at-once", GINT_TO_POINTER(0), test_keep_at_once);
	g_test_add_data_func("/ai-glib/agent-group/keep-at-once/cancelled", GINT_TO_POINTER(1), test_keep_at_once);
	g_test_add_data_func("/ai-glib/agent-group/keep-at-once/removed", GINT_TO_POINTER(2), test_keep_at_once);
	g_test_add_func("/ai-glib/agent-group/targets", test_targets);
	g_test_add_func("/ai-glib/agent-group/offered", test_offered_where_there_is_one);

	status = g_test_run();
	g_assert_cmpint(g_chdir("/"), ==, 0);
	remove_tree(home);
	return status;
}
