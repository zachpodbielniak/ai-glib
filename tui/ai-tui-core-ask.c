/*
 * ai-tui-core-ask.c - The card that asks for an answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-core-ask.h"
#include "ai-tui-core-text.h"
#include "core/ai-json-util.h"

#include <string.h>

/* A question's or a form's line that can be chosen. */
typedef struct
{
	gchar    *label;
	gchar    *detail;
	gboolean  marked;
	gboolean  own_words;      /* "something else" */
} Choice;

typedef struct
{
	/* question */
	gchar     *header;
	gchar     *text;
	gboolean   multiple;
	gboolean   secret;
	GPtrArray *choices;       /* Choice* */
	gchar     *words;         /* the person's own */
	/* form field */
	gchar     *name;
	gchar     *type;
	gboolean   required;
	gboolean   set;
	gint       chosen;        /* of an enumeration, or -1 */
} Item;

struct _AiTuiAsk
{
	AiInteraction  *interaction;
	gchar          *owner;
	gchar          *title;
	AiRenderedText *body;
	gchar         **own_choices;
	AiTuiAskFunc    func;
	gpointer        data;
	GDestroyNotify  destroy;

	GPtrArray      *items;        /* questions, or a form's fields */
	guint           item;         /* the question on screen */
	gint            row;          /* its choice, or the field; -1: none yet */

	gint64          seen_at;
	gint64          quiet_since;
	gchar           prompt_for;   /* 'r' feedback, 'w' own words, 'f' field */
	gchar          *prompt;
	gchar          *problem;
};

static void
choice_free(gpointer data)
{
	Choice *choice = data;

	g_free(choice->label);
	g_free(choice->detail);
	g_free(choice);
}

static void
item_free(gpointer data)
{
	Item *item = data;

	g_free(item->header);
	g_free(item->text);
	g_ptr_array_unref(item->choices);
	/* It may be a password. */
	if (item->secret && item->words != NULL)
		ai_secret_wipe(item->words);
	else
		g_free(item->words);
	g_free(item->name);
	g_free(item->type);
	g_free(item);
}

static Item *
item_new(void)
{
	Item *item = g_new0(Item, 1);

	item->choices = g_ptr_array_new_with_free_func(choice_free);
	item->chosen = -1;
	return item;
}

static void
add_choice(Item *item, const gchar *label, const gchar *detail, gboolean own_words)
{
	Choice *choice = g_new0(Choice, 1);

	choice->label = g_strdup(label);
	choice->detail = g_strdup(detail);
	choice->own_words = own_words;
	g_ptr_array_add(item->choices, choice);
}

static void
set_problem(AiTuiAsk *self, const gchar *text)
{
	g_free(self->problem);
	self->problem = ai_tui_clean_line(text);
}

static void
load_questions(AiTuiAsk *self)
{
	guint i, j;

	for (i = 0; i < ai_interaction_get_n_questions(self->interaction); i++)
	{
		const gchar *header = NULL, *text = NULL;
		gboolean multiple = FALSE, free_text = FALSE, secret = FALSE;
		Item *item = item_new();

		ai_interaction_get_question(self->interaction, i, &header, &text, &multiple, &free_text, &secret);
		item->header = ai_tui_clean_line(header);
		item->text = ai_tui_clean_text(text);
		item->multiple = multiple;
		item->secret = secret;
		for (j = 0; j < ai_interaction_get_n_question_choices(self->interaction, i); j++)
		{
			const gchar *label = NULL, *detail = NULL;

			ai_interaction_get_question_choice(self->interaction, i, j, &label, &detail);
			add_choice(item, label, detail, FALSE);
		}
		if (free_text || item->choices->len == 0)
			add_choice(item, item->choices->len == 0 ? (secret ? "Type it (not shown)" : "Type an answer")
				: "Something else", NULL, TRUE);
		g_ptr_array_add(self->items, item);
	}
}

/* The values an enumeration offers, and how each is shown. */
static void
load_enum(Item *item, JsonObject *field)
{
	static const gchar *TITLED[] = { "oneOf", "anyOf", NULL };
	JsonObject *of = ai_json_get_object(field, "items");
	JsonObject *from = of != NULL ? of : field;
	JsonArray *values = ai_json_get_array(from, "enum");
	JsonArray *names = ai_json_get_array(from, "enumNames");
	guint i, k;

	for (i = 0; values != NULL && i < json_array_get_length(values); i++)
	{
		JsonNode *node = json_array_get_element(values, i);
		JsonNode *name = names != NULL && i < json_array_get_length(names) ? json_array_get_element(names, i) : NULL;

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			add_choice(item, json_node_get_string(node), name != NULL && JSON_NODE_HOLDS_VALUE(name) &&
				json_node_get_value_type(name) == G_TYPE_STRING ? json_node_get_string(name) : NULL, FALSE);
	}
	for (k = 0; TITLED[k] != NULL; k++)
	{
		JsonArray *each = ai_json_get_array(from, TITLED[k]);

		for (i = 0; each != NULL && i < json_array_get_length(each); i++)
		{
			JsonObject *one = ai_json_array_get_object(each, i);
			const gchar *value = one != NULL ? ai_json_get_string(one, "const", NULL) : NULL;

			if (value != NULL)
				add_choice(item, value, ai_json_get_string(one, "title", NULL), FALSE);
		}
	}
}

static void
load_form(AiTuiAsk *self)
{
	g_autofree gchar *json = ai_interaction_dup_schema(self->interaction);
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *schema, *properties;
	JsonArray *required;
	GList *members, *l;

	if (json == NULL || !json_parser_load_from_data(parser, json, -1, NULL))
		return;
	schema = ai_json_root_object(parser);
	properties = schema != NULL ? ai_json_get_object(schema, "properties") : NULL;
	if (properties == NULL)
		return;
	required = ai_json_get_array(schema, "required");
	members = json_object_get_members(properties);
	for (l = members; l != NULL; l = l->next)
	{
		JsonObject *field = ai_json_get_object(properties, l->data);
		JsonNode *preset;
		Item *item;
		guint i;

		if (field == NULL)
			continue;
		item = item_new();
		item->name = g_strdup(l->data);
		item->header = ai_tui_clean_line(ai_json_get_string(field, "title", l->data));
		item->text = ai_tui_clean_line(ai_json_get_string(field, "description", ""));
		item->type = g_strdup(ai_json_get_string(field, "type", "string"));
		item->multiple = g_str_equal(item->type, "array");
		load_enum(item, field);
		for (i = 0; required != NULL && i < json_array_get_length(required); i++)
		{
			JsonNode *node = json_array_get_element(required, i);

			if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING &&
			    g_strcmp0(json_node_get_string(node), item->name) == 0)
				item->required = TRUE;
		}
		preset = ai_json_get_node(field, "default");
		if (preset != NULL && JSON_NODE_HOLDS_VALUE(preset))
		{
			GType type = json_node_get_value_type(preset);

			item->set = TRUE;
			if (type == G_TYPE_BOOLEAN)
				item->chosen = json_node_get_boolean(preset) ? 1 : 0;
			else if (type == G_TYPE_STRING)
				item->words = g_strdup(json_node_get_string(preset));
			else if (type == G_TYPE_DOUBLE)
			{
				gchar number[G_ASCII_DTOSTR_BUF_SIZE];

				item->words = g_strdup(g_ascii_dtostr(number, sizeof number, json_node_get_double(preset)));
			}
			else
				item->words = g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(preset));
			for (i = 0; i < item->choices->len; i++)
				if (g_strcmp0(((Choice *)g_ptr_array_index(item->choices, i))->label, item->words) == 0)
					item->chosen = (gint)i;
		}
		g_ptr_array_add(self->items, item);
	}
	g_list_free(members);
}

AiTuiAsk *
ai_tui_ask_new(AiInteraction *interaction, const gchar *owner)
{
	AiTuiAsk *self = g_new0(AiTuiAsk, 1);

	self->interaction = g_object_ref(interaction);
	self->owner = owner != NULL ? ai_tui_clean_line(owner) : NULL;
	self->title = ai_tui_clean_line(ai_interaction_get_title(interaction));
	self->items = g_ptr_array_new_with_free_func(item_free);
	self->row = -1;
	switch (ai_interaction_get_kind(interaction))
	{
		case AI_INTERACTION_QUESTION:
		case AI_INTERACTION_SECRET:
			load_questions(self);
			break;
		case AI_INTERACTION_ELICITATION:
			load_form(self);
			break;
		default:
			break;
	}
	return self;
}

AiTuiAsk *
ai_tui_ask_new_own(const gchar *title, AiRenderedText *body, const gchar *choices,
                   AiTuiAskFunc func, gpointer data, GDestroyNotify destroy)
{
	AiTuiAsk *self = g_new0(AiTuiAsk, 1);

	self->title = ai_tui_clean_line(title);
	self->body = body;
	self->own_choices = g_strsplit(choices, "|", -1);
	self->items = g_ptr_array_new_with_free_func(item_free);
	self->func = func;
	self->data = data;
	self->destroy = destroy;
	self->row = -1;
	return self;
}

void
ai_tui_ask_free(AiTuiAsk *self)
{
	if (self == NULL)
		return;
	if (self->destroy != NULL)
		self->destroy(self->data);
	g_clear_object(&self->interaction);
	g_clear_pointer(&self->body, ai_rendered_text_unref);
	g_strfreev(self->own_choices);
	g_ptr_array_unref(self->items);
	g_free(self->owner);
	g_free(self->title);
	g_free(self->prompt);
	g_free(self->problem);
	g_free(self);
}

AiInteraction *
ai_tui_ask_get_interaction(AiTuiAsk *self)
{
	return self->interaction;
}

const gchar *
ai_tui_ask_get_title(AiTuiAsk *self)
{
	return self->title;
}

const gchar *
ai_tui_ask_get_problem(AiTuiAsk *self)
{
	return self->problem;
}

static AiInteractionKind
kind_of(AiTuiAsk *self)
{
	return ai_interaction_get_kind(self->interaction);
}

static gboolean
is_form(AiTuiAsk *self)
{
	return self->interaction != NULL && kind_of(self) == AI_INTERACTION_ELICITATION;
}

static gboolean
is_question(AiTuiAsk *self)
{
	return self->interaction != NULL &&
		(kind_of(self) == AI_INTERACTION_QUESTION || kind_of(self) == AI_INTERACTION_SECRET);
}

/* ================================================================
 * Reading it
 * ================================================================ */

static void
add_line(AiRenderedText *out, const gchar *lead, const gchar *text, AiStyleTag tag)
{
	g_autofree gchar *clean = NULL;

	if (text == NULL || *text == '\0')
		return;
	clean = ai_tui_clean_text(text);
	g_strchomp(clean);
	if (lead != NULL)
		ai_rendered_text_append(out, lead, AI_STYLE_DIM);
	ai_rendered_text_append(out, clean, tag);
	ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
}

/* One a line.  A path that leads out of the directory says so: that is
 * easily read over in a long one. */
static void
add_targets(AiRenderedText *out, const gchar *targets, const gchar *cwd)
{
	g_auto(GStrv) each = g_strsplit(targets != NULL ? targets : "", "\n", -1);
	guint i;

	for (i = 0; each[i] != NULL; i++)
	{
		gsize n = cwd != NULL ? strlen(cwd) : 0;
		g_autofree gchar *clean = NULL;

		if (each[i][0] == '\0')
			continue;
		clean = ai_tui_clean_line(each[i]);
		ai_rendered_text_append(out, clean, AI_STYLE_TOOL_TARGET);
		while (n > 1 && cwd[n - 1] == '/')
			n--;
		if (each[i][0] == '/' && n > 1 && !(strncmp(each[i], cwd, n) == 0 && (each[i][n] == '/' || each[i][n] == '\0')))
			ai_rendered_text_append(out, " (outside the working directory)", AI_STYLE_TODO_ACTIVE);
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
	}
}

static void
add_diff(AiRenderedText *out, const gchar *diff)
{
	g_autofree gchar *clean = ai_tui_clean_text(diff);
	g_auto(GStrv) lines = g_strsplit(clean, "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		AiStyleTag tag = AI_STYLE_DEFAULT;

		if (lines[i + 1] == NULL && lines[i][0] == '\0')
			break;
		if (g_str_has_prefix(lines[i], "+++") || g_str_has_prefix(lines[i], "---") || g_str_has_prefix(lines[i], "@@"))
			tag = AI_STYLE_DIM;
		else if (lines[i][0] == '+')
			tag = AI_STYLE_ADDED;
		else if (lines[i][0] == '-')
			tag = AI_STYLE_REMOVED;
		ai_rendered_text_append(out, lines[i], tag);
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
	}
}

/* A line under construction, wrapped by itself so that what follows knows
 * how many there are. */
static void
flow(AiRenderedText *out, AiRenderedText *part, guint width)
{
	g_autoptr(AiRenderedText) wrapped = ai_rendered_text_wrap(part, width);
	const gchar *text = ai_rendered_text_get_text(wrapped);

	ai_rendered_text_append_rendered(out, wrapped);
	if (*text != '\0' && text[strlen(text) - 1] != '\n')
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
}

static void
render_question(AiTuiAsk *self, AiRenderedText *out, guint width, guint *cursor_line)
{
	Item *item = g_ptr_array_index(self->items, self->item);
	g_autoptr(AiRenderedText) head = ai_rendered_text_new();
	guint i;

	if (self->items->len > 1)
		ai_rendered_text_append_printf(head, AI_STYLE_DIM, "%u of %u  ", self->item + 1, self->items->len);
	if (item->header[0] != '\0')
		ai_rendered_text_append_printf(head, AI_STYLE_TOOL_NAME, "%s  ", item->header);
	ai_rendered_text_append(head, item->text, AI_STYLE_STRONG);
	flow(out, head, width);
	for (i = 0; i < item->choices->len; i++)
	{
		Choice *choice = g_ptr_array_index(item->choices, i);
		g_autoptr(AiRenderedText) line = ai_rendered_text_new();
		g_autofree gchar *label = ai_tui_clean_line(choice->label);
		g_autofree gchar *detail = ai_tui_clean_line(choice->detail);

		if ((gint)i == self->row)
			*cursor_line = ai_tui_count_lines(out);
		ai_rendered_text_append(line, (gint)i == self->row ? "> " : "  ", AI_STYLE_TOOL_NAME);
		ai_rendered_text_append_printf(line, AI_STYLE_TOOL_NAME, "%u ", i + 1);
		if (item->multiple)
			ai_rendered_text_append(line, choice->marked ? "[x] " : "[ ] ",
				choice->marked ? AI_STYLE_TOOL_OK : AI_STYLE_DEFAULT);
		ai_rendered_text_append(line, label, (gint)i == self->row ? AI_STYLE_STRONG : AI_STYLE_DEFAULT);
		if (choice->own_words && item->words != NULL)
			ai_rendered_text_append_printf(line, AI_STYLE_DIM, ": %s", item->secret ? "********" : item->words);
		if (detail[0] != '\0')
			ai_rendered_text_append_printf(line, AI_STYLE_DIM, "  %s", detail);
		flow(out, line, width);
	}
}

static const gchar *
field_value(Item *item)
{
	if (g_str_equal(item->type, "boolean"))
		return item->set ? (item->chosen == 1 ? "yes" : "no") : "";
	return item->words != NULL ? item->words : "";
}

static void
render_form(AiTuiAsk *self, AiRenderedText *out, guint width, guint *cursor_line)
{
	guint i, j;

	for (i = 0; i < self->items->len; i++)
	{
		Item *item = g_ptr_array_index(self->items, i);
		g_autoptr(AiRenderedText) line = ai_rendered_text_new();
		g_autofree gchar *value = ai_tui_clean_line(field_value(item));

		if ((gint)i == self->row)
			*cursor_line = ai_tui_count_lines(out);
		ai_rendered_text_append(line, (gint)i == self->row ? "> " : "  ", AI_STYLE_TOOL_NAME);
		ai_rendered_text_append_printf(line, (gint)i == self->row ? AI_STYLE_STRONG : AI_STYLE_DEFAULT,
			"%s%s: ", item->header, item->required ? "*" : "");
		if (item->multiple)
		{
			gboolean any = FALSE;

			for (j = 0; j < item->choices->len; j++)
			{
				Choice *choice = g_ptr_array_index(item->choices, j);

				if (choice->marked)
				{
					ai_rendered_text_append_printf(line, AI_STYLE_TOOL_TARGET, "%s%s", any ? ", " : "", choice->label);
					any = TRUE;
				}
			}
			if (!any)
				ai_rendered_text_append(line, "none", AI_STYLE_DIM);
		}
		else if (value[0] != '\0')
			ai_rendered_text_append(line, value, AI_STYLE_TOOL_TARGET);
		else
			ai_rendered_text_append(line, "not set", AI_STYLE_DIM);
		if (item->text[0] != '\0')
			ai_rendered_text_append_printf(line, AI_STYLE_DIM, "  %s", item->text);
		flow(out, line, width);
	}
	if (self->row == (gint)self->items->len)
		*cursor_line = ai_tui_count_lines(out);
	ai_rendered_text_append(out, self->row == (gint)self->items->len ? "> Send the form\n" : "  Send the form\n",
		self->row == (gint)self->items->len ? AI_STYLE_TOOL_NAME : AI_STYLE_DEFAULT);
}

AiRenderedText *
ai_tui_ask_render(AiTuiAsk *self, guint width, guint *cursor_line)
{
	g_autoptr(AiRenderedText) text = ai_rendered_text_new();
	AiRenderedText *out = ai_rendered_text_new();

	width = MAX(width, 10);
	if (self->interaction == NULL)
	{
		if (self->body != NULL)
			flow(out, self->body, width);
		return out;
	}
	add_line(text, NULL, self->title, AI_STYLE_STRONG);
	{
		const gchar *agent = ai_interaction_get_agent(self->interaction);
		const gchar *source = ai_interaction_get_source(self->interaction);
		g_autoptr(GString) who = g_string_new(NULL);

		if (agent != NULL && *agent != '\0')
			g_string_append_printf(who, "asked by agent %s", agent);
		if (source != NULL && *source != '\0' && g_strcmp0(source, "local") != 0)
			g_string_append_printf(who, "%s%s", who->len > 0 ? " on " : "asked by ", source);
		if (self->owner != NULL)
			g_string_append_printf(who, "%s%s", who->len > 0 ? ", in " : "in ", self->owner);
		add_line(text, NULL, who->str, AI_STYLE_DIM);
	}
	add_line(text, "$ ", ai_interaction_get_command(self->interaction), AI_STYLE_CODE);
	/* A command says its own target. */
	if (ai_interaction_get_command(self->interaction) == NULL ||
	    g_strcmp0(ai_interaction_get_command(self->interaction), ai_interaction_get_target(self->interaction)) != 0)
		add_targets(text, ai_interaction_get_target(self->interaction), ai_interaction_get_cwd(self->interaction));
	add_line(text, "in ", ai_interaction_get_cwd(self->interaction), AI_STYLE_DIM);
	add_line(text, NULL, ai_interaction_get_detail(self->interaction), AI_STYLE_DEFAULT);
	add_line(text, "page: ", ai_interaction_get_url(self->interaction), AI_STYLE_LINK);
	if (ai_interaction_get_diff(self->interaction) != NULL)
		add_diff(text, ai_interaction_get_diff(self->interaction));
	flow(out, text, width);

	if (is_question(self) && self->items->len > 0)
		render_question(self, out, width, cursor_line);
	else if (is_form(self) && self->items->len > 0)
		render_form(self, out, width, cursor_line);
	else if (kind_of(self) == AI_INTERACTION_PLAN)
		ai_rendered_text_append(out, "The plan is the block above; nothing is changed until you accept it.\n", AI_STYLE_DIM);
	return out;
}

/* ================================================================
 * Answering
 * ================================================================ */

static const struct
{
	gchar               key;
	AiInteractionChoice choice;
} OPTIONS[] = {
	{ 'y', AI_INTERACTION_CHOICE_ALLOW_ONCE },
	{ 's', AI_INTERACTION_CHOICE_ALLOW_SESSION },
	{ 'a', AI_INTERACTION_CHOICE_ALLOW_ALWAYS },
	{ 'n', AI_INTERACTION_CHOICE_DENY },
	{ 'r', AI_INTERACTION_CHOICE_DENY_FEEDBACK }
};

static const gchar *
label_of(AiTuiAsk *self, AiInteractionChoice wanted)
{
	guint i;

	for (i = 0; i < ai_interaction_get_n_options(self->interaction); i++)
	{
		AiInteractionChoice choice = AI_INTERACTION_CHOICE_NONE;
		const gchar *label = NULL;

		if (ai_interaction_get_option(self->interaction, i, &choice, &label) && choice == wanted)
			return label != NULL ? label : "";
	}
	return NULL;
}

gchar *
ai_tui_ask_dup_hints(AiTuiAsk *self)
{
	GString *out = g_string_new(NULL);
	guint i;

	if (self->interaction == NULL)
	{
		for (i = 0; self->own_choices[i] != NULL; i++)
		{
			const gchar *label = strchr(self->own_choices[i], '=');

			g_string_append_printf(out, "%s%c %s", i > 0 ? "  " : "", self->own_choices[i][0],
				label != NULL ? label + 1 : "");
		}
		g_string_append(out, "  ESC later");
		return g_string_free(out, FALSE);
	}
	if (is_question(self) && self->items->len > 0)
	{
		Item *item = g_ptr_array_index(self->items, self->item);

		g_string_append(out, item->multiple ? "1-9/SPC mark  RET next  " : "1-9 or j/k RET choose  ");
		if (self->item > 0)
			g_string_append(out, "b back  ");
		g_string_append(out, "n decline  d stop  ESC later");
		return g_string_free(out, FALSE);
	}
	if (is_form(self))
	{
		g_string_append(out, self->items->len > 0 ? "j/k move  RET edit or send  " : "y Done  ");
		if (ai_interaction_get_url(self->interaction) != NULL)
			g_string_append(out, "o open the page  ");
		g_string_append(out, "n decline  d stop  ESC later");
		return g_string_free(out, FALSE);
	}
	for (i = 0; i < G_N_ELEMENTS(OPTIONS); i++)
	{
		const gchar *label = label_of(self, OPTIONS[i].choice);
		g_autofree gchar *clean = label != NULL ? ai_tui_clean_line(label) : NULL;

		if (clean != NULL)
			g_string_append_printf(out, "%s%c %s", out->len > 0 ? "  " : "", OPTIONS[i].key, clean);
	}
	g_string_append_printf(out, "%sd stop  ESC later", out->len > 0 ? "  " : "");
	return g_string_free(out, FALSE);
}

void
ai_tui_ask_seen(AiTuiAsk *self, gint64 now_us)
{
	if (self->seen_at != 0)
		return;
	self->seen_at = now_us;
	self->quiet_since = now_us;
}

void
ai_tui_ask_disturb(AiTuiAsk *self, gint64 now_us)
{
	self->quiet_since = now_us;
}

gboolean
ai_tui_ask_is_armed(AiTuiAsk *self, gint64 now_us)
{
	return self->seen_at != 0 && now_us - self->quiet_since >= AI_TUI_ASK_SETTLE_US;
}

static AiTuiAskResult
ask_for(AiTuiAsk *self, gchar what, const gchar *prompt)
{
	self->prompt_for = what;
	g_free(self->prompt);
	self->prompt = g_strdup(prompt);
	return AI_TUI_ASK_PROMPT;
}

const gchar *
ai_tui_ask_get_prompt(AiTuiAsk *self, gboolean *secret)
{
	if (secret != NULL)
		*secret = self->prompt_for == 'w' && self->item < self->items->len &&
			((Item *)g_ptr_array_index(self->items, self->item))->secret;
	return self->prompt;
}

/* Done, or why not. */
static AiTuiAskResult
outcome(AiTuiAsk *self, gboolean ok, GError *error)
{
	if (ok || (self->interaction != NULL && ai_interaction_get_state(self->interaction) != AI_INTERACTION_PENDING))
		return AI_TUI_ASK_DONE;
	set_problem(self, error != NULL ? error->message : "That cannot be answered so.");
	return AI_TUI_ASK_TAKEN;
}

static AiTuiAskResult
submit_form(AiTuiAsk *self)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;
	guint i, j;

	json_builder_begin_object(builder);
	for (i = 0; i < self->items->len; i++)
	{
		Item *item = g_ptr_array_index(self->items, i);

		if (item->multiple)
		{
			gboolean any = FALSE;

			for (j = 0; j < item->choices->len; j++)
				any |= ((Choice *)g_ptr_array_index(item->choices, j))->marked;
			if (!any && !item->required)
				continue;
			json_builder_set_member_name(builder, item->name);
			json_builder_begin_array(builder);
			for (j = 0; j < item->choices->len; j++)
				if (((Choice *)g_ptr_array_index(item->choices, j))->marked)
					json_builder_add_string_value(builder, ((Choice *)g_ptr_array_index(item->choices, j))->label);
			json_builder_end_array(builder);
			continue;
		}
		if (!item->set)
			continue;
		json_builder_set_member_name(builder, item->name);
		if (g_str_equal(item->type, "boolean"))
			json_builder_add_boolean_value(builder, item->chosen == 1);
		else if (g_str_equal(item->type, "integer") || g_str_equal(item->type, "number"))
		{
			gchar *end = NULL;
			gdouble number = g_ascii_strtod(item->words, &end);

			if (end == item->words || *end != '\0')
			{
				g_autofree gchar *why = g_strdup_printf("%s must be a number.", item->header);

				set_problem(self, why);
				self->row = (gint)i;
				return AI_TUI_ASK_TAKEN;
			}
			if (g_str_equal(item->type, "integer"))
				json_builder_add_int_value(builder, g_ascii_strtoll(item->words, NULL, 10));
			else
				json_builder_add_double_value(builder, number);
		}
		else
			json_builder_add_string_value(builder, item->words);
	}
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json = json_to_string(root, FALSE);
	ok = ai_interaction_submit_form(self->interaction, self->items->len > 0 ? json : NULL, &error);
	return outcome(self, ok, error);
}

/* The question's answer is complete: to the next, or send them all. */
static AiTuiAskResult
question_answered(AiTuiAsk *self)
{
	Item *item = g_ptr_array_index(self->items, self->item);
	g_autoptr(GPtrArray) values = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	gboolean ok;
	guint i;

	for (i = 0; i < item->choices->len; i++)
	{
		Choice *choice = g_ptr_array_index(item->choices, i);

		if (choice->marked)
			g_ptr_array_add(values, choice->own_words ? item->words : choice->label);
	}
	if (values->len == 0)
	{
		set_problem(self, "Choose something first.");
		return AI_TUI_ASK_TAKEN;
	}
	g_ptr_array_add(values, NULL);
	if (!ai_interaction_set_answer(self->interaction, self->item, (const gchar * const *)values->pdata, &error))
	{
		set_problem(self, error->message);
		return AI_TUI_ASK_TAKEN;
	}
	if (self->item + 1 < self->items->len)
	{
		self->item++;
		self->row = -1;
		return AI_TUI_ASK_TAKEN;
	}
	ok = ai_interaction_submit(self->interaction, &error);
	return outcome(self, ok, error);
}

static AiTuiAskResult
pick(AiTuiAsk *self, guint index)
{
	Item *item = g_ptr_array_index(self->items, self->item);
	Choice *choice;
	guint i;

	if (index >= item->choices->len)
		return AI_TUI_ASK_TAKEN;
	self->row = (gint)index;
	choice = g_ptr_array_index(item->choices, index);
	if (item->multiple)
	{
		choice->marked = !choice->marked;
		if (choice->own_words && choice->marked && item->words == NULL)
			return ask_for(self, 'w', "Your answer:");
		return AI_TUI_ASK_TAKEN;
	}
	if (choice->own_words)
		return ask_for(self, 'w', "Your answer:");
	for (i = 0; i < item->choices->len; i++)
		((Choice *)g_ptr_array_index(item->choices, i))->marked = i == index;
	return question_answered(self);
}

static AiTuiAskResult
edit_field(AiTuiAsk *self)
{
	Item *item = g_ptr_array_index(self->items, (guint)self->row);
	g_autofree gchar *prompt = NULL;

	if (g_str_equal(item->type, "boolean"))
	{
		item->chosen = item->set && item->chosen == 1 ? 0 : 1;
		item->set = TRUE;
		return AI_TUI_ASK_TAKEN;
	}
	/* A few values are gone through with Enter; marks need a list. */
	if (item->choices->len > 0 && !item->multiple)
	{
		item->chosen = (item->chosen + 1) % (gint)item->choices->len;
		g_free(item->words);
		item->words = g_strdup(((Choice *)g_ptr_array_index(item->choices, (guint)item->chosen))->label);
		item->set = TRUE;
		return AI_TUI_ASK_TAKEN;
	}
	if (item->multiple)
	{
		guint i;
		g_autoptr(GString) list = g_string_new(NULL);

		for (i = 0; i < item->choices->len; i++)
			g_string_append_printf(list, "%s%u %s", i > 0 ? ", " : "", i + 1,
				((Choice *)g_ptr_array_index(item->choices, i))->label);
		prompt = g_strdup_printf("%s, by number (%s):", item->header, list->str);
	}
	else
		prompt = g_strdup_printf("%s:", item->header);
	return ask_for(self, 'f', prompt);
}

AiTuiAskResult
ai_tui_ask_choose(AiTuiAsk *self, gchar choice, gint64 now_us)
{
	g_autoptr(GError) error = NULL;
	gboolean ok = FALSE;
	guint i;

	g_clear_pointer(&self->problem, g_free);
	if (!ai_tui_ask_is_armed(self, now_us))
	{
		ai_tui_ask_disturb(self, now_us);
		return AI_TUI_ASK_EARLY;
	}
	/* The next card must be looked at too. */
	ai_tui_ask_disturb(self, now_us);

	if (self->interaction == NULL)
	{
		for (i = 0; self->own_choices[i] != NULL; i++)
			if (self->own_choices[i][0] == choice)
			{
				self->func(choice, self->data);
				return AI_TUI_ASK_DONE;
			}
		return AI_TUI_ASK_PASS;
	}
	if (choice == 'd')
	{
		ok = ai_interaction_cancel(self->interaction, &error);
		return outcome(self, ok, error);
	}
	if (is_form(self) && self->items->len == 0 && choice == 'y')
		return submit_form(self);
	if (is_question(self) || is_form(self))
	{
		if (choice != 'n')
			return AI_TUI_ASK_PASS;
		ok = ai_interaction_deny(self->interaction, NULL, &error);
		return outcome(self, ok, error);
	}
	for (i = 0; i < G_N_ELEMENTS(OPTIONS); i++)
	{
		if (OPTIONS[i].key != choice)
			continue;
		if (!ai_interaction_has_option(self->interaction, OPTIONS[i].choice))
		{
			/* "No" is always an answer. */
			if (choice != 'n')
			{
				set_problem(self, "That is not offered here.");
				return AI_TUI_ASK_TAKEN;
			}
		}
		if (choice == 'r')
			return ask_for(self, 'r', "Say no, and why:");
		ok = choice == 'n' ? ai_interaction_deny(self->interaction, NULL, &error)
			: ai_interaction_allow(self->interaction, OPTIONS[i].choice, &error);
		return outcome(self, ok, error);
	}
	return AI_TUI_ASK_PASS;
}

AiTuiAskResult
ai_tui_ask_key(AiTuiAsk *self, const gchar *key, gint64 now_us)
{
	gint rows = is_question(self) && self->items->len > 0
		? (gint)((Item *)g_ptr_array_index(self->items, self->item))->choices->len
		: is_form(self) && self->items->len > 0 ? (gint)self->items->len + 1 : 0;

	if (rows > 0)
	{
		gint step = g_str_equal(key, "j") || g_str_equal(key, "Down") || g_str_equal(key, "C-n") || g_str_equal(key, "TAB") ? 1
			: g_str_equal(key, "k") || g_str_equal(key, "Up") || g_str_equal(key, "C-p") || g_str_equal(key, "S-TAB") ? -1 : 0;

		if (step != 0)
		{
			g_clear_pointer(&self->problem, g_free);
			self->row = self->row < 0 ? (step > 0 ? 0 : rows - 1) : CLAMP(self->row + step, 0, rows - 1);
			return AI_TUI_ASK_TAKEN;
		}
		if (is_question(self) && self->item > 0 && g_str_equal(key, "b"))
		{
			self->item--;
			self->row = -1;
			return AI_TUI_ASK_TAKEN;
		}
		if (g_str_equal(key, "RET") || g_str_equal(key, "SPC") ||
		    (is_question(self) && key[0] >= '1' && key[0] <= '9' && key[1] == '\0'))
		{
			g_clear_pointer(&self->problem, g_free);
			if (!ai_tui_ask_is_armed(self, now_us))
			{
				ai_tui_ask_disturb(self, now_us);
				return AI_TUI_ASK_EARLY;
			}
			/* Marks of one question follow each other as fast as somebody
			 * types; anything that brings up something new waits again. */
			if (!is_question(self) || !((Item *)g_ptr_array_index(self->items, self->item))->multiple || g_str_equal(key, "RET"))
				ai_tui_ask_disturb(self, now_us);
			if (is_question(self) && key[1] == '\0')
				return pick(self, (guint)(key[0] - '1'));
			if (self->row < 0)
				return AI_TUI_ASK_TAKEN;
			if (is_form(self))
				return self->row == (gint)self->items->len ? submit_form(self) : edit_field(self);
			if (((Item *)g_ptr_array_index(self->items, self->item))->multiple && g_str_equal(key, "RET"))
				return question_answered(self);
			return pick(self, (guint)self->row);
		}
	}
	if (key[0] != '\0' && key[1] == '\0' && g_ascii_isalpha(key[0]))
		return ai_tui_ask_choose(self, g_ascii_tolower(key[0]), now_us);
	return AI_TUI_ASK_PASS;
}

AiTuiAskResult
ai_tui_ask_give_text(AiTuiAsk *self, const gchar *text)
{
	gchar what = self->prompt_for;
	g_autoptr(GError) error = NULL;
	Item *item;
	guint i;

	self->prompt_for = 0;
	if (text == NULL || what == 0)
		return AI_TUI_ASK_TAKEN;
	if (self->interaction == NULL || ai_interaction_get_state(self->interaction) != AI_INTERACTION_PENDING)
		return AI_TUI_ASK_DONE;
	if (what == 'r')
	{
		gboolean ok = ai_interaction_deny(self->interaction, text, &error);

		return outcome(self, ok, error);
	}
	if (what == 'w')
	{
		item = g_ptr_array_index(self->items, self->item);
		g_free(item->words);
		item->words = g_strdup(text);
		for (i = 0; i < item->choices->len; i++)
		{
			Choice *choice = g_ptr_array_index(item->choices, i);

			if (choice->own_words)
				choice->marked = *text != '\0';
			else if (!item->multiple)
				choice->marked = FALSE;
		}
		return item->multiple ? AI_TUI_ASK_TAKEN : question_answered(self);
	}
	item = g_ptr_array_index(self->items, (guint)self->row);
	if (item->multiple)
	{
		g_auto(GStrv) words = g_strsplit_set(text, ", ", -1);

		for (i = 0; i < item->choices->len; i++)
			((Choice *)g_ptr_array_index(item->choices, i))->marked = FALSE;
		for (i = 0; words[i] != NULL; i++)
		{
			guint64 n = g_ascii_strtoull(words[i], NULL, 10);

			if (n >= 1 && n <= item->choices->len)
				((Choice *)g_ptr_array_index(item->choices, n - 1))->marked = TRUE;
		}
		return AI_TUI_ASK_TAKEN;
	}
	g_free(item->words);
	item->words = g_strdup(text);
	item->set = *text != '\0';
	return AI_TUI_ASK_TAKEN;
}
