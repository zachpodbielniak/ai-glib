/*
 * ai-gui-panels.c - Every panel ai-gui has
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-panels.h"
#include "ai-gui-i18n.h"
#include "ai-gui-session.h"
#include "ai-gui-sidechat.h"

/* This table is the registration: a panel is one line here. */
static const AiGuiPanelClass * const PANELS[] = {
	&ai_gui_panel_diff,
	&ai_gui_panel_files,
	&ai_gui_panel_changes,
	&ai_gui_panel_pr,
	&ai_gui_panel_issues,
	&ai_gui_panel_checkpoints,
	&ai_gui_panel_worktrees,
	&ai_gui_panel_agents,
	&ai_gui_panel_agent,
	&ai_gui_panel_fanout,
	&ai_gui_panel_terminal,
	&ai_gui_panel_scripts,
	&ai_gui_panel_devservers,
	&ai_gui_panel_context,
	&ai_gui_panel_usage,
	&ai_gui_panel_loops,
	&ai_gui_panel_schedules,
	&ai_gui_panel_threads,
	&ai_gui_panel_import,
	&ai_gui_panel_mcp,
	&ai_gui_panel_approvals,
	&ai_gui_panel_providers,
	&ai_gui_panel_side,
	NULL
};

/*
 * The actions that open a panel, and where in it.  One action may have
 * several panels' worth of meaning and one panel several actions, so this
 * is a table of its own.  @argument comes before what the person typed.
 */
static const struct
{
	const gchar *action;
	const gchar *panel;
	const gchar *argument;
} OPENS[] = {
	{ "diff-turn",        "diff",        "turn" },
	{ "diff-uncommitted", "diff",        "uncommitted" },
	{ "diff-branch",      "diff",        "branch" },
	{ "diff-commits",     "diff",        "commits" },
	{ "comment-on-diff",  "diff",        "comment" },
	{ "files",            "files",       NULL },
	{ "git-commit",       "changes",     "commit" },
	{ "git-push",         "changes",     "push" },
	{ "create-pr",        "changes",     "pr" },
	{ "review-pr",        "pr",          "review" },
	{ "merge-pr",         "pr",          "merge" },
	{ "issues",           "issues",      NULL },
	{ "rewind-files",     "checkpoints", NULL },
	{ "worktrees",        "worktrees",   NULL },
	{ "worktree-clean",   "worktrees",   "clean" },
	{ "agents",           "agents",      NULL },
	{ "open-agent",       "agent",       NULL },
	{ "message-agent",    "agent",       NULL },
	{ "fan-out",          "fanout",      NULL },
	{ "terminal",         "terminal",    NULL },
	{ "project-scripts",  "scripts",     NULL },
	{ "dev-servers",      "devservers",  NULL },
	{ "usage",            "usage",       NULL },
	{ "context",          "context",     NULL },
	{ "compact",          "context",     "compact" },
	{ "resume-at-reset",  "context",     "resume" },
	{ "loops",            "loops",       "loop" },
	{ "goals",            "loops",       "goal" },
	{ "schedules",        "schedules",   NULL },
	{ "mcp-servers",      "mcp",         NULL },
	{ "threads",          "threads",     NULL },
	{ "import-sessions",  "import",      NULL },
	{ "approvals",        "approvals",   NULL },
	{ "providers",        "providers",   NULL }
};

AiMcpTools *
ai_gui_panels_get_mcp(AiGuiSession *session)
{
	AiMcpTools *tools = ai_gui_session_get_mcp(session);

	return tools != NULL ? tools : g_object_get_data(G_OBJECT(session), "ai-mcp-tools");
}

/* Classes of the panels begin with aip-, so that none of them is another
 * file's as well. */
static const gchar PANELS_CSS[] =
	".aip-panel { background: transparent; }\n"
	".aip-panel-head { padding: 4px 8px 4px 14px; min-height: 34px; }\n"
	".aip-panel-head button { min-width: 28px; min-height: 28px; padding: 2px; border-radius: 8px; }\n"
	".aip-panel-caption { font-size: 0.9em; opacity: 0.75; }\n"
	".aip-panel-filter { margin: 2px 12px 8px 12px; border-radius: 10px; }\n"
	".aip-panel-strip { margin: 0 12px 8px 12px; padding: 6px 6px 6px 12px; border-radius: 10px;"
	"  background: alpha(@error_color, 0.14); }\n"
	".aip-panel-doing { margin: 4px 12px 8px 12px; padding: 6px 6px 6px 12px; border-radius: 10px;"
	"  background: alpha(@accent_color, 0.12); }\n"
	".aip-panel-bar { padding: 8px 12px; border-top: 1px solid alpha(currentColor, 0.08); }\n"
	"button.aip-act { border-radius: 999px; padding: 3px 14px; min-height: 26px; font-weight: 600; }\n"
	"button.aip-act-danger { color: @error_color; }\n"
	"button.aip-menu-item { border-radius: 8px; padding: 6px 10px; font-weight: normal; }\n"
	".aip-key { font-family: monospace; font-size: 0.85em; opacity: 0.6; }\n"
	".aip-panel-list { background: transparent; }\n"
	".aip-panel-list > row { margin: 1px 8px; padding: 0; border-radius: 10px; }\n"
	".aip-panel-list > row:hover { background: alpha(currentColor, 0.05); }\n"
	".aip-panel-list > row:selected { background: alpha(@accent_bg_color, 0.20); color: inherit; }\n"
	".aip-row { padding: 7px 10px; }\n"
	".aip-row-marked { background: alpha(@accent_bg_color, 0.22); border-radius: 8px; box-shadow: inset 3px 0 0 @accent_bg_color; }\n"
	".aip-row-heading { padding: 14px 10px 4px 6px; }\n"
	".aip-note-line { padding: 3px 8px; font-weight: normal; font-size: 0.92em; }\n"
	".aip-row-heading .aip-row-title { font-size: 0.85em; font-weight: bold; opacity: 0.8; }\n"
	".aip-row-title.monospace { font-size: 0.93em; }\n"
	".aip-row-subtitle { font-size: 0.86em; opacity: 0.72; }\n"
	".aip-row-meta { font-size: 0.84em; opacity: 0.62; font-feature-settings: \"tnum\"; }\n"
	".aip-badge { font-size: 0.76em; font-weight: bold; padding: 1px 8px; border-radius: 999px;"
	"  background: alpha(currentColor, 0.12); }\n"
	".aip-badge.aip-tone-ok { background: alpha(@success_color, 0.17); }\n"
	".aip-badge.aip-tone-warn { background: alpha(@warning_color, 0.17); }\n"
	".aip-badge.aip-tone-bad { background: alpha(@error_color, 0.17); }\n"
	".aip-badge.aip-tone-work { background: alpha(@accent_color, 0.17); }\n"
	".aip-tone-ok { color: @success_color; }\n"
	".aip-tone-warn { color: @warning_color; }\n"
	".aip-tone-bad { color: @error_color; }\n"
	".aip-tone-work { color: @accent_color; }\n"
	".aip-tone-dim { opacity: 0.6; }\n"
	".aip-card { border-radius: 12px; }\n"
	".aip-card > * { border-top: 1px solid alpha(currentColor, 0.07); }\n"
	".aip-card > *:first-child { border-top: none; }\n"
	".aip-card-title { font-size: 0.85em; font-weight: bold; opacity: 0.8; padding: 6px 4px 0 4px; }\n"
	".aip-card-row { padding: 8px 12px; }\n"
	".aip-card-label { opacity: 0.7; }\n"
	".aip-card-text { padding: 10px 12px; }\n"
	".aip-card-text.monospace { font-size: 0.9em; }\n"
	"button.aip-card-button { border-radius: 0; padding: 8px 12px; font-weight: normal; }\n"
	"button.aip-card-button:first-child { border-radius: 12px 12px 0 0; }\n"
	"button.aip-card-button:last-child { border-radius: 0 0 12px 12px; }\n"
	"button.aip-card-button:only-child { border-radius: 12px; }\n"
	".aip-sheet { padding: 12px 14px 14px 14px; }\n"
	".aip-write textview, .aip-write textview text { background: transparent; }\n"
	".aip-write { border-radius: 12px; }\n"
	".aip-pill { border-radius: 999px; padding: 2px 6px 2px 14px; margin: 8px 12px 12px 12px;"
	"  background: alpha(currentColor, 0.07); }\n"
	".aip-pill textview, .aip-pill textview text { background: transparent; }\n"
	".aip-pill { border-radius: 22px; }\n"
	".aip-pill scrollbar slider { min-height: 6px; }\n"
	".aip-pill button { min-width: 30px; min-height: 30px; padding: 0; }\n"
	".aip-panel statuspage .icon { -gtk-icon-size: 52px; opacity: 0.55; margin-bottom: 14px; }\n"
	".aip-panel statuspage .title { font-size: 1.15em; font-weight: bold; }\n"
	".aip-panel statuspage .description { font-size: 0.95em; }\n"
	".aip-big { font-size: 1.5em; font-weight: bold; font-feature-settings: \"tnum\"; }\n"
	".aip-editor { font-family: monospace; font-size: 0.95em; }\n"
	".aip-segment { margin: 0 12px 8px 12px; }\n"
	".aip-segment toggle { padding: 3px 7px; min-height: 22px; font-size: 0.88em; }\n"
	".ai-diff { font-size: 1em; }\n"
	"textview.aip-editor, textview.aip-editor text, textview.aip-editor gutter { background: @view_bg_color; }\n"
	".aip-note { padding: 6px 12px; margin: 6px 12px; border-radius: 10px; font-size: 0.9em; background: alpha(@warning_color, 0.14); }\n"
	".aip-tree .aip-row { padding: 4px 8px; }\n"
	".aip-clear, .aip-clear text { background: transparent; }\n"
	".aip-column-marked { outline: 2px solid alpha(@accent_bg_color, 0.55); outline-offset: -2px; }\n"
	".aip-tile { border-radius: 12px; padding: 10px 14px; }\n"
	".aip-chart { padding: 12px; }\n"
	".aip-limit trough { min-height: 6px; border-radius: 3px; background: alpha(currentColor, 0.10); }\n"
	".aip-limit progress { min-height: 6px; border-radius: 3px; background: @accent_bg_color; }\n"
	".aip-limit-warn progress { background: @warning_color; }\n"
	".aip-limit-bad progress { background: @error_color; }\n"
	".aip-table { font-size: 0.95em; }\n"
	".aip-terminal { padding: 6px 2px 2px 8px; }\n"
	".aip-column { border-radius: 12px; }\n";

const gchar *
ai_gui_panels_css(void)
{
	return PANELS_CSS;
}

const AiGuiPanelClass *
ai_gui_panel_find(const gchar *id)
{
	guint i;

	for (i = 0; PANELS[i] != NULL; i++)
		if (g_strcmp0(PANELS[i]->id, id) == 0)
			return PANELS[i];
	return NULL;
}

const AiGuiPanelClass * const *
ai_gui_panel_list(void)
{
	return PANELS;
}

static void
on_open(AiActions *actions, const gchar *argument, gpointer user_data)
{
	AiGuiWindow *window = g_object_get_data(G_OBJECT(actions), "ai-gui-panels-window");
	guint i = GPOINTER_TO_UINT(user_data);
	g_autofree gchar *whole = NULL;

	if (window == NULL)
		return;
	if (OPENS[i].argument != NULL && argument != NULL && *argument != '\0')
		whole = g_strdup_printf("%s %s", OPENS[i].argument, argument);
	else if (OPENS[i].argument != NULL)
		whole = g_strdup(OPENS[i].argument);
	else if (argument != NULL && *argument != '\0')
		whole = g_strdup(argument);
	/* One that is open keeps what was typed and marked in it. */
	if (whole != NULL && ai_gui_panel_go(window, OPENS[i].panel, whole))
		ai_gui_window_open_panel(window, OPENS[i].panel, NULL);
	else
		ai_gui_window_open_panel(window, OPENS[i].panel, whole);
}

void
ai_gui_panels_register(AiGuiWindow *window)
{
	AiActions *actions = ai_gui_window_get_actions(window);
	guint i;

	/* Borrowed: the window owns the table and outlives every use of it. */
	g_object_set_data(G_OBJECT(actions), "ai-gui-panels-window", window);
	for (i = 0; i < G_N_ELEMENTS(OPENS); i++)
		ai_actions_register(actions, OPENS[i].action, NULL, NULL, on_open, GUINT_TO_POINTER(i), NULL);
}
