/*
 * ai-trace-cli.h - `ai trace`: record, read, clean and replay a provider
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A thin frontend over AiWireLog, AiWireRecording and AiTrace.  What is
 * recorded, redacted and drawn is decided in src/core/; the replay itself
 * is ai-trace-replay.h, which the tests share.
 *
 * Exit status: 0 it worked, 1 it did not (for replay: what was sent is
 * not what was recorded, or the golden file differs), 2 a bad command
 * line.
 */

#pragma once

#include <stdio.h>
#include <string.h>

#include "ai-glib.h"
#include "ai-trace-replay.h"
#include "core/ai-subprocess-util.h"

static const gchar trace_cli_description[] =
	"Verbs:\n"
	"  record PROMPT    ask a provider once and record the exchange\n"
	"                   (this is a real request: it can cost money)\n"
	"  show [FILE]      print a recording, or a trace as a waterfall\n"
	"                   (default: the trace AI_GLIB_TRACE=1 writes)\n"
	"  sanitize FILE    remove credentials, names and addresses\n"
	"  replay FILE      play a recording back through the real provider\n"
	"\n"
	"Environment:\n"
	"  AI_GLIB_WIRE_LOG=DIR       record every provider of any ai-glib program\n"
	"  AI_GLIB_TRACE=1|FILE       write spans: turn, request, first token, tool,\n"
	"                             approval, process, stall\n"
	"  AI_GLIB_OTLP_ENDPOINT=URL  also send those spans to an OTLP/HTTP collector\n"
	"\n"
	"Examples:\n"
	"  ai trace record -p claude-code -o hello.jsonl \"Say hello\"\n"
	"  ai trace record -p codex --set transport=app-server \"Say hello\"\n"
	"  ai trace show hello.jsonl\n"
	"  ai trace sanitize hello.jsonl --secret acme-internal -o public.jsonl\n"
	"  ai trace replay public.jsonl\n"
	"  AI_GLIB_TRACE=1 ai -p grok-build \"Say hello\" && ai trace show\n";

/* The version @client's CLI gives, or NULL; asked for at most 3 seconds. */
static gchar *
trace_cli_version(GObject *client)
{
	AiCliClientClass *klass;
	g_autofree gchar *program = NULL;
	g_autofree gchar *said = NULL;
	g_autoptr(GSubprocess) process = NULL;

	/* An ACP agent's command line is anybody's: it may not know --version. */
	if (!AI_IS_CLI_CLIENT(client) || AI_IS_ACP_CLIENT(client))
		return NULL;

	klass = AI_CLI_CLIENT_GET_CLASS(client);
	program = g_strdup(ai_cli_client_get_executable_path(AI_CLI_CLIENT(client)));
	if (program == NULL && klass->get_executable_path != NULL)
		program = klass->get_executable_path(AI_CLI_CLIENT(client));
	if (program == NULL)
		return NULL;

	process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                           G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
	                           program, "--version", NULL);
	if (process == NULL ||
	    !ai_subprocess_communicate_utf8_bounded(process, NULL, 3000, NULL, &said,
	                                            NULL, NULL) ||
	    said == NULL)
		return NULL;

	said[strcspn(said, "\r\n")] = '\0';
	g_strstrip(said);

	return said[0] != '\0' && strlen(said) < 100
		? (gchar *)g_steal_pointer(&said) : NULL;
}

typedef struct
{
	GMainLoop  *loop;
	AiResponse *response;
	GError     *error;
	gboolean    stream;
} TraceCliTurn;

static void
on_trace_cli_answered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	TraceCliTurn *turn = user_data;

	if (turn->stream)
		turn->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
		                                                  result, &turn->error);
	else
		turn->response = ai_provider_chat_finish(AI_PROVIDER(source), result,
		                                         &turn->error);
	g_main_loop_quit(turn->loop);
}

static gint
trace_cli_record(
	const gchar *provider,
	const gchar *model,
	gchar      **sets,
	const gchar *system,
	gboolean     stream,
	const gchar *output,
	const gchar *prompt
){
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(GObject) client = NULL;
	g_autoptr(AiWireLog) log = NULL;
	g_autoptr(AiMessage) message = NULL;
	g_autoptr(GMainLoop) loop = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *version = NULL;
	TraceCliTurn turn = { NULL, NULL, NULL, FALSE };
	GList *messages;
	gint status = 0;
	guint i;

	path = output != NULL ? g_strdup(output)
	     : g_strdup_printf("%s-%" G_GINT64_FORMAT ".jsonl", provider,
	                       g_get_real_time() / G_USEC_PER_SEC);
	if (g_file_test(path, G_FILE_TEST_EXISTS))
	{
		g_printerr("ai trace: %s already exists\n", path);
		return 1;
	}

	client = ai_provider_factory_new_from_string(provider, config, &error);
	for (i = 0; client != NULL && sets != NULL && sets[i] != NULL; i++)
		if (!ai_property_set_from_assignment(client, sets[i], &error))
			g_clear_object(&client);
	if (client == NULL)
	{
		g_printerr("ai trace: %s\n", error->message);
		return 2;
	}
	if (!AI_IS_PROVIDER(client) || (stream && !AI_IS_STREAMABLE(client)))
	{
		g_printerr("ai trace: %s cannot %s\n", provider,
		           stream ? "stream; use --no-stream" : "hold a conversation");
		return 2;
	}
	if (model != NULL)
	{
		if (AI_IS_CLI_CLIENT(client))
			ai_cli_client_set_model(AI_CLI_CLIENT(client), model);
		else
			ai_client_set_model(AI_CLIENT(client), model);
	}

	log = ai_wire_log_new_for_file(path);
	version = trace_cli_version(client);
	if (version != NULL)
		g_object_set(log, "cli-version", version, NULL);
	ai_wire_log_attach(log, client);
	ai_wire_log_note_turn(log, client, prompt, system, stream);

	message = ai_message_new_user(prompt);
	messages = g_list_append(NULL, message);
	loop = g_main_loop_new(NULL, FALSE);
	turn.loop = loop;
	turn.stream = stream;
	if (stream)
		ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages, system, 1024,
		                                NULL, NULL, on_trace_cli_answered, &turn);
	else
		ai_provider_chat_async(AI_PROVIDER(client), messages, system, 1024, NULL,
		                       NULL, on_trace_cli_answered, &turn);
	g_main_loop_run(loop);
	g_list_free(messages);

	if (turn.response != NULL)
	{
		g_autofree gchar *text = ai_response_get_text(turn.response);

		g_print("%s\n", text != NULL ? text : "");
	}
	else
	{
		/* A failure is as good a recording as an answer. */
		g_printerr("ai trace: %s\n", turn.error->message);
		status = 1;
	}
	g_clear_object(&turn.response);
	g_clear_error(&turn.error);

	/* The client first: what it still has open ends with it. */
	g_clear_object(&client);
	ai_wire_log_flush(log, 5000);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
	{
		g_printerr("ai trace: nothing was recorded\n");
		return 1;
	}
	g_printerr("Recorded to %s. Read it before you share it: redaction knows "
	           "credentials by their shape and name, not by their meaning.\n", path);

	return status;
}

/* Whether @path starts like a recording; otherwise it is taken for spans. */
static gboolean
trace_cli_is_recording(const gchar *path)
{
	gchar start[16] = "";
	FILE *file = g_file_test(path, G_FILE_TEST_IS_REGULAR) ? fopen(path, "re") : NULL;
	gboolean is;

	if (file == NULL)
		return FALSE;
	is = fgets(start, sizeof start, file) != NULL && strstr(start, "\"wire\"") != NULL;
	fclose(file);

	return is;
}

static gint
trace_cli_show(const gchar *file, gint last, gint width)
{
	g_autofree gchar *path = file != NULL ? g_strdup(file) : ai_trace_default_path();
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	if (trace_cli_is_recording(path))
	{
		g_autoptr(AiWireRecording) recording =
			ai_wire_recording_new_from_file(path, &error);

		if (recording != NULL)
			text = ai_wire_recording_dup_description(recording);
	}
	else
		text = ai_trace_dup_waterfall(path, (guint)MAX(last, 0), (guint)MAX(width, 0),
		                              &error);

	if (text == NULL)
	{
		g_printerr("ai trace: %s\n", error->message);
		return 1;
	}
	if (text[0] == '\0')
		g_printerr("ai trace: %s holds no spans\n", path);
	g_print("%s", text);

	return 0;
}

static gint
trace_cli_sanitize(const gchar *path, const gchar *output, gchar **secrets)
{
	g_autoptr(AiWireRecording) recording = NULL;
	g_autoptr(GError) error = NULL;
	guint changed;

	recording = ai_wire_recording_new_from_file(path, &error);
	if (recording == NULL)
	{
		g_printerr("ai trace: %s\n", error->message);
		return 1;
	}
	changed = ai_wire_recording_sanitize(recording, (const gchar * const *)secrets);
	if (!ai_wire_recording_save(recording, output != NULL ? output : path, &error))
	{
		g_printerr("ai trace: %s\n", error->message);
		return 1;
	}
	g_printerr("%u record%s changed, written to %s\n", changed,
	           changed == 1 ? "" : "s", output != NULL ? output : path);

	return 0;
}

static gint
trace_cli_replay(const gchar *path, const gchar *golden)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *home = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *full = NULL;
	guint differs = 0;
	gint status = 0;

	home = replay_enter_sandbox();
	full = g_canonicalize_filename(path, NULL);
	text = replay_run(full, NULL, &differs, &error);
	if (home != NULL)
		replay_remove_tree(home);
	if (text == NULL)
	{
		g_printerr("ai trace: %s\n", error->message);
		return 1;
	}
	g_print("%s", text);

	if (differs > 0)
	{
		g_printerr("ai trace: %u of the things sent were not as recorded\n", differs);
		status = 1;
	}
	if (golden != NULL)
	{
		g_autofree gchar *want = NULL;

		if (!g_file_get_contents(golden, &want, NULL, &error))
		{
			g_printerr("ai trace: %s\n", error->message);
			return 1;
		}
		if (g_strcmp0(want, text) != 0)
		{
			g_printerr("ai trace: the result is not what %s says\n", golden);
			status = 1;
		}
	}

	return status;
}

static gint
trace_cli_main(gint argc, gchar **argv)
{
	g_autofree gchar *provider = NULL;
	g_autofree gchar *model = NULL;
	g_autofree gchar *system = NULL;
	g_autofree gchar *output = NULL;
	g_autofree gchar *golden = NULL;
	g_auto(GStrv) sets = NULL;
	g_auto(GStrv) secrets = NULL;
	g_auto(GStrv) words = NULL;
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(GError) error = NULL;
	gboolean no_stream = FALSE;
	gboolean license = FALSE;
	gint last = 5;
	gint width = 0;
	const gchar *verb;
	guint n;
	const GOptionEntry entries[] = {
		{ "provider", 'p', 0, G_OPTION_ARG_STRING, &provider,
		  "record: the provider (default: claude-code)", "NAME" },
		{ "model", 'm', 0, G_OPTION_ARG_STRING, &model, "record: the model", "ID" },
		{ "set", 0, 0, G_OPTION_ARG_STRING_ARRAY, &sets,
		  "record: set a provider property (repeatable)", "PROP=VALUE" },
		{ "system", 's', 0, G_OPTION_ARG_STRING, &system,
		  "record: a system prompt", "TEXT" },
		{ "no-stream", 0, 0, G_OPTION_ARG_NONE, &no_stream,
		  "record: ask for the answer in one piece", NULL },
		{ "output", 'o', 0, G_OPTION_ARG_FILENAME, &output,
		  "record, sanitize: the file to write", "FILE" },
		{ "secret", 0, 0, G_OPTION_ARG_STRING_ARRAY, &secrets,
		  "sanitize: one more string to remove (repeatable)", "TEXT" },
		{ "golden", 0, 0, G_OPTION_ARG_FILENAME, &golden,
		  "replay: also compare the result with FILE", "FILE" },
		{ "last", 'n', 0, G_OPTION_ARG_INT, &last,
		  "show: how many of the newest traces, 0 for all (default: 5)", "N" },
		{ "width", 'w', 0, G_OPTION_ARG_INT, &width,
		  "show: columns for the bars (default: 40)", "N" },
		{ "license", 0, 0, G_OPTION_ARG_NONE, &license, "Show the license", NULL },
		{ G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_STRING_ARRAY, &words, NULL, NULL },
		{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
	};

	/* Before any parsing: what follows is the recorded CLI's own argv. */
	if (argc > 1 && g_str_equal(argv[1], REPLAY_PLAYER_FLAG))
		return replay_player_main(argc - 1, argv + 1);

	context = g_option_context_new("VERB [ARGUMENT] - record, replay and time a provider");
	g_option_context_add_main_entries(context, entries, NULL);
	g_option_context_set_description(context, trace_cli_description);
	if (!g_option_context_parse(context, &argc, &argv, &error))
	{
		g_printerr("ai trace: %s\n", error->message);
		return 2;
	}
	if (license)
	{
		g_print("ai trace: part of ai-glib, AGPL-3.0-or-later\n");
		return 0;
	}

	n = words != NULL ? g_strv_length(words) : 0;
	verb = n > 0 ? words[0] : "";
	if (g_str_equal(verb, "record") && n == 2)
		return trace_cli_record(provider != NULL ? provider : "claude-code", model,
		                        sets, system, !no_stream, output, words[1]);
	if (g_str_equal(verb, "show") && n <= 2)
		return trace_cli_show(n == 2 ? words[1] : NULL, last, width);
	if (g_str_equal(verb, "sanitize") && n == 2)
		return trace_cli_sanitize(words[1], output, secrets);
	if (g_str_equal(verb, "replay") && n == 2)
		return trace_cli_replay(words[1], golden);

	g_printerr("ai trace: %s\nSee ai trace --help.\n",
	           n == 0 ? "say what to do: record, show, sanitize or replay"
	                  : "I do not understand that");

	return 2;
}
