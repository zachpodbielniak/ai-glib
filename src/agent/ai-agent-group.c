/*
 * ai-agent-group.c - One prompt, several agents, one to keep
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What a group knows is which agents answered the same question.  Running
 * them, and keeping one, is the brigade's: ai_brigade_fan_out() and
 * ai_brigade_keep_async().
 */

#include "agent/ai-agent-group.h"
#include "agent/ai-brigade-private.h"

struct _AiAgentGroup
{
	GObject parent_instance;

	gchar     *id;
	gchar     *prompt;
	gchar     *kept;
	GPtrArray *agents;          /* AiAgent, owned, in the order given */
};

/**
 * AiAgentGroup:
 *
 * One prompt given to several agents, and which of them was kept.
 */
G_DEFINE_TYPE(AiAgentGroup, ai_agent_group, G_TYPE_OBJECT)

static void
ai_agent_group_finalize(GObject *object)
{
	AiAgentGroup *self = AI_AGENT_GROUP(object);

	g_free(self->id);
	g_free(self->prompt);
	g_free(self->kept);
	g_clear_pointer(&self->agents, g_ptr_array_unref);

	G_OBJECT_CLASS(ai_agent_group_parent_class)->finalize(object);
}

static void
ai_agent_group_class_init(AiAgentGroupClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_agent_group_finalize;
}

static void
ai_agent_group_init(AiAgentGroup *self)
{
	self->agents = g_ptr_array_new_with_free_func(g_object_unref);
}

AiAgentGroup *
ai_agent_group_new_internal(const gchar *id, const gchar *prompt)
{
	AiAgentGroup *self = g_object_new(AI_TYPE_AGENT_GROUP, NULL);

	self->id = g_strdup(id);
	self->prompt = g_strdup(prompt);
	return self;
}

void
ai_agent_group_add_internal(AiAgentGroup *self, AiAgent *agent)
{
	g_ptr_array_add(self->agents, g_object_ref(agent));
}

void
ai_agent_group_drop_internal(AiAgentGroup *self, const gchar *id)
{
	guint i;

	for (i = 0; i < self->agents->len; i++)
	{
		if (g_strcmp0(ai_agent_get_id(g_ptr_array_index(self->agents, i)),
		              id) != 0)
			continue;
		g_ptr_array_remove_index(self->agents, i);
		return;
	}
}

void
ai_agent_group_set_kept_internal(AiAgentGroup *self, const gchar *id)
{
	g_set_str(&self->kept, id);
}

/**
 * ai_agent_group_get_id:
 * @self: an #AiAgentGroup
 *
 * Returns: (transfer none): the group's name
 */
const gchar *
ai_agent_group_get_id(AiAgentGroup *self)
{
	g_return_val_if_fail(AI_IS_AGENT_GROUP(self), NULL);
	return self->id;
}

/**
 * ai_agent_group_get_prompt:
 * @self: an #AiAgentGroup
 *
 * Returns: (transfer none) (nullable): what every one of them was asked
 */
const gchar *
ai_agent_group_get_prompt(AiAgentGroup *self)
{
	g_return_val_if_fail(AI_IS_AGENT_GROUP(self), NULL);
	return self->prompt;
}

/**
 * ai_agent_group_list_agents:
 * @self: an #AiAgentGroup
 *
 * Returns: (transfer container) (element-type AiAgent): the agents, in the
 *   order their targets were given
 */
GList *
ai_agent_group_list_agents(AiAgentGroup *self)
{
	GList *list = NULL;
	guint  i;

	g_return_val_if_fail(AI_IS_AGENT_GROUP(self), NULL);

	for (i = self->agents->len; i > 0; i--)
		list = g_list_prepend(list, g_ptr_array_index(self->agents, i - 1));

	return list;
}

/**
 * ai_agent_group_is_settled:
 * @self: an #AiAgentGroup
 *
 * Returns: %TRUE when every agent has stopped and the answers can be
 *   compared
 */
gboolean
ai_agent_group_is_settled(AiAgentGroup *self)
{
	guint i;

	g_return_val_if_fail(AI_IS_AGENT_GROUP(self), FALSE);

	for (i = 0; i < self->agents->len; i++)
		if (!ai_agent_state_is_settled(
		        ai_agent_get_state(g_ptr_array_index(self->agents, i))))
			return FALSE;

	return TRUE;
}

/**
 * ai_agent_group_get_kept:
 * @self: an #AiAgentGroup
 *
 * Returns: (transfer none) (nullable): the id of the agent that was kept,
 *   or %NULL while nobody has chosen
 */
const gchar *
ai_agent_group_get_kept(AiAgentGroup *self)
{
	g_return_val_if_fail(AI_IS_AGENT_GROUP(self), NULL);
	return self->kept;
}

/* One column's text.  Absent is "-", never 0: see AiBenchmark. */
static gchar *
cell(AiAgent *agent, guint column)
{
	AiBudget *budget = ai_agent_get_budget(agent);
	guint     files, added, removed;
	gint64    cost;

	switch (column)
	{
		case 0:
			return g_strdup(ai_agent_get_id(agent));
		case 1:
			return ai_agent_dup_target(agent);
		case 2:
			return g_strdup(ai_agent_state_to_string(ai_agent_get_state(agent)));
		case 3:
			return ai_agent_get_run_count(agent) == 0 ? g_strdup("-") :
				g_strdup_printf("%.1fs", ai_agent_get_elapsed_ms(agent) / 1000.0);
		case 4:
			/* No usage at all is a provider that did not say. */
			if (ai_budget_get_input_tokens(budget) == 0 &&
			    ai_budget_get_output_tokens(budget) == 0) return g_strdup("-");
			return g_strdup_printf("%" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT,
			                       ai_budget_get_input_tokens(budget),
			                       ai_budget_get_output_tokens(budget));
		case 5:
			cost = ai_agent_get_cost_micros(agent);
			return cost < 0 ? g_strdup("-")
			                : g_strdup_printf("$%.4f", cost / 1000000.0);
		default:
			if (!ai_agent_get_diffstat(agent, &files, &added, &removed))
				return g_strdup("-");
			return g_strdup_printf("%u file%s +%u-%u", files,
			                       files == 1 ? "" : "s", added, removed);
	}
}

/**
 * ai_agent_group_dup_summary:
 * @self: an #AiAgentGroup
 *
 * The comparison, as a table of aligned columns: agent, what it ran on,
 * how it ended, time, tokens in and out, cost, and what it changed.  The
 * one that was kept is marked with an asterisk.
 *
 * Every front-end prints this, so they cannot disagree about a run.
 *
 * Returns: (transfer full): the table, one line per agent after a heading
 */
gchar *
ai_agent_group_dup_summary(AiAgentGroup *self)
{
	static const gchar * const headings[] = {
		"agent", "target", "state", "time", "tokens", "cost", "changed"
	};
	g_autoptr(GPtrArray) cells = NULL;
	glong                widths[G_N_ELEMENTS(headings)];
	GString             *out;
	guint                row, column;

	g_return_val_if_fail(AI_IS_AGENT_GROUP(self), NULL);

	cells = g_ptr_array_new_with_free_func(g_free);

	for (column = 0; column < G_N_ELEMENTS(headings); column++)
	{
		widths[column] = g_utf8_strlen(headings[column], -1);
		g_ptr_array_add(cells, g_strdup(headings[column]));
	}

	for (row = 0; row < self->agents->len; row++)
	{
		for (column = 0; column < G_N_ELEMENTS(headings); column++)
		{
			gchar *text = cell(g_ptr_array_index(self->agents, row), column);

			widths[column] = MAX(widths[column], g_utf8_strlen(text, -1));
			g_ptr_array_add(cells, text);
		}
	}

	out = g_string_new(NULL);

	for (row = 0; row <= self->agents->len; row++)
	{
		const gchar *id = g_ptr_array_index(cells,
		                                    row * G_N_ELEMENTS(headings));

		g_string_append(out, row > 0 && self->kept != NULL &&
		                     g_str_equal(id, self->kept) ? "* " : "  ");

		for (column = 0; column < G_N_ELEMENTS(headings); column++)
		{
			const gchar *text = g_ptr_array_index(cells,
				row * G_N_ELEMENTS(headings) + column);
			glong        pad = widths[column] - g_utf8_strlen(text, -1);

			g_string_append(out, text);
			if (column + 1 == G_N_ELEMENTS(headings)) break;
			for (; pad >= -1; pad--) g_string_append_c(out, ' ');
		}
		g_string_append_c(out, '\n');
	}

	return g_string_free(out, FALSE);
}
