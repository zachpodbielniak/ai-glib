/*
 * ai-tui-core-input.h - What a terminal sends, as keys, pastes and clicks
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Bytes in, events out.  ncurses is not asked: its tables know one
 * encoding of a key, and the terminals people use have five (terminfo's,
 * the VT and the rxvt ones, xterm's modifyOtherKeys and the kitty
 * protocol).  Here they are one table, without a terminal, so each is a
 * line in a test.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

typedef enum
{
	AI_TUI_EVENT_KEY,         /* name, and ch when it types something */
	AI_TUI_EVENT_PASTE,       /* text: one whole bracketed paste, cleaned */
	AI_TUI_EVENT_MOUSE,
	AI_TUI_EVENT_FOCUS,       /* pressed: the terminal has the keyboard */
	AI_TUI_EVENT_REPLY        /* text: the terminal's answer to a question */
} AiTuiEventKind;

/*
 * @name: the key as AiKeymap spells it ("C-x", "M-RET", "a")
 * @ch: the character it types, or 0
 * @x, @y: from 0
 * @button: 1, 2 or 3; 4 and 5 are the wheel up and down; 0: moved only
 * @pressed: a press; with @moved a drag; without both a release
 */
typedef struct
{
	AiTuiEventKind  kind;
	gchar          *name;
	gunichar        ch;
	gchar          *text;
	gint            x;
	gint            y;
	gint            button;
	gboolean        pressed;
	gboolean        moved;
	AiKeyModifiers  modifiers;
} AiTuiEvent;

void
ai_tui_event_clear(AiTuiEvent *event);

typedef struct _AiTuiInput AiTuiInput;

AiTuiInput *
ai_tui_input_new(void);

void
ai_tui_input_free(AiTuiInput *self);

/* The byte Backspace sends (termios VERASE).  8 is C-h otherwise. */
void
ai_tui_input_set_erase(AiTuiInput *self, guchar erase);

void
ai_tui_input_feed(AiTuiInput *self, const gchar *bytes, gsize n);

/*
 * The next event.  FALSE when there is none, or when what is left may be
 * the start of one: ai_tui_input_is_partial() then, and after a moment
 * with no more bytes call again with @settled, which takes an ESC for the
 * Escape key.
 */
gboolean
ai_tui_input_next(AiTuiInput *self, gboolean settled, AiTuiEvent *event);

gboolean
ai_tui_input_is_partial(AiTuiInput *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiTuiInput, ai_tui_input_free)
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(AiTuiEvent, ai_tui_event_clear)

G_END_DECLS
