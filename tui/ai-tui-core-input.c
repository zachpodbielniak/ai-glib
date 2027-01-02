/*
 * ai-tui-core-input.c - What a terminal sends, as keys, pastes and clicks
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-core-input.h"
#include "ai-tui-core-text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A paste past this ends by itself: a terminal that never sends the end
 * marker must not take the keyboard for good. */
#define PASTE_MAX (32 * 1024 * 1024)

/* A control sequence longer than this is not one. */
#define SEQUENCE_MAX (4096)

#define PASTE_END "\033[201~"

struct _AiTuiInput
{
	GString  *buffer;
	gsize     at;          /* consumed up to here */
	gboolean  pasting;
	gsize     paste_scan;  /* no end marker before this */
	guchar    erase;
};

AiTuiInput *
ai_tui_input_new(void)
{
	AiTuiInput *self = g_new0(AiTuiInput, 1);

	self->buffer = g_string_new(NULL);
	self->erase = 127;
	return self;
}

void
ai_tui_input_free(AiTuiInput *self)
{
	if (self == NULL)
		return;
	g_string_free(self->buffer, TRUE);
	g_free(self);
}

void
ai_tui_event_clear(AiTuiEvent *event)
{
	g_clear_pointer(&event->name, g_free);
	g_clear_pointer(&event->text, g_free);
	memset(event, 0, sizeof *event);
}

void
ai_tui_input_set_erase(AiTuiInput *self, guchar erase)
{
	self->erase = erase;
}

void
ai_tui_input_feed(AiTuiInput *self, const gchar *bytes, gsize n)
{
	g_string_append_len(self->buffer, bytes, (gssize)n);
}

gboolean
ai_tui_input_is_partial(AiTuiInput *self)
{
	return self->buffer->len > self->at;
}

/* @n bytes are done with. */
static void
consume(AiTuiInput *self, gsize n)
{
	self->at += n;
	if (self->at >= self->buffer->len)
	{
		g_string_truncate(self->buffer, 0);
		self->at = 0;
	}
	else if (self->at > 65536)
	{
		g_string_erase(self->buffer, 0, (gssize)self->at);
		self->at = 0;
	}
}

/* ================================================================
 * Names
 * ================================================================ */

static gboolean
set_named(AiTuiEvent *event, const gchar *named, AiKeyModifiers mods)
{
	event->kind = AI_TUI_EVENT_KEY;
	event->name = ai_key_name(0, named, mods);
	event->modifiers = mods;
	event->ch = 0;
	return event->name != NULL;
}

/* The modifiers of "CSI 1;MODS X": one more than their bits. */
static AiKeyModifiers
modifiers_of(gint parameter)
{
	gint bits = parameter > 0 ? parameter - 1 : 0;
	AiKeyModifiers mods = AI_KEY_MODIFIER_NONE;

	if (bits & 1)
		mods |= AI_KEY_MODIFIER_SHIFT;
	if (bits & (2 | 32))
		mods |= AI_KEY_MODIFIER_ALT;
	if (bits & 4)
		mods |= AI_KEY_MODIFIER_CTRL;
	if (bits & 8)
		mods |= AI_KEY_MODIFIER_SUPER;
	return mods;
}

/*
 * A key named by its character and its modifiers: the kitty protocol and
 * modifyOtherKeys.  Ctrl+I, Ctrl+M and Ctrl+[ are what every other terminal
 * sends for Tab, Enter and Escape, so they are that here too: a binding
 * must not depend on which terminal is in use.
 */
static gboolean
set_codepoint(AiTuiEvent *event, gint code, gint shifted, AiKeyModifiers mods)
{
	static const struct { gint code; const gchar *named; } KEYS[] = {
		{ 9, "TAB" }, { 13, "RET" }, { 27, "ESC" }, { 127, "DEL" }, { 8, "DEL" },
		/* the keypad and the keys kitty numbers in the private area */
		{ 57414, "RET" }, { 57417, "Left" }, { 57418, "Right" }, { 57419, "Up" },
		{ 57420, "Down" }, { 57421, "Page_Up" }, { 57422, "Page_Down" },
		{ 57423, "Home" }, { 57424, "End" }, { 57425, "Insert" }, { 57426, "Delete" }
	};
	gunichar ch;
	gsize i;

	/* Keypad digits and signs are what they say. */
	if (code >= 57399 && code <= 57408)
		code = '0' + code - 57399;
	else if (code >= 57409 && code <= 57413)
		code = "./*-+"[code - 57409];
	else if (code == 57415)
		code = '=';

	for (i = 0; i < G_N_ELEMENTS(KEYS); i++)
		if (KEYS[i].code == code)
			return set_named(event, KEYS[i].named, mods);
	/* Another key of the private area: a modifier by itself, a media key. */
	if (code <= 0 || (code >= 57344 && code <= 63743) || !g_unichar_validate((gunichar)code))
		return FALSE;

	/* Some send Ctrl+C as 3 or as "C": the key is c. */
	if (code < 27)
		code = 'a' + code - 1;
	ch = (gunichar)code;
	if (mods & AI_KEY_MODIFIER_CTRL)
	{
		if (!(mods & AI_KEY_MODIFIER_SHIFT))
		{
			ch = g_unichar_tolower(ch);
			if (ch == 'i' || ch == 'm' || ch == '[')
				return set_named(event, ch == 'i' ? "TAB" : ch == 'm' ? "RET" : "ESC",
				                 mods & ~AI_KEY_MODIFIER_CTRL);
		}
	}
	if (mods & AI_KEY_MODIFIER_SHIFT)
		ch = shifted > 0 && g_unichar_validate((gunichar)shifted) ? (gunichar)shifted : g_unichar_toupper(ch);

	event->kind = AI_TUI_EVENT_KEY;
	event->modifiers = mods;
	event->name = ai_key_name(ch, NULL, mods);
	event->ch = (mods & ~AI_KEY_MODIFIER_SHIFT) == 0 && !g_unichar_iscntrl(ch) ? ch : 0;
	return event->name != NULL;
}

/* A character as it is, or a control code, with Alt (ESC) before it. */
static gboolean
set_character(AiTuiInput *self, AiTuiEvent *event, gunichar ch, gboolean alt)
{
	event->kind = AI_TUI_EVENT_KEY;
	event->modifiers = alt ? AI_KEY_MODIFIER_ALT : AI_KEY_MODIFIER_NONE;
	if (ch == self->erase || ch == 127)
		return set_named(event, "DEL", event->modifiers);
	event->name = ai_key_name_from_terminal(ch, alt);
	event->ch = !alt && ch >= 32 && !g_unichar_iscntrl(ch) ? ch : 0;
	/* A no-break space or a combining mark has no name; it is typed. */
	if (event->name == NULL && event->ch != 0)
	{
		gchar utf8[8] = { 0 };

		g_unichar_to_utf8(ch, utf8);
		event->name = g_strdup(utf8);
	}
	return event->name != NULL;
}

/* ================================================================
 * Sequences
 * ================================================================ */

static const gchar *
named_by_number(gint n)
{
	switch (n)
	{
		case 1: case 7:  return "Home";
		case 2:          return "Insert";
		case 3:          return "Delete";
		case 4: case 8:  return "End";
		case 5:          return "Page_Up";
		case 6:          return "Page_Down";
		case 11:         return "F1";
		case 12:         return "F2";
		case 13:         return "F3";
		case 14:         return "F4";
		case 15:         return "F5";
		case 17:         return "F6";
		case 18:         return "F7";
		case 19:         return "F8";
		case 20:         return "F9";
		case 21:         return "F10";
		case 23:         return "F11";
		case 24:         return "F12";
		default:         return NULL;
	}
}

static const gchar *
named_by_letter(gchar final)
{
	switch (final)
	{
		case 'A': return "Up";
		case 'B': return "Down";
		case 'C': return "Right";
		case 'D': return "Left";
		case 'F': return "End";
		case 'H': return "Home";
		case 'M': return "RET";       /* the keypad's Enter, after SS3 */
		case 'P': return "F1";
		case 'Q': return "F2";
		case 'R': return "F3";
		case 'S': return "F4";
		case 'Z': return "TAB";
		default:  return NULL;
	}
}

static gboolean
set_mouse(AiTuiEvent *event, gint code, gint x, gint y, gboolean release)
{
	gint low = code & 3;

	event->kind = AI_TUI_EVENT_MOUSE;
	event->x = MAX(0, x - 1);
	event->y = MAX(0, y - 1);
	event->moved = (code & 32) != 0;
	event->modifiers = ((code & 4) ? AI_KEY_MODIFIER_SHIFT : 0) |
		((code & 8) ? AI_KEY_MODIFIER_ALT : 0) | ((code & 16) ? AI_KEY_MODIFIER_CTRL : 0);
	if (code & 128)
		return FALSE;
	if (code & 64)
	{
		/* 66 and 67 are the wheel pushed sideways. */
		if (low > 1)
			return FALSE;
		event->button = 4 + low;
		event->pressed = TRUE;
		event->moved = FALSE;
		return TRUE;
	}
	event->button = low == 3 ? 0 : low + 1;
	event->pressed = !release && low != 3;
	return TRUE;
}

/*
 * One control sequence, whole: @body between "ESC [" and @final.  FALSE for
 * one that means nothing here, which is dropped and never typed.
 */
static gboolean
set_csi(AiTuiInput *self, AiTuiEvent *event, const gchar *body, gchar final, gboolean alt)
{
	g_auto(GStrv) parts = NULL;
	gint p[4] = { 0, 0, 0, 0 };
	gint shifted = 0, kind = 1;
	AiKeyModifiers mods;
	const gchar *named = NULL;
	guint i, n;

	if (body[0] == '<')
	{
		if ((final != 'M' && final != 'm') || sscanf(body + 1, "%d;%d;%d", &p[0], &p[1], &p[2]) != 3)
			return FALSE;
		return set_mouse(event, p[0], p[1], p[2], final == 'm');
	}
	if (body[0] == '?' || body[0] == '>' || body[0] == '=')
	{
		event->kind = AI_TUI_EVENT_REPLY;
		event->text = g_strdup_printf("[%s%c", body, final);
		return TRUE;
	}
	if (body[0] == '\0' && (final == 'I' || final == 'O'))
	{
		event->kind = AI_TUI_EVENT_FOCUS;
		event->pressed = final == 'I';
		return TRUE;
	}

	parts = g_strsplit(body, ";", -1);
	n = g_strv_length(parts);
	for (i = 0; i < n && i < G_N_ELEMENTS(p); i++)
		p[i] = atoi(parts[i]);
	/* "97:65;2:1u": the shifted key after the key, the event after the
	 * modifiers.  3 is a release. */
	if (n > 0 && strchr(parts[0], ':') != NULL)
		shifted = atoi(strchr(parts[0], ':') + 1);
	if (n > 1 && strchr(parts[1], ':') != NULL)
		kind = atoi(strchr(parts[1], ':') + 1);
	if (kind == 3)
		return FALSE;
	mods = modifiers_of(p[1]) | (alt ? AI_KEY_MODIFIER_ALT : 0);

	switch (final)
	{
		case 'u':
			return set_codepoint(event, p[0], shifted, mods);
		case '~':
			if (p[0] == 27 && n >= 3)
				return set_codepoint(event, p[2], 0, mods);
			named = named_by_number(p[0]);
			break;
		case '^':       /* rxvt: Ctrl, Shift, both */
		case '$':
		case '@':
			named = named_by_number(p[0]);
			mods |= (final != '$' ? AI_KEY_MODIFIER_CTRL : 0) | (final != '^' ? AI_KEY_MODIFIER_SHIFT : 0);
			break;
		case 'a': case 'b': case 'c': case 'd':
			named = named_by_letter((gchar)(final - 'a' + 'A'));
			mods |= AI_KEY_MODIFIER_SHIFT;
			break;
		case 'Z':
			named = "TAB";
			mods |= AI_KEY_MODIFIER_SHIFT;
			break;
		case 'R':       /* F3 with a modifier, or where the cursor is */
			if (p[0] != 1 || n != 2 || p[1] > 16)
				return FALSE;
			named = "F3";
			break;
		case 'M':
		case 'm':
			return FALSE;
		default:
			named = named_by_letter(final);
			break;
	}
	return named != NULL && set_named(event, named, mods);
}

typedef enum { PARSE_EVENT, PARSE_NOTHING, PARSE_MORE } Parse;

/* The string of an OSC, a DCS or an APC, up to its terminator. */
static Parse
parse_string(AiTuiInput *self, gboolean settled, AiTuiEvent *event, const gchar *at, gsize left)
{
	gsize i;

	for (i = 2; i < left && i < 65536; i++)
	{
		gsize skip = at[i] == '\a' ? 1 : at[i] == '\033' && i + 1 < left && at[i + 1] == '\\' ? 2 : 0;

		if (skip > 0)
		{
			g_autofree gchar *raw = g_strndup(at + 1, i - 1);

			event->kind = AI_TUI_EVENT_REPLY;
			event->text = g_utf8_make_valid(raw, -1);
			consume(self, i + skip);
			return PARSE_EVENT;
		}
	}
	if (!settled && left < 65536)
		return PARSE_MORE;
	/* Not a string after all: Alt+] or Alt+_ or Alt+P. */
	consume(self, 2);
	return set_character(self, event, (guchar)at[1], TRUE) ? PARSE_EVENT : PARSE_NOTHING;
}

static Parse
parse_escape(AiTuiInput *self, gboolean settled, AiTuiEvent *event)
{
	const gchar *at = self->buffer->str + self->at;
	gsize left = self->buffer->len - self->at;
	gboolean alt = FALSE;
	gsize start = 1, i;

	if (left == 1)
	{
		if (!settled)
			return PARSE_MORE;
		consume(self, 1);
		return set_named(event, "ESC", AI_KEY_MODIFIER_NONE) ? PARSE_EVENT : PARSE_NOTHING;
	}

	/* ESC ESC [ A: Alt and an arrow, as rxvt and older ones send it. */
	if (at[1] == '\033')
	{
		if (left == 2 && !settled)
			return PARSE_MORE;
		if (left > 2 && (at[2] == '[' || at[2] == 'O'))
		{
			alt = TRUE;
			start = 2;
		}
		else
		{
			consume(self, 1);
			return set_named(event, "ESC", AI_KEY_MODIFIER_NONE) ? PARSE_EVENT : PARSE_NOTHING;
		}
	}

	if (at[start] == ']' || at[start] == 'P' || at[start] == '_')
		return parse_string(self, settled, event, at, left);

	if (at[start] == 'O')
	{
		const gchar *named;
		gint mods = 0;

		i = start + 1;
		while (i < left && g_ascii_isdigit(at[i]))
			mods = mods * 10 + (at[i++] - '0');
		if (i >= left)
		{
			if (!settled)
				return PARSE_MORE;
			consume(self, start + 1);
			return set_character(self, event, 'O', TRUE) ? PARSE_EVENT : PARSE_NOTHING;
		}
		named = named_by_letter(at[i]);
		consume(self, i + 1);
		if (named == NULL)
		{
			/* The keypad in application mode sends its characters here. */
			if (at[i] >= 'j' && at[i] <= 'y')
				return set_codepoint(event, at[i] - 'j' + '*', 0, AI_KEY_MODIFIER_NONE) ? PARSE_EVENT : PARSE_NOTHING;
			return PARSE_NOTHING;
		}
		return set_named(event, named, modifiers_of(mods) | (alt ? AI_KEY_MODIFIER_ALT : 0))
			? PARSE_EVENT : PARSE_NOTHING;
	}

	if (at[start] == '[')
	{
		i = start + 1;
		/* The Linux console's F1 to F5. */
		if (i < left && at[i] == '[')
		{
			gchar f[3] = { 'F', 0, 0 };

			if (i + 1 >= left)
				return settled ? (consume(self, left), PARSE_NOTHING) : PARSE_MORE;
			f[1] = (gchar)('1' + at[i + 1] - 'A');
			consume(self, i + 2);
			return f[1] >= '1' && f[1] <= '5' && set_named(event, f, AI_KEY_MODIFIER_NONE)
				? PARSE_EVENT : PARSE_NOTHING;
		}
		/* X10 mouse: three bytes after the M. */
		if (i < left && at[i] == 'M')
		{
			gint code, x, y;

			if (left < i + 4)
				return settled ? (consume(self, left), PARSE_NOTHING) : PARSE_MORE;
			code = (guchar)at[i + 1] - 32;
			x = (guchar)at[i + 2] - 32;
			y = (guchar)at[i + 3] - 32;
			consume(self, i + 4);
			return set_mouse(event, code, x, y, FALSE) ? PARSE_EVENT : PARSE_NOTHING;
		}
		/* "$" is an intermediate byte in a reply ("CSI ?2026;2$y") and the
		 * end of rxvt's "CSI 3$". */
		while (i < left && ((at[i] >= 0x20 && at[i] <= 0x3f)))
		{
			if (at[i] == '$' && at[start + 1] != '?')
				break;
			i++;
		}
		if (i >= left)
		{
			if (!settled && left < SEQUENCE_MAX)
				return PARSE_MORE;
			consume(self, start + 1);
			/* Alt+[ alone; anything longer was cut off and means nothing. */
			if (left == start + 1)
				return set_character(self, event, '[', TRUE) ? PARSE_EVENT : PARSE_NOTHING;
			consume(self, left - start - 1);
			return PARSE_NOTHING;
		}
		{
			g_autofree gchar *body = g_strndup(at + start + 1, i - start - 1);
			gchar final = at[i];

			consume(self, i + 1);
			/* Broken off by something that ends no sequence. */
			if (final != '$' && (final < 0x40 || final == 0x7f))
				return PARSE_NOTHING;
			if (final == '~' && g_str_equal(body, "200"))
			{
				self->pasting = TRUE;
				self->paste_scan = self->at;
				return PARSE_NOTHING;
			}
			if (final == '~' && g_str_equal(body, "201"))
				return PARSE_NOTHING;
			return set_csi(self, event, body, final, alt) ? PARSE_EVENT : PARSE_NOTHING;
		}
	}

	/* ESC and a character: Alt. */
	{
		gunichar ch = g_utf8_get_char_validated(at + 1, (gssize)(left - 1));

		if (ch == (gunichar)-2 && !settled)
			return PARSE_MORE;
		if (ch == (gunichar)-1 || ch == (gunichar)-2)
		{
			consume(self, 2);
			return PARSE_NOTHING;
		}
		consume(self, 1 + (gsize)g_unichar_to_utf8(ch, NULL));
		return set_character(self, event, ch, TRUE) ? PARSE_EVENT : PARSE_NOTHING;
	}
}

static Parse
parse_paste(AiTuiInput *self, AiTuiEvent *event)
{
	const gchar *at = self->buffer->str + self->at;
	gsize left = self->buffer->len - self->at;
	gsize from = self->paste_scan > self->at ? self->paste_scan - self->at : 0;
	const gchar *end = from < left ? g_strstr_len(at + from, (gssize)(left - from), PASTE_END) : NULL;
	gsize n;

	if (end == NULL && left < PASTE_MAX)
	{
		/* The marker may be half here. */
		self->paste_scan = self->at + (left > strlen(PASTE_END) ? left - strlen(PASTE_END) : 0);
		return PARSE_MORE;
	}
	n = end != NULL ? (gsize)(end - at) : left;
	{
		g_autoptr(GString) lines = g_string_sized_new(n);
		gsize i;

		/* Terminals send a pasted newline as Enter, some as both. */
		for (i = 0; i < n; i++)
		{
			if (at[i] == '\0')
				continue;
			if (at[i] == '\r')
			{
				g_string_append_c(lines, '\n');
				if (i + 1 < n && at[i + 1] == '\n')
					i++;
			}
			else
				g_string_append_c(lines, at[i]);
		}
		event->kind = AI_TUI_EVENT_PASTE;
		event->text = ai_tui_clean_text(lines->str);
	}
	self->pasting = FALSE;
	consume(self, n + (end != NULL ? strlen(PASTE_END) : 0));
	return PARSE_EVENT;
}

gboolean
ai_tui_input_next(AiTuiInput *self, gboolean settled, AiTuiEvent *event)
{
	memset(event, 0, sizeof *event);
	while (self->buffer->len > self->at)
	{
		const gchar *at = self->buffer->str + self->at;
		gsize left = self->buffer->len - self->at;
		Parse parse;

		if (self->pasting)
			parse = parse_paste(self, event);
		else if (*at == '\033')
			parse = parse_escape(self, settled, event);
		else if (*at == '\0')
		{
			consume(self, 1);
			parse = set_named(event, "SPC", AI_KEY_MODIFIER_CTRL) ? PARSE_EVENT : PARSE_NOTHING;
		}
		else
		{
			gunichar ch = g_utf8_get_char_validated(at, (gssize)left);

			if (ch == (gunichar)-2 && !settled)
				return FALSE;
			if (ch == (gunichar)-1 || ch == (gunichar)-2)
			{
				/* Not UTF-8: that byte is dropped, the rest is not. */
				consume(self, 1);
				continue;
			}
			consume(self, (gsize)g_unichar_to_utf8(ch, NULL));
			parse = set_character(self, event, ch, FALSE) ? PARSE_EVENT : PARSE_NOTHING;
		}
		if (parse == PARSE_EVENT)
			return TRUE;
		if (parse == PARSE_MORE)
			return FALSE;
		ai_tui_event_clear(event);
	}
	return FALSE;
}
