/*
 * ai-tui-page-diff.c - What changed: a turn, the worktree, a branch, a commit
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Files fold; a file's lines are read when it is opened.  The cursor walks
 * the lines themselves, so a comment is made by standing on one, or on the
 * last of several after marking the first.  Comments are an AiReview: they
 * are kept between runs, follow their lines, and go to the agent as one
 * prompt or to a pull request as one review.
 *
 * Arguments: nothing or "turn" (the latest), "turn N" or "N",
 * "uncommitted", "branch [BASE]", "commit ID", "between A B" (two trees or
 * commits), "pr N".  "in=PATH" before any of these, percent-escaped, looks
 * at another worktree.
 */

#include "ai-tui-page-diff.h"
#include "ai-tui-pages-list.h"

#include "vcs/ai-vcs-private.h"

#include <string.h>

#define SPLIT_FROM (120)
#define OPEN_ALL_UP_TO (400)      /* changed lines */

enum { ROW_FILE = 1, ROW_LINE, ROW_COMMENT };

typedef enum
{
	SHOW_LATEST,
	SHOW_TURN,
	SHOW_UNCOMMITTED,
	SHOW_BRANCH,
	SHOW_COMMIT,
	SHOW_BETWEEN,
	SHOW_REQUEST
} Show;

typedef struct
{
	AiTuiBase    base;
	Show         show;
	gint         turn;
	gchar       *from;
	gchar       *to;
	gchar       *directory;
	gchar       *root;
	AiDiff      *diff;
	AiReview    *review;
	gboolean     review_read;  /* kept comments are in it; adding before would lose the new one */
	AiForgeRequest *request;
	AiTuiLayout  layout;
	gboolean     ignore_whitespace;
	guint        context;
	GHashTable  *loading;      /* files being read */
	gchar       *mark;         /* "path:row" where a range began */
	gboolean     opened;       /* the folds were chosen once */
	gint         last_turn;
} DiffPage;

typedef struct
{
	AiDiff         *diff;
	AiForgeRequest *request;
	gchar          *root;
	gint            last_turn;
} Loaded;

static void
loaded_free(gpointer data)
{
	Loaded *loaded = data;

	g_clear_object(&loaded->diff);
	g_clear_object(&loaded->request);
	g_free(loaded->root);
	g_free(loaded);
}

/* ---- drawing, for this page and others --------------------------------- */

typedef struct
{
	AiDiffRendering *rendering;
	AiDiffLayout     layout;
	guint            width;
	gboolean         loaded;
} Drawn;

static void
drawn_free(gpointer data)
{
	Drawn *drawn = data;

	g_clear_object(&drawn->rendering);
	g_free(drawn);
}

static AiDiffLayout
choose_layout(AiTuiLayout layout, guint width)
{
	if (layout == AI_TUI_LAYOUT_AUTO)
		return width >= SPLIT_FROM ? AI_DIFF_LAYOUT_SPLIT : AI_DIFF_LAYOUT_UNIFIED;
	return layout == AI_TUI_LAYOUT_SPLIT && width >= 40 ? AI_DIFF_LAYOUT_SPLIT : AI_DIFF_LAYOUT_UNIFIED;
}

AiDiffRendering *
ai_tui_diff_rendering(gpointer page, AiDiffFile *file, AiTuiLayout layout)
{
	guint width = ai_tui_inner_width(page);
	AiDiffStatus status = ai_diff_file_get_status(file);
	/* a file with one side only would leave half the page empty */
	AiDiffLayout how = status == AI_DIFF_ADDED || status == AI_DIFF_DELETED ? AI_DIFF_LAYOUT_UNIFIED : choose_layout(layout, width);
	gboolean loaded = ai_diff_file_get_is_loaded(file);
	Drawn *drawn = g_object_get_data(G_OBJECT(file), "ai-tui-drawn");

	if (drawn == NULL || drawn->width != width || drawn->layout != how || drawn->loaded != loaded)
	{
		drawn = g_new0(Drawn, 1);
		drawn->width = width;
		drawn->layout = how;
		drawn->loaded = loaded;
		drawn->rendering = ai_diff_render_file(file, how, width);
		g_object_set_data_full(G_OBJECT(file), "ai-tui-drawn", drawn, drawn_free);
	}
	return drawn->rendering;
}

/* The file's own heading is the row that was opened. */
static guint
first_row(AiDiffRendering *rendering)
{
	AiDiffRowKind kind;
	guint row = 0;

	while (ai_diff_rendering_get_row(rendering, row, &kind, NULL, NULL, NULL, NULL, NULL) && kind == AI_DIFF_ROW_FILE)
		row++;
	return row;
}

void
ai_tui_diff_lines(gpointer page, AiDiffFile *file, AiTuiLayout layout, const gchar *key, gint kind)
{
	AiDiffRendering *rendering = ai_tui_diff_rendering(page, file, layout);

	ai_tui_rendered_lines(page, ai_diff_rendering_get_text(rendering), key, kind, file, first_row(rendering), G_MAXUINT);
}

const gchar *
ai_tui_diff_letter(AiDiffFile *file, AiStyleTag *tag)
{
	switch (ai_diff_file_get_status(file))
	{
		case AI_DIFF_ADDED:        *tag = AI_STYLE_ADDED;     return "A";
		case AI_DIFF_DELETED:      *tag = AI_STYLE_REMOVED;   return "D";
		case AI_DIFF_RENAMED:      *tag = AI_STYLE_STATUS;    return "R";
		case AI_DIFF_COPIED:       *tag = AI_STYLE_STATUS;    return "C";
		case AI_DIFF_TYPE_CHANGED: *tag = AI_STYLE_STATUS;    return "T";
		default:                   *tag = AI_STYLE_TOOL_NAME; return "M";
	}
}

void
ai_tui_diff_counts(gpointer page, AiDiffFile *file)
{
	if (ai_diff_file_get_is_binary(file))
	{
		ai_tui_cell(page, AI_TUI_CELL_RIGHT, AI_STYLE_DIM, "binary");
		ai_tui_cell(page, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "");
		return;
	}
	ai_tui_cellf(page, AI_TUI_CELL_RIGHT, AI_STYLE_ADDED, "+%u", ai_diff_file_get_additions(file));
	ai_tui_cellf(page, AI_TUI_CELL_LEFT, AI_STYLE_REMOVED, "-%u", ai_diff_file_get_deletions(file));
}

void
ai_tui_diff_files(gpointer page, AiDiff *diff, AiTuiLayout layout, const gchar *key, gint file_kind, gint line_kind)
{
	guint i;

	for (i = 0; i < ai_diff_get_n_files(diff); i++)
	{
		AiDiffFile *file = ai_diff_get_file(diff, i);
		g_autofree gchar *name = ai_diff_file_dup_display_path(file);
		g_autofree gchar *row = g_strdup_printf("%s %s", key, name);
		const gchar *letter;
		AiStyleTag tag;
		gboolean open = ai_tui_row(page, row, file_kind, g_object_ref(file), g_object_unref, TRUE);

		letter = ai_tui_diff_letter(file, &tag);
		ai_tui_cell(page, AI_TUI_CELL_LEFT, tag, letter);
		ai_tui_cell(page, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_TOOL_TARGET, name);
		ai_tui_diff_counts(page, file);
		if (open)
		{
			g_autofree gchar *lines = g_strconcat(row, " line", NULL);

			ai_tui_details(page);
			ai_tui_diff_lines(page, file, layout, lines, line_kind);
			ai_tui_details_end(page);
			ai_tui_table(page);
		}
	}
}

/* ---- loading ----------------------------------------------------------------- */

static gpointer
load_diff(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiDiffSource) source = NULL;
	Loaded *loaded = g_new0(Loaded, 1);
	Show show = (Show)job->number2;
	gint turn = job->text3 != NULL ? (gint)g_ascii_strtoll(job->text3, NULL, 10) : -1;
	g_autofree gchar *argument = NULL;

	loaded->last_turn = -1;
	loaded->root = ai_vcs_find_root(job->directory);
	if (show == SHOW_REQUEST)
	{
		g_autoptr(AiForge) forge = ai_forge_new(job->directory);

		loaded->request = ai_forge_get_request(forge, (guint)turn, cancellable, error);
		if (loaded->request != NULL)
			loaded->diff = ai_forge_diff_request(forge, loaded->request, cancellable, error);
	}
	else
	{
		source = g_object_ref(job->object);
		switch (show)
		{
			case SHOW_LATEST:
				loaded->diff = ai_diff_source_load(source, AI_DIFF_KIND_LATEST_TURN, NULL, cancellable, error);
				break;
			case SHOW_TURN:
				argument = g_strdup_printf("%d", turn);
				loaded->diff = ai_diff_source_load(source, AI_DIFF_KIND_TURN, argument, cancellable, error);
				break;
			case SHOW_BRANCH:
				loaded->diff = ai_diff_source_load(source, AI_DIFF_KIND_BRANCH, job->text, cancellable, error);
				break;
			case SHOW_COMMIT:
				loaded->diff = ai_diff_source_load(source, AI_DIFF_KIND_COMMIT, job->text, cancellable, error);
				break;
			case SHOW_BETWEEN:
				loaded->diff = ai_diff_source_between(source, job->text, job->text2, NULL, cancellable, error);
				break;
			default:
				loaded->diff = ai_diff_source_load(source, AI_DIFF_KIND_UNCOMMITTED, NULL, cancellable, error);
				break;
		}
	}
	if (loaded->diff == NULL)
	{
		loaded_free(loaded);
		return NULL;
	}
	if (job->other != NULL && (show == SHOW_LATEST || show == SHOW_TURN))
		loaded->last_turn = ai_checkpoint_store_get_last_turn(job->other, cancellable, NULL);
	return loaded;
}

typedef struct
{
	DiffPage   *self;
	AiDiffFile *file;
} FileLoad;

static void
reanchor(DiffPage *self)
{
	if (self->review != NULL && self->diff != NULL)
		ai_review_reanchor(self->review, self->diff);
}

static void
on_file_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
	FileLoad *load = data;
	DiffPage *self = load->self;
	g_autoptr(GError) error = NULL;
	gboolean loaded = ai_diff_file_load_finish(AI_DIFF_FILE(source), result, &error);

	if (!self->base.dead)
	{
		g_hash_table_remove(self->loading, load->file);
		if (!loaded && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_autofree gchar *path = ai_diff_file_dup_display_path(load->file);
			g_autofree gchar *text = g_strdup_printf("Could not read %s: %s", path, error->message);

			/* marked, or the next look would ask again for ever */
			g_object_set_data(G_OBJECT(load->file), "ai-tui-failed", GINT_TO_POINTER(1));
			ai_tui_set_error(self, text);
		}
		reanchor(self);
		ai_tui_changed(self);
	}
	g_object_unref(load->file);
	ai_tui_unref(self);
	g_free(load);
}

static void
need_file(DiffPage *self, AiDiffFile *file)
{
	FileLoad *load;

	if (ai_diff_file_get_is_loaded(file) || g_hash_table_contains(self->loading, file)
	    || g_object_get_data(G_OBJECT(file), "ai-tui-failed") != NULL)
		return;
	load = g_new0(FileLoad, 1);
	load->self = ai_tui_ref(self);
	load->file = g_object_ref(file);
	g_hash_table_add(self->loading, file);
	ai_diff_file_load_async(file, self->base.cancellable, on_file_loaded, load);
}

static gchar *
file_key(AiDiffFile *file)
{
	g_autofree gchar *name = ai_diff_file_dup_display_path(file);

	return g_strconcat("file ", name, NULL);
}

static void
on_review_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
	DiffPage *self = data;
	g_autoptr(GError) error = NULL;
	guint i;

	if (!ai_review_load_finish(AI_REVIEW(source), result, &error) && !self->base.dead
	    && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)
	    && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		ai_tui_say(self, "The comments could not be read: %s", error->message);
	if (!self->base.dead && source == (GObject *)self->review)
	{
		self->review_read = TRUE;
		/* a comment finds its lines again once they are read */
		for (i = 0; self->diff != NULL && i < ai_review_get_n_comments(self->review); i++)
		{
			AiDiffFile *file = ai_diff_find_file(self->diff, ai_review_comment_get_path(ai_review_get_comment(self->review, i)));

			if (file != NULL)
				need_file(self, file);
		}
		reanchor(self);
		ai_tui_changed(self);
	}
	ai_tui_unref(self);
}

static void
on_loaded(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	DiffPage *self = page;
	Loaded *loaded = *result;
	g_autofree gchar *id = NULL;
	guint i;

	(void)job;
	if (error != NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) && self->show == SHOW_LATEST)
			ai_tui_set_error(self, NULL);
		g_clear_object(&self->diff);
		return;
	}
	g_hash_table_remove_all(self->loading);
	g_set_object(&self->diff, loaded->diff);
	g_set_object(&self->request, loaded->request);
	g_free(self->root);
	self->root = g_steal_pointer(&loaded->root);
	if (loaded->last_turn >= 0)
		self->last_turn = loaded->last_turn;
	if (!self->opened)
	{
		gboolean small = ai_diff_get_additions(self->diff) + ai_diff_get_deletions(self->diff) <= OPEN_ALL_UP_TO;

		self->opened = TRUE;
		for (i = 0; small && i < ai_diff_get_n_files(self->diff); i++)
		{
			g_autofree gchar *key = file_key(ai_diff_get_file(self->diff, i));

			ai_tui_set_open(self, key, TRUE);
		}
	}
	/* The worktree and a pull request are reviewed apart. */
	id = self->request != NULL && *ai_forge_request_get_url(self->request) != '\0'
		? g_strdup(ai_forge_request_get_url(self->request))
		: g_strdup(ai_tui_session(self) != NULL ? ai_tui_session(self) : self->root);
	if (id == NULL)
		id = g_strdup(self->directory);
	if (self->review == NULL || g_strcmp0(ai_review_get_id(self->review), id) != 0)
	{
		g_clear_object(&self->review);
		self->review = ai_review_new(id);
		self->review_read = FALSE;
		ai_review_load_async(self->review, self->base.cancellable, on_review_loaded, ai_tui_ref(self));
	}
	else
		for (i = 0; i < ai_review_get_n_comments(self->review); i++)
		{
			AiDiffFile *file = ai_diff_find_file(self->diff, ai_review_comment_get_path(ai_review_get_comment(self->review, i)));

			if (file != NULL)
				need_file(self, file);
		}
}

static void
diff_load(gpointer page)
{
	DiffPage *self = page;
	g_autoptr(AiDiffSource) source = ai_diff_source_new(self->directory, ai_tui_session(self));
	g_autoptr(AiCheckpointStore) store = NULL;
	g_autofree gchar *turn = g_strdup_printf("%d", self->turn);
	AiTuiJob job = { 0 };

	g_object_set(source, "ignore-whitespace", self->ignore_whitespace, "context-lines", self->context, NULL);
	if (ai_tui_session(self) != NULL)
		store = ai_checkpoint_store_new(self->directory, ai_tui_session(self));
	job.object = source;
	job.other = store;
	job.number2 = self->show;
	job.text = self->from;
	job.text2 = self->to;
	job.text3 = turn;
	job.directory = self->directory;
	ai_tui_load(self, "the changes", &job, load_diff, loaded_free, on_loaded);
}

static void
show(DiffPage *self, Show what, gint turn, const gchar *from, const gchar *to)
{
	g_autofree gchar *a = g_strdup(from);
	g_autofree gchar *b = g_strdup(to);

	self->show = what;
	self->turn = turn;
	g_free(self->from);
	self->from = g_steal_pointer(&a);
	g_free(self->to);
	self->to = g_steal_pointer(&b);
	self->opened = FALSE;
	g_clear_pointer(&self->mark, g_free);
	g_clear_object(&self->request);
	g_clear_object(&self->diff);
	ai_tui_set_error(self, NULL);
	diff_load(self);
}

static void
diff_start(gpointer page, const gchar *argument)
{
	DiffPage *self = page;
	g_auto(GStrv) words = NULL;
	const gchar *word;
	const gchar *rest;

	if (argument != NULL && g_str_has_prefix(argument, "in="))
	{
		const gchar *space = strchr(argument, ' ');

		self->directory = g_uri_unescape_segment(argument + 3, space, NULL);
		argument = space != NULL ? space + 1 : "uncommitted";
	}
	if (self->directory == NULL)
		self->directory = g_strdup(ai_tui_directory(self));
	words = g_strsplit_set(argument != NULL ? argument : "", " ", 3);
	word = words[0] != NULL ? words[0] : "";
	rest = words[0] != NULL ? words[1] : NULL;
	self->loading = g_hash_table_new(NULL, NULL);
	self->context = 3;
	self->last_turn = -1;
	self->turn = -1;
	if (g_ascii_isdigit(*word) || (strcmp(word, "turn") == 0 && rest != NULL && g_ascii_isdigit(*rest)))
	{
		self->show = SHOW_TURN;
		self->turn = (gint)g_ascii_strtoll(g_ascii_isdigit(*word) ? word : rest, NULL, 10);
	}
	else if (strcmp(word, "uncommitted") == 0)
		self->show = SHOW_UNCOMMITTED;
	else if (strcmp(word, "branch") == 0)
	{
		self->show = SHOW_BRANCH;
		self->from = g_strdup(rest);
	}
	else if (strcmp(word, "commit") == 0 && rest != NULL)
	{
		self->show = SHOW_COMMIT;
		self->from = g_strdup(rest);
	}
	else if (strcmp(word, "between") == 0 && rest != NULL)
	{
		self->show = SHOW_BETWEEN;
		self->from = g_strdup(rest);
		self->to = words[2] != NULL && *words[2] != '\0' ? g_strdup(words[2]) : NULL;
	}
	else if (strcmp(word, "pr") == 0 && rest != NULL)
	{
		self->show = SHOW_REQUEST;
		self->turn = (gint)g_ascii_strtoll(rest, NULL, 10);
	}
}

static void
diff_clear(gpointer page)
{
	DiffPage *self = page;

	g_clear_object(&self->diff);
	g_clear_object(&self->review);
	g_clear_object(&self->request);
	g_clear_pointer(&self->loading, g_hash_table_unref);
	g_free(self->from);
	g_free(self->to);
	g_free(self->directory);
	g_free(self->root);
	g_free(self->mark);
}

static gchar *
diff_title(gpointer page)
{
	DiffPage *self = page;

	switch (self->show)
	{
		case SHOW_LATEST:      return g_strdup("Changes of the latest turn");
		case SHOW_TURN:        return g_strdup_printf("Changes of turn %d", self->turn);
		case SHOW_UNCOMMITTED: return g_strdup("Uncommitted changes");
		case SHOW_BRANCH:
			return self->from != NULL ? g_strdup_printf("Changes since %s", self->from) : g_strdup("Changes on this branch");
		case SHOW_COMMIT:      return g_strdup_printf("Commit %.12s", self->from);
		case SHOW_BETWEEN:     return g_strdup("Between two checkpoints");
		default:
			return self->request != NULL
				? g_strdup_printf("#%d %s", self->turn, ai_forge_request_get_title(self->request))
				: g_strdup_printf("Pull request #%d", self->turn);
	}
}

/* ---- building ------------------------------------------------------------------- */

/* A rendering says which line of the file it drew; this is its number, 0
 * when it has none on that side. */
static gint
line_number(AiDiffFile *file, gint line, gboolean old_side)
{
	guint old_number = 0, new_number = 0;

	if (line < 0 || !ai_diff_file_get_line(file, (guint)line, NULL, &old_number, &new_number, NULL, NULL))
		return 0;
	return (gint)(old_side ? old_number : new_number);
}

/* The last row that shows a comment's end, so that the comment comes under it. */
static gint
comment_row(AiDiffRendering *rendering, AiDiffFile *file, AiReviewComment *comment)
{
	gboolean old_side = ai_review_comment_get_side(comment) == AI_DIFF_SIDE_OLD;
	guint i, n = ai_diff_rendering_get_n_rows(rendering);
	gint found = -1;

	for (i = 0; i < n; i++)
	{
		gint old_line, new_line;
		AiDiffRowKind kind;

		ai_diff_rendering_get_row(rendering, i, &kind, NULL, NULL, NULL, &old_line, &new_line);
		if (kind == AI_DIFF_ROW_LINE && line_number(file, old_side ? old_line : new_line, old_side) == (gint)ai_review_comment_get_end(comment))
			found = (gint)i;
	}
	return found;
}

static void
build_comment(DiffPage *self, AiReviewComment *comment)
{
	g_autofree gchar *key = g_strconcat("comment ", ai_review_comment_get_id(comment), NULL);
	g_autofree gchar *where = NULL;
	guint start = ai_review_comment_get_start(comment);
	guint end = ai_review_comment_get_end(comment);

	where = start == end ? g_strdup_printf("line %u", start) : g_strdup_printf("lines %u-%u", start, end);
	ai_tui_table(self);
	ai_tui_row(self, key, ROW_COMMENT, g_object_ref(comment), g_object_unref, FALSE);
	ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_STATUS, "%s %s", "\xe2\x94\x94", where);
	if (ai_review_comment_get_is_outdated(comment))
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_FAILED, "outdated");
	ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_USER_PROMPT, ai_review_comment_get_body(comment));
	ai_tui_table(self);
}

static guint
count_comments(DiffPage *self, AiDiffFile *file)
{
	guint i, n = 0;

	for (i = 0; self->review != NULL && i < ai_review_get_n_comments(self->review); i++)
	{
		const gchar *path = ai_review_comment_get_path(ai_review_get_comment(self->review, i));

		n += file == NULL || g_strcmp0(path, ai_diff_file_get_path(file)) == 0;
	}
	return n;
}

typedef struct
{
	gint              row;
	AiReviewComment  *comment;
} Placed;

static gint
compare_placed(gconstpointer a, gconstpointer b)
{
	return ((const Placed *)a)->row - ((const Placed *)b)->row;
}

static void
build_file_lines(DiffPage *self, AiDiffFile *file)
{
	g_autofree gchar *name = ai_diff_file_dup_display_path(file);
	g_autofree gchar *key = g_strconcat("line ", name, NULL);
	g_autoptr(GArray) placed = g_array_new(FALSE, FALSE, sizeof(Placed));
	AiDiffRendering *rendering;
	AiRenderedText *text;
	guint at, i;

	need_file(self, file);
	if (!ai_diff_file_get_is_loaded(file))
	{
		ai_tui_note(self, AI_STYLE_DIM, g_hash_table_contains(self->loading, file) ? "Reading..." : "Its lines could not be read.");
		return;
	}
	rendering = ai_tui_diff_rendering(self, file, self->layout);
	text = ai_diff_rendering_get_text(rendering);
	for (i = 0; self->review != NULL && i < ai_review_get_n_comments(self->review); i++)
	{
		Placed item;

		item.comment = ai_review_get_comment(self->review, i);
		if (g_strcmp0(ai_review_comment_get_path(item.comment), ai_diff_file_get_path(file)) != 0)
			continue;
		item.row = ai_review_comment_get_is_outdated(item.comment) ? -1 : comment_row(rendering, file, item.comment);
		g_array_append_val(placed, item);
	}
	g_array_sort(placed, compare_placed);
	at = first_row(rendering);
	for (i = 0; i < placed->len; i++)
	{
		Placed *item = &g_array_index(placed, Placed, i);

		if (item->row >= (gint)at)
		{
			ai_tui_rendered_lines(self, text, key, ROW_LINE, file, at, (guint)item->row + 1 - at);
			at = (guint)item->row + 1;
		}
		build_comment(self, item->comment);
	}
	ai_tui_rendered_lines(self, text, key, ROW_LINE, file, at, G_MAXUINT);
}

static void
diff_build(gpointer page)
{
	DiffPage *self = page;
	g_autofree gchar *summary = NULL;
	g_autoptr(GString) settings = g_string_new(NULL);
	guint n_comments = count_comments(self, NULL);
	guint i;

	if (self->diff == NULL)
	{
		if (!self->base.arrived || self->base.n_loading > 0)
			return;
		if (self->base.error == NULL)
			ai_tui_note(self, AI_STYLE_DEFAULT, "No turn of this session has a checkpoint yet, so there is nothing to compare.");
		ai_tui_note(self, AI_STYLE_DIM, "t shows something else: the uncommitted changes, a branch, a commit or two checkpoints.");
		return;
	}
	summary = ai_diff_dup_summary(self->diff);
	g_string_append(settings, choose_layout(self->layout, ai_tui_inner_width(self) - 2) == AI_DIFF_LAYOUT_SPLIT ? "side by side" : "unified");
	if (self->ignore_whitespace)
		g_string_append(settings, ", whitespace ignored");
	if (self->context != 3)
		g_string_append_printf(settings, ", %u lines around", self->context);
	ai_tui_note(self, AI_STYLE_DIM, "%s  (%s)", summary, settings->str);
	if (self->request != NULL)
		ai_tui_note(self, AI_STYLE_DIM, "At commit %.10s", ai_forge_request_get_head_commit(self->request));
	if (ai_diff_get_is_truncated(self->diff))
		ai_tui_note(self, AI_STYLE_STATUS, "There is more than is shown.");
	if (self->mark != NULL)
		ai_tui_note(self, AI_STYLE_STATUS, "A range is marked. c comments from there to the cursor; m takes the mark away.");
	if (n_comments > 0)
		ai_tui_note(self, AI_STYLE_STATUS, "%u %s. s sends %s to the agent%s.", n_comments, n_comments == 1 ? "comment" : "comments",
		            n_comments == 1 ? "it" : "them", self->request != NULL ? ", S posts a review" : "");
	if (ai_diff_get_n_files(self->diff) == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, self->show == SHOW_LATEST || self->show == SHOW_TURN
		            ? "This turn changed no files." : "Nothing is different.");
		ai_tui_note(self, AI_STYLE_DIM, "t shows something else.");
		return;
	}
	for (i = 0; i < ai_diff_get_n_files(self->diff); i++)
	{
		AiDiffFile *file = ai_diff_get_file(self->diff, i);
		g_autofree gchar *name = ai_diff_file_dup_display_path(file);
		g_autofree gchar *key = file_key(file);
		guint comments = count_comments(self, file);
		const gchar *letter;
		AiStyleTag tag;
		gboolean open = ai_tui_row(self, key, ROW_FILE, g_object_ref(file), g_object_unref, TRUE);

		letter = ai_tui_diff_letter(file, &tag);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, tag, letter);
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_TOOL_TARGET, name);
		ai_tui_diff_counts(self, file);
		if (comments > 0)
			ai_tui_cellf(self, AI_TUI_CELL_DROP_1, AI_STYLE_STATUS, "%u %s", comments, comments == 1 ? "comment" : "comments");
		if (open)
		{
			guint table = self->base.table;

			ai_tui_details(self);
			build_file_lines(self, file);
			ai_tui_details_end(self);
			/* the files keep one table, however many are open */
			self->base.table = table;
		}
	}
	/* What a comment was about may be gone from the diff altogether. */
	for (i = 0; self->review != NULL && i < ai_review_get_n_comments(self->review); i++)
	{
		AiReviewComment *comment = ai_review_get_comment(self->review, i);

		if (ai_diff_find_file(self->diff, ai_review_comment_get_path(comment)) == NULL)
		{
			g_autofree gchar *path = ai_vcs_display_path(ai_review_comment_get_path(comment));

			ai_tui_note(self, AI_STYLE_DIM, "On %s, which is not in this diff:", path);
			build_comment(self, comment);
		}
	}
}

/* ---- where the cursor is ------------------------------------------------------------ */

typedef struct
{
	AiDiffFile *file;
	guint       row;
	gint        old_line;
	gint        new_line;
} Spot;

static gboolean
spot_at(DiffPage *self, AiDiffFile *file, guint row, Spot *spot)
{
	AiDiffRowKind kind;
	gint old_line, new_line;

	spot->file = file;
	spot->row = row;
	if (!ai_diff_rendering_get_row(ai_tui_diff_rendering(self, file, self->layout), row, &kind, NULL, NULL, NULL,
	                               &old_line, &new_line) || kind != AI_DIFF_ROW_LINE)
		return FALSE;
	spot->old_line = line_number(file, old_line, TRUE);
	spot->new_line = line_number(file, new_line, FALSE);
	return TRUE;
}

/* The drawing depends on the indentation a file's lines have. */
static gboolean
current_spot(DiffPage *self, Spot *spot)
{
	AiTuiRow *row = ai_tui_current(self);
	gboolean ok;

	if (row == NULL || row->kind != ROW_LINE)
		return FALSE;
	self->base.indent = 1;
	ok = spot_at(self, row->item, ai_tui_row_number(row), spot);
	self->base.indent = 0;
	return ok;
}

static void
save_review(DiffPage *self)
{
	ai_review_save_async(self->review, NULL, NULL, NULL);
	ai_tui_changed(self);
}

static void
on_comment(gpointer page, const gchar *value, AiTuiJob *job)
{
	DiffPage *self = page;
	g_autoptr(GError) error = NULL;
	AiReviewComment *comment;
	g_autofree gchar *key = NULL;

	if (*value == '\0')
		return;
	comment = ai_review_add(self->review, job->object, job->flag ? AI_DIFF_SIDE_OLD : AI_DIFF_SIDE_NEW,
	                        (guint)job->number, (guint)job->number2, value, &error);
	if (comment == NULL)
	{
		ai_tui_say(self, "%s", error->message);
		return;
	}
	g_clear_pointer(&self->mark, g_free);
	key = g_strconcat("comment ", ai_review_comment_get_id(comment), NULL);
	ai_tui_select(self, key);
	save_review(self);
}

static void
on_edited(gpointer page, const gchar *value, AiTuiJob *job)
{
	DiffPage *self = page;

	if (*value != '\0' && ai_review_edit(self->review, job->text, value))
		save_review(self);
}

static void
edit_comment(DiffPage *self, AiReviewComment *comment)
{
	AiTuiJob job = { 0 };

	job.text = ai_review_comment_get_id(comment);
	ai_tui_ask(self, "diff-comment", "Comment:", ai_review_comment_get_body(comment), &job, on_edited);
}

static void
do_comment(gpointer page)
{
	DiffPage *self = page;
	AiTuiRow *row = ai_tui_current(self);
	AiTuiJob job = { 0 };
	Spot here, there;
	g_autofree gchar *prompt = NULL;

	if (row != NULL && row->kind == ROW_COMMENT)
	{
		edit_comment(self, row->item);
		return;
	}
	if (self->review != NULL && !self->review_read)
	{
		ai_tui_say(self, "Your earlier comments are still being read");
		return;
	}
	if (self->review == NULL || !current_spot(self, &here))
	{
		ai_tui_say(self, "Put the cursor on a line of a file first");
		return;
	}
	there = here;
	if (self->mark != NULL)
	{
		const gchar *colon = strrchr(self->mark, ':');
		g_autofree gchar *name = ai_diff_file_dup_display_path(here.file);

		if (strlen(name) != (gsize)(colon - self->mark) || strncmp(self->mark, name, strlen(name)) != 0)
		{
			ai_tui_say(self, "The mark is in another file; m takes it away");
			return;
		}
		self->base.indent = 1;
		if (!spot_at(self, here.file, (guint)g_ascii_strtoull(colon + 1, NULL, 10), &there))
			there = here;
		self->base.indent = 0;
	}
	/* One side for the whole range: the new one where both ends have it. */
	if (here.new_line > 0 && there.new_line > 0)
	{
		job.number = MIN(here.new_line, there.new_line);
		job.number2 = MAX(here.new_line, there.new_line);
	}
	else if (here.old_line > 0 && there.old_line > 0)
	{
		job.number = MIN(here.old_line, there.old_line);
		job.number2 = MAX(here.old_line, there.old_line);
		job.flag = TRUE;
	}
	else
	{
		ai_tui_say(self, "A range is either of added or of removed lines");
		return;
	}
	job.object = here.file;
	prompt = job.number == job.number2
		? g_strdup_printf("Comment on line %d%s:", (gint)job.number, job.flag ? " (removed)" : "")
		: g_strdup_printf("Comment on lines %d-%d%s:", (gint)job.number, (gint)job.number2, job.flag ? " (removed)" : "");
	ai_tui_ask(self, "diff-comment", prompt, NULL, &job, on_comment);
}

static void
do_mark(gpointer page)
{
	DiffPage *self = page;
	Spot here;

	if (self->mark != NULL)
		g_clear_pointer(&self->mark, g_free);
	else if (current_spot(self, &here))
	{
		g_autofree gchar *name = ai_diff_file_dup_display_path(here.file);

		self->mark = g_strdup_printf("%s:%u", name, here.row);
	}
	else
		ai_tui_say(self, "Put the cursor on a line of a file first");
	ai_tui_changed(self);
}

static void
on_delete_comment(gpointer page, const gchar *value, AiTuiJob *job)
{
	DiffPage *self = page;

	(void)value;
	if (ai_review_remove(self->review, job->text))
		save_review(self);
}

static void
do_delete(gpointer page)
{
	DiffPage *self = page;
	AiReviewComment *comment = ai_tui_current_item(self, ROW_COMMENT, "a comment");
	AiTuiJob job = { 0 };

	if (comment == NULL)
		return;
	job.text = ai_review_comment_get_id(comment);
	ai_tui_confirm(self, "Delete this comment?", "Yes, delete the comment", &job, on_delete_comment);
}

static void
on_send(gpointer page, const gchar *value, AiTuiJob *job)
{
	DiffPage *self = page;

	(void)value;
	self->base.host->submit(self->base.host->data, job->text);
	ai_review_clear(self->review);
	save_review(self);
	ai_tui_say(self, "Sent. The comments are in the conversation now.");
}

static void
do_send(gpointer page)
{
	DiffPage *self = page;
	g_autofree gchar *prompt = self->review != NULL ? ai_review_dup_prompt(self->review) : NULL;
	g_autofree gchar *count = NULL;
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;
	AiTuiJob job = { 0 };

	if (prompt == NULL)
	{
		ai_tui_say(self, "There are no comments yet; c makes one on the line under the cursor");
		return;
	}
	count = ai_tui_count(ai_review_get_n_comments(self->review), "comment", "comments");
	question = g_strdup_printf("Send %s to the agent as one prompt?", count);
	yes = g_strdup_printf("Yes, send %s", count);
	job.text = prompt;
	ai_tui_confirm(self, question, yes, &job, on_send);
}

/* ---- a review on the forge --------------------------------------------------------- */

gboolean
ai_tui_post_review(
	const gchar         *directory,
	AiForgeRequest      *shown,
	AiForgeReviewEvent   event,
	AiReview            *review,
	GCancellable        *cancellable,
	GError             **error
){
	g_autoptr(AiForge) forge = ai_forge_new(directory);

	return ai_forge_review_request(forge, shown, event, review, cancellable, error);
}

static gpointer
post_review(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return GINT_TO_POINTER(ai_tui_post_review(job->directory, AI_FORGE_REQUEST(job->other), (AiForgeReviewEvent)job->number2,
	                                          job->object, cancellable, error));
}

static void
on_read_again(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	(void)job;
	ai_tui_set_error(page, NULL);
	diff_load(page);
}

static void
on_posted(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	DiffPage *self = page;

	(void)job;
	(void)result;
	if (error == NULL)
	{
		ai_review_clear(self->review);
		ai_review_set_summary(self->review, "");
		save_review(self);
		return;
	}
	/* what was written stays, and finds its lines in the newer diff */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
		ai_tui_confirm(self, "Read the newer changes now?\nNothing was posted. Your comments are kept.", "Yes, read them", NULL, on_read_again);
}

static void
on_post_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Posting the review", "The review is posted", job, post_review, NULL, on_posted);
}

static const gchar *const EVENTS[] = { "comment", "approve", "changes" };

static void
on_post_summary(gpointer page, const gchar *value, AiTuiJob *job)
{
	static const gchar *const verbs[] = { "comment on", "approve", "request changes on" };
	DiffPage *self = page;
	g_autoptr(AiReview) review = ai_review_copy(self->review);
	g_autofree gchar *count = ai_tui_count(ai_review_get_n_comments(review), "line comment", "line comments");
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;
	AiTuiJob next = *job;

	/* kept with the comments until it is posted */
	ai_review_set_summary(self->review, value);
	save_review(self);
	ai_review_set_summary(review, value);
	next.object = review;
	question = g_strdup_printf("Publicly %s #%d at commit %.10s, with %s?", verbs[job->number2], (gint)job->number,
	                           ai_forge_request_get_head_commit(job->other), count);
	yes = g_strdup_printf("Yes, %s #%d", verbs[job->number2], (gint)job->number);
	ai_tui_confirm(self, question, yes, &next, on_post_confirmed);
}

static void
on_post_event(gpointer page, const gchar *value, AiTuiJob *job)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(EVENTS); i++)
		if (strcmp(value, EVENTS[i]) == 0)
			job->number2 = i;
	ai_tui_ask(page, "review-summary", "What to say on the whole (may be empty):", ai_review_get_summary(((DiffPage *)page)->review), job,
	           on_post_summary);
}

static void
do_post(gpointer page)
{
	DiffPage *self = page;
	AiTuiJob job = { 0 };
	GList *list = NULL;

	if (self->request == NULL)
	{
		ai_tui_say(self, "Only a pull request's diff can be reviewed on the forge; s sends comments to the agent");
		return;
	}
	job.number = self->turn;
	job.other = self->request;
	job.directory = self->directory;
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Comment", "say something, decide nothing", EVENTS[0]));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Approve", NULL, EVENTS[1]));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Request changes", NULL, EVENTS[2]));
	ai_tui_choose(self, "review-event", "Review:", list, &job, on_post_event);
}

/* ---- what to compare ------------------------------------------------------------------ */

static void
on_base(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)job;
	show(page, SHOW_BRANCH, -1, *value != '\0' ? value : NULL, NULL);
}

static void
on_commit(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)job;
	show(page, SHOW_COMMIT, -1, value, NULL);
}

static gpointer
load_commits(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_diff_source_list_commits(job->object, 100, cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static void
on_commits(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	GPtrArray *commits = *result;
	GList *list = NULL;
	guint i;

	(void)job;
	if (error != NULL)
		return;
	if (commits->len == 0)
	{
		ai_tui_say(page, "There are no commits yet");
		return;
	}
	for (i = 0; i < commits->len; i++)
	{
		AiDiffCommit *commit = g_ptr_array_index(commits, i);
		g_autofree gchar *when = ai_tui_ago(ai_diff_commit_get_time(commit));
		g_autofree gchar *detail = g_strdup_printf("%.8s  %s  %s", ai_diff_commit_get_id(commit), ai_diff_commit_get_author(commit), when);

		list = g_list_prepend(list, ai_tui_candidate(AI_CANDIDATE_DIFF, ai_diff_commit_get_subject(commit), detail,
		                                             ai_diff_commit_get_id(commit)));
	}
	ai_tui_choose(page, "diff-commit", "Show commit:", g_list_reverse(list), NULL, on_commit);
}

static gpointer
load_checkpoints(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_checkpoint_store_list(job->object, cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static void
on_second(gpointer page, const gchar *value, AiTuiJob *job)
{
	show(page, SHOW_BETWEEN, -1, job->text, strcmp(value, "now") == 0 ? NULL : value);
}

/* The same list twice, so its candidates travel in the job as text. */
static GList *
checkpoint_candidates(const gchar *const *lines)
{
	GList *list = NULL;
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		g_auto(GStrv) parts = g_strsplit(lines[i], "\t", 3);

		list = g_list_prepend(list, ai_tui_candidate(AI_CANDIDATE_DIFF, parts[1], parts[2], parts[0]));
	}
	return g_list_reverse(list);
}

static void
on_first(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiTuiJob next = { 0 };
	GList *list = checkpoint_candidates(job->list);

	next.text = value;
	list = g_list_prepend(list, ai_candidate_new(AI_CANDIDATE_DIFF, "The files as they are now", NULL, "now"));
	ai_tui_choose(page, "diff-checkpoint", "With:", list, &next, on_second);
}

static void
on_checkpoints(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	static const gchar *const phases[] = { "", "before", "after", "safety copy" };
	GPtrArray *points = *result;
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_free);
	AiTuiJob next = { 0 };
	guint i;

	(void)job;
	if (error != NULL)
		return;
	for (i = points->len; i > 0; i--)
	{
		AiCheckpoint *point = g_ptr_array_index(points, i - 1);
		g_autofree gchar *when = ai_tui_ago(ai_checkpoint_get_time(point));
		g_autofree gchar *label = ai_tui_clean(ai_checkpoint_get_label(point));

		g_ptr_array_add(lines, ai_checkpoint_get_turn(point) >= 0
			? g_strdup_printf("%s\t#%u %s turn %d\t%s %s", ai_checkpoint_get_tree(point), ai_checkpoint_get_number(point),
			                  phases[MIN(ai_checkpoint_get_phase(point), 3)], ai_checkpoint_get_turn(point), when, label)
			: g_strdup_printf("%s\t#%u %s\t%s %s", ai_checkpoint_get_tree(point), ai_checkpoint_get_number(point),
			                  phases[MIN(ai_checkpoint_get_phase(point), 3)], when, label));
	}
	if (lines->len == 0)
	{
		ai_tui_say(page, "This session has no checkpoints yet");
		return;
	}
	g_ptr_array_add(lines, NULL);
	next.list = (const gchar *const *)lines->pdata;
	ai_tui_choose(page, "diff-checkpoint", "Compare checkpoint:", checkpoint_candidates(next.list), &next, on_first);
}

static void
on_what(gpointer page, const gchar *value, AiTuiJob *job)
{
	DiffPage *self = page;
	AiTuiJob next = { 0 };

	(void)job;
	if (strcmp(value, "turn") == 0)
		show(self, SHOW_LATEST, -1, NULL, NULL);
	else if (strcmp(value, "uncommitted") == 0)
		show(self, SHOW_UNCOMMITTED, -1, NULL, NULL);
	else if (strcmp(value, "branch") == 0)
		ai_tui_ask(self, "diff-base", "Compare with branch (empty: the default one):", NULL, NULL, on_base);
	else if (strcmp(value, "commit") == 0)
	{
		g_autoptr(AiDiffSource) source = ai_diff_source_new(self->directory, NULL);

		next.object = source;
		ai_tui_load(self, "the commits", &next, load_commits, (GDestroyNotify)g_ptr_array_unref, on_commits);
	}
	else if (ai_tui_session(self) == NULL)
		ai_tui_say(self, "There is no session, so there are no checkpoints");
	else
	{
		g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(self->directory, ai_tui_session(self));

		next.object = store;
		ai_tui_load(self, "the checkpoints", &next, load_checkpoints, (GDestroyNotify)g_ptr_array_unref, on_checkpoints);
	}
}

static void
do_what(gpointer page)
{
	GList *list = NULL;

	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_DIFF, "The latest turn", NULL, "turn"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_DIFF, "Uncommitted changes", "against the last commit", "uncommitted"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_DIFF, "This branch", "since it left another one", "branch"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_DIFF, "A commit", NULL, "commit"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_DIFF, "Two checkpoints", "of this session", "between"));
	ai_tui_choose(page, "diff-what", "Show:", list, NULL, on_what);
}

static void
step_turn(DiffPage *self, gint direction)
{
	gint turn = self->show == SHOW_TURN ? self->turn : self->last_turn;

	if ((self->show != SHOW_TURN && self->show != SHOW_LATEST) || turn < 0)
	{
		ai_tui_say(self, "This is not a turn; t shows one");
		return;
	}
	turn += direction;
	if (turn < 0 || (self->last_turn >= 0 && turn > self->last_turn))
	{
		ai_tui_say(self, direction < 0 ? "This is the first turn" : "This is the latest turn");
		return;
	}
	show(self, SHOW_TURN, turn, NULL, NULL);
}

static void do_older(gpointer page) { step_turn(page, -1); }
static void do_newer(gpointer page) { step_turn(page, 1); }

/* ---- moving and looking ------------------------------------------------------------------ */

static void
step_hunk(DiffPage *self, gint direction)
{
	AiTuiRow *row;

	/* hunk headings are rows of kind HUNK in the rendering */
	while (ai_tui_step_kind(self, ROW_LINE, direction))
	{
		AiDiffRowKind kind = AI_DIFF_ROW_LINE;

		row = ai_tui_current(self);
		self->base.indent = 1;
		ai_diff_rendering_get_row(ai_tui_diff_rendering(self, row->item, self->layout), ai_tui_row_number(row), &kind,
		                          NULL, NULL, NULL, NULL, NULL);
		self->base.indent = 0;
		if (kind == AI_DIFF_ROW_HUNK)
			break;
	}
	self->base.host->redraw(self->base.host->data);
}

static void do_next_hunk(gpointer page) { step_hunk(page, 1); }
static void do_previous_hunk(gpointer page) { step_hunk(page, -1); }

static void
do_next_file(gpointer page)
{
	ai_tui_step_kind(page, ROW_FILE, 1);
	((AiTuiBase *)page)->host->redraw(((AiTuiBase *)page)->host->data);
}

static void
do_previous_file(gpointer page)
{
	ai_tui_step_kind(page, ROW_FILE, -1);
	((AiTuiBase *)page)->host->redraw(((AiTuiBase *)page)->host->data);
}

static void
do_layout(gpointer page)
{
	DiffPage *self = page;
	gboolean split = choose_layout(self->layout, ai_tui_inner_width(self) - 2) == AI_DIFF_LAYOUT_SPLIT;

	self->layout = split ? AI_TUI_LAYOUT_UNIFIED : AI_TUI_LAYOUT_SPLIT;
	g_clear_pointer(&self->mark, g_free);      /* a mark is a row of the drawing */
	ai_tui_changed(self);
}

static void
do_whitespace(gpointer page)
{
	DiffPage *self = page;

	if (self->show == SHOW_REQUEST)
	{
		ai_tui_say(self, "The forge makes this diff, whitespace and all");
		return;
	}
	self->ignore_whitespace = !self->ignore_whitespace;
	g_clear_pointer(&self->mark, g_free);
	diff_load(self);
}

static void
change_context(DiffPage *self, guint lines)
{
	if (self->show == SHOW_REQUEST)
	{
		ai_tui_say(self, "The forge makes this diff");
		return;
	}
	self->context = lines;
	g_clear_pointer(&self->mark, g_free);
	diff_load(self);
}

static void
do_more(gpointer page)
{
	DiffPage *self = page;

	change_context(self, MIN(self->context == 0 ? 3 : self->context * 2, 400));
}

static void
do_less(gpointer page)
{
	DiffPage *self = page;

	change_context(self, self->context / 2);
}

static void
do_edit(gpointer page)
{
	DiffPage *self = page;
	AiTuiRow *row = ai_tui_current(self);
	AiDiffFile *file;
	g_autofree gchar *path = NULL;
	Spot spot = { 0 };

	if (row == NULL || (row->kind != ROW_FILE && row->kind != ROW_LINE) || self->root == NULL)
	{
		ai_tui_say(self, "Put the cursor on a file first");
		return;
	}
	file = row->item;
	if (ai_diff_file_get_status(file) == AI_DIFF_DELETED)
	{
		ai_tui_say(self, "This file is gone");
		return;
	}
	if (!ai_vcs_path_is_safe(ai_diff_file_get_path(file)))
	{
		ai_tui_say(self, "This name does not lie inside the repository");
		return;
	}
	current_spot(self, &spot);
	path = g_build_filename(self->root, ai_diff_file_get_path(file), NULL);
	ai_tui_edit_file(self, path, spot.new_line > 0 ? (guint)spot.new_line : 0);
	diff_load(self);
}

static void
diff_open(gpointer page, AiTuiRow *row)
{
	DiffPage *self = page;

	if (row->kind == ROW_FILE)
	{
		g_autofree gchar *key = g_strdup(row->key);

		ai_tui_set_open(self, key, !ai_tui_get_open(self, key, FALSE));
	}
	else if (row->kind == ROW_COMMENT)
		edit_comment(self, row->item);
	else
		do_edit(self);
}

static const AiTuiCommand COMMANDS[] = {
	{ "c", "comment on the line, or on the marked range", do_comment },
	{ "m|C-SPC", "mark where a range begins, or take the mark away", do_mark },
	{ "s", "send the comments to the agent as one prompt", do_send },
	{ "S", "post them as a review of the pull request", do_post },
	{ "d", "delete the comment under the cursor", do_delete },
	{ "]", "next hunk", do_next_hunk },
	{ "[", "previous hunk", do_previous_hunk },
	{ "}|M-n|J", "next file", do_next_file },
	{ "{|M-p|K", "previous file", do_previous_file },
	{ "e|o", "open in $EDITOR at the line", do_edit },
	{ "u", "side by side or unified", do_layout },
	{ "w", "show or ignore whitespace", do_whitespace },
	{ "+|=", "more lines around each change", do_more },
	{ "-", "fewer", do_less },
	{ "t", "show a turn, the uncommitted changes, a branch, a commit, two checkpoints", do_what },
	{ "(", "the turn before", do_older },
	{ ")", "the turn after", do_newer },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(DiffPage), COMMANDS, diff_start, diff_load, diff_build, diff_open, diff_clear, diff_title, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_diff, "diff", "Changes", "diff-turn", KIND,
                   "j/k move  ]/[ hunk  }/{ file  c comment  s send  e edit  t what  ? keys")
