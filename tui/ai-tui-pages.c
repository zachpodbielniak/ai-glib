/*
 * ai-tui-pages.c - Every page ai-tui has
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-pages-list.h"

/* This table is the registration: a page is one line here. */
static const AiTuiPageClass * const PAGES[] = {
	&ai_tui_page_diff,
	&ai_tui_page_changes,
	&ai_tui_page_pr,
	&ai_tui_page_issues,
	&ai_tui_page_checkpoints,
	&ai_tui_page_worktrees,
	&ai_tui_page_agents,
	&ai_tui_page_agent,
	&ai_tui_page_fanout,
	&ai_tui_page_schedules,
	&ai_tui_page_threads,
	&ai_tui_page_loops,
	&ai_tui_page_usage,
	&ai_tui_page_context,
	&ai_tui_page_servers,
	&ai_tui_page_approvals,
	&ai_tui_page_scripts,
	&ai_tui_page_import,
	&ai_tui_page_devservers,
	&ai_tui_page_providers,
	&ai_tui_page_tools,
	&ai_tui_page_skills,
	&ai_tui_page_help,
	&ai_tui_page_files,
	NULL
};

const AiTuiPageClass *
ai_tui_page_find(const gchar *id)
{
	guint i;

	for (i = 0; PAGES[i] != NULL; i++)
		if (g_strcmp0(PAGES[i]->id, id) == 0)
			return PAGES[i];
	return NULL;
}

const AiTuiPageClass * const *
ai_tui_page_list(void)
{
	return PAGES;
}
