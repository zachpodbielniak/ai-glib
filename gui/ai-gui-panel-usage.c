/*
 * ai-gui-panel-usage.c - What is left, what was used, what it cost
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The limits are what each program says about its account.  The charts are
 * ai-glib's own ledger.  A cost that nobody stated and no price covers is
 * unknown, and the panel says so in place of a smaller number.
 */

#include "ai-gui-panel-chart.h"
#include "ai-gui-panel-kit.h"
#include "ai-gui-panels.h"
#include "ai-gui-style.h"

#include "core/ai-quota.h"

#include <string.h>

#define DAY_US (G_GINT64_CONSTANT(86400) * G_USEC_PER_SEC)

typedef struct
{
	AiGuiKit   *kit;
	AiQuota     quota;          /* of the conversation's own account */
	AiQuotaPool *pool;          /* of every account that was asked for */
	gint        days;
	gboolean    money;
	AiUsageGroup series;
	GtkWidget  *scroll;
	GtkWidget  *limits;
	GtkWidget  *spent;
	GSource    *tick;
} Usage;

typedef struct
{
	GList   *by_day;       /* day and series */
	GList   *by_project;
	GList   *by_model;
	GList   *all;
	GList   *today;
	gchar   *prices;       /* their date */
} Sums;

typedef struct
{
	gint64       since;
	AiUsageGroup series;
} Range;

static void
usage_free(gpointer data)
{
	Usage *self = data;

	if (self->tick != NULL)
	{
		g_source_destroy(self->tick);
		g_source_unref(self->tick);
	}
	/* Stop, drain, clear: in this order (ai-quota.h). */
	ai_quota_stop(&self->quota);
	ai_quota_drain(&self->quota);
	ai_quota_clear(&self->quota);
	g_clear_object(&self->pool);
	g_free(self);
}

static void
list_free(GList *list)
{
	g_list_free_full(list, g_object_unref);
}

static void
sums_free(gpointer data)
{
	Sums *sums = data;

	list_free(sums->by_day);
	list_free(sums->by_project);
	list_free(sums->by_model);
	list_free(sums->all);
	list_free(sums->today);
	g_free(sums->prices);
	g_free(sums);
}

static gint64
start_of_today(void)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) day = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now),
	                                                 g_date_time_get_day_of_month(now), 0, 0, 0.0);

	return g_date_time_to_unix(day) * G_USEC_PER_SEC;
}

static gpointer
do_sum(gpointer input, GCancellable *cancellable, GError **error)
{
	Range *range = input;
	g_autoptr(AiUsageLedger) ledger = ai_usage_ledger_new(NULL);
	g_autoptr(AiPriceBook) prices = ai_price_book_new_default();
	g_autoptr(GError) problem = NULL;
	Sums *sums = g_new0(Sums, 1);

	sums->prices = g_strdup(ai_price_book_get_updated(prices));
	sums->by_day = ai_usage_ledger_summarise(ledger, prices, AI_USAGE_GROUP_DAY | range->series, range->since, 0, cancellable, &problem);
	if (problem == NULL)
		sums->by_project = ai_usage_ledger_summarise(ledger, prices, AI_USAGE_GROUP_PROJECT, range->since, 0, cancellable, &problem);
	if (problem == NULL)
		sums->by_model = ai_usage_ledger_summarise(ledger, prices, AI_USAGE_GROUP_MODEL, range->since, 0, cancellable, &problem);
	if (problem == NULL)
		sums->all = ai_usage_ledger_summarise(ledger, prices, AI_USAGE_GROUP_NONE, range->since, 0, cancellable, &problem);
	if (problem == NULL)
		sums->today = ai_usage_ledger_summarise(ledger, prices, AI_USAGE_GROUP_NONE, start_of_today(), 0, cancellable, &problem);
	if (problem == NULL)
		return sums;
	sums_free(sums);
	g_propagate_error(error, g_steal_pointer(&problem));
	return NULL;
}

/* ---- limits ------------------------------------------------------------------------- */

static void
box_clear(GtkWidget *box)
{
	GtkWidget *child;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
}

static void
limit_row(GtkWidget *card, const gchar *label, gdouble remaining, const gchar *reset)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4), *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8), *text;
	g_autofree gchar *percent = ai_quota_format_percent(remaining);
	g_autofree gchar *plain = ai_gui_plain_line(label);

	gtk_widget_add_css_class(row, "aip-card-row");
	text = gtk_label_new(plain);
	gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(text, TRUE);
	gtk_box_append(GTK_BOX(head), text);
	if (percent != NULL)
	{
		g_autofree gchar *left = g_strdup_printf(_("%s left"), percent);

		text = gtk_label_new(left);
	}
	else
		text = gtk_label_new(_("unknown"));
	gtk_widget_add_css_class(text, "aip-row-meta");
	if (percent != NULL && remaining <= 10.0)
		gtk_widget_add_css_class(text, "aip-tone-bad");
	else if (percent != NULL && remaining <= 25.0)
		gtk_widget_add_css_class(text, "aip-tone-warn");
	gtk_box_append(GTK_BOX(head), text);
	gtk_box_append(GTK_BOX(row), head);
	if (percent != NULL)
	{
		GtkWidget *bar = gtk_progress_bar_new();

		gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), CLAMP(remaining / 100.0, 0.0, 1.0));
		gtk_widget_add_css_class(bar, "aip-limit");
		if (remaining <= 10.0)
			gtk_widget_add_css_class(bar, "aip-limit-bad");
		else if (remaining <= 25.0)
			gtk_widget_add_css_class(bar, "aip-limit-warn");
		gtk_box_append(GTK_BOX(row), bar);
	}
	if (reset != NULL)
	{
		g_autofree gchar *line = g_strdup_printf(_("Resets %s"), reset);

		text = gtk_label_new(line);
		gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
		gtk_widget_add_css_class(text, "aip-row-subtitle");
		gtk_box_append(GTK_BOX(row), text);
	}
	ai_gui_card_append(card, row);
}

static void
limits_make(Usage *self)
{
	JsonArray *entries = ai_quota_entries(&self->quota);
	guint count = entries != NULL ? json_array_get_length(entries) : 0, i;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	const gchar *heading = ai_quota_heading(&self->quota);
	GtkWidget *card;

	box_clear(self->limits);
	if (ai_gui_kit_session(self->kit) != NULL)
	{
		const gchar *reason = ai_quota_reason(&self->quota);

		card = ai_gui_card_new(self->limits, heading);
		for (i = 0; i < count; i++)
		{
			JsonObject *row = ai_quota_object(json_array_get_element(entries, i));
			g_autofree gchar *reset = ai_quota_format_reset(row, now);

			if (row != NULL)
				limit_row(card, ai_quota_row_label(row), ai_quota_remaining(row), reset);
		}
		if (count == 0)
			ai_gui_card_text(card, self->quota.pending ? _("Asking\xe2\x80\xa6") : reason != NULL ? reason
			                 : _("This provider does not say what is left. Its console does."), FALSE, TRUE);
	}
	if (self->pool != NULL && ai_quota_pool_get_n_windows(self->pool, g_get_real_time()) > 0)
	{
		guint n = ai_quota_pool_get_n_windows(self->pool, g_get_real_time());

		card = ai_gui_card_new(self->limits, _("All accounts on this machine"));
		for (i = 0; i < n; i++)
		{
			const gchar *provider, *label;
			gdouble remaining;
			guint accounts, unknown;
			gint64 reset;
			g_autofree gchar *name = NULL;
			g_autofree gchar *when = NULL;

			if (!ai_quota_pool_get_window(self->pool, i, g_get_real_time(), &provider, &label, &remaining, &accounts, &unknown, &reset))
				continue;
			name = accounts > 1 ? g_strdup_printf("%s \xc2\xb7 %s \xc2\xb7 %u accounts", provider, label, accounts) : g_strdup_printf("%s \xc2\xb7 %s", provider, label);
			if (reset > 0)
			{
				g_autoptr(GDateTime) at = g_date_time_new_from_unix_local(reset / G_USEC_PER_SEC);

				when = at != NULL ? g_date_time_format(at, "%a %H:%M") : NULL;
			}
			limit_row(card, name, remaining, when);
		}
	}
}

static void
on_quota(gpointer user_data)
{
	limits_make(user_data);
}

static gboolean
on_tick(gpointer user_data)
{
	Usage *self = user_data;
	AiGuiSession *session = ai_gui_kit_session(self->kit);

	/* A question is a process: only while somebody looks. */
	if (ai_quota_refresh(&self->quota, session != NULL ? ai_gui_session_get_provider(session) : NULL,
	                     gtk_widget_get_mapped(GTK_WIDGET(self->kit))))
		limits_make(self);
	return G_SOURCE_CONTINUE;
}

/* Every installed program that can say: one process each, no model. */
static gpointer
do_pool(gpointer input, GCancellable *cancellable, GError **error)
{
	static const gchar *const names[] = { "claude-code", "codex-cli", NULL };
	AiQuotaPool *pool = ai_quota_pool_new(NULL);
	guint i, found = 0;
	g_autoptr(GString) why = g_string_new(NULL);

	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GError) problem = NULL;
		g_autoptr(GObject) client = ai_provider_factory_new_from_string(names[i], NULL, &problem);
		g_autoptr(AiCliReport) report = NULL;
		g_autofree gchar *identity = NULL;

		if (client != NULL && AI_IS_CLI_CLIENT(client))
			report = ai_cli_client_query_report(AI_CLI_CLIENT(client), AI_CLI_REPORT_USAGE, 0, cancellable, &problem);
		if (report == NULL)
		{
			g_string_append_printf(why, "%s%s: %s", why->len > 0 ? "; " : "", names[i], problem != NULL ? problem->message : "");
			continue;
		}
		identity = ai_quota_pool_dup_identity(names[i], NULL);
		ai_quota_pool_add_report(pool, report, NULL, identity);
		found++;
	}
	if (found > 0)
		return pool;
	g_object_unref(pool);
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _("No account could be read. %s"), why->str);
	return NULL;
}

static void
on_pool(AiGuiKit *kit, gpointer result, const GError *error)
{
	Usage *self = ai_gui_kit_state(kit);

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	g_set_object(&self->pool, result);
	limits_make(self);
}

static void
act_pool(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_act(kit, _("Asking claude and codex what is left"), do_pool, NULL, NULL, on_pool, g_object_unref);
}

/* ---- what was used --------------------------------------------------------------------- */

static void
tile(GtkWidget *grid, gint column, const gchar *label, const gchar *value, const gchar *note)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2), *text;

	gtk_widget_add_css_class(box, "card");
	gtk_widget_add_css_class(box, "aip-tile");
	text = gtk_label_new(label);
	gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(text, "aip-row-subtitle");
	gtk_box_append(GTK_BOX(box), text);
	text = gtk_label_new(value);
	gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(text, "aip-big");
	gtk_box_append(GTK_BOX(box), text);
	text = gtk_label_new(note);
	gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(text, "aip-row-subtitle");
	gtk_box_append(GTK_BOX(box), text);
	gtk_widget_set_hexpand(box, TRUE);
	gtk_grid_attach(GTK_GRID(grid), box, column, 0, 1, 1);
}

static gint64
all_tokens(AiUsageSummary *sum)
{
	return ai_usage_summary_get_tokens(sum, "input") + ai_usage_summary_get_tokens(sum, "output") +
		ai_usage_summary_get_tokens(sum, "cache-read") + ai_usage_summary_get_tokens(sum, "cache-write") +
		ai_usage_summary_get_tokens(sum, "cache-write-long");
}

static void
spent_tile(GtkWidget *grid, gint column, const gchar *label, GList *sums)
{
	AiUsageSummary *sum = sums != NULL ? sums->data : NULL;
	g_autofree gchar *cost = sum != NULL ? ai_gui_format_cost(ai_usage_summary_get_cost_micros(sum)) : g_strdup("$0.00");
	g_autofree gchar *tokens = ai_gui_format_count(sum != NULL ? all_tokens(sum) : 0);
	g_autofree gchar *note = NULL;
	g_autofree gchar *value = NULL;

	/* Some turns without a known cost: at least this much. */
	value = sum != NULL && ai_usage_summary_get_unpriced(sum) > 0 && ai_usage_summary_get_cost_micros(sum) >= 0
		? g_strdup_printf("\xe2\x89\xa5 %s", cost) : g_strdup(cost);
	note = g_strdup_printf(_("%s tokens"), tokens);
	tile(grid, column, label, value, note);
}

/* Projects by the name every list gives them. */
static void
name_projects(AiGuiChartData *data)
{
	guint i;

	for (i = 0; i < data->labels->len; i++)
	{
		gchar *label = g_ptr_array_index(data->labels, i);

		if (!g_path_is_absolute(label))
			continue;
		data->labels->pdata[i] = ai_project_label_for_path(label);
		g_free(label);
	}
}

/* The same numbers as words: for a screen reader, and to be sure. */
static void
table_card(GtkWidget *page, const gchar *title, GList *sums, AiUsageGroup group)
{
	GtkWidget *expander = gtk_expander_new(title), *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GList *l;

	gtk_widget_add_css_class(card, "card");
	gtk_widget_add_css_class(card, "aip-card");
	gtk_widget_set_margin_top(card, 6);
	for (l = sums; l != NULL; l = l->next)
	{
		const gchar *label = ai_usage_summary_get_label(l->data, group);
		g_autofree gchar *cost = ai_gui_format_cost(ai_usage_summary_get_cost_micros(l->data));
		g_autofree gchar *tokens = ai_gui_format_count(all_tokens(l->data));
		g_autofree gchar *value = g_strdup_printf(_("%s \xc2\xb7 %s tokens \xc2\xb7 %" G_GUINT64_FORMAT " turns"), cost, tokens,
		                                          ai_usage_summary_get_turns(l->data));

		{
			g_autofree gchar *name = label != NULL && g_path_is_absolute(label) ? ai_project_label_for_path(label) : g_strdup(label);

			ai_gui_card_fact(card, name != NULL ? name : _("(not recorded)"), value, AI_GUI_TONE_NONE);
		}
	}
	gtk_expander_set_child(GTK_EXPANDER(expander), card);
	gtk_widget_add_css_class(expander, "aip-table");
	gtk_box_append(GTK_BOX(page), expander);
}

static void
on_summed(AiGuiKit *kit, gpointer result, const GError *error)
{
	Usage *self = ai_gui_kit_state(kit);
	Sums *sums = result;
	const gchar *kind = self->money ? "cost" : "tokens";
	AiUsageSummary *all;
	GtkWidget *grid, *card;
	AiGuiChartData *data;
	g_autofree gchar *days = NULL;
	g_autofree gchar *title = NULL;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	box_clear(self->spent);
	days = g_strdup_printf(_("Last %d days"), self->days);
	ai_gui_kit_set_caption(kit, days);
	all = sums->all != NULL ? sums->all->data : NULL;
	if (all == NULL)
	{
		card = ai_gui_card_new(self->spent, _("Used"));
		ai_gui_card_text(card, _("Nothing is recorded for these days yet. Every turn from now on is. What Claude Code and Codex did by themselves "
		                         "can be read from their own records: press i."), FALSE, TRUE);
		ai_gui_kit_show_content(kit);
		return;
	}
	grid = gtk_grid_new();
	gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
	gtk_grid_set_column_homogeneous(GTK_GRID(grid), TRUE);
	spent_tile(grid, 0, _("Today"), sums->today);
	spent_tile(grid, 1, days, sums->all);
	gtk_box_append(GTK_BOX(self->spent), grid);

	title = g_strdup_printf(self->series == AI_USAGE_GROUP_MODEL ? _("%s a day, by model") : self->series == AI_USAGE_GROUP_PROVIDER
	                        ? _("%s a day, by provider") : _("%s a day, by project"), self->money ? _("Cost") : _("Tokens"));
	data = ai_gui_chart_data_by_day(sums->by_day, self->series, kind);
	card = ai_gui_card_new(self->spent, title);
	ai_gui_card_append(card, ai_gui_chart_new(data, FALSE, title));
	data = ai_gui_chart_data_by_label(sums->by_project, AI_USAGE_GROUP_PROJECT, kind, 8);
	name_projects(data);
	card = ai_gui_card_new(self->spent, self->money ? _("Cost by project") : _("Tokens by project"));
	if (data->labels->len > 0)
		ai_gui_card_append(card, ai_gui_chart_new(data, TRUE, _("By project")));
	else
	{
		ai_gui_chart_data_free(data);
		ai_gui_card_text(card, _("No cost is known for any of it."), FALSE, TRUE);
	}
	table_card(self->spent, _("Models, as a table"), sums->by_model, AI_USAGE_GROUP_MODEL);
	table_card(self->spent, _("Projects, as a table"), sums->by_project, AI_USAGE_GROUP_PROJECT);
	{
		g_autoptr(GString) note = g_string_new(NULL);

		if (ai_usage_summary_get_unpriced(all) > 0)
			g_string_append_printf(note, _("%" G_GUINT64_FORMAT " of %" G_GUINT64_FORMAT " turns have no known cost, so the real sum is higher. "),
			                       ai_usage_summary_get_unpriced(all), ai_usage_summary_get_turns(all));
		if (ai_usage_summary_get_estimated_micros(all) > 0)
			g_string_append_printf(note, _("Where the provider named no cost it is worked out from its public prices of %s. "
			                               "On a subscription that is what the API would have charged, and not what you paid."),
			                       sums->prices != NULL ? sums->prices : "?");
		if (note->len > 0)
			ai_gui_card_text(ai_gui_card_new(self->spent, NULL), note->str, FALSE, TRUE);
	}
	ai_gui_kit_show_content(kit);
}

static void
on_refresh(AiGuiKit *kit)
{
	Usage *self = ai_gui_kit_state(kit);
	Range *range = g_new0(Range, 1);

	on_tick(self);
	limits_make(self);
	range->since = start_of_today() - (self->days - 1) * DAY_US;
	range->series = self->series;
	ai_gui_kit_show_loading(kit, _("Adding up\xe2\x80\xa6"));
	ai_gui_kit_load(kit, do_sum, range, g_free, on_summed, sums_free);
}

/* ---- actions ---------------------------------------------------------------------------------- */

static void
act_days(AiGuiKit *kit, AiGuiRow *row)
{
	Usage *self = ai_gui_kit_state(kit);

	self->days = self->days == 7 ? 30 : self->days == 30 ? 90 : 7;
	ai_gui_kit_refresh(kit);
}

static void
act_kind(AiGuiKit *kit, AiGuiRow *row)
{
	Usage *self = ai_gui_kit_state(kit);

	self->money = !self->money;
	ai_gui_kit_refresh(kit);
}

static void
act_series(AiGuiKit *kit, AiGuiRow *row)
{
	Usage *self = ai_gui_kit_state(kit);

	self->series = self->series == AI_USAGE_GROUP_MODEL ? AI_USAGE_GROUP_PROVIDER
		: self->series == AI_USAGE_GROUP_PROVIDER ? AI_USAGE_GROUP_PROJECT : AI_USAGE_GROUP_MODEL;
	ai_gui_kit_refresh(kit);
}

typedef struct
{
	gint64  since;
	GFile  *file;
} Export;

static void
export_free(gpointer data)
{
	g_clear_object(&((Export *)data)->file);
	g_free(data);
}

static gpointer
do_export(gpointer input, GCancellable *cancellable, GError **error)
{
	Export *export = input;
	g_autoptr(AiUsageLedger) ledger = ai_usage_ledger_new(NULL);
	g_autoptr(AiPriceBook) prices = ai_price_book_new_default();
	g_autofree gchar *text = ai_usage_ledger_export_csv(ledger, prices, export->since, 0, cancellable, error);

	if (text == NULL || !g_file_replace_contents(export->file, text, strlen(text), NULL, FALSE, G_FILE_CREATE_PRIVATE, NULL, cancellable, error))
		return NULL;
	return g_file_get_path(export->file);
}

static void
on_exported(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("Saved %s"), (const gchar *)result);
}

static void
on_save_chosen(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	g_autoptr(GFile) file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, NULL);
	Export *export;

	g_weak_ref_clear(ref);
	g_free(ref);
	if (kit == NULL || file == NULL || ai_gui_kit_state(kit) == NULL)
		return;
	export = g_new0(Export, 1);
	export->file = g_object_ref(file);
	export->since = start_of_today() - (((Usage *)ai_gui_kit_state(kit))->days - 1) * DAY_US;
	ai_gui_kit_act(kit, _("Writing the table"), do_export, export, export_free, on_exported, g_free);
}

static void
act_export(AiGuiKit *kit, AiGuiRow *row)
{
	g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(kit));
	GWeakRef *ref = g_new0(GWeakRef, 1);

	g_weak_ref_init(ref, kit);
	gtk_file_dialog_set_title(dialog, _("Save what was used"));
	gtk_file_dialog_set_initial_name(dialog, "ai-usage.csv");
	gtk_file_dialog_save(dialog, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, ai_gui_kit_get_cancellable(kit), on_save_chosen, ref);
}

static gpointer
do_import(gpointer input, GCancellable *cancellable, GError **error)
{
	static const gchar *const names[] = { "claude-code", "codex-cli", NULL };
	g_autoptr(AiUsageLedger) ledger = ai_usage_ledger_new(NULL);
	gint all = 0;
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GObject) client = ai_provider_factory_new_from_string(names[i], NULL, NULL);
		g_autofree gchar *root = client != NULL && AI_IS_CLI_CLIENT(client)
			? ai_cli_client_dup_native_session_root(AI_CLI_CLIENT(client)) : NULL;
		gint got;

		if (root == NULL || !g_file_test(root, G_FILE_TEST_IS_DIR))
			continue;   /* never used here */
		got = ai_usage_ledger_import(ledger, names[i], root, NULL, cancellable, error);
		if (got < 0)
			return NULL;
		all += got;
	}
	return GINT_TO_POINTER(all + 1);
}

static void
on_imported(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("%d requests added"), GPOINTER_TO_INT(result) - 1);
	ai_gui_kit_refresh(kit);
}

static void
on_import(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	ai_gui_kit_act(kit, _("Reading the records of claude and codex"), do_import, NULL, NULL, on_imported, NULL);
}

static void
act_import(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_confirm(kit, _("Read what Claude Code and Codex recorded?"),
	                   _("Their session files in ~/.claude and ~/.codex are read for the number of tokens, the model, the day and the folder. "
	                     "What was said is not copied, and nothing is written there. Reading again adds only what is new."),
	                   _("Read them"), FALSE, on_import, NULL, NULL);
}

static gboolean
on_key(AiGuiKit *kit, const gchar *key)
{
	Usage *self = ai_gui_kit_state(kit);
	GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->scroll));
	gdouble step = strcmp(key, "j") == 0 || strcmp(key, "Down") == 0 ? 60.0 : strcmp(key, "k") == 0 || strcmp(key, "Up") == 0 ? -60.0
		: strcmp(key, "C-d") == 0 || strcmp(key, "Page_Down") == 0 ? 400.0 : strcmp(key, "C-u") == 0 || strcmp(key, "Page_Up") == 0 ? -400.0
		: strcmp(key, "g") == 0 ? -1e9 : strcmp(key, "G") == 0 ? 1e9 : 0.0;

	if (step == 0.0)
		return FALSE;
	gtk_adjustment_set_value(adjustment, gtk_adjustment_get_value(adjustment) + step);
	return TRUE;
}

static const AiGuiAct ACTS[] = {
	{ "d", N_("7, 30 or 90 days"), "x-office-calendar-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_days, NULL },
	{ "c", N_("Cost or tokens"), "view-refresh-symbolic", AI_GUI_ACT_PANEL, act_kind, NULL },
	{ "b", N_("By model, provider or project"), NULL, AI_GUI_ACT_PANEL, act_series, NULL },
	{ "L", N_("What is left in every account"), NULL, AI_GUI_ACT_PANEL, act_pool, NULL },
	{ "e", N_("Save as CSV"), "document-save-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_export, NULL },
	{ "i", N_("Read Claude Code's and Codex's records"), NULL, AI_GUI_ACT_PANEL, act_import, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
usage_create(AiGuiWindow *window, const gchar *argument)
{
	Usage *self = g_new0(Usage, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, usage_free);
	GtkWidget *page = ai_gui_card_page();

	self->kit = AI_GUI_KIT(panel);
	self->days = 30;
	self->money = TRUE;
	self->series = AI_USAGE_GROUP_MODEL;
	self->quota.changed = on_quota;
	self->quota.user_data = self;
	self->limits = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	self->spent = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_box_append(GTK_BOX(page), self->limits);
	gtk_box_append(GTK_BOX(page), self->spent);
	self->scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroll), page);
	ai_gui_kit_set_content(self->kit, self->scroll);
	ai_gui_kit_set_key_hook(self->kit, on_key);
	ai_gui_kit_set_refresh(self->kit, on_refresh);
	self->tick = g_timeout_source_new_seconds(5);
	g_source_set_callback(self->tick, on_tick, self, NULL);
	g_source_attach(self->tick, g_main_context_get_thread_default());
	ai_gui_kit_refresh(self->kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_usage = {
	"usage", N_("Usage"), "power-profile-balanced-symbolic", "usage", FALSE,
	usage_create, ai_gui_kit_set_session, ai_gui_kit_key
};
