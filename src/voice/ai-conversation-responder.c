/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice/ai-conversation-responder.h"
#include "voice/ai-voice-worker-private.h"

/**
 * SECTION:ai-conversation-responder
 * @title: AiConversationResponder
 * @short_description: Answers a voice session from an #AiConversation
 *
 * The responder #AiVoiceSession makes for itself when it is given a
 * conversation.  The conversation runs on a thread of its own, so a
 * synchronous tool never holds up the caller's audio, and its history keeps
 * what the caller heard rather than what the model wrote.  Every
 * interruption cancels the turn.
 */
struct _AiConversationResponder {
	GObject parent_instance;
	AiConversation *conversation;
	AiVoiceWorker *worker;
	GCancellable *cancel; /* the latest turn's */
	guint64 turn;
	guint trim_after;
};
enum { PROP_0, PROP_CONVERSATION, PROP_TRIM_AFTER };
static void
responder_iface(AiVoiceResponderInterface *iface);
G_DEFINE_TYPE_WITH_CODE(AiConversationResponder, ai_conversation_responder, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_VOICE_RESPONDER, responder_iface))

static void
worker_mail(GObject *object, AiVoiceMailKind kind, guint64 generation, AiEvent *event,
			const gchar *text, const GError *error)
{
	AiVoiceResponder *self = AI_VOICE_RESPONDER(object);
	if (AI_CONVERSATION_RESPONDER(object)->worker == NULL)
		return;
	switch (kind) {
	case AI_VOICE_MAIL_EVENT:
		if (event != NULL)
			ai_voice_responder_emit_event(self, generation, event);
		break;
	case AI_VOICE_MAIL_DONE:
		ai_voice_responder_emit_finished(self, generation, text, error);
		break;
	case AI_VOICE_MAIL_AGENT:
		ai_voice_responder_emit_notice(self, text);
		break;
	}
}
static void
submit(AiVoiceResponder *responder, guint64 turn, const gchar *text)
{
	AiConversationResponder *self = AI_CONVERSATION_RESPONDER(responder);
	if (self->worker == NULL)
		return;
	g_clear_object(&self->cancel);
	self->cancel = g_cancellable_new();
	self->turn = turn;
	ai_voice_worker_send(self->worker, text, self->cancel, turn);
}
static void
spoken(AiVoiceResponder *responder, guint64 turn, const gchar *text)
{
	AiConversationResponder *self = AI_CONVERSATION_RESPONDER(responder);
	if (self->worker != NULL)
		ai_voice_worker_spoken(self->worker, text, turn);
}
static void
interrupt(AiVoiceResponder *responder, guint64 turn, AiVoiceInterruptReason reason)
{
	AiConversationResponder *self = AI_CONVERSATION_RESPONDER(responder);
	if (self->cancel != NULL && turn == self->turn)
		g_cancellable_cancel(self->cancel);
}
static void
stop(AiVoiceResponder *responder)
{
	AiConversationResponder *self = AI_CONVERSATION_RESPONDER(responder);
	if (self->cancel != NULL)
		g_cancellable_cancel(self->cancel);
	/* The thread outlives this: it waits for what the turn abandoned. */
	g_clear_pointer(&self->worker, ai_voice_worker_stop);
}
static void
responder_iface(AiVoiceResponderInterface *iface)
{
	iface->submit = submit;
	iface->spoken = spoken;
	iface->interrupt = interrupt;
	iface->stop = stop;
}
static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiConversationResponder *self = AI_CONVERSATION_RESPONDER(object);
	if (id == PROP_CONVERSATION)
		g_value_set_object(value, self->conversation);
	else if (id == PROP_TRIM_AFTER)
		g_value_set_uint(value, self->trim_after);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}
static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiConversationResponder *self = AI_CONVERSATION_RESPONDER(object);
	if (id == PROP_CONVERSATION)
		self->conversation = g_value_dup_object(value);
	else if (id == PROP_TRIM_AFTER) {
		self->trim_after = g_value_get_uint(value);
		if (self->worker != NULL)
			ai_voice_worker_set_trim_after(self->worker, self->trim_after);
	} else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}
static void
constructed(GObject *object)
{
	AiConversationResponder *self = AI_CONVERSATION_RESPONDER(object);
	g_autoptr(GMainContext) context = g_main_context_ref_thread_default();
	G_OBJECT_CLASS(ai_conversation_responder_parent_class)->constructed(object);
	g_return_if_fail(self->conversation != NULL);
	self->worker = ai_voice_worker_new(self->conversation, object, context, worker_mail);
	ai_voice_worker_set_trim_after(self->worker, self->trim_after);
}
static void
dispose(GObject *object)
{
	AiConversationResponder *self = AI_CONVERSATION_RESPONDER(object);
	stop(AI_VOICE_RESPONDER(self));
	g_clear_object(&self->cancel);
	g_clear_object(&self->conversation);
	G_OBJECT_CLASS(ai_conversation_responder_parent_class)->dispose(object);
}
static void
ai_conversation_responder_class_init(AiConversationResponderClass *klass)
{
	GObjectClass *oc = G_OBJECT_CLASS(klass);
	oc->constructed = constructed;
	oc->dispose = dispose;
	oc->get_property = get_property;
	oc->set_property = set_property;
	/**
	 * AiConversationResponder:conversation:
	 *
	 * The conversation, exclusively lent until ai_voice_responder_stop().
	 */
	g_object_class_install_property(
		oc, PROP_CONVERSATION,
		g_param_spec_object("conversation", "Conversation",
							"Exclusively lent conversation", AI_TYPE_CONVERSATION,
							G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
								G_PARAM_STATIC_STRINGS));
	/**
	 * AiConversationResponder:trim-tool-results-after:
	 *
	 * Tool output older than this many turns is replaced by a short note; 0
	 * keeps everything.
	 */
	g_object_class_install_property(
		oc, PROP_TRIM_AFTER,
		g_param_spec_uint("trim-tool-results-after", "Trim tool results after",
						  "Keep tool output in full for this many recent turns; 0 keeps "
						  "everything",
						  0, 1000, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
}
static void
ai_conversation_responder_init(AiConversationResponder *self)
{
}
/**
 * ai_conversation_responder_new:
 * @conversation: conversation exclusively lent to the responder until
 *   ai_voice_responder_stop()
 *
 * Signals are emitted on the constructing thread-default context.
 *
 * Returns: (transfer full): a responder
 */
AiConversationResponder *
ai_conversation_responder_new(AiConversation *conversation)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(conversation), NULL);
	return g_object_new(AI_TYPE_CONVERSATION_RESPONDER, "conversation", conversation, NULL);
}
