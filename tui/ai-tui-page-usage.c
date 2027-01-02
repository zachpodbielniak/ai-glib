/*
 * ai-tui-page-usage.c - What is left of each allowance, and what was used
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The limits are core/ai-quota.h's, the same numbers the panel and the
 * window show.  The rest is AiUsageLedger's: a cost that nobody knows is
 * "unknown" and never $0.00.
 *
 * Who works with several accounts -- a claude and a codex, or two logins
 * of one program, each in a directory of its own -- sees what is left of all
 * of them together.  Which those are is known from the saved sessions.
 * Asking is a process for each, so it is done when the page is opened and
 * for "a", and what was answered is kept for a while.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include "core/ai-quota.h"

#include <string.h>

#define CHART_ROWS (6)

#define POOL_AGE_US (5 * 60 * G_USEC_PER_SEC)

enum { ROW_LIMIT = 1, ROW_SUM };

static const struct { const gchar *name; gint days; } RANGES[] = {
	{ "today", 1 }, { "7 days", 7 }, { "30 days", 30 }, { "90 days", 90 }
};

typedef struct
{
	GPtrArray *total[G_N_ELEMENTS(RANGES)];
	GPtrArray *days;
	GPtrArray *models;
	GPtrArray *projects;
	gchar     *priced;       /* the date of the price table */
} Sums;

typedef struct
{
	AiTuiBase       base;
	AiUsageLedger  *ledger;
	AiQuota        *quota;
	gboolean        own_quota;
	Sums           *sums;
	guint           range;
	gboolean        by_cost;
} UsagePage;

static void
sums_free(gpointer data)
{
	Sums *sums = data;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(RANGES); i++)
		g_clear_pointer(&sums->total[i], g_ptr_array_unref);
	g_clear_pointer(&sums->days, g_ptr_array_unref);
	g_clear_pointer(&sums->models, g_ptr_array_unref);
	g_clear_pointer(&sums->projects, g_ptr_array_unref);
	g_free(sums->priced);
	g_free(sums);
}

/* ---- every account -------------------------------------------------------------------- */

/* What the last look at all accounts found.  The program's and not the
 * page's: opening the page again is no reason to ask again. */
typedef struct
{
	AiQuotaPool *pool;
	GPtrArray   *problems;
	guint        accounts;
	gint64       asked;       /* monotonic */
} Accounts;

static Accounts *known;

static void
accounts_free(gpointer data)
{
	Accounts *accounts = data;

	g_clear_object(&accounts->pool);
	g_ptr_array_unref(accounts->problems);
	g_free(accounts);
}

static void
ask_account(Accounts *accounts, const gchar *provider, const gchar *config_dir, GCancellable *cancellable)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) client = ai_provider_factory_new_from_string(provider, NULL, &error);
	g_autoptr(AiCliReport) report = NULL;
	g_autofree gchar *identity = NULL;

	if (client == NULL || !AI_IS_CLI_CLIENT(client))
		return;
	if (config_dir == NULL || ai_cli_client_set_config_dir(AI_CLI_CLIENT(client), config_dir, &error))
		report = ai_cli_client_query_report(AI_CLI_CLIENT(client), AI_CLI_REPORT_USAGE, 20, cancellable, &error);
	if (report == NULL)
	{
		g_ptr_array_add(accounts->problems, g_strdup_printf("%s%s%s%s is not in this: %s", provider, config_dir != NULL ? " (" : "",
			config_dir != NULL ? config_dir : "", config_dir != NULL ? ")" : "", error->message));
		return;
	}
	identity = ai_quota_pool_dup_identity(provider, config_dir);
	/* A codex has no identity to be told by, and its directory does. */
	ai_quota_pool_add_report(accounts->pool, report, config_dir, identity);
}

/*
 * The session's own, and each that a saved session ran on.  @job->flag asks
 * the two programs that can say on this machine as well; without it one
 * account alone is not asked: the section above has it.
 */
static gpointer
ask_accounts(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	static const gchar *const ALSO[] = { "claude-code", "codex-cli" };
	Accounts *accounts = g_new0(Accounts, 1);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GPtrArray) each = g_ptr_array_new_with_free_func(g_free);
	g_autolist(AiThread) threads = ai_thread_store_list(job->object, cancellable, NULL);
	GList *l;
	guint i;

	accounts->pool = ai_quota_pool_new(NULL);
	accounts->problems = g_ptr_array_new_with_free_func(g_free);
	accounts->asked = g_get_monotonic_time();
	if (job->text != NULL)
	{
		gchar *own = g_strdup_printf("%s\n%s", job->text, job->text2 != NULL ? job->text2 : "");

		g_hash_table_add(seen, own);
		g_ptr_array_add(each, g_strdup(own));
	}
	for (l = threads; l != NULL; l = l->next)
	{
		const gchar *provider = ai_thread_get_field(l->data, "provider");
		const gchar *account = ai_thread_get_field(l->data, "account");
		gchar *name;

		/* Others have no allowance to ask for, and a program is started. */
		if (provider == NULL || (g_strcmp0(provider, ALSO[0]) != 0 && g_strcmp0(provider, ALSO[1]) != 0))
			continue;
		name = g_strdup_printf("%s\n%s", provider, account != NULL ? account : "");
		if (g_hash_table_add(seen, name))
			g_ptr_array_add(each, g_strdup(name));
	}
	for (i = 0; job->flag && i < G_N_ELEMENTS(ALSO); i++)
	{
		gchar *name = g_strconcat(ALSO[i], "\n", NULL);

		if (g_hash_table_add(seen, name))
			g_ptr_array_add(each, g_strdup(name));
	}
	accounts->accounts = each->len;
	for (i = 0; i < each->len && (each->len > 1 || job->flag); i++)
	{
		g_auto(GStrv) parts = g_strsplit(g_ptr_array_index(each, i), "\n", 2);

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
		{
			accounts_free(accounts);
			return NULL;
		}
		ask_account(accounts, parts[0], *parts[1] != '\0' ? parts[1] : NULL, cancellable);
	}
	return accounts;
}

static void
on_accounts(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)page;
	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&known, accounts_free);
	known = g_steal_pointer(result);
}

static void
load_accounts(UsagePage *self, gboolean asked)
{
	GObject *provider = ai_conversation_get_provider(self->base.host->get_conversation(self->base.host->data));
	AiThreadStore *shared = ai_tui_shared(self, "thread-store");
	g_autoptr(AiThreadStore) store = shared != NULL ? g_object_ref(shared) : ai_thread_store_new(NULL);
	g_autofree gchar *name = NULL;
	AiTuiJob job = { 0 };

	/* With one account nobody was asked, and there may be another by now. */
	if (!asked && known != NULL && known->accounts > 1 && g_get_monotonic_time() - known->asked < POOL_AGE_US)
		return;
	if (AI_IS_CLI_CLIENT(provider))
	{
		name = ai_provider_factory_dup_name(provider);
		job.text2 = ai_cli_client_get_config_dir(AI_CLI_CLIENT(provider));
	}
	job.object = store;
	job.text = name;
	job.flag = asked;
	self->base.quiet = !asked;
	ai_tui_load(self, "what is left of every account", &job, ask_accounts, accounts_free, on_accounts);
	self->base.quiet = FALSE;
}

static AiStyleTag quota_tag(gdouble remaining);

static void
build_accounts(UsagePage *self)
{
	gint64 now_us = g_get_real_time();
	guint n = known != NULL ? ai_quota_pool_get_n_windows(known->pool, now_us) : 0;
	guint i;

	if (n == 0 && (known == NULL || known->problems->len == 0))
		return;
	ai_tui_section(self, "accounts", TRUE, "All accounts together (%u)", known->accounts);
	for (i = 0; i < n; i++)
	{
		const gchar *provider, *label;
		gdouble remaining;
		guint counted, unknown;
		gint64 reset_us;
		g_autofree gchar *key = g_strdup_printf("account %u", i);
		g_autofree gchar *percent = NULL;
		g_autofree gchar *bar = NULL;

		if (!ai_quota_pool_get_window(known->pool, i, now_us, &provider, &label, &remaining, &counted, &unknown, &reset_us))
			continue;
		if (remaining >= 0)
		{
			percent = ai_quota_format_percent(remaining);
			bar = ai_tui_bar(remaining, 100, 20);
		}
		else
			remaining = NAN;
		ai_tui_row(self, key, ROW_LIMIT, NULL, NULL, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DEFAULT, provider);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, label);
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, quota_tag(remaining), bar);
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT, quota_tag(remaining), "%s", percent != NULL ? percent : "unavailable");
		ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "%sof %u account%s", percent != NULL ? "left " : "", counted, counted == 1 ? "" : "s");
		if (unknown > 0)
			ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_STATUS, "%u unknown", unknown);
		if (reset_us > 0)
		{
			g_autoptr(GDateTime) at = g_date_time_new_from_unix_local(reset_us / G_USEC_PER_SEC);
			g_autofree gchar *when = at != NULL ? g_date_time_format(at, "%a %H:%M") : NULL;

			ai_tui_cellf(self, AI_TUI_CELL_DROP_2, AI_STYLE_DIM, "the first resets %s", when != NULL ? when : "");
		}
	}
	for (i = 0; i < known->problems->len; i++)
		ai_tui_note(self, AI_STYLE_DIM, "%s", (const gchar *)g_ptr_array_index(known->problems, i));
	ai_tui_section_end(self);
}

static void
do_accounts(gpointer page)
{
	load_accounts(page, TRUE);
}

/* ---- the limits ------------------------------------------------------------------ */

static gboolean
quota_gone(gpointer data)
{
	AiQuota *quota = data;

	ai_quota_clear(quota);
	g_free(quota);
	return G_SOURCE_REMOVE;
}

static void
on_query_over(gpointer data, GObject *gone)
{
	g_autoptr(GSource) idle = g_idle_source_new();

	(void)gone;
	g_source_set_callback(idle, quota_gone, data, NULL);
	g_source_attach(idle, g_main_context_get_thread_default());
}

/*
 * A query of its own may be running when the page closes.  It is cancelled,
 * and the snapshot goes once the query has let go of its cancellable; a
 * nested loop here would run the program from inside its own closing.
 */
static void
drop_quota(AiQuota *quota)
{
	quota->changed = NULL;
	if (quota->pending)
	{
		g_object_weak_ref(G_OBJECT(quota->cancel), on_query_over, quota);
		ai_quota_stop(quota);
	}
	else
	{
		ai_quota_stop(quota);
		ai_quota_clear(quota);
		g_free(quota);
	}
}

static void
refresh_quota(UsagePage *self)
{
	GObject *provider = ai_conversation_get_provider(self->base.host->get_conversation(self->base.host->data));

	if (self->own_quota)
		ai_quota_refresh(self->quota, provider, TRUE);
}

static AiStyleTag
quota_tag(gdouble remaining)
{
	return !isfinite(remaining) ? AI_STYLE_DIM : remaining < 10 ? AI_STYLE_TOOL_FAILED : remaining < 30 ? AI_STYLE_STATUS : AI_STYLE_TOOL_OK;
}

static void
build_limits(UsagePage *self)
{
	JsonArray *entries = ai_quota_entries(self->quota);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	guint n = entries != NULL ? json_array_get_length(entries) : 0;
	guint i;

	ai_tui_section(self, "limits", TRUE, "Limits");
	if (n == 0)
		ai_tui_note(self, AI_STYLE_DIM, "%s", self->quota->pending ? "Asking the provider..." :
		            ai_quota_reason(self->quota) != NULL ? ai_quota_reason(self->quota) : "The provider reports none.");
	else if (self->quota->failed)
		ai_tui_note(self, AI_STYLE_STATUS, "From an earlier look: %s", ai_quota_reason(self->quota) != NULL ? ai_quota_reason(self->quota) : "the last one failed");
	for (i = 0; i < n; i++)
	{
		JsonObject *row = ai_json_array_get_object(entries, i);
		gdouble remaining = ai_quota_remaining(row);
		g_autofree gchar *percent = ai_quota_format_percent(remaining);
		g_autofree gchar *bar = isfinite(remaining) ? ai_tui_bar(remaining, 100, 20) : NULL;
		g_autofree gchar *reset = ai_quota_format_reset(row, now);
		g_autofree gchar *key = g_strdup_printf("limit %u", i);

		ai_tui_row(self, key, ROW_LIMIT, NULL, NULL, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, ai_quota_row_label(row));
		ai_tui_cell(self, AI_TUI_CELL_DROP_1, quota_tag(remaining), bar);
		ai_tui_cellf(self, AI_TUI_CELL_RIGHT, quota_tag(remaining), "%s", percent != NULL ? percent : "unavailable");
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, percent != NULL ? "left" : "");
		if (reset != NULL)
			ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "resets %s", reset);
	}
	ai_tui_section_end(self);
}

/* ---- loading ------------------------------------------------------------------------ */

static gint64
days_ago(gint days)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) midnight = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now),
	                                                     g_date_time_get_day_of_month(now), 0, 0, 0);
	g_autoptr(GDateTime) start = g_date_time_add_days(midnight, 1 - days);

	return g_date_time_to_unix(start) * G_USEC_PER_SEC;
}

static GPtrArray *
sum(AiUsageLedger *ledger, AiPriceBook *prices, AiUsageGroup group, gint64 since, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_usage_ledger_summarise(ledger, prices, group, since, 0, cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_tui_take_list(list);
}

static gpointer
load_sums(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiPriceBook) prices = ai_price_book_new_default();
	AiUsageLedger *ledger = AI_USAGE_LEDGER(job->object);
	gint64 since = days_ago(RANGES[job->number2].days);
	Sums *sums = g_new0(Sums, 1);
	gboolean ok = TRUE;
	gsize i;

	for (i = 0; ok && i < G_N_ELEMENTS(RANGES); i++)
		ok = (sums->total[i] = sum(ledger, prices, AI_USAGE_GROUP_NONE, days_ago(RANGES[i].days), cancellable, error)) != NULL;
	ok = ok && (sums->days = sum(ledger, prices, AI_USAGE_GROUP_DAY, since, cancellable, error)) != NULL;
	ok = ok && (sums->models = sum(ledger, prices, AI_USAGE_GROUP_MODEL, since, cancellable, error)) != NULL;
	ok = ok && (sums->projects = sum(ledger, prices, AI_USAGE_GROUP_PROJECT, since, cancellable, error)) != NULL;
	if (!ok)
	{
		sums_free(sums);
		return NULL;
	}
	sums->priced = g_strdup(ai_price_book_get_updated(prices));
	return sums;
}

static void
on_sums(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	UsagePage *self = page;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->sums, sums_free);
	self->sums = g_steal_pointer(result);
}

static void
usage_load(gpointer page)
{
	UsagePage *self = page;
	AiTuiJob job = { 0 };

	refresh_quota(self);
	load_accounts(self, FALSE);
	job.object = self->ledger;
	job.number2 = self->range;
	ai_tui_load(self, "what was used", &job, load_sums, sums_free, on_sums);
}

static void
usage_tick(gpointer page)
{
	refresh_quota(page);
}

static void
usage_start(gpointer page, const gchar *argument)
{
	UsagePage *self = page;
	AiUsageLedger *shared = ai_tui_shared(self, "ledger");

	(void)argument;
	if (shared == NULL)
		shared = ai_conversation_get_usage_ledger(self->base.host->get_conversation(self->base.host->data));
	self->ledger = shared != NULL ? g_object_ref(shared) : ai_usage_ledger_new(NULL);
	self->range = 1;
	self->quota = ai_tui_shared(self, "quota");
	if (self->quota == NULL)
	{
		self->quota = g_new0(AiQuota, 1);
		self->own_quota = TRUE;
		self->quota->changed = ai_tui_changed;
		self->quota->user_data = self;
	}
}

static void
usage_clear(gpointer page)
{
	UsagePage *self = page;

	if (self->own_quota)
		drop_quota(self->quota);
	g_clear_object(&self->ledger);
	g_clear_pointer(&self->sums, sums_free);
}

/* ---- building -------------------------------------------------------------------------- */

static gint64
tokens_of(AiUsageSummary *s)
{
	return ai_usage_summary_get_tokens(s, "input") + ai_usage_summary_get_tokens(s, "output")
		+ ai_usage_summary_get_tokens(s, "cache-read") + ai_usage_summary_get_tokens(s, "cache-write")
		+ ai_usage_summary_get_tokens(s, "cache-write-long");
}

static void
sum_cells(UsagePage *self, AiUsageSummary *s)
{
	gint64 cost = s != NULL ? ai_usage_summary_get_cost_micros(s) : 0;
	g_autofree gchar *money = ai_tui_money(s != NULL ? cost : 0);
	g_autofree gchar *input = ai_tui_number(s != NULL ? tokens_of(s) - ai_usage_summary_get_tokens(s, "output") : 0);
	g_autofree gchar *output = ai_tui_number(s != NULL ? ai_usage_summary_get_tokens(s, "output") : 0);
	guint64 unpriced = s != NULL ? ai_usage_summary_get_unpriced(s) : 0;

	ai_tui_cellf(self, AI_TUI_CELL_RIGHT, cost < 0 ? AI_STYLE_DIM : AI_STYLE_STRONG, "%s%s", money, cost >= 0 && unpriced > 0 ? "+" : "");
	ai_tui_cellf(self, AI_TUI_CELL_RIGHT | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, "%" G_GUINT64_FORMAT " %s", s != NULL ? ai_usage_summary_get_turns(s) : 0,
	             s != NULL && ai_usage_summary_get_turns(s) == 1 ? "turn " : "turns");
	ai_tui_cellf(self, AI_TUI_CELL_RIGHT | AI_TUI_CELL_DROP_3, AI_STYLE_DEFAULT, "%s in", input);
	ai_tui_cellf(self, AI_TUI_CELL_RIGHT | AI_TUI_CELL_DROP_3, AI_STYLE_DEFAULT, "%s out", output);
}

static gdouble
value_of(UsagePage *self, AiUsageSummary *s)
{
	return self->by_cost ? (gdouble)MAX(ai_usage_summary_get_cost_micros(s), 0) : (gdouble)tokens_of(s);
}

/*
 * One column a day, or several days to a column where they do not fit.
 * Heights are eighths of a row.
 */
static void
build_chart(UsagePage *self)
{
	gint days = RANGES[self->range].days;
	guint room = ai_tui_inner_width(self) - 2 > 12 ? ai_tui_inner_width(self) - 2 - 10 : 4;
	guint per = MAX(1, ((guint)days + room - 1) / room);
	guint wide = days > 1 ? CLAMP(room / (((guint)days + per - 1) / per), 1, 6) : 6;
	guint n = ((guint)days + per - 1) / per;
	g_autofree gdouble *values = g_new0(gdouble, n);
	g_autoptr(GDateTime) start = g_date_time_new_from_unix_local(days_ago(days) / G_USEC_PER_SEC);
	g_autoptr(GDateTime) end = g_date_time_new_now_local();
	g_autoptr(AiRenderedText) text = ai_rendered_text_new();
	g_autofree gchar *top = NULL;
	g_autofree gchar *from = g_date_time_format(start, "%b %-e");
	g_autofree gchar *to = g_date_time_format(end, "%b %-e");
	g_autoptr(GDate) first = g_date_new_dmy((GDateDay)g_date_time_get_day_of_month(start), (GDateMonth)g_date_time_get_month(start),
	                                        (GDateYear)g_date_time_get_year(start));
	gdouble highest = 0;
	guint i, k;
	gint row;

	for (i = 0; i < self->sums->days->len; i++)
	{
		AiUsageSummary *s = g_ptr_array_index(self->sums->days, i);
		const gchar *label = ai_usage_summary_get_label(s, AI_USAGE_GROUP_DAY);
		g_autoptr(GDate) day = g_date_new();
		gint at;

		if (label != NULL)
			g_date_set_parse(day, label);
		at = g_date_valid(day) ? g_date_days_between(first, day) : -1;
		if (at >= 0 && at / (gint)per < (gint)n)
			values[at / (gint)per] += value_of(self, s);
	}
	for (i = 0; i < n; i++)
		highest = MAX(highest, values[i]);
	if (highest <= 0)
	{
		ai_tui_note(self, AI_STYLE_DIM, self->by_cost ? "No cost is known for these days. c shows tokens." : "Nothing was used in these days.");
		return;
	}
	top = self->by_cost ? ai_tui_money((gint64)highest) : ai_tui_number((gint64)highest);
	for (row = CHART_ROWS - 1; row >= 0; row--)
	{
		ai_rendered_text_append_printf(text, AI_STYLE_DIM, "%8s ", row == CHART_ROWS - 1 ? top : row == 0 ? "0" : "");
		for (i = 0; i < n; i++)
		{
			gint eighths = (gint)(values[i] / highest * CHART_ROWS * 8 + 0.5) - row * 8;
			gchar cell[7] = " ";

			if (values[i] > 0 && row == 0)
				eighths = MAX(eighths, 1);
			if (eighths > 0)
				cell[g_unichar_to_utf8((gunichar)(0x2580 + MIN(eighths, 8)), cell)] = '\0';
			for (k = 0; k < wide; k++)
				ai_rendered_text_append(text, k + 1 == wide && wide > 1 ? " " : cell, AI_STYLE_MARKER);
		}
		ai_rendered_text_append(text, "\n", AI_STYLE_DEFAULT);
	}
	ai_rendered_text_append_printf(text, AI_STYLE_DIM, "%9s%s", "", from);
	if (days > 1 && n * wide > ai_style_text_width(from) + ai_style_text_width(to) + 1)
		ai_rendered_text_append_printf(text, AI_STYLE_DIM, "%*s", (gint)(n * wide - ai_style_text_width(from) - (wide > 1)), to);
	ai_tui_rendered(self, text, NULL, 0);
	ai_tui_note(self, AI_STYLE_DIM, "%s a %s. c shows %s.", self->by_cost ? "Cost" : "Tokens", per == 1 ? "day" : "few days", self->by_cost ? "tokens" : "cost");
}

static gint
most_first(gconstpointer a, gconstpointer b)
{
	AiUsageSummary *first = *(AiUsageSummary *const *)a;
	AiUsageSummary *second = *(AiUsageSummary *const *)b;
	gint64 x = ai_usage_summary_get_cost_micros(first), y = ai_usage_summary_get_cost_micros(second);

	if (x == y)
	{
		x = tokens_of(first);
		y = tokens_of(second);
	}
	return x < y ? 1 : x > y ? -1 : 0;
}

static void
build_group(UsagePage *self, GPtrArray *sums, AiUsageGroup group, const gchar *title)
{
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	gdouble highest = 0;
	guint i;

	for (i = 0; i < sums->len; i++)
	{
		g_ptr_array_add(sorted, g_ptr_array_index(sums, i));
		highest = MAX(highest, value_of(self, g_ptr_array_index(sums, i)));
	}
	g_ptr_array_sort(sorted, most_first);
	ai_tui_section(self, title, TRUE, "%s, %s", title, RANGES[self->range].name);
	if (sorted->len == 0)
		ai_tui_note(self, AI_STYLE_DIM, "Nothing.");
	for (i = 0; i < sorted->len; i++)
	{
		AiUsageSummary *s = g_ptr_array_index(sorted, i);
		const gchar *label = ai_usage_summary_get_label(s, group);
		g_autofree gchar *name = label == NULL ? g_strdup("(not recorded)") :
			group == AI_USAGE_GROUP_PROJECT ? ai_project_label_for_path(label) : g_strdup(label);
		g_autofree gchar *bar = ai_tui_bar(value_of(self, s), highest, 12);
		g_autofree gchar *key = g_strdup_printf("%s %s", title, label != NULL ? label : "");

		ai_tui_row(self, key, ROW_SUM, NULL, NULL, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, name);
		ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_MARKER, bar);
		sum_cells(self, s);
	}
	ai_tui_section_end(self);
}

static void
usage_build(gpointer page)
{
	UsagePage *self = page;
	guint i;
	guint64 unpriced = 0;

	build_limits(self);
	build_accounts(self);
	if (self->sums == NULL)
		return;
	ai_tui_section(self, "totals", TRUE, "Used");
	for (i = 0; i < G_N_ELEMENTS(RANGES); i++)
	{
		AiUsageSummary *s = self->sums->total[i]->len > 0 ? g_ptr_array_index(self->sums->total[i], 0) : NULL;
		g_autofree gchar *key = g_strdup_printf("range %u", i);

		ai_tui_row(self, key, ROW_SUM, NULL, NULL, FALSE);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, i == self->range ? AI_STYLE_STRONG : AI_STYLE_DEFAULT, RANGES[i].name);
		sum_cells(self, s);
		if (s != NULL && i == self->range)
			unpriced = ai_usage_summary_get_unpriced(s);
	}
	if (self->sums->total[G_N_ELEMENTS(RANGES) - 1]->len == 0)
		ai_tui_note(self, AI_STYLE_DIM, "Nothing is recorded yet. i reads what Claude Code or Codex wrote down before.");
	else
	{
		ai_tui_note(self, AI_STYLE_DIM, "What a subscription covers is counted at the API's price.%s%s%s",
		            self->sums->priced != NULL ? " Prices of " : "", self->sums->priced != NULL ? self->sums->priced : "", self->sums->priced != NULL ? "." : "");
		if (unpriced > 0)
			ai_tui_note(self, AI_STYLE_STATUS, "%" G_GUINT64_FORMAT " turns of these %s have no known cost, so the real figure is higher.", unpriced,
			            RANGES[self->range].name);
	}
	ai_tui_section_end(self);
	ai_tui_section(self, "chart", TRUE, "By day, %s", RANGES[self->range].name);
	build_chart(self);
	ai_tui_section_end(self);
	build_group(self, self->sums->models, AI_USAGE_GROUP_MODEL, "By model");
	build_group(self, self->sums->projects, AI_USAGE_GROUP_PROJECT, "By project");
}

/* ---- acting ------------------------------------------------------------------------------ */

static void
set_range(UsagePage *self, guint range)
{
	self->range = range;
	usage_load(self);
}

static void
do_wider(gpointer page)
{
	UsagePage *self = page;

	set_range(self, MIN(self->range + 1, (guint)G_N_ELEMENTS(RANGES) - 1));
}

static void
do_narrower(gpointer page)
{
	UsagePage *self = page;

	set_range(self, self->range > 0 ? self->range - 1 : 0);
}

static void do_today(gpointer page) { set_range(page, 0); }
static void do_week(gpointer page) { set_range(page, 1); }
static void do_month(gpointer page) { set_range(page, 2); }
static void do_quarter(gpointer page) { set_range(page, 3); }

static void
do_what(gpointer page)
{
	UsagePage *self = page;

	self->by_cost = !self->by_cost;
	ai_tui_changed(self);
}

static void
on_imported(GObject *source, GAsyncResult *result, gpointer data)
{
	UsagePage *self = data;
	g_autoptr(GError) error = NULL;
	gint n = ai_usage_ledger_import_client_finish(AI_USAGE_LEDGER(source), result, &error);

	g_clear_pointer(&self->base.doing, g_free);
	if (!self->base.dead)
	{
		if (error != NULL)
			ai_tui_set_error(self, error->message);
		else
			ai_tui_say(self, "%d %s added", n, n == 1 ? "turn" : "turns");
		usage_load(self);
	}
	ai_tui_unref(self);
}

static void
on_import(gpointer page, const gchar *value, AiTuiJob *job)
{
	UsagePage *self = page;

	(void)value;
	if (self->base.doing != NULL)
		return;
	self->base.doing = g_strdup("Reading its transcripts");
	ai_usage_ledger_import_client_async(self->ledger, AI_CLI_CLIENT(job->object), self->base.cancellable, on_imported, ai_tui_ref(self));
}

static void
on_import_which(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) client = ai_provider_factory_new_from_string(value, NULL, &error);
	g_autofree gchar *question = g_strdup_printf("Read the transcripts %s has written on this machine?\nOnly their token counts are taken. Nothing of it is changed.", value);
	AiTuiJob next = { 0 };

	(void)job;
	if (client == NULL)
	{
		ai_tui_say(page, "%s", error->message);
		return;
	}
	next.object = client;
	ai_tui_confirm(page, question, "Yes, read them", &next, on_import);
}

static void
do_import(gpointer page)
{
	GList *list = NULL;

	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PROVIDER, "claude-code", NULL, "claude-code"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PROVIDER, "codex-cli", NULL, "codex-cli"));
	ai_tui_choose(page, "usage-import", "Add what was used in:", list, NULL, on_import_which);
}

static gpointer
export_csv(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiPriceBook) prices = ai_price_book_new_default();
	g_autofree gchar *csv = ai_usage_ledger_export_csv(AI_USAGE_LEDGER(job->object), prices, job->number, 0, cancellable, error);

	if (csv == NULL)
		return NULL;
	/* never over a file that is there */
	if (g_file_test(job->text, G_FILE_TEST_EXISTS))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "%s exists", job->text);
		return NULL;
	}
	return GINT_TO_POINTER(g_file_set_contents_full(job->text, csv, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error));
}

static void
on_export(gpointer page, const gchar *value, AiTuiJob *job)
{
	UsagePage *self = page;
	g_autofree gchar *path = NULL;
	g_autofree gchar *did = NULL;
	AiTuiJob next = { 0 };

	(void)job;
	if (*value == '\0')
		return;
	path = ai_minibuffer_expand_path(value, ai_tui_directory(self));
	did = g_strdup_printf("Written to %s", path);
	next.object = self->ledger;
	next.text = path;
	next.number = days_ago(RANGES[self->range].days);
	ai_tui_act(self, "Writing the file", did, &next, export_csv, NULL, NULL);
}

static void
do_export(gpointer page)
{
	g_autofree gchar *prompt = g_strdup_printf("Write %s as CSV to:", RANGES[((UsagePage *)page)->range].name);

	ai_tui_ask(page, "usage-export", prompt, "usage.csv", NULL, on_export);
}

static const AiTuiCommand COMMANDS[] = {
	{ "a", "ask every account on this machine what is left", do_accounts },
	{ "]", "a longer time", do_wider },
	{ "[", "a shorter time", do_narrower },
	{ "1", "today", do_today },
	{ "7", "7 days", do_week },
	{ "3", "30 days", do_month },
	{ "9", "90 days", do_quarter },
	{ "c", "draw cost, or tokens", do_what },
	{ "i", "add what Claude Code or Codex wrote down before", do_import },
	{ "e", "write it to a CSV file", do_export },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(UsagePage), COMMANDS, usage_start, usage_load, usage_build, NULL, usage_clear, NULL, usage_tick, 15
};

AI_TUI_DEFINE_PAGE(ai_tui_page_usage, "usage", "Usage", "usage", KIND,
                   "1 today  7 3 9 days  c cost or tokens  i import  e export  ? keys")
