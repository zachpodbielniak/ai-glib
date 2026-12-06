/*
 * ai-acestep-client.h - Local music generation on acestep.cpp's ace-server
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

#include <gio/gio.h>

#include "core/ai-media-generator.h"

G_BEGIN_DECLS

/**
 * AI_ACESTEP_DEFAULT_BASE_URL:
 *
 * Where ace-server listens when started with no arguments.
 */
#define AI_ACESTEP_DEFAULT_BASE_URL "http://127.0.0.1:8080"

/**
 * AI_ACESTEP_DEFAULT_TIMEOUT_SECONDS:
 *
 * How long compose and render wait for one job by default.
 */
#define AI_ACESTEP_DEFAULT_TIMEOUT_SECONDS (900)

/**
 * AI_ACESTEP_OPERATION_LM:
 *
 * The `operation` that plans a song with the language model (`POST /lm`).
 */
#define AI_ACESTEP_OPERATION_LM "lm"

/**
 * AI_ACESTEP_OPERATION_SYNTH:
 *
 * The `operation` that renders audio (`POST /synth`); the default.
 */
#define AI_ACESTEP_OPERATION_SYNTH "synth"

/**
 * AI_ACESTEP_RESULT_PLAN:
 *
 * The named result of a finished `lm` job: the plan, as JSON.
 */
#define AI_ACESTEP_RESULT_PLAN "plan"

/**
 * AI_ACESTEP_RESULT_AUDIO:
 *
 * The named result of a finished `synth` job: the audio.
 */
#define AI_ACESTEP_RESULT_AUDIO "audio"

#define AI_TYPE_ACESTEP_CLIENT (ai_acestep_client_get_type())

G_DECLARE_FINAL_TYPE(AiAcestepClient, ai_acestep_client, AI, ACESTEP_CLIENT, GObject)

AiAcestepClient *
ai_acestep_client_new(void);

AiAcestepClient *
ai_acestep_client_new_with_url(
	const gchar *base_url
);

const gchar *
ai_acestep_client_get_base_url(
	AiAcestepClient *self
);

void
ai_acestep_client_set_base_url(
	AiAcestepClient *self,
	const gchar     *base_url
);

guint
ai_acestep_client_get_timeout_seconds(
	AiAcestepClient *self
);

void
ai_acestep_client_set_timeout_seconds(
	AiAcestepClient *self,
	guint            seconds
);

void
ai_acestep_client_set_api_key(
	AiAcestepClient *self,
	const gchar     *api_key
);

gboolean
ai_acestep_client_has_api_key(
	AiAcestepClient *self
);

void
ai_acestep_client_compose_async(
	AiAcestepClient     *self,
	AiMediaRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

AiMediaRequest *
ai_acestep_client_compose_finish(
	AiAcestepClient  *self,
	GAsyncResult     *result,
	GError          **error
);

void
ai_acestep_client_render_async(
	AiAcestepClient     *self,
	AiMediaRequest      *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GBytes *
ai_acestep_client_render_finish(
	AiAcestepClient  *self,
	GAsyncResult     *result,
	gchar           **content_type,
	GError          **error
);

void
ai_acestep_client_probe_async(
	AiAcestepClient     *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_acestep_client_probe_finish(
	AiAcestepClient  *self,
	GAsyncResult     *result,
	GError          **error
);

G_END_DECLS
