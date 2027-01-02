/*
 * ai-markup-doc.h - Markdown and Org as a list of blocks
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

#include "view/ai-style.h"

G_BEGIN_DECLS

/**
 * AiMarkupKind:
 * @AI_MARKUP_PARAGRAPH: lines of prose
 * @AI_MARKUP_HEADING: a heading; its level is ai_markup_block_get_level()
 * @AI_MARKUP_LIST_ITEM: one item of a list, with the lines that continue it
 * @AI_MARKUP_CODE: a fenced or `#+begin_src` block
 * @AI_MARKUP_TABLE: a table
 * @AI_MARKUP_MATH: a displayed formula
 * @AI_MARKUP_DIAGRAM: a Mermaid diagram
 * @AI_MARKUP_IMAGE: an image alone on its line
 * @AI_MARKUP_RULE: a horizontal rule
 * @AI_MARKUP_FOOTNOTE: what a footnote says
 * @AI_MARKUP_META: something that is about the document: an Org keyword, a
 *   drawer, a link definition
 *
 * What a block of a document is.
 *
 * A quotation is not a kind: any block may be inside one, and
 * ai_markup_block_get_quote_depth() says how deep.
 */
typedef enum
{
	AI_MARKUP_PARAGRAPH = 0,
	AI_MARKUP_HEADING,
	AI_MARKUP_LIST_ITEM,
	AI_MARKUP_CODE,
	AI_MARKUP_TABLE,
	AI_MARKUP_MATH,
	AI_MARKUP_DIAGRAM,
	AI_MARKUP_IMAGE,
	AI_MARKUP_RULE,
	AI_MARKUP_FOOTNOTE,
	AI_MARKUP_META
} AiMarkupKind;

/**
 * AiMarkupAlign:
 * @AI_MARKUP_ALIGN_LEFT: to the left, or nothing said
 * @AI_MARKUP_ALIGN_CENTER: centred
 * @AI_MARKUP_ALIGN_RIGHT: to the right
 *
 * How a table column is aligned.
 */
typedef enum
{
	AI_MARKUP_ALIGN_LEFT = 0,
	AI_MARKUP_ALIGN_CENTER,
	AI_MARKUP_ALIGN_RIGHT
} AiMarkupAlign;

/**
 * AiMarkupCheck:
 * @AI_MARKUP_CHECK_NONE: not a task
 * @AI_MARKUP_CHECK_OPEN: `[ ]`
 * @AI_MARKUP_CHECK_PARTIAL: Org's `[-]`
 * @AI_MARKUP_CHECK_DONE: `[x]`
 *
 * The box of a task in a list.
 */
typedef enum
{
	AI_MARKUP_CHECK_NONE = 0,
	AI_MARKUP_CHECK_OPEN,
	AI_MARKUP_CHECK_PARTIAL,
	AI_MARKUP_CHECK_DONE
} AiMarkupCheck;

#define AI_TYPE_MARKUP_DOC (ai_markup_doc_get_type())
#define AI_TYPE_MARKUP_BLOCK (ai_markup_block_get_type())

/**
 * AiMarkupDoc:
 *
 * A parsed document: the source and its blocks, in order. Refcounted, and
 * never changes.
 */
typedef struct _AiMarkupDoc AiMarkupDoc;

/**
 * AiMarkupBlock:
 *
 * One block of an #AiMarkupDoc. Refcounted, and good after its document has
 * gone.
 */
typedef struct _AiMarkupBlock AiMarkupBlock;

GType
ai_markup_doc_get_type(void) G_GNUC_CONST;

GType
ai_markup_block_get_type(void) G_GNUC_CONST;

AiMarkupDoc *
ai_markup_doc_new(const gchar *text);

AiMarkupDoc *
ai_markup_doc_ref(AiMarkupDoc *self);

void
ai_markup_doc_unref(AiMarkupDoc *self);

const gchar *
ai_markup_doc_get_source(AiMarkupDoc *self);

gboolean
ai_markup_doc_is_org(AiMarkupDoc *self);

guint
ai_markup_doc_get_n_blocks(AiMarkupDoc *self);

AiMarkupBlock *
ai_markup_doc_get_block(
	AiMarkupDoc *self,
	guint        index_
);

GList *
ai_markup_doc_dup_blocks(AiMarkupDoc *self);

AiRenderedText *
ai_markup_doc_render(
	AiMarkupDoc *self,
	guint        width
);

AiRenderedText *
ai_markup_doc_render_block(
	AiMarkupDoc *self,
	guint        index_,
	guint        width
);

AiRenderedText *
ai_markup_doc_render_cell(
	AiMarkupDoc *self,
	guint        index_,
	guint        row,
	guint        column
);

AiMarkupBlock *
ai_markup_block_ref(AiMarkupBlock *self);

void
ai_markup_block_unref(AiMarkupBlock *self);

AiMarkupKind
ai_markup_block_get_kind(AiMarkupBlock *self);

guint
ai_markup_block_get_level(AiMarkupBlock *self);

guint
ai_markup_block_get_indent(AiMarkupBlock *self);

guint
ai_markup_block_get_quote_depth(AiMarkupBlock *self);

gboolean
ai_markup_block_get_ordered(AiMarkupBlock *self);

AiMarkupCheck
ai_markup_block_get_check(AiMarkupBlock *self);

gboolean
ai_markup_block_get_complete(AiMarkupBlock *self);

const gchar *
ai_markup_block_get_language(AiMarkupBlock *self);

const gchar *
ai_markup_block_get_target(AiMarkupBlock *self);

void
ai_markup_block_get_range(
	AiMarkupBlock *self,
	guint         *out_start,
	guint         *out_len
);

void
ai_markup_block_get_content_range(
	AiMarkupBlock *self,
	guint         *out_start,
	guint         *out_len
);

gchar *
ai_markup_block_dup_content(AiMarkupBlock *self);

guint
ai_markup_block_get_n_rows(AiMarkupBlock *self);

guint
ai_markup_block_get_n_header_rows(AiMarkupBlock *self);

guint
ai_markup_block_get_n_columns(AiMarkupBlock *self);

AiMarkupAlign
ai_markup_block_get_align(
	AiMarkupBlock *self,
	guint          column
);

gboolean
ai_markup_block_get_cell_range(
	AiMarkupBlock *self,
	guint          row,
	guint          column,
	guint         *out_start,
	guint         *out_len
);

gchar *
ai_markup_block_dup_cell(
	AiMarkupBlock *self,
	guint          row,
	guint          column
);

gchar *
ai_markup_math_to_text(const gchar *tex);

AiRenderedText *
ai_markup_mermaid_render(
	const gchar *source,
	guint        width
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiMarkupDoc, ai_markup_doc_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiMarkupBlock, ai_markup_block_unref)

G_END_DECLS
