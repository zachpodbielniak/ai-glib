/*
 * ai-tui-core-ask.h - The card that asks for an answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Toolkit-free.  One card is one AiInteraction (a permission, questions, a
 * plan, a form) or one question of this program's own (an MCP server a
 * project wants to start).  It renders to text and takes key names, and
 * it knows when a key may answer: nothing typed before the card was seen,
 * no held-down key and no Enter ever allows anything.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

/* A card takes keys once it has been on screen this long with no key
 * pressed: what was typed for the draft never answers it. */
#define AI_TUI_ASK_SETTLE_US (350 * G_TIME_SPAN_MILLISECOND)

typedef struct _AiTuiAsk AiTuiAsk;

typedef enum
{
	AI_TUI_ASK_PASS,         /* not the card's key */
	AI_TUI_ASK_TAKEN,
	AI_TUI_ASK_EARLY,        /* it would have answered, and came too soon */
	AI_TUI_ASK_PROMPT,       /* words are wanted: see ai_tui_ask_get_prompt() */
	AI_TUI_ASK_DONE          /* answered */
} AiTuiAskResult;

/* @choice is the key's letter; @data as given. */
typedef void (*AiTuiAskFunc)(gchar choice, gpointer data);

/* @owner: (nullable): the session it belongs to, when not the one shown. */
AiTuiAsk *
ai_tui_ask_new(AiInteraction *interaction, const gchar *owner);

/* @choices: "y=Start it|n=Not now".  @body is taken, and @data is freed
 * with @destroy when the card is. */
AiTuiAsk *
ai_tui_ask_new_own(const gchar *title, AiRenderedText *body, const gchar *choices,
                   AiTuiAskFunc func, gpointer data, GDestroyNotify destroy);

void
ai_tui_ask_free(AiTuiAsk *self);

AiInteraction *
ai_tui_ask_get_interaction(AiTuiAsk *self);

const gchar *
ai_tui_ask_get_title(AiTuiAsk *self);

/* Everything there is to read, wrapped; the line to keep in view. */
AiRenderedText *
ai_tui_ask_render(AiTuiAsk *self, guint width, guint *cursor_line);

/* (transfer full): the keys and what each does, for the card's last line. */
gchar *
ai_tui_ask_dup_hints(AiTuiAsk *self);

/* It is on the screen now.  Call at every draw; the first one counts. */
void
ai_tui_ask_seen(AiTuiAsk *self, gint64 now_us);

/* Somebody is typing, whatever it is: the card waits again. */
void
ai_tui_ask_disturb(AiTuiAsk *self, gint64 now_us);

gboolean
ai_tui_ask_is_armed(AiTuiAsk *self, gint64 now_us);

AiTuiAskResult
ai_tui_ask_key(AiTuiAsk *self, const gchar *key, gint64 now_us);

/* Answers by name, for the actions: y, s, a, n, r.  Same rules. */
AiTuiAskResult
ai_tui_ask_choose(AiTuiAsk *self, gchar choice, gint64 now_us);

/* After AI_TUI_ASK_PROMPT: what to ask; @secret: do not show what is typed. */
const gchar *
ai_tui_ask_get_prompt(AiTuiAsk *self, gboolean *secret);

/* The words, or NULL when the person gave up. */
AiTuiAskResult
ai_tui_ask_give_text(AiTuiAsk *self, const gchar *text);

/* (nullable): why the last key did nothing. */
const gchar *
ai_tui_ask_get_problem(AiTuiAsk *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiTuiAsk, ai_tui_ask_free)

G_END_DECLS
