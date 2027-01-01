/*
 * ai-vcs-snapshot.c - what is on disk right now, as git trees
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The user's index is read, and copied, but never written. Everything is
 * staged into a temporary index of our own (GIT_INDEX_FILE).
 *
 * A file this cannot store exactly -- too large, unreadable, a repository
 * of its own, a socket -- is named in `skipped`. Silence about one of
 * those would let a later restore delete or overwrite it.
 */

#include "vcs/ai-vcs-snapshot-private.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#define MAX_IGNORED (20000)
#define CACHE_HEADER "ai-glib-stat-cache-1"

const AiVcsSnapshotLimits ai_vcs_default_limits = {
	32 * 1024 * 1024, 512 * 1024 * 1024, 20000
};

typedef struct
{
	gchar       *path;
	gchar       *oid;
	struct stat  st;
} Entry;

typedef struct
{
	AiVcsRepo     *repo;
	GCancellable  *cancellable;
	GPtrArray     *entries;      /* Entry: files and links that are there */
	GPtrArray     *gone;         /* tracked paths that are not there */
	GPtrArray     *gitlinks;     /* initialised submodules */
	GHashTable    *directories;  /* dir -> GINT_TO_POINTER(1 real, 2 not) */
	AiVcsSnapshot *snapshot;
} Scan;

static void
skipped_free(gpointer data)
{
	AiVcsSkipped *skipped = data;

	g_free(skipped->path);
	g_free(skipped->reason);
	g_free(skipped);
}

static void
submodule_free(gpointer data)
{
	AiVcsSubmodule *module = data;

	g_free(module->path);
	g_free(module->commit);
	g_free(module);
}

static void
entry_free(gpointer data)
{
	Entry *entry = data;

	g_free(entry->path);
	g_free(entry->oid);
	g_free(entry);
}

void
ai_vcs_snapshot_free(AiVcsSnapshot *self)
{
	g_free(self->files_tree);
	g_free(self->git_tree);
	g_clear_pointer(&self->skipped, g_ptr_array_unref);
	g_clear_pointer(&self->submodules, g_ptr_array_unref);
	g_clear_pointer(&self->ignored, g_ptr_array_unref);
	g_clear_pointer(&self->modes, g_hash_table_unref);
	g_free(self);
}

static void
scan_clear(Scan *scan)
{
	g_clear_pointer(&scan->entries, g_ptr_array_unref);
	g_clear_pointer(&scan->gone, g_ptr_array_unref);
	g_clear_pointer(&scan->gitlinks, g_ptr_array_unref);
	g_clear_pointer(&scan->directories, g_hash_table_unref);
	g_clear_pointer(&scan->snapshot, ai_vcs_snapshot_free);
}
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(Scan, scan_clear)

static void
skip(Scan *scan, const gchar *path, const gchar *reason, gint64 size)
{
	AiVcsSkipped *skipped = g_new0(AiVcsSkipped, 1);

	skipped->path = g_strdup(path);
	skipped->reason = g_strdup(reason);
	skipped->size = size;
	g_ptr_array_add(scan->snapshot->skipped, skipped);
}

/* ================================================================
 * Looking at the worktree
 * ================================================================ */

/* Whether every directory above @path is a real one. Behind a symlink a
 * tracked file is somebody else's file, outside what git calls the tree. */
static gboolean
parents_are_real(Scan *scan, const gchar *path)
{
	const gchar *slash = strrchr(path, '/');
	g_autofree gchar *dir = NULL;
	g_autofree gchar *full = NULL;
	struct stat st;
	gpointer known;
	gboolean real;

	if (slash == NULL)
		return TRUE;
	dir = g_strndup(path, (gsize)(slash - path));
	known = g_hash_table_lookup(scan->directories, dir);
	if (known != NULL)
		return GPOINTER_TO_INT(known) == 1;
	full = g_build_filename(scan->repo->root, dir, NULL);
	real = parents_are_real(scan, dir) && lstat(full, &st) == 0 && S_ISDIR(st.st_mode);
	g_hash_table_insert(scan->directories, g_steal_pointer(&dir), GINT_TO_POINTER(real ? 1 : 2));
	return real;
}

/* Adds @path when it can be stored exactly. FALSE: it is not there. */
static gboolean
add_file(Scan *scan, const gchar *path, gboolean tracked)
{
	g_autofree gchar *full = NULL;
	Entry *entry;
	struct stat st;

	if (!parents_are_real(scan, path))
		return FALSE;
	full = g_build_filename(scan->repo->root, path, NULL);
	if (lstat(full, &st) != 0)
		return FALSE;
	if (S_ISDIR(st.st_mode))
		return FALSE;
	if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))
	{
		skip(scan, path, "not a regular file", 0);
		return TRUE;
	}
	if (S_ISREG(st.st_mode) && access(full, R_OK) != 0)
	{
		skip(scan, path, "cannot be read", (gint64)st.st_size);
		return TRUE;
	}
	entry = g_new0(Entry, 1);
	entry->path = g_strdup(path);
	entry->st = st;
	g_ptr_array_add(scan->entries, entry);

	(void)tracked;
	return TRUE;
}

/*
 * Git keeps one permission bit; a private file has to come back private.
 * With a umask of 002 every file is 0664, so what is usual is counted and
 * only the exceptions are listed.
 */
static void
note_modes(Scan *scan)
{
	guint i, group = 0, regular = 0;

	for (i = 0; i < scan->entries->len; i++)
	{
		const Entry *entry = g_ptr_array_index(scan->entries, i);

		if (!S_ISREG(entry->st.st_mode))
			continue;
		regular++;
		if ((entry->st.st_mode & 0020) != 0)
			group++;
	}
	scan->snapshot->base_mode = group > regular / 2 ? 0664 : 0644;
	for (i = 0; i < scan->entries->len; i++)
	{
		const Entry *entry = g_ptr_array_index(scan->entries, i);
		guint permissions = entry->st.st_mode & 07777;

		if (S_ISREG(entry->st.st_mode) && permissions != scan->snapshot->base_mode &&
		    permissions != (scan->snapshot->base_mode | 0111))
			g_hash_table_insert(scan->snapshot->modes, g_strdup(entry->path), GUINT_TO_POINTER(permissions));
	}
}

static void
add_submodule(Scan *scan, const gchar *path, const gchar *recorded)
{
	g_autofree gchar *full = g_build_filename(scan->repo->root, path, NULL);
	g_autofree gchar *dot = g_build_filename(full, ".git", NULL);
	AiVcsSubmodule *module;
	g_autofree gchar *head = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	const gchar *status[] = { "status", "--porcelain=v1", "-z", "--untracked-files=normal", NULL };

	if (!parents_are_real(scan, path) || !g_file_test(dot, G_FILE_TEST_EXISTS))
		return;
	head = ai_vcs_git_line(full, scan->cancellable, NULL, "rev-parse", "--verify", "--quiet", "HEAD", NULL);
	if (head == NULL)
		return;
	module = g_new0(AiVcsSubmodule, 1);
	module->path = g_strdup(path);
	module->commit = g_strdup(head);
	run.cwd = full;
	module->dirty = !ai_vcs_git(&run, status, scan->cancellable, &out, NULL) ||
		g_bytes_get_size(out.data) > 0;
	g_ptr_array_add(scan->snapshot->submodules, module);
	g_ptr_array_add(scan->gitlinks, g_strdup(path));
	(void)recorded;
}

static gboolean
scan_tracked(Scan *scan, GError **error)
{
	const gchar *args[] = { "ls-files", "-z", "-s", "-v", NULL };
	g_auto(AiVcsOutput) out = { 0 };
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *last = NULL;
	AiVcsRun run = { 0 };
	guint i;

	run.cwd = scan->repo->root;
	if (!ai_vcs_git(&run, args, scan->cancellable, &out, error))
		return FALSE;
	lines = ai_vcs_split_nul(out.data);
	for (i = 0; i < lines->len; i++)
	{
		/* "H 100644 <oid> 0\tpath"; an unmerged path comes up to 3 times. */
		const gchar *line = g_ptr_array_index(lines, i);
		const gchar *tab = strchr(line, '\t');
		gboolean skip_worktree;

		if (tab == NULL || tab - line < 10)
			continue;
		if (g_strcmp0(last, tab + 1) == 0)
			continue;
		g_free(last);
		last = g_strdup(tab + 1);
		skip_worktree = line[0] == 'S' || line[0] == 's';
		if (g_str_has_prefix(line + 2, "160000"))
		{
			add_submodule(scan, tab + 1, NULL);
			continue;
		}
		if (!add_file(scan, tab + 1, TRUE) && !skip_worktree)
			g_ptr_array_add(scan->gone, g_strdup(tab + 1));
	}
	return TRUE;
}

static gboolean
scan_untracked(Scan *scan, const AiVcsSnapshotLimits *limits, GError **error)
{
	const gchar *args[] = { "ls-files", "-z", "-o", "--exclude-standard", NULL };
	g_auto(AiVcsOutput) out = { 0 };
	g_autoptr(GPtrArray) paths = NULL;
	AiVcsRun run = { 0 };
	gint64 total = 0;
	guint i, count = 0;

	run.cwd = scan->repo->root;
	if (!ai_vcs_git(&run, args, scan->cancellable, &out, error))
		return FALSE;
	paths = ai_vcs_split_nul(out.data);
	for (i = 0; i < paths->len; i++)
	{
		const gchar *path = g_ptr_array_index(paths, i);
		g_autofree gchar *full = NULL;
		struct stat st;

		if (g_str_has_suffix(path, "/"))
		{
			skip(scan, path, "a repository of its own", 0);
			continue;
		}
		full = g_build_filename(scan->repo->root, path, NULL);
		if (lstat(full, &st) != 0)
			continue;
		if (S_ISREG(st.st_mode) && limits->max_file > 0 && st.st_size > limits->max_file)
		{
			skip(scan, path, "larger than the size limit", (gint64)st.st_size);
			continue;
		}
		if (S_ISREG(st.st_mode) && limits->max_total > 0 && total + st.st_size > limits->max_total)
		{
			skip(scan, path, "past the limit for all untracked files", (gint64)st.st_size);
			continue;
		}
		if (limits->max_untracked > 0 && count >= limits->max_untracked)
		{
			skip(scan, path, "more untracked files than the limit", (gint64)st.st_size);
			continue;
		}
		total += S_ISREG(st.st_mode) ? (gint64)st.st_size : 0;
		count++;
		add_file(scan, path, FALSE);
	}
	return TRUE;
}

/*
 * What was there and ignored. A later restore may delete a file only when
 * this proves it did not exist; without the list, loosening .gitignore
 * would turn every old build product into "created since".
 */
static gboolean
scan_ignored(Scan *scan, GError **error)
{
	const gchar *args[] = { "ls-files", "-z", "-o", "-i", "--exclude-standard", "--directory", NULL };
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };

	run.cwd = scan->repo->root;
	run.max_output = 8 * 1024 * 1024;
	run.flags = AI_VCS_RUN_TRUNCATE;
	if (!ai_vcs_git(&run, args, scan->cancellable, &out, error))
		return FALSE;
	scan->snapshot->ignored = ai_vcs_split_nul(out.data);
	scan->snapshot->ignored_complete = !out.truncated && scan->snapshot->ignored->len <= MAX_IGNORED;
	if (!scan->snapshot->ignored_complete)
		g_ptr_array_set_size(scan->snapshot->ignored, 0);
	return TRUE;
}

/* ================================================================
 * Exact contents
 * ================================================================ */

static gint64
stat_mtime_ns(const struct stat *st)
{
	return (gint64)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
}

static gint64
stat_ctime_ns(const struct stat *st)
{
	return (gint64)st->st_ctim.tv_sec * 1000000000 + st->st_ctim.tv_nsec;
}

/* Everything that changes when a file is written, in one comparable string. */
static gchar *
stat_key(const struct stat *st)
{
	return g_strdup_printf("%" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %" G_GINT64_FORMAT
	                       " %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT " %o",
	                       stat_mtime_ns(st), stat_ctime_ns(st), (gint64)st->st_size,
	                       (guint64)st->st_ino, (guint64)st->st_dev, (guint)st->st_mode);
}

/*
 * The cache: header, then oid NUL key NUL path NUL. Anything odd about it
 * and it is not used; it only saves reading files again.
 */
static GHashTable *
cache_load(AiVcsRepo *repo)
{
	GHashTable *cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_strfreev);
	g_autofree gchar *path = g_build_filename(repo->private_dir, "stat-cache", NULL);
	g_autoptr(GBytes) data = ai_vcs_read_regular(AT_FDCWD, path, 512 * 1024 * 1024, NULL);
	g_autoptr(GPtrArray) parts = NULL;
	guint i;

	if (data == NULL)
		return cache;
	parts = ai_vcs_split_nul(data);
	if (parts->len == 0 || g_strcmp0(g_ptr_array_index(parts, 0), CACHE_HEADER) != 0)
		return cache;
	for (i = 1; i + 2 < parts->len; i += 3)
	{
		gchar **value;

		if (!ai_vcs_oid_is_valid(g_ptr_array_index(parts, i)))
			break;
		value = g_new0(gchar *, 3);
		value[0] = g_strdup(g_ptr_array_index(parts, i));
		value[1] = g_strdup(g_ptr_array_index(parts, i + 1));
		g_hash_table_insert(cache, g_strdup(g_ptr_array_index(parts, i + 2)), value);
	}
	return cache;
}

static void
cache_store(Scan *scan, gint64 started_ns)
{
	g_autofree gchar *path = g_build_filename(scan->repo->private_dir, "stat-cache", NULL);
	g_autoptr(GString) text = g_string_new(CACHE_HEADER);
	guint i;

	g_string_append_c(text, '\0');
	for (i = 0; i < scan->entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(scan->entries, i);
		g_autofree gchar *key = NULL;

		/* Changed in the last two seconds: another write could leave the
		 * same times behind, so the next snapshot reads it again. */
		if (MAX(stat_mtime_ns(&entry->st), stat_ctime_ns(&entry->st)) > started_ns - 2 * (gint64)1000000000)
			continue;
		key = stat_key(&entry->st);
		g_string_append(text, entry->oid);
		g_string_append_c(text, '\0');
		g_string_append(text, key);
		g_string_append_c(text, '\0');
		g_string_append(text, entry->path);
		g_string_append_c(text, '\0');
	}
	g_file_set_contents_full(path, text->str, (gssize)text->len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
}

static gchar *
hash_bytes(Scan *scan, GBytes *bytes, GError **error)
{
	const gchar *args[] = { "hash-object", "-w", "--no-filters", "--stdin", NULL };
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	gchar *oid;

	run.cwd = scan->repo->root;
	run.input = bytes;
	if (!ai_vcs_git(&run, args, scan->cancellable, &out, error))
		return NULL;
	oid = ai_vcs_bytes_text(out.data);
	return g_strstrip(oid);
}

/*
 * Stores every file's exact bytes and fills in Entry:oid. Names go to git
 * one per line, so the few that contain a newline are sent as contents.
 */
static gboolean
hash_entries(Scan *scan, GHashTable *cache, GError **error)
{
	const gchar *args[] = { "hash-object", "-w", "--no-filters", "--stdin-paths", NULL };
	g_autoptr(GPtrArray) batch = g_ptr_array_new();
	g_autoptr(GString) names = g_string_new(NULL);
	g_autoptr(GBytes) input = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	g_auto(GStrv) oids = NULL;
	g_autofree gchar *text = NULL;
	AiVcsRun run = { 0 };
	guint i;

	for (i = 0; i < scan->entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(scan->entries, i);
		gchar **cached = g_hash_table_lookup(cache, entry->path);

		g_clear_pointer(&entry->oid, g_free);
		if (cached != NULL)
		{
			g_autofree gchar *key = stat_key(&entry->st);

			if (g_str_equal(key, cached[1]))
			{
				entry->oid = g_strdup(cached[0]);
				continue;
			}
		}
		if (S_ISLNK(entry->st.st_mode) || strchr(entry->path, '\n') != NULL || entry->path[0] == '"')
		{
			g_autofree gchar *full = g_build_filename(scan->repo->root, entry->path, NULL);
			g_autoptr(GBytes) bytes = NULL;

			if (S_ISLNK(entry->st.st_mode))
			{
				gchar target[65536];
				gssize n = readlink(full, target, sizeof target);

				if (n < 0)
				{
					g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "A link changed while it was read");
					return FALSE;
				}
				bytes = g_bytes_new(target, (gsize)n);
			}
			else
				bytes = ai_vcs_read_regular(AT_FDCWD, full, G_MAXINT32, error);
			if (bytes == NULL || (entry->oid = hash_bytes(scan, bytes, error)) == NULL)
				return FALSE;
			continue;
		}
		g_ptr_array_add(batch, entry);
		g_string_append(names, entry->path);
		g_string_append_c(names, '\n');
	}
	if (batch->len == 0)
		return TRUE;

	input = g_bytes_new(names->str, names->len);
	run.cwd = scan->repo->root;
	run.input = input;
	run.timeout_ms = AI_VCS_NETWORK_TIMEOUT_MS;
	if (!ai_vcs_git(&run, args, scan->cancellable, &out, error))
		return FALSE;
	text = ai_vcs_bytes_text(out.data);
	oids = g_strsplit(text, "\n", -1);
	if (g_strv_length(oids) < batch->len)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "git hash-object gave an incomplete answer");
		return FALSE;
	}
	for (i = 0; i < batch->len; i++)
	{
		Entry *entry = g_ptr_array_index(batch, i);

		if (!ai_vcs_oid_is_valid(oids[i]))
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "git hash-object gave an invalid answer");
			return FALSE;
		}
		entry->oid = g_strdup(oids[i]);
	}
	return TRUE;
}

/* ================================================================
 * Trees
 * ================================================================ */

static gchar *
temporary_index(AiVcsRepo *repo)
{
	g_autofree gchar *uuid = g_uuid_string_random();
	g_autofree gchar *leaf = g_strconcat("tmp-index-", uuid, NULL);

	return g_build_filename(repo->private_dir, leaf, NULL);
}

static void
remove_index(const gchar *path)
{
	g_autofree gchar *lock = g_strconcat(path, ".lock", NULL);

	g_unlink(path);
	g_unlink(lock);
}

/* What a killed process left. Only under the lock, so none is in use. */
static void
sweep_temporary(AiVcsRepo *repo)
{
	g_autoptr(GDir) dir = g_dir_open(repo->private_dir, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		if (g_str_has_prefix(name, "tmp-index-"))
		{
			g_autofree gchar *path = g_build_filename(repo->private_dir, name, NULL);

			g_unlink(path);
		}
}

static gboolean
index_run(
	Scan                *scan,
	const gchar         *index,
	GString             *input,
	const gchar *const  *args,
	gchar              **line,
	GError             **error
){
	g_autofree gchar *env_index = g_strconcat("GIT_INDEX_FILE=", index, NULL);
	const gchar *env[] = { env_index, NULL };
	g_autoptr(GBytes) bytes = input != NULL ? g_bytes_new(input->str, input->len) : NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	gsize i;

	/* A split index would write a shared half into the repository. */
	g_ptr_array_add(argv, (gpointer)"-c");
	g_ptr_array_add(argv, (gpointer)"core.splitIndex=false");
	g_ptr_array_add(argv, (gpointer)"-c");
	g_ptr_array_add(argv, (gpointer)"core.safecrlf=false");
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);
	run.cwd = scan->repo->root;
	run.env = env;
	run.input = bytes;
	run.timeout_ms = AI_VCS_NETWORK_TIMEOUT_MS;
	if (!ai_vcs_git(&run, (const gchar *const *)argv->pdata, scan->cancellable, &out, error))
		return FALSE;
	if (line != NULL)
	{
		*line = ai_vcs_bytes_text(out.data);
		g_strstrip(*line);
	}
	return TRUE;
}

static void
append_index_info(GString *text, const gchar *mode, const gchar *oid, const gchar *path)
{
	g_string_append_printf(text, "%s %s\t%s", mode, oid, path);
	g_string_append_c(text, '\0');
}

static gchar *
write_files_tree(Scan *scan, GError **error)
{
	const gchar *update[] = { "update-index", "-z", "--index-info", NULL };
	const gchar *write_tree[] = { "write-tree", NULL };
	g_autoptr(GString) info = g_string_new(NULL);
	g_autofree gchar *index = temporary_index(scan->repo);
	gchar *tree = NULL;
	guint i;

	for (i = 0; i < scan->entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(scan->entries, i);

		append_index_info(info, S_ISLNK(entry->st.st_mode) ? "120000" :
		                  (entry->st.st_mode & S_IXUSR) != 0 ? "100755" : "100644",
		                  entry->oid, entry->path);
	}
	if (index_run(scan, index, info, update, NULL, error))
		index_run(scan, index, NULL, write_tree, &tree, error);
	remove_index(index);
	return tree;
}

/*
 * The user's index, copied, brought up to date with the same files through
 * git's own conversions. An unmerged path becomes its contents on disk.
 */
static gchar *
write_git_tree(Scan *scan, GError **error)
{
	const gchar *info_args[] = { "update-index", "-z", "--index-info", NULL };
	const gchar *update[] = {
		"update-index", "-z", "--add", "--replace", "--remove",
		"--ignore-skip-worktree-entries", "--stdin", NULL
	};
	const gchar *write_tree[] = { "write-tree", NULL };
	g_autoptr(GString) gone = g_string_new(NULL);
	g_autoptr(GString) present = g_string_new(NULL);
	g_autofree gchar *index = temporary_index(scan->repo);
	g_autofree gchar *own = ai_vcs_git_line(scan->repo->root, scan->cancellable, error,
	                                        "rev-parse", "--git-path", "index", NULL);
	g_autofree gchar *own_path = NULL;
	gchar *tree = NULL;
	guint i;

	if (own == NULL)
		return NULL;
	own_path = g_canonicalize_filename(own, scan->repo->root);
	if (g_file_test(own_path, G_FILE_TEST_EXISTS))
	{
		g_autoptr(GBytes) copy = NULL;
		const gchar *bytes;
		struct timespec times[2];
		struct stat st;
		gsize length = 0;

		/* Git tells a file that was written in the same instant as the index
		 * from an unchanged one by the index file's own time. A copy dated
		 * now would hide such an edit, so it keeps the original's date,
		 * read before the contents: too old is safe, too new is not. */
		if (stat(own_path, &st) != 0 || (copy = ai_vcs_read_regular(AT_FDCWD, own_path, G_MAXINT32, error)) == NULL)
		{
			if (error != NULL && *error == NULL)
				g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot read the index");
			return NULL;
		}
		bytes = g_bytes_get_data(copy, &length);
		if (!g_file_set_contents_full(index, bytes, (gssize)length, G_FILE_SET_CONTENTS_NONE, 0600, error))
			return NULL;
		times[0] = st.st_mtim;
		times[1] = st.st_mtim;
		if (utimensat(AT_FDCWD, index, times, 0) != 0)
		{
			g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot date the index copy");
			remove_index(index);
			return NULL;
		}
	}
	for (i = 0; i < scan->gone->len; i++)
		append_index_info(gone, "0", ai_vcs_repo_zero_oid(scan->repo), g_ptr_array_index(scan->gone, i));
	for (i = 0; i < scan->entries->len; i++)
	{
		g_string_append(present, ((Entry *)g_ptr_array_index(scan->entries, i))->path);
		g_string_append_c(present, '\0');
	}
	for (i = 0; i < scan->gitlinks->len; i++)
	{
		g_string_append(present, g_ptr_array_index(scan->gitlinks, i));
		g_string_append_c(present, '\0');
	}
	if ((gone->len == 0 || index_run(scan, index, gone, info_args, NULL, error)) &&
	    (present->len == 0 || index_run(scan, index, present, update, NULL, error)))
		index_run(scan, index, NULL, write_tree, &tree, error);
	remove_index(index);
	return tree;
}

static AiVcsSnapshot *
take_once(
	AiVcsRepo                  *repo,
	const AiVcsSnapshotLimits  *limits,
	gboolean                    use_cache,
	GCancellable               *cancellable,
	GError                    **error
){
	g_auto(Scan) scan = { 0 };
	g_autoptr(GHashTable) cache = NULL;
	g_autoptr(GError) local = NULL;
	gint64 started_ns = g_get_real_time() * 1000;

	scan.repo = repo;
	scan.cancellable = cancellable;
	scan.entries = g_ptr_array_new_with_free_func(entry_free);
	scan.gone = g_ptr_array_new_with_free_func(g_free);
	scan.gitlinks = g_ptr_array_new_with_free_func(g_free);
	scan.directories = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	scan.snapshot = g_new0(AiVcsSnapshot, 1);
	scan.snapshot->skipped = g_ptr_array_new_with_free_func(skipped_free);
	scan.snapshot->submodules = g_ptr_array_new_with_free_func(submodule_free);
	scan.snapshot->modes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	if (!scan_tracked(&scan, error) || !scan_untracked(&scan, limits, error) || !scan_ignored(&scan, error))
		return NULL;
	note_modes(&scan);
	cache = use_cache ? cache_load(repo) :
		g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_strfreev);
	if (!hash_entries(&scan, cache, error))
		return NULL;
	scan.snapshot->files_tree = write_files_tree(&scan, error);
	if (scan.snapshot->files_tree == NULL)
		return NULL;
	cache_store(&scan, started_ns);

	/* A clean filter that is not installed fails here. The exact bytes are
	 * already safe, and they also serve for comparing. */
	scan.snapshot->git_tree = write_git_tree(&scan, &local);
	if (scan.snapshot->git_tree == NULL)
	{
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return NULL;
		}
		g_debug("snapshot: comparing with exact contents: %s", local->message);
		scan.snapshot->git_tree = g_strdup(scan.snapshot->files_tree);
	}
	return g_steal_pointer(&scan.snapshot);
}

AiVcsSnapshot *
ai_vcs_snapshot_take(
	AiVcsRepo                  *repo,
	const AiVcsSnapshotLimits  *limits,
	GCancellable               *cancellable,
	GError                    **error
){
	guint attempt;

	if (g_mkdir_with_parents(repo->private_dir, 0700) != 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot create %s: %s",
		            repo->private_dir, g_strerror(errno));
		return NULL;
	}
	sweep_temporary(repo);
	/* A file can go away between being listed and being read, and the cache
	 * can name an object that was collected. Looking again settles both. */
	for (attempt = 0; ; attempt++)
	{
		g_autoptr(GError) local = NULL;
		AiVcsSnapshot *snapshot = take_once(repo, limits, attempt == 0, cancellable, &local);

		if (snapshot != NULL)
			return snapshot;
		if (attempt == 2 || g_cancellable_is_cancelled(cancellable))
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return NULL;
		}
		g_debug("snapshot: trying again: %s", local->message);
	}
}

gchar *
ai_vcs_snapshot_git_tree(AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsSnapshot) snapshot = NULL;
	gint lock = ai_vcs_repo_lock(repo, cancellable, error);

	if (lock < 0)
		return NULL;
	snapshot = ai_vcs_snapshot_take(repo, &ai_vcs_default_limits, cancellable, error);
	ai_vcs_unlock(lock);
	return snapshot != NULL ? g_steal_pointer(&snapshot->git_tree) : NULL;
}
