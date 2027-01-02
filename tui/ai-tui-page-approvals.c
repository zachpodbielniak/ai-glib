/*
 * ai-tui-page-approvals.c - What was allowed for good, and taking it back
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_RULE = 1 };

typedef struct
{
	AiTuiBase        base;
	AiApprovalStore *store;
	GPtrArray       *rules;
	gboolean         broken;
} ApprovalsPage;

static gpointer
load_rules(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_approval_store_list(job->object, NULL, &local);

	(void)cancellable;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static void
on_rules(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	ApprovalsPage *self = page;

	(void)job;
	self->broken = error != NULL;
	g_clear_pointer(&self->rules, g_ptr_array_unref);
	if (error == NULL)
		self->rules = g_steal_pointer(result);
}

static void
approvals_load(gpointer page)
{
	AiTuiJob job = { 0 };

	job.object = ((ApprovalsPage *)page)->store;
	ai_tui_load(page, "the approvals", &job, load_rules, (GDestroyNotify)g_ptr_array_unref, on_rules);
}

static void
approvals_start(gpointer page, const gchar *argument)
{
	ApprovalsPage *self = page;
	AiApprovalStore *store = ai_conversation_get_approval_store(self->base.host->get_conversation(self->base.host->data));

	(void)argument;
	self->store = store != NULL ? g_object_ref(store) : ai_approval_store_new(NULL);
}

static void
approvals_clear(gpointer page)
{
	ApprovalsPage *self = page;

	g_clear_object(&self->store);
	g_clear_pointer(&self->rules, g_ptr_array_unref);
}

static void
approvals_build(gpointer page)
{
	ApprovalsPage *self = page;
	const gchar *last = NULL;
	gboolean in_section = FALSE;
	guint i, k;

	if (self->broken)
	{
		ai_tui_note(self, AI_STYLE_STATUS, "The file was not used, so nothing is allowed by it. X empties it.");
		return;
	}
	if (self->rules == NULL)
		return;
	if (self->rules->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "Nothing is allowed for good.");
		ai_tui_note(self, AI_STYLE_DIM, "\"Always\" in a permission question puts a rule here. Each is exactly what was shown, for one project.");
		return;
	}
	/* by project, in the order projects first appear */
	for (i = 0; i < self->rules->len; i++)
	{
		const gchar *project = ai_approval_rule_get_project(g_ptr_array_index(self->rules, i));
		g_autofree gchar *label = NULL;
		gboolean seen = FALSE;
		guint n = 0;

		for (k = 0; k < i && !seen; k++)
			seen = g_strcmp0(ai_approval_rule_get_project(g_ptr_array_index(self->rules, k)), project) == 0;
		if (seen)
			continue;
		for (k = i; k < self->rules->len; k++)
			n += g_strcmp0(ai_approval_rule_get_project(g_ptr_array_index(self->rules, k)), project) == 0;
		label = project != NULL ? ai_project_label_for_path(project) : g_strdup("One directory each");
		last = project != NULL ? project : "";
		in_section = ai_tui_section(self, last, TRUE, "%s (%u)", label, n);
		for (k = i; in_section && k < self->rules->len; k++)
		{
			AiApprovalRule *rule = g_ptr_array_index(self->rules, k);
			g_autofree gchar *key = g_strconcat("rule ", ai_approval_rule_get_id(rule), NULL);
			g_autofree gchar *what = ai_approval_rule_dup_description(rule);
			g_autofree gchar *when = ai_tui_ago(ai_approval_rule_get_created_at(rule));
			gboolean open;

			if (g_strcmp0(ai_approval_rule_get_project(rule), project) != 0)
				continue;
			open = ai_tui_row(self, key, ROW_RULE, g_object_ref(rule), g_object_unref, TRUE);
			ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, what);
			ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_DIM, ai_approval_rule_get_provider(rule));
			ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, when);
			if (open)
			{
				guint table = self->base.table;

				ai_tui_details(self);
				ai_tui_field(self, "Tool", AI_STYLE_TOOL_NAME, ai_approval_rule_get_tool(rule));
				ai_tui_field(self, "Exactly", AI_STYLE_CODE, ai_approval_rule_get_value(rule));
				ai_tui_field(self, "In", AI_STYLE_TOOL_TARGET, ai_approval_rule_get_cwd(rule));
				ai_tui_field(self, "Project", AI_STYLE_DIM, project);
				ai_tui_details_end(self);
				self->base.table = table;
			}
		}
		ai_tui_section_end(self);
	}
}

/* ---- acting --------------------------------------------------------------------------- */

static gpointer
take_back(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)cancellable;
	return GINT_TO_POINTER(job->text != NULL ? ai_approval_store_revoke(job->object, job->text, error)
	                                         : ai_approval_store_clear(job->object, NULL, error));
}

static void
reload(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	(void)error;
	approvals_load(page);
}

/* Taking a permission away is safe, so it is not asked about. */
static void
do_revoke(gpointer page)
{
	AiApprovalRule *rule = ai_tui_current_item(page, ROW_RULE, "a rule");
	AiTuiJob job = { 0 };

	if (rule == NULL)
		return;
	job.object = ((ApprovalsPage *)page)->store;
	job.text = ai_approval_rule_get_id(rule);
	ai_tui_act(page, "Taking it back", "Taken back: it will be asked about again", &job, take_back, NULL, reload);
}

static void
on_clear(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Taking everything back", "Nothing is allowed for good any more", job, take_back, NULL, reload);
}

static void
do_clear(gpointer page)
{
	AiTuiJob job = { 0 };

	job.object = ((ApprovalsPage *)page)->store;
	ai_tui_confirm(page, "Take back everything, in every project?\nThe rules are deleted and cannot be brought back.",
	               "Yes, take everything back", &job, on_clear);
}

static const AiTuiCommand COMMANDS[] = {
	{ "D", "take it back", do_revoke },
	{ "X", "take everything back, in every project", do_clear },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ApprovalsPage), COMMANDS, approvals_start, approvals_load, approvals_build, NULL, approvals_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_approvals, "approvals", "Remembered approvals", "approvals", KIND,
                   "TAB details  D take back  X take everything back  / filter  ? keys")
