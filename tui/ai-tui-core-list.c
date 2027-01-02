/*
 * ai-tui-core-list.c - The list of sessions down the left side
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-core-list.h"
#include "ai-tui-core-text.h"

#include <string.h>

AiTuiListItem *
ai_tui_list_item_new(const gchar *id)
{
	AiTuiListItem *item = g_new0(AiTuiListItem, 1);

	item->id = g_strdup(id);
	item->lifecycle = AI_THREAD_ACTIVE;
	return item;
}

void
ai_tui_list_item_free(AiTuiListItem *item)
{
	g_free(item->id);
	g_free(item->title);
	g_free(item->project);
	g_free(item->branch);
	g_free(item->provider);
	g_free(item);
}

static gint
by_order(gconstpointer a, gconstpointer b)
{
	const AiTuiListItem *x = *(AiTuiListItem * const *)a;
	const AiTuiListItem *y = *(AiTuiListItem * const *)b;

	return x->order < y->order ? -1 : x->order > y->order;
}

static gint
by_group(gconstpointer a, gconstpointer b, gpointer data)
{
	const AiTuiListItem *x = *(AiTuiListItem * const *)a;
	const AiTuiListItem *y = *(AiTuiListItem * const *)b;
	guint p = GPOINTER_TO_UINT(g_hash_table_lookup(data, x->project != NULL ? x->project : ""));
	guint q = GPOINTER_TO_UINT(g_hash_table_lookup(data, y->project != NULL ? y->project : ""));

	if (p != q)
		return p < q ? -1 : 1;
	return by_order(a, b);
}

void
ai_tui_list_sort(GPtrArray *items)
{
	g_autoptr(GHashTable) groups = g_hash_table_new(g_str_hash, g_str_equal);
	guint i;

	g_ptr_array_sort(items, by_order);
	for (i = 0; i < items->len; i++)
	{
		AiTuiListItem *item = g_ptr_array_index(items, i);
		const gchar *project = item->project != NULL ? item->project : "";

		if (!g_hash_table_contains(groups, project))
			g_hash_table_insert(groups, (gpointer)project, GUINT_TO_POINTER(i + 1));
	}
	g_ptr_array_sort_with_data(items, by_group, groups);
}

const gchar *
ai_tui_mark_glyph(AiTuiMark mark, const gchar *spinner, AiStyleTag *tag)
{
	gboolean plain = !g_get_charset(NULL);

	switch (mark)
	{
		case AI_TUI_MARK_RUNNING:
			*tag = AI_STYLE_TOOL_TARGET;
			return spinner != NULL ? spinner : plain ? "*" : "●";
		case AI_TUI_MARK_WAITING:
			*tag = AI_STYLE_TODO_ACTIVE;
			return plain ? "?" : "◆";
		case AI_TUI_MARK_FAILED:
			*tag = AI_STYLE_ERROR;
			return plain ? "x" : "✗";
		case AI_TUI_MARK_UNREAD:
			*tag = AI_STYLE_TOOL_OK;
			/* Not the running one: without colours they would be one. */
			return plain ? "+" : "•";
		case AI_TUI_MARK_ELSEWHERE:
			*tag = AI_STYLE_DIM;
			return plain ? "~" : "◌";
		case AI_TUI_MARK_NONE:
		default:
			*tag = AI_STYLE_DIM;
			return " ";
	}
}

static void
add_line(GArray *lines, gint item)
{
	g_array_append_val(lines, item);
}

static guint
count_group(GPtrArray *items, guint from)
{
	const gchar *project = ((AiTuiListItem *)g_ptr_array_index(items, from))->project;
	guint n = from;

	while (n < items->len && g_strcmp0(((AiTuiListItem *)g_ptr_array_index(items, n))->project, project) == 0)
		n++;
	return n - from;
}

AiRenderedText *
ai_tui_list_render(GPtrArray *items, const gchar *current, guint width, gint64 now_us,
                   const gchar *spinner, GArray *lines)
{
	AiRenderedText *out = ai_rendered_text_new();
	guint i;

	width = MAX(width, 12);
	for (i = 0; i < items->len; i++)
	{
		AiTuiListItem *item = g_ptr_array_index(items, i);
		g_autofree gchar *age = ai_tui_format_age(item->updated, now_us);
		g_autoptr(GString) second = g_string_new(NULL);
		gboolean is_current = g_strcmp0(item->id, current) == 0;
		AiStyleTag tag, title_tag;
		const gchar *glyph;
		gint room;

		if (i == 0 || g_strcmp0(item->project, ((AiTuiListItem *)g_ptr_array_index(items, i - 1))->project) != 0)
		{
			g_autofree gchar *name = ai_project_label_for_path(item->project);
			g_autofree gchar *count = g_strdup_printf("%u", count_group(items, i));

			if (i > 0)
			{
				ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
				add_line(lines, -1);
			}
			ai_tui_append_cell(out, name, (gint)width - (gint)strlen(count) - 1, AI_STYLE_SUBHEADING);
			ai_rendered_text_append_printf(out, AI_STYLE_DIM, " %s\n", count);
			add_line(lines, -1);
		}

		glyph = ai_tui_mark_glyph(item->mark, item->mark == AI_TUI_MARK_RUNNING ? spinner : NULL, &tag);
		title_tag = is_current || item->mark == AI_TUI_MARK_WAITING || item->mark == AI_TUI_MARK_UNREAD
			? AI_STYLE_STRONG : item->open ? AI_STYLE_DEFAULT : AI_STYLE_DIM;
		ai_rendered_text_append(out, glyph, tag);
		ai_rendered_text_append(out, " ", AI_STYLE_DEFAULT);
		room = (gint)width - 2 - (age[0] != '\0' ? (gint)strlen(age) + 1 : 0);
		ai_tui_append_cell(out, item->title != NULL && *item->title != '\0' ? item->title : "New session", room, title_tag);
		if (age[0] != '\0')
			ai_rendered_text_append_printf(out, AI_STYLE_DIM, " %s", age);
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		add_line(lines, (gint)i);

		if (item->mark == AI_TUI_MARK_WAITING)
			g_string_append(second, "needs you");
		if (item->outside)
			g_string_append_printf(second, "%soutside text", second->len > 0 ? ", " : "");
		if (item->lifecycle == AI_THREAD_PINNED)
			g_string_append_printf(second, "%spinned", second->len > 0 ? ", " : "");
		if (item->queued > 0)
			g_string_append_printf(second, "%s%u queued", second->len > 0 ? ", " : "", item->queued);
		if (item->draft && !is_current)
			g_string_append_printf(second, "%sdraft", second->len > 0 ? ", " : "");
		if (item->branch != NULL && *item->branch != '\0')
			g_string_append_printf(second, "%s%s", second->len > 0 ? ", " : "", item->branch);
		else if (second->len == 0 && item->provider != NULL)
			g_string_append(second, item->provider);
		ai_rendered_text_append(out, "  ", AI_STYLE_DEFAULT);
		ai_tui_append_cell(out, second->str, (gint)width - 2,
			item->mark == AI_TUI_MARK_WAITING ? AI_STYLE_TODO_ACTIVE : AI_STYLE_DIM);
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		add_line(lines, (gint)i);
	}
	return out;
}
