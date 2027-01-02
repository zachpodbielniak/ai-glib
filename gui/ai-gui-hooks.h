/*
 * ai-gui-hooks.h - What a file of gui/ may offer the window
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every function here is weak: the window calls the ones that were
 * linked in, so a new file needs no edit in the window, the style or the
 * Makefile.  Define yours with exactly the name below (without "weak")
 * and it is found.
 *
 *   ai_gui_FILE_css()      the file's stylesheet, loaded after the
 *                          window's own.  Colours by name only
 *                          (@accent_color, @card_bg_color, ...), so that
 *                          it follows every theme.
 *   ai_gui_FILE_register() called once per window, when its actions
 *                          exist: register the handlers of the actions
 *                          the file carries out.  Which conversation an
 *                          action is about is asked when it runs:
 *                          ai_gui_window_get_chat(), _get_composer().
 */

#pragma once

#include <ai-glib.h>

#include "ai-gui.h"

G_BEGIN_DECLS

typedef const gchar *(*AiGuiCssFunc)     (void);
typedef void         (*AiGuiRegisterFunc)(AiGuiWindow *window);

#define AI_GUI_HOOK(file) \
	const gchar *ai_gui_##file##_css(void) __attribute__((weak)); \
	void ai_gui_##file##_register(AiGuiWindow *window) __attribute__((weak));

/* One line per file that may have hooks: the one list they are read from. */
#define AI_GUI_HOOK_FILES(X) \
	X(rail) X(sidebar) X(dashboard) X(prefs) X(setup) \
	X(chat) X(block_row) X(composer) X(content) X(preview) X(approval) \
	X(queue) X(markdown) X(interaction) X(voice) X(annotate) \
	X(panels) X(panel_diff) X(panel_files) X(panel_file) X(panel_git) \
	X(panel_agent) X(panel_agents) X(panel_usage) X(panel_context) \
	X(panel_terminal) X(panel_mcp) X(panel_tasks) X(panel_loops) \
	X(panel_schedules) X(panel_issues) X(panel_worktrees) X(panel_servers) \
	X(panel_plan) X(panel_browser) X(panel_app) \
	X(quota) X(agents) X(loops)

AI_GUI_HOOK_FILES(AI_GUI_HOOK)

/*
 * The conversation's seam, gui/ai-gui-conversation.h and
 * gui/ai-gui-waiting.h, for a window built without them. Declared here
 * with plain pointers, since those headers name types of their own; do not
 * include both in one file.
 */
#ifndef AI_GUI_CONVERSATION_SEAM
#define AI_GUI_CONVERSATION_SEAM
typedef gboolean (*AiGuiWhichFunc)(gpointer *chat, gpointer *composer, gpointer user_data);

void ai_gui_conversation_register_actions(AiActions *actions, AiGuiWhichFunc which,
	gpointer user_data) __attribute__((weak));
gchar *ai_gui_conversation_dup_refusal(const gchar *name, gpointer chat, gpointer composer) __attribute__((weak));
void ai_gui_conversation_attach(AiActions *actions, gpointer chat, gpointer composer) __attribute__((weak));
gboolean ai_gui_conversation_quit(gpointer chat, gpointer composer) __attribute__((weak));
const gchar *ai_gui_conversation_css(void) __attribute__((weak));
/* gui/ai-gui-panel-files.c: paths of files typed in and not saved, in the
 * panels below a widget, and for a window those of closed panels too. */
gchar **ai_gui_files_dup_unsaved(GtkWidget *below) __attribute__((weak));
/* gui/ai-gui-interaction.h, likewise: the cards of one conversation. */
GtkWidget *ai_gui_interaction_dock_new(gpointer waiting) __attribute__((weak));
void ai_gui_interaction_dock_set_owner(gpointer dock, GObject *owner) __attribute__((weak));
#endif

G_END_DECLS
