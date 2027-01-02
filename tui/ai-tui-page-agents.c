/*
 * ai-tui-page-agents.c - The background agents: state, time, tokens, cost
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-page-agents.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_AGENT = 1, ROW_GROUP };

typedef struct
{
	AiTuiBase  base;
} AgentsPage;

/* ---- shared with the other two ------------------------------------------------- */

AiBrigade *
ai_tui_agents_brigade(gpointer page)
{
	AiTuiBase *b = page;

	return ai_conversation_get_brigade(b->host->get_conversation(b->host->data));
}

static gint
compare_ids(gconstpointer a, gconstpointer b)
{
	g_autofree gchar *first = g_utf8_collate_key_for_filename(ai_agent_get_id((AiAgent *)a), -1);
	g_autofree gchar *second = g_utf8_collate_key_for_filename(ai_agent_get_id((AiAgent *)b), -1);

	return strcmp(first, second);
}

GList *
ai_tui_agents_list(gpointer page)
{
	AiBrigade *brigade = ai_tui_agents_brigade(page);

	if (brigade == NULL)
		return NULL;
	return g_list_sort(g_list_concat(ai_brigade_list(brigade), ai_brigade_list_collected(brigade)), compare_ids);
}

void
ai_tui_agents_watch(gpointer page)
{
	AiBrigade *brigade = ai_tui_agents_brigade(page);

	ai_tui_connect(page, brigade, "agent-state-changed", NULL);
	ai_tui_connect(page, brigade, "agent-changed", NULL);
	ai_tui_connect(page, brigade, "group-settled", NULL);
}

AiStyleTag
ai_tui_agents_tag(AiAgent *agent)
{
	if (ai_agent_get_pending_approval(agent) != NULL)
		return AI_STYLE_ERROR;
	switch (ai_agent_get_state(agent))
	{
		case AI_AGENT_STATE_DONE:          return AI_STYLE_TOOL_OK;
		case AI_AGENT_STATE_FAILED:
		case AI_AGENT_STATE_OVER_BUDGET:   return AI_STYLE_TOOL_FAILED;
		case AI_AGENT_STATE_WAITING_INPUT:
		case AI_AGENT_STATE_BLOCKED:
		case AI_AGENT_STATE_INTERRUPTED:   return AI_STYLE_STATUS;
		case AI_AGENT_STATE_STARTING:
		case AI_AGENT_STATE_RUNNING:       return AI_STYLE_TOOL_PENDING;
		default:                           return AI_STYLE_DIM;
	}
}

gchar *
ai_tui_agents_time(AiAgent *agent)
{
	gint64 seconds = ai_agent_get_elapsed_ms(agent) / 1000;

	if (ai_agent_get_run_count(agent) == 0)
		return g_strdup("-");
	if (seconds < 60)
		return g_strdup_printf("%ds", (gint)seconds);
	if (seconds < 3600)
		return g_strdup_printf("%dm %02ds", (gint)(seconds / 60), (gint)(seconds % 60));
	return g_strdup_printf("%dh %02dm", (gint)(seconds / 3600), (gint)(seconds / 60 % 60));
}

void
ai_tui_agents_cells(gpointer page, AiAgent *agent)
{
	AiBudget *budget = ai_agent_get_budget(agent);
	guint64 tokens = ai_budget_get_input_tokens(budget) + ai_budget_get_output_tokens(budget);
	g_autofree gchar *time = ai_tui_agents_time(agent);
	g_autofree gchar *count = ai_tui_number(tokens > 0 ? (gint64)tokens : -1);
	g_autofree gchar *cost = ai_tui_money(ai_agent_get_cost_micros(agent));
	guint files, added, removed;

	ai_tui_cell(page, AI_TUI_CELL_LEFT, ai_tui_agents_tag(agent),
	            ai_agent_get_pending_approval(agent) != NULL ? "needs you" : ai_agent_state_to_string(ai_agent_get_state(agent)));
	ai_tui_cell(page, AI_TUI_CELL_RIGHT, AI_STYLE_DEFAULT, time);
	ai_tui_cellf(page, AI_TUI_CELL_RIGHT | AI_TUI_CELL_DROP_2, AI_STYLE_DIM, "%s tokens", count);
	ai_tui_cell(page, AI_TUI_CELL_RIGHT | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, ai_agent_get_cost_micros(agent) < 0 ? "cost unknown" : cost);
	if (ai_agent_get_diffstat(agent, &files, &added, &removed))
		ai_tui_cellf(page, AI_TUI_CELL_DROP_2, AI_STYLE_STATUS, "%u %s +%u -%u", files, files == 1 ? "file" : "files", added, removed);
	else
		ai_tui_cell(page, AI_TUI_CELL_DROP_2, AI_STYLE_DIM, "");
}

static void
on_message(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiBrigade *brigade = ai_tui_agents_brigade(page);
	g_autoptr(GError) error = NULL;

	if (*value == '\0' || brigade == NULL)
		return;
	switch (ai_brigade_send(brigade, job->text, value, &error))
	{
		case AI_AGENT_SEND_STEERED: ai_tui_say(page, "%s is being told now", job->text); break;
		case AI_AGENT_SEND_QUEUED:  ai_tui_say(page, "%s will be told when it is done with this", job->text); break;
		case AI_AGENT_SEND_STARTED: ai_tui_say(page, "%s is working again", job->text); break;
		default:                    ai_tui_set_error(page, error != NULL ? error->message : "It was not sent."); break;
	}
}

void
ai_tui_agents_message(gpointer page, AiAgent *agent)
{
	g_autofree gchar *prompt = g_strdup_printf("Tell %s:", ai_agent_get_id(agent));
	AiTuiJob job = { 0 };

	job.text = ai_agent_get_id(agent);
	ai_tui_ask(page, "agent-message", prompt, NULL, &job, on_message);
}

static void
on_stop(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_agent_cancel(AI_AGENT(job->object));
	ai_tui_say(page, "%s was told to stop", ai_agent_get_id(job->object));
}

void
ai_tui_agents_stop(gpointer page, AiAgent *agent)
{
	AiTuiJob job = { 0 };
	g_autofree gchar *question = g_strdup_printf("Stop %s?\nWhat it has done so far stays. It can be told to go on later.", ai_agent_get_id(agent));

	if (!ai_agent_state_is_live(ai_agent_get_state(agent)) && ai_agent_get_state(agent) != AI_AGENT_STATE_QUEUED)
	{
		ai_tui_say(page, "%s is not working", ai_agent_get_id(agent));
		return;
	}
	job.object = agent;
	ai_tui_confirm(page, question, "Yes, stop it", &job, on_stop);
}

static void
on_resume(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiBrigade *brigade = ai_tui_agents_brigade(page);
	g_autoptr(GError) error = NULL;

	(void)value;
	if (brigade == NULL || !ai_brigade_resume(brigade, job->text, NULL, &error))
		ai_tui_set_error(page, error != NULL ? error->message : "There are no agents any more.");
	else
		ai_tui_say(page, "%s goes on", job->text);
}

void
ai_tui_agents_resume(gpointer page, AiAgent *agent)
{
	AiTuiJob job = { 0 };
	g_autofree gchar *question = NULL;

	if (ai_agent_get_state(agent) != AI_AGENT_STATE_INTERRUPTED)
	{
		ai_tui_say(page, "%s was not interrupted; m tells it something", ai_agent_get_id(agent));
		return;
	}
	question = g_strdup_printf("Let %s go on where it was interrupted?\nNobody saw how far it got. It is told that it was interrupted.", ai_agent_get_id(agent));
	job.text = ai_agent_get_id(agent);
	ai_tui_confirm(page, question, "Yes, resume it", &job, on_resume);
}

/* ---- its worktree -------------------------------------------------------------------- */

static AiWorktreeIsolation *
isolation_of(gpointer page)
{
	AiBrigade *brigade = ai_tui_agents_brigade(page);
	AiAgentIsolation *isolation = brigade != NULL ? ai_brigade_get_isolation(brigade) : NULL;

	return AI_IS_WORKTREE_ISOLATION(isolation) ? AI_WORKTREE_ISOLATION(isolation) : NULL;
}

/* A lock of the isolation and a look at the disk: on a worker. */
static gpointer
find_worktree(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	AiWorktree *tree = ai_worktree_isolation_ref_worktree(job->object, job->text);

	(void)cancellable;
	if (tree == NULL)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s has no worktree of its own; what it did is in the session's files", job->text);
	return tree;
}

static void
on_diff_worktree(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	AiTuiBase *b = page;
	g_autofree gchar *path = NULL;
	g_autofree gchar *argument = NULL;

	(void)job;
	if (error != NULL)
		return;
	path = g_uri_escape_string(ai_worktree_get_path(*result), "/", FALSE);
	argument = ai_worktree_get_base(*result) != NULL ? g_strdup_printf("in=%s branch %s", path, ai_worktree_get_base(*result))
	                                                 : g_strdup_printf("in=%s uncommitted", path);
	b->host->open_page(b->host->data, "diff", argument);
}

void
ai_tui_agents_diff(gpointer page, AiAgent *agent)
{
	AiTuiJob job = { 0 };

	job.object = isolation_of(page);
	job.text = ai_agent_get_id(agent);
	if (job.object == NULL)
	{
		ai_tui_say(page, "Agents work in the session's own files here; the diff page shows them");
		return;
	}
	ai_tui_act(page, "Looking for its worktree", "", &job, find_worktree, g_object_unref, on_diff_worktree);
}

static gpointer
discard_worktree(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return ai_worktrees_remove(ai_worktree_isolation_get_worktrees(job->object), job->text2, TRUE, cancellable, error);
}

static void
on_discarded(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	if (error != NULL)
		return;
	if (ai_worktree_check_get_was_removed(*result))
		ai_tui_say(page, "Discarded. %s", ai_worktree_check_get_reason(*result) != NULL ? ai_worktree_check_get_reason(*result) : "");
	else
		ai_tui_set_error(page, ai_worktree_check_get_reason(*result));
}

static void
on_discard_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Discarding its work", "", job, discard_worktree, g_object_unref, on_discarded);
}

static void
on_discard_worktree(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	g_autofree gchar *question = NULL;
	g_autofree gchar *path = NULL;
	AiTuiJob next = *job;

	if (error != NULL)
		return;
	next.text2 = ai_worktree_get_path(*result);
	path = g_filename_display_name(next.text2);
	question = g_strdup_printf("Discard what %s did?\nIts worktree %s goes. Uncommitted files are stored as a checkpoint first; a branch with commits stays.",
	                           job->text, path);
	ai_tui_confirm(page, question, "Yes, discard it", &next, on_discard_confirmed);
}

void
ai_tui_agents_discard(gpointer page, AiAgent *agent)
{
	AiTuiJob job = { 0 };

	job.object = isolation_of(page);
	job.text = ai_agent_get_id(agent);
	if (ai_agent_state_is_live(ai_agent_get_state(agent)))
		ai_tui_say(page, "It is still working; K stops it");
	else if (job.object == NULL)
		ai_tui_say(page, "It worked in the session's own files; the checkpoints page goes back");
	else
		ai_tui_act(page, "Looking for its worktree", "", &job, find_worktree, g_object_unref, on_discard_worktree);
}

/* ---- keeping one of several ------------------------------------------------------------- */

typedef struct
{
	AiTuiBase *page;
	gchar     *did;
} Keep;

static void
on_kept(GObject *source, GAsyncResult *result, gpointer data)
{
	Keep *keep = data;
	AiTuiBase *b = keep->page;
	g_autoptr(GError) error = NULL;
	gboolean ok = ai_brigade_keep_finish(AI_BRIGADE(source), result, &error);

	g_clear_pointer(&b->doing, g_free);
	if (!ok && !b->dead)
		ai_tui_set_error(b, error->message);
	else
		ai_tui_say(b, "%s", ok ? keep->did : error->message);
	ai_tui_changed(b);
	ai_tui_unref(b);
	g_free(keep->did);
	g_free(keep);
}

static void
on_keep_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	AiBrigade *brigade = ai_tui_agents_brigade(page);
	Keep *keep;

	(void)value;
	if (brigade == NULL)
		return;
	if (b->doing != NULL)
	{
		ai_tui_say(b, "Wait: %s", b->doing);
		return;
	}
	keep = g_new0(Keep, 1);
	keep->page = ai_tui_ref(page);
	keep->did = job->text2 != NULL
		? g_strdup_printf("Kept %s. Its changes are in your files, uncommitted.", job->text2)
		: g_strdup("Kept none of them");
	b->doing = g_strdup("Taking its work over");
	ai_brigade_keep_async(brigade, job->text, job->text2, NULL, on_kept, keep);
	ai_tui_changed(b);
}

void
ai_tui_agents_keep(gpointer page, AiAgentGroup *group, AiAgent *agent)
{
	AiTuiJob job = { 0 };
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;

	if (ai_agent_group_get_kept(group) != NULL)
	{
		ai_tui_say(page, "%s was kept already", ai_agent_group_get_kept(group));
		return;
	}
	job.text = ai_agent_group_get_id(group);
	job.text2 = agent != NULL ? ai_agent_get_id(agent) : NULL;
	question = agent != NULL
		? g_strdup_printf("Keep %s and put the others aside?\nIts changes are merged into your files, uncommitted. The others stop; a worktree with work in it stays until somebody removes it.",
		                  job.text2)
		: g_strdup("Keep none of them?\nAll of them stop. A worktree with work in it stays until somebody removes it.");
	yes = agent != NULL ? g_strdup_printf("Yes, keep %s", job.text2) : g_strdup("Yes, keep none");
	ai_tui_confirm(page, question, yes, &job, on_keep_confirmed);
}

/* ---- starting ---------------------------------------------------------------------------------- */

static GList *
targets(gpointer page, gboolean own)
{
	AiTuiBase *b = page;
	GList *names = ai_provider_factory_list_names();
	GList *l;
	GObject *provider = ai_conversation_get_provider(b->host->get_conversation(b->host->data));
	GList *list = NULL;

	if (own)
		list = g_list_prepend(list, ai_tui_candidate(AI_CANDIDATE_PROVIDER, "What this conversation uses",
		                                             AI_IS_PROVIDER(provider) ? ai_provider_get_name(AI_PROVIDER(provider)) : NULL, ""));
	for (l = names; l != NULL; l = l->next)
		list = g_list_prepend(list, ai_tui_candidate(AI_CANDIDATE_PROVIDER, l->data, NULL, l->data));
	g_list_free_full(names, g_free);
	list = g_list_reverse(list);
	/* The person's machines: "buildbox:" is its own default there. */
	{
		AiBrigade *brigade = ai_tui_agents_brigade(page);
		g_auto(GStrv) machines = brigade != NULL ? ai_brigade_list_machines(brigade) : NULL;
		guint i;

		for (i = 0; machines != NULL && machines[i] != NULL; i++)
		{
			g_autofree gchar *value = g_strconcat(machines[i], ":", NULL);
			g_autofree gchar *label = g_strconcat("On ", machines[i], NULL);

			list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PLAIN, label,
			                                            own ? "over ssh, with the files there" : "over ssh; or type NAME:PROVIDER/MODEL", value));
		}
	}
	return list;
}

/* "buildbox:claude-code/opus" for people. */
static gchar *
dup_where(const gchar *target)
{
	gsize before = strcspn(target, ":/");

	if (target[before] != ':')
		return g_strdup(target);
	return g_strdup_printf("%s on %.*s", target[before + 1] != '\0' ? target + before + 1 : "its default", (gint)before, target);
}

/* The conversation's own provider and model, as a target. */
static gchar *
own_target(gpointer page)
{
	AiTuiBase *b = page;
	GObject *provider = ai_conversation_get_provider(b->host->get_conversation(b->host->data));
	g_autofree gchar *name = ai_provider_factory_dup_name(provider);
	const gchar *model = AI_IS_CLI_CLIENT(provider) ? ai_cli_client_get_model(AI_CLI_CLIENT(provider)) :
		AI_IS_CLIENT(provider) ? ai_client_get_model(AI_CLIENT(provider)) : NULL;

	if (name == NULL)
		return NULL;
	return model != NULL && *model != '\0' ? g_strdup_printf("%s/%s", name, model) : g_strdup(name);
}

static void
on_start_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	AiBrigade *brigade = ai_tui_agents_brigade(page);
	AiToolExecutor *executor = ai_conversation_get_executor(b->host->get_conversation(b->host->data));
	g_autoptr(GError) error = NULL;
	g_autoptr(AiAgent) agent = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *own = NULL;

	(void)value;
	if (brigade == NULL || executor == NULL)
		return;
	if (job->text == NULL || *job->text == '\0')
		own = own_target(page);
	agent = ai_tool_executor_create_agent(executor, own != NULL ? own : job->text, NULL, NULL, &error);
	if (agent == NULL || !ai_brigade_start(brigade, agent, job->text2, &error))
	{
		ai_tui_set_error(page, error != NULL ? error->message : "It did not start.");
		return;
	}
	key = g_strconcat("agent ", ai_agent_get_id(agent), NULL);
	ai_tui_select(page, key);
	ai_tui_say(page, "%s is working", ai_agent_get_id(agent));
}

static void
on_start_prompt(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;
	g_autofree gchar *question = NULL;
	g_autofree gchar *where = NULL;
	gboolean away = job->text != NULL && job->text[strcspn(job->text, ":/")] == ':';

	if (*value == '\0')
		return;
	next.text2 = value;
	where = job->text != NULL && *job->text != '\0' ? dup_where(job->text) : g_strdup("the conversation's model");
	question = g_strdup_printf("Start an agent on %s?\n\"%s\"  It %s and costs what its turns cost.", where, value,
	                           away ? "works there, with that machine's files and permissions," : "works beside you");
	ai_tui_confirm(page, question, "Yes, start it", &next, on_start_confirmed);
}

/* A machine was chosen; what runs there is the next question. */
static void
on_machine_provider(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *target = g_strconcat(job->text, value, NULL);
	AiTuiJob next = { 0 };

	next.text = target;
	ai_tui_ask(page, "agent-prompt", "What should it do:", NULL, &next, on_start_prompt);
}

static void
on_start_target(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = { 0 };

	(void)job;
	next.text = value;
	if (g_str_has_suffix(value, ":") && strchr(value, '/') == NULL)
	{
		GList *names = ai_provider_factory_list_names(), *list = NULL, *l;
		g_autofree gchar *question = g_strdup_printf("What runs on %.*s (provider or provider/model):", (gint)strlen(value) - 1, value);

		list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PROVIDER, "What it uses by default", "its own configuration says", ""));
		for (l = names; l != NULL; l = l->next)
			list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PROVIDER, l->data, NULL, l->data));
		g_list_free_full(names, g_free);
		ai_tui_choose_or_type(page, "agent-target", question, list, &next, on_machine_provider);
		return;
	}
	ai_tui_ask(page, "agent-prompt", "What should it do:", NULL, &next, on_start_prompt);
}

static gboolean
can_start(gpointer page)
{
	AiTuiBase *b = page;

	if (ai_tui_agents_brigade(page) != NULL && ai_conversation_get_executor(b->host->get_conversation(b->host->data)) != NULL)
		return TRUE;
	ai_tui_say(page, "This conversation has no background agents (--no-agents)");
	return FALSE;
}

static void
do_new(gpointer page)
{
	if (can_start(page))
		ai_tui_choose_or_type(page, "agent-target", "Run it on (provider or provider/model):", targets(page, TRUE), NULL, on_start_target);
}

/* A fan-out: targets, what to do, and whether each gets a worktree. */
static void
on_fan_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiBase *b = page;
	AiToolExecutor *executor = ai_conversation_get_executor(b->host->get_conversation(b->host->data));
	g_auto(GStrv) each = g_strsplit_set(job->text, "\n,", -1);
	g_autoptr(GPtrArray) clean = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	AiAgentGroup *group;
	guint i;

	if (strcmp(value, "no") == 0)
		return;
	for (i = 0; each[i] != NULL; i++)
		if (*g_strstrip(each[i]) != '\0')
			g_ptr_array_add(clean, each[i]);
	g_ptr_array_add(clean, NULL);
	group = ai_tool_executor_fan_out(executor, job->text2, (const gchar *const *)clean->pdata, strcmp(value, "isolate") == 0, &error);
	if (group == NULL)
		ai_tui_set_error(page, error != NULL ? error->message : "Nothing was started.");
	else
		b->host->open_page(b->host->data, "fanout", ai_agent_group_get_id(group));
}

static void
ask_fan_confirm(gpointer page, const AiTuiJob *job)
{
	g_auto(GStrv) each = g_strsplit_set(job->text, "\n,", -1);
	g_autoptr(GPtrArray) shown = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *names = NULL;
	g_autofree gchar *question = NULL;
	guint i;
	GList *list = NULL;

	for (i = 0; each[i] != NULL; i++)
		if (*g_strstrip(each[i]) != '\0')
			g_ptr_array_add(shown, dup_where(each[i]));
	g_ptr_array_add(shown, NULL);
	names = g_strjoinv(", ", (gchar **)shown->pdata);
	question = g_strdup_printf("Ask %s the same thing?\n\"%s\"  This costs %u times as much.", names, job->text2, shown->len - 1);
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "No", NULL, "no"));
	if (isolation_of(page) != NULL)
		list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Yes, each in a worktree of its own", "one can be kept", "isolate"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Yes, all in these files", "for questions, not for changes", "yes"));
	ai_tui_choose(page, NULL, question, list, job, on_fan_confirmed);
}

static void
on_fan_prompt(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	if (*value == '\0')
		return;
	next.text2 = value;
	ask_fan_confirm(page, &next);
}

static void
on_fan_targets(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = *job;

	if (*value == '\0')
		return;
	next.text = value;
	if (job->text2 != NULL)
		ask_fan_confirm(page, &next);
	else
		ai_tui_ask(page, "agent-prompt", "What should they all do:", NULL, &next, on_fan_prompt);
}

void
ai_tui_agents_ask_fan_out(gpointer page, const gchar *prompt)
{
	AiTuiJob job = { 0 };

	if (!can_start(page))
		return;
	job.text2 = prompt;
	ai_tui_choose_many(page, "fan-out-targets", "Ask (mark several, or type them with commas):", targets(page, FALSE), &job, on_fan_targets);
}

static void
do_fan_out(gpointer page)
{
	ai_tui_agents_ask_fan_out(page, NULL);
}

/* ---- the page -------------------------------------------------------------------------------------- */

static void
build_agents(AgentsPage *self, GList *agents, const gchar *key, const gchar *title, gboolean (*wanted)(AiAgent *agent))
{
	GList *l;
	guint n = 0;

	for (l = agents; l != NULL; l = l->next)
		n += wanted(l->data);
	if (n == 0)
		return;
	ai_tui_section(self, key, TRUE, "%s (%u)", title, n);
	for (l = agents; l != NULL; l = l->next)
	{
		AiAgent *agent = l->data;
		g_autofree gchar *row = g_strconcat("agent ", ai_agent_get_id(agent), NULL);
		g_autofree gchar *target = ai_agent_dup_target(agent);

		if (!wanted(agent))
			continue;
		ai_tui_row(self, row, ROW_AGENT, g_object_ref(agent), g_object_unref, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_MENTION, ai_agent_get_id(agent));
		ai_tui_agents_cells(self, agent);
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_3, AI_STYLE_DIM, target);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, ai_agent_get_description(agent));
	}
	ai_tui_section_end(self);
}

static gboolean needs_you(AiAgent *agent) { return ai_agent_get_pending_approval(agent) != NULL; }

static gboolean
is_working(AiAgent *agent)
{
	return !needs_you(agent) && (ai_agent_state_is_live(ai_agent_get_state(agent)) || ai_agent_get_state(agent) == AI_AGENT_STATE_QUEUED);
}

static gboolean is_interrupted(AiAgent *agent) { return ai_agent_get_state(agent) == AI_AGENT_STATE_INTERRUPTED; }
static gboolean is_finished(AiAgent *agent) { return !needs_you(agent) && !is_working(agent) && !is_interrupted(agent); }

static void
agents_build(gpointer page)
{
	AgentsPage *self = page;
	AiBrigade *brigade = ai_tui_agents_brigade(self);
	GList *agents = ai_tui_agents_list(self);
	GList *groups = brigade != NULL ? ai_brigade_list_groups(brigade) : NULL;
	GList *l;

	ai_tui_agents_watch(self);
	if (brigade == NULL)
		ai_tui_note(self, AI_STYLE_DEFAULT, "This conversation has no background agents. Start ai-tui without --no-agents to have them.");
	else if (agents == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "No agents yet.");
		ai_tui_note(self, AI_STYLE_DIM, "n starts one beside the conversation, f asks several models the same thing. The model can start them too.");
	}
	else
	{
		g_autofree gchar *store = ai_brigade_dup_store_error(brigade);

		if (store != NULL)
			ai_tui_note(self, AI_STYLE_ERROR, "They are not being saved: %s", store);
	}
	build_agents(self, agents, "waiting", "Waiting for you", needs_you);
	build_agents(self, agents, "working", "Working", is_working);
	build_agents(self, agents, "interrupted", "Interrupted by a restart", is_interrupted);
	build_agents(self, agents, "finished", "Finished", is_finished);
	if (groups != NULL)
	{
		ai_tui_section(self, "groups", TRUE, "Asked several at once (%u)", g_list_length(groups));
		for (l = groups; l != NULL; l = l->next)
		{
			AiAgentGroup *group = l->data;
			g_autofree gchar *row = g_strconcat("group ", ai_agent_group_get_id(group), NULL);
			GList *members = ai_agent_group_list_agents(group);

			ai_tui_row(self, row, ROW_GROUP, g_object_ref(group), g_object_unref, FALSE);
			ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_MENTION, ai_agent_group_get_id(group));
			if (ai_agent_group_get_kept(group) != NULL)
				ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_OK, "kept %s", ai_agent_group_get_kept(group));
			else
				ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_STATUS, ai_agent_group_is_settled(group) ? "compare them" : "working");
			ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "%u agents", g_list_length(members));
			ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, ai_agent_group_get_prompt(group));
			g_list_free(members);
		}
		ai_tui_section_end(self);
	}
	g_list_free(agents);
	g_list_free(groups);
}

static void
agents_open(gpointer page, AiTuiRow *row)
{
	AiTuiBase *b = page;

	if (row->kind == ROW_AGENT)
		b->host->open_page(b->host->data, "agent", ai_agent_get_id(row->item));
	else
		b->host->open_page(b->host->data, "fanout", ai_agent_group_get_id(row->item));
}

static void
with_current(gpointer page, void (*func)(gpointer page, AiAgent *agent))
{
	AiAgent *agent = ai_tui_current_item(page, ROW_AGENT, "an agent");

	if (agent != NULL)
		func(page, agent);
}

static void do_message(gpointer page) { with_current(page, ai_tui_agents_message); }
static void do_stop(gpointer page) { with_current(page, ai_tui_agents_stop); }
static void do_resume(gpointer page) { with_current(page, ai_tui_agents_resume); }
static void do_diff(gpointer page) { with_current(page, ai_tui_agents_diff); }
static void do_discard(gpointer page) { with_current(page, ai_tui_agents_discard); }

static const AiTuiCommand COMMANDS[] = {
	{ "n", "start an agent", do_new },
	{ "f", "ask several models the same thing", do_fan_out },
	{ "m", "tell it something; one that is done goes on", do_message },
	{ "K", "stop it", do_stop },
	{ "r", "resume one that a restart interrupted", do_resume },
	{ "d", "what it changed in its worktree", do_diff },
	{ "D", "discard its worktree", do_discard },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(AgentsPage), COMMANDS, NULL, NULL, agents_build, agents_open, NULL, NULL, NULL, 1
};

AI_TUI_DEFINE_PAGE(ai_tui_page_agents, "agents", "Agents", "agents", KIND,
                   "RET open  n new  f ask several  m tell  K stop  r resume  ? keys")
