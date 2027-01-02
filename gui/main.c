/*
 * main.c - ai-gui, the GTK4 desktop client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Deliberately thin, like ai-tui's own main: parse the command line,
 * build an AdwApplication, hand the options to a window. Everything the
 * window then does comes out of the library's view and harness layers.
 */

#include <errno.h>
#include <libintl.h>
#include <signal.h>
#include <locale.h>
#include <stdlib.h>
#include <unistd.h>

#include <glib-unix.h>

#include "ai-gui.h"
#include "ai-gui-composer.h"
#include "ai-gui-hub.h"
#include "ai-gui-i18n.h"
#include "ai-gui-panel.h"
#include "ai-gui-settings.h"
#include "ai-gui-session.h"
#include "ai-gui-smoke.h"
#include "ai-gui-style.h"
#include "ai-gui-uri.h"

#include "core/ai-theme.h"

static gchar    *opt_provider = NULL;
static gchar    *opt_model = NULL;
static gchar    *opt_system = NULL;
static gchar    *opt_effort = NULL;
static gchar    *opt_directory = NULL;
static gchar   **opt_set = NULL;
static gint      opt_max_tokens = 4096;
static gboolean  opt_no_stream = FALSE;
static gboolean  opt_continue = FALSE;
static gboolean  opt_skip_permissions = FALSE;
static gboolean  opt_local_tools = FALSE;
static gboolean  opt_yes = FALSE;
static gboolean  opt_no_expand = FALSE;
static gboolean  opt_no_agents = FALSE;
static gboolean  opt_dashboard = FALSE;
static gboolean  opt_no_dashboard = FALSE;
static gchar    *opt_theme = NULL;
static gchar    *opt_color_scheme = NULL;
static gboolean  opt_list_themes = FALSE;
static gchar   **opt_attach = NULL;
static gchar    *opt_permission_mode = NULL;
static gchar   **opt_rest = NULL;
static gboolean  opt_version = FALSE;
static gboolean  opt_license = FALSE;

static const GOptionEntry option_entries[] = {
	{ "provider", 'p', 0, G_OPTION_ARG_STRING, &opt_provider,
	  N_("Provider: claude, openai, gemini, grok, ollama, claude-code, "
	  "claude-tmux, opencode, grok-build, antigravity, cursor, codex-cli "
	  "(omitted: saved ai-gui defaults)"), N_("NAME") },
	{ "model", 'm', 0, G_OPTION_ARG_STRING, &opt_model,
	  N_("Model id (omitted: the saved ai-gui model, else the native default)"),
	  N_("MODEL") },
	{ "system", 's', 0, G_OPTION_ARG_STRING, &opt_system,
	  N_("System prompt"), N_("TEXT") },
	{ "effort", 0, 0, G_OPTION_ARG_STRING, &opt_effort,
	  N_("Reasoning effort: low, medium, high, xhigh, max"), N_("LEVEL") },
	{ "directory", 'C', 0, G_OPTION_ARG_FILENAME, &opt_directory,
	  N_("Working directory for mentions and tools (default: this one)"), N_("DIR") },
	{ "max-tokens", 0, 0, G_OPTION_ARG_INT, &opt_max_tokens,
	  N_("Maximum tokens per response (default 4096)"), N_("N") },
	{ "no-stream", 0, 0, G_OPTION_ARG_NONE, &opt_no_stream,
	  N_("Wait for each whole turn instead of streaming it"), NULL },
	{ "continue", 'c', 0, G_OPTION_ARG_NONE, &opt_continue,
	  N_("Continue the provider's most recent session"), NULL },
	{ "skip-permissions", 0, 0, G_OPTION_ARG_NONE, &opt_skip_permissions,
	  N_("Let a wrapped CLI run its tools without asking"), NULL },
	{ "local-tools", 0, 0, G_OPTION_ARG_NONE, &opt_local_tools,
	  N_("Run tools in this process (HTTP providers only)"), NULL },
	{ "yes", 'y', 0, G_OPTION_ARG_NONE, &opt_yes,
	  N_("Approve every local tool call without asking"), NULL },
	{ "set", 0, 0, G_OPTION_ARG_STRING_ARRAY, &opt_set,
	  N_("Set a provider property (repeatable)"), N_("PROP=VALUE") },
	{ "no-expand", 0, 0, G_OPTION_ARG_NONE, &opt_no_expand,
	  N_("Send input verbatim: no @ mentions, no / commands"), NULL },
	{ "no-agents", 0, 0, G_OPTION_ARG_NONE, &opt_no_agents,
	  N_("Do not let the model start background agents"), NULL },
	{ "dashboard", 0, 0, G_OPTION_ARG_NONE, &opt_dashboard,
	  N_("Open the project dashboard instead of a conversation"), NULL },
	{ "no-dashboard", 0, 0, G_OPTION_ARG_NONE, &opt_no_dashboard,
	  N_("Open a conversation even when the saved preference says otherwise"),
	  NULL },
	{ "permission-mode", 0, 0, G_OPTION_ARG_STRING, &opt_permission_mode,
	  N_("What new conversations may do without asking: plan, supervised, "
	  "accept-edits, auto, full-access"), N_("MODE") },
	{ "attach", 'a', 0, G_OPTION_ARG_FILENAME_ARRAY, &opt_attach,
	  N_("Attach a file to the first message (repeatable)"), N_("FILE") },
	{ "theme", 0, 0, G_OPTION_ARG_STRING, &opt_theme,
	  N_("Colour theme (overrides AI_GUI_THEME and NO_COLOR)"), N_("NAME") },
	{ "list-themes", 0, 0, G_OPTION_ARG_NONE, &opt_list_themes,
	  N_("List colour themes and exit"), NULL },
	{ "color-scheme", 0, 0, G_OPTION_ARG_STRING, &opt_color_scheme,
	  N_("Light or dark: system, light, dark"), N_("NAME") },
	{ "version", 'v', 0, G_OPTION_ARG_NONE, &opt_version,
	  N_("Print the version and exit"), NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license,
	  N_("Print licensing information and exit"), NULL },
	{ G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_STRING_ARRAY, &opt_rest,
	  NULL, N_("[ai-glib://new?prompt=... | DIRECTORY]") },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const gchar *description_text =
	"\n"
	"Examples:\n"
	"  # Open on the saved ai-gui defaults\n"
	"  ai-gui\n"
	"\n"
	"  # A specific provider and model\n"
	"  ai-gui -p claude-code -m claude-opus-5\n"
	"\n"
	"  # Resume whatever the wrapped CLI was last doing\n"
	"  ai-gui -p codex-cli --continue\n"
	"\n"
	"  # An HTTP provider running this process's own tools, unattended\n"
	"  ai-gui -p claude --local-tools --yes\n"
	"\n"
	"  # Any provider property, the same names `ai --set` takes\n"
	"  ai-gui -p grok-build --set reasoning-effort=high\n"
	"\n"
	"  # Every ai-gui and ai-tui session on this machine, at a glance\n"
	"  ai-gui --dashboard\n"
	"\n"
	"  # The same palettes ai-tui draws, and the desktop's own\n"
	"  ai-gui --theme nord\n"
	"  ai-gui --theme terminal --color-scheme dark\n"
	"\n"
	"  # A link: a draft to read and send, never sent by itself\n"
	"  ai-gui 'ai-glib://new?prompt=Review%20this&provider=claude-code'\n"
	"\n"
	"  # Another project in the window that is open\n"
	"  ai-gui ~/src/other\n"
	"\n"
	"Conversations are kept under $XDG_STATE_HOME/ai-glib/threads, the same\n"
	"ones ai-tui has, and go on where they were. What an older ai-gui kept in\n"
	"$XDG_DATA_HOME/ai-glib/gui/sessions is taken over and left as it is.\n"
	"Keys, themes and the rest: docs/gui.org and docs/keys.org.\n";

static const gchar *license_text =
	"ai-gui, part of ai-glib.\n"
	"Copyright (C) 2026\n"
	"\n"
	"This program is free software: you can redistribute it and/or modify\n"
	"it under the terms of the GNU Affero General Public License as\n"
	"published by the Free Software Foundation, either version 3 of the\n"
	"License, or (at your option) any later version.\n"
	"\n"
	"This program is distributed in the hope that it will be useful, but\n"
	"WITHOUT ANY WARRANTY; without even the implied warranty of\n"
	"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU\n"
	"Affero General Public License for more details.\n"
	"\n"
	"You should have received a copy of the GNU Affero General Public\n"
	"License along with this program. If not, see\n"
	"<https://www.gnu.org/licenses/>.\n";

/*
 * The appearance this run starts in.
 *
 * Resolved once in main() rather than read again in on_activate(),
 * because a second activation raises the window that is already open
 * and must not re-theme it out from under somebody who has since
 * changed it.
 */
static gchar *startup_theme;
static gchar *startup_color_scheme;

static AiGuiHub *hub;

/*
 * --theme beats AI_GUI_THEME beats the choice made in the window beats
 * ui.theme beats the default, and NO_COLOR only gets a say when neither
 * of the first two spoke. That is the order ai-tui uses, including the
 * part where naming a theme explicitly overrides NO_COLOR: somebody who
 * typed `--theme nord` asked for colour.
 */
static void
resolve_appearance(void)
{
	AiGuiSettings *saved = ai_gui_hub_get_settings(hub);
	const gchar *configured = ai_config_get_theme(ai_gui_hub_get_config(hub), "ai-gui");
	const gchar *requested = opt_theme != NULL ? opt_theme : g_getenv("AI_GUI_THEME");
	gboolean asked = requested != NULL && *requested != '\0';

	if (!asked && g_getenv("NO_COLOR") != NULL)
		requested = "monochrome";
	else if (!asked)
		requested = saved->theme_chosen || configured == NULL ? saved->theme : configured;
	if (ai_theme_find(requested, NULL) == NULL)
	{
		/*
		 * g_message, not a failure: the window still opens. Refusing to
		 * start over a misspelled theme would be a poor trade, and the
		 * line is printed so the misspelling is not a mystery.
		 */
		g_message("ai-gui: unknown theme '%s'; use --list-themes", requested);
		requested = saved->theme;
		asked = FALSE;
	}
	startup_theme = g_strdup(requested);
	startup_color_scheme = g_strdup(opt_color_scheme != NULL
		? opt_color_scheme : saved->color_scheme);
	/* a theme for this run is one theme, by day and by night */
	if (asked)
		saved->follow_scheme = FALSE;
}

static void
on_desktop_scheme(GObject *settings, GParamSpec *pspec, gpointer user_data)
{
	ai_gui_style_apply_settings(ai_gui_hub_get_settings(hub));
}

static void
on_themes_changed(AiThemeRegistry *registry, gpointer user_data)
{
	g_autofree gchar *current = g_strdup(ai_gui_style_get_theme());

	/* the same name may have other colours now */
	ai_gui_style_set_theme(current);
}

/*
 * The window there is, or a new one. A second launch raises the one that
 * is open: this process has the sessions.
 */
static AiGuiWindow *
main_window(GApplication *app)
{
	GtkSettings *settings = gtk_settings_get_default();
	AiGuiWindow *window;
	GList *iter;

	for (iter = gtk_application_get_windows(GTK_APPLICATION(app)); iter != NULL; iter = iter->next)
		if (AI_GUI_IS_WINDOW(iter->data))
			return AI_GUI_WINDOW(iter->data);

	ai_gui_style_init(startup_theme, startup_color_scheme);
	ai_gui_style_apply_settings(ai_gui_hub_get_settings(hub));
	if (g_object_class_find_property(G_OBJECT_GET_CLASS(settings), "gtk-interface-color-scheme") != NULL)
		g_signal_connect(settings, "notify::gtk-interface-color-scheme", G_CALLBACK(on_desktop_scheme), NULL);
	g_signal_connect(ai_theme_registry_get_default(), "changed", G_CALLBACK(on_themes_changed), NULL);
	ai_theme_registry_set_watching(ai_theme_registry_get_default(), TRUE);

	window = ai_gui_window_new(ADW_APPLICATION(app), hub);
	ai_gui_style_decorate(GTK_WIDGET(window));
	gtk_window_present(GTK_WINDOW(window));
	ai_gui_smoke_start(GTK_APPLICATION(app));
	ai_gui_hub_start(hub);
	return window;
}

/* The session ends, or somebody ran kill: what is half done is ended and
 * written down like when the window is closed. A second signal does not
 * wait. */
static gboolean
on_signal(gpointer user_data)
{
	GApplication *app = user_data;
	GList *iter;

	for (iter = gtk_application_get_windows(GTK_APPLICATION(app)); iter != NULL; iter = iter->next)
		if (AI_GUI_IS_WINDOW(iter->data) && ai_gui_window_get_is_main(iter->data))
		{
			ai_gui_window_leave(iter->data);
			return G_SOURCE_REMOVE;
		}
	g_application_quit(app);
	return G_SOURCE_REMOVE;
}

/* A file or a link goes into a conversation, so it waits for the list. */
typedef struct
{
	AiGuiWindow *window;
	gchar       *address;     /* NULL: what --attach names */
} Arrival;

static gboolean
on_arrival(gpointer user_data)
{
	Arrival *arrival = user_data;
	AiGuiWindow *window = arrival->window;
	AiGuiSession *session = ai_gui_window_get_session(window);

	if (session == NULL || !ai_gui_session_get_open(session))
		return gtk_widget_get_visible(GTK_WIDGET(window)) ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
	if (arrival->address == NULL)
		ai_gui_window_attach_files(window, (const gchar * const *)opt_attach);
	else if (ai_gui_uri_is_ours(arrival->address))
		ai_gui_window_open_uri(window, arrival->address);
	else
		ai_gui_window_open_project(window, arrival->address);
	return G_SOURCE_REMOVE;
}

static void
arrival_free(gpointer data)
{
	Arrival *arrival = data;

	g_object_unref(arrival->window);
	g_free(arrival->address);
	g_free(arrival);
}

static void
arrive(AiGuiWindow *window, const gchar *address)
{
	Arrival *arrival = g_new0(Arrival, 1);

	arrival->window = g_object_ref(window);
	arrival->address = g_strdup(address);
	g_timeout_add_full(G_PRIORITY_DEFAULT, 60, on_arrival, arrival, arrival_free);
}

static void
on_activate(GApplication *app, gpointer user_data)
{
	gboolean first = gtk_application_get_windows(GTK_APPLICATION(app)) == NULL;
	AiGuiWindow *window = main_window(app);

	gtk_window_present(GTK_WINDOW(window));
	/*
	 * Attached after the window is up, so a file that cannot be read
	 * reports itself in the window rather than on a terminal nobody
	 * launched this from.
	 */
	if (first && opt_attach != NULL)
		arrive(window, NULL);
}

/* ai-gui ADDRESS, from here or from a second start of it. */
static void
on_open(GApplication *app, GFile **files, gint n_files, const gchar *hint, gpointer user_data)
{
	AiGuiWindow *window = main_window(app);
	gint i;

	gtk_window_present(GTK_WINDOW(window));
	for (i = 0; i < n_files; i++)
	{
		g_autofree gchar *uri = g_file_get_uri(files[i]);
		g_autofree gchar *path = g_file_get_path(files[i]);

		arrive(window, ai_gui_uri_is_ours(uri) || path == NULL ? uri : path);
	}
}

/*
 * Restart after an update. Set by the window, acted on at the very end
 * of main(): the application is unique on the session bus, so a new
 * ai-gui started while this one still owns the name would hand itself
 * to the process that is quitting and exit. Replacing this process
 * after the run is over has no such race -- exec closes the bus
 * connection, and the name goes with it.
 */
static gchar *restart_path = NULL;

void
ai_gui_request_restart(const gchar *path)
{
	g_free(restart_path);
	restart_path = g_strdup(path);
}

gint
main(
	gint   argc,
	gchar *argv[]
){
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(AdwApplication) app = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiOptions) options = NULL;
	gint status;

	setlocale(LC_ALL, "");
	bindtextdomain(AI_GUI_GETTEXT_DOMAIN, AI_GUI_LOCALEDIR);
	bind_textdomain_codeset(AI_GUI_GETTEXT_DOMAIN, "UTF-8");
	/* what ai-tui and ai thread say has a conversation open */
	g_set_prgname("ai-gui");

	context = g_option_context_new(_("- a desktop front-end for ai-glib"));
	g_option_context_add_main_entries(context, option_entries, AI_GUI_GETTEXT_DOMAIN);
	g_option_context_set_description(context, description_text);

	if (!g_option_context_parse(context, &argc, &argv, &error))
	{
		g_printerr("ai-gui: %s\n", error->message);
		return 2;
	}

	if (opt_version)
	{
		g_autofree gchar *summary = ai_build_info_dup_summary();

		g_print("ai-gui %s\n", summary);
		return 0;
	}

	if (opt_license)
	{
		g_print("%s", license_text);
		return 0;
	}

	/* A language server colours the code of answers, as in ai-tui.  Here,
	 * while there is no other thread; AI_LSP=off and the preferences turn
	 * it off. */
	if (g_getenv("AI_LSP") == NULL)
		g_setenv("AI_LSP", "auto", FALSE);

	/* Before anything asks for a theme by name. */
	ai_theme_registry_load(ai_theme_registry_get_default());

	/* Agents that were chosen from the ACP registry are providers by name. */
	{
		g_autoptr(GError) unread = NULL;

		if (!ai_acp_presets_load_kept(&unread))
			g_printerr("ai-gui: %s\n", unread->message);
	}

	if (opt_list_themes)
	{
		guint i;

		for (i = 0; i < ai_theme_count(); i++)
			g_print("%s%s\n", ai_theme_get(i)->name, i == 0 ? " (default)" : "");

		g_print("\n`terminal` (also spelled `system`) follows the desktop "
		        "theme and\n--color-scheme; the named palettes carry their "
		        "own light or dark.\n");
		return 0;
	}

	options = g_new0(AiGuiOptions, 1);
	options->provider = g_strdup(opt_provider);
	options->model = g_strdup(opt_model);
	options->system = g_strdup(opt_system);
	options->effort = g_strdup(opt_effort);
	options->working_directory = opt_directory != NULL
		? g_strdup(opt_directory) : g_get_current_dir();
	options->sets = opt_set != NULL ? g_strdupv(opt_set) : NULL;
	options->max_tokens = opt_max_tokens;
	options->stream = !opt_no_stream;
	options->continue_session = opt_continue;
	options->skip_permissions = opt_skip_permissions;
	options->local_tools = opt_local_tools;
	options->approve_all = opt_yes;
	options->expand = !opt_no_expand;
	options->agents = !opt_no_agents;
	if (opt_permission_mode != NULL)
	{
		AiPermissionMode mode;

		if (!ai_permission_mode_from_string(opt_permission_mode, &mode))
		{
			g_printerr("ai-gui: --permission-mode takes plan, supervised, accept-edits, auto or full-access\n");
			return 2;
		}
		options->permission_mode = g_strdup(opt_permission_mode);
	}

	/*
	 * The saved preference applies only to a bare launch.
	 *
	 * --continue or an explicit `--set session-id=` means somebody has
	 * already said which conversation they want, and opening a list of
	 * all of them instead would be answering a question they did not
	 * ask. --dashboard says it outright and wins either way.
	 */
	{
		g_autoptr(AiConfig) config = ai_config_new();
		gboolean explicit_session = opt_continue;
		gsize i;

		for (i = 0; opt_set != NULL && opt_set[i] != NULL; i++)
		{
			if (g_str_has_prefix(opt_set[i], "session-id=") ||
			    g_str_has_prefix(opt_set[i], "continue-session"))
			{
				explicit_session = TRUE;
			}
		}

		options->dashboard = opt_dashboard ||
			(ai_config_get_app_dashboard(config, "ai-gui") &&
			 !opt_no_dashboard && !explicit_session);
	}

	hub = ai_gui_hub_new(options);
	resolve_appearance();

	app = adw_application_new(AI_GUI_APP_ID, G_APPLICATION_HANDLES_OPEN);
	g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
	g_signal_connect(app, "open", G_CALLBACK(on_open), NULL);
	g_unix_signal_add(SIGTERM, on_signal, app);
	g_unix_signal_add(SIGHUP, on_signal, app);
	g_unix_signal_add(SIGINT, on_signal, app);

	/*
	 * Options are parsed here rather than handed to GApplication, so the
	 * argv the toolkit sees has only what is to be opened: links and
	 * directories, which an ai-gui that is already running gets instead.
	 */
	{
		g_autoptr(GPtrArray) rest = g_ptr_array_new();
		guint i;

		g_ptr_array_add(rest, argv[0]);
		for (i = 0; opt_rest != NULL && opt_rest[i] != NULL; i++)
			g_ptr_array_add(rest, opt_rest[i]);
		g_ptr_array_add(rest, NULL);
		status = g_application_run(G_APPLICATION(app), (gint)rest->len - 1, (gchar **)rest->pdata);
	}
	g_clear_object(&app);
	g_clear_object(&hub);
	/* the agents have ended: nobody reads those files any more */
	ai_gui_composer_forget_secrets();

	g_free(opt_provider);
	g_free(opt_model);
	g_free(opt_system);
	g_free(opt_effort);
	g_free(opt_directory);
	g_free(opt_theme);
	g_free(opt_color_scheme);
	g_strfreev(opt_attach);
	g_strfreev(opt_rest);
	g_free(opt_permission_mode);
	g_free(startup_theme);
	g_free(startup_color_scheme);
	g_strfreev(opt_set);

	if (restart_path != NULL)
	{
		char *const restart_argv[] = { restart_path, NULL };

		execv(restart_path, restart_argv);
		g_printerr("ai-gui: could not restart as %s: %s\n", restart_path, g_strerror(errno));
		return 1;
	}

	return status;
}
