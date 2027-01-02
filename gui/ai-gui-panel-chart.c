/*
 * ai-gui-panel-chart.c - Bars, drawn with cairo in the theme's colours
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Words are always in the text colour and never in a series' own: some
 * colours that are good marks are poor text.  Colour is never the only
 * thing that tells two series apart; there is a key, and the numbers are
 * one pointer or one arrow key away.
 */

#include "ai-gui-panel-chart.h"
#include "ai-gui-panel-kit.h"
#include "ai-gui-style.h"

#include <math.h>
#include <string.h>

#define AXIS_WIDTH (48)
#define AXIS_HEIGHT (22)
#define TOP (10)
#define ROW_HEIGHT (38)

typedef struct
{
	AiGuiChartData *data;
	gboolean        rows;
	gint            over;       /* the column under the pointer, or -1 */
	GtkWidget      *area;
	GtkWidget      *words;      /* what the one that is over says */
	gchar          *hint;
} Chart;

static void
on_restyled(gpointer user_data)
{
	gtk_widget_queue_draw(user_data);
}

static void
chart_free(gpointer data)
{
	Chart *chart = data;

	ai_gui_style_remove_changed(on_restyled, chart->area);
	ai_gui_chart_data_free(chart->data);
	g_free(chart->hint);
	g_free(chart);
}

static void
set_rgb(cairo_t *cr, guint rgb, gdouble alpha)
{
	cairo_set_source_rgba(cr, ((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0, alpha);
}

static gchar *
number(const Chart *chart, gdouble value)
{
	return chart->data->money ? ai_gui_format_cost((gint64)(value * 1e6 + 0.5)) : ai_gui_format_count((gint64)(value + 0.5));
}

typedef enum { LEFT, CENTRE, RIGHT } Align;

static void
draw_text(GtkWidget *widget, cairo_t *cr, const gchar *text, gdouble x, gdouble y, gint width, Align align, gdouble scale)
{
	g_autofree gchar *plain = ai_gui_plain_line(text);
	g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(widget, plain);
	g_autoptr(PangoAttrList) attributes = pango_attr_list_new();
	gint w, h;

	pango_attr_list_insert(attributes, pango_attr_scale_new(scale));
	pango_attr_list_insert(attributes, pango_attr_font_features_new("tnum"));
	pango_layout_set_attributes(layout, attributes);
	pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
	pango_layout_set_width(layout, MAX(width, 8) * PANGO_SCALE);
	pango_layout_get_pixel_size(layout, &w, &h);
	/* Never cut by the edge: the first and the last day stand there. */
	cairo_move_to(cr, align == LEFT ? x : align == RIGHT ? x - w : CLAMP(x - w / 2.0, 0.0, MAX(gtk_widget_get_width(widget) - w, 0)), y - h / 2.0);
	pango_cairo_show_layout(cr, layout);
}

/* A bar whose free end is rounded and whose foot stands on the line. */
static void
bar(cairo_t *cr, gdouble x, gdouble y, gdouble width, gdouble height, gdouble radius, gboolean sideways)
{
	gdouble r = MIN(radius, MIN(width, height) / 2.0);

	cairo_new_sub_path(cr);
	if (sideways)
	{
		cairo_arc(cr, x + width - r, y + r, r, -G_PI / 2.0, 0);
		cairo_arc(cr, x + width - r, y + height - r, r, 0, G_PI / 2.0);
		cairo_arc(cr, x + r, y + height - r, r, G_PI / 2.0, G_PI);
		cairo_arc(cr, x + r, y + r, r, G_PI, 1.5 * G_PI);
	}
	else
	{
		cairo_move_to(cr, x, y + height);
		cairo_arc(cr, x + r, y + r, r, G_PI, 1.5 * G_PI);
		cairo_arc(cr, x + width - r, y + r, r, 1.5 * G_PI, 2.0 * G_PI);
		cairo_line_to(cr, x + width, y + height);
	}
	cairo_close_path(cr);
	cairo_fill(cr);
}

static void
colours(GtkWidget *widget, guint *page, guint *text)
{
	GdkRGBA colour;

	ai_gui_page_colour(&colour);
	*page = ai_gui_rgb(&colour);
	gtk_widget_get_color(widget, &colour);
	*text = ai_gui_rgb(&colour);
}

static guint
series_colour(const Chart *chart, guint series, guint page, guint text)
{
	guint n = chart->data->names->len;
	GdkRGBA accent;

	/* A single series is the theme's own; several have a fixed order. */
	if (n == 1)
	{
		ai_gui_accent_colour(&accent);
		return ai_gui_rgb(&accent);
	}
	return ai_gui_chart_colour(series, chart->data->other && series == n - 1, page, text);
}

static void
draw_rows(Chart *chart, GtkWidget *widget, cairo_t *cr, gint width)
{
	AiGuiChartData *data = chart->data;
	guint page, text, i;
	gdouble most = 0.0;

	colours(widget, &page, &text);
	for (i = 0; i < data->labels->len; i++)
		most = MAX(most, ai_gui_chart_data_get(data, 0, i));
	for (i = 0; i < data->labels->len; i++)
	{
		gdouble value = ai_gui_chart_data_get(data, 0, i), y = i * ROW_HEIGHT;
		g_autofree gchar *shown = number(chart, value);

		set_rgb(cr, text, 0.9);
		draw_text(widget, cr, g_ptr_array_index(data->labels, i), 0, y + 10, width - 80, LEFT, 0.9);
		set_rgb(cr, text, 0.75);
		draw_text(widget, cr, shown, width, y + 10, 76, RIGHT, 0.9);
		set_rgb(cr, text, 0.10);
		bar(cr, 0, y + 21, width, 7, 3.5, TRUE);
		set_rgb(cr, data->other && i == data->labels->len - 1 ? ai_gui_chart_colour(0, TRUE, page, text)
		        : series_colour(chart, 0, page, text), 1.0);
		bar(cr, 0, y + 21, MAX(most > 0.0 ? value / most * width : 0.0, 2.0), 7, 3.5, TRUE);
	}
}

static void
draw_columns(Chart *chart, GtkWidget *widget, cairo_t *cr, gint width, gint height)
{
	AiGuiChartData *data = chart->data;
	guint page, text, i, s, n = data->labels->len, every;
	gdouble most = 0.0, step, top, plot = height - AXIS_HEIGHT - TOP, slot, thick, line;

	colours(widget, &page, &text);
	for (i = 0; i < n; i++)
		most = MAX(most, ai_gui_chart_data_total(data, i));
	step = ai_gui_axis_step(most, 3);
	top = MAX(ceil(most / step) * step, step);
	slot = (gdouble)(width - AXIS_WIDTH) / MAX(n, 1);
	thick = CLAMP(slot * 0.72, 1.0, 26.0);

	cairo_set_line_width(cr, 1.0);
	for (line = 0.0; line <= top + step / 2.0; line += step)
	{
		gdouble y = TOP + plot - line / top * plot;
		g_autofree gchar *shown = line == 0.0 ? g_strdup("0") : number(chart, line);

		set_rgb(cr, text, line == 0.0 ? 0.35 : 0.10);
		cairo_move_to(cr, AXIS_WIDTH, floor(y) + 0.5);
		cairo_line_to(cr, width, floor(y) + 0.5);
		cairo_stroke(cr);
		set_rgb(cr, text, 0.65);
		draw_text(widget, cr, shown, AXIS_WIDTH - 6, y, AXIS_WIDTH - 8, RIGHT, 0.8);
	}
	if (chart->over >= 0 && (guint)chart->over < n)
	{
		set_rgb(cr, text, 0.08);
		cairo_rectangle(cr, AXIS_WIDTH + chart->over * slot, TOP, slot, plot);
		cairo_fill(cr);
	}
	for (i = 0; i < n; i++)
	{
		gdouble x = AXIS_WIDTH + i * slot + (slot - thick) / 2.0, foot = TOP + plot;
		gint last = -1;

		for (s = 0; s < data->names->len; s++)
			if (ai_gui_chart_data_get(data, s, i) > 0.0)
				last = (gint)s;
		for (s = 0; s < data->names->len; s++)
		{
			gdouble tall = ai_gui_chart_data_get(data, s, i) / top * plot;
			gdouble gap = (gint)s == last || tall < 4.0 ? 0.0 : 1.5;

			if (tall <= 0.0)
				continue;
			/* Something is never nothing: a pixel at least. */
			tall = MAX(tall, 1.0);
			set_rgb(cr, series_colour(chart, s, page, text), 1.0);
			bar(cr, x, foot - tall + gap, thick, tall - gap, (gint)s == last ? 4.0 : 0.0, FALSE);
			foot -= tall;
		}
	}
	every = (guint)MAX(ceil(58.0 / MAX(slot, 0.1)), 1.0);
	set_rgb(cr, text, 0.65);
	for (i = 0; i < n; i += every)
	{
		const gchar *label = g_ptr_array_index(data->labels, i);
		g_autoptr(GDate) date = g_date_new();
		gchar day[24];

		g_date_set_parse(date, label);
		if (g_date_valid(date))
			g_date_strftime(day, sizeof day, "%e %b", date);
		draw_text(widget, cr, g_date_valid(date) ? g_strstrip(day) : label, AXIS_WIDTH + (i + 0.5) * slot, height - AXIS_HEIGHT / 2.0,
		          (gint)MAX(every * slot, 20), CENTRE, 0.8);
	}
}

static void
on_draw(GtkDrawingArea *area, cairo_t *cr, gint width, gint height, gpointer user_data)
{
	Chart *chart = user_data;

	if (chart->data->labels->len == 0 || width < 60)
		return;
	if (chart->rows)
		draw_rows(chart, GTK_WIDGET(area), cr, width);
	else
		draw_columns(chart, GTK_WIDGET(area), cr, width, height);
}

/* ---- what one column says ------------------------------------------------------- */

static gchar *
describe(Chart *chart, guint index)
{
	AiGuiChartData *data = chart->data;
	g_autofree gchar *total = number(chart, ai_gui_chart_data_total(data, index));
	GString *out = g_string_new(NULL);
	guint s;

	g_string_append_printf(out, "%s: %s", (const gchar *)g_ptr_array_index(data->labels, index), total);
	for (s = 0; s < data->names->len && data->names->len > 1; s++)
	{
		gdouble value = ai_gui_chart_data_get(data, s, index);
		g_autofree gchar *shown = number(chart, value);

		if (value > 0.0)
			g_string_append_printf(out, "%s%s %s", s == 0 ? "  \xc2\xb7  " : "  \xc2\xb7  ", (const gchar *)g_ptr_array_index(data->names, s), shown);
	}
	return g_string_free(out, FALSE);
}

static void
set_over(Chart *chart, gint over)
{
	if (over == chart->over)
		return;
	chart->over = over;
	if (chart->words != NULL)
	{
		g_autofree gchar *text = over >= 0 ? describe(chart, (guint)over) : g_strdup(chart->hint);
		g_autofree gchar *plain = ai_gui_plain_line(text);

		gtk_label_set_text(GTK_LABEL(chart->words), plain);
		gtk_accessible_update_property(GTK_ACCESSIBLE(chart->area), GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, plain, -1);
	}
	gtk_widget_queue_draw(chart->area);
}

static gint
column_at(Chart *chart, gdouble x)
{
	gdouble slot = (gdouble)(gtk_widget_get_width(chart->area) - AXIS_WIDTH) / MAX(chart->data->labels->len, 1);
	gint at = x < AXIS_WIDTH || slot <= 0.0 ? -1 : (gint)((x - AXIS_WIDTH) / slot);

	return at < (gint)chart->data->labels->len ? at : -1;
}

static void
on_motion(GtkEventControllerMotion *controller, gdouble x, gdouble y, gpointer user_data)
{
	set_over(user_data, column_at(user_data, x));
}

static void
on_leave(GtkEventControllerMotion *controller, gpointer user_data)
{
	set_over(user_data, -1);
}

static gboolean
on_key(GtkEventControllerKey *controller, guint keyval, guint code, GdkModifierType state, gpointer user_data)
{
	Chart *chart = user_data;
	gint n = (gint)chart->data->labels->len;

	if (keyval == GDK_KEY_Left)
		set_over(chart, chart->over < 0 ? n - 1 : MAX(chart->over - 1, 0));
	else if (keyval == GDK_KEY_Right)
		set_over(chart, MIN(chart->over + 1, n - 1));
	else
		return FALSE;
	return TRUE;
}

/* ---- the key ------------------------------------------------------------------------- */

typedef struct
{
	guint    index;
	gboolean other;
} Swatch;

static void
on_swatch(GtkDrawingArea *area, cairo_t *cr, gint width, gint height, gpointer user_data)
{
	Swatch *swatch = user_data;
	guint page, text;

	colours(GTK_WIDGET(area), &page, &text);
	set_rgb(cr, ai_gui_chart_colour(swatch->index, swatch->other, page, text), 1.0);
	cairo_arc(cr, width / 2.0, height / 2.0, MIN(width, height) / 2.0, 0, 2 * G_PI);
	cairo_fill(cr);
}

static GtkWidget *
key_entry(const gchar *name, const gchar *value, guint index, gboolean other)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *dot = gtk_drawing_area_new();
	g_autofree gchar *plain = ai_gui_plain_line(name);
	GtkWidget *label = gtk_label_new(plain);
	Swatch *swatch = g_new0(Swatch, 1);

	swatch->index = index;
	swatch->other = other;
	gtk_widget_set_size_request(dot, 9, 9);
	gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(dot), on_swatch, swatch, g_free);
	gtk_box_append(GTK_BOX(box), dot);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 24);
	gtk_widget_add_css_class(label, "aip-row-subtitle");
	gtk_box_append(GTK_BOX(box), label);
	if (value != NULL)
	{
		label = gtk_label_new(value);
		gtk_widget_add_css_class(label, "aip-row-meta");
		gtk_box_append(GTK_BOX(box), label);
	}
	return box;
}

static GtkWidget *
key_box(void)
{
	GtkWidget *flow = adw_wrap_box_new();

	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(flow), 14);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(flow), 4);
	return flow;
}

GtkWidget *
ai_gui_chart_new(AiGuiChartData *data, gboolean rows, const gchar *title)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	Chart *chart = g_new0(Chart, 1);
	guint s;

	chart->data = data;
	chart->rows = rows;
	chart->over = -1;
	chart->area = gtk_drawing_area_new();
	gtk_widget_set_hexpand(chart->area, TRUE);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(chart->area), rows ? (gint)MAX(data->labels->len, 1) * ROW_HEIGHT : 190);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(chart->area), on_draw, chart, chart_free);
	gtk_accessible_update_property(GTK_ACCESSIBLE(chart->area), GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
	ai_gui_style_add_changed(on_restyled, chart->area);
	gtk_widget_add_css_class(box, "aip-chart");
	gtk_box_append(GTK_BOX(box), chart->area);
	if (rows)
		return box;

	{
		GtkEventController *motion = gtk_event_controller_motion_new();
		GtkEventController *keys = gtk_event_controller_key_new();

		chart->hint = g_strdup(_("Point at a day, or use the arrow keys, for its numbers"));
		chart->words = gtk_label_new(chart->hint);
		gtk_label_set_xalign(GTK_LABEL(chart->words), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(chart->words), TRUE);
		gtk_label_set_lines(GTK_LABEL(chart->words), 3);
		gtk_label_set_ellipsize(GTK_LABEL(chart->words), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(chart->words, "aip-row-subtitle");
		g_signal_connect(motion, "motion", G_CALLBACK(on_motion), chart);
		g_signal_connect(motion, "leave", G_CALLBACK(on_leave), chart);
		gtk_widget_add_controller(chart->area, motion);
		g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), chart);
		gtk_widget_add_controller(chart->area, keys);
		gtk_widget_set_focusable(chart->area, TRUE);
	}
	if (data->names->len > 1)
	{
		GtkWidget *flow = key_box();

		for (s = 0; s < data->names->len; s++)
			adw_wrap_box_append(ADW_WRAP_BOX(flow), key_entry(g_ptr_array_index(data->names, s), NULL, s, data->other && s == data->names->len - 1));
		gtk_box_append(GTK_BOX(box), flow);
	}
	gtk_box_append(GTK_BOX(box), chart->words);
	return box;
}

/* ---- parts of a whole ------------------------------------------------------------------ */

typedef struct
{
	GArray    *parts;
	gint64     whole;
	GtkWidget *area;
} Parts;

static void
parts_free(gpointer data)
{
	Parts *self = data;

	ai_gui_style_remove_changed(on_restyled, self->area);
	g_array_unref(self->parts);
	g_free(self);
}

static void
on_draw_parts(GtkDrawingArea *area, cairo_t *cr, gint width, gint height, gpointer user_data)
{
	Parts *self = user_data;
	guint page, text, i;
	gdouble sum = 0.0, x = 0.0, whole;

	colours(GTK_WIDGET(area), &page, &text);
	for (i = 0; i < self->parts->len; i++)
		sum += (gdouble)g_array_index(self->parts, AiGuiContextPart, i).tokens;
	whole = MAX((gdouble)self->whole, sum);
	/* One rounded bar; what is free is the track. */
	cairo_new_sub_path(cr);
	cairo_arc(cr, height / 2.0, height / 2.0, height / 2.0, G_PI / 2.0, 1.5 * G_PI);
	cairo_arc(cr, width - height / 2.0, height / 2.0, height / 2.0, -G_PI / 2.0, G_PI / 2.0);
	cairo_close_path(cr);
	cairo_clip(cr);
	set_rgb(cr, text, 0.12);
	cairo_paint(cr);
	for (i = 0; i < self->parts->len && whole > 0.0; i++)
	{
		gdouble w = (gdouble)g_array_index(self->parts, AiGuiContextPart, i).tokens / whole * width;

		set_rgb(cr, ai_gui_chart_colour(i, FALSE, page, text), 1.0);
		cairo_rectangle(cr, x, 0, MAX(w - 1.5, 1.0), height);
		cairo_fill(cr);
		x += w;
	}
}

GtkWidget *
ai_gui_chart_new_parts(GArray *parts, gint64 whole)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *flow = key_box();
	Parts *self = g_new0(Parts, 1);
	g_autoptr(GString) spoken = g_string_new(NULL);
	guint i;

	self->parts = parts;
	self->whole = whole;
	self->area = gtk_drawing_area_new();
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(self->area), 14);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(self->area), on_draw_parts, self, parts_free);
	gtk_widget_set_hexpand(self->area, TRUE);
	ai_gui_style_add_changed(on_restyled, self->area);
	gtk_widget_add_css_class(box, "aip-chart");
	gtk_box_append(GTK_BOX(box), self->area);
	for (i = 0; i < parts->len; i++)
	{
		const AiGuiContextPart *part = &g_array_index(parts, AiGuiContextPart, i);
		g_autofree gchar *count = ai_gui_format_count(part->tokens);

		adw_wrap_box_append(ADW_WRAP_BOX(flow), key_entry(_(part->name), count, i, FALSE));
		g_string_append_printf(spoken, "%s %s, ", _(part->name), count);
	}
	gtk_accessible_update_property(GTK_ACCESSIBLE(self->area), GTK_ACCESSIBLE_PROPERTY_LABEL, spoken->str, -1);
	gtk_box_append(GTK_BOX(box), flow);
	return box;
}
