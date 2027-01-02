/*
 * ai-markup-doc.c - Markdown and Org as a list of blocks
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The one parser. The text rendering (ai-markup.c), the language server
 * and a frontend with widgets of its own all read its answer, so they
 * cannot disagree about where a code block ends.
 *
 * It works on lines, each a range of the source. Taking the `>` off a
 * quotation moves the start of a range and copies nothing, which is why
 * every block, at any depth, can say where in the source it came from.
 *
 * The text is usually still arriving. Nothing is an error, every prefix of
 * a document is a document, and what is not finished is shown as far as it
 * goes: an open code block is a code block, and a table is one from its
 * first row, so it does not appear as bars and dashes first.
 *
 * Every search has a bound or happens once per line. A model can write a
 * megabyte of brackets, and the block is rendered again for every delta.
 */

#include "config.h"

#include <string.h>

#include "view/ai-markup.h"

#define MAX_QUOTE_DEPTH (16)
#define MAX_MATH_LINES (200)
#define MAX_COLUMNS (64)
#define MAX_INDENT (40)
#define MAX_LIST_DEPTH (16)

G_DEFINE_BOXED_TYPE(AiMarkupDoc, ai_markup_doc, ai_markup_doc_ref, ai_markup_doc_unref)
G_DEFINE_BOXED_TYPE(AiMarkupBlock, ai_markup_block, ai_markup_block_ref, ai_markup_block_unref)

typedef struct
{
	AiMarkupDoc *doc;
	const gchar *src;
	guint        size;
	gboolean     org;
	guint        list[MAX_LIST_DEPTH];   /* the indents of the open lists */
	guint        list_depth;
} Parser;

/* A line with its indent taken off. */
typedef struct
{
	const gchar *p;
	guint        start;
	guint        len;
	guint        indent;
	gboolean     blank;
} Line;

/* ================================================================
 * Blocks
 * ================================================================ */

static AiMarkupBlock *
block_new(Parser *parser, AiMarkupKind kind, guint quote_depth, const Line *first)
{
	AiMarkupBlock *block = g_new0(AiMarkupBlock, 1);

	block->ref_count = 1;
	block->source = g_ref_string_acquire(parser->doc->source);
	block->kind = kind;
	block->complete = TRUE;
	block->quote_depth = quote_depth;
	block->indent = MIN(first->indent, MAX_INDENT);
	block->range.start = first->start;
	block->range.len = first->len;
	block->content.start = first->start;
	block->content.len = first->len;
	block->lines = g_array_new(FALSE, FALSE, sizeof(AiMarkupRange));
	return block;
}

/* Add a line of content and stretch both ranges over it. */
static void
block_add_line(AiMarkupBlock *block, guint start, guint len)
{
	AiMarkupRange range;

	range.start = start;
	range.len = len;
	if (block->lines->len == 0)
		block->content.start = start;
	block->content.len = start + len - block->content.start;
	if (start + len > block->range.start + block->range.len)
		block->range.len = start + len - block->range.start;
	g_array_append_val(block->lines, range);
}

static void
block_reach(AiMarkupBlock *block, const AiMarkupRange *line)
{
	if (line->start + line->len > block->range.start + block->range.len)
		block->range.len = line->start + line->len - block->range.start;
}

static void
parser_add(Parser *parser, AiMarkupBlock *block)
{
	g_ptr_array_add(parser->doc->blocks, block);
	g_ptr_array_add(parser->doc->rows, block);
	g_array_append_val(parser->doc->row_quotes, block->quote_depth);
	if (block->kind != AI_MARKUP_LIST_ITEM && block->indent == 0)
		parser->list_depth = 0;
}

static void
parser_add_blank(Parser *parser, guint quote_depth)
{
	g_ptr_array_add(parser->doc->rows, NULL);
	g_array_append_val(parser->doc->row_quotes, quote_depth);
}

/* ================================================================
 * Lines
 * ================================================================ */

static void
read_line(Parser *parser, const AiMarkupRange *range, Line *line)
{
	guint at = range->start;
	guint end = range->start + range->len;

	line->indent = 0;
	while (at < end && (parser->src[at] == ' ' || parser->src[at] == '\t'))
	{
		line->indent += parser->src[at] == '\t' ? 4 : 1;
		at++;
	}
	while (end > at && parser->src[end - 1] == '\r')
		end--;
	line->p = parser->src + at;
	line->start = at;
	line->len = end - at;
	line->blank = at == end;
}

static gboolean
starts_with(const Line *line, const gchar *text)
{
	gsize length = strlen(text);

	return line->len >= length && g_ascii_strncasecmp(line->p, text, length) == 0;
}

/* Is @line one character over and over, spaces aside? */
static guint
count_only(const Line *line, gchar c)
{
	guint count = 0;
	guint i;

	for (i = 0; i < line->len; i++)
	{
		if (line->p[i] == c)
			count++;
		else if (line->p[i] != ' ' && line->p[i] != '\t')
			return 0;
	}
	return count;
}

static gboolean
is_rule(Parser *parser, const Line *line)
{
	if (line->len < 3)
		return FALSE;
	if (parser->org)
		return line->indent == 0 && line->p[0] == '-' && count_only(line, '-') >= 5;
	return (line->p[0] == '-' || line->p[0] == '*' || line->p[0] == '_') && count_only(line, line->p[0]) >= 3;
}

/* A line of three or more backticks or tildes. Backticks with another one
 * after them are code inside a sentence. */
static gboolean
is_fence(const Line *line, gchar *marker, guint *width)
{
	guint n = 0;

	if (line->len < 3 || (line->p[0] != '`' && line->p[0] != '~'))
		return FALSE;
	while (n < line->len && line->p[n] == line->p[0])
		n++;
	if (n < 3 || (line->p[0] == '`' && memchr(line->p + n, '`', line->len - n) != NULL))
		return FALSE;
	*marker = line->p[0];
	*width = n;
	return TRUE;
}

static guint
heading_level(Parser *parser, const Line *line)
{
	gchar mark = parser->org ? '*' : '#';
	guint n = 0;

	if (line->len == 0 || line->p[0] != mark || (parser->org ? line->indent > 0 : line->indent > 3))
		return 0;
	while (n < line->len && line->p[n] == mark)
		n++;
	if (!parser->org && n > 6)
		return 0;
	return n < line->len && (line->p[n] == ' ' || line->p[n] == '\t') ? n : 0;
}

/* The bytes of a list item's marker with the space after it, or 0. */
static guint
list_marker(Parser *parser, const Line *line, gboolean *ordered)
{
	guint n = 0;

	*ordered = FALSE;
	if (line->len < 2)
		return 0;
	if (line->p[0] == '-' || line->p[0] == '+' || (line->p[0] == '*' && (!parser->org || line->indent > 0)))
		n = 1;
	else if (g_ascii_isdigit(line->p[0]))
	{
		while (n < line->len && n < 9 && g_ascii_isdigit(line->p[n]))
			n++;
		if (n >= line->len || (line->p[n] != '.' && line->p[n] != ')'))
			return 0;
		n++;
		*ordered = TRUE;
	}
	if (n == 0 || n >= line->len || line->p[n] != ' ')
		return 0;
	return n + 1;
}

/* `[^name]: ` or `[fn:name] `: the bytes up to the text, or 0. */
static guint
footnote_marker(Parser *parser, const Line *line, guint *out_name, guint *out_name_len)
{
	guint n = parser->org ? 4 : 2;
	guint from = n;

	if (!(parser->org ? line->indent == 0 && starts_with(line, "[fn:") : starts_with(line, "[^")))
		return 0;
	while (n < line->len && n < 80 && line->p[n] != ']' && line->p[n] != ' ')
		n++;
	if (n >= line->len || line->p[n] != ']' || n == from)
		return 0;
	*out_name = from;
	*out_name_len = n - from;
	n++;
	if (!parser->org)
	{
		if (n >= line->len || line->p[n] != ':')
			return 0;
		n++;
	}
	while (n < line->len && line->p[n] == ' ')
		n++;
	return n;
}

static gboolean
starts_display_math(const Line *line)
{
	return starts_with(line, "$$") || starts_with(line, "\\[") || starts_with(line, "\\begin{");
}

/* ================================================================
 * Tables
 * ================================================================ */

static gboolean
is_escaped(const gchar *src, guint from, guint at)
{
	guint slashes = 0;

	while (at > from && src[at - 1] == '\\')
	{
		slashes++;
		at--;
	}
	return slashes % 2 == 1;
}

/* Cut a row at its bars, appending the trimmed cells. Returns how many. */
static guint
split_row(Parser *parser, const Line *line, GArray *cells)
{
	const gchar *src = parser->src;
	guint at = line->start;
	guint end = line->start + line->len;
	guint count = 0;

	while (end > at && g_ascii_isspace(src[end - 1]))
		end--;
	if (at < end && src[at] == '|')
		at++;
	if (end > at && src[end - 1] == '|' && !is_escaped(src, at, end - 1))
		end--;
	while (count < MAX_COLUMNS)
	{
		guint stop = at;
		AiMarkupRange cell;

		while (stop < end && (src[stop] != '|' || is_escaped(src, at, stop) || count == MAX_COLUMNS - 1))
			stop++;
		cell.start = at;
		cell.len = stop - at;
		while (cell.len > 0 && g_ascii_isspace(src[cell.start]))
		{
			cell.start++;
			cell.len--;
		}
		while (cell.len > 0 && g_ascii_isspace(src[cell.start + cell.len - 1]))
			cell.len--;
		if (cells != NULL)
			g_array_append_val(cells, cell);
		count++;
		if (stop >= end)
			break;
		at = stop + 1;
	}
	return count;
}

/* `|---|:-:|` or Org's `|---+---|`. */
static gboolean
is_delimiter(const Line *line)
{
	gboolean dash = FALSE;
	gboolean bar = FALSE;
	guint i;

	for (i = 0; i < line->len; i++)
	{
		gchar c = line->p[i];

		if (c == '-')
			dash = TRUE;
		else if (c == '|')
			bar = TRUE;
		else if (c != ':' && c != '+' && c != ' ' && c != '\t')
			return FALSE;
	}
	return dash && bar;
}

static gboolean
is_last(Parser *parser, const AiMarkupRange *line)
{
	return line->start + line->len + 1 >= parser->size;
}

static void
table_row(Parser *parser, AiMarkupBlock *block, const Line *line)
{
	guint at = block->cells->len;
	guint count;

	g_array_append_val(block->row_starts, at);
	count = split_row(parser, line, block->cells);
	block->n_columns = MAX(block->n_columns, count);
}

static gboolean
looks_numeric(const gchar *text, guint len)
{
	guint digits = 0;
	guint i;

	for (i = 0; i < len; i++)
	{
		if (g_ascii_isdigit(text[i]))
			digits++;
		else if (strchr("+-.,%$ eE", text[i]) == NULL)
			return FALSE;
	}
	return digits > 0;
}

/* `<l>`, `<r20>`: how a column of an Org table is to be aligned. */
static gboolean
is_cookie_row(AiMarkupBlock *block, guint row)
{
	guint from = g_array_index(block->row_starts, guint, row);
	gboolean any = FALSE;
	guint i;

	for (i = from; i < block->cells->len; i++)
	{
		AiMarkupRange *cell = &g_array_index(block->cells, AiMarkupRange, i);
		const gchar *p = block->source + cell->start;
		guint k = 1;

		if (cell->len == 0)
			continue;
		if (cell->len < 3 || p[0] != '<' || p[cell->len - 1] != '>')
			return FALSE;
		if (strchr("lrc", p[1]) != NULL)
			k++;
		for (; k < cell->len - 1; k++)
			if (!g_ascii_isdigit(p[k]))
				return FALSE;
		any = TRUE;
	}
	return any;
}

static guint
parse_org_table(Parser *parser, const AiMarkupRange *lines, guint n, guint depth)
{
	g_autofree guint8 *wanted = g_new0(guint8, MAX_COLUMNS);
	AiMarkupBlock *block;
	Line line;
	guint used = 0;
	guint c;

	read_line(parser, &lines[0], &line);
	block = block_new(parser, AI_MARKUP_TABLE, depth, &line);
	block->cells = g_array_new(FALSE, FALSE, sizeof(AiMarkupRange));
	block->row_starts = g_array_new(FALSE, FALSE, sizeof(guint));
	block->rules = g_array_new(FALSE, FALSE, sizeof(guint));
	for (; used < n; used++)
	{
		guint row = block->row_starts->len;

		read_line(parser, &lines[used], &line);
		if (line.len == 0 || line.p[0] != '|')
			break;
		block_add_line(block, line.start, line.len);
		if (line.len > 1 && line.p[1] == '-' && is_delimiter(&line))
		{
			/* One at the very top or bottom only closes the box. */
			if (row > 0 && (block->rules->len == 0 ||
			                g_array_index(block->rules, guint, block->rules->len - 1) != row))
				g_array_append_val(block->rules, row);
			continue;
		}
		table_row(parser, block, &line);
		if (is_cookie_row(block, row))
		{
			guint from = g_array_index(block->row_starts, guint, row);

			for (c = 0; c < block->cells->len - from; c++)
			{
				AiMarkupRange *cell = &g_array_index(block->cells, AiMarkupRange, from + c);

				if (cell->len >= 3 && strchr("lrc", parser->src[cell->start + 1]) != NULL)
					wanted[c] = (guint8)parser->src[cell->start + 1];
			}
			g_array_set_size(block->cells, from);
			g_array_set_size(block->row_starts, row);
		}
	}
	if (block->rules->len > 0 && g_array_index(block->rules, guint, block->rules->len - 1) >= block->row_starts->len)
		g_array_set_size(block->rules, block->rules->len - 1);
	if (block->rules->len > 0)
		block->n_header_rows = g_array_index(block->rules, guint, 0);
	block->align = g_new0(guint8, MAX(block->n_columns, 1));
	for (c = 0; c < block->n_columns; c++)
	{
		guint numbers = 0;
		guint filled = 0;
		guint r;

		/* Org puts a column of numbers to the right by itself. */
		for (r = block->n_header_rows; r < block->row_starts->len; r++)
		{
			guint start = 0;
			guint len = 0;

			if (!ai_markup_block_get_cell_range(block, r, c, &start, &len) || len == 0)
				continue;
			filled++;
			if (looks_numeric(parser->src + start, len))
				numbers++;
		}
		if (wanted[c] == 'r' || (wanted[c] == 0 && filled > 0 && numbers * 2 >= filled))
			block->align[c] = AI_MARKUP_ALIGN_RIGHT;
		else if (wanted[c] == 'c')
			block->align[c] = AI_MARKUP_ALIGN_CENTER;
	}
	parser_add(parser, block);
	return used;
}

/*
 * Is there a table at the first of @lines? With more text to come there is
 * one as soon as the first row looks like a row: waiting for the dashes
 * under it would draw bars first and a table afterwards.
 */
static gboolean
is_table(Parser *parser, const AiMarkupRange *lines, guint n)
{
	Line line;
	Line next;

	read_line(parser, &lines[0], &line);
	if (line.len < 2 || memchr(line.p, '|', line.len) == NULL)
		return FALSE;
	if (parser->org)
		return line.p[0] == '|';
	if (n > 1)
	{
		read_line(parser, &lines[1], &next);
		if (is_delimiter(&next))
			return line.p[0] == '|' || split_row(parser, &line, NULL) == split_row(parser, &next, NULL);
		if (n > 2 || next.blank || !is_last(parser, &lines[1]))
			return FALSE;
	}
	if (line.p[0] != '|' || split_row(parser, &line, NULL) < (line.p[line.len - 1] == '|' ? 1 : 2))
		return FALSE;
	if (n == 1)
		return is_last(parser, &lines[0]) && (line.p[line.len - 1] == '|' || line.p[1] == ' ');
	/* The dashes have only begun: a bar, perhaps with a colon. */
	return lines[1].start + lines[1].len == parser->size && strspn(next.p, "|:-+ \t") >= next.len;
}

static guint
parse_markdown_table(Parser *parser, const AiMarkupRange *lines, guint n, guint depth)
{
	AiMarkupBlock *block;
	Line line;
	guint used;
	guint rule = 1;
	guint c;
	gboolean bar;

	read_line(parser, &lines[0], &line);
	block = block_new(parser, AI_MARKUP_TABLE, depth, &line);
	block->cells = g_array_new(FALSE, FALSE, sizeof(AiMarkupRange));
	block->row_starts = g_array_new(FALSE, FALSE, sizeof(guint));
	block->rules = g_array_new(FALSE, FALSE, sizeof(guint));
	block->n_header_rows = 1;
	bar = line.p[0] == '|';
	block_add_line(block, line.start, line.len);
	table_row(parser, block, &line);
	g_array_append_val(block->rules, rule);
	block->align = g_new0(guint8, MAX_COLUMNS);
	if (n == 1)
	{
		block->complete = FALSE;
		parser_add(parser, block);
		return 1;
	}
	read_line(parser, &lines[1], &line);
	block_add_line(block, line.start, line.len);
	if (is_delimiter(&line))
	{
		g_autoptr(GArray) marks = g_array_new(FALSE, FALSE, sizeof(AiMarkupRange));

		if (memchr(line.p, '+', line.len) == NULL)
			split_row(parser, &line, marks);
		for (c = 0; c < marks->len; c++)
		{
			AiMarkupRange *mark = &g_array_index(marks, AiMarkupRange, c);

			if (mark->len == 0)
				continue;
			if (parser->src[mark->start + mark->len - 1] == ':' && mark->len > 1)
				block->align[c] = parser->src[mark->start] == ':' ? AI_MARKUP_ALIGN_CENTER : AI_MARKUP_ALIGN_RIGHT;
		}
	}
	else
		block->complete = FALSE;
	for (used = 2; used < n; used++)
	{
		read_line(parser, &lines[used], &line);
		if (line.blank || memchr(line.p, '|', line.len) == NULL || (bar && line.p[0] != '|') || line.p[0] == '>')
		{
			/* The first byte of the next row. */
			break;
		}
		block_add_line(block, line.start, line.len);
		/* A second row of dashes, as Org has them. */
		if (is_delimiter(&line) && line.p[0] == '|' && line.len > 1 && line.p[1] == '-')
		{
			guint row = block->row_starts->len;

			if (used + 1 < n && g_array_index(block->rules, guint, block->rules->len - 1) != row)
				g_array_append_val(block->rules, row);
			continue;
		}
		table_row(parser, block, &line);
	}
	if (g_array_index(block->rules, guint, block->rules->len - 1) > block->row_starts->len)
		g_array_set_size(block->rules, block->rules->len - 1);
	parser_add(parser, block);
	return used;
}

/* ================================================================
 * Blocks with a beginning and an end
 * ================================================================ */

static gchar *
read_language(const gchar *p, guint len)
{
	guint at = 0;
	guint stop;

	while (at < len && g_ascii_isspace(p[at]))
		at++;
	stop = at;
	while (stop < len && (g_ascii_isalnum(p[stop]) || p[stop] == '_' || p[stop] == '+' || p[stop] == '-' || p[stop] == '#'))
		stop++;
	return g_ascii_strdown(p + at, (gssize)(stop - at));
}

/* One line of a code block, with no more of its indent gone than the
 * fence itself has. */
static void
add_code_line(Parser *parser, AiMarkupBlock *block, const AiMarkupRange *line)
{
	guint at = line->start;
	guint end = line->start + line->len;
	guint gone = 0;

	while (gone < block->indent && at < end && (parser->src[at] == ' ' || parser->src[at] == '\t'))
	{
		gone += parser->src[at] == '\t' ? 4 : 1;
		at++;
	}
	while (end > at && parser->src[end - 1] == '\r')
		end--;
	block_add_line(block, at, end - at);
}

static guint
parse_fence(Parser *parser, const AiMarkupRange *lines, guint n, guint depth, gchar marker, guint width)
{
	AiMarkupBlock *block;
	Line line;
	guint used;

	read_line(parser, &lines[0], &line);
	block = block_new(parser, AI_MARKUP_CODE, depth, &line);
	block->language = read_language(line.p + width, line.len - width);
	block->complete = FALSE;
	block->content.start = MIN(lines[0].start + lines[0].len + 1, parser->size);
	block->content.len = 0;
	for (used = 1; used < n; used++)
	{
		guint run;

		read_line(parser, &lines[used], &line);
		run = line.len > 0 && line.p[0] == marker ? count_only(&line, marker) : 0;
		if (run >= width)
		{
			block->complete = TRUE;
			block_reach(block, &lines[used]);
			used++;
			break;
		}
		/* The closing fence, one tick at a time. */
		if (run > 0 && used + 1 == n && lines[used].start + lines[used].len == parser->size)
		{
			used++;
			break;
		}
		add_code_line(parser, block, &lines[used]);
	}
	if (block->complete && g_str_equal(block->language, "mermaid"))
		block->kind = AI_MARKUP_DIAGRAM;
	else if (block->complete && g_str_equal(block->language, "math"))
		block->kind = AI_MARKUP_MATH;
	parser_add(parser, block);
	return used;
}

static void
parse_lines(Parser *parser, const AiMarkupRange *lines, guint n, guint depth);

/* `#+begin_x` to `#+end_x`. */
static guint
parse_org_block(Parser *parser, const AiMarkupRange *lines, guint n, guint depth)
{
	g_autofree gchar *name = NULL;
	g_autofree gchar *end = NULL;
	AiMarkupBlock *block;
	Line line;
	guint used;
	guint length;

	read_line(parser, &lines[0], &line);
	name = read_language(line.p + 8, line.len - 8);
	length = 8 + (guint)strlen(name);
	end = g_strconcat("#+end_", name, NULL);
	if (name[0] == '\0')
		return 0;
	if (depth < MAX_QUOTE_DEPTH &&
	    (g_str_equal(name, "quote") || g_str_equal(name, "verse") || g_str_equal(name, "center")))
	{
		for (used = 1; used < n; used++)
		{
			read_line(parser, &lines[used], &line);
			if (starts_with(&line, end))
				break;
		}
		parse_lines(parser, lines + 1, used - 1, depth + (g_str_equal(name, "center") ? 0 : 1));
		return MIN(used + 1, n);
	}
	block = block_new(parser, AI_MARKUP_CODE, depth, &line);
	block->complete = FALSE;
	if (g_str_equal(name, "src"))
	{
		g_autofree gchar *language = read_language(line.p + length, line.len - length);

		block->language = g_steal_pointer(&language);
	}
	else
		block->language = g_strdup("");
	block->content.start = MIN(lines[0].start + lines[0].len + 1, parser->size);
	block->content.len = 0;
	for (used = 1; used < n; used++)
	{
		read_line(parser, &lines[used], &line);
		if (starts_with(&line, end))
		{
			block->complete = TRUE;
			block_reach(block, &lines[used]);
			used++;
			break;
		}
		add_code_line(parser, block, &lines[used]);
	}
	if (block->complete && g_str_equal(block->language, "mermaid"))
		block->kind = AI_MARKUP_DIAGRAM;
	parser_add(parser, block);
	return used;
}

/* A formula on lines of its own. 0 until it is closed. */
static guint
parse_display_math(Parser *parser, const AiMarkupRange *lines, guint n, guint depth)
{
	g_autofree gchar *close = NULL;
	AiMarkupBlock *block;
	Line first;
	Line line;
	guint open = 2;
	guint used;
	guint i;

	read_line(parser, &lines[0], &first);
	if (first.p[0] == '$')
		close = g_strdup("$$");
	else if (first.p[1] == '[')
		close = g_strdup("\\]");
	else
	{
		const gchar *brace = memchr(first.p, '}', MIN(first.len, 40));

		if (brace == NULL)
			return 0;
		close = g_strdup_printf("\\end%.*s", (gint)(brace - first.p) - 5, first.p + 6);
		open = 0;
	}
	for (used = 0; used < MIN(n, MAX_MATH_LINES); used++)
	{
		guint from = used == 0 ? open : 0;
		gsize size = strlen(close);

		read_line(parser, &lines[used], &line);
		/* Opened again before it was closed: this one never will be. */
		if (used > 0 && open > 0 && line.len >= 2 && strncmp(line.p, first.p, 2) == 0 && first.p[0] == '\\')
			return 0;
		while (line.len > 0 && g_ascii_isspace(line.p[line.len - 1]))
			line.len--;
		if (line.len >= from + size && strncmp(line.p + line.len - size, close, size) == 0)
			break;
		/* Something goes on after it: that is a sentence. */
		if (g_strstr_len(line.p + from, (gssize)(line.len - MIN(from, line.len)), close) != NULL)
			return 0;
	}
	if (used >= MIN(n, MAX_MATH_LINES))
		return 0;
	block = block_new(parser, AI_MARKUP_MATH, depth, &first);
	for (i = 0; i <= used; i++)
	{
		guint cut = open == 0 ? 0 : (guint)strlen(close);

		read_line(parser, &lines[i], &line);
		while (line.len > 0 && g_ascii_isspace(line.p[line.len - 1]))
			line.len--;
		if (i == 0)
		{
			line.start += open;
			line.len -= MIN(open, line.len);
		}
		if (i == used)
			line.len -= MIN(cut, line.len);
		if (line.len > 0)
			block_add_line(block, line.start, line.len);
		block_reach(block, &lines[i]);
	}
	parser_add(parser, block);
	return used + 1;
}

/* ================================================================
 * Everything else
 * ================================================================ */

/* Would @line end a paragraph it follows? */
static gboolean
interrupts(Parser *parser, const AiMarkupRange *lines, guint n)
{
	Line line;
	gchar marker;
	guint width;
	gboolean ordered;
	guint name;
	guint name_len;

	read_line(parser, &lines[0], &line);
	if (line.blank)
		return TRUE;
	switch (line.p[0])
	{
		case '>':
			return !parser->org;
		case '`':
		case '~':
			return is_fence(&line, &marker, &width);
		case '#':
			return parser->org ? (line.len > 1 && (line.p[1] == '+' || line.p[1] == ' '))
				: heading_level(parser, &line) > 0;
		case '$':
		case '\\':
			return starts_display_math(&line);
		case ':':
			return parser->org;
		case '[':
			if (footnote_marker(parser, &line, &name, &name_len) > 0)
				return TRUE;
			break;
		case '-':
		case '+':
		case '*':
		case '_':
			if (is_rule(parser, &line) || heading_level(parser, &line) > 0)
				return TRUE;
			break;
		default:
			break;
	}
	return list_marker(parser, &line, &ordered) > 0 || is_table(parser, lines, n);
}

/* `![words](address)` or `[[file]]` alone on a line. */
static AiMarkupBlock *
parse_image(Parser *parser, const Line *line, guint depth)
{
	static const gchar * const SUFFIXES[] = { ".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg", ".bmp", ".avif", NULL };
	g_autofree gchar *text = NULL;
	AiMarkupBlock *block;
	gchar *close;
	gchar *target;
	guint label = 2;
	guint i;

	if (line->len > 4096 || line->len < 5)
		return NULL;
	text = g_strchomp(g_strndup(line->p, line->len));
	if (parser->org)
	{
		if (!g_str_has_prefix(text, "[[") || !g_str_has_suffix(text, "]]") || strstr(text, "][") != NULL)
			return NULL;
		text[strlen(text) - 2] = '\0';
		target = text + 2;
		if (strchr(target, ']') != NULL)
			return NULL;
		for (i = 0; SUFFIXES[i] != NULL; i++)
			if (g_str_has_suffix(target, SUFFIXES[i]))
				break;
		if (SUFFIXES[i] == NULL)
			return NULL;
		if (g_str_has_prefix(target, "file:"))
			target += 5;
		block = block_new(parser, AI_MARKUP_IMAGE, depth, line);
		block->target = g_strdup(target);
		block_add_line(block, line->start + (guint)(target - text), (guint)strlen(target));
		return block;
	}
	if (!g_str_has_prefix(text, "![") || !g_str_has_suffix(text, ")"))
		return NULL;
	close = strchr(text, ']');
	if (close == NULL || close[1] != '(' || strchr(close + 2, ')') != text + strlen(text) - 1)
		return NULL;
	text[strlen(text) - 1] = '\0';
	target = close + 2;
	i = (guint)strcspn(target, " \t");
	if (i == 0)
		return NULL;
	block = block_new(parser, AI_MARKUP_IMAGE, depth, line);
	block->target = g_strndup(target, i);
	block_add_line(block, line->start + label, (guint)(close - text) - label);
	return block;
}

/* `[name]: address` */
static gboolean
parse_reference(Parser *parser, const Line *line, guint depth)
{
	const gchar *close;
	AiMarkupBlock *block;
	guint at;
	guint stop;

	if (parser->org || line->len < 5 || line->p[0] != '[' || line->p[1] == '^')
		return FALSE;
	close = memchr(line->p, ']', MIN(line->len, 200));
	if (close == NULL || close == line->p + 1 || (guint)(close - line->p) + 2 >= line->len || close[1] != ':')
		return FALSE;
	at = (guint)(close - line->p) + 2;
	while (at < line->len && line->p[at] == ' ')
		at++;
	stop = at;
	while (stop < line->len && !g_ascii_isspace(line->p[stop]))
		stop++;
	if (stop == at || stop - at > 4096 || (strchr("#/.<", line->p[at]) == NULL &&
	    memchr(line->p + at, ':', stop - at) == NULL))
		return FALSE;
	block = block_new(parser, AI_MARKUP_META, depth, line);
	block->target = line->p[at] == '<' && line->p[stop - 1] == '>'
		? g_strndup(line->p + at + 1, stop - at - 2) : g_strndup(line->p + at, stop - at);
	block_add_line(block, line->start, line->len);
	{
		g_autofree gchar *name = g_strndup(line->p + 1, (gsize)(close - line->p) - 1);

		g_hash_table_insert(parser->doc->references, g_utf8_strdown(name, -1), g_strdup(block->target));
	}
	parser_add(parser, block);
	return TRUE;
}

static void
parse_list_item(Parser *parser, AiMarkupBlock *block, const Line *line)
{
	guint at = block->marker;

	while (parser->list_depth > 0 && parser->list[parser->list_depth - 1] >= block->indent)
		parser->list_depth--;
	if (parser->list_depth < MAX_LIST_DEPTH)
		parser->list[parser->list_depth++] = block->indent;
	block->level = parser->list_depth;
	if (line->len >= at + 3 && line->p[at] == '[' && line->p[at + 2] == ']' &&
	    (line->len == at + 3 || line->p[at + 3] == ' '))
	{
		gchar box = line->p[at + 1];

		if (box == ' ')
			block->check = AI_MARKUP_CHECK_OPEN;
		else if (box == 'x' || box == 'X')
			block->check = AI_MARKUP_CHECK_DONE;
		else if (box == '-')
			block->check = AI_MARKUP_CHECK_PARTIAL;
		if (block->check != AI_MARKUP_CHECK_NONE)
			at = MIN(at + 4, line->len);
	}
	block_add_line(block, line->start + at, line->len - at);
}

static guint
parse_block(Parser *parser, const AiMarkupRange *lines, guint n, guint depth)
{
	AiMarkupBlock *block;
	Line line;
	gchar marker;
	guint width;
	guint level;
	guint used = 1;
	guint name = 0;
	guint name_len = 0;
	gboolean ordered;
	gboolean hangs = FALSE;

	read_line(parser, &lines[0], &line);
	if (!parser->org && line.p[0] == '>' && depth < MAX_QUOTE_DEPTH)
	{
		g_autofree AiMarkupRange *inner = NULL;

		for (used = 1; used < n; used++)
		{
			read_line(parser, &lines[used], &line);
			if (line.len == 0 || line.p[0] != '>')
				break;
		}
		inner = g_new(AiMarkupRange, used);
		for (level = 0; level < used; level++)
		{
			read_line(parser, &lines[level], &line);
			inner[level].start = line.start + 1;
			inner[level].len = line.len - 1;
			if (line.len > 1 && line.p[1] == ' ')
			{
				inner[level].start++;
				inner[level].len--;
			}
		}
		parser->list_depth = 0;
		parse_lines(parser, inner, used, depth + 1);
		parser->list_depth = 0;
		return used;
	}
	if (is_fence(&line, &marker, &width))
		return parse_fence(parser, lines, n, depth, marker, width);
	if (parser->org && starts_with(&line, "#+begin_"))
	{
		used = parse_org_block(parser, lines, n, depth);
		if (used > 0)
			return used;
		used = 1;
	}
	if (starts_display_math(&line))
	{
		used = parse_display_math(parser, lines, n, depth);
		if (used > 0)
			return used;
		used = 1;
	}
	level = heading_level(parser, &line);
	if (level > 0)
	{
		guint end = line.len;

		block = block_new(parser, AI_MARKUP_HEADING, depth, &line);
		block->level = level;
		while (level < end && g_ascii_isspace(line.p[level]))
			level++;
		while (end > level && g_ascii_isspace(line.p[end - 1]))
			end--;
		/* `## Title ##` */
		if (!parser->org && end > level && line.p[end - 1] == '#')
		{
			guint hashes = end;

			while (hashes > level && line.p[hashes - 1] == '#')
				hashes--;
			if (hashes == level || line.p[hashes - 1] == ' ')
				end = hashes;
			while (end > level && g_ascii_isspace(line.p[end - 1]))
				end--;
		}
		block->indent = 0;
		block_add_line(block, line.start + level, end - level);
		parser_add(parser, block);
		return 1;
	}
	if (is_rule(parser, &line))
	{
		block = block_new(parser, AI_MARKUP_RULE, depth, &line);
		parser_add(parser, block);
		return 1;
	}
	if (is_table(parser, lines, n))
		return parser->org ? parse_org_table(parser, lines, n, depth) : parse_markdown_table(parser, lines, n, depth);
	if (parser->org && (line.p[0] == ':' || line.p[0] == '#') && line.len > 1)
	{
		gboolean literal = line.p[0] == ':' && line.p[1] == ' ';
		gboolean drawer = line.p[0] == ':' && !literal && line.p[line.len - 1] == ':' &&
			memchr(line.p, ' ', line.len) == NULL;

		if (literal || drawer || (line.p[0] == '#' && (line.p[1] == '+' || line.p[1] == ' ')))
		{
			block = block_new(parser, literal ? AI_MARKUP_CODE : AI_MARKUP_META, depth, &line);
			block_add_line(block, line.start + (literal ? 2 : 0), line.len - (literal ? 2 : 0));
			for (used = 1; used < n && (literal || drawer); used++)
			{
				read_line(parser, &lines[used], &line);
				if (line.len == 0 || line.p[0] != ':' || (literal && line.len > 1 && line.p[1] != ' '))
					break;
				if (literal)
					block_add_line(block, line.start + MIN(line.len, 2), line.len - MIN(line.len, 2));
				else
					block_add_line(block, line.start, line.len);
				if (drawer && starts_with(&line, ":END:"))
				{
					used++;
					break;
				}
			}
			parser_add(parser, block);
			return used;
		}
	}
	width = footnote_marker(parser, &line, &name, &name_len);
	if (width > 0)
	{
		block = block_new(parser, AI_MARKUP_FOOTNOTE, depth, &line);
		block->target = g_strndup(line.p + name, name_len);
		block->marker = width;
		block_add_line(block, line.start + width, line.len - width);
		hangs = TRUE;
	}
	else if (parse_reference(parser, &line, depth))
		return 1;
	else if ((block = parse_image(parser, &line, depth)) != NULL)
	{
		parser_add(parser, block);
		return 1;
	}
	else if ((width = list_marker(parser, &line, &ordered)) > 0)
	{
		block = block_new(parser, AI_MARKUP_LIST_ITEM, depth, &line);
		block->marker = width;
		block->ordered = ordered;
		parse_list_item(parser, block, &line);
		hangs = TRUE;
	}
	else
	{
		block = block_new(parser, AI_MARKUP_PARAGRAPH, depth, &line);
		block_add_line(block, line.start, line.len);
	}
	/* The lines that go on with it. */
	for (used = 1; used < n; used++)
	{
		Line next;

		read_line(parser, &lines[used], &next);
		if (!parser->org && block->kind == AI_MARKUP_PARAGRAPH && used == 1 && next.len >= 3 &&
		    next.p[0] == '=' && count_only(&next, '=') == next.len)
		{
			block->kind = AI_MARKUP_HEADING;
			block->level = 1;
			block_reach(block, &lines[used]);
			used++;
			break;
		}
		if (interrupts(parser, &lines[used], n - used) ||
		    (hangs ? next.indent <= block->indent : MIN(next.indent, MAX_INDENT) != block->indent))
			break;
		block_add_line(block, next.start, next.len);
	}
	parser_add(parser, block);
	return used;
}

static void
parse_lines(Parser *parser, const AiMarkupRange *lines, guint n, guint depth)
{
	guint i = 0;

	while (i < n)
	{
		Line line;

		read_line(parser, &lines[i], &line);
		if (line.blank)
		{
			parser_add_blank(parser, depth);
			i++;
			continue;
		}
		i += parse_block(parser, lines + i, n - i, depth);
	}
}

/*
 * Which of the two it is. Nobody says, so it goes by what only Org has: a
 * `#+keyword` at the start of a line, or a heading of two or more stars.
 * Not inside a fence: a Markdown answer may well show some Org.
 */
static gboolean
document_is_org(const gchar *text, GArray *lines)
{
	gchar fence = 0;
	guint fence_width = 0;
	guint i;

	for (i = 0; i < lines->len; i++)
	{
		AiMarkupRange *range = &g_array_index(lines, AiMarkupRange, i);
		const gchar *p = text + range->start;
		guint len = range->len;
		guint stars = 0;
		guint run = 0;

		while (len > 0 && *p == ' ')
		{
			p++;
			len--;
		}
		if (len == 0)
			continue;
		if (*p == '`' || *p == '~')
		{
			while (run < len && p[run] == *p)
				run++;
			if (fence == 0 && run >= 3)
			{
				fence = *p;
				fence_width = run;
			}
			else if (fence == *p && run >= fence_width)
				fence = 0;
			continue;
		}
		if (fence != 0)
			continue;
		if (len > 3 && p[0] == '#' && p[1] == '+' && g_ascii_isalpha(p[2]))
			return TRUE;
		if (*p != '*' || p != text + range->start)
			continue;
		while (stars < len && p[stars] == '*')
			stars++;
		if (stars >= 2 && stars < len && p[stars] == ' ')
			return TRUE;
	}
	return FALSE;
}

/**
 * ai_markup_doc_new:
 * @text: (nullable): Markdown or Org source
 *
 * Parses a document. Every byte range its blocks give is a range of
 * ai_markup_doc_get_source(), which is @text unless that was not UTF-8.
 *
 * @text may be the first part of an answer that is still arriving. A block
 * that is not finished says so; see ai_markup_block_get_complete().
 *
 * Returns: (transfer full): a new #AiMarkupDoc
 */
AiMarkupDoc *
ai_markup_doc_new(const gchar *text)
{
	AiMarkupDoc *self = g_new0(AiMarkupDoc, 1);
	g_autoptr(GArray) lines = g_array_new(FALSE, FALSE, sizeof(AiMarkupRange));
	g_autofree gchar *valid = NULL;
	Parser parser = { 0 };
	const gchar *p;

	if (text == NULL)
		text = "";
	if (!g_utf8_validate(text, -1, NULL))
	{
		valid = g_utf8_make_valid(text, -1);
		text = valid;
	}
	self->ref_count = 1;
	self->source = g_ref_string_new(text);
	self->blocks = g_ptr_array_new_with_free_func((GDestroyNotify)ai_markup_block_unref);
	self->rows = g_ptr_array_new();
	self->row_quotes = g_array_new(FALSE, FALSE, sizeof(guint));
	self->references = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	for (p = self->source; *p != '\0';)
	{
		const gchar *newline = strchr(p, '\n');
		AiMarkupRange range;

		range.start = (guint)(p - self->source);
		range.len = newline != NULL ? (guint)(newline - p) : (guint)strlen(p);
		g_array_append_val(lines, range);
		p += range.len + (newline != NULL ? 1 : 0);
	}
	parser.doc = self;
	parser.src = self->source;
	parser.size = (guint)g_ref_string_length(self->source);
	parser.org = self->org = document_is_org(self->source, lines);
	parse_lines(&parser, (const AiMarkupRange *)(gconstpointer)lines->data, lines->len, 0);
	return self;
}

/**
 * ai_markup_doc_ref:
 * @self: an #AiMarkupDoc
 *
 * Returns: (transfer full): @self with one more reference
 */
AiMarkupDoc *
ai_markup_doc_ref(AiMarkupDoc *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * ai_markup_doc_unref:
 * @self: an #AiMarkupDoc
 *
 * Drops a reference, freeing @self when the last one goes.
 */
void
ai_markup_doc_unref(AiMarkupDoc *self)
{
	g_return_if_fail(self != NULL);

	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_ptr_array_unref(self->blocks);
	g_ptr_array_unref(self->rows);
	g_array_unref(self->row_quotes);
	g_hash_table_unref(self->references);
	g_ref_string_release(self->source);
	g_free(self);
}

/**
 * ai_markup_doc_get_source:
 * @self: an #AiMarkupDoc
 *
 * Returns: (transfer none): the text every range refers to
 */
const gchar *
ai_markup_doc_get_source(AiMarkupDoc *self)
{
	g_return_val_if_fail(self != NULL, "");

	return self->source;
}

/**
 * ai_markup_doc_is_org:
 * @self: an #AiMarkupDoc
 *
 * Returns: %TRUE for Org, %FALSE for Markdown
 */
gboolean
ai_markup_doc_is_org(AiMarkupDoc *self)
{
	g_return_val_if_fail(self != NULL, FALSE);

	return self->org;
}

/**
 * ai_markup_doc_get_n_blocks:
 * @self: an #AiMarkupDoc
 *
 * Returns: how many blocks there are
 */
guint
ai_markup_doc_get_n_blocks(AiMarkupDoc *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->blocks->len;
}

/**
 * ai_markup_doc_get_block:
 * @self: an #AiMarkupDoc
 * @index_: which block
 *
 * Returns: (transfer none) (nullable): the block, or %NULL past the end
 */
AiMarkupBlock *
ai_markup_doc_get_block(
	AiMarkupDoc *self,
	guint        index_
){
	g_return_val_if_fail(self != NULL, NULL);

	return index_ < self->blocks->len ? g_ptr_array_index(self->blocks, index_) : NULL;
}

/**
 * ai_markup_doc_dup_blocks:
 * @self: an #AiMarkupDoc
 *
 * Returns: (transfer full) (element-type AiMarkupBlock): every block, in
 *   order
 */
GList *
ai_markup_doc_dup_blocks(AiMarkupDoc *self)
{
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	for (i = self->blocks->len; i > 0; i--)
		list = g_list_prepend(list, ai_markup_block_ref(g_ptr_array_index(self->blocks, i - 1)));
	return list;
}

/* ================================================================
 * A block
 * ================================================================ */

/**
 * ai_markup_block_ref:
 * @self: an #AiMarkupBlock
 *
 * Returns: (transfer full): @self with one more reference
 */
AiMarkupBlock *
ai_markup_block_ref(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * ai_markup_block_unref:
 * @self: an #AiMarkupBlock
 *
 * Drops a reference, freeing @self when the last one goes.
 */
void
ai_markup_block_unref(AiMarkupBlock *self)
{
	g_return_if_fail(self != NULL);

	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_array_unref(self->lines);
	g_clear_pointer(&self->cells, g_array_unref);
	g_clear_pointer(&self->row_starts, g_array_unref);
	g_clear_pointer(&self->rules, g_array_unref);
	g_free(self->align);
	g_free(self->language);
	g_free(self->target);
	g_ref_string_release(self->source);
	g_free(self);
}

/**
 * ai_markup_block_get_kind:
 * @self: an #AiMarkupBlock
 *
 * Returns: what the block is
 */
AiMarkupKind
ai_markup_block_get_kind(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, AI_MARKUP_PARAGRAPH);

	return self->kind;
}

/**
 * ai_markup_block_get_level:
 * @self: an #AiMarkupBlock
 *
 * Returns: the level of a heading, or how deep a list item is nested, both
 *   from 1; 0 for any other block
 */
guint
ai_markup_block_get_level(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->level;
}

/**
 * ai_markup_block_get_indent:
 * @self: an #AiMarkupBlock
 *
 * Returns: the columns the block is indented by, which is what puts a code
 *   block or a table under the list item it belongs to
 */
guint
ai_markup_block_get_indent(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->indent;
}

/**
 * ai_markup_block_get_quote_depth:
 * @self: an #AiMarkupBlock
 *
 * Returns: how many quotations the block is inside
 */
guint
ai_markup_block_get_quote_depth(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->quote_depth;
}

/**
 * ai_markup_block_get_ordered:
 * @self: an #AiMarkupBlock
 *
 * Returns: whether a list item has a number
 */
gboolean
ai_markup_block_get_ordered(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, FALSE);

	return self->ordered;
}

/**
 * ai_markup_block_get_check:
 * @self: an #AiMarkupBlock
 *
 * Returns: the box of a task
 */
AiMarkupCheck
ai_markup_block_get_check(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, AI_MARKUP_CHECK_NONE);

	return self->check;
}

/**
 * ai_markup_block_get_complete:
 * @self: an #AiMarkupBlock
 *
 * Returns: %FALSE for a code block whose end has not arrived, and a table
 *   that has only its first row
 */
gboolean
ai_markup_block_get_complete(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, TRUE);

	return self->complete;
}

/**
 * ai_markup_block_get_language:
 * @self: an #AiMarkupBlock
 *
 * Returns: (transfer none) (nullable): the language of a code block in lower
 *   case, or %NULL when none is named
 */
const gchar *
ai_markup_block_get_language(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->language != NULL && self->language[0] != '\0' ? self->language : NULL;
}

/**
 * ai_markup_block_get_target:
 * @self: an #AiMarkupBlock
 *
 * Returns: (transfer none) (nullable): the address of an image or a link
 *   definition, or the name of a footnote
 */
const gchar *
ai_markup_block_get_target(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->target;
}

/**
 * ai_markup_block_get_range:
 * @self: an #AiMarkupBlock
 * @out_start: (out) (optional): byte offset in the source
 * @out_len: (out) (optional): length in bytes
 *
 * The whole block: a code block with its fences, a list item with its
 * marker. Inside a quotation the range has the `>` of every line but the
 * first in it.
 */
void
ai_markup_block_get_range(
	AiMarkupBlock *self,
	guint         *out_start,
	guint         *out_len
){
	g_return_if_fail(self != NULL);

	if (out_start != NULL) *out_start = self->range.start;
	if (out_len != NULL)   *out_len = self->range.len;
}

/**
 * ai_markup_block_get_content_range:
 * @self: an #AiMarkupBlock
 * @out_start: (out) (optional): byte offset in the source
 * @out_len: (out) (optional): length in bytes
 *
 * What the block says: the code without its fences, a heading without its
 * marks, the formula without its dollar signs, the words of an image. See
 * ai_markup_block_dup_content() for a block that is indented or quoted.
 */
void
ai_markup_block_get_content_range(
	AiMarkupBlock *self,
	guint         *out_start,
	guint         *out_len
){
	g_return_if_fail(self != NULL);

	if (out_start != NULL) *out_start = self->content.start;
	if (out_len != NULL)   *out_len = self->content.len;
}

/**
 * ai_markup_block_dup_content:
 * @self: an #AiMarkupBlock
 *
 * The content with the indent and the quotation marks of each line taken
 * off: what a button that copies code should copy.
 *
 * Returns: (transfer full): the text, still as source
 */
gchar *
ai_markup_block_dup_content(AiMarkupBlock *self)
{
	g_autoptr(GString) out = NULL;
	guint i;

	g_return_val_if_fail(self != NULL, g_strdup(""));

	out = g_string_sized_new(self->content.len + 1);
	for (i = 0; i < self->lines->len; i++)
	{
		AiMarkupRange *line = &g_array_index(self->lines, AiMarkupRange, i);

		if (i > 0)
			g_string_append_c(out, '\n');
		g_string_append_len(out, self->source + line->start, line->len);
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/**
 * ai_markup_block_get_n_rows:
 * @self: an #AiMarkupBlock
 *
 * Returns: the rows of a table, its header among them; 0 for other blocks
 */
guint
ai_markup_block_get_n_rows(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->row_starts != NULL ? self->row_starts->len : 0;
}

/**
 * ai_markup_block_get_n_header_rows:
 * @self: an #AiMarkupBlock
 *
 * Returns: how many of a table's rows, from the first, are its header
 */
guint
ai_markup_block_get_n_header_rows(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->n_header_rows;
}

/**
 * ai_markup_block_get_n_columns:
 * @self: an #AiMarkupBlock
 *
 * Returns: the columns of a table's widest row
 */
guint
ai_markup_block_get_n_columns(AiMarkupBlock *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->n_columns;
}

/**
 * ai_markup_block_get_align:
 * @self: an #AiMarkupBlock
 * @column: a column of a table
 *
 * Returns: how it is aligned
 */
AiMarkupAlign
ai_markup_block_get_align(
	AiMarkupBlock *self,
	guint          column
){
	g_return_val_if_fail(self != NULL, AI_MARKUP_ALIGN_LEFT);

	return self->align != NULL && column < self->n_columns ? (AiMarkupAlign)self->align[column] : AI_MARKUP_ALIGN_LEFT;
}

/**
 * ai_markup_block_get_cell_range:
 * @self: an #AiMarkupBlock
 * @row: a row of a table
 * @column: a column
 * @out_start: (out) (optional): byte offset in the source
 * @out_len: (out) (optional): length in bytes
 *
 * Returns: %FALSE when the row has no such cell, which a short row does not
 */
gboolean
ai_markup_block_get_cell_range(
	AiMarkupBlock *self,
	guint          row,
	guint          column,
	guint         *out_start,
	guint         *out_len
){
	guint from;
	guint to;

	g_return_val_if_fail(self != NULL, FALSE);

	if (self->row_starts == NULL || row >= self->row_starts->len)
		return FALSE;
	from = g_array_index(self->row_starts, guint, row);
	to = row + 1 < self->row_starts->len ? g_array_index(self->row_starts, guint, row + 1) : self->cells->len;
	if (column >= to - from)
		return FALSE;
	if (out_start != NULL) *out_start = g_array_index(self->cells, AiMarkupRange, from + column).start;
	if (out_len != NULL)   *out_len = g_array_index(self->cells, AiMarkupRange, from + column).len;
	return TRUE;
}

/**
 * ai_markup_block_dup_cell:
 * @self: an #AiMarkupBlock
 * @row: a row of a table
 * @column: a column
 *
 * Returns: (transfer full): a cell as source, "" when there is none
 */
gchar *
ai_markup_block_dup_cell(
	AiMarkupBlock *self,
	guint          row,
	guint          column
){
	guint start = 0;
	guint len = 0;

	g_return_val_if_fail(self != NULL, g_strdup(""));

	if (!ai_markup_block_get_cell_range(self, row, column, &start, &len))
		return g_strdup("");
	return g_strndup(self->source + start, len);
}
