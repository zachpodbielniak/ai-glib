/*
 * ai-tui-graphics.h - Pictures in the transcript
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * AI_TUI_IMAGES: none, kitty, sixel, or auto, which asks the terminal once
 * and goes by its answer.  A multiplexer does not pass pictures on, so
 * auto means none inside one.  Without a picture there is a line that says
 * what it is.  Decoding is gdk-pixbuf's, when ai-tui was built with it, and
 * is done off the loop; without it kitty still shows PNG, which it reads
 * itself.
 */

#pragma once

#include "ai-tui-app.h"
#include "ai-tui-core-graphics.h"
#ifdef HAVE_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif

#define PICTURE_ROWS (12)       /* its line of text included */
#define PICTURE_MAX (960)       /* pixels, either way, once decoded */
#define CELL_W (10)
#define CELL_H (20)

typedef struct
{
	guint     id;
	gboolean  sent;
	gboolean  loading;
	gboolean  failed;
	GBytes   *rgba;
	guint     width;
	guint     height;
} Picture;

typedef struct
{
	AiImageContent *image;
	gint            y;
	gint            x;
	guint           rows;
	guint           columns;
} Placement;

static void
picture_free(gpointer data)
{
	Picture *picture = data;

	g_clear_pointer(&picture->rgba, g_bytes_unref);
	g_free(picture);
}

static void
graphics_init(App *app)
{
	const gchar *wish = g_getenv("AI_TUI_IMAGES");
	const gchar *term = g_getenv("TERM");

	app->placements = g_ptr_array_new_with_free_func(g_free);
	app->next_placements = g_ptr_array_new_with_free_func(g_free);
	app->graphics = AI_TUI_GRAPHICS_NONE;
	if (g_strcmp0(wish, "kitty") == 0)
		app->graphics = AI_TUI_GRAPHICS_KITTY;
	else if (g_strcmp0(wish, "sixel") == 0)
		app->graphics = AI_TUI_GRAPHICS_SIXEL;
	else if (wish == NULL || *wish == '\0' || g_str_equal(wish, "auto"))
	{
		if (g_getenv("TMUX") != NULL || g_getenv("STY") != NULL || term == NULL || g_str_has_prefix(term, "screen") ||
		    g_str_has_prefix(term, "tmux") || g_str_has_prefix(term, "linux") || g_str_equal(term, "dumb"))
			return;
		/* The answer comes with the keys, whenever it comes. */
		fputs(AI_TUI_GRAPHICS_QUERY, stdout);
		fflush(stdout);
	}
}

static void
graphics_reply(App *app, const gchar *reply)
{
	AiTuiGraphics can = ai_tui_graphics_from_reply(reply);

	if (can == AI_TUI_GRAPHICS_NONE || app->graphics == AI_TUI_GRAPHICS_KITTY)
		return;
#ifndef HAVE_PIXBUF
	if (can == AI_TUI_GRAPHICS_SIXEL)
		return;
#endif
	app->graphics = can;
	app_schedule_redraw(app);
}

static guint
graphics_rows(App *app)
{
	return app->graphics != AI_TUI_GRAPHICS_NONE ? PICTURE_ROWS : 0;
}

#ifdef HAVE_PIXBUF
typedef struct
{
	App            *app;
	AiImageContent *image;
} Decode;

static void
on_decoded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Decode *decode = user_data;
	App *app = decode->app;
	Picture *picture = g_object_get_data(G_OBJECT(decode->image), "ai-tui-picture");
	g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new_from_stream_finish(result, NULL);

	app->busy_work--;
	picture->loading = FALSE;
	picture->failed = pixels == NULL;
	if (pixels != NULL)
	{
		guint w = (guint)gdk_pixbuf_get_width(pixels), h = (guint)gdk_pixbuf_get_height(pixels), i;
		guint channels = (guint)gdk_pixbuf_get_n_channels(pixels), stride = (guint)gdk_pixbuf_get_rowstride(pixels);
		const guint8 *from = gdk_pixbuf_read_pixels(pixels);
		guint8 *rgba = g_malloc((gsize)w * h * 4);

		for (i = 0; i < w * h; i++)
		{
			const guint8 *p = from + (gsize)(i / w) * stride + (gsize)(i % w) * channels;

			rgba[i * 4] = p[0];
			rgba[i * 4 + 1] = p[1];
			rgba[i * 4 + 2] = p[2];
			rgba[i * 4 + 3] = channels == 4 ? p[3] : 255;
		}
		picture->rgba = g_bytes_new_take(rgba, (gsize)w * h * 4);
		picture->width = w;
		picture->height = h;
	}
	g_object_unref(decode->image);
	g_free(decode);
	app_schedule_redraw(app);
}
#endif

static Picture *
picture_of(App *app, AiImageContent *image)
{
	static guint last_id = 0x616900;
	Picture *picture = g_object_get_data(G_OBJECT(image), "ai-tui-picture");
	AiImage *bytes = ai_image_content_get_image(image);

	if (picture != NULL)
		return picture;
	picture = g_new0(Picture, 1);
	picture->id = ++last_id;
	g_object_set_data_full(G_OBJECT(image), "ai-tui-picture", picture, picture_free);
#ifdef HAVE_PIXBUF
	{
		g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_bytes(ai_image_get_bytes(bytes));
		Decode *decode = g_new0(Decode, 1);

		decode->app = app;
		decode->image = g_object_ref(image);
		picture->loading = TRUE;
		app->busy_work++;
		gdk_pixbuf_new_from_stream_at_scale_async(stream, PICTURE_MAX, PICTURE_MAX, TRUE, app->cancel, on_decoded, decode);
	}
#else
	picture->failed = app->graphics != AI_TUI_GRAPHICS_KITTY ||
		g_strcmp0(ai_image_get_mime_type(bytes), "image/png") != 0;
#endif
	return picture;
}

static void
graphics_begin(App *app)
{
	g_ptr_array_set_size(app->next_placements, 0);
}

/* The transcript draws the row a picture begins on. */
static void
graphics_place(App *app, gint y, gint x, gint width, const AiTuiScreenRow *row)
{
	const Rect *r = &app->transcript;
	AiImageContent *image;
	Picture *picture;
	Placement *place;
	guint rows = PICTURE_ROWS - 1, columns;

	/* All of it or nothing: neither protocol cuts one to a pane. */
	if (app->graphics == AI_TUI_GRAPHICS_NONE || row->image_row != 0 || y + PICTURE_ROWS > r->y + r->h || app->preview_id != NULL)
		return;
	image = g_list_nth_data(ai_tui_block_get_images(row->block), row->image);
	if (image == NULL)
		return;
	picture = picture_of(app, image);
	if (picture->failed || picture->loading)
		return;
	columns = (guint)MIN(width, 72);
	if (picture->width > 0 && picture->height > 0)
	{
		/* Cells are about twice as high as wide. */
		guint fit = rows * 2 * picture->width / picture->height;

		if (fit > columns)
			rows = MAX(1, columns * picture->height / picture->width / 2);
		columns = CLAMP(fit, 1, columns);
	}
	place = g_new0(Placement, 1);
	place->image = image;
	place->y = y + 1;
	place->x = x;
	place->rows = rows;
	place->columns = columns;
	g_ptr_array_add(app->next_placements, place);
}

static gboolean
same_placements(GPtrArray *a, GPtrArray *b)
{
	guint i;

	if (a->len != b->len)
		return FALSE;
	for (i = 0; i < a->len; i++)
		if (memcmp(g_ptr_array_index(a, i), g_ptr_array_index(b, i), sizeof(Placement)) != 0)
			return FALSE;
	return TRUE;
}

static void
draw_sixel(const Placement *place, Picture *picture)
{
	guint w = place->columns * CELL_W, h = place->rows * CELL_H, x, y;
	g_autofree guint8 *scaled = NULL;
	g_autofree gchar *out = NULL;
	const guint8 *from;

	if (picture->rgba == NULL)
		return;
	from = g_bytes_get_data(picture->rgba, NULL);
	scaled = g_malloc((gsize)w * h * 4);
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			memcpy(scaled + ((gsize)y * w + x) * 4,
				from + ((gsize)(y * picture->height / h) * picture->width + x * picture->width / w) * 4, 4);
	out = ai_tui_sixel(scaled, w, h, place->y, place->x);
	fputs(out, stdout);
}

/* After the frame: pictures that moved are moved.  One that stays is left
 * alone, since a spinner redraws nine times a second. */
static void
graphics_end(App *app)
{
	GPtrArray *swap;
	gboolean same = app->images_shown && same_placements(app->placements, app->next_placements);
	guint i;

	if (app->graphics == AI_TUI_GRAPHICS_NONE || same || (!app->images_shown && app->next_placements->len == 0))
		return;
	if (app->graphics == AI_TUI_GRAPHICS_KITTY)
		fputs(AI_TUI_KITTY_HIDE_ALL, stdout);
	else if (app->images_shown)
	{
		/* Sixels are not cells curses knows: every cell is painted anew. */
		clearok(curscr, TRUE);
		refresh();
	}
	for (i = 0; i < app->next_placements->len; i++)
	{
		const Placement *place = g_ptr_array_index(app->next_placements, i);
		Picture *picture = picture_of(app, place->image);

		if (app->graphics == AI_TUI_GRAPHICS_SIXEL)
			draw_sixel(place, picture);
		else
		{
			g_autofree gchar *show = ai_tui_kitty_show(picture->id, place->y, place->x, place->rows, place->columns);

			if (!picture->sent)
			{
				AiImage *image = ai_image_content_get_image(place->image);
				g_autofree gchar *send = picture->rgba != NULL
					? ai_tui_kitty_send(picture->id, picture->rgba, FALSE, picture->width, picture->height)
					: ai_tui_kitty_send(picture->id, ai_image_get_bytes(image), TRUE, 0, 0);

				fputs(send, stdout);
				picture->sent = TRUE;
			}
			fputs(show, stdout);
		}
	}
	fflush(stdout);
	app->images_shown = app->next_placements->len > 0;
	swap = app->placements;
	app->placements = app->next_placements;
	app->next_placements = swap;
}
