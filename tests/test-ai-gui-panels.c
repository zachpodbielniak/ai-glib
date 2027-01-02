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

#include "ai-gui-composer.h"
#include "ai-gui-hub.h"
#include "ai-gui-panel-diff-view.h"
#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"
#include "harness/ai-completion-private.h"
#include "ai-gui-project.h"
#include "ai-gui-style.h"

#include "core/ai-interaction-private.h"
#include "test-server.h"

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
static AiGuiHub *hub;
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
	if (stage->klass->set_session != NULL)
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
	guint i;

	if (directory == NULL)
		return;
	paintable = gtk_widget_paintable_new(widget);
	/* A window that is being laid out has no picture for a moment. */
	for (i = 0; node == NULL && i < 20; i++)
	{
		turn(i == 0 ? 500 : 60);
		snapshot = gtk_snapshot_new();
		gdk_paintable_snapshot(paintable, GDK_SNAPSHOT(snapshot), gtk_widget_get_width(widget), gtk_widget_get_height(widget));
		node = gtk_snapshot_free_to_node(snapshot);
	}
	g_assert_nonnull(node);
	texture = gsk_renderer_render_texture(gtk_native_get_renderer(gtk_widget_get_native(widget)), node, NULL);
	path = g_build_filename(directory, name, NULL);
	g_assert_true(gdk_texture_save_to_png(texture, path));
}

/* ---- what is asked of every panel ------------------------------------------------ */

static gchar *
git_says(const gchar *a, const gchar *b, const gchar *c)
{
	const gchar *argv[] = { "git", a, b, c, NULL };
	gchar *out = NULL;

	g_spawn_sync(project, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, &out, NULL, NULL, NULL);
	return g_strchomp(out);
}

static gchar *
contents(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);
	return text;
}

/* A machine with much to do takes its time. */
static void
until(const gchar *dir, const gchar *name, const gchar *text)
{
	guint i;

	for (i = 0; i < 400; i++)
	{
		g_autofree gchar *now = contents(dir, name);

		if (g_strcmp0(now, text) == 0)
			return;
		turn(25);
	}
	g_error("%s never became: %s", name, text);
}

static void
put(const gchar *dir, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* How many requests the forge's stand-in had. */
static guint
calls(const gchar *with)
{
	g_autofree gchar *text = contents(bin, "calls");
	const gchar *at = text;
	guint n = 0;

	while (at != NULL && (at = strstr(at, with)) != NULL)
	{
		n++;
		at++;
	}
	return n;
}

static GtkWidget *
button_with(GtkWidget *root, const gchar *label)
{
	g_autoptr(GPtrArray) buttons = g_ptr_array_new();
	guint i;

	collect(root, GTK_TYPE_BUTTON, buttons);
	for (i = 0; i < buttons->len; i++)
	{
		GtkWidget *button = g_ptr_array_index(buttons, i);

		if (gtk_widget_get_mapped(button) && g_strcmp0(gtk_button_get_label(GTK_BUTTON(button)), label) == 0)
			return button;
	}
	return NULL;
}

static void
press(Stage *stage, const gchar *label)
{
	GtkWidget *button = button_with(stage->panel, label);

	if (button == NULL)
	{
		g_autofree gchar *shown = words(stage->panel);

		g_error("there is no button \"%s\" in:\n%s", label, shown);
	}
	g_signal_emit_by_name(button, "clicked");
	turn(40);
}

/* The one on screen with that look; what it does may take the others away. */
static void
press_class(Stage *stage, const gchar *css)
{
	g_autoptr(GPtrArray) buttons = g_ptr_array_new();
	GtkWidget *found = NULL;
	guint i;

	collect(stage->panel, GTK_TYPE_BUTTON, buttons);
	for (i = 0; i < buttons->len && found == NULL; i++)
		if (gtk_widget_get_mapped(g_ptr_array_index(buttons, i)) && gtk_widget_has_css_class(g_ptr_array_index(buttons, i), css))
			found = g_ptr_array_index(buttons, i);
	g_assert_nonnull(found);
	g_signal_emit_by_name(found, "clicked");
	turn(40);
}

static void
type(Stage *stage, const gchar *text)
{
	g_autoptr(GPtrArray) views = g_ptr_array_new();
	guint i;

	collect(stage->panel, GTK_TYPE_TEXT_VIEW, views);
	for (i = 0; i < views->len; i++)
	{
		GtkTextView *view = g_ptr_array_index(views, i);

		if (gtk_widget_get_mapped(GTK_WIDGET(view)) && gtk_text_view_get_editable(view))
		{
			gtk_text_buffer_set_text(gtk_text_view_get_buffer(view), text, -1);
			return;
		}
	}
	g_error("there is nowhere to type");
}

static AiMinibuffer *
minibuffer(void)
{
	return ai_gui_window_get_minibuffer(window);
}

static void
choose(const gchar *value)
{
	g_assert_cmpint(ai_minibuffer_get_state(minibuffer()), ==, AI_MINIBUFFER_PROMPT);
	g_assert_true(ai_minibuffer_select(minibuffer(), value));
	ai_minibuffer_handle_key(minibuffer(), "RET");
	turn(40);
}

static void
test_every_panel(void)
{
	const AiGuiPanelClass * const *all = ai_gui_panel_list();
	GtkIconTheme *icons = gtk_icon_theme_get_for_display(gdk_display_get_default());
	guint i, k;

	for (i = 0; all[i] != NULL; i++)
	{
		const AiGuiAct *act;
		g_autoptr(GHashTable) keys = g_hash_table_new(g_str_hash, g_str_equal);
		Stage stage;

		g_test_message("%s", all[i]->id);
		g_assert_true(ai_gui_panel_find(all[i]->id) == all[i]);
		if (all[i]->action != NULL)
			g_assert_true(ai_action_is_known(all[i]->action));
		g_assert_true(gtk_icon_theme_has_icon(icons, all[i]->icon));

		/* Gone while it reads: now, a little later, and much later. */
		for (k = 0; k < 3; k++)
		{
			stage_open(&stage, all[i]->id, NULL, 320, 480);
			turn(k * 15);
			stage_close(&stage);
		}

		/* The rest is about panels made with the kit; the side question is
		 * a conversation of its own. */
		stage_open(&stage, all[i]->id, NULL, 320, 480);
		if (!AI_GUI_IS_KIT(stage.panel))
		{
			stage_close(&stage);
			continue;
		}

		/* The session goes away and comes back. */
		turn(60);
		stage.klass->set_session(stage.panel, NULL);
		turn(60);
		stage.klass->set_session(stage.panel, session);
		turn(200);
		/* One that is not made of the kit (a side question) has no acts
		 * to look at, and was opened and closed like the others. */
		if (!AI_GUI_IS_KIT(stage.panel))
		{
			stage_close(&stage);
			continue;
		}
		for (act = ai_gui_kit_get_acts(AI_GUI_KIT(stage.panel)); act != NULL && act->label != NULL; act++)
		{
			if (act->icon != NULL && !gtk_icon_theme_has_icon(icons, act->icon))
				g_error("%s: there is no icon %s", all[i]->id, act->icon);
			/* In the head there is room for a picture and no word. */
			if ((act->flags & (AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY)) == (AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY))
				g_assert_nonnull(act->icon);
			if (act->key != NULL && act->why_not == NULL)
				g_assert_true(g_hash_table_add(keys, (gpointer)act->key));
			g_assert_true(act->run != NULL);
		}
		/* ? says the keys, and any key ends it. */
		stage_key(&stage, "?");
		{
			g_autofree gchar *shown = words(stage.panel);

			g_assert_nonnull(strstr(shown, "Every panel"));
		}
		stage_key(&stage, "ESC");
		stage_close(&stage);
	}
	turn(300);
}

/* A stop in the forge is no stop in the window. */
static void
test_heartbeat(void)
{
	Stage stage;
	gint64 last, longest = 0, until;

	g_setenv("GH_STALL", "1.2", TRUE);
	stage_open(&stage, "pr", NULL, 900, 600);
	last = g_get_monotonic_time();
	until = last + G_USEC_PER_SEC;
	while (g_get_monotonic_time() < until)
	{
		gint64 now;

		turn(5);
		now = g_get_monotonic_time();
		longest = MAX(longest, now - last);
		last = now;
	}
	g_test_message("longest turn %" G_GINT64_FORMAT " us", longest);
	g_assert_cmpint(longest, <, 250000);
	{
		g_autofree gchar *shown = words(stage.panel);

		g_assert_nonnull(strstr(shown, "Asking the forge"));
	}
	stage_close(&stage);
	g_unsetenv("GH_STALL");
	turn(1500);
}

static gboolean said_yes;

static void
on_yes(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	said_yes = TRUE;
}

static void
test_confirm(void)
{
	Stage stage;
	AiGuiKit *kit;

	stage_open(&stage, "approvals", NULL, 320, 480);
	stage_wait(&stage, "rules");
	kit = AI_GUI_KIT(stage.panel);

	/* Enter at once: the first answer is no. */
	said_yes = FALSE;
	ai_gui_kit_confirm(kit, "Sure?", "a\xe2\x80\xae" "b", "Do it", TRUE, on_yes, NULL, NULL);
	turn(50);
	{
		g_autofree gchar *shown = words(stage.panel);

		/* What would hide is spelled out. */
		g_assert_nonnull(strstr(shown, "<U+202E>"));
	}
	ai_minibuffer_handle_key(minibuffer(), "RET");
	turn(50);
	g_assert_false(said_yes);
	g_assert_null(button_with(stage.panel, "Do it"));
	g_assert_cmpint(ai_minibuffer_get_state(minibuffer()), !=, AI_MINIBUFFER_PROMPT);

	/* ESC in the panel takes the one in the minibuffer with it. */
	ai_gui_kit_confirm(kit, "Sure?", "x", "Do it", TRUE, on_yes, NULL, NULL);
	stage_key(&stage, "ESC");
	g_assert_false(said_yes);
	g_assert_cmpint(ai_minibuffer_get_state(minibuffer()), !=, AI_MINIBUFFER_PROMPT);

	/* And the other way round. */
	ai_gui_kit_confirm(kit, "Sure?", "x", "Do it", TRUE, on_yes, NULL, NULL);
	ai_minibuffer_cancel(minibuffer());
	turn(50);
	g_assert_null(button_with(stage.panel, "Do it"));
	g_assert_false(said_yes);

	ai_gui_kit_confirm(kit, "Sure?", "x", "Do it", TRUE, on_yes, NULL, NULL);
	turn(50);
	press(&stage, "Do it");
	g_assert_true(said_yes);

	/* The question goes with the panel. */
	said_yes = FALSE;
	ai_gui_kit_confirm(kit, "Sure?", "x", "Do it", TRUE, on_yes, NULL, NULL);
	stage_close(&stage);
	g_assert_cmpint(ai_minibuffer_get_state(minibuffer()), !=, AI_MINIBUFFER_PROMPT);
	g_assert_false(said_yes);
}

/* ---- one by one ------------------------------------------------------------------- */

/*
 * The branch moved on after the diff was read.  Nothing is posted, the
 * sentence says why, and what was written is still there -- also after the
 * diff was read again.
 */
static void
test_review_refused(void)
{
	g_autofree gchar *head = git_says("rev-parse", "retry-backoff", NULL);
	g_autofree gchar *old_answer = contents(bin, "answers/repos_ada_ferry_pulls_41");
	g_autofree gchar *newer = NULL;
	g_autofree gchar *compare = NULL;
	g_auto(GStrv) parts = NULL;
	guint posted;
	Stage stage;

	stage_open(&stage, "pr", NULL, 900, 600);
	stage_wait(&stage, "tests with a sanitizer");
	stage_close(&stage);

	g_object_set_data_full(G_OBJECT(window), "ai-shown-request", NULL, NULL);
	stage_open(&stage, "diff", "pr 41", 900, 600);
	stage_wait(&stage, "#41 at");
	stage_key(&stage, "J");
	stage_key(&stage, "c");
	type(&stage, "Is this still right for a large attempt?");
	press_class(&stage, "circular");
	stage_wait(&stage, "1 comment");

	parts = g_strsplit(old_answer, head, -1);
	newer = g_strjoinv("2222222222222222222222222222222222222222", parts);
	put(bin, "answers/repos_ada_ferry_pulls_41", newer);
	compare = g_strdup_printf("answers/repos_ada_ferry_compare_%s___2222222222222222222222222222222222222222_per_page_1", head);
	put(bin, compare, "{\"status\":\"ahead\",\"ahead_by\":2,\"behind_by\":0,\"total_commits\":2}");
	posted = calls("--method POST");

	stage_key(&stage, "P");
	choose("comment");
	stage_wait(&stage, "If somebody pushed since");
	press(&stage, "Post the comments");
	stage_wait(&stage, "since you looked");
	g_assert_cmpuint(calls("--method POST"), ==, posted);
	{
		g_autofree gchar *shown = words(stage.panel);

		g_assert_nonnull(strstr(shown, "1 comment"));
		g_assert_nonnull(strstr(shown, "Read again"));
	}
	press(&stage, "Read again");
	stage_wait(&stage, "#41 at 222222222");
	stage_wait(&stage, "1 comment");
	g_assert_cmpuint(calls("--method POST"), ==, posted);
	stage_close(&stage);
	put(bin, "answers/repos_ada_ferry_pulls_41", old_answer);
}

static void
test_commit(void)
{
	Stage stage;
	g_autofree gchar *before = git_says("rev-parse", "HEAD", NULL);
	g_autofree gchar *after = NULL;
	g_autofree gchar *subject = NULL;
	g_autofree gchar *files = NULL;
	g_autofree gchar *still = NULL;

	put(project, "<b>bold<b> $(touch owned).txt", "hostile\n");
	stage_open(&stage, "changes", NULL, 900, 600);
	stage_wait(&stage, "<b>bold<b> $(touch owned).txt");
	g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), NULL) == FALSE);
	{
		g_autofree gchar *id = g_strdup_printf("%s\n4\n<b>bold<b> $(touch owned).txt", project);

		g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), id));
	}
	stage_key(&stage, "SPC");
	turn(600);
	still = git_says("diff", "--cached", "--name-only");
	g_assert_nonnull(strstr(still, "$(touch owned)"));

	/* Left without an answer: no commit. */
	stage_key(&stage, "c");
	choose("self");
	stage_wait(&stage, "What is staged goes in");
	stage_key(&stage, "ESC");
	turn(200);
	after = git_says("rev-parse", "HEAD", NULL);
	g_assert_cmpstr(after, ==, before);

	stage_key(&stage, "c");
	choose("self");
	type(&stage, "Keep a name as it is\n\nAlso when it looks like a command.");
	press(&stage, "Commit");
	turn(1000);
	g_free(after);
	after = git_says("rev-parse", "HEAD", NULL);
	g_assert_cmpstr(after, !=, before);
	subject = git_says("log", "-1", "--format=%s");
	g_assert_cmpstr(subject, ==, "Keep a name as it is");
	files = git_says("show", "--name-only", "--format=");
	/* What was not staged is not in it. */
	g_assert_null(strstr(files, "relay.c"));
	{
		g_autofree gchar *owned = g_build_filename(project, "owned", NULL);

		g_assert_false(g_file_test(owned, G_FILE_TEST_EXISTS));
	}

	/* Pushing says where to, and asks. */
	stage_wait(&stage, "1 to push");
	stage_key(&stage, "p");
	stage_wait(&stage, "Keep a name as it is");
	{
		g_autofree gchar *shown = words(stage.panel);

		g_assert_nonnull(strstr(shown, "Push to origin retry-backoff?"));
	}
	press(&stage, "Cancel");
	g_clear_pointer(&still, g_free);
	still = git_says("log", "--oneline", "@{push}..HEAD");
	g_assert_nonnull(strstr(still, "Keep a name"));
	stage_close(&stage);
}

/* Several files at once, and one that is thrown away: named whole, kept
 * first, and no other with it. */
static void
test_several(void)
{
	static const gchar *const NAMES[] = { "mark-a.txt", "mark-b.txt", "mark-c.txt" };
	Stage stage;
	g_autofree gchar *staged = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(NAMES); i++)
		put(project, NAMES[i], "mine\n");
	stage_open(&stage, "changes", NULL, 320, 640);
	stage_wait(&stage, "mark-c.txt");
	for (i = 0; i < 2; i++)
	{
		g_autofree gchar *id = g_strdup_printf("%s\n4\n%s", project, NAMES[i]);

		g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), id));
		stage_key(&stage, "m");
	}
	g_assert_cmpuint(ai_gui_kit_get_n_marked(AI_GUI_KIT(stage.panel)), ==, 2);
	picture(stage.window, "changes-marked.png");
	stage_key(&stage, "SPC");
	for (i = 0; i < 200; i++)
	{
		g_free(staged);
		staged = git_says("diff", "--cached", "--name-only");
		if (strstr(staged, "mark-b.txt") != NULL)
			break;
		turn(25);
	}
	g_assert_nonnull(strstr(staged, "mark-a.txt"));
	g_assert_null(strstr(staged, "mark-c.txt"));
	g_assert_cmpuint(ai_gui_kit_get_n_marked(AI_GUI_KIT(stage.panel)), ==, 0);
	turn(400);

	{
		g_autofree gchar *id = g_strdup_printf("%s\n4\n%s", project, NAMES[2]);

		g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), id));
	}
	stage_key(&stage, "x");
	stage_wait(&stage, "Discard the changes of mark-c.txt?");
	{
		g_autofree gchar *shown = words(stage.panel);
		g_autofree gchar *whole = g_build_filename(project, NAMES[2], NULL);

		g_assert_nonnull(strstr(shown, whole));
		g_assert_nonnull(strstr(shown, "is deleted"));
	}
	picture(stage.window, "changes-discard.png");
	press(&stage, "Cancel");
	until(project, NAMES[2], "mine\n");
	stage_key(&stage, "x");
	stage_wait(&stage, "Discard the changes of mark-c.txt?");
	press_class(&stage, "destructive-action");
	until(project, NAMES[2], NULL);
	until(project, NAMES[0], "mine\n");
	{
		g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(project,
			ai_gui_kit_session_id(AI_GUI_KIT(stage.panel)));
		GList *list;
		GList *l;
		gboolean kept = FALSE;

		turn(300);
		list = ai_checkpoint_store_list(store, NULL, NULL);
		for (l = list; l != NULL; l = l->next)
			kept = kept || g_strcmp0(ai_checkpoint_get_label(l->data), "Before discarding mark-c.txt") == 0;
		g_list_free_full(list, g_object_unref);
		g_assert_true(kept);
	}
	stage_close(&stage);
	g_free(git_says("rm", "-fq", "mark-a.txt"));
	g_free(git_says("rm", "-fq", "mark-b.txt"));
}

static void
test_checkpoint(void)
{
	Stage stage;
	g_autofree gchar *mine = contents(project, "src/net/relay.c");
	g_autofree gchar *now = NULL;

	stage_open(&stage, "checkpoints", NULL, 900, 600);
	stage_wait(&stage, "After turn 0");
	g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), "2"));
	stage_key(&stage, "RET");
	stage_wait(&stage, "src/net/relay.c");
	press(&stage, "Cancel");
	now = contents(project, "src/net/relay.c");
	g_assert_cmpstr(now, ==, mine);

	/* The plan names every file, so the button does as well. */
	stage_key(&stage, "RET");
	stage_wait(&stage, "src/net/relay.c");
	press_class(&stage, "destructive-action");
	until(project, "src/net/relay.c", "/* nothing */\n");
	turn(300);

	/* And back. */
	stage_key(&stage, "u");
	stage_wait(&stage, "src/net/relay.c");
	press_class(&stage, "destructive-action");
	until(project, "src/net/relay.c", mine);
	stage_close(&stage);

	/* From the menu of a turn: its own plan at once, and a word when it
	 * has none. */
	stage_open(&stage, "checkpoints", "turn 1", 900, 600);
	stage_wait(&stage, "Go back to");
	stage_wait(&stage, "src/net/relay.c");
	press(&stage, "Cancel");
	stage_close(&stage);
	stage_open(&stage, "checkpoints", "turn 99", 320, 600);
	stage_wait(&stage, "no checkpoint from before turn 99");
	stage_close(&stage);
}

static void
test_editing(void)
{
	Stage stage;
	g_autofree gchar *now = NULL;

	put(project, "plan.txt", "first\n");
	stage_open(&stage, "files", "plan.txt", 900, 600);
	stage_wait(&stage, "plan.txt");
	turn(300);
	type(&stage, "second\n");
	stage_key(&stage, "C-s");
	until(project, "plan.txt", "second\n");
	turn(300);

	/* An agent wrote it meanwhile. */
	type(&stage, "mine\n");
	put(project, "plan.txt", "theirs\n");
	stage_key(&stage, "C-s");
	stage_wait(&stage, "Somebody else changed this file");
	g_free(now);
	now = contents(project, "plan.txt");
	g_assert_cmpstr(now, ==, "theirs\n");
	press(&stage, "Cancel");

	/* Typed and not saved outlives the panel. */
	stage_close(&stage);
	stage_open(&stage, "files", "plan.txt", 900, 600);
	turn(700);
	stage_key(&stage, "C-s");
	until(project, "plan.txt", "mine\n");
	stage_close(&stage);

	/* Outside: read, and no more. */
	stage_open(&stage, "files", "outside-link", 900, 600);
	stage_wait(&stage, "Outside the project");
	stage_close(&stage);
}

/* Comments on lines of a file: they follow the lines, are there again, and
 * go into the message and nowhere by themselves. */
static void
test_file_comments(void)
{
	AiGuiComposer *composer = AI_GUI_COMPOSER(ai_gui_window_get_composer(window));
	Stage stage;

	put(project, "notes.txt", "alpha\nbeta\ngamma\ndelta\n");
	stage_open(&stage, "files", "notes.txt:3", 900, 640);
	stage_wait(&stage, "notes.txt");
	turn(500);
	stage_key(&stage, "c");
	{
		g_autoptr(GPtrArray) views = g_ptr_array_new();
		guint i;

		/* the field, not the text */
		collect(stage.panel, GTK_TYPE_TEXT_VIEW, views);
		for (i = 0; i < views->len; i++)
			if (gtk_widget_get_mapped(g_ptr_array_index(views, i)) && !gtk_widget_has_css_class(g_ptr_array_index(views, i), "aip-editor"))
				gtk_text_buffer_set_text(gtk_text_view_get_buffer(g_ptr_array_index(views, i)), "why not epsilon?", -1);
	}
	press_class(&stage, "circular");
	stage_wait(&stage, "notes.txt:3  why not epsilon?");
	picture(stage.window, "files-comments.png");
	type(&stage, "new first line\nalpha\nbeta\ngamma\ndelta\n");
	stage_key(&stage, "S");
	{
		g_autofree gchar *draft = ai_gui_composer_get_text(composer);

		g_assert_nonnull(strstr(draft, "1. notes.txt:4\n```\ngamma\n```\nwhy not epsilon?"));
	}
	ai_gui_composer_set_text(composer, "");
	turn(300);
	stage_close(&stage);

	/* kept for the next time, and deleted when that is said */
	stage_open(&stage, "files", NULL, 900, 640);
	stage_wait(&stage, "why not epsilon?");
	stage_key(&stage, "D");
	stage_wait(&stage, "Delete every comment");
	press_class(&stage, "destructive-action");
	turn(300);
	{
		g_autofree gchar *shown = words(stage.panel);
		g_autofree gchar *path = g_build_filename(project, "notes.txt", NULL);

		g_assert_null(strstr(shown, "why not epsilon?"));
		g_unlink(path);
	}
	stage_close(&stage);
}

static void
test_script(void)
{
	Stage stage;

	stage_open(&stage, "scripts", "test", 900, 600);
	/* All of the command is there before it can be allowed. */
	stage_wait(&stage, "for i in 1 2 3; do echo");
	press(&stage, "Cancel");
	turn(200);
	{
		g_autofree gchar *shown = words(stage.panel);

		g_assert_null(strstr(shown, "running"));
		g_assert_null(strstr(shown, "done\n"));
	}
	ai_gui_kit_select(AI_GUI_KIT(stage.panel), "test");
	stage_key(&stage, "e");
	press(&stage, "Allow this command and run it");
	turn(1500);
	{
		g_autoptr(GPtrArray) views = g_ptr_array_new();
		GtkTextIter start, end;
		g_autofree gchar *text = NULL;

		turn(200);
		collect(stage.panel, GTK_TYPE_TEXT_VIEW, views);
		g_assert_cmpuint(views->len, ==, 1);
		gtk_text_buffer_get_bounds(gtk_text_view_get_buffer(views->pdata[0]), &start, &end);
		text = gtk_text_buffer_get_text(gtk_text_view_get_buffer(views->pdata[0]), &start, &end, FALSE);
		g_assert_nonnull(strstr(text, "test 3 ok\n"));
		g_assert_nonnull(strstr(text, "status 0"));
	}
	stage_close(&stage);
}

/* Moving through twenty thousand lines takes no longer than through ten. */
static void
test_large_diff(void)
{
	Stage stage;
	g_autoptr(GString) text = g_string_new(NULL);
	g_autoptr(GPtrArray) views = g_ptr_array_new();
	GtkWidget *view;
	gint64 began, took;
	guint i;

	for (i = 0; i < 20000; i++)
		g_string_append_printf(text, "line %u with some words in it that are long enough to matter\n", i);
	put(project, "long.txt", text->str);
	stage_open(&stage, "diff", "uncommitted", 900, 700);
	stage_wait(&stage, "long.txt");
	turn(2500);
	collect(stage.panel, AI_GUI_TYPE_DIFF_VIEW, views);
	g_assert_cmpuint(views->len, ==, 1);
	view = views->pdata[0];
	began = g_get_monotonic_time();
	for (i = 0; i < 100; i++)
	{
		GtkSnapshot *snapshot = gtk_snapshot_new();
		GskRenderNode *node;

		stage.klass->key(stage.panel, "C-d");
		while (g_main_context_iteration(NULL, FALSE));
		GTK_WIDGET_GET_CLASS(view)->snapshot(view, snapshot);
		node = gtk_snapshot_free_to_node(snapshot);
		g_assert_nonnull(node);
		gsk_render_node_unref(node);
	}
	took = (g_get_monotonic_time() - began) / 100;
	g_test_message("half a page: %" G_GINT64_FORMAT " us", took);
	g_assert_cmpint(took, <, 40000);
	began = g_get_monotonic_time();
	stage.klass->key(stage.panel, "G");
	g_assert_cmpint(g_get_monotonic_time() - began, <, 40000);
	stage_close(&stage);
	{
		g_autofree gchar *path = g_build_filename(project, "long.txt", NULL);

		g_unlink(path);
	}
}

/* Jira's list: mine at first, then what is searched for, with its comments,
 * and a beginning for work on one.  Without a tracker, how to have one. */
static void
test_trackers(void)
{
	static const gchar answer[] =
		"{\"key\":\"FER-7\",\"fields\":{\"summary\":\"Relays lose the first message\",\"description\":\"Only after a *restart*.\","
		"\"status\":{\"name\":\"In Progress\"},\"assignee\":{\"displayName\":\"Ada\"},\"labels\":[\"relay\"],"
		"\"comment\":{\"comments\":[{\"author\":{\"displayName\":\"Grace\"},\"body\":\"Seen twice today\",\"created\":\"2026-12-30T08:00:00Z\"}]}},"
		"\"issues\":[{\"key\":\"FER-7\",\"fields\":{\"summary\":\"Relays lose the first message\",\"status\":{\"name\":\"In Progress\"},"
		"\"assignee\":{\"displayName\":\"Ada\"},\"labels\":[\"relay\"]}}]}";
	TServer *jira;
	Stage stage;
	g_autofree gchar *asked = NULL;
	g_autofree gchar *url = NULL;
	g_auto(GStrv) links = NULL;
	AiGuiComposer *composer = AI_GUI_COMPOSER(ai_gui_window_get_composer(window));

	stage_open(&stage, "issues", NULL, 900, 640);
	stage_wait(&stage, "Jira and Linear are not set up");
	g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), "set up"));
	stage_wait(&stage, "JIRA_API_TOKEN");
	picture(stage.window, "issues-no-tracker.png");
	stage_close(&stage);

	jira = tserver_new();
	tserver_set_response(jira, 200, answer);
	g_setenv("JIRA_URL", jira->base_url, TRUE);
	g_setenv("JIRA_EMAIL", "ada@example.org", TRUE);
	g_setenv("JIRA_API_TOKEN", "not-a-secret", TRUE);
	stage_open(&stage, "issues", NULL, 900, 640);
	stage_wait(&stage, "Jira: yours");
	stage_wait(&stage, "Relays lose the first message");
	g_assert_nonnull(strstr(jira->last_query, "currentUser()"));
	url = g_strdup_printf("%s/browse/FER-7", jira->base_url);
	{
		g_autofree gchar *id = g_strdup_printf("tracker %s", url);

		g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), id));
	}
	stage_wait(&stage, "Seen twice today");
	picture(stage.window, "issues-jira.png");

	stage_key(&stage, "f");
	ai_minibuffer_insert(minibuffer(), "lost message");
	ai_minibuffer_handle_key(minibuffer(), "RET");
	stage_wait(&stage, "lost message");
	asked = g_strdup(jira->last_query);
	g_assert_nonnull(strstr(asked, "text ~ \"lost message\""));

	stage_wait(&stage, "Relays lose the first message");
	{
		g_autofree gchar *id = g_strdup_printf("tracker %s", url);

		g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), id));
	}
	stage_key(&stage, "w");
	choose("here");
	if (ai_gui_session_get_work(session) != NULL)
	{
		links = ai_work_session_dup_links(ai_gui_session_get_work(session));
		g_assert_true(g_strv_contains((const gchar * const *)links, url));
		ai_work_session_remove_link(ai_gui_session_get_work(session), url);
	}
	{
		g_autofree gchar *draft = ai_gui_composer_get_text(composer);

		g_assert_nonnull(strstr(draft, "FER-7 Relays lose the first message"));
		g_assert_nonnull(strstr(draft, url));
		/* what others wrote is not put into the person's mouth */
		g_assert_null(strstr(draft, "restart"));
	}
	ai_gui_composer_set_text(composer, "");
	stage_close(&stage);
	g_unsetenv("JIRA_URL");
	g_unsetenv("JIRA_EMAIL");
	g_unsetenv("JIRA_API_TOKEN");
	tserver_free(jira);
}

static void
native_session(const gchar *directory, const gchar *id, const gchar *question, const gchar *answer)
{
	g_autofree gchar *name = g_strdup(directory);
	g_autofree gchar *folder = NULL;
	g_autofree gchar *file = g_strdup_printf("%s.jsonl", id);
	g_autofree gchar *text = g_strdup_printf(
		"{\"type\":\"user\",\"cwd\":\"%s\",\"sessionId\":\"%s\",\"timestamp\":\"2026-12-30T08:00:00Z\",\"message\":{\"role\":\"user\",\"content\":\"%s\"}}\n"
		"{\"type\":\"assistant\",\"cwd\":\"%s\",\"sessionId\":\"%s\",\"timestamp\":\"2026-12-30T08:01:00Z\",\"message\":{\"role\":\"assistant\",\"content\":"
		"[{\"type\":\"text\",\"text\":\"%s\"}]}}\n", directory, id, question, directory, id, answer);
	gchar *p;

	for (p = name; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p))
			*p = '-';
	folder = g_build_filename(g_get_home_dir(), ".claude", "projects", name, NULL);
	g_assert_cmpint(g_mkdir_with_parents(folder, 0700), ==, 0);
	put(folder, file, text);
}

static AdwDialog *
wait_dialog(const gchar *text)
{
	guint i;

	for (i = 0; i < 400; i++)
	{
		AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
		g_autofree gchar *shown = dialog != NULL ? words(GTK_WIDGET(dialog)) : NULL;

		if (shown != NULL && strstr(shown, text) != NULL)
			return dialog;
		turn(25);
	}
	g_error("no question with \"%s\"", text);
	return NULL;
}

/* A conversation in a worktree of its own: what the project wants to run in
 * it is asked about with its command, and runs on a yes only. */
static void
test_worktree_session(void)
{
	guint i;

	for (i = 0; i < 2; i++)
	{
		AiGuiStart *start = g_new0(AiGuiStart, 1);
		AdwDialog *dialog;
		AiGuiSession *made;
		const gchar *url = NULL;
		g_autofree gchar *ran = NULL;

		start->branch = g_strdup_printf("work/ready-%u", i);
		start->url = g_strdup("https://github.com/ada/ferry/issues/17");
		start->title = g_strdup("Clients retry in step");
		start->draft = g_strdup("Work on it");
		ai_gui_project_start(window, project, start);
		dialog = wait_dialog("make deps");
		if (i == 0)
			picture(GTK_WIDGET(window), "worktree-script.png");
		made = ai_gui_window_get_session(window);
		g_assert_cmpstr(ai_gui_session_get_working_directory(made), !=, project);
		g_assert_true(ai_thread_get_link(ai_gui_session_get_thread(made), 0, &url, NULL, NULL, NULL));
		g_assert_cmpstr(url, ==, "https://github.com/ada/ferry/issues/17");
		ran = g_build_filename(ai_gui_session_get_working_directory(made), "deps-are-here", NULL);
		g_assert_false(g_file_test(ran, G_FILE_TEST_EXISTS));
		g_signal_emit_by_name(dialog, i == 0 ? "response::no" : "response::allow", i == 0 ? "no" : "allow");
		adw_dialog_force_close(dialog);
		if (i == 1)
			until(ai_gui_session_get_working_directory(made), "deps-are-here", "");
		turn(200);
		g_assert_true(g_file_test(ran, G_FILE_TEST_EXISTS) == (i == 1));
	}
	turn(300);
}

/* Another program's conversation: seen before it is taken, taken once, and
 * left as it is over there. */
static void
test_import(void)
{
	Stage stage;
	AiGuiSession *taken;
	AiGuiSessionStore *store = ai_gui_hub_get_store(hub);
	guint before = ai_gui_session_store_get_n_sessions(store);

	native_session(project, "0aa1", "Why does the relay wait twice?", "Because `retry()` is called in **both** places.");
	native_session("/srv/gone/harbour", "0bb2", "Rename the harbour module", "Done.");

	stage_open(&stage, "import", NULL, 900, 640);
	stage_wait(&stage, "1 session of this project");
	stage_wait(&stage, "Why does the relay wait twice?");
	stage_wait(&stage, "is called in both places");
	picture(stage.window, "import.png");
	stage_key(&stage, "a");
	stage_wait(&stage, "2 sessions of every project");
	stage_wait(&stage, "harbour");
	stage_key(&stage, "a");
	stage_wait(&stage, "1 session of this project");
	stage_key(&stage, "i");
	stage_wait(&stage, "here");
	g_assert_cmpuint(ai_gui_session_store_get_n_sessions(store), ==, before + 1);
	taken = ai_gui_window_find_native(window, "claude-code", "0aa1");
	g_assert_nonnull(taken);
	g_assert_cmpstr(ai_gui_session_get_title(taken), ==, "Why does the relay wait twice?");
	g_assert_cmpstr(ai_gui_session_get_working_directory(taken), ==, project);
	g_assert_cmpuint(ai_thread_get_n_messages(ai_gui_session_get_thread(taken)), ==, 2);
	/* again: it goes there and makes no second one */
	stage_key(&stage, "i");
	turn(200);
	g_assert_cmpuint(ai_gui_session_store_get_n_sessions(store), ==, before + 1);
	g_assert_true(ai_gui_window_get_session(window) == taken);

	/* one whose folder has gone goes on here, with the words */
	stage_key(&stage, "a");
	stage_wait(&stage, "2 sessions of every project");
	stage_key(&stage, "G");
	stage_key(&stage, "g");
	{
		guint i;

		for (i = 0; i < ai_gui_kit_get_n_rows(AI_GUI_KIT(stage.panel)); i++)
		{
			AiGuiRow *row = ai_gui_kit_get_row(AI_GUI_KIT(stage.panel), i);

			if (strstr(row->title, "harbour") != NULL)
				g_assert_true(ai_gui_kit_select(AI_GUI_KIT(stage.panel), row->id));
		}
	}
	stage_key(&stage, "i");
	{
		guint i;

		for (i = 0; i < 200 && ai_gui_session_store_get_n_sessions(store) != before + 2; i++)
			turn(25);
	}
	g_assert_cmpuint(ai_gui_session_store_get_n_sessions(store), ==, before + 2);
	g_assert_null(ai_gui_window_find_native(window, "claude-code", "0bb2"));
	stage_close(&stage);
}

static void
test_agent_message(void)
{
	Stage stage;

	stage_open(&stage, "agent", "agent-1", 320, 600);
	stage_wait(&stage, "three callers");
	type(&stage, "Also look in tests/");
	press_class(&stage, "circular");
	stage_wait(&stage, "Also look in tests/");
	stage_close(&stage);
}

/* An agent and a comparison on a machine of the configuration.  Its ssh is
 * a script that runs the command here, and its `ai` says what it was told. */
static void
test_machine(void)
{
	static const gchar *const FAKE[][2] = {
		{ "ssh", "#!/bin/bash\nPATH=\"${0%/*}:$PATH\" exec /bin/sh -c \"${@: -1}\"\n" },
		{ "ai", "#!/bin/bash\necho \"buildbox ran: $* < $(cat)\"\n" }
	};
	AiBrigade *brigade = ai_conversation_get_brigade(ai_gui_session_get_conversation(session));
	g_autoptr(AiSshWorker) worker = ai_ssh_worker_new("buildbox.example", NULL);
	g_autofree gchar *dir = g_dir_make_tmp("ai-gui-machine-XXXXXX", NULL);
	g_autofree gchar *ssh = g_build_filename(dir, "ssh", NULL);
	Stage stage;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(FAKE); i++)
	{
		g_autofree gchar *path = g_build_filename(dir, FAKE[i][0], NULL);

		g_assert_true(g_file_set_contents_full(path, FAKE[i][1], -1, G_FILE_SET_CONTENTS_NONE, 0755, NULL));
	}
	ai_ssh_worker_set_ssh_program(worker, ssh);
	g_assert_true(ai_brigade_add_machine(brigade, "buildbox", AI_AGENT_WORKER(worker), NULL));

	stage_open(&stage, "agents", NULL, 420, 700);
	stage_key(&stage, "n");
	type(&stage, "Count the tests");
	press(&stage, "Choose a model");
	choose("buildbox:claude-code");
	/* Where it goes, and that the prompt goes with it, before the yes. */
	stage_wait(&stage, "Start an agent on claude-code on buildbox?");
	stage_wait(&stage, "This prompt is sent to it");
	press(&stage, "Start it");
	stage_wait(&stage, "claude-code on buildbox");
	stage_close(&stage);

	stage_open(&stage, "fanout", "Say where you are", 700, 600);
	stage_key(&stage, "m");
	choose("buildbox:");
	stage_wait(&stage, "buildbox, with what it uses by default");
	stage_key(&stage, "S");
	stage_wait(&stage, "the prompt is sent there");
	press(&stage, "Start 1 run");
	stage_wait(&stage, "buildbox ran:");
	stage_wait(&stage, "Say where you are");
	stage_close(&stage);
}

/* What is left in every account: the program is asked and its answer is
 * there.  The claude here answers one control request, as the real one. */
static void
test_pool(void)
{
	static const gchar FAKE[] =
		"#!/bin/bash\n"
		"IFS= read -r line\n"
		"id=\"${line#*\\\"request_id\\\":\\\"}\"\n"
		"printf '{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\",\"request_id\":\"%s\",\"response\":"
		"{\"subscription_type\":\"max\",\"rate_limits_available\":true,\"rate_limits\":"
		"{\"five_hour\":{\"utilization\":15,\"resets_at\":\"2099-09-28T02:30:00+00:00\"}}}}}\\n' \"${id%%\\\"*}\"\n"
		"cat > /dev/null\n";
	g_autofree gchar *dir = g_dir_make_tmp("ai-gui-pool-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "claude", NULL);
	Stage stage;

	g_assert_true(g_file_set_contents_full(path, FAKE, -1, G_FILE_SET_CONTENTS_NONE, 0755, NULL));
	g_setenv("CLAUDE_CODE_PATH", path, TRUE);
	g_setenv("CODEX_PATH", "/nonexistent/codex", TRUE);
	stage_open(&stage, "usage", NULL, 420, 700);
	stage_wait(&stage, "Today");
	stage_key(&stage, "L");
	stage_wait(&stage, "All accounts on this machine");
	stage_wait(&stage, "85% left");
	stage_close(&stage);
	g_unsetenv("CLAUDE_CODE_PATH");
	g_unsetenv("CODEX_PATH");
}

/* ---- what the message box completes ---- */

static GMutex gate;
static GCond opened;
static gboolean shut;

static void
slow_directory(const gchar *directory)
{
	g_mutex_lock(&gate);
	while (shut)
		g_cond_wait(&opened, &gate);
	g_mutex_unlock(&gate);
}

static void
composer_type(const gchar *text)
{
	g_autoptr(GPtrArray) views = g_ptr_array_new();
	GtkTextBuffer *buffer;

	collect(ai_gui_window_get_composer(window), GTK_TYPE_TEXT_VIEW, views);
	g_assert_cmpuint(views->len, >, 0);
	buffer = gtk_text_view_get_buffer(g_ptr_array_index(views, 0));
	gtk_text_buffer_set_text(buffer, "", -1);
	gtk_text_buffer_insert_at_cursor(buffer, text, -1);
}

static void
composer_offers(const gchar *text)
{
	guint i;

	for (i = 0; i < 400; i++)
	{
		g_autofree gchar *shown = words(ai_gui_window_get_composer(window));

		if (strstr(shown, text) != NULL)
			return;
		turn(25);
	}
	g_error("the message box never offered \"%s\"", text);
}

/* '#' has the issues of the forge beside its requests; '@' reads the folder
 * on a worker, and the window goes on while the folder does not answer. */
static void
test_composer_completes(void)
{
	guint i;

	ai_gui_window_go_to_session(window, session);
	turn(200);
	composer_type("#");
	composer_offers("Clients retry in step");
	composer_offers("Wait longer");
	picture(GTK_WIDGET(window), "issues-complete.png");

	shut = TRUE;
	ai_completion_before_read_internal = slow_directory;
	composer_type("@src/net/re");
	for (i = 0; i < 20; i++)
		turn(10);
	{
		g_autofree gchar *shown = words(ai_gui_window_get_composer(window));

		g_assert_null(strstr(shown, "retry.c"));
	}
	g_mutex_lock(&gate);
	shut = FALSE;
	g_cond_broadcast(&opened);
	g_mutex_unlock(&gate);
	composer_offers("retry.c");
	ai_completion_before_read_internal = NULL;
	composer_type("");
	turn(100);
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
	{ "diff", "branch", "file", "J J J ] j j v j", "diff-branch" },
	{ "diff", "uncommitted", "file", "", "diff-uncommitted" },
	{ "files", "src/net/retry.c:18", "retry.c", "", "files" },
	{ "files", "docs/guide.md", "guide.md", "p", "files-page" },
	{ "changes", NULL, "changed", "j j", "changes" },
	{ "pr", NULL, "Wait longer", "", "pr" },
	{ "issues", NULL, "Clients retry", "", "issues" },
	{ "issues", NULL, "Clients retry", "RET", "issue-open" },
	{ "checkpoints", NULL, "checkpoint", "", "checkpoints" },
	{ "worktrees", NULL, "checkout", "j", "worktrees" },
	{ "agents", NULL, "agents", "j", "agents" },
	{ "agent", "agent-1", "done", "", "agent" },
	{ "fanout", "group-1", "cap", "", "fanout" },
	{ "scripts", NULL, "asks first", "j", "scripts" },
	{ "devservers", NULL, "No server", "", "devservers" },
	{ "terminal", NULL, "ferry", "", "terminal" },
	{ "usage", NULL, "Today", "", "usage" },
	{ "context", NULL, "tokens", "", "context" },
	{ "schedules", NULL, "schedule", "", "schedules" },
	{ "threads", NULL, "needs you", "", "threads" },
	{ "loops", NULL, "Look at the build", "", "loops" },
	{ "mcp", NULL, "may it run?", "", "mcp" },
	{ "approvals", NULL, "rule", "", "approvals" },
	{ "providers", NULL, "ready", "", "providers" },
	{ "changes", NULL, "changed", "c =local", "commit-sheet" },
	{ "checkpoints", NULL, "After turn 0", "j RET", "restore-sheet" },
	{ "pr", NULL, "Wait longer", "RET", "pr-open" },
	{ "mcp", NULL, "may it run?", "a", "mcp-sheet" },
	{ "scripts", NULL, "asks first", "j e", "script-sheet" },
	{ "schedules", NULL, "schedule", "RET", "schedule-open" },
	{ "diff", "branch", "file", "J J J c", "diff-comment" },
	{ "diff", "branch", "file", "?", "diff-help" },
	{ "fanout", "Cap the wait between attempts", "Models", "", "fanout-compose" }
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
			g_test_message("%s", name);
			stage_open(&stage, shot->id, shot->argument, looks[k].width, 640);
			stage_wait(&stage, shot->wait);
			turn(500);
			for (n = 0; keys[n] != NULL; n++)
				if (*keys[n] == '=' && keys[n][1] != '\0')
				{
					g_assert_true(ai_minibuffer_select(minibuffer(), keys[n] + 1));
					ai_minibuffer_handle_key(minibuffer(), "RET");
					turn(300);
				}
				else if (*keys[n] != '\0')
					stage_key(&stage, keys[n]);
			picture(stage.window, name);
			if (gtk_widget_get_width(stage.panel) > looks[k].width)
				g_printerr("TOO WIDE: %s takes %d\n", name, gtk_widget_get_width(stage.panel));
			stage_close(&stage);
		}
	}
}

/* ---- a life for the panels to show ------------------------------------------------------ */

static void
usage_add(AiUsageLedger *ledger, guint days_ago, const gchar *provider, const gchar *model, const gchar *where, gint64 input, gint64 output)
{
	g_autoptr(AiUsageRecord) record = ai_usage_record_new(provider, model, g_get_real_time() - days_ago * G_GINT64_CONSTANT(86400000000));
	g_autoptr(GError) error = NULL;

	g_object_set(record, "project", where, "input", input, "output", output, NULL);
	g_assert_true(ai_usage_ledger_add(ledger, record, NULL, &error));
	g_assert_no_error(error);
}

static void
make_usage(void)
{
	static const struct { const gchar *provider; const gchar *model; gint64 scale; } models[] = {
		{ "claude-code", "claude-opus-5", 900000 }, { "claude-code", "claude-sonnet-5", 700000 }, { "codex-cli", "gpt-5.2", 400000 },
		{ "grok", "grok-4", 150000 }, { "ollama", "llama3.2", 300000 }
	};
	g_autoptr(AiUsageLedger) ledger = ai_usage_ledger_new(NULL);
	g_autoptr(GRand) dice = g_rand_new_with_seed(7);
	guint day, m;

	for (day = 0; day < 28; day++)
		for (m = 0; m < G_N_ELEMENTS(models); m++)
			if (day % 7 != 2 && g_rand_double(dice) > 0.25)
				usage_add(ledger, day, models[m].provider, models[m].model, m % 2 == 0 ? "/src/ferry/.git" : "/src/lighthouse/.git",
				          (gint64)(models[m].scale * (0.3 + g_rand_double(dice))), (gint64)(models[m].scale * 0.05 * (0.3 + g_rand_double(dice))));
}

static AiConversation *
conversation(void)
{
	return ai_gui_session_get_conversation(session);
}

static AiAgent *
make_agent(AiBrigade *brigade, const gchar *id, const gchar *what, const gchar *model, const gchar *answer)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	AiAgent *agent;

	if (answer != NULL)
		ai_mock_provider_push_text(mock, answer);
	else
		ai_mock_provider_set_delay_ms(mock, 1000000);
	ai_mock_provider_set_usage(mock, 5200, 830);
	agent = ai_agent_new(id, AI_PROVIDER(mock));
	ai_agent_set_description(agent, what);
	ai_agent_set_provider_name(agent, "claude-code");
	ai_agent_set_model(agent, model);
	(void)brigade;
	return agent;
}

static void
make_agents(void)
{
	AiBrigade *brigade = ai_conversation_get_brigade(conversation());
	g_autoptr(AiAgent) one = NULL;
	g_autoptr(AiAgent) two = NULL;
	GList *team = NULL;
	g_autoptr(GError) error = NULL;

	if (brigade == NULL)
		brigade = ai_conversation_enable_background_agents(conversation(), 6);
	one = make_agent(brigade, "agent-1", "Find every caller of retry_send", "claude-haiku-4-5",
	                 "There are **three** callers:\n\n1. `send.c`, in the main path\n2. `flush.c`, when the queue is drained\n3. `relay.c`, which ignores the result\n\nThe last one drops messages without saying so.");
	two = make_agent(brigade, "agent-2", "Write tests for the jitter", "claude-sonnet-5", NULL);
	g_assert_true(ai_brigade_start(brigade, one, "Find every caller of retry_send", &error));
	g_assert_true(ai_brigade_start(brigade, two, "Write tests for the jitter", &error));
	team = g_list_append(team, make_agent(brigade, "agent-3", "Cap the wait", "claude-opus-5",
	                     "I capped the wait at 30 seconds.\n\n```c\nreturn MIN(100u << attempt, 30000u);\n```\n\nA shift past 31 is undefined, so the *attempt* is clamped first."));
	team = g_list_append(team, make_agent(brigade, "agent-4", "Cap the wait", "gpt-5.2",
	                     "Added a constant `RETRY_MAX_MS` and a test at the cap. Nothing else changed."));
	team = g_list_append(team, make_agent(brigade, "agent-5", "Cap the wait", "grok-4", NULL));
	g_assert_nonnull(ai_brigade_fan_out(brigade, team, "Cap the wait between attempts and prove it with a test", FALSE, &error));
	g_assert_no_error(error);
	g_list_free_full(team, g_object_unref);
}

static void
make_checkpoints(void)
{
	const gchar *id = ai_gui_session_get_work(session) != NULL ? ai_work_session_get_id(ai_gui_session_get_work(session)) : ai_gui_session_get_id(session);
	g_autoptr(AiCheckpointStore) store = ai_checkpoint_store_new(project, id);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(project, "src", "net", "relay.c", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(AiCheckpoint) first = NULL;
	g_autoptr(AiCheckpoint) second = NULL;
	g_autoptr(AiCheckpoint) next = NULL;
	g_autoptr(AiCheckpoint) third = NULL;

	first = ai_checkpoint_store_capture(store, AI_CHECKPOINT_BEFORE_TURN, 0, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_true(g_file_set_contents(path, "/* nothing */\n", -1, NULL));
	second = ai_checkpoint_store_capture(store, AI_CHECKPOINT_AFTER_TURN, 0, NULL, NULL, &error);
	next = ai_checkpoint_store_capture(store, AI_CHECKPOINT_BEFORE_TURN, 1, NULL, NULL, &error);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	third = ai_checkpoint_store_capture(store, AI_CHECKPOINT_MANUAL, -1, "Before the big rename", NULL, &error);
	g_assert_no_error(error);
}

static void
make_automation(void)
{
	g_autoptr(AiScheduler) scheduler = ai_scheduler_new(NULL);
	g_autoptr(AiSchedule) daily = ai_schedule_new("Read what was merged yesterday and write the changelog");
	g_autoptr(AiSchedule) paused = ai_schedule_new("Look for dependencies with security fixes");
	g_autoptr(AiThreadRecord) waits = ai_thread_record_new(project, g_get_real_time());
	g_autoptr(AiThreadRecord) done = ai_thread_record_new(project, g_get_real_time() - G_GINT64_CONSTANT(7200000000));
	g_autoptr(GError) error = NULL;
	gint64 now = g_get_real_time();

	g_object_set(daily, "name", "Changelog", "directory", project, "provider", "claude-code", NULL);
	g_assert_true(ai_schedule_set_when(daily, "daily 09:00", now, &error));
	g_assert_true(ai_scheduler_save(scheduler, daily, &error));
	g_object_set(paused, "directory", project, NULL);
	g_assert_true(ai_schedule_set_when(paused, "every 12h", now, &error));
	g_assert_true(ai_scheduler_save(scheduler, paused, &error));
	g_assert_true(ai_scheduler_pause(scheduler, ai_schedule_get_id(paused), &error));
	g_assert_no_error(error);

	g_object_set(waits, "title", "Changelog", "provider", "claude-code", "model", "claude-sonnet-5", NULL);
	ai_thread_record_add_message(waits, "user", "Read what was merged yesterday and write the changelog", now);
	ai_thread_record_set_waiting(waits, "approval", "Run git fetch --all?", "Bash", "{\"command\":\"git fetch --all\"}", now);
	g_assert_true(ai_thread_record_save(waits, NULL, &error));
	g_object_set(done, "title", "Dependencies", "provider", "codex-cli", NULL);
	ai_thread_record_add_message(done, "user", "Look for dependencies with security fixes", now);
	ai_thread_record_add_message(done, "assistant", "None of the **14** has one.", now);
	ai_thread_record_set_state(done, AI_THREAD_STATE_DONE, NULL, now);
	g_assert_true(ai_thread_record_save(done, NULL, &error));
	g_assert_no_error(error);
}

static void
make_rules(void)
{
	static const struct { const gchar *command; const gchar *tool; } allowed[] = {
		{ "make -j4 test", "Bash" }, { "git status --short", "Bash" }
	};
	g_autoptr(AiApprovalStore) store = ai_approval_store_new(NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(allowed); i++)
	{
		g_autoptr(AiInteraction) asked = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);
		g_autoptr(AiApprovalRule) rule = NULL;
		g_autoptr(GError) error = NULL;

		ai_interaction_set_text_internal(asked, AI_INTERACTION_TEXT_COMMAND, allowed[i].command);
		ai_interaction_set_text_internal(asked, AI_INTERACTION_TEXT_TOOL, allowed[i].tool);
		ai_interaction_set_text_internal(asked, AI_INTERACTION_TEXT_SOURCE, "claude-code");
		ai_interaction_set_text_internal(asked, AI_INTERACTION_TEXT_CWD, project);
		rule = ai_approval_rule_new_for_interaction(asked, project);
		g_assert_nonnull(rule);
		g_assert_true(ai_approval_store_add(store, rule, &error));
		g_assert_no_error(error);
	}
}

static void
make_talk(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMessage) question = ai_message_new_user("Why do all clients come back at once after an outage?");
	g_autoptr(AiMessage) answer = ai_message_new_assistant("Because every one of them waits exactly as long as the others. The delay depends on the attempt only.");
	g_autoptr(AiMessage) result = ai_message_new_tool_result_with_name("t1", "read_file", "static guint\ndelay_for(guint attempt)\n{\n\treturn 100 * attempt;\n}\n", FALSE);
	GList *messages = NULL;
	AiLoopRunner *loops = ai_gui_session_get_loops(session);
	g_autofree gchar *said = NULL;
	g_autofree gchar *goal = NULL;

	messages = g_list_append(messages, question);
	messages = g_list_append(messages, answer);
	messages = g_list_append(messages, result);
	g_assert_true(ai_conversation_set_messages(conversation(), messages, &error));
	g_assert_no_error(error);
	g_list_free(messages);
	ai_conversation_set_system_prompt(conversation(), "You work on ferry, a program that carries messages over a bad network. Say what you changed and why.");
	if (loops == NULL)
		return;
	/* They are looked at here and not carried out. */
	ai_loop_runner_stop(loops);
	said = ai_loop_runner_command(loops, "loop", "30m Look at the build and say what broke", g_get_real_time(), &error);
	g_assert_no_error(error);
	goal = ai_loop_runner_command(loops, "goal", "make test passes with the sanitizer on", g_get_real_time(), &error);
	g_assert_no_error(error);
}

static void
make_servers(void)
{
	g_autofree gchar *path = g_build_filename(project, ".mcp.json", NULL);
	g_autofree gchar *fake = g_canonicalize_filename("tests/fixtures/fake-mcp-server.bash", NULL);
	g_autofree gchar *mine = g_build_filename(g_get_user_config_dir(), "ai-glib", NULL);
	g_autofree gchar *own = g_build_filename(mine, "mcp.json", NULL);
	g_autofree gchar *text = g_strdup_printf("{\"mcpServers\":{\"tickets\":{\"command\":\"%s\",\"args\":[\"--project\",\"ferry\"]}}}", fake);
	g_autofree gchar *other = g_strdup_printf("{\"mcpServers\":{\"notes\":{\"command\":\"%s\",\"env\":{\"FAKE_MCP_DIR\":\"%s\"}}}}", fake, bin);
	AiMcpTools *tools;

	g_mkdir_with_parents(mine, 0700);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_assert_true(g_file_set_contents(own, other, -1, NULL));
	tools = ai_mcp_tools_new(project);
	ai_mcp_tools_set_executor(tools, ai_conversation_get_executor(conversation()));
	g_object_set_data_full(G_OBJECT(session), "ai-mcp-tools", tools, g_object_unref);
	ai_mcp_tools_start_async(tools, NULL, NULL, NULL);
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
	/* None of the person's programs: no claude, no codex, no real forge. */
	path = g_strdup_printf("%s:/usr/bin:/bin", bin);
	g_setenv("PATH", path, TRUE);
	g_setenv("OLLAMA_HOST", "http://127.0.0.1:1", TRUE);
	g_setenv("SHELL", "/bin/bash", TRUE);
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
	hub = ai_gui_hub_new(options);
	window = ai_gui_window_new(app, hub);
	g_object_ref(window);
	gtk_window_present(GTK_WINDOW(window));
	session = ai_gui_session_new(options, "ollama", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ai_conversation_set_provider(ai_gui_session_get_conversation(session), G_OBJECT(mock), NULL));
	turn(400);
	make_usage();
	make_talk();
	make_agents();
	make_checkpoints();
	make_automation();
	make_rules();
	make_servers();
	turn(1200);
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
	g_test_add_func("/gui/panels/every-panel", test_every_panel);
	g_test_add_func("/gui/panels/heartbeat", test_heartbeat);
	g_test_add_func("/gui/panels/confirm", test_confirm);
	g_test_add_func("/gui/panels/review-refused", test_review_refused);
	g_test_add_func("/gui/panels/commit", test_commit);
	g_test_add_func("/gui/panels/several", test_several);
	g_test_add_func("/gui/panels/checkpoint", test_checkpoint);
	g_test_add_func("/gui/panels/editing", test_editing);
	g_test_add_func("/gui/panels/file-comments", test_file_comments);
	g_test_add_func("/gui/panels/script", test_script);
	g_test_add_func("/gui/panels/large-diff", test_large_diff);
	g_test_add_func("/gui/panels/agent-message", test_agent_message);
	g_test_add_func("/gui/panels/trackers", test_trackers);
	g_test_add_func("/gui/panels/import", test_import);
	g_test_add_func("/gui/panels/composer", test_composer_completes);
	g_test_add_func("/gui/panels/machine", test_machine);
	g_test_add_func("/gui/panels/pool", test_pool);
	g_test_add_func("/gui/panels/worktree-session", test_worktree_session);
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
	g_clear_object(&hub);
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
