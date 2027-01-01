/*
 * ai-model-info.h - What is known about one model of one provider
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

#include <glib-object.h>

#include "core/ai-enums.h"

G_BEGIN_DECLS

/**
 * AiModelStatus:
 * @AI_MODEL_STATUS_UNKNOWN: nothing says
 * @AI_MODEL_STATUS_CURRENT: in service
 * @AI_MODEL_STATUS_PREVIEW: in service, as a preview or beta
 * @AI_MODEL_STATUS_DEPRECATED: in service, with its retirement announced
 * @AI_MODEL_STATUS_RETIRED: requests to it fail
 *
 * Where a model is in its life.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_MODEL_STATUS_UNKNOWN = 0,
	AI_MODEL_STATUS_CURRENT,
	AI_MODEL_STATUS_PREVIEW,
	AI_MODEL_STATUS_DEPRECATED,
	AI_MODEL_STATUS_RETIRED
} AiModelStatus;

GType ai_model_status_get_type(void);
#define AI_TYPE_MODEL_STATUS (ai_model_status_get_type())

const gchar *
ai_model_status_to_string(AiModelStatus status);

/**
 * AiModelOrigin:
 * @AI_MODEL_ORIGIN_SHIPPED: the table ai-glib comes with
 * @AI_MODEL_ORIGIN_USER: a models.yaml of the user's or the machine's
 * @AI_MODEL_ORIGIN_LIVE: the provider's own list
 *
 * Which source first named a model.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_MODEL_ORIGIN_SHIPPED = 0,
	AI_MODEL_ORIGIN_USER,
	AI_MODEL_ORIGIN_LIVE
} AiModelOrigin;

GType ai_model_origin_get_type(void);
#define AI_TYPE_MODEL_ORIGIN (ai_model_origin_get_type())

#define AI_TYPE_MODEL_INFO (ai_model_info_get_type())

typedef struct _AiModelInfo AiModelInfo;

GType
ai_model_info_get_type(void) G_GNUC_CONST;

AiModelInfo *
ai_model_info_ref(AiModelInfo *self);

void
ai_model_info_unref(AiModelInfo *self);

const gchar *
ai_model_info_get_provider(const AiModelInfo *self);

const gchar *
ai_model_info_get_id(const AiModelInfo *self);

const gchar *
ai_model_info_get_name(const AiModelInfo *self);

const gchar * const *
ai_model_info_get_aliases(const AiModelInfo *self);

gint64
ai_model_info_get_context_window(const AiModelInfo *self);

gint64
ai_model_info_get_max_output(const AiModelInfo *self);

const gchar * const *
ai_model_info_get_input_modalities(const AiModelInfo *self);

const gchar * const *
ai_model_info_get_output_modalities(const AiModelInfo *self);

AiTriState
ai_model_info_takes_input(
	const AiModelInfo *self,
	const gchar       *modality
);

const gchar * const *
ai_model_info_get_efforts(const AiModelInfo *self);

const gchar *
ai_model_info_get_default_effort(const AiModelInfo *self);

AiModelStatus
ai_model_info_get_status(const AiModelInfo *self);

const gchar *
ai_model_info_get_replacement(const AiModelInfo *self);

const gchar *
ai_model_info_get_source(const AiModelInfo *self);

gboolean
ai_model_info_get_is_default(const AiModelInfo *self);

AiModelOrigin
ai_model_info_get_origin(const AiModelInfo *self);

AiTriState
ai_model_info_get_listed(const AiModelInfo *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiModelInfo, ai_model_info_unref)

G_END_DECLS
