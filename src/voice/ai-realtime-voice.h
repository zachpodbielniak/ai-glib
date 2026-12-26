/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif
#include "model/ai-tool.h"
#include "model/ai-usage.h"
#include "voice/ai-audio-transport.h"
#include "voice/ai-speech-service.h"
#include "voice/ai-voice-session.h"
G_BEGIN_DECLS
/**
 * AI_OPENAI_REALTIME_URL:
 *
 * Where OpenAI's realtime voices are.
 */
#define AI_OPENAI_REALTIME_URL "wss://api.openai.com/v1/realtime"
/**
 * AI_XAI_REALTIME_URL:
 *
 * Where xAI's realtime voices are.
 */
#define AI_XAI_REALTIME_URL "wss://api.grok.com/v1/realtime"
#define AI_TYPE_REALTIME_VOICE (ai_realtime_voice_get_type())
G_DECLARE_FINAL_TYPE(AiRealtimeVoice, ai_realtime_voice, AI, REALTIME_VOICE, GObject)

AiRealtimeVoice *
ai_realtime_voice_new(AiAudioTransport *transport, AiSpeechProtocol protocol);

void
ai_realtime_voice_add_tool(AiRealtimeVoice *self, AiTool *tool);

gboolean
ai_realtime_voice_start(AiRealtimeVoice *self, GError **error);

void
ai_realtime_voice_stop(AiRealtimeVoice *self);

void
ai_realtime_voice_add_text(AiRealtimeVoice *self, const gchar *role, const gchar *text);

gboolean
ai_realtime_voice_add_image(AiRealtimeVoice *self, const gchar *mime_type, GBytes *image,
							GError **error);

void
ai_realtime_voice_respond(AiRealtimeVoice *self, const gchar *instructions);

gboolean
ai_realtime_voice_answer_tool(AiRealtimeVoice *self, const gchar *call_id,
							  const gchar *output);

void
ai_realtime_voice_interrupt(AiRealtimeVoice *self);

gboolean
ai_realtime_voice_is_connected(AiRealtimeVoice *self);

AiVoiceState
ai_realtime_voice_get_state(AiRealtimeVoice *self);
G_END_DECLS
