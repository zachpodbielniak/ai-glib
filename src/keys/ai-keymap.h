/*
 * ai-keymap.h - Key sequences, profiles, which-key
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

#include "core/ai-config.h"

G_BEGIN_DECLS

/**
 * AiKeymapProfile:
 * @AI_KEYMAP_PROFILE_NONE: no editor style: no modes and no leader, only
 *   an application's usual shortcuts; the default
 * @AI_KEYMAP_PROFILE_DOOM: Doom Emacs: vim navigation out of the
 *   composer, Emacs chords (C-x, C-c, M-x) everywhere, a SPC leader
 * @AI_KEYMAP_PROFILE_EMACS: GNU Emacs: the chords, no modes
 * @AI_KEYMAP_PROFILE_VIM: vim navigation, a g leader and `:`, no chords
 *
 * A complete style of keys (`ui.keymap`). Append-only.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_KEYMAP_PROFILE_NONE,
	AI_KEYMAP_PROFILE_DOOM,
	AI_KEYMAP_PROFILE_EMACS,
	AI_KEYMAP_PROFILE_VIM
} AiKeymapProfile;

GType
ai_keymap_profile_get_type(void);

#define AI_TYPE_KEYMAP_PROFILE (ai_keymap_profile_get_type())

/**
 * AiKeymapFrontend:
 * @AI_KEYMAP_FRONTEND_DESKTOP: a window: every key can be told apart
 * @AI_KEYMAP_FRONTEND_TERMINAL: a terminal: built-in keys it cannot send
 *   (ai_key_sequence_is_terminal_safe()) are left out, so no list offers
 *   one that does nothing
 *
 * Where the keys are typed.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_KEYMAP_FRONTEND_DESKTOP,
	AI_KEYMAP_FRONTEND_TERMINAL
} AiKeymapFrontend;

GType
ai_keymap_frontend_get_type(void);

#define AI_TYPE_KEYMAP_FRONTEND (ai_keymap_frontend_get_type())

/**
 * AiKeymapState:
 * @AI_KEYMAP_STATE_GLOBAL: always, also while typing in the composer
 * @AI_KEYMAP_STATE_NORMAL: only when not typing (doom and vim's normal
 *   state: the composer does not have the keyboard)
 *
 * When a binding's keys work.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_KEYMAP_STATE_GLOBAL,
	AI_KEYMAP_STATE_NORMAL
} AiKeymapState;

GType
ai_keymap_state_get_type(void);

#define AI_TYPE_KEYMAP_STATE (ai_keymap_state_get_type())

/**
 * AiKeyResult:
 * @AI_KEY_RESULT_PASS: not the keymap's: the frontend handles the key
 * @AI_KEY_RESULT_PENDING: the key started or continued a sequence; wait
 *   for the next (ai_keymap_get_pending(), ai_keymap_dup_continuations())
 * @AI_KEY_RESULT_ACTION: a sequence completed: run its action
 * @AI_KEY_RESULT_UNDEFINED: a half-typed sequence ended with a key that
 *   continues nothing ("C-x C-z is undefined"); nothing runs
 * @AI_KEY_RESULT_QUIT: C-g or ESC cancelled a half-typed sequence
 *
 * What ai_keymap_feed() made of a key.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_KEY_RESULT_PASS,
	AI_KEY_RESULT_PENDING,
	AI_KEY_RESULT_ACTION,
	AI_KEY_RESULT_UNDEFINED,
	AI_KEY_RESULT_QUIT
} AiKeyResult;

GType
ai_key_result_get_type(void);

#define AI_TYPE_KEY_RESULT (ai_key_result_get_type())

/**
 * AiPickerMove:
 * @AI_PICKER_MOVE_PASS: not the picker's: the frontend handles the key
 *   (it types, while the search has the keyboard)
 * @AI_PICKER_MOVE_PENDING: taken; the next key completes it (g of g g)
 * @AI_PICKER_MOVE_LEFT: the item before
 * @AI_PICKER_MOVE_RIGHT: the item after
 * @AI_PICKER_MOVE_UP: a row up
 * @AI_PICKER_MOVE_DOWN: a row down
 * @AI_PICKER_MOVE_HALF_PAGE_UP: half a page up
 * @AI_PICKER_MOVE_HALF_PAGE_DOWN: half a page down
 * @AI_PICKER_MOVE_PAGE_UP: a page up
 * @AI_PICKER_MOVE_PAGE_DOWN: a page down
 * @AI_PICKER_MOVE_FIRST: the first item
 * @AI_PICKER_MOVE_LAST: the last item
 * @AI_PICKER_MOVE_CHOOSE: take the selected item
 * @AI_PICKER_MOVE_SEARCH: the search gets the keyboard
 * @AI_PICKER_MOVE_BROWSE: the search gives it back, its text kept
 * @AI_PICKER_MOVE_CLOSE: close the picker, nothing chosen
 *
 * What a key does in a list or grid of the frontend's own (the dashboard,
 * a file tree, a diff's file list): ai_keymap_feed_picker(). Append-only.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_PICKER_MOVE_PASS,
	AI_PICKER_MOVE_PENDING,
	AI_PICKER_MOVE_LEFT,
	AI_PICKER_MOVE_RIGHT,
	AI_PICKER_MOVE_UP,
	AI_PICKER_MOVE_DOWN,
	AI_PICKER_MOVE_HALF_PAGE_UP,
	AI_PICKER_MOVE_HALF_PAGE_DOWN,
	AI_PICKER_MOVE_PAGE_UP,
	AI_PICKER_MOVE_PAGE_DOWN,
	AI_PICKER_MOVE_FIRST,
	AI_PICKER_MOVE_LAST,
	AI_PICKER_MOVE_CHOOSE,
	AI_PICKER_MOVE_SEARCH,
	AI_PICKER_MOVE_BROWSE,
	AI_PICKER_MOVE_CLOSE
} AiPickerMove;

GType
ai_picker_move_get_type(void);

#define AI_TYPE_PICKER_MOVE (ai_picker_move_get_type())

/**
 * AiKeyHint:
 *
 * One key that may follow a half-typed sequence (the which-key list), or
 * one binding (ai_keymap_list_bindings()).
 *
 * Since: 0.32.0
 */
typedef struct _AiKeyHint AiKeyHint;

GType
ai_key_hint_get_type(void);

#define AI_TYPE_KEY_HINT (ai_key_hint_get_type())

AiKeyHint *
ai_key_hint_new(
	const gchar *key,
	const gchar *action,
	const gchar *description,
	gboolean     is_prefix
);

AiKeyHint *
ai_key_hint_copy(const AiKeyHint *self);

void
ai_key_hint_free(AiKeyHint *self);

const gchar *
ai_key_hint_get_key(const AiKeyHint *self);

const gchar *
ai_key_hint_get_action(const AiKeyHint *self);

const gchar *
ai_key_hint_get_description(const AiKeyHint *self);

gboolean
ai_key_hint_get_is_prefix(const AiKeyHint *self);

AiKeymapState
ai_key_hint_get_state(const AiKeyHint *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiKeyHint, ai_key_hint_free)

#define AI_TYPE_KEYMAP (ai_keymap_get_type())
G_DECLARE_FINAL_TYPE(AiKeymap, ai_keymap, AI, KEYMAP, GObject)

AiKeymap *
ai_keymap_new(
	AiKeymapProfile  profile,
	AiKeymapFrontend frontend
);

AiKeymap *
ai_keymap_new_from_config(
	AiConfig         *config,
	const gchar      *app,
	AiKeymapFrontend  frontend
);

AiKeymapProfile
ai_keymap_profile_from_string(const gchar *value);

const gchar *
ai_keymap_profile_to_string(AiKeymapProfile profile);

gboolean
ai_keymap_profile_is_modal(AiKeymapProfile profile);

gboolean
ai_keymap_is_modal(AiKeymap *self);

AiKeymapProfile
ai_keymap_get_profile(AiKeymap *self);

void
ai_keymap_set_profile(
	AiKeymap        *self,
	AiKeymapProfile  profile
);

AiKeymapFrontend
ai_keymap_get_frontend(AiKeymap *self);

gboolean
ai_keymap_bind(
	AiKeymap       *self,
	AiKeymapState   state,
	const gchar    *sequence,
	const gchar    *action,
	GError        **error
);

gboolean
ai_keymap_bind_from_string(
	AiKeymap     *self,
	const gchar  *line,
	GError      **error
);

GList *
ai_keymap_set_user_bindings(
	AiKeymap            *self,
	const gchar * const *lines
);

gboolean
ai_keymap_binding_is_valid(
	const gchar  *line,
	GError      **error
);

void
ai_keymap_set_prefix_label(
	AiKeymap    *self,
	const gchar *prefix,
	const gchar *text
);

const gchar *
ai_keymap_lookup(
	AiKeymap      *self,
	AiKeymapState  state,
	const gchar   *sequence
);

AiKeyResult
ai_keymap_feed(
	AiKeymap     *self,
	const gchar  *key,
	gboolean      typing,
	gchar       **action
);

const gchar *
ai_keymap_get_pending(AiKeymap *self);

void
ai_keymap_reset(AiKeymap *self);

GList *
ai_keymap_dup_continuations(
	AiKeymap *self,
	gboolean  typing
);

GList *
ai_keymap_list_bindings(AiKeymap *self);

GList *
ai_keymap_dup_conflicts(AiKeymap *self);

gchar *
ai_keymap_dup_shown(
	AiKeymap    *self,
	const gchar *sequence
);

gchar *
ai_keymap_where_is(
	AiKeymap    *self,
	const gchar *action
);

gchar **
ai_keymap_dup_keys(
	AiKeymap    *self,
	const gchar *action
);

AiPickerMove
ai_keymap_feed_picker(
	AiKeymap    *self,
	const gchar *key,
	gboolean     typing
);

GList *
ai_keymap_dup_picker_hints(
	AiKeymap *self,
	gboolean  typing
);

G_END_DECLS
