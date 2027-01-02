/*
 * ai-gui-queue.c - What is sent after the running turn
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-queue.h"

typedef struct {
	AiGuiSession *session;
	AdwDialog *dialog;
	GtkWidget *error;
	GPtrArray *buffers;
	GPtrArray *removed;
} QueueEditor;

static void
queue_closed(AdwDialog *dialog, gpointer data)
{
	QueueEditor *editor = data;
	ai_gui_session_resume_queue(editor->session);
	g_object_unref(editor->session);
	g_ptr_array_unref(editor->buffers);
	g_ptr_array_unref(editor->removed);
	g_free(editor);
}

static void
queue_cancel(GtkButton *button, gpointer data)
{
	adw_dialog_close(((QueueEditor *)data)->dialog);
}

static void
queue_save(GtkButton *button, gpointer data)
{
	QueueEditor *editor = data;
	AiPromptQueue *queue = ai_gui_session_get_queue(editor->session);
	g_autoptr(AiPromptQueue) check = ai_prompt_queue_new();
	g_autoptr(GPtrArray) texts = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	guint i;
	/* Validate the entire edit before mutating anything. Entries arriving
	 * while the dialog is open append after these and remain untouched. */
	g_object_set(check, "max-length", 4096u, NULL);
	for (i = 0; i < editor->buffers->len; i++) {
		GtkTextBuffer *buffer = g_ptr_array_index(editor->buffers, i);
		GtkTextIter start, end;
		GList *images = NULL;
		gchar *text;
		gtk_text_buffer_get_bounds(buffer, &start, &end);
		text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
		g_ptr_array_add(texts, text);
		if (gtk_check_button_get_active(g_ptr_array_index(editor->removed, i))) continue;
		if (ai_prompt_queue_get(queue, i, &images) == NULL ||
		    !ai_prompt_queue_push(check, text, images, text[0] == '/', &error)) {
			gtk_label_set_text(GTK_LABEL(editor->error), error != NULL ? error->message : "The queue changed; close and reopen it.");
			return;
		}
	}
	for (i = texts->len; i > 0; i--) {
		const gchar *text = g_ptr_array_index(texts, i - 1);
		if (gtk_check_button_get_active(g_ptr_array_index(editor->removed, i - 1)))
			ai_prompt_queue_remove(queue, i - 1);
		else
			ai_prompt_queue_replace(queue, i - 1, text, text[0] == '/', NULL);
	}
	adw_dialog_close(editor->dialog);
}

void
ai_gui_queue_present(GtkWidget *parent, AiGuiSession *session)
{
	QueueEditor *editor;
	AiPromptQueue *queue = ai_gui_session_get_queue(session);
	GtkWidget *box, *scroll, *rows, *bar, *save, *cancel;
	guint i, n = ai_prompt_queue_get_length(queue);
	if (ai_prompt_queue_get_paused(queue)) return;
	ai_prompt_queue_set_paused(queue, TRUE);
	editor = g_new0(QueueEditor, 1);
	editor->session = g_object_ref(session);
	editor->buffers = g_ptr_array_new_with_free_func(g_object_unref);
	editor->removed = g_ptr_array_new();
	editor->dialog = adw_dialog_new();
	adw_dialog_set_title(editor->dialog, "Queued messages");
	adw_dialog_set_content_width(editor->dialog, 640);
	adw_dialog_set_content_height(editor->dialog, 520);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_box_append(GTK_BOX(box), adw_header_bar_new());
	gtk_box_append(GTK_BOX(box), gtk_label_new("Sending is paused while you edit. Attachments stay with each message."));
	rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_start(rows, 16);
	gtk_widget_set_margin_end(rows, 16);
	for (i = 0; i < n; i++) {
		GList *images = NULL;
		const gchar *text = ai_prompt_queue_get(queue, i, &images);
		g_autofree gchar *label = g_strdup_printf("Message %u%s", i + 1, images != NULL ? " · images attached" : "");
		GtkWidget *view = gtk_text_view_new();
		GtkWidget *remove = gtk_check_button_new_with_label("Remove this message");
		GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
		gtk_box_append(GTK_BOX(rows), gtk_label_new(label));
		gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
		gtk_text_buffer_set_text(buffer, text, -1);
		gtk_widget_set_size_request(view, -1, 100);
		gtk_accessible_update_property(GTK_ACCESSIBLE(view), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
		gtk_box_append(GTK_BOX(rows), view);
		gtk_box_append(GTK_BOX(rows), remove);
		g_ptr_array_add(editor->buffers, g_object_ref(buffer));
		g_ptr_array_add(editor->removed, remove);
	}
	if (n == 0) gtk_box_append(GTK_BOX(rows), gtk_label_new("No queued messages."));
	scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), rows);
	gtk_widget_set_vexpand(scroll, TRUE);
	gtk_box_append(GTK_BOX(box), scroll);
	editor->error = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(editor->error), TRUE);
	gtk_widget_add_css_class(editor->error, "error");
	gtk_box_append(GTK_BOX(box), editor->error);
	bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_set_halign(bar, GTK_ALIGN_END);
	gtk_widget_set_margin_end(bar, 16);
	gtk_widget_set_margin_bottom(bar, 16);
	cancel = gtk_button_new_with_label("Cancel");
	save = gtk_button_new_with_label("Save and resume");
	gtk_widget_add_css_class(save, "suggested-action");
	gtk_box_append(GTK_BOX(bar), cancel);
	gtk_box_append(GTK_BOX(bar), save);
	gtk_box_append(GTK_BOX(box), bar);
	g_signal_connect(cancel, "clicked", G_CALLBACK(queue_cancel), editor);
	g_signal_connect(save, "clicked", G_CALLBACK(queue_save), editor);
	g_signal_connect(editor->dialog, "closed", G_CALLBACK(queue_closed), editor);
	adw_dialog_set_child(editor->dialog, box);
	adw_dialog_present(editor->dialog, parent);
}

/* ================================================================
 * The strip above the message box
 * ================================================================ */

struct _AiGuiQueueStrip
{
	GtkWidget parent_instance;

	GtkWidget    *box;
	GtkWidget    *head;
	GtkWidget    *rows;
	GtkWidget    *pause;
	AiGuiSession *session;
	gulong        queue_id;
	guint         idle_focus;     /* the row to have the keyboard, + 1 */
};

G_DEFINE_FINAL_TYPE(AiGuiQueueStrip, ai_gui_queue_strip, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_EDIT,
	SIGNAL_SEND_NOW,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void strip_sync(AiGuiQueueStrip *self);

typedef struct
{
	gchar *text;
	GList *images;
} Entry;

static void
entry_free(gpointer data)
{
	Entry *entry = data;

	g_free(entry->text);
	g_list_free_full(entry->images, g_object_unref);
	g_free(entry);
}

static gpointer
copy_ref(
	gconstpointer object,
	gpointer      data
){
	return g_object_ref((gpointer)object);
}

gboolean
ai_gui_queue_move(
	AiPromptQueue *queue,
	guint          from,
	guint          to
){
	g_autoptr(GPtrArray) entries = NULL;
	gboolean paused;
	gpointer moved;
	guint n;
	guint i;

	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(queue), FALSE);

	n = ai_prompt_queue_get_length(queue);
	if (from >= n || to >= n)
		return FALSE;
	if (from == to)
		return TRUE;
	entries = g_ptr_array_new_with_free_func(entry_free);
	for (i = 0; i < n; i++)
	{
		Entry *entry = g_new0(Entry, 1);
		GList *images = NULL;

		entry->text = g_strdup(ai_prompt_queue_get(queue, i, &images));
		entry->images = g_list_copy_deep(images, copy_ref, NULL);
		g_ptr_array_add(entries, entry);
	}
	moved = g_ptr_array_steal_index(entries, from);
	g_ptr_array_insert(entries, (gint)to, moved);

	/* Nothing leaves it while it is taken apart. */
	paused = ai_prompt_queue_get_paused(queue);
	ai_prompt_queue_set_paused(queue, TRUE);
	ai_prompt_queue_clear(queue);
	for (i = 0; i < entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(entries, i);

		ai_prompt_queue_push(queue, entry->text, entry->images, entry->text[0] == '/', NULL);
	}
	ai_prompt_queue_set_paused(queue, paused);
	return TRUE;
}

static guint
row_index(GtkWidget *row)
{
	return GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(row), "ai-index"));
}

static void
on_row_button(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiQueueStrip *self = user_data;
	const gchar *what = g_object_get_data(G_OBJECT(button), "ai-what");
	guint index = row_index(GTK_WIDGET(button));

	if (self->session == NULL)
		return;
	if (g_strcmp0(what, "edit") == 0)
		g_signal_emit(self, signals[SIGNAL_EDIT], 0, index);
	else if (g_strcmp0(what, "now") == 0)
		g_signal_emit(self, signals[SIGNAL_SEND_NOW], 0, index);
	else
		ai_prompt_queue_remove(ai_gui_session_get_queue(self->session), index);
}

static void
on_pause_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiQueueStrip *self = user_data;
	AiPromptQueue *queue = self->session != NULL ? ai_gui_session_get_queue(self->session) : NULL;

	if (queue == NULL)
		return;
	if (ai_prompt_queue_get_paused(queue))
		ai_gui_session_resume_queue(self->session);
	else
		ai_prompt_queue_set_paused(queue, TRUE);
}

static gboolean
on_row_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	AiGuiQueueStrip *self = user_data;
	GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
	guint index = row_index(row);
	guint n = self->session != NULL ? ai_prompt_queue_get_length(ai_gui_session_get_queue(self->session)) : 0;

	if (keyval == GDK_KEY_Delete)
	{
		ai_prompt_queue_remove(ai_gui_session_get_queue(self->session), index);
		return GDK_EVENT_STOP;
	}
	if (keyval == GDK_KEY_Return)
	{
		g_signal_emit(self, signals[SIGNAL_EDIT], 0, index);
		return GDK_EVENT_STOP;
	}
	if ((state & GDK_ALT_MASK) == 0)
		return GDK_EVENT_PROPAGATE;
	if (keyval == GDK_KEY_Up && index > 0)
	{
		self->idle_focus = index;
		ai_gui_queue_move(ai_gui_session_get_queue(self->session), index, index - 1);
		strip_sync(self);
		return GDK_EVENT_STOP;
	}
	if (keyval == GDK_KEY_Down && index + 1 < n)
	{
		self->idle_focus = index + 2;
		ai_gui_queue_move(ai_gui_session_get_queue(self->session), index, index + 1);
		strip_sync(self);
		return GDK_EVENT_STOP;
	}
	return GDK_EVENT_PROPAGATE;
}

static GdkContentProvider *
on_row_drag(
	GtkDragSource *source,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));

	return gdk_content_provider_new_typed(G_TYPE_UINT, row_index(row));
}

static void
on_row_drag_begin(
	GtkDragSource *source,
	GdkDrag       *drag,
	gpointer       user_data
){
	g_autoptr(GdkPaintable) picture =
		gtk_widget_paintable_new(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source)));

	gtk_drag_source_set_icon(source, picture, 12, 12);
}

static gboolean
on_row_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	AiGuiQueueStrip *self = user_data;
	GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(target));

	if (self->session == NULL || !G_VALUE_HOLDS_UINT(value))
		return FALSE;
	return ai_gui_queue_move(ai_gui_session_get_queue(self->session), g_value_get_uint(value), row_index(row));
}

static void
row_button(
	AiGuiQueueStrip *self,
	GtkWidget       *row,
	guint            index,
	const gchar     *icon,
	const gchar     *what,
	const gchar     *words
){
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "ai-small-button");
	gtk_widget_set_tooltip_text(button, words);
	g_object_set_data(G_OBJECT(button), "ai-index", GUINT_TO_POINTER(index));
	g_object_set_data(G_OBJECT(button), "ai-what", (gpointer)what);
	g_signal_connect(button, "clicked", G_CALLBACK(on_row_button), self);
	gtk_box_append(GTK_BOX(row), button);
}

static void
strip_sync(AiGuiQueueStrip *self)
{
	AiPromptQueue *queue = self->session != NULL ? ai_gui_session_get_queue(self->session) : NULL;
	guint n = queue != NULL ? ai_prompt_queue_get_length(queue) : 0;
	gboolean paused = queue != NULL && ai_prompt_queue_get_paused(queue);
	g_autofree gchar *words = g_strdup_printf(paused ? "%u queued, held back" : "%u queued", n);
	GtkWidget *child;
	guint i;

	gtk_widget_set_visible(GTK_WIDGET(self), n > 0);
	gtk_label_set_text(GTK_LABEL(self->head), words);
	gtk_button_set_icon_name(GTK_BUTTON(self->pause),
		paused ? "media-playback-start-symbolic" : "media-playback-pause-symbolic");
	gtk_widget_set_tooltip_text(self->pause, paused ? "Send these when a turn ends" : "Hold these back");
	while ((child = gtk_widget_get_first_child(self->rows)) != NULL)
		gtk_box_remove(GTK_BOX(self->rows), child);
	for (i = 0; i < n; i++)
	{
		GList *images = NULL;
		const gchar *text = ai_prompt_queue_get(queue, i, &images);
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
		GtkWidget *handle = gtk_image_new_from_icon_name("list-drag-handle-symbolic");
		GtkWidget *label;
		GtkEventController *keys = gtk_event_controller_key_new();
		GtkDragSource *drag = gtk_drag_source_new();
		GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_UINT, GDK_ACTION_MOVE);
		g_autofree gchar *line = g_strdup(text);

		g_object_set_data(G_OBJECT(row), "ai-index", GUINT_TO_POINTER(i));
		gtk_widget_add_css_class(row, "ai-queue-row");
		gtk_widget_set_focusable(row, TRUE);
		gtk_widget_add_css_class(handle, "ai-dim");
		gtk_widget_set_cursor_from_name(handle, "grab");
		gtk_box_append(GTK_BOX(row), handle);
		g_strdelimit(line, "\r\n\t", ' ');
		label = gtk_label_new(line);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_widget_set_hexpand(label, TRUE);
		gtk_widget_set_tooltip_text(label, text);
		gtk_box_append(GTK_BOX(row), label);
		if (images != NULL)
		{
			GtkWidget *clip = gtk_image_new_from_icon_name("mail-attachment-symbolic");

			gtk_widget_add_css_class(clip, "ai-dim");
			gtk_widget_set_tooltip_text(clip, "With attachments");
			gtk_box_append(GTK_BOX(row), clip);
		}
		row_button(self, row, i, "go-next-symbolic", "now", "Send it now");
		row_button(self, row, i, "document-edit-symbolic", "edit", "Edit it");
		row_button(self, row, i, "window-close-symbolic", "remove", "Do not send it");

		g_signal_connect(keys, "key-pressed", G_CALLBACK(on_row_key), self);
		gtk_widget_add_controller(row, keys);
		gtk_drag_source_set_actions(drag, GDK_ACTION_MOVE);
		g_signal_connect(drag, "prepare", G_CALLBACK(on_row_drag), self);
		g_signal_connect(drag, "drag-begin", G_CALLBACK(on_row_drag_begin), self);
		gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(drag));
		g_signal_connect(drop, "drop", G_CALLBACK(on_row_drop), self);
		gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(drop));
		gtk_box_append(GTK_BOX(self->rows), row);
		if (self->idle_focus == i + 1)
			gtk_widget_grab_focus(row);
	}
	self->idle_focus = 0;
}

void
ai_gui_queue_strip_set_session(
	AiGuiQueueStrip *self,
	AiGuiSession    *session
){
	g_return_if_fail(AI_GUI_IS_QUEUE_STRIP(self));

	if (self->session == session)
		return;
	if (self->session != NULL)
		g_clear_signal_handler(&self->queue_id, ai_gui_session_get_queue(self->session));
	g_set_object(&self->session, session);
	if (session != NULL)
		self->queue_id = g_signal_connect_swapped(ai_gui_session_get_queue(session), "notify",
			G_CALLBACK(strip_sync), self);
	strip_sync(self);
}

const gchar *
ai_gui_queue_css(void)
{
	return
	".ai-queue { background-color: alpha(@window_fg_color, 0.045); border-radius: 14px; padding: 4px 6px; margin-bottom: 6px; }\n"
	".ai-queue-head { padding: 0 4px 0 8px; }\n"
	".ai-queue-row { border-radius: 9px; padding: 1px 2px 1px 6px; font-size: 0.94em; }\n"
	".ai-queue-row:hover { background-color: alpha(@window_fg_color, 0.05); }\n"
	".ai-queue-row:focus { background-color: alpha(@accent_bg_color, 0.14); }\n"
	".ai-queue-row:drop(active) { box-shadow: inset 0 2px 0 0 @accent_bg_color; }\n";
}

static void
ai_gui_queue_strip_dispose(GObject *object)
{
	AiGuiQueueStrip *self = AI_GUI_QUEUE_STRIP(object);

	if (self->session != NULL)
		g_clear_signal_handler(&self->queue_id, ai_gui_session_get_queue(self->session));
	g_clear_object(&self->session);
	g_clear_pointer(&self->box, gtk_widget_unparent);
	G_OBJECT_CLASS(ai_gui_queue_strip_parent_class)->dispose(object);
}

static void
ai_gui_queue_strip_class_init(AiGuiQueueStripClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = ai_gui_queue_strip_dispose;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	signals[SIGNAL_EDIT] = g_signal_new("edit", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_UINT);
	signals[SIGNAL_SEND_NOW] = g_signal_new("send-now", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_UINT);
}

static void
ai_gui_queue_strip_init(AiGuiQueueStrip *self)
{
	GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *scroller = gtk_scrolled_window_new();

	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->box, "ai-queue");
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));
	gtk_widget_add_css_class(line, "ai-queue-head");
	self->head = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(self->head), 0.0f);
	gtk_widget_set_hexpand(self->head, TRUE);
	gtk_widget_add_css_class(self->head, "ai-caption");
	gtk_box_append(GTK_BOX(line), self->head);
	self->pause = gtk_button_new();
	gtk_widget_add_css_class(self->pause, "flat");
	gtk_widget_add_css_class(self->pause, "ai-small-button");
	g_signal_connect(self->pause, "clicked", G_CALLBACK(on_pause_clicked), self);
	gtk_box_append(GTK_BOX(line), self->pause);
	gtk_box_append(GTK_BOX(self->box), line);
	self->rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 150);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), self->rows);
	gtk_box_append(GTK_BOX(self->box), scroller);
	gtk_widget_set_visible(GTK_WIDGET(self), FALSE);
}

GtkWidget *
ai_gui_queue_strip_new(void)
{
	return g_object_new(AI_GUI_TYPE_QUEUE_STRIP, NULL);
}
