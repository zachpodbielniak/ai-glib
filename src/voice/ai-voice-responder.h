/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif
#include <gio/gio.h>
#include "core/ai-event.h"
G_BEGIN_DECLS
/**
 * AiVoiceInterruptReason:
 * @AI_VOICE_INTERRUPT_BARGE_IN: the caller talked over the reply, or while
 *   it was being worked on
 * @AI_VOICE_INTERRUPT_COMMAND: the caller said "stop" or "mute"
 * @AI_VOICE_INTERRUPT_DEADLINE: #AiVoiceSession:turn-deadline-ms ran out
 * @AI_VOICE_INTERRUPT_RUNAWAY: the reply was repeating itself
 * @AI_VOICE_INTERRUPT_ERROR: the reply could not be spoken
 * @AI_VOICE_INTERRUPT_SHUTDOWN: the session is stopping
 *
 * Why a reply stopped being spoken.  Only the caller talking over it says
 * nothing about whether the work itself is still wanted.
 */
typedef enum {
	AI_VOICE_INTERRUPT_BARGE_IN,
	AI_VOICE_INTERRUPT_COMMAND,
	AI_VOICE_INTERRUPT_DEADLINE,
	AI_VOICE_INTERRUPT_RUNAWAY,
	AI_VOICE_INTERRUPT_ERROR,
	AI_VOICE_INTERRUPT_SHUTDOWN
} AiVoiceInterruptReason;
#define AI_TYPE_VOICE_INTERRUPT_REASON (ai_voice_interrupt_reason_get_type())
GType
ai_voice_interrupt_reason_get_type(void) G_GNUC_CONST;
#define AI_TYPE_VOICE_RESPONDER (ai_voice_responder_get_type())
G_DECLARE_INTERFACE(AiVoiceResponder, ai_voice_responder, AI, VOICE_RESPONDER, GObject)
/**
 * AiVoiceResponderInterface:
 * @submit: start answering; required
 * @join: take more of the caller's words into a turn that is still running;
 *   %NULL refuses
 * @spoken: what the caller has heard of a turn so far; optional
 * @interrupt: the reply is no longer being spoken; optional
 * @stop: the session is over; optional
 *
 * What answers a caller.  See ai_voice_responder_submit() and the functions
 * beside it for what each member must do.
 */
struct _AiVoiceResponderInterface {
	GTypeInterface parent_iface;
	void (*submit)(AiVoiceResponder *self, guint64 turn, const gchar *text);
	gboolean (*join)(AiVoiceResponder *self, guint64 running, guint64 turn,
					 const gchar *text);
	void (*spoken)(AiVoiceResponder *self, guint64 turn, const gchar *text);
	void (*interrupt)(AiVoiceResponder *self, guint64 turn,
					  AiVoiceInterruptReason reason);
	void (*stop)(AiVoiceResponder *self);
	gpointer _reserved[8];
};

void
ai_voice_responder_submit(AiVoiceResponder *self, guint64 turn, const gchar *text);

gboolean
ai_voice_responder_join(AiVoiceResponder *self, guint64 running, guint64 turn,
						const gchar *text);

void
ai_voice_responder_spoken(AiVoiceResponder *self, guint64 turn, const gchar *text);

void
ai_voice_responder_interrupt(AiVoiceResponder *self, guint64 turn,
							 AiVoiceInterruptReason reason);

void
ai_voice_responder_stop(AiVoiceResponder *self);

void
ai_voice_responder_emit_event(AiVoiceResponder *self, guint64 turn, AiEvent *event);

void
ai_voice_responder_emit_text(AiVoiceResponder *self, guint64 turn, const gchar *text);

void
ai_voice_responder_emit_finished(AiVoiceResponder *self, guint64 turn, const gchar *text,
								 const GError *error);

void
ai_voice_responder_emit_notice(AiVoiceResponder *self, const gchar *text);
G_END_DECLS
