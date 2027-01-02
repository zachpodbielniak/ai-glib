/*
 * ai-tui-page-context.c - What fills the context window, and making room
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The figure is AiContextMeter's, with where it came from.  How it divides
 * among prompts, answers and tool results is counted here from the
 * messages' text, and is shown as shares and never as tokens: nobody but
 * the provider knows those.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_PART = 1 };

enum { PART_SYSTEM, PART_CARRIED, PART_TOOLS, PART_YOU, PART_MODEL, PART_CALLS, PART_RESULTS, N_PARTS };

typedef struct
{
	AiTuiBase  base;
	gsize      parts[N_PARTS];
	guint      n_messages;
	gboolean   counted;
} ContextPage;

static AiConversation *
conversation_of(gpointer page)
{
	AiTuiBase *b = page;

	return b->host->get_conversation(b->host->data);
}

static gsize
length_of(const gchar *text)
{
	return text != NULL ? strlen(text) : 0;
}

static gsize
json_length(JsonNode *node)
{
	g_autofree gchar *text = node != NULL ? json_to_string(node, FALSE) : NULL;

	return length_of(text);
}

static void
measure(AiConversation *conversation, gsize *parts, guint *n_messages)
{
	AiToolExecutor *executor = ai_conversation_get_executor(conversation);
	GList *messages = ai_conversation_get_messages(conversation);
	GList *l, *c;

	parts[PART_SYSTEM] = length_of(ai_conversation_get_system_prompt(conversation));
	parts[PART_CARRIED] = length_of(ai_conversation_get_carried_context(conversation));
	/* an executor is there without local tools too, and then nothing of it is sent */
	if (executor != NULL && ai_conversation_get_local_tools(conversation))
		for (l = ai_tool_executor_get_tools(executor); l != NULL; l = l->next)
		{
			g_autoptr(JsonNode) schema = ai_tool_get_parameters_json(l->data);

			parts[PART_TOOLS] += length_of(ai_tool_get_name(l->data)) + length_of(ai_tool_get_description(l->data)) + json_length(schema);
		}
	for (l = messages; l != NULL; l = l->next)
	{
		(*n_messages)++;
		for (c = ai_message_get_content_blocks(l->data); c != NULL; c = c->next)
		{
			if (AI_IS_TOOL_USE(c->data))
				parts[PART_CALLS] += json_length(ai_tool_use_get_input(c->data));
			else if (AI_IS_TOOL_RESULT(c->data))
				parts[PART_RESULTS] += length_of(ai_tool_result_get_content(c->data));
			else if (AI_IS_TEXT_CONTENT(c->data))
				parts[ai_message_get_role(l->data) == AI_ROLE_USER ? PART_YOU : PART_MODEL] += length_of(ai_text_content_get_text(c->data));
		}
	}
}

static AiStyleTag
level_tag(AiContextLevel level)
{
	return level == AI_CONTEXT_FULL ? AI_STYLE_TOOL_FAILED : level == AI_CONTEXT_NEAR ? AI_STYLE_STATUS :
		level == AI_CONTEXT_FINE ? AI_STYLE_TOOL_OK : AI_STYLE_DIM;
}

static void
context_build(gpointer page)
{
	static const gchar *const names[N_PARTS] = {
		"System prompt", "Carried from another provider", "Tool definitions", "What you said", "What the model said", "Tool calls", "Tool results"
	};
	ContextPage *self = page;
	AiConversation *conversation = conversation_of(self);
	AiContextMeter *meter = ai_conversation_get_context_meter(conversation);
	g_autofree gchar *details = ai_context_meter_dup_details(meter);
	g_autofree gchar *reason = NULL;
	gdouble share = ai_context_meter_get_share(meter);
	GList *messages = ai_conversation_get_messages(conversation);
	gsize *parts = self->parts;
	gsize total = 0;
	guint i;

	ai_tui_connect(self, meter, "changed", NULL);
	ai_tui_connect(self, conversation, "history-changed", NULL);
	ai_tui_connect(self, conversation, "notify::busy", NULL);
	if (share >= 0)
	{
		g_autoptr(AiRenderedText) bar = ai_rendered_text_new();
		guint cells = MIN(ai_tui_inner_width(self), 60);
		g_autofree gchar *full = ai_tui_bar(share, 1, cells);
		gint left = (gint)cells - (gint)ai_style_text_width(full);

		ai_rendered_text_append(bar, full, level_tag(ai_context_meter_get_level(meter)));
		for (; left > 0; left--)
			ai_rendered_text_append(bar, "\xe2\x96\x91", AI_STYLE_DIM);
		ai_tui_rendered(self, bar, NULL, 0);
	}
	ai_tui_text(self, level_tag(ai_context_meter_get_level(meter)) == AI_STYLE_TOOL_FAILED ? AI_STYLE_ERROR : AI_STYLE_DEFAULT, details, 0);
	if (ai_conversation_can_undo_compaction(conversation))
		ai_tui_note(self, AI_STYLE_STATUS, "The history was summarised. u takes that back, until the next turn.");
	else if (ai_conversation_get_compact_method(conversation, &reason) == AI_COMPACT_NONE && reason != NULL)
		ai_tui_note(self, AI_STYLE_DIM, "It cannot be summarised now: %s", reason);

	/* every message is written out to be counted, so not for every token of a reply */
	if (!self->counted || g_list_length(messages) != self->n_messages)
	{
		memset(self->parts, 0, sizeof self->parts);
		self->n_messages = 0;
		measure(conversation, self->parts, &self->n_messages);
		self->counted = TRUE;
	}
	for (i = 0; i < N_PARTS; i++)
		total += parts[i];
	ai_tui_section(self, "parts", TRUE, "What is in it (%u messages)", self->n_messages);
	if (total == 0)
		ai_tui_note(self, AI_STYLE_DIM, "Nothing yet.");
	for (i = 0; i < N_PARTS; i++)
	{
		g_autofree gchar *bar = ai_tui_bar((gdouble)parts[i], (gdouble)total, 20);
		g_autofree gchar *key = g_strdup_printf("part %u", i);

		if (parts[i] == 0)
			continue;
		ai_tui_row(self, key, ROW_PART, NULL, NULL, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, names[i]);
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT, AI_STYLE_STRONG, "%.0f%%", MAX(1.0, 100.0 * (gdouble)parts[i] / (gdouble)total));
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_MARKER, bar);
	}
	if (total > 0)
		ai_tui_note(self, AI_STYLE_DIM, "Shares of the text this program sent.%s",
		            AI_IS_CLI_CLIENT(ai_conversation_get_provider(conversation))
		            ? " The program behind this conversation has its own prompt, tools and results besides, which are not seen here." : "");
	ai_tui_section_end(self);

	if (ai_conversation_get_carried_context(conversation) != NULL)
	{
		ai_tui_section(self, "carried", FALSE, "Carried from another provider");
		ai_tui_note(self, AI_STYLE_DIM, "x drops it.");
		ai_tui_text(self, AI_STYLE_DEFAULT, ai_conversation_get_carried_context(conversation), 0);
		ai_tui_section_end(self);
	}
}

/* ---- acting ------------------------------------------------------------------------------ */

static void
on_compacted(GObject *source, GAsyncResult *result, gpointer data)
{
	AiTuiBase *b = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	gboolean ok = ai_conversation_compact_finish(AI_CONVERSATION(source), result, &message, &error);

	g_clear_pointer(&b->doing, g_free);
	if (ok)
		ai_tui_say(b, "%s", message != NULL ? message : "Summarised");
	else if (b->dead)
		ai_tui_say(b, "%s", error->message);
	else
		ai_tui_set_error(b, error->message);
	ai_tui_changed(b);
	ai_tui_unref(b);
}

static void
on_compact_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;

	(void)value;
	if (b->doing != NULL)
		return;
	g_clear_pointer(&b->error, g_free);
	b->doing = g_strdup("Summarising the history");
	/* it goes on when the page closes: half a summary is paid for already */
	ai_conversation_compact_async(conversation_of(page), *job->text != '\0' ? job->text : NULL, NULL, on_compacted, ai_tui_ref(page));
	ai_tui_changed(page);
}

static void
on_instructions(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = { 0 };

	(void)job;
	next.text = value;
	ai_tui_confirm(page, "Replace the older history with a summary?\nThe newest turns stay as they are. It costs one turn, and can be taken back until the next one.",
	               "Yes, summarise it", &next, on_compact_confirmed);
}

static void
do_compact(gpointer page)
{
	g_autofree gchar *reason = NULL;

	if (ai_conversation_get_compact_method(conversation_of(page), &reason) == AI_COMPACT_NONE)
		ai_tui_say(page, "%s", reason != NULL ? reason : "There is nothing to summarise");
	else
		ai_tui_ask(page, "compact", "What the summary must keep (may be empty):", NULL, NULL, on_instructions);
}

static void
do_undo(gpointer page)
{
	g_autoptr(GError) error = NULL;

	if (ai_conversation_undo_compaction(conversation_of(page), &error))
		ai_tui_say(page, "The whole history is back");
	else
		ai_tui_say(page, "%s", error != NULL ? error->message : "Nothing was summarised");
	ai_tui_changed(page);
}

static void
on_drop(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	(void)job;
	ai_conversation_clear_carried_context(conversation_of(page));
	ai_tui_say(page, "Dropped");
}

static void
do_drop(gpointer page)
{
	if (ai_conversation_get_carried_context(conversation_of(page)) == NULL)
		ai_tui_say(page, "Nothing was carried over");
	else
		ai_tui_confirm(page, "Drop what was carried from the other provider?\nThis one will not know about it any more. The transcript stays.",
		               "Yes, drop it", NULL, on_drop);
}

static void
do_resume_at_reset(gpointer page)
{
	AiTuiBase *b = page;
	AiActions *actions = b->host->get_actions(b->host->data);

	if (!ai_actions_has(actions, "resume-at-reset") || !ai_actions_run(actions, "resume-at-reset"))
		ai_tui_say(page, "No limit is in the way");
}

static void
context_load(gpointer page)
{
	((ContextPage *)page)->counted = FALSE;
}

static const AiTuiCommand COMMANDS[] = {
	{ "c", "summarise the older history to make room", do_compact },
	{ "u", "take the summary back", do_undo },
	{ "x", "drop what was carried from another provider", do_drop },
	{ "R", "go on by itself when the usage limit resets", do_resume_at_reset },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ContextPage), COMMANDS, NULL, context_load, context_build, NULL, NULL, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_context, "context", "Context", "context", KIND,
                   "c summarise  u undo  x drop what was carried  ? keys")
