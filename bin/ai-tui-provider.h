/*
 * ai-tui-provider.h - From the command line to a provider
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Options that shape a provider, and where the first prompt comes from.
 */

#pragma once

#include "ai-tui-app.h"

/*
 * Parse a --set value into whatever type the property wants.
 *
 * The same conversions `ai --set` performs; an unparseable value is an
 * error rather than a silent zero, because a run that quietly ignored the
 * bound you asked for is worse than one that refuses to start.
 */
static gboolean
value_from_string(GValue *value, GParamSpec *pspec, const gchar *text)
{
	GType type = G_PARAM_SPEC_VALUE_TYPE(pspec);
	gchar *end = NULL;

	g_value_init(value, type);

	if (type == G_TYPE_STRING)
	{
		g_value_set_string(value, text);
		return TRUE;
	}

	if (type == G_TYPE_BOOLEAN)
	{
		if (g_ascii_strcasecmp(text, "true") == 0 ||
			g_ascii_strcasecmp(text, "yes") == 0 ||
			g_ascii_strcasecmp(text, "on") == 0 ||
			g_strcmp0(text, "1") == 0)
		{
			g_value_set_boolean(value, TRUE);
			return TRUE;
		}

		if (g_ascii_strcasecmp(text, "false") == 0 ||
			g_ascii_strcasecmp(text, "no") == 0 ||
			g_ascii_strcasecmp(text, "off") == 0 ||
			g_strcmp0(text, "0") == 0)
		{
			g_value_set_boolean(value, FALSE);
			return TRUE;
		}

		return FALSE;
	}

	if (type == G_TYPE_INT || type == G_TYPE_UINT ||
		type == G_TYPE_INT64 || type == G_TYPE_UINT64)
	{
		gint64 parsed = g_ascii_strtoll(text, &end, 10);

		if (end == text || *end != '\0')
		{
			return FALSE;
		}

		if (type == G_TYPE_INT)        g_value_set_int(value, (gint)parsed);
		else if (type == G_TYPE_UINT)  g_value_set_uint(value, (guint)parsed);
		else if (type == G_TYPE_INT64) g_value_set_int64(value, parsed);
		else                           g_value_set_uint64(value, (guint64)parsed);

		return TRUE;
	}

	if (type == G_TYPE_DOUBLE || type == G_TYPE_FLOAT)
	{
		gdouble parsed = g_ascii_strtod(text, &end);

		if (end == text || *end != '\0')
		{
			return FALSE;
		}

		if (type == G_TYPE_DOUBLE) g_value_set_double(value, parsed);
		else                       g_value_set_float(value, (gfloat)parsed);

		return TRUE;
	}

	return FALSE;
}

/* Apply --set NAME=VALUE by GObject property, as `ai` does; @initial: to
 * the provider the program begins with. */
static gboolean
apply_property_overrides(GObject *provider, gboolean initial, GError **error)
{
	gsize i;

	if (opt_set == NULL)
	{
		return TRUE;
	}

	for (i = 0; opt_set[i] != NULL; i++)
	{
		g_auto(GStrv) parts = g_strsplit(opt_set[i], "=", 2);
		const gchar *name = parts[0];
		const gchar *value = parts[1] != NULL ? parts[1] : "true";
		GParamSpec *pspec;

		/* Another session is not that one, and another provider may not
		 * have what was set on the first. */
		if (!initial && (g_str_equal(name, "session-id") || g_str_equal(name, "continue-session")))
			continue;
		pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(provider), name);
		if (!initial && pspec == NULL)
			continue;

		if (pspec == NULL)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
						"%s has no property '%s'",
						G_OBJECT_TYPE_NAME(provider), name);
			return FALSE;
		}

		if (!(pspec->flags & G_PARAM_WRITABLE))
		{
			g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
						"property '%s' is read-only", name);
			return FALSE;
		}

		{
			GValue parsed = G_VALUE_INIT;

			if (!value_from_string(&parsed, pspec, value))
			{
				g_value_unset(&parsed);
				g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
							"cannot parse '%s' for property '%s'", value, name);
				return FALSE;
			}

			g_object_set_property(provider, name, &parsed);
			g_value_unset(&parsed);
		}
	}

	return TRUE;
}

/* Sets a property only where the provider has one of that name and type. */
static void
set_if_any(GObject *object, const gchar *name, gconstpointer value)
{
	GParamSpec *pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(object), name);

	if (pspec == NULL)
		return;
	if (G_PARAM_SPEC_VALUE_TYPE(pspec) == G_TYPE_BOOLEAN)
		g_object_set(object, name, GPOINTER_TO_INT(value), NULL);
	else if (G_PARAM_SPEC_VALUE_TYPE(pspec) == G_TYPE_STRING)
		g_object_set(object, name, value, NULL);
}

/* Whether this run has a person at a terminal to ask. */
static gboolean
is_interactive_run(void)
{
	return opt_dump == NULL && !opt_dry_run && !opt_launch && !opt_launch_cmd && !opt_launch_cmd_print &&
		!opt_mcp_server && isatty(STDOUT_FILENO);
}

static GObject *
build_provider_named(const gchar *name, const gchar *model, gboolean initial, GError **error)
{
	g_autoptr(AiConfig) config = ai_config_new();
	g_autofree gchar *resolved_name = NULL;
	g_autofree gchar *resolved_model = NULL;
	GObject *provider;

	/* Startup alone consults app defaults; runtime switches start native. */
	if (initial)
	{
		/* Omission must behave exactly like -p default -m default, including
		 * bypassing the library's legacy AI_PROVIDER fallback. */
		if (!ai_provider_factory_resolve_name(config, "ai-tui", name != NULL ? name : "default",
		                                      model != NULL ? model : "default",
		                                      &resolved_name, &resolved_model, error))
			return NULL;
		name = resolved_name;
		model = resolved_model;
		if (opt_launch || opt_launch_cmd || opt_launch_cmd_print)
			name = ai_launch_provider_name(name);
	}
	/* A preset takes its model on its command line, so it is given at birth. */
	provider = ai_provider_factory_new_with_model(name, model, opt_effort, config, error);
	if (provider == NULL)
		return NULL;

	if (AI_IS_CLIENT(provider))
	{
		if (initial && opt_system != NULL)
			ai_client_set_system_prompt(AI_CLIENT(provider), opt_system);
		ai_client_set_max_tokens(AI_CLIENT(provider), opt_max_tokens);
	}
	else if (AI_IS_CLI_CLIENT(provider))
	{
		AiCliClient *c = AI_CLI_CLIENT(provider);

		/* No deadline, across runtime switches too; --set overrides it. */
		ai_cli_client_set_process_timeout_ms(c, 0);
		if (initial && opt_system != NULL)
			ai_cli_client_set_system_prompt(c, opt_system);
		if (opt_effort != NULL)
			ai_cli_client_set_effort_level(c, opt_effort);
		ai_cli_client_set_max_tokens(c, opt_max_tokens);
	}

	/*
	 * With somebody there to answer: claude keeps its input open for words
	 * that come during a turn, codex speaks the protocol that can ask, and
	 * each keeps its process between turns.  --set turns any of them off.
	 */
	if (is_interactive_run())
	{
		set_if_any(provider, "steerable", GINT_TO_POINTER(TRUE));
		set_if_any(provider, "keep-process", GINT_TO_POINTER(TRUE));
		if (AI_IS_CODEX_CLI_CLIENT(provider))
			set_if_any(provider, "transport", "app-server");
		/* This terminal can be lent to an agent's own sign-in. */
		set_if_any(provider, "terminal-auth", GINT_TO_POINTER(TRUE));
	}

	/*
	 * A provider switch deliberately does not inherit a native session.
	 * ai_conversation_set_provider() clears one even if a caller supplied a
	 * preconfigured object; only startup honors --continue.
	 */
	if (initial && opt_continue)
		set_if_any(provider, "continue-session", GINT_TO_POINTER(TRUE));
	/* With a terminal the access mode says it; see session_new(). */
	if (opt_skip_permissions && !is_interactive_run())
		set_if_any(provider, "skip-permissions", GINT_TO_POINTER(TRUE));

	if (!apply_property_overrides(provider, initial, error))
	{
		g_object_unref(provider);
		return NULL;
	}

	/* Wrapped CLI hooks must not replace ai-tui's pane authority or persist
	 * a native CLI session that would restore into a different application.
	 * Preserve all other child environment and leave native launch modes alone. */
	if (AI_IS_CLI_CLIENT(provider) && !opt_no_herdr && !opt_dry_run &&
		!opt_launch && !opt_launch_cmd && !opt_launch_cmd_print &&
		ai_tui_herdr_detect(g_getenv("HERDR_ENV"),
			g_getenv("HERDR_SOCKET_PATH"), g_getenv("HERDR_PANE_ID")))
	{
		ai_cli_client_set_env(AI_CLI_CLIENT(provider), "HERDR_ENV", "0");
		ai_cli_client_set_env(AI_CLI_CLIENT(provider), "HERDR_PANE_ID", "");
	}

	return provider;
}

static GObject *
build_provider(GError **error)
{
	return build_provider_named(opt_provider, opt_model, TRUE, error);
}

/*
 * Leftover argv after option parsing, joined with spaces.
 *
 * `--` is skipped if g_option_context_parse() left it in place. Same
 * rule `ai` and the launch modes use, so `ai-tui -- -p is a prompt`
 * does not become a provider flag.
 */
static gchar *
remaining_args_prompt(gint argc, gchar **argv)
{
	gint first;

	first = argc > 1 && g_str_equal(argv[1], "--") ? 2 : 1;
	if (argc <= first)
		return NULL;

	return g_strjoinv(" ", &argv[first]);
}

/*
 * Read all of stdin into a newly-allocated NUL-terminated string.
 * Returns an empty string on EOF with no data. (transfer full)
 */
static gchar *
read_all_stdin(void)
{
	GString *buf = g_string_new(NULL);
	gchar    chunk[4096];
	gsize    n;

	while ((n = fread(chunk, 1, sizeof chunk, stdin)) > 0)
		g_string_append_len(buf, chunk, n);

	return g_string_free(buf, FALSE);
}

/*
 * Prompt from leftover argv, else stdin when stdin is not a terminal.
 * Same rule as `ai`. Empty input is no prompt. (transfer full)
 *
 * Never called for --launch: the native CLI owns stdin.
 */
static gchar *
resolve_prompt(gint argc, gchar **argv)
{
	g_autofree gchar *from_argv = remaining_args_prompt(argc, argv);

	if (from_argv != NULL && from_argv[0] != '\0')
		return (gchar *)g_steal_pointer(&from_argv);

	if (!isatty(STDIN_FILENO))
	{
		gchar *from_stdin = read_all_stdin();

		if (from_stdin != NULL)
			g_strchomp(from_stdin);
		if (from_stdin != NULL && from_stdin[0] == '\0')
		{
			g_free(from_stdin);
			return NULL;
		}
		return from_stdin;
	}

	return NULL;
}

/*
 * Point fd 0 at the controlling terminal after a piped prompt.
 *
 * fread() has already drained the pipe. freopen() closes that fd and
 * opens /dev/tty as stdin, which is what ncurses and
 * g_unix_fd_add(STDIN_FILENO) then read. Fails with no controlling
 * terminal (cron, ssh -T).
 *
 * Callers must also require isatty(STDOUT_FILENO). Otherwise a test or
 * `echo p | ai-tui > out` would steal the developer's terminal via
 * /dev/tty while stdout is still a pipe.
 */
static gboolean
attach_stdin_to_tty(void)
{
	return freopen("/dev/tty", "r", stdin) != NULL
		&& isatty(STDIN_FILENO);
}
