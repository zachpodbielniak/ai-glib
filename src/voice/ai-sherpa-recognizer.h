/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif
#include "voice/ai-speech-recognizer.h"
G_BEGIN_DECLS
/**
 * AiSherpaMode:
 * @AI_SHERPA_MODE_AUTO: streaming when the model's directory or file names
 *   say "streaming" or "chunk"
 * @AI_SHERPA_MODE_STREAMING: a streaming model
 * @AI_SHERPA_MODE_WHOLE: a model that takes whole utterances
 *
 * Which kind of model an #AiSherpaRecognizer is given.
 */
typedef enum {
	AI_SHERPA_MODE_AUTO,
	AI_SHERPA_MODE_STREAMING,
	AI_SHERPA_MODE_WHOLE
} AiSherpaMode;
#define AI_TYPE_SHERPA_MODE (ai_sherpa_mode_get_type())
GType
ai_sherpa_mode_get_type(void) G_GNUC_CONST;

#define AI_TYPE_SHERPA_RECOGNIZER (ai_sherpa_recognizer_get_type())
G_DECLARE_FINAL_TYPE(AiSherpaRecognizer, ai_sherpa_recognizer, AI, SHERPA_RECOGNIZER, GObject)

AiSherpaRecognizer *
ai_sherpa_recognizer_new(const gchar *model_dir, GError **error);

gboolean
ai_sherpa_is_available(GError **error);
G_END_DECLS
