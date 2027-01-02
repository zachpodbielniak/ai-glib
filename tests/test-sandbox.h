/*
 * test-sandbox.h - A HOME, a PATH and programs of a test's own
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * test_sandbox_enter() must be main()'s first call: GLib reads HOME and the
 * XDG variables once.  Everything a program under test could find of the
 * developer's -- programs, logins, keys -- is out of reach after it.
 */

#pragma once

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <string.h>

typedef struct
{
	gchar *root;
	gchar *home;
	gchar *bin;
} TestSandbox;

static TestSandbox test_sandbox;

static inline void
test_sandbox_enter(void)
{
	static const gchar * const gone[] = {
		"ANTHROPIC_API_KEY", "CLAUDE_API_KEY", "OPENAI_API_KEY", "CODEX_API_KEY",
		"GEMINI_API_KEY", "XAI_API_KEY", "GROK_API_KEY", "CURSOR_API_KEY",
		"OLLAMA_API_KEY", "OLLAMA_HOST", "OPENAI_COMPATIBLE_API_KEY",
		"OPENAI_COMPATIBLE_BASE_URL", "KIRO_API_KEY", "META_API_KEY",
		"COPILOT_GITHUB_TOKEN", "GH_TOKEN", "GITHUB_TOKEN", "AI_PROVIDER",
		"AI_GLIB_DEFAULT_PROVIDER", "AI_GLIB_DEFAULT_MODEL", "AI_ACP_COMMAND",
		"CLAUDE_CODE_PATH", "CODEX_PATH", "GROK_PATH", "OPENCODE_PATH",
		"CURSOR_PATH", "CURSOR_AGENT_PATH", "AGY_PATH", "PI_PATH", "TMUX_PATH",
		"CODEX_HOME", "GROK_HOME", "CLAUDE_CONFIG_DIR", "PI_CODING_AGENT_DIR"
	};
	g_autoptr(GError) error = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *cache = NULL;
	g_autofree gchar *data = NULL;
	g_autofree gchar *state = NULL;
	guint i;

	test_sandbox.root = g_dir_make_tmp("ai-glib-test-XXXXXX", &error);
	g_assert_no_error(error);
	test_sandbox.home = g_build_filename(test_sandbox.root, "home", NULL);
	test_sandbox.bin = g_build_filename(test_sandbox.root, "bin", NULL);
	config = g_build_filename(test_sandbox.home, ".config", NULL);
	cache = g_build_filename(test_sandbox.home, ".cache", NULL);
	data = g_build_filename(test_sandbox.home, ".local", "share", NULL);
	state = g_build_filename(test_sandbox.home, ".local", "state", NULL);
	g_assert_cmpint(g_mkdir_with_parents(test_sandbox.home, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(test_sandbox.bin, 0700), ==, 0);

	for (i = 0; i < G_N_ELEMENTS(gone); i++)
		g_unsetenv(gone[i]);
	g_setenv("HOME", test_sandbox.home, TRUE);
	g_setenv("XDG_CONFIG_HOME", config, TRUE);
	g_setenv("XDG_CACHE_HOME", cache, TRUE);
	g_setenv("XDG_DATA_HOME", data, TRUE);
	g_setenv("XDG_STATE_HOME", state, TRUE);
	g_setenv("PATH", test_sandbox.bin, TRUE);
}

static inline void
test_sandbox_remove(const gchar *path)
{
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	if (g_file_test(path, G_FILE_TEST_IS_DIR) &&
	    !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
	{
		dir = g_dir_open(path, 0, NULL);
		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *child = g_build_filename(path, name, NULL);

			test_sandbox_remove(child);
		}
	}
	(void)g_remove(path);
}

static inline void
test_sandbox_leave(void)
{
	test_sandbox_remove(test_sandbox.root);
	g_free(test_sandbox.root);
	g_free(test_sandbox.home);
	g_free(test_sandbox.bin);
}

/* A file under the sandbox's root, with its directories. */
static inline gchar *
test_sandbox_write(const gchar *relative, const gchar *text)
{
	gchar *path = g_build_filename(test_sandbox.root, relative, NULL);
	g_autofree gchar *directory = g_path_get_dirname(path);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(directory, 0700), ==, 0);
	g_file_set_contents(path, text, -1, &error);
	g_assert_no_error(error);

	return path;
}

static inline gchar *
test_sandbox_read(const gchar *relative)
{
	g_autofree gchar *path = g_build_filename(test_sandbox.root, relative, NULL);
	gchar *text = NULL;

	(void)g_file_get_contents(path, &text, NULL, NULL);

	return text;
}

/*
 * A program called @name on PATH: a sh script with the system's commands at
 * hand.  $S is the sandbox's root.  Every start is a line in <name>.log.
 */
static inline gchar *
test_sandbox_program(const gchar *name, const gchar *body)
{
	g_autofree gchar *relative = g_build_filename("bin", name, NULL);
	g_autofree gchar *script = g_strdup_printf(
		"#!/bin/sh\nPATH=/usr/bin:/bin\nS='%s'\n"
		"printf '%%s\\n' \"$*\" >> \"$S/%s.log\"\n%s\n",
		test_sandbox.root, name, body);
	gchar *path = test_sandbox_write(relative, script);

	g_assert_cmpint(g_chmod(path, 0700), ==, 0);

	return path;
}

static inline void
test_sandbox_forget(const gchar *relative)
{
	g_autofree gchar *path = g_build_filename(test_sandbox.root, relative, NULL);

	(void)g_remove(path);
}

/* ── Waiting for one asynchronous call ───────────────────────────── */

typedef struct
{
	GAsyncResult *result;
	GObject      *source;
	guint         beats;
} TestWait;

static inline void
test_wait_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	TestWait *wait = user_data;

	wait->source = source;
	wait->result = g_object_ref(result);
}

static inline gboolean
test_wait_beat(gpointer user_data)
{
	((TestWait *)user_data)->beats++;
	return G_SOURCE_CONTINUE;
}

/* Runs the default context until it is done, counting a 10 ms heartbeat. */
static inline GAsyncResult *
test_wait_for(TestWait *wait)
{
	gint64 limit = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	guint heart = g_timeout_add(10, test_wait_beat, wait);

	while (wait->result == NULL)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, limit);
		g_main_context_iteration(NULL, TRUE);
	}
	g_source_remove(heart);

	return wait->result;
}

static inline void
test_wait_clear(TestWait *wait)
{
	g_clear_object(&wait->result);
	wait->source = NULL;
	wait->beats = 0;
}
