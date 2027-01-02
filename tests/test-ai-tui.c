/*
 * test-ai-tui.c - The ai-tui binary, driven without a terminal
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A TUI is awkward to test, which is why --dump exists: one turn, no
 * terminal, transcript printed. That makes the whole path -- argv, provider
 * construction, the NDJSON parser, the event stream, the folding, and the
 * summariser -- testable end to end against a stub `grok`, with no network
 * and no tty.
 *
 * The test that matters most here is the one asserting a grouped summary
 * line appears in that output. Everything below it is unit-tested in
 * isolation elsewhere; this is the proof the pieces are wired together.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <unistd.h>
#include "ai-glib.h"
#include <stdlib.h>
#include "tui-sandbox.h"

/* ----------------------------------------------------------------
 * Harness
 * ---------------------------------------------------------------- */

typedef struct
{
	gchar *stdout_data;
	gchar *stderr_data;
	gint   status;
} Run;

static gchar *tui_binary = NULL;
static gchar *tmux_socket = NULL;

#define NATIVE_TOOL_SESSION "native-tools"

static void
run_free(Run *run)
{
	g_free(run->stdout_data);
	g_free(run->stderr_data);
	g_free(run);
}

/* Spawn ai-tui with @argv (after the binary), optionally with extra env. */
static Run *
run_tui(const gchar * const *args, const gchar *env_key, const gchar *env_value)
{
	Run *run = g_new0(Run, 1);
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) envp = NULL;
	gsize i;

	g_ptr_array_add(argv, g_strdup(tui_binary));

	for (i = 0; args[i] != NULL; i++)
	{
		g_ptr_array_add(argv, g_strdup(args[i]));
	}

	g_ptr_array_add(argv, NULL);

	envp = g_get_environ();

	if (env_key != NULL)
	{
		envp = g_environ_setenv(envp, env_key, env_value, TRUE);
	}

	/*
	 * No API keys, ever: a test that reached the network would be slow,
	 * flaky, and would spend somebody's money.
	 */
	envp = g_environ_unsetenv(envp, "ANTHROPIC_API_KEY");
	envp = g_environ_unsetenv(envp, "OPENAI_API_KEY");

	g_spawn_sync(NULL, (gchar **)argv->pdata, envp,
	             G_SPAWN_DEFAULT, NULL, NULL,
	             &run->stdout_data, &run->stderr_data, &run->status, &error);

	g_assert_no_error(error);

	return run;
}

/*
 * Spawn ai-tui inside a sandbox.
 *
 * @dir becomes both the working directory and HOME, so the harness layer
 * sees only files this test wrote. Without that, the suite would read the
 * developer's own ~/.claude -- sixteen command files on this machine --
 * and a listing test would pass or fail depending on whose laptop it ran
 * on.
 */
static Run *
run_tui_in(const gchar *dir, const gchar * const *args)
{
	Run *run = g_new0(Run, 1);
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) envp = NULL;
	g_autofree gchar *config = g_build_filename(dir, ".config", NULL);
	g_autofree gchar *state = g_build_filename(dir, ".local", "state", NULL);
	gsize i;

	g_ptr_array_add(argv, g_strdup(tui_binary));

	for (i = 0; args[i] != NULL; i++)
	{
		g_ptr_array_add(argv, g_strdup(args[i]));
	}

	g_ptr_array_add(argv, NULL);

	envp = g_get_environ();
	envp = g_environ_setenv(envp, "HOME", dir, TRUE);
	envp = g_environ_setenv(envp, "XDG_CONFIG_HOME", config, TRUE);
	envp = g_environ_setenv(envp, "XDG_STATE_HOME", state, TRUE);
	envp = g_environ_unsetenv(envp, "ANTHROPIC_API_KEY");
	envp = g_environ_unsetenv(envp, "OPENAI_API_KEY");

	g_spawn_sync(dir, (gchar **)argv->pdata, envp,
	             G_SPAWN_DEFAULT, NULL, NULL,
	             &run->stdout_data, &run->stderr_data, &run->status, &error);

	g_assert_no_error(error);

	return run;
}

/*
 * Spawn ai-tui with @stdin_text on its stdin.
 *
 * g_spawn_sync attaches stdin to /dev/null, which is how the no-tty
 * tests work; this is the pipe-a-prompt path, matching `ai`.
 */
static Run *
run_tui_feed(const gchar * const *args, const gchar *stdin_text,
             const gchar *env_key, const gchar *env_value)
{
	Run *run = g_new0(Run, 1);
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	gsize i;

	g_ptr_array_add(argv, tui_binary);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	if (env_key != NULL)
		g_subprocess_launcher_setenv(launcher, env_key, env_value, TRUE);
	g_subprocess_launcher_unsetenv(launcher, "ANTHROPIC_API_KEY");
	g_subprocess_launcher_unsetenv(launcher, "OPENAI_API_KEY");

	proc = g_subprocess_launcher_spawnv(
		launcher, (const gchar * const *)argv->pdata, &error);
	g_assert_no_error(error);

	g_subprocess_communicate_utf8(proc, stdin_text, NULL,
	                              &run->stdout_data, &run->stderr_data,
	                              &error);
	g_assert_no_error(error);
	run->status = g_subprocess_get_exit_status(proc);
	return run;
}

/* Write @contents to @relative under @dir, creating directories. */
static void
sandbox_write(const gchar *dir, const gchar *relative, const gchar *contents)
{
	g_autofree gchar *path = g_build_filename(dir, relative, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
	g_file_set_contents(path, contents, -1, &error);
	g_assert_no_error(error);
}

static gchar *
sandbox_new(void)
{
	g_autoptr(GError) error = NULL;
	gchar            *dir = g_dir_make_tmp("ai-glib-tui-box-XXXXXX", &error);

	g_assert_no_error(error);

	return dir;
}

static void
sandbox_free(gchar *dir)
{
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", dir);

	g_assert_cmpint(system(cmd), ==, 0);
	g_free(dir);
}

/* A stub `grok` that replays a canned NDJSON session. */
typedef struct
{
	gchar *dir;
	gchar *stub;
} Stub;

#define STUB_TEMPLATE                                      \
	"#!/bin/sh\n"                                      \
	"cat > \"%s/stdin.log\"\n"                         \
	"cat \"%s/stdout\"\n"

static Stub *
stub_new(const gchar *ndjson)
{
	Stub *stub = g_new0(Stub, 1);
	g_autofree gchar *script = NULL;
	g_autofree gchar *out_path = NULL;
	g_autoptr(GError) error = NULL;

	stub->dir = g_dir_make_tmp("ai-glib-tui-XXXXXX", &error);
	g_assert_no_error(error);

	stub->stub = g_build_filename(stub->dir, "grok", NULL);
	script = g_strdup_printf(STUB_TEMPLATE, stub->dir, stub->dir);

	g_file_set_contents(stub->stub, script, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(stub->stub, 0700), ==, 0);

	out_path = g_build_filename(stub->dir, "stdout", NULL);
	g_file_set_contents(out_path, ndjson, -1, &error);
	g_assert_no_error(error);

	return stub;
}

/* ----------------------------------------------------------------
 * Driving the real terminal
 * ----------------------------------------------------------------
 *
 * --dump covers everything that happens after a line is submitted, and
 * nothing about how a line is typed. Since Enter stopped meaning "send",
 * that gap is exactly where a regression would live: a build where ^D
 * quit instead of sending, or where Escape got eaten by the Alt-Enter
 * peek, would pass every test above.
 *
 * So these run ai-tui under tmux, which gives it a real pty and real
 * ncurses, send keys at it, and read the screen back. Skipped when tmux
 * is not installed rather than failed --- it is a test dependency, not a
 * library one.
 */

static gboolean
tmux_available(void)
{
	g_autofree gchar *path = g_find_program_in_path("tmux");

	return path != NULL;
}

/* Run a tmux subcommand, returning its stdout. */
static gchar *
tmux_run(const gchar * const *args)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError)    error = NULL;
	gchar               *out = NULL;
	gsize                i;

	g_ptr_array_add(argv, g_strdup("tmux"));
	g_ptr_array_add(argv, g_strdup("-L"));
	g_ptr_array_add(argv, g_strdup(tmux_socket));
	g_ptr_array_add(argv, g_strdup("-f"));
	g_ptr_array_add(argv, g_strdup("/dev/null"));

	for (i = 0; args[i] != NULL; i++)
	{
		g_ptr_array_add(argv, g_strdup(args[i]));
	}

	g_ptr_array_add(argv, NULL);

	g_spawn_sync(NULL, (gchar **)argv->pdata, NULL,
	             G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
	             NULL, NULL, &out, NULL, NULL, &error);
	g_assert_no_error(error);

	return out;
}

static void
tmux_kill(const gchar *session)
{
	const gchar *args[] = { "kill-session", "-t", session, NULL };
	g_autofree gchar *out = tmux_run(args);
}

static void
tmux_send(const gchar *session, const gchar *keys)
{
	const gchar *args[] = { "send-keys", "-t", session, keys, NULL };
	g_autofree gchar *out = tmux_run(args);
}

/* Mouse packets include spaces and CSI; named-key parsing would eat them. */
static void
tmux_send_literal(const gchar *session, const gchar *keys)
{
	const gchar *args[] = { "send-keys", "-l", "-t", session, keys, NULL };
	g_autofree gchar *out = tmux_run(args);
}

static guint
count_needle(const gchar *haystack, const gchar *needle)
{
	guint n = 0;
	const gchar *p = haystack;

	if (haystack == NULL || needle == NULL || needle[0] == '\0')
		return 0;
	while ((p = strstr(p, needle)) != NULL)
	{
		n++;
		p += strlen(needle);
	}
	return n;
}

/* 1-based pane cell of @needle, matching SGR mouse coordinates. */
static gboolean
pane_locate(const gchar *pane, const gchar *needle, gint *row, gint *col)
{
	const gchar *line = pane;
	gint r = 1;

	if (pane == NULL || needle == NULL)
		return FALSE;
	while (*line != '\0')
	{
		const gchar *nl = strchr(line, '\n');
		gsize n = nl != NULL ? (gsize)(nl - line) : strlen(line);
		const gchar *found = g_strstr_len(line, (gssize)n, needle);

		if (found != NULL)
		{
			*row = r;
			*col = (gint)g_utf8_strlen(line, found - line) + 1;
			return TRUE;
		}
		if (nl == NULL)
			break;
		line = nl + 1;
		r++;
	}
	return FALSE;
}

static gchar *
mouse_packet(gboolean sgr, const gchar *kind, gint col, gint row)
{
	gint button;

	if (sgr)
	{
		if (g_str_equal(kind, "press"))
			return g_strdup_printf("\033[<0;%d;%dM", col, row);
		if (g_str_equal(kind, "drag"))
			return g_strdup_printf("\033[<32;%d;%dM", col, row);
		return g_strdup_printf("\033[<0;%d;%dm", col, row);
	}
	button = g_str_equal(kind, "release") ? 3 :
		(g_str_equal(kind, "drag") ? 32 : 0);
	{
		gchar *out = g_malloc(7);

		out[0] = '\033';
		out[1] = '[';
		out[2] = 'M';
		out[3] = (gchar)(32 + button);
		out[4] = (gchar)(32 + col);
		out[5] = (gchar)(32 + row);
		out[6] = '\0';
		return out;
	}
}

static gchar *
tmux_capture(const gchar *session)
{
	const gchar *args[] = { "capture-pane", "-t", session, "-p", NULL };

	return tmux_run(args);
}

/*
 * Is the session still there?
 *
 * tmux ends a session when the command in it exits, so this is how
 * "ai-tui quit" is observed --- and, more to the point, how "ai-tui did
 * not quit" is.
 */
static gboolean
tmux_alive(const gchar *session)
{
	const gchar *args[] = { "list-sessions", "-F", "#{session_name}", NULL };
	g_autofree gchar *out = tmux_run(args);
	g_auto(GStrv)     names = NULL;
	gsize             i;

	if (out == NULL)
	{
		return FALSE;
	}

	names = g_strsplit(out, "\n", -1);

	for (i = 0; names[i] != NULL; i++)
	{
		if (g_strcmp0(names[i], session) == 0)
		{
			return TRUE;
		}
	}

	return FALSE;
}

static gboolean
tmux_wait_for_exit(const gchar *session)
{
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline)
	{
		if (!tmux_alive(session))
		{
			return TRUE;
		}

		g_usleep(100 * 1000);
	}

	return FALSE;
}

/*
 * Wait for @needle to appear on the pane.
 *
 * Polling rather than sleeping: a fixed sleep is either too short on a
 * loaded machine or wasted time on an idle one, and the failure mode of
 * "too short" is a flaky test that blames the wrong thing.
 */
static gboolean
tmux_wait_for(const gchar *session, const gchar *needle)
{
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline)
	{
		g_autofree gchar *pane = tmux_capture(session);

		if (pane != NULL && strstr(pane, needle) != NULL)
		{
			return TRUE;
		}

		g_usleep(100 * 1000);
	}

	{
		g_autofree gchar *pane = tmux_capture(session);

		g_test_message("no \"%s\" on:\n%s", needle, pane != NULL ? pane : "(no screen)");
	}
	return FALSE;
}

/* Resizes and theme changes are observed on the real rendered screen. */
static void
tmux_resize(const gchar *width, const gchar *height)
{
	const gchar *args[] = { "resize-window", "-x", width, "-y", height, NULL };
	g_autofree gchar *out = tmux_run(args);
}

/*
 * Start ai-tui in a detached tmux session against a stub `grok`.
 *
 * VISUAL is cleared because it beats EDITOR, and a developer with one
 * set would otherwise have their real editor opened by the ^G test ---
 * which is exactly what happened the first time this was tried by hand.
 */
static void
tmux_start_tui_with_options(const gchar *session, const gchar *stub_dir,
                           const gchar *editor, const gchar *environment,
                           const gchar *options)
{
	g_autofree gchar *grok = g_build_filename(stub_dir, "grok", NULL);
	g_autofree gchar *command = NULL;
	const gchar      *args[] = {
		"new-session", "-d", "-s", session, "-x", "100", "-y", "24",
		"-c", stub_dir, "/bin/bash", "--noprofile", "--norc", "-c", NULL, NULL
	};
	g_autofree gchar *out = NULL;
	g_autofree gchar *libdir = g_path_get_dirname(tui_binary);
	g_autofree gchar *libs = g_path_get_dirname(libdir);

	tmux_kill(session);

	command = g_strdup_printf(
		"exec env -u VISUAL -u NO_COLOR -u AI_TUI_THEME -u AI_LOOP_DISABLE TERM=xterm-256color LC_ALL=C.UTF-8 LD_LIBRARY_PATH='%s' GROK_PATH='%s' HOME='%s' "
		"XDG_CONFIG_HOME='%s/.config' XDG_STATE_HOME='%s/.local/state' EDITOR='%s' %s '%s' -p grok-build %s",
		libs, grok, stub_dir, stub_dir, stub_dir,
		editor != NULL ? editor : "true", environment != NULL ? environment : "",
		tui_binary, options != NULL ? options : "");

	args[14] = command;
	out = tmux_run(args);

	/*
	 * The composer frame is the first thing drawn, so its arrival is the
	 * signal that ncurses is up and reading keys.
	 *
	 * The frame and not its title: the title says whose move it is, and
	 * a positional prompt can send, finish and hand the turn back before
	 * this ever looks --- which made waiting for "COMPOSE" a race that
	 * the fast stub won.
	 */
	g_assert_true(tmux_wait_for(session, "╭"));
}

static void
tmux_start_tui(const gchar *session, const gchar *stub_dir, const gchar *editor)
{
	tmux_start_tui_with_options(session, stub_dir, editor, NULL, NULL);
}

/*
 * Same as tmux_start_tui(), but the prompt arrives on stdin.
 *
 * That is the /dev/tty reopen path: the pane is a terminal on stdout,
 * the pipe is drained, fd 0 becomes the pane.
 */
static void
tmux_start_tui_piped(const gchar *session, const gchar *stub_dir,
                     const gchar *stdin_text)
{
	g_autofree gchar *grok = g_build_filename(stub_dir, "grok", NULL);
	g_autofree gchar *quoted = g_shell_quote(stdin_text);
	g_autofree gchar *command = NULL;
	const gchar      *args[] = {
		"new-session", "-d", "-s", session, "-x", "100", "-y", "24",
		"-c", stub_dir, "/bin/bash", "--noprofile", "--norc", "-c", NULL, NULL
	};
	g_autofree gchar *out = NULL;
	g_autofree gchar *libdir = g_path_get_dirname(tui_binary);
	g_autofree gchar *libs = g_path_get_dirname(libdir);

	tmux_kill(session);

	command = g_strdup_printf(
		"printf '%%s\\n' %s | exec env -u VISUAL -u NO_COLOR -u AI_TUI_THEME "
		"TERM=xterm-256color LC_ALL=C.UTF-8 LD_LIBRARY_PATH='%s' GROK_PATH='%s' "
		"HOME='%s' XDG_CONFIG_HOME='%s/.config' XDG_STATE_HOME='%s/.local/state' "
		"EDITOR=true '%s' -p grok-build",
		quoted, libs, grok, stub_dir, stub_dir, stub_dir, tui_binary);

	args[14] = command;
	out = tmux_run(args);

	/* The frame, not its title --- see tmux_start_tui_with_options(). */
	g_assert_true(tmux_wait_for(session, "╭"));
}

/* Write an executable stand-in for $EDITOR into @dir. */
static gchar *
editor_stub(const gchar *dir, const gchar *name, const gchar *body)
{
	gchar            *path = g_build_filename(dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents(path, body, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);

	return path;
}

static void
stub_free(Stub *stub)
{
	const gchar *names[] = { "grok", "stdout", "stdin.log", NULL };
	gsize i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(stub->dir, names[i], NULL);
		g_remove(path);
	}

	g_rmdir(stub->dir);
	g_free(stub->dir);
	g_free(stub->stub);
	g_free(stub);
}

/* ----------------------------------------------------------------
 * Tests
 * ---------------------------------------------------------------- */

static void
test_version(void)
{
	const gchar *args[] = { "--version", NULL };
	Run *run = run_tui(args, NULL, NULL);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(g_str_has_prefix(run->stdout_data, "ai-tui "));

	run_free(run);
}

static void
test_license(void)
{
	const gchar *args[] = { "--license", NULL };
	Run *run = run_tui(args, NULL, NULL);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(strstr(run->stdout_data, "AGPL-3.0") != NULL);

	run_free(run);
}

static void
test_help(void)
{
	const gchar *args[] = { "--help", NULL };
	Run *run = run_tui(args, NULL, NULL);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(strstr(run->stdout_data, "--dump") != NULL);
	g_assert_true(strstr(run->stdout_data, "--provider") != NULL);
	g_assert_true(strstr(run->stdout_data, "[PROMPT]") != NULL);

	run_free(run);
}

static void
test_unknown_provider_is_an_error(void)
{
	/*
	 * ai_provider_type_from_string() answers CLAUDE for anything it does
	 * not know, so an unknown name would silently become Claude. A caller
	 * who asked for something else deserves to be told.
	 */
	const gchar *args[] = { "-p", "definitely-not-a-provider", "--dry-run", NULL };
	Run *run = run_tui(args, NULL, NULL);

	g_assert_cmpint(run->status, !=, 0);
	g_assert_true(strstr(run->stderr_data, "unknown provider") != NULL);

	run_free(run);
}

static void
test_dry_run_cli_provider(void)
{
	const gchar *args[] = { "-p", "grok-build", "--dry-run", NULL };
	Stub *stub = stub_new("");
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_cmpint(run->status, ==, 0);

	/* The command grok would actually be given. */
	g_assert_true(strstr(run->stdout_data, "--prompt-file /dev/stdin") != NULL);
	g_assert_true(strstr(run->stdout_data, stub->stub) != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_plan_startup(void)
{
	const gchar *args[] = { "-p", "grok-build", "--plan", "--skip-permissions", "--dry-run", NULL };
	Stub *stub = stub_new("");
	Run *run = run_tui(args, "GROK_PATH", stub->stub);
	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "--permission-mode plan"));
	g_assert_null(strstr(run->stdout_data, "bypassPermissions"));
	run_free(run);
	stub_free(stub);
}

static void
test_dry_run_http_provider_says_so(void)
{
	const gchar *args[] = { "-p", "claude", "--dry-run", NULL };
	Run *run = run_tui(args, NULL, NULL);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(strstr(run->stdout_data, "HTTP provider") != NULL);

	run_free(run);
}

static void
test_dry_run_honours_model(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "-m", "grok-4.5", "--dry-run", NULL
	};
	Stub *stub = stub_new("");
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_true(strstr(run->stdout_data, "grok-4.5") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_dry_run_honours_set(void)
{
	/* --set reaches any provider property, with no flag of its own. */
	const gchar *args[] = {
		"-p", "grok-build", "--set", "sandbox=true", "--dry-run", NULL
	};
	Stub *stub = stub_new("");
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(strstr(run->stdout_data, "--sandbox") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_unknown_set_property_is_an_error(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--set", "no-such-knob=1", "--dry-run", NULL
	};
	Stub *stub = stub_new("");
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_cmpint(run->status, !=, 0);
	g_assert_true(strstr(run->stderr_data, "no property") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_unparseable_set_value_is_an_error(void)
{
	/* A value that does not parse must not become a silent zero. */
	const gchar *args[] = {
		"-p", "grok-build", "--set", "max-turns=lots", "--dry-run", NULL
	};
	Stub *stub = stub_new("");
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_cmpint(run->status, !=, 0);
	g_assert_true(strstr(run->stderr_data, "cannot parse") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_dump_prints_the_transcript(void)
{
	const gchar *ndjson =
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"Hello from the model.\"}}}\n"
		"{\"type\":\"result\",\"result\":\"Hello from the model.\","
		"\"session_id\":\"s1\"}\n";
	const gchar *args[] = { "-p", "grok-build", "--dump", "say hello", NULL };
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_cmpint(run->status, ==, 0);

	/* The user turn and the reply, in order. */
	g_assert_true(strstr(run->stdout_data, "> say hello") != NULL);
	g_assert_true(strstr(run->stdout_data, "Hello from the model.") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_dump_shows_the_grouped_tool_summary(void)
{
	/*
	 * The end-to-end proof, and the reason this file exists.
	 *
	 * A real grok NDJSON session goes in; the summariser's grouped line
	 * comes out. Everything between -- the parser, the event stream, the
	 * folding rules, the tool-style table, the diff derivation -- has to be
	 * right for this to pass, and none of it is stubbed.
	 */
	const gchar *ndjson =
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"Now the codec registry.\"}}}\n"
		"{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\","
		"\"id\":\"t1\",\"name\":\"Write\",\"input\":{\"file_path\":\"a.c\","
		"\"content\":\"x\\ny\\nz\"}}]}}\n"
		"{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\","
		"\"id\":\"t2\",\"name\":\"Write\",\"input\":{\"file_path\":\"b.c\","
		"\"content\":\"p\\nq\"}}]}}\n"
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"Cleaning up.\"}}}\n"
		"{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\","
		"\"id\":\"t3\",\"name\":\"Bash\",\"input\":{\"command\":\"make\"}}]}}\n"
		"{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\","
		"\"id\":\"t4\",\"name\":\"Bash\",\"input\":{\"command\":\"ls\"}}]}}\n"
		"{\"type\":\"result\",\"result\":\"Done.\",\"session_id\":\"s1\","
		"\"usage\":{\"input_tokens\":100,\"output_tokens\":20},"
		"\"total_cost_usd\":0.01}\n";
	const gchar *args[] = { "-p", "grok-build", "--dump", "build it", NULL };
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui(args, "GROK_PATH", stub->stub);
	const gchar *first_group;
	const gchar *second_group;

	g_assert_cmpint(run->status, ==, 0);

	/* Two writes collapsed into one line, with their combined diff. */
	first_group = strstr(run->stdout_data, "Created 2 files  +5-0");
	g_assert_nonnull(first_group);

	/* Two commands, grouped separately because prose came between. */
	second_group = strstr(run->stdout_data, "Ran 2 commands");
	g_assert_nonnull(second_group);

	/* The narration between them, in the right order. */
	g_assert_true(strstr(run->stdout_data, "Now the codec registry.") <
	              first_group);
	g_assert_true(first_group < strstr(run->stdout_data, "Cleaning up."));
	g_assert_true(strstr(run->stdout_data, "Cleaning up.") < second_group);

	/* And the turn's cost, which grok is one of the few to report. */
	g_assert_true(strstr(run->stdout_data, "100 in / 20 out") != NULL);
	g_assert_true(strstr(run->stdout_data, "$0.0100") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_dump_shows_grok_native_tool_summary(void)
{
	/*
	 * Real grok emits read_file / search_replace / run_terminal_command,
	 * not Write / Bash. The dump path has to summarise those the same way
	 * Codex file_change / command_execution already do.
	 */
	const gchar *ndjson =
		"{\"type\":\"assistant\",\"message\":{\"content\":["
		"{\"type\":\"tool_use\",\"id\":\"r1\",\"name\":\"read_file\","
		"\"input\":{\"target_file\":\"src/a.c\"}}]}}\n"
		"{\"type\":\"assistant\",\"message\":{\"content\":["
		"{\"type\":\"tool_use\",\"id\":\"e1\",\"name\":\"search_replace\","
		"\"input\":{\"file_path\":\"src/b.c\",\"old_string\":\"one\\ntwo\","
		"\"new_string\":\"one\\ntwo\\nthree\"}}]}}\n"
		"{\"type\":\"user\",\"message\":{\"content\":["
		"{\"type\":\"tool_result\",\"tool_use_id\":\"e1\",\"content\":\"ok\"}]}}\n"
		"{\"type\":\"assistant\",\"message\":{\"content\":["
		"{\"type\":\"tool_use\",\"id\":\"c1\",\"name\":\"run_terminal_command\","
		"\"input\":{\"command\":\"make -j8\"}}]}}\n"
		"{\"type\":\"user\",\"message\":{\"content\":["
		"{\"type\":\"tool_result\",\"tool_use_id\":\"c1\",\"content\":\"built\"}]}}\n"
		"{\"type\":\"result\",\"result\":\"Done.\",\"session_id\":\"s1\"}\n";
	const gchar *args[] = { "-p", "grok-build", "--dump", "build it", NULL };
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data,
	                        "Read a.c, edited b.c, ran make -j8  +3-2"));
	g_assert_null(strstr(run->stdout_data, "Used 3 tools"));
	g_assert_null(strstr(run->stdout_data, "Used 1 tool"));

	run_free(run);
	stub_free(stub);
}

/* Exercise native tools through the binary, without relying on MCP tool
 * callbacks. The Codex fixture deliberately has no start event. */
#define NATIVE_CLAUDE_REPLY \
	"{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"native-1\",\"name\":\"Write\",\"input\":{\"file_path\":\"native-file.c\",\"content\":\"hello\"}}]}}\n" \
	"{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"native-1\",\"content\":\"written\"}]}}\n" \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"Native complete\"}}}\n" \
	"{\"type\":\"result\",\"result\":\"Native complete\",\"session_id\":\"native-session\"}\n"

typedef struct
{
	const gchar *provider;
	const gchar *reply;
	const gchar *summary;
} NativeToolCase;

static const NativeToolCase NATIVE_TOOL_CASES[] = {
	{ "codex-cli",
	  "{\"type\":\"turn.started\"}\n"
	  "{\"type\":\"item.completed\",\"item\":{\"id\":\"item_0\",\"type\":\"file_change\",\"status\":\"completed\",\"changes\":[{\"path\":\"native-file.c\",\"kind\":\"update\",\"diff\":\"@@ -1 +1 @@\\n-old\\n+hello\"}]}}\n"
	  "{\"type\":\"item.completed\",\"item\":{\"id\":\"item_1\",\"type\":\"agent_message\",\"text\":\"Native complete\"}}\n"
	  "{\"type\":\"turn.completed\",\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}\n",
	  "Changed 1 file" },
	{ "claude-code", NATIVE_CLAUDE_REPLY, "Created native-file.c" },
	{ "grok-build", NATIVE_CLAUDE_REPLY, "Created native-file.c" },
	{ "antigravity",
	  "{\"event\":\"step_update\",\"step_update\":{\"step_index\":1,\"step_type\":\"tool\",\"state\":\"DONE\",\"tool_name\":\"write\",\"tool_info\":{\"parameters\":{\"path\":\"native-file.c\",\"content\":\"hello\"},\"output\":\"written\"}}}\n"
	  "{\"event\":\"step_update\",\"step_update\":{\"step_type\":\"text\",\"text_delta\":\"Native complete\"}}\n"
	  "{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"Native complete\"}}\n",
	  "Created native-file.c" },
	{ "opencode",
	  "{\"type\":\"tool_use\",\"part\":{\"id\":\"native-1\",\"tool\":\"write\",\"state\":{\"status\":\"completed\",\"input\":{\"filePath\":\"native-file.c\",\"content\":\"hello\"},\"output\":\"written\"}}}\n"
	  "{\"type\":\"text\",\"part\":{\"text\":\"Native complete\"}}\n",
	  "Created native-file.c" },
	{ "cursor",
	  "{\"type\":\"tool_call\",\"subtype\":\"started\",\"call_id\":\"native-1\",\"tool_call\":{\"writeToolCall\":{\"args\":{\"path\":\"native-file.c\",\"content\":\"hello\"}}}}\n"
	  "{\"type\":\"tool_call\",\"subtype\":\"completed\",\"call_id\":\"native-1\",\"tool_call\":{\"writeToolCall\":{\"result\":{\"success\":{\"content\":\"written\"}}}}}\n"
	  "{\"type\":\"assistant\",\"timestamp_ms\":1,\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Native complete\"}]}}\n"
	  "{\"type\":\"result\",\"result\":\"Native complete\"}\n",
	  "Created native-file.c" }
};

/* Both MCP modes must preserve native activity across repeated CLI
 * invocations and /reset. Run under a real terminal as well as --dump. */
static void
test_native_tool_activity(gconstpointer data)
{
	const NativeToolCase *test_case = data;
	Stub *stub = stub_new(test_case->reply);
	g_autofree gchar *property = g_strconcat("executable-path=", stub->stub, NULL);
	gboolean external_only = g_str_equal(test_case->provider, "antigravity") ||
		g_str_equal(test_case->provider, "cursor");
	guint mode;

	for (mode = 0; mode < 2; mode++)
	{
		const gchar *args[] = { "-p", test_case->provider, "--set", property,
			"--dump", "native probe", NULL, NULL, NULL, NULL };
		g_autofree gchar *options = NULL;
		Run *run;
		guint turn;

		if (mode != 0)
		{
			args[6] = "--mcp-tools";
			args[7] = "todo_read";
			/* These providers support external host control, not injection. */
			if (external_only) args[8] = "--mcp-no-inject";
		}
		if (g_str_equal(test_case->provider, "claude-code"))
		{
			g_autofree gchar *script = g_strdup_printf(STUB_TEMPLATE, stub->dir, stub->dir);

			g_assert_true(g_file_set_contents(stub->stub, script, -1, NULL));
			g_assert_cmpint(g_chmod(stub->stub, 0700), ==, 0);
		}
		run = run_tui_in(stub->dir, args);
		g_test_message("%s MCP=%u: %s", test_case->provider, mode, run->stderr_data);
		g_assert_cmpint(run->status, ==, 0);
		g_assert_nonnull(strstr(run->stdout_data, test_case->summary));
		g_assert_nonnull(strstr(run->stdout_data, "Native complete"));
		run_free(run);

		if (!tmux_available()) continue;
		/* The fixture reads all of its input and then answers; codex's
		 * server and claude's open input are in test-tui-sessions.c. */
		options = g_strdup_printf("--no-animation -p %s --set '%s' %s %s %s",
			test_case->provider, property,
			g_str_equal(test_case->provider, "codex-cli") ? "--set transport=exec --set keep-process=false"
				: "", mode != 0 ? "--mcp-tools todo_read" : "",
			mode != 0 && external_only ? "--mcp-no-inject" : "");
		if (g_str_equal(test_case->provider, "claude-code"))
		{
			/* With somebody to ask, claude's input stays open: one line is
			 * the prompt, and waiting for the end would be for ever. */
			g_autofree gchar *script = g_strdup_printf("#!/bin/sh\nread -r line\ncat '%s/stdout'\n", stub->dir);

			g_assert_true(g_file_set_contents(stub->stub, script, -1, NULL));
			g_assert_cmpint(g_chmod(stub->stub, 0700), ==, 0);
		}
		tmux_start_tui_with_options(NATIVE_TOOL_SESSION, stub->dir, NULL, NULL, options);
		tmux_resize("140", "55");
		for (turn = 0; turn < 3; turn++)
		{
			g_autofree gchar *pane = NULL;
			g_auto(GStrv) summaries = NULL;
			g_auto(GStrv) answers = NULL;
			guint expected = turn == 1 ? 2 : 1;
			gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

			if (turn == 2)
			{
				tmux_send(NATIVE_TOOL_SESSION, "/reset");
				tmux_send(NATIVE_TOOL_SESSION, "Escape");
				g_usleep(150000);
				tmux_send(NATIVE_TOOL_SESSION, "Enter");
				g_assert_true(tmux_wait_for(NATIVE_TOOL_SESSION, "MAKE SOMETHING WORTH SHIPPING."));
			}
			tmux_send(NATIVE_TOOL_SESSION, "native probe");
			tmux_send(NATIVE_TOOL_SESSION, "Enter");
			/* Wait for this turn's final answer, not the preceding one. */
			do
			{
				g_clear_pointer(&pane, g_free);
				g_clear_pointer(&answers, g_strfreev);
				pane = tmux_capture(NATIVE_TOOL_SESSION);
				g_clear_pointer(&summaries, g_strfreev);
				answers = g_strsplit(pane, "Native complete", -1);
				/* A capture can fall in the middle of a frame. */
				summaries = g_strsplit(pane, test_case->summary, -1);
				if (g_strv_length(answers) == expected + 1 && g_strv_length(summaries) == expected + 1) break;
				g_usleep(50 * 1000);
			} while (g_get_monotonic_time() < deadline);
			if (g_strv_length(summaries) != expected + 1 || g_strv_length(answers) != expected + 1)
				g_test_message("turn %u:\n%s", turn, pane);
			g_assert_cmpuint(g_strv_length(answers), ==, expected + 1);
			g_assert_cmpuint(g_strv_length(summaries), ==, expected + 1);
		}
		tmux_kill(NATIVE_TOOL_SESSION);
	}
	stub_free(stub);
}

static void
test_dump_reaches_the_child(void)
{
	/* The prompt is piped, so a run against an empty stdin would "succeed". */
	const gchar *ndjson = "{\"type\":\"result\",\"result\":\"ok\"}\n";
	const gchar *args[] = { "-p", "grok-build", "--dump", "the prompt", NULL };
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui(args, "GROK_PATH", stub->stub);
	g_autofree gchar *path = g_build_filename(stub->dir, "stdin.log", NULL);
	g_autofree gchar *seen = NULL;

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(g_file_get_contents(path, &seen, NULL, NULL));
	g_assert_true(strstr(seen, "the prompt") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_positional_prompt_without_a_tty_runs_one_shot(void)
{
	const gchar *ndjson = "{\"type\":\"result\",\"result\":\"ok\"}\n";
	const gchar *args[] = { "-p", "grok-build", "the prompt", NULL };
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui(args, "GROK_PATH", stub->stub);
	g_autofree gchar *path = g_build_filename(stub->dir, "stdin.log", NULL);
	g_autofree gchar *seen = NULL;

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(g_file_get_contents(path, &seen, NULL, NULL));
	g_assert_true(strstr(seen, "the prompt") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_prompt_from_stdin_runs_one_shot(void)
{
	const gchar *ndjson =
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"piped\"}}}\n"
		"{\"type\":\"result\",\"result\":\"piped\",\"session_id\":\"s1\"}\n";
	const gchar *args[] = { "-p", "grok-build", NULL };
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui_feed(args, "hello from stdin\n",
	                       "GROK_PATH", stub->stub);
	g_autofree gchar *path = g_build_filename(stub->dir, "stdin.log", NULL);
	g_autofree gchar *seen = NULL;

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(strstr(run->stdout_data, "> hello from stdin") != NULL);
	g_assert_true(strstr(run->stdout_data, "piped") != NULL);
	g_assert_true(g_file_get_contents(path, &seen, NULL, NULL));
	g_assert_true(strstr(seen, "hello from stdin") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_positional_prompt_wins_over_stdin(void)
{
	const gchar *ndjson = "{\"type\":\"result\",\"result\":\"ok\"}\n";
	const gchar *args[] = { "-p", "grok-build", "from argv", NULL };
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui_feed(args, "from stdin\n", "GROK_PATH", stub->stub);
	g_autofree gchar *path = g_build_filename(stub->dir, "stdin.log", NULL);
	g_autofree gchar *seen = NULL;

	g_assert_cmpint(run->status, ==, 0);
	g_assert_true(g_file_get_contents(path, &seen, NULL, NULL));
	g_assert_true(strstr(seen, "from argv") != NULL);
	g_assert_null(strstr(seen, "from stdin"));

	run_free(run);
	stub_free(stub);
}

static void
test_dump_width_wraps(void)
{
	const gchar *ndjson =
		"{\"type\":\"result\",\"result\":\"one two three four five six seven\"}\n";
	const gchar *args[] = {
		"-p", "grok-build", "--width", "12", "--dump", "wrap it", NULL
	};
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui(args, "GROK_PATH", stub->stub);
	g_auto(GStrv) lines = NULL;
	gsize i;

	g_assert_cmpint(run->status, ==, 0);

	lines = g_strsplit(run->stdout_data, "\n", -1);

	for (i = 0; lines[i] != NULL; i++)
	{
		g_assert_cmpuint(g_utf8_strlen(lines[i], -1), <=, 12);
	}

	run_free(run);
	stub_free(stub);
}

static void
test_dump_reports_a_failing_provider(void)
{
	/*
	 * grok prints this on stdout and exits 0, so the transcript is the only
	 * place a user would ever see it.
	 */
	const gchar *ndjson =
		"{\"type\":\"error\",\"message\":\"unknown reasoning effort\"}\n";
	const gchar *args[] = { "-p", "grok-build", "--dump", "go", NULL };
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_true(strstr(run->stdout_data, "unknown reasoning effort") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_interactive_without_a_tty_errors_cleanly(void)
{
	/*
	 * g_spawn_sync gives the child a pipe, not a terminal. Starting
	 * ncurses on that would leave the caller's terminal in an odd state
	 * for no benefit, so it refuses and says what to use instead.
	 */
	const gchar *args[] = { "-p", "grok-build", NULL };
	Stub *stub = stub_new("");
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	g_assert_cmpint(run->status, !=, 0);
	g_assert_true(strstr(run->stderr_data, "not a terminal") != NULL);
	g_assert_true(strstr(run->stderr_data, "--dump") != NULL);

	run_free(run);
	stub_free(stub);
}

static void
test_local_tools_declined_for_cli_provider(void)
{
	const gchar *ndjson = "{\"type\":\"result\",\"result\":\"ok\"}\n";
	const gchar *args[] = {
		"-p", "grok-build", "--local-tools", "--dump", "go", NULL
	};
	Stub *stub = stub_new(ndjson);
	Run *run = run_tui(args, "GROK_PATH", stub->stub);

	/* Said out loud rather than silently ignored. */
	g_assert_true(strstr(run->stderr_data, "runs its own tools") != NULL);

	run_free(run);
	stub_free(stub);
}

/* Locate the built binary relative to argv[0], as test-ai-cli.c does. */
static gchar *
find_tui_binary(const gchar *argv0)
{
	g_autofree gchar *dir = g_path_get_dirname(argv0);
	g_autofree gchar *candidate =
		g_build_filename(dir, "..", "bin", "ai-tui", NULL);

	if (g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE))
	{
		return g_steal_pointer(&candidate);
	}

	return NULL;
}

/* ----------------------------------------------------------------
 * The harness layer, through the binary
 * ---------------------------------------------------------------- */

static void
test_help_lists_commands_from_disk(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--dump", "/help", "-p", "grok-build", NULL };
	Run *run;

	sandbox_write(box, ".claude/commands/deploy.md",
	              "---\ndescription: Ship it\nargument-hint: <env>\n---\n"
	              "Deploy.\n");

	run = run_tui_in(box, args);

	g_assert_cmpint(run->status, ==, 0);

	/* The file, with its hint, its description and where it came from. */
	g_assert_nonnull(strstr(run->stdout_data, "/deploy <env>"));
	g_assert_nonnull(strstr(run->stdout_data, "Ship it"));
	g_assert_nonnull(strstr(run->stdout_data, "[claude]"));

	/* And the built-ins, which exist before any file is read. */
	g_assert_nonnull(strstr(run->stdout_data, "/quit"));
	g_assert_nonnull(strstr(run->stdout_data, "/exit"));
	g_assert_nonnull(strstr(run->stdout_data, "/clear"));
	g_assert_nonnull(strstr(run->stdout_data, "/reset"));
	g_assert_nonnull(strstr(run->stdout_data, "/effort"));

	/* /loop and /goal come with worked examples, from the library. */
	g_assert_nonnull(strstr(run->stdout_data, "Loops and goals"));
	g_assert_nonnull(strstr(run->stdout_data, "/loop 5m check the deploy"));
	g_assert_nonnull(strstr(run->stdout_data, "/goal the tests pass --turns 10"));

	run_free(run);
	sandbox_free(box);
}

static void
test_commands_listing_names_the_search_paths(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--dump", "/commands", "-p", "grok-build", NULL };
	Run *run = run_tui_in(box, args);

	/*
	 * An empty listing is exactly when somebody asks "why isn't my file
	 * showing up", so the answer has to be on screen rather than in the
	 * documentation.
	 */
	g_assert_nonnull(strstr(run->stdout_data, "none found"));
	g_assert_nonnull(strstr(run->stdout_data, ".claude/commands"));
	g_assert_nonnull(strstr(run->stdout_data, ".opencode/command"));

	run_free(run);
	sandbox_free(box);
}

static void
test_expand_shows_a_resolved_command(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--dump", "/expand /greet Zach", "-p",
	                        "grok-build", NULL };
	Run *run;

	sandbox_write(box, ".claude/commands/greet.md",
	              "---\nname: greet\n---\nGreet $1 warmly.\n");

	run = run_tui_in(box, args);

	/* Resolution and substitution, end to end through the binary, with
	 * nothing sent anywhere. */
	g_assert_nonnull(strstr(run->stdout_data, "Greet Zach warmly."));

	run_free(run);
	sandbox_free(box);
}

/* Exercise discovery and expansion through the noninteractive TUI entry point. */
static void
test_expand_preserves_skill_request(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--dump", "/expand /procedure fix the parser and add tests",
	                        "-p", "grok-build", NULL };
	Run *run;

	sandbox_write(box, ".agents/skills/procedure/SKILL.md",
	              "---\nname: procedure\n---\nFollow this procedure carefully.\n");
	run = run_tui_in(box, args);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "Follow this procedure carefully."));
	g_assert_nonnull(strstr(run->stdout_data, "Apply the skill instructions above to this user request:"));
	g_assert_nonnull(strstr(run->stdout_data, "fix the parser and add tests"));

	run_free(run);
	sandbox_free(box);
}

static void
test_provider_command_shows_and_switches(void)
{
	gchar *box = sandbox_new();
	const gchar *show[] = {
		"--dump", "/provider", "-p", "grok-build", NULL
	};
	const gchar *change[] = {
		"--dump", "/provider cursor", "-p", "grok-build", NULL
	};
	Run *run;

	run = run_tui_in(box, show);
	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "Provider: Grok Build"));
	g_assert_nonnull(strstr(run->stdout_data, "Available providers:"));
	g_assert_nonnull(strstr(run->stdout_data, "openai-compatible"));
	g_assert_nonnull(strstr(run->stdout_data, "/provider NAME"));
	run_free(run);

	run = run_tui_in(box, change);
	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data,
	                        "Provider switched to Cursor"));
	g_assert_nonnull(strstr(run->stdout_data, "Context preserved"));
	run_free(run);

	sandbox_free(box);
}

static void
test_provider_command_failure_keeps_current(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = {
		"--dump", "/provider not-real", "-p", "grok-build", NULL
	};
	Run *run = run_tui_in(box, args);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "Provider unchanged"));
	g_assert_nonnull(strstr(run->stdout_data, "unknown provider"));

	run_free(run);
	sandbox_free(box);
}

/*
 * Switching provider mid-session must say when the wrapped program's own
 * history came along.  That import lands in the system prompt, which the
 * transcript never shows, so without the line it is invisible --- and it
 * is the whole difference between the new provider knowing what the last
 * one did and guessing.
 *
 * HOME is the sandbox, so the transcript below is the only one the
 * harvest can find.
 */
static void
test_provider_switch_reports_carried_history(void)
{
	gchar *box = sandbox_new();
	g_autofree gchar *encoded = g_strdup(box);
	g_autofree gchar *projects = NULL;
	g_autofree gchar *transcript = NULL;
	const gchar *args[] = {
		"--dump", "/provider claude", "-p", "claude-code", NULL
	};
	Run *run;
	gsize i;

	/* claude replaces every separator, dot and underscore with a dash. */
	for (i = 0; encoded[i] != '\0'; i++)
	{
		if (encoded[i] == '/' || encoded[i] == '.' || encoded[i] == '_')
		{
			encoded[i] = '-';
		}
	}

	projects = g_build_filename(box, ".claude", "projects", encoded, NULL);
	g_assert_cmpint(g_mkdir_with_parents(projects, 0700), ==, 0);

	transcript = g_build_filename(projects, "s.jsonl", NULL);
	g_assert_true(g_file_set_contents(transcript,
		"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":"
		"[{\"type\":\"text\",\"text\":\"remember amber\"}]}}\n"
		"{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\","
		"\"content\":[{\"type\":\"tool_use\",\"id\":\"c1\","
		"\"name\":\"read_file\",\"input\":{\"path\":\"p.c\"}}]}}\n",
		-1, NULL));

	run = run_tui_in(box, args);

	g_assert_nonnull(strstr(run->stdout_data, "Provider switched to"));
	g_assert_nonnull(strstr(run->stdout_data, "Carried"));
	g_assert_nonnull(strstr(run->stdout_data, "tool calls"));

	run_free(run);
	sandbox_free(box);
}

/* With nothing on disk, the switch still succeeds and says nothing about
 * carrying anything.  A first turn that has not run is ordinary. */
static void
test_provider_switch_without_history_is_quiet(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = {
		"--dump", "/provider claude", "-p", "claude-code", NULL
	};
	Run *run = run_tui_in(box, args);

	g_assert_nonnull(strstr(run->stdout_data, "Provider switched to"));
	g_assert_null(strstr(run->stdout_data, "Carried"));

	run_free(run);
	sandbox_free(box);
}

/* /context with nothing carried says so rather than printing an empty
 * report. */
static void
test_context_command_reports_nothing(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--dump", "/context", "-p", "grok-build", NULL };
	Run *run = run_tui_in(box, args);

	g_assert_nonnull(strstr(run->stdout_data, "No context carried"));

	run_free(run);
	sandbox_free(box);
}

/* And rejects an argument it does not understand, rather than silently
 * treating it as `clear`. */
static void
test_context_command_rejects_an_argument(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = {
		"--dump", "/context wipe", "-p", "grok-build", NULL
	};
	Run *run = run_tui_in(box, args);

	g_assert_nonnull(strstr(run->stdout_data, "takes no argument"));

	run_free(run);
	sandbox_free(box);
}

/*
 * `clear` with nothing carried says so rather than reporting a drop that
 * did not happen.  The post-harvest clear is covered end-to-end at the
 * library level in tests/test-native-context.c, where a switch can
 * actually be made first --- --dump runs one line.
 */
static void
test_context_command_clear_when_empty(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = {
		"--dump", "/context clear", "-p", "grok-build", NULL
	};
	Run *run = run_tui_in(box, args);

	g_assert_nonnull(strstr(run->stdout_data, "No carried context to drop"));

	run_free(run);
	sandbox_free(box);
}

/* /model with no argument reports; with one it says what changed, since
 * a bad id is only rejected on the next turn and the report is what makes
 * that explicable. */
static void
test_model_command_reports(void)
{
	gchar *box = sandbox_new();
	const gchar *show[] = { "--dump", "/model", "-p", "grok-build", NULL };
	const gchar *change[] = {
		"--dump", "/model grok-4-6", "-p", "grok-build", "-m", "grok-4-1",
		NULL
	};
	Run *run = run_tui_in(box, show);

	g_assert_nonnull(strstr(run->stdout_data, "Model:"));
	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "Available models for Grok Build:"));
	g_assert_nonnull(strstr(run->stdout_data, "grok-4.7"));
	g_assert_nonnull(strstr(run->stdout_data, "grok-4.7-build-fast"));
	g_assert_nonnull(strstr(run->stdout_data, "grok-4.6"));
	g_assert_nonnull(strstr(run->stdout_data, "/model MODEL_ID"));
	run_free(run);

	run = run_tui_in(box, change);
	g_assert_nonnull(strstr(run->stdout_data, "Model switched from"));
	g_assert_nonnull(strstr(run->stdout_data, "grok-4-6"));
	g_assert_nonnull(strstr(run->stdout_data, "Context preserved"));

	run_free(run);
	sandbox_free(box);
}

/* Setting the model to what it already is is not a "switch". */
static void
test_model_command_no_op(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = {
		"--dump", "/model grok-4-1", "-p", "grok-build", "-m", "grok-4-1",
		NULL
	};
	Run *run = run_tui_in(box, args);

	g_assert_null(strstr(run->stdout_data, "Model switched"));
	g_assert_nonnull(strstr(run->stdout_data, "Model: grok-4-1"));

	run_free(run);
	sandbox_free(box);
}

/* /effort with no argument reports; with one it says what changed, since
 * a level the provider will reject is only detected on the next turn. */
static void
test_effort_command_reports(void)
{
	gchar *box = sandbox_new();
	const gchar *show[] = { "--dump", "/effort", "-p", "grok-build", NULL };
	const gchar *change[] = {
		"--dump", "/effort high", "-p", "grok-build", "--effort", "low",
		NULL
	};
	Run *run = run_tui_in(box, show);

	g_assert_nonnull(strstr(run->stdout_data, "Effort:"));
	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "Available levels:"));
	g_assert_nonnull(strstr(run->stdout_data, "medium"));
	g_assert_nonnull(strstr(run->stdout_data, "xhigh"));
	g_assert_nonnull(strstr(run->stdout_data, "/effort LEVEL"));
	run_free(run);

	run = run_tui_in(box, change);
	g_assert_nonnull(strstr(run->stdout_data, "Effort switched from"));
	g_assert_nonnull(strstr(run->stdout_data, "low"));
	g_assert_nonnull(strstr(run->stdout_data, "high"));
	g_assert_nonnull(strstr(run->stdout_data, "Context preserved"));

	run_free(run);
	sandbox_free(box);
}

/* Setting the effort to what it already is is not a "switch". */
static void
test_effort_command_no_op(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = {
		"--dump", "/effort medium", "-p", "grok-build", NULL
	};
	Run *run = run_tui_in(box, args);

	g_assert_null(strstr(run->stdout_data, "Effort switched"));
	g_assert_nonnull(strstr(run->stdout_data, "Effort: medium"));

	run_free(run);
	sandbox_free(box);
}

/* HTTP providers have no effort-level property; say so rather than
 * pretending the next turn will honour it. */
static void
test_effort_command_http_unsupported(void)
{
	gchar *box = sandbox_new();
	const gchar *show[] = { "--dump", "/effort", "-p", "claude", NULL };
	const gchar *change[] = {
		"--dump", "/effort high", "-p", "claude", NULL
	};
	Run *run = run_tui_in(box, show);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "no effort-level"));
	run_free(run);

	run = run_tui_in(box, change);
	g_assert_nonnull(strstr(run->stdout_data, "Effort unchanged"));
	g_assert_nonnull(strstr(run->stdout_data, "no effort-level"));

	run_free(run);
	sandbox_free(box);
}

static void
test_expand_inlines_a_mention(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--dump", "/expand explain @hello.c", "-p",
	                        "grok-build", NULL };
	Run *run;

	sandbox_write(box, "hello.c", "int main(void) { return 0; }\n");

	run = run_tui_in(box, args);

	g_assert_nonnull(strstr(run->stdout_data, "Referenced files"));
	g_assert_nonnull(strstr(run->stdout_data, "int main(void)"));

	run_free(run);
	sandbox_free(box);
}

static void
test_expand_reports_an_unknown_command(void)
{
	gchar *box = sandbox_new();
	const gchar *http[] = { "--dump", "/expand /nosuchthing", "-p", "claude",
	                        NULL };
	const gchar *cli[] = { "--dump", "/expand /nosuchthing", "-p",
	                       "grok-build", NULL };
	Run *run;

	/* For an HTTP provider there is nothing downstream that could make
	 * sense of it, so it is an error and the message names near misses. */
	run = run_tui_in(box, http);
	g_assert_nonnull(strstr(run->stdout_data, "unknown command"));
	run_free(run);

	/*
	 * For a CLI provider the same line is not ours to refuse: /compact
	 * and its friends mean something to the wrapped tool. It passes
	 * through untouched.
	 */
	run = run_tui_in(box, cli);
	g_assert_null(strstr(run->stdout_data, "unknown command"));
	g_assert_nonnull(strstr(run->stdout_data, "/nosuchthing"));
	run_free(run);

	sandbox_free(box);
}

static void
test_unknown_builtin_free_line_reaches_the_child(void)
{
	gchar *box = sandbox_new();
	Stub  *stub = stub_new("{\"type\":\"result\",\"text\":\"ok\","
	                       "\"stopReason\":\"end_turn\"}\n");
	g_autofree gchar *stdin_path = NULL;
	g_autofree gchar *sent = NULL;
	const gchar *args[] = { "--dump", "explain @hello.c", "-p", "grok-build",
	                        NULL };
	g_autoptr(GPtrArray) argv = NULL;
	Run *run;
	g_auto(GStrv) envp = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *config = g_build_filename(box, ".config", NULL);
	g_autofree gchar *state = g_build_filename(box, ".local", "state", NULL);
	gsize i;

	sandbox_write(box, "hello.c", "SHOULD_NOT_BE_INLINED\n");

	/* Spawned by hand so the sandbox and GROK_PATH apply together. */
	run = g_new0(Run, 1);
	argv = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(argv, g_strdup(tui_binary));

	for (i = 0; args[i] != NULL; i++)
	{
		g_ptr_array_add(argv, g_strdup(args[i]));
	}

	g_ptr_array_add(argv, NULL);

	envp = g_get_environ();
	envp = g_environ_setenv(envp, "HOME", box, TRUE);
	envp = g_environ_setenv(envp, "XDG_CONFIG_HOME", config, TRUE);
	envp = g_environ_setenv(envp, "XDG_STATE_HOME", state, TRUE);
	envp = g_environ_setenv(envp, "GROK_PATH", stub->stub, TRUE);

	g_spawn_sync(box, (gchar **)argv->pdata, envp, G_SPAWN_DEFAULT, NULL,
	             NULL, &run->stdout_data, &run->stderr_data, &run->status,
	             &error);
	g_assert_no_error(error);

	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	g_file_get_contents(stdin_path, &sent, NULL, NULL);

	/*
	 * A CLI provider receives the line as typed. grok resolves @ itself,
	 * and inlining the file first would hand it the same content twice
	 * under two different names.
	 */
	g_assert_nonnull(sent);
	g_assert_nonnull(strstr(sent, "@hello.c"));
	g_assert_null(strstr(sent, "SHOULD_NOT_BE_INLINED"));

	run_free(run);
	stub_free(stub);
	sandbox_free(box);
}

static void
test_no_expand_leaves_a_command_alone(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--no-expand", "--dump", "/help", "-p",
	                        "claude", NULL };
	Run *run = run_tui_in(box, args);

	/*
	 * With --no-expand the line is a prompt, not a command, so /help is
	 * never listed -- it is sent, and fails for want of an API key. The
	 * point is that it did not become a listing.
	 */
	g_assert_null(strstr(run->stdout_data, "Empty the transcript"));

	run_free(run);
	sandbox_free(box);
}

/* ----------------------------------------------------------------
 * Keys, under a real terminal
 * ---------------------------------------------------------------- */

#define TUI_SESSION "ai-glib-tui-test"

/*
 * The reply the stub grok gives, so a send is visible on the pane.
 *
 * ai-tui streams by default, and grok's streaming format is
 * Anthropic-shaped rather than its own camelCase result envelope --- so
 * this is the delta shape, not `{"text": ...}`.
 */
#define STUB_REPLY \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\"," \
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"the reply\"}}}\n" \
	"{\"type\":\"result\",\"result\":\"the reply\",\"session_id\":\"s1\"}\n"

/* /model with no argument opens a picker. Arrows move, Enter switches,
 * Escape dismisses without changing the model. */
static void
test_model_picker_selects(void)
{
	Stub *stub;
	g_autofree gchar *pane = NULL;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL,
	                            "-m grok-4.6 --no-animation");
	tmux_send(TUI_SESSION, "/model");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "grok-4.7"));
	tmux_send(TUI_SESSION, "Escape");
	{
		gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

		while (g_get_monotonic_time() < deadline)
		{
			g_clear_pointer(&pane, g_free);
			pane = tmux_capture(TUI_SESSION);
			if (pane != NULL && strstr(pane, "grok-4.7") == NULL)
				break;
			g_usleep(100 * 1000);
		}
	}
	g_assert_nonnull(pane);
	g_assert_null(strstr(pane, "grok-4.7"));
	g_assert_null(strstr(pane, "Model switched"));
	tmux_send(TUI_SESSION, "/model");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "grok-4.7"));
	tmux_send(TUI_SESSION, "Up");
	tmux_send(TUI_SESSION, "Up");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Model switched from grok-4.6 to grok-4.7"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/**
 * test_switch_command_enter:
 * @data: the complete command to submit
 *
 * A fully typed command must run on the first Enter even while its exact
 * completion is visible. Dump mode and Escape-before-Enter miss this path.
 */
static void
test_switch_command_enter(gconstpointer data)
{
	const gchar *command = data;
	const gchar *notice;

	if (g_str_equal(command, "/model"))
		notice = "Model:";
	else if (g_str_equal(command, "/effort"))
		notice = "Effort:";
	else
		notice = "Provider:";
	Stub *stub;
	g_autofree gchar *stdin_path = NULL;
	/* /pro now also completes /project; use an unambiguous prefix. */
	g_autofree gchar *partial = g_strndup(command, g_str_equal(command, "/provider") ? 5 : 4);
	g_autofree gchar *pane = NULL;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	/* Partial input still completes without executing the command. */
	tmux_send(TUI_SESSION, partial);
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, command));
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, notice));
	tmux_send(TUI_SESSION, "C-u");
	/* Tab likewise leaves an exact command ready for editing. */
	tmux_send(TUI_SESSION, command);
	tmux_send(TUI_SESSION, "Tab");
	g_assert_true(tmux_wait_for(TUI_SESSION, command));
	g_clear_pointer(&pane, g_free);
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, notice));
	tmux_send(TUI_SESSION, "C-u");
	tmux_send(TUI_SESSION, command);
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, notice));
	g_assert_false(g_file_test(stdin_path, G_FILE_TEST_EXISTS));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/*
 * Accepting a directory keeps the file menu open on what is inside it.
 * A file closes it. A skill gets a trailing space so the next character
 * is an argument.
 */
static void
test_completion_keeps_walking(void)
{
	Stub *stub;
	g_autofree gchar *pane = NULL;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	{
		g_autofree gchar *inner = g_build_filename(stub->dir, "walk", "inner", NULL);
		g_autofree gchar *leaf = g_build_filename(inner, "leaf.txt", NULL);

		g_assert_cmpint(g_mkdir_with_parents(inner, 0700), ==, 0);
		g_assert_true(g_file_set_contents(leaf, "leaf", -1, NULL));
	}
	sandbox_write(stub->dir, ".agents/skills/walkskill/SKILL.md",
		"---\nname: walkskill\ndescription: walk the tree\n---\nbody\n");

	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	tmux_send(TUI_SESSION, "@walk");
	g_assert_true(tmux_wait_for(TUI_SESSION, "FILES"));
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "@walk/"));
	/* The menu shows the entry name; the slash is on the inserted text. */
	g_assert_true(tmux_wait_for(TUI_SESSION, "inner"));
	pane = tmux_capture(TUI_SESSION);
	g_assert_nonnull(strstr(pane, "FILES"));

	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "@walk/inner/"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "leaf.txt"));
	g_clear_pointer(&pane, g_free);
	pane = tmux_capture(TUI_SESSION);
	g_assert_nonnull(strstr(pane, "FILES"));

	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "@walk/inner/leaf.txt"));
	g_clear_pointer(&pane, g_free);
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "FILES"));
	/* The box pads with spaces; the input itself ends at the name. */
	g_assert_nonnull(strstr(pane, "@walk/inner/leaf.txt      "));

	tmux_send(TUI_SESSION, "C-u");
	tmux_send(TUI_SESSION, "/wal");
	g_assert_true(tmux_wait_for(TUI_SESSION, "COMMANDS"));
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "/walkskill "));
	g_clear_pointer(&pane, g_free);
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "COMMANDS"));
	g_assert_null(strstr(pane, "Would send:"));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/**
 * test_switch_context_delivery:
 * @data: whether to enable the MCP host during migration
 *
 * Drive a real CLI-to-CLI switch, then inspect the receiving child's argv
 * and stdin. A success notice alone does not prove either context delivery
 * or that /model changes the model used for the next request.
 */
static void
test_switch_context_delivery(gconstpointer data)
{
	Stub *stub;
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *native_path = NULL;
	g_autofree gchar *options = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *args_path = NULL;
	g_autofree gchar *stdin_path = NULL;
	g_autofree gchar *arguments = NULL;
	g_autofree gchar *sent = NULL;
	gsize i;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	args_path = g_build_filename(stub->dir, "args.log", NULL);
	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	script = g_strdup_printf("#!/bin/bash\nprintf '%%s\\n' \"$@\" > '%s'\n"
		/* claude's input stays open for steering: a line is the prompt. */
		"if [[ \" $* \" == *' --input-format '* ]]; then IFS= read -r line; printf '%%s\\n' \"$line\" > '%s'; else cat > '%s'; fi\n"
		"cat '%s/stdout'\n", args_path, stdin_path, stdin_path, stub->dir);
	g_assert_true(g_file_set_contents(stub->stub, script, -1, NULL));

	/* Only this sandbox's native Claude transcript can be harvested. */
	encoded = g_strdup(stub->dir);
	for (i = 0; encoded[i] != '\0'; i++)
		if (encoded[i] == '/' || encoded[i] == '.' || encoded[i] == '_')
			encoded[i] = '-';
	native_path = g_build_filename(".claude", "projects", encoded, "s1.jsonl", NULL);
	sandbox_write(stub->dir, native_path,
		"{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":["
		"{\"type\":\"tool_use\",\"id\":\"private-tool\",\"name\":\"read_file\","
		"\"input\":{\"path\":\"private-amber.c\"}}]}}\n"
		"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":["
		"{\"type\":\"tool_result\",\"tool_use_id\":\"private-tool\","
		"\"content\":\"native-tool-result-amber\"}]}}\n");
	options = g_strdup_printf("-p claude-code --set executable-path='%s' "
		"--system keep-system-amber --no-animation %s", stub->stub,
		GPOINTER_TO_INT(data) ? "--mcp-tools todo_read,todo_write" : "");
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL, options);
	tmux_send(TUI_SESSION, "remember-portable-amber");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Turn complete"));

	tmux_send(TUI_SESSION, "/provider grok-build");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Provider switched to Grok Build"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "Carried"));
	tmux_send(TUI_SESSION, "/model test-switch-model");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Model switched from"));

	/* A distinct reply synchronizes with the receiving child's completed turn. */
	sandbox_write(stub->dir, "stdout",
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"migration-complete-amber\"}}}\n"
		"{\"type\":\"result\",\"result\":\"migration-complete-amber\",\"session_id\":\"s2\"}\n");
	tmux_send(TUI_SESSION, "recall-amber-now");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "migration-complete-amber"));
	g_assert_true(g_file_get_contents(args_path, &arguments, NULL, NULL));
	g_assert_nonnull(strstr(arguments, "--model\ntest-switch-model\n"));
	g_assert_nonnull(strstr(arguments, "--system-prompt-override\n"));
	g_assert_nonnull(strstr(arguments, "keep-system-amber"));
	g_assert_nonnull(strstr(arguments, "private-amber.c"));
	g_assert_nonnull(strstr(arguments, "native-tool-result-amber"));
	g_assert_null(strstr(arguments, "--resume"));
	g_assert_null(strstr(arguments, "--continue\n"));
	g_assert_true(g_file_get_contents(stdin_path, &sent, NULL, NULL));
	g_assert_nonnull(strstr(sent, "remember-portable-amber"));
	g_assert_nonnull(strstr(sent, "the reply"));
	g_assert_nonnull(strstr(sent, "recall-amber-now"));
	g_assert_null(strstr(sent, "/provider"));
	g_assert_null(strstr(sent, "/model"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/* Reset must discard both native resume flags and all local prompt history. */
static void
test_reset_session(void)
{
	Stub *stub;
	g_autofree gchar *script = NULL;
	g_autofree gchar *args_path = NULL;
	g_autofree gchar *stdin_path = NULL;
	g_autofree gchar *arguments = NULL;
	g_autofree gchar *sent = NULL;
	g_autofree gchar *pane = NULL;
	guint i;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	args_path = g_build_filename(stub->dir, "args.log", NULL);
	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	script = g_strdup_printf("#!/bin/bash\nprintf '%%s\\n' \"$@\" > '%s'\n"
		"cat > '%s'\ncat '%s/stdout'\n", args_path, stdin_path, stub->dir);
	g_assert_true(g_file_set_contents(stub->stub, script, -1, NULL));
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL, "--no-animation --continue");
	tmux_send(TUI_SESSION, "remember-old-secret");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Turn complete"));

	/* /clear retains the CLI session, demonstrating the intended distinction. */
	tmux_send(TUI_SESSION, "/clear");
	tmux_send(TUI_SESSION, "Escape");
	/* Let the Escape/Alt-Enter discriminator settle before submission. */
	g_usleep(150000);
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "MAKE SOMETHING WORTH SHIPPING."));
	tmux_send(TUI_SESSION, "before-reset");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));
	g_assert_true(g_file_get_contents(args_path, &arguments, NULL, NULL));
	g_assert_nonnull(strstr(arguments, "--resume=s1\n"));

	/* Include a kill buffer and repeat the reset to catch stale ownership. */
	tmux_send(TUI_SESSION, "discarded-draft");
	tmux_send(TUI_SESSION, "C-u");
	for (i = 0; i < 2; i++)
	{
		tmux_send(TUI_SESSION, "/reset");
		tmux_send(TUI_SESSION, "Escape");
		g_usleep(150000);
		tmux_send(TUI_SESSION, "Enter");
		g_assert_true(tmux_wait_for(TUI_SESSION, "MAKE SOMETHING WORTH SHIPPING."));
	}
	tmux_send(TUI_SESSION, "Up");
	tmux_send(TUI_SESSION, "C-y");
	tmux_send(TUI_SESSION, "C-l");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Following latest output"));
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "remember-old-secret"));
	g_assert_null(strstr(pane, "before-reset"));
	g_assert_null(strstr(pane, "discarded-draft"));
	g_assert_null(strstr(pane, "/reset"));
	g_assert_null(strstr(pane, "YOUR TURN"));
	tmux_send(TUI_SESSION, "after-reset");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));
	g_clear_pointer(&arguments, g_free);
	g_assert_true(g_file_get_contents(args_path, &arguments, NULL, NULL));
	g_assert_null(strstr(arguments, "--resume"));
	g_assert_null(strstr(arguments, "--continue"));
	g_assert_true(g_file_get_contents(stdin_path, &sent, NULL, NULL));
	g_assert_nonnull(strstr(sent, "after-reset"));
	g_assert_null(strstr(sent, "remember-old-secret"));
	g_assert_null(strstr(sent, "before-reset"));
	tmux_kill(TUI_SESSION);
	g_assert_cmpint(g_unlink(args_path), ==, 0);
	stub_free(stub);
}

/* Noninteractive reset also resolves locally, without terminal state. */
static void
test_reset_dump(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--dump", "/reset", "-p", "grok-build", NULL };
	Run *run = run_tui_in(box, args);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_cmpstr(run->stdout_data, ==, "");
	g_assert_cmpstr(run->stderr_data, ==, "");
	run_free(run);
	sandbox_free(box);
}

/* /exit is a local built-in: --dump must leave without sending a turn. */
static void
test_exit_dump(void)
{
	gchar *box = sandbox_new();
	const gchar *args[] = { "--dump", "/exit", "-p", "grok-build", NULL };
	Run *run = run_tui_in(box, args);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_cmpstr(run->stdout_data, ==, "");
	g_assert_cmpstr(run->stderr_data, ==, "");
	run_free(run);
	sandbox_free(box);
}

static void
test_alt_enter_inserts_a_newline(void)
{
	g_autofree gchar  *pane = NULL;
	Stub              *stub;
	gchar             *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	tmux_start_tui(TUI_SESSION, stub->dir, NULL);

	tmux_send(TUI_SESSION, "alpha");
	tmux_send(TUI_SESSION, "M-Enter");
	tmux_send(TUI_SESSION, "beta");

	/*
	 * Both halves on screen at once is the whole claim: Alt-Enter did not
	 * send the first line away, it opened a second.
	 */
	g_assert_true(tmux_wait_for(TUI_SESSION, "beta"));

	pane = tmux_capture(TUI_SESSION);

	g_assert_nonnull(strstr(pane, "alpha"));
	g_assert_nonnull(strstr(pane, "beta"));

	/* And the second row carries the continuation marker, which only
	 * exists when the input grew past one row. */
	g_assert_nonnull(strstr(pane, "\342\224\202"));   /* │ */

	/* Nothing was sent: the stub's reply is nowhere. */
	g_assert_null(strstr(pane, "the reply"));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

/* Attach an actual tmux client on script's private PTY: injecting packets
 * into a pane alone would not prove tmux forwards its default wheel binding.
 * No developer server, configuration or physical terminal is involved. */
static void
test_tmux_forward_wheel(void)
{
	g_autofree gchar *script = g_find_program_in_path("script");
	g_autofree gchar *command = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *pane = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) client = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *enable[] = { "set-option", "-g", "mouse", "on", NULL };
	const gchar *detach[] = { "detach-client", "-s", TUI_SESSION, NULL };
	const gchar *flags[] = { "display-message", "-p", "-t", TUI_SESSION,
		"#{mouse_any_flag}", NULL };
	const gchar *attached[] = { "display-message", "-p", "-t", TUI_SESSION,
		"#{session_attached}", NULL };
	const gchar *wheel = "\033[<64;10;6M\033[<64;10;6M";
	gint64 deadline;

	if (script == NULL)
	{
		g_test_message("script unavailable; attached tmux forwarding check skipped");
		return;
	}
	out = tmux_run(flags);
	g_assert_cmpstr(out, ==, "1\n");
	g_clear_pointer(&out, g_free);
	out = tmux_run(enable);
	command = g_strdup_printf("tmux -L '%s' -f /dev/null attach-session -t %s",
		tmux_socket, TUI_SESSION);
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
		G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_subprocess_launcher_setenv(launcher, "TERM", "xterm-256color", TRUE);
	client = g_subprocess_launcher_spawn(launcher, &error,
		script, "-q", "-e", "-c", command, "/dev/null", NULL);
	g_assert_no_error(error);
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	do
	{
		g_clear_pointer(&out, g_free);
		out = tmux_run(attached);
		if (g_strcmp0(out, "1\n") == 0) break;
		g_usleep(50 * 1000);
	} while (g_get_monotonic_time() < deadline);
	g_assert_cmpstr(out, ==, "1\n");
	/* Let the client's initial resize settle before writing its input. */
	g_usleep(150 * 1000);
	tmux_send(TUI_SESSION, "C-l");
	g_assert_true(tmux_wait_for(TUI_SESSION, "scroll-row-79"));
	g_assert_true(g_output_stream_write_all(g_subprocess_get_stdin_pipe(client),
		wheel, strlen(wheel), NULL, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(tmux_wait_for(TUI_SESSION, "[scrolled]"));
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "scroll-row-79"));
	g_clear_pointer(&out, g_free);
	out = tmux_run(detach);
	g_assert_true(g_subprocess_wait_check(client, NULL, &error));
	g_assert_no_error(error);
	tmux_send(TUI_SESSION, "C-l");
	g_assert_true(tmux_wait_for(TUI_SESSION, "scroll-row-79"));
}

/* Real ncurses input, including the mouse protocol negotiated with tmux.
 * Unique rows make this assert viewport movement rather than just a badge. */
static void
test_transcript_scroll(void)
{
	g_autoptr(GString) ndjson = g_string_new(NULL);
	g_autofree gchar *pane = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *release = NULL;
	const gchar *terms[] = { "TERM=xterm-256color", "TERM=tmux-256color" };
	guint i;
	guint term;
	Stub *stub;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	for (i = 0; i < 80; i++)
		g_string_append_printf(ndjson,
			"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
			"\"delta\":{\"type\":\"text_delta\",\"text\":\"scroll-row-%02u\\n\"}}}\n", i);
	stub = stub_new(ndjson->str);
	/* Hold the result until the reader has scrolled away. A bounded wait
	 * keeps a failed assertion from leaving a forever-running child. */
	script = g_strdup_printf(
		"#!/bin/sh\ncat > '%s/stdin.log'\ncat '%s/stdout'\n"
		"tries=0\nwhile [ ! -f '%s/release' ] && [ \"$tries\" -lt 1000 ]; do\n"
		"  sleep 0.01\n  tries=$((tries + 1))\ndone\n"
		"printf '%%s\\n' '{\"type\":\"result\",\"session_id\":\"scroll\"}'\n",
		stub->dir, stub->dir, stub->dir);
	sandbox_write(stub->dir, "grok", script);
	g_assert_cmpint(g_chmod(stub->stub, 0700), ==, 0);
	release = g_build_filename(stub->dir, "release", NULL);
	for (term = 0; term < G_N_ELEMENTS(terms); term++)
	{
		const gchar *flags[] = { "display-message", "-p", "-t", TUI_SESSION,
			"#{mouse_sgr_flag}", NULL };
		g_autofree gchar *sgr = NULL;
		g_autoptr(GString) burst = g_string_new(NULL);
		const gchar *up;
		const gchar *down;

		g_unlink(release);
		tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, terms[term], "--no-animation");
		/* Select the encoding actually requested by ncurses: terminfo
		 * versions differ, and tmux translates the outer protocol. */
		sgr = tmux_run(flags);
		up = g_strcmp0(sgr, "1\n") == 0 ? "\033[<64;10;6M" : "\033[M`*&";
		down = g_strcmp0(sgr, "1\n") == 0 ? "\033[<65;10;6M" : "\033[Ma*&";
		tmux_send(TUI_SESSION, "scroll probe");
		tmux_send(TUI_SESSION, "Enter");
		g_assert_true(tmux_wait_for(TUI_SESSION, "scroll-row-79"));
		tmux_send(TUI_SESSION, "draft-preserved");
		/* Wheel events over the header are consumed without moving the
		 * transcript or inserting protocol bytes into the draft. */
		tmux_send(TUI_SESSION, g_strcmp0(sgr, "1\n") == 0
			? "\033[<64;1;1M" : "\033[M`!!");
		g_usleep(100 * 1000);
		g_clear_pointer(&pane, g_free);
		pane = tmux_capture(TUI_SESSION);
		g_assert_null(strstr(pane, "[scrolled]"));
		g_assert_nonnull(strstr(pane, "draft-preserved"));

		/* Wheel-up over the transcript must preserve the composer. */
		tmux_send(TUI_SESSION, up);
		tmux_send(TUI_SESSION, up);
		g_assert_true(tmux_wait_for(TUI_SESSION, "[scrolled]"));
		g_clear_pointer(&pane, g_free);
		pane = tmux_capture(TUI_SESSION);
		g_assert_null(strstr(pane, "scroll-row-79"));
		g_assert_nonnull(strstr(pane, "draft-preserved"));
		sandbox_write(stub->dir, "release", "done");
		g_assert_true(tmux_wait_for(TUI_SESSION, "Turn complete"));
		g_clear_pointer(&pane, g_free);
		pane = tmux_capture(TUI_SESSION);
		g_assert_nonnull(strstr(pane, "[scrolled]"));
		g_assert_null(strstr(pane, "scroll-row-79"));
		tmux_send(TUI_SESSION, down);
		tmux_send(TUI_SESSION, down);
		g_assert_true(tmux_wait_for(TUI_SESSION, "scroll-row-79"));

		/* Overscroll in one input burst, then move down immediately. */
		for (i = 0; i < 30; i++) g_string_append(burst, "\033[5~");
		tmux_send(TUI_SESSION, burst->str);
		g_assert_true(tmux_wait_for(TUI_SESSION, "scroll-row-00"));
		g_string_append(burst, "\033[6~");
		tmux_send(TUI_SESSION, burst->str);
		g_usleep(150 * 1000);
		g_clear_pointer(&pane, g_free);
		pane = tmux_capture(TUI_SESSION);
		g_assert_null(strstr(pane, "scroll-row-00"));
		g_assert_nonnull(strstr(pane, "[scrolled]"));
		tmux_resize("110", "28");
		g_assert_true(tmux_wait_for(TUI_SESSION, "[scrolled]"));
		tmux_send(TUI_SESSION, "C-l");
		g_assert_true(tmux_wait_for(TUI_SESSION, "scroll-row-79"));

		/* Editor handoff must restore mouse reporting as well as drawing. */
		tmux_send(TUI_SESSION, "C-g");
		g_usleep(150 * 1000);
		tmux_send(TUI_SESSION, up);
		g_assert_true(tmux_wait_for(TUI_SESSION, "[scrolled]"));
		tmux_send(TUI_SESSION, down);
		g_assert_true(tmux_wait_for(TUI_SESSION, "scroll-row-79"));
		g_clear_pointer(&pane, g_free);
		pane = tmux_capture(TUI_SESSION);
		g_assert_null(strstr(pane, "[scrolled]"));
		g_assert_nonnull(strstr(pane, "draft-preserved"));
		test_tmux_forward_wheel();
		tmux_kill(TUI_SESSION);
	}
	stub_free(stub);
}

/* Mouse reporting for the wheel steals the terminal's drag highlight.
 * A press-drag-release over a unique token must copy it into the yank
 * buffer; a click with no motion must not. Protocol bytes stay out of
 * the draft. */
static void
test_transcript_drag_select(void)
{
	const gchar *ndjson =
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"SELHIGHLIGHT unique-token\"}}}\n"
		"{\"type\":\"result\",\"result\":\"SELHIGHLIGHT unique-token\",\"session_id\":\"sel\"}\n";
	const gchar *token = "SELHIGHLIGHT";
	const gchar *terms[] = { "TERM=xterm-256color", "TERM=tmux-256color" };
	Stub *stub;
	guint term;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(ndjson);
	for (term = 0; term < G_N_ELEMENTS(terms); term++)
	{
		const gchar *flags[] = { "display-message", "-p", "-t", TUI_SESSION,
			"#{mouse_sgr_flag}", NULL };
		g_autofree gchar *sgr = NULL;
		g_autofree gchar *pane = NULL;
		g_autofree gchar *press = NULL;
		g_autofree gchar *drag = NULL;
		g_autofree gchar *release = NULL;
		g_autofree gchar *click = NULL;
		g_autofree gchar *click_release = NULL;
		gint row = 0, col = 0;
		gboolean use_sgr;

		tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, terms[term], "--no-animation");
		sgr = tmux_run(flags);
		use_sgr = g_strcmp0(sgr, "1\n") == 0;
		tmux_send(TUI_SESSION, "select probe");
		tmux_send(TUI_SESSION, "Enter");
		g_assert_true(tmux_wait_for(TUI_SESSION, token));
		g_assert_true(tmux_wait_for(TUI_SESSION, "Turn complete"));
		pane = tmux_capture(TUI_SESSION);
		g_assert_cmpuint(count_needle(pane, token), ==, 1);
		g_assert_true(pane_locate(pane, token, &row, &col));
		/* A click with no motion is not a copy. */
		click = mouse_packet(use_sgr, "press", col, row);
		click_release = mouse_packet(use_sgr, "release", col, row);
		tmux_send_literal(TUI_SESSION, click);
		tmux_send_literal(TUI_SESSION, click_release);
		tmux_send(TUI_SESSION, "C-y");
		g_usleep(150 * 1000);
		g_clear_pointer(&pane, g_free);
		pane = tmux_capture(TUI_SESSION);
		g_assert_cmpuint(count_needle(pane, token), ==, 1);
		g_assert_null(strstr(pane, "[<"));
		/* Drag across the token, then yank it into the empty composer. */
		press = mouse_packet(use_sgr, "press", col, row);
		drag = mouse_packet(use_sgr, "drag", col + (gint)strlen(token) - 1, row);
		release = mouse_packet(use_sgr, "release", col + (gint)strlen(token) - 1, row);
		tmux_send_literal(TUI_SESSION, press);
		tmux_send_literal(TUI_SESSION, drag);
		tmux_send_literal(TUI_SESSION, release);
		tmux_send(TUI_SESSION, "C-y");
		/* The transcript already contains the token: wait for the paste. */
		{
			gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

			do
			{
				g_clear_pointer(&pane, g_free);
				pane = tmux_capture(TUI_SESSION);
				if (pane != NULL && count_needle(pane, token) >= 2)
					break;
				g_usleep(100 * 1000);
			} while (g_get_monotonic_time() < deadline);
		}
		g_clear_pointer(&pane, g_free);
		pane = tmux_capture(TUI_SESSION);
		g_assert_cmpuint(count_needle(pane, token), >=, 2);
		g_assert_null(strstr(pane, "[<"));
		tmux_kill(TUI_SESSION);
	}
	stub_free(stub);
}

static void
test_enter_sends_the_prompt(void)
{
	Stub  *stub;
	gchar *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	tmux_start_tui(TUI_SESSION, stub->dir, NULL);

	tmux_send(TUI_SESSION, "ask something");
	g_assert_true(tmux_wait_for(TUI_SESSION, "ask something"));

	tmux_send(TUI_SESSION, "Enter");

	/* The stub's answer arriving proves the turn actually went. */
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

/**
 * test_permission_modes:
 * @data: bit zero selects startup bypass; higher bits select the key encoding
 *
 * Exercise real terminal keys and inspect the child's effective argv through
 * its reply. Toggling must preserve drafts and survive a session reset.
 */
static void
test_permission_modes(gconstpointer data)
{
	Stub *stub;
	static const gchar * const keys[] = {
		"BTab", "\033[1;2Z", "\033[9;2u", "\033[27;2;9~"
	};
	guint variant = GPOINTER_TO_UINT(data);
	gboolean initial_skip = (variant & 1) != 0;
	guint i;
	const gchar *script =
		"#!/bin/bash\n"
		"mode=child-guarded\n"
		"for arg in \"$@\"\n"
		"do\n"
		"    if [[ ${arg} == bypassPermissions ]]\n"
		"    then\n"
		"        mode=child-bypass\n"
		"    fi\n"
		"    if [[ ${arg} == plan ]]; then mode=child-plan; fi\n"
		"done\n"
		"cat >/dev/null\n"
		"printf '{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"%s\"}}}\\n' \"${mode}\"\n"
		"printf '{\"type\":\"result\",\"result\":\"%s\"}\\n' \"${mode}\"\n";

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}
	stub = stub_new("");
	g_assert_true(g_file_set_contents(stub->stub, script, -1, NULL));
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL,
		initial_skip ? "--skip-permissions --no-animation" : "--no-animation");
	g_assert_true(tmux_wait_for(TUI_SESSION, initial_skip
		? "Full access  Shift+Tab" : "provider's default  Shift+Tab"));

	for (i = 0; i < 5; i++)
	{
		static const gchar * const LABELS[] = {
			"Supervised  Shift+Tab", "Accept edits  Shift+Tab", "Auto  Shift+Tab", "Full access  Shift+Tab", "Plan  Shift+Tab"
		};
		guint at = ((initial_skip ? 4 : 0) + i) % 5;
		guint mode = at == 4 ? 1 : at == 3 ? 2 : 0;
		const gchar *label = LABELS[at];

		/* A completion menu must not consume the new global composer key. */
		tmux_send(TUI_SESSION, "/pro");
		/* Raw bytes exercise terminal-specific encodings without letting
		 * tmux translate them back into its canonical BTab sequence. */
		tmux_send(TUI_SESSION, keys[variant >> 1]);
		g_assert_true(tmux_wait_for(TUI_SESSION, label));
		g_assert_true(tmux_wait_for(TUI_SESSION, "/pro"));
		tmux_send(TUI_SESSION, "C-u");
		tmux_send(TUI_SESSION, "/reset");
		tmux_send(TUI_SESSION, "Escape");
		g_usleep(150000);
		tmux_send(TUI_SESSION, "Enter");
		g_assert_true(tmux_wait_for(TUI_SESSION, "COMPOSE"));
		tmux_send(TUI_SESSION, "/provider grok-build");
		tmux_send(TUI_SESSION, "Escape");
		g_usleep(150000);
		tmux_send(TUI_SESSION, "Enter");
		g_assert_true(tmux_wait_for(TUI_SESSION, "Provider switched"));
		tmux_send(TUI_SESSION, "verify mode");
		tmux_send(TUI_SESSION, "Enter");
		g_assert_true(tmux_wait_for(TUI_SESSION, mode == 1 ? "child-plan" :
			(mode == 2 ? "child-bypass" : "child-guarded")));
	}
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

static void
test_positional_prompt_sends_in_the_tui(void)
{
	Stub  *stub;
	gchar *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL,
	                            "ask something");

	/* Leftover argv is the first turn: no typing, no Enter. */
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

/* Reproduce a piped skill invocation and inspect what the provider receives. */
static void
test_piped_skill_preserves_request(void)
{
	Stub *stub;
	g_autofree gchar *stdin_path = NULL;
	g_autofree gchar *sent = NULL;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	sandbox_write(stub->dir, ".agents/skills/procedure/SKILL.md",
	              "---\nname: procedure\n---\nFollow this procedure carefully.\n");
	tmux_start_tui_piped(TUI_SESSION, stub->dir,
	                     "/procedure fix the parser and add tests");
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));

	/* The transcript alone retains the typed line even in a broken build;
	 * assert against the child process's captured prompt instead. */
	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	g_assert_true(g_file_get_contents(stdin_path, &sent, NULL, NULL));
	g_assert_nonnull(strstr(sent, "Follow this procedure carefully."));
	g_assert_nonnull(strstr(sent, "Apply the skill instructions above to this user request:"));
	g_assert_nonnull(strstr(sent, "fix the parser and add tests"));

	tmux_kill(TUI_SESSION);
	sandbox_free(g_build_filename(stub->dir, ".agents", NULL));
	stub_free(stub);
}

static void
test_piped_prompt_sends_in_the_tui(void)
{
	Stub  *stub;
	gchar *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	tmux_start_tui_piped(TUI_SESSION, stub->dir, "ask something");

	/* Pipe drained, /dev/tty attached, first turn sent. */
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

/*
 * One ^C throws the line away and stays.
 *
 * ^C had never reached the key handler at all: cbreak() leaves ISIG on,
 * so the terminal raised SIGINT and the program died --- which is what
 * this asserts against. The session still being there afterwards is the
 * whole point.
 */
static void
test_one_interrupt_clears_and_stays(void)
{
	g_autofree gchar  *pane = NULL;
	Stub              *stub;
	gchar             *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	tmux_start_tui(TUI_SESSION, stub->dir, NULL);

	tmux_send(TUI_SESSION, "a half written thought");
	g_assert_true(tmux_wait_for(TUI_SESSION, "half written"));

	tmux_send(TUI_SESSION, "C-c");

	/* The armed hint appearing proves the line went and the program did
	 * not. */
	g_assert_true(tmux_wait_for(TUI_SESSION, "again to quit"));

	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "half written"));

	g_assert_true(tmux_alive(TUI_SESSION));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

/*
 * Two, close together, leave.
 *
 * The gap has to be well inside INTERRUPT_WINDOW_MS or the first press
 * disarms itself and the second merely re-arms --- which is the
 * behaviour being bought, and also the way this test goes wrong if the
 * machine is loaded.
 */
static void
test_two_interrupts_quit(void)
{
	Stub  *stub;
	gchar *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	tmux_start_tui(TUI_SESSION, stub->dir, NULL);

	tmux_send(TUI_SESSION, "C-c");
	g_assert_true(tmux_wait_for(TUI_SESSION, "again to quit"));

	tmux_send(TUI_SESSION, "C-c");

	g_assert_true(tmux_wait_for_exit(TUI_SESSION));

	stub_free(stub);
	sandbox_free(box);
}

/*
 * gst's keyboard protocol sends Ctrl-C as CSI 99;5u, which never raises
 * SIGINT. Two of those must still leave, the same as two ^C keystrokes.
 */
static void
test_two_csi_u_interrupts_quit(void)
{
	Stub  *stub;
	gchar *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	tmux_start_tui(TUI_SESSION, stub->dir, NULL);

	tmux_send(TUI_SESSION, "\033[99;5u");
	g_assert_true(tmux_wait_for(TUI_SESSION, "again to quit"));

	tmux_send(TUI_SESSION, "\033[99;5u");

	g_assert_true(tmux_wait_for_exit(TUI_SESSION));

	stub_free(stub);
	sandbox_free(box);
}

/*
 * And a lone one, left to expire, does not.
 *
 * Without the timer the flag would simply stay set, so a ^C now and
 * another one ten minutes later would quit --- which is the accident the
 * whole arrangement exists to prevent.
 */
static void
test_an_expired_interrupt_does_not_quit(void)
{
	Stub  *stub;
	gchar *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	tmux_start_tui(TUI_SESSION, stub->dir, NULL);

	tmux_send(TUI_SESSION, "C-c");
	g_assert_true(tmux_wait_for(TUI_SESSION, "again to quit"));

	/* Comfortably past the window. */
	g_usleep(2500 * 1000);

	tmux_send(TUI_SESSION, "C-c");
	g_usleep(500 * 1000);

	g_assert_true(tmux_alive(TUI_SESSION));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

/*
 * Escape survived the Alt-Enter peek.
 *
 * Alt-Enter arrives as ESC followed by a carriage return, so the handler
 * reads one key ahead to tell it from a bare Escape. Get that wrong and
 * Escape either stops working or swallows whatever was typed after it.
 */
static void
test_escape_still_dismisses_the_menu(void)
{
	g_autofree gchar  *pane = NULL;
	Stub              *stub;
	gchar             *box;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	sandbox_write(box, ".claude/commands/deploy.md",
	              "---\ndescription: Ship it\n---\nDeploy.\n");

	tmux_start_tui(TUI_SESSION, stub->dir, NULL);

	tmux_send(TUI_SESSION, "/dep");
	g_assert_true(tmux_wait_for(TUI_SESSION, "/dep"));

	tmux_send(TUI_SESSION, "Escape");
	g_usleep(500 * 1000);

	pane = tmux_capture(TUI_SESSION);

	/* The line is untouched --- Escape dismissed a menu, not the text. */
	g_assert_nonnull(strstr(pane, "/dep"));

	/* And a key typed after it still lands, which is what a swallowed
	 * peek would break. */
	tmux_send(TUI_SESSION, "loy");
	g_assert_true(tmux_wait_for(TUI_SESSION, "/deploy"));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

static void
test_ctrl_g_round_trips_through_the_editor(void)
{
	g_autofree gchar  *pane = NULL;
	Stub              *stub;
	gchar             *box;
	g_autofree gchar  *editor = NULL;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	editor = editor_stub(box, "editor.sh",
	                     "#!/bin/sh\n"
	                     "printf 'from the editor\\nand a second line\\n' "
	                     "> \"$1\"\n");

	tmux_start_tui(TUI_SESSION, stub->dir, editor);

	tmux_send(TUI_SESSION, "typed by hand");
	g_assert_true(tmux_wait_for(TUI_SESSION, "typed by hand"));

	tmux_send(TUI_SESSION, "C-g");

	g_assert_true(tmux_wait_for(TUI_SESSION, "from the editor"));

	pane = tmux_capture(TUI_SESSION);

	/* What the editor wrote replaced what was typed, newlines and all. */
	g_assert_nonnull(strstr(pane, "and a second line"));
	g_assert_null(strstr(pane, "typed by hand"));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

/*
 * Quitting the editor without saving leaves the prompt alone.
 *
 * A non-zero exit is how somebody says they changed their mind, and the
 * file on disk may be a half-finished draft. Reading it back anyway
 * would make the cancel do the opposite of cancelling --- so the stub
 * here writes something *and* fails, and the something must not appear.
 */
static void
test_an_aborted_edit_keeps_the_prompt(void)
{
	g_autofree gchar  *pane = NULL;
	Stub              *stub;
	gchar             *box;
	g_autofree gchar  *editor = NULL;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	box = sandbox_new();

	editor = editor_stub(box, "abort.sh",
	                     "#!/bin/sh\n"
	                     "printf 'must be ignored\\n' > \"$1\"\n"
	                     "exit 1\n");

	tmux_start_tui(TUI_SESSION, stub->dir, editor);

	tmux_send(TUI_SESSION, "keep me");
	g_assert_true(tmux_wait_for(TUI_SESSION, "keep me"));

	tmux_send(TUI_SESSION, "C-g");

	g_assert_true(tmux_wait_for(TUI_SESSION, "unchanged"));

	pane = tmux_capture(TUI_SESSION);

	g_assert_nonnull(strstr(pane, "keep me"));
	g_assert_null(strstr(pane, "must be ignored"));

	tmux_kill(TUI_SESSION);
	stub_free(stub);
	sandbox_free(box);
}

/* Listing and validation must not need provider credentials or a terminal. */
static void
test_theme_options(void)
{
	const gchar *list[] = { "--list-themes", "-p", "invalid-provider", NULL };
	const gchar *bad[] = { "--theme", "not-a-theme", "--dry-run", NULL };
	const gchar *override[] = { "--theme", "nord", "--dry-run", "-p", "grok-build", NULL };
	Run *run = run_tui(list, NULL, NULL);

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "catppuccin-mocha (default)"));
	g_assert_nonnull(strstr(run->stdout_data, "catppuccin-latte"));
	g_assert_nonnull(strstr(run->stdout_data, "monochrome"));
	run_free(run);
	run = run_tui(bad, NULL, NULL);
	g_assert_cmpint(run->status, !=, 0);
	g_assert_nonnull(strstr(run->stderr_data, "unknown theme"));
	run_free(run);
	run = run_tui(override, "AI_TUI_THEME", "invalid-environment-theme");
	g_assert_cmpint(run->status, ==, 0);
	run_free(run);
}

/* Real PTY coverage: opening, hiding, model changes, and typing/quitting
 * during a blocked native report. The fixture accepts no model-turn method. */
static void
test_usage_sidebar(void)
{
	Stub *stub;
	g_autofree gchar *queries = NULL;
	g_autofree gchar *stall = NULL;
	g_autofree gchar *log = NULL;
	g_autofree gchar *python = g_find_program_in_path("python3");
	gint64 started;
	Run *dump;
	const gchar *dump_args[] = { "-p", "grok-build", "--dump", "/help", NULL };
	const gchar *script =
		"#!/usr/bin/env python3\n"
		"import json, pathlib, sys, time\n"
		"root = pathlib.Path(__file__).parent\n"
		"assert sys.argv[1:] == ['agent', '--no-leader', 'stdio']\n"
		"for line in sys.stdin:\n"
		"    req = json.loads(line)\n"
		"    method = req['method']\n"
		"    assert method in ('initialize', '_x.ai/billing')\n"
		"    if method == 'initialize':\n"
		"        result = {}\n"
		"    else:\n"
		"        with (root / 'queries').open('a') as f: f.write('query\\n')\n"
		"        if (root / 'stall').exists(): time.sleep(10)\n"
		"        result = {'config': {'creditUsagePercent': 25}}\n"
		"    print(json.dumps({'id': req['id'], 'result': result}), flush=True)\n";

	if (!tmux_available() || python == NULL)
	{
		g_test_skip("tmux and python3 are required for the usage PTY fixture");
		return;
	}
	stub = stub_new("");
	queries = g_build_filename(stub->dir, "queries", NULL);
	stall = g_build_filename(stub->dir, "stall", NULL);
	g_assert_true(g_file_set_contents(stub->stub, script, -1, NULL));
	dump = run_tui(dump_args, "GROK_PATH", stub->stub);
	g_assert_cmpint(dump->status, ==, 0);
	g_assert_false(g_file_test(queries, G_FILE_TEST_EXISTS));
	run_free(dump);
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL, "--no-animation --no-agents");
	/* The harness starts at 100 columns: the hidden panel must not query. */
	g_assert_false(g_file_test(queries, G_FILE_TEST_EXISTS));
	tmux_resize("120", "32");
	g_assert_true(tmux_wait_for(TUI_SESSION, "75% remaining"));
	g_assert_true(g_file_get_contents(queries, &log, NULL, NULL));
	g_assert_cmpstr(log, ==, "query\n");
	tmux_send(TUI_SESSION, "C-x");
	tmux_send(TUI_SESSION, "p");
	tmux_send(TUI_SESSION, "C-x");
	tmux_send(TUI_SESSION, "p");
	g_assert_true(tmux_wait_for(TUI_SESSION, "75% remaining"));
	g_clear_pointer(&log, g_free);
	g_assert_true(g_file_get_contents(queries, &log, NULL, NULL));
	g_assert_cmpstr(log, ==, "query\n");
	g_assert_true(g_file_set_contents(stall, "", -1, NULL));
	tmux_send(TUI_SESSION, "/model usage-fixture-model");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Loading..."));
	/* Wait for the blocked RPC itself, not merely its loading placeholder. */
	started = g_get_monotonic_time();
	do
	{
		g_clear_pointer(&log, g_free);
		g_file_get_contents(queries, &log, NULL, NULL);
		if (g_strcmp0(log, "query\nquery\n") == 0) break;
		g_usleep(10000);
	} while (g_get_monotonic_time() - started < 5 * G_USEC_PER_SEC);
	g_assert_cmpstr(log, ==, "query\nquery\n");
	tmux_send(TUI_SESSION, "typing-during-usage-fetch");
	g_assert_true(tmux_wait_for(TUI_SESSION, "typing-during-usage-fetch"));
	tmux_send(TUI_SESSION, "C-u");
	started = g_get_monotonic_time();
	tmux_send(TUI_SESSION, "/quit");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for_exit(TUI_SESSION));
	g_assert_cmpint(g_get_monotonic_time() - started, <, 5 * G_USEC_PER_SEC);
	g_clear_pointer(&log, g_free);
	g_assert_true(g_file_get_contents(queries, &log, NULL, NULL));
	g_assert_cmpstr(log, ==, "query\nquery\n");
	g_remove(queries);
	g_remove(stall);
	stub_free(stub);
}

static void
test_themes_and_resizing(void)
{
	Stub *stub;
	guint i;
	const gchar *names[] = { "catppuccin-latte", "nord", "gruvbox-dark", "dracula", "tokyo-night",
		"solarized-dark", "solarized-light", "christmas-dark", "christmas-light", "terminal", "monochrome",
		"catppuccin-mocha" };
	const gchar *capture[] = { "capture-pane", "-t", TUI_SESSION, "-p", "-e", NULL };
	g_autofree gchar *pane = NULL;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	tmux_resize("120", "36");
	g_assert_true(tmux_wait_for(TUI_SESSION, "SESSION"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "catppuccin-mocha"));
	pane = tmux_run(capture);
	g_assert_nonnull(strstr(pane, "38;5;"));
	g_assert_nonnull(strstr(pane, "48;5;"));
	g_test_message("Mocha 120x36:\n%s", pane);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		tmux_send(TUI_SESSION, "C-t");
		g_assert_true(tmux_wait_for(TUI_SESSION, names[i]));
		g_clear_pointer(&pane, g_free);
		pane = tmux_run(capture);
		if (g_str_equal(names[i], "monochrome"))
		{
			g_assert_null(strstr(pane, "38;5;"));
			g_assert_null(strstr(pane, "48;5;"));
		}
	}
	tmux_send(TUI_SESSION, "C-x");
	tmux_send(TUI_SESSION, "p");
	g_usleep(150000);
	g_clear_pointer(&pane, g_free);
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "SESSION"));
	tmux_send(TUI_SESSION, "C-x");
	tmux_send(TUI_SESSION, "p");
	g_assert_true(tmux_wait_for(TUI_SESSION, "SESSION"));
	tmux_send(TUI_SESSION, "retained-draft");
	tmux_resize("40", "10");
	g_assert_true(tmux_wait_for(TUI_SESSION, "retained-draft"));
	g_clear_pointer(&pane, g_free);
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "SESSION"));
	g_test_message("Narrow 40x10:\n%s", pane);
	tmux_resize("20", "5");
	g_assert_true(tmux_wait_for(TUI_SESSION, "resize"));
	tmux_resize("120", "36");
	g_assert_true(tmux_wait_for(TUI_SESSION, "SESSION"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "retained-draft"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/* Unicode must survive the entire input path, including code points whose
 * numeric values collide with ncurses KEY_* constants. */
static void
test_unicode_and_search(void)
{
	Stub *stub;
	g_autofree gchar *pane = NULL;
	g_autofree gchar *stdin_path = NULL;
	g_autofree gchar *input = NULL;
	const gchar *text = "café 中文 λ é";

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	tmux_send(TUI_SESSION, text);
	g_assert_true(tmux_wait_for(TUI_SESSION, "café 中文 λ"));
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));
	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	g_assert_true(g_file_get_contents(stdin_path, &input, NULL, NULL));
	g_assert_nonnull(strstr(input, text));
	tmux_send(TUI_SESSION, "preserved-draft");
	tmux_send(TUI_SESSION, "C-f");
	tmux_send(TUI_SESSION, "the reply");
	g_assert_true(tmux_wait_for(TUI_SESSION, "1 of 1 matching rows"));
	tmux_send(TUI_SESSION, "Down");
	tmux_send(TUI_SESSION, "Up");
	tmux_send(TUI_SESSION, "C-u");
	tmux_send(TUI_SESSION, "no-such-needle");
	g_assert_true(tmux_wait_for(TUI_SESSION, "No matches"));
	tmux_send(TUI_SESSION, "Escape");
	g_assert_true(tmux_wait_for(TUI_SESSION, "preserved-draft"));
	tmux_send(TUI_SESSION, "Up");
	tmux_send(TUI_SESSION, "Down");
	g_assert_true(tmux_wait_for(TUI_SESSION, "preserved-draft"));
	tmux_send(TUI_SESSION, "C-l");
	g_usleep(150000);
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "[scrolled]"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

static void
test_long_bracketed_paste(void)
{
	Stub *stub;
	g_autoptr(GString) paste = g_string_new(NULL);
	g_autofree gchar *pane = NULL;
	guint i;
	const gchar *set[] = { "set-buffer", "--", NULL, NULL };
	const gchar *send[] = { "paste-buffer", "-p", "-t", TUI_SESSION, NULL };
	g_autofree gchar *out = NULL;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	for (i = 0; i < 18; i++) g_string_append_printf(paste, "draft-line-%02u\n", i);
	g_string_append(paste, "final-draft-line");
	set[2] = paste->str;
	out = tmux_run(set);
	g_clear_pointer(&out, g_free);
	out = tmux_run(send);
	g_assert_true(tmux_wait_for(TUI_SESSION, "final-draft-line"));
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "the reply"));
	g_assert_null(strstr(pane, "draft-line-00"));
	/* Once to the start of the line, again to the start of the draft. */
	tmux_send(TUI_SESSION, "C-a");
	tmux_send(TUI_SESSION, "C-a");
	g_assert_true(tmux_wait_for(TUI_SESSION, "draft-line-00"));
	tmux_send(TUI_SESSION, "C-e");
	tmux_send(TUI_SESSION, "C-e");
	g_assert_true(tmux_wait_for(TUI_SESSION, "final-draft-line"));
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/**
 * test_composer_editing:
 *
 * Exercise real terminal decoding and assert the exact prompt received by
 * the provider. Each case starts with an empty kill buffer and fresh draft.
 */
static void
test_composer_editing(void)
{
	static const struct {
		const gchar *name;
		const gchar *keys[20];
		const gchar *expected;
	} cases[] = {
		{ "forward Unicode delete", { "café中文", "C-a", "Right", "Right", "Right", "DC", "DC", "C-e", "DC", "Enter", NULL }, "caf文" },
		{ "word kill and yank", { "keep café中文　", "C-w", "replacement", "C-y", "Enter", NULL }, "keep replacementcafé中文　" },
		{ "empty kills retain buffer", { "café", "C-w", "C-w", "C-k", "DC", "C-y", "Enter", NULL }, "café" },
		{ "line suffix", { "ab中文", "C-a", "Right", "Right", "C-k", "X", "C-y", "Enter", NULL }, "abX中文" },
		{ "multiline kill and yank", { "first", "M-Enter", "second", "C-a", "C-a", "C-k", "Right", "C-y", "Enter", NULL }, "firstsecond" },
		{ "newline kill", { "first", "M-Enter", "second", "C-a", "C-a", "Right", "Right", "Right", "Right", "Right", "C-k", "Enter", NULL }, "firstsecond" },
		{ "latest kill wins", { "one two", "C-w", "C-w", "C-y", "Enter", NULL }, "one" },
		{ "empty yank", { "C-y", "safe", "Enter", NULL }, "safe" }
	};
	guint i;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		Stub *stub = stub_new(STUB_REPLY);
		g_autofree gchar *path = g_build_filename(stub->dir, "stdin.log", NULL);
		g_autofree gchar *input = NULL;
		gchar *suffix;
		guint j;

		g_test_message("Composer: %s", cases[i].name);
		tmux_start_tui(TUI_SESSION, stub->dir, NULL);
		for (j = 0; cases[i].keys[j] != NULL; j++)
			tmux_send(TUI_SESSION, cases[i].keys[j]);
		g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));
		g_assert_true(g_file_get_contents(path, &input, NULL, NULL));
		/* Grok appends its text-response instruction after the user text. */
		suffix = strstr(input, "\n\nIMPORTANT: Always include a plain text response.");
		g_assert_nonnull(suffix);
		*suffix = '\0';
		/* Submission strips outer whitespace, independently of editing. */
		g_assert_cmpstr(g_strstrip(input), ==, cases[i].expected);
		tmux_kill(TUI_SESSION);
		stub_free(stub);
	}
}

/**
 * tmux_command:
 * @command: a complete built-in command, including its arguments
 * @notice: the completion message to observe
 *
 * Submit with the same single Enter a user presses, without a completion
 * workaround that could hide a broken command dispatch path.
 */
static void
tmux_command(const gchar *command, const gchar *notice)
{
	tmux_send(TUI_SESSION, command);
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, notice));
}

typedef struct
{
	const gchar *name;
	const gchar *notice;
} CommandCase;

static const CommandCase COMMAND_CASES[] = {
	{ "decide", "Never downloads weights" },
	{ "dashboard", NULL },
	{ "project", NULL },
	{ "queue", NULL },
	{ "links", "No links." },
	{ "issue", "No links." },
	{ "pr", "No links." },
	{ "work", "Use a full issue or PR URL" },
	{ "btw", "Usage: /btw" },
	{ "help", "Use the next theme" },
	{ "clear", NULL },
	{ "reset", NULL },
	{ "quit", NULL },
	{ "exit", NULL },
	{ "model", "Model:" },
	{ "provider", "Provider:" },
	{ "effort", "Effort:" },
	{ "tools", "local tools are off" },
	{ "commands", "Commands from disk" },
	{ "skills", "Skills" },
	{ "agents", "Agents" },
	{ "reload", "Rescanned." },
	{ "cwd", NULL },
	{ "context", "No context carried" },
	{ "compact", "There is no session to compact" },
	{ "todos", "No todos." },
	{ "running", "No background agents." },
	{ "kill", "/kill needs an agent id" },
	{ "expand", "/expand needs something to expand." },
	{ "save", "/save needs a path." },
	{ "export", "Export as:" },
	{ "loop", "No scheduled loops." },
	{ "goal", "No goals." },
	{ "update", "Checking for updates" }
};

/**
 * test_builtin_enter:
 * @data: a built-in command and its expected local result
 *
 * Exercise every built-in through the real composer with one Enter. Read
 * the saved transcript as well as the screen so menu labels and header
 * text cannot masquerade as executed commands. No provider is invoked.
 */
static void
test_builtin_enter(gconstpointer data)
{
	const CommandCase *test_case = data;
	Stub *stub;
	g_autofree gchar *command = NULL;
	g_autofree gchar *saved_path = NULL;
	g_autofree gchar *stdin_path = NULL;
	g_autofree gchar *saved = NULL;
	gboolean clears;
	gboolean view_command;
	gboolean asks;      /* answered in the minibuffer, not in the transcript */

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	saved_path = g_build_filename(stub->dir, "command-audit.txt", NULL);
	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	/* The no-argument model command opens a picker (covered separately).
	 * Audit the text command without leaving a modal over the next /save. */
	command = g_str_equal(test_case->name, "model")
		? g_strdup("/model grok-4.7")
		: g_str_equal(test_case->name, "loop")
			? g_strdup("/loop list")
		: g_str_equal(test_case->name, "update")
			? g_strdup("/update status")
			: g_strconcat("/", test_case->name, NULL);
	view_command = g_str_equal(test_case->name, "dashboard") || g_str_equal(test_case->name, "project") || g_str_equal(test_case->name, "queue");
	asks = g_str_equal(test_case->name, "provider") || g_str_equal(test_case->name, "effort") ||
		g_str_equal(test_case->name, "export") || g_str_equal(test_case->name, "compact");
	clears = g_str_equal(test_case->name, "clear") || g_str_equal(test_case->name, "reset");
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	tmux_command("/expand command-audit-sentinel", "Would send:");
	tmux_send(TUI_SESSION, command);
	tmux_send(TUI_SESSION, "Enter");
	if (asks)
	{
		g_assert_true(tmux_wait_for(TUI_SESSION, test_case->notice));
		tmux_send(TUI_SESSION, "Escape");
		g_usleep(150000);
	}
	if (view_command)
	{
		if (g_str_equal(test_case->name, "queue")) {
			g_assert_true(tmux_wait_for(TUI_SESSION, "QUEUED MESSAGES"));
			tmux_send(TUI_SESSION, "Escape");
			/* A key that follows at once would be Alt and that key. */
			g_usleep(150000);
		} else {
			g_assert_true(tmux_wait_for(TUI_SESSION, "PROJECT DASHBOARD"));
			tmux_send(TUI_SESSION, "C-\\");
		}
	}
	if (g_str_equal(test_case->name, "quit") ||
	    g_str_equal(test_case->name, "exit"))
		g_assert_true(tmux_wait_for_exit(TUI_SESSION));
	else
	{
		/* Long listings scroll their title off screen. Synchronize with
		 * the empty composer, then verify the complete saved transcript. */
		g_assert_true(tmux_wait_for(TUI_SESSION, "Ask, build, investigate..."));
		tmux_command("/save command-audit.txt", "Wrote");
		g_assert_true(g_file_get_contents(saved_path, &saved, NULL, NULL));
		if (clears)
			g_assert_cmpstr(saved, ==, "");
		else
		{
			g_assert_nonnull(strstr(saved, "command-audit-sentinel"));
			if (!view_command && !asks) g_assert_nonnull(strstr(saved, g_str_equal(test_case->name, "cwd") ?
				stub->dir : test_case->notice));
		}
	}
	g_assert_false(g_file_test(stdin_path, G_FILE_TEST_EXISTS));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/**
 * test_loop_schedule:
 *
 * A fixed interval must be confirmed in the transcript and must not ask
 * the provider. An hour-long slot cannot come due during this test.
 */
static void
test_loop_schedule(void)
{
	Stub             *stub;
	g_autofree gchar *saved_path = NULL;
	g_autofree gchar *stdin_path = NULL;
	g_autofree gchar *saved = NULL;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	saved_path = g_build_filename(stub->dir, "loop-audit.txt", NULL);
	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	tmux_command("/loop 60m ping the build", "every hour");
	tmux_command("/loop list", "ping the build");
	tmux_command("/loop cancel all", "Cancelled 1 scheduled loop");
	tmux_command("/loop list", "No scheduled loops.");
	tmux_command("/save loop-audit.txt", "Wrote");
	g_assert_true(g_file_get_contents(saved_path, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "every hour"));
	g_assert_nonnull(strstr(saved, "0 * * * *"));
	g_assert_false(g_file_test(stdin_path, G_FILE_TEST_EXISTS));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/*
 * A stub grok that answers the Nth call with `reply.N` (or `reply` when
 * there is none) and counts its calls, so a goal's turns can be scripted
 * one reply at a time.
 */
static gchar *
goal_stub_new(const gchar *const *replies, const gchar *fallback)
{
	g_autoptr(GError) error = NULL;
	gchar            *dir = g_dir_make_tmp("ai-glib-tui-goal-XXXXXX", &error);
	g_autofree gchar *script = NULL;
	g_autofree gchar *path = NULL;
	guint             i;

	g_assert_no_error(error);
	script = g_strdup_printf(
		"#!/bin/sh\n"
		"cat > /dev/null\n"
		"n=$(cat '%s/calls' 2>/dev/null || echo 0)\n"
		"n=$((n + 1))\n"
		"echo $n > '%s/calls'\n"
		"if [ -f '%s/reply.'$n ]; then cat '%s/reply.'$n; else cat '%s/reply'; fi\n",
		dir, dir, dir, dir, dir);
	path = g_build_filename(dir, "grok", NULL);
	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);

	for (i = 0; replies != NULL && replies[i] != NULL; i++)
	{
		g_autofree gchar *name = g_strdup_printf("reply.%u", i + 1);
		sandbox_write(dir, name, replies[i]);
	}

	sandbox_write(dir, "reply", fallback);
	return dir;
}

static gchar *
goal_reply(const gchar *text)
{
	g_autofree gchar *escaped = g_strescape(text, NULL);

	return g_strdup_printf("{\"type\":\"result\",\"result\":\"%s\",\"session_id\":\"s1\"}\n", escaped);
}

static guint
goal_stub_calls(const gchar *dir)
{
	g_autofree gchar *path = g_build_filename(dir, "calls", NULL);
	g_autofree gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, NULL))
	{
		return 0;
	}

	return (guint)g_ascii_strtoull(text, NULL, 10);
}

static Run *
goal_run(const gchar *dir, const gchar *line)
{
	g_autofree gchar *grok = g_build_filename(dir, "grok", NULL);
	g_autofree gchar *state = g_build_filename(dir, "state", NULL);
	const gchar      *args[] = { "-p", "grok-build", "--dump", line, NULL };
	Run              *run = g_new0(Run, 1);
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	guint i;

	g_ptr_array_add(argv, tui_binary);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_set_cwd(launcher, dir);
	g_subprocess_launcher_setenv(launcher, "GROK_PATH", grok, TRUE);
	g_subprocess_launcher_setenv(launcher, "HOME", dir, TRUE);
	g_subprocess_launcher_setenv(launcher, "XDG_STATE_HOME", state, TRUE);
	g_subprocess_launcher_setenv(launcher, "XDG_CONFIG_HOME", dir, TRUE);
	g_subprocess_launcher_setenv(launcher, "XDG_DATA_HOME", dir, TRUE);
	g_subprocess_launcher_unsetenv(launcher, "AI_LOOP_DISABLE");
	proc = g_subprocess_launcher_spawnv(launcher, (const gchar * const *)argv->pdata, &error);
	g_assert_no_error(error);
	g_subprocess_communicate_utf8(proc, NULL, NULL, &run->stdout_data, &run->stderr_data, &error);
	g_assert_no_error(error);
	run->status = g_subprocess_get_exit_status(proc);
	return run;
}

/**
 * test_dump_goal_met:
 *
 * `--dump "/goal ..."` runs the goal to its end: a turn, a verdict of
 * not met, the next turn carrying that verdict, and a met verdict that
 * ends the run. The stub is called exactly twice.
 */
static void
test_dump_goal_met(void)
{
	g_autofree gchar *first = goal_reply("Fixed one.\nGOAL_NOT_MET: one test still fails");
	g_autofree gchar *second = goal_reply("All green.\nGOAL_MET: make test passes");
	const gchar      *replies[] = { first, second, NULL };
	g_autofree gchar *dir = goal_stub_new(replies, second);
	g_autofree gchar *stdin_path = g_build_filename(dir, "stdin.log", NULL);
	Run              *run = goal_run(dir, "/goal the tests pass --turns 5");

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "Goal"));
	g_assert_nonnull(strstr(run->stdout_data, "not met yet (turn 1/5): one test still fails"));
	g_assert_nonnull(strstr(run->stdout_data, "met after 2 turns: make test passes"));
	g_assert_cmpuint(goal_stub_calls(dir), ==, 2);
	run_free(run);
	sandbox_free(g_steal_pointer(&dir));
}

/**
 * test_dump_goal_bound:
 *
 * A goal the model never meets ends at its turn bound and says so, as
 * expired and not met -- never as met, and never by running forever.
 */
static void
test_dump_goal_bound(void)
{
	g_autofree gchar *reply = goal_reply("Tried again.\nGOAL_NOT_MET: still red");
	g_autofree gchar *dir = goal_stub_new(NULL, reply);
	Run              *run = goal_run(dir, "/goal it can never pass --turns 2");

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "expired: not met after 2 turns"));
	/* "not met after 2 turns, its bound" -- never "met after 2 turns: ...". */
	g_assert_null(strstr(run->stdout_data, "met after 2 turns:"));
	g_assert_cmpuint(goal_stub_calls(dir), ==, 2);
	run_free(run);
	sandbox_free(g_steal_pointer(&dir));
}

/**
 * test_dump_loop_does_not_hold:
 *
 * A loop scheduled from --dump is confirmed and the run ends: a timer
 * is not a reason to keep a one-shot process alive, and nothing is sent.
 */
static void
test_dump_loop_does_not_hold(void)
{
	g_autofree gchar *reply = goal_reply("unused");
	g_autofree gchar *dir = goal_stub_new(NULL, reply);
	Run              *run = goal_run(dir, "/loop 5m check the deploy");

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "every 5m"));
	g_assert_cmpuint(goal_stub_calls(dir), ==, 0);
	run_free(run);
	sandbox_free(g_steal_pointer(&dir));
}

/**
 * test_goal_schedule_panel:
 *
 * In the real terminal: /goal is confirmed, /goal list shows the entry
 * in the shared vocabulary, and the panel lists it with its progress.
 */
static void
test_goal_schedule_panel(void)
{
	Stub *stub;

	if (!tmux_available())
	{
		g_test_skip("tmux is not installed");
		return;
	}

	stub = stub_new(STUB_REPLY);
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	tmux_command("/loop 60m ping the build", "every hour");
	tmux_command("/goal list", "No goals.");
	tmux_command("/loop pause all", "Paused 1 scheduled loop");
	tmux_command("/loop list", "paused, every hour");
	tmux_command("/loop resume all", "Resumed 1 scheduled loop");
	tmux_command("/loop pause nosuchid", "Valid ids:");
	tmux_command("/loop 10m /clear", "cannot run on a schedule");
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/**
 * test_builtin_catalog:
 *
 * Require terminal coverage for every registered built-in, including any
 * added later. Compare names rather than a count that could hide omissions.
 */
static void
test_builtin_catalog(void)
{
	g_autoptr(AiCommandSet) commands = ai_command_set_new(NULL);
	GList *items = ai_command_set_list(commands);
	GList *iter;
	guint i;

	g_assert_cmpuint(g_list_length(items), ==, G_N_ELEMENTS(COMMAND_CASES));
	for (iter = items; iter != NULL; iter = iter->next)
	{
		for (i = 0; i < G_N_ELEMENTS(COMMAND_CASES); i++)
			if (g_str_equal(ai_command_get_name(iter->data), COMMAND_CASES[i].name))
				break;
		g_assert_cmpuint(i, <, G_N_ELEMENTS(COMMAND_CASES));
	}
	g_list_free_full(items, g_object_unref);
}

/**
 * test_command_cursor_completion:
 * @data: the Home/End key pair to exercise
 *
 * Moving back to the end must discard the completion range from inside
 * the name; accepting that stale range turns /reload into /reloadd.
 */
static void
test_command_cursor_completion(gconstpointer data)
{
	const gchar * const *keys = data;
	Stub *stub;
	g_autofree gchar *stdin_path = NULL;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	stdin_path = g_build_filename(stub->dir, "stdin.log", NULL);
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	tmux_send(TUI_SESSION, "/reload");
	tmux_send(TUI_SESSION, "Left");
	tmux_send(TUI_SESSION, keys[1]);
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Rescanned."));

	/* Home is before the slash, where Tab must not insert a command. */
	tmux_send(TUI_SESSION, "/expand cursor-home-sentinel");
	tmux_send(TUI_SESSION, keys[0]);
	tmux_send(TUI_SESSION, "Tab");
	tmux_send(TUI_SESSION, keys[1]);
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Would send:"));
	g_assert_false(g_file_test(stdin_path, G_FILE_TEST_EXISTS));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/* The screen is no sign that a file was written: its name is there as soon as
 * the command has been typed.  Files are put in place whole, so one that is
 * there is complete. */
static gboolean
file_appears(const gchar *path)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
	{
		if (g_get_monotonic_time() > deadline)
			return FALSE;
		g_usleep(10000);
	}
	return TRUE;
}

/**
 * test_command_paths:
 *
 * Follow two relative directory changes and inspect the files on disk.
 * Failed directory changes and writes must leave the session usable.
 */
static void
test_command_paths(void)
{
	Stub *stub;
	g_autofree gchar *parent = NULL;
	g_autofree gchar *child = NULL;
	g_autofree gchar *saved = NULL;
	g_autofree gchar *exported = NULL;
	g_autofree gchar *home_saved = NULL;
	g_autofree gchar *absolute_saved = NULL;
	g_autofree gchar *tilde_saved = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *notice = NULL;
	g_autofree gchar *command = NULL;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	parent = g_build_filename(stub->dir, "parent dir", NULL);
	child = g_build_filename(parent, "child", NULL);
	saved = g_build_filename(child, "review notes.txt", NULL);
	exported = g_build_filename(child, "review notes.org", NULL);
	home_saved = g_build_filename(stub->dir, "home notes.txt", NULL);
	absolute_saved = g_build_filename(parent, "absolute.txt", NULL);
	tilde_saved = g_build_filename(stub->dir, "tilde.txt", NULL);
	g_assert_cmpint(g_mkdir_with_parents(child, 0700), ==, 0);
	/* /cwd stays in this conversation inside one project. Crossing projects
	 * launches a separate tmux session, covered by test-tui-dashboard. */
	{
		g_autoptr(GSubprocess) git = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
			G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL, "git", "init", "-q", stub->dir, NULL);
		g_assert_nonnull(git);
		g_assert_true(g_subprocess_wait_check(git, NULL, NULL));
	}
	tmux_start_tui(TUI_SESSION, stub->dir, NULL);
	tmux_send(TUI_SESSION, "hello");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));

	notice = g_strdup_printf("Working directory: %s", parent);
	tmux_command("/cwd parent dir", notice);
	g_clear_pointer(&notice, g_free);
	notice = g_strdup_printf("Working directory: %s", child);
	tmux_command("/cwd child", notice);
	tmux_command("/cwd nonexistent", "No such directory: nonexistent");
	tmux_command("/save review notes.txt", "Wrote");
	g_assert_true(file_appears(saved));
	g_assert_true(g_file_get_contents(saved, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "the reply"));
	g_clear_pointer(&text, g_free);
	tmux_command("/export org    review notes.org", "review notes.org");
	g_assert_true(file_appears(exported));
	g_assert_true(g_file_get_contents(exported, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "the reply"));
	tmux_command("/save missing/output.txt", "Could not write");
	tmux_command("/save ~/home notes.txt", "home notes.txt");
	g_assert_true(file_appears(home_saved));

	/* Absolute paths and ~ also work after leaving the launch directory. */
	command = g_strdup_printf("/cwd %s", parent);
	tmux_command(command, parent);
	tmux_command("/save absolute.txt", "absolute.txt");
	g_assert_true(file_appears(absolute_saved));
	/* Typed right behind it, and written for where it leads. */
	tmux_send(TUI_SESSION, "/cwd ~");
	tmux_send(TUI_SESSION, "Enter");
	tmux_command("/save tilde.txt", "tilde.txt");
	g_assert_true(file_appears(tilde_saved));

	/* And so is a prompt: the agent works where the person sent it, not
	 * where it was a moment before. */
	{
		g_autofree gchar *ran = g_build_filename(stub->dir, "ran", NULL);
		g_autofree gchar *script = g_strdup_printf("#!/bin/sh\ncat > /dev/null\n"
			"pwd -P > '%s.new' && mv '%s.new' '%s'\ncat '%s/stdout'\n", ran, ran, ran, stub->dir);
		g_autofree gchar *where = NULL;
		g_autofree gchar *real = realpath(child, NULL);

		g_assert_true(g_file_set_contents(stub->stub, script, -1, NULL));
		g_assert_cmpint(g_chmod(stub->stub, 0700), ==, 0);
		g_clear_pointer(&command, g_free);
		command = g_strdup_printf("/cwd %s", child);
		tmux_send(TUI_SESSION, command);
		tmux_send(TUI_SESSION, "Enter");
		tmux_send(TUI_SESSION, "where is this");
		tmux_send(TUI_SESSION, "Enter");
		g_assert_true(file_appears(ran));
		g_assert_true(g_file_get_contents(ran, &where, NULL, NULL));
		g_assert_cmpstr(g_strstrip(where), ==, real);
		g_assert_cmpint(g_remove(ran), ==, 0);
	}
	tmux_kill(TUI_SESSION);
	g_assert_cmpint(g_remove(saved), ==, 0);
	g_assert_cmpint(g_remove(exported), ==, 0);
	g_assert_cmpint(g_remove(home_saved), ==, 0);
	g_assert_cmpint(g_remove(absolute_saved), ==, 0);
	g_assert_cmpint(g_remove(tilde_saved), ==, 0);
	g_assert_cmpint(g_rmdir(child), ==, 0);
	g_assert_cmpint(g_rmdir(parent), ==, 0);
	stub_free(stub);
}

/* NO_COLOR and low-color terminfo are exercised against the styled
 * positive control above, not by simply trusting absence of escapes. */
static void
test_theme_fallbacks(void)
{
	static const struct {
		const gchar *environment;
		const gchar *options;
		const gchar *name;
		gboolean extended;
	} cases[] = {
		{ "AI_TUI_THEME=nord", "", "nord", TRUE },
		{ "NO_COLOR=1 AI_TUI_THEME=nord", "", "nord", FALSE },
		{ "NO_COLOR=1 AI_TUI_THEME=nord", "--theme catppuccin-mocha", "catppuccin-mocha", TRUE },
		{ "TERM=xterm", "--theme catppuccin-mocha", "catppuccin-mocha", FALSE },
		{ "TERM=vt100", "--theme catppuccin-mocha", "catppuccin-mocha", FALSE }
	};
	guint i;
	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		Stub *stub = stub_new(STUB_REPLY);
		const gchar *capture[] = { "capture-pane", "-t", TUI_SESSION, "-p", "-e", NULL };
		g_autofree gchar *pane = NULL;
		tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, cases[i].environment, cases[i].options);
		/* The details say which theme it is. */
		tmux_resize("120", "36");
		g_assert_true(tmux_wait_for(TUI_SESSION, cases[i].name));
		pane = tmux_run(capture);
		g_assert_cmpint(strstr(pane, "38;5;") != NULL, ==, cases[i].extended);
		g_assert_cmpint(strstr(pane, "48;5;") != NULL, ==, cases[i].extended);
		tmux_kill(TUI_SESSION);
		stub_free(stub);
	}
}

static void
test_busy_queues_follow_up(gconstpointer data)
{
	gboolean separate = GPOINTER_TO_INT(data);
	Stub *stub;
	g_autofree gchar *script = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *pane = NULL;
	g_autofree gchar *recorded = NULL;
	g_autofree gchar *path = NULL;
	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	second = g_strdup(
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"the follow-up\"}}}\n"
		"{\"type\":\"result\",\"result\":\"the follow-up\",\"session_id\":\"s2\"}\n");
	sandbox_write(stub->dir, "stdout.2", second);
	script = g_strdup_printf(
		"#!/bin/sh\n"
		"n=1\n"
		"if [ -f '%s/call' ]; then n=$(($(cat '%s/call') + 1)); fi\n"
		"echo \"$n\" > '%s/call'\n"
		"cat > '%s/stdin.'\"$n\".log\n"
		"if [ \"$n\" -eq 1 ]; then\n"
		"  while [ ! -f '%s/release' ]; do sleep 0.05; done\n"
		"  cat '%s/stdout'\n"
		"else\n"
		"  cat '%s/stdout.2'\n"
		"fi\n",
		stub->dir, stub->dir, stub->dir, stub->dir,
		stub->dir, stub->dir, stub->dir);
	sandbox_write(stub->dir, "grok", script);
	g_assert_cmpint(g_chmod(stub->stub, 0700), ==, 0);
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL, separate ? "--no-animation --no-coalesce" : "--no-animation");
	tmux_send(TUI_SESSION, "first request");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "DRAFT / waiting"));
	tmux_send(TUI_SESSION, "second-draft");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "QUEUED 1"));
	tmux_send(TUI_SESSION, "third-draft");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "QUEUED 2"));
	tmux_send(TUI_SESSION, "unfinished-composer");
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "the reply"));
	sandbox_write(stub->dir, "release", "ready\n");
	/* Separate replies may already have scrolled the first turn off screen.
	 * Assert delivery using recorded requests below, not old viewport rows. */
	if (!separate) {
		g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));
		g_assert_true(tmux_wait_for(TUI_SESSION, "second-draft"));
	}
	g_assert_true(tmux_wait_for(TUI_SESSION, "the follow-up"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "unfinished-composer"));
	path = g_build_filename(stub->dir, "stdin.2.log", NULL);
	g_assert_true(g_file_get_contents(path, &recorded, NULL, NULL));
	g_assert_nonnull(strstr(recorded, "second-draft"));
	if (separate) {
		g_assert_null(strstr(recorded, "third-draft"));
		g_assert_true(tmux_wait_for(TUI_SESSION, "third-draft"));
	} else
		g_assert_nonnull(strstr(recorded, "third-draft"));
	g_assert_null(strstr(recorded, "unfinished-composer"));
	g_clear_pointer(&recorded, g_free);
	g_clear_pointer(&path, g_free);
	path = g_build_filename(stub->dir, "call", NULL);
	{
		gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
		const gchar *expected = separate ? "3\n" : "2\n";
		do {
			g_clear_pointer(&recorded, g_free);
			g_file_get_contents(path, &recorded, NULL, NULL);
			if (g_strcmp0(recorded, expected) == 0) break;
			g_usleep(1000);
		} while (g_get_monotonic_time() < deadline);
		g_assert_cmpstr(recorded, ==, expected);
	}
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

static void
test_btw_during_turn(gconstpointer data)
{
	gboolean cancel = GPOINTER_TO_INT(data);
	Stub *stub;
	g_autofree gchar *script = NULL;
	g_autofree gchar *pane = NULL;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	script = g_strdup_printf(
		"#!/bin/sh\n"
		"cat > '%s/request.'$$\n"
		"if mkdir '%s/first' 2>/dev/null; then\n"
		" while [ ! -f '%s/release' ]; do sleep 0.05; done\n"
		" cat '%s/stdout'\n"
		"else\n"
		" %s\n"
		" printf '%%s\\n' '{\"type\":\"result\",\"result\":\"side-answer-token\",\"session_id\":\"side-id\"}'\n"
		"fi\n", stub->dir, stub->dir, stub->dir, stub->dir, cancel ? "sleep 30" : ":");
	sandbox_write(stub->dir, "grok", script);
	g_assert_cmpint(g_chmod(stub->stub, 0700), ==, 0);
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL, "--no-animation");
	tmux_send(TUI_SESSION, "main-work-token");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "DRAFT / waiting"));
	tmux_send(TUI_SESSION, "/btw explain-this-token");
	tmux_send(TUI_SESSION, "Enter");
	if (cancel) {
		g_assert_true(tmux_wait_for(TUI_SESSION, "BTW started: explain-this-token"));
		tmux_send(TUI_SESSION, "/btw --cancel");
		tmux_send(TUI_SESSION, "Enter");
		g_assert_true(tmux_wait_for(TUI_SESSION, "main turn unchanged"));
	} else
		g_assert_true(tmux_wait_for(TUI_SESSION, "side-answer-token"));
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "the reply"));
	g_assert_nonnull(strstr(pane, "waiting"));
	sandbox_write(stub->dir, "release", "ready\n");
	g_assert_true(tmux_wait_for(TUI_SESSION, "the reply"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/* Ctrl shortcuts work with a live draft, a menu, and a search field. The
 * old function keys are deliberately unbound, not hidden aliases. */
static void
test_control_shortcuts(void)
{
	Stub *stub;
	g_autofree gchar *pane = NULL;
	guint i;
	const gchar *old_keys[] = { "F2", "F4" };

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL, "--no-animation");
	tmux_resize("120", "36");
	g_assert_true(tmux_wait_for(TUI_SESSION, "SESSION"));
	for (i = 0; i < G_N_ELEMENTS(old_keys); i++) tmux_send(TUI_SESSION, old_keys[i]);
	g_usleep(150000);
	pane = tmux_capture(TUI_SESSION);
	g_assert_nonnull(strstr(pane, "catppuccin-mocha"));
	g_assert_nonnull(strstr(pane, "MAKE SOMETHING WORTH SHIPPING."));
	g_assert_nonnull(strstr(pane, "SESSION"));
	/* Typed, help is words in the transcript. */
	tmux_send(TUI_SESSION, "/help");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Use the next theme"));
	tmux_send(TUI_SESSION, "/pro");
	g_assert_true(tmux_wait_for(TUI_SESSION, "List providers or switch"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "COMMANDS"));
	tmux_send(TUI_SESSION, "C-o");
	/* By its key it is a page, and the draft stays. */
	g_assert_true(tmux_wait_for(TUI_SESSION, "Keys and actions"));
	tmux_send(TUI_SESSION, "q");
	g_assert_true(tmux_wait_for(TUI_SESSION, "COMPOSE"));
	/* The theme changes under an open search, which stays open. */
	tmux_send(TUI_SESSION, "C-f");
	tmux_send(TUI_SESSION, "the next theme");
	g_assert_true(tmux_wait_for(TUI_SESSION, "1 of 1 matching rows"));
	tmux_send(TUI_SESSION, "Enter");
	tmux_send(TUI_SESSION, "C-t");
	g_assert_true(tmux_wait_for(TUI_SESSION, "catppuccin-latte"));
	tmux_send(TUI_SESSION, "C-x");
	tmux_send(TUI_SESSION, "p");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Panel hidden"));
	tmux_send(TUI_SESSION, "C-l");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Following latest output"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "COMPOSE"));
	/* Ctrl+P is the palette: any action, by name. */
	tmux_send(TUI_SESSION, "C-p");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Run:"));
	tmux_send(TUI_SESSION, "toggle-panel");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Panel shown"));
	g_clear_pointer(&pane, g_free);
	pane = tmux_capture(TUI_SESSION);
	g_assert_null(strstr(pane, "[scrolled]"));
	g_assert_nonnull(strstr(pane, "/pro"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

/* Compare only the border: elapsed time should still advance in reduced
 * motion mode, so comparing whole busy screens would give a false failure. */
static gchar *
composer_border(void)
{
	g_autofree gchar *pane = tmux_capture(TUI_SESSION);
	const gchar *start = strstr(pane, "╭");
	const gchar *end;

	g_assert_nonnull(start);
	end = strchr(start, '\n');
	g_assert_nonnull(end);
	return g_strndup(start, (gsize)(end - start));
}

/*
 * The composer's top border with its SGR attributes intact.
 *
 * Bold is an attribute and not a glyph, so the plain capture behind
 * composer_border() reports a breathing frame and a still one as the
 * same string. The line is taken from its start rather than from the
 * corner because the escape that sets an attribute is emitted before the
 * glyph it applies to.
 */
static gchar *
composer_border_styled(void)
{
	const gchar *capture[] = { "capture-pane", "-t", TUI_SESSION, "-p", "-e", NULL };
	g_autofree gchar *pane = tmux_run(capture);
	const gchar *at = strstr(pane, "╭"), *start, *end;

	g_assert_nonnull(at);
	for (start = at; start > pane && start[-1] != '\n'; start--) { }
	end = strchr(at, '\n');
	g_assert_nonnull(end);
	return g_strndup(start, (gsize)(end - start));
}

static void
test_activity_motion(gconstpointer data)
{
	gboolean reduced = GPOINTER_TO_INT(data);
	Stub *stub;
	g_autofree gchar *script = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *next = NULL;
	g_autofree gchar *idle = NULL;
	gint64 deadline;
	gboolean changed = FALSE;

	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	stub = stub_new(STUB_REPLY);
	script = g_strdup_printf("#!/bin/sh\ncat > '%s/stdin.log'\n"
		"while [ ! -f '%s/release' ]; do sleep 0.05; done\ncat '%s/stdout'\n",
		stub->dir, stub->dir, stub->dir);
	sandbox_write(stub->dir, "grok", script);
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL,
		reduced ? "--no-animation" : "");
	tmux_send(TUI_SESSION, "watch the border");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "DRAFT / waiting"));
	first = composer_border();
	if (reduced) g_assert_null(strstr(first, "━"));
	else g_assert_nonnull(strstr(first, "━"));
	deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
	do
	{
		g_usleep(150000);
		g_clear_pointer(&next, g_free);
		next = composer_border();
		changed = g_strcmp0(first, next) != 0;
	} while (!changed && g_get_monotonic_time() < deadline);
	g_assert_cmpint(changed, ==, !reduced);
	sandbox_write(stub->dir, "release", "ready\n");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Turn complete"));
	/*
	 * The hand-off.
	 *
	 * On a quiet screen a finished turn and a slow one look identical ---
	 * the sweep is gone either way --- so the composer has to say which
	 * one this is, in the frame and in the status line, and go on saying
	 * it after the accent has stopped.
	 */
	g_assert_true(tmux_wait_for(TUI_SESSION, "YOUR TURN"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "your turn"));
	g_clear_pointer(&first, g_free);
	first = composer_border();
	g_assert_null(strstr(first, "━"));
	{
		g_autofree gchar *styled = composer_border_styled();
		g_autofree gchar *settled = NULL;
		gboolean breathed = FALSE;

		/* It breathes --- unless motion is off, where the colour and the
		 * title carry the whole state and nothing moves at all. */
		deadline = g_get_monotonic_time() + (3 * G_TIME_SPAN_SECOND) / 2;
		do
		{
			g_autofree gchar *sample = NULL;
			g_usleep(150000);
			sample = composer_border_styled();
			breathed = g_strcmp0(styled, sample) != 0;
		} while (!breathed && g_get_monotonic_time() < deadline);
		g_assert_cmpint(breathed, ==, !reduced);

		/* And then it stops. A session somebody left open overnight is
		 * sitting in exactly this state, so the accent is bounded and
		 * what remains is static --- the frame, the whole screen, and
		 * the words that say whose move it is. */
		g_usleep(3 * G_USEC_PER_SEC / 2);
		settled = composer_border_styled();
		idle = tmux_capture(TUI_SESSION);
		g_usleep(600000);
		g_clear_pointer(&next, g_free);
		next = tmux_capture(TUI_SESSION);
		g_assert_cmpstr(idle, ==, next);
		g_assert_nonnull(strstr(idle, "YOUR TURN"));
		{
			g_autofree gchar *again = composer_border_styled();
			g_assert_cmpstr(settled, ==, again);
		}
	}
	/* Typing is an answer: the prompt to answer stands down. */
	tmux_send(TUI_SESSION, "typing");
	g_assert_true(tmux_wait_for(TUI_SESSION, "COMPOSE"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

#define PREVIEW_REPLY \
	"{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"edit\",\"name\":\"Edit\",\"input\":{\"file_path\":\"demo.c\",\"old_string\":\"static int answer(void) { return 1 + 88; }\",\"new_string\":\"static int answer(void) { return 2027 + 88; }\"}}]}}\n" \
	"{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"edit\",\"content\":[{\"type\":\"text\",\"text\":\"Applied\"}]}]}}\n" \
	"{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"build\",\"name\":\"Bash\",\"input\":{\"command\":\"make -j4\"}}]}}\n" \
	"{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"build\",\"content\":\"build-line-0\\nbuild-line-1\\nbuild-line-2\\nbuild-line-3\\nbuild-line-4\\nbuild-line-5\\nbuild-line-6\"}]}}\n" \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"Preview complete\"}}}\n" \
	"{\"type\":\"result\",\"result\":\"Preview complete\",\"session_id\":\"s1\"}\n"

/* Read SGR foreground state at a token rather than accepting any colored
 * header as evidence that the source itself is syntax-highlighted. */
static gint
foreground_at(const gchar *capture, const gchar *needle)
{
	const gchar *at = strstr(capture, needle), *p = capture;
	gint foreground = -1;
	g_assert_nonnull(at);
	while ((p = strstr(p, "\033[")) != NULL && p < at)
	{
		const gchar *end = strchr(p, 'm');
		g_autofree gchar *sequence = NULL;
		g_auto(GStrv) fields = NULL;
		guint i;
		g_assert_nonnull(end);
		sequence = g_strndup(p + 2, (gsize)(end - p - 2));
		fields = g_strsplit(sequence, ";", -1);
		for (i = 0; fields[i] != NULL; i++)
		{
			gint value = (gint)g_ascii_strtoll(fields[i], NULL, 10);
			if ((value == 38 || value == 48) && fields[i + 1] != NULL &&
				g_str_equal(fields[i + 1], "5") && fields[i + 2] != NULL)
			{
				if (value == 38) foreground = (gint)g_ascii_strtoll(fields[i + 2], NULL, 10);
				i += 2;
			}
			else if (value == 0 || value == 39) foreground = -1;
			else if (value >= 30 && value <= 37) foreground = value - 30;
		}
		p = end + 1;
	}
	return foreground;
}

static void
test_inline_tool_previews(void)
{
	Stub *stub = stub_new(PREVIEW_REPLY);
	g_autofree gchar *property = g_strconcat("executable-path=", stub->stub, NULL);
	const gchar *args[] = { "-p", "grok-build", "--set", property, "--dump", "render previews", NULL };
	Run *run = run_tui_in(stub->dir, args);
	const gchar *capture[] = { "capture-pane", "-t", TUI_SESSION, "-p", "-e", NULL };
	g_autofree gchar *pane = NULL;

	g_assert_cmpint(run->status, ==, 0);
	g_assert_nonnull(strstr(run->stdout_data, "return 1 + 88;"));
	g_assert_nonnull(strstr(run->stdout_data, "return 2027 + 88;"));
	g_assert_nonnull(strstr(run->stdout_data, "$ make -j4"));
	g_assert_nonnull(strstr(run->stdout_data, "build-line-5"));
	g_assert_null(strstr(run->stdout_data, "build-line-6"));
	g_assert_null(strstr(run->stdout_data, "not confirmed successful"));
	g_assert_null(strchr(run->stdout_data, '\033'));
	run_free(run);
	if (!tmux_available()) { stub_free(stub); g_test_skip("tmux is not installed; dump assertions passed"); return; }
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, NULL, "--no-animation");
	tmux_resize("150", "44");
	tmux_send(TUI_SESSION, "render previews");
	tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "build-line-5"));
	g_assert_true(tmux_wait_for(TUI_SESSION, "Preview complete"));
	pane = tmux_run(capture);
	g_assert_cmpint(foreground_at(pane, "return"), ==, 183); /* Mocha mauve */
	g_assert_cmpint(foreground_at(pane, "answer"), ==, 111); /* Mocha blue */
	g_assert_cmpint(foreground_at(pane, "88"), ==, 216); /* Mocha peach */
	g_assert_cmpint(foreground_at(pane, "2027"), ==, 151); /* a changed word */
	g_assert_cmpint(foreground_at(pane, "+     "), ==, 151); /* addition green */
	g_assert_cmpint(foreground_at(pane, "-    1"), ==, 211); /* removal red */
	g_test_message("Inline tool previews:\n%s", pane);
	tmux_send(TUI_SESSION, "C-t");
	g_assert_true(tmux_wait_for(TUI_SESSION, "catppuccin-latte"));
	g_clear_pointer(&pane, g_free);
	pane = tmux_run(capture);
	g_assert_cmpint(foreground_at(pane, "return"), !=, 183);
	tmux_send(TUI_SESSION, "C-n");
	tmux_send(TUI_SESSION, "C-b");
	g_assert_true(tmux_wait_for(TUI_SESSION, "build-line-6"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
}

#include "test-server.h"

static void
test_decision_interactive(void)
{
	TServer *server;
	Stub *stub;
	g_autofree gchar *environment = NULL;
	g_autofree gchar *saved = NULL;
	g_autofree gchar *path = NULL;
	if (!tmux_available()) { g_test_skip("tmux is not installed"); return; }
	server = tserver_new();
	stub = stub_new(STUB_REPLY);
	environment = g_strdup_printf("LAYA_BASE_URL=%s LAYA_API_KEY=", server->base_url);
	tserver_set_response(server, 200, "{\"model\":\"fixture\",\"answers\":{\"answer\":{\"type\":\"noul\",\"noul\":0.93}}}");
	tmux_start_tui_with_options(TUI_SESSION, stub->dir, NULL, environment, NULL);
	tmux_command("/decide -q 'Spam?' 'Free prize'", "answer: 0.9300");
	tserver_set_delay(server, 1000);
	tmux_command("/clear", "Ask, build, investigate...");
	tmux_command("/decide -q 'Spam?' 'Free prize'", "Requesting decision");
	tmux_send(TUI_SESSION, "C-c");
	g_assert_true(tmux_wait_for(TUI_SESSION, "Decision failed:"));
	/* Reset must not receive a result belonging to its predecessor. */
	tmux_command("/clear", "Ask, build, investigate...");
	tmux_command("/decide -q 'Spam?' 'Free prize'", "Requesting decision");
	tmux_send(TUI_SESSION, "/reset"); tmux_send(TUI_SESSION, "Enter");
	g_assert_true(tmux_wait_for(TUI_SESSION, "MAKE SOMETHING WORTH SHIPPING."));
	tmux_command("/save decision-reset.txt", "Wrote");
	path = g_build_filename(stub->dir, "decision-reset.txt", NULL);
	g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
	g_assert_null(strstr(saved, "Decision result"));
	g_assert_null(strstr(saved, "Decision failed"));
	tmux_kill(TUI_SESSION);
	stub_free(stub);
	tserver_free(server);
}

int
main(int argc, char *argv[])
{
	static const gchar * const cursor_keys[] = { "Home", "End" };
	static const gchar * const control_keys[] = { "C-a", "C-e" };
	gint status;
	guint i;

	/* Spawned fixtures must never register in the developer's real herdr pane. */
	g_unsetenv("HERDR_ENV");
	/* Never check for, let alone install, a real update from a test: no
	 * background fetch, and a checkout that does not exist. */
	g_setenv("AI_GLIB_NO_UPDATE_CHECK", "1", TRUE);
	g_setenv("AI_GLIB_SOURCE_DIR", "/nonexistent/ai-glib-test-checkout", TRUE);
	/*
	 * Nor reach a real decision service with the developer's credentials.
	 * /decide without -p picks TypeSafe whenever TYPESAFE_API_KEY is set,
	 * ahead of LAYA_BASE_URL (bin/ai-decide-options.h), and the private
	 * tmux server -- with every ai-tui it starts -- inherits this process's
	 * environment.  With a key exported, the decision test sent its
	 * question to api.typesafe.ai instead of the loopback Laya fixture and
	 * waited for an answer the fixture never gave.  test-decision.c and
	 * test-decision-cli.c already clear the same variables.
	 */
	g_unsetenv("TYPESAFE_API_KEY");
	g_unsetenv("TYPESAFE_BASE_URL");
	g_unsetenv("TYPESAFE_DEFAULT_MODEL");
	g_unsetenv("LAYA_BASE_URL");
	g_unsetenv("LAYA_API_KEY");
	g_unsetenv("OLLAMA_HOST");
	g_unsetenv("OLLAMA_API_KEY");
	tui_sandbox_enter();
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-glib/ai-tui/decision/interactive", test_decision_interactive);
	/* Never inherit the developer's tmux options or touch their sessions. */
	tmux_socket = g_strdup_printf("ai-tui-test-%u", (guint)getpid());
	g_test_add_func("/ai-glib/tui/reset-session", test_reset_session);
	g_test_add_func("/ai-glib/tui/reset-dump", test_reset_dump);
	g_test_add_func("/ai-glib/tui/exit-dump", test_exit_dump);

	tui_binary = find_tui_binary(argv[0]);

	/*
	 * Absolute, because the sandboxed runs below spawn the binary from a
	 * different working directory and a relative path would resolve
	 * against theirs.
	 */
	if (tui_binary != NULL && !g_path_is_absolute(tui_binary))
	{
		g_autofree gchar *cwd = g_get_current_dir();
		gchar            *absolute = g_canonicalize_filename(tui_binary, cwd);

		g_free(tui_binary);
		tui_binary = absolute;
	}

	if (tui_binary == NULL)
	{
		/*
		 * ai-tui is skipped when ncursesw is absent, so its tests are too
		 * -- a machine without a terminal library should still get a green
		 * suite for everything that does build.
		 */
		g_print("# ai-tui not built (ncursesw missing?); skipping\n");
		return 0;
	}

	g_test_add_func("/ai-glib/ai-tui/version", test_version);
	for (i = 0; i < G_N_ELEMENTS(NATIVE_TOOL_CASES); i++)
	{
		g_autofree gchar *path = g_strconcat("/ai-glib/ai-tui/native-tools/", NATIVE_TOOL_CASES[i].provider, NULL);
		g_test_add_data_func(path, &NATIVE_TOOL_CASES[i], test_native_tool_activity);
	}
	g_test_add_data_func("/ai-glib/ai-tui/keys/command-home-end", cursor_keys, test_command_cursor_completion);
	g_test_add_data_func("/ai-glib/ai-tui/keys/command-control-a-e", control_keys, test_command_cursor_completion);
	g_test_add_func("/ai-glib/ai-tui/builtins/catalog", test_builtin_catalog);
	g_test_add_func("/ai-glib/ai-tui/builtins/loop-schedule", test_loop_schedule);
	g_test_add_func("/ai-glib/ai-tui/builtins/goal-schedule", test_goal_schedule_panel);
	g_test_add_func("/ai-glib/ai-tui/dump/goal-met", test_dump_goal_met);
	g_test_add_func("/ai-glib/ai-tui/dump/goal-bound", test_dump_goal_bound);
	g_test_add_func("/ai-glib/ai-tui/dump/loop-does-not-hold", test_dump_loop_does_not_hold);
	for (i = 0; i < G_N_ELEMENTS(COMMAND_CASES); i++)
	{
		g_autofree gchar *path = g_strconcat("/ai-glib/ai-tui/builtins/", COMMAND_CASES[i].name, NULL);
		g_test_add_data_func(path, &COMMAND_CASES[i], test_builtin_enter);
	}
	g_test_add_func("/ai-glib/ai-tui/license", test_license);
	g_test_add_func("/ai-glib/ai-tui/help", test_help);
	g_test_add_func("/ai-glib/ai-tui/themes", test_theme_options);
	g_test_add_func("/ai-glib/ai-tui/inline-tool-previews", test_inline_tool_previews);
	g_test_add_func("/ai-glib/ai-tui/keys/themes-resize", test_themes_and_resizing);
	g_test_add_func("/ai-glib/ai-tui/keys/usage-sidebar", test_usage_sidebar);
	g_test_add_func("/ai-glib/ai-tui/keys/unicode-search", test_unicode_and_search);
	g_test_add_func("/ai-glib/ai-tui/keys/long-paste", test_long_bracketed_paste);
	g_test_add_func("/ai-glib/ai-tui/keys/composer-editing", test_composer_editing);
	g_test_add_func("/ai-glib/ai-tui/keys/command-paths", test_command_paths);
	g_test_add_func("/ai-glib/ai-tui/keys/theme-fallbacks", test_theme_fallbacks);
	g_test_add_data_func("/ai-glib/ai-tui/keys/busy-queue", GINT_TO_POINTER(0), test_busy_queues_follow_up);
	g_test_add_data_func("/ai-glib/ai-tui/keys/busy-queue-separate", GINT_TO_POINTER(1), test_busy_queues_follow_up);
	g_test_add_data_func("/ai-glib/ai-tui/keys/btw", GINT_TO_POINTER(0), test_btw_during_turn);
	g_test_add_data_func("/ai-glib/ai-tui/keys/btw-cancel", GINT_TO_POINTER(1), test_btw_during_turn);
	g_test_add_func("/ai-glib/ai-tui/keys/control-shortcuts", test_control_shortcuts);
	g_test_add_data_func("/ai-glib/ai-tui/keys/activity-motion", GINT_TO_POINTER(FALSE), test_activity_motion);
	g_test_add_data_func("/ai-glib/ai-tui/keys/reduced-motion", GINT_TO_POINTER(TRUE), test_activity_motion);
	g_test_add_func("/ai-glib/ai-tui/unknown-provider",
	                test_unknown_provider_is_an_error);
	g_test_add_func("/ai-glib/ai-tui/dry-run", test_dry_run_cli_provider);
	g_test_add_func("/ai-glib/ai-tui/dry-run-http",
	                test_dry_run_http_provider_says_so);
	g_test_add_func("/ai-glib/ai-tui/dry-run-model", test_dry_run_honours_model);
	g_test_add_func("/ai-glib/ai-tui/dry-run-set", test_dry_run_honours_set);
	g_test_add_func("/ai-glib/ai-tui/set-unknown",
	                test_unknown_set_property_is_an_error);
	g_test_add_func("/ai-glib/ai-tui/set-unparseable",
	                test_unparseable_set_value_is_an_error);
	g_test_add_func("/ai-glib/ai-tui/dump", test_dump_prints_the_transcript);
	g_test_add_func("/ai-glib/ai-tui/dump-grouped-summary",
	                test_dump_shows_the_grouped_tool_summary);
	g_test_add_func("/ai-glib/ai-tui/dump-grok-native-summary",
	                test_dump_shows_grok_native_tool_summary);
	g_test_add_func("/ai-glib/ai-tui/dump-prompt-reaches-child",
	                test_dump_reaches_the_child);
	g_test_add_func("/ai-glib/ai-tui/positional-prompt-without-tty",
	                test_positional_prompt_without_a_tty_runs_one_shot);
	g_test_add_func("/ai-glib/ai-tui/prompt-from-stdin",
	                test_prompt_from_stdin_runs_one_shot);
	g_test_add_func("/ai-glib/ai-tui/positional-prompt-wins-over-stdin",
	                test_positional_prompt_wins_over_stdin);
	g_test_add_func("/ai-glib/ai-tui/dump-width", test_dump_width_wraps);
	g_test_add_func("/ai-glib/ai-tui/dump-error",
	                test_dump_reports_a_failing_provider);
	g_test_add_func("/ai-glib/ai-tui/no-tty",
	                test_interactive_without_a_tty_errors_cleanly);
	g_test_add_func("/ai-glib/ai-tui/local-tools-declined",
	                test_local_tools_declined_for_cli_provider);

	g_test_add_func("/ai-glib/ai-tui/help-lists-files",
	                test_help_lists_commands_from_disk);
	g_test_add_func("/ai-glib/ai-tui/commands-search-paths",
	                test_commands_listing_names_the_search_paths);
	g_test_add_func("/ai-glib/ai-tui/expand-command",
	                test_expand_shows_a_resolved_command);
	g_test_add_func("/ai-glib/ai-tui/expand-skill-request",
	                test_expand_preserves_skill_request);
	g_test_add_func("/ai-glib/ai-tui/provider-command",
	                test_provider_command_shows_and_switches);
	g_test_add_func("/ai-glib/ai-tui/provider-command-error",
	                test_provider_command_failure_keeps_current);
	g_test_add_func("/ai-glib/ai-tui/provider-carries-history",
	                test_provider_switch_reports_carried_history);
	g_test_add_func("/ai-glib/ai-tui/provider-no-history",
	                test_provider_switch_without_history_is_quiet);
	g_test_add_func("/ai-glib/ai-tui/context-empty",
	                test_context_command_reports_nothing);
	g_test_add_func("/ai-glib/ai-tui/context-bad-argument",
	                test_context_command_rejects_an_argument);
	g_test_add_func("/ai-glib/ai-tui/context-clear-empty",
	                test_context_command_clear_when_empty);
	g_test_add_func("/ai-glib/ai-tui/model-reports", test_model_command_reports);
	g_test_add_func("/ai-glib/ai-tui/model-no-op", test_model_command_no_op);
	g_test_add_func("/ai-glib/ai-tui/effort-reports",
	                test_effort_command_reports);
	g_test_add_func("/ai-glib/ai-tui/effort-no-op", test_effort_command_no_op);
	g_test_add_func("/ai-glib/ai-tui/effort-http",
	                test_effort_command_http_unsupported);
	g_test_add_func("/ai-glib/ai-tui/expand-mention",
	                test_expand_inlines_a_mention);
	g_test_add_func("/ai-glib/ai-tui/expand-unknown",
	                test_expand_reports_an_unknown_command);
	g_test_add_func("/ai-glib/ai-tui/passthrough",
	                test_unknown_builtin_free_line_reaches_the_child);
	g_test_add_func("/ai-glib/ai-tui/no-expand",
	                test_no_expand_leaves_a_command_alone);

	g_test_add_func("/ai-glib/ai-tui/keys/enter-sends",
	                test_enter_sends_the_prompt);
	g_test_add_func("/ai-glib/ai-tui/transcript-scroll", test_transcript_scroll);
	g_test_add_func("/ai-glib/ai-tui/transcript-drag-select", test_transcript_drag_select);
	g_test_add_data_func("/ai-glib/ai-tui/keys/model-enter", "/model",
	                     test_switch_command_enter);
	g_test_add_func("/ai-glib/ai-tui/keys/model-picker", test_model_picker_selects);
	g_test_add_data_func("/ai-glib/ai-tui/keys/provider-enter", "/provider",
	                     test_switch_command_enter);
	g_test_add_data_func("/ai-glib/ai-tui/keys/effort-enter", "/effort",
	                     test_switch_command_enter);
	g_test_add_func("/ai-glib/ai-tui/keys/completion-keeps-walking",
	                test_completion_keeps_walking);
	g_test_add_data_func("/ai-glib/ai-tui/keys/switch-context", GINT_TO_POINTER(FALSE),
	                     test_switch_context_delivery);
	g_test_add_data_func("/ai-glib/ai-tui/keys/switch-context-mcp", GINT_TO_POINTER(TRUE),
	                     test_switch_context_delivery);
	g_test_add_func("/ai-glib/ai-tui/keys/positional-prompt-sends",
	                test_positional_prompt_sends_in_the_tui);
	g_test_add_func("/ai-glib/ai-tui/keys/piped-prompt-sends",
	                test_piped_prompt_sends_in_the_tui);
	g_test_add_func("/ai-glib/ai-tui/keys/piped-skill-preserves-request",
	                test_piped_skill_preserves_request);
	g_test_add_func("/ai-glib/ai-tui/keys/alt-enter-is-a-newline",
	                test_alt_enter_inserts_a_newline);
	g_test_add_func("/ai-glib/ai-tui/keys/one-interrupt-stays",
	                test_one_interrupt_clears_and_stays);
	g_test_add_func("/ai-glib/ai-tui/keys/two-interrupts-quit",
	                test_two_interrupts_quit);
	g_test_add_func("/ai-glib/ai-tui/keys/two-csi-u-interrupts-quit",
	                test_two_csi_u_interrupts_quit);
	g_test_add_func("/ai-glib/ai-tui/keys/expired-interrupt",
	                test_an_expired_interrupt_does_not_quit);
	g_test_add_func("/ai-glib/ai-tui/keys/escape-still-dismisses",
	                test_escape_still_dismisses_the_menu);
	g_test_add_func("/ai-glib/ai-tui/keys/editor-round-trip",
	                test_ctrl_g_round_trips_through_the_editor);
	g_test_add_func("/ai-glib/ai-tui/keys/editor-abort",
	                test_an_aborted_edit_keeps_the_prompt);

	g_test_add_func("/ai-glib/ai-tui/plan-startup", test_plan_startup);
	g_test_add_data_func("/ai-glib/ai-tui/keys/permission-modes-default",
		GINT_TO_POINTER(0), test_permission_modes);
	g_test_add_data_func("/ai-glib/ai-tui/keys/permission-modes-skip",
		GINT_TO_POINTER(1), test_permission_modes);
	g_test_add_data_func("/ai-glib/ai-tui/keys/permission-modes-gst-default",
		GUINT_TO_POINTER(2), test_permission_modes);
	g_test_add_data_func("/ai-glib/ai-tui/keys/permission-modes-gst-skip",
		GUINT_TO_POINTER(3), test_permission_modes);
	g_test_add_data_func("/ai-glib/ai-tui/keys/permission-modes-csi-u-default",
		GUINT_TO_POINTER(4), test_permission_modes);
	g_test_add_data_func("/ai-glib/ai-tui/keys/permission-modes-csi-u-skip",
		GUINT_TO_POINTER(5), test_permission_modes);
	g_test_add_data_func("/ai-glib/ai-tui/keys/permission-modes-modify-other-keys-default",
		GUINT_TO_POINTER(6), test_permission_modes);
	g_test_add_data_func("/ai-glib/ai-tui/keys/permission-modes-modify-other-keys-skip",
		GUINT_TO_POINTER(7), test_permission_modes);
	status = g_test_run();
	if (tmux_available())
	{
		const gchar *args[] = { "kill-server", NULL };
		g_autofree gchar *out = tmux_run(args);
	}
	g_free(tmux_socket);
	g_free(tui_binary);
	return status;
}
