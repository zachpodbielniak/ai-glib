/*
 * test-store-usage.c - Prices, what was used, and what is left
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <string.h>

#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-cli-report-private.h"

static gchar *home;

static gchar *
in_home(const gchar *name, const gchar *text)
{
	gchar *path = g_build_filename(home, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	return path;
}

static gint64
at(const gchar *stamp)
{
	g_autoptr(GDateTime) when = g_date_time_new_from_iso8601(stamp, NULL);

	g_assert_nonnull(when);
	return g_date_time_to_unix(when) * G_USEC_PER_SEC;
}

/* ================================================================
 * Prices
 * ================================================================ */

/* The file this tree ships: it loads, every entry of it, and the figures a
 * sum would be wrong without are the published ones. */
static void
test_shipped(void)
{
	g_autoptr(AiPriceBook) book = ai_price_book_new();
	g_autoptr(AiPriceTable) table = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_test_build_filename(G_TEST_DIST, "data",
		"prices.yaml", NULL);
	gint64 now = at("2027-01-15T00:00:00Z");
	gdouble input;
	gdouble cached;

	g_assert_true(ai_price_book_load_file(book, path, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(ai_price_book_get_n_models(book), >, 50);
	g_assert_cmpstr(ai_price_book_get_updated(book), ==, "2027-01-01");

	/* $4 in, $20 out, $0.20 from cache. */
	g_assert_cmpint(ai_price_book_cost_micros(book, "claude-opus-5-6", now,
		1000, 1000, 10000, 0, 0, FALSE), ==, 4000 + 20000 + 2000);
	g_assert_true(ai_price_book_lookup(book, "gpt-6-astra", now, &input, NULL,
	                                   &cached, NULL));
	g_assert_cmpfloat(input, ==, 10);
	g_assert_cmpfloat(cached, ==, 1);

	/* The same price in two halves of a year. */
	g_assert_true(ai_price_book_lookup(book, "gemini-3.8-flash",
		at("2026-12-31T23:59:59Z"), &input, NULL, NULL, NULL));
	g_assert_cmpfloat(input, ==, 0.75);
	g_assert_true(ai_price_book_lookup(book, "gemini-3.8-flash",
		at("2027-01-01T00:00:00Z"), &input, NULL, NULL, NULL));
	g_assert_cmpfloat(input, ==, 1.5);

	table = ai_price_book_to_table(book);
	g_assert_true(ai_price_table_is_priced(table, "claude-sonnet-5"));
}

static void
test_price_rules(void)
{
	g_autoptr(AiPriceBook) book = ai_price_book_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *shipped = in_home("prices/shipped.yaml",
		"version: 1\nmodels:\n"
		"  - model: big\n    input: 1\n    output: 10\n    cache-read: 0.1\n"
		"    above: 1000\n    long:\n      input: 2\n      output: 20\n"
		"  - model: plain\n    input: 3\n    output: 4\n");
	g_autofree gchar *user = in_home("prices/user.yaml",
		"models:\n  - model: Plain\n    input: 5\n    output: 6\n"
		"map:\n  preview-9: plain\n");
	static const gchar *const bad[] = {
		"models: 7\n", "models:\n  - input: 1\n    output: 1\n",
		"models:\n  - model: x\n    input: free\n    output: 1\n",
		"models:\n  - model: x\n    input: -1\n    output: 1\n",
		"models:\n  - model: x\n    input: 1\n",
		"models:\n  - model: x\n    input: 1\n    output: 1\n    from: soon\n",
		"models:\n  - model: x\n    input: 1\n    output: 1\n    above: 5\n",
		"models:\n  - model: x\n    input: [1]\n    output: 1\n",
		"{ not yaml"
	};
	g_autofree gchar *resolved = NULL;
	guint i;

	g_assert_true(ai_price_book_load_file(book, shipped, &error));
	g_assert_no_error(error);

	/* Unknown is -1, and never 0. */
	g_assert_cmpint(ai_price_book_cost_micros(book, "nobody", 0, 5, 5, 0, 0, 0,
	                                          TRUE), ==, -1);
	g_assert_cmpint(ai_price_book_cost_micros(book, "plain", 0, 5, 5, 7, 0, 0,
	                                          TRUE), ==, -1);
	g_assert_cmpint(ai_price_book_cost_micros(book, "plain", 0, 5, 5, -1, -1, -1,
	                                          TRUE), ==, 35);

	/* Over the line: known for one request, not for a sum of some. */
	g_assert_cmpint(ai_price_book_cost_micros(book, "big", 0, 1000, 1, 0, 0, 0,
	                                          FALSE), ==, 1010);
	g_assert_cmpint(ai_price_book_cost_micros(book, "big", 0, 1001, 1, 0, 0, 0,
	                                          TRUE), ==, 2022);
	g_assert_cmpint(ai_price_book_cost_micros(book, "big", 0, 1001, 1, 0, 0, 0,
	                                          FALSE), ==, -1);

	/* The names one model goes by, and not its neighbours. */
	resolved = ai_price_book_resolve_model(book, "anthropic/Big[1m]");
	g_assert_cmpstr(resolved, ==, "big");
	g_free(resolved);
	resolved = ai_price_book_resolve_model(book, "big-20251101");
	g_assert_cmpstr(resolved, ==, "big");
	g_free(resolved);
	resolved = ai_price_book_resolve_model(book, "big-mini");
	g_assert_null(resolved);
	resolved = ai_price_book_resolve_model(book, "ollama/big");
	g_assert_null(resolved);

	g_assert_true(ai_price_book_load_file(book, user, &error));
	g_assert_cmpint(ai_price_book_cost_micros(book, "preview-9", 0, 1, 1, 0, 0, 0,
	                                          TRUE), ==, 11);

	/* A mistake changes nothing. */
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autofree gchar *path = in_home("prices/bad.yaml", bad[i]);

		g_assert_false(ai_price_book_load_file(book, path, &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
		g_assert_cmpuint(ai_price_book_get_n_models(book), ==, 2);
	}
}

/* ================================================================
 * The ledger
 * ================================================================ */

static AiUsageLedger *
ledger(const gchar *name)
{
	g_autofree gchar *path = g_build_filename(home, name, NULL);

	return ai_usage_ledger_new(path);
}

static AiPriceBook *
book(void)
{
	AiPriceBook *prices = ai_price_book_new();

	ai_price_book_set_price(prices, "m-one", 1, 10, 0.1, 2);
	ai_price_book_map_model(prices, "m-alias", "m-one");
	return prices;
}

static GList *
sums(AiUsageLedger *self, AiPriceBook *prices, AiUsageGroup groups)
{
	g_autoptr(GError) error = NULL;
	GList *list = ai_usage_ledger_summarise(self, prices, groups, 0, 0, NULL,
	                                        &error);

	g_assert_no_error(error);
	return list;
}

static void
add(AiUsageLedger *self, const gchar *provider, const gchar *model,
    const gchar *project, const gchar *stamp, gint64 input, gint64 output,
    gint64 cost)
{
	g_autoptr(AiUsageRecord) record = ai_usage_record_new(provider, model,
	                                                      at(stamp));
	g_autoptr(GError) error = NULL;

	g_object_set(record, "project", project, "input", input, "output", output,
	             "cost-micros", cost, NULL);
	g_assert_true(ai_usage_ledger_add(self, record, NULL, &error));
	g_assert_no_error(error);
}

static void
test_sums(void)
{
	g_autoptr(AiUsageLedger) self = ledger("sums");
	g_autoptr(AiPriceBook) prices = book();
	g_autofree gchar *csv = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *rows = NULL;
	g_autofree gchar *damaged = g_build_filename(home, "sums", "2026-09.jsonl", NULL);
	g_autofree gchar *contents = NULL;
	g_autofree gchar *longer = NULL;
	GList *list;
	AiUsageSummary *sum;

	/* Two spellings of one model, one stated cost, one unknown model, and a
	 * project with a name a spreadsheet would run. */
	add(self, "claude", "m-one", "/a", "2026-09-08T12:00:00Z", 100, 10, -1);
	add(self, "claude", "m-alias", "/a", "2026-09-08T13:00:00Z", 100, 10, -1);
	add(self, "claude", "m-one", "=cmd()\"x", "2026-10-08T12:00:00Z", 0, 0, 77);
	add(self, "grok", "mystery", "/a", "2026-10-09T12:00:00Z", 5, 5, -1);
	add(self, "grok", "m-one", "/a", "2026-10-09T12:00:00Z", -1, -1, -1);

	list = sums(self, prices, AI_USAGE_GROUP_MODEL);
	g_assert_cmpuint(g_list_length(list), ==, 2);
	sum = list->data;
	g_assert_cmpstr(ai_usage_summary_get_label(sum, AI_USAGE_GROUP_MODEL), ==, "m-one");
	g_assert_cmpuint(ai_usage_summary_get_turns(sum), ==, 4);
	g_assert_cmpint(ai_usage_summary_get_tokens(sum, "input"), ==, 200);
	g_assert_cmpint(ai_usage_summary_get_cost_micros(sum), ==, 400 + 77);
	g_assert_cmpint(ai_usage_summary_get_estimated_micros(sum), ==, 400);
	/* One said nothing of what it used: that is not a turn for free. */
	g_assert_cmpuint(ai_usage_summary_get_unpriced(sum), ==, 1);
	sum = list->next->data;
	g_assert_cmpint(ai_usage_summary_get_cost_micros(sum), ==, -1);
	g_list_free_full(list, g_object_unref);

	list = sums(self, NULL, AI_USAGE_GROUP_DAY | AI_USAGE_GROUP_PROVIDER);
	g_assert_cmpuint(g_list_length(list), ==, 3);
	g_assert_cmpstr(ai_usage_summary_get_label(list->data, AI_USAGE_GROUP_PROVIDER),
	                ==, "claude");
	g_list_free_full(list, g_object_unref);

	list = ai_usage_ledger_summarise(self, prices, AI_USAGE_GROUP_NONE,
		at("2026-10-01T00:00:00Z"), at("2026-10-09T00:00:00Z"), NULL, NULL);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_assert_cmpuint(ai_usage_summary_get_turns(list->data), ==, 1);
	g_list_free_full(list, g_object_unref);

	list = sums(self, prices, AI_USAGE_GROUP_PROJECT);
	csv = ai_usage_summaries_to_csv(list, AI_USAGE_GROUP_PROJECT);
	json = ai_usage_summaries_to_json(list, AI_USAGE_GROUP_PROJECT);
	g_list_free_full(list, g_object_unref);
	g_assert_true(g_str_has_prefix(csv, "project,turns,input,"));
	g_assert_nonnull(strstr(csv, "\"'=cmd()\"\"x\",1,0,0,0,0,0,0,0.000077,0.000000,0\n"));
	g_assert_nonnull(strstr(json, "\"unpriced_turns\" : 2"));

	rows = ai_usage_ledger_export_csv(self, prices, 0, 0, NULL, NULL);
	g_assert_nonnull(strstr(rows, ",,,,,,,,unknown\n"));
	g_assert_nonnull(strstr(rows, ",provider\n"));
	g_assert_nonnull(strstr(rows, ",estimate\n"));

	/* A line a crash cut off costs itself, and the next one is whole. */
	g_assert_true(g_file_get_contents(damaged, &contents, NULL, NULL));
	longer = g_strconcat(contents, "{\"time\":17", NULL);
	g_assert_true(g_file_set_contents(damaged, longer, -1, NULL));
	add(self, "claude", "m-one", "/a", "2026-09-30T12:00:00Z", 1, 1, -1);
	list = sums(self, prices, AI_USAGE_GROUP_NONE);
	g_assert_cmpuint(ai_usage_summary_get_turns(list->data), ==, 6);
	g_list_free_full(list, g_object_unref);
}

/* Codex counts cached input as input; a record does not. */
static void
test_conventions(void)
{
	g_autoptr(AiCodexCliClient) codex = ai_codex_cli_client_new();
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(AiUsage) usage = ai_usage_new(1000, 50);
	g_autoptr(AiUsageRecord) a = NULL;
	g_autoptr(AiUsageRecord) b = NULL;
	gint64 fresh;

	ai_usage_set_cache_tokens(usage, 900, -1);
	a = ai_usage_record_new_for_turn(AI_PROVIDER(codex), usage, -1, 1);
	g_object_get(a, "input", &fresh, NULL);
	g_assert_cmpint(fresh, ==, 100);
	b = ai_usage_record_new_for_turn(AI_PROVIDER(claude), usage, -1, 1);
	g_object_get(b, "input", &fresh, NULL);
	g_assert_cmpint(fresh, ==, 1000);
}

#define CLAUDE_REQUEST(id, stamp, output) \
	"{\"type\":\"assistant\",\"timestamp\":\"" stamp "\",\"cwd\":\"/src/a\"," \
	"\"sessionId\":\"s1\",\"message\":{\"id\":\"" id "\",\"model\":\"m-one\"," \
	"\"usage\":{\"input_tokens\":10,\"output_tokens\":" output "," \
	"\"cache_read_input_tokens\":100,\"cache_creation_input_tokens\":7," \
	"\"cache_creation\":{\"ephemeral_1h_input_tokens\":0}}}}\n"

static void
on_import(GObject *source, GAsyncResult *result, gpointer user_data)
{
	*(gint *)user_data = ai_usage_ledger_import_client_finish(AI_USAGE_LEDGER(source),
	                                                   result, NULL);
}

static void
test_import_claude(void)
{
	g_autoptr(AiUsageLedger) self = ledger("claude-usage");
	g_autoptr(AiPriceBook) prices = book();
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(AiUsageRecord) ours = NULL;
	g_autoptr(AiUsageRecord) later = NULL;
	g_autofree gchar *root = g_build_filename(home, "dot-claude", NULL);
	g_autofree gchar *first = in_home("dot-claude/projects/-src-a/s1.jsonl",
		CLAUDE_REQUEST("m1", "2026-09-08T10:00:00Z", "1")
		CLAUDE_REQUEST("m1", "2026-09-08T10:00:01Z", "5")
		"{\"type\":\"assistant\",\"message\":{\"usage\":7}}\nnot json\n"
		CLAUDE_REQUEST("m2", "2026-09-08T10:01:00Z", "5"));
	g_autofree gchar *side = in_home("dot-claude/projects/-src-a/s1/subagents/a.jsonl",
		CLAUDE_REQUEST("m3", "2026-09-08T10:00:30Z", "5"));
	g_autofree gchar *resumed = in_home("dot-claude/projects/-src-a/s2.jsonl",
		CLAUDE_REQUEST("m2", "2026-09-08T10:01:00Z", "5"));
	g_autoptr(GError) error = NULL;
	GList *list;
	gint added = -2;

	/* Our own record of a turn in that session, and one of a turn since. */
	ours = ai_usage_record_new("claude-code", "m-one", at("2026-09-08T10:01:02Z"));
	g_object_set(ours, "native-session", "s1", "thread", "t1", "input",
	             (gint64)999, "project", "/repo", NULL);
	g_assert_true(ai_usage_ledger_add(self, ours, NULL, NULL));
	later = ai_usage_record_new("claude-code", "m-one", at("2026-09-08T12:00:00Z"));
	g_object_set(later, "native-session", "s1", "thread", "t1", "input",
	             (gint64)4, "output", (gint64)0, "project", "/repo", NULL);
	g_assert_true(ai_usage_ledger_add(self, later, NULL, NULL));

	ai_cli_client_set_env(AI_CLI_CLIENT(client), "CLAUDE_CONFIG_DIR", root);
	ai_usage_ledger_import_client_async(self, AI_CLI_CLIENT(client), NULL,
	                                    on_import, &added);
	while (added == -2)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(added, ==, 3);

	/* Three requests, each once, and the turn they do not cover. */
	list = sums(self, prices, AI_USAGE_GROUP_THREAD);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_assert_cmpstr(ai_usage_summary_get_label(list->data, AI_USAGE_GROUP_THREAD),
	                ==, "t1");
	g_assert_cmpuint(ai_usage_summary_get_turns(list->data), ==, 4);
	g_assert_cmpint(ai_usage_summary_get_tokens(list->data, "input"), ==, 34);
	g_assert_cmpint(ai_usage_summary_get_tokens(list->data, "output"), ==, 15);
	g_assert_cmpint(ai_usage_summary_get_tokens(list->data, "cache-write"), ==, 21);
	/* 34 in, 15 out, 300 from cache at 0.1, 21 written at 2. */
	g_assert_cmpint(ai_usage_summary_get_cost_micros(list->data), ==,
	                34 + 150 + 30 + 42);
	g_list_free_full(list, g_object_unref);

	/* Nothing new, then one more. */
	g_assert_cmpint(ai_usage_ledger_import(self, "claude-code", root, NULL, NULL,
	                                       &error), ==, 0);
	g_free(in_home("dot-claude/projects/-src-a/s3.jsonl",
		CLAUDE_REQUEST("m2", "2026-09-08T10:01:00Z", "5")
		CLAUDE_REQUEST("m4", "2026-09-09T10:01:00Z", "5")));
	g_assert_cmpint(ai_usage_ledger_import(self, "claude-code", root, NULL, NULL,
	                                       &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpint(ai_usage_ledger_import(self, "opencode", root, NULL, NULL,
	                                       &error), ==, -1);
	g_assert_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED);
}

#define CODEX_COUNT(stamp, in, cached, out, t_in, t_cached, t_out) \
	"{\"timestamp\":\"" stamp "\",\"type\":\"event_msg\",\"payload\":" \
	"{\"type\":\"token_count\",\"info\":{\"last_token_usage\":{\"input_tokens\":" in \
	",\"cached_input_tokens\":" cached ",\"output_tokens\":" out "}," \
	"\"total_token_usage\":{\"input_tokens\":" t_in ",\"cached_input_tokens\":" \
	t_cached ",\"output_tokens\":" t_out "}}}}\n"

static void
test_import_codex(void)
{
	g_autoptr(AiUsageLedger) self = ledger("codex-usage");
	g_autoptr(AiPriceBook) prices = book();
	g_autofree gchar *root = g_build_filename(home, "dot-codex", NULL);
	g_autoptr(GError) error = NULL;
	GList *list;

	g_free(in_home("dot-codex/sessions/2026/09/08/rollout-1.jsonl",
		"{\"type\":\"session_meta\",\"payload\":{\"id\":\"c1\",\"cwd\":\"/src/b\"}}\n"
		"{\"type\":\"turn_context\",\"payload\":{\"model\":\"m-one\"}}\n"
		CODEX_COUNT("2026-09-08T10:00:00Z", "100", "60", "5", "100", "60", "5")
		/* Only the rate limits moved. */
		CODEX_COUNT("2026-09-08T10:00:01Z", "100", "60", "5", "100", "60", "5")
		CODEX_COUNT("2026-09-08T10:00:09Z", "50", "0", "5", "150", "60", "10")
		"{\"timestamp\":\"2026-09-08T10:00:10Z\",\"type\":\"event_msg\","
		"\"payload\":{\"type\":\"token_count\",\"info\":null}}\n"));
	/* A fork: its parent's lines again, then its own. */
	g_free(in_home("dot-codex/sessions/2026/09/08/rollout-2.jsonl",
		"{\"type\":\"session_meta\",\"payload\":{\"id\":\"c2\","
		"\"forked_from_id\":\"c1\",\"cwd\":\"/src/b\"}}\n"
		"{\"type\":\"turn_context\",\"payload\":{\"model\":\"m-one\"}}\n"
		CODEX_COUNT("2026-09-08T11:00:00Z", "100", "60", "5", "100", "60", "5")
		CODEX_COUNT("2026-09-08T11:00:00Z", "50", "0", "5", "150", "60", "10")
		CODEX_COUNT("2026-09-08T11:00:09Z", "30", "0", "1", "180", "60", "11")));

	g_assert_cmpint(ai_usage_ledger_import(self, "codex", root, "work", NULL,
	                                       &error), ==, 3);
	g_assert_no_error(error);
	list = sums(self, prices, AI_USAGE_GROUP_PROJECT | AI_USAGE_GROUP_ACCOUNT);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_assert_cmpstr(ai_usage_summary_get_label(list->data, AI_USAGE_GROUP_ACCOUNT),
	                ==, "work");
	g_assert_cmpint(ai_usage_summary_get_tokens(list->data, "input"), ==, 120);
	g_assert_cmpint(ai_usage_summary_get_tokens(list->data, "cache-read"), ==, 60);
	g_assert_cmpint(ai_usage_summary_get_tokens(list->data, "output"), ==, 11);
	g_list_free_full(list, g_object_unref);
}

/* ================================================================
 * The pool
 * ================================================================ */

static AiCliReport *
report(gdouble used, const gchar *member, const gchar *reset)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	AiCliReport *made = _ai_cli_report_new(AI_CLI_CLIENT(client),
		AI_CLI_REPORT_USAGE, "test");
	JsonObject *row = _ai_cli_report_add_entry(made, "5-hour", "percent");

	json_object_set_double_member(row, member, used);
	if (reset != NULL)
		json_object_set_string_member(row, "reset_at", reset);
	return made;
}

static void
on_sync(GObject *source, GAsyncResult *result, gpointer user_data)
{
	*(gint *)user_data = ai_quota_pool_sync_finish(AI_QUOTA_POOL(source), result,
	                                               NULL);
}

static void
test_pool(void)
{
	g_autoptr(AiQuotaPool) desk = ai_quota_pool_new("desk");
	g_autoptr(AiQuotaPool) lap = ai_quota_pool_new("lap");
	g_autoptr(AiCliReport) used_80 = report(80, "used_percent",
		"2030-01-01T00:00:00Z");
	g_autoptr(AiCliReport) left_100 = report(100, "remaining_percent", NULL);
	g_autoptr(AiCliReport) either = report(30, "percent", NULL);
	g_autoptr(AiCliReport) over = report(99, "used_percent", "2020-01-01T00:00:00Z");
	g_autofree gchar *shared = g_build_filename(home, "shared", NULL);
	g_autofree gchar *work = g_build_filename(home, "work", NULL);
	g_autofree gchar *elsewhere = g_build_filename(home, "elsewhere", NULL);
	g_autofree gchar *identity = NULL;
	g_autofree gchar *same_identity = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *export = NULL;
	g_autoptr(GError) error = NULL;
	gint64 now = g_get_real_time();
	gdouble remaining;
	guint accounts;
	guint unknown;
	gint64 reset;
	gint synced = -2;

	/* One login under two directories is one identity, and not the login. */
	g_free(in_home("work/.claude.json",
		"{\"oauthAccount\":{\"accountUuid\":\"u-1\",\"emailAddress\":\"a@example.org\"}}"));
	g_free(in_home("elsewhere/.claude.json",
		"{\"oauthAccount\":{\"accountUuid\":\"u-1\"}}"));
	identity = ai_quota_pool_dup_identity("claude-code", work);
	same_identity = ai_quota_pool_dup_identity("claude-tmux", elsewhere);
	none = ai_quota_pool_dup_identity("codex-cli", work);
	g_assert_cmpstr(identity, ==, same_identity);
	g_assert_null(none);

	ai_quota_pool_add_report(desk, used_80, "work", identity);
	ai_quota_pool_add_report(desk, used_80, "the same one", same_identity);
	ai_quota_pool_add_report(desk, left_100, "other", NULL);
	g_assert_cmpuint(ai_quota_pool_get_n_accounts(desk), ==, 2);
	g_assert_cmpuint(ai_quota_pool_get_n_windows(desk, now), ==, 1);
	g_assert_true(ai_quota_pool_get_window(desk, 0, now, NULL, NULL, &remaining,
	                                       &accounts, &unknown, &reset));
	/* 20 left of one, 100 of the other. */
	g_assert_cmpfloat(remaining, ==, 60);
	g_assert_cmpuint(accounts, ==, 2);
	g_assert_cmpuint(unknown, ==, 0);
	g_assert_cmpint(reset, ==, at("2030-01-01T00:00:00Z"));

	/* A bare percentage may run either way, and one from before a reset is
	 * nothing any more. */
	ai_quota_pool_add_report(desk, either, "vague", NULL);
	ai_quota_pool_add_report(desk, over, "stale", NULL);
	ai_quota_pool_get_window(desk, 0, now, NULL, NULL, &remaining, &accounts,
	                         &unknown, NULL);
	g_assert_cmpfloat(remaining, ==, 60);
	g_assert_cmpuint(unknown, ==, 2);

	export = ai_quota_pool_export(desk);
	g_assert_null(strstr(export, "u-1"));
	g_assert_null(strstr(export, "example.org"));

	/* The other machine has the same login, and one nobody can place. */
	ai_quota_pool_add_report(lap, used_80, "mine", identity);
	g_assert_cmpint(ai_quota_pool_sync(desk, shared, NULL, &error), ==, 0);
	g_free(in_home("shared/quota-broken.json", "{\"version\":1,\"accounts\":7"));
	ai_quota_pool_sync_async(lap, shared, NULL, on_sync, &synced);
	while (synced == -2)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(synced, ==, 3);
	g_assert_cmpuint(ai_quota_pool_get_n_accounts(lap), ==, 4);
	ai_quota_pool_get_window(lap, 0, now, NULL, NULL, &remaining, &accounts,
	                         &unknown, NULL);
	g_assert_cmpfloat(remaining, ==, 20);
	g_assert_cmpuint(accounts, ==, 1);
	g_assert_cmpuint(unknown, ==, 3);

	g_assert_cmpuint(ai_quota_pool_import(lap, "[]", &error), ==, 0);
	g_assert_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR);
}

int
main(int argc, char **argv)
{
	gchar *cleanup[] = { (gchar *)"rm", (gchar *)"-rf", NULL, NULL };
	gint status;

	home = g_dir_make_tmp("ai-usage-XXXXXX", NULL);
	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_unsetenv("CLAUDE_CONFIG_DIR");
	/* Where data/ is: this tree, whatever directory make was run from. */
	if (ai_build_info_get_source_dir() != NULL)
		g_setenv("G_TEST_SRCDIR", ai_build_info_get_source_dir(), FALSE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/store/prices/shipped", test_shipped);
	g_test_add_func("/store/prices/rules", test_price_rules);
	g_test_add_func("/store/usage/sums", test_sums);
	g_test_add_func("/store/usage/conventions", test_conventions);
	g_test_add_func("/store/usage/import-claude", test_import_claude);
	g_test_add_func("/store/usage/import-codex", test_import_codex);
	g_test_add_func("/store/quota/pool", test_pool);
	status = g_test_run();
	cleanup[2] = home;
	g_spawn_sync(NULL, cleanup, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL,
	             NULL, NULL);
	g_free(home);
	return status;
}
