/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif
#include <glib-object.h>
G_BEGIN_DECLS
/**
 * AiSpeechProtocol:
 * @AI_SPEECH_PROTOCOL_NATIVE: this library's own wire format
 * @AI_SPEECH_PROTOCOL_OPENAI: OpenAI's speech endpoints, which whisper.cpp,
 *   Kokoro and most self-hosted servers also speak
 * @AI_SPEECH_PROTOCOL_XAI: xAI's speech endpoints
 *
 * How a speech service is spoken to.
 */
typedef enum {
	AI_SPEECH_PROTOCOL_NATIVE,
	AI_SPEECH_PROTOCOL_OPENAI,
	AI_SPEECH_PROTOCOL_XAI
} AiSpeechProtocol;
#define AI_TYPE_SPEECH_PROTOCOL (ai_speech_protocol_get_type())
GType
ai_speech_protocol_get_type(void) G_GNUC_CONST;
/**
 * AI_XAI_STT_URL:
 *
 * xAI's streaming transcription, for #AiWebsocketRecognizer.
 */
#define AI_XAI_STT_URL "wss://api.grok.com/v1/stt"
/**
 * AI_XAI_TTS_URL:
 *
 * xAI's speech synthesis, for #AiHttpSynthesizer.
 */
#define AI_XAI_TTS_URL "https://api.grok.com/v1/tts"
G_END_DECLS
