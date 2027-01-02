/*
 * ai-gui-settings.h - The handful of preferences that belong to the window
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Appearance is not a library concern and not a session's: it is this
 * application's, for this person, on this machine. It therefore lives
 * beside the sessions in $XDG_DATA_HOME/ai-glib/gui rather than in
 * ~/.config/ai-glib/config.yaml, which ai-glib's own config validator
 * owns and which `ai` and `ai-tui` read too. A key there would have to
 * mean something to all three.
 *
 * No GTK: tests/test-ai-gui-settings.c links this directly.
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * AiGuiSettings:
 * @theme: the palette name, as `--theme` spells it
 * @color_scheme: `system`, `light` or `dark`
 * @follow_scheme: use @light_theme and @dark_theme as the desktop (or
 *   @color_scheme) is light or dark, instead of @theme
 * @font: a Pango description without a size, or %NULL for the desktop's
 * @mono_font: the same for code
 * @font_size: in points, 0 for the desktop's
 * @zoom: percent of everything, 50 to 300
 * @compact: less room around rows and blocks
 * @motion: `system`, `reduced` or `full`
 * @opaque: no translucent surfaces and shadows
 * @width: the window's size, and the columns' (0: not yet known)
 * @panels: the panels that were open (ai_gui_side_dup_state())
 * @panes: the sessions side by side, the one in front marked with "*"
 * @collapsed: projects whose sessions are folded away
 * @project_order: projects as they were dragged
 * @recent_actions: for M-x
 * @histories: what was typed at prompts, by the prompt's name
 *
 * What the window remembers between runs.
 */
typedef struct
{
	gchar    *theme;
	gchar    *color_scheme;
	gboolean  theme_chosen;     /* not just the default */
	gboolean  follow_scheme;
	gchar    *light_theme;
	gchar    *dark_theme;
	gchar    *font;
	gchar    *mono_font;
	gint      font_size;
	gint      zoom;
	gboolean  compact;
	gchar    *motion;
	gboolean  opaque;

	gint      width;
	gint      height;
	gboolean  maximized;
	gint      sidebar_width;
	gint      side_width;
	gboolean  sidebar_hidden;
	gboolean  side_shown;
	gboolean  show_archived;
	gboolean  keep_process;     /* a wrapped CLI stays between turns */
	gboolean  semantic_colours; /* code in an answer, by a language server */
	gboolean  suggest_prompts;  /* after a turn; a request each time */
	gchar    *voice_input;      /* a device's name, or NULL for the usual one */
	gchar    *voice_output;
	gboolean  set_up;           /* the welcome page was finished or skipped */
	gchar   **panels;
	gchar   **panes;
	gchar   **collapsed;
	gchar   **project_order;
	gchar   **recent_actions;
	GHashTable *histories;      /* gchar* to GList of gchar* */
} AiGuiSettings;

/* The theme for a light or a dark desktop. */
const gchar *
ai_gui_settings_get_theme_for(
	const AiGuiSettings *self,
	gboolean             dark
);

/* The next of 50, 67, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300;
 * @direction 0 is 100. */
gint
ai_gui_settings_step_zoom(
	gint zoom,
	gint direction
);

/**
 * ai_gui_settings_default_directory:
 *
 * Returns: (transfer full): where settings live when nobody says otherwise
 */
gchar *
ai_gui_settings_default_directory(void);

/**
 * ai_gui_settings_load:
 * @directory: (nullable): where to read from, or %NULL for the default
 *
 * Reads the saved preferences.
 *
 * A file that will not parse, or a value that is not one of the ones
 * this build knows, costs itself and nothing else: the field falls back
 * to its default and the rest of the file is still used. A window that
 * refused to start because somebody hand-edited one line would be worse
 * than a window that starts in the default theme.
 *
 * Returns: (transfer full): never %NULL
 */
AiGuiSettings *
ai_gui_settings_load(const gchar *directory);

/**
 * ai_gui_settings_save:
 * @self: the settings
 * @directory: (nullable): where to write, or %NULL for the default
 * @error: (out) (optional): where a write failure goes
 *
 * Returns: %TRUE on success
 */
gboolean
ai_gui_settings_save(
	AiGuiSettings  *self,
	const gchar    *directory,
	GError        **error
);

void
ai_gui_settings_set_theme(
	AiGuiSettings *self,
	const gchar   *theme
);

void
ai_gui_settings_set_color_scheme(
	AiGuiSettings *self,
	const gchar   *color_scheme
);

/* The JSON ai_gui_settings_save() writes, for a worker to write. */
gchar *
ai_gui_settings_to_data(AiGuiSettings *self);

gchar *
ai_gui_settings_dup_path(const gchar *directory);

void
ai_gui_settings_free(AiGuiSettings *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiGuiSettings, ai_gui_settings_free)

G_END_DECLS
