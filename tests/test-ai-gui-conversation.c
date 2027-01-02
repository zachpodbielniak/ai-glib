/*
 * test-ai-gui-conversation.c - The conversation in a window nobody sees
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Widgets, so it needs a display and skips itself without one:
 *
 *   AI_GUI_UI_TEST=1 tools/ai-gui-headless.sh \
 *       build/release/tests/test-ai-gui-conversation
 *
 * With AI_GUI_DEMONSTRATE=/a/directory it saves pictures there.  Real keys
 * and a real pointer are in tests/gui/conversation.py.
 */

#include <glib.h>

#ifdef AI_TEST_GTK
#include "core/ai-interaction-private.h"
#include "mcp/ai-mcp-app-private.h"
#include "test-server.h"

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#include "ai-gui.h"
#include "ai-gui-annotate.h"
#include "ai-gui-block-row.h"
#include "ai-gui-chat.h"
#include "ai-gui-composer.h"
#include "ai-gui-html.h"
#include "ai-gui-hub.h"
#include "ai-gui-prefs.h"
#include "ai-gui-preview.h"
#include "ai-gui-interaction.h"
#include "ai-gui-markdown.h"
#include "ai-gui-minimap.h"
#include "ai-gui-panel.h"
#include "ai-gui-queue.h"
#include "ai-gui-style.h"
#include "ai-gui-toolcard.h"
#include "ai-gui-voice.h"
#include "ai-gui-waiting.h"

void
ai_gui_request_restart(const gchar *path)
{
	g_assert_not_reached();
}

static void
spin(guint ms)
{
	gint64 until = g_get_monotonic_time() + ms * 1000;

	while (g_get_monotonic_time() < until)
	{
		while (g_main_context_iteration(NULL, FALSE));
		g_usleep(1000);
	}
}

/* Until @test, for a machine that is busy. */
#define UNTIL(test) \
	G_STMT_START { \
		guint until_; \
		for (until_ = 0; until_ < 100 && !(test); until_++) \
			spin(40); \
		g_assert_true(test); \
	} G_STMT_END

static GtkWidget *
find(GtkWidget *widget, GType type)
{
	GtkWidget *child;

	if (g_type_is_a(G_OBJECT_TYPE(widget), type) && gtk_widget_get_mapped(widget))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = find(child, type);

		if (found != NULL)
			return found;
	}
	return NULL;
}

static gboolean
label_has(GtkWidget *widget, const gchar *text)
{
	GtkWidget *child;

	if (!gtk_widget_get_mapped(widget))
		return FALSE;
	if (GTK_IS_LABEL(widget) && strstr(gtk_label_get_text(GTK_LABEL(widget)), text) != NULL)
		return TRUE;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		if (label_has(child, text))
			return TRUE;
	return FALSE;
}

/* Whether a label in there says exactly that. */
static gboolean
says(GtkWidget *widget, const gchar *text)
{
	GtkWidget *child;

	if (GTK_IS_LABEL(widget) && g_strcmp0(gtk_label_get_text(GTK_LABEL(widget)), text) == 0)
		return TRUE;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		if (says(child, text))
			return TRUE;
	return FALSE;
}

/* A button that is on screen, by its words or its tooltip.  By all of its
 * words: "Allow" is not "Allow once". */
static GtkWidget *
button(GtkWidget *widget, const gchar *text)
{
	GtkWidget *child;

	if (!gtk_widget_get_mapped(widget))
		return NULL;
	if (GTK_IS_BUTTON(widget) && (says(widget, text) ||
		(gtk_widget_get_tooltip_text(widget) != NULL && g_str_has_prefix(gtk_widget_get_tooltip_text(widget), text))))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = button(child, text);

		if (found != NULL)
			return found;
	}
	return NULL;
}

static void
press(GtkWidget *root, const gchar *text)
{
	GtkWidget *found = button(root, text);

	if (found == NULL)
		g_error("no button \"%s\"", text);
	g_signal_emit_by_name(found, "clicked");
}

static void
picture(GtkWidget *window, const gchar *name)
{
	const gchar *directory = g_getenv("AI_GUI_DEMONSTRATE");
	g_autoptr(GdkPaintable) paintable = NULL;
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autofree gchar *path = NULL;
	GtkSnapshot *snapshot = gtk_snapshot_new();
	gint width = gtk_widget_get_width(window);
	gint height = gtk_widget_get_height(window);

	if (directory == NULL)
	{
		g_object_unref(snapshot);
		return;
	}
	spin(250);
	paintable = gtk_widget_paintable_new(window);
	gdk_paintable_snapshot(paintable, GDK_SNAPSHOT(snapshot), width, height);
	node = gtk_snapshot_free_to_node(snapshot);
	g_assert_nonnull(node);
	texture = gsk_renderer_render_texture(gtk_native_get_renderer(GTK_NATIVE(window)), node,
		&GRAPHENE_RECT_INIT(0.0f, 0.0f, (gfloat)width, (gfloat)height));
	path = g_strdup_printf("%s/%s.png", directory, name);
	g_assert_true(gdk_texture_save_to_png(texture, path));
}

/* ---- a window with a conversation in it ---- */

typedef struct
{
	AiGuiHub       *hub;
	GtkWidget      *window;
	AiGuiSession   *session;
	AiMockProvider *mock;
	AiGuiChatView  *chat;
	AiGuiComposer  *composer;
	AiTranscript   *transcript;
} Fixture;

static void
set_up(Fixture *f, gconstpointer data)
{
	static AdwApplication *app;
	AiGuiOptions *options = g_new0(AiGuiOptions, 1);

	if (app == NULL)
	{
		app = adw_application_new("org.copyleft.AiGlib.ConversationTest", G_APPLICATION_NON_UNIQUE);
		g_assert_true(g_application_register(G_APPLICATION(app), NULL, NULL));
	}
	options->working_directory = g_get_current_dir();
	options->provider = g_strdup("ollama");
	options->model = g_strdup("fixture-model");
	options->max_tokens = 1024;
	f->hub = ai_gui_hub_new(options);
	ai_gui_options_free(options);
	f->window = GTK_WIDGET(ai_gui_window_new(app, f->hub));
	gtk_window_set_default_size(GTK_WINDOW(f->window), 1280, 860);
	gtk_window_present(GTK_WINDOW(f->window));
	ai_gui_hub_start(f->hub);
	UNTIL(ai_gui_window_get_session(AI_GUI_WINDOW(f->window)) != NULL &&
		ai_gui_session_get_open(ai_gui_window_get_session(AI_GUI_WINDOW(f->window))));
	spin(200);
	f->session = g_object_ref(ai_gui_window_get_session(AI_GUI_WINDOW(f->window)));
	f->mock = ai_mock_provider_new();
	g_assert_true(ai_conversation_set_provider(ai_gui_session_get_conversation(f->session), G_OBJECT(f->mock), NULL));
	f->chat = AI_GUI_CHAT_VIEW(ai_gui_window_get_chat(AI_GUI_WINDOW(f->window)));
	f->composer = AI_GUI_COMPOSER(ai_gui_window_get_composer(AI_GUI_WINDOW(f->window)));
	f->transcript = ai_gui_session_get_transcript(f->session);
	ai_transcript_clear(f->transcript);
}

static void
on_shut_down(GObject *source, GAsyncResult *result, gpointer done)
{
	ai_gui_hub_shutdown_finish(AI_GUI_HUB(source), result, NULL);
	*(gboolean *)done = TRUE;
}

static void
tear_down(Fixture *f, gconstpointer data)
{
	gboolean done = FALSE;

	gtk_window_destroy(GTK_WINDOW(f->window));
	spin(50);
	g_clear_object(&f->session);
	ai_gui_hub_shutdown_async(f->hub, on_shut_down, &done);
	UNTIL(done);
	g_clear_object(&f->hub);

	/* whatever was still asked went with the one who asked */
	UNTIL(ai_gui_waiting_count(ai_gui_waiting_get_default(), NULL) == 0);
	g_clear_object(&f->mock);
}

static AiViewBlock *
add(Fixture *f, AiViewBlock *block, gint64 from, gint64 to)
{
	ai_view_block_set_complete(block, TRUE);
	ai_view_block_set_times(block, from, to);
	ai_transcript_append(f->transcript, block);
	g_object_unref(block);
	return block;
}

static AiViewBlock *
prose(const gchar *text)
{
	AiViewBlock *block = ai_view_text_block_new();

	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), text);
	return block;
}

static void
add_call(AiViewBlock *tools, const gchar *id, const gchar *name, const gchar *json, const gchar *result, gboolean error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(AiToolUse) use = NULL;
	AiToolCall *call;

	g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
	use = ai_tool_use_new(id, name, json_node_copy(json_parser_get_root(parser)));
	call = ai_view_tool_block_add_call(AI_VIEW_TOOL_BLOCK(tools), use);
	if (result != NULL)
	{
		g_autoptr(AiToolResult) done = ai_tool_result_new(id, result, error);

		ai_tool_call_finish(call, done);
	}
	else
	{
		ai_tool_call_set_state(call, AI_TOOL_CALL_RUNNING);
	}
	ai_view_tool_block_call_changed(AI_VIEW_TOOL_BLOCK(tools));
}

static void
fill_demo(Fixture *f)
{
	gint64 now = g_get_real_time();
	gint64 then = now - (gint64)26 * 3600 * G_USEC_PER_SEC;
	AiViewBlock *tools;
	AiViewBlock *thinking;

	add(f, ai_view_turn_block_new("Where is the quota direction decided? Look at @src/core/ai-quota.h"), then, then);
	tools = ai_view_tool_block_new();
	add_call(tools, "a1", "Read", "{\"file_path\":\"src/core/ai-quota.h\"}", "static inline", FALSE);
	add_call(tools, "a2", "Grep", "{\"pattern\":\"used_percent\"}",
		"src/core/ai-quota.h:88:\tif (used_percent >= 0.0)\nsrc/core/ai-cli-report.c:412:\treport->used_percent = value;\ntests/test-quota.c:31:\tg_assert_cmpfloat(used_percent, ==, 25.0);\n", FALSE);
	add(f, tools, then + 2 * G_USEC_PER_SEC, then + 4 * G_USEC_PER_SEC);
	add(f, prose("In `ai_quota_direction()`. A provider says either how much is **used** or how much is **left**, and nothing in between is guessed."),
		then + 4 * G_USEC_PER_SEC, then + 9 * G_USEC_PER_SEC);

	add(f, ai_view_turn_block_new("Round it so that 0.4% never reads as 0%, and add a test."), now - 400 * G_USEC_PER_SEC, now - 400 * G_USEC_PER_SEC);
	thinking = ai_view_thinking_block_new();
	ai_view_thinking_block_append(AI_VIEW_THINKING_BLOCK(thinking), "The two ends need their own words, because an invented zero reads as *out of quota*.");
	add(f, thinking, now - 398 * G_USEC_PER_SEC, now - 384 * G_USEC_PER_SEC);
	tools = ai_view_tool_block_new();
	add_call(tools, "b1", "Edit",
		"{\"file_path\":\"src/core/ai-quota.h\",\"old_string\":\"\\tif (percent < 0.0)\\n\\t\\treturn NULL;\\n\\treturn g_strdup_printf(\\\"%.0f%%\\\", percent);\",\"new_string\":\"\\tif (percent < 0.0)\\n\\t\\treturn NULL;\\n\\tif (percent > 0.0 && percent < 1.0)\\n\\t\\treturn g_strdup(\\\"<1%\\\");\\n\\treturn g_strdup_printf(\\\"%.0f%%\\\", percent);\"}",
		"The file has been updated.", FALSE);
	add_call(tools, "b2", "Bash", "{\"command\":\"make test 2>&1 | tail -4\"}",
		"ok 11 /quota/rounding\nok 12 /quota/boundaries\n# 12 tests passed\nAll tests passed!\n", FALSE);
	add(f, tools, now - 384 * G_USEC_PER_SEC, now - 350 * G_USEC_PER_SEC);
	ai_view_block_set_expanded(tools, TRUE);
	add(f, prose(
		"## What changed\n\n"
		"The ends are spelled out, and everything between is rounded as before:\n\n"
		"- below one per cent it says `<1%`\n"
		"- above ninety-nine it says `>99%`, which is the longest thing in this list and therefore goes on over the end of the line to show how a continued item stands under itself\n"
		"  - [x] covered by `/quota/boundaries`\n"
		"  - [ ] the web client still has its own copy\n\n"
		"| Value | Before | Now |\n|------:|:------:|:----|\n| 0.4 | `0%` | **<1%** |\n| 42.5 | `42%` | 42% |\n| 99.7 | `100%` | **>99%** |\n\n"
		"```c\n/* an invented zero reads as \"you are out\" */\nif (percent > 0.0 && percent < 1.0)\n\treturn g_strdup(\"<1%\");\n```\n\n"
		"> A number that might mean either direction is worth less than no number.\n\n"
		"The share is $\\frac{used}{limit} \\cdot 100$; see [the report format](https://example.org/reports) and src/core/ai-quota.h.\n"),
		now - 350 * G_USEC_PER_SEC, now - 322 * G_USEC_PER_SEC);
	add(f, ai_view_status_block_new(AI_VIEW_STATUS_USAGE, "18204 in / 912 out"), now - 322 * G_USEC_PER_SEC, now - 322 * G_USEC_PER_SEC);
}

static AiInteraction *
permission(const gchar *command)
{
	AiInteraction *ask = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);

	ai_interaction_set_text_internal(ask, AI_INTERACTION_TEXT_TITLE, "Run a command?");
	ai_interaction_set_text_internal(ask, AI_INTERACTION_TEXT_SOURCE, "claude-code");
	ai_interaction_set_text_internal(ask, AI_INTERACTION_TEXT_AGENT, "reviewer");
	ai_interaction_set_text_internal(ask, AI_INTERACTION_TEXT_COMMAND, command);
	ai_interaction_set_text_internal(ask, AI_INTERACTION_TEXT_CWD, "/srv/project");
	ai_interaction_set_text_internal(ask, AI_INTERACTION_TEXT_DETAIL, "It wants to reach the network: example.org");
	ai_interaction_add_option_internal(ask, AI_INTERACTION_CHOICE_ALLOW_ONCE, "Allow once", NULL);
	ai_interaction_add_option_internal(ask, AI_INTERACTION_CHOICE_DENY, "Deny", NULL);
	ai_interaction_add_option_internal(ask, AI_INTERACTION_CHOICE_DENY_FEEDBACK, "Deny and say why", NULL);
	return ask;
}

/* ================================================================
 * Colours by a language server
 * ================================================================ */

static const gchar *LANGUAGE_SERVER =
	"#!/usr/bin/env python3\n"
	"import json, sys, time\n"
	"def read():\n"
	"    n = 0\n"
	"    while True:\n"
	"        line = sys.stdin.buffer.readline()\n"
	"        if line.strip() == b'': break\n"
	"        if line.lower().startswith(b'content-length:'): n = int(line.split(b':')[1])\n"
	"    return json.loads(sys.stdin.buffer.read(n) or b'null')\n"
	"def write(id, result):\n"
	"    data = json.dumps({'jsonrpc': '2.0', 'id': id, 'result': result}).encode()\n"
	"    sys.stdout.buffer.write(b'Content-Length: %d\\r\\n\\r\\n' % len(data) + data)\n"
	"    sys.stdout.buffer.flush()\n"
	"while True:\n"
	"    m = read()\n"
	"    if not m or m.get('method') == 'exit': break\n"
	"    if m['method'] == 'initialize':\n"
	"        time.sleep(0.2)\n"
	"        write(m['id'], {'capabilities': {'semanticTokensProvider': {'legend': {'tokenTypes': ['function', 'type'], 'tokenModifiers': []}, 'full': True}}})\n"
	"    elif m['method'].endswith('/full'):\n"
	"        write(m['id'], {'data': [0, 0, 8, 1, 0, 1, 9, 5, 0, 0]})\n";

/* The label that has @text, and what colour @word has in it. */
static guint
colour_of(GtkWidget *widget, const gchar *text, const gchar *word)
{
	GtkWidget *child;
	guint found = 0;

	if (GTK_IS_LABEL(widget) && gtk_widget_get_mapped(widget) && strstr(gtk_label_get_text(GTK_LABEL(widget)), text) != NULL)
	{
		gint at = (gint)(strstr(gtk_label_get_text(GTK_LABEL(widget)), word) - gtk_label_get_text(GTK_LABEL(widget)));
		PangoAttrIterator *iter = pango_attr_list_get_iterator(gtk_label_get_attributes(GTK_LABEL(widget)));

		do
		{
			gint start;
			gint end;
			PangoAttribute *colour = pango_attr_iterator_get(iter, PANGO_ATTR_FOREGROUND);

			pango_attr_iterator_range(iter, &start, &end);
			if (start <= at && at < end && colour != NULL)
			{
				PangoColor *c = &((PangoAttrColor *)colour)->color;

				found = ((guint)(c->red >> 8) << 16) | ((guint)(c->green >> 8) << 8) | (guint)(c->blue >> 8);
			}
		} while (pango_attr_iterator_next(iter));
		pango_attr_iterator_destroy(iter);
		return found;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == 0; child = gtk_widget_get_next_sibling(child))
		found = colour_of(child, text, word);
	return found;
}

static void
test_colours(Fixture *f, gconstpointer data)
{
	g_autofree gchar *path = g_build_filename(g_get_home_dir(), "language-server", NULL);
	g_autofree gchar *spec = g_strdup_printf("c=%s", path);
	AiGuiSettings *settings = ai_gui_hub_get_settings(f->hub);
	guint before;

	ai_gui_style_set_theme("catppuccin-mocha");
	g_assert_true(g_file_set_contents(path, LANGUAGE_SERVER, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("AI_LSP", spec, TRUE);
	add(f, prose("The type and the call are known to the server only:\n\n"
		"```c\nquota_t *q = NULL;\nresult = check(q);\nreturn 0;\n```\n"), 1, 2);
	UNTIL(label_has(GTK_WIDGET(f->chat), "quota_t"));
	before = colour_of(GTK_WIDGET(f->chat), "quota_t *q", "quota_t");
	UNTIL(colour_of(GTK_WIDGET(f->chat), "quota_t *q", "quota_t") != before);
	g_assert_cmpuint(colour_of(GTK_WIDGET(f->chat), "quota_t *q", "return"), !=, 0);
	picture(f->window, "semantic-colours");

	/* off in the preferences: what is on screen goes back */
	settings->semantic_colours = FALSE;
	ai_gui_hub_settings_changed(f->hub);
	UNTIL(colour_of(GTK_WIDGET(f->chat), "quota_t *q", "quota_t") == before);
	settings->semantic_colours = TRUE;
	ai_gui_hub_settings_changed(f->hub);
	UNTIL(colour_of(GTK_WIDGET(f->chat), "quota_t *q", "quota_t") != before);
	g_unsetenv("AI_LSP");
	ai_gui_style_set_theme("terminal");
}

/* ================================================================
 * Pictures of all of it
 * ================================================================ */

static void
test_look(Fixture *f, gconstpointer data)
{
	static const struct { const gchar *name; gint width; gint height; const gchar *scheme; } SHOTS[] = {
		{ "conversation-light", 1280, 980, "light" },
		{ "conversation-dark", 1280, 980, "dark" },
		{ "conversation-narrow", 400, 900, "dark" },
		{ "conversation-wide", 1900, 1000, "light" }
	};
	g_autoptr(AiInteraction) ask = permission("make install DESTDIR=/srv/project/stage PREFIX=/usr \\\n    && curl -fsS https://example.org/notify?done=1");
	guint i;

	fill_demo(f);
	spin(300);
	picture(f->window, "first");
	UNTIL(label_has(f->window, "What changed"));
	UNTIL(label_has(f->window, "Edited ai-quota.h"));
	{
		gint chat = 0;
		gint composer = 0;

		gtk_widget_measure(GTK_WIDGET(f->chat), GTK_ORIENTATION_HORIZONTAL, -1, &chat, NULL, NULL, NULL);
		gtk_widget_measure(GTK_WIDGET(f->composer), GTK_ORIENTATION_HORIZONTAL, -1, &composer, NULL, NULL, NULL);
		g_test_message("least width: chat %d, composer %d", chat, composer);
		g_assert_cmpint(chat, <=, 340);
		g_assert_cmpint(composer, <=, 340);
	}
	for (i = 0; i < G_N_ELEMENTS(SHOTS); i++)
	{
		ai_gui_style_set_color_scheme(SHOTS[i].scheme);
		gtk_window_set_default_size(GTK_WINDOW(f->window), SHOTS[i].width, SHOTS[i].height);
		spin(400);
		picture(f->window, SHOTS[i].name);
	}
	ai_gui_style_set_color_scheme("light");
	gtk_window_set_default_size(GTK_WINDOW(f->window), 1280, 980);
	spin(300);
	ai_gui_chat_view_goto_turn(f->chat, 0);
	picture(f->window, "conversation-top");
	ai_gui_chat_view_scroll_to_bottom(f->chat);
	ai_gui_style_set_color_scheme("dark");
	gtk_window_set_default_size(GTK_WINDOW(f->window), 1280, 900);
	ai_gui_composer_set_text(f->composer, "Then look at @docs/quota.org and run `make test`:\n\n- first the tests\n- then the docs");
	ai_prompt_queue_set_paused(ai_gui_session_get_queue(f->session), TRUE);
	ai_prompt_queue_push(ai_gui_session_get_queue(f->session), "Update the changelog too", NULL, TRUE, NULL);
	ai_prompt_queue_push(ai_gui_session_get_queue(f->session), "and then show me the diff of the whole branch", NULL, TRUE, NULL);
	g_assert_true(ai_interactive_offer(AI_INTERACTIVE(ai_gui_session_get_conversation(f->session)), ask));
	spin(300);
	picture(f->window, "requests-dark");
	ai_gui_style_set_color_scheme("light");
	gtk_window_set_default_size(GTK_WINDOW(f->window), 400, 900);
	spin(400);
	picture(f->window, "requests-narrow");
	g_assert_true(ai_interaction_deny(ask, NULL, NULL));
	ai_prompt_queue_clear(ai_gui_session_get_queue(f->session));
	ai_gui_style_set_color_scheme("system");
}

/* The rest of what a transcript can have in it. */
static void
test_look_more(Fixture *f, gconstpointer data)
{
	gint64 now = g_get_real_time();
	AiViewBlock *tools;
	g_autoptr(AiPlan) plan = ai_plan_new("p1", "Move the rounding into one helper, then delete the two copies.", TRUE);
	g_autoptr(GPtrArray) todos = g_ptr_array_new_with_free_func((GDestroyNotify)ai_todo_free);
	AiViewTodoBlock *list = ai_view_todo_block_new();

	add(f, ai_view_turn_block_new("Plan it, then do it"), now - 90 * G_USEC_PER_SEC, now - 90 * G_USEC_PER_SEC);
	ai_plan_add_step(plan, "Write the helper", AI_PLAN_STEP_COMPLETED);
	ai_plan_add_step(plan, "Use it in both clients", AI_PLAN_STEP_IN_PROGRESS);
	ai_plan_add_step(plan, "Delete the copies", AI_PLAN_STEP_PENDING);
	add(f, ai_view_plan_block_new(plan), now, now);
	g_ptr_array_add(todos, ai_todo_new("Add the parser", "Adding the parser", AI_TODO_COMPLETED));
	g_ptr_array_add(todos, ai_todo_new("Wire the registry", "Wiring the registry", AI_TODO_IN_PROGRESS));
	g_ptr_array_add(todos, ai_todo_new("Write the docs", "Writing the docs", AI_TODO_PENDING));
	ai_view_todo_block_set_todos(list, todos);
	add(f, AI_VIEW_BLOCK(list), now, now);
	add(f, ai_view_status_block_new(AI_VIEW_STATUS_INFO, "Switched to codex-cli: the history goes with it"), now, now);
	add(f, prose("```mermaid\ngraph LR\n  A[read] --> B{parse}\n  B --> C[draw]\n  B --> D[copy]\n```\n\n"
		"$$\\sum_{i=1}^{n} x_i^2 \\leq \\frac{\\alpha}{\\beta}$$\n\n![the window](window.png)\n\n![tracker](https://example.org/t.png?q=1)\n"),
		now, now);
	tools = ai_view_tool_block_new();
	add_call(tools, "l1", "Bash", "{\"command\":\"make -j8 all\"}", NULL, FALSE);
	ai_tool_call_append_output(ai_view_tool_block_get_call(AI_VIEW_TOOL_BLOCK(tools), 0),
		"  CC  src/a.o\n  CC  src/b.o\n\033[1;31m  LD\033[0m  build/libai.so\n");
	ai_transcript_append(f->transcript, tools);
	g_object_unref(tools);
	add(f, ai_view_status_block_new(AI_VIEW_STATUS_ERROR,
		"the account's session usage limit is reached; it resets at 21:00"), now, now);
	gtk_window_set_default_size(GTK_WINDOW(f->window), 1280, 1080);
	ai_gui_style_set_color_scheme("light");
	spin(400);
	UNTIL(label_has(f->window, "build/libai.so"));
	g_assert_false(label_has(f->window, "\033"));
	g_assert_nonnull(button(f->window, "Continue when it resets"));
	g_assert_nonnull(button(f->window, "Show the picture window.png"));
	picture(f->window, "conversation-more-light");
	ai_gui_style_set_color_scheme("dark");
	picture(f->window, "conversation-more-dark");
}

/* ================================================================
 * What nobody should be able to do with text
 * ================================================================ */

static gboolean
has_markup(GtkWidget *widget)
{
	GtkWidget *child;

	if (GTK_IS_LABEL(widget) && gtk_label_get_use_markup(GTK_LABEL(widget)))
		return TRUE;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		if (has_markup(child))
			return TRUE;
	return FALSE;
}

static void
test_hostile(Fixture *f, gconstpointer data)
{
	static const gchar *const TEXTS[] = {
		"<span size='100000'>big</span> & <b>not bold</b> &lt; <a href='file:///etc/passwd'>x</a>",
		"[good.org](javascript:alert(1)) ![x](file://elsewhere/a.png) [y](data:text/html,z)",
		"\xe2\x80\xae" "esrever \xe2\x80\x8b zero",
		"|a|b|\n|-|-|\n|<i>1</i>|2|\n",
		"```<script>\n</script>\n",
		"> > > > > > > > > > deep\n",
		"- - - - - - - - - - nested\n",
		"# \n\n## <markup>\n",
		"****\n``\n$$\n",
		""
	};
	GString *long_line = g_string_new(NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(TEXTS); i++)
	{
		AiViewBlock *tools = ai_view_tool_block_new();
		g_autofree gchar *id = g_strdup_printf("h%u", i);

		add(f, ai_view_turn_block_new(TEXTS[i]), 0, 0);
		add(f, prose(TEXTS[i]), 0, 0);
		add(f, ai_view_status_block_new(AI_VIEW_STATUS_ERROR, TEXTS[i]), 0, 0);
		add_call(tools, id, "<b>Tool</b>", "{\"file_path\":\"<i>x</i>\"}", TEXTS[i], i % 2 == 0);
		ai_view_block_set_expanded(tools, TRUE);
		add(f, tools, 0, 0);
		spin(60);
		g_assert_false(has_markup(GTK_WIDGET(f->chat)));
	}
	for (i = 0; i < 20000; i++)
		g_string_append(long_line, "longword");
	add(f, prose(long_line->str), 0, 0);
	spin(200);
	g_assert_false(has_markup(GTK_WIDGET(f->chat)));
	g_string_free(long_line, TRUE);
}

/* ================================================================
 * Five thousand blocks
 * ================================================================ */

typedef struct
{
	gint64 last;
	gint64 worst;
	guint  frames;
} Frames;

static gboolean
on_frame(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
	Frames *frames = data;
	gint64 now = g_get_monotonic_time();

	if (frames->last != 0)
		frames->worst = MAX(frames->worst, now - frames->last);
	frames->last = now;
	frames->frames++;
	gtk_widget_queue_draw(widget);
	return G_SOURCE_CONTINUE;
}

static GtkAdjustment *
adjustment_of(Fixture *f)
{
	return gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(find(GTK_WIDGET(f->chat), GTK_TYPE_SCROLLED_WINDOW)));
}

static gdouble
from_end(Fixture *f)
{
	GtkAdjustment *a = adjustment_of(f);

	return gtk_adjustment_get_upper(a) - gtk_adjustment_get_page_size(a) - gtk_adjustment_get_value(a);
}

static void
test_five_thousand(Fixture *f, gconstpointer data)
{
	AiViewBlock *live;
	Frames frames = { 0 };
	gint64 start = g_get_monotonic_time();
	guint tick;
	guint i;

	for (i = 0; i < 1250; i++)
	{
		g_autofree gchar *question = g_strdup_printf("Question %u", i);
		g_autofree gchar *answer = g_strdup_printf("Answer **%u** with a [link](https://example.org)\n\n- one\n- two\n\n```c\nint x%u;\n```\n", i, i);
		g_autofree gchar *id = g_strdup_printf("t%u", i);
		AiViewBlock *tools = ai_view_tool_block_new();

		add(f, ai_view_turn_block_new(question), 0, 0);
		add_call(tools, id, "Bash", "{\"command\":\"true\"}", "ok", FALSE);
		add(f, tools, 0, 0);
		add(f, prose(answer), 0, 0);
		add(f, ai_view_status_block_new(AI_VIEW_STATUS_USAGE, "1 in / 1 out"), 0, 0);
	}
	spin(500);
	g_test_message("5000 blocks in %.2f s", (g_get_monotonic_time() - start) / 1e6);
	g_assert_cmpuint(ai_transcript_get_n_blocks(f->transcript), ==, 5000);
	UNTIL(from_end(f) < 2.0);
	UNTIL(label_has(GTK_WIDGET(f->chat), "1249"));

	/* an answer arrives: the end stays on screen */
	live = ai_view_text_block_new();
	ai_transcript_append(f->transcript, live);
	tick = gtk_widget_add_tick_callback(GTK_WIDGET(f->chat), on_frame, &frames, NULL);
	for (i = 0; i < 400; i++)
	{
		g_autofree gchar *delta = g_strdup_printf("%u words of an answer that goes on%s", i, i % 7 == 6 ? ".\n\n" : " ");

		ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(live), delta);
		spin(3);
	}
	spin(100);
	g_test_message("streaming: %u frames, the longest %.1f ms", frames.frames, frames.worst / 1e3);
	UNTIL(from_end(f) < 2.0);
	g_assert_cmpint(frames.worst, <, 250 * 1000);

	/* somebody reads further up: nothing pulls them down again */
	gtk_adjustment_set_value(adjustment_of(f), gtk_adjustment_get_value(adjustment_of(f)) - 900.0);
	spin(100);
	{
		gdouble before = from_end(f);

		for (i = 0; i < 60; i++)
		{
			ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(live), "and more. ");
			spin(2);
		}
		g_assert_cmpfloat(before, >, 500.0);
		g_assert_cmpfloat(from_end(f), >, 500.0);
	}

	/* through all of it, a screen at a time */
	memset(&frames, 0, sizeof frames);
	for (i = 0; i < 200; i++)
	{
		ai_gui_chat_view_scroll(f->chat, -0.9, 0);
		spin(8);
	}
	g_test_message("scrolling: %u frames, the longest %.1f ms", frames.frames, frames.worst / 1e3);
	g_assert_cmpint(frames.worst, <, 250 * 1000);
	gtk_widget_remove_tick_callback(GTK_WIDGET(f->chat), tick);

	ai_gui_chat_view_goto_turn(f->chat, 3);
	spin(200);
	UNTIL(label_has(GTK_WIDGET(f->chat), "Question 3"));
	ai_gui_chat_view_scroll_to_bottom(f->chat);
	spin(300);
	UNTIL(from_end(f) < 2.0);
	g_object_unref(live);
}

/* ================================================================
 * The cursor, the search, quoting
 * ================================================================ */

static void
test_cursor(Fixture *f, gconstpointer data)
{
	AiActions *actions = ai_gui_window_get_actions(AI_GUI_WINDOW(f->window));
	AiViewBlock *question = add(f, ai_view_turn_block_new("first"), 0, 0);
	AiViewBlock *answer = add(f, prose("the **first** answer"), 0, 0);
	AiViewBlock *second;
	g_autofree gchar *draft = NULL;
	g_autofree gchar *note = NULL;

	add(f, ai_view_status_block_new(AI_VIEW_STATUS_USAGE, "1 in / 1 out"), 0, 0);
	second = add(f, ai_view_turn_block_new("second"), 0, 0);
	spin(200);
	g_assert_null(ai_gui_chat_view_get_selected(f->chat));
	g_assert_true(ai_actions_run(actions, "select-previous"));
	g_assert_true(ai_gui_chat_view_get_selected(f->chat) == second);
	ai_actions_run(actions, "select-previous");
	g_assert_true(ai_gui_chat_view_get_selected(f->chat) == answer);   /* the count is stepped over */
	ai_actions_run(actions, "quote-block");
	draft = ai_gui_composer_get_text(f->composer);
	g_assert_nonnull(strstr(draft, "> the **first** answer"));
	ai_actions_run(actions, "previous-turn");
	g_assert_true(ai_gui_chat_view_get_selected(f->chat) == question);
	ai_actions_run(actions, "next-turn");
	g_assert_true(ai_gui_chat_view_get_selected(f->chat) == second);
	ai_actions_run(actions, "select-none");
	g_assert_null(ai_gui_chat_view_get_selected(f->chat));

	ai_actions_run(actions, "search-transcript FIRST");
	spin(100);
	note = ai_gui_chat_view_dup_search_note(f->chat);
	g_assert_cmpstr(note, ==, "2 of 2");
	g_assert_true(ai_gui_chat_view_get_selected(f->chat) == answer);
	ai_actions_run(actions, "search-next");
	g_assert_true(ai_gui_chat_view_get_selected(f->chat) == question);
}

/* ================================================================
 * Answering
 * ================================================================ */

static void
test_guard(Fixture *f, gconstpointer data)
{
	g_autoptr(AiInteraction) ask = permission("rm -rf build");
	g_autoptr(AiInteraction) next = permission("rm -rf docs");
	AiActions *actions = ai_gui_window_get_actions(AI_GUI_WINDOW(f->window));
	AiInteractive *source = AI_INTERACTIVE(ai_gui_session_get_conversation(f->session));

	g_assert_true(ai_interactive_offer(source, ask));
	g_assert_true(ai_interactive_offer(source, next));
	spin(120);
	UNTIL(label_has(f->window, "rm -rf build"));
	UNTIL(label_has(f->window, "1 of 2"));

	/* a press that was under way is not an answer */
	press(f->window, "Allow once");
	ai_actions_run(actions, "approve");
	g_assert_cmpint(ai_interaction_get_state(ask), ==, AI_INTERACTION_PENDING);
	spin(450);
	press(f->window, "Allow once");
	g_assert_cmpint(ai_interaction_get_state(ask), ==, AI_INTERACTION_ANSWERED);
	g_assert_cmpint(ai_interaction_get_choice(ask), ==, AI_INTERACTION_CHOICE_ALLOW_ONCE);

	/* and the next one is there, and begins again */
	spin(120);
	UNTIL(label_has(f->window, "rm -rf docs"));
	press(f->window, "Allow once");
	ai_actions_run(actions, "approve");
	g_assert_cmpint(ai_interaction_get_state(next), ==, AI_INTERACTION_PENDING);
	spin(450);
	ai_actions_run(actions, "deny use make clean");
	g_assert_cmpstr(ai_interaction_get_feedback(next), ==, "use make clean");
	spin(50);
	g_assert_false(label_has(f->window, "rm -rf docs"));
}

/* The buttons of the card, from the left. */
static void
buttons_of(GtkWidget *widget, GPtrArray *into)
{
	GtkWidget *child;

	if (GTK_IS_BUTTON(widget) && gtk_widget_has_css_class(widget, "ai-answer"))
		g_ptr_array_add(into, widget);
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		buttons_of(child, into);
}

typedef struct
{
	Fixture *f;
	guint    step;
	guint    ticks;      /* since the card of this step was seen */
} Person;

/*
 * Reads and presses, from a timer: a tool of this program waits for its
 * answer in a loop of its own, so nothing after the sending runs until then.
 */
static gboolean
on_person(gpointer user_data)
{
	Person *person = user_data;
	Fixture *f = person->f;
	GtkWidget *dock = ai_gui_composer_get_dock(f->composer);
	AiInteraction *ask = ai_gui_interaction_dock_get_current(AI_GUI_INTERACTION_DOCK(dock));
	g_autoptr(GPtrArray) buttons = g_ptr_array_new();
	guint i;

	if (ask == NULL)
	{
		person->ticks = 0;
		return G_SOURCE_CONTINUE;
	}
	if (++person->ticks < 12)        /* past the guard */
		return G_SOURCE_CONTINUE;
	person->ticks = 0;
	if (person->step++ == 0)
	{
		/* shown: the rule whole, and short words on every button */
		g_assert_cmpstr(ai_interaction_get_command(ask), ==, "echo hello");
		g_assert_true(label_has(dock, "and no other"));
		buttons_of(dock, buttons);
		g_assert_cmpuint(buttons->len, >=, 5);
		g_assert_true(says(g_ptr_array_index(buttons, 0), "Deny"));
		for (i = 0; i < buttons->len; i++)
		{
			PangoContext *context = gtk_widget_get_pango_context(gtk_button_get_child(g_ptr_array_index(buttons, i)));

			/* none of them stands out */
			g_assert_cmpint(pango_font_description_get_weight(pango_context_get_font_description(context)), ==, PANGO_WEIGHT_NORMAL);
			g_assert_false(gtk_widget_has_css_class(g_ptr_array_index(buttons, i), "suggested-action"));
		}
		g_assert_null(gtk_window_get_default_widget(GTK_WINDOW(f->window)));
		picture(f->window, "lasting");
		press(dock, "Always in this project");
		return G_SOURCE_CONTINUE;
	}

	/* the same again was not asked about; what only begins with it is, and
	 * it cannot be allowed for good */
	g_assert_cmpstr(ai_interaction_get_command(ask), ==, "echo hello && rm -rf /srv/none");
	g_assert_null(button(dock, "Always in this project"));
	g_assert_null(button(dock, "For this session"));
	press(dock, "Deny");
	return G_SOURCE_REMOVE;
}

/*
 * From a model's call to the file the approvals are in: what the card shows,
 * what the option says and what is kept are one thing, and it covers that
 * command and no longer one.
 */
static void
test_lasting(Fixture *f, gconstpointer data)
{
	AiApprovalStore *store = ai_gui_hub_get_approvals(f->hub);
	AiConversation *conversation = ai_gui_session_get_conversation(f->session);
	GtkWidget *dock = ai_gui_composer_get_dock(f->composer);
	g_autoptr(AiInteraction) theirs = permission("make install");
	Person person = { f, 0, 0 };
	GList *rules;
	guint i;

	g_timeout_add(50, on_person, &person);

	ai_conversation_set_local_tools(conversation, TRUE);
	g_assert_true(ai_gui_session_set_access_mode(f->session, AI_PERMISSION_MODE_SUPERVISED, NULL));
	ai_mock_provider_push_tool_use(f->mock, "bash", "{\"command\":\"echo hello\"}");
	ai_mock_provider_push_text(f->mock, "said hello");
	ai_gui_composer_set_text(f->composer, "say hello");
	ai_gui_composer_send(f->composer, FALSE);
	UNTIL(label_has(GTK_WIDGET(f->chat), "said hello"));

	/* kept: that */
	for (i = 0, rules = NULL; i < 50 && rules == NULL; i++)
	{
		spin(40);
		rules = ai_approval_store_list(store, NULL, NULL);
	}
	g_assert_cmpuint(g_list_length(rules), ==, 1);
	g_assert_cmpint(ai_approval_rule_get_kind(rules->data), ==, AI_APPROVAL_RULE_COMMAND);
	g_assert_cmpstr(ai_approval_rule_get_value(rules->data), ==, "echo hello");
	g_list_free_full(rules, g_object_unref);

	/* covers: that, and not what begins with it */
	ai_mock_provider_push_tool_use(f->mock, "bash", "{\"command\":\"echo hello\"}");
	ai_mock_provider_push_tool_use(f->mock, "bash", "{\"command\":\"echo hello && rm -rf /srv/none\"}");
	ai_mock_provider_push_text(f->mock, "done twice");
	ai_gui_composer_set_text(f->composer, "again");
	ai_gui_composer_send(f->composer, FALSE);
	UNTIL(label_has(GTK_WIDGET(f->chat), "done twice"));
	g_assert_cmpuint(person.step, ==, 2);

	/* an engine's own answer: its words, and that it is the one to keep it */
	ai_interaction_add_option_internal(theirs, AI_INTERACTION_CHOICE_ALLOW_ALWAYS, "Always allow make:*", NULL);
	g_assert_null(ai_gui_stored_rule(theirs, 3));
	g_assert_true(ai_interactive_offer(AI_INTERACTIVE(conversation), theirs));
	UNTIL(button(dock, "Always allow make:*") != NULL);
	g_assert_true(label_has(dock, "is the answer claude-code offers"));
	picture(f->window, "lasting-engine");
}

/*
 * Code is drawn at whole pixels, whatever the size of the text around it:
 * at 11.73px (0.88 of GNOME's 11pt) GTK leaves out the top row of Noto Sans
 * Mono's f and l, and a fraction is what every size in em gives.
 */
static void
test_code_size(Fixture *f, gconstpointer data)
{
	static const gchar *const CLASSES[][2] = {
		{ "ai-output", "ai-code-text" }, { "ai-diff", "ai-code-text" }, { "ai-card", "ai-code-text" },
		{ "ai-card", "ai-command" }, { "ai-card", "ai-target" }, { "ai-card", "ai-ask-target" }
	};
	static const gint POINTS[] = { 9, 10, 11, 12, 13, 15 };
	guint i;
	guint p;

	for (p = 0; p < G_N_ELEMENTS(POINTS); p++)
	{
		g_autoptr(GtkCssProvider) provider = gtk_css_provider_new();
		g_autofree gchar *css = g_strdup_printf("window { font-size: %dpt; }", POINTS[p]);

		gtk_css_provider_load_from_string(provider, css);
		gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(provider),
			GTK_STYLE_PROVIDER_PRIORITY_USER);
		for (i = 0; i < G_N_ELEMENTS(CLASSES); i++)
		{
			GtkWidget *window = gtk_window_new();
			GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
			GtkWidget *label = ai_gui_text_label_new(TRUE);
			gdouble size;

			gtk_widget_add_css_class(box, CLASSES[i][0]);
			gtk_widget_add_css_class(label, CLASSES[i][1]);
			gtk_box_append(GTK_BOX(box), label);
			gtk_window_set_child(GTK_WINDOW(window), box);
			gtk_window_present(GTK_WINDOW(window));
			spin(40);
			size = pango_font_description_get_size(pango_context_get_font_description(
				gtk_widget_get_pango_context(label))) / (gdouble)PANGO_SCALE;
			g_test_message("%s at %dpt: %.3f", CLASSES[i][1], POINTS[p], size);
			g_assert_cmpfloat_with_epsilon(size, (gdouble)(gint)(size + 0.5), 0.01);
			gtk_window_destroy(GTK_WINDOW(window));
		}
		gtk_style_context_remove_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(provider));
	}
}

static void
test_questions(Fixture *f, gconstpointer data)
{
	AiInteraction *ask = ai_interaction_new_internal(AI_INTERACTION_QUESTION);
	AiInteractive *source = AI_INTERACTIVE(ai_gui_session_get_conversation(f->session));
	GtkWidget *dock;
	guint i;

	ai_interaction_set_text_internal(ask, AI_INTERACTION_TEXT_TITLE, "Two questions");
	i = ai_interaction_add_question_internal(ask, "q1", "Database", "Which one?", FALSE, TRUE, FALSE);
	ai_interaction_add_question_choice_internal(ask, i, "SQLite", "One file, no server");
	ai_interaction_add_question_choice_internal(ask, i, "PostgreSQL", "A server, and everything else");
	i = ai_interaction_add_question_internal(ask, "q2", "Extras", "What else?", TRUE, FALSE, FALSE);
	ai_interaction_add_question_choice_internal(ask, i, "Migrations", NULL);
	ai_interaction_add_question_choice_internal(ask, i, "Backups", NULL);
	g_assert_true(ai_interactive_offer(source, ask));
	gtk_window_set_default_size(GTK_WINDOW(f->window), 900, 900);
	spin(550);
	dock = ai_gui_composer_get_dock(f->composer);
	picture(f->window, "questions");

	/* not complete: it stays, and says why */
	press(dock, "Answer");
	g_assert_cmpint(ai_interaction_get_state(ask), ==, AI_INTERACTION_PENDING);
	{
		g_autoptr(GPtrArray) checks = g_ptr_array_new();
		GList *queue = g_list_append(NULL, dock);

		while (queue != NULL)
		{
			GtkWidget *at = queue->data;
			GtkWidget *child;

			queue = g_list_delete_link(queue, queue);
			if (GTK_IS_CHECK_BUTTON(at))
				g_ptr_array_add(checks, at);
			for (child = gtk_widget_get_first_child(at); child != NULL; child = gtk_widget_get_next_sibling(child))
				queue = g_list_append(queue, child);
		}
		g_assert_cmpuint(checks->len, ==, 4);
		for (i = 1; i < 4; i++)
			gtk_check_button_set_active(g_ptr_array_index(checks, i), TRUE);
	}
	press(dock, "Answer");
	g_assert_cmpint(ai_interaction_get_state(ask), ==, AI_INTERACTION_ANSWERED);
	g_assert_cmpstr(ai_interaction_answer_internal(ask, 0)[0], ==, "PostgreSQL");
	g_assert_cmpstr(ai_interaction_answer_internal(ask, 1)[1], ==, "Backups");
	g_object_unref(ask);

	/* a form from a schema */
	ask = ai_interaction_new_internal(AI_INTERACTION_ELICITATION);
	ai_interaction_set_text_internal(ask, AI_INTERACTION_TEXT_TITLE, "Release");
	{
		g_autoptr(JsonNode) schema = json_from_string("{\"type\":\"object\",\"required\":[\"version\"],\"properties\":{"
			"\"version\":{\"type\":\"string\",\"title\":\"Version\",\"default\":\"0.32.0\"},"
			"\"count\":{\"type\":\"integer\",\"default\":3},"
			"\"push\":{\"type\":\"boolean\",\"title\":\"Push it\",\"default\":true},"
			"\"kind\":{\"type\":\"string\",\"oneOf\":[{\"const\":\"min\",\"title\":\"Minor\"},{\"const\":\"mic\",\"title\":\"Micro\"}],\"default\":\"min\"}}}", NULL);

		ai_interaction_set_schema_internal(ask, schema);
	}
	g_assert_true(ai_interactive_offer(source, ask));
	spin(550);
	picture(f->window, "form");
	press(dock, "Answer");
	g_assert_cmpint(ai_interaction_get_state(ask), ==, AI_INTERACTION_ANSWERED);
	{
		g_autofree gchar *json = json_to_string(ai_interaction_form_internal(ask), FALSE);

		g_assert_cmpstr(json, ==, "{\"version\":\"0.32.0\",\"count\":3,\"push\":true,\"kind\":\"min\"}");
	}
	g_object_unref(ask);
}

/* ================================================================
 * The message box
 * ================================================================ */

static void
test_queue(Fixture *f, gconstpointer data)
{
	AiPromptQueue *queue = ai_gui_session_get_queue(f->session);
	g_autoptr(GBytes) bytes = g_bytes_new_static("\x89PNG\r\n\x1a\n", 8);
	g_autoptr(AiImageContent) image = ai_image_content_new_from_bytes(bytes, "image/png");
	GList images = { image, NULL, NULL };
	GList *got = NULL;
	g_autofree gchar *draft = NULL;

	ai_prompt_queue_set_paused(queue, TRUE);
	ai_prompt_queue_push(queue, "one", NULL, TRUE, NULL);
	ai_prompt_queue_push(queue, "two", &images, TRUE, NULL);
	ai_prompt_queue_push(queue, "three", NULL, TRUE, NULL);
	spin(100);
	UNTIL(label_has(f->window, "3 queued, held back"));
	g_assert_true(ai_gui_queue_move(queue, 1, 0));
	g_assert_cmpstr(ai_prompt_queue_get(queue, 0, &got), ==, "two");
	g_assert_nonnull(got);
	g_assert_cmpstr(ai_prompt_queue_get(queue, 1, &got), ==, "one");
	g_assert_null(got);
	g_assert_true(ai_prompt_queue_get_paused(queue));
	spin(50);

	/* edited: back in the box, and the draft is not lost */
	ai_gui_composer_set_text(f->composer, "my draft");
	g_signal_emit_by_name(find(f->window, AI_GUI_TYPE_QUEUE_STRIP), "edit", 1u);
	draft = ai_gui_composer_get_text(f->composer);
	g_assert_cmpstr(draft, ==, "one");
	g_assert_cmpuint(ai_prompt_queue_get_length(queue), ==, 2);
	g_assert_true(ai_gui_composer_pop_stash(f->composer));
	g_free(draft);
	draft = ai_gui_composer_get_text(f->composer);
	g_assert_cmpstr(draft, ==, "my draft");
	ai_prompt_queue_clear(queue);
	ai_prompt_queue_set_paused(queue, FALSE);
}

/* The row with that title, in whatever dialog is open. */
static GtkWidget *
row_titled(GtkWidget *widget, const gchar *title)
{
	GtkWidget *child;

	if (ADW_IS_PREFERENCES_ROW(widget) && g_strcmp0(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(widget)), title) == 0)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = row_titled(child, title);

		if (found != NULL)
			return found;
	}
	return NULL;
}

static GtkWidget *
dialog_of(Fixture *f)
{
	return GTK_WIDGET(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(f->window)));
}

static gboolean
file_has(const gchar *path, const gchar *text)
{
	g_autofree gchar *contents = NULL;

	return g_file_get_contents(path, &contents, NULL, NULL) && strstr(contents, text) != NULL;
}

static void
test_preferences(Fixture *f, gconstpointer data)
{
	g_autofree gchar *config = g_build_filename(g_get_user_config_dir(), "ai-glib", "config.yaml", NULL);
	AiGuiSettings *settings = ai_gui_hub_get_settings(f->hub);
	GtkWidget *row;
	GtkStringObject *shown;

	g_set_str(&settings->voice_input, "pulsesrc device=\"usb-headset\"");
	ai_gui_prefs_present(AI_GUI_WINDOW(f->window), "general");
	UNTIL(dialog_of(f) != NULL);

	/* the one that is away is still the one that is chosen, by its name */
	row = row_titled(dialog_of(f), "Microphone");
	g_assert_nonnull(row);
	UNTIL((shown = adw_combo_row_get_selected_item(ADW_COMBO_ROW(row))) != NULL &&
		g_str_equal(gtk_string_object_get_string(shown), "usb-headset (not connected)"));
	picture(f->window, "preferences-general");
	adw_combo_row_set_selected(ADW_COMBO_ROW(row), 0);
	g_assert_null(settings->voice_input);

	adw_combo_row_set_selected(ADW_COMBO_ROW(row_titled(dialog_of(f), "What is sent during a turn")), 1);
	UNTIL(file_has(config, "while-busy: steer"));
	adw_spin_row_set_value(ADW_SPIN_ROW(row_titled(dialog_of(f), "Compact before a turn when it is this full")), 80);
	UNTIL(file_has(config, "compact-at: 0.8"));
	adw_switch_row_set_active(ADW_SWITCH_ROW(row_titled(dialog_of(f), "Suggest what to ask next")), TRUE);
	UNTIL(file_has(config, "suggest-prompts: true"));
	{
		gdouble compact_at = 0.0;

		UNTIL((g_object_get(ai_gui_session_get_conversation(f->session), "compact-at", &compact_at, NULL), compact_at > 0.79));
	}
	g_assert_true(settings->keep_process);
	adw_switch_row_set_active(ADW_SWITCH_ROW(row_titled(dialog_of(f), "Keep the program running")), FALSE);
	g_assert_false(settings->keep_process);
	adw_switch_row_set_active(ADW_SWITCH_ROW(row_titled(dialog_of(f), "Keep the program running")), TRUE);
	adw_dialog_force_close(ADW_DIALOG(dialog_of(f)));
	g_unlink(config);
}

/* Nothing is asked for before the button, nothing is added before the
 * command was seen and agreed to. */
static void
test_registry(Fixture *f, gconstpointer data)
{
	static const gchar REGISTRY[] =
		"{\"agents\":[{\"id\":\"node-agent\",\"name\":\"Node Agent\",\"version\":\"1.2.3\",\"license\":\"MIT\","
		"\"description\":\"Writes code from a terminal.\",\"repository\":\"https://example.org/node-agent\","
		"\"distribution\":{\"npx\":{\"package\":\"node-agent@1.2.3\",\"args\":[\"--acp\",\"a b\"],\"env\":{\"MODE\":\"acp\"}}}},"
		"{\"id\":\"py-agent\",\"name\":\"Py Agent\",\"description\":\"Another one.\",\"distribution\":{\"uvx\":{\"package\":\"py-agent==1\"}}}]}";
	const gchar *command = "MODE='acp' npx --no -- node-agent@1.2.3 --acp 'a b'";
	g_autofree gchar *kept = g_build_filename(g_get_user_config_dir(), "ai-glib", "acp-agents.json", NULL);
	TServer *server = tserver_new();
	GtkWidget *row;
	AiAcpPreset *preset;

	tserver_set_response(server, 200, REGISTRY);
	g_setenv("AI_ACP_REGISTRY", server->base_url, TRUE);
	ai_gui_prefs_present(AI_GUI_WINDOW(f->window), "providers");
	UNTIL(dialog_of(f) != NULL);
	spin(200);
	g_assert_cmpuint(tserver_hits(server), ==, 0);

	row = row_titled(dialog_of(f), "Show the list…");
	g_assert_nonnull(row);
	g_signal_emit_by_name(row, "activated");
	UNTIL(row_titled(dialog_of(f), "Node Agent") != NULL);
	g_assert_cmpuint(tserver_hits(server), ==, 1);
	row = row_titled(dialog_of(f), "Node Agent");
	adw_expander_row_set_expanded(ADW_EXPANDER_ROW(row), TRUE);
	UNTIL(label_has(dialog_of(f), command));
	g_assert_true(label_has(dialog_of(f), "npm install -g node-agent@1.2.3"));
	picture(f->window, "registry-list");

	press(row, "Add…");
	UNTIL(ADW_IS_ALERT_DIALOG(dialog_of(f)));
	UNTIL(label_has(dialog_of(f), command));
	picture(f->window, "registry-add");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog_of(f)), "cancel");
	adw_dialog_force_close(ADW_DIALOG(dialog_of(f)));
	UNTIL(!ADW_IS_ALERT_DIALOG(dialog_of(f)));
	spin(200);
	g_assert_false(g_file_test(kept, G_FILE_TEST_EXISTS));
	g_assert_null(ai_acp_presets_lookup("node-agent"));

	press(row, "Add…");
	UNTIL(ADW_IS_ALERT_DIALOG(dialog_of(f)));
	g_signal_emit_by_name(dialog_of(f), "response::add", "add");
	adw_dialog_force_close(ADW_DIALOG(dialog_of(f)));
	UNTIL(g_file_test(kept, G_FILE_TEST_EXISTS));
	preset = ai_acp_presets_lookup("node-agent");
	g_assert_nonnull(preset);
	g_assert_cmpstr(ai_acp_preset_get_argv(preset)[5], ==, "a b");
	ai_acp_preset_unref(preset);
	UNTIL(row_titled(dialog_of(f), "Show the list…") != NULL && row_titled(dialog_of(f), "Node Agent") != NULL);
	UNTIL(label_has(dialog_of(f), command));

	/* and off again */
	press(row_titled(dialog_of(f), "Node Agent"), "Take it off");
	UNTIL(row_titled(dialog_of(f), "Node Agent") == NULL);
	g_assert_null(ai_acp_presets_lookup("node-agent"));
	adw_dialog_force_close(ADW_DIALOG(dialog_of(f)));
	spin(100);
	g_unsetenv("AI_ACP_REGISTRY");
	tserver_free(server);
}

static void
test_send(Fixture *f, gconstpointer data)
{
	g_autofree gchar *sent = NULL;

	ai_mock_provider_push_text(f->mock, "an answer");
	ai_gui_composer_set_text(f->composer, "hello");
	ai_gui_composer_send(f->composer, FALSE);
	spin(200);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->mock) + ai_mock_provider_get_stream_call_count(f->mock), >=, 1);
	UNTIL(label_has(GTK_WIDGET(f->chat), "an answer"));

	/* a file goes along, as what the provider takes */
	{
		g_autoptr(GBytes) bytes = g_bytes_new_static("some text", 9);

		ai_gui_composer_attach_bytes(f->composer, bytes, "notes.txt");
	}
	spin(50);
	UNTIL(label_has(GTK_WIDGET(f->composer), "notes.txt"));
	ai_mock_provider_push_text(f->mock, "read it");
	ai_gui_composer_set_text(f->composer, "see the notes");
	ai_gui_composer_send(f->composer, FALSE);
	spin(400);
	g_assert_cmpuint(ai_gui_composer_get_n_attachments(f->composer), ==, 0);
	sent = ai_message_get_text(g_list_last(ai_mock_provider_get_last_messages(f->mock))->data);
	g_test_message("sent: %s", sent);
	g_assert_nonnull(strstr(sent, "see the notes"));
	UNTIL(label_has(GTK_WIDGET(f->chat), "read it"));
}

/* Compacted, and taken back from the line that says so. */
static void
test_compact_and_again(Fixture *f, gconstpointer data)
{
	AiConversation *conversation = ai_gui_session_get_conversation(f->session);
	AiActions *actions = ai_gui_window_get_actions(AI_GUI_WINDOW(f->window));
	g_autofree gchar *draft = NULL;
	guint turns;
	guint i;

	for (i = 0; i < 5; i++)
	{
		g_autofree gchar *question = g_strdup_printf("question %u", i);

		ai_mock_provider_push_text(f->mock, "answer");
		ai_gui_composer_set_text(f->composer, question);
		ai_gui_composer_send(f->composer, FALSE);
		spin(150);
	}
	turns = ai_conversation_get_n_turns(conversation);
	g_assert_cmpuint(turns, ==, 5);

	/* edit the fourth: it and what came after it are gone, and it is in
	 * the box */
	ai_actions_run(actions, "previous-turn");
	ai_actions_run(actions, "previous-turn");
	ai_actions_run(actions, "edit-from-here");
	draft = ai_gui_composer_get_text(f->composer);
	g_test_message("to edit: %s, %u turns", draft, ai_conversation_get_n_turns(conversation));
	g_assert_cmpstr(draft, ==, "question 3");
	g_assert_cmpuint(ai_conversation_get_n_turns(conversation), ==, 3);
	ai_gui_composer_set_text(f->composer, "");

	ai_mock_provider_push_text(f->mock, "A summary of what was said so far, long enough to be one.");
	ai_conversation_compact_async(conversation, NULL, NULL, NULL, NULL);
	UNTIL(label_has(GTK_WIDGET(f->chat), "Conversation compacted"));
	g_assert_true(ai_conversation_can_undo_compaction(conversation));
	picture(f->window, "compacted");
	press(GTK_WIDGET(f->chat), "Undo");
	UNTIL(!ai_conversation_can_undo_compaction(conversation));
	UNTIL(button(GTK_WIDGET(f->chat), "Undo") == NULL);
}

/* A session of its own after the first turn, with that turn and no more. */
static void
test_branch(Fixture *f, gconstpointer data)
{
	AiActions *actions = ai_gui_window_get_actions(AI_GUI_WINDOW(f->window));
	AiGuiSession *fork;
	guint i;

	for (i = 0; i < 3; i++)
	{
		g_autofree gchar *question = g_strdup_printf("question %u", i);
		g_autofree gchar *answer = g_strdup_printf("answer %u", i);

		ai_mock_provider_push_text(f->mock, answer);
		ai_gui_composer_set_text(f->composer, question);
		ai_gui_composer_send(f->composer, FALSE);
		UNTIL(label_has(GTK_WIDGET(f->chat), answer) && !ai_gui_session_get_busy(f->session));
	}
	ai_actions_run(actions, "select-first");
	ai_actions_run(actions, "fork-from-here");
	UNTIL(ai_gui_window_get_session(AI_GUI_WINDOW(f->window)) != f->session &&
		ai_gui_session_get_open(ai_gui_window_get_session(AI_GUI_WINDOW(f->window))));
	fork = ai_gui_window_get_session(AI_GUI_WINDOW(f->window));
	g_assert_cmpuint(ai_conversation_get_n_turns(ai_gui_session_get_conversation(fork)), ==, 1);
	g_assert_cmpuint(g_list_length(ai_conversation_get_messages(ai_gui_session_get_conversation(fork))), ==, 2);
	UNTIL(label_has(ai_gui_window_get_chat(AI_GUI_WINDOW(f->window)), "answer 0"));
	g_assert_false(label_has(ai_gui_window_get_chat(AI_GUI_WINDOW(f->window)), "question 1"));
	g_assert_cmpuint(ai_conversation_get_n_turns(ai_gui_session_get_conversation(f->session)), ==, 3);
}

static void
test_secret(Fixture *f, gconstpointer data)
{
	g_autofree gchar *draft = NULL;
	guint calls = ai_mock_provider_get_call_count(f->mock) + ai_mock_provider_get_stream_call_count(f->mock);

	/* put together here, so that no scanner of the sources minds it */
	g_autofree gchar *text = g_strconcat("use ghp_", "16C7e42F292c6912E7710c838347Ae178B4a", " please", NULL);

	ai_gui_composer_set_text(f->composer, text);
	ai_gui_composer_send(f->composer, FALSE);
	spin(150);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->mock) + ai_mock_provider_get_stream_call_count(f->mock), ==, calls);
	g_assert_nonnull(button(f->window, "Redact"));
	picture(f->window, "secret");
	press(f->window, "Redact");
	draft = ai_gui_composer_get_text(f->composer);
	g_assert_null(strstr(draft, "16C7e42F"));
	g_assert_nonnull(strstr(draft, "please"));
}

/* A secret that was put in a file: the message names the file, and it is
 * there when the agent comes to read it, also in a later turn. */
static void
test_secret_file(Fixture *f, gconstpointer data)
{
	const gchar *secret = "16C7e42F292c6912E7710c838347Ae178B4a";
	g_autofree gchar *text = g_strconcat("use ghp_", secret, " please", NULL);
	guint turn;

	ai_gui_composer_set_text(f->composer, text);
	ai_gui_composer_send(f->composer, FALSE);
	spin(150);
	press(f->window, "Secure");
	spin(400);
	for (turn = 0; turn < 2; turn++)
	{
		g_autofree gchar *prompt = NULL;
		g_autofree gchar *path = NULL;
		g_autofree gchar *kept = NULL;
		g_autoptr(GError) error = NULL;
		GList *last;

		if (turn == 0)
			ai_gui_composer_send(f->composer, FALSE);
		spin(600);
		last = g_list_first(ai_mock_provider_get_last_messages(f->mock));
		g_assert_nonnull(last);
		prompt = ai_message_get_text(last->data);
		g_assert_null(strstr(prompt, secret));
		g_assert_nonnull(strchr(prompt, '/'));
		path = g_strdup(strchr(prompt, '/'));
		path[strcspn(path, " )\"'`>\n")] = '\0';
		g_assert_true(g_file_get_contents(path, &kept, NULL, &error));
		g_assert_no_error(error);
		g_assert_nonnull(strstr(kept, secret));
		if (turn == 0)
			continue;
		/* and it goes with the program */
		ai_gui_composer_forget_secrets();
		g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	}
}

/* ---- what is offered while typing ---- */

static void
picture_of(GtkWidget *native, const gchar *name)
{
	const gchar *directory = g_getenv("AI_GUI_DEMONSTRATE");
	g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new(native);
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autofree gchar *path = NULL;
	GtkSnapshot *snapshot = gtk_snapshot_new();

	gdk_paintable_snapshot(paintable, GDK_SNAPSHOT(snapshot), gtk_widget_get_width(native), gtk_widget_get_height(native));
	node = gtk_snapshot_free_to_node(snapshot);
	if (directory == NULL || node == NULL)
		return;
	texture = gsk_renderer_render_texture(gtk_native_get_renderer(GTK_NATIVE(native)), node, NULL);
	path = g_strdup_printf("%s/%s.png", directory, name);
	g_assert_true(gdk_texture_save_to_png(texture, path));
}

static void
type_text(Fixture *f, const gchar *text)
{
	GtkWidget *view = find(GTK_WIDGET(f->composer), GTK_TYPE_TEXT_VIEW);

	gtk_text_buffer_insert_at_cursor(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), text, -1);
}

static void
test_completion(Fixture *f, gconstpointer data)
{
	g_autofree gchar *draft = NULL;
	GtkWidget *list;
	GtkListBoxRow *row;

	g_assert_true(g_file_set_contents("release-notes.org", "x", -1, NULL));
	g_mkdir("resources", 0700);
	type_text(f, "see @re");
	spin(200);
	list = find(GTK_WIDGET(f->composer), GTK_TYPE_LIST_BOX);
	g_assert_nonnull(list);
	UNTIL(label_has(list, "release-notes.org"));
	picture_of(gtk_widget_get_ancestor(list, GTK_TYPE_POPOVER), "completion");
	for (row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), 0); row != NULL;
	     row = GTK_LIST_BOX_ROW(gtk_widget_get_next_sibling(GTK_WIDGET(row))))
		if (label_has(GTK_WIDGET(row), "release-notes.org"))
			break;
	g_assert_nonnull(row);
	g_signal_emit_by_name(list, "row-activated", row);
	draft = ai_gui_composer_get_text(f->composer);
	g_assert_cmpstr(draft, ==, "see @release-notes.org ");
	ai_gui_composer_set_text(f->composer, "");
}

/* A long text with a key in it is not a file until somebody said so. */
static void
paste(Fixture *f, const gchar *text)
{
	GtkWidget *view = find(GTK_WIDGET(f->composer), GTK_TYPE_TEXT_VIEW);

	gdk_clipboard_set_text(gtk_widget_get_clipboard(view), text);
	spin(50);
	g_signal_emit_by_name(view, "paste-clipboard");
}

static void
test_long_paste(Fixture *f, gconstpointer data)
{
	g_autofree gchar *filler = g_strnfill(AI_ATTACHMENT_PASTE_LIMIT + 100, 'a');
	g_autofree gchar *clean = g_strconcat("log\n", filler, NULL);
	g_autofree gchar *dirty = g_strconcat(clean, "\nTOKEN=ghp_", "16C7e42F292c6912E7710c838347Ae178B4a", "\n", NULL);
	g_autofree gchar *sent = NULL;
	guint calls;

	paste(f, clean);
	UNTIL(ai_gui_composer_get_n_attachments(f->composer) == 1);
	g_assert_null(button(GTK_WIDGET(f->composer), "Redact"));

	paste(f, dirty);
	UNTIL(button(GTK_WIDGET(f->composer), "Redact") != NULL);
	g_assert_cmpuint(ai_gui_composer_get_n_attachments(f->composer), ==, 1);

	/* and nothing goes while that is open */
	calls = ai_mock_provider_get_call_count(f->mock) + ai_mock_provider_get_stream_call_count(f->mock);
	ai_gui_composer_set_text(f->composer, "look");
	ai_gui_composer_send(f->composer, FALSE);
	spin(150);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->mock) + ai_mock_provider_get_stream_call_count(f->mock), ==, calls);

	press(GTK_WIDGET(f->composer), "Redact");
	g_assert_cmpuint(ai_gui_composer_get_n_attachments(f->composer), ==, 2);
	picture(f->window, "attachments");
	ai_mock_provider_push_text(f->mock, "looked");
	ai_gui_composer_send(f->composer, FALSE);
	UNTIL(label_has(GTK_WIDGET(f->chat), "looked"));
	sent = ai_message_get_text(g_list_last(ai_mock_provider_get_last_messages(f->mock))->data);
	g_assert_nonnull(strstr(sent, "TOKEN="));
	g_assert_null(strstr(sent, "16C7e42F"));

	/* called off */
	paste(f, dirty);
	UNTIL(button(GTK_WIDGET(f->composer), "Redact") != NULL);
	g_assert_true(ai_gui_composer_quit(f->composer));
	g_assert_cmpuint(ai_gui_composer_get_n_attachments(f->composer), ==, 0);
}

/* What is not seen is spelled out where somebody decides. */
static void
test_hidden(Fixture *f, gconstpointer data)
{
	g_autoptr(AiInteraction) ask = permission("rm -rf build\xe2\x80\xae # gnp.x");
	AiViewBlock *tools = ai_view_tool_block_new();

	g_assert_true(ai_interactive_offer(AI_INTERACTIVE(ai_gui_session_get_conversation(f->session)), ask));
	UNTIL(label_has(GTK_WIDGET(f->composer), "rm -rf build<U+202E> # gnp.x"));
	g_assert_false(label_has(GTK_WIDGET(f->composer), "\xe2\x80\xae"));

	add_call(tools, "b1", "Bash", "{\"command\":\"ls \xe2\x80\x8b-l\"}", "a", FALSE);
	ai_view_block_set_expanded(tools, TRUE);
	add(f, tools, 0, 0);
	UNTIL(label_has(GTK_WIDGET(f->chat), "ls <U+200B>-l"));
}

/* ---- a picture of a window, from a portal of our own on the private bus ---- */

typedef struct
{
	guint32  response;
	gchar   *uri;
	gboolean interactive;
	guint    asked;
} Portal;

static void
on_portal_call(GDBusConnection *bus, const gchar *sender, const gchar *path, const gchar *interface,
	const gchar *method, GVariant *parameters, GDBusMethodInvocation *invocation, gpointer user_data)
{
	Portal *portal = user_data;
	g_autoptr(GVariant) options = g_variant_get_child_value(parameters, 1);
	g_autofree gchar *who = g_strdup(sender + 1);
	g_autofree gchar *request = NULL;
	const gchar *token = "none";
	GVariantBuilder results;

	portal->asked++;
	g_variant_lookup(options, "handle_token", "&s", &token);
	g_variant_lookup(options, "interactive", "b", &portal->interactive);
	g_strdelimit(who, ".", '_');
	request = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s", who, token);
	g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", request));
	g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
	if (portal->uri != NULL)
		g_variant_builder_add(&results, "{sv}", "uri", g_variant_new_string(portal->uri));
	g_dbus_connection_emit_signal(bus, sender, request, "org.freedesktop.portal.Request", "Response",
		g_variant_new("(ua{sv})", portal->response, &results), NULL);
}

static void
on_named(GDBusConnection *bus, const gchar *name, gpointer done)
{
	*(gboolean *)done = TRUE;
}

static void
test_capture(Fixture *f, gconstpointer data)
{
	static const GDBusInterfaceVTable VTABLE = { on_portal_call, NULL, NULL, { 0 } };
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml("<node><interface name='org.freedesktop.portal.Screenshot'>"
		"<method name='Screenshot'><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
		"<arg type='o' direction='out'/></method></interface></node>", NULL);
	AiActions *actions = ai_gui_window_get_actions(AI_GUI_WINDOW(f->window));
	g_autoptr(GDBusConnection) bus = NULL;
	g_autofree gchar *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	g_autofree gchar *file = g_build_filename(g_get_tmp_dir(), "ai-gui-shot.png", NULL);
	cairo_surface_t *shot = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 200);
	cairo_t *cr = cairo_create(shot);
	Portal portal = { 1, NULL, FALSE, 0 };
	gboolean named = FALSE;
	guint object;
	guint name;

	cairo_set_source_rgb(cr, 0.2, 0.4, 0.6);
	cairo_paint(cr);
	cairo_destroy(cr);
	g_assert_cmpint(cairo_surface_write_to_png(shot, file), ==, CAIRO_STATUS_SUCCESS);
	cairo_surface_destroy(shot);

	/* a desktop without one says so */
	ai_actions_run(actions, "attach-window-capture");
	spin(300);
	g_assert_cmpuint(ai_gui_composer_get_n_attachments(f->composer), ==, 0);

	bus = g_dbus_connection_new_for_address_sync(address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
	g_assert_nonnull(bus);
	object = g_dbus_connection_register_object(bus, "/org/freedesktop/portal/desktop", info->interfaces[0], &VTABLE, &portal, NULL, NULL);
	name = g_bus_own_name_on_connection(bus, "org.freedesktop.portal.Desktop", G_BUS_NAME_OWNER_FLAGS_NONE, on_named, NULL, &named, NULL);
	UNTIL(named);

	/* called off */
	ai_actions_run(actions, "attach-window-capture");
	UNTIL(portal.asked == 1);
	spin(200);
	g_assert_true(portal.interactive);           /* the person chooses, always */
	g_assert_cmpuint(ai_gui_composer_get_n_attachments(f->composer), ==, 0);

	portal.response = 0;
	portal.uri = g_filename_to_uri(file, NULL, NULL);
	ai_actions_run(actions, "attach-window-capture");
	UNTIL(ai_gui_composer_get_n_attachments(f->composer) == 1);
	g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));   /* the person's, and still there */
	picture(f->window, "captured");

	g_bus_unown_name(name);
	g_dbus_connection_unregister_object(bus, object);
	g_free(portal.uri);
	g_unlink(file);
}

static void
on_marked(GBytes *png, gpointer user_data)
{
	*(gsize *)user_data = g_bytes_get_size(png);
}

/* Looked at, and drawn on. */
static void
test_look_at_picture(Fixture *f, gconstpointer data)
{
	cairo_surface_t *shot = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 900, 500);
	cairo_t *cr = cairo_create(shot);
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(AiImageContent) image = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autofree gchar *png = NULL;
	gsize size = 0;
	gsize marked = 0;
	guint i;

	cairo_set_source_rgb(cr, 0.96, 0.96, 0.97);
	cairo_paint(cr);
	for (i = 0; i < 9; i++)
	{
		cairo_set_source_rgb(cr, 0.3, 0.35, 0.4);
		cairo_rectangle(cr, 40, 40 + i * 48, 240 + (i * 97) % 520, 18);
		cairo_fill(cr);
	}
	cairo_destroy(cr);
	g_assert_cmpint(cairo_surface_write_to_png(shot, "shot.png"), ==, CAIRO_STATUS_SUCCESS);
	cairo_surface_destroy(shot);
	g_assert_true(g_file_get_contents("shot.png", &png, &size, NULL));
	bytes = g_bytes_new(png, size);
	image = ai_image_content_new_from_bytes(bytes, "image/png");
	texture = gdk_texture_new_from_bytes(bytes, NULL);

	ai_gui_preview_present_image(f->window, image, "shot.png");
	spin(700);
	picture(f->window, "preview");
	adw_dialog_force_close(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(f->window)));
	spin(400);
	ai_gui_annotate_present(f->window, texture, on_marked, &marked);
	spin(700);
	picture(f->window, "annotate");
	press(f->window, "Attach");
	UNTIL(marked > 0);
}

/* ---- speaking and hearing, with GStreamer's own test sound ---- */

static void
test_voice(Fixture *f, gconstpointer data)
{
	AiActions *actions = ai_gui_window_get_actions(AI_GUI_WINDOW(f->window));
	AiGuiDictation *dictation = AI_GUI_DICTATION(ai_gui_composer_get_dictation(f->composer));
	g_autofree gchar *draft = NULL;

	g_assert_true(ai_gui_voice_can_listen());
	ai_gui_voice_set_devices("audiotestsrc is-live=true volume=0.5", "fakesink sync=false");
	ai_actions_run(actions, "dictate");
	spin(700);
	g_assert_true(ai_gui_dictation_is_recording(dictation));
	g_assert_nonnull(button(f->window, "Cancel"));
	picture(f->window, "recording");
	ai_actions_run(actions, "dictate");
	UNTIL(!ai_gui_dictation_is_recording(dictation));
	draft = ai_gui_composer_get_text(f->composer);
	g_assert_cmpstr(draft, ==, "hello from the microphone ");

	/* given up: nothing is written down */
	ai_gui_composer_set_text(f->composer, "");
	ai_actions_run(actions, "dictate");
	spin(300);
	g_assert_true(ai_gui_composer_quit(f->composer));
	spin(300);
	g_free(draft);
	draft = ai_gui_composer_get_text(f->composer);
	g_assert_cmpstr(draft, ==, "");

	add(f, prose("One sentence. And `another`."), 0, 0);
	spin(100);
	ai_actions_run(actions, "read-aloud");
	g_assert_true(ai_gui_voice_is_reading());
	UNTIL(!ai_gui_voice_is_reading());
	ai_actions_run(actions, "read-aloud");
	ai_actions_run(actions, "read-aloud");
	g_assert_false(ai_gui_voice_is_reading());
	spin(300);
}

/* ---- a side question ---- */

static void
test_aside(Fixture *f, gconstpointer data)
{
	AiActions *actions = ai_gui_window_get_actions(AI_GUI_WINDOW(f->window));
	guint before;

	fill_demo(f);
	before = ai_transcript_get_n_blocks(f->transcript);
	g_assert_true(ai_actions_run(actions, "side-question why?"));
	spin(600);
	/* the branch has a client of its own (an ollama that is not there), so
	 * the question ends in an error, and here nothing happened */
	g_assert_nonnull(button(f->window, "Bring back"));
	g_assert_cmpuint(ai_transcript_get_n_blocks(f->transcript), ==, before);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->mock) + ai_mock_provider_get_stream_call_count(f->mock), ==, 0);
	picture(f->window, "side-question");

	/* "Try again" in there asks there again, and not here */
	before = ai_transcript_get_n_blocks(f->transcript);
	press(f->window, "Try again");
	spin(300);
	g_assert_cmpuint(ai_transcript_get_n_blocks(f->transcript), ==, before);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->mock) + ai_mock_provider_get_stream_call_count(f->mock), ==, 0);
}

/* ---- a page ---- */

static void
on_said(AiMcpApp *app, const gchar *json, GPtrArray *said)
{
	g_ptr_array_add(said, g_strdup(json));
}

static void
on_poke(gpointer data)
{
}

static void
test_page(Fixture *f, gconstpointer data)
{
	AiMcpIo *io = ai_mcp_io_new();
	AiMcpLinkConfig *config = g_new0(AiMcpLinkConfig, 1);
	g_autoptr(AiMcpLink) link = NULL;
	TServer *elsewhere = tserver_new();
	g_autoptr(GPtrArray) said = g_ptr_array_new_with_free_func(g_free);
	AiMcpAppDocument *document = g_new0(AiMcpAppDocument, 1);
	g_autoptr(AiMcpApp) app = NULL;
	AiViewBlock *tools = ai_view_tool_block_new();

	if (!ai_gui_html_available())
	{
		tserver_free(elsewhere);
		g_object_unref(tools);
		g_test_skip("built without webkitgtk-6.0");
		return;
	}
	document->html = g_strdup_printf("<!DOCTYPE html><html><body style=\"font:16px sans-serif;background:#fff\"><h1>A page</h1>"
		"<img src=\"%s/image\"><script>"
		"fetch('%s/fetch').catch(()=>{});"
		"try{top.location='%s/navigate';}catch(e){}"
		"try{window.open('%s/open');}catch(e){}"
		"parent.postMessage({jsonrpc:'2.0',id:1,method:'ui/initialize',params:{protocolVersion:'2026-01-26',appInfo:{name:'t',version:'1'},appCapabilities:{}}},'*');"
		"</script></body></html>", elsewhere->base_url, elsewhere->base_url, elsewhere->base_url, elsewhere->base_url);
	document->csp = g_strdup_printf("default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src %s; img-src %s",
		elsewhere->base_url, elsewhere->base_url);
	config->name = g_strdup("charts");
	link = ai_mcp_link_new(io, config, on_poke, NULL, NULL);
	app = ai_mcp_app_new_internal(link, "chart", "page1", "ui://chart", "{}", "{}", 1000, document);
	g_signal_connect(app, "send-message", G_CALLBACK(on_said), said);
	/* the call is there and drawn, closed, before its page comes */
	add_call(tools, "page1", "chart", "{}", "drawn", FALSE);
	add(f, tools, 0, 0);
	spin(200);
	g_assert_null(button(f->window, "Open the page"));
	{
		g_autoptr(AiMcpTools) servers = ai_mcp_tools_new(".");
		gboolean apps = FALSE;

		/* as a session does it: told before they start, then offered */
		ai_gui_html_watch_servers(servers);
		g_object_get(servers, "enable-apps", &apps, NULL);
		g_assert_true(apps);
		g_signal_emit_by_name(servers, "app-ready", app);
	}
	UNTIL(button(f->window, "Open the page") != NULL);
	press(f->window, "Open the page");
	UNTIL(said->len > 0);                        /* it came up, and its hello was answered */
	g_test_message("the page was told: %.120s", (const gchar *)g_ptr_array_index(said, 0));
	spin(600);
	/* and of all it tried, nothing left the window */
	g_assert_cmpuint(tserver_hits(elsewhere), ==, 0);
	UNTIL(label_has(f->window, "It cannot unless you allow it"));

	/* with a yes it may reach what it named, and still goes nowhere: this
	 * is also what shows that the silence before was the walls' doing */
	press(f->window, "Allow");
	{
		guint i;

		/* a browser starts again for it, and under ASAN that takes time */
		for (i = 0; i < 20 && tserver_hits(elsewhere) < 2; i++)
			spin(1000);
	}
	g_assert_cmpuint(tserver_hits(elsewhere), >=, 2);
	spin(300);
	g_assert_cmpuint(tserver_hits(elsewhere), ==, 2);
	tserver_free(elsewhere);
}

/* ================================================================
 * Marking up, and pages
 * ================================================================ */

static guint32
pixel(cairo_surface_t *surface, gint x, gint y)
{
	cairo_surface_flush(surface);
	return ((guint32 *)(gpointer)(cairo_image_surface_get_data(surface) + y * cairo_image_surface_get_stride(surface)))[x];
}

static void
test_annotate(void)
{
	cairo_surface_t *picture_ = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 200, 100);
	g_autoptr(GPtrArray) marks = g_ptr_array_new_with_free_func((GDestroyNotify)ai_gui_mark_free);
	GdkRGBA red = { 1.0f, 0.0f, 0.0f, 1.0f };
	AiGuiMark *blur = ai_gui_mark_new(AI_GUI_MARK_BLUR, &red, 3.0);
	AiGuiMark *crop = ai_gui_mark_new(AI_GUI_MARK_CROP, &red, 3.0);
	graphene_point_t points[] = { { 20.0f, 20.0f }, { 120.0f, 60.0f }, { 10.0f, 10.0f }, { 150.0f, 90.0f } };
	cairo_surface_t *out;
	guint8 *data = cairo_image_surface_get_data(picture_);
	g_autoptr(GHashTable) values = g_hash_table_new(NULL, NULL);
	gint x;
	gint y;

	/* stripes: every second column white */
	for (y = 0; y < 100; y++)
		for (x = 0; x < 200; x++)
			((guint32 *)(gpointer)(data + y * cairo_image_surface_get_stride(picture_)))[x] =
				x % 2 == 0 ? 0xffffffff : 0xff000000;
	cairo_surface_mark_dirty(picture_);
	g_array_append_vals(blur->points, points, 2);
	g_ptr_array_add(marks, blur);
	out = ai_gui_annotate_apply(picture_, marks);
	g_assert_cmphex(pixel(picture_, 30, 30), ==, 0xffffffff);          /* the original is as it was */
	for (y = 20; y < 60; y++)
		for (x = 20; x < 120; x++)
			g_hash_table_add(values, GUINT_TO_POINTER(pixel(out, x, y)));
	/* ten blocks at most are left of 4000 pixels, and no stripe */
	g_assert_cmpuint(g_hash_table_size(values), <=, 10);
	g_assert_false(g_hash_table_contains(values, GUINT_TO_POINTER(0xffffffff)));
	g_assert_false(g_hash_table_contains(values, GUINT_TO_POINTER(0xff000000)));
	cairo_surface_destroy(out);

	g_array_append_vals(crop->points, points + 2, 2);
	g_ptr_array_add(marks, crop);
	out = ai_gui_annotate_apply(picture_, marks);
	g_assert_cmpint(cairo_image_surface_get_width(out), ==, 140);
	g_assert_cmpint(cairo_image_surface_get_height(out), ==, 80);
	cairo_surface_destroy(out);
	cairo_surface_destroy(picture_);
}

static void
test_page_walls(void)
{
	g_auto(GStrv) hosts = NULL;
	g_autofree gchar *closed = ai_gui_html_without_network(
		"default-src 'none'; script-src 'unsafe-inline' https://cdn.example.org; connect-src https://api.example.org; img-src data:", &hosts);
	g_autofree gchar *open = ai_gui_html_without_network("script-src *", NULL);
	g_autofree gchar *none = ai_gui_html_without_network(NULL, NULL);
	g_autofree gchar *wrapped = ai_gui_html_wrap("\"></iframe><script>alert(1)</script>&quot;");

	g_assert_cmpstr(closed, ==,
		"default-src 'none'; script-src 'unsafe-inline'; connect-src 'none'; img-src data:");
	g_assert_cmpstr(hosts[0], ==, "https://cdn.example.org");
	g_assert_cmpstr(hosts[1], ==, "https://api.example.org");
	g_assert_null(hosts[2]);
	g_assert_cmpstr(open, ==, "script-src 'none'; default-src 'none'");
	g_assert_cmpstr(none, ==, "default-src 'none'");

	/* the page is in the attribute, all of it */
	g_assert_nonnull(strstr(wrapped, "srcdoc=\"&quot;></iframe><script>alert(1)</script>&amp;quot;\"></iframe>"));
	g_assert_nonnull(strstr(wrapped, "sandbox=\"allow-scripts\""));
	g_assert_null(strstr(wrapped, "allow-same-origin"));
}

#endif

static void
unavailable(void)
{
	g_test_skip("Set AI_GUI_UI_TEST=1 under tools/ai-gui-headless.sh to run the widget tests");
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
#ifdef AI_TEST_GTK
	if (g_getenv("AI_GUI_UI_TEST") != NULL && g_strcmp0(g_getenv("AI_GUI_HEADLESS"), "1") == 0)
	{
		g_autofree gchar *sandbox = g_dir_make_tmp("ai-gui-conversation-XXXXXX", NULL);

		/* The old window is wider than these tests are narrow. */
		g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);

		g_setenv("HOME", sandbox, TRUE);
		g_setenv("XDG_DATA_HOME", sandbox, TRUE);
		g_setenv("XDG_CONFIG_HOME", sandbox, TRUE);
		g_setenv("XDG_STATE_HOME", sandbox, TRUE);
		g_setenv("OLLAMA_HOST", "http://127.0.0.1:1", TRUE);
		g_setenv("AI_GLIB_NO_UPDATE_CHECK", "1", TRUE);
		g_assert_cmpint(g_chdir(sandbox), ==, 0);
		{
			TServer *ears = tserver_new();
			TServer *mouth = tserver_new();
			g_autofree gchar *pcm = g_strnfill(6400, 'A');

			tserver_set_response(ears, 200, "{\"text\":\"hello from the microphone\"}");
			tserver_set_response_full(mouth, 200, pcm, "audio/pcm");
			g_setenv("AI_VOICE_STT_URL", ears->base_url, TRUE);
			g_setenv("AI_VOICE_TTS_URL", mouth->base_url, TRUE);
		}
		g_assert_true(gtk_init_check());
		adw_init();
		ai_gui_style_init("terminal", "dark");
		g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
#define TEST(path, func) \
	g_test_add("/ai-gui/conversation/" path, Fixture, NULL, set_up, func, tear_down)
		TEST("look", test_look);
		TEST("look-more", test_look_more);
		TEST("colours", test_colours);
		TEST("hostile", test_hostile);
		TEST("five-thousand", test_five_thousand);
		TEST("cursor", test_cursor);
		TEST("guard", test_guard);
		TEST("lasting", test_lasting);
		TEST("code-size", test_code_size);
		TEST("questions", test_questions);
		TEST("queue", test_queue);
		TEST("send", test_send);
		TEST("preferences", test_preferences);
		TEST("registry", test_registry);
		TEST("compact-and-again", test_compact_and_again);
		TEST("branch", test_branch);
		TEST("secret", test_secret);
		TEST("secret-file", test_secret_file);
		TEST("completion", test_completion);
		TEST("long-paste", test_long_paste);
		TEST("hidden", test_hidden);
		TEST("capture", test_capture);
		TEST("look-at-picture", test_look_at_picture);
		TEST("voice", test_voice);
		TEST("aside", test_aside);
		TEST("page", test_page);
		g_test_add_func("/ai-gui/conversation/annotate", test_annotate);
		g_test_add_func("/ai-gui/conversation/page-walls", test_page_walls);
		return g_test_run();
	}
#endif
	g_test_add_func("/ai-gui/conversation/unavailable", unavailable);
	return g_test_run();
}
