/*
 * ai-price-book.h - What a model's tokens cost
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <gio/gio.h>

#include "agent/ai-price-table.h"

G_BEGIN_DECLS

#define AI_TYPE_PRICE_BOOK (ai_price_book_get_type())
G_DECLARE_FINAL_TYPE(AiPriceBook, ai_price_book, AI, PRICE_BOOK, GObject)

AiPriceBook *
ai_price_book_new(void);

AiPriceBook *
ai_price_book_new_default(void);

gchar *
ai_price_book_dup_user_path(void);

gboolean
ai_price_book_load_file(
	AiPriceBook  *self,
	const gchar  *path,
	GError      **error
);

const gchar *
ai_price_book_get_updated(AiPriceBook *self);

guint
ai_price_book_get_n_models(AiPriceBook *self);

void
ai_price_book_set_price(
	AiPriceBook *self,
	const gchar *model,
	gdouble      input,
	gdouble      output,
	gdouble      cache_read,
	gdouble      cache_write
);

void
ai_price_book_map_model(
	AiPriceBook *self,
	const gchar *from,
	const gchar *to
);

gchar *
ai_price_book_resolve_model(
	AiPriceBook *self,
	const gchar *model
);

gboolean
ai_price_book_lookup(
	AiPriceBook *self,
	const gchar *model,
	gint64       when_us,
	gdouble     *out_input,
	gdouble     *out_output,
	gdouble     *out_cache_read,
	gdouble     *out_cache_write
);

gint64
ai_price_book_cost_micros(
	AiPriceBook *self,
	const gchar *model,
	gint64       when_us,
	gint64       input,
	gint64       output,
	gint64       cache_read,
	gint64       cache_write,
	gint64       cache_write_long,
	gboolean     one_request
);

AiPriceTable *
ai_price_book_to_table(AiPriceBook *self);

G_END_DECLS
