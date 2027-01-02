/*
 * ai-style.h - The rendering contract between the library and a frontend
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * AiStyleTag:
 * @AI_STYLE_DEFAULT: ordinary text
 * @AI_STYLE_USER_PROMPT: something the user typed
 * @AI_STYLE_HEADING: a section heading
 * @AI_STYLE_DIM: present but secondary --- counts, timings, hints
 * @AI_STYLE_TOOL_NAME: the verb of a tool group ("Edited", "Ran")
 * @AI_STYLE_TOOL_TARGET: what it acted on --- a file name or a command
 * @AI_STYLE_TOOL_PENDING: a call that has not finished
 * @AI_STYLE_TOOL_OK: a call that succeeded
 * @AI_STYLE_TOOL_FAILED: a call that failed or was refused
 * @AI_STYLE_ADDED: lines added, the "+21" of a diff summary
 * @AI_STYLE_REMOVED: lines removed, the "-6"
 * @AI_STYLE_CODE: literal text --- a command, a path, a snippet
 * @AI_STYLE_THINKING: reasoning, which is not the answer
 * @AI_STYLE_ERROR: a failure message
 * @AI_STYLE_STATUS: an informational note
 * @AI_STYLE_LINK: a URL
 * @AI_STYLE_MARKER: the expand/collapse affordance
 * @AI_STYLE_MENTION: an `@path` the user typed
 * @AI_STYLE_COMMAND: a `/name` the user typed
 * @AI_STYLE_TODO_PENDING: a todo item not started
 * @AI_STYLE_TODO_ACTIVE: the todo item being worked on
 * @AI_STYLE_TODO_DONE: a finished todo item
 * @AI_STYLE_SYNTAX_KEYWORD: a language keyword
 * @AI_STYLE_SYNTAX_STRING: a quoted string
 * @AI_STYLE_SYNTAX_COMMENT: a source comment
 * @AI_STYLE_SYNTAX_NUMBER: a numeric literal
 * @AI_STYLE_SYNTAX_TYPE: a type name
 * @AI_STYLE_SYNTAX_FUNCTION: a function or callable name
 * @AI_STYLE_STRONG: strong text inside prose
 * @AI_STYLE_EMPHASIS: emphasised (slanted) text inside prose
 * @AI_STYLE_STRIKE: struck-out text
 * @AI_STYLE_SUBHEADING: a heading of the third level or deeper
 * @AI_STYLE_GRID: text placed in columns --- a table cell, a diagram label.
 *   It lines up only in a fixed-width face
 * @AI_STYLE_RULE: lines drawn with characters --- table and diagram borders,
 *   horizontal rules. Fixed width, like %AI_STYLE_GRID
 * @AI_STYLE_MATH: a formula written with Unicode characters
 * @AI_STYLE_ADDED_WORD: inside an added line, the words that are new
 * @AI_STYLE_REMOVED_WORD: inside a removed line, the words that are gone
 *
 * How a run of characters should look.
 *
 * These are *roles*, not colours. The library has no opinion about whether
 * %AI_STYLE_ADDED is green, bold, or underlined --- it says only that this
 * run of bytes is an addition, and the frontend decides what that means on
 * its display. That is what lets one renderer map them to ncurses attribute
 * pairs and another to Emacs faces without either of them re-deriving the
 * structure.
 */
typedef enum
{
    AI_STYLE_DEFAULT = 0,
    AI_STYLE_USER_PROMPT,
    AI_STYLE_HEADING,
    AI_STYLE_DIM,
    AI_STYLE_TOOL_NAME,
    AI_STYLE_TOOL_TARGET,
    AI_STYLE_TOOL_PENDING,
    AI_STYLE_TOOL_OK,
    AI_STYLE_TOOL_FAILED,
    AI_STYLE_ADDED,
    AI_STYLE_REMOVED,
    AI_STYLE_CODE,
    AI_STYLE_THINKING,
    AI_STYLE_ERROR,
    AI_STYLE_STATUS,
    AI_STYLE_LINK,
    AI_STYLE_MARKER,
    AI_STYLE_MENTION,
    AI_STYLE_COMMAND,
    AI_STYLE_TODO_PENDING,
    AI_STYLE_TODO_ACTIVE,
    AI_STYLE_TODO_DONE,
	AI_STYLE_SYNTAX_KEYWORD,
	AI_STYLE_SYNTAX_STRING,
	AI_STYLE_SYNTAX_COMMENT,
	AI_STYLE_SYNTAX_NUMBER,
	AI_STYLE_SYNTAX_TYPE,
	AI_STYLE_SYNTAX_FUNCTION,
	AI_STYLE_STRONG,
	AI_STYLE_EMPHASIS,
	AI_STYLE_STRIKE,
	AI_STYLE_SUBHEADING,
	AI_STYLE_GRID,
	AI_STYLE_RULE,
	AI_STYLE_MATH,
	AI_STYLE_ADDED_WORD,
	AI_STYLE_REMOVED_WORD,

    /*< private >*/
    AI_STYLE_N_TAGS
} AiStyleTag;

/**
 * AiStyleSpan:
 * @start: byte offset into the rendered text
 * @len: length in bytes
 * @tag: how this run should look
 *
 * One styled run.
 *
 * Offsets are *byte* offsets into UTF-8 text, which is what C and ncurses
 * both want. Emacs counts characters instead, and converts with
 * `byte-to-position`; see the recipe in docs/transcript.org. A span never
 * begins or ends inside a multi-byte sequence.
 */
typedef struct
{
    guint      start;
    guint      len;
    AiStyleTag tag;
} AiStyleSpan;

#define AI_TYPE_STYLE_SPAN (ai_style_span_get_type())

GType
ai_style_span_get_type(void) G_GNUC_CONST;

AiStyleSpan *
ai_style_span_copy(const AiStyleSpan *self);

void
ai_style_span_free(AiStyleSpan *self);

#define AI_TYPE_RENDERED_TEXT (ai_rendered_text_get_type())

/**
 * AiRenderedText:
 *
 * A block rendered to text, plus the spans that say how it should look.
 *
 * Refcounted and treated as immutable once handed out --- the builder
 * functions are for whoever is constructing it.
 */
typedef struct _AiRenderedText AiRenderedText;

GType
ai_rendered_text_get_type(void) G_GNUC_CONST;

AiRenderedText *
ai_rendered_text_new(void);

AiRenderedText *
ai_rendered_text_ref(AiRenderedText *self);

void
ai_rendered_text_unref(AiRenderedText *self);

const gchar *
ai_rendered_text_get_text(AiRenderedText *self);

guint
ai_rendered_text_get_length(AiRenderedText *self);

guint
ai_rendered_text_get_n_spans(AiRenderedText *self);

gboolean
ai_rendered_text_get_span(
    AiRenderedText *self,
    guint           index_,
    guint          *out_start,
    guint          *out_len,
    AiStyleTag     *out_tag
);

AiStyleTag
ai_rendered_text_get_tag_at(
    AiRenderedText *self,
    guint           offset
);

void
ai_rendered_text_append(
    AiRenderedText *self,
    const gchar    *text,
    AiStyleTag      tag
);

void
ai_rendered_text_append_printf(
    AiRenderedText *self,
    AiStyleTag      tag,
    const gchar    *format,
    ...
) G_GNUC_PRINTF(3, 4);

void
ai_rendered_text_append_rendered(
    AiRenderedText *self,
    AiRenderedText *other
);

guint
ai_rendered_text_get_n_links(AiRenderedText *self);

gboolean
ai_rendered_text_get_link(
    AiRenderedText  *self,
    guint            index_,
    guint           *out_start,
    guint           *out_len,
    const gchar    **out_target
);

const gchar *
ai_rendered_text_get_link_at(
    AiRenderedText *self,
    guint           offset
);

gboolean
ai_rendered_text_get_source_range(
    AiRenderedText *self,
    guint           start,
    guint           len,
    guint          *out_start,
    guint          *out_len
);

AiRenderedText *
ai_rendered_text_wrap(
    AiRenderedText *self,
    guint           width
);

const gchar *
ai_style_tag_to_string(AiStyleTag tag);

AiStyleTag
ai_style_tag_from_string(const gchar *name);

guint
ai_style_text_width(const gchar *text);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiRenderedText, ai_rendered_text_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiStyleSpan, ai_style_span_free)

G_END_DECLS
