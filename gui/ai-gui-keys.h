/*
 * ai-gui-keys.h - Key sequences, actions and the minibuffer, in GTK
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The library decides everything (src/keys/); this gives it keys and
 * draws it.  One per window.  docs/keys.org has the keys,
 * docs/gui.org what the window does with them.
 */

#pragma once

#include <adwaita.h>
#include <ai-glib.h>

G_BEGIN_DECLS

typedef struct _AiGuiKeys AiGuiKeys;

/**
 * AiGuiKeyFilter:
 * @key: a key by its name ("j", "RET", "C-n")
 * @typing: whether a text field has the keyboard
 * @user_data: what was given with it
 *
 * Sees a key after the minibuffer's prompt and before the keymap, unless
 * a sequence is half typed.  A panel's own keys go through here.
 *
 * Returns: %TRUE when the key was used
 */
typedef gboolean (*AiGuiKeyFilter)(
	const gchar *key,
	gboolean     typing,
	gpointer     user_data
);

/**
 * ai_gui_keys_new:
 * @window: the window whose keys these are
 * @config: where `ui.keymap`, `ui.bindings` and `ui.which-key-delay` are
 *
 * Returns: (transfer full): the keys; ai_gui_keys_free() before the
 *   window's children go
 */
AiGuiKeys *
ai_gui_keys_new(
	AdwApplicationWindow *window,
	AiConfig             *config
);

void
ai_gui_keys_free(AiGuiKeys *self);

AiMinibuffer *
ai_gui_keys_get_minibuffer(AiGuiKeys *self);

AiKeymap *
ai_gui_keys_get_keymap(AiGuiKeys *self);

AiActions *
ai_gui_keys_get_actions(AiGuiKeys *self);

/**
 * ai_gui_keys_wrap:
 * @self: the keys
 * @content: (transfer floating): what the window shows
 *
 * Returns: (transfer floating): @content with the minibuffer over its
 *   bottom edge
 */
GtkWidget *
ai_gui_keys_wrap(
	AiGuiKeys *self,
	GtkWidget *content
);

void
ai_gui_keys_set_filter(
	AiGuiKeys      *self,
	AiGuiKeyFilter  filter,
	gpointer        user_data
);

/**
 * ai_gui_keys_set_normal_func:
 * @self: the keys
 * @func: gives the keyboard to the transcript
 * @user_data: for @func
 *
 * What Escape does in the doom and vim profiles when nothing else took
 * it: leave the text field for the normal state.
 */
void
ai_gui_keys_set_normal_func(
	AiGuiKeys *self,
	GFunc      func,
	gpointer   user_data
);

/**
 * ai_gui_keys_feed:
 * @self: the keys
 * @key: a key by its name
 * @typing: whether a text field has the keyboard
 *
 * One key, as if it had been typed.  Tests use it.
 *
 * Returns: whether it was used
 */
gboolean
ai_gui_keys_feed(
	AiGuiKeys   *self,
	const gchar *key,
	gboolean     typing
);

/* A GDK key as docs/keys.org writes it; NULL for a bare modifier. */
gchar *
ai_gui_keys_name(
	GtkWidget       *widget,
	guint            keyval,
	guint            keycode,
	GdkModifierType  state
);

/* Whether a text field has the keyboard now. */
gboolean
ai_gui_keys_is_typing(AiGuiKeys *self);

/* Re-reads the profile and the bindings after the settings changed. */
void
ai_gui_keys_reload(
	AiGuiKeys *self,
	AiConfig  *config
);

/**
 * ai_gui_keys_dup_hint:
 * @self: the keys
 * @text: what the control does
 * @action: (nullable): the action it runs
 *
 * Returns: (transfer full): "Find in conversation (Ctrl+F)", with the key
 *   the profile in force has
 */
gchar *
ai_gui_keys_dup_hint(
	AiGuiKeys   *self,
	const gchar *text,
	const gchar *action
);

/**
 * ai_gui_keys_bind_button:
 * @self: the keys
 * @button: a button
 * @action: an action and its argument, as M-x takes them
 * @text: what it does; the accessible name and the tooltip
 *
 * Makes @button run @action, and keeps its tooltip's key right when the
 * profile changes.
 */
void
ai_gui_keys_bind_button(
	AiGuiKeys   *self,
	GtkWidget   *button,
	const gchar *action,
	const gchar *text
);

/* A flat icon button bound as above. */
GtkWidget *
ai_gui_keys_icon_button(
	AiGuiKeys   *self,
	const gchar *icon,
	const gchar *action,
	const gchar *text
);

const gchar *
ai_gui_keys_css(void);

G_END_DECLS
