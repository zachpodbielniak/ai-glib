/*
 * ai-tui.c - A terminal agent harness over AiConversation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What a conversation is, how tool calls group, what a key is called and
 * what may be done without asking are the library's.  What needs no
 * terminal of this program's own is in tui/.  This file has the options,
 * the start and the end; each other part is a bin/ai-tui-*.h with one job:
 *
 *   app         the program and its sessions, as data
 *   term        modes, colours, text on the screen, the clipboard
 *   provider    from the command line to a provider
 *   sessions    making, opening, saving, switching, the list
 *   send        from a draft to a turn, the queue, steering
 *   asks        what waits for an answer
 *   pages       the host of the pages in tui/
 *   pickers     what the minibuffer asks
 *   actions     what each named action does
 *   commands    what the slash commands print
 *   loops       /loop and /goal
 *   workspace   the registry, tmux, the dashboard
 *   draw, keys  the screen, and who a key belongs to
 */

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>
#include <sys/file.h>
#include <sys/ioctl.h>

/*
 * The wide-character curses API (wget_wch, unget_wch, wint_t) is asked for
 * explicitly rather than left to feature-test macros: Fedora's ncursesw.pc
 * passes -D_XOPEN_SOURCE=600, which turns it on, while FreeBSD's passes
 * nothing, leaving those functions undeclared. wchar.h supplies wint_t,
 * which glibc's headers pull in indirectly and FreeBSD's do not.
 */
#define NCURSES_WIDECHAR (1)
#include <ncurses.h>
#include <glib-unix.h>

/* ================================================================
 * Options
 * ================================================================ */

static gchar    *opt_provider = NULL;
static gchar    *opt_model = NULL;
static gchar    *opt_system = NULL;
static gchar    *opt_effort = NULL;
static gchar    *opt_dump = NULL;
static gchar   **opt_set = NULL;
static gint      opt_max_tokens = 4096;
static gint      opt_width = 0;
static gboolean  opt_no_stream = FALSE;
static gboolean  opt_continue = FALSE;
static gboolean  opt_skip_permissions = FALSE;
static gboolean  opt_plan = FALSE;
static gboolean  opt_local_tools = FALSE;
static gboolean  opt_yes = FALSE;
static gboolean  opt_dry_run = FALSE;
static gboolean  opt_no_expand = FALSE;
static gboolean  opt_no_agents = FALSE;
static gboolean  opt_no_herdr = FALSE;
static gboolean opt_dashboard = FALSE;
static gboolean opt_no_dashboard = FALSE;
static gboolean opt_no_tmux_titles = FALSE;
static gchar *opt_workspace_session = NULL;
static gboolean  opt_version = FALSE;
static gboolean  opt_license = FALSE;
static gboolean  opt_launch = FALSE;
static gboolean  opt_launch_cmd = FALSE;
static gboolean  opt_launch_cmd_print = FALSE;
static gchar *opt_theme = NULL;
static gboolean opt_list_themes = FALSE;
static gboolean opt_no_animation = FALSE;
static gboolean opt_no_coalesce = FALSE;
static gint opt_queue_limit = 32;
static gboolean opt_resume = FALSE;
static gchar *opt_thread = NULL;
static gboolean opt_list_keys = FALSE;
static gboolean opt_no_setup = FALSE;

static const GOptionEntry option_entries[] = {
	{ "resume", 'r', 0, G_OPTION_ARG_NONE, &opt_resume, "Open the last session of this directory, draft and all", NULL },
	{ "thread", 0, 0, G_OPTION_ARG_STRING, &opt_thread, "Open a saved session by its id", "ID" },
	{ "list-keys", 0, 0, G_OPTION_ARG_NONE, &opt_list_keys, "List every action with its keys, and exit", NULL },
	{ "no-setup", 0, 0, G_OPTION_ARG_NONE, &opt_no_setup, "Do not ask the first-run questions", NULL },
    { "dashboard", 0, 0, G_OPTION_ARG_NONE, &opt_dashboard, "Open the project dashboard", NULL },
    { "no-dashboard", 0, 0, G_OPTION_ARG_NONE, &opt_no_dashboard, "Open a conversation instead of the configured dashboard", NULL },
    { "no-tmux-titles", 0, 0, G_OPTION_ARG_NONE, &opt_no_tmux_titles, "Leave tmux titles unchanged", NULL },
    { "workspace-session", 0, 0, G_OPTION_ARG_STRING, &opt_workspace_session, "Resume a disconnected dashboard session", "UUID" },
	{ "no-coalesce", 0, 0, G_OPTION_ARG_NONE, &opt_no_coalesce,
	  "Send queued follow-ups as separate turns", NULL },
	{ "queue-limit", 0, 0, G_OPTION_ARG_INT, &opt_queue_limit,
	  "Maximum queued follow-ups (1–4096, default 32)", "N" },
	{ "no-herdr", 0, 0, G_OPTION_ARG_NONE, &opt_no_herdr,
	  "Disable automatic herdr pane lifecycle reporting", NULL },
	{ "theme", 0, 0, G_OPTION_ARG_STRING, &opt_theme, "Terminal theme (overrides AI_TUI_THEME and NO_COLOR)", "NAME" },
	{ "list-themes", 0, 0, G_OPTION_ARG_NONE, &opt_list_themes, "List terminal themes without loading a provider", NULL },
	{ "no-animation", 0, 0, G_OPTION_ARG_NONE, &opt_no_animation, "Disable decorative motion (elapsed time still updates)", NULL },
    { "provider", 'p', 0, G_OPTION_ARG_STRING, &opt_provider,
      "Provider: claude, openai, gemini, grok, ollama, claude-code, "
      "claude-tmux, opencode, grok-build, antigravity (agy), cursor, codex-cli, "
      "pi, copilot, kiro, muse-code, fx "
      "(omitted/default: saved ai-tui defaults)", "NAME" },
    { "model", 'm', 0, G_OPTION_ARG_STRING, &opt_model,
      "Model id (omitted/default: matching ai-tui saved model, else native)", "MODEL" },
    { "system", 's', 0, G_OPTION_ARG_STRING, &opt_system,
      "System prompt", "TEXT" },
    { "effort", 0, 0, G_OPTION_ARG_STRING, &opt_effort,
      "Reasoning effort: low, medium, high, xhigh, max", "LEVEL" },
    { "max-tokens", 0, 0, G_OPTION_ARG_INT, &opt_max_tokens,
      "Maximum tokens per response (default 4096)", "N" },
    { "no-stream", 0, 0, G_OPTION_ARG_NONE, &opt_no_stream,
      "Wait for each whole turn instead of streaming it", NULL },
    { "continue", 'c', 0, G_OPTION_ARG_NONE, &opt_continue,
      "Continue the provider's most recent session", NULL },
    { "plan", 0, 0, G_OPTION_ARG_NONE, &opt_plan,
      "Start in plan mode: research without implementing", NULL },
    { "skip-permissions", 0, 0, G_OPTION_ARG_NONE, &opt_skip_permissions,
      "Full access: nothing is asked", NULL },
    { "local-tools", 0, 0, G_OPTION_ARG_NONE, &opt_local_tools,
      "Run tools in this process (HTTP providers only)", NULL },
    { "yes", 'y', 0, G_OPTION_ARG_NONE, &opt_yes,
      "Approve every local tool call without asking", NULL },
    { "set", 0, 0, G_OPTION_ARG_STRING_ARRAY, &opt_set,
      "Set a provider property (repeatable)", "PROP=VALUE" },
    { "no-expand", 0, 0, G_OPTION_ARG_NONE, &opt_no_expand,
      "Send input verbatim: no @ mentions, no / commands", NULL },
    { "no-agents", 0, 0, G_OPTION_ARG_NONE, &opt_no_agents,
      "Do not let the model start background agents", NULL },
    { "dump", 0, 0, G_OPTION_ARG_STRING, &opt_dump,
      "Run one prompt without a terminal and print the transcript", "PROMPT" },
    { "width", 0, 0, G_OPTION_ARG_INT, &opt_width,
      "Wrap width for --dump (0 for none)", "N" },
    { "dry-run", 0, 0, G_OPTION_ARG_NONE, &opt_dry_run,
      "Print the command a CLI provider would run, then exit", NULL },
	{ "launch", 0, 0, G_OPTION_ARG_NONE, &opt_launch,
	  "Open the provider's native interactive CLI instead of this harness", NULL },
	{ "launch-cmd", 0, 0, G_OPTION_ARG_NONE, &opt_launch_cmd,
	  "Print the native interactive CLI command without running it", NULL },
	{ "launch-cmd-print", 0, 0, G_OPTION_ARG_NONE, &opt_launch_cmd_print,
	  "Print the native plain-text noninteractive command without running it", NULL },
    { "version", 'v', 0, G_OPTION_ARG_NONE, &opt_version,
      "Print the version and exit", NULL },
    { "license", 0, 0, G_OPTION_ARG_NONE, &opt_license,
      "Print licensing information and exit", NULL },
    { NULL, 0, 0, 0, NULL, NULL, NULL }
};

#include <ai-glib.h>
#include "core/ai-quota.h"
#include "core/ai-updater.h"

#include "ai-tui-app.h"
#include "ai-decide-options.h"
#include "ai-launch.h"
#include "ai-mcp-options.h"
#include "ai-tui-term.h"
#include "ai-tui-history.h"
#include "ai-tui-panel.h"
#include "ai-tui-images.h"
#include "ai-tui-provider.h"
#include "ai-tui-commands.h"
#include "ai-tui-update.h"
#include "ai-tui-completion.h"
#include "ai-tui-send.h"
#include "ai-tui-loops.h"
#include "ai-tui-sessions.h"
#include "ai-tui-workspace.h"
#include "ai-tui-asks.h"
#include "ai-tui-pages.h"
#include "ai-tui-graphics.h"
#include "ai-tui-pickers.h"
#include "ai-tui-project.h"
#include "ai-tui-voice.h"
#include "ai-tui-actions.h"
#include "ai-tui-draw.h"
#include "ai-tui-keys.h"
#include "ai-tui-setup.h"

/* The longest the exit waits for servers, agents and files. */
#define EXIT_WAIT_US (10 * G_USEC_PER_SEC)

static void
on_usage_changed(gpointer data)
{
	app_schedule_redraw(data);
}

static void
on_minibuffer_changed(AiMinibuffer *minibuffer, gpointer user_data)
{
	App *app = user_data;

	if (ai_minibuffer_get_state(minibuffer) != AI_MINIBUFFER_PROMPT)
		app->mini_secret = FALSE;
	app_schedule_redraw(app);
}

/* ================================================================
 * Options that end the program, and --dry-run
 * ================================================================ */

static gint
check_options(void)
{
	if (opt_dashboard && opt_no_dashboard)
	{
		g_printerr("ai-tui: choose --dashboard or --no-dashboard\n");
		return 2;
	}
	if (opt_queue_limit < 1 || opt_queue_limit > 4096)
	{
		g_printerr("--queue-limit must be between 1 and 4096\n");
		return 1;
	}
	if (opt_plan && (opt_launch || opt_launch_cmd || opt_launch_cmd_print || opt_mcp_server))
	{
		g_printerr("--plan requires an ai-tui conversation; it cannot be combined with native launch or --mcp-server\n");
		return 1;
	}
	if (opt_launch + opt_launch_cmd + opt_launch_cmd_print > 1 ||
	    ((opt_launch || opt_launch_cmd || opt_launch_cmd_print) &&
	     (opt_dump != NULL || opt_dry_run || opt_local_tools || opt_yes)))
	{
		g_printerr("ai-tui: choose one launch mode; it cannot be combined with dump, dry-run, or local-tool modes\n");
		return 2;
	}
	return -1;
}

/* The command line wins, then AI_TUI_THEME, then the setting.  NO_COLOR
 * takes the colours out of any but the one the command line names. */
static gint
choose_theme(App *app)
{
	const gchar *name = opt_theme != NULL ? opt_theme : g_getenv("AI_TUI_THEME");

	app->theme = ai_theme_get(0);
	theme_off = opt_theme == NULL && g_getenv("NO_COLOR") != NULL;
	if (name == NULL || *name == '\0')
	{
		name = ai_config_get_theme(app->config, "ai-tui");
		if (name != NULL && ai_theme_find(name, NULL) != NULL)
			app->theme = ai_theme_find(name, NULL);
		return -1;
	}
	if (ai_theme_find(name, NULL) == NULL)
	{
		g_printerr("ai-tui: unknown theme '%s'; use --list-themes\n", name);
		return 2;
	}
	app->theme = ai_theme_find(name, NULL);
	return -1;
}

/*
 * What a CLI provider would run.  Through the build_argv vtable, so it
 * covers every one without this file knowing their names.
 */
static void
dry_run(GObject *provider, const gchar *prompt)
{
	AiCliClientClass *klass;
	g_autoptr(AiMessage) message = ai_message_new_user(opt_dump != NULL ? opt_dump : prompt != NULL ? prompt : "(prompt)");
	g_autoptr(GList) messages = g_list_append(NULL, message);
	g_auto(GStrv) command = NULL;
	g_autofree gchar *resolved = NULL;
	gsize i;

	if (!AI_IS_CLI_CLIENT(provider))
	{
		g_print("%s is an HTTP provider; there is no command to show.\n", ai_provider_get_name(AI_PROVIDER(provider)));
		return;
	}
	klass = AI_CLI_CLIENT_GET_CLASS(provider);
	if (klass->build_argv == NULL)
	{
		g_print("%s does not build a command line.\n", G_OBJECT_TYPE_NAME(provider));
		return;
	}
	command = klass->build_argv(AI_CLI_CLIENT(provider), messages, opt_system, opt_max_tokens, !opt_no_stream);
	resolved = ai_cli_client_resolve_executable(AI_CLI_CLIENT(provider), NULL);
	if (command != NULL && resolved != NULL)
	{
		g_free(command[0]);
		command[0] = g_steal_pointer(&resolved);
	}
	for (i = 0; command != NULL && command[i] != NULL; i++)
		g_print("%s%s", i > 0 ? " " : "", command[i]);
	g_print("\n");
}

/* ================================================================
 * Which session the program begins with
 * ================================================================ */

typedef struct
{
	AiWorkSession *work;
	AiThread      *thread;
} Begin;

static AiWorkSession *
find_work(App *app, const gchar *id, GError **error)
{
	g_autoptr(GPtrArray) saved = work_list(app->work_directory, error);
	guint i;

	for (i = 0; saved != NULL && i < saved->len; i++)
		if (g_str_equal(ai_work_session_get_id(g_ptr_array_index(saved, i)), id))
			return g_object_ref(g_ptr_array_index(saved, i));
	return NULL;
}

/* The last one used here that no other program has. */
static gchar *
last_thread_here(App *app, const gchar *native)
{
	g_autolist(AiThread) threads = ai_thread_store_list(app->store, NULL, NULL);
	g_autofree gchar *here = g_get_current_dir();
	AiThread *best = NULL;
	GList *l;

	for (l = threads; l != NULL; l = l->next)
	{
		const gchar *directory = ai_thread_get_field(l->data, "directory");
		gint fd;

		if (native != NULL ? g_strcmp0(ai_thread_get_field(l->data, "native-session-id"), native) != 0
		    : g_strcmp0(directory, here) != 0)
			continue;
		if (best != NULL && ai_thread_get_updated(l->data) <= ai_thread_get_updated(best))
			continue;
		if (ai_thread_get_lifecycle(l->data, g_get_real_time()) == AI_THREAD_ARCHIVED ||
		    ai_thread_is_running(NULL, ai_thread_get_id(l->data)))
			continue;
		fd = claim_session(app->work_directory, ai_thread_get_id(l->data));
		if (fd < 0)
			continue;
		close(fd);
		best = l->data;
	}
	return best != NULL ? g_strdup(ai_thread_get_id(best)) : NULL;
}

/*
 * --thread, --resume and --workspace-session name something saved: its
 * directory becomes the working one and its provider the one in use, both
 * before the provider is built.  The reads here are before the loop runs.
 */
static gint
choose_session(App *app, Begin *begin)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = g_strdup(opt_thread);
	const gchar *directory;

	if (opt_resume && id == NULL)
	{
		id = last_thread_here(app, NULL);
		if (id == NULL)
			g_printerr("ai-tui: no session of this directory to resume; starting a new one\n");
	}
	if (opt_workspace_session != NULL)
	{
		begin->work = find_work(app, opt_workspace_session, &error);
		if (begin->work == NULL || !g_str_equal(work_field(begin->work, "status"), "DISCONNECTED") ||
		    !*work_field(begin->work, "provider-session"))
		{
			g_printerr("ai-tui: session is missing, active, or has no native resume ID\n");
			return 2;
		}
		begin->thread = ai_thread_store_load(app->store, opt_workspace_session, NULL, NULL);
		if (begin->thread != NULL && ai_thread_get_n_blocks(begin->thread) == 0)
			g_clear_object(&begin->thread);
		g_free(opt_provider);
		opt_provider = g_strdup(work_field(begin->work, "provider"));
		g_free(opt_model);
		opt_model = g_strdup(work_field(begin->work, "model"));
		if (g_chdir(work_field(begin->work, "directory")) != 0)
		{
			g_printerr("ai-tui: session working directory is unavailable\n");
			return 2;
		}
		return -1;
	}
	if (id == NULL)
		return -1;
	begin->thread = ai_thread_store_load(app->store, id, NULL, &error);
	if (begin->thread == NULL)
	{
		g_printerr("ai-tui: %s\n", error->message);
		return 2;
	}
	directory = ai_thread_get_field(begin->thread, "directory");
	if (directory != NULL && g_chdir(directory) != 0)
	{
		g_printerr("ai-tui: %s is not available\n", directory);
		return 2;
	}
	if (ai_thread_get_field(begin->thread, "provider") != NULL)
	{
		g_free(opt_provider);
		opt_provider = g_strdup(ai_thread_get_field(begin->thread, "provider"));
		g_free(opt_model);
		opt_model = g_strdup(ai_thread_get_field(begin->thread, "model"));
	}
	return -1;
}

/* ================================================================
 * tmux, notifications
 * ================================================================ */

static void
find_tmux(App *app)
{
	g_auto(GStrv) tmux = g_strsplit(g_getenv("TMUX") != NULL ? g_getenv("TMUX") : "", ",", 3);
	const gchar *pane = g_getenv("TMUX_PANE");
	const gchar *query[] = { "display-message", "-p", "-t", pane, "#{pane_tty}", NULL };
	const gchar *title[] = { "display-message", "-p", "-t", pane, "#{pane_title}", NULL };
	g_autofree gchar *tty = NULL;

	if (tmux[0] == NULL || !g_path_is_absolute(tmux[0]) || !work_pane_valid(pane))
		return;
	/* Nested terminals (herdr's, for one) inherit TMUX and own no pane. */
	tty = work_tmux(tmux[0], query);
	if (tty == NULL || g_strcmp0(tty, ttyname(STDIN_FILENO)) != 0)
		return;
	app->tmux_socket = g_strdup(tmux[0]);
	app->tmux_pane = g_strdup(pane);
	app->original_pane_title = work_tmux(tmux[0], title);
}

static void
on_notifier_terminal(AiNotifier *notifier, const gchar *bytes, gpointer user_data)
{
	fputs(bytes, stdout);
	fflush(stdout);
}

static void
on_notifier_activated(AiNotifier *notifier, const gchar *key, gpointer user_data)
{
	App *app = user_data;

	if (key != NULL && app->running)
		session_open(app, key);
}

/*
 * A desktop's own notifications where there is a desktop; over SSH, and
 * when AI_TUI_NOTIFY says so, the terminal is asked to show one.  The
 * words of a conversation are in none of them unless that was configured.
 */
static void
start_notifier(App *app)
{
	static const AiNotifyKind KINDS[] = { AI_NOTIFY_KIND_NEEDS_YOU, AI_NOTIFY_KIND_FINISHED, AI_NOTIFY_KIND_FAILED,
		AI_NOTIFY_KIND_LIMIT_RESET, AI_NOTIFY_KIND_PULL_REQUEST };
	const gchar *wish = g_getenv("AI_TUI_NOTIFY");
	gboolean remote = g_getenv("SSH_TTY") != NULL || g_getenv("SSH_CONNECTION") != NULL;
	AiNotifyTerminal terminal = g_strcmp0(wish, "bell") == 0 ? AI_NOTIFY_TERMINAL_BELL
		: g_strcmp0(wish, "osc9") == 0 ? AI_NOTIFY_TERMINAL_OSC9
		: g_strcmp0(wish, "osc777") == 0 ? AI_NOTIFY_TERMINAL_OSC777
		: remote && g_strcmp0(wish, "none") != 0 && g_strcmp0(wish, "desktop") != 0 ? AI_NOTIFY_TERMINAL_OSC9 : AI_NOTIFY_TERMINAL_NONE;
	g_auto(GStrv) command = ai_config_dup_notify_command(app->config);
	guint i;

	if (g_strcmp0(wish, "none") == 0)
		return;
	app->notifier = ai_notifier_new();
	g_object_set(app->notifier, "app-name", "ai-tui", "desktop", !remote && (wish == NULL || g_str_equal(wish, "desktop")),
		"terminal", terminal, "tmux", g_getenv("TMUX") != NULL,
		"include-content", ai_config_get_notify_show_content(app->config), NULL);
	for (i = 0; i < G_N_ELEMENTS(KINDS); i++)
		ai_notifier_set_kind_enabled(app->notifier, KINDS[i], ai_config_get_notify(app->config, ai_notify_kind_to_string(KINDS[i])));
	if (command != NULL && command[0] != NULL)
	{
		g_autoptr(GString) line = g_string_new(NULL);

		for (i = 0; command[i] != NULL; i++)
		{
			g_autofree gchar *quoted = g_shell_quote(command[i]);

			g_string_append_printf(line, "%s%s", i > 0 ? " " : "", quoted);
		}
		ai_notifier_set_command(app->notifier, line->str, NULL);
	}
	g_signal_connect(app->notifier, "terminal", G_CALLBACK(on_notifier_terminal), app);
	g_signal_connect(app->notifier, "activated", G_CALLBACK(on_notifier_activated), app);
}

/* ================================================================
 * Beginning and ending
 * ================================================================ */

static void
on_catalog_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;

	ai_model_catalog_load_finish(AI_MODEL_CATALOG(source), result, NULL);
	app->busy_work--;
	app_schedule_redraw(app);
}

static void
on_gui_imported(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;

	ai_thread_store_import_gui_sessions_finish(AI_THREAD_STORE(source), result, NULL);
	app->busy_work--;
	app_reload_threads(app);
}

static void
on_themes_changed(AiThemeRegistry *registry, gpointer user_data)
{
	App *app = user_data;

	/* Changed in place: the pointer is good, its colours are new. */
	if (!app->running || app->suspended)
		return;
	init_colours(app);
	clearok(curscr, TRUE);
	app_schedule_redraw(app);
}

/* First turn from the command line, once the loop runs. */
static gboolean
on_startup_send(gpointer user_data)
{
	session_submit(((App *)user_data)->s, FALSE);
	return G_SOURCE_REMOVE;
}

/* One turn without a terminal: what the whole path does, as text. */
static void
run_dump(App *app, const gchar *prompt)
{
	g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
	g_autofree gchar *text = NULL;
	Session *s = app->s;

	app->loop = loop;
	app->dump_loop = loop;
	/* No file: a one-shot run's goal ends with the run. */
	ai_loop_runner_start(s->loops);
	session_begin(s, prompt, NULL, !opt_no_expand);
	if (app_is_busy(s) || s->decision_pending || app->dump_waiting_models || loop_dump_continues(s))
		g_main_loop_run(loop);
	tui_update_stop(app);
	if (s->decision_cancel != NULL)
		g_cancellable_cancel(s->decision_cancel);
	while (s->decision_pending)
		g_main_context_iteration(NULL, TRUE);
	if (app->mcp_host != NULL)
		ai_mcp_host_stop(app->mcp_host);
	text = ai_transcript_to_text(ai_conversation_get_transcript(s->conversation), (guint)MAX(0, opt_width));
	g_print("%s", text);
}

static gboolean
on_exit_wait(gpointer user_data)
{
	return G_SOURCE_CONTINUE;
}

/*
 * What has to be finished before the process may go: an MCP server whose
 * approval was taken back must be seen to stop, agents' records say
 * whether they were interrupted, and threads are on their way to the disk.
 * With a bound, and with the reason on the screen while it takes time.
 */
static void
finish(App *app, gboolean on_screen)
{
	gint64 began = g_get_monotonic_time();
	guint tick = g_timeout_add(100, on_exit_wait, NULL);
	gboolean told = FALSE;

	while (app->sessions->len > 0)
		session_close(g_ptr_array_index(app->sessions, app->sessions->len - 1));
	app->s = NULL;
	g_cancellable_cancel(app->cancel);
	if (app->search_cancel != NULL)
		g_cancellable_cancel(app->search_cancel);
	while (app->busy_work > 0 || app->alive > 0 || app->launch_pending > 0 || app->title_pending)
	{
		gint64 waited = g_get_monotonic_time() - began;

		if (waited > EXIT_WAIT_US)
		{
			g_debug("leaving with %u answers and %u sessions outstanding", app->busy_work, app->alive);
			app->gave_up = TRUE;
			break;
		}
		if (on_screen && !told && waited > 400 * G_TIME_SPAN_MILLISECOND)
		{
			told = TRUE;
			fill_rect(LINES - 1, 0, 1, COLS, theme_attr(PAIR_SURFACE));
			chrome_text(LINES - 1, 1, COLS - 2, "Closing: waiting for servers, agents and files (at most 10 seconds)", theme_attr(PAIR_SURFACE));
			curs_set(0);
			refresh();
		}
		g_main_context_iteration(NULL, TRUE);
	}
	g_source_remove(tick);
}

static void
app_clear(App *app)
{
	guint i;
	guint *timers[] = { &app->redraw_id, &app->spinner_id, &app->settle_id, &app->interrupt_id, &app->work_timer, &app->threads_id };

	for (i = 0; i < G_N_ELEMENTS(timers); i++)
		if (*timers[i] != 0)
		{
			g_source_remove(*timers[i]);
			*timers[i] = 0;
		}
	g_clear_object(&app->actions);
	g_clear_object(&app->minibuffer);
	g_clear_object(&app->keymap);
	g_clear_object(&app->notifier);
	g_clear_object(&app->index);
	g_clear_object(&app->store);
	g_clear_object(&app->catalog);
	g_clear_object(&app->approvals);
	g_clear_object(&app->attachments);
	g_clear_object(&app->ledger);
	g_clear_object(&app->secrets);
	g_clear_object(&app->generator);
	g_clear_object(&app->config);
	g_clear_object(&app->cancel);
	g_clear_object(&app->search_cancel);
	g_clear_list(&app->threads, g_object_unref);
	g_clear_pointer(&app->items, g_ptr_array_unref);
	g_clear_pointer(&app->item_lines, g_array_unref);
	g_clear_pointer(&app->mini_rows, g_array_unref);
	g_clear_pointer(&app->elsewhere, g_hash_table_unref);
	g_clear_pointer(&app->asks, g_ptr_array_unref);
	g_clear_pointer(&app->sessions, g_ptr_array_unref);
	g_clear_pointer(&app->placements, g_ptr_array_unref);
	g_clear_pointer(&app->next_placements, g_ptr_array_unref);
	g_clear_pointer(&app->work_rows, g_ptr_array_unref);
	g_clear_pointer(&app->input, ai_tui_input_free);
	preview_clear(app);
	g_clear_pointer(&app->voice, g_free);
	g_clear_pointer(&app->pages, g_ptr_array_unref);
	g_free(app->config_path);
	g_free(app->search);
	g_free(app->dropped);
	g_free(app->feedback);
	g_free(app->undo_id);
	g_free(app->pop_out);
	g_free(app->work_directory);
	g_free(app->work_notice);
	g_free(app->original_pane_title);
	g_free(app->tmux_socket);
	g_free(app->tmux_pane);
}

/* The parts that a run without a terminal needs as well. */
static void
app_init(App *app)
{
	memset(app, 0, sizeof *app);
	app->config = ai_config_new();
	app->cancel = g_cancellable_new();
	app->sessions = g_ptr_array_new();
	app->asks = g_ptr_array_new();
	app->mini_rows = g_array_new(FALSE, FALSE, sizeof(gint));
	app->elsewhere = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	app->work_directory = ai_work_session_default_directory();
	app->sel_anchor_row = -1;
	app->link_first_row = app->link_last_row = -1;
	app->focused = TRUE;
	app->show_sidebar = TRUE;
	app->show_panel = TRUE;
	app->approve_all = opt_yes;
	app->usage.changed = on_usage_changed;
	app->usage.user_data = app;
	app->keymap = ai_keymap_new_from_config(app->config, "ai-tui", AI_KEYMAP_FRONTEND_TERMINAL);
	app->minibuffer = ai_minibuffer_new();
	ai_minibuffer_set_which_key_delay(app->minibuffer, ai_config_get_which_key_delay(app->config, "ai-tui"));
	app->actions = ai_actions_new(app->minibuffer, app->keymap);
	voice_init(app);
	pages_init(app);
	actions_init(app);
}

static gint
run_terminal(App *app, Begin *begin, const gchar *prompt)
{
	AiThemeRegistry *themes = ai_theme_registry_get_default();
	struct termios keys;
	gboolean first_run = FALSE;
	guint i;

	/* Shells may export their own stale LINES/COLUMNS into a new pane. */
	use_env(FALSE);
	use_tioctl(TRUE);
	initscr();
	init_colours(app);
	cbreak();
	noecho();
	nonl();
	app->input = ai_tui_input_new();
	if (tcgetattr(STDIN_FILENO, &keys) == 0)
		ai_tui_input_set_erase(app->input, keys.c_cc[VERASE]);
	term_keys_raw();
	term_modes(TRUE);
	term_catch_stderr();
	graphics_init(app);

	app->running = TRUE;
	app->loop = g_main_loop_new(NULL, FALSE);
	app->intro_started = g_get_monotonic_time();
	app->focused = TRUE;
	g_signal_connect(app->minibuffer, "changed", G_CALLBACK(on_minibuffer_changed), app);
	g_signal_connect(app->minibuffer, "input-changed", G_CALLBACK(on_minibuffer_input), app);

	g_unix_fd_add(STDIN_FILENO, G_IO_IN | G_IO_HUP | G_IO_ERR, on_key, app);
	g_unix_signal_add(SIGWINCH, on_resize, app);
	g_unix_signal_add(SIGINT, on_sigint, app);

	start_notifier(app);
	ai_theme_registry_set_watching(themes, TRUE);
	g_signal_connect(themes, "changed", G_CALLBACK(on_themes_changed), app);

	/* Every start: sessions of an older ai-gui become threads; then the
	 * list, and word of what others write. */
	ai_thread_store_watch(app->store, NULL);
	g_signal_connect(app->store, "thread-changed", G_CALLBACK(on_store_changed), app);
	g_signal_connect(app->store, "thread-split", G_CALLBACK(on_store_split), app);
	app->busy_work++;
	ai_thread_store_import_gui_sessions_async(app->store, NULL, app->cancel, on_gui_imported, app);
	app_reload_threads(app);
	app->busy_work++;
	ai_model_catalog_load_async(app->catalog, app->cancel, on_catalog_loaded, app);

	app->work_timer = g_timeout_add_seconds(3, work_tick, app);
	if (g_getenv("AI_LSP") == NULL)
		g_setenv("AI_LSP", "auto", FALSE);
	/* The library stays off unless this frontend asks. */
	ai_view_text_block_set_semantic_highlight(TRUE);

	if (app->s->watching)
		watch_look(app->s);
	else
	{
		session_bind_checkpoints(app->s);
		session_start_mcp(app->s);
		session_claim(app->s);
		work_claim_pane(app, app->s);
	}
	if (app->dashboard)
		work_refresh(app);
	app_redraw(app);
	if (!app->s->watching)
	{
		loop_open(app->s);
		ai_loop_runner_start(app->s->loops);
	}
	if (ai_interactive_get_refusal(AI_INTERACTIVE(app->s->conversation)) != NULL &&
	    ai_conversation_get_access_mode(app->s->conversation) != AI_PERMISSION_MODE_DEFAULT)
		app_message(app, "%s", ai_interactive_get_refusal(AI_INTERACTIVE(app->s->conversation)));
	if (prompt != NULL && prompt[0] != '\0')
		g_idle_add(on_startup_send, app);
	else if (begin->thread == NULL && !opt_no_setup && opt_provider == NULL && g_getenv("AI_PROVIDER") == NULL)
	{
		/* No file of anybody's: an image that ships one has chosen. */
		g_autofree gchar *seen = setup_dup_mark();

		first_run = !g_file_test(app->config_path, G_FILE_TEST_EXISTS) && !g_file_test(seen, G_FILE_TEST_EXISTS) &&
			!g_file_test(AI_CONFIG_ADMIN_DIR "/" AI_CONFIG_FILENAME, G_FILE_TEST_EXISTS) &&
			!g_file_test(AI_CONFIG_SYSTEM_DIR "/" AI_CONFIG_FILENAME, G_FILE_TEST_EXISTS);
	}
	if (first_run)
		setup_begin(app);
	tui_update_start(app);
	g_main_loop_run(app->loop);

	/* Nothing draws or starts a turn from here on. */
	app->running = FALSE;
	if (ai_minibuffer_get_state(app->minibuffer) == AI_MINIBUFFER_PROMPT)
		ai_minibuffer_cancel(app->minibuffer);
	while (app->pages->len > 0)
		g_ptr_array_remove_index(app->pages, app->pages->len - 1);
	if (app->s->registered)
		work_title_update(app, TRUE);
	for (i = 0; app->title_pending && i < 100; i++)
		g_main_context_iteration(NULL, TRUE);
	tui_update_stop(app);
	ai_tui_scripts_stop_all();
	voice_stop(app);
	ai_quota_stop(&app->usage);
	ai_quota_drain(&app->usage);
	ai_quota_clear(&app->usage);
	ai_theme_registry_set_watching(themes, FALSE);
	g_signal_handlers_disconnect_by_data(themes, app);
	if (app->mcp_host != NULL)
		ai_mcp_host_stop(app->mcp_host);
	finish(app, TRUE);
	if (app->images_shown && app->graphics == AI_TUI_GRAPHICS_KITTY)
		fputs(AI_TUI_KITTY_HIDE_ALL, stdout);
	term_modes(FALSE);
	endwin();
	term_release_stderr();
	g_main_loop_unref(app->loop);
	app->loop = NULL;
	return 0;
}

int
main(int argc, char *argv[])
{
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *prompt = NULL;
	g_autoptr(AiTuiHerdr) herdr = NULL;
	g_autoptr(GObject) provider = NULL;
	AiMcpHost *mcp_host __attribute__((cleanup(mcp_cleanup))) = NULL;
	Begin begin = { NULL, NULL };
	App app;
	gint status;
	Claims claims = { -1, -1, FALSE, FALSE };
	gboolean one_shot;

	setlocale(LC_ALL, "");

	context = g_option_context_new("[PROMPT] - a terminal agent harness");
	g_option_context_add_main_entries(context, option_entries, NULL);
	g_option_context_add_main_entries(context, mcp_option_entries, NULL);
	g_option_context_set_summary(context,
		"Drives any ai-glib provider from a terminal, showing prose,\n"
		"reasoning and grouped tool calls as they happen.");
	g_option_context_set_description(context,
		"Examples:\n  ai --setup                 # configure ai-tui independently\n"
		"  ai-tui --resume            # go on with the last session here\n"
		"  ai-tui --list-keys         # every action and its keys\n"
		"  ai-tui --mcp-tools todo_write,agent_spawn,agent_status,agent_result\n"
		"  ai-tui --mcp-server --mcp-all-tools --mcp-no-inject\n"
		"  ai-tui -p default -m default\n"
		"  ai-tui \"review the diff\"\n"
		"  echo \"review the diff\" | ai-tui\n\n"
		"  ai-tui --launch -p claude -m opus\n"
		"  ai-tui --launch-cmd-print -p default -m default \"hello\"\n\n"
		"Prompt: leftover arguments, else stdin when it is not a terminal.\n"
		"A piped prompt on a terminal is the first turn; without a terminal,\n"
		"one turn is printed as --dump does.\n"
		"Omitted provider: AI_PROVIDER, then ai-tui defaults, then Claude.\n"
		"Explicit default bypasses AI_PROVIDER. Omitted/default model uses the\n"
		"saved ai-tui model only for its matching provider, otherwise native.\n"
		"ai and library defaults do not affect ai-tui; runtime switches start native.\n\n"
		"Environment: AI_TUI_THEME, NO_COLOR, VISUAL/EDITOR, AI_TUI_IMAGES\n"
		"(auto, kitty, sixel, none), AI_TUI_NOTIFY (desktop, bell, osc9, osc777, none).");

	if (!g_option_context_parse(context, &argc, &argv, &error))
	{
		g_printerr("ai-tui: %s\n", error->message);
		return 1;
	}
	status = mcp_early(argc, argv[0], opt_launch || opt_launch_cmd || opt_launch_cmd_print ||
		(opt_mcp_server && (opt_dump != NULL || opt_dry_run)), &error);
	if (status >= 0)
	{
		if (error != NULL)
			g_printerr("ai-tui: %s\n", error->message);
		return status;
	}
	if (opt_version)
	{
		g_autofree gchar *summary = ai_build_info_dup_summary();

		g_print("ai-tui %s\n", summary);
		return 0;
	}
	if (opt_license)
	{
		g_print("ai-tui, part of ai-glib.\n"
			"Copyright (C) 2026\n"
			"SPDX-License-Identifier: AGPL-3.0-or-later\n");
		return 0;
	}
	status = check_options();
	if (status >= 0)
		return status;

	ai_theme_registry_load(ai_theme_registry_get_default());

	/* Agents a person chose in ai-gui are providers by name here as well. */
	{
		g_autoptr(GError) unread = NULL;

		if (!ai_acp_presets_load_kept(&unread))
			g_printerr("ai-tui: %s\n", unread->message);
	}
	if (opt_list_themes)
	{
		guint i;

		for (i = 0; i < ai_theme_count(); i++)
			g_print("%s%s\n", ai_theme_get(i)->name, i == 0 ? " (default)" : "");
		return 0;
	}
	app_init(&app);
	if (opt_list_keys)
	{
		print_keys(&app);
		app_clear(&app);
		return 0;
	}
	status = choose_theme(&app);
	if (status < 0)
	{
		app.store = ai_thread_store_new(NULL);
		status = choose_session(&app, &begin);
	}
	if (status >= 0)
	{
		app_clear(&app);
		return status;
	}

	provider = build_provider(&error);
	if (provider == NULL)
	{
		g_printerr("ai-tui: %s\n", error->message);
		app_clear(&app);
		return 1;
	}
	if (AI_IS_CLI_CLIENT(provider))
	{
		const gchar *native = begin.thread != NULL ? ai_thread_get_field(begin.thread, "native-session-id")
			: begin.work != NULL ? work_field(begin.work, "provider-session") : NULL;

		if (native != NULL && *native != '\0')
			ai_cli_client_set_session_id(AI_CLI_CLIENT(provider), native);
	}
	if (opt_launch || opt_launch_cmd || opt_launch_cmd_print)
	{
		g_autofree gchar *launch_prompt = remaining_args_prompt(argc, argv);

		status = ai_launch_run(provider, !opt_launch, opt_launch_cmd_print, launch_prompt);
		app_clear(&app);
		return status;
	}
	if (opt_mcp_server)
	{
		status = mcp_headless(provider, "ai-tui", opt_system, opt_max_tokens, !opt_no_stream, opt_no_agents);
		app_clear(&app);
		return status;
	}

	/* Same sources as `ai`: leftover argv, else stdin when it is a pipe. */
	prompt = resolve_prompt(argc, argv);
	if (opt_dry_run)
	{
		if (opt_plan)
		{
			g_autoptr(AiConversation) planner = ai_conversation_new(provider);

			ai_conversation_set_plan_mode(planner, TRUE, NULL);
			dry_run(provider, prompt);
		}
		else
			dry_run(provider, prompt);
		app_clear(&app);
		return 0;
	}

	/*
	 * One turn without a screen: --dump, or a prompt and no terminal.  A
	 * pipe on stdin has been read by now; with a terminal on stdout, stdin
	 * is opened on /dev/tty again so the program can run.
	 */
	one_shot = opt_dump != NULL || (!isatty(STDIN_FILENO) &&
		!(isatty(STDOUT_FILENO) && attach_stdin_to_tty()) && prompt != NULL);
	if (!one_shot && !isatty(STDIN_FILENO))
	{
		g_printerr("ai-tui: stdin is not a terminal; pass a prompt as an "
			"argument, pipe it on stdin, or use --dump PROMPT\n");
		app_clear(&app);
		return 1;
	}
	app.interactive = !one_shot;
	if (app.interactive)
	{
		gboolean configured = FALSE, explicit_session = opt_continue || begin.thread != NULL || begin.work != NULL;
		const gchar *word = ai_config_get_permission_mode(app.config, "ai-tui");
		g_autoptr(GError) generator_error = NULL;
		guint i;

		for (i = 0; opt_set != NULL && opt_set[i] != NULL; i++)
			if (g_str_has_prefix(opt_set[i], "session-id=") || g_str_has_prefix(opt_set[i], "continue-session"))
				explicit_session = TRUE;
		g_object_get(app.config, "open-dashboard-on-load", &configured, NULL);
		app.dashboard = opt_dashboard || (configured && !opt_no_dashboard && !explicit_session &&
			(prompt == NULL || !*prompt));
		app.mode = opt_skip_permissions ? AI_PERMISSION_MODE_FULL_ACCESS : opt_plan ? AI_PERMISSION_MODE_PLAN
			: AI_PERMISSION_MODE_DEFAULT;
		if (app.mode == AI_PERMISSION_MODE_DEFAULT && word != NULL)
			ai_permission_mode_from_string(word, &app.mode);
		app.catalog = ai_model_catalog_new();
		app.approvals = ai_approval_store_new(NULL);
		app.attachments = ai_attachment_store_new(NULL);
		app.ledger = ai_usage_ledger_new(NULL);
		app.generator = ai_text_generator_new_from_config(NULL, &generator_error);
		if (app.generator == NULL)
		{
			g_printerr("ai-tui: %s\n", generator_error->message);
			app.generator = ai_text_generator_new(NULL);
		}
		app.config_path = g_build_filename(g_get_user_config_dir(), "ai-glib", "config.yaml", NULL);
		find_tmux(&app);
	}
	else if (opt_plan)
		app.mode = AI_PERMISSION_MODE_PLAN;

	/* -c goes on with the CLI's last session here; when that is one of our
	 * threads, it goes on as that thread. */
	if (begin.work == NULL)
	{
		g_autofree gchar *here = g_get_current_dir();

		begin.work = begin.thread != NULL ? ai_work_session_new_with_id(here, ai_thread_get_id(begin.thread))
			: ai_work_session_new(here);
	}
	/* A recovered record must never keep an earlier terminal's pane. */
	g_object_set(begin.work, "socket", "", "pane", "", NULL);
	if (app.interactive)
	{
		claims_take(&claims, app.work_directory, ai_work_session_get_id(begin.work), begin.thread != NULL);
		if (claims.held && begin.thread == NULL)
		{
			g_printerr("ai-tui: that session is open in another terminal or window\n");
			g_clear_object(&begin.work);
			app_clear(&app);
			return 2;
		}
	}
	app.s = session_new(&app, provider, begin.work, begin.thread != NULL ? g_object_ref(begin.thread) : NULL, &claims);
	if (opt_local_tools && !ai_conversation_get_local_tools(app.s->conversation))
		g_printerr("ai-tui: note: %s runs its own tools; --local-tools ignored\n", G_OBJECT_TYPE_NAME(provider));
	if (opt_plan && !ai_conversation_get_plan_mode(app.s->conversation))
	{
		g_printerr("Cannot enable plan mode: this provider has none\n");
		return 1;
	}
	if (begin.thread != NULL)
		session_restore(app.s);
	else
	{
		ai_tui_history_restore(app.s->conversation, app.s->draft.history);
		if (app.s->thread_blocks == 0 && ai_transcript_get_n_blocks(ai_conversation_get_transcript(app.s->conversation)) > 0)
			session_flush_thread(app.s, TRUE);
	}
	if (app.interactive)
		session_sync_settings(app.s);

	if (mcp_requested())
	{
		mcp_host = ai_mcp_host_new(app.s->conversation, "ai-tui", (const gchar * const *)opt_mcp_tools, opt_mcp_all_tools, &error);
		if (mcp_host == NULL || !ai_mcp_host_start(mcp_host, opt_mcp_socket, FALSE, &error) ||
		    !ai_mcp_host_bind(mcp_host, app.s->conversation, mcp_executable, !opt_mcp_no_inject, &error))
		{
			g_printerr("ai-tui: %s\n", error->message);
			return 2;
		}
		app.mcp_host = mcp_host;
		g_printerr("ai-tui MCP socket: %s\n", ai_mcp_host_get_socket_path(mcp_host));
	}
	if (!opt_no_herdr)
		herdr = ai_tui_herdr_new(g_getenv("HERDR_ENV"), g_getenv("HERDR_SOCKET_PATH"), g_getenv("HERDR_PANE_ID"));
	app.herdr = herdr;
	g_unix_signal_add(SIGTERM, on_shutdown, &app);
	g_unix_signal_add(SIGHUP, on_shutdown, &app);

	if (one_shot)
	{
		run_dump(&app, opt_dump != NULL ? opt_dump : prompt);
		app.dump_loop = NULL;
		finish(&app, FALSE);
		status = 0;
	}
	else
	{
		if (prompt != NULL)
			ai_tui_composer_set(&app.s->draft, prompt);
		status = run_terminal(&app, &begin, prompt);
	}
	g_clear_object(&begin.thread);
	if (app.pop_out == NULL && !app.gave_up)
		app_clear(&app);
	return status;
}
