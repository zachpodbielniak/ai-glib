/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-voice-responder.h"

/**
 * SECTION:ai-voice-responder
 * @title: AiVoiceResponder
 * @short_description: What answers the caller of a voice session
 *
 * #AiVoiceSession listens, transcribes and speaks.  What it says comes from
 * a responder: #AiConversationResponder runs an #AiConversation, and an
 * application supplies its own to put a call through to an agent that lives
 * somewhere else.
 *
 * Every method is called on the context the session was made on, and every
 * signal must be emitted there.  None of them may block: the same context
 * carries the caller's audio.
 *
 * A turn is a number the session chose.  Everything emitted names the turn
 * it belongs to, so words from a turn the caller has talked over are
 * recognised as old and never spoken.  Each submitted turn finishes exactly
 * once, interrupted ones included: the session submits nothing more until it
 * does.
 */

/**
 * ai_voice_interrupt_reason_get_type:
 *
 * Returns: the registered interrupt reason enumeration type
 */
GType
ai_voice_interrupt_reason_get_type(void)
{
	static gsize type_id;
	if (g_once_init_enter(&type_id)) {
		static const GEnumValue values[] = {
			{AI_VOICE_INTERRUPT_BARGE_IN, "AI_VOICE_INTERRUPT_BARGE_IN", "barge-in"},
			{AI_VOICE_INTERRUPT_COMMAND, "AI_VOICE_INTERRUPT_COMMAND", "command"},
			{AI_VOICE_INTERRUPT_DEADLINE, "AI_VOICE_INTERRUPT_DEADLINE", "deadline"},
			{AI_VOICE_INTERRUPT_RUNAWAY, "AI_VOICE_INTERRUPT_RUNAWAY", "runaway"},
			{AI_VOICE_INTERRUPT_ERROR, "AI_VOICE_INTERRUPT_ERROR", "error"},
			{AI_VOICE_INTERRUPT_SHUTDOWN, "AI_VOICE_INTERRUPT_SHUTDOWN", "shutdown"},
			{0, NULL, NULL}};
		GType registered = g_enum_register_static("AiVoiceInterruptReason", values);
		g_once_init_leave(&type_id, registered);
	}
	return type_id;
}

static void
ai_voice_responder_default_init(AiVoiceResponderInterface *iface)
{
	/**
	 * AiVoiceResponder::event:
	 * @self: the emitter
	 * @turn: the turn it belongs to
	 * @event: reply text, or a tool starting or finishing
	 *
	 * Reply text is spoken a sentence at a time as it arrives.  A tool that
	 * runs in silence earns the caller a "let me check".
	 */
	g_signal_new("event", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
				 NULL, G_TYPE_NONE, 2, G_TYPE_UINT64, AI_TYPE_EVENT);
	/**
	 * AiVoiceResponder::finished:
	 * @self: the emitter
	 * @turn: the turn that is over
	 * @text: (nullable): the reply, when none of it was sent as events
	 * @error: (nullable): why it failed
	 */
	g_signal_new("finished", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST, 0, NULL,
				 NULL, NULL, G_TYPE_NONE, 3, G_TYPE_UINT64, G_TYPE_STRING, G_TYPE_ERROR);
	/**
	 * AiVoiceResponder::notice:
	 * @self: the emitter
	 * @text: words for the responder itself, not for the caller
	 *
	 * Something happened that is worth a turn nobody asked for.  @text comes
	 * back through ai_voice_responder_submit() once the caller and the
	 * current turn are done.  The same text is only taken once a session.
	 */
	g_signal_new("notice", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
				 NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

G_DEFINE_INTERFACE(AiVoiceResponder, ai_voice_responder, G_TYPE_OBJECT)

/**
 * ai_voice_responder_submit:
 * @self: a responder
 * @turn: the number everything about this turn is reported under
 * @text: what the caller said, as "[Name]: words"
 *
 * Starts answering.  The responder reports with ai_voice_responder_emit_text()
 * and must end with ai_voice_responder_emit_finished().
 */
void
ai_voice_responder_submit(AiVoiceResponder *self, guint64 turn, const gchar *text)
{
	AiVoiceResponderInterface *iface;
	g_return_if_fail(AI_IS_VOICE_RESPONDER(self));
	g_return_if_fail(text != NULL);
	iface = AI_VOICE_RESPONDER_GET_IFACE(self);
	if (iface->submit == NULL) {
		g_autoptr(GError) error = g_error_new_literal(
			G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Operation is not implemented");
		ai_voice_responder_emit_finished(self, turn, NULL, error);
		return;
	}
	iface->submit(self, turn, text);
}

/**
 * ai_voice_responder_join:
 * @self: a responder
 * @running: a turn the caller talked over that has not finished
 * @turn: the number to report under from here on
 * @text: what the caller said, as "[Name]: words"
 *
 * Offers the caller's words to a turn that kept going when they talked over
 * it.  Accepting renumbers the turn: everything emitted after this returns
 * names @turn, and @running never finishes.  Refusing leaves @running as it
 * was, and the words become a turn of their own once it finishes.
 *
 * Returns: whether the running turn took @text
 */
gboolean
ai_voice_responder_join(AiVoiceResponder *self, guint64 running, guint64 turn,
						const gchar *text)
{
	AiVoiceResponderInterface *iface;
	g_return_val_if_fail(AI_IS_VOICE_RESPONDER(self), FALSE);
	g_return_val_if_fail(text != NULL, FALSE);
	iface = AI_VOICE_RESPONDER_GET_IFACE(self);
	return iface->join != NULL && iface->join(self, running, turn, text);
}

/**
 * ai_voice_responder_spoken:
 * @self: a responder
 * @turn: the turn being spoken
 * @text: all of the reply that has played out in full
 *
 * Called after each sentence.  With ai_voice_responder_interrupt() this is
 * how a responder knows where it was cut off: a sentence that was cut short
 * is not in @text.
 */
void
ai_voice_responder_spoken(AiVoiceResponder *self, guint64 turn, const gchar *text)
{
	AiVoiceResponderInterface *iface;
	g_return_if_fail(AI_IS_VOICE_RESPONDER(self));
	iface = AI_VOICE_RESPONDER_GET_IFACE(self);
	if (iface->spoken != NULL)
		iface->spoken(self, turn, text);
}

/**
 * ai_voice_responder_interrupt:
 * @self: a responder
 * @turn: the turn whose reply stopped
 * @reason: why
 *
 * Nothing more of @turn will be spoken.  A responder may keep working after
 * %AI_VOICE_INTERRUPT_BARGE_IN, and should give up on every other reason.
 * Either way a turn that has not finished must still finish.  A turn can be
 * interrupted twice -- talked over, then "stop" -- and after it finished,
 * while the last of it was being spoken.
 */
void
ai_voice_responder_interrupt(AiVoiceResponder *self, guint64 turn,
							 AiVoiceInterruptReason reason)
{
	AiVoiceResponderInterface *iface;
	g_return_if_fail(AI_IS_VOICE_RESPONDER(self));
	iface = AI_VOICE_RESPONDER_GET_IFACE(self);
	if (iface->interrupt != NULL)
		iface->interrupt(self, turn, reason);
}

/**
 * ai_voice_responder_stop:
 * @self: a responder
 *
 * The session is over.  Nothing emitted after this is heard.
 */
void
ai_voice_responder_stop(AiVoiceResponder *self)
{
	AiVoiceResponderInterface *iface;
	g_return_if_fail(AI_IS_VOICE_RESPONDER(self));
	iface = AI_VOICE_RESPONDER_GET_IFACE(self);
	if (iface->stop != NULL)
		iface->stop(self);
}

/**
 * ai_voice_responder_emit_event:
 * @self: a responder
 * @turn: the turn it belongs to
 * @event: what happened
 *
 * For implementations: emits #AiVoiceResponder::event.
 */
void
ai_voice_responder_emit_event(AiVoiceResponder *self, guint64 turn, AiEvent *event)
{
	g_return_if_fail(AI_IS_VOICE_RESPONDER(self));
	g_return_if_fail(event != NULL);
	g_signal_emit_by_name(self, "event", turn, event);
}

/**
 * ai_voice_responder_emit_text:
 * @self: a responder
 * @turn: the turn it belongs to
 * @text: the next piece of the reply, cut anywhere
 *
 * For implementations: emits #AiVoiceResponder::event with a text delta.
 */
void
ai_voice_responder_emit_text(AiVoiceResponder *self, guint64 turn, const gchar *text)
{
	g_autoptr(AiEvent) event = NULL;
	g_return_if_fail(AI_IS_VOICE_RESPONDER(self));
	g_return_if_fail(text != NULL);
	event = ai_event_new_text_delta(text);
	g_signal_emit_by_name(self, "event", turn, event);
}

/**
 * ai_voice_responder_emit_finished:
 * @self: a responder
 * @turn: the turn that is over
 * @text: (nullable): the whole reply, when none of it was emitted as events
 * @error: (nullable): why it failed
 *
 * For implementations: emits #AiVoiceResponder::finished.
 */
void
ai_voice_responder_emit_finished(AiVoiceResponder *self, guint64 turn, const gchar *text,
								 const GError *error)
{
	g_return_if_fail(AI_IS_VOICE_RESPONDER(self));
	g_signal_emit_by_name(self, "finished", turn, text, error);
}

/**
 * ai_voice_responder_emit_notice:
 * @self: a responder
 * @text: words for the responder itself, not for the caller
 *
 * For implementations: emits #AiVoiceResponder::notice.
 */
void
ai_voice_responder_emit_notice(AiVoiceResponder *self, const gchar *text)
{
	g_return_if_fail(AI_IS_VOICE_RESPONDER(self));
	g_return_if_fail(text != NULL);
	g_signal_emit_by_name(self, "notice", text);
}
