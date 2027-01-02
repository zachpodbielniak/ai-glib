/*
 * ai-context-meter.h - How full the model's context window is
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * AiContextLevel:
 * @AI_CONTEXT_UNKNOWN: the tokens in use or the window are not known
 * @AI_CONTEXT_FINE: there is room
 * @AI_CONTEXT_NEAR: three quarters are used, or the compaction mark is reached
 * @AI_CONTEXT_FULL: nine tenths are used; the next turn may not fit
 *
 * How worried to look.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_CONTEXT_UNKNOWN = 0,
	AI_CONTEXT_FINE,
	AI_CONTEXT_NEAR,
	AI_CONTEXT_FULL
} AiContextLevel;

/**
 * AiContextSource:
 * @AI_CONTEXT_SOURCE_UNKNOWN: there is no number
 * @AI_CONTEXT_SOURCE_PROVIDER: the provider said so about its last request
 * @AI_CONTEXT_SOURCE_ESTIMATE: counted here from the length of the text
 * @AI_CONTEXT_SOURCE_CATALOG: from #AiModelCatalog
 * @AI_CONTEXT_SOURCE_HOST: the application said so
 *
 * Where a number came from.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_CONTEXT_SOURCE_UNKNOWN = 0,
	AI_CONTEXT_SOURCE_PROVIDER,
	AI_CONTEXT_SOURCE_ESTIMATE,
	AI_CONTEXT_SOURCE_CATALOG,
	AI_CONTEXT_SOURCE_HOST
} AiContextSource;

#define AI_TYPE_CONTEXT_LEVEL (ai_context_level_get_type())
GType
ai_context_level_get_type(void) G_GNUC_CONST;

#define AI_TYPE_CONTEXT_SOURCE (ai_context_source_get_type())
GType
ai_context_source_get_type(void) G_GNUC_CONST;

const gchar *
ai_context_level_to_string(AiContextLevel level);

const gchar *
ai_context_source_to_string(AiContextSource source);

#define AI_TYPE_CONTEXT_METER (ai_context_meter_get_type())
G_DECLARE_FINAL_TYPE(AiContextMeter, ai_context_meter, AI, CONTEXT_METER, GObject)

AiContextMeter *
ai_context_meter_new(void);

gint64
ai_context_meter_get_tokens(AiContextMeter *self);

AiContextSource
ai_context_meter_get_tokens_source(AiContextMeter *self);

void
ai_context_meter_set_tokens(
	AiContextMeter  *self,
	gint64           tokens,
	AiContextSource  source
);

gint64
ai_context_meter_get_window(AiContextMeter *self);

AiContextSource
ai_context_meter_get_window_source(AiContextMeter *self);

void
ai_context_meter_set_window(
	AiContextMeter  *self,
	gint64           window,
	AiContextSource  source
);

gdouble
ai_context_meter_get_threshold(AiContextMeter *self);

void
ai_context_meter_set_threshold(
	AiContextMeter *self,
	gdouble         share
);

gdouble
ai_context_meter_get_share(AiContextMeter *self);

gint64
ai_context_meter_get_remaining(AiContextMeter *self);

AiContextLevel
ai_context_meter_get_level(AiContextMeter *self);

gchar *
ai_context_meter_dup_text(AiContextMeter *self);

gchar *
ai_context_meter_dup_short_text(AiContextMeter *self);

gchar *
ai_context_meter_dup_details(AiContextMeter *self);

G_END_DECLS
