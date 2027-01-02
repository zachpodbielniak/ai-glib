/*
 * ai-usage-ledger.h - What was used, turn by turn
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <gio/gio.h>

#include "core/ai-cli-client.h"
#include "core/ai-provider.h"
#include "model/ai-usage.h"
#include "store/ai-price-book.h"

G_BEGIN_DECLS

/* ---- One turn ---- */

#define AI_TYPE_USAGE_RECORD (ai_usage_record_get_type())
G_DECLARE_FINAL_TYPE(AiUsageRecord, ai_usage_record, AI, USAGE_RECORD, GObject)

AiUsageRecord *
ai_usage_record_new(
	const gchar *provider,
	const gchar *model,
	gint64       time_us
);

AiUsageRecord *
ai_usage_record_new_for_turn(
	AiProvider *provider,
	AiUsage    *usage,
	gint64      cost_micros,
	gint64      time_us
);

/* ---- A sum of them ---- */

/**
 * AiUsageGroup:
 * @AI_USAGE_GROUP_NONE: one sum of everything
 * @AI_USAGE_GROUP_DAY: by day, in local time
 * @AI_USAGE_GROUP_PROVIDER: by provider
 * @AI_USAGE_GROUP_MODEL: by model, under the name it is priced under
 * @AI_USAGE_GROUP_PROJECT: by project
 * @AI_USAGE_GROUP_ACCOUNT: by account
 * @AI_USAGE_GROUP_THREAD: by thread
 *
 * What a sum is for. They combine: day and model gives a row for each model
 * of each day.
 */
typedef enum
{
	AI_USAGE_GROUP_NONE     = 0,
	AI_USAGE_GROUP_DAY      = 1 << 0,
	AI_USAGE_GROUP_PROVIDER = 1 << 1,
	AI_USAGE_GROUP_MODEL    = 1 << 2,
	AI_USAGE_GROUP_PROJECT  = 1 << 3,
	AI_USAGE_GROUP_ACCOUNT  = 1 << 4,
	AI_USAGE_GROUP_THREAD   = 1 << 5
} AiUsageGroup;

#define AI_TYPE_USAGE_SUMMARY (ai_usage_summary_get_type())
G_DECLARE_FINAL_TYPE(AiUsageSummary, ai_usage_summary, AI, USAGE_SUMMARY, GObject)

const gchar *
ai_usage_summary_get_label(
	AiUsageSummary *self,
	AiUsageGroup    group
);

guint64
ai_usage_summary_get_turns(AiUsageSummary *self);

gint64
ai_usage_summary_get_tokens(
	AiUsageSummary *self,
	const gchar    *kind
);

gint64
ai_usage_summary_get_cost_micros(AiUsageSummary *self);

gint64
ai_usage_summary_get_estimated_micros(AiUsageSummary *self);

guint64
ai_usage_summary_get_unpriced(AiUsageSummary *self);

gchar *
ai_usage_summaries_to_csv(
	GList        *summaries,
	AiUsageGroup  groups
);

gchar *
ai_usage_summaries_to_json(
	GList        *summaries,
	AiUsageGroup  groups
);

/* ---- The ledger ---- */

#define AI_TYPE_USAGE_LEDGER (ai_usage_ledger_get_type())
G_DECLARE_FINAL_TYPE(AiUsageLedger, ai_usage_ledger, AI, USAGE_LEDGER, GObject)

AiUsageLedger *
ai_usage_ledger_new(const gchar *directory);

const gchar *
ai_usage_ledger_get_directory(AiUsageLedger *self);

gboolean
ai_usage_ledger_add(
	AiUsageLedger  *self,
	AiUsageRecord  *record,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_usage_ledger_add_async(
	AiUsageLedger       *self,
	AiUsageRecord       *record,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_usage_ledger_add_finish(
	AiUsageLedger  *self,
	GAsyncResult   *result,
	GError        **error
);

GList *
ai_usage_ledger_summarise(
	AiUsageLedger  *self,
	AiPriceBook    *prices,
	AiUsageGroup    groups,
	gint64          since_us,
	gint64          until_us,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_usage_ledger_summarise_async(
	AiUsageLedger       *self,
	AiPriceBook         *prices,
	AiUsageGroup         groups,
	gint64               since_us,
	gint64               until_us,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GList *
ai_usage_ledger_summarise_finish(
	AiUsageLedger  *self,
	GAsyncResult   *result,
	GError        **error
);

gchar *
ai_usage_ledger_export_csv(
	AiUsageLedger  *self,
	AiPriceBook    *prices,
	gint64          since_us,
	gint64          until_us,
	GCancellable   *cancellable,
	GError        **error
);

gint
ai_usage_ledger_import(
	AiUsageLedger  *self,
	const gchar    *provider,
	const gchar    *root,
	const gchar    *account,
	GCancellable   *cancellable,
	GError        **error
);

void
ai_usage_ledger_import_client_async(
	AiUsageLedger       *self,
	AiCliClient         *client,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gint
ai_usage_ledger_import_client_finish(
	AiUsageLedger  *self,
	GAsyncResult   *result,
	GError        **error
);

G_END_DECLS
