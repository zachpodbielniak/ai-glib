/*
 * ai-secret-scan.h - Is there a credential in this text?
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

G_BEGIN_DECLS

/**
 * AiSecretKind:
 * @AI_SECRET_TOKEN: a token whose issuer shows in how it begins
 * @AI_SECRET_PRIVATE_KEY: a PEM private key, from its first line to its last
 * @AI_SECRET_ASSIGNMENT: the value of something called a key, a token, a
 *   password or a secret
 * @AI_SECRET_URL_PASSWORD: the password in `scheme://user:password@host`
 * @AI_SECRET_AUTHORIZATION: what follows `Bearer` or `Basic`
 *
 * How a secret was recognised.
 */
typedef enum
{
	AI_SECRET_TOKEN = 0,
	AI_SECRET_PRIVATE_KEY,
	AI_SECRET_ASSIGNMENT,
	AI_SECRET_URL_PASSWORD,
	AI_SECRET_AUTHORIZATION
} AiSecretKind;

#define AI_TYPE_SECRET_MATCH (ai_secret_match_get_type())

/**
 * AiSecretMatch:
 *
 * Where a secret is in a text. It has no copy of the secret.
 */
typedef struct _AiSecretMatch AiSecretMatch;

GType
ai_secret_match_get_type(void) G_GNUC_CONST;

AiSecretMatch *
ai_secret_match_copy(const AiSecretMatch *self);

void
ai_secret_match_free(AiSecretMatch *self);

AiSecretKind
ai_secret_match_get_kind(const AiSecretMatch *self);

const gchar *
ai_secret_match_get_name(const AiSecretMatch *self);

void
ai_secret_match_get_range(
	const AiSecretMatch *self,
	guint               *out_start,
	guint               *out_len
);

GList *
ai_secret_scan(const gchar *text);

gchar *
ai_secret_redact(const gchar *text);

void
ai_secret_wipe(gchar *value);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiSecretMatch, ai_secret_match_free)

G_END_DECLS
