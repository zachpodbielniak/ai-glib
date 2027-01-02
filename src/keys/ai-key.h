/*
 * ai-key.h - Keys by the names Emacs prints, and fuzzy matching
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

G_BEGIN_DECLS

/**
 * AiKeyModifiers:
 * @AI_KEY_MODIFIER_NONE: no modifier
 * @AI_KEY_MODIFIER_CTRL: Control (`C-`)
 * @AI_KEY_MODIFIER_ALT: Alt, or Meta (`M-`)
 * @AI_KEY_MODIFIER_SHIFT: Shift (`S-`; only on named keys: a character
 *   carries Shift in itself, `G`, `:`)
 * @AI_KEY_MODIFIER_SUPER: Super (`s-`)
 *
 * The modifiers a frontend saw with a key.
 *
 * Since: 0.33.0
 */
typedef enum /*< flags >*/
{
	AI_KEY_MODIFIER_NONE  = 0,
	AI_KEY_MODIFIER_CTRL  = 1 << 0,
	AI_KEY_MODIFIER_ALT   = 1 << 1,
	AI_KEY_MODIFIER_SHIFT = 1 << 2,
	AI_KEY_MODIFIER_SUPER = 1 << 3
} AiKeyModifiers;

GType
ai_key_modifiers_get_type(void);

#define AI_TYPE_KEY_MODIFIERS (ai_key_modifiers_get_type())

gchar *
ai_key_name(
	gunichar        character,
	const gchar    *named,
	AiKeyModifiers  modifiers
);

gchar *
ai_key_name_from_terminal(
	gunichar character,
	gboolean alt
);

gchar *
ai_key_sequence_normalize(const gchar *sequence);

gboolean
ai_key_sequence_is_valid(const gchar *sequence);

gboolean
ai_key_sequence_is_terminal_safe(const gchar *sequence);

gchar *
ai_key_sequence_describe(const gchar *sequence);

gboolean
ai_fuzzy_match(
	const gchar  *query,
	const gchar  *text,
	gint         *score,
	guint       **positions,
	gsize        *n_positions
);

G_END_DECLS
