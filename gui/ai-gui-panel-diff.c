/*
 * ai-gui-panel-diff.c - What changed, and what you have to say about it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Arguments: "turn [N]", "uncommitted", "branch [BASE]", "commits",
 * "commit ID", "comment", "pr NUMBER", "at DIRECTORY" (all that differs
 * there from where its branch began), "between TREE TREE".
 */

#include "ai-gui-panel-diff-view.h"
#include "ai-gui-panels.h"

#include <string.h>

/* More lines than this are read file by file, when one is opened. */
#define LINES_AT_ONCE (30000)
#define SPLIT_FROM    (110)   /* columns */

typedef enum
{
	FROM_TURN = 0,
	FROM_UNCOMMITTED,
	FROM_BRANCH,
	FROM_COMMIT,
	FROM_PR,
	FROM_AT,
	FROM_BETWEEN
} From;

typedef struct
{
	AiGuiKit      *kit;
	From           from;
	gchar         *argument;
	gchar         *directory;    /* instead of the session's */
	gboolean       whitespace;   /* changes in it do not count */
	gint           layout;       /* -1: by the width */
	gboolean       comment_soon;

	AiDiff        *diff;
	GPtrArray     *renderings;
	GArray        *rows;
	GHashTable    *folded;
	AiForgeRequest *shown;       /* the pull request this is the diff of */
	AiReview      *review;
	gchar         *review_id;
	guint          drawn_columns;
	AiDiffLayout   drawn_layout;
	guint          serial;       /* of the drawing asked for last */
	GCancellable  *cancellable;  /* of the lines being read */
	gchar         *needle;

	GtkWidget     *view;
	GtkWidget     *sources;
	GtkWidget     *pill;
	GtkWidget     *files_box;
	GListStore    *files;
	GtkSingleSelection *file_selection;
	gboolean       syncing;
	GSource       *redraw;
} Diff;

static const gchar *const SOURCES[] = { "turn", "uncommitted", "branch", "commit" };

static void diff_open(Diff *self, const gchar *argument);
static void draw_soon(Diff *self, guint delay);
static void jump(Diff *self, AiGuiDiffRowKind kind, gint step);

static void
diff_free(gpointer data)
{
	Diff *self = data;

	g_cancellable_cancel(self->cancellable);
	g_object_unref(self->cancellable);
	if (self->redraw != NULL)
	{
		g_source_destroy(self->redraw);
		g_source_unref(self->redraw);
	}
	g_free(self->argument);
	g_free(self->directory);
	g_clear_object(&self->diff);
	g_clear_pointer(&self->renderings, g_ptr_array_unref);
	g_clear_pointer(&self->rows, g_array_unref);
	g_hash_table_unref(self->folded);
	g_clear_object(&self->review);
	g_clear_object(&self->shown);
	g_free(self->review_id);
	g_free(self->needle);
	g_clear_object(&self->files);
	g_clear_object(&self->file_selection);
	g_free(self);
}

/* ---- comments ------------------------------------------------------------------- */

static void
review_save(Diff *self)
{
	if (self->review != NULL)
		ai_review_save_async(self->review, NULL, NULL, NULL);
}

static void
rows_make(Diff *self)
{
	AiGuiDiffView *view = AI_GUI_DIFF_VIEW(self->view);

	if (self->diff == NULL)
		return;
	g_clear_pointer(&self->rows, g_array_unref);
	self->rows = ai_gui_diff_rows(self->diff, self->renderings, self->folded, self->review, self->drawn_columns);
	ai_gui_diff_view_set(view, self->diff, self->renderings, self->rows);
}

static void
caption_make(Diff *self)
{
	g_autofree gchar *counts = ai_diff_dup_summary(self->diff);
	guint n = self->review != NULL ? ai_review_get_n_comments(self->review) : 0;
	g_autofree gchar *head = self->from == FROM_PR && self->shown != NULL
		? g_strdup_printf(_("#%s at %.9s"), self->argument, ai_forge_request_get_head_commit(self->shown)) : g_strdup(ai_diff_get_title(self->diff));
	g_autofree gchar *caption = n == 0 ? g_strdup_printf("%s \xc2\xb7 %s", head, counts)
		: g_strdup_printf(n == 1 ? "%s \xc2\xb7 %s \xc2\xb7 %u comment" : "%s \xc2\xb7 %s \xc2\xb7 %u comments",
		                  head, counts, n);

	ai_gui_kit_set_caption(self->kit, caption);
}

static const AiGuiDiffRow *
cursor_row(Diff *self, GArray *rows)
{
	gint at = ai_gui_diff_view_get_cursor(AI_GUI_DIFF_VIEW(self->view));

	return rows != NULL && at >= 0 && (guint)at < rows->len ? &g_array_index(rows, AiGuiDiffRow, at) : NULL;
}

/* What is on screen, held while it is walked. */
static GArray *
rows_dup(Diff *self)
{
	return self->diff != NULL && self->rows != NULL ? g_array_ref(self->rows) : NULL;
}

static void
comment_leave(AiGuiKit *kit)
{
	Diff *self = ai_gui_kit_state(kit);

	g_object_set_data(G_OBJECT(self->view), "editing", NULL);
	gtk_widget_set_visible(self->pill, FALSE);
	gtk_widget_grab_focus(self->view);
}

static void
on_comment(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Diff *self = ai_gui_kit_state(kit);
	g_autoptr(GArray) rows = rows_dup(self);
	g_autoptr(GError) error = NULL;
	const gchar *editing = g_object_get_data(G_OBJECT(self->view), "editing");
	AiDiffFile *file;
	AiDiffSide side;
	const gchar *reason = NULL;
	guint first, last, start, end;

	if (editing != NULL)
		ai_review_edit(self->review, editing, value);
	else
	{
		ai_gui_diff_view_get_range(AI_GUI_DIFF_VIEW(self->view), &first, &last);
		if (!ai_gui_diff_range(self->diff, rows, first, last, ai_gui_diff_view_get_old_side(AI_GUI_DIFF_VIEW(self->view)),
		                       &file, &side, &start, &end, &reason))
		{
			ai_gui_kit_say(kit, "%s", reason);
			return;
		}
		if (ai_review_add(self->review, file, side, start, end, value, &error) == NULL)
		{
			ai_gui_kit_say(kit, "%s", error->message);
			return;
		}
	}
	review_save(self);
	comment_leave(kit);
	rows_make(self);
	caption_make(self);
	ai_gui_kit_update_acts(kit);
}

static void
comment_begin(Diff *self, const gchar *id)
{
	g_autoptr(GArray) rows = rows_dup(self);
	const AiGuiDiffRow *at = cursor_row(self, rows);
	AiDiffFile *file;
	AiDiffSide side;
	const gchar *reason = NULL;
	guint first, last, start, end, i;

	/* On a heading the first line under it is meant. */
	if (id == NULL && at != NULL && at->kind != AI_GUI_DIFF_LINE && !ai_gui_diff_view_has_range(AI_GUI_DIFF_VIEW(self->view)))
		jump(self, AI_GUI_DIFF_LINE, 1);
	if (id == NULL)
	{
		ai_gui_diff_view_get_range(AI_GUI_DIFF_VIEW(self->view), &first, &last);
		if (rows == NULL || !ai_gui_diff_range(self->diff, rows, first, last, ai_gui_diff_view_get_old_side(AI_GUI_DIFF_VIEW(self->view)),
		                                       &file, &side, &start, &end, &reason))
		{
			ai_gui_kit_say(self->kit, "%s", reason != NULL ? reason : _("There is no diff to comment on"));
			return;
		}
		ai_gui_pill_set_text(self->pill, "");
	}
	g_object_set_data_full(G_OBJECT(self->view), "editing", g_strdup(id), g_free);
	for (i = 0; id != NULL && i < ai_review_get_n_comments(self->review); i++)
		if (g_strcmp0(ai_review_comment_get_id(ai_review_get_comment(self->review, i)), id) == 0)
			ai_gui_pill_set_text(self->pill, ai_review_comment_get_body(ai_review_get_comment(self->review, i)));
	gtk_widget_set_visible(self->pill, TRUE);
	ai_gui_pill_focus(self->pill);
}

static void
act_comment(AiGuiKit *kit, AiGuiRow *unused)
{
	Diff *self = ai_gui_kit_state(kit);
	g_autoptr(GArray) rows = rows_dup(self);
	const AiGuiDiffRow *row = cursor_row(self, rows);

	comment_begin(self, row != NULL && !ai_gui_diff_view_has_range(AI_GUI_DIFF_VIEW(self->view)) ? row->comment : NULL);
}

static void
act_remove_comment(AiGuiKit *kit, AiGuiRow *unused)
{
	Diff *self = ai_gui_kit_state(kit);
	g_autoptr(GArray) rows = rows_dup(self);
	const AiGuiDiffRow *row = cursor_row(self, rows);

	if (row == NULL || row->comment == NULL)
	{
		ai_gui_kit_say(kit, _("Put the cursor on a comment first"));
		return;
	}
	ai_review_remove(self->review, row->comment);
	review_save(self);
	rows_make(self);
	caption_make(self);
	ai_gui_kit_update_acts(kit);
}

static gchar *
why_comments(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);

	return self->review == NULL || ai_review_get_n_comments(self->review) == 0 ? g_strdup("") : NULL;
}

/* The comments as one prompt, in the composer: the person sends it. */
static void
act_to_composer(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);
	g_autofree gchar *prompt = ai_review_dup_prompt(self->review);

	if (ai_gui_kit_window(kit) == NULL)
		return;
	ai_gui_window_compose(ai_gui_kit_window(kit), prompt);
	ai_gui_kit_say(kit, _("The comments are in the message field. They stay here until you clear them."));
}

static void
on_clear_comments(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Diff *self = ai_gui_kit_state(kit);

	ai_review_clear(self->review);
	review_save(self);
	rows_make(self);
	caption_make(self);
	ai_gui_kit_update_acts(kit);
}

static void
act_clear_comments(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);
	g_autofree gchar *all = ai_review_dup_prompt(self->review);

	ai_gui_kit_confirm(kit, _("Delete every comment on this diff?"), all, _("Delete the comments"), TRUE,
	                   on_clear_comments, NULL, NULL);
}

/* ---- a review on the forge --------------------------------------------------------- */

typedef struct
{
	gchar              *directory;
	AiForgeRequest     *shown;
	AiForgeReviewEvent  event;
	AiReview           *review;
} Post;

static void
post_free(gpointer data)
{
	Post *post = data;

	g_free(post->directory);
	g_clear_object(&post->shown);
	g_clear_object(&post->review);
	g_free(post);
}

static gpointer
do_post(gpointer input, GCancellable *cancellable, GError **error)
{
	Post *post = input;
	g_autoptr(AiForge) forge = ai_forge_new(post->directory);

	return GINT_TO_POINTER(ai_forge_review_request(forge, post->shown, post->event, post->review, cancellable, error));
}

static void
on_posted(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
	{
		/* Nothing was posted, and every comment is still here: also when
		 * the branch moved on and the diff has to be read again. */
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	ai_gui_kit_say(kit, _("The review was posted"));
	on_clear_comments(kit, NULL, NULL);
}

static void
on_post(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Diff *self = ai_gui_kit_state(kit);
	Post *post = g_new0(Post, 1);
	g_autofree gchar *doing = g_strdup_printf(_("Posting the review of #%s"), self->argument);

	post->directory = g_strdup(self->directory != NULL ? self->directory : ai_gui_kit_directory(kit));
	post->shown = g_object_ref(self->shown);
	post->event = (AiForgeReviewEvent)GPOINTER_TO_INT(data);
	post->review = ai_review_copy(self->review);
	ai_gui_kit_act(kit, doing, do_post, post, post_free, on_posted, NULL);
}

static void
on_review_event(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Diff *self = ai_gui_kit_state(kit);
	g_autofree gchar *all = ai_review_get_n_comments(self->review) > 0 ? ai_review_dup_prompt(self->review)
		: g_strdup(_("No comments on lines."));
	g_autofree gchar *title = NULL;
	g_autofree gchar *text = g_strdup_printf(_("About commit %.12s. If somebody pushed since, nothing is posted and your comments stay.\n\n%s"),
	                                         self->shown != NULL && ai_forge_request_get_head_commit(self->shown) != NULL
	                                         ? ai_forge_request_get_head_commit(self->shown) : "?", all);
	AiForgeReviewEvent event = g_strcmp0(value, "approve") == 0 ? AI_FORGE_REVIEW_APPROVE
		: g_strcmp0(value, "changes") == 0 ? AI_FORGE_REVIEW_REQUEST_CHANGES : AI_FORGE_REVIEW_COMMENT;

	title = g_strdup_printf(event == AI_FORGE_REVIEW_APPROVE ? _("Approve #%s for everybody to see?")
	                        : event == AI_FORGE_REVIEW_REQUEST_CHANGES ? _("Request changes to #%s?")
	                        : _("Post these comments to #%s?"), self->argument);
	ai_gui_kit_confirm(kit, title, text, event == AI_FORGE_REVIEW_APPROVE ? _("Approve")
	                   : event == AI_FORGE_REVIEW_REQUEST_CHANGES ? _("Request changes") : _("Post the comments"),
	                   FALSE, on_post, GINT_TO_POINTER((gint)event), NULL);
}

static void
act_post(AiGuiKit *kit, AiGuiRow *row)
{
	GList *candidates = NULL;

	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PROMPT_ACTION, _("Comment"), _("say it, decide nothing"), "comment"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PROMPT_ACTION, _("Approve"), NULL, "approve"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PROMPT_ACTION, _("Request changes"), NULL, "changes"));
	ai_gui_kit_ask(kit, "panel-review", _("Post the review as"), NULL, candidates, TRUE, NULL, on_review_event, NULL, NULL);
}

static gchar *
why_post(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);

	return self->from == FROM_PR && self->shown != NULL && self->review != NULL ? NULL : g_strdup("");
}

/* ---- drawing ------------------------------------------------------------------------- */

typedef struct
{
	GWeakRef      kit;
	guint         serial;
	AiDiff       *diff;
	AiDiffLayout  layout;
	guint         columns;
} Draw;

static void
draw_free(gpointer data)
{
	Draw *draw = data;

	g_weak_ref_clear(&draw->kit);
	g_clear_object(&draw->diff);
	g_free(draw);
}

static void
clear_rendering(gpointer data)
{
	g_clear_object(&data);
}

/* Laying out twenty thousand lines takes longer than a frame. */
static void
draw_run(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Draw *draw = data;
	GPtrArray *all = g_ptr_array_new_with_free_func(clear_rendering);
	guint i;

	for (i = 0; i < ai_diff_get_n_files(draw->diff); i++)
	{
		AiDiffFile *file = ai_diff_get_file(draw->diff, i);

		g_ptr_array_add(all, ai_diff_file_get_is_loaded(file) || ai_diff_file_get_is_binary(file)
		                ? ai_diff_render_file(file, draw->layout, draw->columns) : NULL);
	}
	g_task_return_pointer(task, all, (GDestroyNotify)g_ptr_array_unref);
}

static void
on_drawn(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Draw *draw = g_task_get_task_data(G_TASK(result));
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(&draw->kit);
	g_autoptr(GPtrArray) all = g_task_propagate_pointer(G_TASK(result), NULL);
	Diff *self = kit != NULL ? ai_gui_kit_state(kit) : NULL;

	if (self == NULL || draw->serial != self->serial || all == NULL)
		return;
	g_clear_pointer(&self->renderings, g_ptr_array_unref);
	self->renderings = g_ptr_array_ref(all);
	self->drawn_columns = draw->columns;
	self->drawn_layout = draw->layout;
	rows_make(self);
	ai_gui_kit_show_content(kit);
	if (self->comment_soon)
	{
		self->comment_soon = FALSE;
		comment_begin(self, NULL);
	}
}

static void
draw(Diff *self)
{
	g_autoptr(GTask) task = NULL;
	Draw *input;
	guint columns = ai_gui_diff_view_get_columns(AI_GUI_DIFF_VIEW(self->view));

	if (self->diff == NULL)
		return;
	input = g_new0(Draw, 1);
	g_weak_ref_init(&input->kit, self->kit);
	input->serial = ++self->serial;
	input->diff = g_object_ref(self->diff);
	/* Not on screen yet: some width, and again when there is one. */
	input->columns = columns > 0 ? columns : 80;
	input->layout = self->layout >= 0 ? (AiDiffLayout)self->layout
		: input->columns >= SPLIT_FROM ? AI_DIFF_LAYOUT_SPLIT : AI_DIFF_LAYOUT_UNIFIED;
	task = g_task_new(NULL, NULL, on_drawn, NULL);
	g_task_set_task_data(task, input, draw_free);
	g_task_run_in_thread(task, draw_run);
}

static gboolean
on_redraw(gpointer user_data)
{
	Diff *self = user_data;

	g_clear_pointer(&self->redraw, g_source_unref);
	draw(self);
	return G_SOURCE_REMOVE;
}

/* While a width is being dragged only the last one is worth the work. */
static void
draw_soon(Diff *self, guint delay)
{
	if (self->redraw != NULL)
	{
		g_source_destroy(self->redraw);
		g_source_unref(self->redraw);
	}
	self->redraw = g_timeout_source_new(delay);
	g_source_set_callback(self->redraw, on_redraw, self, NULL);
	g_source_attach(self->redraw, g_main_context_get_thread_default());
}

static void
on_columns(AiGuiDiffView *view, gpointer user_data)
{
	Diff *self = user_data;

	if (self->diff != NULL && ai_gui_diff_view_get_columns(view) != self->drawn_columns)
		draw_soon(self, 90);
}

/* ---- files -------------------------------------------------------------------------------- */

static gint
file_row(Diff *self, guint file)
{
	g_autoptr(GArray) rows = rows_dup(self);
	guint i;

	for (i = 0; rows != NULL && i < rows->len; i++)
	{
		AiGuiDiffRow *row = &g_array_index(rows, AiGuiDiffRow, i);

		if (row->kind == AI_GUI_DIFF_FILE && row->file == file)
			return (gint)i;
	}
	return -1;
}

static void
on_file_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	g_autoptr(GError) error = NULL;
	gboolean loaded = ai_diff_file_load_finish(AI_DIFF_FILE(source), result, &error);

	g_weak_ref_clear(ref);
	g_free(ref);
	if (kit == NULL || ai_gui_kit_state(kit) == NULL || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (loaded)
		draw(ai_gui_kit_state(kit));
	else
		ai_gui_kit_show_error(kit, error->message);
}

static GWeakRef *
weak_kit(Diff *self)
{
	GWeakRef *ref = g_new0(GWeakRef, 1);

	g_weak_ref_init(ref, self->kit);
	return ref;
}

static void
file_load(Diff *self, guint index)
{
	AiDiffFile *file = ai_diff_get_file(self->diff, index);

	if (!ai_diff_file_get_is_loaded(file) && !ai_diff_file_get_is_binary(file))
		ai_diff_file_load_async(file, self->cancellable, on_file_loaded, weak_kit(self));
}

static void
file_go(Diff *self, guint file)
{
	gint row;

	if (self->diff == NULL || file >= ai_diff_get_n_files(self->diff))
		return;
	g_hash_table_remove(self->folded, GUINT_TO_POINTER(file));
	rows_make(self);
	file_load(self, file);
	row = file_row(self, file);
	if (row >= 0)
		ai_gui_diff_view_scroll_to(AI_GUI_DIFF_VIEW(self->view), row);
}

static void
on_fold(AiGuiDiffView *view, guint file, gpointer user_data)
{
	Diff *self = user_data;
	gint row;

	if (!g_hash_table_remove(self->folded, GUINT_TO_POINTER(file)))
		g_hash_table_add(self->folded, GUINT_TO_POINTER(file));
	else
		file_load(self, file);
	rows_make(self);
	row = file_row(self, file);
	if (row >= 0)
		ai_gui_diff_view_set_cursor(view, row, FALSE);
}

static void
on_file_picked(GtkListView *list, guint position, gpointer user_data)
{
	Diff *self = user_data;
	g_autoptr(AiGuiRow) row = g_list_model_get_item(G_LIST_MODEL(self->files), position);

	if (row != NULL && row->kind == AI_GUI_ROW_ITEM)
	{
		file_go(self, (guint)row->tag);
		gtk_widget_grab_focus(self->view);
	}
}

static gint
by_folder(gconstpointer a, gconstpointer b, gpointer data)
{
	AiDiff *diff = data;
	const gchar *x = ai_diff_file_get_path(ai_diff_get_file(diff, *(const guint *)a));
	const gchar *y = ai_diff_file_get_path(ai_diff_get_file(diff, *(const guint *)b));
	g_autofree gchar *left = g_path_get_dirname(x);
	g_autofree gchar *right = g_path_get_dirname(y);
	gint order = strcmp(left, right);

	return order != 0 ? order : strcmp(x, y);
}

/* The changed files under the folders they are in. */
static void
files_make(Diff *self)
{
	g_autoptr(GArray) order = g_array_new(FALSE, FALSE, sizeof(guint));
	g_autofree gchar *folder = NULL;
	guint i;

	self->syncing = TRUE;
	g_list_store_remove_all(self->files);
	for (i = 0; i < ai_diff_get_n_files(self->diff); i++)
		g_array_append_val(order, i);
	g_array_sort_with_data(order, by_folder, self->diff);
	for (i = 0; i < order->len; i++)
	{
		guint index = g_array_index(order, guint, i);
		AiDiffFile *file = ai_diff_get_file(self->diff, index);
		g_autofree gchar *dir = g_path_get_dirname(ai_diff_file_get_path(file));
		g_autofree gchar *name = g_path_get_basename(ai_diff_file_get_path(file));
		g_autofree gchar *id = g_strdup_printf("%u", index);
		g_autoptr(AiGuiRow) row = NULL;
		static const struct { const gchar *letter; AiGuiTone tone; } marks[] = {
			{ "M", AI_GUI_TONE_WARN }, { "A", AI_GUI_TONE_OK }, { "D", AI_GUI_TONE_BAD }, { "R", AI_GUI_TONE_WORK },
			{ "C", AI_GUI_TONE_WORK }, { "T", AI_GUI_TONE_WARN }
		};

		if (g_strcmp0(dir, folder) != 0)
		{
			g_autoptr(AiGuiRow) heading = ai_gui_row_new_heading(strcmp(dir, ".") == 0 ? _("Top folder") : dir);

			g_list_store_append(self->files, heading);
			g_free(folder);
			folder = g_strdup(dir);
		}
		row = ai_gui_row_new(id, name, NULL);
		row->tag = (gint)index;
		row->meta = ai_diff_file_get_is_binary(file) ? g_strdup("binary")
			: g_strdup_printf("+%u \xe2\x88\x92%u", ai_diff_file_get_additions(file), ai_diff_file_get_deletions(file));
		ai_gui_row_set_badge(row, marks[MIN(ai_diff_file_get_status(file), G_N_ELEMENTS(marks) - 1)].letter,
		                     marks[MIN(ai_diff_file_get_status(file), G_N_ELEMENTS(marks) - 1)].tone);
		g_list_store_append(self->files, row);
	}
	self->syncing = FALSE;
}

/* The list beside the lines says which file the cursor is in. */
static void
on_moved(AiGuiDiffView *view, gpointer user_data)
{
	Diff *self = user_data;
	const AiGuiDiffRow *row = cursor_row(self, self->rows);
	gint file = row != NULL ? (gint)row->file : -1;
	guint i;

	if (self->syncing || file < 0 || !gtk_widget_get_visible(self->files_box))
		return;
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->files)); i++)
	{
		g_autoptr(AiGuiRow) entry = g_list_model_get_item(G_LIST_MODEL(self->files), i);

		if (entry->kind == AI_GUI_ROW_ITEM && entry->tag == file)
		{
			gtk_single_selection_set_selected(self->file_selection, i);
			return;
		}
	}
}

static void
on_file_chosen(AiGuiKit *kit, const gchar *value, gpointer data)
{
	file_go(ai_gui_kit_state(kit), (guint)g_ascii_strtoull(value, NULL, 10));
	gtk_widget_grab_focus(((Diff *)ai_gui_kit_state(kit))->view);
}

static void
act_files(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);
	GList *candidates = NULL;
	guint i;

	if (self->diff == NULL)
		return;
	for (i = 0; i < ai_diff_get_n_files(self->diff); i++)
	{
		AiDiffFile *file = ai_diff_get_file(self->diff, i);
		g_autofree gchar *path = ai_diff_file_dup_display_path(file);
		g_autofree gchar *value = g_strdup_printf("%u", i);
		g_autofree gchar *counts = g_strdup_printf("+%u -%u", ai_diff_file_get_additions(file), ai_diff_file_get_deletions(file));

		candidates = g_list_prepend(candidates, ai_candidate_new(AI_CANDIDATE_FILE, path, counts, value));
	}
	ai_gui_kit_ask(kit, "panel-diff-file", _("File"), NULL, g_list_reverse(candidates), TRUE, NULL, on_file_chosen, NULL, NULL);
}

/* ---- reading -------------------------------------------------------------------------------- */

typedef struct
{
	gchar    *directory;
	gchar    *session;
	From      from;
	gchar    *argument;
	gboolean  whitespace;
	gchar    *review_id;
	AiForgeRequest *shown;
} Look;

typedef struct
{
	AiDiff   *diff;
	AiReview *review;
	AiForgeRequest *shown;
} Found;

static void
look_free(gpointer data)
{
	Look *look = data;

	g_free(look->directory);
	g_free(look->session);
	g_free(look->argument);
	g_free(look->review_id);
	g_clear_object(&look->shown);
	g_free(look);
}

static void
found_free(gpointer data)
{
	Found *found = data;

	g_clear_object(&found->diff);
	g_clear_object(&found->review);
	g_clear_object(&found->shown);
	g_free(found);
}

static gpointer
do_look(gpointer input, GCancellable *cancellable, GError **error)
{
	static const AiDiffKind kinds[] = {
		AI_DIFF_KIND_TURN, AI_DIFF_KIND_UNCOMMITTED, AI_DIFF_KIND_BRANCH, AI_DIFF_KIND_COMMIT, AI_DIFF_KIND_BRANCH,
		AI_DIFF_KIND_BRANCH
	};
	Look *look = input;
	g_autoptr(AiDiff) diff = NULL;
	Found *found;

	if (look->from == FROM_PR)
	{
		g_autoptr(AiForge) forge = ai_forge_new(look->directory);

		/* One object from here to the review: its commit is what was read. */
		if (look->shown == NULL)
			look->shown = ai_forge_get_request(forge, (guint)g_ascii_strtoull(look->argument, NULL, 10), cancellable, error);
		if (look->shown != NULL)
			diff = ai_forge_diff_request(forge, look->shown, cancellable, error);
	}
	else
	{
		g_autoptr(AiDiffSource) source = ai_diff_source_new(look->directory, look->session);

		g_object_set(source, "ignore-whitespace", look->whitespace, NULL);
		if (look->from == FROM_BETWEEN)
		{
			g_auto(GStrv) ends = g_strsplit(look->argument != NULL ? look->argument : "", " ", 2);

			diff = ai_diff_source_between(source, ends[0], ends[0] != NULL ? ends[1] : NULL, _("Checkpoint and now"), cancellable, error);
		}
		else
			diff = ai_diff_source_load(source, look->from == FROM_TURN && look->argument == NULL ? AI_DIFF_KIND_LATEST_TURN
			                           : kinds[look->from], look->argument, cancellable, error);
	}
	if (diff == NULL)
		return NULL;
	found = g_new0(Found, 1);
	found->diff = g_steal_pointer(&diff);
	found->shown = g_steal_pointer(&look->shown);
	found->review = ai_review_new(look->review_id);
	/* Comments that cannot be read are no reason to hide the diff. */
	ai_review_load(found->review, cancellable, NULL);
	return found;
}

static void
on_lines(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	g_autoptr(GError) error = NULL;
	gboolean loaded = ai_diff_load_all_finish(AI_DIFF(source), result, &error);
	Diff *self = kit != NULL ? ai_gui_kit_state(kit) : NULL;

	g_weak_ref_clear(ref);
	g_free(ref);
	if (self == NULL || self->diff != AI_DIFF(source) || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (!loaded)
		ai_gui_kit_show_error(kit, error->message);
	if (self->review != NULL)
		ai_review_reanchor(self->review, self->diff);
	files_make(self);
	caption_make(self);
	draw(self);
}

static void
on_found(AiGuiKit *kit, gpointer result, const GError *error)
{
	Diff *self = ai_gui_kit_state(kit);
	Found *found = result;

	if (error != NULL)
	{
		if (self->from == FROM_TURN && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			ai_gui_kit_show_empty(kit, "document-edit-symbolic", _("No turn to show"),
			                      _("Files are noted before and after each turn in a git repository. Send a message, or look at the uncommitted changes."));
		else
			ai_gui_kit_show_error(kit, error->message);
		return;
	}
	g_set_object(&self->diff, found->diff);
	g_set_object(&self->review, found->review);
	g_set_object(&self->shown, found->shown);
	g_clear_pointer(&self->renderings, g_ptr_array_unref);
	self->renderings = g_ptr_array_new_with_free_func(clear_rendering);
	g_hash_table_remove_all(self->folded);
	caption_make(self);
	if (ai_diff_get_n_files(self->diff) == 0)
	{
		ai_gui_kit_show_empty(kit, "object-select-symbolic", _("Nothing changed"),
		                      self->from == FROM_TURN ? _("This turn left every file as it was.")
		                      : self->from == FROM_BRANCH ? _("This branch has nothing its base does not have.")
		                      : _("Every file is as it was committed."));
		return;
	}
	files_make(self);
	rows_make(self);
	ai_gui_kit_show_content(kit);
	ai_diff_load_all_async(self->diff, LINES_AT_ONCE, self->cancellable, on_lines, weak_kit(self));
	ai_gui_kit_update_acts(kit);
}

static void
on_refresh(AiGuiKit *kit)
{
	Diff *self = ai_gui_kit_state(kit);
	const gchar *directory = self->directory != NULL ? self->directory : ai_gui_kit_directory(kit);
	const gchar *session = ai_gui_kit_session_id(kit);
	Look *look;

	if (directory == NULL && !ai_gui_kit_need_session(kit))
		return;
	g_cancellable_cancel(self->cancellable);
	g_object_unref(self->cancellable);
	self->cancellable = g_cancellable_new();
	look = g_new0(Look, 1);
	look->directory = g_strdup(directory);
	look->session = g_strdup(session);
	look->from = self->from;
	look->argument = g_strdup(self->argument);
	look->whitespace = self->whitespace;
	/* The one the pull request panel showed, once; reading again is asking
	 * for the newest. */
	if (self->from == FROM_PR && ai_gui_kit_window(kit) != NULL)
	{
		GObject *window = G_OBJECT(ai_gui_kit_window(kit));
		AiForgeRequest *handed = g_object_get_data(window, "ai-shown-request");

		if (handed != NULL && ai_forge_request_get_number(handed) == (guint)g_ascii_strtoull(self->argument, NULL, 10))
			look->shown = g_object_ref(handed);
		if (directory != NULL)
			g_object_set_data(window, "ai-shown-request", NULL);
	}
	look->review_id = self->from == FROM_PR ? g_strdup_printf("%s#%s", directory, self->argument)
		: self->from == FROM_AT ? g_strdup(directory) : g_strdup(session != NULL ? session : directory);
	ai_gui_kit_show_loading(kit, _("Comparing…"));
	ai_gui_kit_load(kit, do_look, look, look_free, on_found, found_free);
}

/* ---- which changes ------------------------------------------------------------------------------ */

static gpointer
do_commits(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiDiffSource) source = ai_diff_source_new(input, NULL);
	g_autoptr(GError) problem = NULL;
	GList *list = ai_diff_source_list_commits(source, 200, cancellable, &problem);
	GPtrArray *all = g_ptr_array_new_with_free_func(g_object_unref);
	GList *l;

	if (problem != NULL)
	{
		g_ptr_array_unref(all);
		g_propagate_error(error, g_steal_pointer(&problem));
		return NULL;
	}
	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(all, l->data);
	g_list_free(list);
	return all;
}

static void
on_commit_chosen(AiGuiKit *kit, const gchar *value, gpointer data)
{
	g_autofree gchar *argument = g_strdup_printf("commit %s", value);

	diff_open(ai_gui_kit_state(kit), argument);
}

static void
on_commits(AiGuiKit *kit, gpointer result, const GError *error)
{
	GPtrArray *all = result;
	GList *candidates = NULL;
	guint i;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	for (i = 0; i < all->len; i++)
	{
		AiDiffCommit *commit = g_ptr_array_index(all, i);
		g_autofree gchar *subject = ai_gui_plain_line(ai_diff_commit_get_subject(commit));
		g_autofree gchar *when = ai_gui_format_relative_time(ai_diff_commit_get_time(commit));
		g_autofree gchar *author = ai_gui_plain_line(ai_diff_commit_get_author(commit));
		g_autofree gchar *detail = g_strdup_printf("%.9s  %s  %s", ai_diff_commit_get_id(commit), author, when);

		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_DIFF, subject, detail, ai_diff_commit_get_id(commit)));
	}
	if (candidates == NULL)
		ai_gui_kit_say(kit, _("There are no commits here yet"));
	else
		ai_gui_kit_ask(kit, "panel-commit", _("Commit"), NULL, candidates, TRUE, NULL, on_commit_chosen, NULL, NULL);
}

static void
ask_commit(Diff *self)
{
	const gchar *directory = self->directory != NULL ? self->directory : ai_gui_kit_directory(self->kit);

	if (directory != NULL)
		ai_gui_kit_act(self->kit, _("Reading the history"), do_commits, g_strdup(directory), g_free, on_commits,
		               (GDestroyNotify)g_ptr_array_unref);
}

static void
source_sync(Diff *self)
{
	self->syncing = TRUE;
	adw_toggle_group_set_active_name(ADW_TOGGLE_GROUP(self->sources),
	                                 self->from <= FROM_COMMIT ? SOURCES[self->from] : NULL);
	gtk_widget_set_visible(self->sources, self->from <= FROM_COMMIT);
	self->syncing = FALSE;
}

static gint
number_of(const gchar *text)
{
	gchar *end = NULL;
	guint64 value = text != NULL ? g_ascii_strtoull(text, &end, 10) : 0;

	return end != NULL && end != text && *end == '\0' && value < G_MAXINT ? (gint)value : -1;
}

/* Sets what is shown from an argument; nothing is read yet. */
static gboolean
diff_parse(Diff *self, const gchar *argument)
{
	g_auto(GStrv) parts = g_strsplit(argument != NULL ? argument : "", " ", 2);
	const gchar *word = parts[0] != NULL ? parts[0] : "";
	const gchar *rest = parts[0] != NULL && parts[1] != NULL && *parts[1] != '\0' ? parts[1] : NULL;

	if (strcmp(word, "comment") == 0)
	{
		self->comment_soon = self->diff == NULL;
		if (self->diff != NULL)
			comment_begin(self, NULL);
		return self->diff == NULL;
	}
	if (strcmp(word, "commits") == 0 && rest == NULL)
	{
		ask_commit(self);
		return self->diff == NULL;
	}
	if (strcmp(word, "at") != 0)
		g_clear_pointer(&self->directory, g_free);
	g_clear_pointer(&self->argument, g_free);
	if (strcmp(word, "uncommitted") == 0)
		self->from = FROM_UNCOMMITTED;
	else if (strcmp(word, "branch") == 0)
	{
		self->from = FROM_BRANCH;
		self->argument = g_strdup(rest);
	}
	else if ((strcmp(word, "commit") == 0 || strcmp(word, "commits") == 0) && rest != NULL)
	{
		self->from = FROM_COMMIT;
		self->argument = g_strdup(rest);
	}
	else if (strcmp(word, "pr") == 0 && number_of(rest) > 0)
	{
		self->from = FROM_PR;
		self->argument = g_strdup(rest);
	}
	else if (strcmp(word, "at") == 0 && rest != NULL)
	{
		self->from = FROM_AT;
		g_free(self->directory);
		self->directory = g_strdup(rest);
	}
	else if (strcmp(word, "between") == 0 && rest != NULL)
	{
		self->from = FROM_BETWEEN;
		self->argument = g_strdup(rest);
	}
	else
	{
		self->from = FROM_TURN;
		self->argument = number_of(rest) >= 0 ? g_strdup(rest) : NULL;
	}
	source_sync(self);
	return TRUE;
}

static void
diff_open(Diff *self, const gchar *argument)
{
	if (diff_parse(self, argument))
		ai_gui_kit_refresh(self->kit);
}

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	diff_open(ai_gui_kit_state(kit), argument);
}

static void
on_source(AdwToggleGroup *group, GParamSpec *pspec, gpointer user_data)
{
	Diff *self = user_data;
	const gchar *name = adw_toggle_group_get_active_name(group);

	if (self->syncing || name == NULL)
		return;
	if (strcmp(name, "commit") == 0)
	{
		/* Until one is chosen what is shown stays, and so does its mark. */
		ask_commit(self);
		source_sync(self);
		return;
	}
	diff_open(self, name);
}

static void
on_turn_chosen(AiGuiKit *kit, const gchar *value, gpointer data)
{
	g_autofree gchar *argument = g_strdup_printf("%s", value);

	diff_open(ai_gui_kit_state(kit), argument);
}

static gpointer
do_last_turn(gpointer input, GCancellable *cancellable, GError **error)
{
	gchar **names = input;
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(names[0], names[1]);

	return GINT_TO_POINTER(ai_checkpoint_store_get_last_turn(store, cancellable, error) + 1);
}

static void
on_last_turn(AiGuiKit *kit, gpointer result, const GError *error)
{
	gint last = GPOINTER_TO_INT(result) - 1;
	GList *candidates = NULL;

	if (error != NULL || last < 0)
	{
		ai_gui_kit_say(kit, "%s", error != NULL ? error->message : _("No turn was noted yet"));
		return;
	}
	for (; last >= 0; last--)
	{
		g_autofree gchar *label = g_strdup_printf(_("Turn %d"), last);
		g_autofree gchar *value = g_strdup_printf("turn %d", last);

		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_DIFF, label, NULL, value));
	}
	ai_gui_kit_ask(kit, "panel-turn", _("Turn"), NULL, candidates, TRUE, NULL, on_turn_chosen, NULL, NULL);
}

static void
act_turn(AiGuiKit *kit, AiGuiRow *row)
{
	gchar **names;

	if (ai_gui_kit_session(kit) == NULL)
		return;
	names = g_new0(gchar *, 3);
	names[0] = g_strdup(ai_gui_kit_directory(kit));
	names[1] = g_strdup(ai_gui_kit_session_id(kit));
	ai_gui_kit_act(kit, _("Reading the turns"), do_last_turn, names, (GDestroyNotify)g_strfreev, on_last_turn, NULL);
}

/* ---- the other actions ------------------------------------------------------------------------- */

static void
act_layout(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);

	self->layout = self->drawn_layout == AI_DIFF_LAYOUT_SPLIT ? AI_DIFF_LAYOUT_UNIFIED : AI_DIFF_LAYOUT_SPLIT;
	draw(self);
}

static void
act_whitespace(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);

	self->whitespace = !self->whitespace;
	ai_gui_kit_say(kit, "%s", self->whitespace ? _("Changes in white space are left out") : _("Changes in white space are shown"));
	ai_gui_kit_refresh(kit);
}

static gchar *
why_whitespace(AiGuiKit *kit, AiGuiRow *row)
{
	return ((Diff *)ai_gui_kit_state(kit))->from == FROM_PR ? g_strdup(_("the forge decides that for a pull request")) : NULL;
}

static void
find(Diff *self, gboolean backwards, gboolean here)
{
	g_autoptr(GArray) rows = rows_dup(self);
	AiGuiDiffView *view = AI_GUI_DIFF_VIEW(self->view);
	gint from = ai_gui_diff_view_get_cursor(view);
	gint at;

	if (rows == NULL || self->needle == NULL)
		return;
	at = ai_gui_diff_search(self->diff, self->renderings, rows, self->needle, here ? from - 1 : from, backwards);
	if (at >= 0)
		ai_gui_diff_view_set_cursor(view, at, FALSE);
	else
		ai_gui_kit_say(self->kit, _("Not found: %s"), self->needle);
}

static void
on_search(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(user_data);
	Diff *self = kit != NULL ? ai_gui_kit_state(kit) : NULL;

	if (self == NULL)
		return;
	g_free(self->needle);
	self->needle = value != NULL && *value != '\0' ? g_strdup(value) : NULL;
	ai_gui_diff_view_set_needle(AI_GUI_DIFF_VIEW(self->view), self->needle);
	gtk_widget_grab_focus(self->view);
}

static void
on_search_typed(const gchar *input, gint direction, gpointer user_data)
{
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(user_data);
	Diff *self = kit != NULL ? ai_gui_kit_state(kit) : NULL;

	if (self == NULL)
		return;
	g_free(self->needle);
	self->needle = input != NULL && *input != '\0' ? g_strdup(input) : NULL;
	ai_gui_diff_view_set_needle(AI_GUI_DIFF_VIEW(self->view), self->needle);
	if (self->needle != NULL)
		find(self, direction < 0, direction == 0);
}

static void
weak_kit_free(gpointer data)
{
	g_weak_ref_clear(data);
	g_free(data);
}

static void
act_search(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);
	AiMinibuffer *minibuffer = ai_gui_kit_window(kit) != NULL ? ai_gui_window_get_minibuffer(ai_gui_kit_window(kit)) : NULL;

	if (minibuffer == NULL || self->diff == NULL)
		return;
	ai_minibuffer_read_search(minibuffer, "panel-diff-search", _("Search the diff"), self->needle, on_search, weak_kit(self), weak_kit_free);
	ai_minibuffer_set_search_func(minibuffer, on_search_typed, weak_kit(self), weak_kit_free);
}

static void
act_open(AiGuiKit *kit, AiGuiRow *unused)
{
	Diff *self = ai_gui_kit_state(kit);
	g_autoptr(GArray) rows = rows_dup(self);
	const AiGuiDiffRow *row = cursor_row(self, rows);
	g_autofree gchar *argument = NULL;
	AiDiffFile *file;
	guint number = 0;

	if (row == NULL || ai_gui_kit_window(kit) == NULL)
		return;
	file = ai_diff_get_file(self->diff, row->file);
	if (row->new_line >= 0)
		ai_diff_file_get_line(file, (guint)row->new_line, NULL, NULL, &number, NULL, NULL);
	if (ai_diff_file_get_status(file) == AI_DIFF_DELETED)
	{
		ai_gui_kit_say(kit, _("This file was deleted"));
		return;
	}
	if (self->directory != NULL)
		argument = g_strdup_printf("%s/%s:%u", self->directory, ai_diff_file_get_path(file), MAX(number, 1));
	else
		argument = g_strdup_printf("%s:%u", ai_diff_file_get_path(file), MAX(number, 1));
	ai_gui_window_open_panel(ai_gui_kit_window(kit), "files", argument);
}

static void
act_copy(AiGuiKit *kit, AiGuiRow *unused)
{
	Diff *self = ai_gui_kit_state(kit);
	g_autoptr(GArray) rows = rows_dup(self);
	g_autoptr(GString) out = g_string_new(NULL);
	gint old_line = -2, new_line = -2;
	guint first, last, i;

	if (rows == NULL || rows->len == 0)
		return;
	ai_gui_diff_view_get_range(AI_GUI_DIFF_VIEW(self->view), &first, &last);
	/* The lines themselves: no numbers, no wrapping. */
	for (i = first; i <= last && i < rows->len; i++)
	{
		const AiGuiDiffRow *row = &g_array_index(rows, AiGuiDiffRow, i);
		const gchar *text = NULL;
		gint line = row->new_line >= 0 ? row->new_line : row->old_line;

		if (row->kind != AI_GUI_DIFF_LINE || (row->old_line == old_line && row->new_line == new_line))
			continue;
		old_line = row->old_line;
		new_line = row->new_line;
		ai_diff_file_get_line(ai_diff_get_file(self->diff, row->file), (guint)line, NULL, NULL, NULL, &text, NULL);
		g_string_append(out, text);
		g_string_append_c(out, '\n');
	}
	if (out->len == 0)
		return;
	gdk_clipboard_set_text(gtk_widget_get_clipboard(self->view), out->str);
	ai_gui_kit_say(kit, _("Copied"));
}

static void
act_fold_all(AiGuiKit *kit, AiGuiRow *row)
{
	Diff *self = ai_gui_kit_state(kit);
	guint i;

	if (self->diff == NULL)
		return;
	if (g_hash_table_size(self->folded) > 0)
		g_hash_table_remove_all(self->folded);
	else
		for (i = 0; i < ai_diff_get_n_files(self->diff); i++)
			g_hash_table_add(self->folded, GUINT_TO_POINTER(i));
	rows_make(self);
}

/* The next row of a kind, for ] [ and J K. */
static void
jump(Diff *self, AiGuiDiffRowKind kind, gint step)
{
	g_autoptr(GArray) rows = rows_dup(self);
	gint at = ai_gui_diff_view_get_cursor(AI_GUI_DIFF_VIEW(self->view)) + step;

	for (; rows != NULL && at >= 0 && at < (gint)rows->len; at += step)
		if (g_array_index(rows, AiGuiDiffRow, at).kind == kind &&
		    (kind != AI_GUI_DIFF_COMMENT || g_array_index(rows, AiGuiDiffRow, at).row == 0))
		{
			ai_gui_diff_view_scroll_to(AI_GUI_DIFF_VIEW(self->view), kind == AI_GUI_DIFF_FILE ? at : MAX(at - 2, 0));
			ai_gui_diff_view_set_cursor(AI_GUI_DIFF_VIEW(self->view), at, FALSE);
			return;
		}
}

static gboolean
on_key(AiGuiKit *kit, const gchar *key)
{
	Diff *self = ai_gui_kit_state(kit);
	AiGuiDiffView *view = AI_GUI_DIFF_VIEW(self->view);
	gint at = ai_gui_diff_view_get_cursor(view);
	gint page = (gint)ai_gui_diff_view_get_page(view);
	gboolean marked = ai_gui_diff_view_has_range(view);

	if (strcmp(key, "1") == 0 || strcmp(key, "2") == 0 || strcmp(key, "3") == 0)
	{
		diff_open(self, SOURCES[key[0] - '1']);
		return TRUE;
	}
	if (strcmp(key, "4") == 0)
	{
		ask_commit(self);
		return TRUE;
	}
	if (self->diff == NULL || at < 0)
		return FALSE;
	if (strcmp(key, "j") == 0 || strcmp(key, "Down") == 0)
		ai_gui_diff_view_set_cursor(view, at + 1, marked);
	else if (strcmp(key, "k") == 0 || strcmp(key, "Up") == 0)
		ai_gui_diff_view_set_cursor(view, at - 1, marked);
	else if (strcmp(key, "S-Down") == 0)
		ai_gui_diff_view_set_cursor(view, at + 1, TRUE);
	else if (strcmp(key, "S-Up") == 0)
		ai_gui_diff_view_set_cursor(view, at - 1, TRUE);
	else if (strcmp(key, "C-d") == 0)
		ai_gui_diff_view_set_cursor(view, at + page / 2, marked);
	else if (strcmp(key, "C-u") == 0)
		ai_gui_diff_view_set_cursor(view, at - page / 2, marked);
	else if (strcmp(key, "Page_Down") == 0 || strcmp(key, "SPC") == 0)
		ai_gui_diff_view_set_cursor(view, at + page - 2, marked);
	else if (strcmp(key, "Page_Up") == 0)
		ai_gui_diff_view_set_cursor(view, at - page + 2, marked);
	else if (strcmp(key, "g") == 0 || strcmp(key, "Home") == 0)
		ai_gui_diff_view_set_cursor(view, 0, marked);
	else if (strcmp(key, "G") == 0 || strcmp(key, "End") == 0)
		ai_gui_diff_view_set_cursor(view, G_MAXINT, marked);
	else if (strcmp(key, "v") == 0)
		ai_gui_diff_view_toggle_mark(view);
	else if (strcmp(key, "ESC") == 0 && marked)
		ai_gui_diff_view_toggle_mark(view);
	else if (strcmp(key, "]") == 0)
		jump(self, AI_GUI_DIFF_HUNK, 1);
	else if (strcmp(key, "[") == 0)
		jump(self, AI_GUI_DIFF_HUNK, -1);
	else if (strcmp(key, "J") == 0)
		jump(self, AI_GUI_DIFF_FILE, 1);
	else if (strcmp(key, "K") == 0)
		jump(self, AI_GUI_DIFF_FILE, -1);
	else if (strcmp(key, "}") == 0)
		jump(self, AI_GUI_DIFF_COMMENT, 1);
	else if (strcmp(key, "{") == 0)
		jump(self, AI_GUI_DIFF_COMMENT, -1);
	else if (strcmp(key, "n") == 0)
		find(self, FALSE, FALSE);
	else if (strcmp(key, "N") == 0)
		find(self, TRUE, FALSE);
	else if (strcmp(key, "TAB") == 0 || strcmp(key, "RET") == 0)
	{
		g_autoptr(GArray) rows = rows_dup(self);
		const AiGuiDiffRow *row = cursor_row(self, rows);

		if (strcmp(key, "RET") == 0 && row != NULL && row->kind == AI_GUI_DIFF_LINE)
			act_open(kit, NULL);
		else if (row != NULL)
			on_fold(view, row->file, self);
	}
	else
		return FALSE;
	return TRUE;
}

static const AiGuiAct ACTS[] = {
	{ "c", N_("Comment"), "user-available-symbolic", AI_GUI_ACT_PANEL, act_comment, NULL },
	{ "x", N_("Delete this comment"), NULL, AI_GUI_ACT_PANEL, act_remove_comment, why_comments },
	{ "S", N_("Put the comments in a message"), "mail-send-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_to_composer, why_comments },
	{ "P", N_("Post as a review"), "media-playlist-shuffle-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_post, why_post },
	{ "s", N_("One column or two"), "view-dual-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_layout, NULL },
	{ "/", N_("Search"), "system-search-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_search, NULL },
	{ "f", N_("Go to a file"), NULL, AI_GUI_ACT_PANEL, act_files, NULL },
	{ "t", N_("Choose a turn"), NULL, AI_GUI_ACT_PANEL, act_turn, NULL },
	{ "w", N_("Leave out white space"), NULL, AI_GUI_ACT_PANEL, act_whitespace, why_whitespace },
	{ "o", N_("Open the file at this line"), NULL, AI_GUI_ACT_PANEL, act_open, NULL },
	{ "y", N_("Copy the lines"), NULL, AI_GUI_ACT_PANEL, act_copy, NULL },
	{ "z", N_("Close or open every file"), NULL, AI_GUI_ACT_PANEL, act_fold_all, NULL },
	{ "D", N_("Delete all comments"), NULL, AI_GUI_ACT_PANEL | AI_GUI_ACT_DANGER, act_clear_comments, why_comments },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_switched(AiGuiKit *kit)
{
	Diff *self = ai_gui_kit_state(kit);

	g_clear_object(&self->diff);
	g_clear_object(&self->review);
	g_clear_pointer(&self->rows, g_array_unref);
	gtk_widget_set_visible(self->pill, FALSE);
	ai_gui_diff_view_set(AI_GUI_DIFF_VIEW(self->view), NULL, NULL, NULL);
}

static void
on_resized(AiGuiKit *kit)
{
	Diff *self = ai_gui_kit_state(kit);

	gtk_widget_set_visible(self->files_box, ai_gui_kit_get_wide(kit));
}

static GtkWidget *
diff_create(AiGuiWindow *window, const gchar *argument)
{
	Diff *self = g_new0(Diff, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, diff_free);
	GtkWidget *scroll, *files_scroll, *list, *content;
	guint i;
	static const gchar *const labels[] = { N_("Turn"), N_("Uncommitted"), N_("Branch"), N_("Commit") };

	self->kit = AI_GUI_KIT(panel);
	self->layout = -1;
	self->cancellable = g_cancellable_new();
	self->folded = g_hash_table_new(NULL, NULL);
	self->renderings = g_ptr_array_new_with_free_func(clear_rendering);

	self->sources = adw_toggle_group_new();
	gtk_widget_add_css_class(self->sources, "ai-segment");
	gtk_widget_add_css_class(self->sources, "round");
	adw_toggle_group_set_homogeneous(ADW_TOGGLE_GROUP(self->sources), FALSE);
	for (i = 0; i < G_N_ELEMENTS(SOURCES); i++)
	{
		AdwToggle *toggle = adw_toggle_new();

		adw_toggle_set_name(toggle, SOURCES[i]);
		adw_toggle_set_label(toggle, _(labels[i]));
		adw_toggle_group_add(ADW_TOGGLE_GROUP(self->sources), toggle);
	}
	g_signal_connect(self->sources, "notify::active-name", G_CALLBACK(on_source), self);
	ai_gui_kit_set_top(self->kit, self->sources);

	self->view = ai_gui_diff_view_new();
	g_signal_connect(self->view, "columns", G_CALLBACK(on_columns), self);
	g_signal_connect(self->view, "fold", G_CALLBACK(on_fold), self);
	g_signal_connect(self->view, "moved", G_CALLBACK(on_moved), self);
	scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), self->view);
	gtk_widget_set_hexpand(scroll, TRUE);

	self->files = g_list_store_new(AI_GUI_TYPE_ROW);
	self->file_selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(self->files)));
	gtk_single_selection_set_autoselect(self->file_selection, FALSE);
	list = ai_gui_row_list_new(GTK_SELECTION_MODEL(g_object_ref(self->file_selection)));
	gtk_list_view_set_single_click_activate(GTK_LIST_VIEW(list), TRUE);
	g_signal_connect(list, "activate", G_CALLBACK(on_file_picked), self);
	files_scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(files_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(files_scroll), list);
	gtk_widget_set_size_request(files_scroll, 210, -1);
	self->files_box = files_scroll;
	gtk_widget_set_visible(files_scroll, FALSE);
	content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_box_append(GTK_BOX(content), files_scroll);
	gtk_box_append(GTK_BOX(content), scroll);
	ai_gui_kit_set_resized(self->kit, on_resized);
	ai_gui_kit_set_content(self->kit, content);

	self->pill = ai_gui_kit_pill_new(self->kit, _("Comment on the lines marked"), _("Comment"), on_comment, comment_leave);
	gtk_widget_set_visible(self->pill, FALSE);
	ai_gui_kit_set_bottom(self->kit, self->pill);

	ai_gui_kit_set_key_hook(self->kit, on_key);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	ai_gui_kit_set_switched(self->kit, on_switched);
	ai_gui_kit_set_go(self->kit, "diff", on_go);
	ai_gui_kit_add_key_help(self->kit, "1 2 3 4", _("latest turn, uncommitted, branch, a commit"));
	ai_gui_kit_add_key_help(self->kit, "j k  C-d C-u", _("move the cursor"));
	ai_gui_kit_add_key_help(self->kit, "v  S-Down", _("mark lines"));
	ai_gui_kit_add_key_help(self->kit, "] [", _("next and previous change"));
	ai_gui_kit_add_key_help(self->kit, "J K", _("next and previous file"));
	ai_gui_kit_add_key_help(self->kit, "} {", _("next and previous comment"));
	ai_gui_kit_add_key_help(self->kit, "n N", _("next and previous match"));
	ai_gui_kit_add_key_help(self->kit, "TAB", _("close or open the file"));
	diff_parse(self, argument);
	ai_gui_kit_refresh(self->kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_diff = {
	"diff", N_("Diff"), "document-edit-symbolic", "diff-turn", FALSE,
	diff_create, ai_gui_kit_set_session, ai_gui_kit_key
};
