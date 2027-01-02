/*
 * ai-diff.c - What changed, as files, hunks and lines
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A diff from git lists its files at once and reads the lines of each only
 * when they are asked for, from the two blobs by object id. Ids never
 * change, so the lines always belong to the list, and no file name is ever
 * handed back to git.
 */

#include "vcs/ai-diff-private.h"

#include <stdlib.h>
#include <string.h>

#define MAX_PATCH (64 * 1024 * 1024)
#define MAX_LINE_BYTES (16 * 1024)
#define MAX_EDITS (1500)
#define MAX_TOKENS (512)

const AiDiffLimits ai_diff_default_limits = { 3, FALSE, 8 * 1024 * 1024, 20000, 5000 };

typedef struct
{
	AiDiffLineKind  kind;
	guint           old_number;
	guint           new_number;
	gchar          *text;
	gboolean        no_newline;
	GArray         *emphasis;   /* AiDiffRange, or NULL */
} Line;

typedef struct
{
	guint   old_start, old_count;
	guint   new_start, new_count;
	guint   first_line, n_lines;
	gchar  *section;
} Hunk;

/* What loading a file yields, built apart from it so a worker can. */
typedef struct
{
	GPtrArray  *lines;
	GPtrArray  *hunks;
	gchar      *note;
} Body;

struct _AiDiffFile
{
	GObject        parent_instance;
	gchar         *old_path;
	gchar         *new_path;
	AiDiffStatus   status;
	guint          old_mode;
	guint          new_mode;
	gchar         *old_oid;
	gchar         *new_oid;
	gboolean       binary;
	guint          additions;
	guint          deletions;
	gchar         *root;       /* repository to read from; NULL when loaded */
	gboolean       sha256;
	AiDiffLimits   limits;
	Body          *body;
};

struct _AiDiff
{
	GObject     parent_instance;
	gchar      *title;
	GPtrArray  *files;
	gboolean    truncated;
};

/* ================================================================
 * Bodies
 * ================================================================ */

static void
line_free(gpointer data)
{
	Line *line = data;

	g_free(line->text);
	g_clear_pointer(&line->emphasis, g_array_unref);
	g_free(line);
}

static void
hunk_free(gpointer data)
{
	Hunk *hunk = data;

	g_free(hunk->section);
	g_free(hunk);
}

static Body *
body_new(void)
{
	Body *body = g_new0(Body, 1);

	body->lines = g_ptr_array_new_with_free_func(line_free);
	body->hunks = g_ptr_array_new_with_free_func(hunk_free);
	return body;
}

static void
body_free(gpointer data)
{
	Body *body = data;

	g_ptr_array_unref(body->lines);
	g_ptr_array_unref(body->hunks);
	g_free(body->note);
	g_free(body);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Body, body_free)

static Line *
body_add_line(Body *body, AiDiffLineKind kind, guint old_number, guint new_number, const gchar *text, gsize length)
{
	Line *line = g_new0(Line, 1);

	line->kind = kind;
	line->old_number = old_number;
	line->new_number = new_number;
	if (length > MAX_LINE_BYTES)
	{
		g_autofree gchar *head = g_utf8_make_valid(text, MAX_LINE_BYTES);

		line->text = g_strconcat(head, "\xe2\x80\xa6", NULL);
	}
	else
		line->text = g_utf8_make_valid(text, (gssize)length);
	g_ptr_array_add(body->lines, line);
	return line;
}

/* ================================================================
 * Comparing two sequences
 * ================================================================ */

/*
 * Myers' greedy shortest edit script over sequences of ids. @in_a and @in_b
 * are set for the elements that are NOT in both. Past MAX_EDITS the middle
 * counts as replaced altogether, which is correct and merely less helpful.
 */
static void
compare_ids(const guint *a, guint n, const guint *b, guint m, gboolean *in_a, gboolean *in_b)
{
	g_autoptr(GPtrArray) trace = g_ptr_array_new_with_free_func(g_free);
	g_autofree gint *v = NULL;
	gint limit, d, k, x, y, size;
	guint head = 0;
	gboolean found = FALSE;

	while (head < n && head < m && a[head] == b[head])
		head++;
	while (n > head && m > head && a[n - 1] == b[m - 1])
	{
		n--;
		m--;
	}
	a += head;
	b += head;
	in_a += head;
	in_b += head;
	n -= head;
	m -= head;
	if (n == 0 || m == 0)
		goto replace;

	limit = (gint)MIN(n + m, (guint)MAX_EDITS);
	size = 2 * limit + 3;
	v = g_new0(gint, size);
	for (d = 0; d <= limit && !found; d++)
	{
		gint *copy = g_new(gint, 2 * d + 3);

		/* v[-d-1 .. d+1], which is all the walk back looks at. */
		memcpy(copy, v + (limit + 1) - (d + 1), sizeof(gint) * (gsize)(2 * d + 3));
		g_ptr_array_add(trace, copy);
		for (k = -d; k <= d; k += 2)
		{
			gint *at = v + limit + 1 + k;

			x = k == -d || (k != d && at[-1] < at[1]) ? at[1] : at[-1] + 1;
			y = x - k;
			while (x < (gint)n && y < (gint)m && a[x] == b[y])
			{
				x++;
				y++;
			}
			at[0] = x;
			if (x >= (gint)n && y >= (gint)m)
			{
				found = TRUE;
				break;
			}
		}
	}
	if (!found)
		goto replace;

	x = (gint)n;
	y = (gint)m;
	for (d = (gint)trace->len - 1; d > 0; d--)
	{
		const gint *at = (const gint *)g_ptr_array_index(trace, d) + d + 1;
		gint previous;

		k = x - y;
		previous = k == -d || (k != d && at[k - 1] < at[k + 1]) ? k + 1 : k - 1;
		if (previous == k + 1)
		{
			y = at[previous] - previous;
			x = at[previous];
			in_b[y] = TRUE;
		}
		else
		{
			x = at[previous];
			y = x - previous;
			in_a[x] = TRUE;
		}
	}
	return;
replace:
	for (x = 0; x < (gint)n; x++)
		in_a[x] = TRUE;
	for (y = 0; y < (gint)m; y++)
		in_b[y] = TRUE;
}

/* ---- words ---------------------------------------------------------- */

/* A word, a run of blanks, or one other character. */
static gsize
token_length(const gchar *p)
{
	gunichar first = g_utf8_get_char(p);
	const gchar *q = g_utf8_next_char(p);

	if (g_unichar_isspace(first))
	{
		while (*q != '\0' && g_unichar_isspace(g_utf8_get_char(q)))
			q = g_utf8_next_char(q);
	}
	else if (g_unichar_isalnum(first) || first == '_')
	{
		while (*q != '\0' && (g_unichar_isalnum(g_utf8_get_char(q)) || *q == '_'))
			q = g_utf8_next_char(q);
	}
	return (gsize)(q - p);
}

static guint
tokenize(const gchar *text, GHashTable *ids, guint *tokens, guint *offsets)
{
	const gchar *p = text;
	guint n = 0;

	while (*p != '\0' && n < MAX_TOKENS)
	{
		gsize length = token_length(p);
		gchar *word = g_strndup(p, length);
		guint id = GPOINTER_TO_UINT(g_hash_table_lookup(ids, word));

		if (id == 0)
		{
			id = g_hash_table_size(ids) + 1;
			g_hash_table_insert(ids, word, GUINT_TO_POINTER(id));
		}
		else
			g_free(word);
		tokens[n] = id;
		offsets[n++] = (guint)(p - text);
		p += length;
	}
	offsets[n] = (guint)(p - text);
	return *p == '\0' ? n : 0;
}

static GArray *
ranges_of(const gboolean *changed, const guint *offsets, guint n)
{
	GArray *ranges = g_array_new(FALSE, FALSE, sizeof(AiDiffRange));
	guint i;

	for (i = 0; i < n; i++)
	{
		AiDiffRange range;

		if (!changed[i])
			continue;
		range.start = offsets[i];
		while (i < n && changed[i])
			i++;
		range.length = offsets[i] - range.start;
		g_array_append_val(ranges, range);
	}
	return ranges;
}

gboolean
ai_diff_changed_words(const gchar *removed, const gchar *added, GArray **in_removed, GArray **in_added)
{
	g_autoptr(GHashTable) ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint a[MAX_TOKENS], b[MAX_TOKENS], a_at[MAX_TOKENS + 1], b_at[MAX_TOKENS + 1];
	gboolean in_a[MAX_TOKENS] = { FALSE }, in_b[MAX_TOKENS] = { FALSE };
	guint n = tokenize(removed, ids, a, a_at);
	guint m = tokenize(added, ids, b, b_at);
	guint i, common = 0, total;

	if (n == 0 || m == 0)
		return FALSE;
	compare_ids(a, n, b, m, in_a, in_b);
	total = MAX(a_at[n], b_at[m]);
	for (i = 0; i < n; i++)
		if (!in_a[i] && !g_ascii_isspace(removed[a_at[i]]))
			common += a_at[i + 1] - a_at[i];
	if (common * 4 < total)
		return FALSE;
	*in_removed = ranges_of(in_a, a_at, n);
	*in_added = ranges_of(in_b, b_at, m);
	return TRUE;
}

static void
emphasize_pair(Line *removed, Line *added)
{
	ai_diff_changed_words(removed->text, added->text, &removed->emphasis, &added->emphasis);
}

static void
emphasize(Body *body)
{
	guint i = 0;

	while (i < body->lines->len)
	{
		guint removed = i, added, k;

		while (i < body->lines->len && ((Line *)g_ptr_array_index(body->lines, i))->kind == AI_DIFF_LINE_REMOVED)
			i++;
		added = i;
		while (i < body->lines->len && ((Line *)g_ptr_array_index(body->lines, i))->kind == AI_DIFF_LINE_ADDED)
			i++;
		for (k = 0; removed + k < added && added + k < i; k++)
			emphasize_pair(g_ptr_array_index(body->lines, removed + k), g_ptr_array_index(body->lines, added + k));
		if (i == removed)
			i++;
	}
}

/* ---- lines of two texts ---------------------------------------------- */

typedef struct
{
	const gchar  *start;
	gsize         length;
	gboolean      no_newline;
} Piece;

static GArray *
split_lines(const gchar *text, gsize length)
{
	GArray *pieces = g_array_new(FALSE, FALSE, sizeof(Piece));
	const gchar *p = text, *end = text + length;

	while (p < end)
	{
		const gchar *stop = memchr(p, '\n', (gsize)(end - p));
		Piece piece;

		piece.start = p;
		piece.no_newline = stop == NULL;
		if (stop == NULL)
			stop = end;
		piece.length = (gsize)(stop - p);
		g_array_append_val(pieces, piece);
		p = stop + 1;
	}
	return pieces;
}

static guint *
intern_lines(GArray *pieces, GHashTable *ids, gboolean ignore_whitespace)
{
	guint *out = g_new0(guint, pieces->len + 1);
	guint i;

	for (i = 0; i < pieces->len; i++)
	{
		const Piece *piece = &g_array_index(pieces, Piece, i);
		g_autoptr(GString) key = g_string_sized_new(piece->length + 1);
		GBytes *bytes;
		guint id;
		gsize k;

		for (k = 0; k < piece->length; k++)
			if (!ignore_whitespace || !g_ascii_isspace(piece->start[k]))
				g_string_append_c(key, piece->start[k]);
		/* A last line without its newline is another line. */
		if (piece->no_newline && !ignore_whitespace)
			g_string_append_c(key, '\0');
		bytes = g_bytes_new(key->str, key->len);
		id = GPOINTER_TO_UINT(g_hash_table_lookup(ids, bytes));
		if (id == 0)
		{
			id = g_hash_table_size(ids) + 1;
			g_hash_table_insert(ids, bytes, GUINT_TO_POINTER(id));
		}
		else
			g_bytes_unref(bytes);
		out[i] = id;
	}
	return out;
}

static void
add_context(Body *body, Hunk *hunk, GArray *a, GArray *b, guint *i, guint *j)
{
	const Piece *piece = &g_array_index(b, Piece, *j);

	(void)a;
	(*i)++;
	(*j)++;
	body_add_line(body, AI_DIFF_LINE_CONTEXT, *i, *j, piece->start, piece->length)->no_newline = piece->no_newline;
	hunk->old_count++;
	hunk->new_count++;
}

static Body *
body_from_texts(const gchar *old_text, gsize old_length, const gchar *new_text, gsize new_length,
                const AiDiffLimits *limits)
{
	Body *body = body_new();
	g_autoptr(GArray) a = split_lines(old_text, old_length);
	g_autoptr(GArray) b = split_lines(new_text, new_length);
	g_autoptr(GHashTable) ids = g_hash_table_new_full(g_bytes_hash, g_bytes_equal, (GDestroyNotify)g_bytes_unref, NULL);
	g_autofree guint *a_ids = intern_lines(a, ids, limits->ignore_whitespace);
	g_autofree guint *b_ids = intern_lines(b, ids, limits->ignore_whitespace);
	g_autofree gboolean *in_a = g_new0(gboolean, a->len + 1);
	g_autofree gboolean *in_b = g_new0(gboolean, b->len + 1);
	guint context = limits->context_lines;
	guint i = 0, j = 0;

	compare_ids(a_ids, a->len, b_ids, b->len, in_a, in_b);
	while (TRUE)
	{
		Hunk *hunk;
		guint back;

		/* To the next change; what neither side marks is in both. */
		while (i < a->len && j < b->len && !in_a[i] && !in_b[j])
		{
			i++;
			j++;
		}
		if (i >= a->len && j >= b->len)
			break;
		if (body->lines->len >= limits->max_lines)
		{
			body->note = g_strdup("Too many changed lines; the rest is not shown");
			break;
		}
		hunk = g_new0(Hunk, 1);
		/* The gap to the hunk before is longer than two contexts, so this
		 * never goes back into it. */
		back = MIN(context, MIN(i, j));
		i -= back;
		j -= back;
		hunk->old_start = i + 1;
		hunk->new_start = j + 1;
		hunk->first_line = body->lines->len;
		hunk->section = g_strdup("");
		g_ptr_array_add(body->hunks, hunk);
		for (; back > 0; back--)
			add_context(body, hunk, a, b, &i, &j);
		while (body->lines->len < limits->max_lines)
		{
			guint gap = 0;

			while (i < a->len && in_a[i] && body->lines->len < limits->max_lines)
			{
				const Piece *piece = &g_array_index(a, Piece, i++);

				body_add_line(body, AI_DIFF_LINE_REMOVED, i, 0, piece->start, piece->length)->no_newline =
					piece->no_newline;
				hunk->old_count++;
			}
			while (j < b->len && in_b[j] && body->lines->len < limits->max_lines)
			{
				const Piece *piece = &g_array_index(b, Piece, j++);

				body_add_line(body, AI_DIFF_LINE_ADDED, 0, j, piece->start, piece->length)->no_newline =
					piece->no_newline;
				hunk->new_count++;
			}
			while (i + gap < a->len && j + gap < b->len && !in_a[i + gap] && !in_b[j + gap])
				gap++;
			if ((i + gap < a->len || j + gap < b->len) && gap <= 2 * context)
			{
				for (; gap > 0; gap--)
					add_context(body, hunk, a, b, &i, &j);
				continue;
			}
			for (gap = MIN(gap, context); gap > 0; gap--)
				add_context(body, hunk, a, b, &i, &j);
			break;
		}
		hunk->n_lines = body->lines->len - hunk->first_line;
		/* A side with no lines names the line before, as git does. */
		if (hunk->old_count == 0)
			hunk->old_start--;
		if (hunk->new_count == 0)
			hunk->new_start--;
	}
	emphasize(body);
	return body;
}

/* ================================================================
 * Reading a patch
 * ================================================================ */

typedef struct
{
	const gchar *p;
	const gchar *end;
} Cursor;

static gboolean
next_line(Cursor *cursor, const gchar **line, gsize *length)
{
	const gchar *stop;

	if (cursor->p >= cursor->end)
		return FALSE;
	stop = memchr(cursor->p, '\n', (gsize)(cursor->end - cursor->p));
	*line = cursor->p;
	*length = stop != NULL ? (gsize)(stop - cursor->p) : (gsize)(cursor->end - cursor->p);
	cursor->p = stop != NULL ? stop + 1 : cursor->end;
	return TRUE;
}

static gboolean
starts(const gchar *line, gsize length, const gchar *prefix)
{
	gsize n = strlen(prefix);

	return length >= n && memcmp(line, prefix, n) == 0;
}

/* "-12,3" or "+12"; the count is 1 when it is left out. */
static gboolean
read_numbers(const gchar **p, gchar sign, guint *start, guint *count)
{
	gchar *end = NULL;
	guint64 value;

	if (**p != sign || !g_ascii_isdigit((*p)[1]))
		return FALSE;
	value = g_ascii_strtoull(*p + 1, &end, 10);
	*start = (guint)MIN(value, G_MAXINT32);
	*count = 1;
	if (*end == ',')
	{
		if (!g_ascii_isdigit(end[1]))
			return FALSE;
		value = g_ascii_strtoull(end + 1, &end, 10);
		*count = (guint)MIN(value, G_MAXINT32);
	}
	*p = end;
	return TRUE;
}

/*
 * One hunk, its "@@" line already taken. The counts decide where it ends,
 * so a removed line that reads "-- x" is never mistaken for a header.
 */
static gboolean
read_hunk(Cursor *cursor, const gchar *header, gsize header_length, Body *body, guint max_lines)
{
	g_autofree gchar *text = g_strndup(header, header_length);
	const gchar *p = text + 3;
	const gchar *line;
	gsize length;
	guint old_left, new_left, old_number, new_number;
	Hunk *hunk = g_new0(Hunk, 1);
	Line *last = NULL;
	gboolean keep = body->lines->len < max_lines;

	if (!read_numbers(&p, '-', &hunk->old_start, &hunk->old_count) || *p++ != ' ' ||
	    !read_numbers(&p, '+', &hunk->new_start, &hunk->new_count) || !g_str_has_prefix(p, " @@"))
	{
		hunk_free(hunk);
		return FALSE;
	}
	p += 3;
	hunk->section = g_utf8_make_valid(*p == ' ' ? p + 1 : p, -1);
	hunk->first_line = body->lines->len;
	old_left = hunk->old_count;
	new_left = hunk->new_count;
	old_number = hunk->old_start;
	new_number = hunk->new_start;
	while (old_left > 0 || new_left > 0)
	{
		Cursor before = *cursor;

		if (!next_line(cursor, &line, &length))
			break;
		keep = keep && body->lines->len < max_lines;
		if (length == 0 || *line == ' ')
		{
			if (old_left == 0 || new_left == 0)
			{
				*cursor = before;
				break;
			}
			if (keep)
				last = body_add_line(body, AI_DIFF_LINE_CONTEXT, old_number, new_number,
				                     length > 0 ? line + 1 : line, length > 0 ? length - 1 : 0);
			old_number++;
			new_number++;
			old_left--;
			new_left--;
		}
		else if (*line == '-' && old_left > 0)
		{
			if (keep)
				last = body_add_line(body, AI_DIFF_LINE_REMOVED, old_number, 0, line + 1, length - 1);
			old_number++;
			old_left--;
		}
		else if (*line == '+' && new_left > 0)
		{
			if (keep)
				last = body_add_line(body, AI_DIFF_LINE_ADDED, 0, new_number, line + 1, length - 1);
			new_number++;
			new_left--;
		}
		else if (*line == '\\')
		{
			if (last != NULL)
				last->no_newline = TRUE;
		}
		else
		{
			*cursor = before;
			break;
		}
	}
	/* The marker for the very last line comes after the counts are used up. */
	{
		Cursor before = *cursor;

		if (next_line(cursor, &line, &length) && length > 0 && *line == '\\')
		{
			if (last != NULL && keep)
				last->no_newline = TRUE;
		}
		else
			*cursor = before;
	}
	hunk->n_lines = body->lines->len - hunk->first_line;
	if (!keep && body->note == NULL)
		body->note = g_strdup("Too many changed lines; the rest is not shown");
	if (hunk->n_lines == 0)
		hunk_free(hunk);
	else
		g_ptr_array_add(body->hunks, hunk);
	return TRUE;
}

/* ================================================================
 * AiDiffFile
 * ================================================================ */

/**
 * AiDiffFile:
 *
 * One changed file, with its hunks and lines once it is loaded.
 */
G_DEFINE_TYPE(AiDiffFile, ai_diff_file, G_TYPE_OBJECT)

enum
{
	FILE_PROP_0,
	FILE_PROP_LOADED,
	N_FILE_PROPS
};
static GParamSpec *file_properties[N_FILE_PROPS];

static void
ai_diff_file_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	if (id == FILE_PROP_LOADED)
		g_value_set_boolean(value, AI_DIFF_FILE(object)->body != NULL);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
ai_diff_file_finalize(GObject *object)
{
	AiDiffFile *self = AI_DIFF_FILE(object);

	g_free(self->old_path);
	g_free(self->new_path);
	g_free(self->old_oid);
	g_free(self->new_oid);
	g_free(self->root);
	g_clear_pointer(&self->body, body_free);
	G_OBJECT_CLASS(ai_diff_file_parent_class)->finalize(object);
}

static void
ai_diff_file_class_init(AiDiffFileClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = ai_diff_file_get_property;
	object_class->finalize = ai_diff_file_finalize;
	/**
	 * AiDiffFile:loaded:
	 *
	 * Whether the hunks and lines are there. Watch it to redraw.
	 */
	file_properties[FILE_PROP_LOADED] = g_param_spec_boolean("loaded", "Loaded", "Whether the lines are there", FALSE,
	                                                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_FILE_PROPS, file_properties);
}

static void
ai_diff_file_init(AiDiffFile *self)
{
	self->limits = ai_diff_default_limits;
}

/* Counts come from git's list; a patch or two texts have only their lines. */
static void
count_lines(AiDiffFile *self)
{
	guint i;

	self->additions = self->deletions = 0;
	for (i = 0; i < self->body->lines->len; i++)
	{
		const Line *line = g_ptr_array_index(self->body->lines, i);

		self->additions += line->kind == AI_DIFF_LINE_ADDED;
		self->deletions += line->kind == AI_DIFF_LINE_REMOVED;
	}
}

/**
 * ai_diff_file_get_path:
 * @self: a file
 *
 * Returns: (transfer none) (type filename): where it is now, or where it
 *   was when it was deleted
 */
const gchar *
ai_diff_file_get_path(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), NULL);
	return self->new_path != NULL ? self->new_path : self->old_path;
}

/**
 * ai_diff_file_get_old_path:
 * @self: a file
 *
 * Returns: (transfer none) (type filename) (nullable): where it was, or
 *   %NULL when it is new
 */
const gchar *
ai_diff_file_get_old_path(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), NULL);
	return self->old_path;
}

/**
 * ai_diff_file_get_new_path:
 * @self: a file
 *
 * Returns: (transfer none) (type filename) (nullable): where it is, or
 *   %NULL when it was deleted
 */
const gchar *
ai_diff_file_get_new_path(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), NULL);
	return self->new_path;
}

/**
 * ai_diff_file_dup_display_path:
 * @self: a file
 *
 * Returns: (transfer full): the path, or `old -> new` for a rename, as
 *   UTF-8 with control characters spelled out
 */
gchar *
ai_diff_file_dup_display_path(AiDiffFile *self)
{
	g_autofree gchar *now = NULL;
	g_autofree gchar *then = NULL;

	g_return_val_if_fail(AI_IS_DIFF_FILE(self), NULL);
	now = ai_vcs_display_path(ai_diff_file_get_path(self));
	if (self->old_path == NULL || self->new_path == NULL || g_str_equal(self->old_path, self->new_path))
		return g_steal_pointer(&now);
	then = ai_vcs_display_path(self->old_path);
	return g_strconcat(then, " -> ", now, NULL);
}

/**
 * ai_diff_file_get_status:
 * @self: a file
 *
 * Returns: what happened to it
 */
AiDiffStatus
ai_diff_file_get_status(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), AI_DIFF_MODIFIED);
	return self->status;
}

/**
 * ai_diff_file_get_old_mode:
 * @self: a file
 *
 * Returns: git's mode before (0100644, 0100755, 0120000, 0160000), or 0
 */
guint
ai_diff_file_get_old_mode(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), 0);
	return self->old_mode;
}

/**
 * ai_diff_file_get_new_mode:
 * @self: a file
 *
 * Returns: git's mode after, or 0
 */
guint
ai_diff_file_get_new_mode(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), 0);
	return self->new_mode;
}

/**
 * ai_diff_file_get_is_binary:
 * @self: a file
 *
 * Returns: whether there are no lines to show
 */
gboolean
ai_diff_file_get_is_binary(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), FALSE);
	return self->binary;
}

/**
 * ai_diff_file_get_is_submodule:
 * @self: a file
 *
 * Returns: whether it is a submodule, whose "lines" are its commits
 */
gboolean
ai_diff_file_get_is_submodule(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), FALSE);
	return self->old_mode == 0160000 || self->new_mode == 0160000;
}

/**
 * ai_diff_file_get_additions:
 * @self: a file
 *
 * Returns: how many lines were added
 */
guint
ai_diff_file_get_additions(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), 0);
	return self->additions;
}

/**
 * ai_diff_file_get_deletions:
 * @self: a file
 *
 * Returns: how many lines were removed
 */
guint
ai_diff_file_get_deletions(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), 0);
	return self->deletions;
}

/**
 * ai_diff_file_get_is_loaded:
 * @self: a file
 *
 * Returns: whether its hunks and lines are there
 */
gboolean
ai_diff_file_get_is_loaded(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), FALSE);
	return self->body != NULL;
}

/**
 * ai_diff_file_get_note:
 * @self: a file
 *
 * Returns: (transfer none) (nullable): what is missing from the lines, such
 *   as that the file is too large; to be shown with them
 */
const gchar *
ai_diff_file_get_note(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), NULL);
	return self->body != NULL ? self->body->note : NULL;
}

static Body *
load_body(AiDiffFile *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(Body) body = body_new();
	AiVcsRepo repo = { 0 };
	gboolean has_old = self->old_oid != NULL && self->status != AI_DIFF_ADDED;
	gboolean has_new = self->new_oid != NULL && self->status != AI_DIFF_DELETED;

	repo.root = self->root;
	repo.sha256 = self->sha256;
	if (self->old_mode == 0160000 || self->new_mode == 0160000)
	{
		g_autofree gchar *then = has_old && self->old_mode == 0160000
			? g_strdup_printf("Subproject commit %s\n", self->old_oid) : g_strdup("");
		g_autofree gchar *now = has_new && self->new_mode == 0160000
			? g_strdup_printf("Subproject commit %s\n", self->new_oid) : g_strdup("");

		return body_from_texts(then, strlen(then), now, strlen(now), &self->limits);
	}
	if (self->binary || (has_old && has_new && g_strcmp0(self->old_oid, self->new_oid) == 0))
		return g_steal_pointer(&body);

	/* Neither side is read before its size is known. */
	{
		g_autoptr(GPtrArray) oids = g_ptr_array_new();
		g_autoptr(GArray) sizes = NULL;
		guint i;

		if (has_old)
			g_ptr_array_add(oids, self->old_oid);
		if (has_new)
			g_ptr_array_add(oids, self->new_oid);
		sizes = ai_vcs_repo_object_sizes(&repo, oids, cancellable, error);
		if (sizes == NULL)
			return NULL;
		for (i = 0; i < sizes->len; i++)
		{
			gint64 size = g_array_index(sizes, gint64, i);

			if (size < 0)
			{
				g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
				                    "The contents are no longer in the repository");
				return NULL;
			}
			if (size > (gint64)self->limits.max_file_size)
			{
				body->note = g_strdup("Too large to show");
				return g_steal_pointer(&body);
			}
		}
		if (!has_old || !has_new)
		{
			g_autoptr(GPtrArray) contents =
				ai_vcs_repo_read_objects(&repo, oids, self->limits.max_file_size, cancellable, error);
			const gchar *data;
			gsize length;

			if (contents == NULL)
				return NULL;
			if (contents->len == 0)
				return g_steal_pointer(&body);
			data = g_bytes_get_data(g_ptr_array_index(contents, 0), &length);
			return has_new ? body_from_texts("", 0, data, length, &self->limits)
			               : body_from_texts(data, length, "", 0, &self->limits);
		}
	}
	{
		g_autofree gchar *context = g_strdup_printf("-U%u", self->limits.context_lines);
		const gchar *args[] = {
			"diff", "--no-ext-diff", "--no-textconv", "--no-color", "--no-relative",
			"--inter-hunk-context=0", context, self->limits.ignore_whitespace ? "-w" : "--exit-code",
			self->old_oid, self->new_oid, NULL
		};
		g_auto(AiVcsOutput) out = { 0 };
		AiVcsRun run = { 0 };
		Cursor cursor;
		const gchar *line;
		gsize length;

		run.cwd = self->root;
		run.max_output = 4 * self->limits.max_file_size;
		run.flags = AI_VCS_RUN_TRUNCATE | AI_VCS_RUN_ANY_EXIT;
		if (!ai_vcs_git(&run, args, cancellable, &out, error))
			return NULL;
		if (out.status > 1)
		{
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", out.err);
			return NULL;
		}
		cursor.p = g_bytes_get_data(out.data, &length);
		cursor.end = cursor.p + length;
		while (next_line(&cursor, &line, &length))
			if (starts(line, length, "@@ "))
				read_hunk(&cursor, line, length, body, self->limits.max_lines);
		if (out.truncated && body->note == NULL)
			body->note = g_strdup("Too many changed lines; the rest is not shown");
		emphasize(body);
	}
	return g_steal_pointer(&body);
}

static void
file_take_body(AiDiffFile *self, Body *body)
{
	if (self->body != NULL)
	{
		body_free(body);
		return;
	}
	self->body = body;
	g_object_notify_by_pspec(G_OBJECT(self), file_properties[FILE_PROP_LOADED]);
}

/**
 * ai_diff_file_load:
 * @self: a file
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Reads the hunks and lines, unless they are there. Blocks, and sets them
 * on the calling thread: a frontend uses ai_diff_file_load_async().
 *
 * Returns: whether they are there now
 */
gboolean
ai_diff_file_load(AiDiffFile *self, GCancellable *cancellable, GError **error)
{
	Body *body;

	g_return_val_if_fail(AI_IS_DIFF_FILE(self), FALSE);
	if (self->body != NULL)
		return TRUE;
	body = load_body(self, cancellable, error);
	if (body == NULL)
		return FALSE;
	file_take_body(self, body);
	return TRUE;
}

static gpointer
do_load(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	(void)data;
	return load_body(source, cancellable, error);
}

/**
 * ai_diff_file_load_async:
 * @self: a file
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * Reads the hunks and lines on a worker. They appear, and
 * #AiDiffFile:loaded changes, in ai_diff_file_load_finish().
 */
void
ai_diff_file_load_async(AiDiffFile *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_DIFF_FILE(self));
	if (self->body != NULL)
	{
		g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

		g_task_set_source_tag(task, ai_diff_file_load_async);
		g_task_return_pointer(task, body_new(), body_free);
		return;
	}
	ai_vcs_run_async(self, ai_diff_file_load_async, do_load, NULL, NULL, body_free, cancellable, callback, user_data);
}

/**
 * ai_diff_file_load_finish:
 * @self: a file
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether the lines are there
 */
gboolean
ai_diff_file_load_finish(AiDiffFile *self, GAsyncResult *result, GError **error)
{
	Body *body = ai_vcs_run_finish(self, ai_diff_file_load_async, result, error);

	if (body == NULL)
		return FALSE;
	file_take_body(self, body);
	return TRUE;
}

/**
 * ai_diff_file_get_n_hunks:
 * @self: a file
 *
 * Returns: how many hunks it has; 0 before it is loaded
 */
guint
ai_diff_file_get_n_hunks(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), 0);
	return self->body != NULL ? self->body->hunks->len : 0;
}

/**
 * ai_diff_file_get_hunk:
 * @self: a file
 * @index_: which one
 * @old_start: (out) (optional): its first line in the old file
 * @old_count: (out) (optional): how many lines of the old file it covers
 * @new_start: (out) (optional): its first line in the new file
 * @new_count: (out) (optional): how many lines of the new file it covers
 * @first_line: (out) (optional): index of its first line, for
 *   ai_diff_file_get_line()
 * @n_lines: (out) (optional): how many lines it has
 * @section: (out) (optional) (transfer none): the function it is in, as git
 *   guessed it, or empty
 *
 * Returns: %FALSE when @index_ is out of range
 */
gboolean
ai_diff_file_get_hunk(
	AiDiffFile    *self,
	guint          index_,
	guint         *old_start,
	guint         *old_count,
	guint         *new_start,
	guint         *new_count,
	guint         *first_line,
	guint         *n_lines,
	const gchar  **section
){
	const Hunk *hunk;

	g_return_val_if_fail(AI_IS_DIFF_FILE(self), FALSE);
	if (self->body == NULL || index_ >= self->body->hunks->len)
		return FALSE;
	hunk = g_ptr_array_index(self->body->hunks, index_);
	if (old_start != NULL)
		*old_start = hunk->old_start;
	if (old_count != NULL)
		*old_count = hunk->old_count;
	if (new_start != NULL)
		*new_start = hunk->new_start;
	if (new_count != NULL)
		*new_count = hunk->new_count;
	if (first_line != NULL)
		*first_line = hunk->first_line;
	if (n_lines != NULL)
		*n_lines = hunk->n_lines;
	if (section != NULL)
		*section = hunk->section;
	return TRUE;
}

/**
 * ai_diff_file_get_n_lines:
 * @self: a file
 *
 * Returns: how many lines its hunks have together; 0 before it is loaded
 */
guint
ai_diff_file_get_n_lines(AiDiffFile *self)
{
	g_return_val_if_fail(AI_IS_DIFF_FILE(self), 0);
	return self->body != NULL ? self->body->lines->len : 0;
}

/**
 * ai_diff_file_get_line:
 * @self: a file
 * @index_: which one
 * @kind: (out) (optional): which side it is on
 * @old_number: (out) (optional): its number in the old file, or 0
 * @new_number: (out) (optional): its number in the new file, or 0
 * @text: (out) (optional) (transfer none): its text as UTF-8, without the
 *   newline; a carriage return is still there
 * @no_newline: (out) (optional): whether the file ends here without one
 *
 * Returns: %FALSE when @index_ is out of range
 */
gboolean
ai_diff_file_get_line(
	AiDiffFile      *self,
	guint            index_,
	AiDiffLineKind  *kind,
	guint           *old_number,
	guint           *new_number,
	const gchar    **text,
	gboolean        *no_newline
){
	const Line *line;

	g_return_val_if_fail(AI_IS_DIFF_FILE(self), FALSE);
	if (self->body == NULL || index_ >= self->body->lines->len)
		return FALSE;
	line = g_ptr_array_index(self->body->lines, index_);
	if (kind != NULL)
		*kind = line->kind;
	if (old_number != NULL)
		*old_number = line->old_number;
	if (new_number != NULL)
		*new_number = line->new_number;
	if (text != NULL)
		*text = line->text;
	if (no_newline != NULL)
		*no_newline = line->no_newline;
	return TRUE;
}

/**
 * ai_diff_file_get_n_emphasis:
 * @self: a file
 * @line: a line index
 *
 * Returns: how many ranges of that line changed within it; 0 also when the
 *   whole line is new
 */
guint
ai_diff_file_get_n_emphasis(AiDiffFile *self, guint line)
{
	const Line *item;

	g_return_val_if_fail(AI_IS_DIFF_FILE(self), 0);
	if (self->body == NULL || line >= self->body->lines->len)
		return 0;
	item = g_ptr_array_index(self->body->lines, line);
	return item->emphasis != NULL ? item->emphasis->len : 0;
}

/**
 * ai_diff_file_get_emphasis:
 * @self: a file
 * @line: a line index
 * @index_: which range
 * @start: (out) (optional): its first byte in the line's text
 * @length: (out) (optional): its length in bytes
 *
 * Returns: %FALSE when there is no such range
 */
gboolean
ai_diff_file_get_emphasis(AiDiffFile *self, guint line, guint index_, guint *start, guint *length)
{
	const Line *item;

	g_return_val_if_fail(AI_IS_DIFF_FILE(self), FALSE);
	if (index_ >= ai_diff_file_get_n_emphasis(self, line))
		return FALSE;
	item = g_ptr_array_index(self->body->lines, line);
	if (start != NULL)
		*start = g_array_index(item->emphasis, AiDiffRange, index_).start;
	if (length != NULL)
		*length = g_array_index(item->emphasis, AiDiffRange, index_).length;
	return TRUE;
}

/**
 * ai_diff_file_find_line:
 * @self: a file
 * @side: whose numbering
 * @number: a line number
 *
 * Returns: the index of that line, or -1 when no hunk shows it
 */
gint
ai_diff_file_find_line(AiDiffFile *self, AiDiffSide side, guint number)
{
	guint i;

	g_return_val_if_fail(AI_IS_DIFF_FILE(self), -1);
	for (i = 0; number > 0 && self->body != NULL && i < self->body->lines->len; i++)
	{
		const Line *line = g_ptr_array_index(self->body->lines, i);

		if ((side == AI_DIFF_SIDE_OLD ? line->old_number : line->new_number) == number)
			return (gint)i;
	}
	return -1;
}

/* ================================================================
 * AiDiff
 * ================================================================ */

static GType
ai_diff_get_item_type(GListModel *model)
{
	(void)model;
	return AI_TYPE_DIFF_FILE;
}

static guint
ai_diff_get_n_items(GListModel *model)
{
	return AI_DIFF(model)->files->len;
}

static gpointer
ai_diff_get_item(GListModel *model, guint position)
{
	AiDiff *self = AI_DIFF(model);

	return position < self->files->len ? g_object_ref(g_ptr_array_index(self->files, position)) : NULL;
}

static void
ai_diff_list_model_init(GListModelInterface *iface)
{
	iface->get_item_type = ai_diff_get_item_type;
	iface->get_n_items = ai_diff_get_n_items;
	iface->get_item = ai_diff_get_item;
}

/**
 * AiDiff:
 *
 * A list of changed files.
 */
G_DEFINE_TYPE_WITH_CODE(AiDiff, ai_diff, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, ai_diff_list_model_init))

static void
ai_diff_finalize(GObject *object)
{
	AiDiff *self = AI_DIFF(object);

	g_free(self->title);
	g_ptr_array_unref(self->files);
	G_OBJECT_CLASS(ai_diff_parent_class)->finalize(object);
}

static void
ai_diff_class_init(AiDiffClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_diff_finalize;
}

static void
ai_diff_init(AiDiff *self)
{
	self->files = g_ptr_array_new_with_free_func(g_object_unref);
}

AiDiff *
ai_diff_new_empty(const gchar *title)
{
	AiDiff *self = g_object_new(AI_TYPE_DIFF, NULL);

	self->title = g_strdup(title != NULL ? title : "");
	return self;
}

void
ai_diff_take_files(AiDiff *self, AiDiff *other, const gchar *prefix)
{
	guint i, before = self->files->len;

	for (i = 0; i < other->files->len; i++)
	{
		AiDiffFile *file = g_object_ref(g_ptr_array_index(other->files, i));

		if (prefix != NULL && *prefix != '\0')
		{
			gchar **paths[2];
			guint k;

			paths[0] = &file->old_path;
			paths[1] = &file->new_path;
			for (k = 0; k < 2; k++)
				if (*paths[k] != NULL)
				{
					gchar *joined = g_build_filename(prefix, *paths[k], NULL);

					g_free(*paths[k]);
					*paths[k] = joined;
				}
		}
		g_ptr_array_add(self->files, file);
	}
	self->truncated = self->truncated || other->truncated;
	g_ptr_array_set_size(other->files, 0);
	g_list_model_items_changed(G_LIST_MODEL(self), before, 0, self->files->len - before);
}

/* A path in a patch: bare, or quoted the way C does it. */
static gchar *
patch_path(const gchar *text, gsize length, gboolean strip)
{
	g_autofree gchar *raw = NULL;
	g_autofree gchar *path = NULL;
	gchar *tab;

	raw = g_strndup(text, length);
	if (*raw == '"')
	{
		gsize n = strlen(raw);

		if (n < 2)
			return NULL;
		while (n > 1 && raw[n - 1] != '"')
			n--;
		raw[n - 1] = '\0';
		path = g_strcompress(raw + 1);
	}
	else
	{
		/* diff(1) puts a date behind a tab. */
		tab = strchr(raw, '\t');
		if (tab != NULL)
			*tab = '\0';
		path = g_steal_pointer(&raw);
	}
	if (g_str_equal(path, "/dev/null") || *path == '\0')
		return NULL;
	if (strip && path[1] == '/' && path[2] != '\0')
		return g_strdup(path + 2);
	return g_steal_pointer(&path);
}

/* "diff --git a/X b/X" when nothing else names the file: both are X. */
static void
paths_from_header(AiDiffFile *file, const gchar *line, gsize length)
{
	g_autofree gchar *text = g_strndup(line + strlen("diff --git "), length - strlen("diff --git "));
	gsize n = strlen(text);

	if (*text == '"')
	{
		const gchar *second = strstr(text + 1, "\" ");

		if (second != NULL)
		{
			file->old_path = patch_path(text, (gsize)(second + 1 - text), TRUE);
			file->new_path = patch_path(second + 2, strlen(second + 2), TRUE);
		}
	}
	else if (n % 2 == 1 && text[n / 2] == ' ' && n > 5)
	{
		file->old_path = patch_path(text, n / 2, TRUE);
		file->new_path = patch_path(text + n / 2 + 1, n / 2, TRUE);
	}
}

static guint
read_mode(const gchar *line, gsize length, const gchar *prefix)
{
	g_autofree gchar *text = g_strndup(line + strlen(prefix), length - strlen(prefix));

	return (guint)g_ascii_strtoull(text, NULL, 8);
}

static void
replace_path(gchar **path, const gchar *line, gsize length, const gchar *prefix, gboolean strip)
{
	gsize skip = strlen(prefix);

	g_free(*path);
	*path = patch_path(line + skip, length - skip, strip);
}

static void
finish_patch_file(AiDiff *self, AiDiffFile *file)
{
	if (file == NULL)
		return;
	if (file->status == AI_DIFF_ADDED)
		g_clear_pointer(&file->old_path, g_free);
	else if (file->status == AI_DIFF_DELETED)
		g_clear_pointer(&file->new_path, g_free);
	else if (file->old_path == NULL && file->new_path != NULL)
		file->status = AI_DIFF_ADDED;
	else if (file->new_path == NULL && file->old_path != NULL)
		file->status = AI_DIFF_DELETED;
	if (ai_diff_file_get_path(file) == NULL)
	{
		g_object_unref(file);
		return;
	}
	emphasize(file->body);
	count_lines(file);
	g_ptr_array_add(self->files, file);
}

/**
 * ai_diff_new_from_patch:
 * @patch: (array length=length) (element-type guint8): a unified diff, as
 *   `git diff`, `diff -u` or a forge gives it
 * @length: its length in bytes, or -1 when it is NUL-terminated
 * @error: return location for an error
 *
 * Every file is loaded at once. Text between files -- a mail header, a
 * commit message -- is passed over.
 *
 * Returns: (transfer full) (nullable): the diff; an empty patch is a diff
 *   without files
 */
AiDiff *
ai_diff_new_from_patch(const gchar *patch, gssize length, GError **error)
{
	g_autoptr(AiDiff) self = NULL;
	AiDiffFile *file = NULL;
	Cursor cursor;
	const gchar *line;
	gsize n, size;
	gboolean from_git = FALSE;

	g_return_val_if_fail(patch != NULL || length == 0, NULL);
	size = length < 0 ? strlen(patch) : (gsize)length;
	if (size > MAX_PATCH)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "The patch is larger than %d bytes", MAX_PATCH);
		return NULL;
	}
	self = ai_diff_new_empty("Patch");
	cursor.p = patch;
	cursor.end = patch + size;
	while (next_line(&cursor, &line, &n))
	{
		if (starts(line, n, "diff --git "))
		{
			finish_patch_file(self, file);
			if (self->files->len >= ai_diff_default_limits.max_files)
			{
				self->truncated = TRUE;
				return g_steal_pointer(&self);
			}
			file = g_object_new(AI_TYPE_DIFF_FILE, NULL);
			file->body = body_new();
			from_git = TRUE;
			paths_from_header(file, line, n);
		}
		else if (starts(line, n, "--- ") && (file == NULL || !from_git || file->body->hunks->len == 0))
		{
			Cursor after = cursor;
			const gchar *second;
			gsize second_length;

			if (!next_line(&after, &second, &second_length) || !starts(second, second_length, "+++ "))
				continue;
			cursor = after;
			if (file == NULL || !from_git)
			{
				finish_patch_file(self, file);
				file = g_object_new(AI_TYPE_DIFF_FILE, NULL);
				file->body = body_new();
			}
			replace_path(&file->old_path, line, n, "--- ", TRUE);
			replace_path(&file->new_path, second, second_length, "+++ ", TRUE);
		}
		else if (file == NULL)
			continue;
		else if (starts(line, n, "@@ "))
			read_hunk(&cursor, line, n, file->body, file->limits.max_lines);
		else if (starts(line, n, "@@@ "))
		{
			if (file->body->note == NULL)
				file->body->note = g_strdup("A merge with more than one parent is not shown");
		}
		else if (starts(line, n, "new file mode "))
		{
			file->status = AI_DIFF_ADDED;
			file->new_mode = read_mode(line, n, "new file mode ");
		}
		else if (starts(line, n, "deleted file mode "))
		{
			file->status = AI_DIFF_DELETED;
			file->old_mode = read_mode(line, n, "deleted file mode ");
		}
		else if (starts(line, n, "old mode "))
			file->old_mode = read_mode(line, n, "old mode ");
		else if (starts(line, n, "new mode "))
			file->new_mode = read_mode(line, n, "new mode ");
		else if (starts(line, n, "rename from "))
		{
			file->status = AI_DIFF_RENAMED;
			replace_path(&file->old_path, line, n, "rename from ", FALSE);
		}
		else if (starts(line, n, "rename to "))
			replace_path(&file->new_path, line, n, "rename to ", FALSE);
		else if (starts(line, n, "copy from "))
		{
			file->status = AI_DIFF_COPIED;
			replace_path(&file->old_path, line, n, "copy from ", FALSE);
		}
		else if (starts(line, n, "copy to "))
			replace_path(&file->new_path, line, n, "copy to ", FALSE);
		else if (starts(line, n, "Binary files ") || starts(line, n, "GIT binary patch"))
			file->binary = TRUE;
	}
	finish_patch_file(self, file);
	return g_steal_pointer(&self);
}

/**
 * ai_diff_new_from_texts:
 * @path: (nullable) (type filename): what to call the file
 * @old_text: (nullable): the text before; %NULL when the file is new
 * @new_text: (nullable): the text after; %NULL when the file was deleted
 * @context_lines: unchanged lines around each change
 * @ignore_whitespace: whether lines that differ only in blanks are equal
 *
 * Compares two texts without git: for an edit tool's before and after.
 * Needs no repository and does no I/O.
 *
 * Returns: (transfer full): a diff with one file, or none when they are equal
 */
AiDiff *
ai_diff_new_from_texts(
	const gchar  *path,
	const gchar  *old_text,
	const gchar  *new_text,
	guint         context_lines,
	gboolean      ignore_whitespace
){
	AiDiff *self = ai_diff_new_empty(path);
	AiDiffFile *file = g_object_new(AI_TYPE_DIFF_FILE, NULL);

	file->limits.context_lines = context_lines;
	file->limits.ignore_whitespace = ignore_whitespace;
	file->old_path = old_text != NULL ? g_strdup(path != NULL ? path : "text") : NULL;
	file->new_path = new_text != NULL || old_text == NULL ? g_strdup(path != NULL ? path : "text") : NULL;
	file->status = old_text == NULL ? AI_DIFF_ADDED : new_text == NULL ? AI_DIFF_DELETED : AI_DIFF_MODIFIED;
	file->body = body_from_texts(old_text != NULL ? old_text : "", old_text != NULL ? strlen(old_text) : 0,
	                             new_text != NULL ? new_text : "", new_text != NULL ? strlen(new_text) : 0,
	                             &file->limits);
	count_lines(file);
	if (file->body->lines->len == 0 && file->status == AI_DIFF_MODIFIED)
		g_object_unref(file);
	else
		g_ptr_array_add(self->files, file);
	return self;
}

static AiDiffStatus
status_from_letter(gchar letter)
{
	switch (letter)
	{
		case 'A': return AI_DIFF_ADDED;
		case 'D': return AI_DIFF_DELETED;
		case 'R': return AI_DIFF_RENAMED;
		case 'C': return AI_DIFF_COPIED;
		case 'T': return AI_DIFF_TYPE_CHANGED;
		default: return AI_DIFF_MODIFIED;
	}
}

AiDiff *
ai_diff_new_from_trees(
	AiVcsRepo           *repo,
	const gchar         *from,
	const gchar         *to,
	const gchar         *title,
	const AiDiffLimits  *limits,
	GCancellable        *cancellable,
	GError             **error
){
	const gchar *args[] = {
		"diff-tree", "-r", "-z", "--raw", "--numstat", "--no-abbrev", "-M", "-l2000",
		"--no-ext-diff", "--no-textconv", "--ignore-submodules=none",
		"--end-of-options", from, to, NULL, NULL
	};
	g_autoptr(AiDiff) self = ai_diff_new_empty(title);
	g_autoptr(GPtrArray) parts = NULL;
	g_autoptr(GHashTable) by_path = g_hash_table_new(g_str_hash, g_str_equal);
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	guint i;

	if (limits->ignore_whitespace)
	{
		args[11] = "-w";
		args[12] = "--end-of-options";
		args[13] = from;
		args[14] = to;
	}
	run.cwd = repo->root;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	parts = ai_vcs_split_nul(out.data);
	for (i = 0; i < parts->len; i++)
	{
		const gchar *part = g_ptr_array_index(parts, i);

		if (*part == ':')
		{
			/* ":100644 100755 <oid> <oid> R087", then one path or two. */
			g_auto(GStrv) fields = g_strsplit(part + 1, " ", 5);
			AiDiffFile *file;
			gboolean two;

			if (g_strv_length(fields) != 5 || i + 1 >= parts->len)
				break;
			two = fields[4][0] == 'R' || fields[4][0] == 'C';
			if (two && i + 2 >= parts->len)
				break;
			if (self->files->len >= limits->max_files)
			{
				self->truncated = TRUE;
				i += two ? 2 : 1;
				continue;
			}
			file = g_object_new(AI_TYPE_DIFF_FILE, NULL);
			file->limits = *limits;
			file->root = g_strdup(repo->root);
			file->sha256 = repo->sha256;
			file->status = status_from_letter(fields[4][0]);
			file->old_mode = (guint)g_ascii_strtoull(fields[0], NULL, 8);
			file->new_mode = (guint)g_ascii_strtoull(fields[1], NULL, 8);
			file->old_oid = g_strdup(fields[2]);
			file->new_oid = g_strdup(fields[3]);
			if (file->status != AI_DIFF_ADDED)
				file->old_path = g_strdup(g_ptr_array_index(parts, i + 1));
			if (two)
				file->new_path = g_strdup(g_ptr_array_index(parts, i + 2));
			else if (file->status != AI_DIFF_DELETED)
				file->new_path = g_strdup(g_ptr_array_index(parts, i + 1));
			i += two ? 2 : 1;
			g_ptr_array_add(self->files, file);
			g_hash_table_insert(by_path, (gpointer)ai_diff_file_get_path(file), file);
		}
		else
		{
			/* "12\t3\tpath", or "12\t3\t" and then two paths. */
			const gchar *second = strchr(part, '\t');
			const gchar *third = second != NULL ? strchr(second + 1, '\t') : NULL;
			const gchar *path;
			AiDiffFile *file;

			if (third == NULL)
				break;
			path = third + 1;
			if (*path == '\0')
			{
				if (i + 2 >= parts->len)
					break;
				path = g_ptr_array_index(parts, i + 2);
				i += 2;
			}
			file = g_hash_table_lookup(by_path, path);
			if (file == NULL)
				continue;
			file->binary = *part == '-';
			file->additions = (guint)g_ascii_strtoull(part, NULL, 10);
			file->deletions = (guint)g_ascii_strtoull(second + 1, NULL, 10);
		}
	}
	return g_steal_pointer(&self);
}

/**
 * ai_diff_get_title:
 * @self: a diff
 *
 * Returns: (transfer none): what is compared, for a heading
 */
const gchar *
ai_diff_get_title(AiDiff *self)
{
	g_return_val_if_fail(AI_IS_DIFF(self), NULL);
	return self->title;
}

/**
 * ai_diff_get_n_files:
 * @self: a diff
 *
 * Returns: how many files changed
 */
guint
ai_diff_get_n_files(AiDiff *self)
{
	g_return_val_if_fail(AI_IS_DIFF(self), 0);
	return self->files->len;
}

/**
 * ai_diff_get_file:
 * @self: a diff
 * @index_: which one
 *
 * Returns: (transfer none) (nullable): that file
 */
AiDiffFile *
ai_diff_get_file(AiDiff *self, guint index_)
{
	g_return_val_if_fail(AI_IS_DIFF(self), NULL);
	return index_ < self->files->len ? g_ptr_array_index(self->files, index_) : NULL;
}

/**
 * ai_diff_find_file:
 * @self: a diff
 * @path: (type filename): a path, new or old
 *
 * Returns: (transfer none) (nullable): the file at that path
 */
AiDiffFile *
ai_diff_find_file(AiDiff *self, const gchar *path)
{
	guint i;

	g_return_val_if_fail(AI_IS_DIFF(self), NULL);
	for (i = 0; i < self->files->len; i++)
		if (g_strcmp0(((AiDiffFile *)g_ptr_array_index(self->files, i))->new_path, path) == 0)
			return g_ptr_array_index(self->files, i);
	for (i = 0; i < self->files->len; i++)
		if (g_strcmp0(((AiDiffFile *)g_ptr_array_index(self->files, i))->old_path, path) == 0)
			return g_ptr_array_index(self->files, i);
	return NULL;
}

/**
 * ai_diff_get_additions:
 * @self: a diff
 *
 * Returns: lines added in all files
 */
guint
ai_diff_get_additions(AiDiff *self)
{
	guint i, count = 0;

	g_return_val_if_fail(AI_IS_DIFF(self), 0);
	for (i = 0; i < self->files->len; i++)
		count += ((AiDiffFile *)g_ptr_array_index(self->files, i))->additions;
	return count;
}

/**
 * ai_diff_get_deletions:
 * @self: a diff
 *
 * Returns: lines removed in all files
 */
guint
ai_diff_get_deletions(AiDiff *self)
{
	guint i, count = 0;

	g_return_val_if_fail(AI_IS_DIFF(self), 0);
	for (i = 0; i < self->files->len; i++)
		count += ((AiDiffFile *)g_ptr_array_index(self->files, i))->deletions;
	return count;
}

/**
 * ai_diff_get_is_truncated:
 * @self: a diff
 *
 * Returns: whether there were more files than are listed
 */
gboolean
ai_diff_get_is_truncated(AiDiff *self)
{
	g_return_val_if_fail(AI_IS_DIFF(self), FALSE);
	return self->truncated;
}

/**
 * ai_diff_dup_summary:
 * @self: a diff
 *
 * Returns: (transfer full): such as `3 files  +21-6`
 */
gchar *
ai_diff_dup_summary(AiDiff *self)
{
	g_return_val_if_fail(AI_IS_DIFF(self), NULL);
	if (self->files->len == 0)
		return g_strdup("No changes");
	return g_strdup_printf("%u%s %s  +%u-%u", self->files->len, self->truncated ? "+" : "",
	                       self->files->len == 1 ? "file" : "files",
	                       ai_diff_get_additions(self), ai_diff_get_deletions(self));
}

/* ---- all files ---------------------------------------------------------- */

typedef struct
{
	GPtrArray *files;    /* those to load */
	GPtrArray *bodies;   /* theirs, once loaded */
} Batch;

static void
batch_free(gpointer data)
{
	Batch *batch = data;

	g_ptr_array_unref(batch->files);
	g_clear_pointer(&batch->bodies, g_ptr_array_unref);
	g_free(batch);
}

/* Chosen on the caller's thread: a worker must not look at a file's lines
 * while the caller may be setting them. */
static Batch *
batch_new(AiDiff *self, guint max_lines)
{
	Batch *batch = g_new0(Batch, 1);
	guint i, lines = 0;

	batch->files = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < self->files->len; i++)
	{
		AiDiffFile *file = g_ptr_array_index(self->files, i);

		lines += file->additions + file->deletions;
		if (max_lines != 0 && lines > max_lines)
			break;
		if (file->body == NULL)
			g_ptr_array_add(batch->files, g_object_ref(file));
	}
	return batch;
}

static gboolean
batch_load(Batch *batch, GCancellable *cancellable, GError **error)
{
	guint i;

	batch->bodies = g_ptr_array_new_with_free_func(body_free);
	for (i = 0; i < batch->files->len; i++)
	{
		Body *body = load_body(g_ptr_array_index(batch->files, i), cancellable, error);

		if (body == NULL)
			return FALSE;
		g_ptr_array_add(batch->bodies, body);
	}
	return TRUE;
}

static void
batch_apply(Batch *batch)
{
	guint i;

	g_ptr_array_set_free_func(batch->bodies, NULL);
	for (i = 0; i < batch->bodies->len; i++)
		file_take_body(g_ptr_array_index(batch->files, i), g_ptr_array_index(batch->bodies, i));
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Batch, batch_free)

/**
 * ai_diff_load_all:
 * @self: a diff
 * @max_lines: stop before a file that would go past this many lines in
 *   all; 0 for no limit
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Loads the files in order. Blocks, and sets them on the calling thread.
 *
 * Returns: whether it worked; files past @max_lines are simply not loaded
 */
gboolean
ai_diff_load_all(AiDiff *self, guint max_lines, GCancellable *cancellable, GError **error)
{
	g_autoptr(Batch) batch = NULL;

	g_return_val_if_fail(AI_IS_DIFF(self), FALSE);
	batch = batch_new(self, max_lines);
	if (!batch_load(batch, cancellable, error))
		return FALSE;
	batch_apply(batch);
	return TRUE;
}

static gpointer
do_load_all(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	Batch **batch = data;

	(void)source;
	return batch_load(*batch, cancellable, error) ? g_steal_pointer(batch) : NULL;
}

static void
batch_slot_free(gpointer data)
{
	Batch **batch = data;

	g_clear_pointer(batch, batch_free);
	g_free(batch);
}

/**
 * ai_diff_load_all_async:
 * @self: a diff
 * @max_lines: as for ai_diff_load_all()
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_diff_load_all() on a worker; the lines appear in
 * ai_diff_load_all_finish().
 */
void
ai_diff_load_all_async(AiDiff *self, guint max_lines, GCancellable *cancellable, GAsyncReadyCallback callback,
                       gpointer user_data)
{
	Batch **batch;

	g_return_if_fail(AI_IS_DIFF(self));
	batch = g_new0(Batch *, 1);
	*batch = batch_new(self, max_lines);
	ai_vcs_run_async(self, ai_diff_load_all_async, do_load_all, batch, batch_slot_free, batch_free, cancellable,
	                 callback, user_data);
}

/**
 * ai_diff_load_all_finish:
 * @self: a diff
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it worked
 */
gboolean
ai_diff_load_all_finish(AiDiff *self, GAsyncResult *result, GError **error)
{
	g_autoptr(Batch) batch = ai_vcs_run_finish(self, ai_diff_load_all_async, result, error);

	if (batch == NULL)
		return FALSE;
	batch_apply(batch);
	return TRUE;
}
