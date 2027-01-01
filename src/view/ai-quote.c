/*
 * ai-quote.c - Part of a transcript, to answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What a reader selects is the rendering: bullets for dashes, no stars
 * round bold words, lines broken where the window ends. What should be
 * quoted is what was written. Prose knows which of its source each part of
 * its rendering came from, so that is taken; anything else is quoted as it
 * is seen.
 */

#include "config.h"

#include <string.h>

#include "view/ai-markup-doc.h"
#include "view/ai-quote.h"
#include "view/ai-view-blocks.h"

struct _AiQuote
{
	gint             ref_count;
	gchar           *text;
	guint64          block_id;
	AiViewBlockKind  kind;
	gint64           created_at;
	gboolean         verbatim;       /* the output of a tool, or code */
	gboolean         has_range;
	guint            start;
	guint            len;
};

G_DEFINE_BOXED_TYPE(AiQuote, ai_quote, ai_quote_ref, ai_quote_unref)

/* What a block was made from, for the kinds that are text. */
static const gchar *
block_source(AiViewBlock *block)
{
	switch (ai_view_block_get_kind(block))
	{
		case AI_VIEW_BLOCK_TURN:
			return ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block));
		case AI_VIEW_BLOCK_TEXT:
			return ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block));
		case AI_VIEW_BLOCK_THINKING:
			return ai_view_thinking_block_get_text(AI_VIEW_THINKING_BLOCK(block));
		case AI_VIEW_BLOCK_STATUS:
			return ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(block));
		default:
			return NULL;
	}
}

/* Keep a range inside @text and off the middle of a character. */
static void
clamp_range(const gchar *text, guint *start, guint *len)
{
	guint size = (guint)strlen(text);
	guint end;

	*start = MIN(*start, size);
	end = *len > size - *start ? size : *start + *len;
	while (*start > 0 && ((guchar)text[*start] & 0xc0) == 0x80)
		(*start)--;
	while (end < size && ((guchar)text[end] & 0xc0) == 0x80)
		end++;
	*len = end - *start;
}

/*
 * Find @wanted in @source when the only difference is where lines break,
 * which is all a window does to a block that is not markup.
 */
static gboolean
find_loosely(const gchar *source, const gchar *wanted, guint *out_start, guint *out_len)
{
	const gchar *begin;

	while (g_ascii_isspace(*wanted))
		wanted++;
	if (*wanted == '\0')
		return FALSE;
	for (begin = strchr(source, *wanted); begin != NULL; begin = strchr(begin + 1, *wanted))
	{
		const gchar *s = begin;
		const gchar *w = wanted;

		while (*w != '\0')
		{
			if (g_ascii_isspace(*w))
			{
				while (g_ascii_isspace(*w))
					w++;
				if (*w == '\0')
					break;
				if (!g_ascii_isspace(*s))
					break;
				while (g_ascii_isspace(*s))
					s++;
				continue;
			}
			if (*s != *w)
				break;
			s++;
			w++;
		}
		if (*w == '\0')
		{
			*out_start = (guint)(begin - source);
			*out_len = (guint)(s - begin);
			return TRUE;
		}
	}
	return FALSE;
}

/* @text is taken. NULL when there are no words in it. */
static AiQuote *
quote_new(AiViewBlock *block, gchar *text)
{
	AiQuote *self;
	gchar *p = text;

	g_strchomp(text);
	while (*p == '\n' || *p == '\r')
		p++;
	if (p != text)
		memmove(text, p, strlen(p) + 1);
	if (text[strspn(text, " \t\r\n")] == '\0')
	{
		g_free(text);
		return NULL;
	}
	self = g_new0(AiQuote, 1);
	self->ref_count = 1;
	self->text = text;
	self->block_id = ai_view_block_get_id(block);
	self->kind = ai_view_block_get_kind(block);
	self->created_at = ai_view_block_get_created_at(block);
	self->verbatim = self->kind == AI_VIEW_BLOCK_TOOL || self->kind == AI_VIEW_BLOCK_TODO ||
		self->kind == AI_VIEW_BLOCK_AGENT;
	return self;
}

/**
 * ai_quote_new:
 * @block: (transfer none): the block the words are in
 * @rendered: (transfer none) (nullable): the rendering they were selected
 *   in, or %NULL for the one without line breaks
 * @start: byte offset of the selection in @rendered
 * @len: its length in bytes
 *
 * Quotes a selection. Pass the #AiRenderedText that is on the screen; the
 * range means nothing in one of another width.
 *
 * Prose is quoted as its source, so what was bold still is, and a line the
 * window broke is whole again.
 *
 * Returns: (transfer full) (nullable): a new #AiQuote, or %NULL when there
 *   is nothing but space in the selection
 */
AiQuote *
ai_quote_new(
	AiViewBlock    *block,
	AiRenderedText *rendered,
	guint           start,
	guint           len
){
	g_autoptr(AiRenderedText) own = NULL;
	const gchar *text;
	guint source_start = 0;
	guint source_len = 0;

	g_return_val_if_fail(AI_IS_VIEW_BLOCK(block), NULL);

	if (rendered == NULL)
	{
		own = ai_view_block_render(block, 0);
		rendered = own;
	}
	if (ai_view_block_get_kind(block) == AI_VIEW_BLOCK_TEXT &&
	    ai_rendered_text_get_source_range(rendered, start, len, &source_start, &source_len))
		return ai_quote_new_from_source(block, source_start, source_len);
	text = ai_rendered_text_get_text(rendered);
	clamp_range(text, &start, &len);
	{
		g_autofree gchar *selected = g_strndup(text + start, len);
		const gchar *source = block_source(block);
		const gchar *words = selected;

		/* The mark in front of a question is the display's. */
		if (start == 0 && ai_view_block_get_kind(block) == AI_VIEW_BLOCK_TURN && g_str_has_prefix(words, "> "))
			words += 2;
		if (source != NULL && find_loosely(source, words, &source_start, &source_len))
			return ai_quote_new_from_source(block, source_start, source_len);
		return quote_new(block, g_strdup(words));
	}
}

/**
 * ai_quote_new_from_source:
 * @block: (transfer none): a block that is text
 * @start: byte offset in the block's own text
 * @len: length in bytes
 *
 * Quotes a range of what a block was made from: what #AiMarkupDoc and
 * ai_rendered_text_get_source_range() give.
 *
 * A range inside a code block is quoted as code. One that has part of a
 * code block and part of something else is widened to the whole of it, or
 * it would be a fence without an end.
 *
 * Returns: (transfer full) (nullable): a new #AiQuote, or %NULL when the
 *   block is not text or the range is empty
 */
AiQuote *
ai_quote_new_from_source(
	AiViewBlock *block,
	guint        start,
	guint        len
){
	const gchar *source;
	AiQuote *self;
	gboolean code = FALSE;
	gchar *text = NULL;

	g_return_val_if_fail(AI_IS_VIEW_BLOCK(block), NULL);

	source = block_source(block);
	if (source == NULL)
		return NULL;
	clamp_range(source, &start, &len);
	if (ai_view_block_get_kind(block) == AI_VIEW_BLOCK_TEXT && g_utf8_validate(source, -1, NULL))
	{
		g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(source);
		guint end = start + len;
		guint i;

		for (i = 0; i < ai_markup_doc_get_n_blocks(doc); i++)
		{
			AiMarkupBlock *part = ai_markup_doc_get_block(doc, i);
			guint from = 0;
			guint size = 0;
			guint body = 0;
			guint body_size = 0;

			if (ai_markup_block_get_kind(part) != AI_MARKUP_CODE)
				continue;
			ai_markup_block_get_range(part, &from, &size);
			ai_markup_block_get_content_range(part, &body, &body_size);
			if (from + size <= start || from >= end)
				continue;
			if (start >= body && end <= body + body_size)
			{
				code = TRUE;
				/* All of it, then without the indent it has in a list. */
				if (start == body && end == body + body_size)
					text = ai_markup_block_dup_content(part);
				break;
			}
			start = MIN(start, from);
			end = MAX(end, from + size);
		}
		len = end - start;
	}
	self = quote_new(block, text != NULL ? text : g_strndup(source + start, len));
	if (self == NULL)
		return NULL;
	self->verbatim = code;
	self->has_range = TRUE;
	self->start = start;
	self->len = len;
	return self;
}

/**
 * ai_quote_ref:
 * @self: an #AiQuote
 *
 * Returns: (transfer full): @self with one more reference
 */
AiQuote *
ai_quote_ref(AiQuote *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * ai_quote_unref:
 * @self: an #AiQuote
 *
 * Drops a reference, freeing @self when the last one goes.
 */
void
ai_quote_unref(AiQuote *self)
{
	g_return_if_fail(self != NULL);
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->text);
	g_free(self);
}

/**
 * ai_quote_get_text:
 * @self: an #AiQuote
 *
 * Returns: (transfer none): the words
 */
const gchar *
ai_quote_get_text(AiQuote *self)
{
	g_return_val_if_fail(self != NULL, "");
	return self->text;
}

/**
 * ai_quote_get_block_id:
 * @self: an #AiQuote
 *
 * Returns: the block they are from, for going back to it
 */
guint64
ai_quote_get_block_id(AiQuote *self)
{
	g_return_val_if_fail(self != NULL, 0);
	return self->block_id;
}

/**
 * ai_quote_get_kind:
 * @self: an #AiQuote
 *
 * Returns: what kind of block that is, which says who is being quoted
 */
AiViewBlockKind
ai_quote_get_kind(AiQuote *self)
{
	g_return_val_if_fail(self != NULL, AI_VIEW_BLOCK_STATUS);
	return self->kind;
}

/**
 * ai_quote_get_source_range:
 * @self: an #AiQuote
 * @out_start: (out) (optional): byte offset in the block's own text
 * @out_len: (out) (optional): length in bytes
 *
 * Returns: %FALSE when the words are from the rendering and have no place in
 *   a source
 */
gboolean
ai_quote_get_source_range(
	AiQuote *self,
	guint   *out_start,
	guint   *out_len
){
	g_return_val_if_fail(self != NULL, FALSE);
	if (!self->has_range)
		return FALSE;
	if (out_start != NULL) *out_start = self->start;
	if (out_len != NULL)   *out_len = self->len;
	return TRUE;
}

static const gchar *
who_said_it(AiViewBlockKind kind)
{
	switch (kind)
	{
		case AI_VIEW_BLOCK_TURN:     return "I wrote";
		case AI_VIEW_BLOCK_TEXT:     return "You wrote";
		case AI_VIEW_BLOCK_THINKING: return "You thought";
		case AI_VIEW_BLOCK_TOOL:     return "From a tool";
		case AI_VIEW_BLOCK_TODO:     return "From the todo list";
		case AI_VIEW_BLOCK_AGENT:    return "From the agents";
		case AI_VIEW_BLOCK_STATUS:
		default:                     return "From the session";
	}
}

/* A fence longer than any run of backticks in @text. */
static gchar *
fence_for(const gchar *text)
{
	guint longest = 2;
	guint run = 0;
	const gchar *p;

	for (p = text; *p != '\0'; p++)
	{
		run = *p == '`' ? run + 1 : 0;
		longest = MAX(longest, run);
	}
	return g_strnfill(longest + 1, '`');
}

/**
 * ai_quote_format:
 * @self: an #AiQuote
 * @format: the markup to write
 *
 * The quotation as it goes into a message: a line that says whose words
 * these are and when, and the words as a block quote. The line is addressed
 * to the model that will read it. Ends with an empty line, where the answer
 * starts.
 *
 * Returns: (transfer full): the text
 */
gchar *
ai_quote_format(
	AiQuote        *self,
	AiExportFormat  format
){
	g_autoptr(GString) out = NULL;
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *when = NULL;
	gboolean org = format == AI_EXPORT_FORMAT_ORG;
	guint i;

	g_return_val_if_fail(self != NULL, g_strdup(""));

	out = g_string_new(who_said_it(self->kind));
	when = ai_view_format_time(self->created_at, 0);
	if (when[0] != '\0')
		g_string_append_printf(out, " (%s)", when);
	g_string_append(out, ":\n\n");
	lines = g_strsplit(self->text, "\n", -1);
	if (org)
	{
		g_string_append(out, self->verbatim ? "#+begin_example\n" : "#+begin_quote\n");
		for (i = 0; lines[i] != NULL; i++)
		{
			/* A line that would end the block, or be a heading in it, is
			 * given the comma Org gives it. */
			if (lines[i][0] == '*' || g_ascii_strncasecmp(lines[i], "#+", 2) == 0)
				g_string_append_c(out, ',');
			g_string_append_printf(out, "%s\n", lines[i]);
		}
		g_string_append(out, self->verbatim ? "#+end_example\n\n" : "#+end_quote\n\n");
		return g_string_free(g_steal_pointer(&out), FALSE);
	}
	{
		const gchar *mark = format == AI_EXPORT_FORMAT_TEXT ? "| " : "> ";
		g_autofree gchar *fence = self->verbatim && format == AI_EXPORT_FORMAT_MARKDOWN ? fence_for(self->text) : NULL;

		if (fence != NULL)
			g_string_append_printf(out, "%s%s\n", mark, fence);
		for (i = 0; lines[i] != NULL; i++)
		{
			g_string_append(out, mark);
			g_string_append(out, lines[i]);
			while (out->str[out->len - 1] == ' ')
				g_string_truncate(out, out->len - 1);
			g_string_append_c(out, '\n');
		}
		if (fence != NULL)
			g_string_append_printf(out, "%s%s\n", mark, fence);
	}
	g_string_append_c(out, '\n');
	return g_string_free(g_steal_pointer(&out), FALSE);
}
