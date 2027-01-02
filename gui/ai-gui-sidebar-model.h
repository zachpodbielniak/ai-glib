/*
 * ai-gui-sidebar-model.h - The rows of the session list
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Headings and sessions in one flat list, worked out from the store: what
 * is pinned first, then a group for each project, then what was put away.
 * A group can be folded, which a list view's own sections cannot.
 *
 * No GTK: tests/test-ai-gui-shell.c links it.
 */

#pragma once

#include "ai-gui-session-store.h"

G_BEGIN_DECLS

typedef enum
{
	AI_GUI_SIDEBAR_HEADING,
	AI_GUI_SIDEBAR_SESSION
} AiGuiSidebarRowKind;

#define AI_GUI_TYPE_SIDEBAR_ROW (ai_gui_sidebar_row_get_type())
G_DECLARE_FINAL_TYPE(AiGuiSidebarRow, ai_gui_sidebar_row, AI_GUI, SIDEBAR_ROW, GObject)

AiGuiSidebarRowKind
ai_gui_sidebar_row_get_kind(AiGuiSidebarRow *self);

/* NULL for a heading. */
AiGuiSession *
ai_gui_sidebar_row_get_session(AiGuiSidebarRow *self);

/* A heading's words, its key ("pinned", "archived", or the project) and
 * how many sessions are under it. */
const gchar *
ai_gui_sidebar_row_get_title(AiGuiSidebarRow *self);

const gchar *
ai_gui_sidebar_row_get_key(AiGuiSidebarRow *self);

guint
ai_gui_sidebar_row_get_count(AiGuiSidebarRow *self);

gboolean
ai_gui_sidebar_row_get_collapsed(AiGuiSidebarRow *self);

/* Whether the key is a project's path. */
gboolean
ai_gui_sidebar_row_get_is_project(AiGuiSidebarRow *self);

#define AI_GUI_TYPE_SIDEBAR_MODEL (ai_gui_sidebar_model_get_type())
G_DECLARE_FINAL_TYPE(AiGuiSidebarModel, ai_gui_sidebar_model, AI_GUI, SIDEBAR_MODEL, GObject)

/* A #GListModel of #AiGuiSidebarRow. */
AiGuiSidebarModel *
ai_gui_sidebar_model_new(AiGuiSessionStore *store);

/* Only this project's, without a heading for it; %NULL for all. */
void
ai_gui_sidebar_model_set_project(
	AiGuiSidebarModel *self,
	const gchar       *project
);

const gchar *
ai_gui_sidebar_model_get_project(AiGuiSidebarModel *self);

/* Every word somewhere in title, project, branch, provider, model or last
 * prompt; folded and archived ones are found too. */
void
ai_gui_sidebar_model_set_search(
	AiGuiSidebarModel *self,
	const gchar       *needle
);

void
ai_gui_sidebar_model_set_show_archived(
	AiGuiSidebarModel *self,
	gboolean           show
);

gboolean
ai_gui_sidebar_model_get_show_archived(AiGuiSidebarModel *self);

void
ai_gui_sidebar_model_set_collapsed(
	AiGuiSidebarModel   *self,
	const gchar * const *keys
);

/* Folds or unfolds one; the keys that are folded now. */
gchar **
ai_gui_sidebar_model_toggle(
	AiGuiSidebarModel *self,
	const gchar       *key
);

/* Projects in the order they were dragged into; others follow. */
void
ai_gui_sidebar_model_set_project_order(
	AiGuiSidebarModel   *self,
	const gchar * const *projects
);

/* Now, and not at the next turn of the loop. */
void
ai_gui_sidebar_model_refresh(AiGuiSidebarModel *self);

/* Where @session is, or -1. */
gint
ai_gui_sidebar_model_find(
	AiGuiSidebarModel *self,
	AiGuiSession      *session
);

/**
 * ai_gui_sidebar_model_step:
 * @from: (nullable): where to start
 * @direction: 1 or -1
 *
 * Returns: (transfer none) (nullable): the session that many rows away,
 *   around the ends; headings do not count
 */
AiGuiSession *
ai_gui_sidebar_model_step(
	AiGuiSidebarModel *self,
	AiGuiSession      *from,
	gint               direction
);

/* ---- Projects, for the rail ---- */

typedef struct
{
	gchar            *path;
	gchar            *label;
	guint             n_sessions;
	guint             n_unread;
	AiGuiSessionState state;      /* the most urgent of its sessions */
} AiGuiProject;

void
ai_gui_project_free(AiGuiProject *project);

/* (transfer full): #AiGuiProject, in the order of the list; ::changed when
 * one of them is another one. Archived sessions do not count. */
GPtrArray *
ai_gui_sidebar_model_dup_projects(AiGuiSidebarModel *self);

/* One or two letters for a project's avatar: "ai-glib" is "AG". */
gchar *
ai_gui_initials(const gchar *name);

G_END_DECLS
