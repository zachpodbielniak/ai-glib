/*
 * ai-gui-side.h - The right-hand side: panels in tabs
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Panels are the rows of gui/ai-gui-panels.c; this shows them in tabs,
 * keeps what was closed so that it can come back, and says what to save.
 */

#pragma once

#include "ai-gui-keys.h"
#include "ai-gui-panel.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_SIDE (ai_gui_side_get_type())

G_DECLARE_FINAL_TYPE(AiGuiSide, ai_gui_side, AI_GUI, SIDE, GtkWidget)

/* ::changed when a panel was opened, closed, chosen or renamed. */
GtkWidget *
ai_gui_side_new(
	AiGuiWindow *window,
	AiGuiKeys   *keys
);

/* FALSE when there is no such panel. */
gboolean
ai_gui_side_open(
	AiGuiSide   *self,
	const gchar *id,
	const gchar *argument
);

void
ai_gui_side_close(
	AiGuiSide *self,
	GtkWidget *panel
);

/* The last panel that was closed, again.  FALSE when there is none. */
gboolean
ai_gui_side_reopen(AiGuiSide *self);

void
ai_gui_side_set_panel_title(
	AiGuiSide   *self,
	GtkWidget   *panel,
	const gchar *title
);

void
ai_gui_side_set_session(
	AiGuiSide    *self,
	AiGuiSession *session
);

guint
ai_gui_side_get_n_panels(AiGuiSide *self);

/* The id of the panel in front, or NULL. */
const gchar *
ai_gui_side_get_current(AiGuiSide *self);

/* Whether @widget is in one of the panels. */
gboolean
ai_gui_side_contains(
	AiGuiSide *self,
	GtkWidget *widget
);

/* A key for the panel in front.  TRUE when it used it. */
gboolean
ai_gui_side_key(
	AiGuiSide   *self,
	const gchar *key
);

void
ai_gui_side_focus(AiGuiSide *self);

/* "id argument" a string, the one in front marked with a leading "*". */
gchar **
ai_gui_side_dup_state(AiGuiSide *self);

void
ai_gui_side_restore_state(
	AiGuiSide           *self,
	const gchar * const *state
);

/* "Not saved", the files' names, @what closing means, and @yes: the
 * response "close", or "keep". */
AdwDialog *
ai_gui_unsaved_dialog_new(
	gchar       **paths,
	const gchar  *what,
	const gchar  *yes
);

G_END_DECLS
