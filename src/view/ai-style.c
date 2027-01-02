/*
 * ai-style.c - The rendering contract between the library and a frontend
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "view/ai-style.h"
#include "view/ai-style-private.h"

/* A run of text that goes somewhere. */
typedef struct
{
	guint  start;
	guint  len;
	gchar *target;      /* a GRefString, so wrapping copies no address */
} RenderedLink;

/* Which bytes of the source a run of the rendering was made from. */
typedef struct
{
	guint start;
	guint len;
	guint source_start;
	guint source_len;
} RenderedSource;

/* Whole lines that are not wrapped as prose; see ai-style-private.h. */
typedef struct
{
	guint           start;
	guint           len;
	guint           lead;
	AiRenderedText *prefix;
	AiLayoutFunc    func;
	gpointer        data;
	GDestroyNotify  destroy;
} RenderedRegion;

struct _AiRenderedText
{
    GString *text;
    GArray  *spans;   /* AiStyleSpan, sorted, non-overlapping */
    GArray  *links;   /* RenderedLink, sorted, or NULL */
    GArray  *sources; /* RenderedSource, sorted, or NULL */
    GArray  *regions; /* RenderedRegion, sorted, or NULL */
    gint     ref_count;
};

G_DEFINE_BOXED_TYPE(AiStyleSpan, ai_style_span,
                    ai_style_span_copy, ai_style_span_free)

G_DEFINE_BOXED_TYPE(AiRenderedText, ai_rendered_text,
                    ai_rendered_text_ref, ai_rendered_text_unref)

/*
 * The names a frontend maps to its own notion of appearance.
 *
 * Indexed by AiStyleTag, so the table and the enum must stay in step ---
 * tests/test-view-style.c walks every value and asserts each one is present
 * and distinct, which is what catches a forgotten entry.
 */
static const gchar * const TAG_NAMES[AI_STYLE_N_TAGS] = {
    "default",
    "user-prompt",
    "heading",
    "dim",
    "tool-name",
    "tool-target",
    "tool-pending",
    "tool-ok",
    "tool-failed",
    "added",
    "removed",
    "code",
    "thinking",
    "error",
    "status",
    "link",
    "marker",
    "mention",
    "command",
    "todo-pending",
    "todo-active",
    "todo-done",
	"syntax-keyword",
	"syntax-string",
	"syntax-comment",
	"syntax-number",
	"syntax-type",
	"syntax-function",
	"strong",
	"emphasis",
	"strike",
	"subheading",
	"grid",
	"rule",
	"math",
	"added-word",
	"removed-word"
};

static void
rendered_link_clear(gpointer data)
{
	RenderedLink *link = data;

	g_ref_string_release(link->target);
}

static void
rendered_region_clear(gpointer data)
{
	RenderedRegion *region = data;

	g_clear_pointer(&region->prefix, ai_rendered_text_unref);
	if (region->destroy != NULL)
		region->destroy(region->data);
}

/**
 * ai_style_span_copy:
 * @self: (nullable): an #AiStyleSpan
 *
 * Returns: (transfer full) (nullable): a copy of @self
 */
AiStyleSpan *
ai_style_span_copy(const AiStyleSpan *self)
{
    AiStyleSpan *copy;

    if (self == NULL)
    {
        return NULL;
    }

    copy = g_new0(AiStyleSpan, 1);
    *copy = *self;

    return copy;
}

/**
 * ai_style_span_free:
 * @self: (nullable): an #AiStyleSpan
 *
 * Frees @self. Does nothing if @self is %NULL.
 */
void
ai_style_span_free(AiStyleSpan *self)
{
    g_free(self);
}

/**
 * ai_rendered_text_new:
 *
 * Creates an empty #AiRenderedText, ready to be built up with
 * ai_rendered_text_append().
 *
 * Returns: (transfer full): a new #AiRenderedText
 */
AiRenderedText *
ai_rendered_text_new(void)
{
    AiRenderedText *self;

    self = g_slice_new0(AiRenderedText);
    self->text = g_string_new(NULL);
    self->spans = g_array_new(FALSE, FALSE, sizeof(AiStyleSpan));
    self->ref_count = 1;

    return self;
}

/**
 * ai_rendered_text_ref:
 * @self: (nullable): an #AiRenderedText
 *
 * Returns: (transfer full) (nullable): @self with one more reference
 */
AiRenderedText *
ai_rendered_text_ref(AiRenderedText *self)
{
    if (self == NULL)
    {
        return NULL;
    }

    g_atomic_int_inc(&self->ref_count);

    return self;
}

/**
 * ai_rendered_text_unref:
 * @self: (nullable): an #AiRenderedText
 *
 * Drops a reference, freeing @self when the last one goes.
 */
void
ai_rendered_text_unref(AiRenderedText *self)
{
    if (self == NULL)
    {
        return;
    }

    if (!g_atomic_int_dec_and_test(&self->ref_count))
    {
        return;
    }

    g_string_free(self->text, TRUE);
    g_array_unref(self->spans);
    g_clear_pointer(&self->links, g_array_unref);
    g_clear_pointer(&self->sources, g_array_unref);
    g_clear_pointer(&self->regions, g_array_unref);
    g_slice_free(AiRenderedText, self);
}

/**
 * ai_rendered_text_get_text:
 * @self: an #AiRenderedText
 *
 * Returns: (transfer none): the rendered text, never %NULL
 */
const gchar *
ai_rendered_text_get_text(AiRenderedText *self)
{
    g_return_val_if_fail(self != NULL, "");

    return self->text->str;
}

/**
 * ai_rendered_text_get_length:
 * @self: an #AiRenderedText
 *
 * Returns: the length of the text in bytes
 */
guint
ai_rendered_text_get_length(AiRenderedText *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return (guint)self->text->len;
}

/**
 * ai_rendered_text_get_n_spans:
 * @self: an #AiRenderedText
 *
 * Returns: how many styled runs there are
 */
guint
ai_rendered_text_get_n_spans(AiRenderedText *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->spans->len;
}

/**
 * ai_rendered_text_get_span:
 * @self: an #AiRenderedText
 * @index_: which span, from 0 to ai_rendered_text_get_n_spans()
 * @out_start: (out) (optional): byte offset of the run
 * @out_len: (out) (optional): length of the run in bytes
 * @out_tag: (out) (optional): how it should look
 *
 * Reads one styled run.
 *
 * Out parameters rather than a returned array because a #GArray of a plain
 * struct does not survive GObject Introspection, and this API has to be
 * usable from the bindings an editor would drive it through. The array stays
 * private; this is the whole of the read interface.
 *
 * Spans are sorted by @start, never overlap, and are never empty.
 *
 * Returns: %TRUE if @index_ was in range; the out parameters are untouched
 *   otherwise
 */
gboolean
ai_rendered_text_get_span(
    AiRenderedText *self,
    guint           index_,
    guint          *out_start,
    guint          *out_len,
    AiStyleTag     *out_tag
){
    AiStyleSpan *span;

    g_return_val_if_fail(self != NULL, FALSE);

    if (index_ >= self->spans->len)
    {
        return FALSE;
    }

    span = &g_array_index(self->spans, AiStyleSpan, index_);

    if (out_start != NULL) *out_start = span->start;
    if (out_len != NULL)   *out_len = span->len;
    if (out_tag != NULL)   *out_tag = span->tag;

    return TRUE;
}

/*
 * The first entry of @array that ends after @offset, or its length. Spans,
 * links and source runs all begin with a start and a length, which is the
 * only part read here; all three are sorted and do not overlap.
 */
static guint
first_ending_after(
	GArray *array,
	guint   offset
){
	guint low = 0;
	guint high = array != NULL ? array->len : 0;
	guint size = array != NULL ? g_array_get_element_size(array) : 0;

	while (low < high)
	{
		guint middle = low + (high - low) / 2;
		const guint *entry = (const guint *)(gconstpointer)(array->data + (gsize)middle * size);

		if (entry[0] + entry[1] <= offset)
			low = middle + 1;
		else
			high = middle;
	}
	return low;
}

/**
 * ai_rendered_text_get_tag_at:
 * @self: an #AiRenderedText
 * @offset: a byte offset into the text
 *
 * The tag covering @offset, or %AI_STYLE_DEFAULT where no span does.
 *
 * Convenient for a renderer that walks the text a character at a time
 * instead of a span at a time.
 *
 * Returns: the tag at @offset
 */
AiStyleTag
ai_rendered_text_get_tag_at(
    AiRenderedText *self,
    guint           offset
){
    guint i;

    g_return_val_if_fail(self != NULL, AI_STYLE_DEFAULT);

    i = first_ending_after(self->spans, offset);
    if (i < self->spans->len)
    {
        AiStyleSpan *span = &g_array_index(self->spans, AiStyleSpan, i);

        if (offset >= span->start)
        {
            return span->tag;
        }
    }

    return AI_STYLE_DEFAULT;
}

/**
 * ai_rendered_text_append:
 * @self: an #AiRenderedText
 * @text: (nullable): the text to append
 * @tag: how it should look
 *
 * Appends @text, recording a span for it unless @tag is %AI_STYLE_DEFAULT.
 *
 * Adjacent runs of the same tag are merged, so a builder can append a word
 * at a time without producing a span per word.
 */
void
ai_rendered_text_append(
    AiRenderedText *self,
    const gchar    *text,
    AiStyleTag      tag
){
    g_return_if_fail(self != NULL);

    if (text == NULL)
    {
        return;
    }

    ai_rendered_text_append_len_internal(self, text, strlen(text), tag);
}

/* Record a run, joined to the one before it when they meet and agree. */
static void
add_span(
	AiRenderedText *self,
	guint           start,
	guint           len,
	AiStyleTag      tag
){
	AiStyleSpan span;

	if (tag == AI_STYLE_DEFAULT || len == 0)
		return;
	if (self->spans->len > 0)
	{
		AiStyleSpan *last = &g_array_index(self->spans, AiStyleSpan, self->spans->len - 1);

		if (last->tag == tag && last->start + last->len == start)
		{
			last->len += len;
			return;
		}
	}
	span.start = start;
	span.len = len;
	span.tag = tag;
	g_array_append_val(self->spans, span);
}

/* ai_rendered_text_append() for a slice. */
void
ai_rendered_text_append_len_internal(
	AiRenderedText *self,
	const gchar    *text,
	gsize           length,
	AiStyleTag      tag
){
	guint start = (guint)self->text->len;

	if (length == 0)
		return;
	g_string_append_len(self->text, text, (gssize)length);
	add_span(self, start, (guint)length, tag);
}

/* @target is a GRefString, or NULL to make one from @text. */
static void
add_link(
	AiRenderedText *self,
	guint           start,
	guint           length,
	gchar          *target,
	const gchar    *text
){
	RenderedLink link;

	if (length == 0)
		return;
	if (self->links == NULL)
	{
		self->links = g_array_new(FALSE, FALSE, sizeof(RenderedLink));
		g_array_set_clear_func(self->links, rendered_link_clear);
	}
	link.start = start;
	link.len = length;
	link.target = target != NULL ? g_ref_string_acquire(target) : g_ref_string_new(text);
	g_array_append_val(self->links, link);
}

/* Make the last @length bytes from @start go to @target. */
void
ai_rendered_text_add_link_internal(
	AiRenderedText *self,
	guint           start,
	guint           length,
	const gchar    *target
){
	if (target != NULL && target[0] != '\0')
		add_link(self, start, length, NULL, target);
}

/* Say which source bytes a run came from. Runs are added in order. */
void
ai_rendered_text_add_source_internal(
	AiRenderedText *self,
	guint           start,
	guint           length,
	guint           source_start,
	guint           source_length
){
	RenderedSource run;

	if (length == 0)
		return;
	if (self->sources == NULL)
		self->sources = g_array_new(FALSE, FALSE, sizeof(RenderedSource));
	if (self->sources->len > 0 && length == source_length)
	{
		RenderedSource *last = &g_array_index(self->sources, RenderedSource, self->sources->len - 1);

		/* Text copied byte for byte continues the run before it. */
		if (last->len == last->source_len && last->start + last->len == start &&
		    last->source_start + last->source_len == source_start)
		{
			last->len += length;
			last->source_len += length;
			return;
		}
	}
	run.start = start;
	run.len = length;
	run.source_start = source_start;
	run.source_len = source_length;
	g_array_append_val(self->sources, run);
}

void
ai_rendered_text_add_region_internal(
	AiRenderedText *self,
	guint           start,
	guint           lead,
	AiRenderedText *prefix,
	AiLayoutFunc    func,
	gpointer        data,
	GDestroyNotify  destroy
){
	RenderedRegion region;

	region.start = start;
	region.len = (guint)self->text->len - start;
	region.lead = lead;
	region.prefix = ai_rendered_text_ref(prefix);
	region.func = func;
	region.data = data;
	region.destroy = destroy;
	if (self->regions == NULL)
	{
		self->regions = g_array_new(FALSE, FALSE, sizeof(RenderedRegion));
		g_array_set_clear_func(self->regions, rendered_region_clear);
	}
	g_array_append_val(self->regions, region);
}

/*
 * Append bytes [from, to) of @source with everything recorded about them.
 *
 * A run that straddles either end is clipped rather than dropped, which is
 * what keeps wrapping from losing the styling of a word it had to break.
 * Regions are not copied: whoever calls this has already laid them out.
 */
void
ai_rendered_text_append_range_internal(
	AiRenderedText *self,
	AiRenderedText *source,
	guint           from,
	guint           to
){
	guint base = (guint)self->text->len;
	guint i;

	if (to <= from)
		return;
	g_string_append_len(self->text, source->text->str + from, (gssize)(to - from));
	for (i = first_ending_after(source->spans, from); i < source->spans->len; i++)
	{
		AiStyleSpan *span = &g_array_index(source->spans, AiStyleSpan, i);
		guint start = MAX(span->start, from);
		guint end = MIN(span->start + span->len, to);

		if (span->start >= to)
			break;
		add_span(self, base + start - from, end - start, span->tag);
	}
	for (i = first_ending_after(source->links, from); source->links != NULL && i < source->links->len; i++)
	{
		RenderedLink *link = &g_array_index(source->links, RenderedLink, i);
		guint start = MAX(link->start, from);
		guint end = MIN(link->start + link->len, to);

		if (link->start >= to)
			break;
		add_link(self, base + start - from, end - start, link->target, NULL);
	}
	for (i = first_ending_after(source->sources, from); source->sources != NULL && i < source->sources->len; i++)
	{
		RenderedSource *run = &g_array_index(source->sources, RenderedSource, i);
		guint start = MAX(run->start, from);
		guint end = MIN(run->start + run->len, to);

		if (run->start >= to)
			break;
		if (run->len == run->source_len)
			ai_rendered_text_add_source_internal(self, base + start - from, end - start,
				run->source_start + (start - run->start), end - start);
		else
			ai_rendered_text_add_source_internal(self, base + start - from, end - start,
				run->source_start, run->source_len);
	}
}

/**
 * ai_rendered_text_append_rendered:
 * @self: an #AiRenderedText
 * @other: (transfer none): another one
 *
 * Appends @other with its styles and links. What @other would do when
 * wrapped is not kept; wrap it first when the width is known.
 */
void
ai_rendered_text_append_rendered(
    AiRenderedText *self,
    AiRenderedText *other
){
    g_return_if_fail(self != NULL);
    g_return_if_fail(other != NULL);
    g_return_if_fail(self != other);

    ai_rendered_text_append_range_internal(self, other, 0, (guint)other->text->len);
}

/**
 * ai_rendered_text_get_n_links:
 * @self: an #AiRenderedText
 *
 * Returns: how many runs go somewhere. A link broken over two lines is two
 */
guint
ai_rendered_text_get_n_links(AiRenderedText *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->links != NULL ? self->links->len : 0;
}

/**
 * ai_rendered_text_get_link:
 * @self: an #AiRenderedText
 * @index_: which link
 * @out_start: (out) (optional): byte offset of the run
 * @out_len: (out) (optional): its length in bytes
 * @out_target: (out) (optional) (transfer none): where it goes, as written:
 *   a URL, a path, or `#name` for a footnote
 *
 * Reads one link. The text on screen is the label; this is the address,
 * which the document wrote and the reader should be shown before it is
 * opened.
 *
 * Returns: %TRUE if @index_ was in range
 */
gboolean
ai_rendered_text_get_link(
    AiRenderedText  *self,
    guint            index_,
    guint           *out_start,
    guint           *out_len,
    const gchar    **out_target
){
    RenderedLink *link;

    g_return_val_if_fail(self != NULL, FALSE);

    if (self->links == NULL || index_ >= self->links->len)
    {
        return FALSE;
    }

    link = &g_array_index(self->links, RenderedLink, index_);

    if (out_start != NULL)  *out_start = link->start;
    if (out_len != NULL)    *out_len = link->len;
    if (out_target != NULL) *out_target = link->target;

    return TRUE;
}

/**
 * ai_rendered_text_get_link_at:
 * @self: an #AiRenderedText
 * @offset: a byte offset into the text
 *
 * Returns: (transfer none) (nullable): where the text at @offset goes
 */
const gchar *
ai_rendered_text_get_link_at(
    AiRenderedText *self,
    guint           offset
){
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    i = first_ending_after(self->links, offset);
    if (self->links != NULL && i < self->links->len)
    {
        RenderedLink *link = &g_array_index(self->links, RenderedLink, i);

        if (offset >= link->start)
        {
            return link->target;
        }
    }

    return NULL;
}

/**
 * ai_rendered_text_get_source_range:
 * @self: an #AiRenderedText
 * @start: byte offset of a range in the rendered text
 * @len: its length in bytes
 * @out_start: (out) (optional): byte offset in the source
 * @out_len: (out) (optional): length in the source
 *
 * The part of the block's source that a range of the rendering was made
 * from, for copying or quoting a selection as it was written. Markers the
 * rendering hides are inside the range only when text on both sides of
 * them is.
 *
 * Returns: %FALSE when nothing in the range has a source: borders, bullets,
 *   and every block that is not prose
 */
gboolean
ai_rendered_text_get_source_range(
    AiRenderedText *self,
    guint           start,
    guint           len,
    guint          *out_start,
    guint          *out_len
){
    guint low = G_MAXUINT;
    guint high = 0;
    guint end;
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);

    if (self->sources == NULL || len == 0)
    {
        return FALSE;
    }

    end = len > G_MAXUINT - start ? G_MAXUINT : start + len;

    for (i = first_ending_after(self->sources, start); i < self->sources->len; i++)
    {
        RenderedSource *run = &g_array_index(self->sources, RenderedSource, i);
        guint from = run->source_start;
        guint to = run->source_start + run->source_len;

        if (run->start >= end)
        {
            break;
        }
        if (run->len == run->source_len)
        {
            from += MAX(run->start, start) - run->start;
            to -= (run->start + run->len) - MIN(run->start + run->len, end);
        }
        low = MIN(low, from);
        high = MAX(high, to);
    }

    if (low >= high)
    {
        return FALSE;
    }

    if (out_start != NULL) *out_start = low;
    if (out_len != NULL)   *out_len = high - low;

    return TRUE;
}

/**
 * ai_rendered_text_append_printf:
 * @self: an #AiRenderedText
 * @tag: how the result should look
 * @format: a printf format string
 * @...: arguments for @format
 *
 * Formats and appends, as ai_rendered_text_append() would.
 */
void
ai_rendered_text_append_printf(
    AiRenderedText *self,
    AiStyleTag      tag,
    const gchar    *format,
    ...
){
    g_autofree gchar *formatted = NULL;
    va_list args;

    g_return_if_fail(self != NULL);
    g_return_if_fail(format != NULL);

    va_start(args, format);
    formatted = g_strdup_vprintf(format, args);
    va_end(args);

    ai_rendered_text_append(self, formatted, tag);
}

/**
 * ai_style_text_width:
 * @text: (nullable): UTF-8 text
 *
 * How many terminal columns @text occupies.
 *
 * Columns, not characters: a CJK ideograph is one character and two columns,
 * and a renderer that counted characters would misalign every line
 * containing one. Control characters count as zero.
 *
 * Returns: the width in columns
 */
guint
ai_style_text_width(const gchar *text)
{
    const gchar *p;
    guint width = 0;

    if (text == NULL)
    {
        return 0;
    }

    for (p = text; *p != '\0'; p = g_utf8_next_char(p))
    {
        gunichar c = g_utf8_get_char(p);

        width += ai_style_char_width(c);
    }

    return width;
}

/* More than half the line, or not two columns left for a wide character. */
static gboolean
prefix_crowds(guint hang, guint width)
{
	return hang > 0 && (hang * 2 > width || width - hang < 2);
}

/*
 * Fill bytes [from, to) of @self to @width, appending to @out.
 *
 * @prefix begins every line this starts; @lead bytes at @from are the first
 * line's own prefix and are not a place to break.
 */
static void
wrap_range(
	AiRenderedText *out,
	AiRenderedText *self,
	guint           from,
	guint           to,
	guint           lead,
	AiRenderedText *prefix,
	guint           width
){
	const gchar *text = self->text->str;
	guint line_start = from;
	guint position = from;
	guint last_space = G_MAXUINT;   /* last break opportunity */
	guint column = 0;
	guint hang = prefix != NULL ? ai_style_text_width(prefix->text->str) : 0;
	gboolean seen = FALSE;          /* something other than spaces on this line */

	/* A prefix that leaves no room for words is worse than none. */
	if (prefix_crowds(hang, width))
	{
		prefix = NULL;
		hang = 0;
	}
	while (position < to)
	{
		gunichar c = g_utf8_get_char(text + position);
		guint next = (guint)(g_utf8_next_char(text + position) - text);
		guint cells = ai_style_char_width(c);

		if (c == '\n')
		{
			/* An existing newline ends the line as it stands. */
			ai_rendered_text_append_range_internal(out, self, line_start, position);
			g_string_append_c(out->text, '\n');
			position = next;
			line_start = next;
			last_space = G_MAXUINT;
			column = 0;
			seen = FALSE;
			continue;
		}
		if (column + cells > width && position > line_start)
		{
			/*
			 * Break at the last space when there was one, otherwise here:
			 * a single word longer than the line has to be split somewhere,
			 * and overflowing is worse than breaking.
			 */
			guint break_at = position;
			guint resume = position;
			guint q;

			if (c == ' ' && seen)
				resume = next;
			else if (last_space != G_MAXUINT)
			{
				break_at = last_space;
				resume = last_space + 1;
			}
			ai_rendered_text_append_range_internal(out, self, line_start, break_at);
			g_string_append_c(out->text, '\n');
			if (prefix != NULL)
				ai_rendered_text_append_range_internal(out, prefix, 0, (guint)prefix->text->len);
			line_start = resume;
			last_space = G_MAXUINT;
			position = MAX(position, resume);
			column = hang;
			for (q = line_start; q < position; q = (guint)(g_utf8_next_char(text + q) - text))
				column += ai_style_char_width(g_utf8_get_char(text + q));
			seen = position > line_start;
			continue;
		}
		if (c == ' ')
		{
			if (seen && position >= from + lead)
				last_space = position;
		}
		else if (position >= from + lead)
			seen = TRUE;
		column += cells;
		position = next;
	}
	ai_rendered_text_append_range_internal(out, self, line_start, to);
}

/* Lay a region out again for @width, each line behind the region's prefix. */
static void
wrap_layout(
	AiRenderedText *out,
	RenderedRegion *region,
	guint           width
){
	guint hang = region->prefix != NULL ? ai_style_text_width(region->prefix->text->str) : 0;
	AiRenderedText *prefix = prefix_crowds(hang, width) ? NULL : region->prefix;
	g_autoptr(AiRenderedText) laid = region->func(region->data, prefix != NULL ? width - hang : width);
	guint from = 0;

	while (from <= laid->text->len)
	{
		const gchar *newline = strchr(laid->text->str + from, '\n');
		guint to = newline != NULL ? (guint)(newline - laid->text->str) : (guint)laid->text->len;

		if (from > 0)
			g_string_append_c(out->text, '\n');
		if (prefix != NULL)
			ai_rendered_text_append_range_internal(out, prefix, 0, (guint)prefix->text->len);
		ai_rendered_text_append_range_internal(out, laid, from, to);
		if (newline == NULL)
			break;
		from = to + 1;
	}
}

/**
 * ai_rendered_text_wrap:
 * @self: an #AiRenderedText
 * @width: the width to wrap to in terminal columns, or 0 for no wrapping
 *
 * Re-flows @self to @width, breaking at spaces where it can. A table or a
 * diagram is laid out again for @width instead, and a list item continues
 * under its own text.
 *
 * Returns a new instance; @self is unchanged, which is what lets a block
 * cache one unwrapped rendering and wrap it to whatever width each frontend
 * currently is. A width of 0 means "do not wrap" --- the right answer for
 * Emacs, which does its own filling, and it hands back a plain reference
 * rather than a copy.
 *
 * A word longer than @width is broken rather than allowed to overflow, and
 * the break never falls inside a multi-byte character. Spans that straddle a
 * break are split so both halves keep their styling.
 *
 * Returns: (transfer full): the wrapped text
 */
AiRenderedText *
ai_rendered_text_wrap(
    AiRenderedText *self,
    guint           width
){
    AiRenderedText *out;
    guint position = 0;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    if (width == 0)
    {
        return ai_rendered_text_ref(self);
    }

    out = ai_rendered_text_new();

    for (i = 0; self->regions != NULL && i < self->regions->len; i++)
    {
        RenderedRegion *region = &g_array_index(self->regions, RenderedRegion, i);

        wrap_range(out, self, position, region->start, 0, NULL, width);
        if (region->func != NULL)
        {
            wrap_layout(out, region, width);
        }
        else
        {
            wrap_range(out, self, region->start, region->start + region->len,
                       region->lead, region->prefix, width);
        }
        position = region->start + region->len;
    }
    wrap_range(out, self, position, (guint)self->text->len, 0, NULL, width);

    return out;
}

/**
 * ai_style_tag_to_string:
 * @tag: an #AiStyleTag
 *
 * A stable lowercase name for @tag.
 *
 * This is what makes a frontend's mapping table cheap: Emacs turns
 * "tool-name" into `ai-glib-face-tool-name` with one `intern`, and an
 * ncurses renderer uses it to look up a colour pair. The names are part of
 * the API and will not change.
 *
 * Returns: (transfer none): the name, never %NULL
 */
const gchar *
ai_style_tag_to_string(AiStyleTag tag)
{
    if ((guint)tag >= AI_STYLE_N_TAGS)
    {
        return "default";
    }

    return TAG_NAMES[tag];
}

/**
 * ai_style_tag_from_string:
 * @name: (nullable): a tag name
 *
 * The inverse of ai_style_tag_to_string().
 *
 * Returns: the tag, or %AI_STYLE_DEFAULT if @name is not one
 */
AiStyleTag
ai_style_tag_from_string(const gchar *name)
{
    guint i;

    if (name == NULL)
    {
        return AI_STYLE_DEFAULT;
    }

    for (i = 0; i < AI_STYLE_N_TAGS; i++)
    {
        if (g_strcmp0(TAG_NAMES[i], name) == 0)
        {
            return (AiStyleTag)i;
        }
    }

    return AI_STYLE_DEFAULT;
}
