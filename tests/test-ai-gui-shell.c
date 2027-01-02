/*
 * test-ai-gui-shell.c - What ai-gui's window is made of, without a window
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The session list's rows, links, and what every window of the process
 * shares. HOME and every XDG directory are sandboxed.
 */

#include <string.h>

#include <glib.h>
#include <glib/gstdio.h>

#include <ai-glib.h>

#include "ai-gui-hub.h"
#include "ai-gui-sidebar-model.h"
#include "ai-gui-uri.h"

typedef struct
{
	gchar *home;
	gchar *sessions;
} Fixture;

#define WAIT_FOR(condition) G_STMT_START { \
	gint64 wait_until_ = g_get_monotonic_time() + 10 * G_USEC_PER_SEC; \
	while (!(condition) && g_get_monotonic_time() < wait_until_) \
		g_main_context_iteration(NULL, FALSE); \
	g_assert_true(condition); \
} G_STMT_END

static void
set_up(Fixture *fixture, gconstpointer data)
{
	static const gchar *names[] = {
		"HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"
	};
	gsize i;

	fixture->home = g_dir_make_tmp("ai-gui-shell-XXXXXX", NULL);
	fixture->sessions = g_build_filename(fixture->home, "sessions", NULL);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		g_setenv(names[i], fixture->home, TRUE);
	g_setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nowhere", TRUE);
	g_unsetenv("AI_GUI_THEME");
	g_assert_cmpint(g_chdir(fixture->home), ==, 0);
}

static void
tear_down(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *remove = g_strdup_printf("rm -rf '%s'", fixture->home);

	while (g_main_context_iteration(NULL, FALSE));
	g_chdir("/");
	g_spawn_command_line_sync(remove, NULL, NULL, NULL, NULL);
	g_free(fixture->home);
	g_free(fixture->sessions);
}

/* A closed conversation of @project, as the store lists it. */
static AiGuiSession *
add_session(AiGuiSessionStore *store, const gchar *title, const gchar *project, gint64 updated)
{
	g_autoptr(AiGuiOptions) options = g_new0(AiGuiOptions, 1);
	g_autoptr(AiThreadRecord) record = ai_thread_record_new(project, updated - 1);
	AiThread *thread = ai_thread_record_get_thread(record);
	g_autoptr(AiGuiSession) session = NULL;

	options->working_directory = g_strdup(project);
	ai_thread_set_title(thread, title, AI_THREAD_TITLE_PERSON);
	ai_thread_set_field(thread, "project", project);
	ai_thread_set_field(thread, "provider", "ollama");
	ai_thread_set_field(thread, "status", "DONE");
	ai_thread_record_activity(thread, updated);
	ai_thread_mark_seen(thread, updated + 1);
	session = ai_gui_session_new_for_thread(thread, options);
	ai_gui_session_store_add(store, session);
	return session;
}

/* "[harbor] Tides, Berths, [lumen] Sky": what the list shows. */
static gchar *
describe(AiGuiSidebarModel *model)
{
	GString *out = g_string_new(NULL);
	guint i;

	ai_gui_sidebar_model_refresh(model);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++)
	{
		g_autoptr(AiGuiSidebarRow) row = g_list_model_get_item(G_LIST_MODEL(model), i);

		if (out->len > 0)
			g_string_append_c(out, ' ');
		if (ai_gui_sidebar_row_get_kind(row) == AI_GUI_SIDEBAR_HEADING)
			g_string_append_printf(out, "[%s]", ai_gui_sidebar_row_get_title(row));
		else
			g_string_append(out, ai_gui_session_get_title(ai_gui_sidebar_row_get_session(row)));
	}
	return g_string_free(out, FALSE);
}

#define SHOWS(model, text) G_STMT_START { \
	g_autofree gchar *shown_ = describe(model); \
	g_assert_cmpstr(shown_, ==, text); \
} G_STMT_END

static void
test_sidebar(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSessionStore) store = ai_gui_session_store_new(fixture->sessions);
	g_autoptr(AiGuiSidebarModel) model = ai_gui_sidebar_model_new(store);
	gint64 now = g_get_real_time();
	AiGuiSession *tides = add_session(store, "Tides", "/src/harbor", now - 10);
	AiGuiSession *berths = add_session(store, "Berths", "/src/harbor", now - 30);
	AiGuiSession *sky = add_session(store, "Sky", "/src/lumen", now - 20);
	g_auto(GStrv) folded = NULL;
	const gchar *order[] = { "/src/lumen", "/src/harbor", NULL };

	SHOWS(model, "[harbor] Tides Berths [lumen] Sky");

	/* Pinned ones have a place of their own, above the projects. */
	ai_gui_session_set_pinned(berths, TRUE);
	SHOWS(model, "[Pinned] Berths [harbor] Tides [lumen] Sky");
	ai_gui_session_set_pinned(berths, FALSE);

	/* The person's order of projects wins over the usual one. */
	ai_gui_sidebar_model_set_project_order(model, order);
	SHOWS(model, "[lumen] Sky [harbor] Tides Berths");

	/* Folded, and still found by a search. */
	folded = ai_gui_sidebar_model_toggle(model, "/src/harbor");
	g_assert_nonnull(folded);
	SHOWS(model, "[lumen] Sky [harbor]");
	ai_gui_sidebar_model_set_search(model, "bert harb");
	SHOWS(model, "[harbor] Berths");
	ai_gui_sidebar_model_set_search(model, NULL);
	g_strfreev(ai_gui_sidebar_model_toggle(model, "/src/harbor"));

	/* One project. */
	ai_gui_sidebar_model_set_project(model, "/src/harbor");
	SHOWS(model, "[harbor] Tides Berths");
	g_assert_true(ai_gui_sidebar_model_step(model, tides, 1) == berths);
	g_assert_true(ai_gui_sidebar_model_step(model, berths, 1) == tides);
	ai_gui_sidebar_model_set_project(model, NULL);

	/* Away: out of sight until it is asked for. */
	ai_gui_session_set_lifecycle(sky, AI_THREAD_ARCHIVED, 0);
	SHOWS(model, "[harbor] Tides Berths");
	ai_gui_sidebar_model_set_show_archived(model, TRUE);
	SHOWS(model, "[harbor] Tides Berths [Archived] Sky");
	g_assert_true(ai_gui_session_undo_lifecycle(sky));
	ai_gui_sidebar_model_set_show_archived(model, FALSE);
	SHOWS(model, "[lumen] Sky [harbor] Tides Berths");

	{
		g_autoptr(GPtrArray) projects = ai_gui_sidebar_model_dup_projects(model);
		const AiGuiProject *first = g_ptr_array_index(projects, 0);

		g_assert_cmpuint(projects->len, ==, 2);
		g_assert_cmpstr(first->label, ==, "lumen");
		g_assert_cmpuint(first->n_sessions, ==, 1);
	}
}

static void
test_initials(void)
{
	static const gchar *names[][2] = {
		{ "ai-glib", "AG" }, { "harbor", "H" }, { "my_big project", "MB" }, { "\xc3\xa9t\xc3\xa9", "\xc3\x89" }, { "", "?" }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *letters = ai_gui_initials(names[i][0]);

		g_assert_cmpstr(letters, ==, names[i][1]);
	}
}

/* ---- Links ---- */

static void
test_uri(void)
{
	static const gchar *bad[] = {
		"https://example.org/new?prompt=x", "ai-glib://run?prompt=x", "ai-glib://new?prompt=%ff", "ai-glib:///",
		"ai-glib://new?dir=relative/path", "mailto:somebody@example.org", ""
	};
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiUri) uri = ai_gui_uri_parse(
		"ai-glib://new?prompt=two%20words%0Aand%20more&provider=claude-code&model=sonnet&dir=/src/a%20b&mode=full-access",
		&error);
	g_autofree gchar *link = NULL;
	gsize i;

	g_assert_no_error(error);
	g_assert_cmpstr(uri->prompt, ==, "two words\nand more");
	g_assert_cmpstr(uri->provider, ==, "claude-code");
	g_assert_cmpstr(uri->model, ==, "sonnet");
	g_assert_cmpstr(uri->directory, ==, "/src/a b");
	g_assert_cmpuint(uri->n_hidden, ==, 0);

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) why = NULL;
		AiGuiUri *refused = ai_gui_uri_parse(bad[i], &why);

		if (refused != NULL)
			g_error("\"%s\" was taken", bad[i]);
		g_assert_nonnull(why);
	}

	/* there and back, without this machine's directory */
	link = ai_gui_uri_format("50% of \"it\" & more?\n#1", "ollama", "llama3.2");
	g_clear_pointer(&uri, ai_gui_uri_free);
	uri = ai_gui_uri_parse(link, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(uri->prompt, ==, "50% of \"it\" & more?\n#1");
	g_assert_cmpstr(uri->model, ==, "llama3.2");
	g_assert_null(uri->directory);
}

/* What a person cannot see is not sent in their name. */
static void
test_uri_hidden(void)
{
	g_autoptr(AiGuiUri) uri = ai_gui_uri_parse(
		"ai-glib://new?prompt=good%E2%80%8B%E2%80%AE%F3%A0%81%81%07%09end", NULL);

	g_assert_cmpstr(uri->prompt, ==, "good\tend");
	g_assert_cmpuint(uri->n_hidden, ==, 4);
}

/* ---- What windows share ---- */

static void
flag_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
}

static void
on_loaded(AiGuiSessionStore *store, guint n, gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
}

static void
flag_counted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	(*(guint *)user_data)++;
}

/* Settings are written where they belong, and the end waits for it. */
static void
test_hub(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiOptions) options = g_new0(AiGuiOptions, 1);
	g_autoptr(AiGuiHub) hub = NULL;
	g_autofree gchar *config = g_build_filename(fixture->home, "ai-glib", "config.yaml", NULL);
	g_autofree gchar *text = NULL;
	const gchar *setting[] = { "ui.keymap=doom", NULL };
	gboolean done = FALSE;
	guint finished = 0;

	options->working_directory = g_strdup(fixture->home);
	options->provider = g_strdup("ollama");
	hub = ai_gui_hub_new(options);
	g_signal_connect(ai_gui_hub_get_store(hub), "loaded", G_CALLBACK(on_loaded), &done);
	ai_gui_hub_start(hub);
	WAIT_FOR(done);
	done = FALSE;
	ai_gui_hub_save_settings_async(hub, FALSE, setting, flag_done, &done);
	WAIT_FOR(done);
	g_assert_true(g_file_get_contents(config, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "doom"));
	WAIT_FOR(g_strcmp0(ai_config_get_keymap(ai_gui_hub_get_config(hub), "ai-gui"), "doom") == 0);
	/* changed again at once: the last choice is the one that stays */
	{
		static const gchar *const NAMES[] = { "vim", "emacs", "doom", "none" };
		guint round, i;

		for (round = 0; round < 25; round++)
		{
			for (i = 0; i < G_N_ELEMENTS(NAMES); i++)
			{
				g_autofree gchar *one = g_strconcat("ui.keymap=", NAMES[(round + i) % 4], NULL);
				const gchar *change[] = { one, NULL };

				ai_gui_hub_save_settings_async(hub, FALSE, change, flag_counted, &finished);
			}
			WAIT_FOR(finished == (round + 1) * G_N_ELEMENTS(NAMES));
			g_clear_pointer(&text, g_free);
			g_assert_true(g_file_get_contents(config, &text, NULL, NULL));
			g_assert_nonnull(strstr(text, NAMES[(round + 3) % 4]));
		}
	}
	/* and not for ai-tui */
	g_assert_cmpstr(ai_config_get_keymap(ai_gui_hub_get_config(hub), "ai-tui"), !=, "doom");

	/* what is said of every conversation reaches one that is open */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(AiGuiSession) session = ai_gui_session_new(options, "ollama", NULL, &error);
		const gchar *suggest[] = { "text-generation.suggest-prompts=true", NULL };
		gboolean on = FALSE;

		g_assert_no_error(error);
		ai_gui_session_store_add(ai_gui_hub_get_store(hub), session);
		ai_gui_hub_save_settings_async(hub, TRUE, suggest, NULL, NULL);
		WAIT_FOR((g_object_get(ai_gui_session_get_conversation(session), "suggest-prompts", &on, NULL), on));
	}

	ai_gui_hub_get_settings(hub)->zoom = 120;
	ai_gui_hub_settings_changed(hub);
	done = FALSE;
	ai_gui_hub_shutdown_async(hub, flag_done, &done);
	WAIT_FOR(done);
	{
		g_autoptr(AiGuiSettings) again = ai_gui_settings_load(NULL);

		g_assert_cmpint(again->zoom, ==, 120);
	}
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/ai-gui/sidebar/rows", Fixture, NULL, set_up, test_sidebar, tear_down);
	g_test_add_func("/ai-gui/sidebar/initials", test_initials);
	g_test_add_func("/ai-gui/uri/parse-and-format", test_uri);
	g_test_add_func("/ai-gui/uri/hidden", test_uri_hidden);
	g_test_add("/ai-gui/hub/saves-and-ends", Fixture, NULL, set_up, test_hub, tear_down);
	return g_test_run();
}
