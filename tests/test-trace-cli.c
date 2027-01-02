/*
 * test-trace-cli.c - `ai trace`, as it is run
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <stdlib.h>
#include <string.h>

#include <gio/gio.h>
#include <glib/gstdio.h>

#define REPLY "recorded reply"

static gchar *home;
static gchar *ai_binary;

/* Runs `ai trace ARGS...` in the sandbox; @want is its exit status. */
static gchar *
run(gint want, gchar **complaint, const gchar *first, ...)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GSubprocessLauncher) launcher =
		g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
		                          G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *err = NULL;
	const gchar *word;
	gchar *out = NULL;
	va_list args;

	g_ptr_array_add(argv, ai_binary);
	g_ptr_array_add(argv, (gpointer)"trace");
	va_start(args, first);
	for (word = first; word != NULL; word = va_arg(args, const gchar *))
		g_ptr_array_add(argv, (gpointer)word);
	va_end(args);
	g_ptr_array_add(argv, NULL);

	g_subprocess_launcher_set_cwd(launcher, home);
	process = g_subprocess_launcher_spawnv(launcher,
		(const gchar * const *)argv->pdata, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(process, NULL, NULL, &out, &err, &error));
	g_assert_no_error(error);
	if (g_subprocess_get_exit_status(process) != want)
		g_error("ai trace %s: status %d, not %d: %s%s", first,
		        g_subprocess_get_exit_status(process), want, out, err);
	if (complaint != NULL)
		*complaint = g_steal_pointer(&err);

	return out;
}

/* A grok that knows its version and answers once. */
static void
write_grok(void)
{
	g_autofree gchar *path = g_build_filename(home, "grok", NULL);

	g_assert_true(g_file_set_contents_full(path,
		"#!/bin/sh\n"
		"[ \"$1\" = --version ] && { echo 'grok 9.9.9'; exit 0; }\n"
		"cat > /dev/null\n"
		"echo '{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"" REPLY "\"}}}'\n"
		"echo '{\"type\":\"result\",\"is_error\":false,\"result\":\"" REPLY "\","
		"\"session_id\":\"s\",\"usage\":{\"input_tokens\":1,\"output_tokens\":2}}'\n",
		-1, G_FILE_SET_CONTENTS_NONE, 0700, NULL));
	g_setenv("GROK_PATH", path, TRUE);
}

/* Recorded, shown, cleaned and played back, with no grok the last time. */
static void
test_whole_way(void)
{
	g_autofree gchar *said = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *cleaned = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *golden = g_build_filename(home, "golden.txt", NULL);
	g_autofree gchar *wrong = NULL;
	g_autofree gchar *taken = NULL;
	g_autofree gchar *why = NULL;

	said = run(0, NULL, "record", "-p", "grok-build", "-o", "a.jsonl", "ask project nightjar",
	           NULL);
	g_assert_cmpstr(said, ==, REPLY "\n");
	/* A recording is never written over. */
	taken = run(1, &why, "record", "-p", "grok-build", "-o", "a.jsonl", "again", NULL);
	g_assert_nonnull(strstr(why, "already exists"));

	shown = run(0, NULL, "show", "a.jsonl", NULL);
	g_assert_nonnull(strstr(shown, "grok 9.9.9"));
	g_assert_nonnull(strstr(shown, "turn ask project nightjar"));
	g_assert_nonnull(strstr(shown, "$ grok "));
	g_assert_nonnull(strstr(shown, REPLY));

	cleaned = run(0, NULL, "sanitize", "a.jsonl", "--secret", "project nightjar", "-o",
	              "b.jsonl", NULL);
	g_free(shown);
	shown = run(0, NULL, "show", "b.jsonl", NULL);
	g_assert_null(strstr(shown, "nightjar"));

	g_setenv("GROK_PATH", "/nonexistent", TRUE);
	again = run(0, NULL, "replay", "a.jsonl", NULL);
	g_assert_nonnull(strstr(again, "text \"" REPLY "\""));
	g_assert_nonnull(strstr(again, "## transcript"));
	g_assert_true(g_file_set_contents(golden, again, -1, NULL));
	g_free(again);
	again = run(0, NULL, "replay", "a.jsonl", "--golden", "golden.txt", NULL);
	g_assert_true(g_file_set_contents(golden, "something else", -1, NULL));
	wrong = run(1, NULL, "replay", "a.jsonl", "--golden", "golden.txt", NULL);
}

/* A traced run, and the picture of it. */
static void
test_waterfall(void)
{
	g_autofree gchar *shown = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *why = NULL;
	g_autofree gchar *said = NULL;

	write_grok();
	none = run(1, &why, "show", NULL);
	g_assert_nonnull(strstr(why, "There is no trace at"));

	g_setenv("AI_GLIB_TRACE", "1", TRUE);
	said = run(0, NULL, "record", "-p", "grok-build", "-o", "c.jsonl", "hi", NULL);
	g_unsetenv("AI_GLIB_TRACE");
	shown = run(0, NULL, "show", NULL);
	g_assert_nonnull(strstr(shown, "  request "));
	g_assert_nonnull(strstr(shown, "    first token "));
	g_assert_nonnull(strstr(shown, "program=grok"));
}

static void
test_bad_lines(void)
{
	g_autofree gchar *a = run(2, NULL, "nonsense", NULL);
	g_autofree gchar *b = run(2, NULL, "replay", NULL);
	g_autofree gchar *c = run(2, NULL, "record", "-p", "nobody", "hi", NULL);
	g_autofree gchar *d = run(2, NULL, "record", "-p", "grok-build", "--set", "no-such=1",
	                          "hi", NULL);
	g_autofree gchar *e = run(1, NULL, "replay", "missing.jsonl", NULL);
	g_autofree gchar *f = run(0, NULL, "--help", NULL);

	g_assert_nonnull(strstr(f, "Examples:"));
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *tests = g_path_get_dirname(self);
	g_autofree gchar *build = g_path_get_dirname(tests);
	static const gchar *const homes[] = {
		"HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"
	};
	gint status;
	guint i;

	ai_binary = g_build_filename(build, "bin", "ai", NULL);
	home = g_dir_make_tmp("ai-trace-cli-XXXXXX", NULL);
	g_assert_nonnull(home);
	for (i = 0; i < G_N_ELEMENTS(homes); i++)
		g_setenv(homes[i], home, TRUE);
	g_unsetenv("AI_GLIB_WIRE_LOG");
	g_unsetenv("AI_GLIB_TRACE");
	g_unsetenv("AI_GLIB_OTLP_ENDPOINT");
	g_test_init(&argc, &argv, NULL);
	write_grok();

	g_test_add_func("/trace-cli/waterfall", test_waterfall);
	g_test_add_func("/trace-cli/whole-way", test_whole_way);
	g_test_add_func("/trace-cli/bad-lines", test_bad_lines);

	status = g_test_run();
	{
		g_autofree gchar *quoted = g_shell_quote(home);
		g_autofree gchar *command = g_strdup_printf("rm -rf -- %s", quoted);

		if (system(command) != 0)
			g_printerr("could not remove %s\n", home);
	}
	g_free(home);
	g_free(ai_binary);

	return status;
}
