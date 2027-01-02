/*
 * ai-claude-interact.c - Claude Code's control protocol, as far as it asks
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Started with `--permission-prompt-tool stdio`, claude writes what it
 * would otherwise have asked in its terminal as a line of its output and
 * waits for the answer on its input:
 *
 *   <- {"type":"control_request","request_id":ID,"request":{
 *        "subtype":"can_use_tool","tool_name":..,"input":{..},
 *        "tool_use_id":..,"agent_id":..,"decision_reason":..}}
 *   -> {"type":"control_response","response":{"subtype":"success",
 *        "request_id":ID,"response":{"behavior":"allow",
 *        "updatedInput":{..}}}}
 *   -> ... {"behavior":"deny","message":WHY,"interrupt":true}
 *   <- {"type":"control_cancel_request","request_id":ID}
 *
 * The flag, the lines and their members are the ones the published Agent
 * SDK uses (anthropics/claude-agent-sdk-python, MIT: _internal/query.py,
 * _internal/permissions.py, types.py SDKControlPermissionRequest); the
 * AskUserQuestion answer is the one documented at
 * code.claude.com/docs/en/agent-sdk/user-input.  The SDK's `initialize`
 * request is not sent: it registers hooks, agents and SDK MCP servers, and
 * this has none.  It has run against tests/fixtures/fake-claude.bash, not
 * against a model.
 */

#include "config.h"

#include <string.h>

#include "providers/ai-claude-interact.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-cli-steer-private.h"
#include "core/ai-event.h"
#include "core/ai-interactive.h"
#include "core/ai-json-util.h"

#define CC_QUESTIONS_MAX (16)

typedef enum
{
	CC_ASK_TOOL,
	CC_ASK_QUESTIONS,
	CC_ASK_PLAN,
	CC_ASK_ELICITATION
} CcAskKind;

typedef struct
{
	CcAskKind  kind;
	gchar     *request_id;
	gchar     *tool;
	JsonNode  *input;      /* an object; echoed when the call is allowed */
} CcAsk;

static void
cc_ask_free(gpointer data)
{
	CcAsk *ask = data;

	g_free(ask->request_id);
	g_free(ask->tool);
	g_clear_pointer(&ask->input, json_node_unref);
	g_free(ask);
}

/* ================================================================
 * Answers
 * ================================================================ */

/* One control_response line.  @payload is taken; @error makes it a failure. */
static gchar *
cc_control_response(const gchar *request_id, JsonNode *payload, const gchar *error)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *json = NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, "control_response");
	json_builder_set_member_name(builder, "response");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "subtype");
	json_builder_add_string_value(builder, error != NULL ? "error" : "success");
	json_builder_set_member_name(builder, "request_id");
	json_builder_add_string_value(builder, request_id);
	if (error != NULL)
	{
		json_builder_set_member_name(builder, "error");
		json_builder_add_string_value(builder, error);
	}
	else
	{
		json_builder_set_member_name(builder, "response");
		json_builder_add_value(builder, payload);
	}
	json_builder_end_object(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json = json_to_string(root, FALSE);
	return g_strconcat(json, "\n", NULL);
}

/* {"behavior":"deny",...}.  claude shows @message to the model, so it is
 * never empty: an error result with no text is refused by the API. */
static JsonNode *
cc_denial(const gchar *message, gboolean interrupt)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "behavior");
	json_builder_add_string_value(builder, "deny");
	json_builder_set_member_name(builder, "message");
	json_builder_add_string_value(builder, message);
	if (interrupt)
	{
		json_builder_set_member_name(builder, "interrupt");
		json_builder_add_boolean_value(builder, TRUE);
	}
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

/* The questions as they were asked, and what was answered to each. */
static JsonNode *
cc_answered_input(CcAsk *ask, AiInteraction *interaction)
{
	JsonNode *node = json_node_copy(ask->input);
	JsonObject *answers = json_object_new();
	guint i;

	for (i = 0; i < ai_interaction_get_n_questions(interaction); i++)
	{
		const gchar * const *values = ai_interaction_answer_internal(interaction, i);
		g_autofree gchar *joined = values != NULL
			? g_strjoinv(", ", (gchar **)values) : g_strdup("");

		json_object_set_string_member(answers,
			ai_interaction_question_id_internal(interaction, i), joined);
	}
	/* json_node_copy() shares the object; the request itself must not
	 * change, so the answers go on a shallow copy of it. */
	{
		JsonObject *from = json_node_get_object(ask->input);
		JsonObject *to = json_object_new();
		g_autoptr(GList) members = json_object_get_members(from);
		GList *l;

		for (l = members; l != NULL; l = l->next)
			json_object_set_member(to, l->data,
				json_node_copy(json_object_get_member(from, l->data)));
		json_object_set_object_member(to, "answers", answers);
		json_node_take_object(node, to);
	}
	return node;
}

/* {"behavior":"allow","updatedInput":...}, and for a plan the mode after it. */
static JsonNode *
cc_permission(JsonNode *input, const gchar *mode)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "behavior");
	json_builder_add_string_value(builder, "allow");
	json_builder_set_member_name(builder, "updatedInput");
	json_builder_add_value(builder, input);
	if (mode != NULL)
	{
		json_builder_set_member_name(builder, "updatedPermissions");
		json_builder_begin_array(builder);
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "type");
		json_builder_add_string_value(builder, "setMode");
		json_builder_set_member_name(builder, "mode");
		json_builder_add_string_value(builder, mode);
		json_builder_set_member_name(builder, "destination");
		json_builder_add_string_value(builder, "session");
		json_builder_end_object(builder);
		json_builder_end_array(builder);
	}
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

/*
 * cc_ask_reply:
 *
 * The answer, as claude reads it.  Only an allowing choice allows.  A
 * request that was closed, or that nobody can answer any more, is denied
 * with "interrupt", which is how claude is told to stop the turn.
 */
static gchar *
cc_ask_reply(AiCliSteerChannel *channel, AiInteraction *interaction, gpointer data)
{
	CcAsk *ask = data;
	AiInteractionChoice choice = ai_interaction_get_choice(interaction);
	gboolean answered = ai_interaction_get_state(interaction) == AI_INTERACTION_ANSWERED;
	gboolean allowed = answered &&
		(choice == AI_INTERACTION_CHOICE_ALLOW_ONCE ||
		 choice == AI_INTERACTION_CHOICE_ALLOW_SESSION ||
		 choice == AI_INTERACTION_CHOICE_ALLOW_ALWAYS);
	const gchar *feedback = ai_interaction_get_feedback(interaction);
	g_autofree gchar *message = NULL;

	(void)channel;

	if (ask->kind == CC_ASK_ELICITATION)
	{
		g_autoptr(JsonBuilder) builder = json_builder_new();
		JsonNode *form = ai_interaction_form_internal(interaction);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "action");
		json_builder_add_string_value(builder,
			allowed ? "accept" : answered ? "decline" : "cancel");
		if (allowed && form != NULL)
		{
			json_builder_set_member_name(builder, "content");
			json_builder_add_value(builder, json_node_copy(form));
		}
		json_builder_end_object(builder);
		return cc_control_response(ask->request_id, json_builder_get_root(builder), NULL);
	}

	if (!answered)
		return cc_control_response(ask->request_id,
			cc_denial("The user stopped the turn here.", TRUE), NULL);
	if (!allowed)
	{
		if (feedback != NULL)
			message = g_strdup(feedback);
		else if (ask->kind == CC_ASK_QUESTIONS)
			message = g_strdup("The user declined to answer.");
		else if (ask->kind == CC_ASK_PLAN)
			message = g_strdup("The user does not want to go ahead with this plan yet.");
		else
			message = g_strdup_printf("The user refused this use of %s.", ask->tool);
		return cc_control_response(ask->request_id, cc_denial(message, FALSE), NULL);
	}

	if (ask->kind == CC_ASK_QUESTIONS)
		return cc_control_response(ask->request_id,
			cc_permission(cc_answered_input(ask, interaction), NULL), NULL);
	/*
	 * Leaving plan mode: into the mode that asks, unless edits were
	 * accepted with the plan.  Said outright, because claude would
	 * otherwise go back to whatever mode came before, a bypass included.
	 */
	return cc_control_response(ask->request_id,
		cc_permission(json_node_copy(ask->input),
			ask->kind != CC_ASK_PLAN ? NULL
			: choice == AI_INTERACTION_CHOICE_ALLOW_SESSION ? "acceptEdits"
			: "default"),
		NULL);
}

/* ================================================================
 * Requests
 * ================================================================ */

/* What an edit would do, as text somebody can read before it happens. */
static gchar *
cc_edit_preview(JsonObject *input)
{
	const gchar *content = ai_json_get_string(input, "content",
		ai_json_get_string(input, "new_source", NULL));
	JsonArray *edits = ai_json_get_array(input, "edits");
	const gchar *how = ai_json_get_string(input, "edit_mode", NULL);
	GString *out;
	guint n_edits = edits != NULL ? json_array_get_length(edits) : 1;
	guint i;

	/* A notebook's cell: put in, taken out, or replaced when not said. */
	if (content != NULL || how != NULL)
	{
		const gchar *cell = ai_json_get_string(input, "cell_id", NULL);

		out = g_string_new(NULL);
		if (how != NULL)
			g_string_append_printf(out, "(%s%s%s)\n", how,
			                       cell != NULL ? " cell " : "", cell != NULL ? cell : "");
		return g_string_free(g_string_append(out, content != NULL ? content : ""), FALSE);
	}

	out = g_string_new(NULL);
	for (i = 0; i < n_edits; i++)
	{
		JsonObject *edit = edits != NULL ? ai_json_array_get_object(edits, i) : input;
		const gchar *old = ai_json_get_string(edit, "old_string", NULL);
		const gchar *new = ai_json_get_string(edit, "new_string", NULL);
		const gchar *sides[2];
		guint side;

		/* The same words, in more places than are shown. */
		if (ai_json_get_boolean(edit, "replace_all", FALSE))
			g_string_append(out, "(everywhere in the file)\n");
		sides[0] = old;
		sides[1] = new;
		for (side = 0; side < 2; side++)
		{
			g_auto(GStrv) lines = NULL;
			guint j;

			if (sides[side] == NULL || *sides[side] == '\0')
				continue;
			lines = g_strsplit(sides[side], "\n", -1);
			for (j = 0; lines[j] != NULL; j++)
				g_string_append_printf(out, "%c%s\n", side == 0 ? '-' : '+', lines[j]);
		}
	}
	return g_string_free(out, FALSE);
}

static AiInteraction *
cc_ask_questions(JsonObject *input)
{
	JsonArray *questions = ai_json_get_array(input, "questions");
	guint count = questions != NULL ? json_array_get_length(questions) : 0;
	AiInteraction *interaction;
	guint i;

	if (count == 0 || count > CC_QUESTIONS_MAX)
		return NULL;
	interaction = ai_interaction_new_internal(AI_INTERACTION_QUESTION);
	for (i = 0; i < count; i++)
	{
		JsonObject *question = ai_json_array_get_object(questions, i);
		const gchar *text = ai_json_get_string(question, "question", NULL);
		JsonArray *options = ai_json_get_array(question, "options");
		guint index;
		guint j;

		/* The answer is keyed by the question's own words. */
		if (text == NULL)
		{
			g_object_unref(interaction);
			return NULL;
		}
		index = ai_interaction_add_question_internal(interaction, text,
			ai_json_get_string(question, "header", NULL), text,
			ai_json_get_boolean(question, "multiSelect", FALSE), TRUE, FALSE);
		for (j = 0; options != NULL && j < json_array_get_length(options); j++)
		{
			JsonObject *option = ai_json_array_get_object(options, j);

			ai_interaction_add_question_choice_internal(interaction, index,
				ai_json_get_string(option, "label", NULL),
				ai_json_get_string(option, "description", NULL));
		}
	}
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE,
		count == 1 ? "Claude has a question" : "Claude has some questions");
	return interaction;
}

static AiInteraction *
cc_ask_plan(JsonObject *input, const gchar *tool_use_id, GPtrArray *events)
{
	AiInteraction *interaction = ai_interaction_new_internal(AI_INTERACTION_PLAN);
	g_autoptr(AiPlan) plan = ai_plan_new(tool_use_id,
		ai_json_get_string(input, "plan", NULL), TRUE);

	ai_interaction_set_plan_internal(interaction, plan);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE,
		"Go ahead with this plan?");
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_ALLOW_ONCE, "Go ahead, asking before changes", NULL);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_ALLOW_SESSION, "Go ahead and accept edits", NULL);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_DENY, "Keep planning", NULL);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_DENY_FEEDBACK, "Keep planning and say why", NULL);
	g_ptr_array_add(events, ai_event_new_plan_proposed(plan));
	return interaction;
}

/* Anything else claude wants to use. */
static AiInteraction *
cc_ask_tool(AiCliClient *client, const gchar *tool, JsonObject *request, JsonObject *input)
{
	AiInteraction *interaction = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);
	static const gchar * const shells[] = { "Bash", "PowerShell", NULL };
	static const gchar * const files[] = {
		"Read", "Write", "Edit", "MultiEdit", "NotebookEdit", NULL
	};
	/* Only of a tool known to mean it: an MCP server's "command" is one
	 * argument among others, and they are all shown. */
	const gchar *command = g_strv_contains(shells, tool)
		? ai_json_get_string(input, "command", NULL) : NULL;
	const gchar *path = g_strv_contains(files, tool)
		? ai_json_get_string(input, "file_path",
			ai_json_get_string(input, "notebook_path", NULL)) : NULL;
	const gchar *url = g_str_equal(tool, "WebFetch")
		? ai_json_get_string(input, "url", NULL) : NULL;
	const gchar *title = ai_json_get_string(request, "title", NULL);
	g_autofree gchar *fallback = NULL;
	g_autofree gchar *here = NULL;
	g_autoptr(GString) detail = g_string_new(NULL);
	static const gchar * const reasons[] = {
		"description", "decision_reason", "blocked_path", NULL
	};
	guint i;

	if (title == NULL)
		title = fallback = g_strdup_printf(
			command != NULL ? "Run this command?"
			: path != NULL ? "Let Claude use %s on this file?"
			: "Let Claude use %s?", tool);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE, title);
	/* Where claude was started; it does not say where its shell is now. */
	here = ai_cli_client_get_working_directory(client) != NULL
		? g_strdup(ai_cli_client_get_working_directory(client)) : g_get_current_dir();
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_CWD, here);

	for (i = 0; reasons[i] != NULL; i++)
	{
		const gchar *text = ai_json_get_string(request, reasons[i], NULL);

		if (text == NULL || *text == '\0')
			continue;
		g_string_append_printf(detail, "%s%s%s", detail->len > 0 ? "\n" : "",
			g_str_equal(reasons[i], "blocked_path") ? "Outside what it may touch: " : "",
			text);
	}

	if (command != NULL)
	{
		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_COMMAND, command);
		/* Each of these makes the same words do more than they say. */
		if (ai_json_get_boolean(input, "dangerouslyDisableSandbox", FALSE))
		{
			g_string_append_printf(detail, "%sIt asks to run outside the sandbox.",
			                       detail->len > 0 ? "\n" : "");
			ai_interaction_set_unrepeatable_internal(interaction);
		}
		if (ai_json_get_boolean(input, "run_in_background", FALSE))
			g_string_append_printf(detail, "%sIt would keep running in the background.",
			                       detail->len > 0 ? "\n" : "");
	}
	else if (path != NULL)
	{
		g_autofree gchar *preview = cc_edit_preview(input);

		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TARGET, path);
		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_DIFF, preview);
	}
	else if (url != NULL)
	{
		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TARGET, url);
	}
	else if (g_str_equal(tool, "SandboxNetworkAccess"))
	{
		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TARGET,
			ai_json_get_string(input, "host", NULL));
		ai_interaction_set_unrepeatable_internal(interaction);
	}
	else
	{
		/* A tool this knows nothing about: what it was given, whole. */
		g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
		g_autofree gchar *json = NULL;

		json_node_set_object(node, input);
		json = json_to_string(node, TRUE);
		g_string_append_printf(detail, "%s%s", detail->len > 0 ? "\n\n" : "", json);
	}
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_DETAIL, detail->str);

	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_ALLOW_ONCE, "Allow once", NULL);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_DENY, "Deny", NULL);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_DENY_FEEDBACK, "Deny and say why", NULL);
	return interaction;
}

/*
 * An MCP server wants something from the person: {"subtype":"elicitation",
 * "mcp_server_name","message","mode","url","requested_schema"}.  A form
 * with no fields is a yes or no and is shown as one.
 */
static AiInteraction *
cc_ask_elicitation(JsonObject *request)
{
	const gchar *server = ai_json_get_string(request, "mcp_server_name", "An MCP server");
	const gchar *url = ai_json_get_string(request, "url", NULL);
	JsonObject *schema = ai_json_get_object(request, "requested_schema");
	JsonObject *fields = ai_json_get_object(schema, "properties");
	gboolean yes_no = url == NULL && (fields == NULL || json_object_get_size(fields) == 0);
	g_autofree gchar *title = NULL;
	AiInteraction *interaction;

	interaction = ai_interaction_new_internal(yes_no ? AI_INTERACTION_PERMISSION
	                                                 : AI_INTERACTION_ELICITATION);
	title = g_strdup_printf(url != NULL ? "%s wants you to open a page"
	                        : yes_no ? "%s asks for your approval"
	                        : "%s asks for some details", server);
	ai_interaction_set_unrepeatable_internal(interaction);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE, title);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL, server);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_DETAIL,
		ai_json_get_string(request, "message", NULL));
	if (url != NULL)
	{
		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_URL, url);
	}
	else if (!yes_no)
	{
		ai_interaction_set_schema_internal(interaction,
			ai_json_get_node(request, "requested_schema"));
	}
	else
	{
		ai_interaction_add_option_internal(interaction,
			AI_INTERACTION_CHOICE_ALLOW_ONCE, "Allow once", NULL);
		ai_interaction_add_option_internal(interaction,
			AI_INTERACTION_CHOICE_DENY, "Deny", NULL);
	}
	return interaction;
}

/*
 * cc_ask:
 *
 * Returns: why the request was not put to anybody, or %NULL when it was
 */
static const gchar *
cc_ask(AiCliClient *client, const gchar *request_id, JsonObject *request, GPtrArray *events)
{
	AiCliSteerChannel *channel = ai_cli_steer_current();
	const gchar *subtype = ai_json_get_string(request, "subtype", "");
	const gchar *tool = ai_json_get_string(request, "tool_name", NULL);
	const gchar *tool_use_id = ai_json_get_string(request, "tool_use_id", NULL);
	JsonObject *input = ai_json_get_object(request, "input");
	AiInteraction *interaction = NULL;
	CcAsk *ask;

	if (!ai_cli_steer_channel_can_ask(channel))
		return "nobody is here to answer";

	ask = g_new0(CcAsk, 1);
	ask->request_id = g_strdup(request_id);
	ask->tool = g_strdup(tool);
	if (g_str_equal(subtype, "elicitation"))
	{
		ask->kind = CC_ASK_ELICITATION;
		interaction = cc_ask_elicitation(request);
	}
	else if (g_str_equal(subtype, "can_use_tool") && tool != NULL && input != NULL)
	{
		ask->input = json_node_copy(ai_json_get_node(request, "input"));
		if (g_str_equal(tool, "AskUserQuestion"))
		{
			ask->kind = CC_ASK_QUESTIONS;
			interaction = cc_ask_questions(input);
		}
		else if (g_str_equal(tool, "ExitPlanMode"))
		{
			ask->kind = CC_ASK_PLAN;
			interaction = cc_ask_plan(input, tool_use_id, events);
			/*
			 * A yes moves this process to another mode than the one it
			 * was started in, which is the one a later turn would look
			 * for.  The answer comes between two lines, where nothing
			 * can let go of the process, so this does, whatever it is.
			 */
			ai_cli_stream_release_process();
		}
		else
		{
			ask->kind = CC_ASK_TOOL;
			interaction = cc_ask_tool(client, tool, request, input);
		}
		if (interaction != NULL)
			ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL, tool);
	}
	if (interaction == NULL)
	{
		cc_ask_free(ask);
		return g_str_equal(subtype, "can_use_tool")
			? "the request could not be read" : "ai-glib does not serve this request";
	}

	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_SOURCE, "claude-code");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL_USE_ID, tool_use_id);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_AGENT,
		ai_json_get_string(request, "agent_id", NULL));
	ai_cli_steer_channel_ask(channel, interaction, request_id, cc_ask_reply, ask, cc_ask_free);
	return NULL;
}

gboolean
ai_claude_interact_line(
	AiCliClient *client,
	JsonObject  *obj,
	GPtrArray   *events
){
	AiCliSteerChannel *channel = ai_cli_steer_current();
	const gchar *type = ai_json_get_string(obj, "type", NULL);
	const gchar *request_id = ai_json_get_string(obj, "request_id", NULL);
	const gchar *refused;
	g_autofree gchar *line = NULL;

	if (g_strcmp0(type, "control_cancel_request") == 0)
	{
		ai_cli_steer_channel_retract(channel, request_id);
		return TRUE;
	}
	if (g_strcmp0(type, "control_request") != 0)
		return FALSE;
	/* Without an id, or a pipe, there is nothing to answer with. */
	if (request_id == NULL || channel == NULL)
		return TRUE;

	/* From a turn that is over, in a process kept since. */
	if (ai_cli_stream_is_stale())
		refused = "that turn is over";
	else
		refused = cc_ask(client, request_id, ai_json_get_object(obj, "request"), events);
	if (refused == NULL)
		return TRUE;

	/* An error is a refusal: claude denies what it could not ask about. */
	line = cc_control_response(request_id, NULL, refused);
	ai_cli_steer_channel_write(channel, line);
	return TRUE;
}
