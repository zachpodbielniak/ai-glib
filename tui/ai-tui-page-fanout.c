/*
 * ai-tui-page-fanout.c - Several answers to one question, side by side
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The argument is a group's id; without one it is the newest.  From 40
 * columns for each on, the answers stand beside each other; narrower, under
 * each other.
 */

#include "ai-tui-page-agents.h"
#include "ai-tui-pages-list.h"

#include "view/ai-style-private.h"

#include <string.h>

#define MIN_COLUMN (40)

enum { ROW_AGENT = 1, ROW_ANSWER };

typedef struct
{
	AiTuiBase  base;
	gchar     *id;
	gboolean   stacked;
} FanoutPage;

static AiAgentGroup *
the_group(FanoutPage *self)
{
	AiBrigade *brigade = ai_tui_agents_brigade(self);
	GList *groups;
	AiAgentGroup *group = NULL;

	if (brigade == NULL)
		return NULL;
	if (self->id != NULL)
		return ai_brigade_get_group(brigade, self->id);
	groups = ai_brigade_list_groups(brigade);
	if (groups != NULL)
	{
		group = g_list_last(groups)->data;
		self->id = g_strdup(ai_agent_group_get_id(group));
	}
	g_list_free(groups);
	return group;
}

static void
fanout_start(gpointer page, const gchar *argument)
{
	FanoutPage *self = page;
	AiBrigade *brigade = ai_tui_agents_brigade(self);

	/* "fan-out TASK" begins one; an id that exists shows it */
	if (argument != NULL && (brigade == NULL || ai_brigade_get_group(brigade, argument) == NULL) && strchr(argument, ' ') != NULL)
		ai_tui_agents_ask_fan_out(self, argument);
	else
		self->id = g_strdup(argument);
}

static void
fanout_clear(gpointer page)
{
	g_free(((FanoutPage *)page)->id);
}

/* ---- building ---------------------------------------------------------------------- */

static AiRenderedText *
render_answer(AiAgent *agent, guint width)
{
	const gchar *result = ai_agent_get_result(agent);
	g_autoptr(AiViewBlock) block = NULL;
	AiRenderedText *text;

	if (result != NULL && *result != '\0')
	{
		g_autofree gchar *valid = g_utf8_make_valid(result, -1);

		block = ai_view_text_block_new();
		ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), valid);
		ai_view_block_set_complete(block, TRUE);
		return ai_view_block_render(block, width);
	}
	text = ai_rendered_text_new();
	if (ai_agent_get_error(agent) != NULL)
	{
		g_autoptr(AiRenderedText) plain = ai_rendered_text_new();

		ai_rendered_text_append(plain, ai_agent_get_error(agent)->message, AI_STYLE_ERROR);
		ai_rendered_text_unref(text);
		return ai_rendered_text_wrap(plain, width);
	}
	ai_rendered_text_append(text, ai_agent_state_is_settled(ai_agent_get_state(agent)) ? "It said nothing." : "Working...", AI_STYLE_DIM);
	return text;
}

/* Lines of several texts beside each other, each in @width columns. */
static AiRenderedText *
beside(GPtrArray *texts, GPtrArray *agents, guint width)
{
	AiRenderedText *out = ai_rendered_text_new();
	g_autofree guint *at = g_new0(guint, texts->len);
	gboolean more = TRUE;
	guint i;

	for (i = 0; i < texts->len; i++)
	{
		g_autofree gchar *id = ai_tui_cut(ai_agent_get_id(g_ptr_array_index(agents, i)), width, FALSE);

		if (i > 0)
			ai_rendered_text_append(out, " \xe2\x94\x82 ", AI_STYLE_GRID);
		ai_rendered_text_append(out, id, AI_STYLE_MENTION);
		ai_rendered_text_append_printf(out, AI_STYLE_DEFAULT, "%*s", (gint)(width - ai_style_text_width(id)), "");
	}
	while (more)
	{
		more = FALSE;
		for (i = 0; i < texts->len; i++)
			more = more || at[i] < ai_rendered_text_get_length(g_ptr_array_index(texts, i));
		if (!more)
			break;
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		for (i = 0; i < texts->len; i++)
		{
			AiRenderedText *text = g_ptr_array_index(texts, i);
			const gchar *bytes = ai_rendered_text_get_text(text);
			guint length = ai_rendered_text_get_length(text);
			guint used = 0;

			if (i > 0)
				ai_rendered_text_append(out, " \xe2\x94\x82 ", AI_STYLE_GRID);
			if (at[i] < length)
			{
				const gchar *newline = memchr(bytes + at[i], '\n', length - at[i]);
				guint end = newline != NULL ? (guint)(newline - bytes) : length;
				g_autofree gchar *line = g_strndup(bytes + at[i], end - at[i]);

				used = ai_style_text_width(line);
				ai_rendered_text_append_range_internal(out, text, at[i], end);
				at[i] = end + 1;
			}
			if (used < width && i + 1 < texts->len)
				ai_rendered_text_append_printf(out, AI_STYLE_DEFAULT, "%*s", (gint)(width - used), "");
		}
	}
	return out;
}

static void
fanout_build(gpointer page)
{
	FanoutPage *self = page;
	AiAgentGroup *group = the_group(self);
	GList *members, *l;
	g_autoptr(GPtrArray) agents = g_ptr_array_new();
	guint width, each;
	guint i;

	ai_tui_agents_watch(self);
	if (group == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, self->id != NULL ? "There is no such comparison here any more." : "Nothing was asked of several models yet.");
		ai_tui_note(self, AI_STYLE_DIM, "f asks several models the same thing, each in a worktree of its own if you like.");
		return;
	}
	members = ai_agent_group_list_agents(group);
	for (l = members; l != NULL; l = l->next)
		g_ptr_array_add(agents, l->data);
	g_list_free(members);
	ai_tui_note(self, AI_STYLE_USER_PROMPT, "%s", ai_agent_group_get_prompt(group));
	if (ai_agent_group_get_kept(group) != NULL)
		ai_tui_note(self, AI_STYLE_TOOL_OK, "%s was kept.", ai_agent_group_get_kept(group));
	else if (ai_agent_group_is_settled(group))
		ai_tui_note(self, AI_STYLE_STATUS, "All have answered. y keeps the one under the cursor, N none of them.");
	ai_tui_section(self, "agents", TRUE, "Who (%u)", agents->len);
	for (i = 0; i < agents->len; i++)
	{
		AiAgent *agent = g_ptr_array_index(agents, i);
		g_autofree gchar *key = g_strconcat("agent ", ai_agent_get_id(agent), NULL);
		g_autofree gchar *target = ai_agent_dup_target(agent);
		gboolean kept = g_strcmp0(ai_agent_group_get_kept(group), ai_agent_get_id(agent)) == 0;

		ai_tui_row(self, key, ROW_AGENT, g_object_ref(agent), g_object_unref, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_OK, kept ? "*" : "");
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_MENTION, ai_agent_get_id(agent));
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, target);
		ai_tui_agents_cells(self, agent);
	}
	ai_tui_section_end(self);
	width = ai_tui_inner_width(self) - 2;
	each = agents->len > 0 ? (width - 3 * (agents->len - 1)) / agents->len : width;
	if (agents->len > 1 && !self->stacked && width > 3 * agents->len && each >= MIN_COLUMN)
	{
		g_autoptr(GPtrArray) texts = g_ptr_array_new_with_free_func((GDestroyNotify)ai_rendered_text_unref);
		g_autoptr(AiRenderedText) joined = NULL;

		for (i = 0; i < agents->len; i++)
			g_ptr_array_add(texts, render_answer(g_ptr_array_index(agents, i), each));
		joined = beside(texts, agents, each);
		ai_tui_section(self, "answers", TRUE, "Answers");
		ai_tui_rendered(self, joined, "answer", ROW_ANSWER);
		ai_tui_section_end(self);
		return;
	}
	for (i = 0; i < agents->len; i++)
	{
		AiAgent *agent = g_ptr_array_index(agents, i);
		g_autofree gchar *key = g_strconcat("answer ", ai_agent_get_id(agent), NULL);

		ai_tui_section(self, key, TRUE, "%s", ai_agent_get_id(agent));
		{
			g_autoptr(AiRenderedText) text = render_answer(agent, ai_tui_inner_width(self));

			ai_tui_rendered_lines(self, text, key, ROW_ANSWER, agent, 0, G_MAXUINT);
		}
		ai_tui_section_end(self);
	}
}

/* ---- acting --------------------------------------------------------------------------- */

static AiAgent *
current_agent(FanoutPage *self)
{
	AiTuiRow *row = ai_tui_current(self);

	if (row != NULL && (row->kind == ROW_AGENT || row->kind == ROW_ANSWER) && row->item != NULL)
		return row->item;
	ai_tui_say(self, "Put the cursor on one of them first");
	return NULL;
}

static void
do_keep(gpointer page)
{
	AiAgent *agent = current_agent(page);
	AiAgentGroup *group = the_group(page);

	if (agent != NULL && group != NULL)
		ai_tui_agents_keep(page, group, agent);
}

static void
do_none(gpointer page)
{
	AiAgentGroup *group = the_group(page);

	if (group != NULL)
		ai_tui_agents_keep(page, group, NULL);
}

static void
do_diff(gpointer page)
{
	AiAgent *agent = current_agent(page);

	if (agent != NULL)
		ai_tui_agents_diff(page, agent);
}

static void
do_message(gpointer page)
{
	AiAgent *agent = current_agent(page);

	if (agent != NULL)
		ai_tui_agents_message(page, agent);
}

static void
do_stop(gpointer page)
{
	AiAgent *agent = current_agent(page);

	if (agent != NULL)
		ai_tui_agents_stop(page, agent);
}

static void
do_discard(gpointer page)
{
	AiAgent *agent = current_agent(page);

	if (agent != NULL)
		ai_tui_agents_discard(page, agent);
}

static void do_new(gpointer page) { ai_tui_agents_ask_fan_out(page, NULL); }

static void
do_layout(gpointer page)
{
	FanoutPage *self = page;

	self->stacked = !self->stacked;
	ai_tui_changed(self);
}

static void
fanout_open(gpointer page, AiTuiRow *row)
{
	AiTuiBase *b = page;

	if (row->item != NULL)
		b->host->open_page(b->host->data, "agent", ai_agent_get_id(row->item));
}

static const AiTuiCommand COMMANDS[] = {
	{ "y", "keep this one's work, put the others aside", do_keep },
	{ "N", "keep none of them", do_none },
	{ "d", "what it changed", do_diff },
	{ "D", "discard its worktree", do_discard },
	{ "m", "tell it something", do_message },
	{ "K", "stop it", do_stop },
	{ "u", "beside or under each other", do_layout },
	{ "f", "ask several models something else", do_new },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(FanoutPage), COMMANDS, fanout_start, NULL, fanout_build, fanout_open, fanout_clear, NULL, NULL, 1
};

AI_TUI_DEFINE_PAGE(ai_tui_page_fanout, "fanout", "Comparison", "fan-out", KIND,
                   "RET open  y keep  N none  d diff  u layout  f ask again  ? keys")
