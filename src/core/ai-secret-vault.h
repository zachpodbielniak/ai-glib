/*
 * ai-secret-vault.h - A secret in a file instead of in the conversation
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

G_BEGIN_DECLS

/**
 * AI_SECRET_VAULT_DEFAULT_TTL:
 *
 * How long a secret is kept when nothing else is said, in seconds.
 */
#define AI_SECRET_VAULT_DEFAULT_TTL (900)

#define AI_TYPE_SECRET_VAULT (ai_secret_vault_get_type())

G_DECLARE_FINAL_TYPE(AiSecretVault, ai_secret_vault, AI, SECRET_VAULT, GObject)

AiSecretVault *
ai_secret_vault_new(const gchar *directory);

const gchar *
ai_secret_vault_get_directory(AiSecretVault *self);

gchar *
ai_secret_vault_store(
	AiSecretVault  *self,
	const gchar    *value,
	const gchar    *label,
	guint           ttl_seconds,
	GError        **error
);

gchar *
ai_secret_vault_protect(
	AiSecretVault  *self,
	const gchar    *text,
	guint           ttl_seconds,
	GError        **error
);

void
ai_secret_vault_protect_async(
	AiSecretVault       *self,
	const gchar         *text,
	guint                ttl_seconds,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
ai_secret_vault_protect_finish(
	AiSecretVault  *self,
	GAsyncResult   *result,
	GError        **error
);

gboolean
ai_secret_vault_forget(
	AiSecretVault  *self,
	const gchar    *path,
	GError        **error
);

guint
ai_secret_vault_sweep(AiSecretVault *self);

guint
ai_secret_vault_clear(AiSecretVault *self);

G_END_DECLS
