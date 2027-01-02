/*
 * ai-review.c - Comments on a diff, that survive the diff changing
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A comment remembers the lines it was made on and a few around them, not
 * only their numbers. When the file changes the same lines are looked for
 * again; when they are gone the comment says so and keeps what it quoted.
 *
 * The comments belong to the thread that uses the object. Saving copies
 * them first and writes on a worker; loading parses on a worker and sets
 * them in the finish function.
 */

#include "vcs/ai-review.h"
#include "vcs/ai-vcs-private.h"

#include "core/ai-json-util.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <json-glib/json-glib.h>

#define AROUND (3)
#define MAX_RANGE (500)
#define MAX_COMMENTS (1000)
#define MAX_FILE (16 * 1024 * 1024)

struct _AiReviewComment
{
	GObject      parent_instance;
	gchar       *id;
	gchar       *path;
	AiDiffSide   side;
	guint        start;
	guint        end;
	gchar       *body;
	gchar       *quoted;    /* the lines, joined by newlines */
	gchar       *before;    /* up to AROUND lines above */
	gchar       *after;     /* and below */
	gboolean     outdated;
};
/**
 * AiReviewComment:
 *
 * One comment and the lines it was made on.
 */
G_DEFINE_TYPE(AiReviewComment, ai_review_comment, G_TYPE_OBJECT)

static void
ai_review_comment_finalize(GObject *object)
{
	AiReviewComment *self = AI_REVIEW_COMMENT(object);

	g_free(self->id);
	g_free(self->path);
	g_free(self->body);
	g_free(self->quoted);
	g_free(self->before);
	g_free(self->after);
	G_OBJECT_CLASS(ai_review_comment_parent_class)->finalize(object);
}

static void
ai_review_comment_class_init(AiReviewCommentClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_review_comment_finalize;
}

static void
ai_review_comment_init(AiReviewComment *self)
{
	(void)self;
}

/**
 * ai_review_comment_get_id:
 * @self: a comment
 *
 * Returns: (transfer none): its id
 */
const gchar *
ai_review_comment_get_id(AiReviewComment *self)
{
	g_return_val_if_fail(AI_IS_REVIEW_COMMENT(self), NULL);
	return self->id;
}

/**
 * ai_review_comment_get_path:
 * @self: a comment
 *
 * Returns: (transfer none) (type filename): the file it is on
 */
const gchar *
ai_review_comment_get_path(AiReviewComment *self)
{
	g_return_val_if_fail(AI_IS_REVIEW_COMMENT(self), NULL);
	return self->path;
}

/**
 * ai_review_comment_get_side:
 * @self: a comment
 *
 * Returns: whose line numbers it has
 */
AiDiffSide
ai_review_comment_get_side(AiReviewComment *self)
{
	g_return_val_if_fail(AI_IS_REVIEW_COMMENT(self), AI_DIFF_SIDE_NEW);
	return self->side;
}

/**
 * ai_review_comment_get_start:
 * @self: a comment
 *
 * Returns: the first line it is on, where it was last found
 */
guint
ai_review_comment_get_start(AiReviewComment *self)
{
	g_return_val_if_fail(AI_IS_REVIEW_COMMENT(self), 0);
	return self->start;
}

/**
 * ai_review_comment_get_end:
 * @self: a comment
 *
 * Returns: the last line it is on
 */
guint
ai_review_comment_get_end(AiReviewComment *self)
{
	g_return_val_if_fail(AI_IS_REVIEW_COMMENT(self), 0);
	return self->end;
}

/**
 * ai_review_comment_get_body:
 * @self: a comment
 *
 * Returns: (transfer none): what was written
 */
const gchar *
ai_review_comment_get_body(AiReviewComment *self)
{
	g_return_val_if_fail(AI_IS_REVIEW_COMMENT(self), NULL);
	return self->body;
}

/**
 * ai_review_comment_get_quoted:
 * @self: a comment
 *
 * Returns: (transfer none): the lines it was made on
 */
const gchar *
ai_review_comment_get_quoted(AiReviewComment *self)
{
	g_return_val_if_fail(AI_IS_REVIEW_COMMENT(self), NULL);
	return self->quoted;
}

/**
 * ai_review_comment_get_is_outdated:
 * @self: a comment
 *
 * Returns: whether its lines are no longer in the diff
 */
gboolean
ai_review_comment_get_is_outdated(AiReviewComment *self)
{
	g_return_val_if_fail(AI_IS_REVIEW_COMMENT(self), FALSE);
	return self->outdated;
}

/* ================================================================
 * AiReview
 * ================================================================ */

struct _AiReview
{
	GObject     parent_instance;
	gchar      *id;
	gchar      *directory;
	gchar      *summary;
	GPtrArray  *comments;
};

static GType
ai_review_get_item_type(GListModel *model)
{
	(void)model;
	return AI_TYPE_REVIEW_COMMENT;
}

static guint
ai_review_get_n_items(GListModel *model)
{
	return AI_REVIEW(model)->comments->len;
}

static gpointer
ai_review_get_item(GListModel *model, guint position)
{
	AiReview *self = AI_REVIEW(model);

	return position < self->comments->len ? g_object_ref(g_ptr_array_index(self->comments, position)) : NULL;
}

static void
ai_review_list_model_init(GListModelInterface *iface)
{
	iface->get_item_type = ai_review_get_item_type;
	iface->get_n_items = ai_review_get_n_items;
	iface->get_item = ai_review_get_item;
}

/**
 * AiReview:
 *
 * Comments on a diff, kept across edits and restarts.
 */
G_DEFINE_TYPE_WITH_CODE(AiReview, ai_review, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, ai_review_list_model_init))

enum
{
	PROP_0,
	PROP_ID,
	PROP_DIRECTORY,
	PROP_SUMMARY,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

static void
ai_review_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiReview *self = AI_REVIEW(object);

	switch (id)
	{
		case PROP_ID: g_value_set_string(value, self->id); break;
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_SUMMARY: g_value_set_string(value, self->summary); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_review_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiReview *self = AI_REVIEW(object);

	switch (id)
	{
		case PROP_ID: self->id = g_value_dup_string(value); break;
		case PROP_DIRECTORY: self->directory = g_value_dup_string(value); break;
		case PROP_SUMMARY: ai_review_set_summary(self, g_value_get_string(value)); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_review_finalize(GObject *object)
{
	AiReview *self = AI_REVIEW(object);

	g_free(self->id);
	g_free(self->directory);
	g_free(self->summary);
	g_ptr_array_unref(self->comments);
	G_OBJECT_CLASS(ai_review_parent_class)->finalize(object);
}

static void
ai_review_class_init(AiReviewClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = ai_review_get_property;
	object_class->set_property = ai_review_set_property;
	object_class->finalize = ai_review_finalize;
	/**
	 * AiReview:id:
	 *
	 * What the review is of: a session id, or a pull request's URL.
	 */
	properties[PROP_ID] = g_param_spec_string("id", "Id", "What the review is of", "",
	                                          G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	/**
	 * AiReview:directory:
	 *
	 * Where reviews are kept; %NULL for the user's state directory.
	 */
	properties[PROP_DIRECTORY] = g_param_spec_string("directory", "Directory", "Where reviews are kept", NULL,
	                                                 G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	/**
	 * AiReview:summary:
	 *
	 * A comment on the whole.
	 */
	properties[PROP_SUMMARY] = g_param_spec_string("summary", "Summary", "A comment on the whole", "",
	                                               G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_review_init(AiReview *self)
{
	self->summary = g_strdup("");
	self->comments = g_ptr_array_new_with_free_func(g_object_unref);
}

/**
 * ai_review_new:
 * @id: what the review is of: a session id, a pull request's URL
 *
 * Creates an empty review. ai_review_load_async() brings back the one that
 * was saved for @id.
 *
 * Returns: (transfer full): a review
 */
AiReview *
ai_review_new(const gchar *id)
{
	g_return_val_if_fail(id != NULL && *id != '\0', NULL);
	return g_object_new(AI_TYPE_REVIEW, "id", id, NULL);
}

/**
 * ai_review_copy:
 * @self: a review
 *
 * For a worker, which must not read a review somebody is still writing.
 *
 * Returns: (transfer full): the same comments in objects of their own
 */
AiReview *
ai_review_copy(AiReview *self)
{
	AiReview *copy;
	guint i;

	g_return_val_if_fail(AI_IS_REVIEW(self), NULL);
	copy = g_object_new(AI_TYPE_REVIEW, "id", self->id, "directory", self->directory, "summary", self->summary, NULL);
	for (i = 0; i < self->comments->len; i++)
	{
		const AiReviewComment *from = g_ptr_array_index(self->comments, i);
		AiReviewComment *to = g_object_new(AI_TYPE_REVIEW_COMMENT, NULL);

		to->id = g_strdup(from->id);
		to->path = g_strdup(from->path);
		to->side = from->side;
		to->start = from->start;
		to->end = from->end;
		to->body = g_strdup(from->body);
		to->quoted = g_strdup(from->quoted);
		to->before = g_strdup(from->before);
		to->after = g_strdup(from->after);
		to->outdated = from->outdated;
		g_ptr_array_add(copy->comments, to);
	}
	return copy;
}

/**
 * ai_review_get_id:
 * @self: a review
 *
 * Returns: (transfer none): what it is of
 */
const gchar *
ai_review_get_id(AiReview *self)
{
	g_return_val_if_fail(AI_IS_REVIEW(self), NULL);
	return self->id;
}

/**
 * ai_review_get_summary:
 * @self: a review
 *
 * Returns: (transfer none): the comment on the whole, possibly empty
 */
const gchar *
ai_review_get_summary(AiReview *self)
{
	g_return_val_if_fail(AI_IS_REVIEW(self), NULL);
	return self->summary;
}

/**
 * ai_review_set_summary:
 * @self: a review
 * @summary: (nullable): a comment on the whole
 *
 * Sets the comment on the whole, which is posted above those on lines.
 */
void
ai_review_set_summary(AiReview *self, const gchar *summary)
{
	g_autofree gchar *valid = g_utf8_make_valid(summary != NULL ? summary : "", -1);

	g_return_if_fail(AI_IS_REVIEW(self));
	if (g_strcmp0(valid, self->summary) == 0)
		return;
	g_free(self->summary);
	self->summary = g_steal_pointer(&valid);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_SUMMARY]);
}

/* ---- finding lines ------------------------------------------------------ */

typedef struct
{
	guint         number;
	const gchar  *text;
} Shown;

/* The lines of one side that the diff shows, in order. */
static GArray *
shown_lines(AiDiffFile *file, AiDiffSide side)
{
	GArray *lines = g_array_new(FALSE, FALSE, sizeof(Shown));
	guint i;

	for (i = 0; i < ai_diff_file_get_n_lines(file); i++)
	{
		guint old_number, new_number;
		Shown line;

		ai_diff_file_get_line(file, i, NULL, &old_number, &new_number, &line.text, NULL);
		line.number = side == AI_DIFF_SIDE_OLD ? old_number : new_number;
		if (line.number != 0)
			g_array_append_val(lines, line);
	}
	return lines;
}

static gchar *
join_range(GArray *lines, gint from, gint to)
{
	GString *text = g_string_new(NULL);
	gint i;

	for (i = MAX(from, 0); i < to && i < (gint)lines->len; i++)
	{
		if (text->len > 0 || i > MAX(from, 0))
			g_string_append_c(text, '\n');
		g_string_append(text, g_array_index(lines, Shown, i).text);
	}
	return g_string_free(text, FALSE);
}

/* How many of @wanted's lines are where they were, counted from the end
 * nearest the comment. */
static guint
matching(GArray *lines, gint at, gint step, const gchar *wanted)
{
	g_auto(GStrv) parts = *wanted != '\0' ? g_strsplit(wanted, "\n", -1) : g_new0(gchar *, 1);
	gint n = (gint)g_strv_length(parts), i;
	guint count = 0;

	for (i = 0; i < n; i++)
	{
		gint index = at + step * i;
		const gchar *part = parts[step > 0 ? i : n - 1 - i];

		if (index >= 0 && index < (gint)lines->len && g_str_equal(g_array_index(lines, Shown, index).text, part))
			count++;
	}
	return count;
}

static guint
distance(guint a, guint b)
{
	return a > b ? a - b : b - a;
}

/**
 * ai_review_add:
 * @self: a review
 * @file: a file of the diff that is shown, loaded
 * @side: whose line numbers @start and @end are
 * @start: the first line
 * @end: the last line, or 0 for only @start
 * @body: what to say
 * @error: return location for an error
 *
 * Comments on lines the diff shows. Call ai_review_save_async() to keep it.
 *
 * Returns: (transfer none) (nullable): the comment
 */
AiReviewComment *
ai_review_add(
	AiReview     *self,
	AiDiffFile   *file,
	AiDiffSide    side,
	guint         start,
	guint         end,
	const gchar  *body,
	GError      **error
){
	g_autoptr(GArray) lines = NULL;
	AiReviewComment *comment;
	const gchar *path;
	guint first, last, i;

	g_return_val_if_fail(AI_IS_REVIEW(self), NULL);
	g_return_val_if_fail(AI_IS_DIFF_FILE(file), NULL);
	if (end == 0)
		end = start;
	if (body == NULL || *body == '\0' || start == 0 || end < start || end - start >= MAX_RANGE ||
	    self->comments->len >= MAX_COMMENTS)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		                    "A comment needs text and a range of at most 500 lines");
		return NULL;
	}
	lines = shown_lines(file, side);
	for (first = 0; first < lines->len && g_array_index(lines, Shown, first).number != start; first++);
	last = first + (end - start);
	for (i = first; i <= last && i < lines->len; i++)
		if (g_array_index(lines, Shown, i).number != start + (i - first))
			break;
	if (i <= last)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The diff does not show lines %u to %u on that side",
		            start, end);
		return NULL;
	}
	path = side == AI_DIFF_SIDE_OLD ? ai_diff_file_get_old_path(file) : ai_diff_file_get_new_path(file);
	comment = g_object_new(AI_TYPE_REVIEW_COMMENT, NULL);
	comment->id = g_uuid_string_random();
	comment->path = g_strdup(path != NULL ? path : ai_diff_file_get_path(file));
	comment->side = side;
	comment->start = start;
	comment->end = end;
	comment->body = g_utf8_make_valid(body, -1);
	comment->quoted = join_range(lines, (gint)first, (gint)last + 1);
	comment->before = join_range(lines, (gint)first - AROUND, (gint)first);
	comment->after = join_range(lines, (gint)last + 1, (gint)last + 1 + AROUND);
	g_ptr_array_add(self->comments, comment);
	g_list_model_items_changed(G_LIST_MODEL(self), self->comments->len - 1, 0, 1);
	return comment;
}

static gint
find_comment(AiReview *self, const gchar *id)
{
	guint i;

	for (i = 0; i < self->comments->len; i++)
		if (g_strcmp0(((AiReviewComment *)g_ptr_array_index(self->comments, i))->id, id) == 0)
			return (gint)i;
	return -1;
}

/**
 * ai_review_edit:
 * @self: a review
 * @comment_id: a comment's id
 * @body: what it says now
 *
 * Returns: whether there is such a comment and @body is not empty
 */
gboolean
ai_review_edit(AiReview *self, const gchar *comment_id, const gchar *body)
{
	AiReviewComment *comment;
	gint at;

	g_return_val_if_fail(AI_IS_REVIEW(self), FALSE);
	at = find_comment(self, comment_id);
	if (at < 0 || body == NULL || *body == '\0')
		return FALSE;
	comment = g_ptr_array_index(self->comments, at);
	g_free(comment->body);
	comment->body = g_utf8_make_valid(body, -1);
	g_list_model_items_changed(G_LIST_MODEL(self), (guint)at, 1, 1);
	return TRUE;
}

/**
 * ai_review_remove:
 * @self: a review
 * @comment_id: a comment's id
 *
 * Returns: whether there was such a comment
 */
gboolean
ai_review_remove(AiReview *self, const gchar *comment_id)
{
	gint at;

	g_return_val_if_fail(AI_IS_REVIEW(self), FALSE);
	at = find_comment(self, comment_id);
	if (at < 0)
		return FALSE;
	g_ptr_array_remove_index(self->comments, (guint)at);
	g_list_model_items_changed(G_LIST_MODEL(self), (guint)at, 1, 0);
	return TRUE;
}

/**
 * ai_review_clear:
 * @self: a review
 *
 * Removes every comment and the summary, as after they were sent.
 */
void
ai_review_clear(AiReview *self)
{
	guint count;

	g_return_if_fail(AI_IS_REVIEW(self));
	count = self->comments->len;
	g_ptr_array_set_size(self->comments, 0);
	if (count > 0)
		g_list_model_items_changed(G_LIST_MODEL(self), 0, count, 0);
	ai_review_set_summary(self, NULL);
}

/**
 * ai_review_get_n_comments:
 * @self: a review
 *
 * Returns: how many comments it has
 */
guint
ai_review_get_n_comments(AiReview *self)
{
	g_return_val_if_fail(AI_IS_REVIEW(self), 0);
	return self->comments->len;
}

/**
 * ai_review_get_comment:
 * @self: a review
 * @index_: which one
 *
 * Returns: (transfer none) (nullable): that comment
 */
AiReviewComment *
ai_review_get_comment(AiReview *self, guint index_)
{
	g_return_val_if_fail(AI_IS_REVIEW(self), NULL);
	return index_ < self->comments->len ? g_ptr_array_index(self->comments, index_) : NULL;
}

/* Where the comment's lines are now; FALSE when they are nowhere. */
static gboolean
locate(AiReviewComment *comment, AiDiffFile *file)
{
	g_autoptr(GArray) lines = shown_lines(file, comment->side);
	g_auto(GStrv) wanted = g_strsplit(comment->quoted, "\n", -1);
	gint n = (gint)g_strv_length(wanted), best = -1, i, k;
	guint best_score = 0;

	/* An empty line splits into no parts at all. */
	if (n == 0)
		n = 1;
	for (i = 0; i + n <= (gint)lines->len; i++)
	{
		guint score;

		for (k = 0; k < n; k++)
			if (!g_str_equal(g_array_index(lines, Shown, i + k).text, wanted[k] != NULL ? wanted[k] : "") ||
			    g_array_index(lines, Shown, i + k).number != g_array_index(lines, Shown, i).number + (guint)k)
				break;
		if (k < n)
			continue;
		score = 1 + matching(lines, i - 1, -1, comment->before) + matching(lines, i + n, 1, comment->after);
		if (score > best_score ||
		    (score == best_score && distance(g_array_index(lines, Shown, i).number, comment->start) <
		                            distance(g_array_index(lines, Shown, best).number, comment->start)))
		{
			best = i;
			best_score = score;
		}
	}
	if (best < 0)
		return FALSE;
	comment->start = g_array_index(lines, Shown, best).number;
	comment->end = comment->start + (guint)n - 1;
	return TRUE;
}

/**
 * ai_review_reanchor:
 * @self: a review
 * @diff: the diff as it is now
 *
 * Finds each comment's lines again: by what they say, then by their
 * surroundings, then by the nearest place. A comment whose lines are gone
 * becomes outdated and keeps what it quoted; one whose file is not loaded
 * is left as it is.
 *
 * Returns: how many comments are outdated
 */
guint
ai_review_reanchor(AiReview *self, AiDiff *diff)
{
	guint i, outdated = 0;

	g_return_val_if_fail(AI_IS_REVIEW(self), 0);
	g_return_val_if_fail(AI_IS_DIFF(diff), 0);
	for (i = 0; i < self->comments->len; i++)
	{
		AiReviewComment *comment = g_ptr_array_index(self->comments, i);
		AiDiffFile *file = ai_diff_find_file(diff, comment->path);
		guint start = comment->start;
		gboolean was = comment->outdated;

		if (file != NULL && !ai_diff_file_get_is_loaded(file))
		{
			outdated += comment->outdated;
			continue;
		}
		comment->outdated = file == NULL || !locate(comment, file);
		outdated += comment->outdated;
		if (was != comment->outdated || start != comment->start)
			g_list_model_items_changed(G_LIST_MODEL(self), i, 1, 1);
	}
	return outdated;
}

/**
 * ai_review_reanchor_file:
 * @self: a review
 * @file: one file as it is now
 *
 * ai_review_reanchor() for the comments on that file, and no other: for
 * comments on a file that is read and not on a diff, whose lines are those
 * of `ai_diff_new_from_texts(path, "", text, 0, FALSE)`.
 *
 * Returns: how many of its comments are outdated
 *
 * Since: 0.33.0
 */
guint
ai_review_reanchor_file(AiReview *self, AiDiffFile *file)
{
	guint i, outdated = 0;

	g_return_val_if_fail(AI_IS_REVIEW(self), 0);
	g_return_val_if_fail(AI_IS_DIFF_FILE(file), 0);
	for (i = 0; i < self->comments->len; i++)
	{
		AiReviewComment *comment = g_ptr_array_index(self->comments, i);
		guint start = comment->start;
		gboolean was = comment->outdated;

		if (g_strcmp0(comment->path, ai_diff_file_get_path(file)) != 0 || !ai_diff_file_get_is_loaded(file))
			continue;
		comment->outdated = !locate(comment, file);
		outdated += comment->outdated;
		if (was != comment->outdated || start != comment->start)
			g_list_model_items_changed(G_LIST_MODEL(self), i, 1, 1);
	}
	return outdated;
}

/* A fence longer than any run of backticks inside. */
static gchar *
fence_for(const gchar *text)
{
	gsize longest = 2, run = 0;

	for (; *text != '\0'; text++)
	{
		run = *text == '`' ? run + 1 : 0;
		longest = MAX(longest, run);
	}
	return g_strnfill(longest + 1, '`');
}

static gint
compare_comments(gconstpointer a, gconstpointer b)
{
	const AiReviewComment *left = *(AiReviewComment *const *)a;
	const AiReviewComment *right = *(AiReviewComment *const *)b;
	gint order = strcmp(left->path, right->path);

	return order != 0 ? order : left->start < right->start ? -1 : left->start > right->start;
}

/**
 * ai_review_dup_prompt:
 * @self: a review
 *
 * Every comment in one message for the agent: where it is, the lines it is
 * about, and what was said, by file and line.
 *
 * Returns: (transfer full) (nullable): the message, or %NULL when there is
 *   nothing to say
 */
gchar *
ai_review_dup_prompt(AiReview *self)
{
	g_autoptr(GPtrArray) sorted = NULL;
	GString *text;
	guint i;

	g_return_val_if_fail(AI_IS_REVIEW(self), NULL);
	if (self->comments->len == 0 && *self->summary == '\0')
		return NULL;
	text = g_string_new("Address this review.\n");
	if (*self->summary != '\0')
		g_string_append_printf(text, "\n%s\n", self->summary);
	sorted = g_ptr_array_new();
	for (i = 0; i < self->comments->len; i++)
		g_ptr_array_add(sorted, g_ptr_array_index(self->comments, i));
	g_ptr_array_sort(sorted, compare_comments);
	for (i = 0; i < sorted->len; i++)
	{
		const AiReviewComment *comment = g_ptr_array_index(sorted, i);
		g_autofree gchar *path = ai_vcs_display_path(comment->path);
		g_autofree gchar *fence = fence_for(comment->quoted);

		g_string_append_printf(text, "\n%u. %s:%u", i + 1, path, comment->start);
		if (comment->end != comment->start)
			g_string_append_printf(text, "-%u", comment->end);
		if (comment->side == AI_DIFF_SIDE_OLD)
			g_string_append(text, " (before the change)");
		if (comment->outdated)
			g_string_append(text, " (these lines have changed since)");
		g_string_append_printf(text, "\n%s\n%s\n%s\n%s\n", fence, comment->quoted, fence, comment->body);
	}
	return g_string_free(text, FALSE);
}

/* ---- keeping it ------------------------------------------------------------ */

static gchar *
review_path(AiReview *self)
{
	g_autofree gchar *directory = ai_vcs_state_dir(self->directory, "reviews");
	g_autofree gchar *name = ai_vcs_ref_component(self->id);
	g_autofree gchar *leaf = g_strconcat(name, ".json", NULL);

	return g_build_filename(directory, leaf, NULL);
}

static gchar *
serialize(AiReview *self)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	guint i;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "version");
	json_builder_add_int_value(builder, 1);
	json_builder_set_member_name(builder, "id");
	json_builder_add_string_value(builder, self->id);
	json_builder_set_member_name(builder, "summary");
	json_builder_add_string_value(builder, self->summary);
	json_builder_set_member_name(builder, "comments");
	json_builder_begin_array(builder);
	for (i = 0; i < self->comments->len; i++)
	{
		const AiReviewComment *comment = g_ptr_array_index(self->comments, i);
		g_autofree gchar *path = ai_vcs_escape_path(comment->path);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "id");
		json_builder_add_string_value(builder, comment->id);
		json_builder_set_member_name(builder, "path");
		json_builder_add_string_value(builder, path);
		json_builder_set_member_name(builder, "side");
		json_builder_add_string_value(builder, comment->side == AI_DIFF_SIDE_OLD ? "old" : "new");
		json_builder_set_member_name(builder, "start");
		json_builder_add_int_value(builder, comment->start);
		json_builder_set_member_name(builder, "end");
		json_builder_add_int_value(builder, comment->end);
		json_builder_set_member_name(builder, "body");
		json_builder_add_string_value(builder, comment->body);
		json_builder_set_member_name(builder, "quoted");
		json_builder_add_string_value(builder, comment->quoted);
		json_builder_set_member_name(builder, "before");
		json_builder_add_string_value(builder, comment->before);
		json_builder_set_member_name(builder, "after");
		json_builder_add_string_value(builder, comment->after);
		json_builder_set_member_name(builder, "outdated");
		json_builder_add_boolean_value(builder, comment->outdated);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	json_generator_set_pretty(generator, TRUE);
	return json_generator_to_data(generator, NULL);
}

typedef struct
{
	gchar   *path;
	gchar   *text;
	guint    count;
	gboolean saves;         /* and is or was the newest save of its file */
} Kept;

/*
 * Saves run on workers, several at once, and would finish in any order: an
 * older one that is last would take the newest comment away again. So the
 * newest save of each file is listed here, by path, from the moment it was
 * asked for until it is done. Only that one writes, and a load takes what it
 * is about to write. The Kept is borrowed; kept_free() takes it out.
 */
static GMutex      newest_lock;
static GHashTable *newest;
static GMutex      write_lock;          /* held over the check and the write; taken first */

static void
kept_free(gpointer data)
{
	Kept *kept = data;

	if (kept->saves)
	{
		g_mutex_lock(&newest_lock);
		if (g_hash_table_lookup(newest, kept->path) == kept)
			g_hash_table_remove(newest, kept->path);
		g_mutex_unlock(&newest_lock);
	}
	g_free(kept->path);
	g_free(kept->text);
	g_free(kept);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Kept, kept_free)

static Kept *
kept_new(AiReview *self, gboolean contents)
{
	Kept *kept = g_new0(Kept, 1);

	kept->path = review_path(self);
	kept->count = self->comments->len + (*self->summary != '\0');
	if (contents)
	{
		kept->text = serialize(self);
		g_mutex_lock(&newest_lock);
		if (newest == NULL)
			newest = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
		kept->saves = TRUE;
		g_hash_table_replace(newest, g_strdup(kept->path), kept);
		g_mutex_unlock(&newest_lock);
	}
	return kept;
}

static gboolean
is_newest(Kept *kept)
{
	gboolean is;

	g_mutex_lock(&newest_lock);
	is = g_hash_table_lookup(newest, kept->path) == kept;
	g_mutex_unlock(&newest_lock);
	return is;
}

/* What is about to be written to a file, or NULL. */
static GBytes *
dup_unwritten(const gchar *path)
{
	GBytes *bytes = NULL;
	Kept *kept;

	g_mutex_lock(&newest_lock);
	if (newest != NULL && (kept = g_hash_table_lookup(newest, path)) != NULL)
		bytes = g_bytes_new(kept->text, strlen(kept->text));
	g_mutex_unlock(&newest_lock);
	return bytes;
}

static gpointer
do_save(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	Kept *kept = data;
	g_autofree gchar *directory = g_path_get_dirname(kept->path);
	g_autoptr(GMutexLocker) locker = NULL;

	(void)source;
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	locker = g_mutex_locker_new(&write_lock);
	/* A newer one writes this too, or has. */
	if (!is_newest(kept))
		return GINT_TO_POINTER(TRUE);
	if (kept->count == 0)
	{
		/* An empty review is no review. */
		if (g_unlink(kept->path) != 0 && errno != ENOENT)
		{
			g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot remove %s", kept->path);
			return NULL;
		}
		return GINT_TO_POINTER(TRUE);
	}
	if (g_mkdir_with_parents(directory, 0700) != 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot create %s", directory);
		return NULL;
	}
	return GINT_TO_POINTER(g_file_set_contents_full(kept->path, kept->text, -1, G_FILE_SET_CONTENTS_CONSISTENT,
	                                                0600, error));
}

/**
 * ai_review_save:
 * @self: a review
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: whether the review is on disk; an empty one is removed
 */
gboolean
ai_review_save(AiReview *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(Kept) kept = NULL;

	g_return_val_if_fail(AI_IS_REVIEW(self), FALSE);
	kept = kept_new(self, TRUE);
	return do_save(self, kept, cancellable, error) != NULL;
}

/**
 * ai_review_save_async:
 * @self: a review
 * @cancellable: (nullable): cancellation
 * @callback: (scope async) (nullable): called when done
 * @user_data: data for @callback
 *
 * Writes the review as it is now, on a worker. Of several saves under way the
 * newest is what stays, whichever object made it, and ai_review_load() sees it
 * before it is written. One that a newer save overtook counts as written.
 */
void
ai_review_save_async(AiReview *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_REVIEW(self));
	ai_vcs_run_async(self, ai_review_save_async, do_save, kept_new(self, TRUE), kept_free, NULL, cancellable,
	                 callback, user_data);
}

/**
 * ai_review_save_finish:
 * @self: a review
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it was written
 */
gboolean
ai_review_save_finish(AiReview *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_review_save_async, result, error) != NULL;
}

/* A new AiReview with what the file holds; nothing at all when there is no
 * file. A comment that makes no sense costs only itself. */
static gpointer
do_load(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	Kept *kept = data;
	g_autoptr(AiReview) loaded = g_object_new(AI_TYPE_REVIEW, "id", "loaded", NULL);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) local = NULL;
	JsonObject *object;
	JsonArray *array;
	const gchar *text;
	gsize length;
	guint i;

	(void)source;
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	bytes = dup_unwritten(kept->path);
	if (bytes == NULL)
		bytes = ai_vcs_read_regular(AT_FDCWD, kept->path, MAX_FILE, &local);
	if (bytes == NULL)
	{
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			return g_steal_pointer(&loaded);
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}
	text = g_bytes_get_data(bytes, &length);
	if (!json_parser_load_from_data(parser, text, (gssize)length, NULL) ||
	    (object = ai_json_root_object(parser)) == NULL || ai_json_get_int(object, "version", 0) != 1)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s is not a review", kept->path);
		return NULL;
	}
	ai_review_set_summary(loaded, ai_json_get_string(object, "summary", ""));
	array = ai_json_get_array(object, "comments");
	for (i = 0; array != NULL && i < MIN(json_array_get_length(array), MAX_COMMENTS); i++)
	{
		JsonObject *item = ai_json_array_get_object(array, i);
		g_autofree gchar *path = ai_vcs_unescape_path(ai_json_get_string(item, "path", NULL));
		const gchar *body = ai_json_get_string(item, "body", "");
		gint64 start = ai_json_get_int(item, "start", 0), end = ai_json_get_int(item, "end", 0);
		AiReviewComment *comment;

		if (path == NULL || *body == '\0' || start < 1 || end < start || end > G_MAXINT32)
			continue;
		comment = g_object_new(AI_TYPE_REVIEW_COMMENT, NULL);
		comment->id = g_strdup(ai_json_get_string(item, "id", NULL));
		if (comment->id == NULL)
			comment->id = g_uuid_string_random();
		comment->path = g_steal_pointer(&path);
		comment->side = g_str_equal(ai_json_get_string(item, "side", "new"), "old") ? AI_DIFF_SIDE_OLD : AI_DIFF_SIDE_NEW;
		comment->start = (guint)start;
		comment->end = (guint)end;
		comment->body = g_strdup(body);
		comment->quoted = g_strdup(ai_json_get_string(item, "quoted", ""));
		comment->before = g_strdup(ai_json_get_string(item, "before", ""));
		comment->after = g_strdup(ai_json_get_string(item, "after", ""));
		comment->outdated = ai_json_get_boolean(item, "outdated", FALSE);
		g_ptr_array_add(loaded->comments, comment);
	}
	return g_steal_pointer(&loaded);
}

static void
take_loaded(AiReview *self, AiReview *loaded)
{
	guint before = self->comments->len;
	GPtrArray *comments = self->comments;

	self->comments = loaded->comments;
	loaded->comments = comments;
	g_list_model_items_changed(G_LIST_MODEL(self), 0, before, self->comments->len);
	ai_review_set_summary(self, loaded->summary);
}

/**
 * ai_review_load:
 * @self: a review
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Replaces the comments with those that were saved. Blocks.
 *
 * Returns: whether it worked; a review that was never saved is empty
 */
gboolean
ai_review_load(AiReview *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(Kept) kept = NULL;
	g_autoptr(AiReview) loaded = NULL;

	g_return_val_if_fail(AI_IS_REVIEW(self), FALSE);
	kept = kept_new(self, FALSE);
	loaded = do_load(self, kept, cancellable, error);
	if (loaded == NULL)
		return FALSE;
	take_loaded(self, loaded);
	return TRUE;
}

/**
 * ai_review_load_async:
 * @self: a review
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_review_load() on a worker; the comments appear in
 * ai_review_load_finish().
 */
void
ai_review_load_async(AiReview *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_REVIEW(self));
	ai_vcs_run_async(self, ai_review_load_async, do_load, kept_new(self, FALSE), kept_free, g_object_unref,
	                 cancellable, callback, user_data);
}

/**
 * ai_review_load_finish:
 * @self: a review
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it worked
 */
gboolean
ai_review_load_finish(AiReview *self, GAsyncResult *result, GError **error)
{
	g_autoptr(AiReview) loaded = ai_vcs_run_finish(self, ai_review_load_async, result, error);

	if (loaded == NULL)
		return FALSE;
	take_loaded(self, loaded);
	return TRUE;
}
