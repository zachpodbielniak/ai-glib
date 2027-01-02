/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * ai-usage-cli.h - `ai usage cost|tokens|limits`
 *
 * What was used, from AiUsageLedger, and what is left, from each CLI's own
 * report through AiQuotaPool. The sums, the prices and which way a
 * percentage runs are the library's; what is not known is said and never
 * printed as 0.
 */
#ifndef AI_USAGE_CLI_H
#define AI_USAGE_CLI_H

#include <string.h>

#include <ai-glib.h>

#include "core/ai-quota.h"
#include "ai-checkpoint-cli.h"

static gchar   *usage_opt_by = NULL;
static gchar   *usage_opt_since = NULL;
static gchar   *usage_opt_until = NULL;
static gboolean usage_opt_import = FALSE;
static gboolean usage_opt_csv = FALSE;
static gchar  **usage_opt_providers = NULL;
static gchar   *usage_opt_sync = NULL;
static gboolean usage_opt_json = FALSE;
static gboolean usage_opt_license = FALSE;

static GOptionEntry usage_cli_entries[] = {
	{ "by", 0, 0, G_OPTION_ARG_STRING, &usage_opt_by,
	  "cost, tokens: add up by day, provider, model, project, account, thread or none; commas for several (default model)",
	  "WHAT" },
	{ "since", 0, 0, G_OPTION_ARG_STRING, &usage_opt_since, "From this day, or this long ago (default 30d)", "WHEN" },
	{ "until", 0, 0, G_OPTION_ARG_STRING, &usage_opt_until, "Before this day", "WHEN" },
	{ "import", 0, 0, G_OPTION_ARG_NONE, &usage_opt_import,
	  "First read what Claude Code and Codex used without ai-glib, from their own transcripts", NULL },
	{ "csv", 0, 0, G_OPTION_ARG_NONE, &usage_opt_csv, "cost, tokens: print CSV", NULL },
	{ "provider", 'p', 0, G_OPTION_ARG_STRING_ARRAY, &usage_opt_providers,
	  "limits: ask this CLI; repeatable (default: claude-code and codex-cli, where installed)", "NAME" },
	{ "sync", 0, 0, G_OPTION_ARG_FILENAME, &usage_opt_sync,
	  "limits: add what other machines left in this shared directory, and leave ours", "DIR" },
	{ "json", 0, 0, G_OPTION_ARG_NONE, &usage_opt_json, "Print JSON", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &usage_opt_license, "Print the licence", NULL },
	{ NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const gchar USAGE_CLI_SUMMARY[] =
	"What the turns ai-glib ran have used, and what is left of a subscription.\n"
	"\n"
	"  cost       US dollars: what the provider said, and ~ what a price list says\n"
	"  tokens     tokens by kind\n"
	"  limits     what each CLI says is left, and when it is reset\n"
	"\n"
	"A turn on a subscription is counted at what the API would have charged, which is\n"
	"not a bill. limits starts each CLI to ask it; no model is called and no tokens\n"
	"are used. WHEN is a day such as 2026-12-31, or 12h, 7d or 4w ago.";

static const gchar USAGE_CLI_EXAMPLES[] =
	"Exit status: 0 done, 1 failed, 64 usage.\n"
	"\n"
	"Examples:\n"
	"  ai usage cost\n"
	"  ai usage cost --by day,model --since 7d\n"
	"  ai usage tokens --by project --csv > usage.csv\n"
	"  ai usage cost --import --since 2026-12-01\n"
	"  ai usage limits\n"
	"  ai usage limits -p claude-code --json\n";

static const struct
{
	const gchar *word;
	AiUsageGroup group;
} USAGE_GROUPS[] = {
	{ "day", AI_USAGE_GROUP_DAY }, { "provider", AI_USAGE_GROUP_PROVIDER }, { "model", AI_USAGE_GROUP_MODEL },
	{ "project", AI_USAGE_GROUP_PROJECT }, { "account", AI_USAGE_GROUP_ACCOUNT }, { "thread", AI_USAGE_GROUP_THREAD }
};

static gboolean
usage_cli_groups(AiUsageGroup *groups)
{
	g_auto(GStrv) words = g_strsplit(usage_opt_by != NULL ? usage_opt_by : "model", ",", -1);
	guint         i;
	guint         g;

	*groups = AI_USAGE_GROUP_NONE;

	for (i = 0; words[i] != NULL; i++)
	{
		g_strstrip(words[i]);

		for (g = 0; g < G_N_ELEMENTS(USAGE_GROUPS) && !g_str_equal(USAGE_GROUPS[g].word, words[i]); g++)
			;

		if (g < G_N_ELEMENTS(USAGE_GROUPS))
			*groups |= USAGE_GROUPS[g].group;
		else if (!g_str_equal(words[i], "none"))
			return FALSE;
	}

	return TRUE;
}

/* A day at its local midnight, or a span back from @now. -1 for neither. */
static gint64
usage_cli_when(const gchar *text, gint64 now)
{
	g_autoptr(GDateTime) day = NULL;
	gint64               span = 0;
	gint                 y, m, d;
	gchar                rest;

	if (sscanf(text, "%4d-%2d-%2d%c", &y, &m, &d, &rest) == 3)
	{
		day = g_date_time_new_local(y, m, d, 0, 0, 0);
		return day != NULL ? g_date_time_to_unix(day) * G_USEC_PER_SEC : -1;
	}

	if (g_str_has_suffix(text, "w"))
	{
		g_autofree gchar *days = g_strndup(text, strlen(text) - 1);
		guint64           weeks;

		if (g_ascii_string_to_unsigned(days, 10, 1, 5000, &weeks, NULL))
			span = (gint64)weeks * 7 * 86400 * G_USEC_PER_SEC;
	}
	else
		span = automation_cli_span(text);

	return span > 0 ? now - span : -1;
}

static gchar *
usage_cli_count(gint64 n)
{
	if (n < 0)
		return g_strdup("-");

	if (n < 10000)
		return g_strdup_printf("%" G_GINT64_FORMAT, n);

	return n < 10000000 ? g_strdup_printf("%.1fk", (gdouble)n / 1e3) : g_strdup_printf("%.1fM", (gdouble)n / 1e6);
}

/* "$1.25", "~$1.25" when a price list had a part in it, "-" for unknown. */
static gchar *
usage_cli_dollars(AiUsageSummary *summary)
{
	gint64 cost = ai_usage_summary_get_cost_micros(summary);

	return cost < 0 ? g_strdup("-")
		: g_strdup_printf("%s$%.2f", ai_usage_summary_get_estimated_micros(summary) > 0 ? "~" : "", (gdouble)cost / 1e6);
}

static gchar *
usage_cli_label(AiUsageSummary *summary, AiUsageGroup groups)
{
	g_autoptr(GString) label = g_string_new(NULL);
	guint              g;

	for (g = 0; g < G_N_ELEMENTS(USAGE_GROUPS); g++)
	{
		const gchar      *text;
		g_autofree gchar *shown = NULL;

		if ((groups & USAGE_GROUPS[g].group) == 0)
			continue;

		text = ai_usage_summary_get_label(summary, USAGE_GROUPS[g].group);

		if (text == NULL || text[0] == '\0')
			shown = g_strdup("(unknown)");
		else if (USAGE_GROUPS[g].group == AI_USAGE_GROUP_PROJECT)
			shown = ai_project_label_for_path(text);
		else
			shown = automation_cli_shown(text);

		g_string_append_printf(label, "%s%s", label->len > 0 ? "  " : "", shown);
	}

	return g_strdup(label->len > 0 ? label->str : "all");
}

/* What the two CLIs wrote down themselves. Said, as it reads their files. */
static void
usage_cli_import(AiUsageLedger *ledger)
{
	static const gchar *const NAMES[] = { "claude-code", "codex-cli" };
	guint                     i;

	for (i = 0; i < G_N_ELEMENTS(NAMES); i++)
	{
		g_autoptr(GObject) client = ai_provider_factory_new_from_string(NAMES[i], NULL, NULL);
		g_autoptr(GError)  error = NULL;
		g_autofree gchar  *root = client != NULL ? ai_cli_client_dup_native_session_root(AI_CLI_CLIENT(client)) : NULL;
		gint               n;

		if (root == NULL || !g_file_test(root, G_FILE_TEST_IS_DIR))
			continue;

		n = ai_usage_ledger_import(ledger, NAMES[i], root, NULL, NULL, &error);

		if (n < 0)
			g_printerr("ai: %s: %s\n", NAMES[i], error->message);
		else
			g_printerr("%s: %d new request%s\n", NAMES[i], n, n == 1 ? "" : "s");
	}
}

static gint
usage_cli_sums(gboolean tokens)
{
	g_autoptr(AiUsageLedger)   ledger = ai_usage_ledger_new(NULL);
	g_autoptr(AiPriceBook)     prices = ai_price_book_new_default();
	g_autolist(AiUsageSummary) sums = NULL;
	g_autoptr(GError)          error = NULL;
	AiUsageGroup               groups;
	gint64                     now = g_get_real_time();
	gint64                     since = usage_cli_when(usage_opt_since != NULL ? usage_opt_since : "30d", now);
	gint64                     until = usage_opt_until != NULL ? usage_cli_when(usage_opt_until, now) : 0;
	guint64                    unpriced = 0;
	gint                       width = 4;
	GList                     *l;

	if (!usage_cli_groups(&groups))
		return automation_cli_usage("--by takes day, provider, model, project, account, thread or none");

	if (since < 0 || until < 0)
		return automation_cli_usage("a time is a day such as 2026-12-31, or 12h, 7d or 4w ago");

	if (usage_opt_import)
		usage_cli_import(ledger);

	sums = ai_usage_ledger_summarise(ledger, prices, groups, since, until, NULL, &error);

	if (error != NULL)
		return automation_cli_fail(error);

	if (usage_opt_csv || usage_opt_json)
	{
		g_autofree gchar *text = usage_opt_csv ? ai_usage_summaries_to_csv(sums, groups)
			: ai_usage_summaries_to_json(sums, groups);

		if (usage_opt_csv)
			g_print("%s", text);
		else
			automation_cli_print_json(text);

		return AUTOMATION_EXIT_DONE;
	}

	if (sums == NULL)
	{
		g_print("Nothing was used in that time.\n");
		return AUTOMATION_EXIT_DONE;
	}

	for (l = sums; l != NULL; l = l->next)
	{
		g_autofree gchar *label = usage_cli_label(l->data, groups);

		width = MAX(width, (gint)g_utf8_strlen(label, -1));
	}

	if (tokens)
		g_print("%*s  %7s %9s %9s %9s %9s\n", -width, "", "turns", "input", "output", "cached", "stored");
	else
		g_print("%*s  %7s %10s\n", -width, "", "turns", "cost");

	for (l = sums; l != NULL; l = l->next)
	{
		AiUsageSummary   *sum = l->data;
		g_autofree gchar *label = usage_cli_label(sum, groups);
		gint              pad = width - (gint)g_utf8_strlen(label, -1);

		unpriced += ai_usage_summary_get_unpriced(sum);

		if (tokens)
		{
			g_autofree gchar *input = usage_cli_count(ai_usage_summary_get_tokens(sum, "input"));
			g_autofree gchar *output = usage_cli_count(ai_usage_summary_get_tokens(sum, "output"));
			g_autofree gchar *cached = usage_cli_count(ai_usage_summary_get_tokens(sum, "cache-read"));
			g_autofree gchar *stored = usage_cli_count(ai_usage_summary_get_tokens(sum, "cache-write"));

			g_print("%s%*s  %7" G_GUINT64_FORMAT " %9s %9s %9s %9s\n", label, pad, "", ai_usage_summary_get_turns(sum), input,
			        output, cached, stored);
		}
		else
		{
			g_autofree gchar *cost = usage_cli_dollars(sum);

			g_print("%s%*s  %7" G_GUINT64_FORMAT " %10s\n", label, pad, "", ai_usage_summary_get_turns(sum), cost);
		}
	}

	if (!tokens && unpriced > 0)
		g_print("\n%" G_GUINT64_FORMAT " turn%s with no known cost: not in the sums.\n", unpriced, unpriced == 1 ? "" : "s");

	return AUTOMATION_EXIT_DONE;
}

static gint
usage_cli_limits(void)
{
	static const gchar *const DEFAULTS[] = { "claude-code", "codex-cli", NULL };
	const gchar *const       *names = usage_opt_providers != NULL ? (const gchar *const *)usage_opt_providers : DEFAULTS;
	g_autoptr(AiQuotaPool)    pool = ai_quota_pool_new(NULL);
	g_autoptr(GDateTime)      now = g_date_time_new_now_local();
	gint64                    now_us = g_get_real_time();
	JsonBuilder              *builder = NULL;
	guint                     asked = 0;
	guint                     failed = 0;
	guint                     n;
	guint                     i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GError)      error = NULL;
		g_autoptr(GObject)     client = ai_provider_factory_new_from_string(names[i], NULL, &error);
		g_autoptr(AiCliReport) report = NULL;
		g_autofree gchar      *program = NULL;
		g_autofree gchar      *identity = NULL;

		if (client != NULL && !AI_IS_CLI_CLIENT(client))
		{
			g_printerr("ai: %s has no limits to ask for; it is not a command-line program\n", names[i]);
			failed++;
			continue;
		}

		/* One nobody named and nobody installed is not a failure. */
		if (client != NULL && usage_opt_providers == NULL)
		{
			program = ai_cli_client_resolve_executable(AI_CLI_CLIENT(client), NULL);

			if (program == NULL)
				continue;
		}

		asked++;
		report = client != NULL
			? ai_cli_client_query_report(AI_CLI_CLIENT(client), AI_CLI_REPORT_USAGE, 20, NULL, &error) : NULL;

		if (report == NULL)
		{
			g_printerr("ai: %s: %s\n", names[i], error->message);
			failed++;
			continue;
		}

		identity = ai_quota_pool_dup_identity(names[i], ai_cli_client_get_config_dir(AI_CLI_CLIENT(client)));
		ai_quota_pool_add_report(pool, report, NULL, identity);
	}

	if (usage_opt_sync != NULL)
	{
		g_autoptr(GError) error = NULL;

		if (ai_quota_pool_sync(pool, usage_opt_sync, NULL, &error) < 0)
			return automation_cli_fail(error);
	}

	n = ai_quota_pool_get_n_windows(pool, now_us);

	if (usage_opt_json)
		builder = automation_cli_document("limits");

	for (i = 0; i < n; i++)
	{
		const gchar      *provider;
		const gchar      *label;
		gdouble           remaining;
		guint             accounts, unknown;
		gint64            reset_us;
		g_autofree gchar *percent = NULL;
		g_autofree gchar *shown = NULL;
		g_autofree gchar *reset = NULL;
		g_autofree gchar *note = NULL;

		ai_quota_pool_get_window(pool, i, now_us, &provider, &label, &remaining, &accounts, &unknown, &reset_us);

		if (builder != NULL)
		{
			json_builder_begin_object(builder);
			automation_cli_add_text(builder, "provider", provider);
			automation_cli_add_text(builder, "label", label);
			json_builder_set_member_name(builder, "remaining_percent");

			if (remaining >= 0)
				json_builder_add_double_value(builder, remaining);
			else
				json_builder_add_null_value(builder);

			automation_cli_add_number(builder, "accounts", accounts);
			automation_cli_add_number(builder, "unknown_accounts", unknown);
			json_builder_set_member_name(builder, "reset_us");

			if (reset_us > 0)
				json_builder_add_int_value(builder, reset_us);
			else
				json_builder_add_null_value(builder);

			json_builder_end_object(builder);
			continue;
		}

		percent = remaining >= 0 ? ai_quota_format_percent(remaining) : NULL;
		shown = automation_cli_shown(label);

		if (reset_us > 0)
		{
			g_autofree gchar *when = automation_cli_time(reset_us);
			g_autofree gchar *left = ai_loop_format_duration(MAX(reset_us - now_us, 0));

			reset = g_strdup_printf("  reset %s, in %s", when, left);
		}

		if (accounts > 1 || unknown > 0)
			note = g_strdup_printf("  (%u account%s%s)", accounts, accounts == 1 ? "" : "s", unknown > 0 ? ", others unknown" : "");

		g_print("%-12s %-24s %s%s%s\n", provider, shown, percent != NULL ? percent : "unknown",
		        reset != NULL ? reset : "", note != NULL ? note : "");
	}

	if (builder != NULL)
		automation_cli_document_end(builder);
	else if (n == 0 && asked == 0 && failed == 0)
		g_print("Neither claude nor codex is installed here.\n");
	else if (n == 0 && failed == 0)
		g_print("No limit was reported.\n");

	return failed > 0 ? AUTOMATION_EXIT_FAILED : AUTOMATION_EXIT_DONE;
}

static gint
usage_cli_main(gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) context = g_option_context_new("COMMAND - what was used, and what is left");
	g_autoptr(GError)         error = NULL;
	const gchar              *verb;

	g_set_prgname("ai usage");
	g_option_context_add_main_entries(context, usage_cli_entries, NULL);
	g_option_context_set_summary(context, USAGE_CLI_SUMMARY);
	g_option_context_set_description(context, USAGE_CLI_EXAMPLES);

	if (!g_option_context_parse(context, &argc, &argv, &error))
		return automation_cli_usage(error->message);

	if (usage_opt_license)
	{
		automation_cli_license();
		return AUTOMATION_EXIT_DONE;
	}

	if (argc > 2)
		return automation_cli_usage("one of cost, tokens and limits");

	verb = argc > 1 ? argv[1] : "cost";

	if (g_str_equal(verb, "limits"))
		return usage_cli_limits();

	if (g_str_equal(verb, "cost") || g_str_equal(verb, "tokens"))
		return usage_cli_sums(g_str_equal(verb, "tokens"));

	g_printerr("ai: `ai usage %s` is not a command. See `ai usage --help`.\n", verb);
	return AUTOMATION_EXIT_USAGE;
}

#endif /* AI_USAGE_CLI_H */
