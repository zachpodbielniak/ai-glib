/*
 * ai-tui-page.h - A page of ai-tui: everything that is not the conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A page is a diff, an agent's transcript, the schedules, a search.  It
 * answers with rendered text and takes key names, and it never sees
 * ncurses: a page is tested by calling render() and key() and reading the
 * text.  bin/ai-tui.c draws it, beside the conversation when the terminal
 * is wide enough and over it when it is not.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

typedef struct _AiTuiHost AiTuiHost;

/**
 * AiTuiHost:
 * @data: for the functions
 * @get_conversation: (transfer none): the conversation on screen
 * @get_work: (transfer none) (nullable): its work session
 * @get_directory: (transfer none): its working directory
 * @get_minibuffer: (transfer none): to ask a question
 * @get_actions: (transfer none): to run an action by name
 * @message: says something in the minibuffer for a few seconds
 * @redraw: the page changed; render() is called again
 * @compose: puts text at the composer's cursor and gives it the keyboard
 * @submit: sends text as a turn, or queues it during one
 * @open_page: opens a page by id
 * @close_page: closes the page that asks
 * @suspend: runs an argument vector with the terminal handed over
 *
 * What a page may ask of the program.  Main loop only.
 */
struct _AiTuiHost
{
	gpointer          data;
	AiConversation *(*get_conversation)(gpointer data);
	AiWorkSession  *(*get_work)        (gpointer data);
	const gchar    *(*get_directory)   (gpointer data);
	AiMinibuffer   *(*get_minibuffer)  (gpointer data);
	AiActions      *(*get_actions)     (gpointer data);
	void            (*message)         (gpointer data, const gchar *text);
	void            (*redraw)          (gpointer data);
	void            (*compose)         (gpointer data, const gchar *text);
	void            (*submit)          (gpointer data, const gchar *text);
	gboolean        (*open_page)       (gpointer data, const gchar *id, const gchar *argument);
	void            (*close_page)      (gpointer data, gpointer page);
	gboolean        (*suspend)         (gpointer data, const gchar * const *argv, GError **error);
};

/**
 * AiTuiPageClass:
 * @id: a stable name ("diff", "agent", "schedules")
 * @title: what the frame says
 * @action: (nullable): the action that opens it (src/keys/ai-action-table.c)
 * @create: makes one; @argument is what followed the action's name
 * @destroy: frees it; cancels what it started
 * @dup_title: (nullable): a title that depends on what is shown
 * @render: (transfer full): every line, wrapped to @width columns.
 *   @cursor_line receives the line to keep in view, or is left alone.
 *   The host scrolls and clips; no I/O in here
 * @key: a key by its name ("j", "RET", "C-d"); %FALSE when it is not the
 *   page's.  The host keeps q, ESC, C-g, paging and the keymap's sequences
 * @click: (nullable): a click on a rendered line and column
 * @hints: (nullable): the keys for the last line, "j/k move  RET open"
 *
 * One kind of page.  The table in tui/ai-tui-pages.c is the registration.
 */
typedef struct
{
	const gchar     *id;
	const gchar     *title;
	const gchar     *action;
	gpointer       (*create)   (AiTuiHost *host, const gchar *argument);
	void           (*destroy)  (gpointer page);
	gchar         *(*dup_title)(gpointer page);
	AiRenderedText *(*render)  (gpointer page, guint width, guint height, guint *cursor_line);
	gboolean       (*key)      (gpointer page, const gchar *key);
	gboolean       (*click)    (gpointer page, guint line, guint column, gboolean twice);
	const gchar     *hints;
} AiTuiPageClass;

const AiTuiPageClass *
ai_tui_page_find(const gchar *id);

/* NULL-terminated, in the order a list shows them. */
const AiTuiPageClass * const *
ai_tui_page_list(void);

G_END_DECLS
