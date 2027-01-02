/*
 * tui-sandbox.h - A home, a state directory and no desktop for ai-tui's tests
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * ai-tui saves conversations, usage and approvals.  A test that started it
 * with the developer's own XDG directories would write into them, and one
 * that reached their session bus would put up a notification.  Call this
 * first in main(): everything a test starts, tmux included, inherits it.
 */

#pragma once

#include <glib.h>
#include <glib/gstdio.h>

static gchar *tui_sandbox_root;

static inline void
tui_sandbox_remove(void)
{
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *line = NULL;

	if (tui_sandbox_root == NULL || !g_str_has_prefix(tui_sandbox_root, g_get_tmp_dir()))
		return;
	quoted = g_shell_quote(tui_sandbox_root);
	line = g_strdup_printf("rm -rf %s", quoted);
	g_spawn_command_line_sync(line, NULL, NULL, NULL, NULL);
	g_clear_pointer(&tui_sandbox_root, g_free);
}

static inline void
tui_sandbox_enter(void)
{
	static const gchar * const NAMES[][2] = {
		{ "HOME", "home" }, { "XDG_STATE_HOME", "state" }, { "XDG_CONFIG_HOME", "config" },
		{ "XDG_DATA_HOME", "data" }, { "XDG_CACHE_HOME", "cache" }
	};
	static const gchar * const GONE[] = { "AI_PROVIDER", "NO_COLOR", "AI_TUI_THEME", "AI_TUI_IMAGES", "AI_TUI_NOTIFY",
		"SSH_TTY", "SSH_CONNECTION", "ANTHROPIC_API_KEY", "CLAUDE_API_KEY", "OPENAI_API_KEY", "GEMINI_API_KEY",
		"XAI_API_KEY", "GROK_API_KEY", "HERDR_ENV", "TMUX", "TMUX_PANE" };
	guint i;

	tui_sandbox_root = g_dir_make_tmp("ai-tui-sandbox-XXXXXX", NULL);
	g_assert_nonnull(tui_sandbox_root);
	for (i = 0; i < G_N_ELEMENTS(NAMES); i++)
	{
		g_autofree gchar *path = g_build_filename(tui_sandbox_root, NAMES[i][1], NULL);

		g_assert_cmpint(g_mkdir_with_parents(path, 0700), ==, 0);
		g_setenv(NAMES[i][0], path, TRUE);
	}
	for (i = 0; i < G_N_ELEMENTS(GONE); i++)
		g_unsetenv(GONE[i]);
	g_setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/ai-tui-test-bus", TRUE);
	g_setenv("AI_GLIB_NO_UPDATE_CHECK", "1", TRUE);
	atexit(tui_sandbox_remove);
}
