/*
 * ai-gui-preview.c - Looking at what the conversation is talking about
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <math.h>
#include <string.h>

#include "ai-gui-annotate.h"
#include "ai-gui-composer.h"
#include "ai-gui-content.h"
#include "ai-gui-i18n.h"
#include "ai-gui-preview.h"

#define ZOOM_MIN (0.05)
#define ZOOM_MAX (16.0)

/* ================================================================
 * A picture that can be zoomed and moved
 * ================================================================ */

typedef struct
{
	GtkWidget  *dialog;
	GtkWidget  *stack;         /* what is being loaded, then it */
	GtkWidget  *header;
	GtkWidget  *title;
	GtkWidget  *scroller;
	GtkWidget  *picture;
	GtkWidget  *zoom_label;
	GdkTexture *texture;
	GBytes     *bytes;         /* the original, when there is one */
	gchar      *text;
	gchar      *name;
	gchar      *path;
	guint       line;
	gdouble     zoom;          /* 0: as large as fits */
	gdouble     drag_x;
	gdouble     drag_y;
	gdouble     pinch;
} Preview;

static void
preview_free(gpointer data)
{
	Preview *self = data;

	g_clear_object(&self->texture);
	g_clear_pointer(&self->bytes, g_bytes_unref);
	g_free(self->text);
	g_free(self->name);
	g_free(self->path);
	g_free(self);
}

static gdouble
preview_fit_zoom(Preview *self)
{
	gdouble width = gtk_widget_get_width(self->scroller);
	gdouble height = gtk_widget_get_height(self->scroller);

	if (width < 2.0 || height < 2.0)
		return 1.0;
	/* Down to fit, never up: blowing an icon across a window shows its
	 * interpolation. */
	return MIN(1.0, MIN(width / gdk_texture_get_width(self->texture),
	                    height / gdk_texture_get_height(self->texture)));
}

static void
preview_apply_zoom(Preview *self)
{
	gdouble zoom = self->zoom > 0.0 ? self->zoom : preview_fit_zoom(self);
	g_autofree gchar *words = g_strdup_printf("%.0f %%", zoom * 100.0);

	gtk_label_set_text(GTK_LABEL(self->zoom_label), words);
	if (self->zoom <= 0.0)
	{
		gtk_widget_set_size_request(self->picture, -1, -1);
		gtk_picture_set_can_shrink(GTK_PICTURE(self->picture), TRUE);
		return;
	}
	gtk_picture_set_can_shrink(GTK_PICTURE(self->picture), TRUE);
	gtk_widget_set_size_request(self->picture,
		(gint)ceil(gdk_texture_get_width(self->texture) * zoom),
		(gint)ceil(gdk_texture_get_height(self->texture) * zoom));
}

/* By @factor, with the middle of what is seen staying in the middle. */
static void
preview_zoom_by(
	Preview *self,
	gdouble  factor
){
	GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(self->scroller));
	GtkAdjustment *v = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroller));
	gdouble before = self->zoom > 0.0 ? self->zoom : preview_fit_zoom(self);
	gdouble after = CLAMP(before * factor, ZOOM_MIN, ZOOM_MAX);
	gdouble x = gtk_adjustment_get_value(h) + gtk_adjustment_get_page_size(h) / 2.0;
	gdouble y = gtk_adjustment_get_value(v) + gtk_adjustment_get_page_size(v) / 2.0;

	self->zoom = after;
	preview_apply_zoom(self);
	gtk_adjustment_set_value(h, x * after / before - gtk_adjustment_get_page_size(h) / 2.0);
	gtk_adjustment_set_value(v, y * after / before - gtk_adjustment_get_page_size(v) / 2.0);
}

static void
on_zoom_in(
	GtkButton *button,
	gpointer   user_data
){
	preview_zoom_by(user_data, 1.25);
}

static void
on_zoom_out(
	GtkButton *button,
	gpointer   user_data
){
	preview_zoom_by(user_data, 0.8);
}

static void
on_zoom_fit(
	GtkButton *button,
	gpointer   user_data
){
	Preview *self = user_data;

	/* To fit, and from there to its own size. */
	self->zoom = self->zoom > 0.0 ? 0.0 : 1.0;
	preview_apply_zoom(self);
}

static gboolean
on_preview_scroll(
	GtkEventControllerScroll *controller,
	gdouble                   dx,
	gdouble                   dy,
	gpointer                  user_data
){
	GdkModifierType state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(controller));

	if ((state & GDK_CONTROL_MASK) == 0)
		return GDK_EVENT_PROPAGATE;
	preview_zoom_by(user_data, pow(1.15, -dy));
	return GDK_EVENT_STOP;
}

static void
on_drag_begin(
	GtkGestureDrag *gesture,
	gdouble         x,
	gdouble         y,
	gpointer        user_data
){
	Preview *self = user_data;

	self->drag_x = gtk_adjustment_get_value(gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(self->scroller)));
	self->drag_y = gtk_adjustment_get_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroller)));
	gtk_widget_set_cursor_from_name(self->scroller, "grabbing");
}

static void
on_drag_update(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	Preview *self = user_data;

	gtk_adjustment_set_value(gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(self->scroller)), self->drag_x - dx);
	gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroller)), self->drag_y - dy);
}

static void
on_drag_end(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	gtk_widget_set_cursor_from_name(((Preview *)user_data)->scroller, "grab");
}

static void
on_pinch_begin(
	GtkGesture       *gesture,
	GdkEventSequence *sequence,
	gpointer          user_data
){
	((Preview *)user_data)->pinch = 1.0;
}

static void
on_pinch(
	GtkGestureZoom *gesture,
	gdouble         scale,
	gpointer        user_data
){
	Preview *self = user_data;

	preview_zoom_by(self, scale / self->pinch);
	self->pinch = scale;
}

/* ================================================================
 * Copy, save, mark up, open elsewhere
 * ================================================================ */

static void
on_copy_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Preview *self = user_data;
	GdkClipboard *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(button));

	if (self->texture != NULL)
		gdk_clipboard_set_texture(clipboard, self->texture);
	else if (self->text != NULL)
		gdk_clipboard_set_text(clipboard, self->text);
	gtk_button_set_icon_name(button, "object-select-symbolic");
}

static void
on_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!g_file_replace_contents_finish(G_FILE(source), result, NULL, &error))
		g_message("ai-gui: could not save: %s", error->message);
}

static void
on_save_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GBytes) bytes = user_data;
	g_autoptr(GFile) file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, NULL);

	if (file != NULL && g_bytes_get_size(bytes) > 0)
		g_file_replace_contents_bytes_async(file, bytes, NULL, FALSE, G_FILE_CREATE_NONE, NULL, on_written, NULL);
}

static void
on_save_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Preview *self = user_data;
	g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));
	GBytes *bytes = self->bytes != NULL ? g_bytes_ref(self->bytes)
		: self->texture != NULL ? gdk_texture_save_to_png_bytes(self->texture)
		: self->text != NULL ? g_bytes_new(self->text, strlen(self->text)) : NULL;

	if (bytes == NULL)
		return;
	gtk_file_dialog_set_title(dialog, _("Save a copy"));
	gtk_file_dialog_set_initial_name(dialog, self->name);
	gtk_file_dialog_save(dialog, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL, on_save_chosen, bytes);
}

static void
on_marked_up(
	GBytes   *png,
	gpointer  user_data
){
	GtkWidget *window = user_data;

	if (png != NULL && AI_GUI_IS_WINDOW(window))
	{
		GtkWidget *composer = ai_gui_window_get_composer(AI_GUI_WINDOW(window));

		if (composer != NULL)
			ai_gui_composer_attach_bytes(AI_GUI_COMPOSER(composer), png, "marked-up.png");
	}
	g_object_unref(window);
}

static void
on_mark_up_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Preview *self = user_data;
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));
	g_autoptr(GdkTexture) texture = g_object_ref(self->texture);

	if (!AI_GUI_IS_WINDOW(root))
		return;
	adw_dialog_close(ADW_DIALOG(self->dialog));
	ai_gui_annotate_present(GTK_WIDGET(root), texture, on_marked_up, g_object_ref(root));
}

static void
on_open_elsewhere(
	GtkButton *button,
	gpointer   user_data
){
	Preview *self = user_data;
	g_autoptr(GFile) file = g_file_new_for_path(self->path);
	g_autoptr(GtkFileLauncher) launcher = gtk_file_launcher_new(file);
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));

	gtk_file_launcher_launch(launcher, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL, NULL, NULL);
}

static GtkWidget *
header_button(
	Preview     *self,
	const gchar *icon,
	const gchar *words,
	GCallback    clicked
){
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, words);
	g_signal_connect(button, "clicked", clicked, self);
	return button;
}

static Preview *
preview_new(
	const gchar *name,
	const gchar *subtitle
){
	Preview *self = g_new0(Preview, 1);
	GtkWidget *view = adw_toolbar_view_new();

	self->name = g_strdup(name != NULL && *name != '\0' ? name : "file");
	self->dialog = GTK_WIDGET(adw_dialog_new());
	self->header = adw_header_bar_new();
	self->title = adw_window_title_new(self->name, subtitle);
	self->stack = gtk_stack_new();
	g_object_set_data_full(G_OBJECT(self->dialog), "ai-preview", self, preview_free);
	adw_dialog_set_title(ADW_DIALOG(self->dialog), self->name);
	adw_dialog_set_content_width(ADW_DIALOG(self->dialog), 980);
	adw_dialog_set_content_height(ADW_DIALOG(self->dialog), 760);
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(self->header), self->title);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), self->header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), self->stack);
	adw_dialog_set_child(ADW_DIALOG(self->dialog), view);
	return self;
}

/* ================================================================
 * The two things it can show
 * ================================================================ */

static void
preview_show_texture(Preview *self)
{
	GtkEventController *scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
	GtkGesture *drag = gtk_gesture_drag_new();
	GtkGesture *pinch = gtk_gesture_zoom_new();
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *reset;

	self->picture = gtk_picture_new_for_paintable(GDK_PAINTABLE(self->texture));
	gtk_picture_set_content_fit(GTK_PICTURE(self->picture), GTK_CONTENT_FIT_SCALE_DOWN);
	gtk_widget_set_halign(self->picture, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(self->picture, GTK_ALIGN_CENTER);
	self->scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroller), self->picture);
	gtk_widget_set_cursor_from_name(self->scroller, "grab");

	gtk_event_controller_set_propagation_phase(scroll, GTK_PHASE_CAPTURE);
	g_signal_connect(scroll, "scroll", G_CALLBACK(on_preview_scroll), self);
	gtk_widget_add_controller(self->scroller, scroll);
	g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), self);
	g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), self);
	g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), self);
	gtk_widget_add_controller(self->scroller, GTK_EVENT_CONTROLLER(drag));
	g_signal_connect(pinch, "begin", G_CALLBACK(on_pinch_begin), self);
	g_signal_connect(pinch, "scale-changed", G_CALLBACK(on_pinch), self);
	gtk_widget_add_controller(self->scroller, GTK_EVENT_CONTROLLER(pinch));

	gtk_box_append(GTK_BOX(bar), header_button(self, "zoom-out-symbolic", _("Smaller"), G_CALLBACK(on_zoom_out)));
	reset = gtk_button_new();
	self->zoom_label = gtk_label_new("");
	gtk_label_set_width_chars(GTK_LABEL(self->zoom_label), 6);
	gtk_button_set_child(GTK_BUTTON(reset), self->zoom_label);
	gtk_widget_add_css_class(reset, "flat");
	gtk_widget_set_tooltip_text(reset, _("Fit the window, or its own size"));
	g_signal_connect(reset, "clicked", G_CALLBACK(on_zoom_fit), self);
	gtk_box_append(GTK_BOX(bar), reset);
	gtk_box_append(GTK_BOX(bar), header_button(self, "zoom-in-symbolic", _("Larger"), G_CALLBACK(on_zoom_in)));
	adw_header_bar_pack_start(ADW_HEADER_BAR(self->header), bar);

	adw_header_bar_pack_end(ADW_HEADER_BAR(self->header),
		header_button(self, "document-save-symbolic", _("Save a copy"), G_CALLBACK(on_save_clicked)));
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->header),
		header_button(self, "edit-copy-symbolic", _("Copy the picture"), G_CALLBACK(on_copy_clicked)));
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->header),
		header_button(self, "document-edit-symbolic", _("Mark it up and attach that"), G_CALLBACK(on_mark_up_clicked)));

	gtk_stack_add_child(GTK_STACK(self->stack), self->scroller);
	gtk_stack_set_visible_child(GTK_STACK(self->stack), self->scroller);
	preview_apply_zoom(self);
}

static gboolean
on_scroll_to_line(
	GtkWidget     *view,
	GdkFrameClock *clock,
	gpointer       user_data
){
	GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));

	gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(view), gtk_text_buffer_get_insert(buffer), 0.0, TRUE, 0.0, 0.35);
	return G_SOURCE_REMOVE;
}

static void
preview_show_text(
	Preview  *self,
	gboolean  truncated
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *view = gtk_text_view_new();
	GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));

	if (truncated)
	{
		GtkWidget *banner = adw_banner_new(_("Showing the first megabyte. The file goes on."));

		adw_banner_set_revealed(ADW_BANNER(banner), TRUE);
		gtk_box_append(GTK_BOX(box), banner);
	}
	gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
	gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 10);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(view), 10);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 14);
	gtk_text_view_set_right_margin(GTK_TEXT_VIEW(view), 14);
	gtk_text_buffer_set_text(buffer, self->text, -1);
	if (self->line > 0)
	{
		GtkTextTag *tag = gtk_text_buffer_create_tag(buffer, NULL,
			"paragraph-background-rgba", &(GdkRGBA){ 0.55f, 0.55f, 0.75f, 0.28f }, NULL);
		GtkTextIter start;
		GtkTextIter end;

		gtk_text_buffer_get_iter_at_line(buffer, &start, (gint)self->line - 1);
		end = start;
		gtk_text_iter_forward_line(&end);
		gtk_text_buffer_apply_tag(buffer, tag, &start, &end);
		gtk_text_buffer_place_cursor(buffer, &start);
		gtk_widget_add_tick_callback(view, on_scroll_to_line, NULL, NULL);
	}
	self->scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroller), view);
	gtk_widget_set_vexpand(self->scroller, TRUE);
	gtk_box_append(GTK_BOX(box), self->scroller);

	adw_header_bar_pack_end(ADW_HEADER_BAR(self->header),
		header_button(self, "edit-copy-symbolic", _("Copy all of it"), G_CALLBACK(on_copy_clicked)));
	if (self->path == NULL)
		adw_header_bar_pack_end(ADW_HEADER_BAR(self->header),
			header_button(self, "document-save-symbolic", _("Save a copy"), G_CALLBACK(on_save_clicked)));
	gtk_stack_add_child(GTK_STACK(self->stack), box);
	gtk_stack_set_visible_child(GTK_STACK(self->stack), box);
}

static void
preview_show_nothing(
	Preview     *self,
	const gchar *words
){
	GtkWidget *page = adw_status_page_new();

	adw_status_page_set_icon_name(ADW_STATUS_PAGE(page), "text-x-generic-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(page), _("Nothing to show"));
	adw_status_page_set_description(ADW_STATUS_PAGE(page), NULL);
	{
		/* A plain label: the description is markup, and this has a path. */
		GtkWidget *label = gtk_label_new(words);

		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		adw_status_page_set_child(ADW_STATUS_PAGE(page), label);
	}
	gtk_stack_add_child(GTK_STACK(self->stack), page);
	gtk_stack_set_visible_child(GTK_STACK(self->stack), page);
}

/* ================================================================
 * Loading a file
 * ================================================================ */

typedef struct
{
	GdkTexture *texture;
	GBytes     *bytes;
	gchar      *text;
	gboolean    truncated;
	gchar      *words;
} Loaded;

static void
loaded_free(gpointer data)
{
	Loaded *loaded = data;

	g_clear_object(&loaded->texture);
	g_clear_pointer(&loaded->bytes, g_bytes_unref);
	g_free(loaded->text);
	g_free(loaded->words);
	g_free(loaded);
}

static void
load_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	const gchar *path = data;
	Loaded *loaded = g_new0(Loaded, 1);
	g_autoptr(GError) error = NULL;

	switch (ai_gui_content_classify(path, NULL))
	{
		case AI_GUI_CONTENT_IMAGE:
		{
			gchar *contents = NULL;
			gsize size = 0;

			if (g_file_get_contents(path, &contents, &size, &error))
			{
				loaded->bytes = g_bytes_new_take(contents, size);
				loaded->texture = gdk_texture_new_from_bytes(loaded->bytes, &error);
			}
			break;
		}
		case AI_GUI_CONTENT_TEXT:
			loaded->text = ai_gui_content_read_text(path, &loaded->truncated, &error);
			break;
		case AI_GUI_CONTENT_UNKNOWN:
		default:
			loaded->words = g_strdup(_("This is not a picture, and not text this window can read."));
			break;
	}
	if (error != NULL)
		loaded->words = g_strdup(error->message);
	g_task_return_pointer(task, loaded, loaded_free);
}

static void
on_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Loaded *loaded = g_task_propagate_pointer(G_TASK(result), NULL);
	Preview *self = g_object_get_data(source, "ai-preview");

	if (loaded == NULL || self == NULL)
		return;
	self->texture = g_steal_pointer(&loaded->texture);
	self->bytes = g_steal_pointer(&loaded->bytes);
	self->text = g_steal_pointer(&loaded->text);
	if (self->texture != NULL)
	{
		g_autofree gchar *words = g_strdup_printf("%d \xc3\x97 %d \xc2\xb7 %s", gdk_texture_get_width(self->texture),
			gdk_texture_get_height(self->texture), self->path);

		adw_window_title_set_subtitle(ADW_WINDOW_TITLE(self->title), words);
		preview_show_texture(self);
	}
	else if (self->text != NULL)
	{
		preview_show_text(self, loaded->truncated);
	}
	else
	{
		preview_show_nothing(self, loaded->words);
	}
	loaded_free(loaded);
}

void
ai_gui_preview_present_file_at(
	GtkWidget   *parent,
	const gchar *path,
	guint        line
){
	g_autofree gchar *name = NULL;
	g_autoptr(GTask) task = NULL;
	Preview *self;
	GtkWidget *wait;

	g_return_if_fail(path != NULL);

	name = g_path_get_basename(path);
	self = preview_new(name, path);
	self->path = g_strdup(path);
	self->line = line;
	wait = gtk_spinner_new();
	gtk_spinner_start(GTK_SPINNER(wait));
	gtk_widget_set_halign(wait, GTK_ALIGN_CENTER);
	gtk_stack_add_child(GTK_STACK(self->stack), wait);
	adw_header_bar_pack_end(ADW_HEADER_BAR(self->header),
		header_button(self, "document-open-symbolic", _("Open in the desktop's own program"), G_CALLBACK(on_open_elsewhere)));
	task = g_task_new(self->dialog, NULL, on_loaded, NULL);
	g_task_set_task_data(task, g_strdup(path), g_free);
	g_task_run_in_thread(task, load_thread);
	adw_dialog_present(ADW_DIALOG(self->dialog), parent);
}

void
ai_gui_preview_present_file(
	GtkWidget   *parent,
	const gchar *path
){
	ai_gui_preview_present_file_at(parent, path, 0);
}

void
ai_gui_preview_present_text(
	GtkWidget   *parent,
	const gchar *title,
	const gchar *text
){
	Preview *self = preview_new(title, NULL);

	self->text = g_utf8_make_valid(text != NULL ? text : "", -1);
	preview_show_text(self, FALSE);
	adw_dialog_present(ADW_DIALOG(self->dialog), parent);
}

static GdkTexture *
image_texture(
	AiImageContent  *image,
	GBytes         **out_bytes
){
	AiImage *payload = ai_image_content_get_image(image);
	GBytes *bytes = payload != NULL ? ai_image_get_bytes(payload) : NULL;
	g_autoptr(GError) error = NULL;
	GdkTexture *texture;

	if (out_bytes != NULL)
		*out_bytes = bytes;
	if (bytes == NULL)
		return NULL;
	texture = gdk_texture_new_from_bytes(bytes, &error);
	if (texture == NULL)
		g_debug("ai-gui: cannot decode an attachment: %s", error->message);
	return texture;
}

void
ai_gui_preview_present_image(
	GtkWidget      *parent,
	AiImageContent *image,
	const gchar    *name
){
	GBytes *bytes = NULL;
	GdkTexture *texture;
	g_autofree gchar *subtitle = NULL;
	Preview *self;

	g_return_if_fail(AI_IS_IMAGE_CONTENT(image));

	texture = image_texture(image, &bytes);
	if (texture != NULL)
		subtitle = g_strdup_printf(_("%d \xc3\x97 %d \xc2\xb7 %.0f KiB"), gdk_texture_get_width(texture),
			gdk_texture_get_height(texture), (gdouble)g_bytes_get_size(bytes) / 1024.0);
	self = preview_new(name, subtitle);
	self->texture = texture;
	self->bytes = bytes != NULL ? g_bytes_ref(bytes) : NULL;
	if (texture != NULL)
		preview_show_texture(self);
	else
		preview_show_nothing(self, _("This picture cannot be read."));
	adw_dialog_present(ADW_DIALOG(self->dialog), parent);
}

GtkWidget *
ai_gui_preview_thumbnail(
	AiImageContent *image,
	gint            size
){
	g_autoptr(GdkTexture) texture = NULL;
	GtkWidget *picture;

	g_return_val_if_fail(AI_IS_IMAGE_CONTENT(image), NULL);

	texture = image_texture(image, NULL);
	if (texture == NULL)
		return NULL;
	picture = gtk_picture_new_for_paintable(GDK_PAINTABLE(texture));
	gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_COVER);
	gtk_widget_set_size_request(picture, size, size);
	gtk_widget_set_overflow(picture, GTK_OVERFLOW_HIDDEN);
	gtk_widget_add_css_class(picture, "ai-thumbnail");
	return picture;
}
