/*
 * agent-test-util.h - Waiting for agents, in tests
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

/* Turn the loop until @condition holds, and fail rather than hang. */
#define spin_until(condition)                                              \
	G_STMT_START {                                                         \
		gint64 spin_end = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;    \
		while (!(condition) && g_get_monotonic_time() < spin_end)          \
			if (!g_main_context_iteration(NULL, FALSE)) g_usleep(500);     \
		g_assert_true(condition);                                          \
	} G_STMT_END

static inline void
spin_for(guint ms)
{
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < end)
		if (!g_main_context_iteration(NULL, FALSE)) g_usleep(500);
}

static inline AiBrigade *
local_brigade(void)
{
	AiBrigade                *brigade = ai_brigade_new();
	g_autoptr(AiLocalWorker)  worker = ai_local_worker_new();

	ai_brigade_set_worker(brigade, AI_AGENT_WORKER(worker));
	return brigade;
}

/* The text of message @n of a list, or NULL past its end. */
static inline gchar *
message_text(GList *messages, guint n)
{
	AiMessage *message = g_list_nth_data(messages, n);

	return message != NULL ? ai_message_get_text(message) : NULL;
}

static inline void
assert_message(GList *messages, guint n, AiRole role, const gchar *text)
{
	g_autofree gchar *said = message_text(messages, n);

	g_assert_nonnull(said);
	g_assert_cmpstr(said, ==, text);
	g_assert_cmpint(ai_message_get_role(g_list_nth_data(messages, n)), ==,
	                role);
}

/* Set the result of an async call aside for the test to finish. */
static inline void
keep_result(GObject *source, GAsyncResult *result, gpointer user_data)
{
	(void)source;
	*(GAsyncResult **)user_data = g_object_ref(result);
}

static inline void
remove_tree(const gchar *path)
{
	g_autoptr(GDir)  dir = g_dir_open(path, 0, NULL);
	const gchar     *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *below = g_build_filename(path, name, NULL);

		if (g_file_test(below, G_FILE_TEST_IS_DIR) &&
		    !g_file_test(below, G_FILE_TEST_IS_SYMLINK))
			remove_tree(below);
		else
			g_unlink(below);
	}

	g_rmdir(path);
}

static inline gchar *
write_script(const gchar *dir, const gchar *name, const gchar *text)
{
	gchar             *path = g_build_filename(dir, name, NULL);
	g_autoptr(GError)  error = NULL;

	g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT,
	                         0700, &error);
	g_assert_no_error(error);
	return path;
}
