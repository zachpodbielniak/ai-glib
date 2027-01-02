/*
 * ai-thread-answer.c - What a headless thread asks, and the answer, as files
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * An AiInteraction lives in the process that runs the turn. The person is
 * in another one, or comes when that process has long ended. So the whole
 * request is kept in the thread's record, a copy of it is made wherever it
 * is to be shown, the copy is answered with AiInteraction's own functions,
 * which check the answer, and the answer goes back through the inbox.
 *
 * An answer names the request it is for. One that arrives after that
 * request is gone is dropped, so a "yes" never lands on the next question.
 */

#include "config.h"

#include <string.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-thread-private.h"
#include "core/ai-enums.h"
#include "core/ai-error.h"
#include "core/ai-interaction-private.h"
#include "core/ai-json-util.h"
#include "core/ai-visible-text-private.h"
#include "store/ai-store-private.h"

#define REQUEST_KEY    "ai-thread-request"
#define LINE_MAX_CHARS 1000

static const struct
{
	AiInteractionKind kind;
	const gchar      *word;
} KINDS[] = {
	{ AI_INTERACTION_PERMISSION, "approval" },
	{ AI_INTERACTION_QUESTION, "question" },
	{ AI_INTERACTION_PLAN, "plan" },
	{ AI_INTERACTION_ELICITATION, "form" },
	{ AI_INTERACTION_SECRET, "secret" }
};

/* The words a person types, and what is in a file. */
static const struct
{
	AiInteractionChoice choice;
	const gchar        *word;
} CHOICES[] = {
	{ AI_INTERACTION_CHOICE_ALLOW_ONCE, "allow" },
	{ AI_INTERACTION_CHOICE_ALLOW_SESSION, "allow-session" },
	{ AI_INTERACTION_CHOICE_ALLOW_ALWAYS, "always" },
	{ AI_INTERACTION_CHOICE_DENY, "deny" },
	{ AI_INTERACTION_CHOICE_DENY_FEEDBACK, "deny-because" }
};

static const struct
{
	AiInteractionText which;
	const gchar      *member;
	gboolean          decides;   /* part of what was said yes to */
} TEXTS[] = {
	{ AI_INTERACTION_TEXT_TITLE, "title", TRUE },
	{ AI_INTERACTION_TEXT_DETAIL, "detail", TRUE },
	{ AI_INTERACTION_TEXT_SOURCE, "source", TRUE },
	{ AI_INTERACTION_TEXT_AGENT, "agent", TRUE },
	{ AI_INTERACTION_TEXT_TOOL, "tool", TRUE },
	{ AI_INTERACTION_TEXT_TOOL_USE_ID, "tool_use_id", FALSE },
	{ AI_INTERACTION_TEXT_COMMAND, "command", TRUE },
	{ AI_INTERACTION_TEXT_TARGET, "target", TRUE },
	{ AI_INTERACTION_TEXT_CWD, "cwd", TRUE },
	{ AI_INTERACTION_TEXT_DIFF, "diff", TRUE },
	{ AI_INTERACTION_TEXT_URL, "url", TRUE },
	{ AI_INTERACTION_TEXT_DEFINITION, "definition", TRUE }
};

static const gchar *
text_of(AiInteraction *self, AiInteractionText which)
{
	switch (which)
	{
	case AI_INTERACTION_TEXT_TITLE:
		return ai_interaction_get_title(self);
	case AI_INTERACTION_TEXT_DETAIL:
		return ai_interaction_get_detail(self);
	case AI_INTERACTION_TEXT_SOURCE:
		return ai_interaction_get_source(self);
	case AI_INTERACTION_TEXT_AGENT:
		return ai_interaction_get_agent(self);
	case AI_INTERACTION_TEXT_TOOL:
		return ai_interaction_get_tool(self);
	case AI_INTERACTION_TEXT_TOOL_USE_ID:
		return ai_interaction_get_tool_use_id(self);
	case AI_INTERACTION_TEXT_COMMAND:
		return ai_interaction_get_command(self);
	case AI_INTERACTION_TEXT_TARGET:
		return ai_interaction_get_target(self);
	case AI_INTERACTION_TEXT_CWD:
		return ai_interaction_get_cwd(self);
	case AI_INTERACTION_TEXT_DIFF:
		return ai_interaction_get_diff(self);
	case AI_INTERACTION_TEXT_URL:
		return ai_interaction_get_url(self);
	case AI_INTERACTION_TEXT_DEFINITION:
		return ai_interaction_definition_internal(self);
	case AI_INTERACTION_N_TEXTS:
	default:
		return NULL;
	}
}

static const gchar *
kind_word(AiInteractionKind kind)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(KINDS); i++)
	{
		if (KINDS[i].kind == kind)
			return KINDS[i].word;
	}

	return "approval";
}

static const gchar *
choice_word(AiInteractionChoice choice)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(CHOICES); i++)
	{
		if (CHOICES[i].choice == choice)
			return CHOICES[i].word;
	}

	return NULL;
}

static AiInteractionChoice
choice_from_word(const gchar *word)
{
	guint i;

	for (i = 0; word != NULL && i < G_N_ELEMENTS(CHOICES); i++)
	{
		if (g_ascii_strcasecmp(CHOICES[i].word, word) == 0)
			return CHOICES[i].choice;
	}

	return AI_INTERACTION_CHOICE_NONE;
}

/* ----------------------------------------------------------------
 * The request
 * ---------------------------------------------------------------- */

static JsonArray *
questions_to_json(AiInteraction *interaction)
{
	JsonArray *questions = json_array_new();
	guint      i;
	guint      c;

	for (i = 0; i < ai_interaction_get_n_questions(interaction); i++)
	{
		JsonObject  *question = json_object_new();
		JsonArray   *choices = json_array_new();
		const gchar *header;
		const gchar *text;
		const gchar *label;
		const gchar *description;
		gboolean     multiple, free_text, secret;

		ai_interaction_get_question(interaction, i, &header, &text, &multiple, &free_text, &secret);
		ai_store_json_set_string(question, "header", header);
		ai_store_json_set_string(question, "text", text);
		json_object_set_boolean_member(question, "multiple", multiple);
		json_object_set_boolean_member(question, "free_text", free_text);
		json_object_set_boolean_member(question, "secret", secret);

		for (c = 0; ai_interaction_get_question_choice(interaction, i, c, &label, &description); c++)
		{
			JsonObject *choice = json_object_new();

			ai_store_json_set_string(choice, "label", label);
			ai_store_json_set_string(choice, "description", description);
			json_array_add_object_element(choices, choice);
		}

		json_object_set_array_member(question, "choices", choices);
		json_array_add_object_element(questions, question);
	}

	return questions;
}

static JsonObject *
plan_to_json(AiPlan *plan)
{
	JsonObject      *object = json_object_new();
	JsonArray       *steps = json_array_new();
	const gchar     *text;
	AiPlanStepStatus status;
	guint            i;

	ai_store_json_set_string(object, "id", ai_plan_get_id(plan));
	ai_store_json_set_string(object, "text", ai_plan_get_text(plan));
	json_object_set_boolean_member(object, "proposal", ai_plan_get_proposal(plan));

	for (i = 0; ai_plan_get_step(plan, i, &text, &status); i++)
	{
		JsonObject *step = json_object_new();

		ai_store_json_set_string(step, "text", text);
		json_object_set_int_member(step, "status", status);
		json_array_add_object_element(steps, step);
	}

	json_object_set_array_member(object, "steps", steps);
	return object;
}

/* Everything a person is shown, and what "always" needs to know. */
JsonNode *
ai_thread_request_to_json(AiInteraction *interaction)
{
	JsonNode         *node = json_node_new(JSON_NODE_OBJECT);
	JsonObject       *object = json_object_new();
	JsonArray        *options = json_array_new();
	g_autofree gchar *schema = ai_interaction_dup_schema(interaction);
	const gchar      *label;
	const gchar      *id = g_object_get_data(G_OBJECT(interaction), REQUEST_KEY);
	AiInteractionChoice choice;
	guint             i;

	json_object_set_string_member(object, "id", id != NULL ? id : ai_interaction_get_id(interaction));
	json_object_set_string_member(object, "kind", kind_word(ai_interaction_get_kind(interaction)));

	for (i = 0; i < G_N_ELEMENTS(TEXTS); i++)
		ai_store_json_set_string(object, TEXTS[i].member, text_of(interaction, TEXTS[i].which));

	if (ai_interaction_is_unrepeatable_internal(interaction))
		json_object_set_boolean_member(object, "unrepeatable", TRUE);

	for (i = 0; ai_interaction_get_option(interaction, i, &choice, &label); i++)
	{
		JsonObject *option = json_object_new();

		ai_store_json_set_string(option, "choice", choice_word(choice));
		ai_store_json_set_string(option, "label", label);
		json_array_add_object_element(options, option);
	}

	json_object_set_array_member(object, "options", options);

	if (ai_interaction_get_n_questions(interaction) > 0)
		json_object_set_array_member(object, "questions", questions_to_json(interaction));

	if (ai_interaction_get_plan(interaction) != NULL)
		json_object_set_object_member(object, "plan", plan_to_json(ai_interaction_get_plan(interaction)));

	if (schema != NULL)
	{
		g_autoptr(JsonParser) parser = json_parser_new();

		if (json_parser_load_from_data(parser, schema, -1, NULL) && ai_json_root_object(parser) != NULL)
			json_object_set_object_member(object, "schema", json_object_ref(ai_json_root_object(parser)));
	}

	json_node_take_object(node, object);
	return node;
}

/* A copy to show and to answer. Nothing listens to it but who asked. */
AiInteraction *
ai_thread_request_from_json(JsonObject *object)
{
	AiInteraction    *interaction;
	AiInteractionKind kind = AI_INTERACTION_PERMISSION;
	JsonArray        *array;
	JsonObject       *plan;
	JsonNode         *schema;
	guint             i;
	guint             c;

	for (i = 0; i < G_N_ELEMENTS(KINDS); i++)
	{
		if (g_str_equal(KINDS[i].word, ai_json_get_string(object, "kind", "")))
			kind = KINDS[i].kind;
	}

	interaction = ai_interaction_new_internal(kind);
	g_object_set_data_full(G_OBJECT(interaction), REQUEST_KEY, g_strdup(ai_json_get_string(object, "id", NULL)), g_free);

	for (i = 0; i < G_N_ELEMENTS(TEXTS); i++)
		ai_interaction_set_text_internal(interaction, TEXTS[i].which, ai_json_get_string(object, TEXTS[i].member, NULL));

	if (ai_json_get_boolean(object, "unrepeatable", FALSE))
		ai_interaction_set_unrepeatable_internal(interaction);

	array = ai_json_get_array(object, "options");

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject         *option = ai_json_array_get_object(array, i);
		AiInteractionChoice choice = choice_from_word(ai_json_get_string(option, "choice", NULL));

		if (choice != AI_INTERACTION_CHOICE_NONE)
			ai_interaction_add_option_internal(interaction, choice, ai_json_get_string(option, "label", NULL), NULL);
	}

	array = ai_json_get_array(object, "questions");

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *question = ai_json_array_get_object(array, i);
		JsonArray  *choices = ai_json_get_array(question, "choices");
		guint       index = ai_interaction_add_question_internal(interaction, NULL,
			ai_json_get_string(question, "header", NULL), ai_json_get_string(question, "text", NULL),
			ai_json_get_boolean(question, "multiple", FALSE), ai_json_get_boolean(question, "free_text", FALSE),
			ai_json_get_boolean(question, "secret", FALSE));

		for (c = 0; choices != NULL && c < json_array_get_length(choices); c++)
			ai_interaction_add_question_choice_internal(interaction, index,
				ai_json_get_string(ai_json_array_get_object(choices, c), "label", NULL),
				ai_json_get_string(ai_json_array_get_object(choices, c), "description", NULL));
	}

	plan = ai_json_get_object(object, "plan");

	if (plan != NULL)
	{
		g_autoptr(AiPlan) made = ai_plan_new(ai_json_get_string(plan, "id", NULL), ai_json_get_string(plan, "text", NULL),
		                                     ai_json_get_boolean(plan, "proposal", TRUE));

		array = ai_json_get_array(plan, "steps");

		for (i = 0; array != NULL && i < json_array_get_length(array); i++)
		{
			JsonObject *step = ai_json_array_get_object(array, i);

			ai_plan_add_step(made, ai_json_get_string(step, "text", ""),
			                 (AiPlanStepStatus)CLAMP(ai_json_get_int(step, "status", 0), 0, AI_PLAN_STEP_COMPLETED));
		}

		ai_interaction_set_plan_internal(interaction, made);
	}

	schema = ai_json_get_node(object, "schema");

	if (schema != NULL)
		ai_interaction_set_schema_internal(interaction, schema);

	return interaction;
}

/* The same for a turn that could only end with a question or a refusal. */
AiInteraction *
ai_thread_request_from_words(const gchar *id, const gchar *kind, const gchar *text, const gchar *tool,
                             const gchar *cwd)
{
	gboolean       question = g_strcmp0(kind, "question") == 0;
	AiInteraction *interaction = ai_interaction_new_internal(question ? AI_INTERACTION_QUESTION
	                                                         : AI_INTERACTION_PERMISSION);

	g_object_set_data_full(G_OBJECT(interaction), REQUEST_KEY, g_strdup(id), g_free);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE, text);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL, tool);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_CWD, cwd);

	if (question)
	{
		ai_interaction_add_question_internal(interaction, NULL, NULL, text, FALSE, TRUE, FALSE);
		return interaction;
	}

	ai_interaction_add_option_internal(interaction, AI_INTERACTION_CHOICE_ALLOW_ONCE, "Allow this once", NULL);
	ai_interaction_add_option_internal(interaction, AI_INTERACTION_CHOICE_ALLOW_ALWAYS, "Always, in this thread", NULL);
	ai_interaction_add_option_internal(interaction, AI_INTERACTION_CHOICE_DENY, "Deny", NULL);
	ai_interaction_add_option_internal(interaction, AI_INTERACTION_CHOICE_DENY_FEEDBACK, "Deny and say why", NULL);
	return interaction;
}

static gboolean
same_member(JsonObject *a, JsonObject *b, const gchar *member)
{
	JsonNode *first = ai_json_get_node(a, member);
	JsonNode *second = ai_json_get_node(b, member);

	return first == NULL || second == NULL ? first == second : json_node_equal(first, second);
}

/* Whether @b asks for exactly what @a did, down to every word shown. */
gboolean
ai_thread_request_same(JsonObject *a, JsonObject *b)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(TEXTS); i++)
	{
		if (TEXTS[i].decides && !same_member(a, b, TEXTS[i].member))
			return FALSE;
	}

	return same_member(a, b, "kind") && same_member(a, b, "plan") && same_member(a, b, "unrepeatable");
}

/* ----------------------------------------------------------------
 * For a person
 * ---------------------------------------------------------------- */

/* @text over several lines. AiInteraction has already spelled out what a
 * terminal would act on or not show. */
static void
append_shown(GString *out, const gchar *text, const gchar *indent)
{
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint         i;

	for (i = 0; lines[i] != NULL; i++)
	{
		if (lines[i][0] != '\0' || lines[i + 1] != NULL || i == 0)
			g_string_append_printf(out, "%s%s\n", indent, lines[i]);
	}
}

static void
append_part(GString *out, const gchar *label, const gchar *text)
{
	if (text == NULL || text[0] == '\0')
		return;

	if (label != NULL)
		g_string_append_printf(out, "  %s\n", label);

	append_shown(out, text, "    ");
}

/* One line: what the lists and the dashboards say after "needs you". A
 * line break is a second command, not a space, so it is spelled out. */
gchar *
ai_thread_request_dup_line(JsonObject *request)
{
	g_autofree gchar *shown = NULL;
	GString     *out = g_string_new(ai_json_get_string(request, "title", "It needs you"));
	JsonArray   *questions = ai_json_get_array(request, "questions");
	const gchar *what = ai_json_get_string(request, "command", ai_json_get_string(request, "target",
		ai_json_get_string(request, "url", NULL)));
	gchar       *line;
	guint        i;

	if (what != NULL)
		g_string_append_printf(out, " %s", what);
	else if (ai_json_get_object(request, "plan") != NULL)
		g_string_append_printf(out, " %s", ai_json_get_string(ai_json_get_object(request, "plan"), "text", ""));
	else if (questions == NULL && ai_json_get_string(request, "detail", NULL) != NULL)
		g_string_append_printf(out, " %s", ai_json_get_string(request, "detail", ""));

	for (i = 0; questions != NULL && i < json_array_get_length(questions); i++)
	{
		JsonObject  *question = ai_json_array_get_object(questions, i);
		JsonArray   *choices = ai_json_get_array(question, "choices");
		const gchar *text = ai_json_get_string(question, "text", "");
		guint        c;

		if (i == 0)
			g_string_truncate(out, 0);

		g_string_append_printf(out, "%s%s", i > 0 ? " " : "", text);

		for (c = 0; choices != NULL && c < json_array_get_length(choices); c++)
			g_string_append_printf(out, "%s%s%s", c == 0 ? " (" : " / ",
			                       ai_json_get_string(ai_json_array_get_object(choices, c), "label", ""),
			                       c + 1 == json_array_get_length(choices) ? ")" : "");
	}

	g_strstrip(out->str);
	shown = ai_visible_text(out->str, AI_VISIBLE_LINE | AI_VISIBLE_COMMAND, NULL);
	g_string_free(out, TRUE);
	line = ai_automation_clean_line(shown, LINE_MAX_CHARS);

	if (g_utf8_strlen(shown, -1) > LINE_MAX_CHARS)
	{
		gchar *cut = g_strconcat(line, " [cut here, there is more]", NULL);

		g_free(line);
		line = cut;
	}

	return line;
}

static void
append_questions(GString *out, AiInteraction *interaction)
{
	guint i;
	guint c;

	for (i = 0; i < ai_interaction_get_n_questions(interaction); i++)
	{
		const gchar *header;
		const gchar *text;
		const gchar *label;
		const gchar *description;
		gboolean     multiple, free_text, secret;

		ai_interaction_get_question(interaction, i, &header, &text, &multiple, &free_text, &secret);
		append_shown(out, text[0] != '\0' ? text : header, "  ");

		for (c = 0; ai_interaction_get_question_choice(interaction, i, c, &label, &description); c++)
		{
			g_autofree gchar *line = g_strconcat(label, description != NULL && description[0] != '\0' ? ": " : "",
			                                     description, NULL);

			append_shown(out, line, "    - ");
		}

		if (multiple)
			g_string_append(out, "    (more than one: separate them with commas)\n");

		if (free_text && c > 0)
			g_string_append(out, "    (or words of your own)\n");
	}
}

/* The fields of a form, one line each. */
static void
append_fields(GString *out, AiInteraction *interaction)
{
	g_autofree gchar     *text = ai_interaction_dup_schema(interaction);
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject           *schema;
	JsonObject           *fields;
	JsonArray            *required;
	g_autoptr(GList)      names = NULL;
	GList                *l;

	if (text == NULL || !json_parser_load_from_data(parser, text, -1, NULL))
		return;

	schema = ai_json_root_object(parser);
	fields = ai_json_get_object(schema, "properties");
	required = ai_json_get_array(schema, "required");
	names = fields != NULL ? json_object_get_members(fields) : NULL;

	for (l = names; l != NULL; l = l->next)
	{
		JsonObject  *field = ai_json_get_object(fields, l->data);
		JsonArray   *values = ai_json_get_array(field, "enum");
		GString     *line = g_string_new(l->data);
		const gchar *words = ai_json_get_string(field, "description", ai_json_get_string(field, "title", NULL));
		guint        i;

		g_string_append_printf(line, " (%s", ai_json_get_string(field, "type", "string"));

		for (i = 0; required != NULL && i < json_array_get_length(required); i++)
		{
			if (g_strcmp0(ai_json_array_get_string(required, i, NULL), l->data) == 0)
				g_string_append(line, ", required");
		}

		for (i = 0; values != NULL && i < json_array_get_length(values); i++)
			g_string_append_printf(line, "%s%s", i == 0 ? ": " : " / ", ai_json_array_get_string(values, i, ""));

		g_string_append_c(line, ')');

		if (words != NULL)
			g_string_append_printf(line, " %s", words);

		append_shown(out, line->str, "    ");
		g_string_free(line, TRUE);
	}
}

/*
 * The request in full, and the command that gives each answer on offer.
 * Nothing in it is cut here: a person decides on this.
 */
gchar *
ai_thread_request_dup_text(AiInteraction *interaction, const gchar *thread_id)
{
	GString          *out = g_string_new("Needs you: ");
	g_autofree gchar *command = g_strdup_printf("  ai thread answer %.8s", thread_id);
	const gchar      *label;
	AiInteractionChoice choice;
	guint             i;

	append_shown(out, ai_interaction_get_title(interaction) != NULL ? ai_interaction_get_title(interaction) : "", "");

	if (ai_interaction_get_source(interaction) != NULL)
	{
		g_autofree gchar *who = ai_interaction_get_agent(interaction) != NULL
			? g_strdup_printf("%s, for %s", ai_interaction_get_source(interaction), ai_interaction_get_agent(interaction))
			: g_strdup(ai_interaction_get_source(interaction));

		append_part(out, "Asked by", who);
	}

	append_part(out, "Command", ai_interaction_get_command(interaction));
	append_part(out, "On", ai_interaction_get_target(interaction));
	append_part(out, "Address", ai_interaction_get_url(interaction));
	append_part(out, "In", ai_interaction_get_cwd(interaction));
	append_part(out, "Details", ai_interaction_get_detail(interaction));
	append_part(out, "Change", ai_interaction_get_diff(interaction));

	if (ai_interaction_get_plan(interaction) != NULL)
	{
		g_autofree gchar *plan = ai_plan_to_markdown(ai_interaction_get_plan(interaction));

		append_part(out, "Plan", plan);
	}

	append_questions(out, interaction);
	append_fields(out, interaction);
	g_string_append(out, "Answer it with:\n");

	for (i = 0; ai_interaction_get_option(interaction, i, &choice, &label); i++)
	{
		g_autofree gchar *line = choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK
			? g_strdup_printf("%s deny --because TEXT   %s", command, label)
			: g_strdup_printf("%s %-20s %s", command, choice_word(choice), label);

		append_shown(out, line, "");
	}

	if (ai_interaction_get_n_questions(interaction) > 0)
	{
		g_string_append(out, command);

		for (i = 0; i < ai_interaction_get_n_questions(interaction); i++)
			g_string_append_printf(out, ai_interaction_get_n_questions(interaction) > 1 ? " ANSWER-%u" : " ANSWER", i + 1);

		g_string_append(out, ai_interaction_get_kind(interaction) == AI_INTERACTION_SECRET
		                ? "   (- reads it from standard input)\n" : "\n");
	}
	else if (ai_interaction_get_kind(interaction) == AI_INTERACTION_ELICITATION)
		g_string_append_printf(out, "%s %s\n", command, ai_interaction_get_url(interaction) != NULL
		                       ? "allow   once you have opened the address" : "NAME=VALUE ...");

	if (ai_interaction_get_n_options(interaction) == 0)
		g_string_append_printf(out, "%s deny\n", command);

	return g_string_free(out, FALSE);
}

/* ----------------------------------------------------------------
 * The answer
 * ---------------------------------------------------------------- */

static gboolean
invalid(GError **error, const gchar *message)
{
	g_set_error_literal(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_INVALID, message);
	return FALSE;
}

static void
builder_add(JsonObject *form, JsonObject *schema, const gchar *name, const gchar *value)
{
	JsonObject  *field = ai_json_get_object(ai_json_get_object(schema, "properties"), name);
	const gchar *type = ai_json_get_string(field, "type", "string");
	gchar       *end = NULL;

	/* What does not read as its type goes as text, and the form says so. */
	if (g_str_equal(type, "boolean") && (g_str_equal(value, "true") || g_str_equal(value, "false")))
		json_object_set_boolean_member(form, name, value[0] == 't');
	else if (g_str_equal(type, "integer") && value[0] != '\0')
	{
		gint64 number = g_ascii_strtoll(value, &end, 10);

		if (*end == '\0')
			json_object_set_int_member(form, name, number);
		else
			json_object_set_string_member(form, name, value);
	}
	else if (g_str_equal(type, "number") && value[0] != '\0')
	{
		gdouble number = g_ascii_strtod(value, &end);

		if (*end == '\0')
			json_object_set_double_member(form, name, number);
		else
			json_object_set_string_member(form, name, value);
	}
	else if (g_str_equal(type, "array"))
	{
		JsonArray *array = ai_json_get_array(form, name);

		/* Given once for each of its values. */
		if (array == NULL)
		{
			array = json_array_new();
			json_object_set_array_member(form, name, array);
		}

		json_array_add_string_element(array, value);
	}
	else
		json_object_set_string_member(form, name, value);
}

static gboolean
answer_form(AiInteraction *interaction, const gchar *const *words, GError **error)
{
	g_autofree gchar     *schema_text = ai_interaction_dup_schema(interaction);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode)   node = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar     *json = NULL;
	JsonObject           *form = json_object_new();
	JsonObject           *schema = NULL;
	guint                 i;

	json_node_take_object(node, form);

	/* A page to open has no form: yes means it was opened. */
	if (schema_text == NULL)
		return g_ascii_strcasecmp(words[0], "allow") == 0 && words[1] == NULL
			? ai_interaction_submit_form(interaction, NULL, error) : invalid(error, "answer allow once you have opened it, or deny");

	if (words[0][0] == '{' && words[1] == NULL)
		return ai_interaction_submit_form(interaction, words[0], error);

	if (json_parser_load_from_data(parser, schema_text, -1, NULL))
		schema = ai_json_root_object(parser);

	for (i = 0; words[i] != NULL; i++)
	{
		const gchar      *equals = strchr(words[i], '=');
		g_autofree gchar *name = equals != NULL ? g_strndup(words[i], (gsize)(equals - words[i])) : NULL;

		if (name == NULL || ai_json_get_object(ai_json_get_object(schema, "properties"), name) == NULL)
		{
			g_set_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_INVALID,
			            "'%s' is not NAME=VALUE for a field of this form", words[i]);
			return FALSE;
		}

		builder_add(form, schema, name, equals + 1);
	}

	json = json_to_string(node, FALSE);
	return ai_interaction_submit_form(interaction, json, error);
}

static gboolean
answer_questions(AiInteraction *interaction, const gchar *const *words, GError **error)
{
	guint n = ai_interaction_get_n_questions(interaction);
	guint i;

	if (g_strv_length((gchar **)words) != n)
	{
		g_set_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_INVALID,
		            "it asks %u question%s: give one answer for each, quoted", n, n == 1 ? "" : "s");
		return FALSE;
	}

	for (i = 0; i < n; i++)
	{
		g_auto(GStrv) values = NULL;
		gboolean      multiple = FALSE;
		guint         v;

		ai_interaction_get_question(interaction, i, NULL, NULL, &multiple, NULL, NULL);

		if (multiple)
			values = g_strsplit(words[i], ",", -1);
		else
		{
			values = g_new0(gchar *, 2);
			values[0] = g_strdup(words[i]);
		}

		for (v = 0; multiple && values[v] != NULL; v++)
			g_strstrip(values[v]);

		if (!ai_interaction_set_answer(interaction, i, (const gchar *const *)values, error))
			return FALSE;
	}

	return ai_interaction_submit(interaction, error);
}

/**
 * ai_thread_answer_words:
 * @interaction: a request from ai_thread_record_dup_interaction(), or any
 *   other
 * @words: (array zero-terminated=1): what a person typed
 * @because: (nullable): with `deny`, what to tell the agent
 * @error: (nullable): return location for a #GError
 *
 * Answers @interaction with words. `allow`, `allow-session`, `always` and
 * `deny` for a permission or a plan; one word for each question, with
 * commas between several values; NAME=VALUE for each field of a form, or
 * the form as one JSON object. `deny` declines any of them. A word that is
 * not one of those is an error and never a yes or a no.
 *
 * Returns: whether it was answered; on an error it is still open
 *
 * Since: 0.33.0
 */
gboolean
ai_thread_answer_words(
	AiInteraction       *interaction,
	const gchar *const  *words,
	const gchar         *because,
	GError             **error
){
	AiInteractionKind   kind;
	AiInteractionChoice choice;
	gboolean            deny;

	g_return_val_if_fail(AI_IS_INTERACTION(interaction), FALSE);
	kind = ai_interaction_get_kind(interaction);

	if (words == NULL || words[0] == NULL)
		return invalid(error, "there is no answer");

	deny = words[1] == NULL && g_ascii_strcasecmp(words[0], "deny") == 0;

	if (because != NULL && !deny)
		return invalid(error, "a reason goes with deny");

	/* `deny` can also be somebody's answer to a question. */
	if (deny && (kind == AI_INTERACTION_PERMISSION || kind == AI_INTERACTION_PLAN || kind == AI_INTERACTION_ELICITATION ||
	             because != NULL || !ai_interaction_get_question_choice(interaction, 0, 0, NULL, NULL)))
		return ai_interaction_deny(interaction, because, error);

	if (kind == AI_INTERACTION_QUESTION || kind == AI_INTERACTION_SECRET)
		return answer_questions(interaction, words, error);

	if (kind == AI_INTERACTION_ELICITATION)
		return answer_form(interaction, words, error);

	choice = choice_from_word(words[0]);

	if (words[1] == NULL && (choice == AI_INTERACTION_CHOICE_ALLOW_ONCE || choice == AI_INTERACTION_CHOICE_ALLOW_SESSION ||
	                         choice == AI_INTERACTION_CHOICE_ALLOW_ALWAYS))
		return ai_interaction_allow(interaction, choice, error);

	return invalid(error, "answer allow, allow-session, always or deny (--because says why), as it offers them");
}

/* The question a copy was made of. */
const gchar *
ai_thread_answer_get_question(AiInteraction *interaction)
{
	return g_object_get_data(G_OBJECT(interaction), REQUEST_KEY);
}

/* The answer @interaction got, for the inbox; NULL when it got none. */
gchar *
ai_thread_answer_dup_json(AiInteraction *interaction)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	JsonObject         *object = json_object_new();
	JsonArray          *answers;
	const gchar        *word;
	const gchar        *id = g_object_get_data(G_OBJECT(interaction), REQUEST_KEY);
	guint               i;
	guint               v;

	json_node_take_object(node, object);

	if (ai_interaction_get_state(interaction) != AI_INTERACTION_ANSWERED)
		return NULL;

	word = choice_word(ai_interaction_get_choice(interaction));

	if (word == NULL)
		return NULL;

	ai_store_json_set_string(object, "request", id);
	json_object_set_string_member(object, "choice", word);
	ai_store_json_set_string(object, "because", ai_interaction_get_feedback(interaction));

	if (ai_interaction_form_internal(interaction) != NULL)
		json_object_set_member(object, "form", json_node_copy(ai_interaction_form_internal(interaction)));

	if (ai_interaction_get_n_questions(interaction) > 0)
	{
		answers = json_array_new();

		for (i = 0; i < ai_interaction_get_n_questions(interaction); i++)
		{
			const gchar *const *values = ai_interaction_answer_internal(interaction, i);
			JsonArray          *one = json_array_new();

			for (v = 0; values != NULL && values[v] != NULL; v++)
				json_array_add_string_element(one, values[v]);

			json_array_add_array_element(answers, one);
		}

		json_object_set_array_member(object, "answers", answers);
	}

	return json_to_string(node, FALSE);
}

/* Gives @interaction the answer in @answer, checked again. */
gboolean
ai_thread_answer_apply(AiInteraction *interaction, JsonObject *answer, GError **error)
{
	AiInteractionChoice choice = choice_from_word(ai_json_get_string(answer, "choice", NULL));
	JsonArray          *answers = ai_json_get_array(answer, "answers");
	guint               i;
	guint               v;

	if (choice == AI_INTERACTION_CHOICE_NONE)
		return invalid(error, "the answer says neither yes nor no");

	if (choice == AI_INTERACTION_CHOICE_DENY || choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
		return ai_interaction_deny(interaction, ai_json_get_string(answer, "because", NULL), error);

	if (ai_interaction_get_kind(interaction) == AI_INTERACTION_ELICITATION)
	{
		JsonNode         *form = ai_json_get_node(answer, "form");
		g_autofree gchar *json = form != NULL ? json_to_string(form, FALSE) : NULL;

		return ai_interaction_submit_form(interaction, json, error);
	}

	if (ai_interaction_get_n_questions(interaction) == 0)
		return ai_interaction_allow(interaction, choice, error);

	for (i = 0; i < ai_interaction_get_n_questions(interaction); i++)
	{
		JsonNode            *node = answers != NULL && i < json_array_get_length(answers)
			? json_array_get_element(answers, i) : NULL;
		JsonArray           *one = node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
		g_autoptr(GPtrArray) values = g_ptr_array_new();

		for (v = 0; one != NULL && v < json_array_get_length(one); v++)
			g_ptr_array_add(values, (gpointer)ai_json_array_get_string(one, v, ""));

		g_ptr_array_add(values, NULL);

		if (!ai_interaction_set_answer(interaction, i, (const gchar *const *)values->pdata, error))
			return FALSE;
	}

	return ai_interaction_submit(interaction, error);
}

/*
 * The answer as the next message, for a turn that is over. NULL for a
 * secret, which must not join a conversation.
 */
gchar *
ai_thread_answer_dup_prompt(AiInteraction *interaction)
{
	g_autofree gchar   *title = ai_automation_clean_line(ai_interaction_get_title(interaction), 200);
	const gchar        *what = ai_interaction_get_command(interaction);
	AiInteractionChoice choice = ai_interaction_get_choice(interaction);
	GString            *out;
	guint               i;

	if (ai_interaction_get_kind(interaction) == AI_INTERACTION_SECRET)
		return NULL;

	if (what == NULL)
		what = ai_interaction_get_target(interaction);

	if (what == NULL)
		what = ai_interaction_get_tool(interaction);

	out = g_string_new(NULL);

	if (choice == AI_INTERACTION_CHOICE_DENY || choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
	{
		g_string_append_printf(out, "You asked: %s%s%s\nThe answer is no.", title, what != NULL ? "\n" : "",
		                       what != NULL ? what : "");
		g_string_append_printf(out, ai_interaction_get_feedback(interaction) != NULL ? " %s" : "%s",
		                       ai_interaction_get_feedback(interaction) != NULL
		                       	? ai_interaction_get_feedback(interaction) : " Continue without it.");
		return g_string_free(out, FALSE);
	}

	switch (ai_interaction_get_kind(interaction))
	{
	case AI_INTERACTION_PLAN:
		g_string_append(out, "The plan is accepted. Carry it out.");
		break;
	case AI_INTERACTION_ELICITATION:
	{
		JsonNode         *form = ai_interaction_form_internal(interaction);
		g_autofree gchar *json = form != NULL ? json_to_string(form, FALSE) : NULL;

		g_string_append_printf(out, "You asked: %s\nThe answer: %s", title, json != NULL ? json : "done");
		break;
	}
	case AI_INTERACTION_QUESTION:
		for (i = 0; i < ai_interaction_get_n_questions(interaction); i++)
		{
			const gchar      *text = NULL;
			g_autofree gchar *values = g_strjoinv(", ", (gchar **)ai_interaction_answer_internal(interaction, i));

			ai_interaction_get_question(interaction, i, NULL, &text, NULL, NULL, NULL);
			g_string_append_printf(out, "%sYou asked: %s\nThe answer: %s", i > 0 ? "\n" : "", text, values);
		}
		break;
	case AI_INTERACTION_PERMISSION:
	case AI_INTERACTION_SECRET:
	default:
		g_string_append_printf(out, "You asked: %s%s%s\nThe answer is yes, this once. Do exactly that and continue.",
		                       title, what != NULL ? "\n" : "", what != NULL ? what : "");
		break;
	}

	return g_string_free(out, FALSE);
}
