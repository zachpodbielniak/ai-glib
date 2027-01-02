/* Private markdown and org rendering. SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once

#ifndef AI_GLIB_COMPILATION
#error "This is a private ai-glib header."
#endif

#include "view/ai-style.h"
#include "view/ai-markup-doc.h"

typedef struct
{
	guint      start;
	guint      length;
	AiStyleTag tag;
} AiMarkupToken;

typedef struct
{
	guint  body;
	guint  length;
	gchar *language;
} AiMarkupFence;

/* A range of the source: one line, or one cell. */
typedef struct
{
	guint start;
	guint len;
} AiMarkupRange;

struct _AiMarkupBlock
{
	gint           ref_count;
	gchar         *source;        /* GRefString shared with the document */
	AiMarkupKind   kind;
	guint          level;         /* of a heading; nesting of a list item */
	guint          indent;        /* columns before the block */
	guint          quote_depth;
	guint          marker;        /* bytes of the first line's own marker */
	gboolean       ordered;
	gboolean       complete;
	AiMarkupCheck  check;
	gchar         *language;
	gchar         *target;
	AiMarkupRange  range;
	AiMarkupRange  content;
	GArray        *lines;         /* AiMarkupRange: the content, line by line */

	/* a table */
	GArray        *cells;         /* AiMarkupRange, row by row */
	GArray        *row_starts;    /* guint: where each row begins in cells */
	GArray        *rules;         /* guint: a rule is drawn before this row */
	guint8        *align;
	guint          n_columns;
	guint          n_header_rows;
};

struct _AiMarkupDoc
{
	gint        ref_count;
	gchar      *source;           /* GRefString */
	gboolean    org;
	GPtrArray  *blocks;           /* AiMarkupBlock */
	GPtrArray  *rows;             /* the same with NULL for a blank line */
	GArray     *row_quotes;       /* guint: how deep each of rows is quoted */
	GHashTable *references;       /* lower-case name to address */
};

AiRenderedText *
ai_markup_render(const gchar *text, GArray *tokens);

AiRenderedText *
ai_markup_render_doc_internal(AiMarkupDoc *doc, GArray *tokens);

/* ai_markup_doc_render_block() with a language server's tokens. */
AiRenderedText *
ai_markup_doc_render_block_internal(AiMarkupDoc *self, guint index_, guint width, GArray *tokens);

/* The code of a fence without a language server, by the language's name. */
void
ai_markup_emit_code_internal(
	AiRenderedText *out,
	const gchar    *text,
	gsize           length,
	const gchar    *language
);

GArray *
ai_markup_fences(const gchar *text);

void
ai_markup_fence_free(gpointer data);
