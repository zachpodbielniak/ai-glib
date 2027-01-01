/*
 * ai-model-catalog.h - Every model this library knows about, and what it
 *                      can do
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

#include "core/ai-model-info.h"
#include "core/ai-provider.h"

G_BEGIN_DECLS

/**
 * AI_MODEL_CATALOG_FILENAME:
 *
 * The name of a catalog file in any of the directories one is read from.
 *
 * Since: 0.32.0
 */
#define AI_MODEL_CATALOG_FILENAME "models.yaml"

#define AI_TYPE_MODEL_CATALOG (ai_model_catalog_get_type())

G_DECLARE_FINAL_TYPE(AiModelCatalog, ai_model_catalog, AI, MODEL_CATALOG, GObject)

AiModelCatalog *
ai_model_catalog_new(void);

void
ai_model_catalog_load_async(
	AiModelCatalog      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_model_catalog_load_finish(
	AiModelCatalog  *self,
	GAsyncResult    *result,
	GError         **error
);

gboolean
ai_model_catalog_add_data(
	AiModelCatalog  *self,
	const gchar     *yaml,
	gssize           length,
	GError         **error
);

const gchar *
ai_model_catalog_get_updated(AiModelCatalog *self);

GList *
ai_model_catalog_list_providers(AiModelCatalog *self);

GList *
ai_model_catalog_list(
	AiModelCatalog *self,
	const gchar    *provider,
	gboolean        include_retired
);

AiModelInfo *
ai_model_catalog_lookup(
	AiModelCatalog *self,
	const gchar    *provider,
	const gchar    *model
);

AiModelInfo *
ai_model_catalog_get_default(
	AiModelCatalog *self,
	const gchar    *provider
);

gint64
ai_model_catalog_get_context_window(
	AiModelCatalog *self,
	const gchar    *provider,
	const gchar    *model
);

void
ai_model_catalog_refresh_async(
	AiModelCatalog      *self,
	AiProvider          *provider,
	guint                max_age,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_model_catalog_refresh_finish(
	AiModelCatalog  *self,
	GAsyncResult    *result,
	GError         **error
);

gint64
ai_model_catalog_get_age(
	AiModelCatalog *self,
	const gchar    *provider
);

G_END_DECLS
