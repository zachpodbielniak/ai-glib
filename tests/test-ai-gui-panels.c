/*
 * test-ai-gui-panels.c - Every panel of ai-gui, on a display of its own
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Runs itself again under tools/ai-gui-headless.sh: a private display, bus
 * and HOME.  It never opens a window on the display of whoever runs it.
 *
 * AI_GUI_SHOTS=DIRECTORY saves a picture of every panel, light and dark,
 * 320 and 900 wide.
 */

#include <glib.h>

#ifdef AI_TEST_GTK

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"
#include "ai-gui-style.h"

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

void
ai_gui_request_restart(const gchar *path)
{
	g_assert_not_reached();
}

static AdwApplication *app;
static AiGuiWindow *window;     /* the real one: minibuffer and actions */
static AiGuiSession *session;
static gchar *project;
static gchar *bin;

/* ---- the stage -------------------------------------------------------------- */

static gboolean
on_time(gpointer data)
{
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

static void
turn(guint ms)
{
	gboolean done = FALSE;

	g_timeout_add(ms, on_time, &done);
	while (!done)
		g_main_context_iteration(NULL, TRUE);
}

static void
collect(GtkWidget *widget, GType type, GPtrArray *found)
{
	GtkWidget *child;

	if (g_type_is_a(G_OBJECT_TYPE(widget), type))
		g_ptr_array_add(found, widget);
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		collect(child, type, found);
}

/* Every word that is on screen, for "does it say so". */
static gchar *
words(GtkWidget *widget)
{
	g_autoptr(GPtrArray) labels = g_ptr_array_new();
	GString *out = g_string_new(NULL);
	guint i;

	collect(widget, GTK_TYPE_LABEL, labels);
	for (i = 0; i < labels->len; i++)
		if (gtk_widget_get_mapped(g_ptr_array_index(labels, i)))
			g_string_append_printf(out, "%s\n", gtk_label_get_text(g_ptr_array_index(labels, i)));
	return g_string_free(out, FALSE);
}

typedef struct
{
	GtkWidget             *window;
	GtkWidget             *panel;
	const AiGuiPanelClass *klass;
} Stage;

static void
stage_open(Stage *stage, const gchar *id, const gchar *argument, gint width, gint height)
{
	stage->klass = ai_gui_panel_find(id);
	g_assert_nonnull(stage->klass);
	stage->window = gtk_window_new();
	gtk_window_set_decorated(GTK_WINDOW(stage->window), FALSE);
	gtk_window_set_default_size(GTK_WINDOW(stage->window), width, height);
	stage->panel = stage->klass->create(window, argument);
	gtk_widget_set_size_request(stage->panel, width, height);
	gtk_window_set_child(GTK_WINDOW(stage->window), stage->panel);
	gtk_window_present(GTK_WINDOW(stage->window));
	stage->klass->set_session(stage->panel, session);
}

static void
stage_close(Stage *stage)
{
	gtk_window_destroy(GTK_WINDOW(stage->window));
	turn(20);
}

static void
stage_wait(Stage *stage, const gchar *text)
{
	guint i;

	for (i = 0; i < 400; i++)
	{
		g_autofree gchar *shown = words(stage->panel);

		if (strstr(shown, text) != NULL)
			return;
		turn(25);
	}
	{
		g_autofree gchar *shown = words(stage->panel);

		g_error("\"%s\" never appeared; there is:\n%s", text, shown);
	}
}

static void
stage_key(Stage *stage, const gchar *key)
{
	stage->klass->key(stage->panel, key);
	turn(30);
}

static void
picture(GtkWidget *widget, const gchar *name)
{
	const gchar *directory = g_getenv("AI_GUI_SHOTS");
	g_autoptr(GdkPaintable) paintable = NULL;
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autofree gchar *path = NULL;
	GtkSnapshot *snapshot;

	if (directory == NULL)
		return;
	turn(150);
	paintable = gtk_widget_paintable_new(widget);
	snapshot = gtk_snapshot_new();
	gdk_paintable_snapshot(paintable, GDK_SNAPSHOT(snapshot), gtk_widget_get_width(widget), gtk_widget_get_height(widget));
	node = gtk_snapshot_free_to_node(snapshot);
	g_assert_nonnull(node);
	texture = gsk_renderer_render_texture(gtk_native_get_renderer(gtk_widget_get_native(widget)), node, NULL);
	path = g_build_filename(directory, name, NULL);
	g_assert_true(gdk_texture_save_to_png(texture, path));
}

/* ---- pictures of everything ---------------------------------------------------- */

typedef struct
{
	const gchar *id;
	const gchar *argument;
	const gchar *wait;       /* text that says it is ready */
	const gchar *keys;       /* typed then, apart by blanks */
	const gchar *name;
} Shot;

static const Shot SHOTS[] = {
	{ "diff", "branch", "file", "", "diff-branch" },
	{ "diff", "uncommitted", "file", "j j j j j j v j", "diff-uncommitted" }
};

static void
test_pictures(void)
{
	static const struct { const gchar *theme; const gchar *scheme; gint width; const gchar *tag; } looks[] = {
		{ "terminal", "light", 900, "light-wide" },
		{ "terminal", "dark", 320, "dark-narrow" },
		{ "catppuccin-mocha", "dark", 900, "mocha-wide" },
		{ "terminal", "light", 320, "light-narrow" }
	};
	const gchar *only = g_getenv("AI_GUI_SHOT");
	guint i, k, n;

	if (g_getenv("AI_GUI_SHOTS") == NULL)
	{
		g_test_skip("AI_GUI_SHOTS names no directory");
		return;
	}
	for (k = 0; k < G_N_ELEMENTS(looks); k++)
	{
		ai_gui_style_set_color_scheme(looks[k].scheme);
		ai_gui_style_set_theme(looks[k].theme);
		for (i = 0; i < G_N_ELEMENTS(SHOTS); i++)
		{
			const Shot *shot = &SHOTS[i];
			g_auto(GStrv) keys = g_strsplit(shot->keys, " ", -1);
			g_autofree gchar *name = g_strdup_printf("%s-%s.png", shot->name, looks[k].tag);
			Stage stage;

			if (only != NULL && strstr(shot->name, only) == NULL)
				continue;
			stage_open(&stage, shot->id, shot->argument, looks[k].width, 640);
			stage_wait(&stage, shot->wait);
			turn(150);
			for (n = 0; keys[n] != NULL; n++)
				if (*keys[n] != '\0')
					stage_key(&stage, keys[n]);
			picture(stage.window, name);
			g_assert_cmpint(gtk_widget_get_width(stage.panel), <=, looks[k].width);
			stage_close(&stage);
		}
	}
}

/* ---- main ------------------------------------------------------------------------ */

static gint
run_headless(gint argc, gchar **argv)
{
	g_autoptr(GPtrArray) args = g_ptr_array_new();
	gint i;

	g_ptr_array_add(args, (gpointer)"tools/ai-gui-headless.sh");
	g_ptr_array_add(args, (gpointer)"--size");
	g_ptr_array_add(args, (gpointer)"1400x1000");
	for (i = 0; i < argc; i++)
		g_ptr_array_add(args, argv[i]);
	g_ptr_array_add(args, NULL);
	g_setenv("AI_GUI_TIMEOUT", "500", FALSE);
	execv(args->pdata[0], (gchar **)args->pdata);
	g_printerr("tools/ai-gui-headless.sh cannot be run: %s\n", g_strerror(errno));
	return 77;
}

static void
make_project(void)
{
	const gchar *scratch = g_getenv("AI_GUI_SCRATCH");
	const gchar *argv[4];
	g_autoptr(GError) error = NULL;
	g_autofree gchar *err = NULL;
	g_autofree gchar *path = NULL;
	gint status = 0;

	g_assert_nonnull(scratch);
	project = g_build_filename(scratch, "ferry", NULL);
	bin = g_build_filename(scratch, "bin", NULL);
	argv[0] = "tests/fixtures/panel-project.bash";
	argv[1] = project;
	argv[2] = bin;
	argv[3] = NULL;
	g_spawn_sync(NULL, (gchar **)argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, NULL, &err, &status, &error);
	g_assert_no_error(error);
	if (status != 0)
		g_error("the project was not made: %s", err);
	path = g_strdup_printf("%s:%s", bin, g_getenv("PATH"));
	g_setenv("PATH", path, TRUE);
}

static void
make_session(void)
{
	g_autoptr(AiGuiOptions) options = g_new0(AiGuiOptions, 1);
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(GError) error = NULL;

	options->working_directory = g_strdup(project);
	options->provider = g_strdup("ollama");
	options->model = g_strdup("fixture-model");
	options->max_tokens = 1024;
	app = ADW_APPLICATION(adw_application_new("org.copyleft.AiGlib.PanelTest", G_APPLICATION_NON_UNIQUE));
	g_assert_true(g_application_register(G_APPLICATION(app), NULL, &error));
	window = ai_gui_window_new(app, options);
	g_object_ref(window);
	gtk_window_present(GTK_WINDOW(window));
	session = ai_gui_session_new(options, "ollama", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ai_conversation_set_provider(ai_gui_session_get_conversation(session), G_OBJECT(mock), NULL));
	turn(200);
}

int
main(int argc, char **argv)
{
	gboolean listing = FALSE;
	gint i, status;

	for (i = 1; i < argc; i++)
		listing = listing || strcmp(argv[i], "-l") == 0;
	if (!listing && g_getenv("AI_GUI_HEADLESS") == NULL)
		return run_headless(argc, argv);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/gui/panels/pictures", test_pictures);
	if (listing)
		return g_test_run();
	g_assert_true(gtk_init_check());
	adw_init();
	g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
	ai_gui_style_init("terminal", "light");
	make_project();
	make_session();
	status = g_test_run();
	g_clear_object(&session);
	gtk_window_destroy(GTK_WINDOW(window));
	g_clear_object(&window);
	turn(50);
	g_clear_object(&app);
	return status;
}

#else

static void
unavailable(void)
{
	g_test_skip("built without gtk4 and libadwaita");
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/gui/panels/unavailable", unavailable);
	return g_test_run();
}

#endif
