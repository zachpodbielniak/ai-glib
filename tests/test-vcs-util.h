/*
 * test-vcs-util.h - Throwaway repositories for the version control tests
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every test gets a directory of its own that is HOME, every XDG
 * directory and git's only configuration, so nothing reads or writes the
 * state of whoever runs it. Header-only and `static inline` for the same
 * reason as test-server.h.
 */

#pragma once

#include <ai-glib.h>

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct
{
	gchar *root;
	gchar *repo;
	gchar *state;
} VcsFixture;

/* Runs argv in @dir and returns its stdout; @status NULL demands success. */
static inline gchar *
vcs_run(const gchar *dir, gint *status, const gchar *const *argv)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *err = NULL;
	gchar *out = NULL;
	gint wait_status = 0;

	g_spawn_sync(dir, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, &out, &err, &wait_status, &error);
	g_assert_no_error(error);
	if (status != NULL)
		*status = wait_status;
	else if (wait_status != 0)
		g_error("%s %s failed: %s", argv[0], argv[1], err);
	return out;
}

#define vcs_git(dir, ...) \
	g_free(vcs_run((dir), NULL, (const gchar *const[]){ "git", __VA_ARGS__, NULL }))
#define vcs_git_out(dir, ...) \
	g_strchomp(vcs_run((dir), NULL, (const gchar *const[]){ "git", __VA_ARGS__, NULL }))

static inline void
vcs_write_bytes(const gchar *dir, const gchar *name, const gchar *data, gssize length)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
	g_file_set_contents_full(path, data, length, G_FILE_SET_CONTENTS_NONE, 0644, &error);
	g_assert_no_error(error);
}

static inline void
vcs_write(const gchar *dir, const gchar *name, const gchar *text)
{
	vcs_write_bytes(dir, name, text, -1);
}

static inline gchar *
vcs_read(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);
	return text;
}

static inline gboolean
vcs_exists(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	struct stat st;

	return lstat(path, &st) == 0;
}

static inline void
vcs_remove(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_cmpint(g_remove(path), ==, 0);
}

static inline void
vcs_assert_file(const gchar *dir, const gchar *name, const gchar *text)
{
	g_autofree gchar *now = vcs_read(dir, name);

	g_assert_cmpstr(now, ==, text);
}

static inline gchar *
vcs_sha(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *data = NULL;
	gsize length;

	g_assert_true(g_file_get_contents(path, &data, &length, NULL));
	return g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)data, length);
}

static inline void
vcs_delete_tree(const gchar *path)
{
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	if (!g_file_test(path, G_FILE_TEST_IS_SYMLINK) && g_file_test(path, G_FILE_TEST_IS_DIR))
	{
		g_chmod(path, 0700);
		dir = g_dir_open(path, 0, NULL);
		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *child = g_build_filename(path, name, NULL);

			vcs_delete_tree(child);
		}
	}
	g_remove(path);
}

static inline void
vcs_set_up(VcsFixture *fixture, gconstpointer data)
{
	static const gchar *const drop[] = {
		"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR", "GIT_PREFIX", "GIT_CONFIG_COUNT",
		"GIT_CONFIG_PARAMETERS", "GH_TOKEN", "GITHUB_TOKEN", "GITLAB_TOKEN", "JIRA_API_TOKEN", "JIRA_URL",
		"JIRA_EMAIL", "LINEAR_API_KEY", "BITBUCKET_TOKEN", "BITBUCKET_USERNAME",
	};
	static gchar *root = NULL;
	g_autofree gchar *config = NULL;
	gboolean first = root == NULL;
	gsize i;

	(void)data;
	/* One directory for the whole process, emptied after each test: GLib
	 * remembers the XDG directories, and setenv() races with threads. */
	if (first)
	{
		g_autofree gchar *made = g_dir_make_tmp("ai-vcs-XXXXXX", NULL);

		g_assert_nonnull(made);
		root = realpath(made, NULL);
	}
	g_assert_cmpint(g_mkdir_with_parents(root, 0700), ==, 0);
	fixture->root = g_strdup(root);
	fixture->repo = g_build_filename(fixture->root, "work", "project", NULL);
	fixture->state = g_build_filename(fixture->root, "state", NULL);
	g_assert_cmpint(g_mkdir_with_parents(fixture->repo, 0755), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(fixture->state, 0700), ==, 0);
	config = g_build_filename(fixture->root, "gitconfig", NULL);
	g_assert_true(g_file_set_contents(config,
		"[init]\n\tdefaultBranch = main\n[protocol \"file\"]\n\tallow = always\n[advice]\n\tdetachedHead = false\n"
		"[gc]\n\tauto = 0\n", -1, NULL));
	g_assert_cmpint(g_chdir(fixture->root), ==, 0);
	if (!first)
	{
		vcs_git(fixture->repo, "init", "-q");
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(drop); i++)
		g_unsetenv(drop[i]);
	g_setenv("HOME", fixture->root, TRUE);
	g_setenv("XDG_CONFIG_HOME", fixture->root, TRUE);
	g_setenv("XDG_STATE_HOME", fixture->state, TRUE);
	g_setenv("XDG_DATA_HOME", fixture->state, TRUE);
	g_setenv("XDG_CACHE_HOME", fixture->state, TRUE);
	g_setenv("GIT_CONFIG_GLOBAL", config, TRUE);
	g_setenv("GIT_CONFIG_NOSYSTEM", "1", TRUE);
	g_setenv("GIT_ALLOW_PROTOCOL", "file", TRUE);
	g_setenv("GIT_AUTHOR_NAME", "Test", TRUE);
	g_setenv("GIT_AUTHOR_EMAIL", "test@example.invalid", TRUE);
	g_setenv("GIT_COMMITTER_NAME", "Test", TRUE);
	g_setenv("GIT_COMMITTER_EMAIL", "test@example.invalid", TRUE);
	vcs_git(fixture->repo, "init", "-q");
}

static inline void
vcs_tear_down(VcsFixture *fixture, gconstpointer data)
{
	(void)data;
	g_assert_cmpint(g_chdir("/"), ==, 0);
	vcs_delete_tree(fixture->root);
	g_free(fixture->root);
	g_free(fixture->repo);
	g_free(fixture->state);
}

/* One commit with two files and an ignore rule. */
static inline void
vcs_seed(const gchar *repo)
{
	vcs_write(repo, "one.txt", "first\nsecond\nthird\n");
	vcs_write(repo, "dir/two.txt", "alpha\nbeta\n");
	vcs_write(repo, ".gitignore", "*.log\nbuild/\n");
	vcs_git(repo, "add", "-A");
	vcs_git(repo, "commit", "-q", "-m", "seed");
}

/* A program in @dir, for a stand-in gh, glab or tea. */
static inline void
vcs_write_script(const gchar *dir, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	vcs_write(dir, name, text);
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
}

typedef struct
{
	GMainLoop     *loop;
	GAsyncResult  *result;
	guint          beats;
} VcsWait;

static inline void
vcs_wait_done(GObject *source, GAsyncResult *result, gpointer data)
{
	VcsWait *wait = data;

	(void)source;
	wait->result = g_object_ref(result);
	g_main_loop_quit(wait->loop);
}

static inline gboolean
vcs_wait_beat(gpointer data)
{
	((VcsWait *)data)->beats++;
	return G_SOURCE_CONTINUE;
}

/* Runs the loop until vcs_wait_done(), with a heartbeat counted on it. */
static inline GAsyncResult *
vcs_wait_run(VcsWait *wait)
{
	guint id;

	wait->loop = g_main_loop_new(NULL, FALSE);
	id = g_timeout_add(2, vcs_wait_beat, wait);
	g_main_loop_run(wait->loop);
	g_source_remove(id);
	g_clear_pointer(&wait->loop, g_main_loop_unref);
	return g_steal_pointer(&wait->result);
}
