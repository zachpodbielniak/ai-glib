/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * ai-thread-cli.h - `ai thread ...`
 *
 * Headless threads from a shell or another agent. Everything it knows is
 * in the library (src/automation/ai-thread*): this reads arguments,
 * prints, and turns how a thread ended into an exit status.
 *
 * `run-detached` is how the library starts the process behind a thread.
 * It is not in --help because there is no reason to type it.
 *
 * A subcommand rather than a flag, following `ai loop`: a prompt that is
 * literally "thread" still works as `ai -- thread`.
 */
#ifndef AI_THREAD_CLI_H
#define AI_THREAD_CLI_H

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include <ai-glib.h>
#include <json-glib/json-glib.h>

/* 2 is taken by "waiting for you", so a mistake in the arguments is
 * sysexits' EX_USAGE. */
#define AUTOMATION_EXIT_DONE    0
#define AUTOMATION_EXIT_FAILED  1
#define AUTOMATION_EXIT_WAITING 2
#define AUTOMATION_EXIT_TIMEOUT 3
#define AUTOMATION_EXIT_USAGE   64

static gchar   *thread_opt_store = NULL;
static gchar   *thread_opt_provider = NULL;
static gchar   *thread_opt_model = NULL;
static gchar   *thread_opt_permission = NULL;
static gchar   *thread_opt_title = NULL;
static gint     thread_opt_max_turns = 0;
static gchar   *thread_opt_max_time = NULL;
static gchar   *thread_opt_max_cost = NULL;
static gchar   *thread_opt_max_wait = NULL;
static gchar   *thread_opt_timeout = NULL;
static gchar  **thread_opt_attach = NULL;
static gchar   *thread_opt_because = NULL;
static gboolean thread_opt_resume = FALSE;
static gboolean thread_opt_no_resume = FALSE;
static gchar   *thread_opt_question = NULL;
static gboolean thread_opt_external = FALSE;
static gchar   *thread_opt_format = NULL;
static gchar   *thread_opt_output = NULL;
static gint     thread_opt_limit = 20;
static gboolean thread_opt_worktree = FALSE;
static gboolean thread_opt_wait = FALSE;
static gboolean thread_opt_fresh = FALSE;
static gboolean thread_opt_steer = FALSE;
static gboolean thread_opt_all = FALSE;
static gboolean thread_opt_json = FALSE;
static gboolean thread_opt_license = FALSE;

static GOptionEntry thread_cli_entries[] = {
	{ "provider", 'p', 0, G_OPTION_ARG_STRING, &thread_opt_provider, "Provider (default: the saved one)", "NAME" },
	{ "model", 'm', 0, G_OPTION_ARG_STRING, &thread_opt_model, "Model", "ID" },
	{ "permission", 0, 0, G_OPTION_ARG_STRING, &thread_opt_permission,
	  "supervised (default), accept-edits, auto, full-access or plan", "MODE" },
	{ "title", 0, 0, G_OPTION_ARG_STRING, &thread_opt_title, "A short label", "TEXT" },
	{ "worktree", 0, 0, G_OPTION_ARG_NONE, &thread_opt_worktree,
	  "start: work in a new git worktree, on a branch of its own", NULL },
	{ "max-turns", 0, 0, G_OPTION_ARG_INT, &thread_opt_max_turns, "Model steps per message (default 50)", "N" },
	{ "max-time", 0, 0, G_OPTION_ARG_STRING, &thread_opt_max_time, "Working time per message (default 1h)", "SPAN" },
	{ "max-cost", 0, 0, G_OPTION_ARG_STRING, &thread_opt_max_cost,
	  "US dollars per message, where the provider reports its cost (default: no bound)", "USD" },
	{ "max-wait", 0, 0, G_OPTION_ARG_STRING, &thread_opt_max_wait,
	  "How long its process stays while it waits for you (default 1h); after that an answer starts a new one", "SPAN" },
	{ "attach", 0, 0, G_OPTION_ARG_FILENAME_ARRAY, &thread_opt_attach,
	  "start, send: a file that goes with the message; repeatable", "FILE" },
	{ "resume-at-reset", 0, 0, G_OPTION_ARG_NONE, &thread_opt_resume,
	  "start, configure: after a usage limit go on by itself, once for each message, when it is over", NULL },
	{ "no-resume-at-reset", 0, 0, G_OPTION_ARG_NONE, &thread_opt_no_resume, "configure: no longer", NULL },
	{ "external", 0, 0, G_OPTION_ARG_NONE, &thread_opt_external,
	  "start, send: the text has somebody else's in it, such as an issue: ask before commands, the network and other "
	  "directories, from now on", NULL },
	{ "question", 0, 0, G_OPTION_ARG_STRING, &thread_opt_question,
	  "answer: which question this is for, as `show --json` gives it; refused when it is no longer the one", "QID" },
	{ "because", 0, 0, G_OPTION_ARG_STRING, &thread_opt_because, "answer deny: what to tell the agent", "TEXT" },
	{ "wait", 'w', 0, G_OPTION_ARG_NONE, &thread_opt_wait,
	  "start, send, answer: wait, and print the reply", NULL },
	{ "timeout", 0, 0, G_OPTION_ARG_STRING, &thread_opt_timeout, "Stop waiting after this long (exit 3)", "SPAN" },
	{ "fresh", 0, 0, G_OPTION_ARG_NONE, &thread_opt_fresh, "send: begin with no memory of the conversation", NULL },
	{ "steer", 0, 0, G_OPTION_ARG_NONE, &thread_opt_steer,
	  "send: into the turn in progress, where the provider can", NULL },
	{ "all", 'a', 0, G_OPTION_ARG_NONE, &thread_opt_all, "list: settled, snoozed and archived threads too", NULL },
	{ "limit", 'n', 0, G_OPTION_ARG_INT, &thread_opt_limit, "search: at most this many (default 20)", "N" },
	{ "format", 0, 0, G_OPTION_ARG_STRING, &thread_opt_format, "export: org (default), markdown, text or json", "FORMAT" },
	{ "output", 'o', 0, G_OPTION_ARG_FILENAME, &thread_opt_output, "export: write this new file, not standard output",
	  "FILE" },
	{ "json", 0, 0, G_OPTION_ARG_NONE, &thread_opt_json, "Print JSON", NULL },
	{ "store", 0, 0, G_OPTION_ARG_FILENAME, &thread_opt_store, "Another thread store", "DIR" },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &thread_opt_license, "Print the licence", NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const gchar THREAD_CLI_SUMMARY[] =
	"Runs a conversation without a window or a terminal. The threads are the ones\n"
	"ai-tui and ai-gui have: what one started, any of them can list and continue.\n"
	"\n"
	"  start [DIR] PROMPT    a new thread; prints its id\n"
	"  send ID TEXT          another message; it waits for the turn in progress\n"
	"  wait ID               until it is done or needs you; prints the reply\n"
	"  show ID               everything about it, what it asks, and the last reply\n"
	"  list                  every thread that is not put away\n"
	"  search QUERY          threads by title, branch, project or what was said\n"
	"  export ID             the whole conversation as a document\n"
	"  configure ID          change --provider, --model, --permission, --title, --max-*\n"
	"  answer ID ANSWER...   answer what it asks; `show` says how\n"
	"  settle ID             you are finished with it: leave it out of list\n"
	"  reopen ID             put it back\n"
	"  stop ID               stop the turn and forget the messages waiting\n"
	"  rm ID                 move an idle one to the trash; its worktree goes when\n"
	"                        nothing would be lost with it\n"
	"  restore ID            bring one back from the trash (the whole id)\n"
	"\n"
	"PROMPT, TEXT and an ANSWER can be - to read standard input. ID is an id or the\n"
	"start of one. A thread is supervised unless you say otherwise: when it needs an\n"
	"approval or asks something it waits for `ai thread answer`, and nothing answers\n"
	"for you.\n"
	"\n"
	"An approval is answered allow, allow-session, always or deny: only what `show`\n"
	"offers. A question takes one ANSWER each, with commas where it takes several; a\n"
	"form takes NAME=VALUE for each field.";

static const gchar THREAD_CLI_EXAMPLES[] =
	"Exit status: 0 done, 1 failed, 2 waiting for you, 3 --timeout ran out, 64 usage.\n"
	"\n"
	"Examples:\n"
	"  ai thread start ~/src/app \"why does the login test flake?\"\n"
	"  ai thread start --worktree --permission accept-edits --wait . \"fix it\"\n"
	"  ai thread start --attach screenshot.png \"what is wrong here?\"\n"
	"  git diff | ai thread start -p claude-code --wait -\n"
	"  ai thread send 3f2a \"and the logout test?\" --wait\n"
	"  ai thread send 3f2a --steer \"only the unit tests\"\n"
	"  ai thread answer 3f2a allow\n"
	"  ai thread answer 3f2a --question 9c1e... allow\n"
	"  gh issue view 12 | ai thread start --external -\n"
	"  ai thread answer 3f2a deny --because \"use make test\"\n"
	"  ai thread answer 3f2a \"PostgreSQL\" \"users, orders\"\n"
	"  ai thread search '\"login test\" project:app after:7d'\n"
	"  ai thread export 3f2a -o login.org\n"
	"  ai thread list --json | yq '.threads[] | select(.state == \"waiting\") | .id'\n";

static void
automation_cli_license(void)
{
	g_print("ai-glib is free software: you can redistribute it and/or modify it under the\n"
	        "terms of the GNU Affero General Public License, version 3 or later, as published\n"
	        "by the Free Software Foundation. It comes with no warranty.\n"
	        "https://www.gnu.org/licenses/agpl-3.0.html\n");
}

/* Parsed and written again, so what the library made in one line reads
 * like the rest of ai's --json. */
static void
automation_cli_print_json(const gchar *text)
{
	g_autoptr(JsonParser)    parser = json_parser_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autofree gchar        *pretty = NULL;

	if (!json_parser_load_from_data(parser, text, -1, NULL))
	{
		g_print("%s\n", text);
		return;
	}

	json_generator_set_pretty(generator, TRUE);
	json_generator_set_root(generator, json_parser_get_root(parser));
	pretty = json_generator_to_data(generator, NULL);
	g_print("%s\n", pretty);
}

/* All of standard input, without the newline every pipe ends with. */
static gchar *
automation_cli_text(const gchar *argument)
{
	GString *text;
	gchar    chunk[4096];
	gsize    n;

	if (!g_str_equal(argument, "-"))
		return g_strdup(argument);

	text = g_string_new(NULL);

	while ((n = fread(chunk, 1, sizeof chunk, stdin)) > 0)
		g_string_append_len(text, chunk, (gssize)n);

	return g_strchomp(g_string_free(text, FALSE));
}

/* "90s", "10m", "2h", "1d" in microseconds, or 0. */
static gint64
automation_cli_span(const gchar *text)
{
	gchar  *end = NULL;
	gint64  value = text != NULL ? g_ascii_strtoll(text, &end, 10) : 0;
	gint64  unit;

	if (value <= 0 || value > 1000000 || end == NULL || end[0] == '\0' || end[1] != '\0')
		return 0;

	switch (*end)
	{
	case 's': unit = 1; break;
	case 'm': unit = 60; break;
	case 'h': unit = 3600; break;
	case 'd': unit = 86400; break;
	default: return 0;
	}

	return value * unit * G_USEC_PER_SEC;
}

/* Dollars to micro-dollars, or -1. */
static gint64
automation_cli_cost(const gchar *text)
{
	gchar  *end = NULL;
	gdouble value = text != NULL ? g_ascii_strtod(text[0] == '$' ? text + 1 : text, &end) : -1;

	return end != NULL && *end == '\0' && value >= 0 && value < 1000000 ? (gint64)(value * 1e6 + 0.5) : -1;
}

static gint
automation_cli_fail(const GError *error)
{
	g_printerr("ai: %s\n", error != NULL ? error->message : "failed");
	return AUTOMATION_EXIT_FAILED;
}

static gint
automation_cli_usage(const gchar *text)
{
	g_printerr("ai: %s\nTry `%s --help`.\n", text, g_get_prgname());
	return AUTOMATION_EXIT_USAGE;
}

/* The settings given on the command line, as name and value pairs. */
static gboolean
thread_cli_settings(GPtrArray *pairs)
{
	gint64 value;

	if (thread_opt_provider != NULL)
	{
		g_ptr_array_add(pairs, g_strdup("provider"));
		g_ptr_array_add(pairs, g_strdup(thread_opt_provider));
	}

	if (thread_opt_model != NULL)
	{
		g_ptr_array_add(pairs, g_strdup("model"));
		g_ptr_array_add(pairs, g_strdup(thread_opt_model));
	}

	if (thread_opt_permission != NULL)
	{
		g_ptr_array_add(pairs, g_strdup("permission"));
		g_ptr_array_add(pairs, g_strdup(thread_opt_permission));
	}

	if (thread_opt_resume || thread_opt_no_resume)
	{
		g_ptr_array_add(pairs, g_strdup("resume-at-reset"));
		g_ptr_array_add(pairs, g_strdup(thread_opt_resume ? "true" : "false"));
	}

	if (thread_opt_title != NULL)
	{
		g_ptr_array_add(pairs, g_strdup("title"));
		g_ptr_array_add(pairs, g_strdup(thread_opt_title));
	}

	if (thread_opt_max_turns != 0)
	{
		g_ptr_array_add(pairs, g_strdup("max-turns"));
		g_ptr_array_add(pairs, g_strdup_printf("%d", thread_opt_max_turns));
	}

	if (thread_opt_max_time != NULL)
	{
		if ((value = automation_cli_span(thread_opt_max_time)) == 0)
		{
			g_printerr("ai: --max-time needs a span such as 30m or 2h, not '%s'\n", thread_opt_max_time);
			return FALSE;
		}

		g_ptr_array_add(pairs, g_strdup("max-duration-us"));
		g_ptr_array_add(pairs, g_strdup_printf("%" G_GINT64_FORMAT, value));
	}

	if (thread_opt_max_wait != NULL)
	{
		if ((value = automation_cli_span(thread_opt_max_wait)) == 0 && !g_str_equal(thread_opt_max_wait, "0"))
		{
			g_printerr("ai: --max-wait needs a span such as 30m or 8h, or 0, not '%s'\n", thread_opt_max_wait);
			return FALSE;
		}

		g_ptr_array_add(pairs, g_strdup("max-wait-us"));
		g_ptr_array_add(pairs, g_strdup_printf("%" G_GINT64_FORMAT, value));
	}

	if (thread_opt_max_cost != NULL)
	{
		if ((value = automation_cli_cost(thread_opt_max_cost)) < 0)
		{
			g_printerr("ai: --max-cost needs an amount such as 2.50, not '%s'\n", thread_opt_max_cost);
			return FALSE;
		}

		g_ptr_array_add(pairs, g_strdup("max-cost-micros"));
		g_ptr_array_add(pairs, g_strdup_printf("%" G_GINT64_FORMAT, value));
	}

	return TRUE;
}

static void
thread_cli_print(AiThreadRecord *record, gboolean messages)
{
	g_autofree gchar *json = ai_thread_record_dup_json(record, messages);
	g_autofree gchar *reply = NULL;
	g_autofree gchar *text = NULL;

	/* The reply beside the record: what most callers are after. */
	if (ai_thread_record_get_reply(record) != NULL)
	{
		g_autoptr(JsonNode) node = json_node_new(JSON_NODE_VALUE);

		json_node_set_string(node, ai_thread_record_get_reply(record));
		reply = json_to_string(node, FALSE);
	}

	text = g_strdup_printf("{\"schema_version\":1,\"thread\":%s,\"reply\":%s}", json, reply != NULL ? reply : "null");
	automation_cli_print_json(text);
}

static gint
thread_cli_exit(AiThreadRecord *record)
{
	switch (ai_thread_record_get_state(record))
	{
	case AI_THREAD_STATE_WAITING:
		return AUTOMATION_EXIT_WAITING;
	case AI_THREAD_STATE_FAILED:
	case AI_THREAD_STATE_STOPPED:
		return AUTOMATION_EXIT_FAILED;
	case AI_THREAD_STATE_QUEUED:
	case AI_THREAD_STATE_WORKING:
	case AI_THREAD_STATE_DONE:
	default:
		return AUTOMATION_EXIT_DONE;
	}
}

static gint
thread_cli_wait(const gchar *id)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GError)         error = NULL;
	gint64                    timeout = 0;

	if (thread_opt_timeout != NULL && (timeout = automation_cli_span(thread_opt_timeout)) == 0)
		return automation_cli_usage("--timeout needs a span such as 90s or 10m");

	record = ai_thread_wait(thread_opt_store, id, timeout / 1000, NULL, &error);

	if (record == NULL)
	{
		g_printerr("ai: %s\n", error->message);
		return g_error_matches(error, AI_ERROR, AI_ERROR_TIMEOUT) ? AUTOMATION_EXIT_TIMEOUT : AUTOMATION_EXIT_FAILED;
	}

	if (thread_opt_json)
		thread_cli_print(record, FALSE);
	else if (ai_thread_record_get_state(record) == AI_THREAD_STATE_DONE)
		g_print("%s\n", ai_thread_record_get_reply(record) != NULL ? ai_thread_record_get_reply(record) : "");
	else
	{
		g_autofree gchar *status = ai_thread_record_dup_status(record);

		g_printerr("ai: thread %.8s %s\n", id, status);

		if (ai_thread_record_get_state(record) == AI_THREAD_STATE_WAITING)
			g_printerr("ai: see `ai thread show %.8s`\n", id);
	}

	return thread_cli_exit(record);
}

static gint
thread_cli_start(gint argc, gchar **argv)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GPtrArray)      pairs = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *directory = NULL;
	g_autofree gchar         *prompt = NULL;
	gint64                    now = g_get_real_time();
	guint                     i;

	if (argc < 1 || argc > 2)
		return automation_cli_usage("start takes a prompt, and a directory before it (quote the prompt)");

	directory = g_canonicalize_filename(argc == 2 ? argv[0] : ".", NULL);

	if (!g_file_test(directory, G_FILE_TEST_IS_DIR))
	{
		g_printerr("ai: %s is not a directory\n", directory);
		return AUTOMATION_EXIT_USAGE;
	}

	prompt = automation_cli_text(argv[argc - 1]);

	if (prompt[0] == '\0')
		return automation_cli_usage("the prompt is empty");

	if (!thread_cli_settings(pairs))
		return AUTOMATION_EXIT_USAGE;

	record = ai_thread_record_new(directory, now);

	for (i = 0; i + 1 < pairs->len; i += 2)
	{
		if (!ai_thread_record_configure(record, pairs->pdata[i], pairs->pdata[i + 1], &error))
			return automation_cli_usage(error->message);
	}

	if (thread_opt_external)
		g_object_set(record, "external-input", TRUE, NULL);

	if (thread_opt_worktree)
	{
		g_autofree gchar *note = NULL;

		if (!ai_thread_create_worktree(record, &error))
			return automation_cli_fail(error);

		g_object_get(record, "worktree-note", &note, NULL);

		if (note != NULL)
			g_printerr("%s\n", note);
	}

	if (!ai_thread_start_files(record, thread_opt_store, prompt, (const gchar *const *)thread_opt_attach, NULL, now,
	                           &error))
		return automation_cli_fail(error);

	if (thread_opt_wait)
		return thread_cli_wait(ai_thread_record_get_id(record));

	if (thread_opt_json)
		thread_cli_print(record, FALSE);
	else
		g_print("%s\n", ai_thread_record_get_id(record));

	return AUTOMATION_EXIT_DONE;
}

/* The project's own scripts for that moment, the approved ones. */
static void
thread_cli_settled(const gchar *id)
{
	g_autoptr(AiThreadRecord) record = ai_thread_record_load(thread_opt_store, id, NULL);
	g_autofree gchar         *directory = NULL;
	g_autofree gchar         *notice = NULL;
	g_autoptr(GError)         error = NULL;
	g_autolist(AiProjectRun)  runs = NULL;

	if (record != NULL)
		g_object_get(record, "directory", &directory, NULL);

	if (directory == NULL || !g_file_test(directory, G_FILE_TEST_IS_DIR))
		return;

	runs = ai_project_run_event(directory, AI_PROJECT_EVENT_SETTLED, 0, NULL, &error);
	notice = error != NULL ? g_strdup(error->message) : ai_project_runs_dup_notice(runs);

	if (notice != NULL)
		g_printerr("%s\n", notice);
}

/* Something is in the inbox: make sure somebody is there to read it. */
static gint
thread_cli_launch(const gchar *id)
{
	g_autoptr(GError) error = NULL;

	if (!ai_thread_launch(thread_opt_store, id, NULL, &error))
		return automation_cli_fail(error);

	if (thread_opt_wait)
		return thread_cli_wait(id);

	if (thread_opt_json)
	{
		g_autoptr(AiThreadRecord) record = ai_thread_peek(thread_opt_store, id, g_get_real_time(), NULL);

		if (record != NULL)
			thread_cli_print(record, FALSE);
	}

	return AUTOMATION_EXIT_DONE;
}

static gint
thread_cli_post(const gchar *id, AiThreadPost kind, const gchar *text)
{
	g_autoptr(GError) error = NULL;

	if (!ai_thread_post_files(thread_opt_store, id, kind, text, (const gchar *const *)thread_opt_attach,
	                          g_get_real_time(), &error))
		return automation_cli_fail(error);

	return thread_cli_launch(id);
}

/* The answer is checked here, against what is asked, before it is sent. */
static gint
thread_cli_answer(AiThreadRecord *record, gint argc, gchar **argv)
{
	const gchar              *id = ai_thread_record_get_id(record);
	g_autoptr(AiInteraction)  asked = ai_thread_record_dup_interaction(record);
	g_autoptr(GPtrArray)      words = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *open = NULL;
	g_autofree gchar         *asks = NULL;
	gint                      i;

	if (asked == NULL)
	{
		g_printerr("ai: thread %.8s is not waiting for an answer\n", id);
		return AUTOMATION_EXIT_FAILED;
	}

	g_object_get(record, "question-id", &open, "waiting-text", &asks, NULL);

	if (thread_opt_question != NULL && g_strcmp0(thread_opt_question, open) != 0)
	{
		g_printerr("ai: that is not what thread %.8s asks now. It asks: %s\nai: to answer that, use --question %s\n", id,
		           asks, open);
		return AUTOMATION_EXIT_FAILED;
	}

	/* What is answered is what is shown here, or the library refuses. */
	if (thread_opt_question == NULL)
		g_printerr("Answering: %s\n", asks);

	for (i = 0; i < argc; i++)
		g_ptr_array_add(words, automation_cli_text(argv[i]));

	g_ptr_array_add(words, NULL);

	if (!ai_thread_answer_words(asked, (const gchar *const *)words->pdata, thread_opt_because, &error))
	{
		g_printerr("ai: %s. See `ai thread show %.8s`.\n", error->message, id);
		return AUTOMATION_EXIT_USAGE;
	}

	if (!ai_thread_answer(thread_opt_store, id, asked, g_get_real_time(), &error))
		return automation_cli_fail(error);

	return thread_cli_launch(id);
}

static gint
thread_cli_search(const gchar *query)
{
	g_autoptr(AiThreadStore) store = ai_thread_store_new(thread_opt_store);
	g_autoptr(AiThreadIndex) index = ai_thread_index_new(store, NULL);
	g_autoptr(JsonBuilder)   builder = json_builder_new();
	g_autoptr(GError)        error = NULL;
	g_autolist(AiThreadHit)  hits = NULL;
	gint64                   now = g_get_real_time();
	GList                   *l;

	if (thread_opt_limit < 1)
		return automation_cli_usage("--limit needs a number above 0");

	if (ai_thread_index_update(index, NULL, &error) < 0)
		return automation_cli_fail(error);

	hits = ai_thread_index_search(index, query, (guint)thread_opt_limit, NULL, &error);

	if (error != NULL)
		return automation_cli_fail(error);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "schema_version");
	json_builder_add_int_value(builder, 1);
	json_builder_set_member_name(builder, "hits");
	json_builder_begin_array(builder);

	for (l = hits; l != NULL; l = l->next)
	{
		AiThreadHit      *hit = l->data;
		const gchar      *project = ai_thread_hit_get_project(hit);
		g_autofree gchar *label = project != NULL ? ai_project_label_for_path(project) : g_strdup("-");

		if (!thread_opt_json)
		{
			g_autofree gchar *age = ai_loop_format_duration(MAX(now - ai_thread_hit_get_updated(hit), 0));

			g_print("%.8s  %s ago  %s  %s\n", ai_thread_hit_get_id(hit), age, label,
			        ai_thread_hit_get_title(hit) != NULL ? ai_thread_hit_get_title(hit) : "");

			if (ai_thread_hit_get_snippet(hit) != NULL && ai_thread_hit_get_snippet(hit)[0] != '\0')
				g_print("          %s\n", ai_thread_hit_get_snippet(hit));

			continue;
		}

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "id");
		json_builder_add_string_value(builder, ai_thread_hit_get_id(hit));
		json_builder_set_member_name(builder, "title");
		json_builder_add_string_value(builder, ai_thread_hit_get_title(hit));
		json_builder_set_member_name(builder, "project");
		json_builder_add_string_value(builder, project);
		json_builder_set_member_name(builder, "branch");
		json_builder_add_string_value(builder, ai_thread_hit_get_branch(hit));
		json_builder_set_member_name(builder, "provider");
		json_builder_add_string_value(builder, ai_thread_hit_get_provider(hit));
		json_builder_set_member_name(builder, "updated_us");
		json_builder_add_int_value(builder, ai_thread_hit_get_updated(hit));
		json_builder_set_member_name(builder, "snippet");
		json_builder_add_string_value(builder, ai_thread_hit_get_snippet(hit));
		json_builder_end_object(builder);
	}

	json_builder_end_array(builder);
	json_builder_end_object(builder);

	if (thread_opt_json)
	{
		g_autoptr(JsonNode) root = json_builder_get_root(builder);
		g_autofree gchar   *text = json_to_string(root, FALSE);

		automation_cli_print_json(text);
	}
	else if (hits == NULL)
		g_print("No thread has that.\n");

	return hits != NULL ? AUTOMATION_EXIT_DONE : AUTOMATION_EXIT_FAILED;
}

static gint
thread_cli_export(AiThreadRecord *record)
{
	AiThread               *thread = ai_thread_record_get_thread(record);
	g_autoptr(AiTranscript) transcript = ai_transcript_new();
	g_autoptr(GError)       error = NULL;
	g_autofree gchar       *text = NULL;
	AiExportFormat          format = AI_EXPORT_FORMAT_ORG;
	guint                   i;

	if (g_strcmp0(thread_opt_format, "json") == 0 || (thread_opt_json && thread_opt_format == NULL))
		text = ai_thread_record_dup_json(record, TRUE);
	else
	{
		if (thread_opt_format != NULL && !ai_export_format_from_string(thread_opt_format, &format))
			return automation_cli_usage("--format is org, markdown, text or json");

		for (i = 0; i < ai_thread_get_n_blocks(thread); i++)
		{
			g_autoptr(AiViewBlock) block = ai_thread_dup_view_block(thread, i);

			if (block != NULL)
				ai_transcript_append(transcript, block);
		}

		text = ai_transcript_export(transcript, format);
	}

	if (thread_opt_output == NULL)
	{
		g_print("%s%s", text, g_str_has_suffix(text, "\n") ? "" : "\n");
		return AUTOMATION_EXIT_DONE;
	}

	/* Not over a file that is there: an export is not worth one. */
	{
		g_autoptr(GFile)             file = g_file_new_for_path(thread_opt_output);
		g_autoptr(GFileOutputStream) stream = g_file_create(file, G_FILE_CREATE_PRIVATE, NULL, &error);

		if (stream == NULL ||
		    !g_output_stream_write_all(G_OUTPUT_STREAM(stream), text, strlen(text), NULL, NULL, &error) ||
		    !g_output_stream_close(G_OUTPUT_STREAM(stream), NULL, &error))
			return automation_cli_fail(error);
	}

	return AUTOMATION_EXIT_DONE;
}

static gint
thread_cli_list(void)
{
	GList            *records = ai_thread_record_list(thread_opt_store, NULL);
	g_autoptr(GString) json = g_string_new("{\"schema_version\":1,\"threads\":[");
	gint64            now = g_get_real_time();
	guint             shown = 0;
	GList            *l;

	for (l = records; l != NULL; l = l->next)
	{
		g_autoptr(AiThreadRecord) record = NULL;
		gboolean                  away;

		/* The record alone cannot say that its process has died. */
		record = ai_thread_peek(thread_opt_store, ai_thread_record_get_id(l->data), now, NULL);

		if (record == NULL)
			continue;

		away = ai_thread_get_lifecycle(ai_thread_record_get_thread(record), now) >= AI_THREAD_SNOOZED;

		if (away && !thread_opt_all)
			continue;

		if (thread_opt_json)
		{
			g_autofree gchar *one = ai_thread_record_dup_json(record, FALSE);

			g_string_append_printf(json, "%s%s", shown > 0 ? "," : "", one);
		}
		else
		{
			g_autofree gchar *line = ai_thread_record_dup_line(record, now);

			g_print("%s\n", line);
		}

		shown++;
	}

	g_list_free_full(records, g_object_unref);

	if (thread_opt_json)
	{
		g_string_append(json, "]}");
		automation_cli_print_json(json->str);
	}
	else if (shown == 0)
		g_print("No threads.%s\n", thread_opt_all ? "" : " Ones you put away are in `ai thread list --all`.");

	return AUTOMATION_EXIT_DONE;
}

static gint
thread_cli_configure(const gchar *id)
{
	g_autoptr(GPtrArray) pairs = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError)    error = NULL;
	guint                i;

	if (!thread_cli_settings(pairs))
		return AUTOMATION_EXIT_USAGE;

	if (pairs->len == 0)
		return automation_cli_usage("configure needs one of --provider, --model, --permission, --title, --max-turns, "
		                            "--max-time, --max-wait, --max-cost or --resume-at-reset");

	for (i = 0; i + 1 < pairs->len; i += 2)
	{
		if (!ai_thread_configure(thread_opt_store, id, pairs->pdata[i], pairs->pdata[i + 1], g_get_real_time(), &error))
			return automation_cli_fail(error);
	}

	if (!thread_opt_json)
		g_print("Thread %.8s changed%s.\n", id,
		        ai_thread_is_running(thread_opt_store, id) ? ", from its next message on" : "");

	return AUTOMATION_EXIT_DONE;
}

/* Whether @pid is still the process of thread @id, and not a new one
 * that got its number. */
static gboolean
thread_cli_is_runner(gint64 pid, const gchar *id)
{
	g_autofree gchar *path = g_strdup_printf("/proc/%" G_GINT64_FORMAT "/cmdline", pid);
	g_autofree gchar *words = NULL;
	gsize             length = 0;
	gsize             i;

	if (pid <= 1 || !g_file_get_contents(path, &words, &length, NULL))
		return FALSE;

	for (i = 0; i < length; i++)
	{
		if ((i == 0 || words[i - 1] == '\0') && g_strcmp0(words + i, id) == 0)
			return TRUE;
	}

	return FALSE;
}

static gboolean
thread_cli_gone(const gchar *id, guint seconds)
{
	gint64 until = g_get_monotonic_time() + (gint64)seconds * G_USEC_PER_SEC;

	while (ai_thread_is_running(thread_opt_store, id))
	{
		if (g_get_monotonic_time() > until)
			return FALSE;

		g_usleep(100 * 1000);
	}

	return TRUE;
}

static gint
thread_cli_stop(const gchar *id)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GError)         error = NULL;
	gint64                    pid = 0;

	if (!ai_thread_is_running(thread_opt_store, id))
	{
		g_print("Thread %.8s is not running.\n", id);
		return AUTOMATION_EXIT_DONE;
	}

	if (!ai_thread_post(thread_opt_store, id, AI_THREAD_POST_STOP, NULL, g_get_real_time(), &error))
		return automation_cli_fail(error);

	if (!thread_cli_gone(id, 15))
	{
		/* It is in something that does not return to its loop: a tool of
		 * ours that is still running. Its process group goes instead. */
		record = ai_thread_record_load(thread_opt_store, id, &error);

		if (record == NULL)
			return automation_cli_fail(error);

		g_object_get(record, "pid", &pid, NULL);

		if (thread_cli_is_runner(pid, id))
			kill((pid_t)-pid, SIGTERM);

		if (!thread_cli_gone(id, 5) && thread_cli_is_runner(pid, id))
			kill((pid_t)-pid, SIGKILL);

		if (!thread_cli_gone(id, 5))
		{
			g_printerr("ai: thread %.8s did not stop\n", id);
			return AUTOMATION_EXIT_FAILED;
		}
	}

	g_print("Thread %.8s stopped.\n", id);
	return AUTOMATION_EXIT_DONE;
}

static gint
thread_cli_run_detached(const gchar *id)
{
	g_autoptr(AiThreadRunner) runner = ai_thread_runner_new(thread_opt_store, id);
	g_autoptr(GError)         error = NULL;

	if (runner == NULL)
		return AUTOMATION_EXIT_USAGE;

	g_object_set(runner, "handle-signals", TRUE, NULL);

	/* Standard error is the thread's log. */
	return ai_thread_runner_run(runner, NULL, &error) ? AUTOMATION_EXIT_DONE : automation_cli_fail(error);
}

static gint
thread_cli_dispatch(gint argc, gchar **argv)
{
	const gchar              *verb = argc > 1 ? argv[1] : "list";
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *text = NULL;
	const gchar              *id;
	gboolean                  sends;
	static const gchar *const VERBS[] = {
		"start", "send", "wait", "show", "list", "search", "export", "configure", "answer", "settle", "reopen",
		"stop", "rm", "restore", "run-detached", NULL
	};

	/* Before the id is looked up, or a typo blames the id. */
	if (!g_strv_contains(VERBS, verb))
	{
		g_printerr("ai: `ai thread %s` is not a command. See `ai thread --help`.\n", verb);
		return AUTOMATION_EXIT_USAGE;
	}

	if (g_str_equal(verb, "start"))
		return thread_cli_start(argc - 2, argv + 2);

	if (g_str_equal(verb, "list"))
		return argc > 2 ? automation_cli_usage("list takes no argument") : thread_cli_list();

	if (g_str_equal(verb, "search"))
		return argc == 3 ? thread_cli_search(argv[2]) : automation_cli_usage("search takes one query (quote it)");

	sends = g_str_equal(verb, "send");

	if (thread_opt_attach != NULL && !sends)
		return automation_cli_usage("--attach goes with start or send");

	if (g_str_equal(verb, "answer") ? argc < 4 : argc != (sends ? 4 : 3))
	{
		g_printerr("ai: `ai thread %s` %s. See `ai thread --help`.\n", verb,
		           sends ? "needs an id and a text (quote it)" : g_str_equal(verb, "answer")
		           ? "needs an id and the answer" : "needs one id");
		return AUTOMATION_EXIT_USAGE;
	}

	if (g_str_equal(verb, "run-detached"))
		return thread_cli_run_detached(argv[2]);

	/* It is not in the list any more, so there is no prefix to look up. */
	if (g_str_equal(verb, "restore"))
	{
		g_autoptr(AiThreadStore) store = ai_thread_store_new(thread_opt_store);

		if (!ai_thread_store_restore(store, argv[2], NULL, &error))
			return automation_cli_fail(error);

		g_print("Thread %.8s is back.\n", argv[2]);
		return AUTOMATION_EXIT_DONE;
	}

	record = ai_thread_record_find(thread_opt_store, argv[2], &error);

	if (record == NULL)
		return automation_cli_fail(error);

	id = ai_thread_record_get_id(record);

	if (g_str_equal(verb, "send"))
	{
		text = automation_cli_text(argv[3]);

		if (thread_opt_fresh && thread_opt_steer)
			return automation_cli_usage("--fresh starts a turn and --steer joins one; give one of them");

		/* The turn in progress was begun without that caution. */
		if (thread_opt_external && thread_opt_steer)
			return automation_cli_usage("--external cannot join a turn that is running");

		if (thread_opt_external &&
		    !ai_thread_configure(thread_opt_store, id, "external-input", "true", g_get_real_time(), &error))
			return automation_cli_fail(error);

		return thread_cli_post(id, thread_opt_fresh ? AI_THREAD_POST_FRESH : thread_opt_steer ? AI_THREAD_POST_STEER
		                       : AI_THREAD_POST_SEND, text);
	}

	if (g_str_equal(verb, "answer"))
		return thread_cli_answer(record, argc - 3, argv + 3);

	if (g_str_equal(verb, "export"))
		return thread_cli_export(record);

	if (g_str_equal(verb, "wait"))
		return thread_cli_wait(id);

	if (g_str_equal(verb, "show"))
	{
		g_autoptr(AiThreadRecord) now = ai_thread_peek(thread_opt_store, id, g_get_real_time(), &error);

		if (now == NULL)
			return automation_cli_fail(error);

		if (thread_opt_json)
			thread_cli_print(now, TRUE);
		else
		{
			g_autofree gchar *details = ai_thread_record_dup_details(now);
			g_autofree gchar *holder = ai_thread_dup_holder(thread_opt_store, id);

			g_print("%s", details);

			if (holder != NULL)
				g_print("  Open in     %s\n", holder);

			if (ai_thread_record_get_reply(now) != NULL)
				g_print("\n%s\n", ai_thread_record_get_reply(now));
		}

		return thread_cli_exit(now);
	}

	if (g_str_equal(verb, "configure"))
		return thread_cli_configure(id);

	if (g_str_equal(verb, "settle") || g_str_equal(verb, "reopen"))
	{
		gboolean settle = g_str_equal(verb, "settle");

		if (!ai_thread_configure(thread_opt_store, id, "settled", settle ? "true" : "false", g_get_real_time(), &error))
			return automation_cli_fail(error);

		g_print("Thread %.8s %s.\n", id, settle ? "settled" : "reopened");

		if (settle)
			thread_cli_settled(id);

		return AUTOMATION_EXIT_DONE;
	}

	if (g_str_equal(verb, "stop"))
		return thread_cli_stop(id);

	/* rm */
	{
		g_autofree gchar *notice = NULL;

		if (!ai_thread_remove(thread_opt_store, id, &notice, &error))
			return automation_cli_fail(error);

		g_print("Thread %.8s is in the trash; `ai thread restore %s` brings it back.%s%s\n", id, id,
		        notice != NULL ? " " : "", notice != NULL ? notice : "");
	}

	return AUTOMATION_EXIT_DONE;
}

static gint
thread_cli_main(gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) context = g_option_context_new("COMMAND - run threads without a window");
	g_autoptr(GError)         error = NULL;

	g_set_prgname("ai thread");
	g_option_context_add_main_entries(context, thread_cli_entries, NULL);
	g_option_context_set_summary(context, THREAD_CLI_SUMMARY);
	g_option_context_set_description(context, THREAD_CLI_EXAMPLES);

	if (!g_option_context_parse(context, &argc, &argv, &error))
		return automation_cli_usage(error->message);

	if (thread_opt_license)
	{
		automation_cli_license();
		return AUTOMATION_EXIT_DONE;
	}

	return thread_cli_dispatch(argc, argv);
}

#endif /* AI_THREAD_CLI_H */
