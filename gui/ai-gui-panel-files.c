/*
 * ai-gui-panel-files.c - The project's files: look, edit, save
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Argument: "PATH[:LINE]", from the project's folder or absolute.
 *
 * Nothing outside the project is written.  A link that leads out of it is
 * shown and cannot be edited.  Saving compares what is on disk with what
 * was read, since an agent may be writing the same file.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"
#include "ai-gui-content.h"
#include "ai-gui-style.h"

#include "core/ai-theme.h"

#ifdef AI_HAVE_GTKSOURCE
#include <gtksourceview/gtksource.h>
#endif

#include <string.h>

#define FIND_MAX  (20000)
#define FOUND_MAX (200)

typedef struct
{
	AiGuiDocument *document;
	gchar         *name;       /* as it was asked for */
	GtkWidget     *child;      /* in the tab view; borrowed */
	GtkWidget     *view;       /* text view, or NULL */
	GtkWidget     *stack;      /* "edit" and "preview" */
	GtkTextBuffer *buffer;
	gint           line;       /* to go to, 0 for none */
	gboolean       told;       /* about a change on disk */
} Doc;

typedef struct
{
	AiGuiKit           *kit;
	gchar              *soon;      /* an argument that waits for a session */
	GHashTable         *open;      /* folders that are unfolded */
	GHashTable         *children;  /* folder -> GPtrArray of AiGuiFile */
	GHashTable         *state;     /* path -> git's letter */
	GPtrArray          *all;       /* every path, for the filter; or NULL */
	GListStore         *rows;
	GtkSingleSelection *selection;
	GtkWidget          *list;
	GtkWidget          *tree;      /* filter and list */
	GtkWidget          *filter;
	GtkWidget          *paned;
	GtkWidget          *docs;
	AdwTabView         *tabs;
	GtkWidget          *welcome;
	gboolean            reading;   /* narrow: a file is in front */
	gchar              *reveal;    /* to select once it is listed */
	AiReview           *review;    /* comments on lines, of every file */
	gchar              *review_of; /* whose: a session's id */
	GtkWidget          *notes;     /* what was collected, above the field */
	GtkWidget          *pill;
	gint                from;      /* the lines that are being commented on */
	gint                to;
} Files;

static void doc_open(Files *self, const gchar *path, gint line);
static void rows_make(Files *self);
static void notes_make(Files *self);
static void notes_load(Files *self);
static void mark_lines(Files *self, Doc *doc);

static const gchar *
root_of(Files *self)
{
	return ai_gui_kit_directory(self->kit);
}

/* ---- drafts ------------------------------------------------------------------------- */

/* What was typed and not saved outlives the panel, in the window. */
static GHashTable *
drafts(Files *self)
{
	AiGuiWindow *window = ai_gui_kit_window(self->kit);
	GHashTable *all;

	if (window == NULL)
		return NULL;
	all = g_object_get_data(G_OBJECT(window), "ai-file-drafts");
	if (all == NULL)
	{
		all = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		g_object_set_data_full(G_OBJECT(window), "ai-file-drafts", all, (GDestroyNotify)g_hash_table_unref);
	}
	return all;
}

static gchar *
doc_full_path(Doc *doc)
{
	return doc->document->outside ? g_strdup(doc->document->path) : g_build_filename(doc->document->root, doc->document->path, NULL);
}

static gchar *
doc_dup_text(Doc *doc)
{
	GtkTextIter start, end;
	gchar *text;

	gtk_text_buffer_get_bounds(doc->buffer, &start, &end);
	text = gtk_text_buffer_get_text(doc->buffer, &start, &end, TRUE);
	if (doc->document->crlf)
	{
		/* The view has lines; the file keeps the ends it had. */
		g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
		guint i;

		for (i = 0; lines[i] != NULL; i++)
			if (g_str_has_suffix(lines[i], "\r"))
				lines[i][strlen(lines[i]) - 1] = '\0';
		g_free(text);
		text = g_strjoinv("\r\n", lines);
	}
	return text;
}

static gboolean
doc_is_modified(Doc *doc)
{
	return doc != NULL && doc->buffer != NULL && gtk_text_buffer_get_modified(doc->buffer);
}

static AiGuiDocument *
document_copy(const AiGuiDocument *from)
{
	AiGuiDocument *copy = g_new0(AiGuiDocument, 1);

	*copy = *from;
	copy->root = g_strdup(from->root);
	copy->path = g_strdup(from->path);
	copy->digest = g_strdup(from->digest);
	copy->bytes = g_bytes_ref(from->bytes);
	return copy;
}

static void
doc_free(gpointer data)
{
	Doc *doc = data;

	ai_gui_document_free(doc->document);
	g_clear_object(&doc->buffer);
	g_free(doc->name);
	g_free(doc);
}

static Doc *
doc_of(AdwTabPage *page)
{
	return page != NULL ? g_object_get_data(G_OBJECT(adw_tab_page_get_child(page)), "doc") : NULL;
}

static Doc *
doc_now(Files *self)
{
	return doc_of(adw_tab_view_get_selected_page(self->tabs));
}

static void
files_free(gpointer data)
{
	Files *self = data;

	g_free(self->soon);
	g_free(self->reveal);
	g_free(self->review_of);
	g_clear_object(&self->review);
	g_hash_table_unref(self->open);
	g_hash_table_unref(self->children);
	g_clear_pointer(&self->state, g_hash_table_unref);
	g_clear_pointer(&self->all, g_ptr_array_unref);
	g_clear_object(&self->rows);
	g_clear_object(&self->selection);
	g_free(self);
}

/* ---- the tree ------------------------------------------------------------------------- */

static void
letter_badge(AiGuiRow *row, const gchar *letter)
{
	if (letter == NULL)
		return;
	if (*letter == '.')
	{
		/* Something below it changed: a dot, not a claim about the folder. */
		ai_gui_row_set_badge(row, "\xe2\x80\xa2", AI_GUI_TONE_WARN);
		return;
	}
	ai_gui_row_set_badge(row, letter, *letter == 'D' || *letter == 'U' ? AI_GUI_TONE_BAD : *letter == 'A' || *letter == '?' ? AI_GUI_TONE_OK
	                     : AI_GUI_TONE_WARN);
}

static const gchar *
icon_for(const gchar *name)
{
	static const struct { const gchar *end; const gchar *icon; } kinds[] = {
		{ ".png", "image-x-generic-symbolic" }, { ".jpg", "image-x-generic-symbolic" }, { ".svg", "image-x-generic-symbolic" },
		{ ".webp", "image-x-generic-symbolic" }, { ".gif", "image-x-generic-symbolic" }, { ".sh", "application-x-executable-symbolic" },
		{ ".bash", "application-x-executable-symbolic" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
		if (g_str_has_suffix(name, kinds[i].end))
			return kinds[i].icon;
	return "text-x-generic-symbolic";
}

static void
add_folder(Files *self, GPtrArray *rows, const gchar *folder, guint depth)
{
	GPtrArray *files = g_hash_table_lookup(self->children, folder);
	guint i;

	for (i = 0; files != NULL && i < files->len; i++)
	{
		AiGuiFile *file = g_ptr_array_index(files, i);
		gboolean unfolded = file->directory && g_hash_table_contains(self->open, file->path);
		AiGuiRow *row = ai_gui_row_new(file->path, file->name, NULL);

		row->depth = depth;
		row->tag = file->directory ? 1 : 0;
		row->icon = file->link ? "emblem-symbolic-link-symbolic" : file->directory ? (unfolded ? "folder-open-symbolic" : "folder-symbolic") : icon_for(file->name);
		row->tone = file->outside ? AI_GUI_TONE_WARN : AI_GUI_TONE_NONE;
		if (file->outside)
			row->meta = g_strdup(_("leads out"));
		letter_badge(row, self->state != NULL ? g_hash_table_lookup(self->state, file->path) : NULL);
		g_ptr_array_add(rows, row);
		if (unfolded && depth < 40)
			add_folder(self, rows, file->path, depth + 1);
	}
}

typedef struct
{
	const gchar *path;
	gint         score;
} Hit;

static gint
by_score(gconstpointer a, gconstpointer b)
{
	const Hit *x = a, *y = b;

	return x->score != y->score ? (x->score > y->score ? -1 : 1) : strcmp(x->path, y->path);
}

static void
rows_make(Files *self)
{
	const gchar *query = gtk_editable_get_text(GTK_EDITABLE(self->filter));
	AiGuiRow *selected = gtk_single_selection_get_selected_item(self->selection);
	g_autofree gchar *id = selected != NULL ? g_strdup(selected->id) : NULL;
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	if (*query != '\0' && self->all != NULL)
	{
		g_autoptr(GArray) hits = g_array_new(FALSE, FALSE, sizeof(Hit));

		for (i = 0; i < self->all->len; i++)
		{
			Hit hit;

			hit.path = g_ptr_array_index(self->all, i);
			if (ai_fuzzy_match(query, hit.path, &hit.score, NULL, NULL))
				g_array_append_val(hits, hit);
		}
		g_array_sort(hits, by_score);
		for (i = 0; i < hits->len && i < FOUND_MAX; i++)
		{
			const gchar *path = g_array_index(hits, Hit, i).path;
			g_autofree gchar *name = g_path_get_basename(path);
			g_autofree gchar *folder = g_path_get_dirname(path);
			AiGuiRow *row = ai_gui_row_new(path, name, strcmp(folder, ".") == 0 ? NULL : folder);

			row->icon = icon_for(name);
			letter_badge(row, self->state != NULL ? g_hash_table_lookup(self->state, path) : NULL);
			g_ptr_array_add(rows, row);
		}
	}
	else
		add_folder(self, rows, "", 0);
	g_list_store_splice(self->rows, 0, g_list_model_get_n_items(G_LIST_MODEL(self->rows)), rows->pdata, rows->len);
	for (i = 0; i < rows->len; i++)
		if (g_strcmp0(((AiGuiRow *)g_ptr_array_index(rows, i))->id, id) == 0)
			break;
	if (self->reveal != NULL && *query == '\0')
	{
		guint at;

		for (at = 0; at < rows->len; at++)
			if (strcmp(((AiGuiRow *)g_ptr_array_index(rows, at))->id, self->reveal) == 0)
			{
				i = at;
				g_clear_pointer(&self->reveal, g_free);
				break;
			}
	}
	gtk_single_selection_set_selected(self->selection, i < rows->len ? i : rows->len > 0 && *query != '\0' ? 0 : GTK_INVALID_LIST_POSITION);
}

typedef struct
{
	gchar      *root;
	GPtrArray  *folders;
	gboolean    find;
	gchar      *document;    /* to see whether it changed on disk */
} Look;

typedef struct
{
	GHashTable *children;
	GHashTable *state;
	GPtrArray  *all;
	gchar      *digest;
} Seen;

static void
look_free(gpointer data)
{
	Look *look = data;

	g_free(look->root);
	g_free(look->document);
	g_ptr_array_unref(look->folders);
	g_free(look);
}

static void
seen_free(gpointer data)
{
	Seen *seen = data;

	g_hash_table_unref(seen->children);
	g_clear_pointer(&seen->state, g_hash_table_unref);
	g_clear_pointer(&seen->all, g_ptr_array_unref);
	g_free(seen->digest);
	g_free(seen);
}

static gpointer
do_look(gpointer input, GCancellable *cancellable, GError **error)
{
	Look *look = input;
	Seen *seen = g_new0(Seen, 1);
	GPtrArray *top;
	guint i;

	seen->children = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	top = ai_gui_files_list(look->root, "", cancellable, error);
	if (top == NULL)
	{
		seen_free(seen);
		return NULL;
	}
	g_hash_table_insert(seen->children, g_strdup(""), top);
	for (i = 0; i < look->folders->len; i++)
	{
		const gchar *folder = g_ptr_array_index(look->folders, i);
		/* One that is gone since is simply not there any more. */
		GPtrArray *files = ai_gui_files_list(look->root, folder, cancellable, NULL);

		if (files != NULL)
			g_hash_table_insert(seen->children, g_strdup(folder), files);
	}
	seen->state = ai_gui_files_git_state(look->root, cancellable);
	if (look->find)
		seen->all = ai_gui_files_find(look->root, FIND_MAX, cancellable, NULL);
	if (look->document != NULL)
	{
		AiGuiDocument *now = ai_gui_document_read(look->root, look->document, cancellable, NULL);

		seen->digest = g_strdup(now != NULL ? now->digest : "gone");
		ai_gui_document_free(now);
	}
	return seen;
}

static void
on_seen(AiGuiKit *kit, gpointer result, const GError *error)
{
	Files *self = ai_gui_kit_state(kit);
	Seen *seen = result;
	Doc *doc = doc_now(self);
	g_autofree gchar *name = NULL;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	g_hash_table_unref(self->children);
	self->children = g_hash_table_ref(seen->children);
	g_clear_pointer(&self->state, g_hash_table_unref);
	self->state = g_hash_table_ref(seen->state);
	if (seen->all != NULL)
	{
		g_clear_pointer(&self->all, g_ptr_array_unref);
		self->all = g_ptr_array_ref(seen->all);
	}
	rows_make(self);
	name = g_path_get_basename(root_of(self) != NULL ? root_of(self) : "");
	ai_gui_kit_set_caption(kit, doc != NULL ? doc->document->path : name);
	ai_gui_kit_show_content(kit);
	if (doc == NULL || seen->digest == NULL || g_strcmp0(seen->digest, doc->document->digest) == 0)
		return;
	if (!doc_is_modified(doc) && strcmp(seen->digest, "gone") != 0)
	{
		/* Nothing of the person's is in it: show what is there now. */
		g_autofree gchar *path = doc_full_path(doc);
		gint line = 0;

		if (doc->buffer != NULL)
		{
			GtkTextIter at;

			gtk_text_buffer_get_iter_at_mark(doc->buffer, &at, gtk_text_buffer_get_insert(doc->buffer));
			line = gtk_text_iter_get_line(&at) + 1;
		}
		doc_open(self, path, line);
	}
	else if (!doc->told)
	{
		doc->told = TRUE;
		ai_gui_kit_show_error(kit, strcmp(seen->digest, "gone") == 0 ? _("This file was deleted on disk. What you see is the last that was read.")
		                      : _("This file changed on disk while you were editing it. Saving asks which one to keep."));
	}
}

static void
on_refresh(AiGuiKit *kit)
{
	Files *self = ai_gui_kit_state(kit);
	Doc *doc = doc_now(self);
	GHashTableIter iter;
	gpointer folder;
	Look *look;

	if (!ai_gui_kit_need_session(kit))
		return;
	notes_load(self);
	look = g_new0(Look, 1);
	look->root = g_strdup(root_of(self));
	look->folders = g_ptr_array_new_with_free_func(g_free);
	look->find = self->all == NULL;
	look->document = doc != NULL ? doc_full_path(doc) : NULL;
	g_hash_table_iter_init(&iter, self->open);
	while (g_hash_table_iter_next(&iter, &folder, NULL))
		g_ptr_array_add(look->folders, g_strdup(folder));
	ai_gui_kit_show_loading(kit, _("Reading the folder\xe2\x80\xa6"));
	ai_gui_kit_load(kit, do_look, look, look_free, on_seen, seen_free);
	if (self->soon != NULL)
	{
		g_autofree gchar *argument = g_steal_pointer(&self->soon);
		gchar *colon = strrchr(argument, ':');
		gint line = 0;

		if (colon != NULL && g_ascii_isdigit(colon[1]))
		{
			line = (gint)g_ascii_strtoll(colon + 1, NULL, 10);
			*colon = '\0';
		}
		doc_open(self, argument, line);
	}
}

/* ---- one file ----------------------------------------------------------------------------- */

static void
place(Files *self)
{
	gboolean wide = ai_gui_kit_get_wide(self->kit), any = adw_tab_view_get_n_pages(self->tabs) > 0;

	if (!any)
		self->reading = FALSE;
	gtk_widget_set_visible(self->tree, wide || !self->reading);
	gtk_widget_set_visible(self->docs, wide || self->reading);
	gtk_widget_set_visible(self->welcome, !any);
	gtk_widget_set_visible(GTK_WIDGET(self->tabs), any);
}

static void
on_resized(AiGuiKit *kit)
{
	Files *self = ai_gui_kit_state(kit);

	if (ai_gui_kit_get_wide(kit))
		gtk_paned_set_position(GTK_PANED(self->paned), 250);
	place(self);
}

static void
title_sync(Files *self, Doc *doc)
{
	AdwTabPage *page = adw_tab_view_get_page(self->tabs, doc->child);
	g_autofree gchar *name = g_path_get_basename(doc->document->path);
	g_autofree gchar *plain = ai_gui_plain_line(name);
	g_autofree gchar *title = g_strdup_printf("%s%s", doc_is_modified(doc) ? "\xe2\x97\x8f " : "", plain);

	adw_tab_page_set_title(page, title);
	ai_gui_kit_update_acts(self->kit);
}

static void
on_modified(GtkTextBuffer *buffer, gpointer user_data)
{
	GtkWidget *child = user_data;
	Doc *doc = g_object_get_data(G_OBJECT(child), "doc");
	AiGuiKit *kit = AI_GUI_KIT(gtk_widget_get_ancestor(child, AI_GUI_TYPE_KIT));

	if (kit != NULL && ai_gui_kit_state(kit) != NULL)
		title_sync(ai_gui_kit_state(kit), doc);
}

#ifdef AI_HAVE_GTKSOURCE
static void
scheme_set(gpointer user_data)
{
	GtkSourceBuffer *buffer = user_data;
	const AiTheme *theme = ai_theme_find(ai_gui_style_get_theme(), NULL);
	gboolean dark = theme != NULL && !ai_theme_is_native(theme) ? ai_theme_is_dark(theme)
		: adw_style_manager_get_dark(adw_style_manager_get_default());

	gtk_source_buffer_set_style_scheme(buffer, gtk_source_style_scheme_manager_get_scheme(
		gtk_source_style_scheme_manager_get_default(), dark ? "Adwaita-dark" : "Adwaita"));
}

static void
on_buffer_gone(gpointer data, GObject *where)
{
	ai_gui_style_remove_changed(scheme_set, where);
}
#endif

static GtkWidget *
text_view_new(Doc *doc, const gchar *text, gsize length)
{
	GtkWidget *view;

#ifdef AI_HAVE_GTKSOURCE
	GtkSourceLanguage *language = gtk_source_language_manager_guess_language(gtk_source_language_manager_get_default(), doc->document->path, NULL);

	doc->buffer = GTK_TEXT_BUFFER(gtk_source_buffer_new(NULL));
	if (language != NULL)
		gtk_source_buffer_set_language(GTK_SOURCE_BUFFER(doc->buffer), language);
	scheme_set(doc->buffer);
	ai_gui_style_add_changed(scheme_set, doc->buffer);
	g_object_weak_ref(G_OBJECT(doc->buffer), on_buffer_gone, NULL);
	gtk_source_buffer_set_implicit_trailing_newline(GTK_SOURCE_BUFFER(doc->buffer), FALSE);
	view = gtk_source_view_new_with_buffer(GTK_SOURCE_BUFFER(doc->buffer));
	gtk_source_view_set_show_line_numbers(GTK_SOURCE_VIEW(view), TRUE);
	gtk_source_view_set_tab_width(GTK_SOURCE_VIEW(view), 4);
	gtk_source_view_set_auto_indent(GTK_SOURCE_VIEW(view), TRUE);
	gtk_source_view_set_highlight_current_line(GTK_SOURCE_VIEW(view), TRUE);
#else
	doc->buffer = gtk_text_buffer_new(NULL);
	gtk_text_buffer_set_enable_undo(doc->buffer, TRUE);
	view = gtk_text_view_new_with_buffer(doc->buffer);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 10);
#endif
	if (doc->document->crlf)
	{
		g_auto(GStrv) lines = g_strsplit(text, "\r\n", -1);
		g_autofree gchar *joined = g_strjoinv("\n", lines);

		gtk_text_buffer_set_text(doc->buffer, joined, -1);
	}
	else
		gtk_text_buffer_set_text(doc->buffer, text, (gint)length);
	gtk_text_buffer_set_modified(doc->buffer, FALSE);
	gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 6);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(view), 40);
	gtk_text_view_set_editable(GTK_TEXT_VIEW(view), !doc->document->read_only);
	gtk_widget_add_css_class(view, "aip-editor");
	return view;
}

static GtkWidget *
scrolled(GtkWidget *child)
{
	GtkWidget *scroll = gtk_scrolled_window_new();

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), child);
	gtk_widget_set_vexpand(scroll, TRUE);
	return scroll;
}

static void
go_to_line(Doc *doc)
{
	GtkTextIter at;

	if (doc->view == NULL || doc->line <= 0)
		return;
	gtk_text_buffer_get_iter_at_line(doc->buffer, &at, doc->line - 1);
	gtk_text_buffer_place_cursor(doc->buffer, &at);
	gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(doc->view), gtk_text_buffer_get_insert(doc->buffer), 0.0, TRUE, 0.0, 0.3);
	doc->line = 0;
}

/* A text view knows how high its lines are a frame or two after it is
 * shown; before that it scrolls to the wrong place. */
static gboolean
on_frame(GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
	guint seen = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(widget), "frames"));
	Doc *doc = user_data;

	g_object_set_data(G_OBJECT(widget), "frames", GUINT_TO_POINTER(seen + 1));
	if (seen < 3)
		return G_SOURCE_CONTINUE;
	if (doc->view == widget)
		go_to_line(doc);
	return G_SOURCE_REMOVE;
}

static void
on_doc_mapped(GtkWidget *widget, gpointer user_data)
{
	if (((Doc *)user_data)->line <= 0)
		return;
	g_object_set_data(G_OBJECT(widget), "frames", NULL);
	gtk_widget_add_tick_callback(widget, on_frame, user_data, NULL);
}

static gboolean
is_markdown(Doc *doc)
{
	return g_str_has_suffix(doc->document->path, ".md") || g_str_has_suffix(doc->document->path, ".markdown");
}

static void
preview_make(Doc *doc)
{
	GtkWidget *old = gtk_stack_get_child_by_name(GTK_STACK(doc->stack), "preview");
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *text = doc_dup_text(doc);

	if (old != NULL)
		gtk_stack_remove(GTK_STACK(doc->stack), old);
	ai_gui_card_markdown(card, text);
	gtk_stack_add_named(GTK_STACK(doc->stack), scrolled(page), "preview");
}

static void
doc_build(Files *self, Doc *doc)
{
	gsize length;
	const gchar *text = g_bytes_get_data(doc->document->bytes, &length);
	GtkWidget *child;

	while ((child = gtk_widget_get_first_child(doc->child)) != NULL)
		gtk_box_remove(GTK_BOX(doc->child), child);
	g_clear_object(&doc->buffer);
	doc->view = NULL;
	doc->stack = NULL;
	doc->told = FALSE;
	if (doc->document->outside || (doc->document->read_only && doc->document->kind == AI_GUI_DOCUMENT_TEXT))
	{
		GtkWidget *note = gtk_label_new(doc->document->outside ? _("Outside the project: shown, and not written") : _("This file cannot be written"));

		gtk_label_set_wrap(GTK_LABEL(note), TRUE);
		gtk_label_set_xalign(GTK_LABEL(note), 0.0f);
		gtk_widget_add_css_class(note, "aip-note");
		gtk_box_append(GTK_BOX(doc->child), note);
	}
	if (doc->document->kind == AI_GUI_DOCUMENT_IMAGE)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GdkTexture) texture = gdk_texture_new_from_bytes(doc->document->bytes, &error);
		GtkWidget *picture, *label;
		g_autofree gchar *size = NULL;

		if (texture == NULL)
		{
			gtk_box_append(GTK_BOX(doc->child), gtk_label_new(error->message));
			return;
		}
		picture = gtk_picture_new_for_paintable(GDK_PAINTABLE(texture));
		gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_SCALE_DOWN);
		gtk_widget_set_vexpand(picture, TRUE);
		gtk_widget_set_margin_top(picture, 12);
		gtk_widget_set_margin_start(picture, 12);
		gtk_widget_set_margin_end(picture, 12);
		gtk_box_append(GTK_BOX(doc->child), picture);
		size = g_strdup_printf(_("%d \xc3\x97 %d"), gdk_texture_get_width(texture), gdk_texture_get_height(texture));
		label = gtk_label_new(size);
		gtk_widget_add_css_class(label, "aip-row-subtitle");
		gtk_widget_set_margin_bottom(label, 12);
		gtk_box_append(GTK_BOX(doc->child), label);
		return;
	}
	if (doc->document->kind == AI_GUI_DOCUMENT_BINARY)
	{
		GtkWidget *page = adw_status_page_new();
		g_autofree gchar *size = g_format_size(length);

		gtk_widget_add_css_class(page, "compact");
		adw_status_page_set_icon_name(ADW_STATUS_PAGE(page), "application-x-executable-symbolic");
		adw_status_page_set_title(ADW_STATUS_PAGE(page), _("Not text"));
		adw_status_page_set_description(ADW_STATUS_PAGE(page), size);
		gtk_box_append(GTK_BOX(doc->child), page);
		return;
	}
	doc->view = text_view_new(doc, text != NULL ? text : "", length);
	doc->stack = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(doc->stack), scrolled(doc->view), "edit");
	gtk_box_append(GTK_BOX(doc->child), doc->stack);
	g_signal_connect(doc->view, "map", G_CALLBACK(on_doc_mapped), doc);
	{
		GHashTable *kept = drafts(self);
		g_autofree gchar *path = doc_full_path(doc);
		const gchar *draft = kept != NULL ? g_hash_table_lookup(kept, path) : NULL;

		if (draft != NULL)
		{
			gtk_text_buffer_set_text(doc->buffer, draft, -1);
			gtk_text_buffer_set_modified(doc->buffer, TRUE);
			g_hash_table_remove(kept, path);
			ai_gui_kit_say(self->kit, _("What you had typed here and not saved is back"));
		}
	}
	g_signal_connect(doc->buffer, "modified-changed", G_CALLBACK(on_modified), doc->child);
	mark_lines(self, doc);
}

/* Unsaved words go to the window when a file leaves the screen with the
 * panel; closing it on purpose asks first and comes here with none. */
static void
on_child_gone(GtkWidget *child, gpointer user_data)
{
	AiGuiWindow *window = user_data;
	Doc *doc = g_object_get_data(G_OBJECT(child), "doc");
	GHashTable *kept;

	if (!doc_is_modified(doc) || window == NULL)
		return;
	kept = g_object_get_data(G_OBJECT(window), "ai-file-drafts");
	if (kept != NULL)
		g_hash_table_replace(kept, doc_full_path(doc), doc_dup_text(doc));
}

static void
collect_unsaved(GtkWidget *widget, GPtrArray *found)
{
	GtkWidget *child;

	if (g_object_get_data(G_OBJECT(widget), "ai-file-doc") != NULL)
	{
		Doc *doc = g_object_get_data(G_OBJECT(widget), "doc");

		if (doc_is_modified(doc))
			g_ptr_array_add(found, doc_full_path(doc));
		return;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		collect_unsaved(child, found);
}

gchar **
ai_gui_files_dup_unsaved(GtkWidget *below)
{
	GPtrArray *found = g_ptr_array_new();
	GHashTable *kept = g_object_get_data(G_OBJECT(below), "ai-file-drafts");

	collect_unsaved(below, found);
	if (kept != NULL)
	{
		GHashTableIter iter;
		gpointer path;

		g_hash_table_iter_init(&iter, kept);
		while (g_hash_table_iter_next(&iter, &path, NULL))
			if (!g_ptr_array_find_with_equal_func(found, path, g_str_equal, NULL))
				g_ptr_array_add(found, g_strdup(path));
	}
	g_ptr_array_add(found, NULL);
	return (gchar **)g_ptr_array_free(found, FALSE);
}

typedef struct
{
	gchar *root;
	gchar *path;
	gint   line;
} Want;

static void
want_free(gpointer data)
{
	g_free(((Want *)data)->root);
	g_free(((Want *)data)->path);
	g_free(data);
}

static gpointer
do_read(gpointer input, GCancellable *cancellable, GError **error)
{
	return ai_gui_document_read(((Want *)input)->root, ((Want *)input)->path, cancellable, error);
}

static AdwTabPage *
find_doc(Files *self, const gchar *path)
{
	gint i;

	for (i = 0; i < adw_tab_view_get_n_pages(self->tabs); i++)
	{
		AdwTabPage *page = adw_tab_view_get_nth_page(self->tabs, i);
		g_autofree gchar *full = doc_full_path(doc_of(page));

		if (strcmp(full, path) == 0)
			return page;
	}
	return NULL;
}

/* The tree unfolds to the file that is in front, once it was opened. */
static void
reveal(Files *self, Doc *doc)
{
	gboolean missing = FALSE;
	gchar *slash;
	g_autofree gchar *path = g_strdup(doc->document->path);

	if (doc->document->outside)
		return;
	for (slash = strchr(path, '/'); slash != NULL; slash = strchr(slash + 1, '/'))
	{
		*slash = '\0';
		if (!g_hash_table_contains(self->open, path))
			g_hash_table_add(self->open, g_strdup(path));
		missing = missing || !g_hash_table_contains(self->children, path);
		*slash = '/';
	}
	g_free(self->reveal);
	self->reveal = g_strdup(path);
	if (missing)
		ai_gui_kit_refresh(self->kit);
	else
		rows_make(self);
}

static void
on_read(AiGuiKit *kit, gpointer result, const GError *error)
{
	Files *self = ai_gui_kit_state(kit);
	AiGuiDocument *document = result;
	gint line = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(kit), "line"));
	AdwTabPage *page;
	Doc *doc;
	g_autofree gchar *full = NULL;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	full = document->outside ? g_strdup(document->path) : g_build_filename(document->root, document->path, NULL);
	page = find_doc(self, full);
	if (page == NULL)
	{
		doc = g_new0(Doc, 1);
		doc->child = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		g_object_set_data_full(G_OBJECT(doc->child), "doc", doc, doc_free);
		g_object_set_data(G_OBJECT(doc->child), "ai-file-doc", GINT_TO_POINTER(TRUE));
		drafts(self);
		if (ai_gui_kit_window(kit) != NULL)
			g_signal_connect_object(doc->child, "destroy", G_CALLBACK(on_child_gone), ai_gui_kit_window(kit), 0);
		doc->document = document_copy(document);
		page = adw_tab_view_append(self->tabs, doc->child);
		doc_build(self, doc);
	}
	else
	{
		doc = doc_of(page);
		if (!doc_is_modified(doc) && strcmp(doc->document->digest, document->digest) != 0)
		{
			ai_gui_document_free(doc->document);
			doc->document = document_copy(document);
			doc_build(self, doc);
		}
	}
	doc->line = line;
	title_sync(self, doc);
	adw_tab_view_set_selected_page(self->tabs, page);
	self->reading = TRUE;
	place(self);
	ai_gui_kit_set_caption(kit, doc->document->path);
	ai_gui_kit_show_content(kit);
	reveal(self, doc);
	if (doc->view != NULL && gtk_widget_get_mapped(doc->view))
		on_doc_mapped(doc->view, doc);
}

static void
doc_open(Files *self, const gchar *path, gint line)
{
	Want *want;

	if (root_of(self) == NULL)
		return;
	want = g_new0(Want, 1);
	want->root = g_strdup(root_of(self));
	want->path = g_strdup(path);
	g_object_set_data(G_OBJECT(self->kit), "line", GINT_TO_POINTER(line));
	ai_gui_kit_load_detail(self->kit, do_read, want, want_free, on_read, (GDestroyNotify)ai_gui_document_free);
}

static void
open_row(Files *self, AiGuiRow *row)
{
	if (row == NULL)
		return;
	if (row->tag == 1)
	{
		if (!g_hash_table_remove(self->open, row->id))
			g_hash_table_add(self->open, g_strdup(row->id));
		if (g_hash_table_contains(self->children, row->id))
			rows_make(self);
		ai_gui_kit_refresh(self->kit);
		return;
	}
	doc_open(self, row->id, 0);
}

static void
on_activate(GtkListView *list, guint position, gpointer user_data)
{
	Files *self = user_data;
	g_autoptr(AiGuiRow) row = g_list_model_get_item(G_LIST_MODEL(self->rows), position);

	open_row(self, row);
}

/* ---- saving ------------------------------------------------------------------------------------ */

typedef struct
{
	AiGuiDocument *document;   /* a copy for the thread */
	gchar         *text;
	gboolean       force;
} Save;

static void
save_free(gpointer data)
{
	Save *save = data;

	ai_gui_document_free(save->document);
	g_free(save->text);
	g_free(save);
}

static gpointer
do_save(gpointer input, GCancellable *cancellable, GError **error)
{
	Save *save = input;

	return ai_gui_document_write(save->document, save->text, save->force, cancellable, error) ? g_steal_pointer(&save->document) : NULL;
}

static void doc_save(Files *self, Doc *doc, gboolean force);

static void
on_conflict(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Files *self = ai_gui_kit_state(kit);
	AdwTabPage *page = find_doc(self, data);
	Doc *doc = doc_of(page);

	if (doc == NULL)
		return;
	if (strcmp(verb, _("Write mine over it")) == 0)
		doc_save(self, doc, TRUE);
	else
	{
		gtk_text_buffer_set_modified(doc->buffer, FALSE);
		doc_open(self, data, 0);
	}
}

static void
on_saved(AiGuiKit *kit, gpointer result, const GError *error)
{
	Files *self = ai_gui_kit_state(kit);
	g_autofree gchar *path = g_strdup(g_object_get_data(G_OBJECT(kit), "saving"));
	Doc *doc = path != NULL ? doc_of(find_doc(self, path)) : NULL;
	AiGuiDocument *now = result;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
	{
		g_autofree gchar *text = g_strdup_printf("%s\n%s", path, error->message);

		ai_gui_kit_confirm_either(kit, _("Somebody else changed this file"), text, _("Write mine over it"), _("Drop mine and read theirs"), TRUE,
		                          on_conflict, g_strdup(path), g_free);
		return;
	}
	if (error != NULL || doc == NULL)
	{
		if (error != NULL)
			ai_gui_kit_show_error(kit, error->message);
		return;
	}
	g_free(doc->document->digest);
	doc->document->digest = g_strdup(now->digest);
	doc->told = FALSE;
	{
		/* Words typed while it was written are not in it. */
		g_autofree gchar *text = doc_dup_text(doc);
		gsize length;
		const gchar *written = g_bytes_get_data(now->bytes, &length);

		if (strlen(text) == length && memcmp(text, written, length) == 0)
			gtk_text_buffer_set_modified(doc->buffer, FALSE);
	}
	title_sync(self, doc);
	ai_gui_kit_say(kit, _("Saved %s"), doc->document->path);
	ai_gui_kit_refresh(kit);
}

static void
doc_save(Files *self, Doc *doc, gboolean force)
{
	Save *save = g_new0(Save, 1);
	g_autofree gchar *doing = g_strdup_printf(_("Saving %s"), doc->document->path);

	save->document = document_copy(doc->document);
	save->text = doc_dup_text(doc);
	save->force = force;
	g_object_set_data_full(G_OBJECT(self->kit), "saving", doc_full_path(doc), g_free);
	ai_gui_kit_act(self->kit, doing, do_save, save, save_free, on_saved, (GDestroyNotify)ai_gui_document_free);
}

static void
act_save(AiGuiKit *kit, AiGuiRow *row)
{
	Files *self = ai_gui_kit_state(kit);

	doc_save(self, doc_now(self), FALSE);
}

static gchar *
why_save(AiGuiKit *kit, AiGuiRow *row)
{
	Doc *doc = doc_now(ai_gui_kit_state(kit));

	if (doc == NULL || doc->view == NULL)
		return g_strdup("");
	if (doc->document->read_only)
		return g_strdup(doc->document->outside ? _("it is outside the project") : _("it cannot be written"));
	return doc_is_modified(doc) ? NULL : g_strdup(_("nothing was changed"));
}

/* ---- tabs --------------------------------------------------------------------------------------- */

static void
on_close_anyway(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Files *self = ai_gui_kit_state(kit);
	AdwTabPage *page = find_doc(self, data);
	Doc *doc = doc_of(page);

	if (doc == NULL)
		return;
	gtk_text_buffer_set_modified(doc->buffer, FALSE);
	adw_tab_view_close_page(self->tabs, page);
}

static gboolean
on_close_page(AdwTabView *tabs, AdwTabPage *page, gpointer user_data)
{
	Files *self = user_data;
	Doc *doc = doc_of(page);

	if (doc_is_modified(doc))
	{
		g_autofree gchar *path = doc_full_path(doc);

		adw_tab_view_close_page_finish(tabs, page, FALSE);
		ai_gui_kit_confirm(self->kit, _("Close it without saving?"), path, _("Lose what was typed"), TRUE, on_close_anyway, g_strdup(path), g_free);
		return GDK_EVENT_STOP;
	}
	adw_tab_view_close_page_finish(tabs, page, TRUE);
	place(self);
	ai_gui_kit_update_acts(self->kit);
	return GDK_EVENT_STOP;
}

static void
on_tab(AdwTabView *tabs, GParamSpec *pspec, gpointer user_data)
{
	Files *self = user_data;
	Doc *doc = doc_now(self);

	if (doc != NULL && doc->document != NULL)
		ai_gui_kit_set_caption(self->kit, doc->document->path);
	ai_gui_kit_update_acts(self->kit);
}

static void
act_close(AiGuiKit *kit, AiGuiRow *row)
{
	Files *self = ai_gui_kit_state(kit);

	adw_tab_view_close_page(self->tabs, adw_tab_view_get_selected_page(self->tabs));
}

static gchar *
why_doc(AiGuiKit *kit, AiGuiRow *row)
{
	return doc_now(ai_gui_kit_state(kit)) != NULL ? NULL : g_strdup("");
}

static gchar *
why_text(AiGuiKit *kit, AiGuiRow *row)
{
	Doc *doc = doc_now(ai_gui_kit_state(kit));

	return doc != NULL && doc->view != NULL ? NULL : g_strdup("");
}

static void
act_preview(AiGuiKit *kit, AiGuiRow *row)
{
	Doc *doc = doc_now(ai_gui_kit_state(kit));

	if (g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(doc->stack)), "preview") == 0)
		gtk_stack_set_visible_child_name(GTK_STACK(doc->stack), "edit");
	else
	{
		preview_make(doc);
		gtk_stack_set_visible_child_name(GTK_STACK(doc->stack), "preview");
	}
}

static gchar *
why_preview(AiGuiKit *kit, AiGuiRow *row)
{
	Doc *doc = doc_now(ai_gui_kit_state(kit));

	return doc != NULL && doc->view != NULL && is_markdown(doc) ? NULL : g_strdup("");
}

static void
act_attach(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *path = doc_full_path(doc_now(ai_gui_kit_state(kit)));
	const gchar *paths[2] = { NULL, NULL };

	paths[0] = path;
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_attach_files(ai_gui_kit_window(kit), paths);
}

/* The lines that are marked, whole, or the one with the cursor; from 1. */
static gchar *
lines_marked(Doc *doc, gint *first, gint *last)
{
	GtkTextIter start, end;

	if (!gtk_text_buffer_get_selection_bounds(doc->buffer, &start, &end))
	{
		gtk_text_buffer_get_iter_at_mark(doc->buffer, &start, gtk_text_buffer_get_insert(doc->buffer));
		end = start;
	}
	gtk_text_iter_set_line_offset(&start, 0);
	*first = gtk_text_iter_get_line(&start) + 1;
	if (gtk_text_iter_starts_line(&end) && gtk_text_iter_compare(&end, &start) > 0)
		gtk_text_iter_backward_char(&end);
	*last = gtk_text_iter_get_line(&end) + 1;
	if (!gtk_text_iter_ends_line(&end))
		gtk_text_iter_forward_to_line_end(&end);
	return gtk_text_buffer_get_text(doc->buffer, &start, &end, FALSE);
}

static void
act_quote(AiGuiKit *kit, AiGuiRow *row)
{
	Doc *doc = doc_now(ai_gui_kit_state(kit));
	gint first, last;
	g_autofree gchar *text = lines_marked(doc, &first, &last);
	g_autofree gchar *quote = NULL;

	quote = first == last ? g_strdup_printf("`%s:%d`\n~~~~~~\n%s\n~~~~~~\n", doc->document->path, first, text)
		: g_strdup_printf("`%s:%d-%d`\n~~~~~~\n%s\n~~~~~~\n", doc->document->path, first, last, text);
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_compose(ai_gui_kit_window(kit), quote);
}

/* ---- comments on lines ------------------------------------------------------------------------------ */

/* The file as the comments see it: every line of it is there. */
static AiDiff *
doc_lines(Doc *doc)
{
	g_autofree gchar *text = NULL;
	GtkTextIter start, end;

	gtk_text_buffer_get_bounds(doc->buffer, &start, &end);
	text = gtk_text_buffer_get_text(doc->buffer, &start, &end, TRUE);
	return ai_diff_new_from_texts(doc->document->path, "", text, 0, FALSE);
}

/* What was typed since may have moved the lines. */
static void
notes_follow(Files *self, Doc *doc)
{
	g_autoptr(AiDiff) lines = NULL;
	guint i;

	if (doc == NULL || doc->view == NULL || self->review == NULL)
		return;
	for (i = 0; i < ai_review_get_n_comments(self->review); i++)
		if (strcmp(ai_review_comment_get_path(ai_review_get_comment(self->review, i)), doc->document->path) == 0)
			break;
	if (i == ai_review_get_n_comments(self->review))
		return;
	lines = doc_lines(doc);
	if (ai_diff_get_n_files(lines) > 0)
		ai_review_reanchor_file(self->review, ai_diff_get_file(lines, 0));
}

static void
mark_lines(Files *self, Doc *doc)
{
	GtkTextIter start, end;
	GtkTextTag *tag;
	GdkRGBA colour;
	guint i;

	if (doc == NULL || doc->view == NULL || self->review == NULL)
		return;
	notes_follow(self, doc);
	tag = gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(doc->buffer), "aip-commented");
	if (tag == NULL)
		tag = gtk_text_buffer_create_tag(doc->buffer, "aip-commented", NULL);
	ai_gui_accent_colour(&colour);
	colour.alpha = 0.18f;
	g_object_set(tag, "paragraph-background-rgba", &colour, NULL);
	gtk_text_buffer_get_bounds(doc->buffer, &start, &end);
	gtk_text_buffer_remove_tag(doc->buffer, tag, &start, &end);
	for (i = 0; i < ai_review_get_n_comments(self->review); i++)
	{
		AiReviewComment *comment = ai_review_get_comment(self->review, i);

		if (strcmp(ai_review_comment_get_path(comment), doc->document->path) != 0 || ai_review_comment_get_is_outdated(comment))
			continue;
		gtk_text_buffer_get_iter_at_line(doc->buffer, &start, (gint)ai_review_comment_get_start(comment) - 1);
		gtk_text_buffer_get_iter_at_line(doc->buffer, &end, (gint)ai_review_comment_get_end(comment) - 1);
		gtk_text_iter_forward_line(&end);
		gtk_text_buffer_apply_tag(doc->buffer, tag, &start, &end);
	}
}

static void
notes_changed(Files *self)
{
	guint i;

	ai_review_save_async(self->review, NULL, NULL, NULL);
	for (i = 0; i < (guint)adw_tab_view_get_n_pages(self->tabs); i++)
		mark_lines(self, doc_of(adw_tab_view_get_nth_page(self->tabs, (gint)i)));
	notes_make(self);
	ai_gui_kit_update_acts(self->kit);
}

static void
on_note_gone(GtkButton *button, gpointer user_data)
{
	Files *self = user_data;

	if (ai_review_remove(self->review, g_object_get_data(G_OBJECT(button), "comment")))
		notes_changed(self);
}

static void
on_note_shown(GtkButton *button, gpointer user_data)
{
	Files *self = user_data;
	guint i;

	for (i = 0; i < ai_review_get_n_comments(self->review); i++)
	{
		AiReviewComment *comment = ai_review_get_comment(self->review, i);

		if (g_strcmp0(ai_review_comment_get_id(comment), g_object_get_data(G_OBJECT(button), "comment")) == 0)
		{
			doc_open(self, ai_review_comment_get_path(comment), (gint)ai_review_comment_get_start(comment));
			return;
		}
	}
}

/* One line for each, which goes to the place, and a way to take it back. */
static void
notes_make(Files *self)
{
	GtkWidget *box = gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(self->notes));
	GtkWidget *child;
	guint n = self->review != NULL ? ai_review_get_n_comments(self->review) : 0;
	guint i;

	if (GTK_IS_VIEWPORT(box))
		box = gtk_viewport_get_child(GTK_VIEWPORT(box));
	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
	for (i = 0; i < n; i++)
	{
		AiReviewComment *comment = ai_review_get_comment(self->review, i);
		g_autofree gchar *name = g_path_get_basename(ai_review_comment_get_path(comment));
		g_autofree gchar *body = ai_gui_plain_line(ai_review_comment_get_body(comment));
		g_autofree gchar *line = g_strdup_printf("%s:%u  %s%s", name, ai_review_comment_get_start(comment), body,
			ai_review_comment_get_is_outdated(comment) ? _(" (the lines have changed)") : "");
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
		GtkWidget *go = gtk_button_new();
		GtkWidget *gone = gtk_button_new_from_icon_name("window-close-symbolic");
		GtkWidget *label = gtk_label_new(line);

		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_button_set_child(GTK_BUTTON(go), label);
		gtk_widget_add_css_class(go, "flat");
		gtk_widget_add_css_class(go, "aip-note-line");
		gtk_widget_set_hexpand(go, TRUE);
		gtk_widget_set_tooltip_text(go, ai_review_comment_get_body(comment));
		gtk_widget_add_css_class(gone, "flat");
		gtk_widget_set_tooltip_text(gone, _("Delete this comment"));
		g_object_set_data_full(G_OBJECT(go), "comment", g_strdup(ai_review_comment_get_id(comment)), g_free);
		g_object_set_data_full(G_OBJECT(gone), "comment", g_strdup(ai_review_comment_get_id(comment)), g_free);
		g_signal_connect(go, "clicked", G_CALLBACK(on_note_shown), self);
		g_signal_connect(gone, "clicked", G_CALLBACK(on_note_gone), self);
		gtk_box_append(GTK_BOX(row), go);
		gtk_box_append(GTK_BOX(row), gone);
		gtk_box_append(GTK_BOX(box), row);
	}
	gtk_widget_set_visible(self->notes, n > 0);
}

/* Of the conversation, and apart from those on its diff, which the changes
 * panel writes. */
static gchar *
notes_id(const gchar *session)
{
	return g_strdup_printf("%s files", session);
}

static void
on_notes(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiKit) kit = user_data;
	Files *self = ai_gui_kit_state(kit);
	AiReview *review = AI_REVIEW(source);
	g_autofree gchar *id = NULL;
	g_autoptr(GError) error = NULL;
	gboolean read = ai_review_load_finish(review, result, &error);
	guint i;

	if (g_cancellable_is_cancelled(ai_gui_kit_get_cancellable(kit)))
		return;
	id = notes_id(self->review_of);
	if (strcmp(ai_review_get_id(review), id) != 0)
		return;     /* another conversation by now */
	/* an unreadable one is not written over: comments are off until then */
	if (!read)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	g_set_object(&self->review, review);
	for (i = 0; i < (guint)adw_tab_view_get_n_pages(self->tabs); i++)
		mark_lines(self, doc_of(adw_tab_view_get_nth_page(self->tabs, (gint)i)));
	notes_make(self);
	ai_gui_kit_update_acts(kit);
}

static void
notes_load(Files *self)
{
	g_autoptr(AiReview) review = NULL;
	g_autofree gchar *id = NULL;
	const gchar *session = ai_gui_kit_session_id(self->kit);

	if (session == NULL || g_strcmp0(session, self->review_of) == 0)
		return;
	g_free(self->review_of);
	self->review_of = g_strdup(session);
	g_clear_object(&self->review);
	gtk_widget_set_visible(self->pill, FALSE);
	notes_make(self);
	id = notes_id(session);
	review = ai_review_new(id);
	ai_review_load_async(review, ai_gui_kit_get_cancellable(self->kit), on_notes, g_object_ref(self->kit));
}

static void
comment_leave(AiGuiKit *kit)
{
	Files *self = ai_gui_kit_state(kit);
	Doc *doc = doc_now(self);

	gtk_widget_set_visible(self->pill, FALSE);
	if (doc != NULL && doc->view != NULL)
		gtk_widget_grab_focus(doc->view);
}

static void
on_comment(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Files *self = ai_gui_kit_state(kit);
	Doc *doc = doc_now(self);
	g_autoptr(AiDiff) lines = NULL;
	g_autoptr(GError) error = NULL;

	if (doc == NULL || doc->view == NULL || self->review == NULL)
		return;
	lines = doc_lines(doc);
	if (ai_diff_get_n_files(lines) == 0)
	{
		ai_gui_kit_say(kit, _("There is no line to comment on"));
		return;
	}
	if (ai_review_add(self->review, ai_diff_get_file(lines, 0), AI_DIFF_SIDE_NEW, (guint)self->from, (guint)self->to, value, &error) == NULL)
	{
		ai_gui_kit_say(kit, "%s", error->message);
		return;
	}
	comment_leave(kit);
	notes_changed(self);
}

static void
act_comment(AiGuiKit *kit, AiGuiRow *row)
{
	Files *self = ai_gui_kit_state(kit);
	Doc *doc = doc_now(self);

	g_free(lines_marked(doc, &self->from, &self->to));
	gtk_widget_set_visible(self->pill, TRUE);
	ai_gui_pill_set_text(self->pill, "");
	ai_gui_pill_focus(self->pill);
	if (self->from == self->to)
		ai_gui_kit_say(kit, _("On line %d"), self->from);
	else
		ai_gui_kit_say(kit, _("On lines %d to %d"), self->from, self->to);
}

static gchar *
why_comment(AiGuiKit *kit, AiGuiRow *row)
{
	Files *self = ai_gui_kit_state(kit);
	Doc *doc = doc_now(self);

	if (doc == NULL || doc->view == NULL)
		return g_strdup("");
	return self->review != NULL ? NULL : g_strdup(_("the comments are still being read"));
}

/* All of them as one message, which the person sends. */
static void
act_to_composer(AiGuiKit *kit, AiGuiRow *row)
{
	Files *self = ai_gui_kit_state(kit);
	g_autofree gchar *prompt = NULL;
	guint i;

	for (i = 0; i < (guint)adw_tab_view_get_n_pages(self->tabs); i++)
		notes_follow(self, doc_of(adw_tab_view_get_nth_page(self->tabs, (gint)i)));
	prompt = ai_review_dup_prompt(self->review);
	if (ai_gui_kit_window(kit) == NULL || prompt == NULL)
		return;
	ai_gui_window_compose(ai_gui_kit_window(kit), prompt);
	ai_gui_kit_say(kit, _("The comments are in the message field. They stay here until you clear them."));
}

static void
on_clear_comments(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Files *self = ai_gui_kit_state(kit);

	ai_review_clear(self->review);
	notes_changed(self);
}

static void
act_clear_comments(AiGuiKit *kit, AiGuiRow *row)
{
	Files *self = ai_gui_kit_state(kit);
	g_autofree gchar *all = ai_review_dup_prompt(self->review);

	ai_gui_kit_confirm(kit, _("Delete every comment on these files?"), all, _("Delete the comments"), TRUE,
	                   on_clear_comments, NULL, NULL);
}

static gchar *
why_comments(AiGuiKit *kit, AiGuiRow *row)
{
	Files *self = ai_gui_kit_state(kit);

	return self->review == NULL || ai_review_get_n_comments(self->review) == 0 ? g_strdup("") : NULL;
}

/* ---- another editor ---------------------------------------------------------------------------------- */

static void
on_editor(AiGuiKit *kit, const gchar *value, gpointer data)
{
	const gchar *line = g_strcmp0(value, "VISUAL") == 0 ? g_getenv("VISUAL") : g_getenv("EDITOR");
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;

	if (strcmp(value, "default") == 0)
	{
		g_autoptr(GFile) file = g_file_new_for_path(data);
		g_autoptr(GtkFileLauncher) launcher = gtk_file_launcher_new(file);
		GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(kit));

		gtk_file_launcher_launch(launcher, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL, NULL, NULL);
		return;
	}
	if (strcmp(value, "terminal") == 0)
	{
		g_autofree gchar *quoted = g_shell_quote(data);
		g_autofree gchar *argument = g_strdup_printf("run %s %s", g_getenv("EDITOR") != NULL ? g_getenv("EDITOR") : "vi", quoted);

		if (ai_gui_kit_window(kit) != NULL)
			ai_gui_window_open_panel(ai_gui_kit_window(kit), "terminal", argument);
		return;
	}
	/* A command line that is split as a shell would, and no shell. */
	if (line == NULL || !g_shell_parse_argv(line, NULL, &argv, &error))
	{
		ai_gui_kit_say(kit, "%s", error != NULL ? error->message : _("It is not set"));
		return;
	}
	{
		g_autoptr(GPtrArray) all = g_ptr_array_new();
		guint i;

		for (i = 0; argv[i] != NULL; i++)
			g_ptr_array_add(all, argv[i]);
		g_ptr_array_add(all, data);
		g_ptr_array_add(all, NULL);
		if (!g_spawn_async(ai_gui_kit_directory(kit), (gchar **)all->pdata, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		                   NULL, NULL, NULL, &error))
			ai_gui_kit_say(kit, "%s", error->message);
	}
}

static void
act_editor(AiGuiKit *kit, AiGuiRow *row)
{
	GList *candidates = NULL;

	if (g_getenv("VISUAL") != NULL)
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, g_getenv("VISUAL"), "$VISUAL", "VISUAL"));
	if (g_getenv("EDITOR") != NULL && g_strcmp0(g_getenv("EDITOR"), g_getenv("VISUAL")) != 0)
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, g_getenv("EDITOR"), "$EDITOR", "EDITOR"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("In a terminal here"), _("for an editor without a window"), "terminal"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("The desktop's own"), NULL, "default"));
	ai_gui_kit_ask(kit, "panel-editor", _("Open with"), NULL, candidates, TRUE, NULL, on_editor, doc_full_path(doc_now(ai_gui_kit_state(kit))), g_free);
}

/* ---- keys ---------------------------------------------------------------------------------------------- */

static void
move(Files *self, gint step)
{
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->rows)), at = gtk_single_selection_get_selected(self->selection);
	gint to = at == GTK_INVALID_LIST_POSITION ? 0 : (gint)at + step;

	if (n > 0)
		gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), (guint)CLAMP(to, 0, (gint)n - 1), GTK_LIST_SCROLL_SELECT | GTK_LIST_SCROLL_FOCUS, NULL);
}

static gboolean
on_key(AiGuiKit *kit, const gchar *key)
{
	Files *self = ai_gui_kit_state(kit);
	AiGuiRow *row = gtk_single_selection_get_selected_item(self->selection);
	gboolean in_tree = gtk_widget_get_visible(self->tree);

	if (strcmp(key, "/") == 0)
	{
		self->reading = FALSE;
		place(self);
		gtk_widget_grab_focus(self->filter);
		return TRUE;
	}
	if (strcmp(key, "ESC") == 0 && self->reading && !ai_gui_kit_get_wide(kit))
	{
		self->reading = FALSE;
		place(self);
		move(self, 0);
		return TRUE;
	}
	if (strcmp(key, "]") == 0)
		return adw_tab_view_select_next_page(self->tabs);
	if (strcmp(key, "[") == 0)
		return adw_tab_view_select_previous_page(self->tabs);
	if (!in_tree)
		return FALSE;
	if (strcmp(key, "j") == 0 || strcmp(key, "Down") == 0)
		move(self, 1);
	else if (strcmp(key, "k") == 0 || strcmp(key, "Up") == 0)
		move(self, -1);
	else if (strcmp(key, "C-d") == 0 || strcmp(key, "Page_Down") == 0)
		move(self, 10);
	else if (strcmp(key, "C-u") == 0 || strcmp(key, "Page_Up") == 0)
		move(self, -10);
	else if (strcmp(key, "g") == 0 || strcmp(key, "Home") == 0)
		move(self, -G_MAXINT / 2);
	else if (strcmp(key, "G") == 0 || strcmp(key, "End") == 0)
		move(self, G_MAXINT / 2);
	else if (strcmp(key, "RET") == 0 || strcmp(key, "l") == 0 || strcmp(key, "Right") == 0)
		open_row(self, row);
	else if (strcmp(key, "h") == 0 || strcmp(key, "Left") == 0)
	{
		/* Close this folder, or the one it is in. */
		if (row != NULL && row->tag == 1 && g_hash_table_remove(self->open, row->id))
			rows_make(self);
		else if (row != NULL && strchr(row->id, '/') != NULL)
		{
			g_autofree gchar *above = g_path_get_dirname(row->id);
			guint i;

			for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->rows)); i++)
			{
				g_autoptr(AiGuiRow) other = g_list_model_get_item(G_LIST_MODEL(self->rows), i);

				if (strcmp(other->id, above) == 0)
					gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), i, GTK_LIST_SCROLL_SELECT | GTK_LIST_SCROLL_FOCUS, NULL);
			}
		}
	}
	else
		return FALSE;
	return TRUE;
}

/* Keys that count while the text has the keyboard. */
static gboolean
on_typed(GtkEventControllerKey *controller, guint keyval, guint code, GdkModifierType state, gpointer user_data)
{
	Files *self = user_data;

	if ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_s && doc_now(self) != NULL)
	{
		ai_gui_kit_run_act(self->kit, "C-s");
		return TRUE;
	}
	if ((state & GDK_ALT_MASK) && keyval == GDK_KEY_c && doc_now(self) != NULL)
	{
		ai_gui_kit_run_act(self->kit, "c");
		return TRUE;
	}
	if (keyval == GDK_KEY_Escape)
	{
		/* Out of the text; on a narrow panel back to the files. */
		if (!ai_gui_kit_get_wide(self->kit))
			self->reading = FALSE;
		place(self);
		if (g_list_model_get_n_items(G_LIST_MODEL(self->rows)) > 0)
			move(self, 0);
		else
			gtk_widget_grab_focus(self->list);
		return TRUE;
	}
	return FALSE;
}

static gboolean
on_filter_key(GtkEventControllerKey *controller, guint keyval, guint code, GdkModifierType state, gpointer user_data)
{
	Files *self = user_data;

	if (keyval == GDK_KEY_Escape)
	{
		gtk_editable_set_text(GTK_EDITABLE(self->filter), "");
		move(self, 0);
		return TRUE;
	}
	if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)
	{
		open_row(self, gtk_single_selection_get_selected_item(self->selection));
		return TRUE;
	}
	if (keyval == GDK_KEY_Down || keyval == GDK_KEY_Up)
	{
		guint n = g_list_model_get_n_items(G_LIST_MODEL(self->rows)), at = gtk_single_selection_get_selected(self->selection);

		if (n > 0)
			gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), (guint)CLAMP((at == GTK_INVALID_LIST_POSITION ? 0 : (gint)at) +
			                        (keyval == GDK_KEY_Down ? 1 : -1), 0, (gint)n - 1), GTK_LIST_SCROLL_SELECT, NULL);
		return TRUE;
	}
	return FALSE;
}

static void
on_filter(GtkSearchEntry *entry, gpointer user_data)
{
	rows_make(user_data);
}

static void
on_switched(AiGuiKit *kit)
{
	Files *self = ai_gui_kit_state(kit);

	/* The files that are open stay: they may have words in them. */
	g_hash_table_remove_all(self->open);
	g_hash_table_remove_all(self->children);
	g_clear_pointer(&self->all, g_ptr_array_unref);
	rows_make(self);
	notes_load(self);
}

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	Files *self = ai_gui_kit_state(kit);

	g_free(self->soon);
	self->soon = g_strdup(argument);
	ai_gui_kit_refresh(kit);
}

static const AiGuiAct ACTS[] = {
	{ "C-s", N_("Save"), "document-save-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_save, why_save },
	{ "p", N_("Read it as a page, or edit it"), "view-reveal-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_preview, why_preview },
	{ "a", N_("Attach to the message"), "mail-attachment-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_attach, why_doc },
	{ "q", N_("Quote these lines"), NULL, AI_GUI_ACT_PANEL, act_quote, why_text },
	{ "c", N_("Comment on these lines"), "user-available-symbolic", AI_GUI_ACT_PANEL, act_comment, why_comment },
	{ "S", N_("Put the comments in a message"), "mail-send-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_to_composer, why_comments },
	{ "D", N_("Delete all comments"), NULL, AI_GUI_ACT_PANEL | AI_GUI_ACT_DANGER, act_clear_comments, why_comments },
	{ "e", N_("Open in another editor"), NULL, AI_GUI_ACT_PANEL, act_editor, why_doc },
	{ "x", N_("Close the file"), NULL, AI_GUI_ACT_PANEL, act_close, why_doc },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
files_create(AiGuiWindow *window, const gchar *argument)
{
	Files *self = g_new0(Files, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, files_free), *bar;
	GtkEventController *keys;

	self->kit = AI_GUI_KIT(panel);
	self->soon = g_strdup(argument);
	self->open = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->children = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->rows = g_list_store_new(AI_GUI_TYPE_ROW);
	self->selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(self->rows)));
	gtk_single_selection_set_autoselect(self->selection, FALSE);
	gtk_single_selection_set_can_unselect(self->selection, TRUE);

	self->filter = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(self->filter), _("Find a file (/)"));
	gtk_widget_add_css_class(self->filter, "aip-panel-filter");
	g_signal_connect(self->filter, "search-changed", G_CALLBACK(on_filter), self);
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_filter_key), self);
	gtk_widget_add_controller(self->filter, keys);
	self->list = ai_gui_row_list_new(GTK_SELECTION_MODEL(g_object_ref(self->selection)));
	gtk_widget_add_css_class(self->list, "aip-tree");
	gtk_list_view_set_single_click_activate(GTK_LIST_VIEW(self->list), TRUE);
	g_signal_connect(self->list, "activate", G_CALLBACK(on_activate), self);
	self->tree = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(self->tree), self->filter);
	gtk_box_append(GTK_BOX(self->tree), scrolled(self->list));

	self->tabs = adw_tab_view_new();
	g_signal_connect(self->tabs, "close-page", G_CALLBACK(on_close_page), self);
	g_signal_connect(self->tabs, "notify::selected-page", G_CALLBACK(on_tab), self);
	bar = GTK_WIDGET(adw_tab_bar_new());
	adw_tab_bar_set_view(ADW_TAB_BAR(bar), self->tabs);
	adw_tab_bar_set_autohide(ADW_TAB_BAR(bar), TRUE);
	gtk_widget_add_css_class(bar, "inline");
	self->welcome = adw_status_page_new();
	gtk_widget_add_css_class(self->welcome, "compact");
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(self->welcome), "text-x-generic-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(self->welcome), _("No file is open"));
	adw_status_page_set_description(ADW_STATUS_PAGE(self->welcome), _("Choose one on the left, or press / and type a part of its name."));
	gtk_widget_set_vexpand(self->welcome, TRUE);
	self->docs = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(self->docs), bar);
	gtk_box_append(GTK_BOX(self->docs), GTK_WIDGET(self->tabs));
	gtk_box_append(GTK_BOX(self->docs), self->welcome);
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_typed), self);
	gtk_widget_add_controller(self->docs, keys);

	self->paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_paned_set_start_child(GTK_PANED(self->paned), self->tree);
	gtk_paned_set_end_child(GTK_PANED(self->paned), self->docs);
	gtk_paned_set_resize_start_child(GTK_PANED(self->paned), FALSE);
	gtk_paned_set_shrink_start_child(GTK_PANED(self->paned), FALSE);
	gtk_paned_set_shrink_end_child(GTK_PANED(self->paned), FALSE);
	ai_gui_kit_set_content(self->kit, self->paned);
	{
		GtkWidget *below = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		GtkWidget *lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

		self->notes = gtk_scrolled_window_new();
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->notes), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(self->notes), TRUE);
		gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(self->notes), 130);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->notes), lines);
		gtk_widget_set_visible(self->notes, FALSE);
		gtk_box_append(GTK_BOX(below), self->notes);
		self->pill = ai_gui_kit_pill_new(self->kit, _("Comment on the lines marked"), _("Comment"), on_comment, comment_leave);
		gtk_widget_set_visible(self->pill, FALSE);
		gtk_box_append(GTK_BOX(below), self->pill);
		ai_gui_kit_set_bottom(self->kit, below);
	}
	place(self);

	ai_gui_kit_set_key_hook(self->kit, on_key);
	ai_gui_kit_set_resized(self->kit, on_resized);
	ai_gui_kit_set_switched(self->kit, on_switched);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	ai_gui_kit_set_go(self->kit, "files", on_go);
	ai_gui_kit_set_interval(self->kit, 5);
	ai_gui_kit_add_key_help(self->kit, "j k  h l", _("move, close and open a folder"));
	ai_gui_kit_add_key_help(self->kit, "/", _("find a file"));
	ai_gui_kit_add_key_help(self->kit, "] [", _("next and previous open file"));
	ai_gui_kit_add_key_help(self->kit, "M-c", _("in the text: comment on these lines"));
	ai_gui_kit_add_key_help(self->kit, "ESC", _("out of the text, back to the files"));
	if (ai_gui_kit_session(self->kit) == NULL)
		ai_gui_kit_need_session(self->kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_files = {
	"files", N_("Files"), "folder-documents-symbolic", "files", FALSE,
	files_create, ai_gui_kit_set_session, ai_gui_kit_key
};
