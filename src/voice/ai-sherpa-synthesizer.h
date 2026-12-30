/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif
#include "voice/ai-speech-synthesizer.h"
G_BEGIN_DECLS
#define AI_TYPE_SHERPA_SYNTHESIZER (ai_sherpa_synthesizer_get_type())
G_DECLARE_FINAL_TYPE(AiSherpaSynthesizer, ai_sherpa_synthesizer, AI, SHERPA_SYNTHESIZER,
					 GObject)

AiSherpaSynthesizer *
ai_sherpa_synthesizer_new(const gchar *model_dir, GError **error);
G_END_DECLS
