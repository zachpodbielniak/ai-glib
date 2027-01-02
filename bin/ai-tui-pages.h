/*
 * ai-tui-pages.h - The host of the pages, and the queue's own page
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Pages are a stack.  The top one is drawn beside the conversation when
 * there is room and over it when there is not; it scrolls, and it has the
 * keyboard until it gives it back.  What a page is is in
 * tui/ai-tui-page.h; the ones of other files are in tui/ai-tui-pages.c.
 */

#pragma once

#include "ai-tui-app.h"

static PageView *
page_top(App *app)
{
	return app->pages->len > 0 ? g_ptr_array_index(app->pages, app->pages->len - 1) : NULL;
}

static void
page_view_free(PageView *view)
{
	if (view->klass->destroy != NULL)
		view->klass->destroy(view->page);
	g_clear_pointer(&view->rendered, ai_rendered_text_unref);
	g_free(view);
}

/* ================================================================
 * The queue: reorder, edit, send now, remove
 * ================================================================ */

typedef struct
{
	App   *app;
	guint  selected;
} QueuePage;

static gpointer
queue_page_create(AiTuiHost *host, const gchar *argument)
{
	QueuePage *page = g_new0(QueuePage, 1);

	page->app = host->data;
	/* Nothing is sent from under the hands of whoever sorts it. */
	ai_prompt_queue_set_paused(page->app->s->queue, TRUE);
	return page;
}

static void
queue_page_destroy(gpointer data)
{
	QueuePage *page = data;
	App *app = page->app;

	if (app->running && app->s != NULL && app->s->queue_edit < 0)
	{
		ai_prompt_queue_set_paused(app->s->queue, FALSE);
		if (!app->s->queue_blocked)
			session_flush_queue(app->s);
	}
	g_free(page);
}

static AiRenderedText *
queue_page_render(gpointer data, guint width, guint height, guint *cursor_line)
{
	QueuePage *page = data;
	AiPromptQueue *queue = page->app->s->queue;
	guint n = ai_prompt_queue_get_length(queue), i;
	AiRenderedText *out = ai_rendered_text_new();

	page->selected = MIN(page->selected, n > 0 ? n - 1 : 0);
	ai_rendered_text_append(out, "Sending is paused while this is open.\n\n", AI_STYLE_DIM);
	if (n == 0)
		ai_rendered_text_append(out, "No queued messages.\n", AI_STYLE_DEFAULT);
	for (i = 0; i < n; i++)
	{
		GList *images = NULL;
		const gchar *text = ai_prompt_queue_get(queue, i, &images);
		g_autofree gchar *line = ai_tui_clean_line(text);
		g_autofree gchar *fitted = ai_tui_fit(line, (gint)width - 6);

		if (i == page->selected)
			*cursor_line = ai_tui_count_lines(out);
		ai_rendered_text_append_printf(out, AI_STYLE_TOOL_NAME, "%s%2u. ", i == page->selected ? "> " : "  ", i + 1);
		ai_rendered_text_append_printf(out, i == page->selected ? AI_STYLE_STRONG : AI_STYLE_DEFAULT, "%s\n", fitted);
		if (images != NULL)
			ai_rendered_text_append_printf(out, AI_STYLE_DIM, "      %u attachment%s\n", g_list_length(images),
				images->next != NULL ? "s" : "");
	}
	return out;
}

/* The library's queue has no "move": take out what is between and put it
 * back in the new order. */
static void
queue_move(Session *s, guint from, guint to)
{
	AiPromptQueue *queue = s->queue;
	g_autoptr(GPtrArray) texts = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) images = g_ptr_array_new();
	guint n = ai_prompt_queue_get_length(queue), i;
	gpointer text, pictures;

	for (i = 0; i < n; i++)
	{
		GList *each = NULL;

		g_ptr_array_add(texts, ai_prompt_queue_get(queue, i, &each) != NULL
			? g_strdup(ai_prompt_queue_get(queue, i, NULL)) : g_strdup(""));
		g_ptr_array_add(images, g_list_copy_deep(each, (GCopyFunc)(void (*)(void))g_object_ref, NULL));
	}
	text = g_strdup(g_ptr_array_index(texts, from));
	pictures = g_ptr_array_index(images, from);
	g_ptr_array_remove_index(texts, from);
	g_ptr_array_remove_index(images, from);
	g_ptr_array_insert(texts, (gint)to, text);
	g_ptr_array_insert(images, (gint)to, pictures);
	ai_prompt_queue_clear(queue);
	for (i = 0; i < texts->len; i++)
	{
		GList *each = g_ptr_array_index(images, i);

		ai_prompt_queue_push(queue, g_ptr_array_index(texts, i), each,
			((gchar *)g_ptr_array_index(texts, i))[0] == '/', NULL);
		g_list_free_full(each, g_object_unref);
	}
	session_queue_changed(s);
}

static gboolean
queue_page_key(gpointer data, const gchar *key)
{
	QueuePage *page = data;
	App *app = page->app;
	Session *s = app->s;
	guint n = ai_prompt_queue_get_length(s->queue);

	if (g_str_equal(key, "Up") || g_str_equal(key, "k") || g_str_equal(key, "C-p"))
		page->selected -= page->selected > 0;
	else if (g_str_equal(key, "Down") || g_str_equal(key, "j") || g_str_equal(key, "C-n"))
		page->selected += page->selected + 1 < n;
	else if (n == 0)
		return FALSE;
	else if (g_str_equal(key, "K") || g_str_equal(key, "M-Up"))
	{
		if (page->selected > 0)
		{
			queue_move(s, page->selected, page->selected - 1);
			page->selected--;
		}
	}
	else if (g_str_equal(key, "J") || g_str_equal(key, "M-Down"))
	{
		if (page->selected + 1 < n)
		{
			queue_move(s, page->selected, page->selected + 1);
			page->selected++;
		}
	}
	else if (g_str_equal(key, "d") || g_str_equal(key, "Delete"))
	{
		ai_prompt_queue_remove(s->queue, page->selected);
		session_queue_changed(s);
	}
	else if (g_str_equal(key, "s"))
	{
		/* To the front, and the running turn makes way. */
		queue_move(s, page->selected, 0);
		s->interrupting = app_is_busy(s);
		page_close(app, page);
		if (app_is_busy(s))
			session_stop(s);
		return TRUE;
	}
	else if (g_str_equal(key, "RET") || g_str_equal(key, "e"))
	{
		guint at = page->selected;

		s->queue_draft = g_strdup(s->draft.text->str);
		s->queue_cursor = s->draft.cursor;
		s->queue_attachments = g_steal_pointer(&s->attachments);
		s->queue_edit = (gint)at;
		ai_tui_composer_set(&s->draft, ai_prompt_queue_get(s->queue, at, NULL));
		page_close(app, page);
		app_message(app, "Editing a queued message: Enter saves, Escape cancels; its attachments stay");
		return TRUE;
	}
	else
		return FALSE;
	return TRUE;
}

static const AiTuiPageClass QUEUE_PAGE = {
	"queue", "QUEUED MESSAGES", "edit-queue", queue_page_create, queue_page_destroy, NULL, queue_page_render,
	queue_page_key, NULL, "RET edit  K/J move  s send now  d remove  q close"
};

/* ================================================================
 * The host
 * ================================================================ */

static const AiTuiPageClass *
page_class(const gchar *id)
{
	return g_strcmp0(id, QUEUE_PAGE.id) == 0 ? &QUEUE_PAGE : ai_tui_page_find(id);
}

static gboolean
page_open(App *app, const gchar *id, const gchar *argument)
{
	const AiTuiPageClass *klass = page_class(id);
	PageView *view;
	guint i;

	if (klass == NULL || app->dump_loop != NULL)
		return FALSE;
	/* One of a kind: the same page again is that page, made anew. */
	for (i = 0; i < app->pages->len; i++)
		if (((PageView *)g_ptr_array_index(app->pages, i))->klass == klass)
		{
			g_ptr_array_remove_index(app->pages, i);
			break;
		}
	view = g_new0(PageView, 1);
	view->klass = klass;
	view->app = app;
	view->follow_cursor = TRUE;
	view->page = klass->create(&app->host, argument);
	if (view->page == NULL)
	{
		g_free(view);
		app_schedule_redraw(app);
		return FALSE;
	}
	g_ptr_array_add(app->pages, view);
	app->page_focus = TRUE;
	app->ask_focus = FALSE;
	completion_close(app->s);
	ai_actions_reset(app->actions);
	app_schedule_redraw(app);
	return TRUE;
}

static void
page_close(App *app, gpointer page)
{
	guint i;

	for (i = 0; i < app->pages->len; i++)
		if (((PageView *)g_ptr_array_index(app->pages, i))->page == page || page == NULL)
		{
			g_ptr_array_remove_index(app->pages, page == NULL ? app->pages->len - 1 : i);
			break;
		}
	app->page_focus = app->pages->len > 0 && app->page_focus;
	if (app->pages->len == 0)
		asks_show(app);
	app_schedule_redraw(app);
}

/* Lays the top page out for the rectangle it has, and keeps its cursor in
 * view. */
static void
page_layout(App *app, PageView *view, guint width, guint height)
{
	guint cursor = G_MAXUINT, n;

	g_clear_pointer(&view->rendered, ai_rendered_text_unref);
	view->rendered = view->klass->render(view->page, width, height, &cursor);
	if (view->rendered == NULL)
		view->rendered = ai_rendered_text_new();
	n = ai_tui_count_lines(view->rendered);
	if (cursor != G_MAXUINT && cursor != view->cursor)
		view->follow_cursor = TRUE;
	view->cursor = cursor;
	if (view->follow_cursor && cursor != G_MAXUINT && height > 0)
	{
		if (cursor < view->scroll)
			view->scroll = cursor;
		else if (cursor >= view->scroll + height)
			view->scroll = cursor - height + 1;
	}
	view->scroll = MIN(view->scroll, n > height ? n - height : 0);
}

static void
page_scroll(PageView *view, gint delta)
{
	view->follow_cursor = FALSE;
	view->scroll = (guint)MAX(0, (gint)view->scroll + delta);
}

/* TRUE when the key was the page's or the host's. */
static gboolean
page_key(App *app, const gchar *key)
{
	PageView *view = page_top(app);
	gint height = MAX(1, app->page.h - 2);

	if (view == NULL)
		return FALSE;
	app_schedule_redraw(app);
	if (view->klass->key != NULL && view->klass->key(view->page, key))
	{
		if (page_top(app) == view)
			view->follow_cursor = TRUE;
		return TRUE;
	}
	if (g_str_equal(key, "q") || g_str_equal(key, "ESC") || g_str_equal(key, "C-g"))
		page_close(app, view->page);
	else if (g_str_equal(key, "Page_Down") || g_str_equal(key, "SPC"))
		page_scroll(view, height - 1);
	else if (g_str_equal(key, "Page_Up") || g_str_equal(key, "DEL") || g_str_equal(key, "S-SPC"))
		page_scroll(view, 1 - height);
	else if (g_str_equal(key, "Down") || g_str_equal(key, "j"))
		page_scroll(view, 1);
	else if (g_str_equal(key, "Up") || g_str_equal(key, "k"))
		page_scroll(view, -1);
	else if (g_str_equal(key, "Home") || g_str_equal(key, "g"))
		page_scroll(view, -(gint)view->scroll);
	else if (g_str_equal(key, "End") || g_str_equal(key, "G"))
		page_scroll(view, (gint)ai_tui_count_lines(view->rendered));
	else
		return FALSE;
	return TRUE;
}

/* ---- what a page may ask of the program ---- */

static AiConversation *
host_get_conversation(gpointer data)
{
	return ((App *)data)->s->conversation;
}

static AiWorkSession *
host_get_work(gpointer data)
{
	return ((App *)data)->s->work;
}

static const gchar *
host_get_directory(gpointer data)
{
	return ai_conversation_get_working_directory(((App *)data)->s->conversation);
}

static AiMinibuffer *
host_get_minibuffer(gpointer data)
{
	return ((App *)data)->minibuffer;
}

static AiActions *
host_get_actions(gpointer data)
{
	return ((App *)data)->actions;
}

static void
host_message(gpointer data, const gchar *text)
{
	app_message(data, "%s", text);
}

static void
host_redraw(gpointer data)
{
	app_schedule_redraw(data);
}

static void
host_compose(gpointer data, const gchar *text)
{
	App *app = data;

	ai_tui_composer_insert(&app->s->draft, text);
	composer_changed(app->s);
	app->page_focus = FALSE;
	app->ask_focus = FALSE;
	app->normal = FALSE;
}

static void
host_submit(gpointer data, const gchar *text)
{
	App *app = data;

	if (app_is_busy(app->s))
	{
		if (session_enqueue(app->s, text, NULL))
			app_message(app, "Queued: a turn is running");
	}
	else
		session_send_text(app->s, text, FALSE);
}

static gboolean
host_open_page(gpointer data, const gchar *id, const gchar *argument)
{
	return page_open(data, id, argument);
}

static void
host_close_page(gpointer data, gpointer page)
{
	page_close(data, page);
}

static gboolean
host_suspend(gpointer data, const gchar * const *argv, GError **error)
{
	gint status = 0;

	return term_suspend(data, argv, &status, error) && g_spawn_check_wait_status(status, error);
}

static void
pages_init(App *app)
{
	app->pages = g_ptr_array_new_with_free_func((GDestroyNotify)page_view_free);
	app->host.data = app;
	app->host.get_conversation = host_get_conversation;
	app->host.get_work = host_get_work;
	app->host.get_directory = host_get_directory;
	app->host.get_minibuffer = host_get_minibuffer;
	app->host.get_actions = host_get_actions;
	app->host.message = host_message;
	app->host.redraw = host_redraw;
	app->host.compose = host_compose;
	app->host.submit = host_submit;
	app->host.open_page = host_open_page;
	app->host.close_page = host_close_page;
	app->host.suspend = host_suspend;
}
