/*
 * ai-gui-chat.c - The transcript, on screen
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One row for each block, recycled.  What a row has to know about its
 * neighbours (a new day above it, the end of a turn below it, the cursor)
 * is given to the rows that are bound, here, and never kept in the model.
 *
 * Following is a decision the reader makes by scrolling: the view stays at
 * the end until somebody goes up, and again once they come back.  Only a
 * value that somebody changed counts for that.  A row that grew does not.
 */

#include <string.h>

#include "ai-gui-block-row.h"
#include "ai-gui-chat.h"
#include "ai-gui-content.h"
#include "ai-gui-minimap.h"
#include "ai-gui-panel.h"
#include "ai-gui-preview.h"
#include "ai-gui-html.h"
#include "ai-gui-i18n.h"
#include "ai-gui-style.h"
#include "ai-gui-voice.h"

#define BOTTOM_SLACK    (40.0)
#define SEARCH_SLICE_US (4000)

struct _AiGuiChatView
{
	GtkWidget parent_instance;

	GtkWidget *box;
	GtkWidget *overlay;
	GtkWidget *scroller;
	GtkWidget *list;
	GtkWidget *minimap;
	GtkWidget *status;
	GtkWidget *spinner;
	GtkWidget *activity_label;
	GtkWidget *jump;            /* turns up and down, and the newest */
	GtkWidget *empty;
	GtkWidget *toolbar;
	GtkWidget *toolbar_copy;
	GtkWidget *toolbar_quote;
	GtkWidget *toolbar_edit;
	GtkWidget *toolbar_read;
	GtkWidget *toolbar_more;
	GtkWidget *quote_pill;      /* beside text that was selected */
	GtkWidget *menu;

	GtkSelectionModel *selection;
	GPtrArray         *rows;    /* the bound rows, not referenced */

	AiGuiSession *session;
	AiTranscript *transcript;
	AiTurnIndex  *turns;
	gchar        *directory;

	AiViewBlock   *selected;
	AiGuiBlockRow *toolbar_row; /* not referenced: cleared when unbound */
	AiGuiBlockRow *quote_row;

	/* ---- the search ---- */
	gchar   *needle;
	gchar   *needle_folded;
	GArray  *hits;              /* of guint: positions, ascending */
	gint     hit;
	guint    search_at;         /* blocks left to look at, from the end */
	GSource *search_source;

	GSource *tick;
	guint    follow_tick;
	guint    sync_tick;

	gulong items_id;
	gulong busy_id;
	gulong          history_id;
	AiConversation *conversation;   /* whose history is watched */
	gulong activity_id;
	gulong turns_id;
	gulong turn_changed_id;

	gdouble  seen_upper;        /* when the value changed last */
	gdouble  seen_page;
	gboolean follow;
	gboolean moving;            /* this changes the value, nobody else */
};

G_DEFINE_FINAL_TYPE(AiGuiChatView, ai_gui_chat_view, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_NOTICE,
	SIGNAL_SEARCH_CHANGED,
	SIGNAL_ACTION,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void chat_sync_status(AiGuiChatView *self);
static void chat_queue_sync(AiGuiChatView *self);
static void chat_show_toolbar(AiGuiChatView *self, AiGuiBlockRow *row);

/* ================================================================
 * Helpers
 * ================================================================ */

static void
chat_run(
	AiGuiChatView *self,
	const gchar   *line
){
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));
	AiActions *actions = AI_GUI_IS_WINDOW(root) ? ai_gui_window_get_actions(AI_GUI_WINDOW(root)) : NULL;

	if (self->session == NULL)
	{
		if (g_str_has_prefix(line, "copy-block") && self->selected != NULL)
		{
			g_autofree gchar *text = ai_gui_block_dup_text(self->selected, AI_EXPORT_FORMAT_TEXT);

			gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(self)), text);
			return;
		}
		g_signal_emit(self, signals[SIGNAL_ACTION], 0, line);
		return;
	}
	if (actions != NULL)
		ai_actions_run(actions, line);
}

static gboolean
chat_has_action(
	AiGuiChatView *self,
	const gchar   *name
){
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));
	AiActions *actions = AI_GUI_IS_WINDOW(root) ? ai_gui_window_get_actions(AI_GUI_WINDOW(root)) : NULL;

	return actions != NULL && ai_actions_has(actions, name);
}

void
ai_gui_chat_view_notice(
	AiGuiChatView *self,
	const gchar   *format,
	...
){
	g_autofree gchar *text = NULL;
	va_list args;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));
	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	g_signal_emit(self, signals[SIGNAL_NOTICE], 0, text);
	if (AI_GUI_IS_WINDOW(gtk_widget_get_root(GTK_WIDGET(self))))
		ai_gui_window_toast(AI_GUI_WINDOW(gtk_widget_get_root(GTK_WIDGET(self))), "%s", text);
}

static guint
chat_n_blocks(AiGuiChatView *self)
{
	return self->transcript != NULL ? ai_transcript_get_n_blocks(self->transcript) : 0;
}

/* Where @block is, or -1.  From the end: what is used is mostly new. */
static gint
chat_position_of(
	AiGuiChatView *self,
	AiViewBlock   *block
){
	guint i;

	for (i = chat_n_blocks(self); i > 0; i--)
		if (ai_transcript_get_block(self->transcript, i - 1) == block)
			return (gint)i - 1;
	return -1;
}

/* A block that only says something between others is stepped over. */
static gboolean
chat_can_select(AiViewBlock *block)
{
	return !AI_IS_VIEW_STATUS_BLOCK(block) ||
	       ai_view_status_block_get_status_kind(AI_VIEW_STATUS_BLOCK(block)) == AI_VIEW_STATUS_ERROR;
}

/* ================================================================
 * Opening a file that is named in the text
 * ================================================================ */

typedef struct
{
	gchar *directory;
	gchar *reference;
	guint  line;
} OpenFile;

static void
open_file_free(gpointer data)
{
	OpenFile *open = data;

	g_free(open->directory);
	g_free(open->reference);
	g_free(open);
}

static void
open_file_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	OpenFile *open = data;

	g_task_return_pointer(task, ai_gui_content_resolve_path(open->directory, open->reference), g_free);
}

static void
on_file_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AiGuiChatView *self = AI_GUI_CHAT_VIEW(source);
	OpenFile *open = g_task_get_task_data(G_TASK(result));
	g_autofree gchar *path = g_task_propagate_pointer(G_TASK(result), NULL);
	g_autofree gchar *line = NULL;

	if (gtk_widget_get_root(GTK_WIDGET(self)) == NULL)
		return;
	if (path == NULL)
	{
		ai_gui_chat_view_notice(self, _("There is no file %s here"), open->reference);
		return;
	}
	/* The files panel when there is one, and a look at it otherwise. */
	if (ai_gui_panel_find("files") != NULL && AI_GUI_IS_WINDOW(gtk_widget_get_root(GTK_WIDGET(self))))
	{
		const gchar *shown = path;

		/* It counts from the project's folder. */
		if (self->directory != NULL && g_str_has_prefix(path, self->directory) &&
		    path[strlen(self->directory)] == '/')
			shown = path + strlen(self->directory) + 1;
		if (!g_path_is_absolute(shown))
		{
			line = g_strdup_printf("%s:%u", shown, MAX(open->line, 1));
			ai_gui_window_open_panel(AI_GUI_WINDOW(gtk_widget_get_root(GTK_WIDGET(self))), "files", line);
			return;
		}
	}
	ai_gui_preview_present_file_at(GTK_WIDGET(self), path, open->line);
}

static void
on_row_open_file(
	AiGuiBlockRow *row,
	const gchar   *reference,
	guint          line,
	gpointer       user_data
){
	AiGuiChatView *self = user_data;
	g_autoptr(GTask) task = NULL;
	OpenFile *open;

	if (reference == NULL)
		return;
	open = g_new0(OpenFile, 1);
	open->directory = g_strdup(self->directory);
	open->reference = g_strdup(reference);
	open->line = line;
	task = g_task_new(self, NULL, on_file_resolved, NULL);
	g_task_set_task_data(task, open, open_file_free);
	g_task_run_in_thread(task, open_file_thread);
}

/* ================================================================
 * The rows
 * ================================================================ */

static gchar *
day_words(gint64 time_us)
{
	g_autoptr(GDateTime) then = g_date_time_new_from_unix_local(time_us / G_USEC_PER_SEC);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) before = g_date_time_add_days(now, -1);

	if (then == NULL)
		return NULL;
	if (g_date_time_get_year(then) == g_date_time_get_year(now))
	{
		if (g_date_time_get_day_of_year(then) == g_date_time_get_day_of_year(now))
			return g_strdup(_("Today"));
		if (g_date_time_get_year(before) == g_date_time_get_year(then) &&
		    g_date_time_get_day_of_year(then) == g_date_time_get_day_of_year(before))
			return g_strdup(_("Yesterday"));
		return g_date_time_format(then, "%A, %-d %B");
	}
	return g_date_time_format(then, "%A, %-d %B %Y");
}

static gboolean
same_day(
	gint64 a,
	gint64 b
){
	g_autoptr(GDateTime) one = g_date_time_new_from_unix_local(a / G_USEC_PER_SEC);
	g_autoptr(GDateTime) two = g_date_time_new_from_unix_local(b / G_USEC_PER_SEC);

	return one != NULL && two != NULL && g_date_time_get_year(one) == g_date_time_get_year(two) &&
	       g_date_time_get_day_of_year(one) == g_date_time_get_day_of_year(two);
}

/* What stands above and below the block at @position. */
static void
chat_sync_row(
	AiGuiChatView *self,
	AiGuiBlockRow *row
){
	AiViewBlock *block = ai_gui_block_row_get_block(row);
	guint position = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(row), "ai-position"));
	g_autofree gchar *divider = NULL;
	g_autofree gchar *footer = NULL;
	gint64 created;
	gint turn;

	if (block == NULL || self->transcript == NULL)
		return;
	if (ai_transcript_get_block(self->transcript, position) != block)
	{
		gint found = chat_position_of(self, block);

		if (found < 0)
			return;
		position = (guint)found;
		g_object_set_data(G_OBJECT(row), "ai-position", GUINT_TO_POINTER(position));
	}
	created = ai_view_block_get_created_at(block);

	/* The first day is said when it is not this one. */
	if (created > 0)
	{
		gint64 before = 0;
		guint i;

		for (i = position; i > 0 && before == 0 && position - i < 8; i--)
			before = ai_view_block_get_created_at(ai_transcript_get_block(self->transcript, i - 1));
		if (before > 0 ? !same_day(before, created) : position == 0 && !same_day(created, g_get_real_time()))
			divider = day_words(created);
	}

	turn = self->turns != NULL ? ai_turn_index_find(self->turns, position) : -1;
	if (AI_IS_VIEW_TURN_BLOCK(block) && created > 0)
	{
		g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(created / G_USEC_PER_SEC);

		footer = when != NULL ? ai_gui_format_clock(when) : NULL;
	}
	/* A line that only says what was done needs no time under it. */
	else if (turn >= 0 && !(AI_IS_VIEW_STATUS_BLOCK(block) &&
		ai_view_status_block_get_status_kind(AI_VIEW_STATUS_BLOCK(block)) == AI_VIEW_STATUS_INFO))
	{
		AiTurn *at = ai_turn_index_get_turn(self->turns, (guint)turn);

		if (ai_turn_get_position(at) + ai_turn_get_n_blocks(at) == position + 1 && !ai_turn_get_running(at))
		{
			footer = ai_turn_dup_summary(at);
			/* "0.0s" is what a turn without a clock took. */
			if (*footer == '\0' || g_str_equal(footer, "0.0s"))
				g_clear_pointer(&footer, g_free);
		}
	}
	ai_gui_block_row_set_undo(row, self->session != NULL && AI_IS_VIEW_STATUS_BLOCK(block) &&
		g_str_has_prefix(ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(block)) != NULL
			? ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(block)) : "", "Conversation compacted") &&
		ai_conversation_can_undo_compaction(ai_gui_session_get_conversation(self->session)));
	ai_gui_block_row_set_context(row, divider, footer);
	ai_gui_block_row_set_cursor(row, block == self->selected);
	ai_gui_block_row_set_needle(row, self->needle);
}

static gboolean
on_sync_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	AiGuiChatView *self = AI_GUI_CHAT_VIEW(widget);
	guint i;

	self->sync_tick = 0;
	for (i = 0; i < self->rows->len; i++)
		chat_sync_row(self, g_ptr_array_index(self->rows, i));
	return G_SOURCE_REMOVE;
}

/* The rows on screen, once before the next frame. */
static void
chat_queue_sync(AiGuiChatView *self)
{
	if (self->sync_tick == 0)
		self->sync_tick = gtk_widget_add_tick_callback(GTK_WIDGET(self), on_sync_tick, NULL, NULL);
}

static void
on_row_notice(
	AiGuiBlockRow *row,
	const gchar   *text,
	gpointer       user_data
){
	ai_gui_chat_view_notice(user_data, "%s", text);
}

static void
on_row_action(
	AiGuiBlockRow *row,
	const gchar   *line,
	gpointer       user_data
){
	AiGuiChatView *self = user_data;

	if (g_strcmp0(line, "stop") != 0)
		ai_gui_chat_view_select(self, ai_gui_block_row_get_block(row));
	chat_run(self, line);
}

/* ---- "Quote", where the selection ended ---- */

static void
on_row_selection_changed(
	AiGuiBlockRow *row,
	gpointer       user_data
){
	AiGuiChatView *self = user_data;
	g_autoptr(AiQuote) quote = ai_gui_block_row_dup_quote(row);

	self->quote_row = quote != NULL && self->session != NULL ? row : NULL;
	gtk_widget_set_visible(self->quote_pill, self->quote_row != NULL);
	gtk_widget_queue_allocate(self->overlay);
}

static void
on_quote_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiChatView *self = user_data;

	if (self->quote_row != NULL)
		ai_gui_chat_view_select(self, ai_gui_block_row_get_block(self->quote_row));
	chat_run(self, "quote-block");
	gtk_widget_set_visible(self->quote_pill, FALSE);
}

static void
on_ask_aside_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiChatView *self = user_data;

	if (self->quote_row != NULL)
		ai_gui_chat_view_select(self, ai_gui_block_row_get_block(self->quote_row));
	chat_run(self, "side-question");
	gtk_widget_set_visible(self->quote_pill, FALSE);
}

static void
on_item_setup(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	GtkWidget *row = ai_gui_block_row_new();

	g_signal_connect(row, "open-file", G_CALLBACK(on_row_open_file), user_data);
	g_signal_connect(row, "notice", G_CALLBACK(on_row_notice), user_data);
	g_signal_connect(row, "action", G_CALLBACK(on_row_action), user_data);
	g_signal_connect(row, "selection-changed", G_CALLBACK(on_row_selection_changed), user_data);
	gtk_list_item_set_child(GTK_LIST_ITEM(object), row);
	gtk_list_item_set_activatable(GTK_LIST_ITEM(object), FALSE);
	gtk_list_item_set_focusable(GTK_LIST_ITEM(object), FALSE);
}

static void
on_item_bind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	AiGuiChatView *self = user_data;
	GtkListItem *item = GTK_LIST_ITEM(object);
	GtkWidget *child = gtk_list_item_get_child(item);
	gpointer block = gtk_list_item_get_item(item);

	if (child == NULL || !AI_IS_VIEW_BLOCK(block))
		return;
	g_object_set_data(G_OBJECT(child), "ai-position", GUINT_TO_POINTER(gtk_list_item_get_position(item)));
	ai_gui_block_row_set_directory(AI_GUI_BLOCK_ROW(child), self->directory);
	ai_gui_block_row_set_block(AI_GUI_BLOCK_ROW(child), block);
	g_ptr_array_add(self->rows, child);
	chat_sync_row(self, AI_GUI_BLOCK_ROW(child));
}

/* A row holds a handler on the block it shows.  A recycled one that kept
 * it would draw itself with somebody else's block. */
static void
on_item_unbind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	AiGuiChatView *self = user_data;
	GtkWidget *child = gtk_list_item_get_child(GTK_LIST_ITEM(object));

	if (child == NULL)
		return;
	g_ptr_array_remove_fast(self->rows, child);
	if (self->toolbar_row == (gpointer)child)
		chat_show_toolbar(self, NULL);
	if (self->quote_row == (gpointer)child)
	{
		self->quote_row = NULL;
		gtk_widget_set_visible(self->quote_pill, FALSE);
	}
	ai_gui_block_row_set_block(AI_GUI_BLOCK_ROW(child), NULL);
}

/* ================================================================
 * Scrolling and following
 * ================================================================ */

static GtkAdjustment *
chat_adjustment(AiGuiChatView *self)
{
	return gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroller));
}

static gboolean
chat_at_bottom(AiGuiChatView *self)
{
	GtkAdjustment *a = chat_adjustment(self);

	return gtk_adjustment_get_value(a) + gtk_adjustment_get_page_size(a) >=
	       gtk_adjustment_get_upper(a) - BOTTOM_SLACK;
}

static void
chat_jump_to_end(AiGuiChatView *self)
{
	GtkAdjustment *a = chat_adjustment(self);

	self->moving = TRUE;
	gtk_adjustment_set_value(a, gtk_adjustment_get_upper(a) - gtk_adjustment_get_page_size(a));
	self->moving = FALSE;
}

/* A list view learns how tall its rows are as it shows them, so the end
 * moves while going to it: a few frames until it stays. */
static gboolean
on_follow_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	AiGuiChatView *self = AI_GUI_CHAT_VIEW(widget);
	GtkAdjustment *a = chat_adjustment(self);
	gdouble end = gtk_adjustment_get_upper(a) - gtk_adjustment_get_page_size(a);
	guint *left = user_data;

	/* Where it is first, and only then whether it is done: the list can
	 * have grown after the last look. */
	if (self->follow && gtk_adjustment_get_value(a) < end - 0.5)
	{
		chat_jump_to_end(self);
		*left = MAX(*left, 3);
		return G_SOURCE_CONTINUE;
	}
	if (!self->follow || *left == 0)
	{
		self->follow_tick = 0;
		return G_SOURCE_REMOVE;
	}
	(*left)--;
	return G_SOURCE_CONTINUE;
}

static void
chat_queue_follow(AiGuiChatView *self)
{
	guint *left;

	if (!self->follow || self->follow_tick != 0)
		return;
	left = g_new(guint, 1);
	*left = 4;
	self->follow_tick = gtk_widget_add_tick_callback(GTK_WIDGET(self), on_follow_tick, left, g_free);
}

void
ai_gui_chat_view_scroll_to_bottom(AiGuiChatView *self)
{
	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	self->follow = TRUE;
	gtk_widget_set_visible(self->jump, FALSE);
	if (chat_n_blocks(self) > 0)
		gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), chat_n_blocks(self) - 1, GTK_LIST_SCROLL_NONE, NULL);
	chat_jump_to_end(self);
	chat_queue_follow(self);
}

void
ai_gui_chat_view_scroll(
	AiGuiChatView *self,
	gdouble        pages,
	gint           lines
){
	GtkAdjustment *a;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));
	a = chat_adjustment(self);
	gtk_adjustment_set_value(a, gtk_adjustment_get_value(a) +
		pages * gtk_adjustment_get_page_size(a) + lines * 40.0);
}

/* The bound row at @y of the list, or the nearest above it. */
static AiGuiBlockRow *
chat_row_at(
	AiGuiChatView *self,
	gdouble        y
){
	guint i;

	for (i = 0; i < self->rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(self->rows, i);
		graphene_rect_t bounds;

		if (gtk_widget_get_mapped(row) && gtk_widget_compute_bounds(row, self->scroller, &bounds) &&
		    y >= bounds.origin.y && y < bounds.origin.y + bounds.size.height)
			return AI_GUI_BLOCK_ROW(row);
	}
	return NULL;
}

/* Which turn is being read: the one a third of the way down. */
static void
chat_sync_minimap(AiGuiChatView *self)
{
	AiGuiBlockRow *row;

	if (self->turns == NULL || !gtk_widget_get_visible(self->minimap))
		return;
	row = chat_row_at(self, gtk_widget_get_height(self->scroller) / 3.0);
	if (row != NULL)
		ai_gui_minimap_set_current(AI_GUI_MINIMAP(self->minimap), ai_turn_index_find(self->turns,
			GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(row), "ai-position"))));
}

static void
on_value_changed(
	GtkAdjustment *adjustment,
	gpointer       user_data
){
	AiGuiChatView *self = user_data;
	gboolean at_bottom = chat_at_bottom(self);
	gboolean same = gtk_adjustment_get_upper(adjustment) == self->seen_upper &&
		gtk_adjustment_get_page_size(adjustment) == self->seen_page;

	/* A value that changes together with what there is to see was moved by
	 * the list or by the window's size, and by nobody. */
	self->seen_upper = gtk_adjustment_get_upper(adjustment);
	self->seen_page = gtk_adjustment_get_page_size(adjustment);
	if (!self->moving && same)
		self->follow = at_bottom;
	else if (self->follow)
		chat_queue_follow(self);
	gtk_widget_set_visible(self->jump, !at_bottom && !self->follow);
	chat_show_toolbar(self, NULL);
	gtk_widget_set_visible(self->quote_pill, FALSE);
	chat_sync_minimap(self);
}

/* It grew, or the window did: nobody decided anything. */
static void
on_extent_changed(
	GtkAdjustment *adjustment,
	gpointer       user_data
){
	AiGuiChatView *self = user_data;

	if (self->follow)
		chat_queue_follow(self);
	else
		gtk_widget_set_visible(self->jump, !chat_at_bottom(self));
}

static void
on_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	AiGuiChatView *self = user_data;

	gtk_widget_set_visible(self->empty, g_list_model_get_n_items(model) == 0);
	if (removed > 0 && self->selected != NULL && chat_position_of(self, self->selected) < 0)
		g_clear_object(&self->selected);

	/* What was asked just now is looked at, wherever the view was. */
	if (added > 0 && position + added == g_list_model_get_n_items(model) &&
	    AI_IS_VIEW_TURN_BLOCK(ai_transcript_get_block(self->transcript, position + added - 1)) &&
	    self->session != NULL && ai_gui_session_get_busy(self->session))
		self->follow = TRUE;
	chat_queue_sync(self);
	chat_queue_follow(self);
}

/* ================================================================
 * The cursor
 * ================================================================ */

AiViewBlock *
ai_gui_chat_view_get_selected(AiGuiChatView *self)
{
	g_return_val_if_fail(AI_GUI_IS_CHAT_VIEW(self), NULL);
	return self->selected;
}

void
ai_gui_chat_view_select(
	AiGuiChatView *self,
	AiViewBlock   *block
){
	guint i;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	g_set_object(&self->selected, block);
	for (i = 0; i < self->rows->len; i++)
	{
		AiGuiBlockRow *row = g_ptr_array_index(self->rows, i);

		ai_gui_block_row_set_cursor(row, block != NULL && ai_gui_block_row_get_block(row) == block);
	}
	if (block == NULL)
		chat_show_toolbar(self, NULL);
}

/* To @position, with the cursor on it and it on screen. */
static void
chat_select_position(
	AiGuiChatView *self,
	guint          position
){
	AiViewBlock *block = ai_transcript_get_block(self->transcript, position);

	if (block == NULL)
		return;
	if (position + 1 < chat_n_blocks(self))
		self->follow = FALSE;
	gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), position, GTK_LIST_SCROLL_NONE, NULL);
	ai_gui_chat_view_select(self, block);
	{
		/* For a screen reader: where the cursor is now. */
		g_autofree gchar *words = ai_gui_block_dup_text(block, AI_EXPORT_FORMAT_TEXT);

		if (words != NULL)
		{
			g_autofree gchar *start = g_utf8_substring(words, 0, MIN(g_utf8_strlen(words, -1), 200));

			gtk_accessible_announce(GTK_ACCESSIBLE(self), start, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
		}
	}
}

/* Where the first step starts: the lowest block that is whole on screen. */
static gint
chat_reading_position(AiGuiChatView *self)
{
	gfloat height = (gfloat)gtk_widget_get_height(self->scroller);
	gint best = -1;
	guint i;

	for (i = 0; i < self->rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(self->rows, i);
		gint position = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "ai-position"));
		graphene_rect_t bounds;

		if (!gtk_widget_get_mapped(row) || !gtk_widget_compute_bounds(row, self->scroller, &bounds) ||
		    bounds.origin.y >= height || bounds.origin.y + bounds.size.height <= 0.0f ||
		    bounds.origin.y + bounds.size.height > height + 1.0f ||
		    !chat_can_select(ai_gui_block_row_get_block(AI_GUI_BLOCK_ROW(row))))
			continue;
		best = MAX(best, position);
	}
	return best >= 0 ? best : (gint)chat_n_blocks(self) - 1;
}

void
ai_gui_chat_view_move(
	AiGuiChatView *self,
	gint           delta
){
	gint n;
	gint at;
	gint step = delta > 0 ? 1 : -1;
	gint last;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	n = (gint)chat_n_blocks(self);
	if (n == 0 || delta == 0)
		return;
	at = self->selected != NULL ? chat_position_of(self, self->selected) : -1;
	if (at < 0)
	{
		at = chat_reading_position(self);
		if (at >= 0 && chat_can_select(ai_transcript_get_block(self->transcript, (guint)at)))
		{
			/* The first press shows where it is; the next one moves it. */
			chat_select_position(self, (guint)at);
			delta -= step;
		}
	}
	last = at;
	for (delta = ABS(delta); delta > 0; delta--)
	{
		do
			at += step;
		while (at >= 0 && at < n && !chat_can_select(ai_transcript_get_block(self->transcript, (guint)at)));
		if (at < 0 || at >= n)
			break;
		last = at;
	}
	if (last >= 0 && last < n)
		chat_select_position(self, (guint)last);
	if (step > 0 && at >= n)
		ai_gui_chat_view_scroll_to_bottom(self);
}

void
ai_gui_chat_view_select_end(
	AiGuiChatView *self,
	gboolean       last
){
	gint n;
	gint i;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	n = (gint)chat_n_blocks(self);
	for (i = last ? n - 1 : 0; i >= 0 && i < n; i += last ? -1 : 1)
	{
		if (!chat_can_select(ai_transcript_get_block(self->transcript, (guint)i)))
			continue;
		chat_select_position(self, (guint)i);
		break;
	}
	if (last)
		ai_gui_chat_view_scroll_to_bottom(self);
}

AiTurnIndex *
ai_gui_chat_view_get_turns(AiGuiChatView *self)
{
	g_return_val_if_fail(AI_GUI_IS_CHAT_VIEW(self), NULL);
	return self->turns;
}

void
ai_gui_chat_view_goto_turn(
	AiGuiChatView *self,
	guint          turn
){
	AiTurn *at;
	guint position;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	at = self->turns != NULL ? ai_turn_index_get_turn(self->turns, turn) : NULL;
	if (at == NULL)
		return;
	position = ai_turn_get_position(at);
	self->follow = FALSE;
	{
		/* The question at the top, and its answer below it. */
		GtkScrollInfo *info = gtk_scroll_info_new();

		gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list),
			MIN(position + ai_turn_get_n_blocks(at), chat_n_blocks(self)) - 1, GTK_LIST_SCROLL_NONE, NULL);
		gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), position, GTK_LIST_SCROLL_NONE, info);
	}
	chat_select_position(self, position);
}

void
ai_gui_chat_view_move_turn(
	AiGuiChatView *self,
	gint           delta
){
	gint at;
	gint found;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	if (self->turns == NULL || ai_turn_index_get_n_turns(self->turns) == 0)
		return;
	at = self->selected != NULL ? chat_position_of(self, self->selected) : -1;
	if (at < 0)
	{
		/* From the end while that is what is read, else from the top of
		 * the screen. */
		AiGuiBlockRow *row = chat_at_bottom(self) ? NULL : chat_row_at(self, 8.0);

		at = row != NULL ? GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "ai-position"))
		                 : (gint)chat_n_blocks(self) - 1;
	}
	for (; delta != 0; delta += delta > 0 ? -1 : 1)
	{
		found = delta > 0 ? ai_turn_index_next(self->turns, (guint)at)
		                  : ai_turn_index_previous(self->turns, (guint)at);
		if (found < 0)
		{
			if (delta > 0)
				ai_gui_chat_view_scroll_to_bottom(self);
			return;
		}
		at = found;
	}
	found = ai_turn_index_find(self->turns, (guint)at);
	if (found >= 0)
		ai_gui_chat_view_goto_turn(self, (guint)found);
}

static void
on_goto_turn(
	AiGuiMinimap *minimap,
	guint         turn,
	gpointer      user_data
){
	ai_gui_chat_view_goto_turn(user_data, turn);
}

/* ================================================================
 * The toolbar over the block that is meant
 * ================================================================ */

static void
chat_show_toolbar(
	AiGuiChatView *self,
	AiGuiBlockRow *row
){
	AiViewBlock *block = row != NULL ? ai_gui_block_row_get_block(row) : NULL;

	if (gtk_widget_get_visible(self->menu))
		return;
	self->toolbar_row = row;
	if (block == NULL || !chat_can_select(block))
	{
		gtk_widget_set_visible(self->toolbar, FALSE);
		return;
	}
	gtk_widget_set_visible(self->toolbar_more, self->session != NULL);
	gtk_widget_set_visible(self->toolbar_edit, self->session != NULL && AI_IS_VIEW_TURN_BLOCK(block) && chat_has_action(self, "edit-from-here"));
	gtk_widget_set_visible(self->toolbar_quote, self->session != NULL && AI_IS_VIEW_TEXT_BLOCK(block));
	gtk_widget_set_visible(self->toolbar_read, self->session != NULL && AI_IS_VIEW_TEXT_BLOCK(block) && ai_gui_voice_can_speak());
	gtk_widget_set_visible(self->toolbar, TRUE);
	gtk_widget_queue_allocate(self->overlay);
}

static void
on_list_motion(
	GtkEventControllerMotion *controller,
	gdouble                   x,
	gdouble                   y,
	gpointer                  user_data
){
	AiGuiChatView *self = user_data;
	AiGuiBlockRow *row = chat_row_at(self, y);

	if (row != self->toolbar_row || !gtk_widget_get_visible(self->toolbar))
		chat_show_toolbar(self, row);
}

static void
on_list_leave(
	GtkEventControllerMotion *controller,
	gpointer                  user_data
){
	chat_show_toolbar(user_data, NULL);
}

/* Where the floating things are: by the row they are about. */
static gboolean
on_get_child_position(
	GtkOverlay   *overlay,
	GtkWidget    *child,
	GdkRectangle *where,
	gpointer      user_data
){
	AiGuiChatView *self = user_data;
	AiGuiBlockRow *row = child == self->toolbar ? self->toolbar_row
		: child == self->quote_pill ? self->quote_row : NULL;
	graphene_rect_t bounds;
	gint width = 0;
	gint height = 0;
	gint room = gtk_widget_get_width(GTK_WIDGET(overlay));
	gint column;
	gint right;

	if (row == NULL || !gtk_widget_compute_bounds(GTK_WIDGET(row), GTK_WIDGET(overlay), &bounds))
		return FALSE;
	gtk_widget_measure(child, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &width, NULL, NULL);
	gtk_widget_measure(child, GTK_ORIENTATION_VERTICAL, width, NULL, &height, NULL, NULL);

	/* The right edge of the column, not of the window. */
	column = MIN(room, 860);
	right = (room + column) / 2 - 12;
	where->width = MIN(width, room);
	where->height = height;
	where->x = MAX(0, right - where->width);
	if (child == self->toolbar)
		where->y = CLAMP((gint)bounds.origin.y - height / 2, 4, MAX(4, gtk_widget_get_height(GTK_WIDGET(overlay)) - height - 4));
	else
		where->y = CLAMP((gint)(bounds.origin.y + bounds.size.height) - height / 2, 4,
			MAX(4, gtk_widget_get_height(GTK_WIDGET(overlay)) - height - 4));
	return TRUE;
}

static void
on_toolbar_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiChatView *self = user_data;
	const gchar *action = g_object_get_data(G_OBJECT(button), "ai-action");

	if (self->toolbar_row == NULL)
		return;
	ai_gui_chat_view_select(self, ai_gui_block_row_get_block(self->toolbar_row));
	if (g_strcmp0(action, "block-actions") == 0)
		ai_gui_chat_view_open_menu(self);
	else
		chat_run(self, action);
}

static GtkWidget *
toolbar_button(
	AiGuiChatView *self,
	const gchar   *icon,
	const gchar   *action,
	const gchar   *words
){
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, words);
	gtk_widget_set_focusable(button, FALSE);
	g_object_set_data(G_OBJECT(button), "ai-action", (gpointer)action);
	g_signal_connect(button, "clicked", G_CALLBACK(on_toolbar_clicked), self);
	gtk_box_append(GTK_BOX(self->toolbar), button);
	return button;
}

/* ================================================================
 * The menu of a block
 * ================================================================ */

static void
menu_add(
	AiGuiChatView *self,
	GMenu         *menu,
	const gchar   *words,
	const gchar   *line
){
	g_autoptr(GMenuItem) item = NULL;
	g_autofree gchar *name = g_strndup(line, strcspn(line, " "));

	if (!chat_has_action(self, name))
		return;
	item = g_menu_item_new(words, NULL);
	g_menu_item_set_action_and_target(item, "win.run", "s", line);
	g_menu_append_item(menu, item);
}

static void
chat_popup_menu(
	AiGuiChatView *self,
	gdouble        x,
	gdouble        y
){
	g_autoptr(GMenu) menu = g_menu_new();
	g_autoptr(GMenu) copy = g_menu_new();
	g_autoptr(GMenu) use = g_menu_new();
	g_autoptr(GMenu) turn = g_menu_new();
	AiViewBlock *block = self->selected;
	GdkRectangle where = { (gint)x, (gint)y, 1, 1 };

	if (block == NULL || self->session == NULL)
		return;
	menu_add(self, copy, _("Copy"), "copy-block");
	menu_add(self, copy, _("Copy as Markdown"), "copy-block markdown");
	menu_add(self, copy, _("Copy as Org"), "copy-block org");
	if (AI_IS_VIEW_TEXT_BLOCK(block))
	{
		g_auto(GStrv) code = ai_gui_content_code_blocks(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block)));

		if (code[0] != NULL)
			menu_add(self, copy, _("Copy the code"), "copy-code");
		menu_add(self, use, _("Quote"), "quote-block");
		menu_add(self, use, _("Ask aside"), "side-question");
		if (ai_gui_voice_can_speak())
			menu_add(self, use, _("Read aloud"), "read-aloud");
	}
	if (AI_IS_VIEW_TURN_BLOCK(block))
	{
		menu_add(self, turn, _("Send again"), "retry");
		menu_add(self, turn, _("Edit from here"), "edit-from-here");
	}
	{
		/* Turns as the checkpoints count them: from one, by what was sent. */
		gint position = chat_position_of(self, block);
		g_autofree gchar *changed = NULL;
		guint number = 0;
		gint i;

		for (i = 0; i <= position; i++)
			if (AI_IS_VIEW_TURN_BLOCK(ai_transcript_get_block(self->transcript, (guint)i)))
				number++;
		changed = g_strdup_printf("diff-turn %u", number);
		if (number > 0)
		{
			g_autofree gchar *back = g_strdup_printf("rewind-files turn %u", number);

			menu_add(self, turn, _("What this turn changed"), changed);
			menu_add(self, turn, _("Put the files back as before this turn…"), back);
		}
	}
	menu_add(self, turn, _("Branch after this turn"), "fork-from-here");
	g_menu_append_section(menu, NULL, G_MENU_MODEL(copy));
	g_menu_append_section(menu, NULL, G_MENU_MODEL(use));
	g_menu_append_section(menu, NULL, G_MENU_MODEL(turn));
	gtk_popover_menu_set_menu_model(GTK_POPOVER_MENU(self->menu), G_MENU_MODEL(menu));
	gtk_popover_set_pointing_to(GTK_POPOVER(self->menu), &where);
	gtk_popover_popup(GTK_POPOVER(self->menu));
}

static void
on_list_secondary(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	AiGuiChatView *self = user_data;
	AiGuiBlockRow *row = chat_row_at(self, y);

	if (row == NULL || ai_gui_block_row_get_block(row) == NULL)
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	ai_gui_chat_view_select(self, ai_gui_block_row_get_block(row));
	chat_popup_menu(self, x, y);
}

void
ai_gui_chat_view_open_menu(AiGuiChatView *self)
{
	guint i;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	for (i = 0; self->selected != NULL && i < self->rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(self->rows, i);
		graphene_rect_t bounds;

		if (ai_gui_block_row_get_block(AI_GUI_BLOCK_ROW(row)) != self->selected ||
		    !gtk_widget_compute_bounds(row, GTK_WIDGET(self), &bounds))
			continue;
		chat_popup_menu(self, bounds.origin.x + bounds.size.width / 2.0, MAX(bounds.origin.y, 0.0) + 24.0);
		return;
	}
}

/* ================================================================
 * Searching
 * ================================================================ */

static gboolean
text_has(
	const gchar *text,
	const gchar *folded_needle
){
	g_autofree gchar *folded = NULL;

	if (text == NULL)
		return FALSE;
	folded = g_utf8_casefold(text, -1);
	return strstr(folded, folded_needle) != NULL;
}

/* Every word a block holds, shown or not: somebody who looks for a file
 * that was edited does not have to open the group first. */
static gboolean
block_has(
	AiViewBlock *block,
	const gchar *needle
){
	guint i;

	if (AI_IS_VIEW_TEXT_BLOCK(block))
		return text_has(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block)), needle);
	if (AI_IS_VIEW_TURN_BLOCK(block))
		return text_has(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)), needle);
	if (AI_IS_VIEW_THINKING_BLOCK(block))
		return text_has(ai_view_thinking_block_get_text(AI_VIEW_THINKING_BLOCK(block)), needle);
	if (AI_IS_VIEW_STATUS_BLOCK(block))
		return text_has(ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(block)), needle);
	if (AI_IS_VIEW_TOOL_BLOCK(block))
	{
		AiViewToolBlock *tools = AI_VIEW_TOOL_BLOCK(block);

		for (i = 0; i < ai_view_tool_block_get_n_calls(tools); i++)
		{
			AiToolCall *call = ai_view_tool_block_get_call(tools, i);

			if (text_has(ai_tool_call_get_target(call), needle) ||
			    text_has(ai_tool_call_get_name(call), needle) ||
			    text_has(ai_tool_call_get_result(call), needle))
				return TRUE;
		}
		return FALSE;
	}
	{
		g_autoptr(AiRenderedText) rendered = ai_view_block_render_expanded(block, 0);

		return text_has(ai_rendered_text_get_text(rendered), needle);
	}
}

static void
chat_stop_search(AiGuiChatView *self)
{
	if (self->search_source == NULL)
		return;
	g_source_destroy(self->search_source);
	g_clear_pointer(&self->search_source, g_source_unref);
}

static void
chat_go_to_hit(AiGuiChatView *self)
{
	if (self->hit < 0 || self->hit >= (gint)self->hits->len)
		return;
	chat_select_position(self, g_array_index(self->hits, guint, self->hit));
}

static gboolean
on_search_slice(gpointer user_data)
{
	AiGuiChatView *self = user_data;
	gint64 until = g_get_monotonic_time() + SEARCH_SLICE_US;
	gboolean first = self->hits->len == 0;

	/* From the newest back: that is the one somebody means. */
	while (self->search_at > 0 && g_get_monotonic_time() < until)
	{
		AiViewBlock *block;

		self->search_at--;
		block = ai_transcript_get_block(self->transcript, self->search_at);
		if (block != NULL && block_has(block, self->needle_folded))
		{
			guint position = self->search_at;

			g_array_prepend_val(self->hits, position);
			if (self->hit >= 0)
				self->hit++;
		}
	}
	if (first && self->hits->len > 0)
	{
		self->hit = (gint)self->hits->len - 1;
		chat_go_to_hit(self);
	}
	g_signal_emit(self, signals[SIGNAL_SEARCH_CHANGED], 0);
	if (self->search_at > 0)
		return G_SOURCE_CONTINUE;
	g_clear_pointer(&self->search_source, g_source_unref);
	return G_SOURCE_REMOVE;
}

void
ai_gui_chat_view_set_search(
	AiGuiChatView *self,
	const gchar   *needle
){
	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	if (needle != NULL && *needle == '\0')
		needle = NULL;
	if (g_strcmp0(needle, self->needle) == 0)
		return;
	chat_stop_search(self);
	g_free(self->needle);
	g_free(self->needle_folded);
	self->needle = g_strdup(needle);
	self->needle_folded = needle != NULL ? g_utf8_casefold(needle, -1) : NULL;
	g_array_set_size(self->hits, 0);
	self->hit = -1;
	chat_queue_sync(self);
	g_signal_emit(self, signals[SIGNAL_SEARCH_CHANGED], 0);
	if (needle == NULL || self->transcript == NULL)
		return;
	self->search_at = chat_n_blocks(self);
	self->search_source = g_idle_source_new();
	g_source_set_callback(self->search_source, on_search_slice, self, NULL);
	g_source_attach(self->search_source, g_main_context_get_thread_default());
}

void
ai_gui_chat_view_find(
	AiGuiChatView *self,
	gint           direction
){
	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	if (self->hits->len == 0 || direction == 0)
		return;
	self->hit += direction > 0 ? 1 : -1;
	if (self->hit < 0)
		self->hit = (gint)self->hits->len - 1;
	if (self->hit >= (gint)self->hits->len)
		self->hit = 0;
	chat_go_to_hit(self);
	g_signal_emit(self, signals[SIGNAL_SEARCH_CHANGED], 0);
}

gboolean
ai_gui_chat_view_get_searching(AiGuiChatView *self)
{
	g_return_val_if_fail(AI_GUI_IS_CHAT_VIEW(self), FALSE);
	return self->needle != NULL;
}

gchar *
ai_gui_chat_view_dup_search_note(AiGuiChatView *self)
{
	g_return_val_if_fail(AI_GUI_IS_CHAT_VIEW(self), NULL);

	if (self->needle == NULL)
		return NULL;
	if (self->hits->len == 0)
		return g_strdup(self->search_source != NULL ? _("Looking") : _("Nothing"));
	return g_strdup_printf(_("%d of %u%s"), self->hit + 1, self->hits->len, self->search_source != NULL ? "+" : "");
}

/* ================================================================
 * The line under the transcript
 * ================================================================ */

static void
chat_sync_status(AiGuiChatView *self)
{
	gboolean busy = self->session != NULL && ai_gui_session_get_busy(self->session);

	gtk_widget_set_visible(self->status, busy);
	gtk_spinner_set_spinning(GTK_SPINNER(self->spinner), busy);
	if (busy)
	{
		const gchar *activity = ai_gui_session_get_activity(self->session);
		gint64 elapsed = ai_conversation_get_activity_elapsed(ai_gui_session_get_conversation(self->session));
		g_autofree gchar *took = ai_view_format_duration(elapsed);
		g_autofree gchar *text = g_strdup_printf("%s \xc2\xb7 %s",
			activity != NULL && *activity != '\0' ? activity : _("Working"), took);

		gtk_label_set_text(GTK_LABEL(self->activity_label), text);
	}
}

static gboolean
on_tick(gpointer user_data)
{
	AiGuiChatView *self = user_data;

	chat_sync_status(self);
	if (self->session != NULL && ai_gui_session_get_busy(self->session))
		return G_SOURCE_CONTINUE;
	g_clear_pointer(&self->tick, g_source_unref);
	return G_SOURCE_REMOVE;
}

static void
chat_start_tick(AiGuiChatView *self)
{
	if (self->tick != NULL)
		return;
	self->tick = g_timeout_source_new(500);
	g_source_set_callback(self->tick, on_tick, self, NULL);
	g_source_attach(self->tick, g_main_context_get_thread_default());
}

/* By the source, never by its id: see AGENTS.md, main contexts. */
static void
chat_stop_tick(AiGuiChatView *self)
{
	if (self->tick == NULL)
		return;
	g_source_destroy(self->tick);
	g_clear_pointer(&self->tick, g_source_unref);
}

static void
on_session_state_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	AiGuiChatView *self = user_data;
	gboolean busy = self->session != NULL && ai_gui_session_get_busy(self->session);

	if (self->turns != NULL)
		ai_turn_index_set_busy(self->turns, busy);
	if (busy)
		chat_start_tick(self);
	chat_sync_status(self);
	chat_queue_sync(self);
}

/* Compacted, or that undone: what a row offers can be another thing. */
static void
on_history_changed(
	AiConversation  *conversation,
	AiHistoryChange  change,
	gpointer         user_data
){
	chat_queue_sync(user_data);
}

/* ================================================================
 * What is shown
 * ================================================================ */

static void
chat_detach(AiGuiChatView *self)
{
	if (self->session != NULL)
	{
		g_clear_signal_handler(&self->busy_id, self->session);
		if (self->conversation != NULL)
			g_clear_signal_handler(&self->history_id, self->conversation);
		g_clear_object(&self->conversation);
		g_clear_signal_handler(&self->activity_id, self->session);
	}
	if (self->transcript != NULL)
		g_clear_signal_handler(&self->items_id, self->transcript);
	if (self->turns != NULL)
	{
		g_clear_signal_handler(&self->turns_id, self->turns);
		g_clear_signal_handler(&self->turn_changed_id, self->turns);
	}
	chat_stop_tick(self);
	chat_stop_search(self);
	g_clear_object(&self->selected);
	g_clear_object(&self->session);
}

static void
chat_attach(
	AiGuiChatView *self,
	AiTranscript  *transcript
){
	if (self->minimap != NULL)
		ai_gui_minimap_set_turns(AI_GUI_MINIMAP(self->minimap), NULL);
	g_clear_object(&self->turns);
	gtk_no_selection_set_model(GTK_NO_SELECTION(self->selection), NULL);
	g_set_object(&self->transcript, transcript);
	g_array_set_size(self->hits, 0);
	self->hit = -1;
	gtk_widget_set_visible(self->quote_pill, FALSE);
	gtk_widget_set_visible(self->empty, transcript == NULL || ai_transcript_get_n_blocks(transcript) == 0);
	if (transcript == NULL)
	{
		chat_sync_status(self);
		return;
	}
	self->turns = ai_turn_index_new(transcript);
	self->turns_id = g_signal_connect_swapped(self->turns, "items-changed", G_CALLBACK(chat_queue_sync), self);
	self->turn_changed_id = g_signal_connect_swapped(self->turns, "turn-changed", G_CALLBACK(chat_queue_sync), self);
	ai_gui_minimap_set_turns(AI_GUI_MINIMAP(self->minimap), self->turns);
	gtk_no_selection_set_model(GTK_NO_SELECTION(self->selection), G_LIST_MODEL(transcript));
	self->items_id = g_signal_connect(transcript, "items-changed", G_CALLBACK(on_items_changed), self);
	ai_gui_chat_view_scroll_to_bottom(self);
}

void
ai_gui_chat_view_set_session(
	AiGuiChatView *self,
	AiGuiSession  *session
){
	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	if (self->session == session && (session != NULL || self->transcript == NULL))
		return;
	chat_detach(self);
	g_set_object(&self->session, session);
	g_set_str(&self->directory, session != NULL ? ai_gui_session_get_working_directory(session) : NULL);
	chat_attach(self, session != NULL ? ai_gui_session_get_transcript(session) : NULL);
	if (session == NULL)
		return;
	self->busy_id = g_signal_connect(session, "notify::busy", G_CALLBACK(on_session_state_changed), self);
	g_set_object(&self->conversation, ai_gui_session_get_conversation(session));
	if (self->conversation != NULL)
		self->history_id = g_signal_connect(self->conversation, "history-changed", G_CALLBACK(on_history_changed), self);
	self->activity_id = g_signal_connect(session, "notify::activity", G_CALLBACK(on_session_state_changed), self);
	on_session_state_changed(NULL, NULL, self);
}

void
ai_gui_chat_view_set_transcript(
	AiGuiChatView *self,
	AiTranscript  *transcript,
	const gchar   *directory
){
	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	chat_detach(self);
	g_set_str(&self->directory, directory);
	chat_attach(self, transcript);
}

AiGuiSession *
ai_gui_chat_view_get_session(AiGuiChatView *self)
{
	g_return_val_if_fail(AI_GUI_IS_CHAT_VIEW(self), NULL);
	return self->session;
}

void
ai_gui_chat_view_restyle(AiGuiChatView *self)
{
	guint i;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));

	/* A row that is not bound has nothing to recolour: what it shows next
	 * is drawn anew. Except that a pooled row keeps its prose when the
	 * same block comes back, so every row has to be told. */
	for (i = 0; i < self->rows->len; i++)
		ai_gui_block_row_restyle(g_ptr_array_index(self->rows, i));
	gtk_widget_queue_draw(self->minimap);
}

void
ai_gui_chat_view_set_expanded_all(
	AiGuiChatView *self,
	gboolean       expanded
){
	guint i;

	g_return_if_fail(AI_GUI_IS_CHAT_VIEW(self));
	for (i = 0; i < chat_n_blocks(self); i++)
		ai_view_block_set_expanded(ai_transcript_get_block(self->transcript, i), expanded);
}

gchar *
ai_gui_chat_view_dup_selected_text(AiGuiChatView *self)
{
	guint i;

	g_return_val_if_fail(AI_GUI_IS_CHAT_VIEW(self), NULL);
	for (i = 0; i < self->rows->len; i++)
	{
		gchar *text = ai_gui_block_row_dup_selected_text(g_ptr_array_index(self->rows, i));

		if (text != NULL)
			return text;
	}
	return NULL;
}

AiQuote *
ai_gui_chat_view_dup_quote(AiGuiChatView *self)
{
	guint i;

	g_return_val_if_fail(AI_GUI_IS_CHAT_VIEW(self), NULL);
	for (i = 0; i < self->rows->len; i++)
	{
		AiQuote *quote = ai_gui_block_row_dup_quote(g_ptr_array_index(self->rows, i));

		if (quote != NULL)
			return quote;
	}
	return NULL;
}

/* ================================================================
 * GObject
 * ================================================================ */

const gchar *
ai_gui_chat_css(void)
{
	return
	".ai-transcript, .ai-transcript > row { background: none; }\n"
	".ai-transcript { padding: 8px 0 14px 0; }\n"
	".ai-transcript > row { padding: 0; border-radius: 0; }\n"
	".ai-message-toolbar { background-color: @popover_bg_color; color: @popover_fg_color; border-radius: 10px;"
	" padding: 2px; box-shadow: 0 1px 4px alpha(black, 0.22), 0 0 0 1px alpha(@window_fg_color, 0.10); }\n"
	".ai-message-toolbar button { min-width: 28px; min-height: 28px; padding: 2px; border-radius: 8px; }\n"
	".ai-quote-pill { background-color: @popover_bg_color; color: @popover_fg_color; border-radius: 999px;"
	" padding: 2px; box-shadow: 0 1px 6px alpha(black, 0.25), 0 0 0 1px alpha(@window_fg_color, 0.10); }\n"
	".ai-quote-pill button { border-radius: 999px; padding: 2px 12px; min-height: 26px; font-size: 0.92em; }\n"
	".ai-jump { background-color: @popover_bg_color; color: @popover_fg_color; border-radius: 999px; padding: 2px;"
	" box-shadow: 0 2px 8px alpha(black, 0.22), 0 0 0 1px alpha(@window_fg_color, 0.08); }\n"
	".ai-jump button { border-radius: 999px; min-width: 28px; min-height: 28px; padding: 2px; }\n"
	".ai-activity { color: alpha(@window_fg_color, 0.65); font-size: 0.88em; font-feature-settings: \"tnum\"; padding: 2px 22px 6px 22px; }\n"
	".ai-side-bar { padding: 6px 10px 10px 10px; }\n"
	".ai-empty-title { font-size: 1.5em; font-weight: 800; }\n"
	".ai-tip-facts { font-size: 0.85em; opacity: 0.75; }\n"
	"aiminimap { color: @accent_color; }\n";
}

static void
ai_gui_chat_view_dispose(GObject *object)
{
	AiGuiChatView *self = AI_GUI_CHAT_VIEW(object);

	chat_detach(self);
	if (self->follow_tick != 0)
		gtk_widget_remove_tick_callback(GTK_WIDGET(self), self->follow_tick);
	self->follow_tick = 0;
	if (self->sync_tick != 0)
		gtk_widget_remove_tick_callback(GTK_WIDGET(self), self->sync_tick);
	self->sync_tick = 0;
	g_clear_pointer(&self->menu, gtk_widget_unparent);
	g_clear_pointer(&self->box, gtk_widget_unparent);
	g_clear_object(&self->turns);
	g_clear_object(&self->transcript);
	G_OBJECT_CLASS(ai_gui_chat_view_parent_class)->dispose(object);
}

static void
ai_gui_chat_view_finalize(GObject *object)
{
	AiGuiChatView *self = AI_GUI_CHAT_VIEW(object);

	g_free(self->needle);
	g_free(self->needle_folded);
	g_free(self->directory);
	g_array_unref(self->hits);
	g_ptr_array_unref(self->rows);
	G_OBJECT_CLASS(ai_gui_chat_view_parent_class)->finalize(object);
}

static void
ai_gui_chat_view_class_init(AiGuiChatViewClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	object_class->dispose = ai_gui_chat_view_dispose;
	object_class->finalize = ai_gui_chat_view_finalize;
	gtk_widget_class_set_layout_manager_type(widget_class, GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(widget_class, "aichatview");

	signals[SIGNAL_NOTICE] = g_signal_new("notice", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_ACTION] = g_signal_new("action", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_SEARCH_CHANGED] = g_signal_new("search-changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
on_jump_turn(
	GtkButton *button,
	gpointer   user_data
){
	ai_gui_chat_view_move_turn(user_data, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "ai-delta")));
}

/* A page belongs to a call that was just made, so it is near the end.  The
 * group is opened: a page nobody can see is there was not shown.  Only its
 * card is: the page itself waits for a click. */
static void
on_page_came(
	GObject     *owner,
	const gchar *tool_use_id
){
	AiGuiChatView *self = AI_GUI_CHAT_VIEW(owner);
	guint n = self->transcript != NULL ? ai_transcript_get_n_blocks(self->transcript) : 0;
	guint i;
	guint c;

	for (i = n; i > 0 && n - i < 200; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(self->transcript, i - 1);

		if (!AI_IS_VIEW_TOOL_BLOCK(block))
			continue;
		for (c = 0; c < ai_view_tool_block_get_n_calls(AI_VIEW_TOOL_BLOCK(block)); c++)
			if (g_strcmp0(ai_tool_call_get_id(ai_view_tool_block_get_call(AI_VIEW_TOOL_BLOCK(block), c)), tool_use_id) == 0)
			{
				ai_view_block_set_expanded(block, TRUE);
				ai_view_block_changed(block);
				return;
			}
	}
}

static void
ai_gui_chat_view_init(AiGuiChatView *self)
{
	GtkListItemFactory *factory;
	GtkEventController *motion;
	GtkGesture *secondary;
	GtkWidget *clamp;
	GtkWidget *button;
	GtkWidget *label;

	self->follow = TRUE;
	self->rows = g_ptr_array_new();
	self->hits = g_array_new(FALSE, FALSE, sizeof(guint));
	self->hit = -1;
	gtk_widget_set_focusable(GTK_WIDGET(self), TRUE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Conversation"), -1);

	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));

	self->selection = GTK_SELECTION_MODEL(gtk_no_selection_new(NULL));
	factory = gtk_signal_list_item_factory_new();
	g_signal_connect(factory, "setup", G_CALLBACK(on_item_setup), self);
	g_signal_connect(factory, "bind", G_CALLBACK(on_item_bind), self);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_item_unbind), self);
	self->list = gtk_list_view_new(self->selection, factory);
	gtk_widget_add_css_class(self->list, "ai-transcript");
	gtk_widget_set_vexpand(self->list, TRUE);
	gtk_widget_set_focusable(self->list, FALSE);

	self->scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroller), self->list);
	gtk_widget_set_vexpand(self->scroller, TRUE);
	g_signal_connect(chat_adjustment(self), "value-changed", G_CALLBACK(on_value_changed), self);
	g_signal_connect(chat_adjustment(self), "changed", G_CALLBACK(on_extent_changed), self);

	motion = gtk_event_controller_motion_new();
	g_signal_connect(motion, "motion", G_CALLBACK(on_list_motion), self);
	secondary = gtk_gesture_click_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(secondary), GDK_BUTTON_SECONDARY);
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(secondary), GTK_PHASE_CAPTURE);
	g_signal_connect(secondary, "pressed", G_CALLBACK(on_list_secondary), self);
	gtk_widget_add_controller(self->scroller, motion);
	gtk_widget_add_controller(self->scroller, GTK_EVENT_CONTROLLER(secondary));

	self->overlay = gtk_overlay_new();
	gtk_overlay_set_child(GTK_OVERLAY(self->overlay), self->scroller);
	g_signal_connect(self->overlay, "get-child-position", G_CALLBACK(on_get_child_position), self);

	/* Leaving the pane, not the list: the toolbar is over the list. */
	motion = gtk_event_controller_motion_new();
	g_signal_connect(motion, "leave", G_CALLBACK(on_list_leave), self);
	gtk_widget_add_controller(self->overlay, motion);

	/* ---- nothing yet ---- */
	self->empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_set_halign(self->empty, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(self->empty, GTK_ALIGN_CENTER);
	label = gtk_label_new(_("What are we working on?"));
	gtk_widget_add_css_class(label, "ai-empty-title");
	gtk_box_append(GTK_BOX(self->empty), label);
	label = gtk_label_new(_("@ names a file, / runs a command, and anything can be dropped here."));
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
	gtk_widget_add_css_class(label, "ai-dim");
	gtk_box_append(GTK_BOX(self->empty), label);
	gtk_widget_set_can_target(self->empty, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(self->overlay), self->empty);

	/* ---- the turns, at the right edge ---- */
	self->minimap = ai_gui_minimap_new();
	gtk_widget_set_halign(self->minimap, GTK_ALIGN_END);
	gtk_widget_set_margin_end(self->minimap, 14);
	gtk_widget_set_margin_top(self->minimap, 24);
	gtk_widget_set_margin_bottom(self->minimap, 72);
	g_signal_connect(self->minimap, "goto-turn", G_CALLBACK(on_goto_turn), self);
	gtk_overlay_add_overlay(GTK_OVERLAY(self->overlay), self->minimap);

	/* ---- back to the newest ---- */
	self->jump = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(self->jump, "ai-jump");
	gtk_widget_set_halign(self->jump, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(self->jump, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(self->jump, 10);
	button = gtk_button_new_from_icon_name("go-up-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, _("The question before"));
	g_object_set_data(G_OBJECT(button), "ai-delta", GINT_TO_POINTER(-1));
	g_signal_connect(button, "clicked", G_CALLBACK(on_jump_turn), self);
	gtk_box_append(GTK_BOX(self->jump), button);
	button = gtk_button_new_from_icon_name("go-down-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, _("The next question"));
	g_object_set_data(G_OBJECT(button), "ai-delta", GINT_TO_POINTER(1));
	g_signal_connect(button, "clicked", G_CALLBACK(on_jump_turn), self);
	gtk_box_append(GTK_BOX(self->jump), button);
	button = gtk_button_new_from_icon_name("go-bottom-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, _("To the newest"));
	g_signal_connect_swapped(button, "clicked", G_CALLBACK(ai_gui_chat_view_scroll_to_bottom), self);
	gtk_box_append(GTK_BOX(self->jump), button);
	gtk_widget_set_visible(self->jump, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(self->overlay), self->jump);

	/* ---- over the block under the pointer ---- */
	self->toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(self->toolbar, "ai-message-toolbar");
	self->toolbar_copy = toolbar_button(self, "edit-copy-symbolic", "copy-block", _("Copy"));
	self->toolbar_quote = toolbar_button(self, "mail-reply-sender-symbolic", "quote-block", _("Quote in the message"));
	self->toolbar_edit = toolbar_button(self, "document-edit-symbolic", "edit-from-here", _("Edit this and continue from here"));
	self->toolbar_read = toolbar_button(self, "audio-volume-high-symbolic", "read-aloud", _("Read aloud"));
	self->toolbar_more = toolbar_button(self, "view-more-symbolic", "block-actions", _("More"));
	gtk_widget_set_visible(self->toolbar, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(self->overlay), self->toolbar);

	self->quote_pill = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(self->quote_pill, "ai-quote-pill");
	button = gtk_button_new_with_label(_("Quote"));
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_focusable(button, FALSE);
	g_signal_connect(button, "clicked", G_CALLBACK(on_quote_clicked), self);
	gtk_box_append(GTK_BOX(self->quote_pill), button);
	button = gtk_button_new_with_label(_("Ask aside"));
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_focusable(button, FALSE);
	g_signal_connect(button, "clicked", G_CALLBACK(on_ask_aside_clicked), self);
	gtk_box_append(GTK_BOX(self->quote_pill), button);
	gtk_widget_set_visible(self->quote_pill, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(self->overlay), self->quote_pill);

	gtk_box_append(GTK_BOX(self->box), self->overlay);

	/* ---- what it is doing ---- */
	self->status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(self->status, "ai-activity");
	self->spinner = gtk_spinner_new();
	gtk_box_append(GTK_BOX(self->status), self->spinner);
	self->activity_label = gtk_label_new(NULL);
	gtk_label_set_ellipsize(GTK_LABEL(self->activity_label), PANGO_ELLIPSIZE_END);
	gtk_label_set_xalign(GTK_LABEL(self->activity_label), 0.0f);
	gtk_widget_set_hexpand(self->activity_label, TRUE);
	gtk_box_append(GTK_BOX(self->status), self->activity_label);
	gtk_widget_set_visible(self->status, FALSE);
	clamp = adw_clamp_new();
	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 860);
	adw_clamp_set_tightening_threshold(ADW_CLAMP(clamp), 760);
	adw_clamp_set_child(ADW_CLAMP(clamp), self->status);
	gtk_box_append(GTK_BOX(self->box), clamp);

	self->menu = gtk_popover_menu_new_from_model(NULL);
	gtk_popover_set_has_arrow(GTK_POPOVER(self->menu), FALSE);
	gtk_widget_set_halign(self->menu, GTK_ALIGN_START);
	gtk_widget_set_parent(self->menu, GTK_WIDGET(self));
	ai_gui_html_listen(G_OBJECT(self), on_page_came);
}

GtkWidget *
ai_gui_chat_view_new(void)
{
	return g_object_new(AI_GUI_TYPE_CHAT_VIEW, NULL);
}
