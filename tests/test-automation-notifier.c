/*
 * test-automation-notifier.c - Notifications on a bus of their own
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GTestDBus starts a private bus and the test owns
 * org.freedesktop.Notifications on it, so nothing appears on anybody's
 * desktop and the real session bus is never spoken to.
 */

#include <ai-glib.h>

#include <string.h>

#include <glib/gstdio.h>

#define SEC (gint64)G_USEC_PER_SEC

static const gchar INTERFACE[] =
	"<node><interface name='org.freedesktop.Notifications'>"
	"<method name='Notify'><arg type='s' direction='in'/><arg type='u' direction='in'/><arg type='s' direction='in'/>"
	"<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='as' direction='in'/>"
	"<arg type='a{sv}' direction='in'/><arg type='i' direction='in'/><arg type='u' direction='out'/></method>"
	"<method name='CloseNotification'><arg type='u' direction='in'/></method>"
	"<signal name='ActionInvoked'><arg type='u'/><arg type='s'/></signal>"
	"<signal name='NotificationClosed'><arg type='u'/><arg type='u'/></signal>"
	"</interface></node>";

typedef struct
{
	GDBusConnection *server;
	GDBusConnection *client;
	guint            object;
	guint            name;
	gboolean         owned;
	gboolean         silent;      /* take the call and do not answer */
	GDBusMethodInvocation *unanswered;
	AiNotifier      *notifier;
	guint            shown;
	guint            last_id;
	guint            replaced;
	guint            closed;
	gchar           *summary;
	gchar           *body;
	gchar           *actions;
	GString         *activated;
	GString         *terminal;
} Fixture;

static GTestDBus *bus = NULL;
static gchar     *sandbox = NULL;

static void
on_call(GDBusConnection *connection, const gchar *sender, const gchar *path, const gchar *interface,
        const gchar *method, GVariant *parameters, GDBusMethodInvocation *invocation, gpointer user_data)
{
	Fixture *f = user_data;

	(void)connection; (void)sender; (void)path; (void)interface;

	if (g_str_equal(method, "CloseNotification"))
	{
		f->closed++;
		g_dbus_method_invocation_return_value(invocation, NULL);
		return;
	}

	{
		g_auto(GStrv) actions = NULL;

		g_free(f->summary);
		g_free(f->body);
		g_free(f->actions);
		g_variant_get(parameters, "(&su&sss^asa{sv}i)", NULL, &f->replaced, NULL, &f->summary, &f->body, &actions,
		              NULL, NULL);
		f->actions = g_strjoinv(",", actions);
	}

	f->shown++;

	if (f->silent)
		f->unanswered = invocation;
	else
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", f->replaced != 0 ? f->replaced
		                                                                : ++f->last_id));
}

static const GDBusInterfaceVTable VTABLE = { on_call, NULL, NULL, { NULL } };

static void
on_owned(GDBusConnection *connection, const gchar *name, gpointer user_data)
{
	(void)connection;
	(void)name;
	((Fixture *)user_data)->owned = TRUE;
}

static void
on_activated(AiNotifier *notifier, const gchar *key, gpointer user_data)
{
	(void)notifier;
	g_string_append_printf(((Fixture *)user_data)->activated, "%s;", key);
}

static void
on_terminal(AiNotifier *notifier, const gchar *sequence, gpointer user_data)
{
	(void)notifier;
	g_string_append(((Fixture *)user_data)->terminal, sequence);
}

static GDBusConnection *
connect_to_bus(void)
{
	g_autoptr(GError) error = NULL;
	GDBusConnection  *connection = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);

	g_assert_no_error(error);
	return connection;
}

static void
set_up(Fixture *f, gconstpointer data)
{
	g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(INTERFACE, NULL);
	g_autoptr(GError)        error = NULL;

	(void)data;
	f->server = connect_to_bus();
	f->client = connect_to_bus();
	f->activated = g_string_new(NULL);
	f->terminal = g_string_new(NULL);
	f->object = g_dbus_connection_register_object(f->server, "/org/freedesktop/Notifications", node->interfaces[0],
	                                              &VTABLE, f, NULL, &error);
	g_assert_no_error(error);
	f->name = g_bus_own_name_on_connection(f->server, "org.freedesktop.Notifications", G_BUS_NAME_OWNER_FLAGS_NONE,
	                                       on_owned, NULL, f, NULL);

	while (!f->owned)
		g_main_context_iteration(NULL, TRUE);

	f->notifier = ai_notifier_new();
	g_object_set(f->notifier, "connection", f->client, NULL);
	g_signal_connect(f->notifier, "activated", G_CALLBACK(on_activated), f);
	g_signal_connect(f->notifier, "terminal", G_CALLBACK(on_terminal), f);
}

static void
tear_down(Fixture *f, gconstpointer data)
{
	(void)data;
	g_object_unref(f->notifier);
	g_bus_unown_name(f->name);
	g_dbus_connection_unregister_object(f->server, f->object);
	g_dbus_connection_close_sync(f->client, NULL, NULL);
	g_dbus_connection_close_sync(f->server, NULL, NULL);
	g_object_unref(f->client);
	g_object_unref(f->server);
	g_string_free(f->activated, TRUE);
	g_string_free(f->terminal, TRUE);
	g_free(f->summary);
	g_free(f->body);
	g_free(f->actions);
}

static void
turn(guint ms)
{
	gint64 until = g_get_monotonic_time() + ms * 1000;

	while (g_get_monotonic_time() < until)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

static void
shown(Fixture *f, guint n)
{
	while (f->shown < n)
		g_main_context_iteration(NULL, TRUE);

	/* The reply has to come back before its id is known. */
	turn(50);
	g_assert_cmpuint(f->shown, ==, n);
}

static void
test_desktop(Fixture *f, gconstpointer data)
{
	gint64 now = 1000 * SEC;

	(void)data;
	g_assert_true(ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_NEEDS_YOU, "t1", "deploy\nnow", "may I <b>rm</b>?", now));
	shown(f, 1);
	g_assert_cmpstr(f->summary, ==, "Needs you: deploy now");

	/* What was said stays off the screen, and yes is not a button. */
	g_assert_cmpstr(f->body, ==, "");
	g_assert_cmpstr(f->actions, ==, "default,Open");

	/* The same thing again takes the first one's place. */
	g_object_set(f->notifier, "include-content", TRUE, NULL);
	g_assert_true(ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FINISHED, "t1", "deploy", "a <b> & c", now + 60 * SEC));
	shown(f, 2);
	g_assert_cmpuint(f->replaced, ==, 1);
	g_assert_cmpstr(f->body, ==, "a &lt;b&gt; &amp; c");

	/* Open says which. Somebody else's notification does not. */
	g_dbus_connection_emit_signal(f->server, NULL, "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
	                              "ActionInvoked", g_variant_new("(us)", 99, "default"), NULL);
	g_dbus_connection_emit_signal(f->server, NULL, "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
	                              "ActionInvoked", g_variant_new("(us)", 1, "default"), NULL);

	while (f->activated->len == 0)
		g_main_context_iteration(NULL, TRUE);

	g_assert_cmpstr(f->activated->str, ==, "t1;");

	/* Dealt with elsewhere. */
	ai_notifier_withdraw(f->notifier, "t1");
	ai_notifier_withdraw(f->notifier, "t1");
	turn(100);
	g_assert_cmpuint(f->closed, ==, 1);
}

static void
test_quiet(Fixture *f, gconstpointer data)
{
	gint64 now = 1000 * SEC;

	(void)data;
	g_object_set(f->notifier, "focused-key", "t1", NULL);
	g_assert_false(ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FAILED, "t1", "x", NULL, now));
	g_assert_true(ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FAILED, "t2", "y", NULL, now));
	shown(f, 1);

	/* Going to look at it takes it back. */
	g_object_set(f->notifier, "focused-key", "t2", NULL);
	turn(100);
	g_assert_cmpuint(f->closed, ==, 1);
	g_object_set(f->notifier, "focused-key", NULL, NULL);
	ai_notifier_set_kind_enabled(f->notifier, AI_NOTIFY_KIND_FINISHED, FALSE);
	g_assert_false(ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FINISHED, "t3", "z", NULL, now + 60 * SEC));
}

static void
test_burst(Fixture *f, gconstpointer data)
{
	gint64 now = 1000 * SEC;

	(void)data;
	g_object_set(f->notifier, "coalesce-ms", 60000, NULL);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FINISHED, "a", "a", NULL, now);
	shown(f, 1);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FINISHED, "b", "b", NULL, now + SEC);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_NEEDS_YOU, "c", "c", NULL, now + 2 * SEC);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_NEEDS_YOU, "d", "d", NULL, now + 3 * SEC);

	/* The newest word about b. */
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FAILED, "b", "b", NULL, now + 4 * SEC);
	turn(50);
	g_assert_cmpuint(f->shown, ==, 1);
	ai_notifier_flush(f->notifier, now + 60 * SEC);
	shown(f, 2);
	g_assert_cmpstr(f->summary, ==, "2 need you, 1 failed");

	/* One held back alone is itself, and then nothing is. */
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_PULL_REQUEST, "e", "#7", NULL, now + 61 * SEC);
	ai_notifier_flush(f->notifier, now + 120 * SEC);
	shown(f, 3);
	g_assert_cmpstr(f->summary, ==, "Pull request: #7");
	ai_notifier_flush(f->notifier, now + 180 * SEC);
	turn(50);
	g_assert_cmpuint(f->shown, ==, 3);

	/* The timer does it by itself. */
	g_object_set(f->notifier, "coalesce-ms", 200, NULL);
	now += 1000 * SEC;
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FINISHED, "x", "x", NULL, now);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FINISHED, "y", "y", NULL, now);
	shown(f, 5);
}

static void
test_terminal(Fixture *f, gconstpointer data)
{
	gint64 now = 1000 * SEC;

	(void)data;
	g_object_set(f->notifier, "desktop", FALSE, "coalesce-ms", 0, "terminal", AI_NOTIFY_TERMINAL_OSC777, NULL);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FAILED, "t", "a;b\033]0;evil\a\233c", "secret", now);
	g_assert_cmpstr(f->terminal->str, ==, "\033]777;notify;Failed: a,b ]0,evil \357\277\275c;\033\\");
	g_string_truncate(f->terminal, 0);

	g_object_set(f->notifier, "terminal", AI_NOTIFY_TERMINAL_OSC9, "tmux", TRUE, "include-content", TRUE, NULL);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_LIMIT_RESET, "t", "claude", "go", now + SEC);
	g_assert_cmpstr(f->terminal->str, ==, "\033Ptmux;\033\033]9;Limit reset: claude: go\033\033\\\033\\");
	g_string_truncate(f->terminal, 0);

	g_object_set(f->notifier, "terminal", AI_NOTIFY_TERMINAL_BELL, NULL);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FINISHED, "t", "x", NULL, now + 2 * SEC);
	g_assert_cmpstr(f->terminal->str, ==, "\a");
	turn(50);
	g_assert_cmpuint(f->shown, ==, 0);
}

static void
test_command(Fixture *f, gconstpointer data)
{
	g_autofree gchar *program = g_build_filename(sandbox, "hook", NULL);
	g_autofree gchar *out = g_build_filename(sandbox, "out", NULL);
	g_autofree gchar *line = g_strdup_printf("%s 'two words'", program);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	g_assert_true(g_file_set_contents(program, "#!/bin/bash\ncd \"$(dirname \"$0\")\" || exit\n"
		"{ printf '[%s]' \"$@\"; echo \"$AI_NOTIFY_KEY $AI_NOTIFY_CONTENT\"; } > out.new; mv out.new out\n", -1, NULL));
	g_assert_cmpint(g_chmod(program, 0755), ==, 0);
	g_object_set(f->notifier, "desktop", FALSE, NULL);
	g_assert_true(ai_notifier_set_command(f->notifier, line, &error));
	g_assert_no_error(error);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FAILED, "k", "$(touch evil); x", "private", 1000 * SEC);

	while (!g_file_test(out, G_FILE_TEST_EXISTS))
		turn(10);

	g_assert_true(g_file_get_contents(out, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "[two words][failed][Failed: $(touch evil); x]k \n");

	/* What a model wrote is never an option of the program. */
	g_assert_cmpint(g_unlink(out), ==, 0);
	g_clear_pointer(&text, g_free);
	g_object_set(f->notifier, "include-content", TRUE, NULL);
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FAILED, "k", "x", "--output=/etc/x", 2000 * SEC);

	while (!g_file_test(out, G_FILE_TEST_EXISTS))
		turn(10);

	g_assert_true(g_file_get_contents(out, &text, NULL, NULL));
	g_assert_true(g_str_has_prefix(text, "[two words][failed][Failed: x][ --output=/etc/x]"));
	g_assert_false(ai_notifier_set_command(f->notifier, "unclosed 'quote", &error));
	g_assert_nonnull(error);
}

static gboolean
count_beat(gpointer data)
{
	(*(guint *)data)++;
	return G_SOURCE_CONTINUE;
}

/* `notifications:` in the configuration, with the words of the command
 * as they are written there. */
static void
test_configure(Fixture *f, gconstpointer data)
{
	static const gchar *const ARGV[] = { "/bin/true", "a b", NULL };
	g_autoptr(AiConfig)       config = ai_config_new_empty();
	g_autoptr(GError)         error = NULL;
	gboolean                  content = FALSE;

	(void)data;
	g_assert_true(ai_config_set_setting(config, NULL, "notifications.finished", "false", &error));
	g_assert_true(ai_config_set_setting(config, NULL, "notifications.show-content", "true", &error));
	g_assert_true(ai_config_set_setting_list(config, NULL, "notifications.command", ARGV, &error));
	g_assert_no_error(error);
	ai_notifier_configure(f->notifier, config);
	g_assert_false(ai_notifier_get_kind_enabled(f->notifier, AI_NOTIFY_KIND_FINISHED));
	g_assert_true(ai_notifier_get_kind_enabled(f->notifier, AI_NOTIFY_KIND_NEEDS_YOU));
	g_object_get(f->notifier, "include-content", &content, NULL);
	g_assert_true(content);
	ai_notifier_set_command_argv(f->notifier, NULL);
}

static void
test_loop_keeps_running(Fixture *f, gconstpointer data)
{
	guint beats = 0;
	guint beat = g_timeout_add(10, count_beat, &beats);

	(void)data;

	/* A desktop that takes the call and never answers it. */
	f->silent = TRUE;
	ai_notifier_notify(f->notifier, AI_NOTIFY_KIND_FINISHED, "a", "a", NULL, 1000 * SEC);
	turn(600);
	g_assert_cmpuint(f->shown, ==, 1);
	/* A loop that was held would have none; a busy machine has some. */
	g_assert_cmpuint(beats, >, 5);
	g_source_remove(beat);

	/* Gone while the call is out. */
	g_object_run_dispose(G_OBJECT(f->notifier));
	turn(100);
	g_dbus_method_invocation_return_value(g_steal_pointer(&f->unanswered), g_variant_new("(u)", 1));
	turn(50);
}

int
main(int argc, char **argv)
{
	gint result;

	g_test_init(&argc, &argv, NULL);
	sandbox = g_dir_make_tmp("ai-automation-notifier-XXXXXX", NULL);
	g_setenv("HOME", sandbox, TRUE);
	bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(bus);

#define ADD(name, func) g_test_add("/automation/notifier/" name, Fixture, NULL, set_up, func, tear_down)
	ADD("desktop", test_desktop);
	ADD("quiet", test_quiet);
	ADD("burst", test_burst);
	ADD("terminal", test_terminal);
	ADD("command", test_command);
	ADD("configure", test_configure);
	ADD("loop-keeps-running", test_loop_keeps_running);
#undef ADD
	result = g_test_run();
	g_test_dbus_stop(bus);
	g_object_unref(bus);

	{
		const gchar *remove[] = { "rm", "-rf", sandbox, NULL };

		g_spawn_sync(NULL, (gchar **)remove, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
	}

	g_free(sandbox);
	return result;
}
