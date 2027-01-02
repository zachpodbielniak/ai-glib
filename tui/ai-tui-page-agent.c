/*
 * ai-tui-page-agent.c - One agent: its transcript as it grows
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The transcript is drawn by the view layer, block for block as the
 * conversation's own is.  The argument is the agent's id; without one it is
 * the one that waits for somebody, or else the newest.
 */

#include "ai-tui-page-agents.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_BLOCK = 1, ROW_REQUEST };

typedef struct
{
	AiTuiBase  base;
	gchar     *id;
} AgentPage;

static AiAgent *
the_agent(AgentPage *self)
{
	AiBrigade *brigade = ai_tui_agents_brigade(self);
	GList *agents, *l;
	AiAgent *found = NULL;

	if (brigade == NULL)
		return NULL;
	if (self->id != NULL)
		return ai_brigade_get(brigade, self->id);
	agents = ai_tui_agents_list(self);
	for (l = agents; l != NULL; l = l->next)
		if (found == NULL || ai_agent_get_pending_approval(l->data) != NULL)
			found = l->data;
	if (found != NULL)
		self->id = g_strdup(ai_agent_get_id(found));
	g_list_free(agents);
	return found;
}

static void
agent_start(gpointer page, const gchar *argument)
{
	AgentPage *self = page;

	self->id = g_strdup(argument);
	ai_tui_follow(self);
}

static void
agent_clear(gpointer page)
{
	g_free(((AgentPage *)page)->id);
}

static gchar *
agent_title(gpointer page)
{
	AgentPage *self = page;
	AiAgent *agent = the_agent(self);

	return agent != NULL ? g_strdup_printf("Agent %s", ai_agent_get_id(agent)) : g_strdup("Agent");
}

/* What it asks, when it came as an interaction of the conversation. */
static AiInteraction *
its_question(AgentPage *self)
{
	GList *open = ai_conversation_list_interactions(self->base.host->get_conversation(self->base.host->data));
	AiInteraction *found = NULL;
	GList *l;

	for (l = open; l != NULL && found == NULL; l = l->next)
		if (self->id != NULL && g_strcmp0(ai_interaction_get_agent(l->data), self->id) == 0)
			found = l->data;
	/* the conversation holds it for as long as it is open */
	g_list_free_full(open, g_object_unref);
	return found;
}

/* ---- building ------------------------------------------------------------------- */

static void
build_question(AgentPage *self, AiAgent *agent)
{
	AiInteraction *question = its_question(self);
	AiToolUse *call = ai_agent_get_pending_approval(agent);

	if (question == NULL && call == NULL)
		return;
	ai_tui_section(self, "question", TRUE, "It waits for you");
	if (question != NULL)
	{
		ai_tui_note(self, AI_STYLE_STRONG, "%s", ai_interaction_get_title(question));
		ai_tui_field(self, "Command", AI_STYLE_CODE, ai_interaction_get_command(question));
		ai_tui_field(self, "On", AI_STYLE_TOOL_TARGET, ai_interaction_get_target(question));
		ai_tui_field(self, "In", AI_STYLE_DIM, ai_interaction_get_cwd(question));
		ai_tui_field(self, "Note", AI_STYLE_STATUS, ai_interaction_get_detail(question));
		if (ai_interaction_get_diff(question) != NULL)
			ai_tui_text(self, AI_STYLE_DEFAULT, ai_interaction_get_diff(question), 200);
		ai_tui_note(self, AI_STYLE_STATUS, "a answers it.");
	}
	else
	{
		g_autoptr(JsonGenerator) generator = json_generator_new();
		g_autofree gchar *input = NULL;
		JsonNode *node = ai_tool_use_get_input(call);

		if (node != NULL)
		{
			json_generator_set_root(generator, node);
			json_generator_set_pretty(generator, TRUE);
			input = json_generator_to_data(generator, NULL);
		}
		ai_tui_note(self, AI_STYLE_STRONG, "It wants to use %s", ai_tool_use_get_name(call));
		ai_tui_text(self, AI_STYLE_CODE, input, 60);
		ai_tui_note(self, AI_STYLE_DIM, "The question itself is in the conversation; a goes there.");
	}
	ai_tui_section_end(self);
}

static void
agent_build(gpointer page)
{
	AgentPage *self = page;
	AiAgent *agent = the_agent(self);
	AiTranscript *transcript;
	g_autofree gchar *target = NULL;
	g_autofree gchar *tokens_in = NULL;
	g_autofree gchar *tokens_out = NULL;
	AiBudget *budget;
	guint i;

	ai_tui_agents_watch(self);
	if (agent == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, self->id != NULL ? "There is no agent called %s here any more." : "No agents yet.%s",
		            self->id != NULL ? self->id : "");
		ai_tui_note(self, AI_STYLE_DIM, "The agents page (L) lists them and starts one.");
		return;
	}
	transcript = ai_agent_get_transcript(agent);
	ai_tui_connect(self, transcript, "items-changed", NULL);
	ai_tui_connect(self, transcript, "block-changed", NULL);
	ai_tui_connect(self, agent, "approval-changed", NULL);
	budget = ai_agent_get_budget(agent);
	target = ai_agent_dup_target(agent);
	tokens_in = ai_tui_number((gint64)ai_budget_get_input_tokens(budget));
	tokens_out = ai_tui_number((gint64)ai_budget_get_output_tokens(budget));
	ai_tui_row(self, "state", -1, NULL, NULL, FALSE);
	ai_tui_agents_cells(self, agent);
	ai_tui_field(self, "Runs on", AI_STYLE_DEFAULT, target);
	ai_tui_field(self, "Task", AI_STYLE_DEFAULT, ai_agent_get_description(agent));
	ai_tui_field(self, "Directory", AI_STYLE_TOOL_TARGET,
	             ai_agent_get_run_directory(agent) != NULL ? ai_agent_get_run_directory(agent) : ai_agent_get_working_directory(agent));
	ai_tui_field(self, "Machine", AI_STYLE_DEFAULT, ai_agent_get_machine(agent));
	if (ai_budget_get_input_tokens(budget) + ai_budget_get_output_tokens(budget) > 0)
	{
		g_autofree gchar *tokens = g_strdup_printf("%s in, %s out, %u turns", tokens_in, tokens_out, ai_budget_get_turns(budget));

		ai_tui_field(self, "Tokens", AI_STYLE_DEFAULT, tokens);
	}
	if (ai_agent_get_error(agent) != NULL)
		ai_tui_field(self, "Error", AI_STYLE_ERROR, ai_agent_get_error(agent)->message);
	if (ai_agent_get_state(agent) == AI_AGENT_STATE_INTERRUPTED)
		ai_tui_note(self, AI_STYLE_STATUS, "A restart interrupted it. r lets it go on.");
	build_question(self, agent);
	ai_tui_section(self, "transcript", TRUE, "Transcript");
	if (ai_transcript_get_n_blocks(transcript) == 0)
		ai_tui_note(self, AI_STYLE_DIM, "Nothing yet.");
	for (i = 0; i < ai_transcript_get_n_blocks(transcript); i++)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i);
		g_autoptr(AiRenderedText) text = ai_view_block_render(block, ai_tui_inner_width(self));
		g_autofree gchar *key = g_strdup_printf("block %" G_GUINT64_FORMAT, ai_view_block_get_id(block));

		if (i > 0)
			ai_tui_blank(self);
		ai_tui_rendered_lines(self, text, key, ROW_BLOCK, block, 0, G_MAXUINT);
	}
	if (ai_agent_get_output(agent) != NULL)
	{
		ai_tui_blank(self);
		ai_tui_note(self, AI_STYLE_SUBHEADING, "What it handed in");
		ai_tui_text(self, AI_STYLE_CODE, ai_agent_get_output(agent), 200);
	}
	ai_tui_section_end(self);
}

/* ---- acting ------------------------------------------------------------------------ */

static void
with_agent(gpointer page, void (*func)(gpointer page, AiAgent *agent))
{
	AiAgent *agent = the_agent(page);

	if (agent != NULL)
		func(page, agent);
	else
		ai_tui_say(page, "There is no agent here");
}

static void do_message(gpointer page) { with_agent(page, ai_tui_agents_message); }
static void do_stop(gpointer page) { with_agent(page, ai_tui_agents_stop); }
static void do_resume(gpointer page) { with_agent(page, ai_tui_agents_resume); }
static void do_diff(gpointer page) { with_agent(page, ai_tui_agents_diff); }
static void do_discard(gpointer page) { with_agent(page, ai_tui_agents_discard); }

static void
do_keep(gpointer page)
{
	AiAgent *agent = the_agent(page);
	AiBrigade *brigade = ai_tui_agents_brigade(page);
	AiAgentGroup *group = agent != NULL && ai_agent_get_group(agent) != NULL ? ai_brigade_get_group(brigade, ai_agent_get_group(agent)) : NULL;

	if (group != NULL)
		ai_tui_agents_keep(page, group, agent);
	else
		ai_tui_say(page, "Only one of several that were asked the same thing is kept; d shows what this one changed");
}

static void
on_reason(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autoptr(GError) error = NULL;

	if (!ai_interaction_deny(job->object, *value != '\0' ? value : NULL, &error))
		ai_tui_say(page, "%s", error->message);
}

static void
on_choice(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiInteractionChoice choice = (AiInteractionChoice)g_ascii_strtoll(value, NULL, 10);
	g_autoptr(GError) error = NULL;
	gboolean ok = TRUE;

	if (choice == AI_INTERACTION_CHOICE_NONE)
		return;
	if (choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
	{
		ai_tui_ask(page, "deny-reason", "No, and tell it why:", NULL, job, on_reason);
		return;
	}
	if (choice == AI_INTERACTION_CHOICE_DENY)
		ok = ai_interaction_deny(job->object, NULL, &error);
	else
		ok = ai_interaction_allow(job->object, choice, &error);
	ai_tui_say(page, "%s", ok ? "Answered" : error->message);
}

static void
do_answer(gpointer page)
{
	AgentPage *self = page;
	AiInteraction *question = its_question(self);
	AiActions *actions = self->base.host->get_actions(self->base.host->data);
	g_autofree gchar *prompt = NULL;
	AiTuiJob job = { 0 };
	GList *list = NULL;
	guint i;

	if (question == NULL || ai_interaction_get_n_options(question) == 0)
	{
		/* a question with answers of its own, or a local tool's: the program has the card */
		if (!ai_actions_has(actions, "next-waiting") || !ai_actions_run(actions, "next-waiting"))
			ai_tui_say(self, "It asks nothing");
		return;
	}
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Leave it open", NULL, "0"));
	for (i = 0; i < ai_interaction_get_n_options(question); i++)
	{
		AiInteractionChoice choice;
		const gchar *label;
		g_autofree gchar *value = NULL;

		ai_interaction_get_option(question, i, &choice, &label);
		value = g_strdup_printf("%d", (gint)choice);
		list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PLAIN, label, NULL, value));
	}
	job.object = question;
	prompt = g_strdup_printf("%s\n%s", ai_interaction_get_title(question),
	                         ai_interaction_get_command(question) != NULL ? ai_interaction_get_command(question) :
	                         ai_interaction_get_target(question) != NULL ? ai_interaction_get_target(question) : "");
	ai_tui_choose(self, NULL, prompt, list, &job, on_choice);
}

static void
do_toggle(gpointer page)
{
	AiTuiRow *row = ai_tui_current(page);
	g_autofree gchar *key = row != NULL ? g_strdup(row->key) : NULL;

	if (row == NULL)
		return;
	if (row->kind == ROW_BLOCK)
	{
		ai_view_block_set_expanded(row->item, !ai_view_block_get_expanded(row->item));
		ai_tui_changed(page);
	}
	else if (row->kind == 0)
		ai_tui_set_open(page, key, !ai_tui_get_open(page, key, TRUE));
}

static void
do_list(gpointer page)
{
	AiTuiBase *b = page;

	b->host->open_page(b->host->data, "agents", NULL);
}

static void
step_agent(gpointer page, gint direction)
{
	AgentPage *self = page;
	GList *agents = ai_tui_agents_list(self);
	GList *l = g_list_find(agents, the_agent(self));

	l = l != NULL ? (direction > 0 ? l->next : l->prev) : agents;
	if (l != NULL)
	{
		g_free(self->id);
		self->id = g_strdup(ai_agent_get_id(l->data));
		ai_tui_changed(self);
	}
	else
		ai_tui_say(self, direction > 0 ? "This is the last one" : "This is the first one");
	g_list_free(agents);
}

static void do_next(gpointer page) { step_agent(page, 1); }
static void do_previous(gpointer page) { step_agent(page, -1); }

static const AiTuiCommand COMMANDS[] = {
	{ "m|i", "tell it something", do_message },
	{ "a", "answer what it asks", do_answer },
	{ "TAB|RET", "show or hide what a tool did", do_toggle },
	{ "K", "stop it", do_stop },
	{ "r", "resume it after a restart", do_resume },
	{ "d", "what it changed", do_diff },
	{ "y", "keep its work and put the others aside", do_keep },
	{ "D", "discard its worktree", do_discard },
	{ "]", "the next agent", do_next },
	{ "[", "the previous agent", do_previous },
	{ "L", "all agents", do_list },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(AgentPage), COMMANDS, agent_start, NULL, agent_build, NULL, agent_clear, agent_title, NULL, 1
};

AI_TUI_DEFINE_PAGE(ai_tui_page_agent, "agent", "Agent", "open-agent", KIND,
                   "m tell  a answer  TAB details  K stop  r resume  d diff  L all  ? keys")
