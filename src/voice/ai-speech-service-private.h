/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#ifndef AI_GLIB_COMPILATION
#error "Private header"
#endif
#include <libsoup/soup.h>
#include "voice/ai-speech-service.h"
G_BEGIN_DECLS
/* A request to a speech service, with KEY (or NULL) as its bearer token.
 * One with a key never follows a redirect.  Errors never quote the key. */
SoupMessage *
ai_speech_message_new(const gchar *method, const gchar *url, const gchar *key,
					  const gchar *what, GError **error);
/* What a refused request's body says went wrong, one short line without KEY
 * in it; NULL when it says nothing readable. */
gchar *
ai_speech_error_detail(const gchar *body, gsize length, const gchar *key);
/* G_IO_ERROR_PERMISSION_DENIED for 401 and 403, FAILED otherwise. */
GError *
ai_speech_http_error(const gchar *what, guint status, const gchar *body, gsize length,
					 const gchar *key);
/* TEXT with every appearance of KEY replaced. */
gchar *
ai_speech_redact(const gchar *text, const gchar *key);
/* The key as given, without the newline a file ends in; NULL when empty. */
gchar *
ai_speech_dup_key(const gchar *key);
G_END_DECLS
