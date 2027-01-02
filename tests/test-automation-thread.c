/*
 * test-automation-thread.c - Headless threads, run in this process
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * AiThreadRunner blocks on a context of its own, so each test runs it on
 * a thread and talks to it the way `ai thread` does: through the inbox
 * and the record. The model is a scripted one below, or a stub `claude`.
 */

#include <ai-glib.h>

#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-thread-private.h"

static gchar *sandbox = NULL;
static gchar *work = NULL;

/*
 * AiMockProvider answers from the global default context; a runner has one
 * of its own, so its replies would never come. This is the same idea on
 * whatever context asked, and it stops when it is cancelled.
 */
#define TEST_TYPE_MODEL (test_model_get_type())
G_DECLARE_FINAL_TYPE(TestModel, test_model, TEST, MODEL, GObject)

struct _TestModel
{
	GObject      parent_instance;
	GAsyncQueue *script;    /* AiResponse */
	guint        delay_ms;
	gint         calls;
	gchar       *system_prompt;
	GList       *messages;
};

static void
test_model_provider_init(AiProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestModel, test_model, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER, test_model_provider_init))

static void
test_model_finalize(GObject *object)
{
	TestModel *self = TEST_MODEL(object);

	g_async_queue_unref(self->script);
	g_free(self->system_prompt);
	g_list_free_full(self->messages, g_object_unref);
	G_OBJECT_CLASS(test_model_parent_class)->finalize(object);
}

static void
test_model_class_init(TestModelClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = test_model_finalize;
}

static void
test_model_init(TestModel *self)
{
	self->script = g_async_queue_new_full(g_object_unref);
}

static void
model_push(TestModel *self, AiContentBlock *block)
{
	AiResponse *response = ai_response_new("r", "test");

	ai_response_add_content_block(response, block);
	g_async_queue_push(self->script, response);
}

static void
model_push_text(TestModel *self, const gchar *text)
{
	model_push(self, AI_CONTENT_BLOCK(ai_text_content_new(text)));
}

static void
model_push_tool(TestModel *self, const gchar *name, const gchar *input)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(AiToolUse)  use = NULL;

	g_assert_true(json_parser_load_from_data(parser, input, -1, NULL));
	use = ai_tool_use_new("call", name, json_parser_get_root(parser));
	model_push(self, AI_CONTENT_BLOCK(g_steal_pointer(&use)));
}

static gboolean
model_answer(gpointer data)
{
	GTask      *task = data;
	TestModel  *self = g_task_get_source_object(task);
	AiResponse *response;

	if (g_task_return_error_if_cancelled(task))
		return G_SOURCE_REMOVE;

	response = g_async_queue_try_pop(self->script);

	if (response == NULL)
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_SERVER_ERROR, "the script is over");
	else
		g_task_return_pointer(task, response, g_object_unref);

	return G_SOURCE_REMOVE;
}

static gboolean
model_cancelled(GCancellable *cancellable, gpointer data)
{
	(void)cancellable;
	return model_answer(data);
}

static void
model_chat_async(AiProvider *provider, GList *messages, const gchar *system_prompt, gint max_tokens, GList *tools,
                 GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	TestModel          *self = TEST_MODEL(provider);
	GTask              *task = g_task_new(self, cancellable, callback, user_data);
	g_autoptr(GSource)  source = NULL;

	(void)max_tokens;
	(void)tools;
	g_atomic_int_inc(&self->calls);
	g_free(self->system_prompt);
	self->system_prompt = g_strdup(system_prompt);
	g_list_free_full(self->messages, g_object_unref);
	self->messages = g_list_copy_deep(messages, (GCopyFunc)(void (*)(void))g_object_ref, NULL);

	if (self->delay_ms > 0)
	{
		/* Nothing answers before the delay but a cancel. */
		source = g_cancellable_source_new(cancellable);
		g_source_set_callback(source, G_SOURCE_FUNC(model_cancelled), task, g_object_unref);
	}
	else
	{
		source = g_idle_source_new();
		g_source_set_callback(source, model_answer, task, g_object_unref);
	}

	g_source_attach(source, g_main_context_get_thread_default());
}

static AiResponse *
model_chat_finish(AiProvider *provider, GAsyncResult *result, GError **error)
{
	(void)provider;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static AiProviderType
model_type(AiProvider *provider)
{
	(void)provider;
	return AI_PROVIDER_OPENAI;
}

static const gchar *
model_name(AiProvider *provider)
{
	(void)provider;
	return "test";
}

static void
test_model_provider_init(AiProviderInterface *iface)
{
	iface->get_provider_type = model_type;
	iface->get_name = model_name;
	iface->get_default_model = model_name;
	iface->chat_async = model_chat_async;
	iface->chat_finish = model_chat_finish;
}

typedef struct
{
	gchar          *store;
	gchar          *registry;
	gchar          *id;
	TestModel      *mock;
	GCancellable   *cancellable;
	GThread        *thread;
	GError         *error;
	gboolean        ok;
} Fixture;

static void
set_up(Fixture *f, gconstpointer data)
{
	static guint              n = 0;
	g_autoptr(AiThreadRecord) record = ai_thread_record_new(work, g_get_real_time());
	g_autoptr(GError)         error = NULL;

	f->store = g_strdup_printf("%s/threads-%u", sandbox, ++n);
	f->registry = g_strdup_printf("%s/registry-%u", sandbox, n);
	f->id = g_strdup(ai_thread_record_get_id(record));
	f->mock = g_object_new(TEST_TYPE_MODEL, NULL);
	f->cancellable = g_cancellable_new();

	if (data != NULL)
		g_object_set(record, "provider", "claude-code", NULL);

	g_assert_true(ai_thread_record_save(record, f->store, &error));
}

static void
tear_down(Fixture *f, gconstpointer data)
{
	(void)data;
	g_assert_null(f->thread);
	g_clear_error(&f->error);
	g_object_unref(f->mock);
	g_object_unref(f->cancellable);
	g_free(f->store);
	g_free(f->registry);
	g_free(f->id);
}

static gpointer
run_thread(gpointer data)
{
	Fixture                  *f = data;
	g_autoptr(AiThreadRunner) runner = ai_thread_runner_new(f->store, f->id);

	g_object_set(runner, "provider", f->mock, "registry", f->registry, NULL);
	f->ok = ai_thread_runner_run(runner, f->cancellable, &f->error);
	return NULL;
}

static void
run(Fixture *f)
{
	f->thread = g_thread_new("runner", run_thread, f);
}

static void
join(Fixture *f)
{
	g_thread_join(g_steal_pointer(&f->thread));
	g_assert_no_error(f->error);
	g_assert_true(f->ok);
}

static void
post(Fixture *f, AiThreadPost kind, const gchar *text)
{
	g_autoptr(GError) error = NULL;

	ai_thread_post(f->store, f->id, kind, text, g_get_real_time(), &error);
	g_assert_no_error(error);
}

static AiThreadRecord *
record_of(Fixture *f)
{
	g_autoptr(GError) error = NULL;
	AiThreadRecord   *record = ai_thread_record_load(f->store, f->id, &error);

	g_assert_no_error(error);
	return record;
}

static void
until(Fixture *f, AiThreadState state)
{
	gint64 deadline = g_get_monotonic_time() + 90 * G_USEC_PER_SEC;

	for (;;)
	{
		g_autoptr(AiThreadRecord) record = record_of(f);

		if (ai_thread_record_get_state(record) == state)
			return;

		if (g_get_monotonic_time() > deadline)
		{
			g_autofree gchar *details = ai_thread_record_dup_details(record);

			g_error("never %s: %s", ai_thread_state_to_string(state), details);
		}

		g_usleep(20 * 1000);
	}
}

static void
assert_text(AiThreadRecord *record, const gchar *property, const gchar *expected)
{
	g_autofree gchar *value = NULL;

	g_object_get(record, property, &value, NULL);
	g_assert_cmpstr(value, ==, expected);
}

static void
assert_row(Fixture *f, const gchar *status)
{
	g_autolist(AiWorkSession) rows = ai_work_session_list(f->registry, NULL);

	g_assert_cmpuint(g_list_length(rows), ==, 1);
	g_assert_cmpstr(ai_work_session_get_field(rows->data, "status"), ==, status);
}

static void
test_two_messages(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	const gchar              *role;
	const gchar              *text;

	(void)data;
	model_push_text(f->mock, "first answer");
	model_push_text(f->mock, "second answer");
	post(f, AI_THREAD_POST_SEND, "one");
	post(f, AI_THREAD_POST_SEND, "two");
	run(f);
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
	g_assert_cmpuint(ai_thread_record_get_n_messages(record), ==, 4);
	g_assert_true(ai_thread_record_get_message(record, 2, &role, &text, NULL));
	g_assert_cmpstr(role, ==, "user");
	g_assert_cmpstr(text, ==, "two");
	g_assert_cmpstr(ai_thread_record_get_reply(record), ==, "second answer");
	assert_row(f, "DISCONNECTED");
	g_assert_false(ai_thread_is_running(f->store, f->id));
}

/* Another process picks the conversation up where this one left it. */
static void
test_history(Fixture *f, gconstpointer data)
{
	const gchar *system;

	(void)data;
	model_push_text(f->mock, "the answer is 41");
	post(f, AI_THREAD_POST_SEND, "a question");
	run(f);
	join(f);

	model_push_text(f->mock, "42");
	post(f, AI_THREAD_POST_SEND, "one more");
	run(f);
	join(f);
	system = f->mock->system_prompt;
	g_assert_nonnull(strstr(system, "User: a question"));
	g_assert_nonnull(strstr(system, "You: the answer is 41"));
	g_assert_null(strstr(system, "one more"));

	model_push_text(f->mock, "hello");
	post(f, AI_THREAD_POST_FRESH, "who are you");
	run(f);
	join(f);
	g_assert_null(f->mock->system_prompt);
}

static void
ask_to_write(Fixture *f, const gchar *name)
{
	g_autofree gchar *input = g_strdup_printf("{\"command\":\"touch %s\"}", name);

	model_push_tool(f->mock, "bash", input);
	model_push_text(f->mock, "done that");
}

static gboolean
made(const gchar *name)
{
	g_autofree gchar *path = g_build_filename(work, name, NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

static void
test_approval(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;

	(void)data;
	ask_to_write(f, "allowed");
	post(f, AI_THREAD_POST_SEND, "make it");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);

	/* It waits, and says so, and has not done it. */
	g_usleep(700 * 1000);
	g_assert_false(made("allowed"));
	g_assert_true(ai_thread_is_running(f->store, f->id));
	assert_row(f, "INPUT");
	record = record_of(f);
	assert_text(record, "waiting-kind", "approval");
	assert_text(record, "waiting-tool", "bash");
	assert_text(record, "waiting-text", "It wants to use bash: touch allowed");

	/* More to say is not an answer, and whoever waits is told now. */
	post(f, AI_THREAD_POST_CONFIGURE, "title=named");
	post(f, AI_THREAD_POST_FRESH, "later");
	{
		g_autoptr(AiThreadRecord) waited = ai_thread_wait(f->store, f->id, 60000, NULL, NULL);

		g_assert_nonnull(waited);
		g_assert_cmpint(ai_thread_record_get_state(waited), ==, AI_THREAD_STATE_WAITING);
	}

	model_push_text(f->mock, "later it is");
	post(f, AI_THREAD_POST_ANSWER, "allow");
	join(f);
	g_assert_true(made("allowed"));
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
	assert_text(record, "waiting-kind", NULL);
	assert_text(record, "title", "named");
	g_assert_cmpstr(ai_thread_record_get_reply(record), ==, "later it is");

	/* Yes once is not yes again. */
	ask_to_write(f, "refused");
	post(f, AI_THREAD_POST_SEND, "and this");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	post(f, AI_THREAD_POST_ANSWER, "deny");
	join(f);
	g_assert_false(made("refused"));

	/* Always is, in this thread. */
	ask_to_write(f, "always");
	ask_to_write(f, "again");
	post(f, AI_THREAD_POST_SEND, "one");
	post(f, AI_THREAD_POST_SEND, "two");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	post(f, AI_THREAD_POST_ANSWER, "always");
	join(f);
	g_assert_true(made("always"));
	g_assert_true(made("again"));
}

/* The line break is in the question: it is where a second command begins. */
static void
test_described_whole(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;

	(void)data;
	model_push_tool(f->mock, "bash", "{\"command\":\"true\\ntouch second \\u202e\"}");
	model_push_text(f->mock, "no then");
	post(f, AI_THREAD_POST_SEND, "go");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	record = record_of(f);
	assert_text(record, "waiting-text", "It wants to use bash: true<U+000A>touch second <U+202E>");
	post(f, AI_THREAD_POST_ANSWER, "deny");
	join(f);
	g_assert_false(made("second"));
}

/* Accepted edits are the directory's: no other place, and no git hook. */
static void
test_edits_stay_inside(Fixture *f, gconstpointer data)
{
	g_autofree gchar *outside = g_strdup_printf("%s/../outside-the-thread", work);
	g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s\",\"content\":\"x\"}", outside);

	(void)data;
	g_assert_true(ai_thread_configure(f->store, f->id, "permission", "accept-edits", 0, NULL));
	model_push_tool(f->mock, "write", input);
	model_push_text(f->mock, "no then");
	post(f, AI_THREAD_POST_SEND, "edit");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	post(f, AI_THREAD_POST_ANSWER, "deny");
	join(f);
	g_assert_false(g_file_test(outside, G_FILE_TEST_EXISTS));
}

/*
 * "allow" twice: the second was written before the next question was, so
 * it is not the answer to it, however late it is read.
 */
static void
test_answered_twice(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	gint64            first_us;

	(void)data;
	ask_to_write(f, "one");
	post(f, AI_THREAD_POST_SEND, "go");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	first_us = g_get_real_time();
	post(f, AI_THREAD_POST_ANSWER, "allow");
	join(f);
	g_assert_true(made("one"));

	ask_to_write(f, "two");
	post(f, AI_THREAD_POST_SEND, "go on");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	g_assert_true(ai_thread_post(f->store, f->id, AI_THREAD_POST_ANSWER, "allow", first_us, &error));
	g_assert_no_error(error);
	g_usleep(1200 * 1000);
	g_assert_false(made("two"));
	post(f, AI_THREAD_POST_ANSWER, "deny");
	join(f);
	g_assert_false(made("two"));
}

static void
test_modes(Fixture *f, gconstpointer data)
{
	g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s/edited\",\"content\":\"x\"}", work);

	(void)data;
	g_assert_true(ai_thread_configure(f->store, f->id, "permission", "accept-edits", 0, NULL));
	model_push_tool(f->mock, "write", input);
	model_push_text(f->mock, "ok");
	post(f, AI_THREAD_POST_SEND, "edit");
	run(f);
	join(f);
	g_assert_true(made("edited"));

	/* A command is not an edit. */
	ask_to_write(f, "not-an-edit");
	post(f, AI_THREAD_POST_SEND, "run");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	post(f, AI_THREAD_POST_STOP, NULL);
	join(f);
	g_assert_false(made("not-an-edit"));
	g_object_unref(g_async_queue_try_pop(f->mock->script));

	/* Nobody is asked about anything once a person has said so. */
	g_assert_true(ai_thread_configure(f->store, f->id, "permission", "full-access", 0, NULL));
	ask_to_write(f, "full");
	post(f, AI_THREAD_POST_SEND, "run");
	run(f);
	join(f);
	g_assert_true(made("full"));
	g_assert_false(ai_thread_configure(f->store, f->id, "permission", "root", 0, NULL));
}

static void
test_question(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	GList                    *messages;
	GList                    *l;
	gboolean                  heard = FALSE;

	(void)data;
	model_push_tool(f->mock, "ask_user", "{\"question\":\"red or blue?\"}");
	model_push_text(f->mock, "blue it is");
	post(f, AI_THREAD_POST_SEND, "paint");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	record = record_of(f);
	assert_text(record, "waiting-kind", "question");
	assert_text(record, "waiting-text", "red or blue?");

	/* A plain message to a thread that asked is the answer. */
	post(f, AI_THREAD_POST_SEND, "blue");
	join(f);
	messages = f->mock->messages;

	for (l = messages; l != NULL; l = l->next)
	{
		GList *b;

		for (b = ai_message_get_content_blocks(l->data); b != NULL; b = b->next)
		{
			if (AI_IS_TOOL_RESULT(b->data) && g_strcmp0(ai_tool_result_get_content(b->data), "blue") == 0)
				heard = TRUE;
		}
	}

	g_assert_true(heard);
	g_assert_cmpint(f->mock->calls, ==, 2);
}

static void
test_stop(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;

	(void)data;
	f->mock->delay_ms = 60000;
	model_push_text(f->mock, "never");
	post(f, AI_THREAD_POST_SEND, "slow");
	post(f, AI_THREAD_POST_SEND, "next");
	run(f);
	until(f, AI_THREAD_STATE_WORKING);
	assert_row(f, "WORK");
	post(f, AI_THREAD_POST_STOP, NULL);
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_STOPPED);

	/* What was waiting behind it is forgotten, not run. */
	g_assert_cmpuint(ai_thread_record_get_n_messages(record), ==, 1);
	g_assert_cmpint(f->mock->calls, ==, 1);
	g_assert_null(ai_thread_read_inbox(f->store, f->id, NULL));
}

static void
test_bounds(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = record_of(f);
	guint                     i;

	(void)data;

	/* Shorter than a person may set, so the test is not a minute long. */
	g_object_set(record, "max-duration-us", (gint64)600 * 1000, "permission", "full-access", NULL);
	g_assert_true(ai_thread_record_save(record, f->store, NULL));
	g_clear_object(&record);
	f->mock->delay_ms = 60000;
	model_push_text(f->mock, "never");
	post(f, AI_THREAD_POST_SEND, "slow");
	run(f);
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_FAILED);
	assert_text(record, "detail", "reached its time bound");
	g_object_unref(g_async_queue_try_pop(f->mock->script));

	g_object_set(record, "max-duration-us", 60 * (gint64)G_USEC_PER_SEC, "max-turns", (gint64)2, NULL);
	g_assert_true(ai_thread_record_save(record, f->store, NULL));
	g_clear_object(&record);
	f->mock->delay_ms = 0;

	for (i = 0; i < 10; i++)
		model_push_tool(f->mock, "ls", "{\"path\":\".\"}");

	post(f, AI_THREAD_POST_SEND, "loop");
	run(f);
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_FAILED);
	assert_text(record, "detail", "reached its bound of 2 turns");
}

static void
test_waiting_is_free(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = record_of(f);
	gint64                    worked;

	(void)data;
	g_object_set(record, "max-duration-us", (gint64)3000 * 1000, NULL);
	g_assert_true(ai_thread_record_save(record, f->store, NULL));
	g_clear_object(&record);
	ask_to_write(f, "waited");
	post(f, AI_THREAD_POST_SEND, "go");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	g_usleep(3500 * 1000);
	post(f, AI_THREAD_POST_ANSWER, "allow");
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
	g_object_get(record, "worked-us", &worked, NULL);
	g_assert_cmpint(worked, <, 3000 * 1000);
}

static void
test_cancel(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;

	(void)data;
	ask_to_write(f, "cancelled");
	post(f, AI_THREAD_POST_SEND, "go");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	g_cancellable_cancel(f->cancellable);
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_STOPPED);
	g_assert_false(made("cancelled"));
	g_assert_false(ai_thread_is_running(f->store, f->id));
}

static void
test_peek(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = record_of(f);
	g_autoptr(AiThreadRecord) seen = NULL;
	gint                      claim;
	gint64                    now = g_get_real_time();

	(void)data;
	ai_thread_record_set_state(record, AI_THREAD_STATE_WORKING, NULL, now);
	g_assert_true(ai_thread_record_save(record, f->store, NULL));

	/* Somebody has it: it is working. */
	claim = ai_thread_claim(f->store, f->id, 0, NULL);
	g_assert_cmpint(claim, >=, 0);
	seen = ai_thread_peek(f->store, f->id, now, NULL);
	g_assert_cmpint(ai_thread_record_get_state(seen), ==, AI_THREAD_STATE_WORKING);
	g_clear_object(&seen);

	/* The process is gone: it is not, and the file still says so. */
	close(claim);
	seen = ai_thread_peek(f->store, f->id, now, NULL);
	g_assert_cmpint(ai_thread_record_get_state(seen), ==, AI_THREAD_STATE_FAILED);
	assert_text(seen, "detail", "its process ended before it finished");
	g_clear_object(&seen);

	/* A message nobody has read yet. */
	post(f, AI_THREAD_POST_SEND, "hello");
	seen = ai_thread_peek(f->store, f->id, now, NULL);
	g_assert_cmpint(ai_thread_record_get_state(seen), ==, AI_THREAD_STATE_QUEUED);

	/* The turn that died with its process is not tried again. */
	model_push_text(f->mock, "hi");
	run(f);
	join(f);
	g_assert_cmpint(f->mock->calls, ==, 1);
}

static void
test_inbox(Fixture *f, gconstpointer data)
{
	g_autofree gchar      *inbox = g_build_filename(f->store, f->id, "inbox", NULL);
	g_autofree gchar      *junk = g_build_filename(inbox, "00junk", NULL);
	g_autofree gchar      *odd = g_build_filename(inbox, "01odd", NULL);
	g_autoptr(GError)      error = NULL;
	g_autoptr(GHashTable)  seen = g_hash_table_new(g_str_hash, g_str_equal);
	GList                 *items;

	(void)data;
	post(f, AI_THREAD_POST_SEND, "first");
	post(f, AI_THREAD_POST_STEER, "second");
	g_assert_true(g_file_set_contents(junk, "not json", -1, NULL));
	g_assert_true(g_file_set_contents(odd, "{\"kind\":5,\"text\":[]}", -1, NULL));
	items = ai_thread_read_inbox(f->store, f->id, seen);
	g_assert_cmpuint(g_list_length(items), ==, 2);
	g_assert_cmpstr(((AiThreadItem *)items->data)->text, ==, "first");
	g_assert_cmpint(((AiThreadItem *)items->next->data)->kind, ==, AI_THREAD_POST_STEER);
	g_assert_false(g_file_test(junk, G_FILE_TEST_EXISTS));
	g_list_free_full(items, (GDestroyNotify)ai_thread_item_free);

	g_assert_false(ai_thread_post(f->store, f->id, AI_THREAD_POST_SEND, "", 0, &error));
	g_clear_error(&error);
	g_assert_false(ai_thread_post(f->store, "../x", AI_THREAD_POST_SEND, "a", 0, &error));
	g_clear_error(&error);
	g_assert_false(ai_thread_post(f->store, "nobody", AI_THREAD_POST_SEND, "a", 0, &error));
}

static void
test_malformed_record(Fixture *f, gconstpointer data)
{
	static const gchar *const DOCUMENTS[] = {
		"", "[]", "null", "{\"version\":1}", "{\"version\":\"1\",\"directory\":\"/\"}", "{\"version\":1,\"directory\":4}"
	};
	g_autofree gchar         *path = g_build_filename(f->store, f->id, "record.json", NULL);
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *json = NULL;
	guint                     i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(DOCUMENTS); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(g_file_set_contents(path, DOCUMENTS[i], -1, NULL));
		g_assert_null(ai_thread_record_load(f->store, f->id, &error));
		g_assert_nonnull(error);
	}

	g_assert_true(g_file_set_contents(path, "{\"version\":1,\"directory\":\"/tmp\",\"state\":{},\"messages\":[3,{},"
		"{\"role\":1,\"text\":null}],\"permission\":\"sudo\",\"max_turns\":-9,\"allowed_tools\":{},"
		"\"fresh_from\":99,\"title\":[]}", -1, NULL));
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_FAILED);
	assert_text(record, "permission", "supervised");
	json = ai_thread_record_dup_json(record, TRUE);
	g_assert_nonnull(json);
}

/* ----------------------------------------------------------------
 * A CLI that was refused, or asked, in a process of its own
 * ---------------------------------------------------------------- */

static void
stage_claude(const gchar *name, const gchar *body)
{
	g_autofree gchar *path = g_build_filename(sandbox, name, NULL);

	g_assert_true(g_file_set_contents(path, body, -1, NULL));
}

static gpointer
run_cli_thread(gpointer data)
{
	Fixture                  *f = data;
	g_autoptr(AiThreadRunner) runner = ai_thread_runner_new(f->store, f->id);

	g_object_set(runner, "registry", f->registry, NULL);
	f->ok = ai_thread_runner_run(runner, f->cancellable, &f->error);
	return NULL;
}

static gchar *
argv_of(guint n)
{
	g_autofree gchar *name = g_strdup_printf("argv.%u", n);
	g_autofree gchar *path = g_build_filename(sandbox, name, NULL);
	gchar            *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_strdelimit(text, "\n", ' ');
	return text;
}

#define CLAUDE_START "{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s-1\"}\n"
#define CLAUDE_END(text) "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"result\":\"" text \
	"\",\"session_id\":\"s-1\",\"total_cost_usd\":0.25}\n"
#define CLAUDE_CALL(name, input) "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[" \
	"{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"" name "\",\"input\":" input "}]},\"session_id\":\"s-1\"}\n"
#define CLAUDE_REFUSED "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\"," \
	"\"tool_use_id\":\"t1\",\"is_error\":true,\"content\":\"This command requires approval\"}]},\"session_id\":\"s-1\"}\n"

static void
test_cli_refused(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *first = NULL;
	g_autofree gchar         *second = NULL;
	g_autofree gchar         *third = NULL;
	gint64                    cost;

	(void)data;
	stage_claude("calls", "0");
	stage_claude("out.1", CLAUDE_START CLAUDE_CALL("Bash", "{\"command\":\"make install\"}") CLAUDE_REFUSED
	             CLAUDE_END("I need permission"));
	stage_claude("out.2", CLAUDE_START CLAUDE_END("installed"));
	stage_claude("out.3", CLAUDE_START CLAUDE_END("nothing"));
	post(f, AI_THREAD_POST_SEND, "install it");
	f->thread = g_thread_new("runner", run_cli_thread, f);
	until(f, AI_THREAD_STATE_WAITING);
	record = record_of(f);
	assert_text(record, "waiting-tool", "Bash");
	assert_text(record, "session-id", "s-1");
	first = argv_of(1);
	g_assert_null(strstr(first, "--dangerously-skip-permissions"));
	g_assert_nonnull(strstr(first, "--permission-mode manual"));
	g_assert_null(strstr(first, "--allowedTools"));

	/* Yes means this command, this once. */
	post(f, AI_THREAD_POST_ANSWER, "allow");
	join(f);
	second = argv_of(2);
	g_assert_nonnull(strstr(second, "--allowedTools Bash(make install)"));
	g_assert_nonnull(strstr(second, "--resume=s-1"));
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
	g_object_get(record, "cost-micros", &cost, NULL);
	g_assert_cmpint(cost, >, 0);

	post(f, AI_THREAD_POST_SEND, "anything else?");
	f->thread = g_thread_new("runner", run_cli_thread, f);
	join(f);
	third = argv_of(3);
	g_assert_null(strstr(third, "--allowedTools"));
}

static void
test_cli_question(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;

	(void)data;
	stage_claude("calls", "0");
	stage_claude("out.1", CLAUDE_START CLAUDE_CALL("AskUserQuestion", "{\"questions\":[{\"question\":\"Which port?\","
	             "\"options\":[{\"label\":\"80\"},{\"label\":\"8080\"}]}]}") CLAUDE_END("I asked"));
	stage_claude("out.2", CLAUDE_START CLAUDE_END("8080 then"));
	post(f, AI_THREAD_POST_SEND, "serve it");
	f->thread = g_thread_new("runner", run_cli_thread, f);
	until(f, AI_THREAD_STATE_WAITING);
	record = record_of(f);
	assert_text(record, "waiting-kind", "question");
	assert_text(record, "waiting-text", "Which port? (80 / 8080)");
	post(f, AI_THREAD_POST_ANSWER, "8080");
	join(f);
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpstr(ai_thread_record_get_reply(record), ==, "8080 then");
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
test_worktree(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = record_of(f);
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *tree = NULL;
	g_autofree gchar         *branch = NULL;
	g_autofree gchar         *file = NULL;
	g_autofree gchar         *notice = NULL;

	(void)data;
	git("init -q .");
	git("commit -q --allow-empty -m start");
	g_assert_true(ai_thread_create_worktree(record, &error));
	g_assert_no_error(error);
	g_assert_true(ai_thread_record_save(record, f->store, NULL));
	g_object_get(record, "worktree", &tree, "branch", &branch, NULL);
	g_assert_true(g_str_has_prefix(branch, "ai/"));
	g_assert_true(g_str_has_prefix(tree, sandbox));

	/* One with work in it is kept and named. */
	file = g_build_filename(tree, "new", NULL);
	g_assert_true(g_file_set_contents(file, "x", -1, NULL));
	g_assert_true(ai_thread_remove(f->store, f->id, &notice, &error));
	g_assert_nonnull(strstr(notice, tree));
	g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));

	/* A clean one goes. */
	g_assert_cmpint(g_unlink(file), ==, 0);
	g_assert_true(ai_thread_record_save(record, f->store, NULL));
	g_clear_pointer(&notice, g_free);
	g_assert_true(ai_thread_remove(f->store, f->id, &notice, &error));
	g_assert_nonnull(strstr(notice, branch));
	g_assert_false(g_file_test(tree, G_FILE_TEST_EXISTS));
}

int
main(int argc, char **argv)
{
	g_autofree gchar *claude = NULL;
	gint              result;

	g_test_init(&argc, &argv, NULL);
	sandbox = g_dir_make_tmp("ai-automation-thread-XXXXXX", NULL);
	work = g_build_filename(sandbox, "work", NULL);
	g_mkdir(work, 0700);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_STATE_HOME", sandbox, TRUE);
	g_setenv("XDG_CONFIG_HOME", sandbox, TRUE);
	g_setenv("XDG_DATA_HOME", sandbox, TRUE);
	g_assert_cmpint(g_chdir(work), ==, 0);

	/* Call N prints out.N and records what it was given. */
	claude = g_build_filename(sandbox, "claude", NULL);
	g_assert_true(g_file_set_contents(claude,
		"#!/bin/bash\n"
		"cd \"$(dirname \"$0\")\" || exit 1\n"
		"n=$(( $(< calls) + 1 )); echo \"$n\" > calls\n"
		"printf '%s\\n' \"$@\" > \"argv.$n\"\n"
		"IFS= read -r -t 2 _line\n"
		"cat \"out.$n\"\n", -1, NULL));
	g_assert_cmpint(g_chmod(claude, 0755), ==, 0);
	g_setenv("CLAUDE_CODE_PATH", claude, TRUE);

#define ADD(name, func) g_test_add("/automation/thread/" name, Fixture, NULL, set_up, func, tear_down)
	ADD("two-messages", test_two_messages);
	ADD("history", test_history);
	ADD("approval", test_approval);
	ADD("modes", test_modes);
	ADD("described-whole", test_described_whole);
	ADD("edits-stay-inside", test_edits_stay_inside);
	ADD("answered-twice", test_answered_twice);
	ADD("question", test_question);
	ADD("stop", test_stop);
	ADD("bounds", test_bounds);
	ADD("waiting-is-free", test_waiting_is_free);
	ADD("cancel", test_cancel);
	ADD("peek", test_peek);
	ADD("inbox", test_inbox);
	ADD("malformed-record", test_malformed_record);
	ADD("worktree", test_worktree);
#undef ADD
	g_test_add("/automation/thread/cli-refused", Fixture, "cli", set_up, test_cli_refused, tear_down);
	g_test_add("/automation/thread/cli-question", Fixture, "cli", set_up, test_cli_question, tear_down);
	result = g_test_run();

	{
		const gchar *remove[] = { "rm", "-rf", sandbox, NULL };

		g_spawn_sync(NULL, (gchar **)remove, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
	}

	g_free(sandbox);
	g_free(work);
	return result;
}
