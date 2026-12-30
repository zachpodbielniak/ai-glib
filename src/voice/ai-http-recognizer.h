/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif
#include "voice/ai-speech-recognizer.h"
G_BEGIN_DECLS
#define AI_TYPE_HTTP_RECOGNIZER (ai_http_recognizer_get_type())
G_DECLARE_FINAL_TYPE(AiHttpRecognizer, ai_http_recognizer, AI, HTTP_RECOGNIZER, GObject)

AiHttpRecognizer *
ai_http_recognizer_new(const gchar *url);
G_END_DECLS
