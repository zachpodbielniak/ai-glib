/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * ai-schedule-cli.h - `ai schedule ...`
 *
 * Schedules from a shell, and the program that runs them. The rules, the
 * words and the files are the library's (src/automation/ai-schedule*);
 * this reads arguments and prints.
 *
 * Nothing here talks to systemd. `units` prints unit files, `units
 * --install` writes them, and the command that starts them is printed for
 * the person to run.
 */
#ifndef AI_SCHEDULE_CLI_H
#define AI_SCHEDULE_CLI_H

#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <glib-unix.h>

#include <ai-glib.h>
#include <json-glib/json-glib.h>

#include "ai-thread-cli.h"

#define SCHEDULE_DEFAULT_PORT 8377

static gchar   *schedule_opt_directory = NULL;
static gchar   *schedule_opt_when = NULL;
static gchar   *schedule_opt_prompt = NULL;
static gchar   *schedule_opt_name = NULL;
static gchar   *schedule_opt_zone = NULL;
static gchar   *schedule_opt_cwd = NULL;
static gchar   *schedule_opt_provider = NULL;
static gchar   *schedule_opt_model = NULL;
static gchar   *schedule_opt_permission = NULL;
static gchar   *schedule_opt_missed = NULL;
static gchar   *schedule_opt_thread = NULL;
static gchar   *schedule_opt_watch = NULL;
static gint     schedule_opt_max_turns = 0;
static gchar   *schedule_opt_max_time = NULL;
static gchar   *schedule_opt_max_cost = NULL;
static gboolean schedule_opt_worktree = FALSE;
static gboolean schedule_opt_no_worktree = FALSE;
static gchar  **schedule_opt_filters = NULL;
static gchar   *schedule_opt_dedupe = NULL;
static gchar   *schedule_opt_signature_header = NULL;
static gint     schedule_opt_tolerance = 0;
static gchar   *schedule_opt_secret_file = NULL;
static gboolean schedule_opt_allow_network = FALSE;
static gboolean schedule_opt_resume = FALSE;
static gboolean schedule_opt_no_resume = FALSE;
static gboolean schedule_opt_no_allow_network = FALSE;
static gboolean schedule_opt_unsigned = FALSE;
static gchar   *schedule_opt_webhooks = NULL;
static gboolean schedule_opt_notify = FALSE;
static gboolean schedule_opt_notify_content = FALSE;
static gchar   *schedule_opt_notify_command = NULL;
static gboolean schedule_opt_once = FALSE;
static gboolean schedule_opt_timers = FALSE;
static gboolean schedule_opt_install = FALSE;
static gint     schedule_opt_count = 5;
static gboolean schedule_opt_json = FALSE;
static gboolean schedule_opt_license = FALSE;

static GOptionEntry schedule_cli_entries[] = {
	{ "when", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_when, "edit: a new time", "WHEN" },
	{ "prompt", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_prompt, "edit: a new prompt, or - for standard input", "TEXT" },
	{ "name", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_name, "A short label", "TEXT" },
	{ "time-zone", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_zone, "Read the time in this zone (default: this machine's)",
	  "ZONE" },
	{ "cwd", 'C', 0, G_OPTION_ARG_FILENAME, &schedule_opt_cwd, "Where runs work (default: here)", "DIR" },
	{ "provider", 'p', 0, G_OPTION_ARG_STRING, &schedule_opt_provider, "Provider (default: the saved one)", "NAME" },
	{ "model", 'm', 0, G_OPTION_ARG_STRING, &schedule_opt_model, "Model", "ID" },
	{ "permission", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_permission,
	  "supervised (default), accept-edits, auto, full-access or plan", "MODE" },
	{ "missed", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_missed,
	  "A slot nothing was there to run: catch-up once (default) or skip it", "POLICY" },
	{ "thread", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_thread,
	  "new (default) for every run, same to continue one, or a thread's id to continue", "WHICH" },
	{ "worktree", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_worktree, "Give each new thread a git worktree", NULL },
	{ "no-worktree", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_no_worktree, "edit: no longer", NULL },
	{ "max-turns", 0, 0, G_OPTION_ARG_INT, &schedule_opt_max_turns, "Model steps per run (default 50)", "N" },
	{ "max-time", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_max_time, "Working time per run (default 1h)", "SPAN" },
	{ "max-cost", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_max_cost,
	  "US dollars per run, where the provider reports its cost (default: no bound)", "USD" },
	{ "resume-at-reset", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_resume,
	  "A run that stops at a usage limit goes on by itself, once, when it is over", NULL },
	{ "no-resume-at-reset", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_no_resume, "edit: no longer", NULL },
	{ "allow-network", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_allow_network,
	  "A run started by a webhook or a pull request keeps --permission; without this it asks before commands, the "
	  "network and other directories", NULL },
	{ "no-allow-network", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_no_allow_network, "edit: no longer", NULL },
	{ "watch", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_watch,
	  "Also run when this pull or merge request changes; \"\" to stop", "URL" },
	{ "filter", 0, 0, G_OPTION_ARG_STRING_ARRAY, &schedule_opt_filters,
	  "Webhook: run only when this holds, e.g. body.action=opened; repeatable", "COND" },
	{ "dedupe", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_dedupe,
	  "Webhook: what names a delivery, header:NAME or body.path", "WHERE" },
	{ "signature-header", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_signature_header,
	  "Webhook: the signature's header (default X-Hub-Signature-256)", "NAME" },
	{ "signature-tolerance", 0, 0, G_OPTION_ARG_INT, &schedule_opt_tolerance,
	  "Webhook: how old a signed time may be, where the sender signs one (Stripe, Slack; default 300)", "SECONDS" },
	{ "secret-file", 0, 0, G_OPTION_ARG_FILENAME, &schedule_opt_secret_file,
	  "hook enable: read the signing secret here, or - (default: make one)", "FILE" },
	{ "unsigned", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_unsigned,
	  "hook enable: accept the address alone, on loopback only", NULL },
	{ "webhooks", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_webhooks,
	  "run: take webhooks on this port, on loopback unless an address is given", "[ADDRESS:]PORT" },
	{ "notify", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_notify, "run: desktop notifications", NULL },
	{ "notify-command", 0, 0, G_OPTION_ARG_STRING, &schedule_opt_notify_command,
	  "run: start this with a kind and a title as arguments (default: notifications.command)", "CMD" },
	{ "notify-content", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_notify_content,
	  "run: notifications say what was said too", NULL },
	{ "once", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_once, "run: start what is due, wait for it, and end", NULL },
	{ "timers", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_timers, "units: a timer per schedule instead of one service", NULL },
	{ "install", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_install, "units: write the files; nothing is started", NULL },
	{ "count", 'n', 0, G_OPTION_ARG_INT, &schedule_opt_count, "next: how many (default 5)", "N" },
	{ "json", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_json, "Print JSON", NULL },
	{ "directory", 0, 0, G_OPTION_ARG_FILENAME, &schedule_opt_directory, "Another schedule store", "DIR" },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &schedule_opt_license, "Print the licence", NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const gchar SCHEDULE_CLI_COMMANDS[] =
	"Runs prompts at a time, or when something happens, with no session open.\n"
	"\n"
	"  add WHEN PROMPT       a new schedule (quote both; PROMPT can be - for stdin)\n"
	"  list                  every schedule, the next to run first\n"
	"  show ID               everything about it\n"
	"  edit ID               change --when, --prompt or any setting\n"
	"  pause ID, resume ID   keep it without running it, and run it again\n"
	"  now ID                run it once as soon as it is free, even when paused\n"
	"  next ID               the slots to come\n"
	"  history ID            how its runs went\n"
	"  hook ID enable        a webhook address for it; also show, disable, deliveries\n"
	"  rm ID                 delete it; threads it made stay\n"
	"  run [ID]              run schedules in the foreground (Ctrl+C ends it)\n"
	"  units                 print systemd user units that do that\n"
	"\n"
	"WHEN is one of:\n";

static const gchar SCHEDULE_CLI_RULES[] =
	"\n"
	"Times are read in the schedule's zone. A time the clocks skip runs when it would\n"
	"have been without the change; one that comes twice runs the first time. One\n"
	"schedule never runs twice at once.\n"
	"\n"
	"Each run is a thread (see `ai thread --help`). It is supervised unless you write\n"
	"another --permission: when it needs an approval or asks something it waits for\n"
	"`ai thread answer`. A run that a webhook or a pull request starts has somebody\n"
	"else's text in it, which could tell it to send your files somewhere. It asks\n"
	"before it runs a command, fetches a page or reads outside its directory, unless\n"
	"you write --allow-network.";

static const gchar SCHEDULE_CLI_EXAMPLES[] =
	"Exit status: 0 fine, 1 failed, 2 (run --once) a run is waiting for you, 64 usage.\n"
	"\n"
	"Examples:\n"
	"  ai schedule add \"weekdays 08:30\" \"summarise what changed in this repo since yesterday\"\n"
	"  ai schedule add \"cron */30 9-17 * * mon-fri\" \"check the build\" --missed skip\n"
	"  ai schedule add event \"address this\" --watch https://github.com/me/app/pull/7 \\\n"
	"      --thread same --permission accept-edits\n"
	"  ai schedule add event \"triage issue {{body.issue.title}}\" --filter body.action=opened\n"
	"  ai schedule hook 3f2a enable\n"
	"  ai schedule run --webhooks 8377 --notify\n"
	"  ai schedule units --install\n";

static AiScheduler *
schedule_cli_scheduler(void)
{
	return ai_scheduler_new(schedule_opt_directory);
}

/* Every setting given on the command line, onto @schedule. */
static gboolean
schedule_cli_apply(AiSchedule *schedule, gint64 now, GError **error)
{
	gint64 duration = 0;
	gint64 cost = -1;

	/* The zone first: the time is read in it. */
	if (schedule_opt_zone != NULL && !ai_schedule_set_time_zone(schedule, schedule_opt_zone, now, error))
		return FALSE;

	if (schedule_opt_when != NULL && !ai_schedule_set_when(schedule, schedule_opt_when, now, error))
		return FALSE;

	if (schedule_opt_permission != NULL && !ai_schedule_set_permission(schedule, schedule_opt_permission, error))
		return FALSE;

	if ((schedule_opt_max_time != NULL && (duration = automation_cli_span(schedule_opt_max_time)) == 0) ||
	    (schedule_opt_max_cost != NULL && (cost = automation_cli_cost(schedule_opt_max_cost)) < 0) ||
	    schedule_opt_max_turns < 0)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "--max-turns needs a number, --max-time a span such as 30m, --max-cost dollars such as 2.50");
		return FALSE;
	}

	if (!ai_schedule_set_bounds(schedule, (guint)schedule_opt_max_turns, duration, cost, error))
		return FALSE;

	if (schedule_opt_name != NULL)
		g_object_set(schedule, "name", schedule_opt_name, NULL);

	if (schedule_opt_prompt != NULL)
	{
		if (schedule_opt_prompt[0] == '\0')
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "The prompt is empty.");
			return FALSE;
		}

		g_object_set(schedule, "prompt", schedule_opt_prompt, NULL);
	}

	if (schedule_opt_provider != NULL)
		g_object_set(schedule, "provider", schedule_opt_provider, NULL);

	if (schedule_opt_model != NULL)
		g_object_set(schedule, "model", schedule_opt_model, NULL);

	if (schedule_opt_cwd != NULL)
	{
		g_autofree gchar *directory = g_canonicalize_filename(schedule_opt_cwd, NULL);

		if (!g_file_test(directory, G_FILE_TEST_IS_DIR))
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "%s is not a directory", directory);
			return FALSE;
		}

		g_object_set(schedule, "directory", directory, NULL);
	}

	if (schedule_opt_worktree || schedule_opt_no_worktree)
		g_object_set(schedule, "worktree", schedule_opt_worktree, NULL);

	if (schedule_opt_allow_network || schedule_opt_no_allow_network)
		g_object_set(schedule, "allow-network", schedule_opt_allow_network, NULL);

	if (schedule_opt_resume || schedule_opt_no_resume)
		g_object_set(schedule, "resume-at-reset", schedule_opt_resume, NULL);

	if (schedule_opt_tolerance != 0)
	{
		if (schedule_opt_tolerance < 10 || schedule_opt_tolerance > 86400)
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "--signature-tolerance is 10 to 86400 seconds");
			return FALSE;
		}

		g_object_set(schedule, "hook-tolerance", (guint)schedule_opt_tolerance, NULL);
	}

	if (schedule_opt_missed != NULL)
	{
		if (!g_str_equal(schedule_opt_missed, "skip") && !g_str_equal(schedule_opt_missed, "catch-up"))
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "--missed is catch-up or skip");
			return FALSE;
		}

		g_object_set(schedule, "missed", g_str_equal(schedule_opt_missed, "skip") ? AI_SCHEDULE_MISSED_SKIP
		             : AI_SCHEDULE_MISSED_CATCH_UP, NULL);
	}

	if (schedule_opt_thread != NULL)
	{
		if (g_str_equal(schedule_opt_thread, "new"))
			g_object_set(schedule, "target", AI_SCHEDULE_TARGET_NEW, "thread-id", NULL, NULL);
		else if (g_str_equal(schedule_opt_thread, "same"))
			g_object_set(schedule, "target", AI_SCHEDULE_TARGET_SAME, NULL);
		else
		{
			g_autoptr(AiThreadRecord) record = ai_thread_record_find(NULL, schedule_opt_thread, error);

			if (record == NULL)
				return FALSE;

			g_object_set(schedule, "target", AI_SCHEDULE_TARGET_SAME, "thread-id", ai_thread_record_get_id(record), NULL);
		}
	}

	if (schedule_opt_watch != NULL)
	{
		g_autoptr(AiWatch) watch = NULL;

		if (schedule_opt_watch[0] != '\0' && (watch = ai_watch_new(schedule_opt_watch, error)) == NULL)
			return FALSE;

		g_object_set(schedule, "watch-url", watch != NULL ? ai_watch_get_url(watch) : NULL, NULL);
	}

	if (schedule_opt_filters != NULL)
	{
		const gchar *const *filters = (const gchar *const *)schedule_opt_filters;
		const gchar *const  none[] = { NULL };

		/* One empty condition takes them all away. */
		if (!ai_schedule_set_hook_filters(schedule, filters[0][0] == '\0' ? none : filters, error))
			return FALSE;
	}

	if (schedule_opt_dedupe != NULL)
		g_object_set(schedule, "hook-dedupe", schedule_opt_dedupe, NULL);

	if (schedule_opt_signature_header != NULL)
		g_object_set(schedule, "hook-signature-header", schedule_opt_signature_header, NULL);

	return TRUE;
}

static void
schedule_cli_print(AiSchedule *schedule)
{
	gint64            now = g_get_real_time();
	g_autofree gchar *text = NULL;

	if (schedule_opt_json)
	{
		g_autofree gchar *json = ai_schedule_dup_json(schedule, now);

		text = g_strdup_printf("{\"schema_version\":1,\"schedule\":%s}", json);
		automation_cli_print_json(text);
		return;
	}

	text = ai_schedule_dup_details(schedule, now);
	g_print("%s", text);
}

/* A schedule nobody runs looks exactly like one that works. */
static void
schedule_cli_say_runner(AiScheduler *scheduler)
{
	if (ai_loop_schedule_is_disabled())
		g_printerr("note: AI_LOOP_DISABLE is set, so nothing runs.\n");
	else if (!ai_scheduler_is_claimed(scheduler))
		g_printerr("note: no `ai schedule run` is active. Start one, or see `ai schedule units`.\n");
}

static gint
schedule_cli_add(AiScheduler *scheduler, gint argc, gchar **argv)
{
	g_autoptr(AiSchedule) schedule = NULL;
	g_autoptr(GError)     error = NULL;
	g_autofree gchar     *prompt = NULL;

	if (argc != 2)
		return automation_cli_usage("add takes a time and a prompt: ai schedule add \"daily 09:00\" \"...\"");

	prompt = automation_cli_text(argv[1]);

	if (prompt[0] == '\0')
		return automation_cli_usage("the prompt is empty");

	schedule = ai_schedule_new(prompt);
	g_free(schedule_opt_when);
	schedule_opt_when = g_strdup(argv[0]);

	if (schedule_opt_cwd == NULL)
		schedule_opt_cwd = g_get_current_dir();

	if (!schedule_cli_apply(schedule, g_get_real_time(), &error))
		return automation_cli_usage(error->message);

	if (!ai_scheduler_save(scheduler, schedule, &error))
		return automation_cli_fail(error);

	schedule_cli_print(schedule);
	schedule_cli_say_runner(scheduler);
	return AUTOMATION_EXIT_DONE;
}

static gint
schedule_cli_list(AiScheduler *scheduler)
{
	GList             *schedules = ai_scheduler_list(scheduler, NULL);
	g_autoptr(GString) json = g_string_new("{\"schema_version\":1,\"schedules\":[");
	gint64             now = g_get_real_time();
	GList             *l;

	for (l = schedules; l != NULL; l = l->next)
	{
		if (schedule_opt_json)
		{
			g_autofree gchar *one = ai_schedule_dup_json(l->data, now);

			g_string_append_printf(json, "%s%s", l != schedules ? "," : "", one);
		}
		else
		{
			g_autofree gchar *line = ai_schedule_dup_line(l->data, now);

			g_print("%s\n", line);
		}
	}

	if (schedule_opt_json)
	{
		g_string_append_printf(json, "],\"runner\":%s}", ai_scheduler_is_claimed(scheduler) ? "true" : "false");
		automation_cli_print_json(json->str);
	}
	else if (schedules == NULL)
		g_print("No schedules. Make one with `ai schedule add`.\n");
	else
		schedule_cli_say_runner(scheduler);

	g_list_free_full(schedules, g_object_unref);
	return AUTOMATION_EXIT_DONE;
}

static gint
schedule_cli_edit(AiScheduler *scheduler, const gchar *id)
{
	g_autoptr(GError) error = NULL;
	guint             attempt;

	if (g_strcmp0(schedule_opt_prompt, "-") == 0)
	{
		gchar *text = automation_cli_text("-");

		g_free(schedule_opt_prompt);
		schedule_opt_prompt = text;
	}

	/* A run can start between reading it and writing it; then the change
	 * is made on what is there now. */
	for (attempt = 0; attempt < 5; attempt++)
	{
		g_autoptr(AiSchedule) schedule = NULL;

		g_clear_error(&error);
		schedule = ai_scheduler_find(scheduler, id, &error);

		if (schedule == NULL)
			return automation_cli_fail(error);

		if (!schedule_cli_apply(schedule, g_get_real_time(), &error))
			return automation_cli_usage(error->message);

		if (ai_scheduler_save(scheduler, schedule, &error))
		{
			schedule_cli_print(schedule);
			return AUTOMATION_EXIT_DONE;
		}

		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
			break;
	}

	return automation_cli_fail(error);
}

static gint
schedule_cli_next(AiSchedule *schedule)
{
	g_autoptr(GTimeZone) zone = g_time_zone_new_identifier(ai_schedule_get_time_zone(schedule));
	g_autoptr(GString)   json = g_string_new("{\"schema_version\":1,\"next_us\":[");
	gint64               at = g_get_real_time();
	gint                 i;

	for (i = 0; i < CLAMP(schedule_opt_count, 1, 1000); i++)
	{
		g_autoptr(GDateTime) utc = NULL;
		g_autoptr(GDateTime) local = NULL;
		g_autofree gchar    *text = NULL;

		at = ai_schedule_compute_next(schedule, at);

		if (at == 0)
			break;

		g_string_append_printf(json, "%s%" G_GINT64_FORMAT, i > 0 ? "," : "", at);
		utc = g_date_time_new_from_unix_utc(at / G_USEC_PER_SEC);
		local = g_date_time_to_timezone(utc, zone);
		text = g_date_time_format(local, "%a %Y-%m-%d %H:%M:%S %Z");

		if (!schedule_opt_json)
			g_print("%s\n", text);
	}

	if (schedule_opt_json)
	{
		g_string_append(json, "]}");
		automation_cli_print_json(json->str);
	}
	else if (i == 0)
		g_print("None: it waits for an event, or its time has passed.\n");

	return AUTOMATION_EXIT_DONE;
}

static gint
schedule_cli_history(AiSchedule *schedule)
{
	const gchar       *trigger;
	const gchar       *thread_id;
	const gchar       *detail;
	gint64             started;
	AiScheduleOutcome  outcome;
	guint              i;

	if (schedule_opt_json)
	{
		schedule_cli_print(schedule);
		return AUTOMATION_EXIT_DONE;
	}

	for (i = 0; ai_schedule_get_run(schedule, i, NULL, &trigger, NULL, &started, NULL, &outcome, &thread_id, &detail); i++)
	{
		g_autoptr(GDateTime) utc = g_date_time_new_from_unix_utc(started / G_USEC_PER_SEC);
		g_autoptr(GDateTime) local = g_date_time_to_local(utc);
		g_autofree gchar    *at = g_date_time_format(local, "%Y-%m-%d %H:%M:%S");

		g_print("%s  %-9s  %-12s  %-8.8s  %s\n", at, ai_schedule_outcome_to_string(outcome), trigger,
		        thread_id != NULL ? thread_id : "", detail != NULL ? detail : "");
	}

	if (i == 0)
		g_print("It has not run yet.\n");

	return AUTOMATION_EXIT_DONE;
}

static gchar *
schedule_cli_secret(GError **error)
{
	g_autofree gchar *text = NULL;

	if (schedule_opt_secret_file == NULL)
		return ai_schedule_new_hook_secret();

	if (g_str_equal(schedule_opt_secret_file, "-"))
		return automation_cli_text("-");

	if (!g_file_get_contents(schedule_opt_secret_file, &text, NULL, error))
		return NULL;

	return g_strchomp(g_steal_pointer(&text));
}

static gint
schedule_cli_hook(AiScheduler *scheduler, const gchar *id, const gchar *action)
{
	g_autoptr(AiSchedule) schedule = NULL;
	g_autoptr(AiWebhooks) server = ai_webhooks_new(scheduler);
	g_autoptr(GError)     error = NULL;
	g_autofree gchar     *token = NULL;
	g_autofree gchar     *secret = NULL;
	g_autofree gchar     *url = NULL;
	g_autofree gchar     *name = NULL;
	guint                 attempt;

	if (g_str_equal(action, "deliveries"))
	{
		g_autofree gchar *deliveries = ai_webhooks_dup_deliveries(scheduler, id, &error);

		if (deliveries == NULL)
			return automation_cli_fail(error);

		automation_cli_print_json(deliveries);
		return AUTOMATION_EXIT_DONE;
	}

	if (!g_str_equal(action, "enable") && !g_str_equal(action, "disable") && !g_str_equal(action, "show"))
		return automation_cli_usage("hook takes enable, show, disable or deliveries");

	if (g_str_equal(action, "enable") && !schedule_opt_unsigned && (secret = schedule_cli_secret(&error)) == NULL)
		return automation_cli_fail(error);

	for (attempt = 0; attempt < 5; attempt++)
	{
		g_clear_object(&schedule);
		g_clear_error(&error);
		schedule = ai_scheduler_find(scheduler, id, &error);

		if (schedule == NULL)
			return automation_cli_fail(error);

		if (g_str_equal(action, "show"))
			break;

		if (g_str_equal(action, "disable"))
			ai_schedule_disable_hook(schedule);
		else if (!ai_schedule_enable_hook(schedule, secret, &error) || !schedule_cli_apply(schedule, g_get_real_time(), &error))
			return automation_cli_usage(error->message);

		if (ai_scheduler_save(scheduler, schedule, &error))
			break;

		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
			return automation_cli_fail(error);
	}

	if (error != NULL)
		return automation_cli_fail(error);

	g_object_get(schedule, "hook-token", &token, "hook-signature-header", &name, NULL);

	if (token == NULL)
	{
		g_print("Schedule %s has no webhook.\n", ai_schedule_get_id(schedule));
		return AUTOMATION_EXIT_DONE;
	}

	g_object_set(server, "port", SCHEDULE_DEFAULT_PORT, NULL);
	url = ai_webhooks_dup_url(server, token);
	g_print("%s\n", url);
	g_printerr("The address is a secret. It answers while `ai schedule run --webhooks %d` runs; put your own\n"
	           "host and port in it when that is not where you listen.\n", SCHEDULE_DEFAULT_PORT);

	/* Shown once, here. `show` says only that there is one. */
	if (secret != NULL)
		g_printerr("Signing secret (HMAC-SHA256 of the body, in %s): %s\n", name, secret);

	return AUTOMATION_EXIT_DONE;
}

/* ---------------------------------------------------------------- */
/* run                                                               */
/* ---------------------------------------------------------------- */

typedef struct
{
	GMainLoop  *loop;
	AiNotifier *notifier;
	gboolean    failed;
	gboolean    waiting;
} ScheduleRun;

static void
schedule_cli_log(const gchar *format, ...) G_GNUC_PRINTF(1, 2);

static void
schedule_cli_log(const gchar *format, ...)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar    *at = g_date_time_format(now, "%Y-%m-%d %H:%M:%S");
	g_autofree gchar    *text = NULL;
	va_list              args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	g_print("%s  %s\n", at, text);
	fflush(stdout);
}

static void
schedule_cli_on_started(AiScheduler *scheduler, const gchar *id, const gchar *label, const gchar *run_id,
                        const gchar *thread_id, gpointer user_data)
{
	(void)scheduler;
	(void)run_id;
	(void)user_data;
	schedule_cli_log("%s  %s: started, thread %.8s", id, label, thread_id);
}

static void
schedule_cli_on_changed(AiScheduler *scheduler, const gchar *id, const gchar *label, const gchar *run_id,
                        AiScheduleOutcome outcome, const gchar *detail, gpointer user_data)
{
	ScheduleRun *run = user_data;
	gint64       now = g_get_real_time();

	(void)scheduler;
	(void)run_id;
	schedule_cli_log("%s  %s: %s%s%s", id, label, ai_schedule_outcome_to_string(outcome), detail != NULL ? ": " : "",
	                 detail != NULL ? detail : "");

	if (outcome == AI_SCHEDULE_OUTCOME_FAILED)
		run->failed = TRUE;

	if (outcome == AI_SCHEDULE_OUTCOME_NEEDS_YOU)
		run->waiting = TRUE;

	if (run->notifier == NULL)
		return;

	if (outcome == AI_SCHEDULE_OUTCOME_NEEDS_YOU)
		ai_notifier_notify(run->notifier, AI_NOTIFY_KIND_NEEDS_YOU, id, label, detail, now);
	else if (outcome == AI_SCHEDULE_OUTCOME_FAILED)
		ai_notifier_notify(run->notifier, AI_NOTIFY_KIND_FAILED, id, label, detail, now);
	else if (outcome == AI_SCHEDULE_OUTCOME_DONE)
		ai_notifier_notify(run->notifier, AI_NOTIFY_KIND_FINISHED, id, label, detail, now);
	else if (outcome == AI_SCHEDULE_OUTCOME_RUNNING)
		ai_notifier_withdraw(run->notifier, id);    /* somebody answered */
}

static void
schedule_cli_on_notice(AiScheduler *scheduler, const gchar *text, gpointer user_data)
{
	(void)scheduler;
	(void)user_data;
	schedule_cli_log("%s", text);
}

static void
schedule_cli_on_delivery(AiWebhooks *server, const gchar *id, const gchar *outcome, gpointer user_data)
{
	(void)server;
	(void)user_data;
	schedule_cli_log("%s  webhook %s", id != NULL ? id : "--------", outcome);
}

static gboolean
schedule_cli_on_signal(gpointer user_data)
{
	g_main_loop_quit(user_data);
	return G_SOURCE_CONTINUE;
}

/* Start what is due and stay until none of it is running. Exits before
 * an answer comes: a run that needs the person goes on waiting alone. */
static gint
schedule_cli_run_once(AiScheduler *scheduler, const gchar *id)
{
	ScheduleRun       run = { NULL, NULL, FALSE, FALSE };
	g_autoptr(GError) error = NULL;

	g_signal_connect(scheduler, "run-started", G_CALLBACK(schedule_cli_on_started), &run);
	g_signal_connect(scheduler, "run-changed", G_CALLBACK(schedule_cli_on_changed), &run);
	g_signal_connect(scheduler, "notice", G_CALLBACK(schedule_cli_on_notice), &run);

	if (ai_scheduler_poll(scheduler, id, g_get_real_time(), NULL, &error) < 0)
		return automation_cli_fail(error);

	for (;;)
	{
		GList   *schedules = ai_scheduler_list(scheduler, NULL);
		GList   *l;
		gboolean busy = FALSE;

		for (l = schedules; l != NULL; l = l->next)
		{
			g_autofree gchar *status = ai_schedule_dup_status(l->data, g_get_real_time());

			if ((id == NULL || g_strcmp0(id, ai_schedule_get_id(l->data)) == 0) && g_str_equal(status, "running"))
				busy = TRUE;
		}

		g_list_free_full(schedules, g_object_unref);

		if (!busy)
			break;

		g_usleep(500 * 1000);
		ai_scheduler_poll(scheduler, id, g_get_real_time(), NULL, NULL);
	}

	return run.waiting ? AUTOMATION_EXIT_WAITING : run.failed ? AUTOMATION_EXIT_FAILED : AUTOMATION_EXIT_DONE;
}

static gboolean
schedule_cli_listen(AiWebhooks *server, GError **error)
{
	const gchar      *colon = strrchr(schedule_opt_webhooks, ':');
	const gchar      *port_text = colon != NULL ? colon + 1 : schedule_opt_webhooks;
	g_autofree gchar *address = NULL;
	guint64           port;

	if (!g_ascii_string_to_unsigned(port_text, 10, 0, 65535, &port, NULL))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "--webhooks needs [ADDRESS:]PORT");
		return FALSE;
	}

	if (colon != NULL)
	{
		address = g_strndup(schedule_opt_webhooks, (gsize)(colon - schedule_opt_webhooks));

		/* [::1]:8377 */
		if (address[0] == '[' && g_str_has_suffix(address, "]"))
		{
			address[strlen(address) - 1] = '\0';
			memmove(address, address + 1, strlen(address));
		}
	}

	g_object_set(server, "address", address, "port", (guint)port, NULL);
	return ai_webhooks_start(server, error);
}

static gint
schedule_cli_run(AiScheduler *scheduler, const gchar *id)
{
	g_autoptr(GMainLoop)  loop = NULL;
	g_autoptr(AiNotifier) notifier = NULL;
	g_autoptr(AiConfig)   config = NULL;
	g_auto(GStrv)         command = NULL;
	g_autoptr(AiWebhooks) server = NULL;
	g_autoptr(GError)     error = NULL;
	ScheduleRun           run = { NULL, NULL, FALSE, FALSE };
	guint                 interrupt;
	guint                 terminate;
	gint                  claim;

	if (schedule_opt_once)
		return schedule_cli_run_once(scheduler, id);

	if (id != NULL)
		return automation_cli_usage("run takes an id only with --once");

	claim = ai_scheduler_claim(scheduler, &error);

	if (claim < 0)
	{
		g_printerr("ai: %s\n", g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY)
		           ? "another `ai schedule run` is running these schedules" : error->message);
		return AUTOMATION_EXIT_FAILED;
	}

	config = ai_config_new();
	command = ai_config_dup_notify_command(config);

	if (schedule_opt_notify || schedule_opt_notify_command != NULL || command[0] != NULL)
	{
		notifier = ai_notifier_new();
		ai_notifier_configure(notifier, config);
		g_object_set(notifier, "app-name", "ai", "desktop", schedule_opt_notify, NULL);

		if (schedule_opt_notify_content)
			g_object_set(notifier, "include-content", TRUE, NULL);

		if (schedule_opt_notify_command != NULL &&
		    !ai_notifier_set_command(notifier, schedule_opt_notify_command, &error))
		{
			close(claim);
			return automation_cli_usage(error->message);
		}
	}

	if (schedule_opt_webhooks != NULL)
	{
		server = ai_webhooks_new(scheduler);
		g_signal_connect(server, "delivery", G_CALLBACK(schedule_cli_on_delivery), NULL);

		if (!schedule_cli_listen(server, &error))
		{
			close(claim);
			return automation_cli_fail(error);
		}

		schedule_cli_log("webhooks on port %u", ai_webhooks_get_port(server));
	}

	loop = g_main_loop_new(NULL, FALSE);
	run.loop = loop;
	run.notifier = notifier;
	g_signal_connect(scheduler, "run-started", G_CALLBACK(schedule_cli_on_started), &run);
	g_signal_connect(scheduler, "run-changed", G_CALLBACK(schedule_cli_on_changed), &run);
	g_signal_connect(scheduler, "notice", G_CALLBACK(schedule_cli_on_notice), &run);
	interrupt = g_unix_signal_add(SIGINT, schedule_cli_on_signal, loop);
	terminate = g_unix_signal_add(SIGTERM, schedule_cli_on_signal, loop);
	schedule_cli_log("running schedules from %s", ai_scheduler_get_directory(scheduler));
	ai_scheduler_start(scheduler);
	g_main_loop_run(loop);

	/* Stop, drain, then let go of what the callbacks use. */
	if (server != NULL)
		ai_webhooks_stop(server);

	ai_scheduler_stop(scheduler);

	while (ai_scheduler_is_polling(scheduler))
		g_main_context_iteration(NULL, TRUE);

	g_source_remove(interrupt);
	g_source_remove(terminate);
	g_signal_handlers_disconnect_by_data(scheduler, &run);
	close(claim);
	schedule_cli_log("stopped; runs in progress go on");
	return AUTOMATION_EXIT_DONE;
}

static gint
schedule_cli_units(AiScheduler *scheduler)
{
	g_autoptr(GHashTable) units = NULL;
	g_autoptr(GError)     error = NULL;
	g_autofree gchar     *notes = NULL;
	g_autoptr(GList)      names = NULL;
	g_autoptr(GString)    start = g_string_new(NULL);
	GList                *l;

	units = ai_scheduler_dup_units(scheduler, NULL, schedule_opt_timers, &notes, &error);

	if (units == NULL)
		return automation_cli_fail(error);

	names = g_list_sort(g_hash_table_get_keys(units), (GCompareFunc)g_strcmp0);

	if (schedule_opt_install && !ai_scheduler_install_units(units, NULL, &error))
		return automation_cli_fail(error);

	for (l = names; l != NULL; l = l->next)
	{
		if (!schedule_opt_install)
			g_print("# %s\n%s\n", (gchar *)l->data, (gchar *)g_hash_table_lookup(units, l->data));

		if (!schedule_opt_timers || g_str_has_suffix(l->data, ".timer"))
			g_string_append_printf(start, " %s", (gchar *)l->data);
	}

	if (notes != NULL)
		g_printerr("%s", notes);

	if (names == NULL)
	{
		g_printerr("There is nothing a timer could run.\n");
		return AUTOMATION_EXIT_DONE;
	}

	if (schedule_opt_install)
	{
		g_print("Written to %s/systemd/user. Nothing was started. To start:\n"
		        "  systemctl --user daemon-reload\n"
		        "  systemctl --user enable --now%s\n", g_get_user_config_dir(), start->str);
		g_print("To keep them running when you are logged out: loginctl enable-linger\n");
	}

	return AUTOMATION_EXIT_DONE;
}

static gint
schedule_cli_dispatch(gint argc, gchar **argv)
{
	const gchar           *verb = argc > 1 ? argv[1] : "list";
	g_autoptr(AiScheduler) scheduler = schedule_cli_scheduler();
	g_autoptr(AiSchedule)  schedule = NULL;
	g_autoptr(GError)      error = NULL;
	gint64                 now = g_get_real_time();
	const gchar           *id = NULL;
	static const gchar *const VERBS[] = {
		"add", "list", "show", "edit", "pause", "resume", "now", "next", "history", "hook", "rm", "run", "units", NULL
	};

	/* Before the id is looked up, or a typo blames the id. */
	if (!g_strv_contains(VERBS, verb))
	{
		g_printerr("ai: `ai schedule %s` is not a command. See `ai schedule --help`.\n", verb);
		return AUTOMATION_EXIT_USAGE;
	}

	if (g_str_equal(verb, "add"))
		return schedule_cli_add(scheduler, argc - 2, argv + 2);

	if (g_str_equal(verb, "list") && argc <= 2)
		return schedule_cli_list(scheduler);

	if (g_str_equal(verb, "units") && argc == 2)
		return schedule_cli_units(scheduler);

	if (g_str_equal(verb, "run") && argc == 2)
		return schedule_cli_run(scheduler, NULL);

	if (argc != (g_str_equal(verb, "hook") ? 4 : 3))
	{
		g_printerr("ai: `ai schedule %s` needs %s. See `ai schedule --help`.\n", verb,
		           g_str_equal(verb, "hook") ? "an id and enable, show, disable or deliveries"
		           : g_str_equal(verb, "list") || g_str_equal(verb, "units") ? "no argument" : "one id");
		return AUTOMATION_EXIT_USAGE;
	}

	schedule = ai_scheduler_find(scheduler, argv[2], &error);

	if (schedule == NULL)
		return automation_cli_fail(error);

	id = ai_schedule_get_id(schedule);

	if (g_str_equal(verb, "show"))
	{
		schedule_cli_print(schedule);
		return AUTOMATION_EXIT_DONE;
	}

	if (g_str_equal(verb, "next"))
		return schedule_cli_next(schedule);

	if (g_str_equal(verb, "history"))
		return schedule_cli_history(schedule);

	if (g_str_equal(verb, "edit"))
		return schedule_cli_edit(scheduler, id);

	if (g_str_equal(verb, "run"))
		return schedule_cli_run(scheduler, id);

	if (g_str_equal(verb, "hook"))
		return schedule_cli_hook(scheduler, id, argv[3]);

	if (g_str_equal(verb, "pause"))
	{
		if (!ai_scheduler_pause(scheduler, id, &error))
			return automation_cli_fail(error);

		g_print("Schedule %s paused.\n", id);
	}
	else if (g_str_equal(verb, "resume"))
	{
		if (!ai_scheduler_resume(scheduler, id, now, &error))
			return automation_cli_fail(error);

		g_print("Schedule %s resumed.\n", id);
	}
	else if (g_str_equal(verb, "now"))
	{
		if (!ai_scheduler_trigger(scheduler, id, "manual", NULL, now, &error))
			return automation_cli_fail(error);

		g_print("Schedule %s will run as soon as it is free.\n", id);
		schedule_cli_say_runner(scheduler);
	}
	else
	{
		if (!ai_scheduler_remove(scheduler, id, &error))
			return automation_cli_fail(error);

		g_print("Schedule %s deleted.\n", id);
	}

	return AUTOMATION_EXIT_DONE;
}

static gint
schedule_cli_main(gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) context = g_option_context_new("COMMAND - run prompts on a schedule");
	g_autoptr(GError)         error = NULL;
	g_autofree gchar         *summary = g_strconcat(SCHEDULE_CLI_COMMANDS, ai_schedule_when_help(),
	                                                SCHEDULE_CLI_RULES, NULL);

	g_set_prgname("ai schedule");
	g_option_context_add_main_entries(context, schedule_cli_entries, NULL);
	g_option_context_set_summary(context, summary);
	g_option_context_set_description(context, SCHEDULE_CLI_EXAMPLES);

	if (!g_option_context_parse(context, &argc, &argv, &error))
		return automation_cli_usage(error->message);

	if (schedule_opt_license)
	{
		automation_cli_license();
		return AUTOMATION_EXIT_DONE;
	}

	return schedule_cli_dispatch(argc, argv);
}

#endif /* AI_SCHEDULE_CLI_H */
