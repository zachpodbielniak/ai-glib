/*
 * ai-acp-preset.h - Known agents that speak the Agent Client Protocol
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

#include "core/ai-config.h"
#include "providers/ai-acp-client.h"

G_BEGIN_DECLS

/**
 * AI_ACP_REGISTRY_URL:
 *
 * The public ACP registry (agentclientprotocol.com/get-started/registry).
 * Nothing here fetches it unasked; see ai_acp_registry_fetch_async().
 *
 * Since: 0.33.0
 */
#define AI_ACP_REGISTRY_URL \
	"https://cdn.agentclientprotocol.com/registry/v1/latest/registry.json"

/**
 * AiAcpPresetSource:
 * @AI_ACP_PRESET_SOURCE_BUILTIN: shipped with ai-glib
 * @AI_ACP_PRESET_SOURCE_PROGRAM: made by the caller
 * @AI_ACP_PRESET_SOURCE_BINARY: a registry entry distributed as an archive
 * @AI_ACP_PRESET_SOURCE_NPX: a registry entry that is an npm package
 * @AI_ACP_PRESET_SOURCE_UVX: a registry entry that is a Python package
 *
 * Where an #AiAcpPreset came from, and so how its program is installed.
 *
 * Since: 0.33.0
 */
typedef enum
{
	AI_ACP_PRESET_SOURCE_BUILTIN = 0,
	AI_ACP_PRESET_SOURCE_PROGRAM,
	AI_ACP_PRESET_SOURCE_BINARY,
	AI_ACP_PRESET_SOURCE_NPX,
	AI_ACP_PRESET_SOURCE_UVX
} AiAcpPresetSource;

GType ai_acp_preset_source_get_type(void);
#define AI_TYPE_ACP_PRESET_SOURCE (ai_acp_preset_source_get_type())

#define AI_TYPE_ACP_PRESET (ai_acp_preset_get_type())

typedef struct _AiAcpPreset AiAcpPreset;

GType
ai_acp_preset_get_type(void) G_GNUC_CONST;

AiAcpPreset *
ai_acp_preset_new(
	const gchar         *id,
	const gchar         *name,
	const gchar * const *argv,
	GError             **error
);

AiAcpPreset *
ai_acp_preset_ref(AiAcpPreset *self);

void
ai_acp_preset_unref(AiAcpPreset *self);

const gchar *
ai_acp_preset_get_id(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_name(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_description(const AiAcpPreset *self);

const gchar * const *
ai_acp_preset_get_argv(const AiAcpPreset *self);

const gchar * const *
ai_acp_preset_get_environment(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_auth_hint(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_auth_command(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_docs_url(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_install_hint(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_quirks(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_version(const AiAcpPreset *self);

const gchar *
ai_acp_preset_get_license(const AiAcpPreset *self);

AiAcpPresetSource
ai_acp_preset_get_source(const AiAcpPreset *self);

gboolean
ai_acp_preset_takes_model(const AiAcpPreset *self);

gboolean
ai_acp_preset_takes_effort(const AiAcpPreset *self);

gchar **
ai_acp_preset_dup_argv(
	const AiAcpPreset *self,
	const gchar       *model,
	const gchar       *effort
);

AiAcpClient *
ai_acp_preset_create_client(
	AiAcpPreset *self,
	AiConfig    *config,
	const gchar *model,
	const gchar *effort
);

GList *
ai_acp_presets_list(void);

AiAcpPreset *
ai_acp_presets_lookup(const gchar *name);

gboolean
ai_acp_presets_register(
	AiAcpPreset  *preset,
	GError      **error
);

gboolean
ai_acp_presets_unregister(const gchar *id);

gboolean
ai_acp_presets_load_kept(GError **error);

gboolean
ai_acp_presets_keep(
	AiAcpPreset  *preset,
	GError      **error
);

gboolean
ai_acp_presets_forget(
	const gchar  *id,
	GError      **error
);

GList *
ai_acp_registry_parse(
	const gchar  *json,
	gssize        length,
	GError      **error
);

void
ai_acp_registry_load_async(
	GFile               *file,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GList *
ai_acp_registry_load_finish(
	GAsyncResult  *result,
	GError       **error
);

void
ai_acp_registry_fetch_async(
	const gchar         *url,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GList *
ai_acp_registry_fetch_finish(
	GAsyncResult  *result,
	GError       **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiAcpPreset, ai_acp_preset_unref)

G_END_DECLS
