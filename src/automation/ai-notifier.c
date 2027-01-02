/*
 * ai-notifier.c - Tells a person who is looking elsewhere
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Three ways out, each on its own switch: the desktop
 * (org.freedesktop.Notifications, asynchronously, over GDBus), the
 * terminal (an escape sequence handed to the frontend in ::terminal,
 * because only it may write to the screen), and a command of the person's
 * own, run as an argument vector and never through a shell.
 *
 *  - Nothing is said about what somebody is looking at (:focused-key).
 *  - What was said is not on the screen by default. A lock screen and a
 *    shared one both show notifications, so the text of an answer appears
 *    only when :include-content is on.
 *  - The only action is "Open". Approving something from a bubble that
 *    cannot show all of it is not offered, on purpose.
 *  - The first of a burst is shown at once; the rest of it, within
 *    :coalesce-ms, becomes one.
 */

#include "config.h"

#include <string.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-notifier.h"
#include "core/ai-error.h"

#define SERVICE   "org.freedesktop.Notifications"
#define PATH      "/org/freedesktop/Notifications"
#define N_KINDS   (AI_NOTIFY_KIND_PULL_REQUEST + 1)
#define MAX_KNOWN 200

typedef struct
{
	AiNotifyKind kind;
	gchar       *key;
	gchar       *title;
	gchar       *content;
} Note;

struct _AiNotifier
{
	GObject          parent_instance;
	GDBusConnection *connection;
	gboolean         desktop;
	gboolean         include_content;
	AiNotifyTerminal terminal;
	gboolean         tmux;
	guint            coalesce_ms;
	gchar           *focused_key;
	gchar           *app_name;
	gchar          **command;
	gboolean         enabled[N_KINDS];

	GCancellable    *cancellable;
	guint            action_id;
	guint            closed_id;
	gboolean         connecting;
	GQueue           waiting;      /* Note, until there is a connection */
	GHashTable      *ids;          /* key -> the server's id */
	GHashTable      *keys;         /* the server's id -> key */

	GQueue           held;         /* Note, until the burst is over */
	gint64           burst_us;
	GSource         *source;
};

enum
{
	PROP_0,
	PROP_CONNECTION,
	PROP_DESKTOP,
	PROP_INCLUDE_CONTENT,
	PROP_TERMINAL,
	PROP_TMUX,
	PROP_COALESCE_MS,
	PROP_FOCUSED_KEY,
	PROP_APP_NAME,
	N_PROPS
};

enum
{
	SIGNAL_ACTIVATED,
	SIGNAL_TERMINAL,
	N_SIGNALS
};

static GParamSpec *properties[N_PROPS];
static guint       signals[N_SIGNALS];

/**
 * AiNotifier:
 *
 * Tells a person who is looking elsewhere.
 */
G_DEFINE_FINAL_TYPE(AiNotifier, ai_notifier, G_TYPE_OBJECT)

static const GEnumValue kind_values[] = {
	{ AI_NOTIFY_KIND_NEEDS_YOU, "AI_NOTIFY_KIND_NEEDS_YOU", "needs-you" },
	{ AI_NOTIFY_KIND_FINISHED, "AI_NOTIFY_KIND_FINISHED", "finished" },
	{ AI_NOTIFY_KIND_FAILED, "AI_NOTIFY_KIND_FAILED", "failed" },
	{ AI_NOTIFY_KIND_LIMIT_RESET, "AI_NOTIFY_KIND_LIMIT_RESET", "limit-reset" },
	{ AI_NOTIFY_KIND_PULL_REQUEST, "AI_NOTIFY_KIND_PULL_REQUEST", "pull-request" },
	{ 0, NULL, NULL }
};

static const GEnumValue terminal_values[] = {
	{ AI_NOTIFY_TERMINAL_NONE, "AI_NOTIFY_TERMINAL_NONE", "none" },
	{ AI_NOTIFY_TERMINAL_BELL, "AI_NOTIFY_TERMINAL_BELL", "bell" },
	{ AI_NOTIFY_TERMINAL_OSC9, "AI_NOTIFY_TERMINAL_OSC9", "osc9" },
	{ AI_NOTIFY_TERMINAL_OSC777, "AI_NOTIFY_TERMINAL_OSC777", "osc777" },
	{ 0, NULL, NULL }
};

/* What each kind is called, and several of them. */
static const struct
{
	const gchar *one;
	const gchar *many;
} WORDS[N_KINDS] = {
	{ "Needs you", "%u need you" },
	{ "Finished", "%u finished" },
	{ "Failed", "%u failed" },
	{ "Limit reset", "%u limits reset" },
	{ "Pull request", "%u pull requests changed" }
};

GType
ai_notify_kind_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
		g_once_init_leave(&type, g_enum_register_static("AiNotifyKind", kind_values));

	return (GType)type;
}

GType
ai_notify_terminal_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
		g_once_init_leave(&type, g_enum_register_static("AiNotifyTerminal", terminal_values));

	return (GType)type;
}

/**
 * ai_notify_kind_to_string:
 * @kind: a kind
 *
 * Returns: (transfer none): `needs-you`, `finished`, ...
 */
const gchar *
ai_notify_kind_to_string(AiNotifyKind kind)
{
	return (guint)kind < N_KINDS ? kind_values[kind].value_nick : "unknown";
}

static void
note_free(Note *note)
{
	g_free(note->key);
	g_free(note->title);
	g_free(note->content);
	g_free(note);
}

static void
drop_source(AiNotifier *self)
{
	if (self->source == NULL)
		return;

	g_source_destroy(self->source);
	g_clear_pointer(&self->source, g_source_unref);
}

static void
drop_connection(AiNotifier *self)
{
	if (self->connection == NULL)
		return;

	if (self->action_id != 0)
		g_dbus_connection_signal_unsubscribe(self->connection, self->action_id);

	if (self->closed_id != 0)
		g_dbus_connection_signal_unsubscribe(self->connection, self->closed_id);

	self->action_id = 0;
	self->closed_id = 0;
	g_clear_object(&self->connection);
}

static void
ai_notifier_dispose(GObject *object)
{
	AiNotifier *self = AI_NOTIFIER(object);

	drop_source(self);
	g_cancellable_cancel(self->cancellable);
	drop_connection(self);
	g_queue_clear_full(&self->waiting, (GDestroyNotify)note_free);
	g_queue_clear_full(&self->held, (GDestroyNotify)note_free);
	G_OBJECT_CLASS(ai_notifier_parent_class)->dispose(object);
}

static void
ai_notifier_finalize(GObject *object)
{
	AiNotifier *self = AI_NOTIFIER(object);

	g_object_unref(self->cancellable);
	g_hash_table_unref(self->ids);
	g_hash_table_unref(self->keys);
	g_strfreev(self->command);
	g_free(self->focused_key);
	g_free(self->app_name);
	G_OBJECT_CLASS(ai_notifier_parent_class)->finalize(object);
}

static void
use_connection(AiNotifier *self, GDBusConnection *connection);

static void
ai_notifier_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiNotifier *self = AI_NOTIFIER(object);

	switch (id)
	{
	case PROP_CONNECTION:
		g_value_set_object(value, self->connection);
		break;
	case PROP_DESKTOP:
		g_value_set_boolean(value, self->desktop);
		break;
	case PROP_INCLUDE_CONTENT:
		g_value_set_boolean(value, self->include_content);
		break;
	case PROP_TERMINAL:
		g_value_set_enum(value, (gint)self->terminal);
		break;
	case PROP_TMUX:
		g_value_set_boolean(value, self->tmux);
		break;
	case PROP_COALESCE_MS:
		g_value_set_uint(value, self->coalesce_ms);
		break;
	case PROP_FOCUSED_KEY:
		g_value_set_string(value, self->focused_key);
		break;
	case PROP_APP_NAME:
		g_value_set_string(value, self->app_name);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
		break;
	}
}

static void
ai_notifier_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiNotifier *self = AI_NOTIFIER(object);

	switch (id)
	{
	case PROP_CONNECTION:
		drop_connection(self);

		if (g_value_get_object(value) != NULL)
			use_connection(self, g_value_get_object(value));
		break;
	case PROP_DESKTOP:
		self->desktop = g_value_get_boolean(value);
		break;
	case PROP_INCLUDE_CONTENT:
		self->include_content = g_value_get_boolean(value);
		break;
	case PROP_TERMINAL:
		self->terminal = (AiNotifyTerminal)g_value_get_enum(value);
		break;
	case PROP_TMUX:
		self->tmux = g_value_get_boolean(value);
		break;
	case PROP_COALESCE_MS:
		self->coalesce_ms = g_value_get_uint(value);
		break;
	case PROP_FOCUSED_KEY:
		g_free(self->focused_key);
		self->focused_key = g_value_dup_string(value);

		/* Looking at it is having been told. */
		if (self->focused_key != NULL)
			ai_notifier_withdraw(self, self->focused_key);
		break;
	case PROP_APP_NAME:
		g_free(self->app_name);
		self->app_name = g_value_dup_string(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
		break;
	}
}

static void
ai_notifier_class_init(AiNotifierClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = ai_notifier_dispose;
	object_class->finalize = ai_notifier_finalize;
	object_class->get_property = ai_notifier_get_property;
	object_class->set_property = ai_notifier_set_property;

	/**
	 * AiNotifier:connection:
	 *
	 * The bus to use, or %NULL to connect to the session bus the first
	 * time something is shown.
	 */
	properties[PROP_CONNECTION] = g_param_spec_object("connection", "Connection",
		"The bus to use instead of the session bus", G_TYPE_DBUS_CONNECTION,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiNotifier:desktop:
	 *
	 * Whether to use desktop notifications.
	 */
	properties[PROP_DESKTOP] = g_param_spec_boolean("desktop", "Desktop",
		"Whether to use desktop notifications", TRUE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiNotifier:include-content:
	 *
	 * Whether to show what was said, and not only a title.
	 */
	properties[PROP_INCLUDE_CONTENT] = g_param_spec_boolean("include-content", "Include content",
		"Whether to show what was said", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiNotifier:terminal:
	 *
	 * What ::terminal carries.
	 */
	properties[PROP_TERMINAL] = g_param_spec_enum("terminal", "Terminal",
		"How to tell the terminal", AI_TYPE_NOTIFY_TERMINAL, AI_NOTIFY_TERMINAL_NONE,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiNotifier:tmux:
	 *
	 * Whether the terminal is inside tmux, which passes an escape
	 * sequence on only when it is wrapped (and `allow-passthrough` is on).
	 */
	properties[PROP_TMUX] = g_param_spec_boolean("tmux", "tmux",
		"Whether to wrap sequences for tmux", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiNotifier:coalesce-ms:
	 *
	 * How long a burst lasts.
	 */
	properties[PROP_COALESCE_MS] = g_param_spec_uint("coalesce-ms", "Coalesce",
		"Milliseconds within which notifications become one", 0, G_MAXUINT, 5000,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiNotifier:focused-key:
	 *
	 * What the person is looking at, or %NULL when they are not looking.
	 * Setting it takes back what was shown about it.
	 */
	properties[PROP_FOCUSED_KEY] = g_param_spec_string("focused-key", "Focused key",
		"What the person is looking at", NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiNotifier:app-name:
	 *
	 * The program's name, which desktops show and filter by.
	 */
	properties[PROP_APP_NAME] = g_param_spec_string("app-name", "App name",
		"The program's name", "ai-glib", G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiNotifier::activated:
	 * @self: the notifier
	 * @key: what the notification was about, or an empty string when it
	 *   was about several things
	 *
	 * The person chose Open.
	 */
	signals[SIGNAL_ACTIVATED] = g_signal_new("activated", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * AiNotifier::terminal:
	 * @self: the notifier
	 * @sequence: bytes to write to the terminal as they are
	 *
	 * Emitted when :terminal is not none. Text in @sequence is already
	 * stripped of anything that could end or extend it.
	 */
	signals[SIGNAL_TERMINAL] = g_signal_new("terminal", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
ai_notifier_init(AiNotifier *self)
{
	guint i;

	self->desktop = TRUE;
	self->coalesce_ms = 5000;
	self->app_name = g_strdup("ai-glib");
	self->cancellable = g_cancellable_new();
	self->ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->keys = g_hash_table_new_full(NULL, NULL, NULL, g_free);
	g_queue_init(&self->waiting);
	g_queue_init(&self->held);
	self->burst_us = G_MININT64;

	for (i = 0; i < N_KINDS; i++)
		self->enabled[i] = TRUE;
}

/**
 * ai_notifier_new:
 *
 * Returns: (transfer full): a notifier that shows titles on the desktop
 */
AiNotifier *
ai_notifier_new(void)
{
	return g_object_new(AI_TYPE_NOTIFIER, NULL);
}

/**
 * ai_notifier_set_kind_enabled:
 * @self: a notifier
 * @kind: a kind
 * @enabled: whether to tell about it
 *
 * Every kind starts enabled.
 */
void
ai_notifier_set_kind_enabled(AiNotifier *self, AiNotifyKind kind, gboolean enabled)
{
	g_return_if_fail(AI_IS_NOTIFIER(self));
	g_return_if_fail((guint)kind < N_KINDS);
	self->enabled[kind] = enabled;
}

/**
 * ai_notifier_get_kind_enabled:
 * @self: a notifier
 * @kind: a kind
 *
 * Returns: whether it is told about
 */
gboolean
ai_notifier_get_kind_enabled(AiNotifier *self, AiNotifyKind kind)
{
	g_return_val_if_fail(AI_IS_NOTIFIER(self), FALSE);
	g_return_val_if_fail((guint)kind < N_KINDS, FALSE);
	return self->enabled[kind];
}

/**
 * ai_notifier_set_command:
 * @self: a notifier
 * @command: (nullable): a command line, or %NULL for none
 * @error: (nullable): return location for a #GError
 *
 * Runs a program for every notification, with the kind, the title and --
 * when :include-content is on -- the text as its last arguments, and the
 * same in `AI_NOTIFY_KIND`, `AI_NOTIFY_TITLE`, `AI_NOTIFY_CONTENT` and
 * `AI_NOTIFY_KEY`. The line is split like a shell would split it and then
 * run without one.
 *
 * Returns: %FALSE when the line cannot be split
 */
gboolean
ai_notifier_set_command(AiNotifier *self, const gchar *command, GError **error)
{
	gchar **argv = NULL;

	g_return_val_if_fail(AI_IS_NOTIFIER(self), FALSE);

	if (command != NULL && command[0] != '\0' && !g_shell_parse_argv(command, NULL, &argv, error))
		return FALSE;

	g_strfreev(self->command);
	self->command = argv;
	return TRUE;
}

/**
 * ai_notifier_set_command_argv:
 * @self: a notifier
 * @argv: (nullable) (array zero-terminated=1): a program and its first
 *   arguments, or %NULL for none
 *
 * ai_notifier_set_command() with the words already apart, as
 * `notifications.command` in the configuration has them.
 *
 * Since: 0.33.0
 */
void
ai_notifier_set_command_argv(AiNotifier *self, const gchar *const *argv)
{
	g_return_if_fail(AI_IS_NOTIFIER(self));
	g_strfreev(self->command);
	self->command = argv != NULL && argv[0] != NULL ? g_strdupv((gchar **)argv) : NULL;
}

/**
 * ai_notifier_configure:
 * @self: a notifier
 * @config: a configuration
 *
 * Takes `notifications:` from @config: which kinds, whether they may show
 * what was said, and the program to run. Whether there is a desktop or a
 * terminal to show them on is the caller's to know; see :desktop and
 * :terminal.
 *
 * Since: 0.33.0
 */
void
ai_notifier_configure(AiNotifier *self, AiConfig *config)
{
	g_auto(GStrv) command = NULL;
	guint         kind;

	g_return_if_fail(AI_IS_NOTIFIER(self));
	g_return_if_fail(AI_IS_CONFIG(config));

	for (kind = 0; kind < N_KINDS; kind++)
		ai_notifier_set_kind_enabled(self, (AiNotifyKind)kind,
		                             ai_config_get_notify(config, ai_notify_kind_to_string((AiNotifyKind)kind)));

	command = ai_config_dup_notify_command(config);
	ai_notifier_set_command_argv(self, (const gchar *const *)command);
	g_object_set(self, "include-content", ai_config_get_notify_show_content(config), NULL);
}

/* ----------------------------------------------------------------
 * The desktop
 * ---------------------------------------------------------------- */

typedef struct
{
	AiNotifier *self;
	gchar      *key;
} Shown;

static void
on_shown(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Shown               *shown = user_data;
	g_autoptr(GError)    error = NULL;
	g_autoptr(GVariant)  reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	guint32              id = 0;

	if (reply == NULL)
		g_debug("notifier: the desktop did not show it: %s", error->message);
	else
	{
		g_variant_get(reply, "(u)", &id);

		/* Forgetting old ones costs an "Open" nobody will press now. */
		if (g_hash_table_size(shown->self->keys) >= MAX_KNOWN)
		{
			g_hash_table_remove_all(shown->self->keys);
			g_hash_table_remove_all(shown->self->ids);
		}

		g_hash_table_replace(shown->self->keys, GUINT_TO_POINTER(id), g_strdup(shown->key));
		g_hash_table_replace(shown->self->ids, g_strdup(shown->key), GUINT_TO_POINTER(id));
	}

	g_object_unref(shown->self);
	g_free(shown->key);
	g_free(shown);
}

static void
show_on_desktop(AiNotifier *self, Note *note)
{
	GVariantBuilder   actions;
	GVariantBuilder   hints;
	g_autofree gchar *body = NULL;
	Shown            *shown;

	/* A server may read the body as markup, whether or not it says so. */
	body = self->include_content && note->content != NULL ? g_markup_escape_text(note->content, -1) : g_strdup("");
	g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
	g_variant_builder_add(&actions, "s", "default");
	g_variant_builder_add(&actions, "s", "Open");
	g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&hints, "{sv}", "urgency",
	                      g_variant_new_byte(note->kind == AI_NOTIFY_KIND_NEEDS_YOU ? 2 : 1));
	g_variant_builder_add(&hints, "{sv}", "category",
	                      g_variant_new_string(note->kind == AI_NOTIFY_KIND_FAILED ? "transfer.error" : "im.received"));

	shown = g_new0(Shown, 1);
	shown->self = g_object_ref(self);
	shown->key = g_strdup(note->key);
	g_dbus_connection_call(self->connection, SERVICE, PATH, SERVICE, "Notify",
		g_variant_new("(susssasa{sv}i)", self->app_name,
		              GPOINTER_TO_UINT(g_hash_table_lookup(self->ids, note->key)), "", note->title, body,
		              &actions, &hints, -1),
		G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 10000, self->cancellable, on_shown, shown);
}

static void
on_action(GDBusConnection *connection, const gchar *sender, const gchar *path, const gchar *interface,
          const gchar *signal, GVariant *parameters, gpointer user_data)
{
	AiNotifier  *self = user_data;
	const gchar *action = NULL;
	const gchar *key;
	guint32      id = 0;

	(void)connection; (void)sender; (void)path; (void)interface; (void)signal;

	if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(us)")))
		return;

	g_variant_get(parameters, "(u&s)", &id, &action);
	key = g_hash_table_lookup(self->keys, GUINT_TO_POINTER(id));

	/* Everybody hears every action; this may be another program's. */
	if (key != NULL && g_str_equal(action, "default"))
	{
		g_autofree gchar *copy = g_strdup(key);

		g_signal_emit(self, signals[SIGNAL_ACTIVATED], 0, copy);
	}
}

static void
on_closed(GDBusConnection *connection, const gchar *sender, const gchar *path, const gchar *interface,
          const gchar *signal, GVariant *parameters, gpointer user_data)
{
	AiNotifier  *self = user_data;
	const gchar *key;
	guint32      id = 0;
	guint32      reason = 0;

	(void)connection; (void)sender; (void)path; (void)interface; (void)signal;

	if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(uu)")))
		return;

	g_variant_get(parameters, "(uu)", &id, &reason);
	key = g_hash_table_lookup(self->keys, GUINT_TO_POINTER(id));

	if (key != NULL)
	{
		if (GPOINTER_TO_UINT(g_hash_table_lookup(self->ids, key)) == id)
			g_hash_table_remove(self->ids, key);

		g_hash_table_remove(self->keys, GUINT_TO_POINTER(id));
	}
}

static void
use_connection(AiNotifier *self, GDBusConnection *connection)
{
	Note *note;

	self->connection = g_object_ref(connection);
	self->action_id = g_dbus_connection_signal_subscribe(connection, SERVICE, SERVICE, "ActionInvoked", PATH, NULL,
		G_DBUS_SIGNAL_FLAGS_NONE, on_action, self, NULL);
	self->closed_id = g_dbus_connection_signal_subscribe(connection, SERVICE, SERVICE, "NotificationClosed", PATH,
		NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_closed, self, NULL);

	while ((note = g_queue_pop_head(&self->waiting)) != NULL)
	{
		show_on_desktop(self, note);
		note_free(note);
	}
}

static void
on_connected(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiNotifier)      self = user_data;
	g_autoptr(GError)          error = NULL;
	g_autoptr(GDBusConnection) connection = g_bus_get_finish(result, &error);

	(void)source;
	self->connecting = FALSE;

	if (connection == NULL)
	{
		g_debug("notifier: no session bus: %s", error->message);
		g_queue_clear_full(&self->waiting, (GDestroyNotify)note_free);
	}
	else if (self->connection == NULL && !g_cancellable_is_cancelled(self->cancellable))
		use_connection(self, connection);
}

/* ----------------------------------------------------------------
 * The terminal and the command
 * ---------------------------------------------------------------- */

static void
show_in_terminal(AiNotifier *self, Note *note)
{
	g_autofree gchar *title = ai_automation_clean_line(note->title, 120);
	g_autofree gchar *content = ai_automation_clean_line(self->include_content ? note->content : NULL, 300);
	g_autofree gchar *sequence = NULL;

	if (self->terminal == AI_NOTIFY_TERMINAL_NONE)
		return;

	/* clean_line() has removed every control character, so nothing in
	 * here can end the sequence; `;` would only split a field of 777. */
	g_strdelimit(title, ";", ',');
	g_strdelimit(content, ";", ',');

	if (self->terminal == AI_NOTIFY_TERMINAL_BELL)
		sequence = g_strdup("\a");
	else if (self->terminal == AI_NOTIFY_TERMINAL_OSC9)
	{
		/* "9;4" is a progress bar where it is not a notification. */
		sequence = g_strdup_printf("\033]9;%s%s%s\033\\", title, content[0] != '\0' ? ": " : "", content);
	}
	else
		sequence = g_strdup_printf("\033]777;notify;%s;%s\033\\", title, content);

	if (self->tmux && self->terminal != AI_NOTIFY_TERMINAL_BELL)
	{
		g_auto(GStrv)     parts = g_strsplit(sequence, "\033", -1);
		g_autofree gchar *doubled = g_strjoinv("\033\033", parts);

		g_free(sequence);
		sequence = g_strdup_printf("\033Ptmux;%s\033\\", doubled);
	}

	g_signal_emit(self, signals[SIGNAL_TERMINAL], 0, sequence);
}

static void
run_command(AiNotifier *self, Note *note)
{
	g_autoptr(GPtrArray)           argv = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess)         child = NULL;
	g_autoptr(GError)              error = NULL;
	g_autofree gchar              *content = NULL;
	guint                          i;

	if (self->command == NULL || self->command[0] == NULL)
		return;

	argv = g_ptr_array_new();

	for (i = 0; self->command[i] != NULL; i++)
		g_ptr_array_add(argv, self->command[i]);

	g_ptr_array_add(argv, (gpointer)ai_notify_kind_to_string(note->kind));
	g_ptr_array_add(argv, note->title);

	/* Written by a model, or by whoever wrote to it: not an option. */
	if (self->include_content && note->content != NULL)
	{
		content = note->content[0] == '-' ? g_strconcat(" ", note->content, NULL) : g_strdup(note->content);
		g_ptr_array_add(argv, content);
	}

	g_ptr_array_add(argv, NULL);
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_subprocess_launcher_setenv(launcher, "AI_NOTIFY_KIND", ai_notify_kind_to_string(note->kind), TRUE);
	g_subprocess_launcher_setenv(launcher, "AI_NOTIFY_TITLE", note->title, TRUE);
	g_subprocess_launcher_setenv(launcher, "AI_NOTIFY_KEY", note->key, TRUE);

	if (self->include_content && note->content != NULL)
		g_subprocess_launcher_setenv(launcher, "AI_NOTIFY_CONTENT", note->content, TRUE);

	/* The child is reaped by GLib; how it ended is its own business. */
	child = g_subprocess_launcher_spawnv(launcher, (const gchar *const *)argv->pdata, &error);

	if (child == NULL)
		g_message("notifier: cannot run %s: %s", self->command[0], error->message);
}

/* ----------------------------------------------------------------
 * Deciding
 * ---------------------------------------------------------------- */

/* Takes @note. */
static void
show(AiNotifier *self, Note *note)
{
	show_in_terminal(self, note);
	run_command(self, note);

	if (!self->desktop)
	{
		note_free(note);
		return;
	}

	if (self->connection != NULL)
	{
		show_on_desktop(self, note);
		note_free(note);
		return;
	}

	g_queue_push_tail(&self->waiting, note);

	if (!self->connecting)
	{
		self->connecting = TRUE;
		g_bus_get(G_BUS_TYPE_SESSION, self->cancellable, on_connected, g_object_ref(self));
	}
}

static gboolean
on_burst_over(gpointer user_data)
{
	g_autoptr(AiNotifier) self = g_object_ref(user_data);

	g_clear_pointer(&self->source, g_source_unref);
	ai_notifier_flush(self, g_get_real_time());
	return G_SOURCE_REMOVE;
}

/**
 * ai_notifier_flush:
 * @self: a notifier
 * @now_us: real time in microseconds
 *
 * Shows what a burst held back, as one notification. The timer calls it
 * when the burst is over.
 */
void
ai_notifier_flush(AiNotifier *self, gint64 now_us)
{
	guint             counts[N_KINDS] = { 0 };
	g_autoptr(GString) title = NULL;
	g_autoptr(GString) content = NULL;
	Note             *all;
	guint             n;
	guint             i;
	GList            *l;

	g_return_if_fail(AI_IS_NOTIFIER(self));
	drop_source(self);
	n = g_queue_get_length(&self->held);

	if (n == 0)
		return;

	/* What follows soon after this is part of the same burst. */
	self->burst_us = now_us;

	if (n == 1)
	{
		show(self, g_queue_pop_head(&self->held));
		return;
	}

	title = g_string_new(NULL);
	content = g_string_new(NULL);
	all = g_new0(Note, 1);
	all->kind = AI_NOTIFY_KIND_PULL_REQUEST;

	for (l = self->held.head; l != NULL; l = l->next)
	{
		Note *note = l->data;

		counts[note->kind]++;
		all->kind = MIN(all->kind, note->kind);
		g_string_append_printf(content, "%s%s", content->len > 0 ? "\n" : "", note->title);
	}

	for (i = 0; i < N_KINDS; i++)
	{
		if (counts[i] == 0)
			continue;

		if (title->len > 0)
			g_string_append(title, ", ");

		if (counts[i] == 1)
			g_string_append_printf(title, "1 %s", ai_notify_kind_to_string((AiNotifyKind)i));
		else
		{
			g_auto(GStrv) parts = g_strsplit(WORDS[i].many, "%u", 2);

			g_string_append_printf(title, "%s%u%s", parts[0], counts[i], parts[1]);
		}
	}

	all->key = g_strdup("");
	all->title = g_string_free(g_steal_pointer(&title), FALSE);
	all->content = g_string_free(g_steal_pointer(&content), FALSE);
	g_queue_clear_full(&self->held, (GDestroyNotify)note_free);
	show(self, all);
}

/**
 * ai_notifier_notify:
 * @self: a notifier
 * @kind: why
 * @key: what it is about -- a session's or thread's id. A later
 *   notification with the same key replaces this one
 * @title: what it is called
 * @content: (nullable): what was said; shown only when :include-content
 * @now_us: real time in microseconds
 *
 * Tells the person, now or together with the rest of a burst.
 *
 * Returns: %FALSE when nothing will be shown: the kind is off, or they
 *   are looking at it
 */
gboolean
ai_notifier_notify(
	AiNotifier   *self,
	AiNotifyKind  kind,
	const gchar  *key,
	const gchar  *title,
	const gchar  *content,
	gint64        now_us
){
	g_autofree gchar *name = NULL;
	gint64            window;
	Note             *note;
	GList            *l;

	g_return_val_if_fail(AI_IS_NOTIFIER(self), FALSE);
	g_return_val_if_fail((guint)kind < N_KINDS, FALSE);
	g_return_val_if_fail(key != NULL, FALSE);

	if (!self->enabled[kind] || g_strcmp0(key, self->focused_key) == 0)
		return FALSE;

	name = ai_automation_clean_line(title, 120);
	note = g_new0(Note, 1);
	note->kind = kind;
	note->key = g_strdup(key);
	note->title = g_strdup_printf("%s%s%s", WORDS[kind].one, name[0] != '\0' ? ": " : "", name);

	if (content != NULL)
	{
		g_autofree gchar *valid = g_utf8_make_valid(content, -1);

		note->content = g_utf8_strlen(valid, -1) > 500 ? g_utf8_substring(valid, 0, 500) : g_strdup(valid);
	}

	window = (gint64)self->coalesce_ms * 1000;

	if (now_us - window >= self->burst_us && g_queue_is_empty(&self->held))
	{
		self->burst_us = now_us;
		show(self, note);
		return TRUE;
	}

	/* The newest word about something is the one worth showing. */
	for (l = self->held.head; l != NULL; l = l->next)
	{
		if (g_str_equal(((Note *)l->data)->key, key))
		{
			note_free(l->data);
			g_queue_delete_link(&self->held, l);
			break;
		}
	}

	g_queue_push_tail(&self->held, note);

	if (self->source == NULL)
	{
		self->source = g_timeout_source_new(self->coalesce_ms);
		g_source_set_callback(self->source, on_burst_over, self, NULL);
		g_source_attach(self->source, g_main_context_get_thread_default());
	}

	return TRUE;
}

/**
 * ai_notifier_withdraw:
 * @self: a notifier
 * @key: what it was about
 *
 * Takes a notification back, because it has been dealt with somewhere
 * else. Nothing happens when there is none.
 */
void
ai_notifier_withdraw(AiNotifier *self, const gchar *key)
{
	guint32  id;
	GList   *l;
	GList   *next;
	GQueue  *queues[2];
	guint    i;

	g_return_if_fail(AI_IS_NOTIFIER(self));
	g_return_if_fail(key != NULL);

	queues[0] = &self->held;
	queues[1] = &self->waiting;

	for (i = 0; i < G_N_ELEMENTS(queues); i++)
	{
		for (l = queues[i]->head; l != NULL; l = next)
		{
			next = l->next;

			if (g_str_equal(((Note *)l->data)->key, key))
			{
				note_free(l->data);
				g_queue_delete_link(queues[i], l);
			}
		}
	}

	id = GPOINTER_TO_UINT(g_hash_table_lookup(self->ids, key));

	if (id == 0 || self->connection == NULL)
		return;

	g_hash_table_remove(self->ids, key);
	g_dbus_connection_call(self->connection, SERVICE, PATH, SERVICE, "CloseNotification",
		g_variant_new("(u)", id), NULL, G_DBUS_CALL_FLAGS_NONE, 10000, NULL, NULL, NULL);
}
