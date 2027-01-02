/*
 * ai-trace-replay.h - Playing a recording back through the real provider
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Shared by `ai trace replay` and tests/test-replay.c, so what a person
 * sees on the command line is what the golden files were made from.
 *
 * The provider class is the real one, and so is everything below it: a
 * CLI provider spawns a child and talks to it over pipes, an HTTP
 * provider talks to a loopback server over a socket.  Only the peer is
 * not.  For a CLI the peer is this same program, started again with
 * `trace --wire-player DIR`: it reads what the recording says was
 * written to it, compares, and writes what the recording says came back.
 *
 * Nothing here touches the network, and a CLI under replay gets an
 * environment of its own with a temporary HOME.
 */

#pragma once

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include "ai-glib.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-property-util.h"

/* A replay that takes longer than this has a provider waiting for ever. */
#define REPLAY_DEADLINE_MS (20000)

/* The word that turns this program into the recorded CLI. */
#define REPLAY_PLAYER_FLAG "--wire-player"

/* ------------------------------------------------------------------ */
/* Comparing what was sent with what the recording says                */
/* ------------------------------------------------------------------ */

static gboolean
replay_is_uuid(const gchar *text)
{
	guint i;

	if (strlen(text) != 36)
		return FALSE;
	for (i = 0; i < 36; i++)
		if (i == 8 || i == 13 || i == 18 || i == 23
		    ? text[i] != '-' : !g_ascii_isxdigit(text[i]))
			return FALSE;

	return TRUE;
}

/*
 * Whether two documents say the same thing.  A string "*" in the
 * recording stands for anything; one UUID is as good as another, and the
 * directory and the versions are the machine's, not the protocol's.
 */
static gboolean
replay_json_matches(JsonNode *expected, JsonNode *actual)
{
	if (JSON_NODE_HOLDS_VALUE(expected) &&
	    json_node_get_value_type(expected) == G_TYPE_STRING)
	{
		const gchar *want = json_node_get_string(expected);
		const gchar *got;

		if (g_str_equal(want, "*"))
			return TRUE;
		if (!JSON_NODE_HOLDS_VALUE(actual) ||
		    json_node_get_value_type(actual) != G_TYPE_STRING)
			return FALSE;
		got = json_node_get_string(actual);
		return g_str_equal(want, got) ||
		       (replay_is_uuid(want) && replay_is_uuid(got));
	}
	if (JSON_NODE_HOLDS_OBJECT(expected))
	{
		JsonObject *want = json_node_get_object(expected);
		JsonObject *got;
		g_autoptr(GList) names = json_object_get_members(want);
		GList *l;

		if (!JSON_NODE_HOLDS_OBJECT(actual))
			return FALSE;
		got = json_node_get_object(actual);
		if (json_object_get_size(want) != json_object_get_size(got))
			return FALSE;
		for (l = names; l != NULL; l = l->next)
		{
			if (!json_object_has_member(got, l->data))
				return FALSE;
			if (g_str_equal(l->data, "version") || g_str_equal(l->data, "cwd"))
				continue;
			if (!replay_json_matches(json_object_get_member(want, l->data),
			                         json_object_get_member(got, l->data)))
				return FALSE;
		}
		return TRUE;
	}
	if (JSON_NODE_HOLDS_ARRAY(expected))
	{
		JsonArray *want = json_node_get_array(expected);
		JsonArray *got;
		guint i;

		if (!JSON_NODE_HOLDS_ARRAY(actual))
			return FALSE;
		got = json_node_get_array(actual);
		if (json_array_get_length(want) != json_array_get_length(got))
			return FALSE;
		for (i = 0; i < json_array_get_length(want); i++)
			if (!replay_json_matches(json_array_get_element(want, i),
			                         json_array_get_element(got, i)))
				return FALSE;
		return TRUE;
	}

	return json_node_equal(expected, actual);
}

/* @expected is a recorded line, so @actual is redacted to compare. */
static gboolean
replay_line_matches(const gchar *expected, const gchar *actual)
{
	g_autofree gchar *clean = ai_wire_log_redact(actual, NULL);
	g_autoptr(JsonParser) want = json_parser_new();
	g_autoptr(JsonParser) got = json_parser_new();

	if (g_str_equal(expected, "*") || g_str_equal(expected, actual) ||
	    g_str_equal(expected, clean))
		return TRUE;

	return (expected[0] == '{' || expected[0] == '[') &&
	       json_parser_load_from_data(want, expected, -1, NULL) &&
	       json_parser_load_from_data(got, clean, -1, NULL) &&
	       json_parser_get_root(want) != NULL && json_parser_get_root(got) != NULL &&
	       replay_json_matches(json_parser_get_root(want), json_parser_get_root(got));
}

/* ------------------------------------------------------------------ */
/* The peer: a CLI                                                     */
/* ------------------------------------------------------------------ */

static void
replay_append(const gchar *dir, const gchar *name, guint number, const gchar *text)
{
	g_autofree gchar *file = g_strdup_printf("%s.%u", name, number);
	g_autofree gchar *path = g_build_filename(dir, file, NULL);
	FILE *out = fopen(path, "ae");

	if (out == NULL)
		return;
	fputs(text, out);
	fputc('\n', out);
	fclose(out);
}

static void
replay_differs(const gchar *dir, guint number, const gchar *what, const gchar *got)
{
	g_autofree gchar *line = g_strdup_printf("process %u: %s%s%s", number, what,
	                                         got != NULL ? ": " : "",
	                                         got != NULL ? got : "");

	replay_append(dir, "differs", 0, line);
}

/*
 * The body of `PROGRAM trace --wire-player DIR [the CLI's own argv]`.
 * Plays the next process of DIR/recording.jsonl.
 */
static gint
replay_player_main(gint argc, gchar **argv)
{
	g_autoptr(AiWireRecording) recording = NULL;
	g_autofree gchar *path = NULL;
	const gchar *dir;
	gchar *line = NULL;
	size_t room = 0;
	guint number;
	guint i;
	gboolean checked = FALSE;
	gint status = 0;
	gint ending = 0;

	if (argc < 2)
		return 2;
	dir = argv[1];
	path = g_build_filename(dir, "recording.jsonl", NULL);
	recording = ai_wire_recording_new_from_file(path, NULL);
	if (recording == NULL)
		return 2;

	/* Which process this is: the first number nobody has taken. */
	for (number = 1; ; number++)
	{
		g_autofree gchar *name = g_strdup_printf("taken.%u", number);
		g_autofree gchar *taken = g_build_filename(dir, name, NULL);
		gint fd = open(taken, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);

		if (fd >= 0)
		{
			close(fd);
			break;
		}
		if (errno != EEXIST)
			return 2;
	}
	for (i = 2; i < (guint)argc; i++)
		replay_append(dir, "argv", number, argv[i]);

	if (number > ai_wire_recording_get_n_exchanges(recording))
	{
		replay_differs(dir, number, "started, but not in the recording", NULL);
		fprintf(stderr, "wire player: the recording has no process %u\n", number);
		return 97;
	}

	for (i = 0; i < ai_wire_recording_get_n_records(recording); i++)
	{
		AiWireKind kind;
		guint exchange;
		const gchar *text;
		ssize_t got;

		ai_wire_recording_get_record(recording, i, &kind, &exchange, NULL, &text);
		if (exchange != number)
			continue;

		switch (kind)
		{
		case AI_WIRE_STDIN:
			checked = TRUE;
			got = getline(&line, &room, stdin);
			if (got < 0)
			{
				replay_differs(dir, number, "stdin closed before", text);
				return 97;
			}
			if (got > 0 && line[got - 1] == '\n')
				line[got - 1] = '\0';
			replay_append(dir, "sent", number, line);
			if (text == NULL || !replay_line_matches(text, line))
				replay_differs(dir, number, "stdin was not as recorded", line);
			break;

		case AI_WIRE_STDIN_EOF:
			while ((got = getline(&line, &room, stdin)) >= 0)
			{
				if (got > 0 && line[got - 1] == '\n')
					line[got - 1] = '\0';
				replay_append(dir, "sent", number, line);
				/* Without one recorded line there is nothing to hold it to. */
				if (checked)
					replay_differs(dir, number, "stdin went on with", line);
			}
			replay_append(dir, "sent", number, "(closed)");
			break;

		case AI_WIRE_STDOUT:
		case AI_WIRE_STDERR:
		{
			FILE *out = kind == AI_WIRE_STDOUT ? stdout : stderr;

			if (text != NULL)
				fputs(text, out);
			if (ai_wire_recording_get_record_number(recording, i, "partial", 0) == 0)
				fputc('\n', out);
			fflush(out);
			break;
		}

		case AI_WIRE_EXIT:
			status = (gint)ai_wire_recording_get_record_number(recording, i,
			                                                   "status", 0);
			ending = (gint)ai_wire_recording_get_record_number(recording, i,
			                                                   "signal", 0);
			break;

		default:
			break;
		}
	}
	free(line);

	if (ending > 0)
	{
		fflush(NULL);
		signal(ending, SIG_DFL);
		kill(getpid(), ending);
	}

	return status;
}

/* ------------------------------------------------------------------ */
/* The peer: an HTTP server                                            */
/* ------------------------------------------------------------------ */

/* On a thread of its own: a synchronous request blocks the caller's. */
typedef struct
{
	SoupServer      *server;
	GMainContext    *context;
	GMainLoop       *loop;
	GThread         *thread;
	AiWireRecording *recording;
	GMutex           lock;
	GCond            ready;
	gchar           *base_url;
	guint            served;
	GString         *sent;       /* what came, a request per line */
	GString         *differs;
} ReplayServer;

static void
replay_serve(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	ReplayServer *self = user_data;
	SoupMessageBody *asked = soup_server_message_get_request_body(message);
	SoupMessageBody *answer = soup_server_message_get_response_body(message);
	g_autofree gchar *body = g_strndup(asked->data != NULL ? asked->data : "",
	                                   asked->length);
	gboolean answered = FALSE;
	guint number;
	guint i;

	(void)server;
	(void)query;

	g_mutex_lock(&self->lock);
	number = ++self->served;
	g_string_append_printf(self->sent, "%s %s %s\n",
	                       soup_server_message_get_method(message), path, body);

	for (i = 0; i < ai_wire_recording_get_n_records(self->recording); i++)
	{
		AiWireKind kind;
		guint exchange;
		const gchar *text;

		ai_wire_recording_get_record(self->recording, i, &kind, &exchange, NULL, &text);
		if (exchange != number)
			continue;

		if (kind == AI_WIRE_REQUEST)
		{
			const gchar *want =
				ai_wire_recording_get_record_field(self->recording, i, "path");

			if (want != NULL && !g_str_equal(want, "*") &&
			    !g_str_has_suffix(path, want) &&
			    !g_str_has_suffix(want, path))
				g_string_append_printf(self->differs,
				                       "request %u: went to %s, not %s\n",
				                       number, path, want);
			if (text != NULL && !replay_line_matches(text, body))
				g_string_append_printf(self->differs,
				                       "request %u: body was not as recorded: %s\n",
				                       number, body);
		}
		else if (kind == AI_WIRE_RESPONSE)
		{
			const gchar *type =
				ai_wire_recording_get_record_field(self->recording, i, "content_type");

			answered = TRUE;
			soup_server_message_set_status(message,
				(guint)ai_wire_recording_get_record_number(self->recording, i,
				                                           "status", 200), NULL);
			soup_message_headers_set_encoding(
				soup_server_message_get_response_headers(message),
				SOUP_ENCODING_CHUNKED);
			soup_message_headers_replace(
				soup_server_message_get_response_headers(message),
				"Content-Type", type != NULL ? type : "text/event-stream");
		}
		else if (kind == AI_WIRE_BODY)
		{
			/* A chunk per line, so the reader meets the boundaries too. */
			g_autofree gchar *line = g_strconcat(text != NULL ? text : "",
				ai_wire_recording_get_record_number(self->recording, i, "partial", 0)
				? "" : "\n", NULL);

			if (line[0] != '\0')
				soup_message_body_append(answer, SOUP_MEMORY_COPY, line, strlen(line));
		}
	}
	if (!answered)
	{
		g_string_append_printf(self->differs,
		                       "request %u: not in the recording\n", number);
		soup_server_message_set_status(message, 500, NULL);
	}
	soup_message_body_complete(answer);
	g_mutex_unlock(&self->lock);
}

/* Connections close in steps, some of them on workers. What is under way when
 * a server stops would otherwise never end, and be reported as a leak. */
static inline void
replay_server_drain(GMainContext *context)
{
	guint quiet = 0;

	g_main_context_push_thread_default(context);
	while (quiet < 5)
	{
		if (g_main_context_iteration(context, FALSE))
			quiet = 0;
		else
		{
			quiet++;
			g_usleep(1000);
		}
	}
	g_main_context_pop_thread_default(context);
}

static gpointer
replay_server_thread(gpointer data)
{
	ReplayServer *self = data;
	GSList *uris;

	g_main_context_push_thread_default(self->context);
	self->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(self->server, NULL, replay_serve, self, NULL);
	soup_server_listen_local(self->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL);
	uris = soup_server_get_uris(self->server);

	g_mutex_lock(&self->lock);
	self->base_url = uris != NULL
		? g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data))
		: g_strdup("http://127.0.0.1:1");
	g_cond_signal(&self->ready);
	g_mutex_unlock(&self->lock);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	g_main_loop_run(self->loop);
	soup_server_disconnect(self->server);
	replay_server_drain(self->context);
	g_clear_object(&self->server);
	g_main_context_pop_thread_default(self->context);

	return NULL;
}

static ReplayServer *
replay_server_new(AiWireRecording *recording)
{
	ReplayServer *self = g_new0(ReplayServer, 1);

	g_mutex_init(&self->lock);
	g_cond_init(&self->ready);
	self->recording = g_object_ref(recording);
	self->sent = g_string_new(NULL);
	self->differs = g_string_new(NULL);
	self->context = g_main_context_new();
	self->loop = g_main_loop_new(self->context, FALSE);
	self->thread = g_thread_new("ai-trace-replay", replay_server_thread, self);
	g_mutex_lock(&self->lock);
	while (self->base_url == NULL)
		g_cond_wait(&self->ready, &self->lock);
	g_mutex_unlock(&self->lock);

	return self;
}

static void
replay_server_free(ReplayServer *self)
{
	g_main_loop_quit(self->loop);
	g_thread_join(self->thread);
	g_main_loop_unref(self->loop);
	g_main_context_unref(self->context);
	g_object_unref(self->recording);
	g_string_free(self->sent, TRUE);
	g_string_free(self->differs, TRUE);
	g_free(self->base_url);
	g_cond_clear(&self->ready);
	g_mutex_clear(&self->lock);
	g_free(self);
}

/* ------------------------------------------------------------------ */
/* One run                                                             */
/* ------------------------------------------------------------------ */

typedef struct
{
	gchar        *root;       /* a temporary directory, removed at the end */
	gchar        *work;       /* the CLI's working directory */
	ReplayServer *server;     /* NULL for a CLI */
	GObject      *client;
} ReplayPeer;

typedef struct
{
	GString      *out;
	GMainLoop    *loop;
	GCancellable *cancellable;
	AiResponse   *response;
	GError       *error;
	gboolean      late;
} ReplayTurn;

static void
replay_remove_tree(const gchar *path)
{
	GStatBuf info;

	if (g_lstat(path, &info) != 0)
		return;
	if (S_ISDIR(info.st_mode))
	{
		g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
		const gchar *name;

		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *child = g_build_filename(path, name, NULL);

			replay_remove_tree(child);
		}
		g_rmdir(path);
	}
	else
		g_unlink(path);
}

static void
replay_peer_free(ReplayPeer *peer)
{
	g_clear_object(&peer->client);
	g_clear_pointer(&peer->server, replay_server_free);
	if (peer->root != NULL)
		replay_remove_tree(peer->root);
	g_free(peer->root);
	g_free(peer->work);
	g_free(peer);
}

/* A script that is the recorded CLI, and the directory it plays from. */
static gchar *
replay_install_player(ReplayPeer *peer, const gchar *recording, GError **error)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", error);
	g_autofree gchar *copy = g_build_filename(peer->root, "recording.jsonl", NULL);
	g_autofree gchar *quoted_self = NULL;
	g_autofree gchar *quoted_root = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *data = NULL;
	gchar *path;
	gsize length = 0;

	if (self == NULL || !g_file_get_contents(recording, &data, &length, error) ||
	    !g_file_set_contents(copy, data, (gssize)length, error))
		return NULL;

	quoted_self = g_shell_quote(self);
	quoted_root = g_shell_quote(peer->root);
	script = g_strdup_printf("#!/bin/sh\nexec %s trace " REPLAY_PLAYER_FLAG
	                         " %s \"$@\"\n", quoted_self, quoted_root);
	path = g_build_filename(peer->root, "recorded-cli", NULL);
	if (!g_file_set_contents_full(path, script, -1, G_FILE_SET_CONTENTS_NONE, 0700,
	                              error))
	{
		g_free(path);
		return NULL;
	}

	return path;
}

/* The recorded provider, set up as recorded and pointed at the peer. */
static ReplayPeer *
replay_peer_new(AiWireRecording *recording, const gchar *path, GError **error)
{
	/* What names something of the machine the recording was made on. */
	static const gchar *const skip[] = {
		"executable-path=", "working-directory=", "command=", "config-dir=",
		"mcp-config=", "session-persistence=", NULL
	};
	ReplayPeer *peer = g_new0(ReplayPeer, 1);
	g_autoptr(AiConfig) config = ai_config_new();
	const gchar *provider = ai_wire_recording_get_provider(recording);
	AiProviderType type = ai_provider_type_from_string(provider);
	GList *settings = NULL;
	GList *l;
	gboolean ok = TRUE;

	peer->root = g_dir_make_tmp("ai-replay-XXXXXX", error);
	if (peer->root == NULL)
	{
		replay_peer_free(peer);
		return NULL;
	}
	peer->work = g_build_filename(peer->root, "work", NULL);
	g_mkdir(peer->work, 0700);

	ai_config_set_api_key(config, type, "replay-not-a-key");
	peer->client = ai_provider_factory_new_from_string(provider, config, error);
	if (peer->client == NULL)
	{
		replay_peer_free(peer);
		return NULL;
	}

	settings = ai_wire_recording_dup_settings(recording);
	for (l = settings; l != NULL && ok; l = l->next)
	{
		guint i;

		for (i = 0; skip[i] != NULL; i++)
			if (g_str_has_prefix(l->data, skip[i]))
				break;
		if (skip[i] == NULL)
			ok = ai_property_set_from_assignment(peer->client, l->data, error);
	}
	g_list_free_full(settings, g_free);

	if (ok && AI_IS_CLI_CLIENT(peer->client))
	{
		AiCliClient *cli = AI_CLI_CLIENT(peer->client);
		g_autofree gchar *player = replay_install_player(peer, path, error);
		g_autofree gchar *home = g_strconcat("HOME=", peer->root, NULL);
		const gchar *environ_[] = {
			home, "PATH=/usr/bin:/bin", "LC_ALL=C.UTF-8", NULL
		};

		ok = player != NULL;
		if (ok)
		{
			if (AI_IS_ACP_CLIENT(cli))
				ai_acp_client_set_argv(AI_ACP_CLIENT(cli),
				                       (const gchar *[]){ player, NULL });
			else
				ai_cli_client_set_executable_path(cli, player);
			ok = ai_cli_client_set_base_environ(cli, environ_, error);
			ai_cli_client_set_working_directory(cli, peer->work);
			ai_cli_client_set_process_timeout_ms(cli, REPLAY_DEADLINE_MS / 2);
		}
	}
	else if (ok)
	{
		peer->server = replay_server_new(recording);
		ai_config_set_base_url(config, type, peer->server->base_url);
	}

	if (!ok)
	{
		replay_peer_free(peer);
		return NULL;
	}

	return peer;
}

/*
 * @text as it goes into a golden file: nothing of this machine, this run
 * or this version.
 */
static gchar *
replay_normalise(ReplayPeer *peer, const gchar *text)
{
	static const struct { const gchar *pattern; const gchar *with; } rules[] = {
		{ "[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}", "<uuid>" },
		{ "(\"version\":\")[0-9.]+\"", "\\1<version>\"" },
		/* A number that counts for as long as the process lives. */
		{ "\\bcall_ollama_[0-9]+", "call_ollama_<n>" },
		/* A spilled prompt: a new name every time. */
		{ "[^\\s\"]*/ai-glib-[\\w.-]+", "<file>" }
	};
	g_autoptr(GString) out = g_string_new(text);
	g_autofree gchar *clean = NULL;
	guint i;

	g_string_replace(out, peer->work, "/work", 0);
	g_string_replace(out, peer->root, "/replay", 0);
	clean = ai_wire_log_redact(out->str, NULL);
	for (i = 0; i < G_N_ELEMENTS(rules); i++)
	{
		g_autoptr(GRegex) regex = g_regex_new(rules[i].pattern, 0, 0, NULL);
		gchar *next = g_regex_replace(regex, clean, -1, 0, rules[i].with, 0, NULL);

		g_free(clean);
		clean = next;
	}

	return (gchar *)g_steal_pointer(&clean);
}

/* @text on one line, in quotes. */
static void
replay_append_quoted(GString *out, const gchar *text)
{
	const gchar *p;

	g_string_append_c(out, '"');
	for (p = text != NULL ? text : ""; *p != '\0'; p++)
	{
		if (*p == '\n')
			g_string_append(out, "\\n");
		else if (*p == '\r')
			g_string_append(out, "\\r");
		else if (*p == '"' || *p == '\\')
			g_string_append_printf(out, "\\%c", *p);
		else
			g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
}

static gchar *
replay_tool_input(AiToolUse *tool)
{
	JsonNode *input = tool != NULL ? ai_tool_use_get_input(tool) : NULL;

	return input != NULL ? json_to_string(input, FALSE) : g_strdup("-");
}

static void
on_replay_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	ReplayTurn *turn = user_data;
	GString *out = turn->out;
	AiEventKind kind = ai_event_get_kind(event);
	AiToolUse *tool = ai_event_get_tool_use(event);
	AiToolResult *result = ai_event_get_tool_result(event);
	AiUsage *usage = ai_event_get_usage(event);
	const GError *error = ai_event_get_error(event);

	(void)source;

	g_string_append(out, ai_event_kind_to_string(kind));
	if (kind == AI_EVENT_TOOL_STARTED || kind == AI_EVENT_TOOL_FINISHED ||
	    kind == AI_EVENT_TOOL_INPUT_DELTA)
		g_string_append_printf(out, " id=%s",
			ai_event_get_tool_use_id(event) != NULL
			? ai_event_get_tool_use_id(event) : "-");
	if (kind == AI_EVENT_TOOL_STARTED && tool != NULL)
	{
		g_autofree gchar *input = replay_tool_input(tool);

		g_string_append_printf(out, " name=%s input=%s",
		                       ai_tool_use_get_name(tool), input);
	}
	if (result != NULL)
	{
		g_string_append_printf(out, " error=%s ",
			ai_tool_result_get_is_error(result) ? "yes" : "no");
		replay_append_quoted(out, ai_tool_result_get_content(result));
	}
	if (ai_event_get_text(event) != NULL)
	{
		g_string_append_c(out, ' ');
		replay_append_quoted(out, ai_event_get_text(event));
	}
	if (usage != NULL)
		g_string_append_printf(out, " in=%d out=%d cost=%" G_GINT64_FORMAT,
			ai_usage_get_input_tokens(usage), ai_usage_get_output_tokens(usage),
			ai_event_get_cost_micros(event));
	if (error != NULL)
		g_string_append_printf(out, " %s:%d", g_quark_to_string(error->domain),
		                       error->code);
	g_string_append_c(out, '\n');
}

static void
on_replay_streamed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ReplayTurn *turn = user_data;

	turn->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result,
	                                                  &turn->error);
	g_main_loop_quit(turn->loop);
}

static void
on_replay_chatted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ReplayTurn *turn = user_data;

	turn->response = ai_provider_chat_finish(AI_PROVIDER(source), result, &turn->error);
	g_main_loop_quit(turn->loop);
}

static void
on_replay_said(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ReplayTurn *turn = user_data;

	ai_conversation_send_finish(AI_CONVERSATION(source), result, &turn->error);
	g_main_loop_quit(turn->loop);
}

static gboolean
on_replay_late(gpointer user_data)
{
	ReplayTurn *turn = user_data;

	turn->late = TRUE;
	g_cancellable_cancel(turn->cancellable);

	return G_SOURCE_CONTINUE;
}

/* Runs the loop until the turn is answered, or is cancelled as late. */
static void
replay_wait(ReplayTurn *turn)
{
	GSource *deadline = g_timeout_source_new(REPLAY_DEADLINE_MS);

	g_source_set_callback(deadline, on_replay_late, turn, NULL);
	g_source_attach(deadline, g_main_context_get_thread_default());
	g_main_loop_run(turn->loop);
	g_source_destroy(deadline);
	g_source_unref(deadline);
}

static void
replay_append_error(GString *out, const GError *error)
{
	g_string_append_printf(out, "%s:%d ", g_quark_to_string(error->domain), error->code);
	replay_append_quoted(out, error->message);
	g_string_append_c(out, '\n');
}

static void
replay_append_response(GString *out, ReplayTurn *turn)
{
	g_autofree gchar *text = NULL;
	g_autoptr(GList) tools = NULL;
	AiUsage *usage;
	GEnumClass *reasons;
	GEnumValue *reason;
	GList *l;

	if (turn->late)
		g_string_append(out, "no answer in time\n");
	if (turn->error != NULL)
	{
		g_string_append(out, "error ");
		replay_append_error(out, turn->error);
		return;
	}
	if (turn->response == NULL)
	{
		g_string_append(out, "nothing\n");
		return;
	}

	reasons = g_type_class_ref(AI_TYPE_STOP_REASON);
	reason = g_enum_get_value(reasons, ai_response_get_stop_reason(turn->response));
	g_string_append_printf(out, "stop %s\n", reason != NULL ? reason->value_nick : "?");
	g_type_class_unref(reasons);

	g_string_append(out, "model ");
	replay_append_quoted(out, ai_response_get_model(turn->response));
	g_string_append(out, "\nid ");
	replay_append_quoted(out, ai_response_get_id(turn->response));
	g_string_append_c(out, '\n');

	usage = ai_response_get_usage(turn->response);
	if (usage != NULL)
		g_string_append_printf(out, "usage in=%d out=%d\n",
			ai_usage_get_input_tokens(usage), ai_usage_get_output_tokens(usage));
	g_string_append_printf(out, "cost turn=%" G_GINT64_FORMAT " session=%" G_GINT64_FORMAT "\n",
		ai_response_get_cost_micros(turn->response),
		ai_response_get_session_cost_micros(turn->response));

	for (l = ai_response_get_content_blocks(turn->response); l != NULL; l = l->next)
		g_string_append_printf(out, "block %s\n", G_OBJECT_TYPE_NAME(l->data));
	tools = ai_response_get_tool_uses(turn->response);
	for (l = tools; l != NULL; l = l->next)
	{
		g_autofree gchar *input = replay_tool_input(l->data);

		g_string_append_printf(out, "tool %s %s %s\n", ai_tool_use_get_id(l->data),
		                       ai_tool_use_get_name(l->data), input);
	}
	text = ai_response_get_text(turn->response);
	g_string_append(out, "text ");
	replay_append_quoted(out, text);
	g_string_append_c(out, '\n');
}

/* What the peer was sent and where that differed from the recording. */
static void
replay_append_sent(GString *out, ReplayPeer *peer, guint *n_differs)
{
	g_autoptr(GString) raw = g_string_new("\n## sent\n");
	g_autoptr(GString) differs = g_string_new(NULL);
	g_autofree gchar *clean = NULL;
	guint i;

	if (peer->server != NULL)
	{
		g_mutex_lock(&peer->server->lock);
		g_string_append(raw, peer->server->sent->str);
		g_string_append(differs, peer->server->differs->str);
		g_mutex_unlock(&peer->server->lock);
	}
	else
	{
		g_autofree gchar *path = g_build_filename(peer->root, "differs.0", NULL);
		g_autofree gchar *said = NULL;

		for (i = 1; ; i++)
		{
			static const gchar *const names[] = { "argv", "sent" };
			g_autofree gchar *taken_name = g_strdup_printf("taken.%u", i);
			g_autofree gchar *taken = g_build_filename(peer->root, taken_name, NULL);
			guint j;

			if (!g_file_test(taken, G_FILE_TEST_EXISTS))
				break;
			for (j = 0; j < G_N_ELEMENTS(names); j++)
			{
				g_autofree gchar *name = g_strdup_printf("%s.%u", names[j], i);
				g_autofree gchar *file = g_build_filename(peer->root, name, NULL);
				g_autofree gchar *data = NULL;

				g_string_append_printf(raw, "%s %u\n", j == 0 ? "$" : ">", i);
				if (g_file_get_contents(file, &data, NULL, NULL))
				{
					g_auto(GStrv) lines = g_strsplit(data, "\n", -1);
					guint k;

					for (k = 0; lines[k] != NULL; k++)
						if (lines[k][0] != '\0')
							g_string_append_printf(raw, "  %s\n", lines[k]);
				}
			}
		}
		if (g_file_get_contents(path, &said, NULL, NULL))
			g_string_append(differs, said);
	}

	if (differs->len > 0)
	{
		g_auto(GStrv) lines = g_strsplit(g_strchomp(differs->str), "\n", -1);

		*n_differs += g_strv_length(lines);
		g_string_append_printf(raw, "\n## differs from the recording\n%s\n",
		                       differs->str);
	}
	clean = replay_normalise(peer, raw->str);
	g_string_append(out, clean);
}

static void
replay_turn_clear(ReplayTurn *turn)
{
	g_clear_object(&turn->response);
	g_clear_error(&turn->error);
	g_clear_object(&turn->cancellable);
	g_clear_pointer(&turn->loop, g_main_loop_unref);
}

/* The next turn the recording names, from @index on; FALSE: no more. */
static gboolean
replay_next_turn(
	AiWireRecording *recording,
	guint           *index,
	const gchar    **prompt,
	const gchar    **system,
	gboolean        *stream
){
	for (; *index < ai_wire_recording_get_n_records(recording); (*index)++)
	{
		AiWireKind kind;

		ai_wire_recording_get_record(recording, *index, &kind, NULL, NULL, prompt);
		if (kind != AI_WIRE_TURN)
			continue;
		*system = ai_wire_recording_get_record_field(recording, *index, "system");
		*stream = ai_wire_recording_get_record_number(recording, *index, "stream", 1) != 0;
		(*index)++;
		return TRUE;
	}

	return FALSE;
}

/*
 * Plays @path through its provider twice: once directly, for the events
 * and the response, and once through an AiConversation, for the
 * transcript.  Returns the whole as text.
 *
 * @n_differs counts where what was sent was not what was recorded.  A
 * recording without a turn record does not say what was asked, so the
 * prompt is made up and a difference there means nothing.
 *
 * @record_to (nullable) records the first of the two again, which is how
 * the tests show that what is recorded is what is replayed.
 */
static gchar *
replay_run(
	const gchar  *path,
	const gchar  *record_to,
	guint        *n_differs,
	GError      **error
){
	g_autoptr(AiWireLog) log = NULL;
	g_autoptr(AiWireRecording) recording = NULL;
	g_autoptr(AiConversation) conversation = NULL;
	g_autofree gchar *transcript = NULL;
	g_autofree gchar *clean = NULL;
	ReplayPeer *peer;
	GString *out;
	GList *messages = NULL;
	const gchar *prompt = NULL;
	const gchar *system = NULL;
	gboolean stream = TRUE;
	gboolean known;
	guint index = 0;
	guint number = 0;

	*n_differs = 0;
	recording = ai_wire_recording_new_from_file(path, error);
	if (recording == NULL)
		return NULL;
	peer = replay_peer_new(recording, path, error);
	if (peer == NULL)
		return NULL;

	/* A session the CLI keeps is told only what is new, as it is in use. */
	if (AI_IS_CLI_CLIENT(peer->client))
		ai_cli_client_mark_portable_context(AI_CLI_CLIENT(peer->client));
	if (record_to != NULL)
	{
		log = ai_wire_log_new_for_file(record_to);
		ai_wire_log_attach(log, peer->client);
	}

	out = g_string_new(NULL);
	g_string_append_printf(out, "# %s, %s\n", ai_wire_recording_get_provider(recording),
		ai_wire_recording_get_header(recording, "source") != NULL
		? ai_wire_recording_get_header(recording, "source") : "unmarked");

	known = replay_next_turn(recording, &index, &prompt, &system, &stream);
	if (!known)
		prompt = "hello";
	do
	{
		ReplayTurn turn = { NULL, NULL, NULL, NULL, NULL, FALSE };
		gulong handler;
		g_autofree gchar *raw = NULL;

		turn.out = g_string_new(NULL);
		turn.loop = g_main_loop_new(g_main_context_get_thread_default(), FALSE);
		turn.cancellable = g_cancellable_new();
		messages = g_list_append(messages, ai_message_new_user(prompt));
		handler = g_signal_connect(peer->client, "event",
		                           G_CALLBACK(on_replay_event), &turn);

		g_string_append_printf(turn.out, "\n## events of turn %u\n", ++number);
		if (log != NULL)
			ai_wire_log_note_turn(log, peer->client, prompt, system, stream);
		if (stream)
			ai_streamable_chat_stream_async(AI_STREAMABLE(peer->client), messages,
				system, 1024, NULL, turn.cancellable, on_replay_streamed, &turn);
		else
			ai_provider_chat_async(AI_PROVIDER(peer->client), messages, system, 1024,
			                       NULL, turn.cancellable, on_replay_chatted, &turn);
		replay_wait(&turn);
		g_signal_handler_disconnect(peer->client, handler);

		g_string_append_printf(turn.out, "\n## response of turn %u\n", number);
		replay_append_response(turn.out, &turn);
		raw = replay_normalise(peer, turn.out->str);
		g_string_append(out, raw);
		g_string_free(turn.out, TRUE);
		if (turn.response != NULL)
		{
			g_autofree gchar *said = ai_response_get_text(turn.response);

			messages = g_list_append(messages,
				ai_message_new_assistant(said != NULL ? said : ""));
		}
		replay_turn_clear(&turn);
	}
	while (known && replay_next_turn(recording, &index, &prompt, &system, &stream));
	g_list_free_full(messages, g_object_unref);

	replay_append_sent(out, peer, n_differs);
	replay_peer_free(peer);
	if (log != NULL)
		ai_wire_log_flush(log, 5000);
	if (!known)
		*n_differs = 0;

	/* Again, as an application holds it. */
	peer = replay_peer_new(recording, path, error);
	if (peer == NULL)
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	conversation = ai_conversation_new(peer->client);
	index = 0;
	known = replay_next_turn(recording, &index, &prompt, &system, &stream);
	if (!known)
		prompt = "hello";
	do
	{
		ReplayTurn turn = { NULL, NULL, NULL, NULL, NULL, FALSE };

		turn.loop = g_main_loop_new(g_main_context_get_thread_default(), FALSE);
		turn.cancellable = g_cancellable_new();
		ai_conversation_set_stream(conversation, stream);
		if (known && system != NULL)
			g_object_set(conversation, "system-prompt", system, NULL);
		ai_conversation_send_async(conversation, prompt, turn.cancellable,
		                           on_replay_said, &turn);
		replay_wait(&turn);
		replay_turn_clear(&turn);
	}
	while (known && replay_next_turn(recording, &index, &prompt, &system, &stream));

	transcript = ai_transcript_to_text(ai_conversation_get_transcript(conversation), 80);
	clean = replay_normalise(peer, transcript);
	g_string_append_printf(out, "\n## transcript\n%s", clean);
	if (out->str[out->len - 1] != '\n')
		g_string_append_c(out, '\n');
	g_clear_object(&conversation);
	replay_peer_free(peer);

	return g_string_free(out, FALSE);
}

/*
 * Cuts this process off from the person running it: nothing a provider
 * or a conversation looks for is found in a real home.  Before anything
 * else, since GLib reads these once.
 */
static gchar *
replay_enter_sandbox(void)
{
	static const gchar *const names[] = {
		"HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME",
		"XDG_CACHE_HOME", NULL
	};
	/* Any of these would send a replay to a real CLI or a real account. */
	static const gchar *const drop[] = {
		"CLAUDE_CODE_PATH", "OPENCODE_PATH", "GROK_PATH", "AGY_PATH",
		"CURSOR_AGENT_PATH", "CURSOR_PATH", "CODEX_PATH", "PI_PATH", "PI_CODING_AGENT_DIR", "AI_ACP_COMMAND",
		"OPENAI_BASE_URL", "OLLAMA_HOST", "CLAUDE_CONFIG_DIR", "CODEX_HOME",
		"GROK_HOME", "ANTHROPIC_API_KEY", "CLAUDE_API_KEY", "OPENAI_API_KEY",
		"GEMINI_API_KEY", "XAI_API_KEY", "GROK_API_KEY", "OLLAMA_API_KEY",
		"CURSOR_API_KEY", "AI_GLIB_WIRE_LOG", "AI_GLIB_TRACE", NULL
	};
	gchar *root = g_dir_make_tmp("ai-replay-home-XXXXXX", NULL);
	guint i;

	for (i = 0; root != NULL && names[i] != NULL; i++)
		g_setenv(names[i], root, TRUE);
	for (i = 0; drop[i] != NULL; i++)
		g_unsetenv(drop[i]);

	return root;
}
