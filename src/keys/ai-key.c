/*
 * ai-key.c - Keys by the names Emacs prints, and fuzzy matching
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib. Ported from lattice's lattice-key.c
 * (same author, same licence).
 *
 * The keymap and the minibuffer work on keys by name, so neither depends
 * on a toolkit:
 *
 *   - modifiers as prefixes in the order C- (Ctrl), M- (Alt), S- (Shift),
 *     s- (Super): "C-x", "M-x", "C-M-f";
 *   - a character carries Shift in itself: "G" is Shift+g, "C-P" is
 *     Ctrl+Shift+p, ":" is the colon whatever it took to type it;
 *   - keys that type nothing have names: "SPC", "TAB", "RET", "ESC",
 *     "DEL" (Backspace), "Delete", "Left", "Page_Down", "F5"; only those
 *     take "S-" ("S-TAB").
 *
 * Fuzzy matching is orderless, as fzf with Emacs's orderless style: the
 * query is split on spaces into terms, and the text matches when each
 * term's characters occur in it in order, ignoring case, terms in any
 * order. A character at the start of a word or right after the previous
 * match scores more, and every character skipped costs a little.
 */

#include "config.h"

#include "keys/ai-key.h"

#include <string.h>

#define SCORE_MATCH        (16)
#define SCORE_WORD_START   (12)
#define SCORE_CONSECUTIVE  (10)
#define SCORE_FIRST_CHAR   (8)
#define PENALTY_GAP        (1)
#define MAX_FUZZY_CHARS    (1024)

#define MAX_SEQUENCE_KEYS  (8)
#define MAX_SEQUENCE_BYTES (256)
#define MAX_KEY_BYTES      (32)

GType
ai_key_modifiers_get_type(void)
{
	static gsize type_id = 0;
	static const GFlagsValue values[] = {
		{ AI_KEY_MODIFIER_NONE, "AI_KEY_MODIFIER_NONE", "none" },
		{ AI_KEY_MODIFIER_CTRL, "AI_KEY_MODIFIER_CTRL", "ctrl" },
		{ AI_KEY_MODIFIER_ALT, "AI_KEY_MODIFIER_ALT", "alt" },
		{ AI_KEY_MODIFIER_SHIFT, "AI_KEY_MODIFIER_SHIFT", "shift" },
		{ AI_KEY_MODIFIER_SUPER, "AI_KEY_MODIFIER_SUPER", "super" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
	{
		GType type = g_flags_register_static(g_intern_static_string("AiKeyModifiers"), values);

		g_once_init_leave(&type_id, type);
	}
	return type_id;
}

/* A toolkit's name for a key that types nothing, as Emacs spells it. */
static const gchar *
canonical_named(const gchar *named)
{
	static const struct
	{
		const gchar *from;
		const gchar *to;
	} names[] = {
		{ "space", "SPC" }, { "Space", "SPC" }, { "KP_Space", "SPC" },
		{ "Return", "RET" }, { "KP_Enter", "RET" }, { "Enter", "RET" }, { "ISO_Enter", "RET" },
		{ "Tab", "TAB" }, { "ISO_Left_Tab", "TAB" }, { "KP_Tab", "TAB" },
		{ "Escape", "ESC" }, { "Esc", "ESC" },
		{ "BackSpace", "DEL" }, { "Backspace", "DEL" },
		{ "Prior", "Page_Up" }, { "Next", "Page_Down" },
		{ "KP_Prior", "Page_Up" }, { "KP_Next", "Page_Down" },
		{ "KP_Page_Up", "Page_Up" }, { "KP_Page_Down", "Page_Down" },
		{ "KP_Up", "Up" }, { "KP_Down", "Down" }, { "KP_Left", "Left" }, { "KP_Right", "Right" },
		{ "KP_Home", "Home" }, { "KP_End", "End" }, { "KP_Delete", "Delete" }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		if (strcmp(named, names[i].from) == 0)
			return names[i].to;
	}
	return named;
}

/* Whether @named is a modifier held on its own, which names no key. */
static gboolean
is_bare_modifier(const gchar *named)
{
	static const gchar *const prefixes[] = {
		"Shift_", "Control_", "Alt_", "Meta_", "Super_", "Hyper_", "ISO_Level", "ISO_Group"
	};
	static const gchar *const names[] = {
		"Caps_Lock", "Num_Lock", "Scroll_Lock", "Mode_switch", "Multi_key", "VoidSymbol"
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(prefixes); i++)
	{
		if (g_str_has_prefix(named, prefixes[i]))
			return TRUE;
	}
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		if (strcmp(named, names[i]) == 0)
			return TRUE;
	}
	/* a dead key starts a character; it is not one */
	return g_str_has_prefix(named, "dead_");
}

/**
 * ai_key_name:
 * @character: the character the key typed (Shift applied, Ctrl not:
 *   'x' for Ctrl+x, 'P' for Ctrl+Shift+p), or 0
 * @named: (nullable): the key's name when it types no character
 *   ("Return", "Escape", "Left", "F5"; GDK's spelling, or the canonical
 *   one), or %NULL
 * @modifiers: the modifiers held
 *
 * The key's canonical name ("C-x", "M-RET", "SPC", "G", "S-TAB"), which
 * is what ai_keymap_feed(), ai_minibuffer_handle_key() and
 * ai_actions_handle_key() take. Shift is dropped from a character (it is
 * in the character) and kept on a named key.
 *
 * In GTK: `ai_key_name(gdk_keyval_to_unicode(keyval),
 * gdk_keyval_name(keyval), modifiers)`.
 *
 * Returns: (transfer full) (nullable): the name, or %NULL for a key that
 *   names nothing (a bare modifier, no character and no name)
 *
 * Since: 0.33.0
 */
gchar *
ai_key_name(
	gunichar        character,
	const gchar    *named,
	AiKeyModifiers  modifiers
){
	GString *out;
	gboolean is_named;
	gchar utf8[8];
	const gchar *base;

	if (character == ' ')
	{
		named = "SPC";
		character = 0;
	}
	if (character != 0 && g_unichar_isgraph(character))
	{
		gint n = g_unichar_to_utf8(character, utf8);

		utf8[n] = '\0';
		base = utf8;
		is_named = FALSE;
	}
	else if (named != NULL && *named != '\0')
	{
		if (is_bare_modifier(named))
			return NULL;
		base = canonical_named(named);
		/* a one-character name types that character */
		is_named = g_utf8_strlen(base, -1) > 1;
	}
	else
		return NULL;

	out = g_string_new(NULL);
	if (modifiers & AI_KEY_MODIFIER_CTRL)
		g_string_append(out, "C-");
	if (modifiers & AI_KEY_MODIFIER_ALT)
		g_string_append(out, "M-");
	if ((modifiers & AI_KEY_MODIFIER_SHIFT) && is_named)
		g_string_append(out, "S-");
	if (modifiers & AI_KEY_MODIFIER_SUPER)
		g_string_append(out, "s-");
	g_string_append(out, base);
	return g_string_free(out, FALSE);
}

/**
 * ai_key_name_from_terminal:
 * @character: what the terminal sent: a control byte or a character
 * @alt: whether ESC came right before it
 *
 * ai_key_name() for a terminal, where Ctrl+x arrives as the byte 24:
 * control bytes become their keys, 9 is "TAB", 13 "RET", 27 "ESC", 127
 * "DEL" and 0 "C-SPC". Byte 10 is "C-j": that needs ncurses' nonl(),
 * otherwise Enter arrives as 10 too. Byte 8 is "C-h"; a terminal whose
 * Backspace sends 8 has terminfo say so (KEY_BACKSPACE), and the caller
 * names that one "DEL" itself. Keys ncurses decodes (arrows, F5) go
 * through ai_key_name() by name.
 *
 * Returns: (transfer full) (nullable): the name
 *
 * Since: 0.33.0
 */
gchar *
ai_key_name_from_terminal(
	gunichar character,
	gboolean alt
){
	AiKeyModifiers modifiers = alt ? AI_KEY_MODIFIER_ALT : AI_KEY_MODIFIER_NONE;

	switch (character)
	{
		case 0:
			return ai_key_name(0, "SPC", modifiers | AI_KEY_MODIFIER_CTRL);
		case 9:
			return ai_key_name(0, "TAB", modifiers);
		case 13:
			return ai_key_name(0, "RET", modifiers);
		case 27:
			return ai_key_name(0, "ESC", modifiers);
		case 127:
			return ai_key_name(0, "DEL", modifiers);
		default:
			break;
	}
	/* 1 to 26 are the letters, 28 to 31 the characters after Z */
	if (character < 27)
		return ai_key_name('a' + character - 1, NULL, modifiers | AI_KEY_MODIFIER_CTRL);
	if (character < 32)
		return ai_key_name('@' + character, NULL, modifiers | AI_KEY_MODIFIER_CTRL);
	return ai_key_name(character, NULL, modifiers);
}

/*
 * One key as people write it, as ai_key_name() would print it: modifiers
 * in any order, "C-S-p" for "C-P", "Return" for "RET", "<f5>" for "F5".
 * NULL when it is not a key.
 */
static gchar *
normalize_key(const gchar *key)
{
	g_autofree gchar *bare = NULL;
	AiKeyModifiers modifiers = AI_KEY_MODIFIER_NONE;
	const gchar *p = key;
	const gchar *c;
	gunichar character;
	gsize len;

	if (strlen(key) > MAX_KEY_BYTES || !g_utf8_validate(key, -1, NULL))
		return NULL;
	/* "C--" is Ctrl and the minus: a prefix needs something after it */
	while (p[0] != '\0' && p[1] == '-' && p[2] != '\0')
	{
		AiKeyModifiers one;

		switch (p[0])
		{
			case 'C': one = AI_KEY_MODIFIER_CTRL; break;
			case 'M': one = AI_KEY_MODIFIER_ALT; break;
			case 'S': one = AI_KEY_MODIFIER_SHIFT; break;
			case 's': one = AI_KEY_MODIFIER_SUPER; break;
			default: return NULL;
		}
		/* C-C-x is a slip, not a key */
		if (modifiers & one)
			return NULL;
		modifiers |= one;
		p += 2;
	}
	if (*p == '\0')
		return NULL;
	if (g_utf8_strlen(p, -1) == 1)
	{
		character = g_utf8_get_char(p);
		if (!g_unichar_isgraph(character))
			return NULL;
		if (modifiers & AI_KEY_MODIFIER_SHIFT)
			character = g_unichar_toupper(character);
		/* NUL is both C-@ and C-SPC in a terminal: one name */
		if (character == '@' && (modifiers & AI_KEY_MODIFIER_CTRL))
			return ai_key_name(0, "SPC", modifiers & ~AI_KEY_MODIFIER_SHIFT);
		return ai_key_name(character, NULL, modifiers);
	}
	/* Emacs's <f5> */
	len = strlen(p);
	bare = (p[0] == '<' && p[len - 1] == '>') ? g_strndup(p + 1, len - 2) : g_strdup(p);
	if (bare[0] == 'f' && g_ascii_isdigit(bare[1]))
		bare[0] = 'F';
	if (*bare == '\0' || is_bare_modifier(bare))
		return NULL;
	for (c = bare; *c != '\0'; c++)
	{
		if (!g_ascii_isalnum(*c) && *c != '_')
			return NULL;
	}
	return ai_key_name(0, bare, modifiers);
}

/**
 * ai_key_sequence_normalize:
 * @sequence: (nullable): keys separated by spaces, as people write them
 *
 * The same keys as ai_key_name() names them: "C-S-p" becomes "C-P",
 * "M-C-f" becomes "C-M-f", "C-x Return" becomes "C-x RET" and "<f5>"
 * becomes "F5". Extra spaces go.
 *
 * Returns: (transfer full) (nullable): the sequence, or %NULL when it is
 *   not one to eight keys
 *
 * Since: 0.33.0
 */
gchar *
ai_key_sequence_normalize(const gchar *sequence)
{
	g_auto(GStrv) keys = NULL;
	g_autoptr(GString) out = NULL;
	guint n = 0;
	guint i;

	if (sequence == NULL || strlen(sequence) > MAX_SEQUENCE_BYTES)
		return NULL;
	keys = g_strsplit(sequence, " ", -1);
	out = g_string_new(NULL);
	for (i = 0; keys[i] != NULL; i++)
	{
		g_autofree gchar *key = NULL;

		if (*keys[i] == '\0')
			continue;
		key = normalize_key(keys[i]);
		if (key == NULL || ++n > MAX_SEQUENCE_KEYS)
			return NULL;
		if (out->len > 0)
			g_string_append_c(out, ' ');
		g_string_append(out, key);
	}
	if (n == 0)
		return NULL;
	return g_string_free((GString *)g_steal_pointer(&out), FALSE);
}

/**
 * ai_key_sequence_is_valid:
 * @sequence: (nullable): keys separated by single spaces ("C-x C-f", "SPC b b")
 *
 * Returns: whether @sequence is one to eight keys, spelled the way
 *   ai_key_name() spells them
 *
 * Since: 0.33.0
 */
gboolean
ai_key_sequence_is_valid(const gchar *sequence)
{
	g_autofree gchar *normal = ai_key_sequence_normalize(sequence);

	return normal != NULL && strcmp(normal, sequence) == 0;
}

/* Whether a terminal can send this one canonical key. */
static gboolean
key_is_terminal_safe(const gchar *key)
{
	gboolean ctrl = FALSE;
	gboolean alt = FALSE;

	if (strcmp(key, "S-TAB") == 0)
		return TRUE;
	if (g_str_has_prefix(key, "C-") && key[2] != '\0')
	{
		ctrl = TRUE;
		key += 2;
	}
	if (g_str_has_prefix(key, "M-") && key[2] != '\0')
	{
		alt = TRUE;
		key += 2;
	}
	/* no terminal reports Super, and Shift only on TAB everywhere */
	if ((key[0] == 'S' || key[0] == 's') && key[1] == '-' && key[2] != '\0')
		return FALSE;
	if (ctrl)
	{
		if (strcmp(key, "SPC") == 0)
			return TRUE;
		if (key[1] != '\0')
			return FALSE;
		/* i is TAB, m is RET, [ is ESC */
		return (g_ascii_islower(key[0]) && key[0] != 'i' && key[0] != 'm') ||
		       strchr("\\]^_", key[0]) != NULL;
	}
	/* ESC [ and ESC O begin the keys a terminal names itself */
	if (alt && (strcmp(key, "[") == 0 || strcmp(key, "O") == 0))
		return FALSE;
	return TRUE;
}

/**
 * ai_key_sequence_is_terminal_safe:
 * @sequence: (nullable): a sequence, as ai_key_name() spells it
 *
 * Whether any terminal can send it and have it told apart: Ctrl+Shift+P
 * arrives as Ctrl+P, Ctrl+I as Tab, Ctrl+M as Enter, and Ctrl with a
 * digit or a comma as nothing. Modified arrows with Ctrl are left out
 * too, since terminals disagree about them.
 *
 * Returns: whether every key of @sequence survives a terminal
 *
 * Since: 0.33.0
 */
gboolean
ai_key_sequence_is_terminal_safe(const gchar *sequence)
{
	g_auto(GStrv) keys = NULL;
	guint i;

	if (!ai_key_sequence_is_valid(sequence))
		return FALSE;
	keys = g_strsplit(sequence, " ", -1);
	for (i = 0; keys[i] != NULL; i++)
	{
		if (!key_is_terminal_safe(keys[i]))
			return FALSE;
	}
	return TRUE;
}

/**
 * ai_key_sequence_describe:
 * @sequence: (nullable): keys as Emacs prints them ("C-F", "C-x C-f")
 *
 * The same keys as a desktop application's menus write them, for people
 * who do not know that "C-F" has a Shift that "C-f" has not:
 * "Ctrl+Shift+F", "Ctrl+X Ctrl+F".
 *
 * Returns: (transfer full): the keys, written out
 *
 * Since: 0.33.0
 */
gchar *
ai_key_sequence_describe(const gchar *sequence)
{
	static const struct
	{
		const gchar *name;
		const gchar *shown;
	} names[] = {
		{ "SPC", "Space" }, { "RET", "Enter" }, { "ESC", "Escape" }, { "TAB", "Tab" }, { "DEL", "Backspace" },
		{ "Page_Up", "Page Up" }, { "Page_Down", "Page Down" }
	};
	GString *out = g_string_new(NULL);
	g_auto(GStrv) keys = g_strsplit(sequence != NULL ? sequence : "", " ", -1);
	guint i;
	guint j;

	for (i = 0; keys[i] != NULL; i++)
	{
		const gchar *key = keys[i];
		const gchar *shown;
		gboolean chord = FALSE;
		gboolean shift = FALSE;

		if (*key == '\0')
			continue;
		if (out->len > 0)
			g_string_append_c(out, ' ');
		for (; key[0] != '\0' && key[1] == '-' && key[2] != '\0'; key += 2)
		{
			if (key[0] == 'S')
			{
				shift = TRUE;
				continue;
			}
			if (key[0] == 'C')
				g_string_append(out, "Ctrl+");
			else if (key[0] == 'M')
				g_string_append(out, "Alt+");
			else if (key[0] == 's')
				g_string_append(out, "Super+");
			else
				break;
			chord = TRUE;
		}
		if (key[1] == '\0' && g_ascii_isupper(key[0]))
			shift = TRUE;
		if (shift)
			g_string_append(out, "Shift+");
		shown = key;
		for (j = 0; j < G_N_ELEMENTS(names); j++)
		{
			if (strcmp(names[j].name, key) == 0)
				shown = names[j].shown;
		}
		if ((chord || shift) && shown[1] == '\0')
			g_string_append_c(out, g_ascii_toupper(shown[0]));
		else
			g_string_append(out, shown);
	}
	return g_string_free(out, FALSE);
}

/* ── fuzzy matching ──────────────────────────────────────────────────── */

/* Whether the character at @i in @chars starts a word. */
static gboolean
word_start(
	const gunichar *chars,
	guint           i
){
	gunichar before;

	if (i == 0)
		return TRUE;
	before = chars[i - 1];
	if (!g_unichar_isalnum(before))
		return TRUE;
	/* PascalCase: a capital after a lower-case letter */
	return g_unichar_isupper(chars[i]) && g_unichar_islower(before);
}

/*
 * Matches one term (lower-cased) against @text's characters and their
 * lower-case copy, greedily from the left but preferring a word start
 * when there is one further on. Adds the positions to @positions and
 * returns the score, or -1.
 */
static gint
match_term(
	const gunichar *term,
	guint           term_len,
	const gunichar *chars,
	const gunichar *folded,
	guint           len,
	GArray         *positions
){
	gint score = 0;
	gint last = -1;
	guint i = 0;
	guint t;

	for (t = 0; t < term_len; t++)
	{
		gboolean adjacent;
		guint found = i;
		guint j;

		while (found < len && folded[found] != term[t])
			found++;
		if (found >= len)
			return -1;
		/*
		 * A later occurrence at a word start beats a mid-word one, when
		 * the previous match is not right before this one. Only if the
		 * rest of the term still fits after it: otherwise "sses" would
		 * miss "sessions s".
		 */
		adjacent = last >= 0 && (guint)last + 1 == found;
		if (!adjacent && !word_start(chars, found))
		{
			for (j = found + 1; j < len; j++)
			{
				guint k = j;
				guint r = t;

				if (folded[j] != term[t] || !word_start(chars, j))
					continue;
				for (; k < len && r < term_len; k++)
				{
					if (folded[k] == term[r])
						r++;
				}
				if (r == term_len)
					found = j;
				break;
			}
		}
		adjacent = last >= 0 && (guint)last + 1 == found;
		score += SCORE_MATCH;
		if (word_start(chars, found))
			score += SCORE_WORD_START;
		if (found == 0)
			score += SCORE_FIRST_CHAR;
		if (adjacent)
			score += SCORE_CONSECUTIVE;
		else if (last >= 0)
			score -= PENALTY_GAP * (gint)MIN(found - (guint)last - 1, 32u);
		g_array_append_val(positions, found);
		last = (gint)found;
		i = found + 1;
	}
	return MAX(score, 0);
}

static gint
compare_guint(
	gconstpointer a,
	gconstpointer b
){
	guint x = *(const guint *)a;
	guint y = *(const guint *)b;

	return x < y ? -1 : (x > y ? 1 : 0);
}

/**
 * ai_fuzzy_match:
 * @query: (nullable): what was typed: terms separated by spaces (none:
 *   everything matches with score 0)
 * @text: (nullable): the candidate
 * @score: (out) (optional): the score, higher is better
 * @positions: (out) (optional) (nullable) (transfer full) (array length=n_positions):
 *   the character offsets of @text that matched, ascending, to highlight
 * @n_positions: (out) (optional): how many
 *
 * Orderless fuzzy matching (see the top of this file). At most 1024
 * characters of @text are looked at. Text that is not UTF-8 matches only
 * an empty query.
 *
 * Returns: whether every term matches
 *
 * Since: 0.33.0
 */
gboolean
ai_fuzzy_match(
	const gchar  *query,
	const gchar  *text,
	gint         *score,
	guint       **positions,
	gsize        *n_positions
){
	g_auto(GStrv) terms = NULL;
	g_autofree gunichar *chars = NULL;
	g_autofree gunichar *folded = NULL;
	g_autoptr(GArray) found = NULL;
	glong len = 0;
	gint total = 0;
	guint i;

	if (score != NULL)
		*score = 0;
	if (positions != NULL)
		*positions = NULL;
	if (n_positions != NULL)
		*n_positions = 0;
	if (query == NULL || *query == '\0')
		return TRUE;
	if (text == NULL || !g_utf8_validate(text, -1, NULL) || !g_utf8_validate(query, -1, NULL))
		return FALSE;
	chars = g_utf8_to_ucs4_fast(text, -1, &len);
	len = MIN(len, MAX_FUZZY_CHARS);
	folded = g_new(gunichar, (gsize)len + 1);
	for (i = 0; i < (guint)len; i++)
		folded[i] = g_unichar_tolower(chars[i]);
	terms = g_strsplit_set(query, " \t", -1);
	found = g_array_new(FALSE, FALSE, sizeof(guint));
	for (i = 0; terms[i] != NULL; i++)
	{
		g_autofree gunichar *term = NULL;
		glong term_len = 0;
		glong k;
		gint one;

		if (*terms[i] == '\0')
			continue;
		term = g_utf8_to_ucs4_fast(terms[i], -1, &term_len);
		for (k = 0; k < term_len; k++)
			term[k] = g_unichar_tolower(term[k]);
		one = match_term(term, (guint)term_len, chars, folded, (guint)len, found);
		if (one < 0)
			return FALSE;
		total += one;
	}
	if (score != NULL)
		*score = total;
	if (positions != NULL && found->len > 0)
	{
		guint *out = g_new(guint, found->len);
		gsize n = 0;

		/* ascending, once each: two terms may hit one character */
		g_array_sort(found, compare_guint);
		for (i = 0; i < found->len; i++)
		{
			guint at = g_array_index(found, guint, i);

			if (n == 0 || out[n - 1] != at)
				out[n++] = at;
		}
		*positions = out;
		if (n_positions != NULL)
			*n_positions = n;
	}
	return TRUE;
}
