/*
 * ai-tui-core-list.h - The list of sessions down the left side
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Toolkit-free.  The program says what each session is doing; this puts
 * them in order under their projects and draws them.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

typedef enum
{
	AI_TUI_MARK_NONE,
	AI_TUI_MARK_RUNNING,
	AI_TUI_MARK_WAITING,       /* needs you */
	AI_TUI_MARK_FAILED,
	AI_TUI_MARK_UNREAD,
	AI_TUI_MARK_ELSEWHERE      /* open in another terminal or window */
} AiTuiMark;

/*
 * @project: the key sessions are grouped by, as AiWorkSession names it
 * @order: ai_thread_compare()'s place among all of them
 */
typedef struct
{
	gchar             *id;
	gchar             *title;
	gchar             *project;
	gchar             *branch;
	gchar             *provider;
	gint64             updated;
	AiTuiMark          mark;
	AiThreadLifecycle  lifecycle;
	gboolean      outside;      /* text of somebody unknown has reached it */
	gboolean           open;
	gboolean           draft;
	guint              queued;
	guint              order;
} AiTuiListItem;

AiTuiListItem *
ai_tui_list_item_new(const gchar *id);

void
ai_tui_list_item_free(AiTuiListItem *item);

/* By project, a project where its first session would be; in place. */
void
ai_tui_list_sort(GPtrArray *items);

/*
 * (transfer full): the list, @width columns, two lines a session.
 * @lines: (element-type gint): for each line the index of its item, or -1.
 * @spinner: the glyph a running one shows.
 */
AiRenderedText *
ai_tui_list_render(GPtrArray *items, const gchar *current, guint width, gint64 now_us,
                   const gchar *spinner, GArray *lines);

/* The glyph and its style; plain ASCII when the locale has no more. */
const gchar *
ai_tui_mark_glyph(AiTuiMark mark, const gchar *spinner, AiStyleTag *tag);

G_END_DECLS
