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
static gchar *fake_claude = NULL;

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
	GList       *tools;     /* what it was offered last */
	gint64       limit_us;  /* the next answer is a usage limit until then */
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
	g_list_free_full(self->tools, g_object_unref);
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

	if (self->limit_us != 0)
	{
		g_autofree gchar *sentence = ai_session_limit_format(self->limit_us / G_USEC_PER_SEC);
		g_autofree gchar *notice = ai_session_limit_notice_new(self->limit_us / G_USEC_PER_SEC);

		self->limit_us = 0;
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_SESSION_LIMIT, "%s %s", sentence, notice);
		return G_SOURCE_REMOVE;
	}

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
	g_list_free_full(self->tools, g_object_unref);
	self->tools = g_list_copy_deep(tools, (GCopyFunc)(void (*)(void))g_object_ref, NULL);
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
		g_object_set(record, "provider", data, NULL);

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

/* What a person who has read the open question types. */
static void
answer(Fixture *f, const gchar *word)
{
	g_autoptr(AiThreadRecord) record = record_of(f);
	g_autoptr(AiInteraction)  asked = ai_thread_record_dup_interaction(record);
	const gchar              *words[] = { word, NULL };
	g_autoptr(GError)         error = NULL;

	g_assert_nonnull(asked);
	ai_thread_answer_words(asked, words, NULL, &error);
	g_assert_no_error(error);
	ai_thread_answer(f->store, f->id, asked, g_get_real_time(), &error);
	g_assert_no_error(error);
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
until_asked(Fixture *f, const gchar *text)
{
	gint64 deadline = g_get_monotonic_time() + 90 * G_USEC_PER_SEC;

	for (;;)
	{
		g_autoptr(AiThreadRecord) record = record_of(f);
		g_autofree gchar         *asked = NULL;

		g_object_get(record, "waiting-text", &asked, NULL);

		if (g_strcmp0(asked, text) == 0)
			return;

		if (g_get_monotonic_time() > deadline)
		{
			g_autofree gchar *details = ai_thread_record_dup_details(record);

			g_error("never asked %s: %s", text, details);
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

/* @text was sent as @role, in place @index of what the model got. */
static void
assert_sent(Fixture *f, guint index, AiRole role, const gchar *text)
{
	AiMessage        *message = g_list_nth_data(f->mock->messages, index);
	g_autofree gchar *said = NULL;

	g_assert_nonnull(message);
	said = ai_message_get_text(message);
	g_assert_cmpstr(said, ==, text);
	g_assert_cmpint(ai_message_get_role(message), ==, role);
}

/* Another process picks the conversation up where this one left it, with
 * the messages themselves and not a text about them. */
static void
test_history(Fixture *f, gconstpointer data)
{
	GList   *l;
	gboolean call = FALSE;

	(void)data;
	model_push_tool(f->mock, "ls", "{\"path\":\".\"}");
	model_push_text(f->mock, "the answer is 41");
	post(f, AI_THREAD_POST_SEND, "a question");
	run(f);
	join(f);

	model_push_text(f->mock, "42");
	post(f, AI_THREAD_POST_SEND, "one more");
	run(f);
	join(f);
	g_assert_null(f->mock->system_prompt);
	g_assert_cmpuint(g_list_length(f->mock->messages), ==, 5);
	assert_sent(f, 0, AI_ROLE_USER, "a question");
	assert_sent(f, 3, AI_ROLE_ASSISTANT, "the answer is 41");
	assert_sent(f, 4, AI_ROLE_USER, "one more");

	for (l = ai_message_get_content_blocks(g_list_nth_data(f->mock->messages, 1)); l != NULL; l = l->next)
		call |= AI_IS_TOOL_USE(l->data);

	g_assert_true(call);

	model_push_text(f->mock, "hello");
	post(f, AI_THREAD_POST_FRESH, "who are you");
	run(f);
	join(f);
	g_assert_cmpuint(g_list_length(f->mock->messages), ==, 1);
}

/* One list for everybody: what a window made is here, can be continued
 * here, and what was done here is what the window then shows. */
static void
test_one_list(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadStore)  store = ai_thread_store_new(f->store);
	g_autoptr(AiThread)       window = ai_thread_new(NULL);
	g_autoptr(AiThread)       after = NULL;
	g_autoptr(AiMessage)      asked = ai_message_new_user("from a window");
	g_autoptr(AiMessage)      said = ai_message_new_assistant("seen there");
	g_autolist(AiThreadRecord) records = NULL;
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GError)         error = NULL;
	AiViewBlockKind           kind;
	const gchar              *text;
	gint                      claim;
	gint64                    input = 0;

	(void)data;
	ai_thread_append_message(window, asked, 1);
	ai_thread_append_text_block(window, AI_VIEW_BLOCK_TURN, "from a window", 1);
	ai_thread_append_message(window, said, 2);
	ai_thread_append_text_block(window, AI_VIEW_BLOCK_TEXT, "seen there", 2);
	ai_thread_set_field(window, "directory", work);
	ai_thread_set_field(window, "permission-mode", "full-access");
	ai_thread_set_field(window, "status", "DONE");
	g_assert_true(ai_thread_store_save(store, window, NULL, &error));
	records = ai_thread_record_list(f->store, NULL);
	g_assert_cmpuint(g_list_length(records), ==, 2);
	g_free(f->id);
	f->id = g_strdup(ai_thread_get_id(window));
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
	g_assert_cmpstr(ai_thread_record_get_reply(record), ==, "seen there");
	assert_text(record, "title", "from a window");

	/* While the window has it, nothing is put in an inbox it never reads. */
	claim = ai_thread_claim(f->store, f->id, 0, &error);
	g_assert_no_error(error);
	g_assert_false(ai_thread_post(f->store, f->id, AI_THREAD_POST_SEND, "x", 1, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
	g_assert_nonnull(strstr(error->message, g_get_prgname()));
	g_clear_error(&error);
	g_assert_null(ai_thread_read_inbox(f->store, f->id, NULL));
	close(claim);
	g_assert_null(ai_thread_dup_holder(f->store, f->id));

	model_push_tool(f->mock, "ls", "{\"path\":\".\"}");
	model_push_text(f->mock, "done here");
	post(f, AI_THREAD_POST_SEND, "go on");
	run(f);
	join(f);
	assert_sent(f, 0, AI_ROLE_USER, "from a window");
	after = ai_thread_store_load(store, f->id, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_thread_get_field(after, "status"), ==, "DONE");
	g_assert_true(ai_thread_get_unread(after));
	g_assert_cmpuint(ai_thread_get_n_messages(after), ==, 6);

	/* The turn, the call, the answer: as the window draws them. */
	g_assert_cmpuint(ai_thread_get_n_blocks(after), ==, 5);
	g_assert_true(ai_thread_get_block(after, 3, &kind, &text, NULL));
	g_assert_cmpint(kind, ==, AI_VIEW_BLOCK_TOOL);
	g_assert_true(ai_thread_get_block(after, 4, &kind, &text, NULL));
	g_assert_cmpstr(text, ==, "done here");
	ai_thread_get_usage(after, &input, NULL, NULL, NULL, NULL, NULL);
	g_assert_cmpint(input, ==, 0);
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
	g_autoptr(AiInteraction)  asked = NULL;
	g_autofree gchar         *details = NULL;
	g_autoptr(GError)         error = NULL;
	const gchar              *sure[] = { "sure", NULL };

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
	assert_text(record, "waiting-text", "Run this command? touch allowed");
	asked = ai_thread_record_dup_interaction(record);
	g_assert_cmpstr(ai_interaction_get_command(asked), ==, "touch allowed");
	g_assert_cmpstr(ai_interaction_get_cwd(asked), ==, work);
	g_assert_true(ai_interaction_has_option(asked, AI_INTERACTION_CHOICE_ALLOW_ALWAYS));
	details = ai_thread_record_dup_details(record);
	g_assert_nonnull(strstr(details, "touch allowed"));
	g_assert_nonnull(strstr(details, "deny --because TEXT"));

	/* A word that is no answer is not taken for one, and one that names
	 * no question is not sent. */
	g_assert_false(ai_thread_answer_words(asked, sure, NULL, &error));
	g_assert_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(ai_thread_post(f->store, f->id, AI_THREAD_POST_ANSWER, "allow", g_get_real_time(), &error));
	g_assert_nonnull(strstr(error->message, "name its question"));

	/* More to say is not an answer, and whoever waits is told now. */
	post(f, AI_THREAD_POST_CONFIGURE, "title=named");
	post(f, AI_THREAD_POST_FRESH, "later");
	{
		g_autoptr(AiThreadRecord) waited = ai_thread_wait(f->store, f->id, 60000, NULL, NULL);

		g_assert_nonnull(waited);
		g_assert_cmpint(ai_thread_record_get_state(waited), ==, AI_THREAD_STATE_WAITING);
	}

	model_push_text(f->mock, "later it is");
	answer(f, "allow");
	join(f);
	g_assert_true(made("allowed"));
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
	assert_text(record, "waiting-kind", NULL);
	assert_text(record, "title", "named");
	g_assert_cmpstr(ai_thread_record_get_reply(record), ==, "later it is");
	g_assert_null(ai_thread_record_dup_interaction(record));

	/* Yes once is not yes again. */
	ask_to_write(f, "allowed");
	post(f, AI_THREAD_POST_SEND, "and this");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	answer(f, "deny");
	join(f);

	/* Always is: that command, in that place, for every program. */
	ask_to_write(f, "always");
	ask_to_write(f, "always");
	post(f, AI_THREAD_POST_SEND, "one");
	post(f, AI_THREAD_POST_SEND, "two");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	answer(f, "always");
	join(f);
	g_assert_true(made("always"));
	{
		g_autoptr(AiApprovalStore)  approvals = ai_approval_store_new(NULL);
		g_autolist(AiApprovalRule)  rules = ai_approval_store_list(approvals, NULL, NULL);

		g_assert_cmpuint(g_list_length(rules), ==, 1);
		g_assert_cmpstr(ai_approval_rule_get_value(rules->data), ==, "touch always");
		g_assert_true(ai_approval_store_clear(approvals, NULL, NULL));
	}
}

/* A no with a reason reaches the model in the same turn. */
static void
test_because(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(AiInteraction)  asked = NULL;
	g_autofree gchar         *said = NULL;
	const gchar              *words[] = { "deny", NULL };

	(void)data;
	ask_to_write(f, "because");
	post(f, AI_THREAD_POST_SEND, "make it");
	run(f);
	until(f, AI_THREAD_STATE_WAITING);
	record = record_of(f);
	asked = ai_thread_record_dup_interaction(record);
	g_assert_true(ai_thread_answer_words(asked, words, "use make", NULL));
	g_assert_true(ai_thread_answer(f->store, f->id, asked, g_get_real_time(), NULL));
	join(f);
	g_assert_false(made("because"));
	said = ai_message_get_text(g_list_last(f->mock->messages)->data);
	g_assert_nonnull(strstr(said, "use make"));
}

/* The race: @answered was the open question when it was written down, and
 * is not when it is read. As ai_thread_answer() leaves it in the inbox. */
static void
put_answer(Fixture *f, AiInteraction *answered)
{
	g_autofree gchar      *text = ai_thread_answer_dup_json(answered);
	g_autofree gchar      *name = g_strdup_printf("%020" G_GINT64_FORMAT "-answer-%08x", g_get_real_time(), g_random_int());
	g_autofree gchar      *path = g_build_filename(f->store, f->id, "inbox", name, NULL);
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	ai_automation_add_string(builder, "kind", "answer");
	ai_automation_add_string(builder, "text", text);
	json_builder_end_object(builder);
	g_assert_true(ai_automation_write_builder(path, builder, NULL));
}

/*
 * Nobody came in time, or the process was told to end: the turn is
 * cancelled and nothing was allowed. The thread still asks, and the
 * answer goes on from there.
 */
static void
waited_in_vain(Fixture *f, const gchar *name, gboolean cancel)
{
	g_autoptr(AiThreadRecord) record = record_of(f);
	g_autoptr(AiThreadRecord) seen = NULL;
	g_autoptr(AiInteraction)  old = NULL;
	g_autoptr(GError)         error = NULL;
	guint                     i;

	if (!cancel)
		g_object_set(record, "max-wait-us", (gint64)300 * 1000, NULL);

	g_assert_true(ai_thread_record_save(record, f->store, NULL));
	ask_to_write(f, name);
	post(f, AI_THREAD_POST_SEND, "go");
	run(f);

	if (cancel)
	{
		until(f, AI_THREAD_STATE_WAITING);
		g_cancellable_cancel(f->cancellable);
	}

	join(f);
	g_cancellable_reset(f->cancellable);
	g_assert_false(made(name));
	g_assert_false(ai_thread_is_running(f->store, f->id));
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_WAITING);
	old = ai_thread_record_dup_interaction(record);
	g_assert_cmpstr(ai_interaction_get_command(old), !=, NULL);

	/* More to say waits behind the answer and keeps no process busy. */
	post(f, AI_THREAD_POST_FRESH, "then");
	run(f);
	join(f);
	seen = ai_thread_peek(f->store, f->id, g_get_real_time(), NULL);
	g_assert_cmpint(ai_thread_record_get_state(seen), ==, AI_THREAD_STATE_WAITING);

	/* Asked for the same again, it is the same yes; for anything else it
	 * is a new question. */
	while (g_async_queue_length(f->mock->script) > 0)
		g_object_unref(g_async_queue_try_pop(f->mock->script));

	for (i = 0; i < 2; i++)
	{
		g_autofree gchar *input = g_strdup_printf("{\"command\":\"touch %s\"}", i == 0 ? name : "something-else");

		model_push_tool(f->mock, "bash", input);
	}

	model_push_text(f->mock, "did one");
	model_push_text(f->mock, "then");
	answer(f, "allow");
	run(f);
	until_asked(f, "Run this command? touch something-else");
	g_assert_true(made(name));

	/* The answer to the first one is not an answer to this one: refused
	 * in words, and dropped if it was in the inbox already. */
	g_assert_true(ai_interaction_allow(old, AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL));
	g_assert_false(ai_thread_answer(f->store, f->id, old, g_get_real_time(), &error));
	g_assert_nonnull(strstr(error->message, "touch something-else"));
	put_answer(f, old);

	if (cancel)
	{
		g_usleep(1200 * 1000);
		g_assert_false(made("something-else"));
		answer(f, "deny");
	}

	join(f);
	g_assert_false(made("something-else"));
}

static void
test_wait_ends(Fixture *f, gconstpointer data)
{
	(void)data;
	waited_in_vain(f, "ends", FALSE);
}

static void
test_told_to_end(Fixture *f, gconstpointer data)
{
	(void)data;
	waited_in_vain(f, "told", TRUE);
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
	assert_text(record, "waiting-text", "Run this command? true<U+000A>touch second <U+202E>");
	answer(f, "deny");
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
	answer(f, "deny");
	join(f);
	g_assert_false(g_file_test(outside, G_FILE_TEST_EXISTS));
}

/*
 * "allow" twice: the second names the question before, so it is not the
 * answer to this one, however late it is read.
 */
static void
test_answered_twice(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(AiInteraction)  first = NULL;
	g_autofree gchar         *id = NULL;
	g_autofree gchar         *later = NULL;
	g_autofree gchar         *json = NULL;

	(void)data;
	model_push_tool(f->mock, "bash", "{\"command\":\"touch one\"}");
	model_push_tool(f->mock, "bash", "{\"command\":\"touch two\"}");
	model_push_text(f->mock, "done");
	post(f, AI_THREAD_POST_SEND, "go");
	run(f);
	until_asked(f, "Run this command? touch one");
	record = record_of(f);
	first = ai_thread_record_dup_interaction(record);
	g_object_get(record, "question-id", &id, NULL);
	json = ai_thread_record_dup_json(record, FALSE);
	g_assert_nonnull(strstr(json, id));
	g_assert_true(ai_interaction_allow(first, AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL));

	/* Both are written while the first question is open. */
	put_answer(f, first);
	put_answer(f, first);
	until_asked(f, "Run this command? touch two");
	g_assert_true(made("one"));
	g_usleep(1200 * 1000);
	g_assert_false(made("two"));
	g_clear_object(&record);
	record = record_of(f);
	g_object_get(record, "question-id", &later, NULL);
	g_assert_cmpstr(later, !=, id);
	answer(f, "deny");
	join(f);
	g_assert_false(made("two"));
}

/* ----------------------------------------------------------------
 * Text from outside
 * ---------------------------------------------------------------- */

/* In @mode, what could carry a file out is asked about, one by one. */
static void
outside_asks(Fixture *f, const gchar *mode, gboolean allow_network)
{
	static const struct { const gchar *tool; const gchar *input; const gchar *asks; } CALLS[] = {
		{ "read", "{\"path\":\"/etc/hostname\"}", "Read outside the thread's directory? /etc/hostname" },
		{ "glob", "{\"pattern\":\"../*\"}", NULL },
		{ "web_fetch", "{\"url\":\"http://127.0.0.1:1/?k=secret\"}", "Fetch this page? http://127.0.0.1:1/?k=secret" },
		{ "web_search", "{\"query\":\"secret\"}", "Search the web for this? secret" },
		{ "bash", "{\"command\":\"touch sent\"}", "Run this command? touch sent" }
	};
	g_autoptr(AiThreadRecord) record = NULL;
	gboolean                  external = FALSE;
	guint                     i;

	g_assert_true(ai_thread_configure(f->store, f->id, "permission", mode, 0, NULL));
	g_assert_true(ai_thread_configure(f->store, f->id, "external-input", "true", 0, NULL));
	g_assert_true(ai_thread_configure(f->store, f->id, "allow-network", allow_network ? "true" : "false", 0, NULL));

	/* It is for good. */
	g_assert_false(ai_thread_configure(f->store, f->id, "external-input", "false", 0, NULL));

	for (i = 0; i < G_N_ELEMENTS(CALLS); i++)
		model_push_tool(f->mock, CALLS[i].tool, CALLS[i].input);

	model_push_text(f->mock, "done");
	post(f, AI_THREAD_POST_SEND, "look at this issue");
	run(f);

	for (i = 0; !allow_network && i < G_N_ELEMENTS(CALLS); i++)
	{
		if (CALLS[i].asks != NULL)
			until_asked(f, CALLS[i].asks);
		else
		{
			g_usleep(1000 * 1000);
			until(f, AI_THREAD_STATE_WAITING);
		}

		answer(f, "deny");
		g_usleep(600 * 1000);
	}

	join(f);
	g_assert_cmpint(made("sent"), ==, allow_network);
	g_unlink("sent");
	record = record_of(f);
	g_object_get(record, "external-input", &external, NULL);
	g_assert_true(external);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
}

static void
test_outside_asks(Fixture *f, gconstpointer data)
{
	(void)data;
	outside_asks(f, "supervised", FALSE);
	outside_asks(f, "full-access", FALSE);
}

/* The owner of the schedule said so. */
static void
test_outside_allowed(Fixture *f, gconstpointer data)
{
	(void)data;
	outside_asks(f, "full-access", TRUE);
}

/* ----------------------------------------------------------------
 * A usage limit
 * ---------------------------------------------------------------- */

static void
model_push_limit(TestModel *self)
{
	self->limit_us = g_get_real_time() + 2 * 3600 * (gint64)G_USEC_PER_SEC;
}

static gchar *
limit_path(Fixture *f)
{
	g_autofree gchar *name = g_strconcat(f->id, ".json", NULL);

	return g_build_filename(sandbox, "ai-glib", "sessions", "limits", name, NULL);
}

/* Without a word from anybody it is a failure like another. */
static void
test_limit(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;

	(void)data;
	model_push_limit(f->mock);
	post(f, AI_THREAD_POST_SEND, "go");
	run(f);
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_FAILED);
}

/* Told to, it waits; the decision outlives its process; it goes on once. */
static void
test_limit_resumes(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(AiThreadRecord) gone = NULL;
	g_autoptr(JsonParser)     parser = json_parser_new();
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *path = limit_path(f);
	g_autofree gchar         *text = NULL;
	gint64                    resume_us = 0;
	gint64                    deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;

	(void)data;
	g_assert_true(ai_thread_configure(f->store, f->id, "resume-at-reset", "true", 0, NULL));
	model_push_limit(f->mock);
	post(f, AI_THREAD_POST_SEND, "go");
	run(f);

	while (resume_us == 0 && g_get_monotonic_time() < deadline)
	{
		g_clear_object(&record);
		record = record_of(f);
		g_object_get(record, "resume-us", &resume_us, NULL);
		g_usleep(20 * 1000);
	}

	g_assert_cmpint(resume_us, >, g_get_real_time());
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_QUEUED);
	g_usleep(800 * 1000);
	g_assert_true(ai_thread_is_running(f->store, f->id));

	/* The machine goes down. */
	g_cancellable_cancel(f->cancellable);
	join(f);
	g_cancellable_reset(f->cancellable);
	g_assert_cmpint(f->mock->calls, ==, 1);
	gone = ai_thread_peek(f->store, f->id, g_get_real_time(), NULL);
	g_assert_cmpint(ai_thread_record_get_state(gone), ==, AI_THREAD_STATE_FAILED);

	/* And is up again when the limit is over. */
	g_assert_true(json_parser_load_from_file(parser, path, &error));
	g_assert_no_error(error);
	json_object_set_int_member(json_node_get_object(json_parser_get_root(parser)), "resume_us", g_get_real_time() - 1000);
	text = json_to_string(json_parser_get_root(parser), FALSE);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));

	/* It meets the limit again, and once is once. */
	model_push_limit(f->mock);
	run(f);
	join(f);
	g_assert_cmpint(f->mock->calls, ==, 2);
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_FAILED);
	g_object_get(record, "resume-us", &resume_us, NULL);
	g_assert_cmpint(resume_us, ==, 0);

	/* Nor does it come back. */
	run(f);
	join(f);
	g_assert_cmpint(f->mock->calls, ==, 2);
}

/* Inside its directory it reads as ever, and the next message is under
 * the same rule as the one that brought the text. */
static void
test_outside_follows(Fixture *f, gconstpointer data)
{
	(void)data;
	g_assert_true(ai_thread_configure(f->store, f->id, "external-input", "true", 0, NULL));
	model_push_tool(f->mock, "ls", "{\"path\":\".\"}");
	model_push_text(f->mock, "looked");
	post(f, AI_THREAD_POST_SEND, "look");
	run(f);
	join(f);
	model_push_tool(f->mock, "web_fetch", "{\"url\":\"http://127.0.0.1:1/\"}");
	model_push_text(f->mock, "no then");
	post(f, AI_THREAD_POST_FRESH, "and now");
	run(f);
	until_asked(f, "Fetch this page? http://127.0.0.1:1/");
	answer(f, "deny");
	join(f);
}

/* A plan reads without asking, so there it has nothing to fetch with. */
static void
test_outside_plan(Fixture *f, gconstpointer data)
{
	GList *l;

	(void)data;
	g_assert_true(ai_thread_configure(f->store, f->id, "permission", "plan", 0, NULL));
	g_assert_true(ai_thread_configure(f->store, f->id, "external-input", "true", 0, NULL));
	model_push_text(f->mock, "a plan");
	post(f, AI_THREAD_POST_SEND, "plan");
	run(f);
	join(f);

	for (l = f->mock->tools; l != NULL; l = l->next)
		g_assert_false(g_str_has_prefix(ai_tool_get_name(l->data), "web_"));

	g_assert_nonnull(f->mock->tools);
}

/* Without any of that a fetch runs unasked, as a research run needs. */
static void
test_ordinary_fetches(Fixture *f, gconstpointer data)
{
	(void)data;
	model_push_tool(f->mock, "web_fetch", "{\"url\":\"http://127.0.0.1:1/\"}");
	model_push_text(f->mock, "could not");
	post(f, AI_THREAD_POST_SEND, "research");
	run(f);
	join(f);
	g_assert_cmpint(f->mock->calls, ==, 2);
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
	assert_row(f, "INPUT");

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
	answer(f, "allow");
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
	g_object_get(record, "worked-us", &worked, NULL);
	g_assert_cmpint(worked, <, 3000 * 1000);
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

/* A record nobody here wrote costs itself and nothing else. */
static void
test_malformed_record(Fixture *f, gconstpointer data)
{
	static const gchar *const DOCUMENTS[] = {
		"", "[]", "null", "{\"version\":1}", "{\"version\":1,\"directory\":4,\"automation\":[]}",
		"{\"version\":1,\"directory\":\"/tmp\",\"status\":7,\"permission-mode\":\"sudo\",\"title\":[],"
		"\"automation\":{\"state\":{},\"max_turns\":-9,\"allowed_tools\":{},\"fresh_from\":99,\"request\":3}}",
		"{\"version\":1,\"directory\":\"/tmp\",\"status\":\"INPUT\",\"automation\":{\"state\":\"waiting\",\"request\":"
		"{\"kind\":5,\"options\":[3,{},{\"choice\":\"root\"}],\"questions\":[null,{\"choices\":[1]}],\"plan\":{\"steps\":[0]},"
		"\"schema\":[]}}}"
	};
	g_autofree gchar *name = g_strconcat(f->id, ".json", NULL);
	g_autofree gchar *path = g_build_filename(f->store, name, NULL);
	guint             i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(DOCUMENTS); i++)
	{
		g_autoptr(AiThreadRecord) record = NULL;
		g_autofree gchar         *json = NULL;
		g_autofree gchar         *details = NULL;
		g_autofree gchar         *line = NULL;

		g_assert_true(g_file_set_contents(path, DOCUMENTS[i], -1, NULL));
		record = record_of(f);
		assert_text(record, "permission", "supervised");
		json = ai_thread_record_dup_json(record, TRUE);
		details = ai_thread_record_dup_details(record);
		line = ai_thread_record_dup_line(record, 0);
		g_assert_true(json != NULL && details != NULL && line != NULL);
		g_assert_cmpuint(g_list_length(ai_thread_record_list_history(record)), ==, 0);
	}
}

/* Everything a request can hold survives the way to the file and back. */
static void
test_request(void)
{
	g_autoptr(AiInteraction) asked = NULL;
	g_autoptr(AiInteraction) form = NULL;
	g_autoptr(JsonParser)    parser = json_parser_new();
	g_autoptr(JsonNode)      again = NULL;
	g_autofree gchar        *text = NULL;
	g_autofree gchar        *answer = NULL;
	g_autoptr(GError)        error = NULL;
	const gchar             *none[] = { "Short", NULL };
	const gchar             *bad[] = { "Short", "Nothing", NULL };
	const gchar             *good[] = { "Short", "Intro, End", NULL };
	const gchar             *fields[] = { "name=x", "count=3", "loud=true", NULL };
	const gchar             *typo[] = { "nmae=x", NULL };

	g_assert_true(json_parser_load_from_data(parser, "{\"id\":\"q\",\"kind\":\"question\",\"title\":\"t\","
		"\"source\":\"claude-code\",\"agent\":\"helper\",\"options\":[],\"questions\":["
		"{\"header\":\"Len\",\"text\":\"How long?\",\"multiple\":false,\"free_text\":false,\"secret\":false,"
		"\"choices\":[{\"label\":\"Short\",\"description\":\"a\"}]},"
		"{\"header\":\"Parts\",\"text\":\"Which?\",\"multiple\":true,\"free_text\":false,\"secret\":false,"
		"\"choices\":[{\"label\":\"Intro\"},{\"label\":\"End\"}]}]}", -1, NULL));
	asked = ai_thread_request_from_json(json_node_get_object(json_parser_get_root(parser)));
	again = ai_thread_request_to_json(asked);
	g_assert_true(ai_thread_request_same(json_node_get_object(json_parser_get_root(parser)), json_node_get_object(again)));
	text = ai_thread_request_dup_text(asked, "12345678");
	g_assert_nonnull(strstr(text, "claude-code, for helper"));
	g_assert_nonnull(strstr(text, "ANSWER-1 ANSWER-2"));
	g_assert_false(ai_thread_answer_words(asked, none, NULL, &error));
	g_clear_error(&error);
	g_assert_false(ai_thread_answer_words(asked, bad, NULL, &error));
	g_clear_error(&error);
	g_assert_true(ai_thread_answer_words(asked, good, NULL, &error));
	answer = ai_thread_answer_dup_json(asked);
	g_assert_nonnull(strstr(answer, "[[\"Short\"],[\"Intro\",\"End\"]]"));
	g_assert_nonnull(strstr(answer, "\"request\":\"q\""));

	g_assert_true(json_parser_load_from_data(parser, "{\"kind\":\"form\",\"title\":\"Fill it in\",\"schema\":{\"type\":"
		"\"object\",\"required\":[\"name\"],\"properties\":{\"name\":{\"type\":\"string\"},\"count\":{\"type\":\"integer\"},"
		"\"loud\":{\"type\":\"boolean\"}}}}", -1, NULL));
	form = ai_thread_request_from_json(json_node_get_object(json_parser_get_root(parser)));
	g_assert_false(ai_thread_answer_words(form, typo, NULL, NULL));
	g_assert_true(ai_thread_answer_words(form, fields, NULL, NULL));
	g_free(answer);
	answer = ai_thread_answer_dup_json(form);
	g_assert_nonnull(strstr(answer, "\"count\":3"));
	g_assert_nonnull(strstr(answer, "\"loud\":true"));
}

/* A person decides on the text, so it cannot draw something else. */
static void
test_request_shown(void)
{
	g_autoptr(JsonParser)    parser = json_parser_new();
	g_autoptr(AiInteraction) asked = NULL;
	g_autofree gchar        *text = NULL;

	g_assert_true(json_parser_load_from_data(parser, "{\"kind\":\"approval\",\"title\":\"Run this command?\","
		"\"command\":\"echo \\u202Ehi\\u001b[2J\\nrm -rf x\"}", -1, NULL));
	asked = ai_thread_request_from_json(json_node_get_object(json_parser_get_root(parser)));
	text = ai_thread_request_dup_text(asked, "12345678");
	g_assert_null(strchr(text, '\033'));
	g_assert_nonnull(strstr(text, "<U+202E>"));
	g_assert_nonnull(strstr(text, "    rm -rf x\n"));
}

/* ----------------------------------------------------------------
 * CLIs in a process of their own
 * ---------------------------------------------------------------- */

static void
stage(const gchar *name, const gchar *body)
{
	g_autofree gchar *path = g_build_filename(sandbox, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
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

static void
run_cli(Fixture *f)
{
	f->thread = g_thread_new("runner", run_cli_thread, f);
}

static gchar *
read_staged(const gchar *name)
{
	g_autofree gchar *path = g_build_filename(sandbox, name, NULL);
	gchar            *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

static gchar *
argv_of(guint n)
{
	g_autofree gchar *name = g_strdup_printf("grok.argv.%u", n);

	return g_strdelimit(read_staged(name), "\n", ' ');
}

#define GROK_END(text) "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"result\":\"" text \
	"\",\"session_id\":\"s-1\"}\n"
#define GROK_CALL(name, input) "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[" \
	"{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"" name "\",\"input\":" input "}]},\"session_id\":\"s-1\"}\n"
#define GROK_REFUSED "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\"," \
	"\"tool_use_id\":\"t1\",\"is_error\":true,\"content\":\"This command requires approval\"}]},\"session_id\":\"s-1\"}\n"

/* A CLI with no way to ask: what it was refused is read from its words,
 * and its next turn is allowed that one call. */
static void
test_cli_refused(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *first = NULL;
	g_autofree gchar         *second = NULL;
	g_autofree gchar         *third = NULL;

	(void)data;
	stage("grok.calls", "0");
	stage("grok.1", GROK_CALL("Bash", "{\"command\":\"make install\"}") GROK_REFUSED GROK_END("I need permission"));
	stage("grok.2", GROK_END("installed"));
	stage("grok.3", GROK_END("nothing"));
	post(f, AI_THREAD_POST_SEND, "install it");
	run_cli(f);

	/* Nothing is waiting inside the turn, so no process stays for it. */
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_WAITING);
	assert_text(record, "waiting-tool", "Bash");
	assert_text(record, "waiting-text", "It wants to use Bash: make install");
	assert_text(record, "session-id", "s-1");
	first = argv_of(1);
	g_assert_null(strstr(first, "bypassPermissions"));
	g_assert_null(strstr(first, "make install)"));

	/* Yes means this command, this once. */
	answer(f, "allow");
	run_cli(f);
	join(f);
	second = argv_of(2);
	g_assert_nonnull(strstr(second, "Bash(make install)"));
	g_assert_nonnull(strstr(second, "s-1"));
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);

	post(f, AI_THREAD_POST_SEND, "anything else?");
	run_cli(f);
	join(f);
	third = argv_of(3);
	g_assert_null(strstr(third, "make install)"));
}

/* One claude per turn, each playing the script in claude.N. ' is ". */
static void
stage_claude(guint n, const gchar *script)
{
	g_autofree gchar *name = g_strdup_printf("claude.%u/script", n);
	g_autofree gchar *text = g_strdelimit(g_strdup(script), "'", '"');

	stage("claude.calls", "0");
	stage(name, text);
}

static gchar *
claude_heard(guint n)
{
	g_autofree gchar *name = g_strdup_printf("claude.%u/requests.log", n);

	return read_staged(name);
}

#define CLAUDE_OPEN "read\nsend {'type':'system','subtype':'init','session_id':'11111111-2222-3333-4444-555555555555'}\necho\n"
#define CLAUDE_CLOSE(text, cost) "send {'type':'assistant','message':{'role':'assistant','content':[{'type':'text','text':'" text "'}]}}\n" \
	"send {'type':'result','subtype':'success','is_error':false,'result':'" text "'," \
	"'session_id':'11111111-2222-3333-4444-555555555555','total_cost_usd':" cost ",'usage':{'input_tokens':7,'output_tokens':3}}\neof\n"
#define CLAUDE_ASKS(id, tool, input) "send {'type':'control_request','request_id':'" id "','request':{'subtype':'can_use_tool'," \
	"'tool_name':'" tool "','input':" input ",'tool_use_id':'t1'}}\n"

/* A CLI that can ask waits inside its turn. */
static void
test_cli_asks(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(AiUsageLedger)  ledger = ai_usage_ledger_new(NULL);
	g_autolist(AiUsageSummary) sums = NULL;
	g_autofree gchar         *argv = NULL;
	g_autofree gchar         *heard = NULL;
	g_autofree gchar         *environment = NULL;
	g_autofree gchar         *session = NULL;
	gint64                    cost;
	gint64                    input;

	(void)data;
	stage_claude(1, CLAUDE_OPEN CLAUDE_ASKS("r1", "Bash", "{'command':'make install'}") "read\n" CLAUDE_CLOSE("installed", "0.25"));
	post(f, AI_THREAD_POST_SEND, "install it");
	run_cli(f);
	until(f, AI_THREAD_STATE_WAITING);
	record = record_of(f);
	assert_text(record, "waiting-tool", "Bash");
	g_assert_true(ai_thread_is_running(f->store, f->id));
	answer(f, "allow");
	join(f);
	heard = claude_heard(1);
	g_assert_nonnull(strstr(heard, "\"behavior\":\"allow\""));
	argv = read_staged("claude.1/argv.log");
	g_assert_nonnull(strstr(argv, "--permission-mode manual"));
	g_assert_null(strstr(argv, "--dangerously-skip-permissions"));
	g_assert_null(strstr(argv, "--allowedTools"));
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_DONE);
	g_assert_cmpstr(ai_thread_record_get_reply(record), ==, "installed");
	g_object_get(record, "cost-micros", &cost, "work-session-id", &session, NULL);
	g_assert_cmpint(cost, ==, 250000);
	ai_thread_get_usage(ai_thread_record_get_thread(record), &input, NULL, NULL, NULL, &cost, NULL);
	g_assert_cmpint(input, ==, 7);
	g_assert_cmpint(cost, ==, 250000);

	/* Its programs can be found by the session they were started for. */
	environment = read_staged("claude.session");
	g_assert_cmpstr(g_strchomp(environment), ==, session);

	sums = ai_usage_ledger_summarise(ledger, NULL, AI_USAGE_GROUP_THREAD, 0, 0, NULL, NULL);
	g_assert_cmpuint(g_list_length(sums), ==, 1);
	g_assert_cmpstr(ai_usage_summary_get_label(sums->data, AI_USAGE_GROUP_THREAD), ==, f->id);
	g_assert_cmpint(ai_usage_summary_get_tokens(sums->data, "input"), ==, 7);
}

static void
test_cli_question(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *heard = NULL;

	(void)data;
	stage_claude(1, CLAUDE_OPEN CLAUDE_ASKS("q", "AskUserQuestion", "{'questions':[{'question':'Which port?','header':'Port',"
	             "'multiSelect':false,'options':[{'label':'80','description':''},{'label':'8080','description':''}]}]}")
	             "read\n" CLAUDE_CLOSE("8080 then", "0.5"));
	post(f, AI_THREAD_POST_SEND, "serve it");
	run_cli(f);
	until(f, AI_THREAD_STATE_WAITING);
	record = record_of(f);
	assert_text(record, "waiting-kind", "question");
	assert_text(record, "waiting-text", "Which port? (80 / 8080)");
	answer(f, "8080");
	join(f);
	heard = claude_heard(1);
	g_assert_nonnull(strstr(heard, "\"Which port?\":\"8080\""));
	g_clear_object(&record);
	record = record_of(f);
	g_assert_cmpstr(ai_thread_record_get_reply(record), ==, "8080 then");
}

/* A plan: the whole of it is shown, and accepting leaves plan mode. */
static void
test_cli_plan(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *details = NULL;
	g_autofree gchar         *heard = NULL;

	(void)data;
	g_assert_true(ai_thread_configure(f->store, f->id, "permission", "plan", 0, NULL));
	stage_claude(1, CLAUDE_OPEN CLAUDE_ASKS("p", "ExitPlanMode", "{'plan':'# First this\\nthen that'}") "read\n"
	             CLAUDE_CLOSE("on it", "0.5"));
	post(f, AI_THREAD_POST_SEND, "plan it");
	run_cli(f);
	until(f, AI_THREAD_STATE_WAITING);
	record = record_of(f);
	assert_text(record, "waiting-kind", "plan");
	details = ai_thread_record_dup_details(record);
	g_assert_nonnull(strstr(details, "then that"));
	answer(f, "allow");
	join(f);
	heard = claude_heard(1);
	g_assert_nonnull(strstr(heard, "\"behavior\":\"allow\""));
	g_clear_object(&record);
	record = record_of(f);
	assert_text(record, "permission", "supervised");
}

/* A provider that cannot be kept to the mode is not run at all. */
static void
test_never_looser(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *detail = NULL;

	(void)data;
	post(f, AI_THREAD_POST_SEND, "go");
	run_cli(f);
	join(f);
	record = record_of(f);
	g_assert_cmpint(ai_thread_record_get_state(record), ==, AI_THREAD_STATE_FAILED);
	g_object_get(record, "detail", &detail, NULL);
	g_assert_nonnull(strstr(detail, "supervised"));
	g_assert_nonnull(strstr(detail, "not run"));
}

/* Nor is one that could send text from outside back out unasked. */
static void
test_outside_provider(Fixture *f, gconstpointer data)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autofree gchar         *detail = NULL;
	g_autofree gchar         *argv = NULL;

	(void)data;
	g_assert_true(ai_thread_configure(f->store, f->id, "external-input", "true", 0, NULL));
	post(f, AI_THREAD_POST_SEND, "go");
	run_cli(f);
	join(f);
	record = record_of(f);
	g_object_get(record, "detail", &detail, NULL);
	g_assert_nonnull(strstr(detail, "before it uses the network"));

	/* grok goes without the web instead. */
	g_assert_true(ai_thread_configure(f->store, f->id, "provider", "grok-build", 0, NULL));
	stage("grok.calls", "0");
	stage("grok.1", GROK_END("ok"));
	post(f, AI_THREAD_POST_SEND, "go");
	run_cli(f);
	join(f);
	argv = argv_of(1);
	g_assert_nonnull(strstr(argv, "--disable-web-search"));
	g_assert_nonnull(strstr(argv, "--deny WebFetch"));
}

/* A file goes with its message, as what it is. */
static void
test_attachment(Fixture *f, gconstpointer data)
{
	g_autofree gchar *path = g_build_filename(sandbox, "notes.txt", NULL);
	const gchar      *files[] = { path, NULL };
	const gchar      *missing[] = { "/nonexistent", NULL };
	g_autofree gchar *said = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	g_assert_true(g_file_set_contents(path, "the contents\n", -1, NULL));
	g_assert_false(ai_thread_post_files(f->store, f->id, AI_THREAD_POST_SEND, "read", missing, 1, &error));
	g_clear_error(&error);
	model_push_text(f->mock, "read it");
	g_assert_true(ai_thread_post_files(f->store, f->id, AI_THREAD_POST_SEND, "read this", files, g_get_real_time(), &error));
	g_assert_no_error(error);

	/* A copy: the original can go. */
	g_assert_cmpint(g_unlink(path), ==, 0);
	run(f);
	join(f);
	said = ai_message_get_text(f->mock->messages->data);
	g_assert_nonnull(strstr(said, "read this"));
	g_assert_nonnull(strstr(said, "the contents"));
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
	g_autofree gchar         *project = NULL;
	g_autofree gchar         *note = NULL;
	g_autofree gchar         *details = NULL;
	g_autoptr(AiThreadStore)  store = ai_thread_store_new(f->store);
	g_autofree gchar         *notice = NULL;

	(void)data;
	git("init -q .");
	project = g_build_filename(work, ".ai-glib.yaml", NULL);
	g_assert_true(g_file_set_contents(project,
		"version: 1\nscripts: { setup: { run: [\"true\"], run-on-worktree-create: true } }\n", -1, NULL));
	git("add .ai-glib.yaml");
	git("commit -q -m start");
	g_assert_true(ai_thread_create_worktree(record, &error));
	g_assert_no_error(error);
	/* Nobody allowed its script, and nobody is there to ask: it is said. */
	g_object_get(record, "worktree-note", &note, NULL);
	g_assert_nonnull(strstr(note, "'setup' waits for your approval"));
	details = ai_thread_record_dup_details(record);
	g_assert_nonnull(strstr(details, "Not ready"));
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

	/* A clean one goes, with the thread that came back from the trash. */
	g_assert_cmpint(g_unlink(file), ==, 0);
	g_assert_true(ai_thread_store_restore(store, f->id, NULL, NULL));
	g_clear_pointer(&notice, g_free);
	g_assert_true(ai_thread_remove(f->store, f->id, &notice, &error));
	g_assert_null(notice);
	g_assert_false(g_file_test(tree, G_FILE_TEST_EXISTS));
}

int
main(int argc, char **argv)
{
	g_autofree gchar *claude = NULL;
	g_autofree gchar *grok = NULL;
	gint              result;

	g_test_init(&argc, &argv, NULL);
	fake_claude = g_canonicalize_filename("tests/fixtures/fake-claude.bash", NULL);
	sandbox = g_dir_make_tmp("ai-automation-thread-XXXXXX", NULL);
	work = g_build_filename(sandbox, "work", NULL);
	g_mkdir(work, 0700);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_STATE_HOME", sandbox, TRUE);
	g_setenv("XDG_CONFIG_HOME", sandbox, TRUE);
	g_setenv("XDG_DATA_HOME", sandbox, TRUE);
	g_assert_cmpint(g_chdir(work), ==, 0);

	/* Turn N plays claude.N/script. */
	claude = g_build_filename(sandbox, "claude", NULL);
	{
		g_autofree gchar *text = g_strdup_printf("#!/bin/bash\n"
			"dir=\"$(dirname \"$0\")\"\n"
			"n=$(( $(< \"${dir}/claude.calls\") + 1 )); echo \"$n\" > \"${dir}/claude.calls\"\n"
			"echo \"${AI_GLIB_SESSION}\" > \"${dir}/claude.session\"\n"
			"FAKE_CLAUDE_DIR=\"${dir}/claude.$n\" exec '%s' \"$@\"\n", fake_claude);

		g_assert_true(g_file_set_contents(claude, text, -1, NULL));
	}

	/* Call N prints grok.N and records what it was given. */
	grok = g_build_filename(sandbox, "grok", NULL);
	g_assert_true(g_file_set_contents(grok,
		"#!/bin/bash\n"
		"cd \"$(dirname \"$0\")\" || exit 1\n"
		"n=$(( $(< grok.calls) + 1 )); echo \"$n\" > grok.calls\n"
		"printf '%s\\n' \"$@\" > \"grok.argv.$n\"\n"
		"cat > /dev/null\n"
		"cat \"grok.$n\"\n", -1, NULL));
	g_assert_cmpint(g_chmod(claude, 0755), ==, 0);
	g_assert_cmpint(g_chmod(grok, 0755), ==, 0);
	g_setenv("CLAUDE_CODE_PATH", claude, TRUE);
	g_setenv("GROK_PATH", grok, TRUE);
	g_setenv("OPENCODE_PATH", "/bin/false", TRUE);
	g_setenv("CURSOR_AGENT_PATH", "/bin/false", TRUE);

#define ADD(name, func) g_test_add("/automation/thread/" name, Fixture, NULL, set_up, func, tear_down)
	ADD("two-messages", test_two_messages);
	ADD("history", test_history);
	ADD("approval", test_approval);
	ADD("modes", test_modes);
	ADD("described-whole", test_described_whole);
	ADD("edits-stay-inside", test_edits_stay_inside);
	ADD("answered-twice", test_answered_twice);
	ADD("outside-asks", test_outside_asks);
	ADD("outside-allowed", test_outside_allowed);
	ADD("outside-follows", test_outside_follows);
	ADD("outside-plan", test_outside_plan);
	ADD("ordinary-fetches", test_ordinary_fetches);
	ADD("limit", test_limit);
	ADD("limit-resumes", test_limit_resumes);
	ADD("question", test_question);
	ADD("stop", test_stop);
	ADD("bounds", test_bounds);
	ADD("waiting-is-free", test_waiting_is_free);
	ADD("wait-ends", test_wait_ends);
	ADD("told-to-end", test_told_to_end);
	ADD("because", test_because);
	ADD("one-list", test_one_list);
	ADD("attachment", test_attachment);
	ADD("peek", test_peek);
	ADD("inbox", test_inbox);
	ADD("malformed-record", test_malformed_record);
	ADD("worktree", test_worktree);
#undef ADD
	g_test_add("/automation/thread/cli-refused", Fixture, "grok-build", set_up, test_cli_refused, tear_down);
	g_test_add("/automation/thread/cli-asks", Fixture, "claude-code", set_up, test_cli_asks, tear_down);
	g_test_add("/automation/thread/cli-question", Fixture, "claude-code", set_up, test_cli_question, tear_down);
	g_test_add("/automation/thread/cli-plan", Fixture, "claude-code", set_up, test_cli_plan, tear_down);
	g_test_add("/automation/thread/outside-provider", Fixture, "cursor", set_up, test_outside_provider, tear_down);
	g_test_add("/automation/thread/never-looser", Fixture, "opencode", set_up, test_never_looser, tear_down);
	g_test_add_func("/automation/thread/request", test_request);
	g_test_add_func("/automation/thread/request-shown", test_request_shown);
	result = g_test_run();

	{
		const gchar *remove[] = { "rm", "-rf", sandbox, NULL };

		g_spawn_sync(NULL, (gchar **)remove, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
	}

	g_free(sandbox);
	g_free(work);
	g_free(fake_claude);
	return result;
}
