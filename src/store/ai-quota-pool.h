/*
 * ai-quota-pool.h - What is left across several accounts and machines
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

#include "core/ai-cli-report.h"

G_BEGIN_DECLS

#define AI_TYPE_QUOTA_POOL (ai_quota_pool_get_type())
G_DECLARE_FINAL_TYPE(AiQuotaPool, ai_quota_pool, AI, QUOTA_POOL, GObject)

AiQuotaPool *
ai_quota_pool_new(const gchar *machine);

gchar *
ai_quota_pool_dup_identity(
	const gchar *provider,
	const gchar *config_dir
);

void
ai_quota_pool_add_report(
	AiQuotaPool *self,
	AiCliReport *report,
	const gchar *label,
	const gchar *identity
);

gchar *
ai_quota_pool_export(AiQuotaPool *self);

guint
ai_quota_pool_import(
	AiQuotaPool  *self,
	const gchar  *json,
	GError      **error
);

gint
ai_quota_pool_sync(
	AiQuotaPool   *self,
	const gchar   *directory,
	GCancellable  *cancellable,
	GError       **error
);

void
ai_quota_pool_sync_async(
	AiQuotaPool         *self,
	const gchar         *directory,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gint
ai_quota_pool_sync_finish(
	AiQuotaPool   *self,
	GAsyncResult  *result,
	GError       **error
);

guint
ai_quota_pool_get_n_accounts(AiQuotaPool *self);

gboolean
ai_quota_pool_get_account(
	AiQuotaPool  *self,
	guint         index_,
	const gchar **out_provider,
	const gchar **out_label,
	const gchar **out_machine,
	gint64       *out_checked_us,
	gboolean     *out_identified
);

guint
ai_quota_pool_get_n_windows(
	AiQuotaPool *self,
	gint64       now_us
);

gboolean
ai_quota_pool_get_window(
	AiQuotaPool  *self,
	guint         index_,
	gint64        now_us,
	const gchar **out_provider,
	const gchar **out_label,
	gdouble      *out_remaining,
	guint        *out_accounts,
	guint        *out_unknown,
	gint64       *out_reset_us
);

G_END_DECLS
