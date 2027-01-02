/*
 * ai-gui.h - Shared declarations for ai-gui, the GTK4 desktop client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * ai-gui is to the desktop what `ai-tui` is to the terminal: a frontend
 * over AiConversation and the view layer, holding no opinion about what a
 * tool is or how a turn is structured.  Everything about what a
 * conversation *means* stays in src/view/ and src/harness/; what lives
 * here is turning an #AiStyleTag into a Pango attribute, putting widgets
 * on a screen, and reading input.
 *
 * The widgets are built in C rather than from .ui files, for the reason
 * clawtilla's client gives: a compiler catches a mistake in this file,
 * where a typo in a .ui file becomes a runtime warning somebody has to be
 * watching for.
 */

#pragma once

#include <adwaita.h>
#include <gtk/gtk.h>

#include <ai-glib.h>

#include "ai-gui-util.h"

G_BEGIN_DECLS

#define AI_GUI_APP_ID "org.copyleft.AiGlib.Gui"


/* ---- Window ---- */

#define AI_GUI_TYPE_WINDOW (ai_gui_window_get_type())

G_DECLARE_FINAL_TYPE(AiGuiWindow, ai_gui_window, AI_GUI, WINDOW,
                     AdwApplicationWindow)

struct _AiGuiHub;

/* The main window. What it shows comes when ai_gui_hub_start() has read
 * the sessions. */
AiGuiWindow *
ai_gui_window_new(
	AdwApplication   *app,
	struct _AiGuiHub *hub
);

struct _AiGuiHub *
ai_gui_window_get_hub(AiGuiWindow *self);

void
ai_gui_window_toast(
	AiGuiWindow *self,
	const gchar *format,
	...
) G_GNUC_PRINTF(2, 3);

/**
 * ai_gui_window_show_dashboard:
 * @self: a window
 * @show: whether to show the dashboard instead of the conversation
 *
 * The conversation keeps running behind it, draft and all: this swaps
 * which page is visible and nothing else.
 */
void
ai_gui_window_show_dashboard(
	AiGuiWindow *self,
	gboolean     show
);

gboolean
ai_gui_window_get_dashboard(AiGuiWindow *self);

/**
 * ai_gui_window_open_project:
 * @self: a window
 * @directory: an existing directory
 *
 * Selects an existing conversation for the directory, or starts one there.
 *
 * ai-tui opens a tmux window because it is a terminal program; a session
 * in this window is the desktop equivalent, and it keeps every open
 * conversation one click apart instead of scattered across panes.
 */
void
ai_gui_window_open_project(
	AiGuiWindow *self,
	const gchar *directory
);

/**
 * ai_gui_window_refresh_links:
 * @self: a window
 *
 * Re-reads the current session's linked work into the header button.
 */
void
ai_gui_window_refresh_links(AiGuiWindow *self);

/**
 * ai_gui_window_attach_files:
 * @self: a window
 * @paths: (nullable) (array zero-terminated=1): files to attach
 *
 * Puts files into the composer as though they had been dropped on it.
 *
 * An image becomes an attachment and anything else an `@mention`, the
 * same split a drag makes, so `--attach` and the paperclip cannot
 * disagree about what a file is.
 */
void
ai_gui_window_attach_files(
	AiGuiWindow        *self,
	const gchar *const *paths
);

/**
 * ai_gui_window_set_theme:
 * @self: a window
 * @name: a palette name, as `--theme` spells it
 *
 * Applies a palette and remembers it for the next run.
 *
 * Only a choice made *in* the application is remembered. A `--theme` on
 * the command line is for that run: writing it back would make a one-off
 * look at nord the new permanent setting.
 */
void
ai_gui_window_set_theme(
	AiGuiWindow *self,
	const gchar *name
);

/**
 * ai_gui_window_set_color_scheme:
 * @self: a window
 * @name: `system`, `light` or `dark`
 */
void
ai_gui_window_set_color_scheme(
	AiGuiWindow *self,
	const gchar *name
);

/**
 * ai_gui_window_export:
 * @self: a window
 * @arguments: (nullable): `[text|markdown|org] [path]`, as `/export` takes
 *
 * With a path, writes it; without one, opens the file chooser.
 */
void
ai_gui_window_export(
	AiGuiWindow *self,
	const gchar *arguments
);

/**
 * ai_gui_request_restart:
 * @path: the ai-gui binary to become once the application has quit
 *
 * Replace this process with @path after the last window closes.
 */
void
ai_gui_request_restart(const gchar *path);

/**
 * ai_gui_window_update:
 * @self: a window
 * @arguments: (nullable): `status`, or nothing to run the update
 *
 * `/update`: check, or build and install. Refused while any session in
 * the window has a turn running.
 */
void
ai_gui_window_update(
	AiGuiWindow *self,
	const gchar *arguments
);

/* Completed by G_DECLARE_FINAL_TYPE in ai-gui-session.h. */
typedef struct _AiGuiSession AiGuiSession;

/**
 * ai_gui_window_run_decision:
 * @self: a window
 * @session: the session whose transcript receives the result
 * @arguments: (nullable): the text after `/decide`
 *
 * Parses @arguments with the same options as `ai decide` and runs one
 * decision. The chat provider is left alone. Help and errors are status
 * lines. A result is a transcript note, not a message sent to the model.
 */
void
ai_gui_window_run_decision(
	AiGuiWindow  *self,
	AiGuiSession *session,
	const gchar  *arguments
);

/**
 * ai_gui_window_cancel_decision:
 * @self: a window
 *
 * Cancels a decision in flight and drops a late result.
 */
void
ai_gui_window_cancel_decision(AiGuiWindow *self);

/* One conversation in a window of its own. */
AiGuiWindow *
ai_gui_window_new_for_session(
	AiGuiWindow  *main,
	AiGuiSession *session
);

/**
 * ai_gui_window_start_draft:
 * @self: a window
 * @directory: (nullable): an existing directory, or %NULL for the current
 * @provider: (nullable): a provider's name
 * @model: (nullable): a model
 * @draft: (nullable): what to put in the composer
 * @note: (nullable): a line over it that stays until it is dismissed
 *
 * A new conversation with something in the composer. Nothing is sent and
 * no permission is changed: links, panels (an issue, a pull request) and
 * files handed to ai-gui come through here.
 */
void
ai_gui_window_start_draft(
	AiGuiWindow *self,
	const gchar *directory,
	const gchar *provider,
	const gchar *model,
	const gchar *draft,
	const gchar *note
);

/* FALSE for one that shows a single conversation. */
gboolean
ai_gui_window_get_is_main(AiGuiWindow *self);

/* Closes it, and the others with it, without asking about unsaved files. */
void
ai_gui_window_leave(AiGuiWindow *self);

/* An ai-glib:// link (gui/ai-gui-uri.h): a draft, and where it is from. */
void
ai_gui_window_open_uri(
	AiGuiWindow *self,
	const gchar *uri
);

/**
 * ai_gui_window_get_chat:
 * @self: a window
 *
 * With several conversations side by side, the one that has the keyboard
 * or had it last. Ask when it is needed: it changes.
 *
 * Returns: (transfer none): the #AiGuiChatView
 */
GtkWidget *
ai_gui_window_get_chat(AiGuiWindow *self);

/* The #AiGuiComposer below that transcript. */
GtkWidget *
ai_gui_window_get_composer(AiGuiWindow *self);

/* The keys of the window: gui/ai-gui-keys.h. */
struct _AiGuiKeys;

struct _AiGuiKeys *
ai_gui_window_get_keys(AiGuiWindow *self);

G_END_DECLS
