/*
 * ai-quote.h - Part of a transcript, to answer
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

#include <glib-object.h>

#include "view/ai-transcript.h"

G_BEGIN_DECLS

#define AI_TYPE_QUOTE (ai_quote_get_type())

/**
 * AiQuote:
 *
 * Words taken out of a transcript, with where they came from. Refcounted,
 * and never changes.
 */
typedef struct _AiQuote AiQuote;

GType
ai_quote_get_type(void) G_GNUC_CONST;

AiQuote *
ai_quote_new(
	AiViewBlock    *block,
	AiRenderedText *rendered,
	guint           start,
	guint           len
);

AiQuote *
ai_quote_new_from_source(
	AiViewBlock *block,
	guint        start,
	guint        len
);

AiQuote *
ai_quote_ref(AiQuote *self);

void
ai_quote_unref(AiQuote *self);

const gchar *
ai_quote_get_text(AiQuote *self);

guint64
ai_quote_get_block_id(AiQuote *self);

AiViewBlockKind
ai_quote_get_kind(AiQuote *self);

gboolean
ai_quote_get_source_range(
	AiQuote *self,
	guint   *out_start,
	guint   *out_len
);

gchar *
ai_quote_format(
	AiQuote        *self,
	AiExportFormat  format
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiQuote, ai_quote_unref)

G_END_DECLS
