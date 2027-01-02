/*
 * ai-gui-draft.h - What the message box decides, without a message box
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * GTK-free: tests/test-ai-gui-draft.c links it without a display.
 * Offsets are bytes into UTF-8, as everywhere in the library.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

/* What the one button (and Enter) does now. */
typedef enum
{
	AI_GUI_DRAFT_NOTHING = 0,
	AI_GUI_DRAFT_SEND,
	AI_GUI_DRAFT_STEER,
	AI_GUI_DRAFT_QUEUE,
	AI_GUI_DRAFT_INTERRUPT,
	AI_GUI_DRAFT_STOP,
	AI_GUI_DRAFT_RESUME
} AiGuiDraftAction;

typedef struct
{
	gboolean busy;           /* a turn is running */
	gboolean has_content;    /* text or attachments */
	gboolean is_command;     /* starts with '/': never put into a turn */
	gboolean has_files;      /* a turn takes words only */
	gboolean can_steer;      /* somebody takes words in a running turn */
	const gchar *while_busy; /* ui.while-busy: queue, steer or interrupt */
	gboolean alternate;      /* the other key was pressed */
	gboolean queue_paused;
	guint    queued;
} AiGuiDraftState;

AiGuiDraftAction
ai_gui_draft_decide(const AiGuiDraftState *state);

const gchar *
ai_gui_draft_action_label(AiGuiDraftAction action);

const gchar *
ai_gui_draft_action_icon(AiGuiDraftAction action);

/* The text again, with its mentions, its command, code and fences
 * tagged.  Nothing on disk is looked at: it runs on every key. */
AiRenderedText *
ai_gui_draft_highlight(const gchar *text);

/**
 * ai_gui_draft_continue_line:
 * @line: the line the cursor is at the end of
 * @out_remove: (out): bytes to take away before the cursor instead, when
 *   the item is empty: Enter on an empty item ends the list
 *
 * Returns: (transfer full) (nullable): what the next line starts with
 */
gchar *
ai_gui_draft_continue_line(
	const gchar *line,
	guint       *out_remove
);

/* Whether @offset is inside a fenced block that is open there. */
gboolean
ai_gui_draft_in_fence(
	const gchar *text,
	guint        offset
);

/**
 * ai_gui_draft_trigger:
 * @text: the draft
 * @cursor: byte offset of the cursor
 * @out_start: (out): where the word with the trigger begins
 * @out_query: (out) (transfer full): what was typed after it
 *
 * The '@' or '#' word the cursor is in.  '#' needs a word boundary before
 * it, and a heading ("# Title") is not one.
 *
 * Returns: '@', '#' or 0
 */
gchar
ai_gui_draft_trigger(
	const gchar  *text,
	guint         cursor,
	guint        *out_start,
	gchar       **out_query
);

/* ---- The prompts sent before, newest last ---- */

typedef struct _AiGuiHistory AiGuiHistory;

AiGuiHistory *
ai_gui_history_new(void);

void
ai_gui_history_free(AiGuiHistory *self);

void
ai_gui_history_add(AiGuiHistory *self, const gchar *text);

/* -1 older, +1 newer.  @draft is what stands in the box when the walk
 * begins, and what comes back at its end.  NULL: nothing that way. */
const gchar *
ai_gui_history_step(AiGuiHistory *self, gint delta, const gchar *draft);

/* The walk is over (something was typed). */
void
ai_gui_history_reset(AiGuiHistory *self);

/* Newest first. (transfer container) */
GList *
ai_gui_history_list(AiGuiHistory *self);

/* ---- Lines that are too long to lay out ---- */

/**
 * ai_gui_folds:
 * @text: what is to be drawn
 *
 * Where to break lines of thousands of characters.  Laying out one line
 * takes the square of its length, so a base64 blob on a line of its own
 * would stop the window for minutes.  Folded, all of it is still there.
 *
 * Returns: (transfer full) (element-type guint) (nullable): byte offsets,
 *   ascending; %NULL when nothing has to be folded
 */
GArray *
ai_gui_folds(const gchar *text);

/* @text with its folds in it. */
gchar *
ai_gui_fold(const gchar *text);

/* ---- Tables ---- */

/* A table block as tab-separated values, or as a Markdown table with its
 * columns padded.  A tab or a line break in a cell becomes a space. */
gchar *
ai_gui_table_to_tsv(AiMarkupBlock *table);

gchar *
ai_gui_table_to_markdown(AiMarkupBlock *table);

/* Markdown as somebody would say it, in pieces short enough to begin
 * speaking soon: no code, no tables, no addresses, no marks.
 * (transfer full) (array zero-terminated=1) */
gchar **
ai_gui_speakable(const gchar *markdown);

/* 0 to 1, as loud as it is heard, of signed 16-bit samples. */
gdouble
ai_gui_level(GBytes *pcm);

G_END_DECLS
