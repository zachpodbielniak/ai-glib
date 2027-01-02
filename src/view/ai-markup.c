/*
 * ai-markup.c - Markdown and Org rendered as style spans
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * ai-markup-doc.c says what the blocks are; this draws them as text. A line
 * of the source is a line of the output except where something is laid out
 * (a table, a diagram) or is only punctuation (a fence). What a line does
 * when it is too long is left to ai_rendered_text_wrap(), through the
 * regions of ai-style-private.h.
 *
 * Inline markup is read line by line: one that is not closed on its line
 * stays as it was written. That is what keeps an answer still arriving
 * from changing what is already on the screen above it.
 */

#include "config.h"

#include <string.h>

#include "view/ai-markup.h"
#include "view/ai-style-private.h"

#define MAX_INLINE_DEPTH (8)
#define MAX_LABEL (1024)
#define MAX_FORMULA (500)
#define MAX_DIAGRAMS (32)
#define RULE_WIDTH (32)

typedef struct
{
	AiMarkupDoc    *doc;
	const gchar    *src;
	AiRenderedText *out;
	GArray         *tokens;
	gboolean        org;
	gboolean        cell;      /* inside a table */
	gboolean        bare;      /* one block by itself: no quote bars, no indent */
	gboolean        any;       /* a line has been started */
	guint           diagrams;
} Renderer;

/* ================================================================
 * Inline
 * ================================================================ */

static void
inline_render(Renderer *r, guint start, guint end, AiStyleTag base, guint depth);

/* What a run is when @added is said of something that is @base already. */
static AiStyleTag
combine(AiStyleTag base, AiStyleTag added)
{
	switch (base)
	{
		case AI_STYLE_HEADING:
		case AI_STYLE_SUBHEADING:
		case AI_STYLE_LINK:
		case AI_STYLE_STRIKE:
			return base;
		case AI_STYLE_STRONG:
			return added == AI_STYLE_EMPHASIS ? base : added;
		default:
			return added;
	}
}

static void
put_source(Renderer *r, guint start, guint end, AiStyleTag tag)
{
	guint at = ai_rendered_text_get_length(r->out);

	if (end <= start)
		return;
	ai_rendered_text_append_len_internal(r->out, r->src + start, end - start, tag);
	ai_rendered_text_add_source_internal(r->out, at, end - start, start, end - start);
}

/* @text stands for source bytes [start, end). */
static void
put_text(Renderer *r, const gchar *text, guint start, guint end, AiStyleTag tag)
{
	guint at = ai_rendered_text_get_length(r->out);
	gsize length = strlen(text);

	if (length == 0)
		return;
	ai_rendered_text_append_len_internal(r->out, text, length, tag);
	ai_rendered_text_add_source_internal(r->out, at, (guint)length, start, end - start);
}

static gboolean
word_before(Renderer *r, guint start, guint at)
{
	return at > start && g_ascii_isalnum(r->src[at - 1]);
}

static gboolean
word_after(Renderer *r, guint at, guint end)
{
	return at < end && g_ascii_isalnum(r->src[at]);
}

/* The bracket that closes the one at @at, or 0. */
static guint
closing_bracket(Renderer *r, guint at, guint end)
{
	guint stop = MIN(end, at + MAX_LABEL);
	guint level = 0;
	guint i;

	for (i = at; i < stop; i++)
	{
		if (r->src[i] == '\\' && i + 1 < stop)
			i++;
		else if (r->src[i] == '[')
			level++;
		else if (r->src[i] == ']' && --level == 0)
			return i;
	}
	return 0;
}

/* The address in `(address "title")`; @at is the bracket. Returns where the
 * whole ends, or 0. */
static guint
read_address(Renderer *r, guint at, guint end, gchar **out)
{
	guint level = 0;
	guint from = at + 1;
	guint i;

	for (i = at; i < end; i++)
	{
		gchar c = r->src[i];

		if (c == '(')
		{
			if (++level > 32)
				return 0;
		}
		else if (c == ')' && --level == 0)
			break;
		else if (g_ascii_isspace(c))
		{
			guint stop = i;

			while (i < end && r->src[i] == ' ')
				i++;
			if (i < end && (r->src[i] == '"' || r->src[i] == '\''))
			{
				const gchar *quote = memchr(r->src + i + 1, r->src[i], MIN(end - i - 1, MAX_LABEL));

				if (quote == NULL)
					return 0;
				i = (guint)(quote - r->src) + 1;
			}
			if (i >= end || r->src[i] != ')')
				return 0;
			*out = g_strndup(r->src + from, stop - from);
			return i + 1;
		}
		else if (g_ascii_iscntrl(c))
			return 0;
	}
	if (i >= end || i == from)
		return 0;
	if (r->src[from] == '<' && r->src[i - 1] == '>' && i - from > 2)
		*out = g_strndup(r->src + from + 1, i - from - 2);
	else
		*out = g_strndup(r->src + from, i - from);
	return i + 1;
}

/* The words of a link, drawn and pointed at @target. */
static void
put_link(Renderer *r, guint start, guint end, const gchar *target, AiStyleTag base, guint depth)
{
	guint at = ai_rendered_text_get_length(r->out);

	(void)base;
	inline_render(r, start, end, AI_STYLE_LINK, depth + 1);
	ai_rendered_text_add_link_internal(r->out, at, ai_rendered_text_get_length(r->out) - at, target);
}

/* `[words](address)`, `[words][name]`, `[^note]`, `![words](address)`. */
static guint
markdown_link(Renderer *r, guint at, guint end, AiStyleTag base, guint depth)
{
	gboolean image = r->src[at] == '!';
	guint open = image ? at + 1 : at;
	guint close = closing_bracket(r, open, end);
	g_autofree gchar *target = NULL;
	guint next;

	if (close == 0 || close == open + 1)
		return 0;
	if (!image && r->src[open + 1] == '^')
	{
		guint before = ai_rendered_text_get_length(r->out);

		if (close == open + 2 || memchr(r->src + open, ' ', close - open) != NULL)
			return 0;
		target = g_strdup_printf("#%.*s", (gint)(close - open - 2), r->src + open + 2);
		ai_rendered_text_append(r->out, "[", AI_STYLE_DIM);
		put_source(r, open + 2, close, AI_STYLE_DIM);
		ai_rendered_text_append(r->out, "]", AI_STYLE_DIM);
		ai_rendered_text_add_link_internal(r->out, before, ai_rendered_text_get_length(r->out) - before, target);
		return close + 1;
	}
	if (close + 1 < end && r->src[close + 1] == '(')
		next = read_address(r, close + 1, end, &target);
	else
	{
		g_autofree gchar *name = NULL;
		g_autofree gchar *key = NULL;

		if (g_hash_table_size(r->doc->references) == 0)
			return 0;
		next = close + 1;
		if (close + 1 < end && r->src[close + 1] == '[')
		{
			guint last = closing_bracket(r, close + 1, end);

			if (last == 0)
				return 0;
			next = last + 1;
			if (last > close + 2)
				name = g_strndup(r->src + close + 2, last - close - 2);
		}
		if (name == NULL)
			name = g_strndup(r->src + open + 1, close - open - 1);
		key = g_utf8_strdown(name, -1);
		target = g_strdup(g_hash_table_lookup(r->doc->references, key));
		if (target == NULL)
			return 0;
	}
	if (next == 0)
		return 0;
	if (image)
		ai_rendered_text_append(r->out, "image: ", AI_STYLE_DIM);
	put_link(r, open + 1, close, target, base, depth);
	return next;
}

/* `[[address][words]]`, `[[address]]`, `[fn:name]`. */
static guint
org_link(Renderer *r, guint at, guint end, AiStyleTag base, guint depth)
{
	g_autofree gchar *target = NULL;
	guint close;
	guint inner;

	if (end - at > 5 && strncmp(r->src + at, "[fn:", 4) == 0)
	{
		guint before = ai_rendered_text_get_length(r->out);

		close = closing_bracket(r, at, end);
		if (close == 0 || close == at + 4 || memchr(r->src + at, ':', close - at) != r->src + at + 3)
			return 0;
		target = g_strdup_printf("#%.*s", (gint)(close - at - 4), r->src + at + 4);
		ai_rendered_text_append(r->out, "[", AI_STYLE_DIM);
		put_source(r, at + 4, close, AI_STYLE_DIM);
		ai_rendered_text_append(r->out, "]", AI_STYLE_DIM);
		ai_rendered_text_add_link_internal(r->out, before, ai_rendered_text_get_length(r->out) - before, target);
		return close + 1;
	}
	if (end - at < 5 || r->src[at + 1] != '[')
		return 0;
	close = closing_bracket(r, at, end);
	inner = closing_bracket(r, at + 1, end);
	if (close == 0 || inner <= at + 2)
		return 0;
	target = g_strndup(r->src + at + 2, inner - at - 2);
	if (inner + 1 == close)
		put_link(r, at + 2, inner, target, base, MAX_INLINE_DEPTH);
	else if (r->src[inner + 1] == '[' && r->src[close - 1] == ']' && close - 1 > inner + 2)
		put_link(r, inner + 2, close - 1, target, base, depth);
	else
		return 0;
	return close + 1;
}

/* A bare address: to the next space, less what belongs to the sentence. */
static guint
bare_address(Renderer *r, guint start, guint at, guint end)
{
	static const gchar * const SCHEMES[] = { "https://", "http://", "file://", "ftp://" };
	g_autofree gchar *target = NULL;
	guint before;
	guint stop;
	guint depth = 0;
	guint i;

	if (word_before(r, start, at))
		return 0;
	for (i = 0; i < G_N_ELEMENTS(SCHEMES); i++)
		if (end - at > strlen(SCHEMES[i]) && strncmp(r->src + at, SCHEMES[i], strlen(SCHEMES[i])) == 0)
			break;
	if (i == G_N_ELEMENTS(SCHEMES))
		return 0;
	stop = at + (guint)strlen(SCHEMES[i]);
	i = stop;
	while (stop < end && !g_ascii_isspace(r->src[stop]) && !g_ascii_iscntrl(r->src[stop]) &&
	       strchr("<>\"`|", r->src[stop]) == NULL)
	{
		if (r->src[stop] == '(')
			depth++;
		else if (r->src[stop] == ')')
		{
			if (depth == 0)
				break;
			depth--;
		}
		else if (r->src[stop] == ']' || (r->src[stop] == '*' && stop + 1 < end && r->src[stop + 1] == '*'))
			break;
		stop++;
	}
	while (stop > i && strchr(".,;:!?'*_~", r->src[stop - 1]) != NULL)
		stop--;
	if (stop == i)
		return 0;
	target = g_strndup(r->src + at, stop - at);
	before = ai_rendered_text_get_length(r->out);
	put_source(r, at, stop, AI_STYLE_LINK);
	ai_rendered_text_add_link_internal(r->out, before, stop - at, target);
	return stop;
}

/* Is this mathematics, or a shell variable and a price? */
static gboolean
is_formula(const gchar *p, guint len)
{
	guint i;

	if (len == 1)
		return g_ascii_isalpha(p[0]);
	for (i = 0; i < len; i++)
		if (strchr("\\^_=<>+*()|", p[i]) != NULL)
			break;
	if (i == len)
		return FALSE;
	/* HOME_DIR, FOO=bar: names, not formulas. */
	if (g_ascii_isupper(p[0]) && len > 2 && g_ascii_isupper(p[1]))
		return memchr(p, '\\', len) != NULL || memchr(p, '^', len) != NULL;
	return TRUE;
}

static guint
inline_formula(Renderer *r, guint at, guint end, AiStyleTag base)
{
	gboolean dollar = r->src[at] == '$';
	guint open = dollar && !(at + 1 < end && r->src[at + 1] == '$') ? 1 : 2;
	guint stop = MIN(end, at + MAX_FORMULA);
	guint i;
	g_autofree gchar *source = NULL;
	g_autofree gchar *text = NULL;

	if (at + open >= end || (dollar && g_ascii_isspace(r->src[at + open])))
		return 0;
	for (i = at + open + 1; i < stop; i++)
	{
		if (!dollar)
		{
			if (r->src[i] == '\\' && i + 1 < end && r->src[i + 1] == (r->src[at + 1] == '(' ? ')' : ']'))
				break;
		}
		else if (r->src[i] == '\\')
			i++;
		else if (r->src[i] == '$')
		{
			if (open == 2)
			{
				if (i + 1 < end && r->src[i + 1] == '$')
					break;
			}
			else
			{
				if (g_ascii_isspace(r->src[i - 1]) || word_after(r, i + 1, end))
					return 0;
				break;
			}
		}
	}
	if (i >= stop || (dollar && open == 1 && !is_formula(r->src + at + 1, i - at - 1)))
		return 0;
	source = g_strndup(r->src + at + open, i - at - open);
	text = ai_markup_math_to_text(source);
	if (text != NULL)
	{
		g_strdelimit(text, "\n", ' ');
		put_text(r, text, at, i + open, combine(base, AI_STYLE_MATH));
	}
	else
		put_source(r, at, i + open, AI_STYLE_CODE);
	return i + open;
}

static guint
entity(Renderer *r, guint at, guint end, AiStyleTag base)
{
	static const struct
	{
		const gchar *name;
		const gchar *text;
	} ENTITIES[] = {
		{ "&lt;", "<" }, { "&gt;", ">" }, { "&amp;", "&" }, { "&quot;", "\"" }, { "&#39;", "'" },
		{ "&nbsp;", " " }, { "&mdash;", "—" }, { "&ndash;", "–" }, { "&hellip;", "…" },
		{ "&times;", "×" }, { "&rarr;", "→" }, { "&larr;", "←" }, { "&copy;", "©" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(ENTITIES); i++)
	{
		guint length = (guint)strlen(ENTITIES[i].name);

		if (end - at >= length && strncmp(r->src + at, ENTITIES[i].name, length) == 0)
		{
			put_text(r, ENTITIES[i].text, at, at + length, base);
			return at + length;
		}
	}
	return 0;
}

/* Is there a run of exactly @width @marker at @at? */
static gboolean
closer_at(Renderer *r, guint at, guint end, gchar marker, guint width)
{
	guint i;

	if (at + width > end || r->src[at - 1] == marker)
		return FALSE;
	for (i = 0; i < width; i++)
		if (r->src[at + i] != marker)
			return FALSE;
	return at + width == end || r->src[at + width] != marker;
}

/*
 * Text between two equal marks. @failed has a bit for each mark that was
 * already looked for and is not there again before the end of the line, so
 * a line of ten thousand stars is not searched ten thousand times.
 */
static guint
marked_run(Renderer *r, guint start, guint at, guint end, AiStyleTag base, guint depth, guint8 *failed)
{
	gchar kind = r->src[at];
	gboolean literal = r->org && (kind == '=' || kind == '~');
	AiStyleTag tag = base;
	guint width = 1;
	guint i;

	while (at + width < end && r->src[at + width] == kind)
		width++;
	if (r->org)
	{
		if (width != 1 || kind == '`')
			return 0;
		tag = kind == '*' ? AI_STYLE_STRONG : kind == '+' ? AI_STYLE_STRIKE : AI_STYLE_EMPHASIS;
	}
	else if (kind == '~')
	{
		if (width != 2)
			return 0;
		tag = AI_STYLE_STRIKE;
	}
	else
	{
		if (width > 3)
			return 0;
		tag = width == 1 ? AI_STYLE_EMPHASIS : AI_STYLE_STRONG;
	}
	if (word_before(r, start, at) || at + width >= end || g_ascii_isspace(r->src[at + width]) ||
	    (failed[(guchar)kind & 127] & (1 << width)) != 0)
		return 0;
	for (i = at + width + 1; i < end; i++)
	{
		if (r->src[i] != kind || !closer_at(r, i, end, kind, width) || g_ascii_isspace(r->src[i - 1]))
			continue;
		if ((kind != '*' || r->org) && word_after(r, i + width, end))
			continue;
		if (literal)
			put_source(r, at + 1, i, combine(base, AI_STYLE_CODE));
		else
			inline_render(r, at + width, i, combine(base, tag), depth + 1);
		return i + width;
	}
	failed[(guchar)kind & 127] |= (guint8)(1 << width);
	return 0;
}

static guint
code_run(Renderer *r, guint at, guint end, AiStyleTag base, guint32 *failed)
{
	guint width = 1;
	guint from;
	guint i;

	while (at + width < end && r->src[at + width] == '`')
		width++;
	if (width >= 32 || (*failed & (1u << width)) != 0)
		return 0;
	from = at + width;
	for (i = from; i < end; i++)
	{
		guint run = 0;
		guint to = i;

		if (r->src[i] != '`')
			continue;
		while (i + run < end && r->src[i + run] == '`')
			run++;
		if (run != width)
		{
			i += run - 1;
			continue;
		}
		if (to - from > 2 && r->src[from] == ' ' && r->src[to - 1] == ' ')
		{
			from++;
			to--;
		}
		/* A bar in a table has to be written with a backslash, in code
		 * too, where it is not otherwise an escape. */
		while (r->cell && from < to)
		{
			const gchar *bar = g_strstr_len(r->src + from, (gssize)(to - from), "\\|");

			if (bar == NULL)
				break;
			put_source(r, from, (guint)(bar - r->src), combine(base, AI_STYLE_CODE));
			from = (guint)(bar - r->src) + 1;
			put_source(r, from, from + 1, combine(base, AI_STYLE_CODE));
			from++;
		}
		put_source(r, from, to, combine(base, AI_STYLE_CODE));
		return i + run;
	}
	*failed |= 1u << width;
	return 0;
}

static guint
inline_special(Renderer *r, guint start, guint at, guint end, AiStyleTag base, guint depth,
               guint8 *failed, guint32 *ticks)
{
	gchar c = r->src[at];

	switch (c)
	{
		case '\\':
			if (at + 1 >= end)
				return 0;
			if (r->src[at + 1] == '(' || r->src[at + 1] == '[')
			{
				guint next = inline_formula(r, at, end, base);

				if (next > 0)
					return next;
			}
			if (!g_ascii_ispunct(r->src[at + 1]) || (r->org && r->src[at + 1] != '\\'))
				return 0;
			put_source(r, at + 1, at + 2, base);
			return at + 2;
		case '`':
			return code_run(r, at, end, base, ticks);
		case '$':
			return inline_formula(r, at, end, base);
		case '&':
			return entity(r, at, end, base);
		case 'h':
		case 'f':
			return base == AI_STYLE_LINK ? 0 : bare_address(r, start, at, end);
		case '<':
		{
			const gchar *close = memchr(r->src + at, '>', MIN(end - at, 2048));
			guint stop;

			if (close == NULL || base == AI_STYLE_LINK || at + 1 >= end || strchr("hf", r->src[at + 1]) == NULL)
				return 0;
			stop = bare_address(r, at + 1, at + 1, (guint)(close - r->src));
			return stop == (guint)(close - r->src) ? stop + 1 : 0;
		}
		case '!':
			if (r->org || at + 1 >= end || r->src[at + 1] != '[')
				return 0;
			return markdown_link(r, at, end, base, depth);
		case '[':
			if (base == AI_STYLE_LINK)
				return 0;
			return r->org ? org_link(r, at, end, base, depth) : markdown_link(r, at, end, base, depth);
		case '=':
		case '+':
		case '/':
			return r->org ? marked_run(r, start, at, end, base, depth, failed) : 0;
		case '*':
		case '_':
		case '~':
			return marked_run(r, start, at, end, base, depth, failed);
		default:
			return 0;
	}
}

static void
inline_render(Renderer *r, guint start, guint end, AiStyleTag base, guint depth)
{
	guint8 failed[128];
	guint32 ticks = 0;
	guint plain = start;
	guint quiet = start;      /* no bracket before this closes */
	guint at = start;

	if (depth >= MAX_INLINE_DEPTH)
	{
		put_source(r, start, end, base);
		return;
	}
	memset(failed, 0, sizeof(failed));
	while (at < end)
	{
		guint mark;
		guint next;

		if (strchr("\\`*_~[!<$&hf=+/", r->src[at]) == NULL)
		{
			at++;
			continue;
		}
		if (r->src[at] == '[')
		{
			if (at < quiet)
			{
				at++;
				continue;
			}
			if (memchr(r->src + at, ']', MIN(end - at, MAX_LABEL)) == NULL)
			{
				quiet = at + MAX_LABEL / 2;
				at++;
				continue;
			}
		}
		/* The plain text goes first, and comes off again when this turns
		 * out to be more of it. */
		mark = at;
		if (plain < at)
			put_source(r, plain, at, base);
		plain = at;
		next = inline_special(r, start, at, end, base, depth, failed, &ticks);
		if (next > at)
		{
			at = next;
			plain = next;
			continue;
		}
		/* Step over a whole run of the same mark: no part of it opens
		 * anything that all of it did not. */
		at++;
		while (at < end && r->src[at] == r->src[mark] && strchr("*_~`", r->src[at]) != NULL)
			at++;
	}
	put_source(r, plain, end, base);
}

/* ================================================================
 * Lines
 * ================================================================ */

static void
start_line(Renderer *r)
{
	if (r->any)
		ai_rendered_text_append(r->out, "\n", AI_STYLE_DEFAULT);
	r->any = TRUE;
}

/* What is in front of every line of a block: its quotations and indent. */
static AiRenderedText *
block_prefix(Renderer *r, guint quote_depth, guint indent)
{
	AiRenderedText *prefix;
	guint i;

	if (r->bare || (quote_depth == 0 && indent == 0))
		return NULL;
	prefix = ai_rendered_text_new();
	for (i = 0; i < quote_depth; i++)
		ai_rendered_text_append(prefix, "│ ", AI_STYLE_DIM);
	for (i = 0; i < indent; i++)
		ai_rendered_text_append(prefix, " ", AI_STYLE_DEFAULT);
	return prefix;
}

static void
put_prefix(Renderer *r, AiRenderedText *prefix)
{
	if (prefix != NULL)
		ai_rendered_text_append_rendered(r->out, prefix);
}

/* Lines laid out elsewhere, each behind the prefix; then, with @func, the
 * right to lay them out again. */
static void
put_laid_out(Renderer *r, AiRenderedText *laid, AiRenderedText *prefix,
             AiLayoutFunc func, gpointer data, GDestroyNotify destroy)
{
	const gchar *text = ai_rendered_text_get_text(laid);
	guint length = ai_rendered_text_get_length(laid);
	guint from = 0;
	guint at;

	start_line(r);
	at = ai_rendered_text_get_length(r->out);
	while (from <= length)
	{
		const gchar *newline = strchr(text + from, '\n');
		guint to = newline != NULL ? (guint)(newline - text) : length;

		if (from > 0)
			start_line(r);
		put_prefix(r, prefix);
		ai_rendered_text_append_range_internal(r->out, laid, from, to);
		if (newline == NULL)
			break;
		from = to + 1;
	}
	if (func != NULL)
		ai_rendered_text_add_region_internal(r->out, at, 0, prefix, func, data, destroy);
}

/* ================================================================
 * Tables
 * ================================================================ */

typedef struct
{
	guint            n_rows;
	guint            n_columns;
	guint            n_header_rows;
	AiRenderedText **cells;
	guint8          *align;
	guint           *widths;
	guint           *rules;
	guint            n_rules;
} Table;

static void
table_free(gpointer data)
{
	Table *table = data;
	gsize i;

	for (i = 0; i < (gsize)table->n_rows * table->n_columns; i++)
		ai_rendered_text_unref(table->cells[i]);
	g_free(table->cells);
	g_free(table->align);
	g_free(table->widths);
	g_free(table->rules);
	g_free(table);
}

static guint
widest_line(AiRenderedText *text)
{
	const gchar *p = ai_rendered_text_get_text(text);
	guint widest = 0;
	guint column = 0;

	for (; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (*p == '\n')
			column = 0;
		else
			column += ai_style_char_width(g_utf8_get_char(p));
		widest = MAX(widest, column);
	}
	return widest;
}

/* One cell, `<br>` being a line break and nothing else being one. */
static AiRenderedText *
render_cell(Renderer *outer, guint start, guint len, gboolean header)
{
	Renderer r = *outer;
	AiStyleTag base = header ? AI_STYLE_STRONG : AI_STYLE_GRID;
	guint end = start + len;
	guint at = start;

	r.out = ai_rendered_text_new();
	r.cell = TRUE;
	while (at < end)
	{
		const gchar *open = g_strstr_len(r.src + at, (gssize)(end - at), "<");
		guint stop = end;
		guint next = end;

		while (open != NULL)
		{
			const gchar *close = memchr(open, '>', MIN((gsize)(r.src + end - open), 6));

			if (close != NULL && g_ascii_strncasecmp(open, "<br", 3) == 0 &&
			    (open[3] == '>' || open[3] == '/' || open[3] == ' '))
			{
				stop = (guint)(open - r.src);
				next = (guint)(close - r.src) + 1;
				break;
			}
			open = g_strstr_len(open + 1, (gssize)(r.src + end - open - 1), "<");
		}
		inline_render(&r, at, stop, base, 0);
		if (next < end || stop < end)
			ai_rendered_text_append(r.out, "\n", AI_STYLE_DEFAULT);
		at = next;
	}
	return r.out;
}

static Table *
table_new(Renderer *r, AiMarkupBlock *block)
{
	Table *table = g_new0(Table, 1);
	guint row;
	guint column;

	table->n_rows = ai_markup_block_get_n_rows(block);
	table->n_columns = MAX(block->n_columns, 1);
	table->n_header_rows = block->n_header_rows;
	table->cells = g_new0(AiRenderedText *, (gsize)table->n_rows * table->n_columns + 1);
	table->align = g_new0(guint8, table->n_columns);
	table->widths = g_new0(guint, table->n_columns);
	table->n_rules = block->rules->len;
	table->rules = g_new0(guint, table->n_rules + 1);
	if (table->n_rules > 0)
		memcpy(table->rules, block->rules->data, sizeof(guint) * table->n_rules);
	for (column = 0; column < table->n_columns; column++)
		table->align[column] = (guint8)ai_markup_block_get_align(block, column);
	for (row = 0; row < table->n_rows; row++)
		for (column = 0; column < table->n_columns; column++)
		{
			guint start = 0;
			guint len = 0;
			AiRenderedText *cell;

			ai_markup_block_get_cell_range(block, row, column, &start, &len);
			cell = render_cell(r, start, len, row < table->n_header_rows);
			table->cells[(gsize)row * table->n_columns + column] = cell;
			table->widths[column] = MAX(table->widths[column], widest_line(cell));
		}
	for (column = 0; column < table->n_columns; column++)
		table->widths[column] = MAX(table->widths[column], 1);
	return table;
}

static void
put_spaces(AiRenderedText *out, guint count)
{
	static const gchar SPACES[] = "                                ";

	while (count > 0)
	{
		guint n = MIN(count, (guint)sizeof(SPACES) - 1);

		ai_rendered_text_append_len_internal(out, SPACES, n, AI_STYLE_GRID);
		count -= n;
	}
}

static void
table_rule(Table *table, AiRenderedText *out, const guint *widths)
{
	guint column;
	guint i;

	for (column = 0; column < table->n_columns; column++)
	{
		if (column > 0)
			ai_rendered_text_append(out, "┼", AI_STYLE_RULE);
		for (i = 0; i < widths[column] + 2; i++)
			ai_rendered_text_append(out, "─", AI_STYLE_RULE);
	}
}

/* Line @index of @text, or nothing when it has no such line. */
static gboolean
line_of(AiRenderedText *text, guint *at, guint *out_from, guint *out_to)
{
	const gchar *source = ai_rendered_text_get_text(text);
	const gchar *newline;

	if (*at > ai_rendered_text_get_length(text))
		return FALSE;
	newline = strchr(source + *at, '\n');
	*out_from = *at;
	*out_to = newline != NULL ? (guint)(newline - source) : ai_rendered_text_get_length(text);
	*at = *out_to + 1;
	return TRUE;
}

static void
table_row(Table *table, AiRenderedText *out, guint row, const guint *widths)
{
	g_autofree AiRenderedText **wrapped = g_new0(AiRenderedText *, table->n_columns);
	g_autofree guint *at = g_new0(guint, table->n_columns);
	guint column;
	guint line;
	gboolean more = TRUE;

	for (column = 0; column < table->n_columns; column++)
		wrapped[column] = ai_rendered_text_wrap(
			table->cells[(gsize)row * table->n_columns + column], widths[column]);
	for (line = 0; more; line++)
	{
		guint owed = 0;     /* spaces not written until something follows */

		more = FALSE;
		if (line > 0)
			ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		for (column = 0; column < table->n_columns; column++)
		{
			guint from = 0;
			guint to = 0;
			guint room;
			guint used = 0;
			guint before;
			g_autofree gchar *piece = NULL;

			if (column > 0)
			{
				put_spaces(out, owed);
				ai_rendered_text_append(out, "│", AI_STYLE_RULE);
				owed = 0;
			}
			if (line_of(wrapped[column], &at[column], &from, &to))
			{
				piece = g_strndup(ai_rendered_text_get_text(wrapped[column]) + from, to - from);
				used = ai_style_text_width(piece);
				if (at[column] <= ai_rendered_text_get_length(wrapped[column]))
					more = TRUE;
			}
			room = widths[column] > used ? widths[column] - used : 0;
			before = table->align[column] == AI_MARKUP_ALIGN_RIGHT ? room
				: table->align[column] == AI_MARKUP_ALIGN_CENTER ? room / 2 : 0;
			if (used == 0)
			{
				owed = widths[column] + 2;
				continue;
			}
			put_spaces(out, before + 1);
			ai_rendered_text_append_range_internal(out, wrapped[column], from, to);
			owed = room - before + 1;
		}
	}
	for (column = 0; column < table->n_columns; column++)
		ai_rendered_text_unref(wrapped[column]);
}

/* Too narrow for columns: each row as "header: value" lines. */
static AiRenderedText *
table_records(Table *table, guint width)
{
	g_autoptr(AiRenderedText) out = ai_rendered_text_new();
	guint first = table->n_header_rows < table->n_rows ? table->n_header_rows : 0;
	guint row;
	guint column;
	guint i;

	for (row = first; row < table->n_rows; row++)
	{
		if (row > first)
		{
			ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
			for (i = 0; i < width; i++)
				ai_rendered_text_append(out, "─", AI_STYLE_RULE);
			ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		}
		for (column = 0; column < table->n_columns; column++)
		{
			AiRenderedText *cell = table->cells[(gsize)row * table->n_columns + column];

			if (column > 0)
				ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
			if (first > 0)
			{
				AiRenderedText *name = table->cells[(gsize)(first - 1) * table->n_columns + column];

				if (ai_rendered_text_get_length(name) > 0)
				{
					ai_rendered_text_append_rendered(out, name);
					ai_rendered_text_append(out, ": ", AI_STYLE_STRONG);
				}
			}
			ai_rendered_text_append_rendered(out, cell);
		}
	}
	return ai_rendered_text_wrap(out, width);
}

/*
 * Draw the table in @width columns, or as wide as it is. Columns that are
 * too wide give way first: the widest ones come down to one common width,
 * and a narrow column of numbers beside them stays whole.
 */
static AiRenderedText *
table_layout(gpointer data, guint width)
{
	Table *table = data;
	g_autofree guint *widths = g_new(guint, table->n_columns);
	AiRenderedText *out;
	guint frame = table->n_columns * 3 - 1;
	guint total = frame;
	guint column;
	guint row;
	guint rule = 0;

	memcpy(widths, table->widths, sizeof(guint) * table->n_columns);
	for (column = 0; column < table->n_columns; column++)
		total = MIN(total, G_MAXUINT / 2) + MIN(widths[column], G_MAXUINT / 4);
	if (width > 0 && total > width)
	{
		guint room;
		guint low = 0;
		guint high;
		guint spent = 0;

		if (width < frame + table->n_columns * 4)
			return table_records(table, width);
		room = width - frame;
		high = room;
		/* The largest limit the columns fit under. */
		while (low < high)
		{
			guint middle = low + (high - low + 1) / 2;
			guint sum = 0;

			for (column = 0; column < table->n_columns; column++)
				sum += MIN(table->widths[column], middle);
			if (sum <= room)
				low = middle;
			else
				high = middle - 1;
		}
		for (column = 0; column < table->n_columns; column++)
		{
			widths[column] = MIN(table->widths[column], low);
			spent += widths[column];
		}
		for (column = 0; column < table->n_columns && spent < room; column++)
			if (widths[column] < table->widths[column])
			{
				widths[column]++;
				spent++;
			}
	}
	out = ai_rendered_text_new();
	for (row = 0; row < table->n_rows; row++)
	{
		if (row > 0)
			ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		if (rule < table->n_rules && table->rules[rule] == row)
		{
			table_rule(table, out, widths);
			ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
			rule++;
		}
		table_row(table, out, row, widths);
	}
	/* The header's rule, when nothing is under it yet. */
	if (rule < table->n_rules)
	{
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
		table_rule(table, out, widths);
	}
	return out;
}

/* ================================================================
 * Code, formulas, diagrams, rules
 * ================================================================ */

static gint
compare_tokens(gconstpointer a, gconstpointer b)
{
	const AiMarkupToken *left = a;
	const AiMarkupToken *right = b;

	return left->start < right->start ? -1 : left->start > right->start;
}

/* The code with a language server's colours, or NULL when it has none for
 * this block.  What the server does not name keeps the lexer's colour:
 * clangd, for one, says nothing about keywords and strings. */
static AiRenderedText *
colour_tokens(Renderer *r, AiMarkupBlock *block)
{
	g_autoptr(AiRenderedText) plain = NULL;
	g_autofree gchar *body = NULL;
	AiRenderedText *out;
	guint from = block->content.start;
	guint to = from + block->content.len;
	guint low = 0;
	guint high;
	guint row = 0;          /* where the line begins in @plain */
	guint i;

	if (r->tokens == NULL || r->tokens->len == 0)
		return NULL;
	high = r->tokens->len;
	while (low < high)
	{
		guint middle = low + (high - low) / 2;
		AiMarkupToken *token = &g_array_index(r->tokens, AiMarkupToken, middle);

		if (token->start + token->length <= from)
			low = middle + 1;
		else
			high = middle;
	}
	if (low >= r->tokens->len || g_array_index(r->tokens, AiMarkupToken, low).start >= to)
		return NULL;
	body = ai_markup_block_dup_content(block);
	plain = ai_rendered_text_new();
	ai_markup_emit_code_internal(plain, body, strlen(body), block->language);
	out = ai_rendered_text_new();
	for (i = 0; i < block->lines->len; i++)
	{
		AiMarkupRange *line = &g_array_index(block->lines, AiMarkupRange, i);
		guint at = line->start;
		guint end = line->start + line->len;

		if (i > 0)
			ai_rendered_text_append(out, "\n", AI_STYLE_CODE);
		while (at < end)
		{
			AiMarkupToken *token = low < r->tokens->len ? &g_array_index(r->tokens, AiMarkupToken, low) : NULL;
			guint stop;

			if (token != NULL && token->start + token->length <= at)
			{
				low++;
				continue;
			}
			if (token == NULL || token->start >= end)
				stop = end;
			else
				stop = token->start > at ? token->start : MIN(end, token->start + token->length);
			/* A server counts in its own way; never cut a character. */
			while (stop < end && ((guchar)r->src[stop] & 0xc0) == 0x80)
				stop++;
			if (token != NULL && token->start <= at)
				ai_rendered_text_append_len_internal(out, r->src + at, stop - at, token->tag);
			else
				ai_rendered_text_append_range_internal(out, plain,
					row + at - line->start, row + stop - line->start);
			at = stop;
		}
		row += line->len + 1;
	}
	return out;
}

static void
put_code(Renderer *r, AiMarkupBlock *block, AiRenderedText *prefix)
{
	g_autoptr(AiRenderedText) coloured = NULL;
	guint at = 0;
	guint i;

	if (block->lines->len == 0)
		return;
	coloured = colour_tokens(r, block);
	if (coloured == NULL)
	{
		g_autofree gchar *body = ai_markup_block_dup_content(block);

		coloured = ai_rendered_text_new();
		ai_markup_emit_code_internal(coloured, body, strlen(body), block->language);
	}
	for (i = 0; i < block->lines->len; i++)
	{
		AiMarkupRange *line = &g_array_index(block->lines, AiMarkupRange, i);
		guint begin;
		guint text;

		start_line(r);
		begin = ai_rendered_text_get_length(r->out);
		put_prefix(r, prefix);
		text = ai_rendered_text_get_length(r->out);
		ai_rendered_text_append_range_internal(r->out, coloured, at, at + line->len);
		ai_rendered_text_add_source_internal(r->out, text, line->len, line->start, line->len);
		if (prefix != NULL)
			ai_rendered_text_add_region_internal(r->out, begin, text - begin, prefix, NULL, NULL, NULL);
		at += line->len + 1;
	}
}

static AiRenderedText *
diagram_layout(gpointer data, guint width)
{
	const gchar *source = data;
	AiRenderedText *drawn = ai_markup_mermaid_render(source, width);

	if (drawn == NULL)
	{
		g_autoptr(AiRenderedText) code = ai_rendered_text_new();

		ai_rendered_text_append(code, source, AI_STYLE_CODE);
		drawn = ai_rendered_text_wrap(code, width);
	}
	return drawn;
}

static AiRenderedText *
rule_layout(gpointer data, guint width)
{
	AiRenderedText *out = ai_rendered_text_new();
	guint i;

	(void)data;
	for (i = 0; i < width; i++)
		ai_rendered_text_append(out, "─", AI_STYLE_RULE);
	return out;
}

/* ================================================================
 * Blocks
 * ================================================================ */

/* Org's TODO and DONE in front of a heading. */
static guint
put_keyword(Renderer *r, guint start, guint end)
{
	static const struct
	{
		const gchar *word;
		AiStyleTag   tag;
	} WORDS[] = {
		{ "TODO ", AI_STYLE_TODO_ACTIVE }, { "NEXT ", AI_STYLE_TODO_ACTIVE },
		{ "WAITING ", AI_STYLE_TODO_PENDING }, { "DONE ", AI_STYLE_TODO_DONE },
		{ "CANCELLED ", AI_STYLE_TODO_DONE }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(WORDS); i++)
	{
		guint length = (guint)strlen(WORDS[i].word);

		if (end - start > length && strncmp(r->src + start, WORDS[i].word, length) == 0)
		{
			put_source(r, start, start + length, WORDS[i].tag);
			return start + length;
		}
	}
	return start;
}

static void
put_marker(Renderer *r, AiMarkupBlock *block)
{
	static const gchar * const BULLETS[] = { "• ", "◦ ", "▪ " };
	guint from = block->range.start;

	if (block->kind == AI_MARKUP_FOOTNOTE)
	{
		ai_rendered_text_append_printf(r->out, AI_STYLE_DIM, "[%s] ", block->target);
		return;
	}
	if (block->ordered)
		put_source(r, from, from + block->marker, AI_STYLE_DIM);
	else if (block->check == AI_MARKUP_CHECK_NONE)
		ai_rendered_text_append(r->out, BULLETS[(MAX(block->level, 1) - 1) % G_N_ELEMENTS(BULLETS)], AI_STYLE_DIM);
	if (block->check == AI_MARKUP_CHECK_OPEN)
		ai_rendered_text_append(r->out, "☐ ", AI_STYLE_TODO_PENDING);
	else if (block->check == AI_MARKUP_CHECK_PARTIAL)
		ai_rendered_text_append(r->out, "◪ ", AI_STYLE_TODO_ACTIVE);
	else if (block->check == AI_MARKUP_CHECK_DONE)
		ai_rendered_text_append(r->out, "☑ ", AI_STYLE_TODO_DONE);
}

static guint
width_from(AiRenderedText *text, guint from)
{
	return ai_style_text_width(ai_rendered_text_get_text(text) + from);
}

/* Lines of prose: a paragraph, a heading, an item, a footnote. */
static void
put_prose(Renderer *r, AiMarkupBlock *block, AiRenderedText *prefix, AiStyleTag base)
{
	gboolean marked = block->kind == AI_MARKUP_LIST_ITEM || block->kind == AI_MARKUP_FOOTNOTE;
	g_autoptr(AiRenderedText) hang = NULL;
	guint i;

	for (i = 0; i < block->lines->len; i++)
	{
		AiMarkupRange *line = &g_array_index(block->lines, AiMarkupRange, i);
		guint start = line->start;
		guint end = line->start + line->len;
		guint begin;
		guint lead;

		start_line(r);
		begin = ai_rendered_text_get_length(r->out);
		put_prefix(r, i > 0 && hang != NULL ? hang : prefix);
		if (i == 0 && marked)
		{
			guint mark = ai_rendered_text_get_length(r->out);
			guint columns;

			put_marker(r, block);
			columns = width_from(r->out, mark);
			hang = ai_rendered_text_new();
			if (prefix != NULL)
				ai_rendered_text_append_rendered(hang, prefix);
			while (columns-- > 0)
				ai_rendered_text_append(hang, " ", AI_STYLE_DEFAULT);
		}
		lead = ai_rendered_text_get_length(r->out) - begin;
		if (block->kind == AI_MARKUP_META)
			put_source(r, start, end, AI_STYLE_DIM);
		else
		{
			/* `> [!NOTE]` */
			if (i == 0 && block->quote_depth > 0 && line->len > 4 && strncmp(r->src + start, "[!", 2) == 0 &&
			    memchr(r->src + start, ']', line->len) != NULL)
			{
				guint close = (guint)((const gchar *)memchr(r->src + start, ']', line->len) - r->src);

				put_source(r, start + 2, close, AI_STYLE_STRONG);
				start = close + 1;
			}
			if (i == 0 && r->org && block->kind == AI_MARKUP_HEADING)
				start = put_keyword(r, start, end);
			/* `- term :: what it is` */
			if (i == 0 && r->org && block->kind == AI_MARKUP_LIST_ITEM)
			{
				const gchar *split = g_strstr_len(r->src + start, (gssize)line->len, " :: ");

				if (split != NULL)
				{
					inline_render(r, start, (guint)(split - r->src), AI_STYLE_STRONG, 0);
					start = (guint)(split - r->src) + 4;
					ai_rendered_text_append(r->out, ": ", AI_STYLE_DEFAULT);
				}
			}
			inline_render(r, start, end, base, 0);
		}
		if (lead > 0)
			ai_rendered_text_add_region_internal(r->out, begin, lead, hang != NULL ? hang : prefix, NULL, NULL, NULL);
	}
}

static void
put_block(Renderer *r, AiMarkupBlock *block)
{
	g_autoptr(AiRenderedText) prefix = block_prefix(r, block->quote_depth, block->indent);

	switch (block->kind)
	{
		case AI_MARKUP_HEADING:
			put_prose(r, block, prefix, block->level <= 2 ? AI_STYLE_HEADING : AI_STYLE_SUBHEADING);
			break;
		case AI_MARKUP_TABLE:
		{
			Table *table = table_new(r, block);
			g_autoptr(AiRenderedText) laid = table_layout(table, 0);

			put_laid_out(r, laid, prefix, table_layout, table, table_free);
			break;
		}
		case AI_MARKUP_MATH:
		{
			g_autofree gchar *source = ai_markup_block_dup_content(block);
			g_autofree gchar *text = ai_markup_math_to_text(source);
			guint begin;
			guint i;

			if (text == NULL)
			{
				put_code(r, block, prefix);
				break;
			}
			/* One run for the whole formula: no part of the text is any
			 * one part of the source. */
			{
				g_auto(GStrv) rows = g_strsplit(text, "\n", -1);
				g_autoptr(AiRenderedText) hang = prefix != NULL ? NULL : ai_rendered_text_new();

				if (hang != NULL)
					ai_rendered_text_append(hang, "  ", AI_STYLE_DEFAULT);
				for (i = 0; rows[i] != NULL; i++)
				{
					guint lead;

					start_line(r);
					begin = ai_rendered_text_get_length(r->out);
					put_prefix(r, prefix != NULL ? prefix : hang);
					lead = ai_rendered_text_get_length(r->out) - begin;
					put_text(r, rows[i], block->content.start, block->content.start + block->content.len, AI_STYLE_MATH);
					ai_rendered_text_add_region_internal(r->out, begin, lead, prefix != NULL ? prefix : hang, NULL, NULL, NULL);
				}
			}
			break;
		}
		case AI_MARKUP_DIAGRAM:
		{
			g_autofree gchar *source = ai_markup_block_dup_content(block);
			g_autoptr(AiRenderedText) drawn = NULL;

			if (r->diagrams < MAX_DIAGRAMS)
				drawn = ai_markup_mermaid_render(source, 0);
			if (drawn == NULL)
			{
				put_code(r, block, prefix);
				break;
			}
			r->diagrams++;
			ai_rendered_text_add_source_internal(drawn, 0, ai_rendered_text_get_length(drawn),
			                                     block->content.start, block->content.len);
			put_laid_out(r, drawn, prefix, diagram_layout, g_steal_pointer(&source), g_free);
			break;
		}
		case AI_MARKUP_RULE:
		{
			g_autoptr(AiRenderedText) line = rule_layout(NULL, RULE_WIDTH);

			put_laid_out(r, line, prefix, rule_layout, NULL, NULL);
			break;
		}
		case AI_MARKUP_IMAGE:
		{
			guint start;

			start_line(r);
			put_prefix(r, prefix);
			ai_rendered_text_append(r->out, "image: ", AI_STYLE_DIM);
			start = ai_rendered_text_get_length(r->out);
			if (block->content.len > 0)
				put_source(r, block->content.start, block->content.start + block->content.len, AI_STYLE_LINK);
			else
				put_text(r, block->target, block->range.start, block->range.start + block->range.len, AI_STYLE_LINK);
			ai_rendered_text_add_link_internal(r->out, start, ai_rendered_text_get_length(r->out) - start, block->target);
			break;
		}
		case AI_MARKUP_CODE:
			put_code(r, block, prefix);
			break;
		case AI_MARKUP_PARAGRAPH:
		case AI_MARKUP_LIST_ITEM:
		case AI_MARKUP_FOOTNOTE:
		case AI_MARKUP_META:
		default:
			put_prose(r, block, prefix, AI_STYLE_DEFAULT);
			break;
	}
}

static void
renderer_init(Renderer *r, AiMarkupDoc *doc, AiRenderedText *out)
{
	memset(r, 0, sizeof(*r));
	r->doc = doc;
	r->src = doc->source;
	r->org = doc->org;
	r->out = out;
}

/* In the order of the text, which a server need not keep. */
static GArray *
sort_tokens(GArray *tokens)
{
	GArray *sorted;

	if (tokens == NULL || tokens->len == 0)
		return NULL;
	sorted = g_array_sized_new(FALSE, FALSE, sizeof(AiMarkupToken), tokens->len);
	g_array_append_vals(sorted, tokens->data, tokens->len);
	g_array_sort(sorted, compare_tokens);
	return sorted;
}

AiRenderedText *
ai_markup_render_doc_internal(AiMarkupDoc *doc, GArray *tokens)
{
	g_autoptr(GArray) sorted = sort_tokens(tokens);
	AiRenderedText *out = ai_rendered_text_new();
	gsize length = strlen(doc->source);
	Renderer r;
	guint i;

	renderer_init(&r, doc, out);
	r.tokens = sorted;
	for (i = 0; i < doc->rows->len; i++)
	{
		AiMarkupBlock *block = g_ptr_array_index(doc->rows, i);

		if (block != NULL)
			put_block(&r, block);
		else
		{
			guint depth = g_array_index(doc->row_quotes, guint, i);

			start_line(&r);
			while (depth-- > 0)
				ai_rendered_text_append(out, depth > 0 ? "│ " : "│", AI_STYLE_DIM);
		}
	}
	if (r.any && length > 0 && doc->source[length - 1] == '\n')
		ai_rendered_text_append(out, "\n", AI_STYLE_DEFAULT);
	return out;
}

/* ================================================================
 * For the block that holds the text
 * ================================================================ */

AiRenderedText *
ai_markup_render(const gchar *text, GArray *tokens)
{
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(text);

	return ai_markup_render_doc_internal(doc, tokens);
}

void
ai_markup_fence_free(gpointer data)
{
	AiMarkupFence *fence = data;

	g_free(fence->language);
}

/*
 * The code blocks a language server can be asked about: those whose source
 * is one piece. In a quotation every line has a mark in front.
 */
GArray *
ai_markup_fences(const gchar *text)
{
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(text);
	GArray *fences = g_array_new(FALSE, TRUE, sizeof(AiMarkupFence));
	guint i;

	g_array_set_clear_func(fences, ai_markup_fence_free);
	for (i = 0; i < doc->blocks->len; i++)
	{
		AiMarkupBlock *block = g_ptr_array_index(doc->blocks, i);
		AiMarkupFence fence;

		if (block->kind != AI_MARKUP_CODE || block->quote_depth > 0)
			continue;
		fence.body = block->content.start;
		fence.length = block->content.len;
		fence.language = g_strdup(block->language != NULL ? block->language : "");
		g_array_append_val(fences, fence);
	}
	return fences;
}

/* ================================================================
 * For a frontend that has widgets
 * ================================================================ */

/**
 * ai_markup_doc_render:
 * @self: an #AiMarkupDoc
 * @width: the columns to fit, or 0 for none
 *
 * The whole document as text, the way a text block of a transcript is.
 *
 * Returns: (transfer full): the rendering
 */
AiRenderedText *
ai_markup_doc_render(
	AiMarkupDoc *self,
	guint        width
){
	g_autoptr(AiRenderedText) raw = NULL;

	g_return_val_if_fail(self != NULL, NULL);

	raw = ai_markup_render_doc_internal(self, NULL);
	return ai_rendered_text_wrap(raw, width);
}

AiRenderedText *
ai_markup_doc_render_block_internal(AiMarkupDoc *self, guint index_, guint width, GArray *tokens)
{
	g_autoptr(AiRenderedText) raw = NULL;
	g_autoptr(GArray) sorted = NULL;
	Renderer r;

	if (index_ >= self->blocks->len)
		return NULL;
	raw = ai_rendered_text_new();
	sorted = sort_tokens(tokens);
	renderer_init(&r, self, raw);
	r.bare = TRUE;
	r.tokens = sorted;
	put_block(&r, g_ptr_array_index(self->blocks, index_));
	return ai_rendered_text_wrap(raw, width);
}

/**
 * ai_markup_doc_render_block:
 * @self: an #AiMarkupDoc
 * @index_: which block
 * @width: the columns to fit, or 0 for none
 *
 * One block by itself, without the bars of a quotation or its indent, for
 * a frontend that puts blocks into widgets and draws those as margins.
 *
 * Returns: (transfer full) (nullable): the rendering, or %NULL past the end
 */
AiRenderedText *
ai_markup_doc_render_block(
	AiMarkupDoc *self,
	guint        index_,
	guint        width
){
	g_return_val_if_fail(self != NULL, NULL);
	return ai_markup_doc_render_block_internal(self, index_, width, NULL);
}

/**
 * ai_markup_doc_render_cell:
 * @self: an #AiMarkupDoc
 * @index_: which block
 * @row: a row of that table
 * @column: a column
 *
 * One cell of a table with its inline markup drawn, for a real table
 * widget. A `<br>` is a line break.
 *
 * Returns: (transfer full) (nullable): the cell, empty when the row is
 *   short, or %NULL when the block is not a table with such a row
 */
AiRenderedText *
ai_markup_doc_render_cell(
	AiMarkupDoc *self,
	guint        index_,
	guint        row,
	guint        column
){
	AiMarkupBlock *block;
	Renderer r;
	guint start = 0;
	guint len = 0;

	g_return_val_if_fail(self != NULL, NULL);

	block = ai_markup_doc_get_block(self, index_);
	if (block == NULL || row >= ai_markup_block_get_n_rows(block) || column >= block->n_columns)
		return NULL;
	renderer_init(&r, self, NULL);
	ai_markup_block_get_cell_range(block, row, column, &start, &len);
	return render_cell(&r, start, len, row < block->n_header_rows);
}
