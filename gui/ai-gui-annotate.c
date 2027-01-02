/*
 * ai-gui-annotate.c - Marking up a picture before it is attached
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The marks are a list and the picture is never changed, so undo is
 * taking the last one off.  What is attached is a new picture with the
 * marks in its pixels: no layers, no metadata, and nothing below a blur.
 */

#include <math.h>
#include <string.h>

#include "ai-gui-annotate.h"
#include "ai-gui-i18n.h"

/* A blurred block is never smaller than this, in pixels of the picture.
 * A fine mosaic of a line of text can be read back by trying letters; one
 * with a single value for each few letters cannot. */
#define BLUR_MIN (24)

AiGuiMark *
ai_gui_mark_new(
	AiGuiMarkKind  kind,
	const GdkRGBA *colour,
	gdouble        width
){
	AiGuiMark *self = g_new0(AiGuiMark, 1);

	self->kind = kind;
	self->points = g_array_new(FALSE, FALSE, sizeof(graphene_point_t));
	self->colour = *colour;
	self->width = width;
	return self;
}

void
ai_gui_mark_free(AiGuiMark *self)
{
	if (self == NULL)
		return;
	g_array_unref(self->points);
	g_free(self->text);
	g_free(self);
}

/* The box between the first and the last point, inside the picture. */
static gboolean
mark_area(
	const AiGuiMark       *mark,
	gint                   width,
	gint                   height,
	cairo_rectangle_int_t *area
){
	const graphene_point_t *a;
	const graphene_point_t *b;
	gint x0;
	gint y0;
	gint x1;
	gint y1;

	if (mark->points->len < 2)
		return FALSE;
	a = &g_array_index(mark->points, graphene_point_t, 0);
	b = &g_array_index(mark->points, graphene_point_t, mark->points->len - 1);
	x0 = CLAMP((gint)floor(MIN(a->x, b->x)), 0, width);
	y0 = CLAMP((gint)floor(MIN(a->y, b->y)), 0, height);
	x1 = CLAMP((gint)ceil(MAX(a->x, b->x)), 0, width);
	y1 = CLAMP((gint)ceil(MAX(a->y, b->y)), 0, height);
	area->x = x0;
	area->y = y0;
	area->width = x1 - x0;
	area->height = y1 - y0;
	return area->width > 0 && area->height > 0;
}

/* Every block becomes its own average.  The values that were there are in
 * nothing but that one sum. */
static void
draw_blur(
	cairo_surface_t *surface,
	const AiGuiMark *mark
){
	cairo_rectangle_int_t area;
	guchar *data;
	gint stride;
	gint block;
	gint x;
	gint y;

	if (!mark_area(mark, cairo_image_surface_get_width(surface), cairo_image_surface_get_height(surface), &area))
		return;
	cairo_surface_flush(surface);
	data = cairo_image_surface_get_data(surface);
	stride = cairo_image_surface_get_stride(surface);
	block = MAX(BLUR_MIN, MIN(area.width, area.height) / 6);
	for (y = area.y; y < area.y + area.height; y += block)
	{
		for (x = area.x; x < area.x + area.width; x += block)
		{
			gint right = MIN(x + block, area.x + area.width);
			gint bottom = MIN(y + block, area.y + area.height);
			guint64 sum[4] = { 0, 0, 0, 0 };
			guint64 n = (guint64)(right - x) * (guint64)(bottom - y);
			guchar mean[4];
			gint i;
			gint j;
			gint c;

			for (j = y; j < bottom; j++)
				for (i = x; i < right; i++)
					for (c = 0; c < 4; c++)
						sum[c] += data[j * stride + i * 4 + c];
			for (c = 0; c < 4; c++)
				mean[c] = (guchar)(sum[c] / n);
			for (j = y; j < bottom; j++)
				for (i = x; i < right; i++)
					memcpy(data + j * stride + i * 4, mean, 4);
		}
	}
	cairo_surface_mark_dirty(surface);
}

static void
draw_mark(
	cairo_t         *cr,
	const AiGuiMark *mark
){
	const graphene_point_t *points = (const graphene_point_t *)(gpointer)mark->points->data;
	guint n = mark->points->len;
	guint i;

	if (n == 0)
		return;
	gdk_cairo_set_source_rgba(cr, &mark->colour);
	cairo_set_line_width(cr, mark->width);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	switch (mark->kind)
	{
		case AI_GUI_MARK_PEN:
			cairo_move_to(cr, points[0].x, points[0].y);
			for (i = 1; i < n; i++)
				cairo_line_to(cr, points[i].x, points[i].y);
			if (n == 1)
				cairo_line_to(cr, points[0].x, points[0].y);
			cairo_stroke(cr);
			break;
		case AI_GUI_MARK_BOX:
			if (n < 2)
				break;
			cairo_rectangle(cr, points[0].x, points[0].y,
				points[n - 1].x - points[0].x, points[n - 1].y - points[0].y);
			cairo_stroke(cr);
			break;
		case AI_GUI_MARK_ARROW:
		{
			gdouble dx;
			gdouble dy;
			gdouble length;
			gdouble head = mark->width * 4.5;

			if (n < 2)
				break;
			dx = points[n - 1].x - points[0].x;
			dy = points[n - 1].y - points[0].y;
			length = hypot(dx, dy);
			if (length < 1.0)
				break;
			dx /= length;
			dy /= length;
			cairo_move_to(cr, points[0].x, points[0].y);
			cairo_line_to(cr, points[n - 1].x - dx * head * 0.7, points[n - 1].y - dy * head * 0.7);
			cairo_stroke(cr);
			cairo_move_to(cr, points[n - 1].x, points[n - 1].y);
			cairo_line_to(cr, points[n - 1].x - dx * head - dy * head * 0.5, points[n - 1].y - dy * head + dx * head * 0.5);
			cairo_line_to(cr, points[n - 1].x - dx * head + dy * head * 0.5, points[n - 1].y - dy * head - dx * head * 0.5);
			cairo_close_path(cr);
			cairo_fill(cr);
			break;
		}
		case AI_GUI_MARK_TEXT:
		{
			g_autoptr(PangoLayout) layout = NULL;
			g_autoptr(PangoFontDescription) font = NULL;

			if (mark->text == NULL)
				break;
			layout = pango_cairo_create_layout(cr);
			font = pango_font_description_from_string("Sans Bold");
			pango_font_description_set_absolute_size(font, mark->width * 6.0 * PANGO_SCALE);
			pango_layout_set_font_description(layout, font);
			pango_layout_set_text(layout, mark->text, -1);

			/* An outline, so it reads on any picture. */
			cairo_move_to(cr, points[0].x, points[0].y);
			pango_cairo_layout_path(cr, layout);
			cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.9);
			cairo_set_line_width(cr, mark->width * 0.9);
			cairo_stroke_preserve(cr);
			gdk_cairo_set_source_rgba(cr, &mark->colour);
			cairo_fill(cr);
			break;
		}
		case AI_GUI_MARK_BLUR:
		case AI_GUI_MARK_CROP:
		default:
			break;
	}
}

/* @picture with all but the crop. */
static cairo_surface_t *
compose(
	cairo_surface_t *picture,
	GPtrArray       *marks
){
	gint width = cairo_image_surface_get_width(picture);
	gint height = cairo_image_surface_get_height(picture);
	cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	cairo_t *cr = cairo_create(out);
	guint i;

	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_surface(cr, picture, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	for (i = 0; i < marks->len; i++)
	{
		const AiGuiMark *mark = g_ptr_array_index(marks, i);

		if (mark->kind == AI_GUI_MARK_BLUR)
			draw_blur(out, mark);
		else
			draw_mark(cr, mark);
	}
	cairo_destroy(cr);
	return out;
}

static gboolean
crop_area(
	cairo_surface_t       *picture,
	GPtrArray             *marks,
	cairo_rectangle_int_t *area
){
	guint i;

	for (i = marks->len; i > 0; i--)
	{
		const AiGuiMark *mark = g_ptr_array_index(marks, i - 1);

		if (mark->kind == AI_GUI_MARK_CROP && mark_area(mark, cairo_image_surface_get_width(picture),
			cairo_image_surface_get_height(picture), area))
			return TRUE;
	}
	return FALSE;
}

cairo_surface_t *
ai_gui_annotate_apply(
	cairo_surface_t *picture,
	GPtrArray       *marks
){
	cairo_surface_t *all = compose(picture, marks);
	cairo_rectangle_int_t area;
	cairo_surface_t *out;
	cairo_t *cr;

	if (!crop_area(picture, marks, &area))
		return all;

	/* A new picture of that size: what was cut off is not in it. */
	out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, area.width, area.height);
	cr = cairo_create(out);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_surface(cr, all, -area.x, -area.y);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_destroy(all);
	return out;
}

/* ================================================================
 * The dialog
 * ================================================================ */

static const GdkRGBA COLOURS[] = {
	{ 0.90f, 0.16f, 0.22f, 1.0f },
	{ 0.98f, 0.66f, 0.10f, 1.0f },
	{ 0.16f, 0.66f, 0.38f, 1.0f },
	{ 0.15f, 0.45f, 0.92f, 1.0f },
	{ 0.05f, 0.05f, 0.05f, 1.0f },
	{ 1.0f, 1.0f, 1.0f, 1.0f }
};

static const gchar *const COLOUR_NAMES[] = { N_("Red"), N_("Orange"), N_("Green"), N_("Blue"), N_("Black"), N_("White") };

typedef struct
{
	AdwDialog         *dialog;
	GtkWidget         *area;
	GtkWidget         *undo;
	GtkWidget         *popover;
	GtkWidget         *entry;
	cairo_surface_t   *picture;
	cairo_surface_t   *shown;      /* with the marks that are finished */
	GPtrArray         *marks;
	AiGuiMark         *drawing;
	AiGuiMarkKind      tool;
	guint              colour;
	gdouble            scale;
	gdouble            left;
	gdouble            top;
	graphene_point_t   start;
	AiGuiAnnotateFunc  done;
	gpointer           user_data;
} Annotator;

static gdouble
annotator_pen(Annotator *self)
{
	/* The same to the eye whatever the size of the picture. */
	return MAX(3.0, cairo_image_surface_get_width(self->picture) / 280.0);
}

static void
annotator_layout(
	Annotator *self,
	gint       width,
	gint       height
){
	gdouble w = cairo_image_surface_get_width(self->picture);
	gdouble h = cairo_image_surface_get_height(self->picture);

	self->scale = MIN(1.0, MIN(width / w, height / h));
	self->left = (width - w * self->scale) / 2.0;
	self->top = (height - h * self->scale) / 2.0;
}

static graphene_point_t
annotator_point(
	Annotator *self,
	gdouble    x,
	gdouble    y
){
	graphene_point_t point;

	point.x = (gfloat)((x - self->left) / self->scale);
	point.y = (gfloat)((y - self->top) / self->scale);
	return point;
}

static void
annotator_refresh(Annotator *self)
{
	g_clear_pointer(&self->shown, cairo_surface_destroy);
	self->shown = compose(self->picture, self->marks);
	gtk_widget_set_sensitive(self->undo, self->marks->len > 0);
	gtk_widget_queue_draw(self->area);
}

static void
on_draw(
	GtkDrawingArea *area,
	cairo_t        *cr,
	gint            width,
	gint            height,
	gpointer        user_data
){
	Annotator *self = user_data;
	cairo_rectangle_int_t crop;
	gboolean cropped = crop_area(self->picture, self->marks, &crop);

	annotator_layout(self, width, height);
	cairo_translate(cr, self->left, self->top);
	cairo_scale(cr, self->scale, self->scale);
	cairo_set_source_surface(cr, self->shown, 0.0, 0.0);
	cairo_paint(cr);
	if (self->drawing != NULL)
	{
		if (self->drawing->kind == AI_GUI_MARK_BLUR || self->drawing->kind == AI_GUI_MARK_CROP)
		{
			cairo_rectangle_int_t box;

			if (mark_area(self->drawing, cairo_image_surface_get_width(self->picture),
				cairo_image_surface_get_height(self->picture), &box))
			{
				cairo_rectangle(cr, box.x, box.y, box.width, box.height);
				cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.35);
				cairo_fill_preserve(cr);
				cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.9);
				cairo_set_line_width(cr, 1.5 / self->scale);
				cairo_stroke(cr);
			}
		}
		else
		{
			draw_mark(cr, self->drawing);
		}
	}
	if (cropped)
	{
		/* What will be cut off, darkened. */
		cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
		cairo_rectangle(cr, 0.0, 0.0, cairo_image_surface_get_width(self->picture),
			cairo_image_surface_get_height(self->picture));
		cairo_rectangle(cr, crop.x, crop.y, crop.width, crop.height);
		cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.6);
		cairo_fill(cr);
	}
}

static void
on_drag_begin(
	GtkGestureDrag *gesture,
	gdouble         x,
	gdouble         y,
	gpointer        user_data
){
	Annotator *self = user_data;

	self->start.x = (gfloat)x;
	self->start.y = (gfloat)y;
	if (self->tool == AI_GUI_MARK_TEXT)
		return;
	g_clear_pointer(&self->drawing, ai_gui_mark_free);
	self->drawing = ai_gui_mark_new(self->tool, &COLOURS[self->colour], annotator_pen(self));
	{
		graphene_point_t point = annotator_point(self, x, y);

		g_array_append_val(self->drawing->points, point);
	}
}

static void
on_drag_update(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	Annotator *self = user_data;
	graphene_point_t point;

	if (self->drawing == NULL)
		return;
	point = annotator_point(self, self->start.x + dx, self->start.y + dy);
	if (self->drawing->kind != AI_GUI_MARK_PEN && self->drawing->points->len > 1)
		g_array_set_size(self->drawing->points, 1);
	g_array_append_val(self->drawing->points, point);
	gtk_widget_queue_draw(self->area);
}

static void
on_drag_end(
	GtkGestureDrag *gesture,
	gdouble         dx,
	gdouble         dy,
	gpointer        user_data
){
	Annotator *self = user_data;

	if (self->tool == AI_GUI_MARK_TEXT)
	{
		GdkRectangle where = { (gint)self->start.x, (gint)self->start.y, 1, 1 };

		gtk_popover_set_pointing_to(GTK_POPOVER(self->popover), &where);
		gtk_editable_set_text(GTK_EDITABLE(self->entry), "");
		gtk_popover_popup(GTK_POPOVER(self->popover));
		return;
	}
	if (self->drawing == NULL)
		return;
	/* A click with a tool that needs two points is not a mark. */
	if (self->drawing->points->len > 1 || self->drawing->kind == AI_GUI_MARK_PEN)
		g_ptr_array_add(self->marks, g_steal_pointer(&self->drawing));
	else
		g_clear_pointer(&self->drawing, ai_gui_mark_free);
	annotator_refresh(self);
}

static void
on_text_entered(
	GtkEntry *entry,
	gpointer  user_data
){
	Annotator *self = user_data;
	const gchar *text = gtk_editable_get_text(GTK_EDITABLE(entry));
	AiGuiMark *mark;
	graphene_point_t point;

	gtk_popover_popdown(GTK_POPOVER(self->popover));
	if (*text == '\0')
		return;
	mark = ai_gui_mark_new(AI_GUI_MARK_TEXT, &COLOURS[self->colour], annotator_pen(self));
	mark->text = g_strdup(text);
	point = annotator_point(self, self->start.x, self->start.y);
	g_array_append_val(mark->points, point);
	g_ptr_array_add(self->marks, mark);
	annotator_refresh(self);
}

static void
on_undo(
	GtkButton *button,
	gpointer   user_data
){
	Annotator *self = user_data;

	if (self->marks->len > 0)
		g_ptr_array_set_size(self->marks, (gint)self->marks->len - 1);
	annotator_refresh(self);
}

static void
on_tool(
	GtkToggleButton *button,
	gpointer         user_data
){
	if (gtk_toggle_button_get_active(button))
		((Annotator *)user_data)->tool = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "ai-tool"));
}

static void
on_colour(
	GtkToggleButton *button,
	gpointer         user_data
){
	if (gtk_toggle_button_get_active(button))
		((Annotator *)user_data)->colour = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "ai-colour"));
}

static void
on_swatch_draw(
	GtkDrawingArea *area,
	cairo_t        *cr,
	gint            width,
	gint            height,
	gpointer        user_data
){
	cairo_arc(cr, width / 2.0, height / 2.0, MIN(width, height) / 2.0 - 1.0, 0.0, 2.0 * G_PI);
	gdk_cairo_set_source_rgba(cr, user_data);
	cairo_fill_preserve(cr);
	cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.8);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);
}

static cairo_status_t
write_png(
	gpointer      closure,
	const guchar *data,
	guint         length
){
	g_byte_array_append(closure, data, length);
	return CAIRO_STATUS_SUCCESS;
}

static void
encode_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	GByteArray *out = g_byte_array_new();

	if (cairo_surface_write_to_png_stream(data, write_png, out) != CAIRO_STATUS_SUCCESS)
	{
		g_byte_array_unref(out);
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	g_task_return_pointer(task, g_byte_array_free_to_bytes(out), (GDestroyNotify)g_bytes_unref);
}

typedef struct
{
	AiGuiAnnotateFunc done;
	gpointer          user_data;
} Finish;

static void
on_encoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Finish *finish = user_data;
	g_autoptr(GBytes) bytes = g_task_propagate_pointer(G_TASK(result), NULL);

	finish->done(bytes, finish->user_data);
	g_free(finish);
}

static void
on_use(
	GtkButton *button,
	gpointer   user_data
){
	Annotator *self = user_data;
	g_autoptr(GTask) task = NULL;
	Finish *finish = g_new0(Finish, 1);

	finish->done = self->done;
	finish->user_data = self->user_data;
	self->done = NULL;
	task = g_task_new(NULL, NULL, on_encoded, finish);
	g_task_set_task_data(task, ai_gui_annotate_apply(self->picture, self->marks),
		(GDestroyNotify)cairo_surface_destroy);
	g_task_run_in_thread(task, encode_thread);
	adw_dialog_close(self->dialog);
}

static void
annotator_free(gpointer data)
{
	Annotator *self = data;

	if (self->done != NULL)
		self->done(NULL, self->user_data);
	g_clear_pointer(&self->picture, cairo_surface_destroy);
	g_clear_pointer(&self->shown, cairo_surface_destroy);
	g_clear_pointer(&self->drawing, ai_gui_mark_free);
	g_ptr_array_unref(self->marks);
	g_free(self);
}

static void
on_area_destroyed(
	GtkWidget *area,
	gpointer   user_data
){
	Annotator *self = user_data;

	g_clear_pointer(&self->popover, gtk_widget_unparent);
}

static cairo_surface_t *
surface_of(GdkTexture *texture)
{
	gint width = gdk_texture_get_width(texture);
	gint height = gdk_texture_get_height(texture);
	cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);

	gdk_texture_download(texture, cairo_image_surface_get_data(surface),
		(gsize)cairo_image_surface_get_stride(surface));
	cairo_surface_mark_dirty(surface);
	return surface;
}

void
ai_gui_annotate_present(
	GtkWidget         *parent,
	GdkTexture        *texture,
	AiGuiAnnotateFunc  done,
	gpointer           user_data
){
	static const struct { AiGuiMarkKind kind; const gchar *icon; const gchar *words; } TOOLS[] = {
		{ AI_GUI_MARK_PEN,   "document-edit-symbolic",        N_("Draw") },
		{ AI_GUI_MARK_ARROW, "go-next-symbolic",              N_("Arrow") },
		{ AI_GUI_MARK_BOX,   "checkbox-symbolic",             N_("Box") },
		{ AI_GUI_MARK_TEXT,  "insert-text-symbolic",          N_("Text") },
		{ AI_GUI_MARK_BLUR,  "view-conceal-symbolic",         N_("Make unreadable") },
		{ AI_GUI_MARK_CROP,  "edit-cut-symbolic",             N_("Crop") }
	};
	Annotator *self = g_new0(Annotator, 1);
	GtkWidget *view = adw_toolbar_view_new();
	GtkWidget *header = adw_header_bar_new();
	GtkWidget *bar = adw_wrap_box_new();
	GtkWidget *first = NULL;
	GtkWidget *use = gtk_button_new_with_label(_("Attach"));
	GtkGesture *drag = gtk_gesture_drag_new();
	guint i;

	g_return_if_fail(GDK_IS_TEXTURE(texture));
	g_return_if_fail(done != NULL);

	self->picture = surface_of(texture);
	self->marks = g_ptr_array_new_with_free_func((GDestroyNotify)ai_gui_mark_free);
	self->done = done;
	self->user_data = user_data;
	self->tool = AI_GUI_MARK_ARROW;
	self->dialog = adw_dialog_new();
	g_object_set_data_full(G_OBJECT(self->dialog), "ai-annotator", self, annotator_free);
	adw_dialog_set_title(self->dialog, _("Mark up"));
	adw_dialog_set_content_width(self->dialog, 1100);
	adw_dialog_set_content_height(self->dialog, 820);

	gtk_widget_set_halign(bar, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(bar, "ai-annotate-bar");
	for (i = 0; i < G_N_ELEMENTS(TOOLS); i++)
	{
		GtkWidget *button = gtk_toggle_button_new();

		gtk_button_set_icon_name(GTK_BUTTON(button), TOOLS[i].icon);
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_set_tooltip_text(button, _(TOOLS[i].words));
		g_object_set_data(G_OBJECT(button), "ai-tool", GINT_TO_POINTER(TOOLS[i].kind));
		if (first == NULL)
			first = button;
		else
			gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button), GTK_TOGGLE_BUTTON(first));
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), TOOLS[i].kind == self->tool);
		g_signal_connect(button, "toggled", G_CALLBACK(on_tool), self);
		adw_wrap_box_append(ADW_WRAP_BOX(bar), button);
	}
	first = NULL;
	for (i = 0; i < G_N_ELEMENTS(COLOURS); i++)
	{
		GtkWidget *button = gtk_toggle_button_new();
		GtkWidget *swatch = gtk_drawing_area_new();

		gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(swatch), 16);
		gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(swatch), 16);
		gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(swatch), on_swatch_draw, (gpointer)&COLOURS[i], NULL);
		gtk_button_set_child(GTK_BUTTON(button), swatch);
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_set_tooltip_text(button, _(COLOUR_NAMES[i]));
		g_object_set_data(G_OBJECT(button), "ai-colour", GUINT_TO_POINTER(i));
		if (first == NULL)
			first = button;
		else
			gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button), GTK_TOGGLE_BUTTON(first));
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), i == 0);
		g_signal_connect(button, "toggled", G_CALLBACK(on_colour), self);
		adw_wrap_box_append(ADW_WRAP_BOX(bar), button);
	}
	self->undo = gtk_button_new_from_icon_name("edit-undo-symbolic");
	gtk_widget_add_css_class(self->undo, "flat");
	gtk_widget_set_tooltip_text(self->undo, _("Take the last mark off"));
	g_signal_connect(self->undo, "clicked", G_CALLBACK(on_undo), self);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), self->undo);
	gtk_widget_add_css_class(use, "suggested-action");
	g_signal_connect(use, "clicked", G_CALLBACK(on_use), self);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), use);

	self->area = gtk_drawing_area_new();
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(self->area), on_draw, self, NULL);
	gtk_widget_set_vexpand(self->area, TRUE);
	gtk_widget_set_cursor_from_name(self->area, "crosshair");
	gtk_widget_set_margin_start(self->area, 12);
	gtk_widget_set_margin_end(self->area, 12);
	gtk_widget_set_margin_bottom(self->area, 12);
	gtk_accessible_update_property(GTK_ACCESSIBLE(self->area), GTK_ACCESSIBLE_PROPERTY_LABEL,
		_("The picture to mark up"), -1);
	g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), self);
	g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), self);
	g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), self);
	gtk_widget_add_controller(self->area, GTK_EVENT_CONTROLLER(drag));

	self->popover = gtk_popover_new();
	self->entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(self->entry), _("Text, then Enter"));
	g_signal_connect(self->entry, "activate", G_CALLBACK(on_text_entered), self);
	gtk_popover_set_child(GTK_POPOVER(self->popover), self->entry);
	gtk_widget_set_parent(self->popover, self->area);
	g_signal_connect(self->area, "destroy", G_CALLBACK(on_area_destroyed), self);

	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), bar);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), self->area);
	adw_dialog_set_child(self->dialog, view);
	annotator_refresh(self);
	adw_dialog_present(self->dialog, parent);
}

const gchar *
ai_gui_annotate_css(void)
{
	return ".ai-annotate-bar { padding: 0 6px 6px 6px; }\n"
	       ".ai-annotate-bar button { min-width: 30px; min-height: 30px; padding: 2px; }\n";
}
