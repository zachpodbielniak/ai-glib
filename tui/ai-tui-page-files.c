/*
 * ai-tui-page-files.c - The project's files: a tree, a filter, a look inside
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * In a repository git names the files, so what is ignored stays out.
 * Elsewhere the directory is walked, within bounds.  A filter turns the
 * tree into a flat list of whole paths.  Opened with "at=LINE PATH", which
 * is what a click on a path does, the page shows that file at that line.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include "vcs/ai-vcs-private.h"
#include "view/ai-markup.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#define MAX_FILES (50000)
#define MAX_FLAT (500)
#define MAX_PREVIEW (1024 * 1024)
#define PREVIEW_LINES (1000)

enum { ROW_DIRECTORY = 1, ROW_FILE, ROW_LINE };

typedef struct
{
	GPtrArray *paths;      /* in tree order; file names, maybe not UTF-8 */
	gboolean   cut;
} Listing;

typedef struct
{
	AiTuiBase    base;
	gchar       *directory;
	Listing     *listing;
	GHashTable  *previews;     /* path -> AiRenderedText */
	GHashTable  *failures;     /* path -> text */
	GHashTable  *reading;      /* paths */
	gchar       *wanted;       /* the file it was opened for, and the line */
	guint        wanted_line;
} FilesPage;

static void
listing_free(gpointer data)
{
	Listing *listing = data;

	g_ptr_array_unref(listing->paths);
	g_free(listing);
}

/* ---- listing --------------------------------------------------------------------- */

static void
walk(Listing *listing, const gchar *root, const gchar *below, guint depth, GCancellable *cancellable)
{
	g_autofree gchar *path = below != NULL ? g_build_filename(root, below, NULL) : g_strdup(root);
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL && !g_cancellable_is_cancelled(cancellable))
	{
		g_autofree gchar *child = below != NULL ? g_build_filename(below, name, NULL) : g_strdup(name);
		g_autofree gchar *full = g_build_filename(root, child, NULL);

		if (listing->paths->len >= MAX_FILES)
		{
			listing->cut = TRUE;
			return;
		}
		/* a hidden directory is somebody's cache more often than a project's file */
		if (g_file_test(full, G_FILE_TEST_IS_SYMLINK) || !g_file_test(full, G_FILE_TEST_IS_DIR))
			g_ptr_array_add(listing->paths, g_steal_pointer(&child));
		else if (name[0] != '.' && depth < 12)
			walk(listing, root, child, depth + 1, cancellable);
	}
}

/*
 * Directories before files and each in order, and all of one directory
 * together: "a/b" comes before "a-b/c" although "-" sorts before "/".
 */
static gint
tree_order(gconstpointer a, gconstpointer b)
{
	const gchar *x = *(const gchar *const *)a;
	const gchar *y = *(const gchar *const *)b;
	gboolean x_deep, y_deep;

	while (*x != '\0' && *x == *y)
	{
		x++;
		y++;
	}
	if (*x == *y)
		return 0;
	x_deep = strchr(x, '/') != NULL;
	y_deep = strchr(y, '/') != NULL;
	if (x_deep != y_deep)
		return x_deep ? -1 : 1;
	if (*x == '/' || *y == '/')
		return *x == '/' ? -1 : 1;
	return (gint)(guchar)*x - (gint)(guchar)*y;
}

static gpointer
list_files(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = { "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--deduplicate", NULL };
	Listing *listing = g_new0(Listing, 1);
	g_autofree gchar *root = ai_vcs_find_root(job->directory);

	listing->paths = g_ptr_array_new_with_free_func(g_free);
	if (root != NULL)
	{
		g_auto(AiVcsOutput) out = { 0 };
		g_autoptr(GPtrArray) names = NULL;
		AiVcsRun run = { 0 };
		guint i;

		run.cwd = job->directory;
		if (!ai_vcs_git(&run, args, cancellable, &out, error))
		{
			listing_free(listing);
			return NULL;
		}
		names = ai_vcs_split_nul(out.data);
		for (i = 0; i < names->len && i < MAX_FILES; i++)
			g_ptr_array_add(listing->paths, g_strdup(g_ptr_array_index(names, i)));
		listing->cut = names->len > MAX_FILES;
	}
	else if (!g_file_test(job->directory, G_FILE_TEST_IS_DIR))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not there", job->directory);
		listing_free(listing);
		return NULL;
	}
	else
		walk(listing, job->directory, NULL, 0, cancellable);
	g_ptr_array_sort(listing->paths, tree_order);
	return listing;
}

static void
on_listing(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	FilesPage *self = page;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->listing, listing_free);
	self->listing = g_steal_pointer(result);
	/* One that git ignores was asked for by name all the same. */
	if (self->wanted != NULL && ai_vcs_path_is_safe(self->wanted) &&
	    !g_ptr_array_find_with_equal_func(self->listing->paths, self->wanted, g_str_equal, NULL))
	{
		g_ptr_array_add(self->listing->paths, g_strdup(self->wanted));
		g_ptr_array_sort(self->listing->paths, tree_order);
	}
}

static void
files_load(gpointer page)
{
	FilesPage *self = page;
	AiTuiJob job = { 0 };

	g_hash_table_remove_all(self->previews);
	g_hash_table_remove_all(self->failures);
	job.directory = self->directory;
	ai_tui_load(self, "the files", &job, list_files, listing_free, on_listing);
}

static void
files_start(gpointer page, const gchar *argument)
{
	FilesPage *self = page;

	self->directory = g_strdup(ai_tui_directory(self));
	self->previews = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)ai_rendered_text_unref);
	self->failures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->reading = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	if (argument != NULL && g_str_has_prefix(argument, "at="))
	{
		gchar *rest = NULL;
		guint64 line = g_ascii_strtoull(argument + strlen("at="), &rest, 10);
		g_autofree gchar *shown = NULL;
		g_autofree gchar *key = NULL;

		while (*rest == ' ')
			rest++;
		self->wanted = g_strdup(rest);
		self->wanted_line = (guint)MIN(line, G_MAXUINT / 2);
		shown = ai_vcs_display_path(rest);
		key = g_strconcat("file ", shown, NULL);
		ai_tui_set_open(self, key, TRUE);
		self->base.filter = g_strdup(shown);
		if (self->wanted_line > 0)
		{
			g_free(key);
			key = g_strdup_printf("line %s:%u", shown, self->wanted_line - 1);
		}
		ai_tui_select(self, key);
		return;
	}
	self->base.filter = g_strdup(argument);
}

static void
files_clear(gpointer page)
{
	FilesPage *self = page;

	g_free(self->directory);
	g_free(self->wanted);
	g_clear_pointer(&self->listing, listing_free);
	g_clear_pointer(&self->previews, g_hash_table_unref);
	g_clear_pointer(&self->failures, g_hash_table_unref);
	g_clear_pointer(&self->reading, g_hash_table_unref);
}

/* ---- a look inside ------------------------------------------------------------------- */

static const gchar *
language_of(const gchar *path)
{
	static const gchar *const names[][2] = {
		{ ".c", "c" }, { ".h", "c" }, { ".cc", "cpp" }, { ".cpp", "cpp" }, { ".hpp", "cpp" }, { ".py", "python" }, { ".sh", "bash" },
		{ ".bash", "bash" }, { ".js", "javascript" }, { ".ts", "typescript" }, { ".tsx", "typescript" }, { ".rs", "rust" }, { ".go", "go" },
		{ ".java", "java" }, { ".hs", "haskell" }, { ".el", "elisp" }, { ".rb", "ruby" }, { ".json", "json" }, { ".yaml", "yaml" },
		{ ".yml", "yaml" }, { ".toml", "toml" }, { ".sql", "sql" }, { ".lua", "lua" }, { ".pl", "perl" }, { "Makefile", "make" }, { ".mk", "make" }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
		if (g_str_has_suffix(path, names[i][0]))
			return names[i][1];
	return NULL;
}

/* One directory at a time and no links followed: a name in a repository is
 * no reason to read /etc. */
static GBytes *
read_beneath(const gchar *directory, const gchar *path, GError **error)
{
	g_autofree gchar *leaf = NULL;
	GBytes *bytes;
	gint root, dir;

	if (!ai_vcs_path_is_safe(path))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "This name does not lie inside the project");
		return NULL;
	}
	root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (root < 0)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not there", directory);
		return NULL;
	}
	dir = ai_vcs_open_parent(root, path, FALSE, &leaf, error);
	close(root);
	if (dir < 0)
		return NULL;
	bytes = ai_vcs_read_regular(dir, leaf, MAX_PREVIEW, error);
	close(dir);
	return bytes;
}

static gpointer
read_file(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(GBytes) bytes = read_beneath(job->directory, job->text, error);
	g_autofree gchar *valid = NULL;
	const gchar *language = language_of(job->text);
	AiRenderedText *text;
	const gchar *data;
	gsize length = 0, shown;
	guint lines = 0;
	/* Far enough to see around the line that is wanted. */
	guint most = (guint)MAX(job->number2 + 200, PREVIEW_LINES);

	(void)cancellable;
	if (bytes == NULL)
		return NULL;
	data = g_bytes_get_data(bytes, &length);
	text = ai_rendered_text_new();
	if (length == 0)
	{
		ai_rendered_text_append(text, "It is empty.", AI_STYLE_DIM);
		return text;
	}
	if (memchr(data, '\0', MIN(length, 8192)) != NULL)
	{
		g_autofree gchar *size = g_format_size(length);

		ai_rendered_text_append_printf(text, AI_STYLE_DIM, "Not text: %s.", size);
		return text;
	}
	for (shown = 0; shown < length && lines < most; shown++)
		lines += data[shown] == '\n';
	valid = g_utf8_make_valid(data, (gssize)shown);
	if (language != NULL)
		ai_markup_emit_code_internal(text, valid, strlen(valid), language);
	else
		ai_rendered_text_append(text, valid, AI_STYLE_DEFAULT);
	if (shown < length)
		ai_rendered_text_append_printf(text, AI_STYLE_DIM, "(the first %u lines; e opens all of it)", most);
	return text;
}

static void
on_file(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	FilesPage *self = page;

	g_hash_table_remove(self->reading, job->text);
	if (error == NULL)
		g_hash_table_insert(self->previews, g_strdup(job->text), g_steal_pointer(result));
	else
	{
		g_hash_table_insert(self->failures, g_strdup(job->text), g_strdup(error->message));
		ai_tui_set_error(self, NULL);
	}
}

/* ---- building ----------------------------------------------------------------------------- */

static void
build_preview(FilesPage *self, const gchar *path, const gchar *shown)
{
	AiRenderedText *text = g_hash_table_lookup(self->previews, path);
	const gchar *failure = g_hash_table_lookup(self->failures, path);

	if (text != NULL)
	{
		/* not wrapped: a row's number is the line's */
		g_autofree gchar *lines = g_strconcat("line ", shown, NULL);

		ai_tui_rendered(self, text, lines, ROW_LINE);
	}
	else if (failure != NULL)
		ai_tui_note(self, AI_STYLE_ERROR, "%s", failure);
	else
	{
		AiTuiJob job = { 0 };

		ai_tui_note(self, AI_STYLE_DIM, "Reading...");
		/* once: this is built again while it is read */
		if (!g_hash_table_add(self->reading, g_strdup(path)))
			return;
		job.directory = self->directory;
		job.text = path;
		job.number = (gint64)g_str_hash(path);
		job.number2 = g_strcmp0(path, self->wanted) == 0 ? self->wanted_line : 0;
		self->base.quiet = TRUE;
		ai_tui_load(self, "a file", &job, read_file, (GDestroyNotify)ai_rendered_text_unref, on_file);
		self->base.quiet = FALSE;
	}
}

static void
build_file(FilesPage *self, const gchar *path, const gchar *shown)
{
	g_autofree gchar *display = ai_vcs_display_path(shown);
	g_autofree gchar *whole = ai_vcs_display_path(path);
	g_autofree gchar *key = g_strconcat("file ", whole, NULL);
	guint table = self->base.table;
	gboolean open = ai_tui_row(self, key, ROW_FILE, g_strdup(path), g_free, TRUE);

	ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_DEFAULT, display);
	if (!open)
		return;
	ai_tui_details(self);
	build_preview(self, path, whole);
	ai_tui_details_end(self);
	self->base.table = table;
}

/* Paths [from, to) all begin with the same @skip bytes, a directory. */
static void
build_tree(FilesPage *self, guint from, guint to, gsize skip)
{
	GPtrArray *paths = self->listing->paths;
	guint i = from;

	while (i < to)
	{
		const gchar *path = g_ptr_array_index(paths, i);
		const gchar *slash = strchr(path + skip, '/');
		guint table = self->base.table;
		guint end = i + 1;
		gsize length;
		g_autofree gchar *name = NULL;
		g_autofree gchar *display = NULL;
		g_autofree gchar *all = NULL;
		g_autofree gchar *whole = NULL;
		g_autofree gchar *key = NULL;
		gboolean open;

		if (slash == NULL)
		{
			build_file(self, path, path + skip);
			i++;
			continue;
		}
		length = (gsize)(slash - path) + 1;
		while (end < to && strncmp(g_ptr_array_index(paths, end), path, length) == 0)
			end++;
		name = g_strndup(path + skip, length - skip);
		display = ai_vcs_display_path(name);
		all = g_strndup(path, length);
		whole = ai_vcs_display_path(all);
		key = g_strconcat("dir ", whole, NULL);
		open = ai_tui_row(self, key, ROW_DIRECTORY, NULL, NULL, TRUE);
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_TOOL_TARGET, display);
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, "%u", end - i);
		if (open)
		{
			ai_tui_details(self);
			build_tree(self, i, end, length);
			ai_tui_details_end(self);
			self->base.table = table;
		}
		i = end;
	}
}

static void
build_flat(FilesPage *self)
{
	g_autofree gchar *wanted = g_utf8_casefold(self->base.filter, -1);
	guint i, n = 0;

	for (i = 0; i < self->listing->paths->len; i++)
	{
		const gchar *path = g_ptr_array_index(self->listing->paths, i);
		g_autofree gchar *valid = g_utf8_make_valid(path, -1);
		g_autofree gchar *folded = g_utf8_casefold(valid, -1);

		if (strstr(folded, wanted) == NULL)
			continue;
		if (++n > MAX_FLAT)
		{
			ai_tui_note(self, AI_STYLE_DIM, "There are more; type more of the name.");
			break;
		}
		build_file(self, path, path);
	}
}

static void
files_build(gpointer page)
{
	FilesPage *self = page;

	if (self->listing == NULL)
		return;
	if (self->listing->paths->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "There are no files here.");
		return;
	}
	if (self->listing->cut)
		ai_tui_note(self, AI_STYLE_STATUS, "There are more than %u files; the rest is left out.", MAX_FILES);
	if (self->base.filter != NULL)
		build_flat(self);
	else
		build_tree(self, 0, self->listing->paths->len, 0);
}

/* ---- acting --------------------------------------------------------------------------------- */

static void
do_attach(gpointer page)
{
	AiTuiBase *b = page;
	const gchar *path = ai_tui_current_item(page, ROW_FILE, "a file");
	g_autofree gchar *text = NULL;

	if (path == NULL)
		return;
	if (!g_utf8_validate(path, -1, NULL) || strpbrk(path, "\"\n\r") != NULL)
	{
		ai_tui_say(page, "This name cannot be written in a prompt");
		return;
	}
	text = strpbrk(path, " \t") != NULL ? g_strdup_printf("@\"%s\" ", path) : g_strdup_printf("@%s ", path);
	b->host->compose(b->host->data, text);
	ai_tui_say(page, "%s is in the composer", path);
}

static void
do_edit(gpointer page)
{
	FilesPage *self = page;
	AiTuiRow *row = ai_tui_current(page);
	const gchar *path;
	g_autofree gchar *full = NULL;
	guint line = 0;

	/* a line belongs to the file above it */
	if (row != NULL && row->kind == ROW_LINE)
	{
		line = ai_tui_row_number(row) + 1;
		ai_tui_step_kind(page, ROW_FILE, -1);
	}
	path = ai_tui_current_item(page, ROW_FILE, "a file");
	if (path == NULL)
		return;
	full = g_build_filename(self->directory, path, NULL);
	ai_tui_edit_file(page, full, line);
	g_hash_table_remove(self->previews, path);
	ai_tui_changed(page);
}

static void
files_open(gpointer page, AiTuiRow *row)
{
	g_autofree gchar *key = g_strdup(row->key);

	if (row->kind == ROW_LINE)
		do_edit(page);
	else
		ai_tui_set_open(page, key, !ai_tui_get_open(page, key, FALSE));
}

static const AiTuiCommand COMMANDS[] = {
	{ "a|i", "attach it: a mention in the composer", do_attach },
	{ "e|o", "open it in $EDITOR, at the line the cursor is on", do_edit },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(FilesPage), COMMANDS, files_start, files_load, files_build, files_open, files_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_files, "files", "Files", "files", KIND,
                   "RET look  / find  a attach  e edit  ? keys")
