/*
 * ai-model-info-private.h - Building an AiModelInfo
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-model-info-private.h is an internal header"
#endif

#include <gio/gio.h>

#include "core/ai-cli-client.h"
#include "core/ai-model-info.h"

G_BEGIN_DECLS

/*
 * Fields are NULL, 0 or UNSET when nothing states them.  Written by
 * whoever made it, before anybody else has it; never after.
 */
struct _AiModelInfo
{
	gchar          *provider;
	gchar          *id;
	gchar          *name;
	gchar         **aliases;
	gint64          context_window;
	gint64          max_output;
	gchar         **input;
	gchar         **output;
	gchar         **efforts;
	gchar          *default_effort;
	AiModelStatus   status;
	gchar          *replacement;
	gchar          *source;
	gboolean        is_default;
	AiModelOrigin   origin;
	AiTriState      listed;
};

AiModelInfo *
ai_model_info_new_internal(
	const gchar   *provider,
	const gchar   *id,
	AiModelOrigin  origin
);

AiModelInfo *
ai_model_info_copy_internal(const AiModelInfo *from);

/*
 * @base with every field @over states taken from @over.  Provider, id and
 * origin stay @base's.  (transfer full)
 */
AiModelInfo *
ai_model_info_merge_internal(
	const AiModelInfo *base,
	const AiModelInfo *over
);

/*
 * Model lists this library reads for itself, because the client's own
 * list_models is a fixed one or says less than the program does: codex's
 * app-server `model/list`, `grok models` and `pi --list-models`.
 */
gboolean
ai_model_live_supported(AiCliClient *client);

void
ai_model_live_list_async(
	AiCliClient         *client,
	guint                timeout_ms,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* (transfer full) (element-type AiModelInfo) */
GPtrArray *
ai_model_live_list_finish(
	AiCliClient   *client,
	GAsyncResult  *result,
	GError       **error
);

/* The parsers, for tests. */
GPtrArray *
ai_model_live_parse_pi(const gchar *text);

GPtrArray *
ai_model_live_parse_grok(const gchar *text);

GPtrArray *
ai_model_live_parse_codex(
	const gchar  *lines,
	GError      **error
);

G_END_DECLS
