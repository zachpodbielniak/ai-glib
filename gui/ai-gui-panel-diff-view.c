/*
 * ai-gui-panel-diff-view.c - Draws a diff, a screenful at a time
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every row is as high as the next, so what is on screen is known by
 * division: a diff of twenty thousand lines costs what a screenful costs.
 * The rows, their spans and the changed words are the library's; this
 * turns them into colour.
 */

#include "ai-gui-panel-diff-view.h"
#include "ai-gui-style.h"

#include <math.h>
#include <string.h>

#define EDGE (8)

struct _AiGuiDiffView
{
	GtkWidget            parent_instance;
	GtkAdjustment       *adjustments[2];      /* horizontal, vertical */
	GtkScrollablePolicy  policies[2];

	AiDiff              *diff;
	GPtrArray           *renderings;
	GArray              *rows;
	gint                 cursor;
	gint                 anchor;              /* -1 when nothing is marked */
	gboolean             old_side;
	gchar               *needle;

	gint                 row_height;
	gint                 baseline;
	gdouble              cell;
	guint                columns;
	gint                 pressed;             /* row of a drag, or -1 */
};

enum
{
	PROP_0,
	PROP_HADJUSTMENT,
	PROP_VADJUSTMENT,
	PROP_HSCROLL_POLICY,
	PROP_VSCROLL_POLICY
};

enum
{
	SIGNAL_MOVED,
	SIGNAL_FOLD,
	SIGNAL_COLUMNS,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_TYPE_WITH_CODE(AiGuiDiffView, ai_gui_diff_view, GTK_TYPE_WIDGET,
	G_IMPLEMENT_INTERFACE(GTK_TYPE_SCROLLABLE, NULL))

static AiGuiDiffRow *
row_at(AiGuiDiffView *self, gint index)
{
	if (self->rows == NULL || index < 0 || (guint)index >= self->rows->len)
		return NULL;
	return &g_array_index(self->rows, AiGuiDiffRow, index);
}

static gint
n_rows(AiGuiDiffView *self)
{
	return self->rows != NULL ? (gint)self->rows->len : 0;
}

static gdouble
offset(AiGuiDiffView *self)
{
	/* Whole pixels, or the letters are smeared. */
	return self->adjustments[1] != NULL ? floor(gtk_adjustment_get_value(self->adjustments[1])) : 0.0;
}

/* ---- geometry ----------------------------------------------------------------- */

static void
measure_font(AiGuiDiffView *self)
{
	PangoContext *context = gtk_widget_get_pango_context(GTK_WIDGET(self));
	PangoFontMetrics *metrics = pango_context_get_metrics(context, NULL, NULL);
	gint ascent = pango_font_metrics_get_ascent(metrics);
	gint descent = pango_font_metrics_get_descent(metrics);

	self->row_height = PANGO_PIXELS_CEIL(ascent + descent) + 3;
	self->baseline = PANGO_PIXELS_CEIL(ascent) + 1;
	{
		/* What text really takes: the metrics' own width is rounded. */
		g_autoptr(PangoLayout) ruler = gtk_widget_create_pango_layout(GTK_WIDGET(self), "0000000000000000000000000000000000000000");
		gint width = 0;

		pango_layout_get_size(ruler, &width, NULL);
		self->cell = (gdouble)width / PANGO_SCALE / 40.0;
	}
	pango_font_metrics_unref(metrics);
}

static void
adjust(AiGuiDiffView *self)
{
	gint width = gtk_widget_get_width(GTK_WIDGET(self));
	gint height = gtk_widget_get_height(GTK_WIDGET(self));
	gdouble all = (gdouble)n_rows(self) * self->row_height + EDGE;

	if (self->adjustments[1] != NULL && height > 0)
		gtk_adjustment_configure(self->adjustments[1], CLAMP(offset(self), 0.0, MAX(all - height, 0.0)), 0.0,
		                         MAX(all, height), self->row_height * 3.0, height * 0.9, height);
	if (self->adjustments[0] != NULL && width > 0)
		gtk_adjustment_configure(self->adjustments[0], 0.0, 0.0, width, 10.0, width, width);
}

static void
ai_gui_diff_view_size_allocate(GtkWidget *widget, gint width, gint height, gint baseline)
{
	AiGuiDiffView *self = AI_GUI_DIFF_VIEW(widget);
	guint columns;

	measure_font(self);
	columns = (guint)MAX((width - 2 * EDGE) / MAX(self->cell, 1.0), 20.0);
	adjust(self);
	if (columns != self->columns)
	{
		self->columns = columns;
		g_signal_emit(self, signals[SIGNAL_COLUMNS], 0);
	}
}

static void
ai_gui_diff_view_measure(GtkWidget *widget, GtkOrientation orientation, gint for_size, gint *minimum, gint *natural,
                         gint *minimum_baseline, gint *natural_baseline)
{
	*minimum = orientation == GTK_ORIENTATION_HORIZONTAL ? 160 : 60;
	*natural = orientation == GTK_ORIENTATION_HORIZONTAL ? 600 : 400;
}

/* ---- drawing -------------------------------------------------------------------- */

static void
fill(GtkSnapshot *snapshot, GdkRGBA colour, gdouble alpha, gdouble x, gdouble y, gdouble width, gdouble height)
{
	graphene_rect_t area;

	if (width <= 0.0)
		return;
	colour.alpha = (gfloat)alpha;
	graphene_rect_init(&area, (gfloat)x, (gfloat)y, (gfloat)width, (gfloat)height);
	gtk_snapshot_append_color(snapshot, &colour, &area);
}

static void
colour_for(AiGuiDiffView *self, AiStyleTag tag, GdkRGBA *out)
{
	if (!ai_gui_style_tag_colour(tag, out))
		gtk_widget_get_color(GTK_WIDGET(self), out);
}

static void
draw_text(AiGuiDiffView *self, GtkSnapshot *snapshot, PangoLayout *layout, gdouble x, gdouble y)
{
	GdkRGBA text;
	graphene_point_t point;

	gtk_widget_get_color(GTK_WIDGET(self), &text);
	gtk_snapshot_save(snapshot);
	graphene_point_init(&point, (gfloat)x, (gfloat)(y + self->baseline - PANGO_PIXELS(pango_layout_get_baseline(layout))));
	gtk_snapshot_translate(snapshot, &point);
	gtk_snapshot_append_layout(snapshot, layout, &text);
	gtk_snapshot_restore(snapshot);
}

/* The first span that reaches past @from. */
static guint
first_span(AiRenderedText *text, guint from)
{
	guint low = 0, high = ai_rendered_text_get_n_spans(text);

	while (low < high)
	{
		guint middle = (low + high) / 2, start = 0, length = 0;

		ai_rendered_text_get_span(text, middle, &start, &length, NULL);
		if (start + length <= from)
			low = middle + 1;
		else
			high = middle;
	}
	return low;
}

static guint
first_emphasis(AiDiffRendering *drawn, guint from)
{
	guint low = 0, high = ai_diff_rendering_get_n_emphasis(drawn);

	while (low < high)
	{
		guint middle = (low + high) / 2, start = 0, length = 0;

		ai_diff_rendering_get_emphasis(drawn, middle, &start, &length, NULL);
		if (start + length <= from)
			low = middle + 1;
		else
			high = middle;
	}
	return low;
}

static gdouble
x_of(PangoLayout *layout, guint index)
{
	gint x = 0;

	pango_layout_line_index_to_x(pango_layout_get_line_readonly(layout, 0), (gint)index, FALSE, &x);
	return (gdouble)x / PANGO_SCALE;
}

static void
add_colour(PangoAttrList *list, const GdkRGBA *colour, guint start, guint end)
{
	PangoAttribute *attribute = pango_attr_foreground_new((guint16)(colour->red * 65535.0), (guint16)(colour->green * 65535.0),
	                                                      (guint16)(colour->blue * 65535.0));

	attribute->start_index = start;
	attribute->end_index = end;
	pango_attr_list_insert(list, attribute);
}

/* Every place where what is searched for stands in the row. */
static void
draw_matches(AiGuiDiffView *self, GtkSnapshot *snapshot, PangoLayout *layout, const gchar *text, gdouble y)
{
	g_autofree gchar *folded = NULL;
	g_autofree gchar *lower = NULL;
	const gchar *in, *at;
	GdkRGBA colour;

	if (self->needle == NULL)
		return;
	lower = g_ascii_strdown(self->needle, -1);
	/* ASCII only here, so that offsets stay those of the text. */
	folded = strcmp(lower, self->needle) == 0 ? g_ascii_strdown(text, -1) : g_strdup(text);
	in = folded;
	colour_for(self, AI_STYLE_TOOL_PENDING, &colour);
	while ((at = strstr(in, self->needle)) != NULL)
	{
		guint start = (guint)(at - folded);
		gdouble x = x_of(layout, start);

		fill(snapshot, colour, 0.40, EDGE + x, y, x_of(layout, start + (guint)strlen(self->needle)) - x, self->row_height);
		in = at + strlen(self->needle);
	}
}

static void
draw_file(AiGuiDiffView *self, GtkSnapshot *snapshot, const AiGuiDiffRow *row, gdouble y, gint width, gboolean closed)
{
	AiDiffFile *file = ai_diff_get_file(self->diff, row->file);
	g_autofree gchar *path = ai_gui_diff_row_dup_text(self->diff, self->renderings, row, NULL);
	g_autofree gchar *counts = NULL;
	g_autoptr(PangoLayout) layout = NULL;
	g_autoptr(PangoLayout) numbers = NULL;
	g_autoptr(PangoAttrList) attributes = pango_attr_list_new();
	GdkRGBA text, added, removed, page;
	gint right = 0;
	gchar *plus;

	gtk_widget_get_color(GTK_WIDGET(self), &text);
	colour_for(self, AI_STYLE_ADDED, &added);
	colour_for(self, AI_STYLE_REMOVED, &removed);

	/* Opaque, since rows pass under it when it stands at the top. */
	ai_gui_page_colour(&page);
	fill(snapshot, page, 1.0, 0, y, width, self->row_height);
	fill(snapshot, text, 0.09, 0, y, width, self->row_height);

	counts = ai_diff_file_get_is_binary(file) ? g_strdup("binary")
		: g_strdup_printf("+%u \xe2\x88\x92%u", ai_diff_file_get_additions(file), ai_diff_file_get_deletions(file));
	numbers = gtk_widget_create_pango_layout(GTK_WIDGET(self), counts);
	plus = strchr(counts, ' ');
	if (plus != NULL)
	{
		add_colour(attributes, &added, 0, (guint)(plus - counts));
		add_colour(attributes, &removed, (guint)(plus - counts), G_MAXUINT);
		pango_layout_set_attributes(numbers, attributes);
	}
	pango_layout_get_pixel_size(numbers, &right, NULL);
	draw_text(self, snapshot, numbers, width - EDGE - right, y);

	{
		g_autofree gchar *shown = g_strdup_printf("%s %s", closed ? "\xe2\x96\xb8" : "\xe2\x96\xbe", path);
		g_autoptr(PangoAttrList) bold = pango_attr_list_new();

		layout = gtk_widget_create_pango_layout(GTK_WIDGET(self), shown);
		pango_attr_list_insert(bold, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
		pango_layout_set_attributes(layout, bold);
		pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_START);
		pango_layout_set_width(layout, MAX(width - 3 * EDGE - right, 20) * PANGO_SCALE);
		draw_text(self, snapshot, layout, EDGE, y);
	}
}

static void
draw_row(AiGuiDiffView *self, GtkSnapshot *snapshot, gint index, gdouble y, gint width)
{
	const AiGuiDiffRow *row = row_at(self, index);
	AiDiffFile *file = ai_diff_get_file(self->diff, row->file);
	g_autoptr(PangoLayout) layout = NULL;
	g_autoptr(PangoAttrList) attributes = NULL;
	g_autofree gchar *text = NULL;
	GdkRGBA colour;
	guint start = 0, length;

	if (row->kind == AI_GUI_DIFF_FILE)
	{
		const AiGuiDiffRow *next = row_at(self, index + 1);

		draw_file(self, snapshot, row, y, width, next == NULL || next->file != row->file);
		return;
	}
	text = ai_gui_diff_row_dup_text(self->diff, self->renderings, row, &start);
	length = (guint)strlen(text);
	layout = gtk_widget_create_pango_layout(GTK_WIDGET(self), text);
	pango_layout_set_single_paragraph_mode(layout, TRUE);
	attributes = pango_attr_list_new();

	if (row->kind == AI_GUI_DIFF_COMMENT)
	{
		gboolean first = row->row == 0;

		ai_gui_accent_colour(&colour);
		fill(snapshot, colour, 0.13, EDGE * 2, y, width - EDGE * 3, self->row_height);
		fill(snapshot, colour, 0.9, EDGE * 2, y, 3, self->row_height);
		if (first)
			add_colour(attributes, &colour, 0, length);
		pango_layout_set_attributes(layout, attributes);
		draw_text(self, snapshot, layout, EDGE * 2 + 12, y);
		return;
	}
	if (row->text != NULL)
	{
		colour_for(self, AI_STYLE_DIM, &colour);
		add_colour(attributes, &colour, 0, length);
	}
	else
	{
		AiDiffRendering *drawn = g_ptr_array_index(self->renderings, row->file);
		AiRenderedText *all = ai_diff_rendering_get_text(drawn);
		guint i, from, size, middle = 0;
		AiStyleTag tag;

		for (i = first_span(all, start); ai_rendered_text_get_span(all, i, &from, &size, &tag) && from < start + length; i++)
		{
			guint a = MAX(from, start) - start, b = MIN(from + size, start + length) - start;

			if (size == 4 && strncmp(text + a, "\xe2\x94\x82 ", 4) == 0)
				middle = a;
			/* what was added and removed is a tint here, and no ink */
			if (tag != AI_STYLE_ADDED && tag != AI_STYLE_REMOVED && tag != AI_STYLE_ADDED_WORD && tag != AI_STYLE_REMOVED_WORD && ai_gui_style_tag_colour(tag, &colour))
				add_colour(attributes, &colour, a, b);
		}
		pango_layout_set_attributes(layout, attributes);

		if (row->kind == AI_GUI_DIFF_LINE)
		{
			/* The whole line, or its half, is tinted; what changed in it more. */
			gdouble half = middle > 0 ? EDGE + x_of(layout, middle) : width;
			AiDiffLineKind kind = AI_DIFF_LINE_CONTEXT;

			if (row->old_line >= 0)
				ai_diff_file_get_line(file, (guint)row->old_line, &kind, NULL, NULL, NULL, NULL);
			if (kind == AI_DIFF_LINE_REMOVED)
			{
				colour_for(self, AI_STYLE_REMOVED, &colour);
				fill(snapshot, colour, 0.12, 0, y, half, self->row_height);
			}
			kind = AI_DIFF_LINE_CONTEXT;
			if (row->new_line >= 0)
				ai_diff_file_get_line(file, (guint)row->new_line, &kind, NULL, NULL, NULL, NULL);
			if (kind == AI_DIFF_LINE_ADDED)
			{
				gdouble x = middle > 0 ? half : 0;

				colour_for(self, AI_STYLE_ADDED, &colour);
				fill(snapshot, colour, 0.12, x, y, width - x, self->row_height);
			}
			for (i = first_emphasis(drawn, start);
			     ai_diff_rendering_get_emphasis(drawn, i, &from, &size, &kind) && from < start + length; i++)
			{
				guint a = MAX(from, start) - start, b = MIN(from + size, start + length) - start;
				gdouble x = x_of(layout, a);

				colour_for(self, kind == AI_DIFF_LINE_ADDED ? AI_STYLE_ADDED : AI_STYLE_REMOVED, &colour);
				fill(snapshot, colour, 0.28, EDGE + x, y + 1, x_of(layout, b) - x, self->row_height - 2);
			}
		}
		else if (row->kind == AI_GUI_DIFF_HUNK)
		{
			ai_gui_accent_colour(&colour);
			fill(snapshot, colour, 0.07, 0, y, width, self->row_height);
		}
	}
	pango_layout_set_attributes(layout, attributes);
	draw_matches(self, snapshot, layout, text, y);
	draw_text(self, snapshot, layout, EDGE, y);
}

static void
ai_gui_diff_view_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
	AiGuiDiffView *self = AI_GUI_DIFF_VIEW(widget);
	gint width = gtk_widget_get_width(widget), height = gtk_widget_get_height(widget);
	gint i, first, count = n_rows(self), file;
	gdouble top = offset(self);
	guint from = 0, to = 0;
	graphene_rect_t area;
	GdkRGBA mark;

	if (count == 0 || self->row_height == 0)
		return;
	graphene_rect_init(&area, 0, 0, (gfloat)width, (gfloat)height);
	gtk_snapshot_push_clip(snapshot, &area);
	first = (gint)(top / self->row_height);
	ai_gui_diff_view_get_range(self, &from, &to);
	ai_gui_accent_colour(&mark);
	for (i = first; i < count && i * self->row_height - top < height; i++)
	{
		gdouble y = i * self->row_height - top;

		draw_row(self, snapshot, i, y, width);
		if (self->cursor >= 0 && i >= (gint)from && i <= (gint)to)
		{
			fill(snapshot, mark, self->anchor >= 0 ? 0.20 : gtk_widget_has_focus(widget) ? 0.16 : 0.08, 0, y, width, self->row_height);
			if (i == self->cursor)
				fill(snapshot, mark, 1.0, 0, y, 3, self->row_height);
		}
	}
	/* The file the first line belongs to stays readable. */
	file = ai_gui_diff_view_get_top_file(self);
	if (file >= 0 && row_at(self, first)->kind != AI_GUI_DIFF_FILE)
	{
		AiGuiDiffRow header = { AI_GUI_DIFF_FILE, 0, 0, -1, -1, NULL, NULL };

		header.file = (guint)file;
		draw_file(self, snapshot, &header, 0, width, FALSE);
	}
	gtk_snapshot_pop(snapshot);
}

/* ---- what the panel asks ----------------------------------------------------------- */

/* A screen reader is told the line the cursor is on. */
static void
announce(AiGuiDiffView *self)
{
	AiGuiDiffRow *row = row_at(self, self->cursor);
	g_autofree gchar *text = row != NULL ? ai_gui_diff_row_dup_text(self->diff, self->renderings, row, NULL) : NULL;

	gtk_accessible_update_property(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_PROPERTY_LABEL, text != NULL ? text : _("Diff"), -1);
}

void
ai_gui_diff_view_set(AiGuiDiffView *self, AiDiff *diff, GPtrArray *renderings, GArray *rows)
{
	g_set_object(&self->diff, diff);
	if (renderings != NULL)
		g_ptr_array_ref(renderings);
	g_clear_pointer(&self->renderings, g_ptr_array_unref);
	self->renderings = renderings;
	if (rows != NULL)
		g_array_ref(rows);
	g_clear_pointer(&self->rows, g_array_unref);
	self->rows = rows;
	self->anchor = -1;
	self->cursor = n_rows(self) > 0 ? CLAMP(self->cursor, 0, n_rows(self) - 1) : -1;
	adjust(self);
	announce(self);
	gtk_widget_queue_draw(GTK_WIDGET(self));
}

guint
ai_gui_diff_view_get_columns(AiGuiDiffView *self)
{
	return self->columns;
}

gint
ai_gui_diff_view_get_cursor(AiGuiDiffView *self)
{
	return self->cursor;
}

guint
ai_gui_diff_view_get_page(AiGuiDiffView *self)
{
	return self->row_height > 0 ? (guint)MAX(gtk_widget_get_height(GTK_WIDGET(self)) / self->row_height, 2) : 2;
}

void
ai_gui_diff_view_set_cursor(AiGuiDiffView *self, gint row, gboolean extend)
{
	gint height = gtk_widget_get_height(GTK_WIDGET(self));
	gdouble y;

	if (n_rows(self) == 0)
		return;
	row = CLAMP(row, 0, n_rows(self) - 1);
	if (extend && self->anchor < 0)
		self->anchor = self->cursor;
	self->cursor = row;
	y = (gdouble)row * self->row_height;
	/* One row of room above, where the name of the file stands. */
	if (self->adjustments[1] != NULL && y - self->row_height < offset(self))
		gtk_adjustment_set_value(self->adjustments[1], MAX(y - self->row_height, 0.0));
	else if (self->adjustments[1] != NULL && y + self->row_height > offset(self) + height)
		gtk_adjustment_set_value(self->adjustments[1], y + self->row_height - height);
	announce(self);
	gtk_widget_queue_draw(GTK_WIDGET(self));
	g_signal_emit(self, signals[SIGNAL_MOVED], 0);
}

void
ai_gui_diff_view_scroll_to(AiGuiDiffView *self, gint row)
{
	ai_gui_diff_view_set_cursor(self, row, FALSE);
	if (self->adjustments[1] != NULL)
		gtk_adjustment_set_value(self->adjustments[1], (gdouble)MAX(row, 0) * self->row_height);
}

void
ai_gui_diff_view_get_range(AiGuiDiffView *self, guint *first, guint *last)
{
	gint a = MAX(self->cursor, 0), b = self->anchor >= 0 ? self->anchor : a;

	*first = (guint)MIN(a, b);
	*last = (guint)MAX(a, b);
}

gboolean
ai_gui_diff_view_has_range(AiGuiDiffView *self)
{
	return self->anchor >= 0;
}

void
ai_gui_diff_view_toggle_mark(AiGuiDiffView *self)
{
	self->anchor = self->anchor >= 0 ? -1 : self->cursor;
	gtk_widget_queue_draw(GTK_WIDGET(self));
	g_signal_emit(self, signals[SIGNAL_MOVED], 0);
}

gboolean
ai_gui_diff_view_get_old_side(AiGuiDiffView *self)
{
	return self->old_side;
}

void
ai_gui_diff_view_set_needle(AiGuiDiffView *self, const gchar *needle)
{
	g_free(self->needle);
	self->needle = needle != NULL && *needle != '\0' ? g_strdup(needle) : NULL;
	gtk_widget_queue_draw(GTK_WIDGET(self));
}

gint
ai_gui_diff_view_get_top_file(AiGuiDiffView *self)
{
	AiGuiDiffRow *row = self->row_height > 0 ? row_at(self, (gint)(offset(self) / self->row_height)) : NULL;

	return row != NULL ? (gint)row->file : -1;
}

/* ---- pointer ------------------------------------------------------------------------- */

static gint
row_under(AiGuiDiffView *self, gdouble y)
{
	gint row = self->row_height > 0 ? (gint)floor((y + offset(self)) / self->row_height) : -1;

	return n_rows(self) > 0 ? CLAMP(row, 0, n_rows(self) - 1) : -1;
}

static void
on_pressed(GtkGestureClick *gesture, gint presses, gdouble x, gdouble y, gpointer user_data)
{
	AiGuiDiffView *self = user_data;
	gint at = row_under(self, y);
	gboolean shift = (gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture)) & GDK_SHIFT_MASK) != 0;
	gint top = ai_gui_diff_view_get_top_file(self);
	AiGuiDiffRow *row;

	gtk_widget_grab_focus(GTK_WIDGET(self));
	if (at < 0)
		return;
	row = row_at(self, at);
	self->old_side = x < gtk_widget_get_width(GTK_WIDGET(self)) / 2.0 && row->old_line >= 0 && row->new_line != row->old_line;
	if (y < self->row_height && top >= 0)
	{
		g_signal_emit(self, signals[SIGNAL_FOLD], 0, (guint)top);
		return;
	}
	if (row->kind == AI_GUI_DIFF_FILE)
	{
		ai_gui_diff_view_set_cursor(self, at, FALSE);
		g_signal_emit(self, signals[SIGNAL_FOLD], 0, row->file);
		return;
	}
	if (!shift)
		self->anchor = -1;
	self->pressed = at;
	ai_gui_diff_view_set_cursor(self, at, shift);
}

static void
on_drag(GtkGestureDrag *gesture, gdouble dx, gdouble dy, gpointer user_data)
{
	AiGuiDiffView *self = user_data;
	gdouble x, y;
	gint at;

	if (self->pressed < 0 || !gtk_gesture_drag_get_start_point(gesture, &x, &y))
		return;
	at = row_under(self, y + dy);
	if (at < 0 || at == self->cursor)
		return;
	if (self->anchor < 0)
		self->anchor = self->pressed;
	ai_gui_diff_view_set_cursor(self, at, TRUE);
}

static void
on_drag_end(GtkGestureDrag *gesture, gdouble dx, gdouble dy, gpointer user_data)
{
	AI_GUI_DIFF_VIEW(user_data)->pressed = -1;
}

/* ---- the widget ------------------------------------------------------------------------ */

static void
on_scrolled(GtkAdjustment *adjustment, gpointer user_data)
{
	gtk_widget_queue_draw(user_data);
}

static void
take_adjustment(AiGuiDiffView *self, guint which, GtkAdjustment *adjustment)
{
	if (self->adjustments[which] != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->adjustments[which], self);
		g_clear_object(&self->adjustments[which]);
	}
	if (adjustment == NULL)
		return;
	self->adjustments[which] = g_object_ref_sink(adjustment);
	g_signal_connect(adjustment, "value-changed", G_CALLBACK(on_scrolled), self);
	adjust(self);
}

static void
ai_gui_diff_view_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiGuiDiffView *self = AI_GUI_DIFF_VIEW(object);

	switch (id)
	{
		case PROP_HADJUSTMENT: take_adjustment(self, 0, g_value_get_object(value)); break;
		case PROP_VADJUSTMENT: take_adjustment(self, 1, g_value_get_object(value)); break;
		case PROP_HSCROLL_POLICY: self->policies[0] = g_value_get_enum(value); break;
		case PROP_VSCROLL_POLICY: self->policies[1] = g_value_get_enum(value); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_gui_diff_view_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiGuiDiffView *self = AI_GUI_DIFF_VIEW(object);

	switch (id)
	{
		case PROP_HADJUSTMENT: g_value_set_object(value, self->adjustments[0]); break;
		case PROP_VADJUSTMENT: g_value_set_object(value, self->adjustments[1]); break;
		case PROP_HSCROLL_POLICY: g_value_set_enum(value, self->policies[0]); break;
		case PROP_VSCROLL_POLICY: g_value_set_enum(value, self->policies[1]); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
on_restyled(gpointer user_data)
{
	gtk_widget_queue_draw(user_data);
}

static void
ai_gui_diff_view_dispose(GObject *object)
{
	AiGuiDiffView *self = AI_GUI_DIFF_VIEW(object);

	ai_gui_style_remove_changed(on_restyled, self);
	take_adjustment(self, 0, NULL);
	take_adjustment(self, 1, NULL);
	g_clear_object(&self->diff);
	g_clear_pointer(&self->renderings, g_ptr_array_unref);
	g_clear_pointer(&self->rows, g_array_unref);
	g_clear_pointer(&self->needle, g_free);
	G_OBJECT_CLASS(ai_gui_diff_view_parent_class)->dispose(object);
}

static void
ai_gui_diff_view_class_init(AiGuiDiffViewClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);
	GType type = G_TYPE_FROM_CLASS(klass);

	object_class->dispose = ai_gui_diff_view_dispose;
	object_class->set_property = ai_gui_diff_view_set_property;
	object_class->get_property = ai_gui_diff_view_get_property;
	widget_class->size_allocate = ai_gui_diff_view_size_allocate;
	widget_class->measure = ai_gui_diff_view_measure;
	widget_class->snapshot = ai_gui_diff_view_snapshot;
	g_object_class_override_property(object_class, PROP_HADJUSTMENT, "hadjustment");
	g_object_class_override_property(object_class, PROP_VADJUSTMENT, "vadjustment");
	g_object_class_override_property(object_class, PROP_HSCROLL_POLICY, "hscroll-policy");
	g_object_class_override_property(object_class, PROP_VSCROLL_POLICY, "vscroll-policy");
	signals[SIGNAL_MOVED] = g_signal_new("moved", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
	signals[SIGNAL_FOLD] = g_signal_new("fold", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_UINT);
	signals[SIGNAL_COLUMNS] = g_signal_new("columns", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
	gtk_widget_class_set_css_name(widget_class, "aidiff");
	gtk_widget_class_set_accessible_role(widget_class, GTK_ACCESSIBLE_ROLE_DOCUMENT);
}

static void
ai_gui_diff_view_init(AiGuiDiffView *self)
{
	GtkGesture *click = gtk_gesture_click_new();
	GtkGesture *drag = gtk_gesture_drag_new();

	self->cursor = -1;
	self->anchor = -1;
	self->pressed = -1;
	gtk_widget_set_focusable(GTK_WIDGET(self), TRUE);
	gtk_widget_add_css_class(GTK_WIDGET(self), "monospace");
	gtk_widget_add_css_class(GTK_WIDGET(self), "ai-diff");
	g_signal_connect(click, "pressed", G_CALLBACK(on_pressed), self);
	gtk_widget_add_controller(GTK_WIDGET(self), GTK_EVENT_CONTROLLER(click));
	g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag), self);
	g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), self);
	gtk_widget_add_controller(GTK_WIDGET(self), GTK_EVENT_CONTROLLER(drag));
	ai_gui_style_add_changed(on_restyled, self);
}

GtkWidget *
ai_gui_diff_view_new(void)
{
	return g_object_new(AI_GUI_TYPE_DIFF_VIEW, NULL);
}
