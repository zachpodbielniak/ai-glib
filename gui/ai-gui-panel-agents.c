/*
 * ai-gui-panel-agents.c - Every agent of this conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-panel-agents.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

AiBrigade *
ai_gui_agents_brigade(AiGuiKit *kit)
{
	AiGuiSession *session = ai_gui_kit_session(kit);
	AiConversation *conversation = session != NULL ? ai_gui_session_get_conversation(session) : NULL;

	return conversation != NULL ? ai_conversation_get_brigade(conversation) : NULL;
}

AiGuiTone
ai_gui_agents_tone(AiAgentState state)
{
	switch (state)
	{
		case AI_AGENT_STATE_STARTING:
		case AI_AGENT_STATE_RUNNING: return AI_GUI_TONE_WORK;
		case AI_AGENT_STATE_WAITING_INPUT:
		case AI_AGENT_STATE_BLOCKED:
		case AI_AGENT_STATE_INTERRUPTED: return AI_GUI_TONE_WARN;
		case AI_AGENT_STATE_DONE: return AI_GUI_TONE_OK;
		case AI_AGENT_STATE_FAILED:
		case AI_AGENT_STATE_OVER_BUDGET: return AI_GUI_TONE_BAD;
		case AI_AGENT_STATE_IDLE:
		case AI_AGENT_STATE_QUEUED:
		case AI_AGENT_STATE_CANCELLED:
		default: return AI_GUI_TONE_DIM;
	}
}

gchar *
ai_gui_agents_dup_line(AiAgent *agent)
{
	AiBudget *budget = ai_agent_get_budget(agent);
	gint64 tokens = budget != NULL ? (gint64)(ai_budget_get_input_tokens(budget) + ai_budget_get_output_tokens(budget)) : 0;
	g_autofree gchar *time = ai_gui_format_ms(ai_agent_get_elapsed_ms(agent));
	g_autoptr(GString) out = g_string_new(time);
	guint files, added, removed;

	if (tokens > 0)
	{
		g_autofree gchar *count = ai_gui_format_count(tokens);

		g_string_append_printf(out, _(" \xc2\xb7 %s tokens"), count);
	}
	if (ai_agent_get_cost_micros(agent) >= 0)
	{
		g_autofree gchar *cost = ai_gui_format_cost(ai_agent_get_cost_micros(agent));

		g_string_append_printf(out, " \xc2\xb7 %s", cost);
	}
	if (ai_agent_get_diffstat(agent, &files, &added, &removed) && files > 0)
		g_string_append_printf(out, ngettext_gui(" \xc2\xb7 %u file +%u \xe2\x88\x92%u", " \xc2\xb7 %u files +%u \xe2\x88\x92%u", files),
		                       files, added, removed);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

AiGuiRow *
ai_gui_agents_row(AiAgent *agent)
{
	const gchar *description = ai_agent_get_description(agent);
	AiAgentState state = ai_agent_get_state(agent);
	g_autofree gchar *target = ai_agent_dup_target(agent);
	g_autofree gchar *about = g_strdup_printf("%s \xc2\xb7 %s", ai_agent_get_id(agent), target != NULL ? target : "?");
	AiGuiRow *row = ai_gui_row_new(ai_agent_get_id(agent), description != NULL && *description != '\0' ? description
	                               : ai_agent_get_id(agent), about);

	row->icon = "system-run-symbolic";
	row->tone = ai_gui_agents_tone(state);
	if (ai_agent_get_pending_approval(agent) != NULL)
		ai_gui_row_set_badge(row, _("needs you"), AI_GUI_TONE_WARN);
	else
		ai_gui_row_set_badge(row, ai_agent_state_to_string(state), ai_gui_agents_tone(state));
	if (ai_agent_get_elapsed_ms(agent) > 0)
		row->meta = ai_gui_format_ms(ai_agent_get_elapsed_ms(agent));
	ai_gui_row_set_data(row, g_object_ref(agent), g_object_unref);
	return row;
}

/* ---- what can be done with one --------------------------------------------------------- */

void
ai_gui_agents_send(AiGuiKit *kit, const gchar *id, const gchar *text)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	g_autoptr(GError) error = NULL;

	if (brigade == NULL)
		return;
	switch (ai_brigade_send(brigade, id, text, &error))
	{
		case AI_AGENT_SEND_STEERED: ai_gui_kit_say(kit, _("%s is being told now"), id); break;
		case AI_AGENT_SEND_QUEUED: ai_gui_kit_say(kit, _("%s will be told when it is free"), id); break;
		case AI_AGENT_SEND_STARTED: ai_gui_kit_say(kit, _("%s is working again"), id); break;
		case AI_AGENT_SEND_FAILED:
		default: ai_gui_kit_say(kit, "%s", error != NULL ? error->message : _("That could not be sent")); break;
	}
	ai_gui_kit_refresh(kit);
}

static void
on_stop(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	ai_agent_cancel(data);
	ai_gui_kit_refresh(kit);
}

void
ai_gui_agents_stop(AiGuiKit *kit, AiAgent *agent)
{
	g_autofree gchar *title = g_strdup_printf(_("Stop %s?"), ai_agent_get_id(agent));
	g_autofree gchar *line = ai_gui_agents_dup_line(agent);
	g_autofree gchar *text = g_strdup_printf("%s\n%s\n\n%s", ai_agent_get_description(agent) != NULL ? ai_agent_get_description(agent) : "",
	                                         line, _("What it has done so far stays. You can send it a message later and it goes on from there."));

	ai_gui_kit_confirm(kit, title, text, _("Stop it"), TRUE, on_stop, g_object_ref(agent), g_object_unref);
}

static void
on_resume(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	g_autoptr(GError) error = NULL;

	if (brigade != NULL && !ai_brigade_resume(brigade, ai_agent_get_id(data), NULL, &error))
		ai_gui_kit_say(kit, "%s", error->message);
	ai_gui_kit_refresh(kit);
}

void
ai_gui_agents_resume(AiGuiKit *kit, AiAgent *agent)
{
	g_autofree gchar *target = ai_agent_dup_target(agent);
	g_autofree gchar *title = g_strdup_printf(_("Go on with %s?"), ai_agent_get_id(agent));
	g_autofree gchar *text = g_strdup_printf(_("%s\n\nIt was cut off when the program ended. It runs again on %s, and that is paid for or counted as any run is."),
	                                         ai_agent_get_description(agent) != NULL ? ai_agent_get_description(agent) : "", target);

	ai_gui_kit_confirm(kit, title, text, _("Go on"), FALSE, on_resume, g_object_ref(agent), g_object_unref);
}

typedef struct
{
	gchar *group;
	gchar *agent;
} Keep;

static void
keep_free(gpointer data)
{
	g_free(((Keep *)data)->group);
	g_free(((Keep *)data)->agent);
	g_free(data);
}

static void
on_kept(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	g_autoptr(GError) error = NULL;
	gboolean kept = ai_brigade_keep_finish(AI_BRIGADE(source), result, &error);

	g_weak_ref_clear(ref);
	g_free(ref);
	if (kit == NULL)
		return;
	if (!kept)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("Done. What was kept is in your files, not committed; the last checkpoint undoes it."));
	ai_gui_kit_refresh(kit);
}

static void
on_keep(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Keep *keep = data;
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	GWeakRef *ref;

	if (brigade == NULL)
		return;
	ref = g_new0(GWeakRef, 1);
	g_weak_ref_init(ref, kit);
	ai_gui_kit_say(kit, keep->agent != NULL ? _("Taking the work over") : _("Putting all of it aside"));
	/* Not with the panel's cancellable: a merge is not left half done. */
	ai_brigade_keep_async(brigade, keep->group, keep->agent, NULL, on_kept, ref);
}

void
ai_gui_agents_keep(AiGuiKit *kit, const gchar *group, AiAgent *agent)
{
	Keep *keep = g_new0(Keep, 1);
	g_autofree gchar *target = agent != NULL ? ai_agent_dup_target(agent) : NULL;
	g_autofree gchar *line = agent != NULL ? ai_gui_agents_dup_line(agent) : NULL;
	g_autofree gchar *title = agent != NULL ? g_strdup_printf(_("Keep what %s did?"), ai_agent_get_id(agent)) : g_strdup(_("Keep none of them?"));
	g_autofree gchar *text = agent != NULL
		? g_strdup_printf(_("%s\n%s\n\nIts changes are merged into your files and stay uncommitted. If they clash with yours nothing is touched. "
		                    "The worktrees of the others stay when they have work in them."), target, line)
		: g_strdup(_("Your files stay as they are. Worktrees with work in them stay too, and the Worktrees panel removes them."));

	keep->group = g_strdup(group);
	keep->agent = agent != NULL ? g_strdup(ai_agent_get_id(agent)) : NULL;
	ai_gui_kit_confirm(kit, title, text, agent != NULL ? _("Keep this one") : _("Keep none"), FALSE, on_keep, keep, keep_free);
}

/* ---- following the brigade ----------------------------------------------------------------- */

typedef struct
{
	AiGuiKit         *kit;        /* the follower belongs to it */
	AiBrigade        *brigade;
	AiGuiRefreshFunc  func;
	GSource          *soon;
} Follower;

static gboolean
on_follow_soon(gpointer user_data)
{
	Follower *follower = user_data;

	g_clear_pointer(&follower->soon, g_source_unref);
	follower->func(follower->kit);
	return G_SOURCE_REMOVE;
}

static void
follow_soon(Follower *follower)
{
	if (follower->soon != NULL)
		return;
	follower->soon = g_timeout_source_new(60);
	g_source_set_callback(follower->soon, on_follow_soon, follower, NULL);
	g_source_attach(follower->soon, g_main_context_get_thread_default());
}

static void
on_agent_state(AiBrigade *brigade, const gchar *id, gint state, gpointer user_data)
{
	follow_soon(user_data);
}

static void
on_agent_changed(AiBrigade *brigade, const gchar *id, gpointer user_data)
{
	follow_soon(user_data);
}

static void
follower_free(gpointer data)
{
	Follower *follower = data;

	if (follower->soon != NULL)
	{
		g_source_destroy(follower->soon);
		g_source_unref(follower->soon);
	}
	g_signal_handlers_disconnect_by_data(follower->brigade, follower);
	g_object_unref(follower->brigade);
	g_free(follower);
}

void
ai_gui_agents_follow(AiGuiKit *kit, AiGuiRefreshFunc func)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	Follower *follower = g_object_get_data(G_OBJECT(kit), "follower");

	if (follower != NULL && follower->brigade == brigade)
		return;
	g_object_set_data(G_OBJECT(kit), "follower", NULL);
	if (brigade == NULL)
		return;
	follower = g_new0(Follower, 1);
	follower->kit = kit;
	follower->brigade = g_object_ref(brigade);
	follower->func = func;
	g_signal_connect(brigade, "agent-state-changed", G_CALLBACK(on_agent_state), follower);
	g_signal_connect(brigade, "agent-changed", G_CALLBACK(on_agent_changed), follower);
	g_signal_connect(brigade, "group-settled", G_CALLBACK(on_agent_changed), follower);
	g_object_set_data_full(G_OBJECT(kit), "follower", follower, follower_free);
}

gchar *
ai_gui_agents_dup_machine(const gchar *target)
{
	/* a model can have a colon; before the first slash it ends a machine */
	gsize before = target != NULL ? strcspn(target, ":/") : 0;

	return before > 0 && target[before] == ':' ? g_strndup(target, before) : NULL;
}

gchar *
ai_gui_agents_dup_where(const gchar *target)
{
	g_autofree gchar *machine = ai_gui_agents_dup_machine(target);
	const gchar *rest = machine != NULL ? target + strlen(machine) + 1 : target;

	if (machine == NULL)
		return g_strdup(target);
	return *rest != '\0' ? g_strdup_printf(_("%s on %s"), rest, machine) : g_strdup_printf(_("%s, with what it uses by default"), machine);
}

/* Every provider and model as a target on @machine, or here for NULL. */
static GList *
add_targets(GList *out, AiModelCatalog *catalog, GList *names, const gchar *machine)
{
	AiCandidateKind provider_kind = machine != NULL ? AI_CANDIDATE_PLAIN : AI_CANDIDATE_PROVIDER;
	const gchar *about = machine != NULL ? _("over ssh, in that machine's files, with its login and permissions") : _("its default model");
	GList *n, *m;

	for (n = names; n != NULL; n = n->next)
	{
		GList *models = ai_model_catalog_list(catalog, n->data, FALSE);
		g_autofree gchar *all = g_strconcat(machine != NULL ? machine : "", machine != NULL ? ":" : "", n->data, NULL);
		g_autofree gchar *shown = ai_gui_agents_dup_where(all);

		out = g_list_prepend(out, ai_candidate_new(provider_kind, shown, about, all));
		for (m = models; m != NULL; m = m->next)
		{
			g_autofree gchar *value = g_strdup_printf("%s/%s", all, ai_model_info_get_id(m->data));
			g_autofree gchar *label = ai_gui_agents_dup_where(value);

			if (ai_model_info_get_status(m->data) == AI_MODEL_STATUS_DEPRECATED)
				continue;
			out = g_list_prepend(out, ai_candidate_new(AI_CANDIDATE_MODEL, label, ai_model_info_get_name(m->data), value));
		}
		g_list_free_full(models, (GDestroyNotify)ai_model_info_unref);
	}
	return out;
}

GList *
ai_gui_agents_targets(AiGuiKit *kit)
{
	g_autoptr(AiModelCatalog) catalog = ai_model_catalog_new();
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	g_auto(GStrv) machines = brigade != NULL ? ai_brigade_list_machines(brigade) : NULL;
	GList *names = ai_provider_factory_list_names();
	GList *out = add_targets(NULL, catalog, names, NULL);
	guint i;

	/* The person's machines, from agents.machines of the configuration. */
	for (i = 0; machines != NULL && machines[i] != NULL; i++)
	{
		g_autofree gchar *alone = g_strconcat(machines[i], ":", NULL);
		g_autofree gchar *label = ai_gui_agents_dup_where(alone);

		out = g_list_prepend(out, ai_candidate_new(AI_CANDIDATE_PLAIN, label, _("over ssh, in that machine's files, with its login and permissions"), alone));
		out = add_targets(out, catalog, names, machines[i]);
	}
	g_list_free_full(names, g_free);
	return g_list_reverse(out);
}

/* ---- the panel ------------------------------------------------------------------------------- */

static void
on_refresh(AiGuiKit *kit)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	GList *live, *collected, *groups, *l, *a;
	g_autoptr(GHashTable) grouped = NULL;
	GPtrArray *rows;
	guint running = 0, waiting = 0;
	g_autoptr(GString) caption = NULL;

	if (!ai_gui_kit_need_session(kit))
		return;
	ai_gui_agents_follow(kit, on_refresh);
	if (brigade == NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "system-run-symbolic", _("Background agents are off"),
		                      _("This conversation was started without them (--no-agents), or its provider runs its own tools."));
		return;
	}
	live = ai_brigade_list(brigade);
	collected = ai_brigade_list_collected(brigade);
	groups = ai_brigade_list_groups(brigade);
	if (live == NULL && collected == NULL)
	{
		g_list_free(groups);
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "system-run-symbolic", _("No agents yet"),
		                      _("The model starts one when work can be done apart. n starts one yourself, f asks several models the same thing."));
		return;
	}
	grouped = g_hash_table_new(NULL, NULL);
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (l = groups; l != NULL; l = l->next)
	{
		GList *agents = ai_agent_group_list_agents(l->data);
		g_autofree gchar *first = ai_gui_plain_line(ai_agent_group_get_prompt(l->data));
		g_autofree gchar *title = g_strdup_printf(_("%s: %.60s"), ai_agent_group_get_id(l->data), first);

		g_ptr_array_add(rows, ai_gui_row_new_heading(title));
		for (a = agents; a != NULL; a = a->next)
		{
			g_hash_table_add(grouped, a->data);
			g_ptr_array_add(rows, ai_gui_agents_row(a->data));
		}
		g_list_free(agents);
	}
	for (a = live, l = NULL; a != NULL; a = a->next)
	{
		AiAgentState state = ai_agent_get_state(a->data);

		running += ai_agent_state_is_live(state);
		waiting += ai_agent_get_pending_approval(a->data) != NULL;
		if (g_hash_table_contains(grouped, a->data))
			continue;
		if (l == NULL && groups != NULL)
			g_ptr_array_add(rows, ai_gui_row_new_heading(_("Alone")));
		l = a;
		g_ptr_array_add(rows, ai_gui_agents_row(a->data));
	}
	for (a = collected, l = NULL; a != NULL; a = a->next)
	{
		AiGuiRow *row;

		if (g_hash_table_contains(grouped, a->data))
			continue;
		if (l == NULL)
			g_ptr_array_add(rows, ai_gui_row_new_heading(_("Finished, and the model has read it")));
		l = a;
		row = ai_gui_agents_row(a->data);
		row->dim = TRUE;
		g_ptr_array_add(rows, row);
	}
	caption = g_string_new(NULL);
	g_string_append_printf(caption, ngettext_gui("%u agent", "%u agents", g_list_length(live) + g_list_length(collected)),
	                       g_list_length(live) + g_list_length(collected));
	if (running > 0)
		g_string_append_printf(caption, _(" \xc2\xb7 %u running"), running);
	if (waiting > 0)
		g_string_append_printf(caption, _(" \xc2\xb7 %u waiting for you"), waiting);
	ai_gui_kit_set_caption(kit, caption->str);
	ai_gui_kit_take_rows(kit, rows);
	/* Time goes on by itself; without a run there is nothing to look at. */
	ai_gui_kit_set_interval(kit, running > 0 ? 1 : 0);
	g_list_free(live);
	g_list_free(collected);
	g_list_free(groups);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	AiAgent *agent = row->data;
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *target = ai_agent_dup_target(agent);
	g_autofree gchar *line = ai_gui_agents_dup_line(agent);
	AiToolUse *pending = ai_agent_get_pending_approval(agent);
	const gchar *result = ai_agent_get_result(agent);

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_fact(card, _("State"), ai_agent_state_to_string(ai_agent_get_state(agent)), ai_gui_agents_tone(ai_agent_get_state(agent)));
	ai_gui_card_fact(card, _("Runs on"), target, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("So far"), line, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Folder"), ai_agent_get_run_directory(agent), AI_GUI_TONE_DIM);
	if (pending != NULL)
	{
		g_autofree gchar *input = ai_tool_use_get_input(pending) != NULL ? json_to_string(ai_tool_use_get_input(pending), TRUE) : NULL;

		card = ai_gui_card_new(page, _("Waits for your answer"));
		ai_gui_card_fact(card, _("Tool"), ai_tool_use_get_name(pending), AI_GUI_TONE_WARN);
		ai_gui_card_text(card, input != NULL ? input : "", TRUE, FALSE);
	}
	if (ai_agent_get_error(agent) != NULL)
		ai_gui_card_text(ai_gui_card_new(page, _("Why it ended")), ai_agent_get_error(agent)->message, FALSE, FALSE);
	if (result != NULL && *result != '\0')
		ai_gui_card_markdown(ai_gui_card_new(page, _("What it said")), result);
	return page;
}

static void
act_open(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "agent", row->id);
}

static void
on_message(AiGuiKit *kit, const gchar *value, gpointer data)
{
	if (*value != '\0')
		ai_gui_agents_send(kit, data, value);
}

static void
act_message(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *prompt = g_strdup_printf(_("Tell %s"), row->id);

	ai_gui_kit_ask(kit, "panel-agent-message", prompt, NULL, NULL, FALSE,
	               ai_agent_state_is_live(ai_agent_get_state(row->data)) ? NULL : _("It is finished: this starts it again, in the same session"),
	               on_message, g_strdup(row->id), g_free);
}

static void
act_stop(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_agents_stop(kit, row->data);
}

static gchar *
why_live(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && (ai_agent_state_is_live(ai_agent_get_state(row->data)) || ai_agent_get_state(row->data) == AI_AGENT_STATE_QUEUED)
		? NULL : g_strdup("");
}

static void
act_resume(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_agents_resume(kit, row->data);
}

static gchar *
why_resume(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && ai_agent_get_state(row->data) == AI_AGENT_STATE_INTERRUPTED ? NULL : g_strdup("");
}

static void
act_fan_out(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "fanout", NULL);
}

typedef struct
{
	gchar *prompt;
	gchar *target;
} Start;

static void
start_free(gpointer data)
{
	g_free(((Start *)data)->prompt);
	g_free(((Start *)data)->target);
	g_free(data);
}

static void
on_start(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Start *start = data;
	AiToolExecutor *executor = ai_conversation_get_executor(ai_gui_session_get_conversation(ai_gui_kit_session(kit)));
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiAgent) agent = NULL;
	g_autofree gchar *line = ai_gui_plain_line(start->prompt);

	if (executor == NULL || brigade == NULL)
	{
		ai_gui_kit_say(kit, _("Background agents are off for this conversation"));
		return;
	}
	agent = ai_tool_executor_create_agent(executor, start->target, NULL, NULL, &error);
	if (agent != NULL)
		ai_agent_set_description(agent, line);
	if (agent == NULL || !ai_brigade_start(brigade, agent, start->prompt, &error))
	{
		ai_gui_kit_say(kit, "%s", error->message);
		return;
	}
	ai_gui_kit_refresh(kit);
}

static void
on_start_target(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Start *start = g_new0(Start, 1);
	g_autofree gchar *where = ai_gui_agents_dup_where(value);
	g_autofree gchar *machine = ai_gui_agents_dup_machine(value);
	g_autofree gchar *title = g_strdup_printf(_("Start an agent on %s?"), where);
	g_autofree gchar *away = machine != NULL
		? g_strdup_printf(_("It works in the files of %s, and does there what that machine lets it. This prompt is sent to it:"), machine) : NULL;
	g_autofree gchar *text = away != NULL ? g_strdup_printf("%s\n\n%s", away, (const gchar *)data) : g_strdup(data);

	start->prompt = g_strdup(data);
	start->target = g_strdup(value);
	ai_gui_kit_confirm(kit, title, text, _("Start it"), FALSE, on_start, start, start_free);
}

static void
on_start_prompt(AiGuiKit *kit, const gchar *value, gpointer data)
{
	if (*value != '\0')
		ai_gui_kit_ask(kit, "panel-agent-target", _("Run it on"), NULL, ai_gui_agents_targets(kit), TRUE,
		               _("It is paid for or counted as any run on that model is"), on_start_target, g_strdup(value), g_free);
}

static void
act_new(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_agents_brigade(kit) != NULL)
		ai_gui_kit_write(kit, _("What should the agent do?"), _("It works on its own and cannot see this conversation, so say everything it needs."), NULL,
		                 _("Choose a model"), on_start_prompt, NULL, NULL);
}

static void
on_stop_all(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);

	if (brigade != NULL)
		ai_brigade_cancel_all(brigade);
	ai_gui_kit_refresh(kit);
}

static void
act_stop_all(AiGuiKit *kit, AiGuiRow *row)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);
	g_autoptr(GString) text = g_string_new(NULL);
	GList *all = ai_brigade_list(brigade), *l;

	for (l = all; l != NULL; l = l->next)
		if (ai_agent_state_is_live(ai_agent_get_state(l->data)) || ai_agent_get_state(l->data) == AI_AGENT_STATE_QUEUED)
			g_string_append_printf(text, "%s  %s\n", ai_agent_get_id(l->data), ai_agent_get_description(l->data) != NULL
			                       ? ai_agent_get_description(l->data) : "");
	g_list_free(all);
	ai_gui_kit_confirm(kit, _("Stop every agent that runs or waits?"), text->str, _("Stop them all"), TRUE, on_stop_all, NULL, NULL);
}

static gchar *
why_any(AiGuiKit *kit, AiGuiRow *row)
{
	AiBrigade *brigade = ai_gui_agents_brigade(kit);

	return brigade != NULL && ai_brigade_count_live(brigade) > 0 ? NULL : g_strdup("");
}

static gchar *
why_on(AiGuiKit *kit, AiGuiRow *row)
{
	return ai_gui_agents_brigade(kit) != NULL ? NULL : g_strdup(_("agents are off for this conversation"));
}

static const AiGuiAct ACTS[] = {
	{ "RET", N_("Open"), NULL, AI_GUI_ACT_PRIMARY, act_open, NULL },
	{ "m", N_("Tell it"), NULL, AI_GUI_ACT_PRIMARY, act_message, NULL },
	{ "R", N_("Go on"), NULL, AI_GUI_ACT_PRIMARY, act_resume, why_resume },
	{ "x", N_("Stop"), NULL, AI_GUI_ACT_PRIMARY | AI_GUI_ACT_DANGER, act_stop, why_live },
	{ "n", N_("Start an agent"), "list-add-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_new, why_on },
	{ "f", N_("Ask several models"), "view-dual-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_fan_out, why_on },
	{ "X", N_("Stop all"), NULL, AI_GUI_ACT_PANEL | AI_GUI_ACT_DANGER, act_stop_all, why_any },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
agents_create(AiGuiWindow *window, const gchar *argument)
{
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, NULL, NULL);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_agents = {
	"agents", N_("Agents"), "system-run-symbolic", "agents", FALSE,
	agents_create, ai_gui_kit_set_session, ai_gui_kit_key
};
