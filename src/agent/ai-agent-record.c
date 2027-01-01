/*
 * ai-agent-record.c - An agent as a record, and back
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What survives a restart: who the agent is, what it was told and said,
 * what it has spent, which tools it had, and the wrapped CLI's session id.
 * What does not: its provider, its executor and its sandbox, which belong
 * to a process.  An agent read back is dormant until somebody gives it
 * those again.
 *
 * A snapshot is taken on the loop and costs a few string copies and one
 * reference per message; turning it into JSON is left to the thread that
 * writes it.
 */

#include "agent/ai-agent-private.h"

#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "model/ai-text-content.h"

#include <string.h>

#define RECORD_VERSION     (1)
#define RECORD_HISTORY_MAX (4 * 1024 * 1024)

struct _AiAgentSnapshot
{
	GVariantBuilder *builder;      /* a{sv}, everything but the history */
	GList           *messages;     /* AiMessage, owned */
};

/* ================================================================
 * Writing
 * ================================================================ */

static void
put_string(GVariantBuilder *builder, const gchar *key, const gchar *value)
{
	/* GVariant takes only valid UTF-8, and a model's output may not be. */
	g_autofree gchar *valid = NULL;

	if (value == NULL) return;

	valid = g_utf8_make_valid(value, -1);
	g_variant_builder_add(builder, "{sv}", key, g_variant_new_string(valid));
}

static void
put_int(GVariantBuilder *builder, const gchar *key, gint64 value)
{
	g_variant_builder_add(builder, "{sv}", key, g_variant_new_int64(value));
}

static void
put_boolean(GVariantBuilder *builder, const gchar *key, gboolean value)
{
	g_variant_builder_add(builder, "{sv}", key, g_variant_new_boolean(value));
}

static void
put_tools(GVariantBuilder *builder, AiAgent *agent)
{
	g_autoptr(GPtrArray) names = g_ptr_array_new();
	GList               *iter;

	/* A dormant agent's executor is a placeholder: its tools are the ones
	 * it was saved with, and must not grow by being saved again. */
	if (ai_agent_is_dormant_internal(agent))
	{
		const gchar * const *saved = ai_agent_get_saved_tools_internal(agent);

		for (; saved != NULL && *saved != NULL; saved++)
			g_ptr_array_add(names, (gpointer)*saved);
	}
	else
	{
		for (iter = ai_tool_executor_get_tools(ai_agent_get_executor(agent));
		     iter != NULL; iter = iter->next)
			g_ptr_array_add(names, (gpointer)ai_tool_get_name(iter->data));
	}

	g_variant_builder_add(builder, "{sv}", "tools",
	                      g_variant_new_strv((const gchar * const *)names->pdata,
	                                         names->len));
}

AiAgentSnapshot *
ai_agent_snapshot_new_internal(AiAgent *self, const AiAgentRecordFlags *flags)
{
	AiAgentSnapshot  *snapshot = g_new0(AiAgentSnapshot, 1);
	GVariantBuilder  *builder = g_variant_builder_new(G_VARIANT_TYPE_VARDICT);
	AiBudget         *budget = ai_agent_get_budget(self);
	g_autofree gchar *provider = ai_agent_dup_provider_name(self);
	g_autofree gchar *session = ai_agent_dup_session_id(self);
	guint             files, added, removed;

	snapshot->builder = builder;
	snapshot->messages = ai_agent_copy_messages_internal(self);

	put_int(builder, "version", RECORD_VERSION);
	put_string(builder, "id", ai_agent_get_id(self));
	put_string(builder, "state",
	           ai_agent_state_to_string(ai_agent_get_state(self)));
	put_string(builder, "description", ai_agent_get_description(self));
	put_string(builder, "provider", provider);
	put_string(builder, "model", ai_agent_get_model(self));
	put_string(builder, "session_id", session);
	put_string(builder, "session_directory",
	           ai_agent_get_session_directory_internal(self));
	put_string(builder, "system_prompt", ai_agent_get_system_prompt(self));
	put_int(builder, "max_tokens", ai_agent_get_max_tokens(self));
	put_string(builder, "directory", ai_agent_get_working_directory(self));
	put_string(builder, "sandbox", ai_agent_get_sandbox_internal(self));
	put_string(builder, "project", ai_agent_get_project(self));
	put_string(builder, "machine", ai_agent_get_machine(self));
	put_string(builder, "group", ai_agent_get_group(self));
	put_string(builder, "output_schema", ai_agent_get_output_schema(self));
	put_string(builder, "output", ai_agent_get_output(self));
	put_string(builder, "result", ai_agent_get_result(self));
	put_string(builder, "error", ai_agent_get_error(self) != NULL
	           ? ai_agent_get_error(self)->message : NULL);
	put_string(builder, "mail", flags->mail);
	put_boolean(builder, "collected", flags->collected);
	put_boolean(builder, "reported", flags->reported);
	put_boolean(builder, "isolated", flags->isolated);
	put_boolean(builder, "held", flags->held);
	put_int(builder, "runs", ai_agent_get_run_count(self));
	put_int(builder, "elapsed_ms", ai_agent_get_elapsed_ms(self));
	put_int(builder, "updated_us", g_get_real_time());

	put_int(builder, "turns", ai_budget_get_turns(budget));
	put_int(builder, "input_tokens", ai_budget_get_input_tokens(budget));
	put_int(builder, "output_tokens", ai_budget_get_output_tokens(budget));
	put_int(builder, "cost_micros", ai_budget_get_cost_micros(budget));
	put_boolean(builder, "unpriced", ai_agent_get_unpriced_internal(self));
	put_int(builder, "budget_ms", ai_budget_get_elapsed_ms(budget));
	put_int(builder, "max_turns", ai_budget_get_max_turns(budget));
	put_int(builder, "max_input_tokens", ai_budget_get_max_input_tokens(budget));
	put_int(builder, "max_output_tokens",
	        ai_budget_get_max_output_tokens(budget));
	put_int(builder, "max_cost_micros", ai_budget_get_max_cost_micros(budget));
	put_int(builder, "max_wall_ms", ai_budget_get_max_wall_ms(budget));

	if (ai_agent_get_diffstat(self, &files, &added, &removed))
	{
		put_int(builder, "files", files);
		put_int(builder, "added", added);
		put_int(builder, "removed", removed);
	}

	put_tools(builder, self);

	return snapshot;
}

void
ai_agent_snapshot_free_internal(AiAgentSnapshot *snapshot)
{
	if (snapshot == NULL) return;

	g_variant_builder_unref(snapshot->builder);
	g_list_free_full(snapshot->messages, g_object_unref);
	g_free(snapshot);
}

/*
 * ai_message_to_json() is a request format: it drops a tool result's tool
 * name and a call's signature, which Gemini needs back.  They are added
 * here.  A picture is left out, and says so; the bytes would be most of
 * the file.
 */
static JsonNode *
message_to_json(AiMessage *message)
{
	JsonObject *object = json_object_new();
	JsonArray  *content = json_array_new();
	JsonNode   *node = json_node_new(JSON_NODE_OBJECT);
	GList      *iter;

	json_object_set_string_member(object, "role",
		ai_role_to_string(ai_message_get_role(message)));

	for (iter = ai_message_get_content_blocks(message); iter != NULL;
	     iter = iter->next)
	{
		JsonObject *block = json_object_new();

		if (AI_IS_TOOL_USE(iter->data))
		{
			AiToolUse   *use = iter->data;
			const gchar *signature = ai_tool_use_get_thought_signature(use);
			JsonNode    *input = ai_tool_use_get_input(use);

			json_object_set_string_member(block, "type", "tool_use");
			json_object_set_string_member(block, "id", ai_tool_use_get_id(use));
			json_object_set_string_member(block, "name",
			                              ai_tool_use_get_name(use));
			if (input != NULL)
				json_object_set_member(block, "input", json_node_copy(input));
			if (signature != NULL)
				json_object_set_string_member(block, "signature", signature);
		}
		else if (AI_IS_TOOL_RESULT(iter->data))
		{
			AiToolResult *result = iter->data;

			json_object_set_string_member(block, "type", "tool_result");
			json_object_set_string_member(block, "id",
				ai_tool_result_get_tool_use_id(result));
			json_object_set_string_member(block, "name",
				ai_tool_result_get_tool_name(result));
			json_object_set_string_member(block, "text",
				ai_tool_result_get_content(result));
			json_object_set_boolean_member(block, "is_error",
				ai_tool_result_get_is_error(result));
		}
		else if (AI_IS_TEXT_CONTENT(iter->data))
		{
			json_object_set_string_member(block, "type", "text");
			json_object_set_string_member(block, "text",
				ai_text_content_get_text(iter->data));
		}
		else
		{
			/* Reasoning belongs to the model that had it. */
			g_autoptr(JsonNode) raw = ai_content_block_to_json(iter->data);
			JsonObject         *raw_object =
				raw != NULL && JSON_NODE_HOLDS_OBJECT(raw)
					? json_node_get_object(raw) : NULL;

			if (!g_str_has_prefix(ai_json_get_string(raw_object, "type", ""),
			                      "image"))
			{
				json_object_unref(block);
				continue;
			}
			json_object_set_string_member(block, "type", "text");
			json_object_set_string_member(block, "text",
				"[A picture was here; it was not saved.]");
		}

		json_array_add_object_element(content, block);
	}

	json_object_set_array_member(object, "content", content);
	json_node_take_object(node, object);
	return node;
}

/* A cut in a history falls on something a person said: an answer without
 * its question, or a tool result without its call, is refused by an API. */
static gboolean
starts_exchange(AiMessage *message)
{
	GList *iter;

	if (ai_message_get_role(message) != AI_ROLE_USER) return FALSE;

	for (iter = ai_message_get_content_blocks(message); iter != NULL;
	     iter = iter->next)
		if (AI_IS_TOOL_RESULT(iter->data)) return FALSE;

	return TRUE;
}

/* The newest part of the history that fits, as one JSON array. */
static gchar *
history_to_text(GList *messages)
{
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_free);
	GString             *out;
	GList               *iter;
	gsize                total = 0;
	guint                start = 0;
	guint                i;

	/* Newest first, remembering the last place a cut may fall. */
	for (iter = g_list_last(messages); iter != NULL; iter = iter->prev)
	{
		g_autoptr(JsonNode) node = message_to_json(iter->data);
		gchar              *line = json_to_string(node, FALSE);

		total += strlen(line) + 2;
		if (total > RECORD_HISTORY_MAX)
		{
			g_free(line);
			break;
		}

		g_ptr_array_add(lines, line);
		if (starts_exchange(iter->data)) start = lines->len;
	}

	/* Everything fitted: keep it all, whatever it begins with. */
	if (iter == NULL) start = lines->len;

	out = g_string_new("[");
	for (i = start; i > 0; i--)
	{
		g_string_append(out, g_ptr_array_index(lines, i - 1));
		if (i > 1) g_string_append_c(out, ',');
	}
	g_string_append_c(out, ']');

	return g_string_free(out, FALSE);
}

GVariant *
ai_agent_snapshot_to_record_internal(AiAgentSnapshot *snapshot)
{
	g_autofree gchar *history = history_to_text(snapshot->messages);

	put_string(snapshot->builder, "history", history);

	return g_variant_ref_sink(g_variant_builder_end(snapshot->builder));
}

/* ================================================================
 * Reading
 * ================================================================ */

static const gchar *
take_string(GVariant *record, const gchar *key)
{
	g_autoptr(GVariant) value =
		g_variant_lookup_value(record, key, G_VARIANT_TYPE_STRING);

	/* The record owns the bytes, and outlives the use made of them. */
	return value != NULL ? g_variant_get_string(value, NULL) : NULL;
}

static gint64
take_int(GVariant *record, const gchar *key)
{
	gint64 value = 0;

	if (!g_variant_lookup(record, key, "x", &value)) return 0;
	return value;
}

static gboolean
take_boolean(GVariant *record, const gchar *key)
{
	gboolean value = FALSE;

	if (!g_variant_lookup(record, key, "b", &value)) return FALSE;
	return value;
}

static AiMessage *
message_from_json(JsonObject *object)
{
	AiMessage *message;
	JsonArray *content = ai_json_get_array(object, "content");
	guint      i;

	if (content == NULL) return NULL;

	message = ai_message_new(ai_role_from_string(
		ai_json_get_string(object, "role", "user")));

	for (i = 0; i < json_array_get_length(content); i++)
	{
		JsonObject  *block = ai_json_array_get_object(content, i);
		const gchar *type = ai_json_get_string(block, "type", "");

		if (g_str_equal(type, "text"))
		{
			ai_message_add_text(message, ai_json_get_string(block, "text", ""));
		}
		else if (g_str_equal(type, "tool_use"))
		{
			AiToolUse   *use = ai_tool_use_new(
				ai_json_get_string(block, "id", ""),
				ai_json_get_string(block, "name", ""),
				ai_json_get_node(block, "input"));
			const gchar *signature = ai_json_get_string(block, "signature", NULL);

			if (signature != NULL)
				g_object_set(use, "thought-signature", signature, NULL);
			ai_message_add_content_block(message, AI_CONTENT_BLOCK(use));
		}
		else if (g_str_equal(type, "tool_result"))
		{
			ai_message_add_content_block(message, AI_CONTENT_BLOCK(
				ai_tool_result_new_with_name(
					ai_json_get_string(block, "id", ""),
					ai_json_get_string(block, "name", NULL),
					ai_json_get_string(block, "text", ""),
					ai_json_get_boolean(block, "is_error", FALSE))));
		}
	}

	return message;
}

static GList *
history_from_text(const gchar *text)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode             *root;
	JsonArray            *array;
	GList                *messages = NULL;
	guint                 i;

	if (text == NULL || !json_parser_load_from_data(parser, text, -1, NULL))
		return NULL;

	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_ARRAY(root)) return NULL;

	array = json_node_get_array(root);
	for (i = 0; i < json_array_get_length(array); i++)
	{
		JsonObject *object = ai_json_array_get_object(array, i);
		AiMessage  *message = object != NULL ? message_from_json(object) : NULL;

		if (message != NULL) messages = g_list_prepend(messages, message);
	}

	return g_list_reverse(messages);
}

AiAgent *
ai_agent_new_from_record_internal(
	GVariant            *record,
	AiAgentRecordFlags  *flags,
	gchar              **mail,
	GError             **error
){
	g_autoptr(AiAgent)      agent = NULL;
	g_autoptr(GError)       local = NULL;
	g_autoptr(GVariant)     tools = NULL;
	g_autofree const gchar **names = NULL;
	AiAgentRestore          from = { 0 };
	AiBudget               *budget;
	const gchar            *id;
	const gchar            *schema;

	if (!g_variant_is_of_type(record, G_VARIANT_TYPE_VARDICT) ||
	    take_int(record, "version") != RECORD_VERSION)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "not an agent record this version reads");
		return NULL;
	}

	id = take_string(record, "id");
	if (id == NULL || id[0] == '\0')
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "the agent record has no id");
		return NULL;
	}

	agent = ai_agent_new(id, NULL);
	ai_agent_set_description(agent, take_string(record, "description"));
	ai_agent_set_provider_name(agent, take_string(record, "provider"));
	ai_agent_set_model(agent, take_string(record, "model"));
	ai_agent_set_system_prompt(agent, take_string(record, "system_prompt"));
	ai_agent_set_max_tokens(agent, (gint)CLAMP(take_int(record, "max_tokens"),
	                                           0, G_MAXINT));
	ai_agent_set_working_directory(agent, take_string(record, "directory"));
	ai_agent_set_sandbox_internal(agent, take_string(record, "sandbox"), NULL);
	ai_agent_set_session_directory_internal(agent,
		take_string(record, "session_directory"));
	ai_agent_set_project(agent, take_string(record, "project"));
	ai_agent_set_machine(agent, take_string(record, "machine"));
	ai_agent_set_group_internal(agent, take_string(record, "group"));
	ai_agent_set_isolated(agent, take_boolean(record, "isolated"));

	schema = take_string(record, "output_schema");
	if (schema != NULL && !ai_agent_set_output_schema(agent, schema, &local))
	{
		/* Without it the agent would hand back prose as if it were data. */
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	budget = ai_agent_get_budget(agent);
	ai_budget_restore_internal(budget,
		(guint)CLAMP(take_int(record, "turns"), 0, G_MAXINT),
		(guint64)MAX(take_int(record, "input_tokens"), 0),
		(guint64)MAX(take_int(record, "output_tokens"), 0),
		MAX(take_int(record, "cost_micros"), 0),
		CLAMP(take_int(record, "budget_ms"), 0, G_MAXINT64 / 1000));
	ai_budget_set_max_turns(budget,
		(guint)CLAMP(take_int(record, "max_turns"), 0, G_MAXINT));
	ai_budget_set_max_input_tokens(budget,
		(guint64)MAX(take_int(record, "max_input_tokens"), 0));
	ai_budget_set_max_output_tokens(budget,
		(guint64)MAX(take_int(record, "max_output_tokens"), 0));
	ai_budget_set_max_cost_micros(budget,
		MAX(take_int(record, "max_cost_micros"), 0));
	ai_budget_set_max_wall_ms(budget, MAX(take_int(record, "max_wall_ms"), 0));

	tools = g_variant_lookup_value(record, "tools", G_VARIANT_TYPE_STRING_ARRAY);
	if (tools != NULL) names = g_variant_get_strv(tools, NULL);

	from.state = ai_agent_state_from_string(take_string(record, "state"));
	from.runs = (guint)CLAMP(take_int(record, "runs"), 0, G_MAXINT);
	from.unpriced = take_boolean(record, "unpriced");
	from.elapsed_ms = CLAMP(take_int(record, "elapsed_ms"), 0,
	                        G_MAXINT64 / 1000);
	from.result = take_string(record, "result");
	from.output = take_string(record, "output");
	from.error = take_string(record, "error");
	from.session_id = take_string(record, "session_id");
	from.tools = (const gchar * const *)names;
	from.history = history_from_text(take_string(record, "history"));
	ai_agent_restore_internal(agent, &from);

	/* Absent when nothing measured the work, which is not "no change". */
	{
		g_autoptr(GVariant) files =
			g_variant_lookup_value(record, "files", G_VARIANT_TYPE_INT64);

		if (files != NULL)
			ai_agent_set_diffstat_internal(agent,
				(guint)CLAMP(take_int(record, "files"), 0, G_MAXINT),
				(guint)CLAMP(take_int(record, "added"), 0, G_MAXINT),
				(guint)CLAMP(take_int(record, "removed"), 0, G_MAXINT));
	}

	flags->collected = take_boolean(record, "collected");
	flags->reported = take_boolean(record, "reported");
	flags->isolated = ai_agent_get_isolated(agent);
	flags->held = take_boolean(record, "held");
	flags->mail = NULL;
	*mail = g_strdup(take_string(record, "mail"));

	return (AiAgent *)g_steal_pointer(&agent);
}
