/*
 * tui-drive.h - ai-tui on a private tmux server, driven by keys
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every test binary has a tmux server of its own (its name has the process
 * id in it), a sandbox (tui-sandbox.h) and a scripted program in place of
 * the wrapped CLI.  What is asserted is the screen a person would see.
 *
 * A failed wait prints the screen, and TUI_SHOTS=DIR in the environment
 * keeps what drive_shot() took.
 */

#pragma once

#include "ai-glib.h"
#include <glib/gstdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "tui-sandbox.h"

#define DRIVE_WAIT_US (15 * G_USEC_PER_SEC)

static gchar *drive_socket;
static gchar *drive_binary;      /* ai-tui */
static gchar *drive_ai;          /* ai */
static gchar *drive_fixtures;    /* tests/fixtures */
static gchar *drive_dir;         /* this test's directory: the project */
static gchar *drive_stub;        /* the scripted provider */

/* An answer, and a little of everything: prose, a table, code, a link. */
#define DRIVE_RICH \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":" \
	"\"The parser is in `src/parse.c`. Two things are wrong:\\n\\n1. **lookahead** is read twice\\n2. the error path leaks\\n\\n" \
	"| file | lines |\\n|------|------|\\n| parse.c | 420 |\\n| lex.c | 99 |\\n\\n```c\\nint main(void)\\n{\\n\\treturn 0;\\n}\\n```\\n" \
	"See [the docs](https://example.org/docs).\"}}}\n" \
	"{\"type\":\"result\",\"result\":\"x\",\"sessionId\":\"sess-1\",\"usage\":{\"input_tokens\":1200,\"output_tokens\":300}}\n"

static inline gchar *
drive_tmux(const gchar *first, ...)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autofree gchar *out = NULL;
	const gchar *word;
	va_list args;

	g_ptr_array_add(argv, (gpointer)"tmux");
	g_ptr_array_add(argv, (gpointer)"-L");
	g_ptr_array_add(argv, drive_socket);
	g_ptr_array_add(argv, (gpointer)"-f");
	g_ptr_array_add(argv, (gpointer)"/dev/null");
	va_start(args, first);
	for (word = first; word != NULL; word = va_arg(args, const gchar *))
		g_ptr_array_add(argv, (gpointer)word);
	va_end(args);
	g_ptr_array_add(argv, NULL);
	if (!g_spawn_sync(NULL, (gchar **)argv->pdata, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
	                  NULL, NULL, &out, NULL, NULL, NULL))
		return NULL;
	return g_steal_pointer(&out);
}

static inline void
drive_write(const gchar *name, const gchar *text, gint mode)
{
	g_autofree gchar *path = g_path_is_absolute(name) ? g_strdup(name) : g_build_filename(drive_dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
	g_file_set_contents(path, text, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(path, (mode_t)mode), ==, 0);
}

static inline gchar *
drive_read(const gchar *name)
{
	g_autofree gchar *path = g_path_is_absolute(name) ? g_strdup(name) : g_build_filename(drive_dir, name, NULL);
	gchar *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);
	return text;
}

static inline gchar *
drive_sh(const gchar *format, ...)
{
	g_autofree gchar *line = NULL;
	gchar *out = NULL;
	gint status = 0;
	const gchar *argv[] = { "bash", "-c", NULL, NULL };
	g_autoptr(GError) error = NULL;
	va_list args;

	va_start(args, format);
	line = g_strdup_vprintf(format, args);
	va_end(args);
	argv[2] = line;
	g_spawn_sync(drive_dir, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, &out, NULL, &status, &error);
	g_assert_no_error(error);
	if (status != 0)
		g_test_message("%s: status %d", line, status);
	return out;
}

/* What the provider answers from the next turn on: NDJSON of grok's. */
static inline void
drive_reply(const gchar *ndjson)
{
	g_autofree gchar *path = g_strconcat(drive_stub, ".reply", NULL);

	drive_write(path, ndjson, 0600);
}

static inline void
drive_says(const gchar *words)
{
	g_autofree gchar *escaped = g_strescape(words, "\x80\x81\x82\x83\x84\x85\x86\x87\x88\x89\x8a\x8b\x8c\x8d\x8e\x8f"
		"\x90\x91\x92\x93\x94\x95\x96\x97\x98\x99\x9a\x9b\x9c\x9d\x9e\x9f\xa0\xa1\xa2\xa3\xa4\xa5\xa6\xa7\xa8\xa9\xaa\xab\xac\xad\xae\xaf"
		"\xb0\xb1\xb2\xb3\xb4\xb5\xb6\xb7\xb8\xb9\xba\xbb\xbc\xbd\xbe\xbf\xc0\xc1\xc2\xc3\xc4\xc5\xc6\xc7\xc8\xc9\xca\xcb\xcc\xcd\xce\xcf"
		"\xd0\xd1\xd2\xd3\xd4\xd5\xd6\xd7\xd8\xd9\xda\xdb\xdc\xdd\xde\xdf\xe0\xe1\xe2\xe3\xe4\xe5\xe6\xe7\xe8\xe9\xea\xeb\xec\xed\xee\xef"
		"\xf0\xf1\xf2\xf3\xf4\xf5\xf6\xf7\xf8\xf9\xfa\xfb\xfc\xfd\xfe\xff");
	g_autofree gchar *line = g_strdup_printf("{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"%s\"}}}\n{\"type\":\"result\",\"result\":\"x\",\"sessionId\":\"sess-1\","
		"\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}\n", escaped);

	drive_reply(line);
}

/* The next turns take as long as the file "hold" is there. */
static inline void
drive_hold(gboolean on)
{
	g_autofree gchar *path = g_strconcat(drive_stub, ".hold", NULL);

	if (on)
		drive_write(path, "", 0600);
	else
		g_unlink(path);
}

/* A directory for the test that begins, and a provider that answers "ok". */
static inline void
drive_begin(void)
{
	static guint count;
	g_autofree gchar *name = g_strdup_printf("t%u", ++count);
	g_autofree gchar *home = g_build_filename(tui_sandbox_root, name, NULL);
	g_autofree gchar *script = NULL;
	guint i;
	static const gchar * const NAMES[][2] = {
		{ "HOME", "home" }, { "XDG_STATE_HOME", "state" }, { "XDG_CONFIG_HOME", "config" },
		{ "XDG_DATA_HOME", "data" }, { "XDG_CACHE_HOME", "cache" }
	};

	g_free(drive_tmux("kill-server", NULL));
	g_free(drive_dir);
	g_free(drive_stub);
	for (i = 0; i < G_N_ELEMENTS(NAMES); i++)
	{
		g_autofree gchar *path = g_build_filename(home, NAMES[i][1], NULL);

		g_assert_cmpint(g_mkdir_with_parents(path, 0700), ==, 0);
		g_setenv(NAMES[i][0], path, TRUE);
	}
	drive_dir = g_build_filename(home, "project", NULL);
	g_assert_cmpint(g_mkdir_with_parents(drive_dir, 0700), ==, 0);
	drive_stub = g_build_filename(home, "grok", NULL);
	script = g_strdup_printf("#!/bin/bash\n"
		"s='%s'\n"
		"[[ $1 == agent ]] && exit 1\n"
		"printf '%%s\\n' \"$@\" '--' >> \"$s.args\"\n"
		"cat >> \"$s.in\"; printf '\\n==\\n' >> \"$s.in\"\n"
		"[[ -f $s.before ]] && . \"$s.before\"\n"
		"for ((i = 0; i < 1500; i++)); do [[ -f $s.hold ]] || break; sleep 0.02; done\n"
		"cat \"$s.reply\"\n", drive_stub);
	drive_write(drive_stub, script, 0700);
	drive_says("very well");
	g_setenv("GROK_PATH", drive_stub, TRUE);
	g_setenv("GIT_CONFIG_GLOBAL", "/dev/null", TRUE);
	g_setenv("GIT_CONFIG_NOSYSTEM", "1", TRUE);
}

/* config.yaml of the test that runs, for programs started from now on. */
static inline void
drive_config(const gchar *yaml)
{
	g_autofree gchar *folder = g_build_filename(g_getenv("XDG_CONFIG_HOME"), "ai-glib", NULL);
	g_autofree gchar *path = g_build_filename(folder, "config.yaml", NULL);

	g_assert_cmpint(g_mkdir_with_parents(folder, 0700), ==, 0);
	drive_write(path, yaml, 0600);
}

/* A git repository with one commit. */
static inline void
drive_git(void)
{
	g_free(drive_sh("git init -q -b main . && echo one > a.txt && git add a.txt && "
		"git -c user.name=t -c user.email=t@example.invalid commit -q -m first"));
}

static inline void
drive_end(void)
{
	g_free(drive_tmux("kill-server", NULL));
}

static inline gchar *
drive_screen(const gchar *name)
{
	return drive_tmux("capture-pane", "-p", "-t", name, NULL);
}

static inline gboolean
drive_wait_(const gchar *name, const gchar *text, gboolean there, gint line)
{
	gint64 deadline = g_get_monotonic_time() + DRIVE_WAIT_US;
	g_autofree gchar *screen = NULL;

	do
	{
		g_free(screen);
		screen = drive_screen(name);
		if (screen != NULL && (strstr(screen, text) != NULL) == there)
			return TRUE;
		g_usleep(20000);
	} while (g_get_monotonic_time() < deadline);
	g_test_message("line %d: %s \"%s\" on %s:\n%s", line, there ? "missing" : "still there", text, name,
		screen != NULL ? screen : "(no screen)");
	{
		g_autofree gchar *errors = g_strdup_printf("%s.%s.err", drive_stub, name);
		g_autofree gchar *said = NULL;

		g_file_get_contents(errors, &said, NULL, NULL);
		if (said != NULL && *said != '\0')
			g_test_message("stderr: %s", said);
	}
	return FALSE;
}

#define drive_see(name, text) g_assert_true(drive_wait_((name), (text), TRUE, __LINE__))
#define drive_gone(name, text) g_assert_true(drive_wait_((name), (text), FALSE, __LINE__))

/* A file, or a line in one, appears. */
static inline gboolean
drive_file_has_(const gchar *name, const gchar *text, gint line)
{
	gint64 deadline = g_get_monotonic_time() + DRIVE_WAIT_US;

	do
	{
		g_autofree gchar *all = drive_read(name);

		if (all != NULL && strstr(all, text) != NULL)
			return TRUE;
		g_usleep(20000);
	} while (g_get_monotonic_time() < deadline);
	g_test_message("line %d: no \"%s\" in %s", line, text, name);
	return FALSE;
}

#define drive_file_has(name, text) g_assert_true(drive_file_has_((name), (text), __LINE__))

static inline void
drive_start_sized(const gchar *name, guint columns, guint rows, const gchar *arguments)
{
	g_autofree gchar *x = g_strdup_printf("%u", columns);
	g_autofree gchar *y = g_strdup_printf("%u", rows);
	g_autofree gchar *errors = g_strdup_printf("%s.%s.err", drive_stub, name);
	g_autofree gchar *command = g_strdup_printf("env TERM=${DRIVE_TERM:-xterm-256color} LC_ALL=C.UTF-8 EDITOR=${VISUAL:-true} '%s' -p grok-build --no-setup "
		"--no-animation %s 2>'%s'; echo \"LEFT $?\"; exec sleep 600", drive_binary, arguments != NULL ? arguments : "", errors);

	g_free(drive_tmux("new-session", "-d", "-s", name, "-x", x, "-y", y, "-c", drive_dir, "bash", "--norc", "-c", command, NULL));
	/* So that what ai-tui copies can be read back. */
	g_free(drive_tmux("set-option", "-s", "set-clipboard", "on", NULL));
	if (!drive_wait_(name, "╭", TRUE, __LINE__))
	{
		g_autofree gchar *said = drive_read(errors);

		g_error("ai-tui did not start: %s", said);
	}
}

static inline void
drive_start(const gchar *name, const gchar *arguments)
{
	drive_start_sized(name, 130, 36, arguments);
}

/* tmux key names, one after another, as a person would: not faster than
 * the program can tell Escape from Alt. */
static inline void
drive_keys(const gchar *name, const gchar *keys)
{
	g_auto(GStrv) each = g_strsplit(keys, " ", -1);
	guint i;

	for (i = 0; each[i] != NULL; i++)
	{
		if (each[i][0] == '\0')
			continue;
		g_free(drive_tmux("send-keys", "-t", name, each[i], NULL));
		g_usleep(g_str_equal(each[i], "Escape") ? 120000 : 15000);
	}
}

static inline void
drive_type(const gchar *name, const gchar *text)
{
	g_free(drive_tmux("send-keys", "-t", name, "-l", "--", text, NULL));
}

/* Writes @text and sends it. */
static inline void
drive_send(const gchar *name, const gchar *text)
{
	drive_type(name, text);
	g_usleep(30000);
	drive_keys(name, "Enter");
}

/* M-x @action, with what it asks left to the caller. */
static inline void
drive_run(const gchar *name, const gchar *action)
{
	drive_keys(name, "C-p");
	drive_see(name, "Run:");
	drive_type(name, action);
	drive_see(name, action);
	g_usleep(50000);
	drive_keys(name, "Enter");
}

/* A press and release of the left button at column @x, row @y, from 1. */
static inline void
drive_click(const gchar *name, gint x, gint y)
{
	g_autofree gchar *bytes = g_strdup_printf("\033[<0;%d;%dM\033[<0;%d;%dm", x, y, x, y);

	drive_type(name, bytes);
}

/* Where @text is on the screen, from 1; the row is 0 when it is not. */
static inline void
drive_find(const gchar *name, const gchar *text, gint *x, gint *y)
{
	g_autofree gchar *screen = drive_screen(name);
	g_auto(GStrv) lines = g_strsplit(screen != NULL ? screen : "", "\n", -1);
	guint i;

	*x = *y = 0;
	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *at = strstr(lines[i], text);

		if (at == NULL)
			continue;
		*y = (gint)i + 1;
		*x = (gint)g_utf8_strlen(lines[i], at - lines[i]) + 1;
		return;
	}
	g_test_message("\"%s\" is not on:\n%s", text, screen);
}

static inline void
drive_shot(const gchar *name, const gchar *file)
{
	const gchar *where = g_getenv("TUI_SHOTS");
	g_autofree gchar *screen = drive_screen(name);
	g_autofree gchar *path = NULL;

	g_test_message("%s:\n%s", file, screen);
	if (where == NULL)
		return;
	path = g_strdup_printf("%s/%s.txt", where, file);
	g_file_set_contents(path, screen, -1, NULL);
}

/* Leaves, and says what was written to stderr meanwhile: nothing. */
static inline void
drive_quit(const gchar *name)
{
	g_autofree gchar *errors = g_strdup_printf("%s.%s.err", drive_stub, name);
	g_autofree gchar *said = NULL;

	drive_keys(name, "C-c C-c");
	drive_see(name, "LEFT 0");
	said = drive_read(errors);
	g_assert_cmpstr(said, ==, "");
	g_free(drive_tmux("kill-session", "-t", name, NULL));
}

static inline gboolean
drive_init(int *argc, char ***argv)
{
	g_autofree gchar *exe = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *tests = g_path_get_dirname(exe);
	g_autofree gchar *build = g_path_get_dirname(tests);
	g_autofree gchar *top = g_path_get_dirname(build);
	g_autofree gchar *root = g_path_get_dirname(top);
	g_autofree gchar *tmux = g_find_program_in_path("tmux");

	tui_sandbox_enter();
	g_setenv("AI_GLIB_SOURCE_DIR", "/nonexistent/ai-glib-test-checkout", TRUE);
	g_unsetenv("TYPESAFE_API_KEY");
	g_unsetenv("LAYA_BASE_URL");
	g_unsetenv("OLLAMA_HOST");
	g_test_init(argc, argv, NULL);
	drive_socket = g_strdup_printf("ai-tui-test-%d", (gint)getpid());
	drive_binary = g_build_filename(build, "bin", "ai-tui", NULL);
	drive_ai = g_build_filename(build, "bin", "ai", NULL);
	drive_fixtures = g_build_filename(root, "tests", "fixtures", NULL);
	return tmux != NULL && g_file_test(drive_binary, G_FILE_TEST_IS_EXECUTABLE);
}

static inline gint
drive_finish(void)
{
	gint result = g_test_run();

	g_free(drive_tmux("kill-server", NULL));
	g_clear_pointer(&drive_dir, g_free);
	g_clear_pointer(&drive_stub, g_free);
	g_free(drive_socket);
	g_free(drive_binary);
	g_free(drive_ai);
	g_free(drive_fixtures);
	return result;
}
