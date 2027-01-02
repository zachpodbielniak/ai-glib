/*
 * test-conversation-context.c - The context window, compaction and rewinding
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A mock provider, a loopback server and a stand-in for claude.  HOME and
 * the working directory are a private sandbox, and no model is asked
 * anything.
 */

#include <ai-glib.h>

#include <string.h>
#include <glib/gstdio.h>

#include "test-server.h"

static gchar *sandbox = NULL;

/* ---- Helpers ---- */

typedef struct
{
	gboolean  done;
	gboolean  ok;
	gchar    *message;
	GError   *error;
} Wait;

static void
wait_clear(Wait *wait)
{
	g_clear_error(&wait->error);
	g_clear_pointer(&wait->message, g_free);
	wait->done = FALSE;
}

static void
on_sent(GObject *source, GAsyncResult *result, gpointer data)
{
	Wait *wait = data;

	wait->ok = ai_conversation_send_finish(AI_CONVERSATION(source), result, &wait->error);
	wait->done = TRUE;
}

static void
on_compacted(GObject *source, GAsyncResult *result, gpointer data)
{
	Wait *wait = data;

	wait->ok = ai_conversation_compact_finish(AI_CONVERSATION(source), result,
	                                          &wait->message, &wait->error);
	wait->done = TRUE;
}

static void
run_until(gboolean *flag)
{
	while (!*flag)
		g_main_context_iteration(NULL, TRUE);
}

static void
send(AiConversation *conversation, const gchar *text)
{
	Wait wait = { FALSE, FALSE, NULL, NULL };

	ai_conversation_send_async(conversation, text, NULL, on_sent, &wait);
	run_until(&wait.done);
	g_assert_no_error(wait.error);
	g_assert_true(wait.ok);
}

static void
compact(AiConversation *conversation, const gchar *instructions, Wait *wait)
{
	ai_conversation_compact_async(conversation, instructions, NULL, on_compacted, wait);
	run_until(&wait->done);
}

static gchar *
text_at(GList *messages, gint index)
{
	AiMessage *message = g_list_nth_data(messages, index < 0
		? g_list_length(messages) + (guint)index : (guint)index);

	g_assert_nonnull(message);
	return ai_message_get_text(message);
}

static void
assert_has(const gchar *text, const gchar *needle)
{
	if (text == NULL || strstr(text, needle) == NULL)
		g_error("expected \"%s\" in: %s", needle, text != NULL ? text : "(null)");
}

static void
assert_lacks(const gchar *text, const gchar *needle)
{
	if (text != NULL && strstr(text, needle) != NULL)
		g_error("did not expect \"%s\" in: %s", needle, text);
}

static AiConversation *
talk(AiMockProvider **mock, guint turns)
{
	AiConversation *conversation;
	guint i;

	*mock = ai_mock_provider_new();
	conversation = ai_conversation_new(G_OBJECT(*mock));
	for (i = 1; i <= turns; i++)
	{
		g_autofree gchar *question = g_strdup_printf("question %u", i);
		g_autofree gchar *answer = g_strdup_printf("answer %u", i);

		ai_mock_provider_push_text(*mock, answer);
		send(conversation, question);
	}
	return conversation;
}

static void
on_history_changed(AiConversation *conversation, AiHistoryChange change, gpointer data)
{
	g_string_append_printf(data, "%d", change);
}

/* ---- The meter ---- */

static void
test_meter_words(void)
{
	g_autoptr(AiContextMeter) meter = ai_context_meter_new();
	gchar *text;

#define TEXT(call, expected) \
	G_STMT_START { text = call; g_assert_cmpstr(text, ==, expected); g_free(text); } G_STMT_END

	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, -1);
	g_assert_cmpint(ai_context_meter_get_remaining(meter), ==, -1);
	g_assert_cmpfloat(ai_context_meter_get_share(meter), ==, -1.0);
	g_assert_cmpint(ai_context_meter_get_level(meter), ==, AI_CONTEXT_UNKNOWN);
	TEXT(ai_context_meter_dup_text(meter), "Context unknown");
	TEXT(ai_context_meter_dup_short_text(meter), NULL);

	ai_context_meter_set_tokens(meter, 42000, AI_CONTEXT_SOURCE_PROVIDER);
	TEXT(ai_context_meter_dup_text(meter), "42k tokens, window unknown");
	TEXT(ai_context_meter_dup_short_text(meter), "42k");
	ai_context_meter_set_window(meter, 200000, AI_CONTEXT_SOURCE_CATALOG);
	TEXT(ai_context_meter_dup_text(meter), "42k of 200k tokens (21%)");
	g_assert_cmpint(ai_context_meter_get_level(meter), ==, AI_CONTEXT_FINE);
	g_assert_cmpint(ai_context_meter_get_remaining(meter), ==, 158000);

	/* The mark is where it starts to look near. */
	ai_context_meter_set_threshold(meter, 0.2);
	g_assert_cmpint(ai_context_meter_get_level(meter), ==, AI_CONTEXT_NEAR);
	TEXT(ai_context_meter_dup_details(meter),
	     "42k of 200k tokens (21%)\nIn use: reported by the provider\n"
	     "Window: from the model catalog\nLeft: 158k tokens\nCompacted at: 40k tokens (20%)");

	ai_context_meter_set_tokens(meter, 190000, AI_CONTEXT_SOURCE_ESTIMATE);
	TEXT(ai_context_meter_dup_text(meter), "about 190k of 200k tokens (95%)");
	TEXT(ai_context_meter_dup_short_text(meter), "~95%");
	g_assert_cmpint(ai_context_meter_get_level(meter), ==, AI_CONTEXT_FULL);

	/* Something is never nothing, nor most of it all of it. */
	ai_context_meter_set_tokens(meter, 12, AI_CONTEXT_SOURCE_PROVIDER);
	TEXT(ai_context_meter_dup_text(meter), "12 of 200k tokens (<1%)");
	ai_context_meter_set_tokens(meter, 199999, AI_CONTEXT_SOURCE_PROVIDER);
	TEXT(ai_context_meter_dup_short_text(meter), ">99%");
	/* More than fits is full, not 120%. */
	ai_context_meter_set_tokens(meter, 240000, AI_CONTEXT_SOURCE_PROVIDER);
	TEXT(ai_context_meter_dup_short_text(meter), "100%");
	ai_context_meter_set_window(meter, 1000000, AI_CONTEXT_SOURCE_PROVIDER);
	TEXT(ai_context_meter_dup_text(meter), "240k of 1M tokens (24%)");
#undef TEXT
}

static void
count_changes(AiContextMeter *meter, gpointer data)
{
	(*(guint *)data)++;
}

static void
test_meter_turns(void)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(mock));
	AiContextMeter *meter = ai_conversation_get_context_meter(conversation);
	guint changes = 0;

	g_signal_connect(meter, "changed", G_CALLBACK(count_changes), &changes);
	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, -1);

	/* Nothing is reported: counted here, and said to be a count. */
	ai_mock_provider_push_text(mock, "hello");
	send(conversation, "a question of some length, for there to be something to count");
	g_assert_cmpint(ai_context_meter_get_tokens(meter), >, 10);
	g_assert_cmpint(ai_context_meter_get_tokens_source(meter), ==, AI_CONTEXT_SOURCE_ESTIMATE);
	g_assert_cmpuint(changes, >, 0);

	ai_mock_provider_set_usage(mock, 1000, 50);
	ai_mock_provider_push_text(mock, "hello");
	send(conversation, "again");
	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, 1050);
	g_assert_cmpint(ai_context_meter_get_tokens_source(meter), ==, AI_CONTEXT_SOURCE_PROVIDER);

	/* The last request's, not the sum of them. */
	ai_mock_provider_set_usage(mock, 1100, 60);
	ai_mock_provider_push_text(mock, "hello");
	send(conversation, "and again");
	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, 1160);

	ai_conversation_clear(conversation);
	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, -1);
}

static const gchar CLAUDE_BODY[] =
	"{\"id\":\"msg_1\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-sonnet-5\","
	"\"content\":[{\"type\":\"text\",\"text\":\"the reply\"}],\"stop_reason\":\"end_turn\","
	"\"usage\":{\"input_tokens\":11,\"output_tokens\":7,\"cache_read_input_tokens\":5000,"
	"\"cache_creation_input_tokens\":300}}";

static const gchar CLAUDE_SSE[] =
	"event: message_start\n"
	"data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\",\"model\":\"claude-sonnet-5\","
	"\"usage\":{\"input_tokens\":11,\"cache_read_input_tokens\":5000,"
	"\"cache_creation_input_tokens\":300,\"output_tokens\":1}}}\n\n"
	"event: content_block_start\n"
	"data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
	"event: content_block_delta\n"
	"data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
	"event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
	"event: message_delta\n"
	"data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":7}}\n\n"
	"event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";

static AiClaudeClient *
claude_at(TServer *ts)
{
	g_autoptr(AiConfig) config = ai_config_new();

	ai_config_set_base_url(config, AI_PROVIDER_CLAUDE, ts->base_url);
	ai_config_set_api_key(config, AI_PROVIDER_CLAUDE, "test-key");
	return ai_claude_client_new_with_config(config);
}

static JsonObject *
mark_of(JsonObject *block)
{
	return json_object_has_member(block, "cache_control")
		? json_object_get_object_member(block, "cache_control") : NULL;
}

/* The wire form of the public documentation, and what the counts mean. */
static void
test_claude_cache(gconstpointer data)
{
	gboolean stream = GPOINTER_TO_INT(data);
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = claude_at(ts);
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(client));
	AiContextMeter *meter = ai_conversation_get_context_meter(conversation);
	guint i;

	ai_client_set_model(AI_CLIENT(client), AI_CLAUDE_MODEL_SONNET_5);
	g_assert_cmpint(ai_context_meter_get_window(meter), >, 0);
	g_assert_cmpint(ai_context_meter_get_window_source(meter), ==, AI_CONTEXT_SOURCE_CATALOG);

	if (stream)
		tserver_set_response_full(ts, 200, "text/event-stream", CLAUDE_SSE);
	else
		tserver_set_response(ts, 200, CLAUDE_BODY);
	ai_conversation_set_stream(conversation, stream);
	ai_conversation_set_system_prompt(conversation, "Be brief.");

	for (i = 0; i < 3; i++)
	{
		guint lifetime = i == 0 ? 300 : i == 1 ? 3600 : 0;
		g_autoptr(JsonParser) parser = NULL;
		JsonObject *root;
		JsonArray *messages;
		JsonNode *system;
		JsonObject *last;
		guint j;
		guint marks = 0;

		if (i > 0)
			g_object_set(client, "cache-lifetime", lifetime, NULL);
		send(conversation, "hello");
		root = tserver_last_json(ts, &parser);
		system = json_object_get_member(root, "system");
		messages = json_object_get_array_member(root, "messages");
		g_assert_false(json_object_has_member(root, "cache_control"));

		for (j = 0; j + 1 < json_array_get_length(messages); j++)
		{
			g_autofree gchar *text = json_to_string(json_array_get_element(messages, j), FALSE);

			marks += strstr(text, "cache_control") != NULL;
		}
		g_assert_cmpuint(marks, ==, 0);

		last = json_array_get_object_element(messages, json_array_get_length(messages) - 1);
		if (lifetime == 0)
		{
			g_assert_cmpstr(json_node_get_string(system), ==, "Be brief.");
			g_autofree gchar *text = tserver_dup_last_body(ts);
			assert_lacks(text, "cache_control");
			continue;
		}
		{
			JsonObject *block = json_array_get_object_element(json_node_get_array(system), 0);
			JsonArray *content = json_object_get_array_member(last, "content");
			JsonObject *mark = mark_of(json_array_get_object_element(content,
				json_array_get_length(content) - 1));

			g_assert_cmpstr(json_object_get_string_member(block, "text"), ==, "Be brief.");
			g_assert_nonnull(mark_of(block));
			g_assert_nonnull(mark);
			g_assert_cmpstr(json_object_get_string_member(mark, "type"), ==, "ephemeral");
			if (lifetime == 3600)
				g_assert_cmpstr(json_object_get_string_member(mark, "ttl"), ==, "1h");
			else
				g_assert_false(json_object_has_member(mark, "ttl"));
		}
	}

	/* What came from the cache is in the context like the rest. */
	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, 11 + 5000 + 300 + 7);
	g_assert_cmpint(ai_context_meter_get_tokens_source(meter), ==, AI_CONTEXT_SOURCE_PROVIDER);
	tserver_free(ts);
}

/* ---- Compaction ---- */

static void
test_compact_summary(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 5);
	g_autoptr(AiMockProvider) owned = mock;
	AiTranscript *transcript = ai_conversation_get_transcript(conversation);
	g_autoptr(GString) changes = g_string_new(NULL);
	Wait wait = { FALSE, FALSE, NULL, NULL };
	g_autofree gchar *asked = NULL;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *kept = NULL;
	g_autofree gchar *newest = NULL;
	g_autoptr(GError) error = NULL;
	guint blocks = ai_transcript_get_n_blocks(transcript);

	g_signal_connect(conversation, "history-changed", G_CALLBACK(on_history_changed), changes);
	g_object_set(conversation, "pinned-facts", "The budget is 12 euros.", NULL);
	ai_conversation_set_system_prompt(conversation, "the system prompt");
	g_assert_cmpint(ai_conversation_get_compact_method(conversation, NULL), ==, AI_COMPACT_SUMMARY);
	g_assert_false(ai_conversation_can_undo_compaction(conversation));

	ai_mock_provider_push_text(mock, "THE SUMMARY");
	compact(conversation, "keep the numbers", &wait);
	g_assert_no_error(wait.error);
	g_assert_true(wait.ok);
	assert_has(wait.message, "6 earlier messages");

	/* It was asked with everything a turn is sent, and the wish. */
	g_assert_cmpuint(g_list_length(ai_mock_provider_get_last_messages(mock)), ==, 11);
	asked = text_at(ai_mock_provider_get_last_messages(mock), -1);
	assert_has(asked, "Reply with the summary only.");
	assert_has(asked, "keep the numbers");
	g_assert_cmpstr(ai_mock_provider_get_last_system_prompt(mock), ==, "the system prompt");

	/* Summary, an answer to it, and the two newest turns word for word. */
	g_assert_cmpuint(g_list_length(ai_conversation_get_messages(conversation)), ==, 6);
	summary = text_at(ai_conversation_get_messages(conversation), 0);
	assert_has(summary, "THE SUMMARY");
	assert_has(summary, "The budget is 12 euros.");
	kept = text_at(ai_conversation_get_messages(conversation), 2);
	g_assert_cmpstr(kept, ==, "question 4");
	newest = text_at(ai_conversation_get_messages(conversation), -1);
	g_assert_cmpstr(newest, ==, "answer 5");

	/* The transcript is whole, and says it. */
	g_assert_cmpuint(ai_transcript_get_n_blocks(transcript), ==, blocks + 1);
	g_assert_true(AI_IS_VIEW_STATUS_BLOCK(ai_transcript_get_last(transcript)));
	g_assert_cmpuint(ai_conversation_get_n_turns(conversation), ==, 5);

	/* Nothing is left to do at once, and no turn was lost by asking. */
	wait_clear(&wait);
	g_assert_true(ai_conversation_can_undo_compaction(conversation));
	g_assert_true(ai_conversation_undo_compaction(conversation, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(ai_conversation_get_messages(conversation)), ==, 10);
	g_assert_false(ai_conversation_undo_compaction(conversation, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);

	/* A turn sent since is what ends the possibility. */
	ai_mock_provider_push_text(mock, "SUMMARY TWO");
	compact(conversation, NULL, &wait);
	g_assert_true(wait.ok);
	wait_clear(&wait);
	ai_mock_provider_push_text(mock, "answer 6");
	send(conversation, "question 6");
	g_assert_false(ai_conversation_can_undo_compaction(conversation));
	g_assert_cmpuint(g_list_length(ai_mock_provider_get_last_messages(mock)), ==, 7);
	g_assert_cmpstr(changes->str, ==, "121");
}

static AiMessage *
tool_call(const gchar *id)
{
	AiMessage *message = ai_message_new(AI_ROLE_ASSISTANT);

	ai_message_add_content_block(message, AI_CONTENT_BLOCK(
		ai_tool_use_new_from_json_string(id, "read", "{\"path\":\"x\"}")));
	return message;
}

/* The results of tools have a person's role on the wire.  A turn is not
 * cut there. */
static void
test_compact_keeps_pairs(void)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(mock));
	g_autoptr(GError) error = NULL;
	Wait wait = { FALSE, FALSE, NULL, NULL };
	GList *messages = NULL;
	GList *l;
	guint i;

	for (i = 0; i < 4; i++)
	{
		g_autofree gchar *id = g_strdup_printf("call-%u", i);
		g_autofree gchar *question = g_strdup_printf("q%u", i);

		messages = g_list_append(messages, ai_message_new_user(question));
		messages = g_list_append(messages, tool_call(id));
		messages = g_list_append(messages, ai_message_new_tool_result(id, "contents", FALSE));
		messages = g_list_append(messages, ai_message_new_assistant("done"));
	}
	g_assert_true(ai_conversation_set_messages(conversation, messages, &error));
	g_assert_no_error(error);
	g_list_free_full(messages, g_object_unref);

	g_object_set(conversation, "compact-keep-turns", 1, NULL);
	ai_mock_provider_push_text(mock, "S");
	compact(conversation, NULL, &wait);
	g_assert_no_error(wait.error);

	l = ai_conversation_get_messages(conversation);
	g_assert_cmpuint(g_list_length(l), ==, 6);
	{
		g_autofree gchar *first = text_at(l, 2);
		GList *call = ai_message_get_content_blocks(g_list_nth_data(l, 3));
		GList *answer = ai_message_get_content_blocks(g_list_nth_data(l, 4));

		g_assert_cmpstr(first, ==, "q3");
		g_assert_true(AI_IS_TOOL_USE(call->data));
		g_assert_true(AI_IS_TOOL_RESULT(answer->data));
		g_assert_cmpstr(ai_tool_use_get_id(call->data), ==,
		                ai_tool_result_get_tool_use_id(answer->data));
	}
	wait_clear(&wait);
}

/* Whatever goes wrong, the conversation is what it was. */
static void
test_compact_fails(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 1);
	g_autoptr(AiMockProvider) owned = mock;
	g_autofree gchar *reason = NULL;
	Wait wait = { FALSE, FALSE, NULL, NULL };
	guint i;

	g_assert_cmpint(ai_conversation_get_compact_method(conversation, &reason), ==, AI_COMPACT_NONE);
	assert_has(reason, "nothing to compact");
	compact(conversation, NULL, &wait);
	g_assert_error(wait.error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	wait_clear(&wait);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, 1);

	for (i = 0; i < 3; i++)
	{
		ai_mock_provider_push_text(mock, "a");
		send(conversation, "q");
	}
	ai_mock_provider_push_error(mock, "overloaded");
	compact(conversation, NULL, &wait);
	g_assert_error(wait.error, AI_ERROR, AI_ERROR_SERVER_ERROR);
	wait_clear(&wait);
	ai_mock_provider_push_text(mock, "  ");
	compact(conversation, NULL, &wait);
	g_assert_error(wait.error, AI_ERROR, AI_ERROR_INVALID_RESPONSE);
	wait_clear(&wait);

	/* Stopped by the person. */
	ai_mock_provider_set_delay_ms(mock, 50);
	ai_mock_provider_push_text(mock, "S");
	ai_conversation_compact_async(conversation, NULL, NULL, on_compacted, &wait);
	g_assert_true(ai_conversation_get_busy(conversation));
	g_assert_cmpstr(ai_conversation_get_activity(conversation), ==, "Compacting the conversation");
	ai_conversation_cancel(conversation);
	run_until(&wait.done);
	g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	wait_clear(&wait);

	g_assert_false(ai_conversation_get_busy(conversation));
	g_assert_null(ai_conversation_get_activity(conversation));
	g_assert_false(ai_conversation_can_undo_compaction(conversation));
	g_assert_cmpuint(g_list_length(ai_conversation_get_messages(conversation)), ==, 8);
}

/* A history that does not fit cannot be summarised whole either. */
static void
test_compact_too_long(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = claude_at(ts);
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(client));
	Wait wait = { FALSE, FALSE, NULL, NULL };
	guint i;
	guint hits;

	ai_conversation_set_stream(conversation, FALSE);
	tserver_set_response(ts, 200, CLAUDE_BODY);
	for (i = 0; i < 10; i++)
		send(conversation, "q");
	hits = tserver_hits(ts);
	tserver_set_response(ts, 400, "{\"type\":\"error\",\"error\":{\"type\":\"invalid_request_error\","
		"\"message\":\"prompt is too long: 210000 tokens > 200000 maximum\"}}");
	compact(conversation, NULL, &wait);
	g_assert_nonnull(wait.error);
	assert_has(wait.error->message, "too long");
	/* Tried again with less each time, and not for ever. */
	g_assert_cmpuint(tserver_hits(ts) - hits, ==, 4);
	{
		g_autoptr(JsonParser) parser = NULL;
		JsonArray *sent = json_object_get_array_member(tserver_last_json(ts, &parser), "messages");

		g_assert_cmpuint(json_array_get_length(sent), <, 10);
		g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(sent, 0), "role"),
		                ==, "user");
	}
	g_assert_cmpuint(g_list_length(ai_conversation_get_messages(conversation)), ==, 20);
	wait_clear(&wait);
	tserver_free(ts);
}

static void
test_compact_at(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 4);
	g_autoptr(AiMockProvider) owned = mock;
	AiContextMeter *meter = ai_conversation_get_context_meter(conversation);
	guint calls = ai_mock_provider_get_call_count(mock);
	g_autofree gchar *first = NULL;
	g_autofree gchar *last = NULL;

	ai_context_meter_set_window(meter, 2000, AI_CONTEXT_SOURCE_HOST);
	ai_context_meter_set_tokens(meter, 1500, AI_CONTEXT_SOURCE_PROVIDER);

	/* Off unless asked for. */
	ai_mock_provider_set_usage(mock, 1500, 10);
	ai_mock_provider_push_text(mock, "answer 5");
	send(conversation, "question 5");
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, calls + 1);

	g_object_set(conversation, "compact-at", 0.7, NULL);
	g_assert_cmpfloat(ai_context_meter_get_threshold(meter), ==, 0.7);
	ai_mock_provider_push_text(mock, "AUTOMATIC SUMMARY");
	ai_mock_provider_push_text(mock, "answer 6");
	send(conversation, "question 6");
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, calls + 3);

	/* The turn went out after it, and is not part of it. */
	first = text_at(ai_mock_provider_get_last_messages(mock), 0);
	last = text_at(ai_mock_provider_get_last_messages(mock), -1);
	assert_has(first, "AUTOMATIC SUMMARY");
	g_assert_cmpstr(last, ==, "question 6");
	g_assert_cmpuint(g_list_length(ai_mock_provider_get_last_messages(mock)), ==, 7);

	/* When it cannot be done the turn is sent all the same. */
	ai_mock_provider_push_text(mock, "a");
	send(conversation, "q7");
	ai_mock_provider_push_error(mock, "overloaded");
	ai_mock_provider_push_text(mock, "answer after all");
	ai_context_meter_set_tokens(meter, 1900, AI_CONTEXT_SOURCE_PROVIDER);
	send(conversation, "question 8");
	{
		g_autofree gchar *answer = text_at(ai_conversation_get_messages(conversation), -1);

		g_assert_cmpstr(answer, ==, "answer after all");
	}
}

static gboolean
hold(AiConversation *conversation, gpointer data)
{
	return *(gboolean *)data;
}

static gboolean
set_flag(gpointer data)
{
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

static void
spin(guint ms)
{
	gboolean over = FALSE;

	g_timeout_add(ms, set_flag, &over);
	run_until(&over);
}

static void
test_compact_idle(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 4);
	g_autoptr(AiMockProvider) owned = mock;
	guint calls = ai_mock_provider_get_call_count(mock);
	gboolean held = TRUE;

	g_signal_connect(conversation, "hold-compaction", G_CALLBACK(hold), &held);
	ai_mock_provider_set_fallback(mock, "IDLE SUMMARY");
	ai_mock_provider_set_usage(mock, 900, 10);
	/* One second of cache, and the request half a second before its end. */
	g_object_set(conversation, "cache-lifetime", 1, "compact-idle-floor", 1000, NULL);

	/* Off; then below the floor; then held back. */
	send(conversation, "q");
	spin(1100);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, calls + 1);
	g_object_set(conversation, "compact-idle", TRUE, NULL);
	send(conversation, "q");
	spin(1100);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, calls + 2);
	ai_mock_provider_set_usage(mock, 2000, 10);
	send(conversation, "q");
	spin(1100);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, calls + 3);

	held = FALSE;
	send(conversation, "q");
	spin(1100);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, calls + 5);
	g_assert_false(ai_conversation_get_busy(conversation));
	g_assert_true(ai_conversation_can_undo_compaction(conversation));
	/* Once: there is no turn to follow it. */
	spin(1100);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, calls + 5);

	/* The timer goes with the conversation. */
	send(conversation, "q");
	g_clear_object(&conversation);
	spin(700);
	g_assert_cmpuint(ai_mock_provider_get_call_count(mock), ==, calls + 6);
}

/* ---- A wrapped program ---- */

/* Plays out.N for the Nth start; keeps argv.N and stdin.N. */
static gchar *
stub_claude(const gchar *name)
{
	g_autofree gchar *dir = g_build_filename(sandbox, name, NULL);
	g_autofree gchar *path = g_build_filename(dir, "claude", NULL);
	g_autofree gchar *script = g_strdup_printf(
		"#!/bin/bash\n"
		"d='%s'\n"
		"n=$(($(cat \"$d/count\" 2>/dev/null || echo 0) + 1))\n"
		"echo \"$n\" > \"$d/count\"\n"
		"printf '%%s\\n' \"$@\" > \"$d/argv.$n\"\n"
		"cat > \"$d/stdin.$n\"\n"
		"cat \"$d/out.$n\"\n"
		"[[ -e \"$d/exit.$n\" ]] && { echo 'No message found with message.uuid of: u1' >&2; exit 1; }\n"
		"exit 0\n", dir);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	return g_steal_pointer(&dir);
}

static void
stage(const gchar *dir, guint n, const gchar *session, const gchar *lines, const gchar *result)
{
	g_autofree gchar *name = g_strdup_printf("out.%u", n);
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *text = g_strdup_printf(
		"{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"%s\"}\n%s"
		"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"session_id\":\"%s\","
		"\"result\":\"%s\",\"usage\":{\"input_tokens\":40,\"cache_read_input_tokens\":90000,"
		"\"cache_creation_input_tokens\":800,\"output_tokens\":300}}\n",
		session, lines, session, result);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gchar *
slurp(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

#define S1 "11111111-1111-4111-8111-111111111111"
#define S2 "22222222-2222-4222-8222-222222222222"
#define S3 "33333333-3333-4333-8333-333333333333"

static gchar *
assistant(const gchar *uuid, const gchar *text, gint input, gint read)
{
	return g_strdup_printf("{\"type\":\"assistant\",\"uuid\":\"%s\",\"message\":{\"model\":\"claude-opus-5-6\","
		"\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"%s\"}],"
		"\"usage\":{\"input_tokens\":%d,\"cache_read_input_tokens\":%d,"
		"\"cache_creation_input_tokens\":0,\"output_tokens\":5}}}\n", uuid, text, input, read);
}

static AiConversation *
claude_code(const gchar *dir)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autofree gchar *path = g_build_filename(dir, "claude", NULL);

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), path);
	ai_cli_client_set_model(AI_CLI_CLIENT(client), "claude-opus-5-6");
	return ai_conversation_new(G_OBJECT(client));
}

static void
test_native_compaction(void)
{
	g_autofree gchar *dir = stub_claude("native");
	g_autoptr(AiConversation) conversation = claude_code(dir);
	AiCliClient *cli = AI_CLI_CLIENT(ai_conversation_get_provider(conversation));
	AiContextMeter *meter = ai_conversation_get_context_meter(conversation);
	g_autofree gchar *one = assistant("u0", "looking", 10, 20000);
	g_autofree gchar *two = assistant("u1", "done", 12, 30000);
	g_autofree gchar *lines = g_strconcat(one, two, NULL);
	g_autofree gchar *reason = NULL;
	g_autofree gchar *argv = NULL;
	g_autofree gchar *input = NULL;
	g_autoptr(GError) error = NULL;
	Wait wait = { FALSE, FALSE, NULL, NULL };

	g_assert_cmpint(ai_conversation_get_compact_method(conversation, &reason), ==, AI_COMPACT_NONE);
	assert_has(reason, "no session");

	stage(dir, 1, S1, lines, "done");
	send(conversation, "hello");
	/* The last request's, not the turn's ninety thousand. */
	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, 30017);
	g_assert_cmpint(ai_context_meter_get_tokens_source(meter), ==, AI_CONTEXT_SOURCE_PROVIDER);
	g_assert_cmpint(ai_context_meter_get_window(meter), >, 30017);
	g_assert_cmpint(ai_conversation_get_compact_method(conversation, NULL), ==, AI_COMPACT_NATIVE);

	stage(dir, 2, S2, "{\"type\":\"system\",\"subtype\":\"compact_boundary\",\"compact_metadata\":"
		"{\"trigger\":\"manual\",\"pre_tokens\":30017}}\n", "");
	compact(conversation, "keep the paths", &wait);
	g_assert_no_error(wait.error);
	assert_has(wait.message, "30k tokens before");
	argv = slurp(dir, "argv.2");
	input = slurp(dir, "stdin.2");
	assert_has(argv, "--resume=" S1 "\n");
	assert_has(argv, "--fork-session\n");
	assert_has(input, "/compact keep the paths");
	g_assert_true(g_str_has_prefix(g_strstrip(input), "/compact"));
	g_assert_cmpstr(ai_cli_client_get_session_id(cli), ==, S2);
	/* Not known until the next turn, and not said to be nothing. */
	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, -1);
	wait_clear(&wait);

	/* The session before it is still there to go back to. */
	g_assert_true(ai_conversation_undo_compaction(conversation, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(ai_cli_client_get_session_id(cli), ==, S1);
	g_assert_cmpint(ai_context_meter_get_tokens(meter), ==, 30017);

	/* It says when it did not, and is believed. */
	stage(dir, 3, S3, "", "Not enough messages to compact.");
	compact(conversation, NULL, &wait);
	g_assert_error(wait.error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	assert_has(wait.error->message, "Not enough messages to compact.");
	g_assert_cmpstr(ai_cli_client_get_session_id(cli), ==, S1);
	g_assert_false(ai_cli_client_get_fork_session(cli));
	wait_clear(&wait);
}

/* An agent that met the account's limit has not failed at its task: the
 * model that started it hears which, and until when. */
static void
test_agent_limit(void)
{
	g_autofree gchar *dir = stub_claude("agent-limit");
	g_autofree gchar *path = g_build_filename(dir, "claude", NULL);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(mock));
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiBrigade *brigade = ai_conversation_enable_background_agents(conversation, 2);
	g_autoptr(AiAgent) agent = NULL;
	gint64 reset = 0;
	guint i;

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), path);
	stage(dir, 1, S1, "{\"type\":\"assistant\",\"message\":{\"model\":\"<synthetic>\",\"role\":\"assistant\","
		"\"content\":[{\"type\":\"text\",\"text\":\"You've hit your session limit · resets 6:50pm (UTC)\"}],"
		"\"usage\":{\"input_tokens\":0,\"output_tokens\":0}}}\n", "");
	agent = ai_agent_new("helper", AI_PROVIDER(client));
	ai_agent_set_description(agent, "look around");
	g_assert_false(ai_agent_get_limit(agent, NULL));
	g_assert_true(ai_brigade_start(brigade, agent, "go", NULL));
	for (i = 0; i < 500 && ai_agent_get_state(agent) != AI_AGENT_STATE_FAILED; i++)
		spin(10);
	g_assert_true(ai_agent_get_limit(agent, &reset));
	g_assert_cmpint(reset, >, g_get_real_time());

	ai_conversation_set_local_tools(conversation, TRUE);
	ai_mock_provider_push_text(mock, "first");
	ai_mock_provider_push_text(mock, "then");
	send(conversation, "how is it going?");
	{
		GString *all = g_string_new(NULL);
		GList *l;

		for (l = ai_mock_provider_get_last_messages(mock); l != NULL; l = l->next)
		{
			g_autofree gchar *text = ai_message_get_text(l->data);

			g_string_append(all, text != NULL ? text : "");
		}
		assert_has(all->str, "Background agent 'helper' failed: look around (Usage limit reached; it resets in");
		g_string_free(all, TRUE);
	}
}

/* ---- Rewinding ---- */

static void
test_rewind(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 4);
	g_autoptr(AiMockProvider) owned = mock;
	AiTranscript *transcript = ai_conversation_get_transcript(conversation);
	AiViewBlock *block = NULL;
	AiMessage *message = NULL;
	AiRewindMethod method = AI_REWIND_NONE;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *text = NULL;
	guint position = 0;
	Wait wait = { FALSE, FALSE, NULL, NULL };

	g_assert_cmpuint(ai_conversation_get_n_turns(conversation), ==, 4);
	g_assert_true(ai_conversation_get_turn(conversation, 2, &block, &message));
	text = ai_message_get_text(message);
	g_assert_cmpstr(text, ==, "question 3");
	g_assert_cmpint(ai_conversation_find_turn(conversation, block), ==, 2);
	g_assert_true(ai_transcript_find_block(transcript, block, &position));
	g_assert_cmpint(ai_conversation_find_turn(conversation,
		ai_transcript_get_block(transcript, position + 1)), ==, 2);

	g_assert_true(ai_conversation_rewind_to_turn(conversation, 2, &method, &line, &error));
	g_assert_no_error(error);
	g_assert_cmpint(method, ==, AI_REWIND_HISTORY);
	g_assert_cmpstr(line, ==, "Rewound.");
	g_assert_cmpuint(ai_transcript_get_n_blocks(transcript), ==, position);
	g_assert_cmpuint(g_list_length(ai_conversation_get_messages(conversation)), ==, 4);
	g_assert_cmpuint(ai_conversation_get_n_turns(conversation), ==, 2);

	/* It is as if the rest had not been. */
	ai_mock_provider_push_text(mock, "another answer");
	send(conversation, "question 3, edited");
	g_assert_cmpuint(g_list_length(ai_mock_provider_get_last_messages(mock)), ==, 5);

	g_assert_false(ai_conversation_rewind_to_turn(conversation, 9, NULL, NULL, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);

	/* A turn in a summary is out of reach until the compaction is undone. */
	ai_mock_provider_push_text(mock, "S");
	compact(conversation, NULL, &wait);
	g_assert_true(wait.ok);
	wait_clear(&wait);
	g_assert_false(ai_conversation_rewind_to_turn(conversation, 0, NULL, NULL, &error));
	assert_has(error->message, "Undo the compaction first");
	g_clear_error(&error);
	g_assert_true(ai_conversation_undo_compaction(conversation, NULL));
	g_assert_true(ai_conversation_rewind_to_turn(conversation, 0, NULL, NULL, &error));
	g_assert_null(ai_conversation_get_messages(conversation));
	g_assert_cmpuint(ai_transcript_get_n_blocks(transcript), ==, 0);
}

static void
test_rewind_native(void)
{
	g_autofree gchar *dir = stub_claude("rewind");
	g_autoptr(AiConversation) conversation = claude_code(dir);
	AiCliClient *cli = AI_CLI_CLIENT(ai_conversation_get_provider(conversation));
	g_autofree gchar *first = assistant("u1", "one", 10, 100);
	g_autofree gchar *second = assistant("u2", "two", 10, 200);
	g_autofree gchar *third = assistant("u3", "three", 10, 100);
	g_autofree gchar *argv = NULL;
	g_autofree gchar *next_argv = NULL;
	g_autofree gchar *fresh_argv = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *refuse = g_build_filename(dir, "exit.5", NULL);
	AiRewindMethod method = AI_REWIND_NONE;
	g_autoptr(GError) error = NULL;
	Wait wait = { FALSE, FALSE, NULL, NULL };

	stage(dir, 1, S1, first, "one");
	send(conversation, "first");
	stage(dir, 2, S1, second, "two");
	send(conversation, "second");

	g_assert_true(ai_conversation_rewind_to_turn(conversation, 1, &method, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(method, ==, AI_REWIND_NATIVE);

	/* Forked after the message that ended the turn before. */
	stage(dir, 3, S2, third, "three");
	send(conversation, "second, edited");
	argv = slurp(dir, "argv.3");
	assert_has(argv, "--resume=" S1 "\n");
	assert_has(argv, "--fork-session\n");
	assert_has(argv, "--resume-session-at=u1\n");
	g_assert_cmpstr(ai_cli_client_get_session_id(cli), ==, S2);

	/* Once. */
	stage(dir, 4, S2, third, "three");
	send(conversation, "third");
	next_argv = slurp(dir, "argv.4");
	assert_has(next_argv, "--resume=" S2 "\n");
	assert_lacks(next_argv, "--resume-session-at");
	assert_lacks(next_argv, "--fork-session");

	/* A claude that refuses costs the turn; the next one is given the kept
	 * words in a new session, never the turns that were taken back. */
	g_assert_true(ai_conversation_rewind_to_turn(conversation, 2, &method, NULL, NULL));
	g_assert_cmpint(method, ==, AI_REWIND_NATIVE);
	g_assert_true(g_file_set_contents(refuse, "", -1, NULL));
	{
		g_autofree gchar *out = g_build_filename(dir, "out.5", NULL);

		g_assert_true(g_file_set_contents(out, "", -1, NULL));
	}
	ai_conversation_send_async(conversation, "third, edited", NULL, on_sent, &wait);
	run_until(&wait.done);
	g_assert_nonnull(wait.error);
	g_assert_null(ai_cli_client_get_session_id(cli));
	wait_clear(&wait);
	stage(dir, 6, S3, third, "three");
	send(conversation, "third, again");
	fresh_argv = slurp(dir, "argv.6");
	input = slurp(dir, "stdin.6");
	assert_lacks(fresh_argv, "--resume");
	assert_has(input, "first");
	assert_has(input, "second, edited");

	/* Before the first turn there is nothing to fork. */
	g_assert_true(ai_conversation_rewind_to_turn(conversation, 0, &method, NULL, NULL));
	g_assert_cmpint(method, ==, AI_REWIND_FRESH);
	g_assert_null(ai_cli_client_get_session_id(cli));
}

/* ---- Restoring, and looking things up ---- */

static void
test_restore(void)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(mock));
	AiTranscript *transcript = ai_conversation_get_transcript(conversation);
	g_autoptr(GString) changes = g_string_new(NULL);
	g_autoptr(GError) error = NULL;
	GList *messages = NULL;
	AiMessage *message = NULL;
	g_autofree gchar *text = NULL;
	guint i;

	g_signal_connect(conversation, "history-changed", G_CALLBACK(on_history_changed), changes);

	/* Four turns were said; two are left of them since a compaction. */
	for (i = 1; i <= 4; i++)
	{
		g_autofree gchar *question = g_strdup_printf("question %u", i);
		g_autoptr(AiViewBlock) turn = ai_view_turn_block_new(question);
		g_autoptr(AiViewBlock) answer = ai_view_text_block_new();

		ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(answer),
			i == 1 ? "the port is 8731" : "fine");
		ai_transcript_append(transcript, turn);
		ai_transcript_append(transcript, answer);
	}
	messages = g_list_append(messages, ai_message_new_user("[Summary of the conversation so far]\nS"));
	messages = g_list_append(messages, ai_message_new_assistant("Understood. I will go on from this summary."));
	messages = g_list_append(messages, ai_message_new_user("question 3"));
	messages = g_list_append(messages, ai_message_new_assistant("fine"));
	messages = g_list_append(messages, ai_message_new_user("question 4"));
	messages = g_list_append(messages, ai_message_new_assistant("fine"));
	g_assert_true(ai_conversation_set_messages(conversation, messages, &error));
	g_assert_no_error(error);
	g_list_free_full(messages, g_object_unref);
	g_assert_cmpstr(changes->str, ==, "0");
	g_assert_cmpuint(ai_conversation_get_n_turns(conversation), ==, 2);
	g_assert_true(ai_conversation_get_turn(conversation, 0, NULL, &message));
	text = ai_message_get_text(message);
	g_assert_cmpstr(text, ==, "question 3");

	/* The model goes on from it. */
	ai_mock_provider_push_text(mock, "going on");
	send(conversation, "question 5");
	g_assert_cmpuint(g_list_length(ai_mock_provider_get_last_messages(mock)), ==, 7);

	/* And finds what the summary left out, once it may look. */
	ai_conversation_set_local_tools(conversation, TRUE);
	g_object_set(conversation, "history-tools", TRUE, NULL);
	ai_mock_provider_push_tool_use(mock, "history_search", "{\"query\":\"PORT the\"}");
	ai_mock_provider_push_text(mock, "8731");
	send(conversation, "which port was it?");
	{
		GList *sent = ai_mock_provider_get_last_messages(mock);
		GList *blocks = ai_message_get_content_blocks(g_list_last(sent)->data);

		g_assert_true(AI_IS_TOOL_RESULT(blocks->data));
		assert_has(ai_tool_result_get_content(blocks->data), "assistant: the port is 8731");
		g_assert_false(ai_tool_result_get_is_error(blocks->data));
	}

	g_assert_true(ai_conversation_set_messages(conversation, NULL, NULL));
	g_assert_null(ai_conversation_get_messages(conversation));
}

static gchar *
call_tool(AiConversation *conversation, const gchar *name, const gchar *input, GError **error)
{
	g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string("t", name, input);

	return ai_tool_executor_execute(ai_conversation_get_executor(conversation), use, NULL, error);
}

static gboolean
offers(AiConversation *conversation, const gchar *name)
{
	GList *l;

	for (l = ai_tool_executor_get_tools(ai_conversation_get_executor(conversation)); l != NULL; l = l->next)
		if (g_strcmp0(ai_tool_get_name(l->data), name) == 0)
			return TRUE;
	return FALSE;
}

static void
test_history_tools(void)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(mock));
	g_autoptr(GString) big = g_string_new("needle ");
	g_autoptr(GError) error = NULL;
	Wait wait = { FALSE, FALSE, NULL, NULL };
	guint number = 0;
	gchar *text;
	guint i;

	while (big->len < 40000)
		g_string_append(big, "blåbær ");
	g_string_append(big, "END");
	for (i = 0; i < 4; i++)
	{
		ai_mock_provider_push_text(mock, i == 0 ? big->str : "ok");
		send(conversation, i == 1 ? "a needle in a question" : "q");
	}

	/* Not there unless asked for. */
	g_assert_false(offers(conversation, "history_search"));
	text = call_tool(conversation, "history_search", "{\"query\":\"needle\"}", &error);
	g_assert_null(text);
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_object_set(conversation, "history-tools", TRUE, NULL);
	g_assert_true(offers(conversation, "history_search"));
	g_assert_true(offers(conversation, "history_read"));

	ai_mock_provider_push_text(mock, "S");
	compact(conversation, NULL, &wait);
	g_assert_true(wait.ok);
	wait_clear(&wait);

	/* Newest first, one line each, the summary itself not among them. */
	text = call_tool(conversation, "history_search", "{\"query\":\"needle\"}", &error);
	g_assert_no_error(error);
	assert_has(text, "user: a needle in a question");
	g_assert_true(strstr(text, "user: a needle") < strstr(text, "assistant: needle"));
	g_assert_cmpuint(strlen(text), <, 1000);
	g_assert_true(g_utf8_validate(text, -1, NULL));
	g_assert_cmpint(sscanf(strstr(strstr(text, "\n") + 1, "#"), "#%u", &number), ==, 1);
	g_free(text);
	text = call_tool(conversation, "history_search", "{\"query\":\"Summary of the\"}", NULL);
	assert_has(text, "No earlier message");
	g_free(text);

	/* In pieces, each a whole number of characters. */
	{
		g_autoptr(GString) whole = g_string_new(NULL);
		guint offset = 0;
		guint pieces = 0;

		do
		{
			g_autofree gchar *input = g_strdup_printf("{\"message\":%u,\"offset\":%u}", number, offset);
			const gchar *body;
			const gchar *more;

			text = call_tool(conversation, "history_read", input, &error);
			g_assert_no_error(error);
			g_assert_true(g_utf8_validate(text, -1, NULL));
			g_assert_cmpuint(strlen(text), <, 17 * 1024);
			body = strchr(text, '\n') + 1;
			more = strstr(text, "go on with offset ");
			offset = more != NULL ? (guint)atoi(more + strlen("go on with offset ")) : 0;
			g_string_append_len(whole, body, more != NULL
				? g_strrstr(text, "\n[") - body : (gssize)strlen(body));
			g_free(text);
			pieces++;
		}
		while (offset > 0);
		g_assert_cmpuint(pieces, ==, 3);
		g_assert_cmpstr(whole->str, ==, big->str);
	}

	text = call_tool(conversation, "history_read", "{\"message\":9999}", &error);
	g_assert_null(text);
	assert_has(error->message, "9999");
	g_clear_error(&error);
	text = call_tool(conversation, "history_search", "{\"query\":\" \"}", &error);
	g_assert_null(text);
	g_clear_error(&error);
	g_object_set(conversation, "history-tools", FALSE, NULL);
	g_assert_false(offers(conversation, "history_read"));
}

/* ---- Sending anything ---- */

static void
test_send_blocks(void)
{
	TServer *ts = tserver_new();
	g_autoptr(AiClaudeClient) client = claude_at(ts);
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(client));
	g_autoptr(GBytes) pdf = g_bytes_new_static("%PDF-1.7 x", 10);
	g_autoptr(AiDocumentContent) document = ai_document_content_new(pdf, "application/pdf", "pla\nn.pdf");
	g_autoptr(AiTextContent) words = ai_text_content_new("pasted words");
	g_autoptr(AiToolUse) call = ai_tool_use_new_from_json_string("1", "bash", "{}");
	GList *blocks = g_list_append(g_list_append(NULL, document), words);
	GList *bad = g_list_append(NULL, call);
	Wait wait = { FALSE, FALSE, NULL, NULL };
	g_autofree gchar *body = NULL;
	AiViewBlock *block = NULL;

	ai_conversation_set_stream(conversation, FALSE);
	tserver_set_response(ts, 200, CLAUDE_BODY);
	ai_conversation_send_blocks_async(conversation, NULL, "read this", blocks, NULL, on_sent, &wait);
	run_until(&wait.done);
	g_assert_no_error(wait.error);
	wait_clear(&wait);
	body = tserver_dup_last_body(ts);
	assert_has(body, "\"type\":\"document\"");
	assert_has(body, "pasted words");
	g_assert_true(ai_conversation_get_turn(conversation, 0, &block, NULL));
	g_assert_cmpstr(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)), ==,
	                "read this\n[Attached: pla n.pdf, text]");

	/* A call is for a model to make. */
	ai_conversation_send_blocks_async(conversation, NULL, "x", bad, NULL, on_sent, &wait);
	run_until(&wait.done);
	g_assert_error(wait.error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	wait_clear(&wait);
	/* And this one is for images alone, as it was. */
	ai_conversation_send_images_async(conversation, NULL, "x", blocks, NULL, on_sent, &wait);
	run_until(&wait.done);
	g_assert_error(wait.error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	wait_clear(&wait);
	g_assert_cmpuint(ai_conversation_get_n_turns(conversation), ==, 1);

	g_list_free(blocks);
	g_list_free(bad);
	tserver_free(ts);
}

/* ---- After a turn ---- */

static void
test_ledger(void)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(mock));
	g_autofree gchar *dir = g_build_filename(sandbox, "ledger", NULL);
	g_autoptr(AiUsageLedger) ledger = ai_usage_ledger_new(dir);
	g_autoptr(GError) error = NULL;
	GList *rows = NULL;
	guint i;

	ai_conversation_set_usage_ledger(conversation, ledger, "thread-1", "/project");
	g_assert_true(ai_conversation_get_usage_ledger(conversation) == ledger);
	ai_conversation_set_local_tools(conversation, TRUE);
	ai_conversation_set_stream(conversation, FALSE);
	ai_mock_provider_set_usage(mock, 100, 10);

	/* Two requests, one turn. */
	ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\".\"}");
	ai_mock_provider_push_text(mock, "listed");
	send(conversation, "list it");

	for (i = 0; i < 200 && rows == NULL; i++)
	{
		spin(10);
		rows = ai_usage_ledger_summarise(ledger, NULL, AI_USAGE_GROUP_THREAD | AI_USAGE_GROUP_PROJECT,
		                                 0, 0, NULL, &error);
		g_assert_no_error(error);
	}
	g_assert_cmpuint(g_list_length(rows), ==, 1);
	g_assert_cmpstr(ai_usage_summary_get_label(rows->data, AI_USAGE_GROUP_THREAD), ==, "thread-1");
	g_assert_cmpstr(ai_usage_summary_get_label(rows->data, AI_USAGE_GROUP_PROJECT), ==, "/project");
	g_assert_cmpuint(ai_usage_summary_get_turns(rows->data), ==, 1);
	g_assert_cmpint(ai_usage_summary_get_tokens(rows->data, "input"), ==, 200);
	g_list_free_full(rows, g_object_unref);

	/* How full it is, is the second request's alone. */
	g_assert_cmpint(ai_context_meter_get_tokens(ai_conversation_get_context_meter(conversation)), ==, 110);
}

static void
on_notify(GObject *object, GParamSpec *pspec, gpointer data)
{
	*(gboolean *)data = TRUE;
}

static void
test_suggestion(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 1);
	g_autoptr(AiMockProvider) owned = mock;
	g_autoptr(AiMockProvider) writer = ai_mock_provider_new();
	g_autoptr(AiTextGenerator) generator = ai_text_generator_new(AI_PROVIDER(writer));
	gboolean changed = FALSE;

	g_assert_null(ai_conversation_get_suggested_prompt(conversation));
	ai_conversation_set_text_generator(conversation, generator);
	ai_mock_provider_push_text(mock, "a");
	send(conversation, "q");
	spin(30);
	g_assert_cmpuint(ai_mock_provider_get_call_count(writer), ==, 0);

	g_object_set(conversation, "suggest-prompts", TRUE, NULL);
	g_signal_connect(conversation, "notify::suggested-prompt", G_CALLBACK(on_notify), &changed);
	ai_mock_provider_push_text(writer, "Run the tests now");
	ai_mock_provider_push_text(mock, "I changed the parser.");
	send(conversation, "change the parser");
	run_until(&changed);
	g_assert_cmpstr(ai_conversation_get_suggested_prompt(conversation), ==, "Run the tests now");
	{
		g_autofree gchar *input = text_at(ai_mock_provider_get_last_messages(writer), -1);

		assert_has(input, "I changed the parser.");
		assert_has(input, "change the parser");
	}

	/* Gone with the next turn, whoever is still writing one. */
	ai_mock_provider_set_delay_ms(writer, 20);
	ai_mock_provider_push_text(writer, "late");
	ai_mock_provider_push_text(mock, "b");
	send(conversation, "q");
	g_assert_null(ai_conversation_get_suggested_prompt(conversation));
	g_clear_object(&conversation);
	spin(60);
}

/* A model for titles is not a request after every turn. */
static void
test_apply_config(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 1);
	g_autoptr(AiMockProvider) owned = mock;
	g_autoptr(AiConfig) config = ai_config_new_empty();
	gdouble at;
	gboolean idle;
	gboolean suggest;

	g_assert_true(ai_config_set_setting(config, NULL, "text-generation.provider", "ollama", NULL));
	g_object_set(conversation, "suggest-prompts", TRUE, "compact-at", 0.5, NULL);
	ai_conversation_apply_config(conversation, config);
	g_object_get(conversation, "compact-at", &at, "compact-idle", &idle, "suggest-prompts", &suggest, NULL);
	g_assert_cmpfloat(at, ==, 0.0);
	g_assert_false(idle);
	g_assert_false(suggest);

	g_assert_true(ai_config_set_setting(config, NULL, "text-generation.suggest-prompts", "true", NULL));
	g_assert_true(ai_config_set_setting(config, NULL, "context.compact-at", "0.8", NULL));
	g_assert_true(ai_config_set_setting(config, NULL, "context.compact-idle", "true", NULL));
	ai_conversation_apply_config(conversation, config);
	g_object_get(conversation, "compact-at", &at, "compact-idle", &idle, "suggest-prompts", &suggest, NULL);
	g_assert_cmpfloat_with_epsilon(at, 0.8, 1e-9);
	g_assert_true(idle);
	g_assert_true(suggest);
}

/* Tool groups have an end, and its time. */
static void
test_tool_blocks_end(void)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(mock));
	AiTranscript *transcript = ai_conversation_get_transcript(conversation);
	guint seen = 0;
	guint i;

	ai_conversation_set_local_tools(conversation, TRUE);
	ai_mock_provider_push_tool_use(mock, "ls", "{\"path\":\".\"}");
	ai_mock_provider_push_text(mock, "listed");
	send(conversation, "list it");
	for (i = 0; i < ai_transcript_get_n_blocks(transcript); i++)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i);

		if (!AI_IS_VIEW_TOOL_BLOCK(block))
			continue;
		seen++;
		g_assert_true(ai_view_block_get_complete(block));
		g_assert_cmpint(ai_view_block_get_finished_at(block), >, 0);
		/* And the result got there. */
		g_assert_cmpint(ai_tool_call_get_state(ai_view_tool_block_get_call(AI_VIEW_TOOL_BLOCK(block), 0)),
		                ==, AI_TOOL_CALL_OK);
	}
	g_assert_cmpuint(seen, ==, 1);
}

/* Cleared or branched while a summary is being written: what was cleared
 * does not come back in it, and the branch has the whole history. */
static void
test_compact_interrupted(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 4);
	g_autoptr(AiMockProvider) owned = mock;
	g_autoptr(AiMockProvider) other = ai_mock_provider_new();
	g_autoptr(AiConversation) branch = NULL;
	g_autoptr(GError) error = NULL;
	Wait wait = { FALSE, FALSE, NULL, NULL };

	ai_mock_provider_set_delay_ms(mock, 30);
	ai_mock_provider_push_text(mock, "SECRET SUMMARY");
	ai_conversation_compact_async(conversation, NULL, NULL, on_compacted, &wait);
	branch = ai_conversation_fork(conversation, G_OBJECT(other), &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(ai_conversation_get_messages(branch)), ==, 8);
	ai_conversation_clear(conversation);
	run_until(&wait.done);
	g_assert_nonnull(wait.error);
	g_assert_null(ai_conversation_get_messages(conversation));
	g_assert_cmpuint(ai_transcript_get_n_blocks(ai_conversation_get_transcript(conversation)), ==, 0);
	wait_clear(&wait);
}

/* ---- The loop keeps turning ---- */

static gboolean
beat(gpointer data)
{
	(*(guint *)data)++;
	return G_SOURCE_CONTINUE;
}

static void
test_heartbeat(void)
{
	AiMockProvider *mock;
	g_autoptr(AiConversation) conversation = talk(&mock, 4);
	g_autoptr(AiMockProvider) owned = mock;
	Wait wait = { FALSE, FALSE, NULL, NULL };
	guint beats = 0;
	guint source = g_timeout_add(5, beat, &beats);

	ai_mock_provider_set_delay_ms(mock, 200);
	ai_mock_provider_push_text(mock, "S");
	compact(conversation, NULL, &wait);
	g_assert_true(wait.ok);
	g_assert_cmpuint(beats, >, 5);
	g_source_remove(source);
	wait_clear(&wait);
}

int
main(int argc, char *argv[])
{
	gint result;

	sandbox = g_dir_make_tmp("ai-glib-context-XXXXXX", NULL);
	g_assert_nonnull(sandbox);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_CONFIG_HOME", sandbox, TRUE);
	g_setenv("XDG_STATE_HOME", sandbox, TRUE);
	g_setenv("XDG_DATA_HOME", sandbox, TRUE);
	g_setenv("XDG_CACHE_HOME", sandbox, TRUE);
	g_unsetenv("CLAUDE_CONFIG_DIR");
	g_assert_cmpint(g_chdir(sandbox), ==, 0);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/conversation/context/meter-words", test_meter_words);
	g_test_add_func("/conversation/context/meter-turns", test_meter_turns);
	g_test_add_data_func("/conversation/context/claude-cache/chat", GINT_TO_POINTER(FALSE), test_claude_cache);
	g_test_add_data_func("/conversation/context/claude-cache/stream", GINT_TO_POINTER(TRUE), test_claude_cache);
	g_test_add_func("/conversation/compact/summary", test_compact_summary);
	g_test_add_func("/conversation/compact/keeps-pairs", test_compact_keeps_pairs);
	g_test_add_func("/conversation/compact/fails", test_compact_fails);
	g_test_add_func("/conversation/compact/too-long", test_compact_too_long);
	g_test_add_func("/conversation/compact/at-share", test_compact_at);
	g_test_add_func("/conversation/compact/idle", test_compact_idle);
	g_test_add_func("/conversation/compact/native", test_native_compaction);
	g_test_add_func("/conversation/compact/heartbeat", test_heartbeat);
	g_test_add_func("/conversation/compact/interrupted", test_compact_interrupted);
	g_test_add_func("/conversation/agent-limit", test_agent_limit);
	g_test_add_func("/conversation/rewind/history", test_rewind);
	g_test_add_func("/conversation/rewind/native", test_rewind_native);
	g_test_add_func("/conversation/restore", test_restore);
	g_test_add_func("/conversation/history-tools", test_history_tools);
	g_test_add_func("/conversation/send-blocks", test_send_blocks);
	g_test_add_func("/conversation/ledger", test_ledger);
	g_test_add_func("/conversation/suggestion", test_suggestion);
	g_test_add_func("/conversation/apply-config", test_apply_config);
	g_test_add_func("/conversation/tool-blocks-end", test_tool_blocks_end);
	result = g_test_run();

	{
		const gchar *argv_rm[] = { "rm", "-rf", "--", sandbox, NULL };

		g_assert_cmpint(g_chdir("/"), ==, 0);
		g_spawn_sync(NULL, (gchar **)argv_rm, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
	}
	g_free(sandbox);
	return result;
}
