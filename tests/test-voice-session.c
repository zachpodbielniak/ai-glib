#include "voice-mocks.h"
#include "voice-stalled-provider.h"

/*
 * What the test and the conversation worker thread share.  It is owned by
 * the signal closure, not by the fixture: the worker can still be recording
 * a cancelled turn while the test case is being torn down.
 */
typedef struct {
	GMutex lock;
	GCond cond;
	GMainContext *worker; /* the worker's context, learnt on that thread */
	gboolean synced;
} History;
typedef struct {
	TestTransport *transport;
	TestRecognizer *stt;
	TestSynthesizer *tts;
	TestActivity *vad;
	AiMockProvider *provider;
	AiConversation *conversation;
	AiVoiceSession *session;
	GArray *states;
	GPtrArray *speakers;
	History *history; /* borrowed from the conversation set up() made */
} Fixture;

/* A hang guard for the waits below, not an expectation of speed. */
#define VOICE_WAIT_US (30 * G_USEC_PER_SEC)

/* Runs on the worker thread as it records a finished turn. */
static void
on_prepare(AiConversation *conversation, GPtrArray *batch, gpointer data)
{
	History *h = data;

	g_mutex_lock(&h->lock);
	if (h->worker == NULL)
		h->worker = g_main_context_ref_thread_default();
	g_cond_broadcast(&h->cond);
	g_mutex_unlock(&h->lock);
}
static void
history_free(gpointer data, GClosure *closure)
{
	History *h = data;

	g_clear_pointer(&h->worker, g_main_context_unref);
	g_mutex_clear(&h->lock);
	g_cond_clear(&h->cond);
	g_free(h);
}
static gboolean
on_worker_barrier(gpointer data)
{
	History *h = data;

	g_mutex_lock(&h->lock);
	h->synced = TRUE;
	g_cond_broadcast(&h->cond);
	g_mutex_unlock(&h->lock);
	return G_SOURCE_REMOVE;
}
/*
 * The conversation's history belongs to the worker thread: what was spoken
 * reaches it as a command queued there.  Wait until the worker has recorded
 * the turn, then queue a barrier behind every command already sent.  Sources
 * of one priority run in the order attached, so once the barrier has run the
 * history is final and safe to read here.
 */
static void
sync_history(Fixture *f)
{
	History *h = f->history;
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	g_autoptr(GSource) barrier = g_idle_source_new();

	g_mutex_lock(&h->lock);
	while (h->worker == NULL)
		if (!g_cond_wait_until(&h->cond, &h->lock, limit))
			g_error("the conversation worker did not record the turn in 30 s");
	h->synced = FALSE;
	g_source_set_callback(barrier, on_worker_barrier, h, NULL);
	g_source_attach(barrier, h->worker);
	while (!h->synced)
		if (!g_cond_wait_until(&h->cond, &h->lock, limit))
			g_error("the conversation worker did not drain its queue in 30 s");
	g_mutex_unlock(&h->lock);
}
static void
on_state(AiVoiceSession *s, gint state, gpointer data)
{
	Fixture *f = data;
	g_array_append_val(f->states, state);
}
static void
on_transcript(AiVoiceSession *s, const gchar *speaker, const gchar *text, gboolean final,
			  gpointer data)
{
	if (final)
		g_ptr_array_add(((Fixture *)data)->speakers, g_strdup(speaker));
}
static void
setup(Fixture *f, gconstpointer data)
{
	gint initial = AI_VOICE_LISTENING;
	f->transport = g_object_new(test_transport_get_type(), NULL);
	f->stt = g_object_new(test_recognizer_get_type(), NULL);
	f->tts = g_object_new(test_synthesizer_get_type(), NULL);
	f->vad = g_object_new(test_activity_get_type(), NULL);
	f->provider = ai_mock_provider_new();
	f->conversation = ai_conversation_new(G_OBJECT(f->provider));
	ai_conversation_set_local_tools(f->conversation, TRUE);
	f->states = g_array_new(FALSE, FALSE, sizeof(gint));
	f->speakers = g_ptr_array_new_with_free_func(g_free);
	f->session = g_object_new(AI_TYPE_VOICE_SESSION, "transport", f->transport,
							  "recognizer", f->stt, "synthesizer", f->tts, "activity",
							  f->vad, "conversation", f->conversation, NULL);
	if (data != GINT_TO_POINTER(1))
		g_object_set(f->session, "barge-in-ms", 10, NULL);
	g_array_append_val(f->states, initial);
	g_signal_connect(f->session, "state-changed", G_CALLBACK(on_state), f);
	g_signal_connect(f->session, "transcript", G_CALLBACK(on_transcript), f);
	f->history = g_new0(History, 1);
	g_mutex_init(&f->history->lock);
	g_cond_init(&f->history->cond);
	g_signal_connect_data(f->conversation, "prepare-messages", G_CALLBACK(on_prepare),
						  f->history, history_free, 0);
	g_signal_emit_by_name(f->transport, "participant-joined", "caller", "Caller");
}
static void
drain(void)
{
	while (g_main_context_iteration(NULL, FALSE))
		;
}
static void
teardown(Fixture *f, gconstpointer data)
{
	ai_voice_session_stop(f->session);
	if (f->tts->held != NULL) {
		g_task_return_boolean(f->tts->held, TRUE);
		g_clear_object(&f->tts->held);
	}
	drain();
	g_object_unref(f->session);
	g_object_unref(f->transport);
	g_object_unref(f->stt);
	g_object_unref(f->tts);
	g_object_unref(f->vad);
	g_object_unref(f->conversation);
	g_object_unref(f->provider);
	g_array_unref(f->states);
	g_ptr_array_unref(f->speakers);
	drain();
}
static void
frame(Fixture *f, const gchar *speaker, guint8 activity)
{
	guint8 samples[320] = {0};
	g_autoptr(GBytes) pcm = NULL;
	samples[0] = activity;
	pcm = g_bytes_new(samples, sizeof(samples));
	g_signal_emit_by_name(f->transport, "audio", speaker, pcm);
}
static void
utterance(Fixture *f, const gchar *speaker)
{
	frame(f, speaker, 1);
	frame(f, speaker, 2);
}
static void
wait_replies(Fixture *f, guint n)
{
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	while ((f->tts->texts->len < n ||
			ai_voice_session_get_state(f->session) != AI_VOICE_LISTENING) &&
		   g_get_monotonic_time() < limit) {
		drain();
		g_usleep(1000);
	}
	g_assert_cmpuint(f->tts->texts->len, >=, n);
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_LISTENING);
}
static void
full_turn(Fixture *f, gconstpointer data)
{
	static const gint expected[] = {AI_VOICE_LISTENING, AI_VOICE_TRANSCRIBING,
									AI_VOICE_THINKING, AI_VOICE_SPEAKING,
									AI_VOICE_LISTENING};
	ai_mock_provider_push_text(f->provider, "Hello Caller.");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_assert_cmpuint(f->transport->writes, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Hello Caller.");
	g_assert_cmpmem(f->states->data, f->states->len * sizeof(gint), expected,
					sizeof(expected));
	g_assert_cmpstr(g_ptr_array_index(f->speakers, 0), ==, "Caller");
}
static void
barge_in(Fixture *f, gconstpointer data)
{
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	f->tts->hold_after = 2;
	ai_mock_provider_push_text(f->provider, "First sentence. Unspoken ending.");
	utterance(f, "caller");
	while (f->tts->held == NULL && g_get_monotonic_time() < limit) {
		drain();
		g_usleep(1000);
	}
	g_assert_nonnull(f->tts->held);
	if (data != NULL)
		g_object_set(f->session, "barge-in-confirm", FALSE, NULL);
	frame(f, "caller", 1);
	if (data == NULL) {
		/* Sound alone is not an interruption while speaking: it may be our own
		 * voice coming back through the caller's speaker. Words are. */
		g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
		g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_SPEAKING);
		g_assert_true(g_hash_table_contains(f->stt->active, "caller"));
		g_signal_emit_by_name(f->stt, "transcript", "caller", "wait a moment", FALSE);
	}
	g_assert_true(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpuint(f->transport->flushes, ==, 1);
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_TRANSCRIBING);
	sync_history(f);
	{
		GList *messages = ai_conversation_get_messages(f->conversation);
		g_autofree gchar *text = ai_message_get_text(g_list_last(messages)->data);
		g_assert_cmpstr(text, ==, "First sentence.");
	}
}
/* Hold the reply on its second segment, then let the caller's line carry
 * something while the assistant is still talking. */
static void
speak_and_hold(Fixture *f)
{
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	f->tts->hold_after = 2;
	ai_mock_provider_push_text(f->provider, "First sentence. Unspoken ending.");
	utterance(f, "caller");
	while (f->tts->held == NULL && g_get_monotonic_time() < limit) {
		drain();
		g_usleep(1000);
	}
	g_assert_nonnull(f->tts->held);
	frame(f, "caller", 1);
	g_assert_true(g_hash_table_contains(f->stt->active, "caller"));
}
static void
echo_is_not_a_turn(Fixture *f, gconstpointer data)
{
	guint heard;
	speak_and_hold(f);
	heard = f->speakers->len;
	/* What the caller's microphone picked up was our own first sentence. */
	g_signal_emit_by_name(f->stt, "transcript", "caller", "first sentence", FALSE);
	g_signal_emit_by_name(f->stt, "transcript", "caller", "First sentence.", TRUE);
	drain();
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_SPEAKING);
	g_assert_cmpuint(f->speakers->len, ==, heard);
	g_assert_cmpuint(f->transport->flushes, ==, 0);
}
static void
noise_is_not_a_turn(Fixture *f, gconstpointer data)
{
	speak_and_hold(f);
	g_signal_emit_by_name(f->stt, "transcript", "caller", "", TRUE);
	drain();
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_SPEAKING);
	g_assert_cmpuint(f->transport->flushes, ==, 0);
}
static void
final_words_interrupt(Fixture *f, gconstpointer data)
{
	guint heard;
	speak_and_hold(f);
	heard = f->speakers->len;
	/* No partial arrived; the final alone is enough, and it becomes the turn. */
	ai_mock_provider_push_text(f->provider, "Stopping.");
	g_signal_emit_by_name(f->stt, "transcript", "caller", "Hold on, stop.", TRUE);
	g_assert_true(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpuint(f->transport->flushes, ==, 1);
	g_assert_cmpuint(f->speakers->len, ==, heard + 1);
}
static void
speakers(Fixture *f, gconstpointer data)
{
	g_signal_emit_by_name(f->transport, "participant-joined", "sam", "Sam");
	frame(f, "caller", 1);
	frame(f, "sam", 1);
	g_signal_emit_by_name(f->transport, "participant-left", "sam");
	g_assert_true(g_hash_table_contains(f->stt->active, "caller"));
	g_assert_false(g_hash_table_contains(f->stt->active, "sam"));
	g_assert_cmpuint(f->stt->cancelled, ==, 1);
	ai_mock_provider_push_text(f->provider, "Hello.");
	frame(f, "caller", 2);
	wait_replies(f, 1);
	g_signal_emit_by_name(f->transport, "participant-joined", "sam", "Sam");
	ai_mock_provider_push_text(f->provider, "Welcome.");
	utterance(f, "sam");
	wait_replies(f, 2);
	g_assert_cmpstr(g_ptr_array_index(f->speakers, 0), ==, "Caller");
	g_assert_cmpstr(g_ptr_array_index(f->speakers, 1), ==, "Sam");
}
static void
timeout_turn(Fixture *f, gconstpointer data)
{
	g_object_set(f->session, "turn-deadline-ms", 30, "deadline-message",
				 "Custom deadline fallback", NULL);
	ai_mock_provider_set_delay_ms(f->provider, 5000);
	ai_mock_provider_push_text(f->provider, "Too late.");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Custom deadline fallback");
}
/* After the deadline the call must keep answering, even while the cancelled
 * provider or tool is still unwinding. */
static void
deadline_then_answers(Fixture *f, gconstpointer data)
{
	g_object_set(f->session, "turn-deadline-ms", 30, "deadline-message",
				 "Custom deadline fallback", NULL);
	ai_mock_provider_set_delay_ms(f->provider, 5000);
	ai_mock_provider_push_text(f->provider, "Too late.");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Custom deadline fallback");
	ai_mock_provider_set_delay_ms(f->provider, 0);
	ai_mock_provider_push_text(f->provider, "Still here.");
	utterance(f, "caller");
	wait_replies(f, 2);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 1), ==, "Still here.");
}
static void
deadline_in_tool_then_answers(Fixture *f, gconstpointer data)
{
	g_object_set(f->session, "turn-deadline-ms", 100, "deadline-message",
				 "Custom deadline fallback", NULL);
	/* No reply is scripted after the tool: the cancelled turn sends the
	 * provider nothing more (VENTURE #403).  It used to send one more
	 * request, which took a "Too late." scripted here for it -- and would
	 * take "Still here." from the next turn if this test did not. */
	ai_mock_provider_push_tool_use(f->provider, "bash", "{\"command\":\"sleep 5\"}");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Custom deadline fallback");
	ai_mock_provider_push_text(f->provider, "Still here.");
	utterance(f, "caller");
	wait_replies(f, 2);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 1), ==, "Still here.");
	/* The tool-use request and the second turn's: nothing in between. */
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 2);
}
static void
settle(Fixture *f);
/* A tool that runs until its turn is cancelled, as a search of a whole home
 * directory on a slow disk does. */
static gchar *
slow_tool(AiToolUse *use, GCancellable *cancel, GError **error, gpointer data)
{
	gint64 limit = g_get_monotonic_time() + 10000000;
	while (!g_cancellable_is_cancelled(cancel) && g_get_monotonic_time() < limit)
		g_usleep(1000);
	if (g_cancellable_set_error_if_cancelled(cancel, error))
		return NULL;
	return g_strdup("finished");
}
/* ---- room mode: heard, answered when named, chiming in when relevant ---- */
typedef struct {
	guint count;
	guint score;
	gboolean chimed;
	gchar *reason;
} Relevance;
static void
on_relevance(AiVoiceSession *session, guint score, const gchar *reason, gboolean chimed,
			 gpointer data)
{
	Relevance *r = data;
	r->count++;
	r->score = score;
	r->chimed = chimed;
	g_free(r->reason);
	r->reason = g_strdup(reason);
}
static void
said_by(Fixture *f, const gchar *speaker, const gchar *text)
{
	g_signal_emit_by_name(f->stt, "transcript", speaker, text, TRUE);
	drain();
}
static void
wait_relevance(Relevance *r, guint n)
{
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	while (r->count < n && g_get_monotonic_time() < limit) {
		drain();
		g_usleep(1000);
	}
	g_assert_cmpuint(r->count, >=, n);
}
/* The text of the last user message the conversation's provider was sent. */
static gchar *
last_user_text(Fixture *f)
{
	GList *l;
	for (l = g_list_last(ai_mock_provider_get_last_messages(f->provider)); l != NULL;
		 l = l->prev)
		if (ai_message_get_role(l->data) == AI_ROLE_USER)
			return ai_message_get_text(l->data);
	return NULL;
}
static AiMockProvider *
room(Fixture *f, guint threshold)
{
	AiMockProvider *judge = ai_mock_provider_new();
	g_object_set(f->session, "room-mode", TRUE, "assistant-names", "Ada", NULL);
	if (threshold > 0)
		g_object_set(f->session, "relevance-provider", judge, "chime-in-threshold",
					 threshold, NULL);
	g_signal_emit_by_name(f->transport, "participant-joined", "second", "Sam");
	return judge;
}
/* In a room, talk that does not name the assistant is heard but not answered;
 * when someone does, the reply sees what was said before. */
static void
room_unaddressed_heard(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 0);
	g_autofree gchar *sent = NULL;
	said_by(f, "caller", "We should ship on Friday.");
	said_by(f, "second", "Friday is tight.");
	settle(f);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	g_assert_cmpuint(f->tts->texts->len, ==, 0);
	ai_mock_provider_push_text(f->provider, "Friday works if the tests pass.");
	said_by(f, "caller", "Ada, what do you think?");
	wait_replies(f, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Friday works if the tests pass.");
	sent = last_user_text(f);
	g_assert_nonnull(strstr(sent, "[Caller]: We should ship on Friday."));
	g_assert_nonnull(strstr(sent, "[Sam]: Friday is tight."));
	g_assert_nonnull(strstr(sent, "[Caller]: Ada, what do you think?"));
}
/* Speech recognition hears a short name as a common word ("Kay" as "say").
 * A sound-alike counts only where a name would be -- after a greeting,
 * before a comma at the start, after a comma at the end -- so the ordinary
 * uses of the word are still just talk. */
static void
room_soundalike_addressed(Fixture *f, gconstpointer data)
{
	static const gchar *const addressed_lines[] = {
		"What do you think, say?", "Hi, say.", "Say, could you tell the speakers apart?",
		"Hey say", NULL};
	static const gchar *const talk[] = {"Say that again.", "I say we ship it Friday.",
										"Okay, say it again.", "Hi, I would say no.", NULL};
	g_autoptr(AiMockProvider) judge = room(f, 0);
	guint i, calls;
	g_object_set(f->session, "assistant-soundalikes", "say", NULL);
	for (i = 0; talk[i] != NULL; i++)
		said_by(f, "caller", talk[i]);
	settle(f);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	for (i = 0; addressed_lines[i] != NULL; i++) {
		calls = ai_mock_provider_get_call_count(f->provider);
		ai_mock_provider_push_text(f->provider, "Yes?");
		said_by(f, "caller", addressed_lines[i]);
		wait_replies(f, i + 1);
		g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, calls + 1);
	}
}
/* Scored above the threshold, the assistant speaks up unasked, once, and
 * then waits out the cooldown before it is scored again. */
static void
room_chime_in(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 6);
	g_autofree gchar *sent = NULL;
	Relevance r = {0};
	g_signal_connect(f->session, "relevance", G_CALLBACK(on_relevance), &r);
	ai_mock_provider_push_text(judge, "SCORE: 8\nREASON: the release date question went unanswered");
	ai_mock_provider_push_text(f->provider, "The release is Thursday.");
	said_by(f, "second", "Does anyone know when the release is?");
	wait_relevance(&r, 1);
	wait_replies(f, 1);
	g_assert_cmpuint(r.score, ==, 8);
	g_assert_true(r.chimed);
	g_assert_cmpstr(r.reason, ==, "the release date question went unanswered");
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "The release is Thursday.");
	sent = last_user_text(f);
	g_assert_nonnull(strstr(sent, "[Sam]: Does anyone know when the release is?"));
	g_assert_nonnull(strstr(sent, "the release date question went unanswered"));
	/* Just spoke: the next remark is not even scored. */
	said_by(f, "caller", "Thursday, huh.");
	settle(f);
	g_assert_cmpuint(ai_mock_provider_get_call_count(judge), ==, 1);
	g_assert_cmpuint(r.count, ==, 1);
	g_free(r.reason);
}
/* The judge knows what the assistant just said, so a follow-up to it -- "and
 * times twelve?" -- is not a stranger's remark out of nowhere. */
static void
room_judge_sees_reply(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 6);
	Relevance r = {0};
	GList *l;
	g_autofree gchar *judged = NULL;
	g_object_set(f->session, "chime-in-cooldown-ms", 0, NULL);
	g_signal_connect(f->session, "relevance", G_CALLBACK(on_relevance), &r);
	ai_mock_provider_push_text(judge, "SCORE: 8\nREASON: a sum was asked");
	ai_mock_provider_push_text(f->provider, "That's sixty.");
	said_by(f, "second", "Five times twelve.");
	wait_replies(f, 1);
	ai_mock_provider_push_text(judge, "SCORE: 2\nREASON: fine");
	said_by(f, "second", "Thirty-five times twelve.");
	wait_relevance(&r, 2);
	for (l = ai_mock_provider_get_last_messages(judge); l != NULL; l = l->next)
		if (ai_message_get_role(l->data) == AI_ROLE_USER)
			judged = ai_message_get_text(l->data);
	g_assert_nonnull(judged);
	g_assert_nonnull(strstr(judged, "[Assistant]: That's sixty."));
	g_assert_nonnull(strstr(judged, "Thirty-five times twelve."));
	g_assert_true(strstr(judged, "That's sixty.") < strstr(judged, "Thirty-five"));
	g_free(r.reason);
}
/* Below the threshold nothing is said, but the score is still reported. */
static void
room_chime_below(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 6);
	Relevance r = {0};
	g_signal_connect(f->session, "relevance", G_CALLBACK(on_relevance), &r);
	ai_mock_provider_push_text(judge, "SCORE: 3\nREASON: small talk");
	said_by(f, "caller", "Nice weather today.");
	wait_relevance(&r, 1);
	settle(f);
	g_assert_cmpuint(r.score, ==, 3);
	g_assert_false(r.chimed);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	g_assert_cmpuint(f->tts->texts->len, ==, 0);
	g_free(r.reason);
}
/* Someone speaking again while a score is on its way makes it stale: only
 * the score of the latest talk counts, and an unreadable one is zero. */
static void
room_chime_superseded(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 6);
	Relevance r = {0};
	g_signal_connect(f->session, "relevance", G_CALLBACK(on_relevance), &r);
	ai_mock_provider_set_delay_ms(judge, 100);
	ai_mock_provider_push_text(judge, "SCORE: 9\nREASON: stale");
	ai_mock_provider_push_text(judge, "I think it is quite relevant.");
	said_by(f, "caller", "So the release.");
	said_by(f, "second", "Yeah, the release.");
	wait_relevance(&r, 1);
	settle(f);
	{
		gint64 until = g_get_monotonic_time() + 300000;
		while (g_get_monotonic_time() < until) {
			drain();
			g_usleep(1000);
		}
	}
	g_assert_cmpuint(r.count, ==, 1);
	g_assert_cmpuint(r.score, ==, 0);
	g_assert_false(r.chimed);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	g_free(r.reason);
}
/* ---- naming speakers who share one microphone ---- */
typedef struct {
	const gchar *name; /* NULL: nobody enrolled */
	gint error;		   /* a GIOErrorEnum, or -1 for none */
	guint delay_ms;
} Naming;
typedef struct {
	GObject parent;
	GQueue script; /* of Naming * */
	guint calls;
	gsize last_bytes;
	gchar *promoted; /* "Guest N=Name" of the last promotion asked for */
} TestIdentifier;
typedef GObjectClass TestIdentifierClass;
static void test_identifier_iface_init(AiSpeakerIdentifierInterface *iface);
G_DEFINE_TYPE_WITH_CODE(TestIdentifier, test_identifier, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_SPEAKER_IDENTIFIER,
											  test_identifier_iface_init))
G_DEFINE_AUTOPTR_CLEANUP_FUNC(TestIdentifier, g_object_unref)
static void
test_identifier_finalize(GObject *object)
{
	g_free(((TestIdentifier *)object)->promoted);
	/* Script entries are static; only the queue's links are ours. */
	g_queue_clear(&((TestIdentifier *)object)->script);
	G_OBJECT_CLASS(test_identifier_parent_class)->finalize(object);
}
static void
test_identifier_class_init(TestIdentifierClass *c)
{
	c->finalize = test_identifier_finalize;
}
static void
test_identifier_init(TestIdentifier *self)
{
}
static gboolean
naming_due(gpointer data)
{
	GTask *task = data;
	const Naming *n = g_task_get_task_data(task);
	if (n->error >= 0)
		g_task_return_new_error(task, G_IO_ERROR, n->error, "scripted");
	else
		g_task_return_pointer(task,
							  ai_speaker_match_new(n->name != NULL ? AI_SPEAKER_MATCH_ENROLLED
																   : AI_SPEAKER_MATCH_UNKNOWN,
												   n->name, 0.9),
							  g_object_unref);
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}
static void
identifier_identify(AiSpeakerIdentifier *id, GBytes *pcm, GCancellable *cancel,
					GAsyncReadyCallback cb, gpointer data)
{
	TestIdentifier *self = (TestIdentifier *)id;
	GTask *task = g_task_new(self, cancel, cb, data);
	const Naming *n = g_queue_pop_head(&self->script);
	static const Naming nobody = {NULL, -1, 0};
	self->calls++;
	self->last_bytes = g_bytes_get_size(pcm);
	g_task_set_task_data(task, (gpointer)(n != NULL ? n : &nobody), NULL);
	g_timeout_add(n != NULL ? n->delay_ms : 0, naming_due, task);
}
static AiSpeakerMatch *
identifier_finish(AiSpeakerIdentifier *id, GAsyncResult *result, GError **error)
{
	return g_task_propagate_pointer(G_TASK(result), error);
}
/* Ada is enrolled; any other name may be given to a guest. */
static gboolean
identifier_promote(AiSpeakerIdentifier *id, const gchar *guest, const gchar *name,
				   gboolean merge, GError **error)
{
	TestIdentifier *self = (TestIdentifier *)id;
	g_free(self->promoted);
	self->promoted = g_strdup_printf("%s=%s", guest, name);
	if (g_str_equal(name, "Ada") && !merge) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "%s is already enrolled", name);
		return FALSE;
	}
	return TRUE;
}
static void
test_identifier_iface_init(AiSpeakerIdentifierInterface *iface)
{
	iface->identify_async = identifier_identify;
	iface->identify_finish = identifier_finish;
	iface->promote = identifier_promote;
}
static TestIdentifier *
naming(Fixture *f, const Naming *script, guint n)
{
	TestIdentifier *id = g_object_new(test_identifier_get_type(), NULL);
	guint i;
	for (i = 0; i < n; i++)
		g_queue_push_tail(&id->script, (gpointer)&script[i]);
	g_object_set(f->session, "speaker-identifier", id, NULL);
	return id;
}
/* One microphone, told apart by voice: the model and the transcript see who
 * spoke, from the utterance's own audio. */
static void
speakers_named(Fixture *f, gconstpointer data)
{
	static const Naming script[] = {{"Sam", -1, 0}};
	g_autoptr(TestIdentifier) id = naming(f, script, 1);
	g_autofree gchar *sent = NULL;
	ai_mock_provider_push_text(f->provider, "Hi Sam.");
	utterance(f, "caller");
	wait_replies(f, 1);
	sent = last_user_text(f);
	g_assert_cmpstr(sent, ==, "[Sam]: hello");
	g_assert_cmpuint(id->calls, ==, 1);
	g_assert_cmpuint(id->last_bytes, >, 0);
	g_assert_cmpstr(g_ptr_array_index(f->speakers, f->speakers->len - 1), ==, "Sam");
}
/* Naming takes time and finishes out of order; what was said keeps its order.
 * Too short to tell is whoever that microphone last heard; a stranger has
 * the unknown-speaker name. */
static void
speakers_in_order(Fixture *f, gconstpointer data)
{
	static const Naming script[] = {{"Sam", -1, 80},
									{NULL, G_IO_ERROR_INVALID_DATA, 0},
									{NULL, -1, 0},
									{"Kim", -1, 0}};
	g_autoptr(AiMockProvider) judge = room(f, 0);
	g_autoptr(TestIdentifier) id = naming(f, script, 4);
	g_autofree gchar *sent = NULL;
	const gchar *first, *second, *third;
	g_object_set(f->session, "unknown-speaker-name", "Guest", NULL);
	said_by(f, "caller", "The release slipped.");
	said_by(f, "caller", "Again.");
	said_by(f, "caller", "Who are you people?");
	ai_mock_provider_push_text(f->provider, "Thursday now.");
	said_by(f, "caller", "Ada, when is it?");
	wait_replies(f, 1);
	sent = last_user_text(f);
	first = strstr(sent, "[Sam]: The release slipped.");
	second = strstr(sent, "[Sam]: Again.");
	third = strstr(sent, "[Guest]: Who are you people?");
	g_assert_nonnull(first);
	g_assert_nonnull(second);
	g_assert_nonnull(third);
	g_assert_true(first < second && second < third);
	g_assert_nonnull(strstr(sent, "[Kim]: Ada, when is it?"));
}
static void
said(Fixture *f, const gchar *text);
/* Run the main context for MS milliseconds. */
static void
pass_ms(guint ms)
{
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;
	while (g_get_monotonic_time() < until) {
		drain();
		g_usleep(1000);
	}
}
/*
 * A session stopped while its provider call is still out frees everything
 * once that call answers (VENTURE #837).  The stop cancels the turn and
 * the executor abandons the call; the reply still completes onto the
 * worker's context.  The worker used to let that context go as soon as
 * its loop quit, so the reply's GTask completion attached to a context
 * nobody held and the context, the source and the task -- with the
 * provider it names as its source object -- kept each other alive.  The
 * provider being finalized is what shows the task was freed.
 */
static void
stop_with_reply_out(void)
{
	Fixture f;
	gpointer provider;
	gint64 limit;

	setup(&f, NULL);
	provider = f.provider;
	g_object_add_weak_pointer(G_OBJECT(provider), &provider);
	ai_mock_provider_set_delay_ms(f.provider, 300);
	ai_mock_provider_push_text(f.provider, "Too late.");
	said(&f, "hello");

	/* The worker thread makes the call; wait until it has. */
	limit = g_get_monotonic_time() + VOICE_WAIT_US;
	while (ai_mock_provider_get_call_count(f.provider) +
			   ai_mock_provider_get_stream_call_count(f.provider) == 0 &&
		   g_get_monotonic_time() < limit) {
		drain();
		g_usleep(1000);
	}
	g_assert_cmpuint(ai_mock_provider_get_call_count(f.provider) +
						 ai_mock_provider_get_stream_call_count(f.provider), >, 0);

	/* Stop and free the session with the reply still 300 ms away. */
	teardown(&f, NULL);

	/* The mock answers from this thread's context; the worker drops it. */
	limit = g_get_monotonic_time() + VOICE_WAIT_US;
	while (provider != NULL && g_get_monotonic_time() < limit) {
		drain();
		g_usleep(1000);
	}
	g_assert_null(provider);
}
/* "Stop" while an earlier final is still being named: it stays on the record,
 * as its participant since naming was abandoned, but never becomes a turn. */
static void
speakers_stop_pending(Fixture *f, gconstpointer data)
{
	static const Naming script[] = {{"Sam", -1, 200}};
	g_autoptr(TestIdentifier) id = naming(f, script, 1);
	g_object_set(f->session, "voice-commands", TRUE, NULL);
	ai_mock_provider_push_text(f->provider, "Should never be said.");
	said(f, "What is the weather?");
	said(f, "stop");
	pass_ms(400);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	g_assert_cmpuint(f->tts->texts->len, ==, 0);
	g_assert_cmpuint(f->speakers->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(f->speakers, 0), ==, "Caller");
}
/* "Mute" likewise: a final named after the mute was said to a deaf session. */
static void
speakers_mute_pending(Fixture *f, gconstpointer data)
{
	static const Naming script[] = {{"Sam", -1, 200}};
	g_autoptr(TestIdentifier) id = naming(f, script, 1);
	g_object_set(f->session, "voice-commands", TRUE, "mute-message", "", NULL);
	ai_mock_provider_push_text(f->provider, "Should never be said.");
	said(f, "What is the weather?");
	said(f, "mute");
	pass_ms(400);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
}
/* An identifier that never answers holds a final only until the naming
 * deadline; it then goes on as its participant. */
static void
speakers_naming_timeout(Fixture *f, gconstpointer data)
{
	static const Naming script[] = {{"Sam", -1, 5000}};
	g_autoptr(TestIdentifier) id = naming(f, script, 1);
	g_autofree gchar *sent = NULL;
	g_object_set(f->session, "naming-timeout-ms", 100, NULL);
	ai_mock_provider_push_text(f->provider, "Hello.");
	said(f, "hello");
	wait_replies(f, 1);
	sent = last_user_text(f);
	g_assert_cmpstr(sent, ==, "[Caller]: hello");
}
/* Stopping with namings in flight frees cleanly, and a late name does
 * nothing. */
static void
speakers_stop_session(Fixture *f, gconstpointer data)
{
	static const Naming script[] = {{"Sam", -1, 100}, {"Kim", -1, 150}};
	g_autoptr(TestIdentifier) id = naming(f, script, 2);
	said(f, "one");
	said(f, "two");
	ai_voice_session_stop(f->session);
	pass_ms(300);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	g_assert_cmpuint(f->speakers->len, ==, 0);
}
/* A score that comes back while someone's words are still being named is
 * somebody speaking: no chime over them. */
static void
room_no_chime_while_naming(Fixture *f, gconstpointer data)
{
	static const Naming script[] = {{"Sam", -1, 0}, {"Kim", -1, 400}};
	g_autoptr(AiMockProvider) judge = room(f, 6);
	g_autoptr(TestIdentifier) id = naming(f, script, 2);
	Relevance r = {0};
	g_object_set(f->session, "chime-in-cooldown-ms", 0, NULL);
	ai_mock_provider_set_delay_ms(judge, 100);
	g_signal_connect(f->session, "relevance", G_CALLBACK(on_relevance), &r);
	ai_mock_provider_push_text(judge, "SCORE: 9\nREASON: a question went unanswered");
	ai_mock_provider_push_text(judge, "SCORE: 1\nREASON: chat");
	said_by(f, "second", "Does anyone know when the release is?");
	pass_ms(20);
	said_by(f, "second", "I think it is soon.");
	wait_relevance(&r, 1);
	g_assert_cmpuint(r.score, ==, 9);
	g_assert_false(r.chimed);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	pass_ms(600);
	g_free(r.reason);
}
/* Muted after the judge was asked: its answer is never a chime. */
static void
room_mute_cancels_score(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 6);
	Relevance r = {0};
	ai_mock_provider_set_delay_ms(judge, 150);
	g_signal_connect(f->session, "relevance", G_CALLBACK(on_relevance), &r);
	ai_mock_provider_push_text(judge, "SCORE: 9\nREASON: unanswered");
	said_by(f, "second", "Does anyone know when the release is?");
	g_object_set(f->session, "muted", TRUE, NULL);
	pass_ms(400);
	g_assert_cmpuint(r.count, ==, 0);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	g_free(r.reason);
}
/* ---- room mode, extended ---- */

/* A busy room: talk that arrives while a score is on its way does not
 * cancel it -- in steady chatter no score would ever finish -- but has the
 * latest talk scored as soon as it is back. */
static void
room_busy_still_scores(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 6);
	g_autofree gchar *sent = NULL;
	Relevance r = {0};
	ai_mock_provider_set_delay_ms(judge, 100);
	g_signal_connect(f->session, "relevance", G_CALLBACK(on_relevance), &r);
	ai_mock_provider_push_text(judge, "SCORE: 1\nREASON: stale by the time it lands");
	ai_mock_provider_push_text(judge, "SCORE: 9\nREASON: the date question went unanswered");
	ai_mock_provider_push_text(f->provider, "Thursday.");
	said_by(f, "second", "So the release.");
	pass_ms(30);
	said_by(f, "caller", "Yes, the release.");
	pass_ms(30);
	said_by(f, "second", "When is it, does anyone know?");
	wait_relevance(&r, 1);
	wait_replies(f, 1);
	g_assert_cmpuint(r.count, ==, 1);
	g_assert_cmpuint(r.score, ==, 9);
	g_assert_true(r.chimed);
	g_assert_cmpuint(ai_mock_provider_get_call_count(judge), ==, 2);
	sent = last_user_text(f);
	g_assert_nonnull(strstr(sent, "[Sam]: So the release."));
	g_assert_nonnull(strstr(sent, "[Sam]: When is it, does anyone know?"));
	g_free(r.reason);
}
/* An application decides what is said to the assistant: here, only what
 * Sam says. */
typedef struct {
	GObject parent;
} SamOnly;
typedef GObjectClass SamOnlyClass;
static void sam_only_iface_init(AiAddressDetectorInterface *iface);
G_DEFINE_TYPE_WITH_CODE(SamOnly, sam_only, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_ADDRESS_DETECTOR, sam_only_iface_init))
static gboolean
sam_only_addressed(AiAddressDetector *d, const gchar *speaker, const gchar *text)
{
	return g_strcmp0(speaker, "Sam") == 0;
}
static void
sam_only_iface_init(AiAddressDetectorInterface *iface)
{
	iface->is_addressed = sam_only_addressed;
}
static void
sam_only_class_init(SamOnlyClass *c)
{
}
static void
sam_only_init(SamOnly *self)
{
}
static void
room_custom_detector(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 0);
	g_autoptr(GObject) detector = g_object_new(sam_only_get_type(), NULL);
	g_autofree gchar *sent = NULL;
	g_object_set(f->session, "address-detector", detector, NULL);
	said_by(f, "caller", "Ada, are you there?");
	settle(f);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	ai_mock_provider_push_text(f->provider, "Yes.");
	said_by(f, "second", "Anything at all.");
	wait_replies(f, 1);
	sent = last_user_text(f);
	g_assert_cmpstr(sent, ==, "[Caller]: Ada, are you there?\n[Sam]: Anything at all.");
}
/* An application's own judge: always keen. */
typedef struct {
	GObject parent;
	guint asked;
	gchar *last_assistant;
} Keen;
typedef GObjectClass KeenClass;
static void keen_iface_init(AiRelevanceJudgeInterface *iface);
G_DEFINE_TYPE_WITH_CODE(Keen, keen, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_RELEVANCE_JUDGE, keen_iface_init))
G_DEFINE_AUTOPTR_CLEANUP_FUNC(Keen, g_object_unref)
static void
keen_judge(AiRelevanceJudge *judge, const gchar *assistant, const gchar *const *lines,
		   GCancellable *cancel, GAsyncReadyCallback cb, gpointer data)
{
	Keen *self = (Keen *)judge;
	g_autoptr(GTask) task = g_task_new(judge, cancel, cb, data);
	self->asked++;
	g_free(self->last_assistant);
	self->last_assistant = g_strdup(assistant);
	g_task_return_int(task, 9);
}
static gint
keen_finish(AiRelevanceJudge *judge, GAsyncResult *result, gchar **reason, GError **error)
{
	*reason = g_strdup("always keen");
	return (gint)g_task_propagate_int(G_TASK(result), error);
}
static void
keen_iface_init(AiRelevanceJudgeInterface *iface)
{
	iface->judge_async = keen_judge;
	iface->judge_finish = keen_finish;
}
static void
keen_finalize(GObject *object)
{
	g_free(((Keen *)object)->last_assistant);
	G_OBJECT_CLASS(keen_parent_class)->finalize(object);
}
static void
keen_class_init(KeenClass *c)
{
	c->finalize = keen_finalize;
}
static void
keen_init(Keen *self)
{
}
static void
room_custom_judge(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) unused = room(f, 6);
	g_autoptr(Keen) keen = g_object_new(keen_get_type(), NULL);
	g_autoptr(AiRelevanceJudge) back = NULL;
	Relevance r = {0};
	g_object_set(f->session, "relevance-judge", keen, NULL);
	g_object_get(f->session, "relevance-judge", &back, NULL);
	g_assert_true(back == AI_RELEVANCE_JUDGE(keen));
	g_signal_connect(f->session, "relevance", G_CALLBACK(on_relevance), &r);
	ai_mock_provider_push_text(f->provider, "Here to help.");
	said_by(f, "second", "Nice weather.");
	wait_relevance(&r, 1);
	wait_replies(f, 1);
	g_assert_true(r.chimed);
	g_assert_cmpstr(r.reason, ==, "always keen");
	g_assert_cmpstr(keen->last_assistant, ==, "Ada");
	g_free(r.reason);
}
/* With the roster announced, the model is told who is present. */
static void
room_roster_announced(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) judge = room(f, 0);
	g_autoptr(AiVoiceRoom) room_memory = NULL;
	g_autofree gchar *sent = NULL;
	g_object_get(f->session, "room", &room_memory, NULL);
	g_object_set(room_memory, "announce-roster", TRUE, NULL);
	said_by(f, "second", "Morning all.");
	ai_mock_provider_push_text(f->provider, "Morning.");
	said_by(f, "caller", "Ada, morning.");
	wait_replies(f, 1);
	sent = last_user_text(f);
	g_assert_cmpstr(sent, ==, "[Present: Sam, Caller]\n[Sam]: Morning all.\n[Caller]: Ada, morning.");
}

/* ---- naming, reported ---- */

typedef struct {
	GPtrArray *kinds; /* GINT_TO_POINTER(AiSpeakerMatchKind) */
	GPtrArray *names;
} NamedLog;
static void
on_speaker_named(AiVoiceSession *s, const gchar *participant, AiSpeakerMatch *match,
				 gpointer data)
{
	NamedLog *log = data;
	g_ptr_array_add(log->kinds, GINT_TO_POINTER(ai_speaker_match_get_kind(match)));
	g_ptr_array_add(log->names, g_strdup(ai_speaker_match_get_name(match)));
}
/* Every final is reported with how its speaker was decided: named by the
 * identifier, inherited when too short, the participant when naming fails. */
static void
speakers_reported(Fixture *f, gconstpointer data)
{
	static const Naming script[] = {{NULL, G_IO_ERROR_FAILED, 0},
									{"Sam", -1, 0},
									{NULL, G_IO_ERROR_INVALID_DATA, 0},
									{NULL, -1, 0}};
	g_autoptr(AiMockProvider) judge = room(f, 0);
	g_autoptr(TestIdentifier) id = naming(f, script, 4);
	NamedLog log;
	log.kinds = g_ptr_array_new();
	log.names = g_ptr_array_new_with_free_func(g_free);
	g_signal_connect(f->session, "speaker-named", G_CALLBACK(on_speaker_named), &log);
	said(f, "One.");
	said(f, "Two.");
	said(f, "Three.");
	said(f, "Four.");
	pass_ms(100);
	g_assert_cmpuint(log.kinds->len, ==, 4);
	g_assert_cmpint(GPOINTER_TO_INT(log.kinds->pdata[0]), ==, AI_SPEAKER_MATCH_FALLBACK);
	g_assert_cmpstr(log.names->pdata[0], ==, "Caller");
	g_assert_cmpint(GPOINTER_TO_INT(log.kinds->pdata[1]), ==, AI_SPEAKER_MATCH_ENROLLED);
	g_assert_cmpstr(log.names->pdata[1], ==, "Sam");
	g_assert_cmpint(GPOINTER_TO_INT(log.kinds->pdata[2]), ==, AI_SPEAKER_MATCH_INHERITED);
	g_assert_cmpstr(log.names->pdata[2], ==, "Sam");
	g_assert_cmpint(GPOINTER_TO_INT(log.kinds->pdata[3]), ==, AI_SPEAKER_MATCH_UNKNOWN);
	g_assert_cmpstr(log.names->pdata[3], ==, "Caller");
	g_ptr_array_unref(log.kinds);
	g_ptr_array_unref(log.names);
}

/* ---- giving a guest a name by voice ---- */

static void
promotion_setup(Fixture *f, TestIdentifier **id)
{
	static const Naming script[] = {{NULL, -1, 0}};
	*id = naming(f, script, 1);
	g_object_set(f->session, "voice-commands", TRUE, "assistant-names", "Ada", NULL);
}
static void
on_guest_promoted(AiVoiceSession *s, const gchar *guest, const gchar *name, gpointer data)
{
	g_free(*(gchar **)data);
	*(gchar **)data = g_strdup_printf("%s=%s", guest, name);
}
/* "Ada, guest two is Kim" saves the guest's voice as Kim's and says so; it
 * is a command, never a turn. */
static void
promote_by_voice(Fixture *f, gconstpointer data)
{
	g_autoptr(TestIdentifier) id = NULL;
	g_autofree gchar *seen = NULL;
	promotion_setup(f, &id);
	g_signal_connect(f->session, "guest-promoted", G_CALLBACK(on_guest_promoted), &seen);
	said(f, "Ada, guest two is kim.");
	wait_replies(f, 1);
	g_assert_cmpstr(id->promoted, ==, "Guest 2=Kim");
	g_assert_cmpstr(seen, ==, "Guest 2=Kim");
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Okay, I'll remember Kim.");
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	/* Other phrasings. */
	said(f, "Call guest 3 Lee Park.");
	wait_replies(f, 2);
	g_assert_cmpstr(id->promoted, ==, "Guest 3=Lee Park");
	said(f, "Guest number one's name is Jo");
	wait_replies(f, 3);
	g_assert_cmpstr(id->promoted, ==, "Guest 1=Jo");
}
/* A name already enrolled is refused aloud; nobody takes over a voice. A
 * sentence that only mentions a guest is not a command. */
static void
promote_refused(Fixture *f, gconstpointer data)
{
	g_autoptr(TestIdentifier) id = NULL;
	promotion_setup(f, &id);
	said(f, "Ada, guest one is Ada.");
	wait_replies(f, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==,
					"I can't save that voice as Ada: someone by that name is already enrolled.");
	g_clear_pointer(&id->promoted, g_free);
	ai_mock_provider_push_text(f->provider, "Sure.");
	said(f, "Guest two is not here yet, is he?");
	wait_replies(f, 2);
	g_assert_null(id->promoted);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 1);
}
static gboolean
deny(AiVoiceSession *s, const gchar *guest, const gchar *name, gpointer data)
{
	return FALSE;
}
/* The application has the last word. */
static void
promote_vetoed(Fixture *f, gconstpointer data)
{
	g_autoptr(TestIdentifier) id = NULL;
	promotion_setup(f, &id);
	g_signal_connect(f->session, "allow-promotion", G_CALLBACK(deny), NULL);
	said(f, "Ada, guest two is Kim.");
	wait_replies(f, 1);
	g_assert_null(id->promoted);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==,
					"I can't save that voice as Kim: that is not allowed here.");
}

/* ---- subclassing the session ---- */

typedef struct {
	AiVoiceSession parent;
} Strict;
typedef struct {
	AiVoiceSessionClass parent_class;
} StrictClass;
G_DEFINE_TYPE(Strict, strict, AI_TYPE_VOICE_SESSION)
static gboolean
strict_allow_promotion(AiVoiceSession *self, const gchar *guest, const gchar *name)
{
	return FALSE;
}
static void
strict_class_init(StrictClass *klass)
{
	AI_VOICE_SESSION_CLASS(klass)->allow_promotion = strict_allow_promotion;
}
static void
strict_init(Strict *self)
{
}
/* A subclass decides in its class handler, with no signal connected. */
static void
session_subclass(void)
{
	g_autoptr(GObject) transport = g_object_new(test_transport_get_type(), NULL);
	g_autoptr(GObject) stt = g_object_new(test_recognizer_get_type(), NULL);
	g_autoptr(GObject) tts = g_object_new(test_synthesizer_get_type(), NULL);
	g_autoptr(GObject) vad = g_object_new(test_activity_get_type(), NULL);
	g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(provider));
	g_autoptr(TestIdentifier) id = g_object_new(test_identifier_get_type(), NULL);
	g_autoptr(AiVoiceSession) session = NULL;
	gboolean allowed = TRUE;
	session = g_object_new(strict_get_type(), "transport", transport, "recognizer", stt,
						   "synthesizer", tts, "activity", vad, "conversation", conversation,
						   "speaker-identifier", id, NULL);
	g_assert_true(AI_IS_VOICE_SESSION(session));
	g_signal_emit_by_name(session, "allow-promotion", "Guest 1", "Kim", &allowed);
	g_assert_false(allowed);
	ai_voice_session_stop(session);
	drain();
}

/* The deadline gives up on a turn stuck in a tool, and the caller is heard
 * again: the next question is answered, not queued behind the stuck one. */
static void
deadline_in_tool(Fixture *f, gconstpointer data)
{
	g_autoptr(AiTool) tool = ai_tool_new("slow_search", "Search everything");
	ai_tool_executor_register_callback(ai_conversation_get_executor(f->conversation), tool,
									   slow_tool, NULL, NULL);
	g_object_set(f->session, "turn-deadline-ms", 200, "tool-progress-message", "", NULL);
	ai_mock_provider_push_tool_use(f->provider, "slow_search", "{}");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, f->tts->texts->len - 1), ==,
					"Sorry, that is taking too long. Please try again.");
	settle(f);
	/* Listening is not enough: the cancelled turn is still unwinding on the
	 * worker, and sends one more request that would take the next reply. */
	sync_history(f);
	ai_mock_provider_push_text(f->provider, "Here I am.");
	utterance(f, "caller");
	wait_replies(f, f->tts->texts->len + 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, f->tts->texts->len - 1), ==,
					"Here I am.");
}
static void
tools(Fixture *f, gconstpointer data)
{
	ai_mock_provider_push_tool_use(f->provider, "read",
								   "{\"path\":\"/definitely-missing-voice-fixture\"}");
	ai_mock_provider_push_text(f->provider, "The file was unavailable.");
	utterance(f, "caller");
	wait_replies(f, 2);
	g_assert_nonnull(strstr(g_ptr_array_index(f->tts->texts, 0), "error"));
}
/* A tool error is cut at 512 bytes before it is spoken. Cut through a
 * two-byte character, the line must still be spoken rather than rejected by
 * the synthesizer as invalid text, which the session reads as a TTS outage. */
static void
tool_error_multibyte(Fixture *f, gconstpointer data)
{
	GString *input = g_string_new("{\"path\":\"/missing-voice-fixture-");
	guint i;
	if (GPOINTER_TO_UINT(data) != 0)
		g_string_append_c(input, 'x');
	for (i = 0; i < 400; i++)
		g_string_append(input, "\303\251");
	g_string_append(input, "\"}");
	ai_mock_provider_push_tool_use(f->provider, "read", input->str);
	ai_mock_provider_push_text(f->provider, "The file was unavailable.");
	g_string_free(input, TRUE);
	utterance(f, "caller");
	wait_replies(f, 2);
	for (i = 0; i < f->tts->texts->len; i++) {
		const gchar *text = g_ptr_array_index(f->tts->texts, i);
		g_assert_true(g_utf8_validate(text, -1, NULL));
		g_assert_null(strstr(text, "speech service"));
	}
	g_assert_nonnull(strstr(g_ptr_array_index(f->tts->texts, 0), "error"));
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 1), ==, "The file was unavailable.");
}
static gboolean
contains_tool_result(Fixture *f, const gchar *needle)
{
	GList *l;
	for (l = ai_mock_provider_get_last_messages(f->provider); l != NULL; l = l->next) {
		GList *b;
		for (b = ai_message_get_content_blocks(l->data); b != NULL; b = b->next)
			if (AI_IS_TOOL_RESULT(b->data) &&
				strstr(ai_tool_result_get_content(b->data), needle) != NULL)
				return TRUE;
	}
	return FALSE;
}
static void
read_fixture(Fixture *f, gconstpointer data)
{
	g_autofree gchar *directory = g_dir_make_tmp("ai-voice-read-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(directory, "fixture.txt", NULL);
	g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s\"}", path);
	g_assert_true(g_file_set_contents(path, "voice fixture content", -1, NULL));
	ai_mock_provider_push_tool_use(f->provider, "read", input);
	ai_mock_provider_push_text(f->provider, "voice fixture content");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_assert_true(contains_tool_result(f, "voice fixture content"));
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "voice fixture content");
	g_unlink(path);
	g_rmdir(directory);
}
/* Every tool the model ran during a call is reported, with what it was
 * asked and what it answered, whether or not it succeeded. */
typedef struct {
	gchar *name, *arguments, *result;
	gboolean is_error;
	guint count;
} ToolSeen;
static void
on_tool(AiVoiceSession *s, const gchar *name, const gchar *arguments, const gchar *result,
		gboolean is_error, gpointer data)
{
	ToolSeen *seen = data;
	seen->count++;
	g_free(seen->name);
	g_free(seen->arguments);
	g_free(seen->result);
	seen->name = g_strdup(name);
	seen->arguments = g_strdup(arguments);
	seen->result = g_strdup(result);
	seen->is_error = is_error;
}
static void
capture_info(const gchar *domain, GLogLevelFlags level, const gchar *message, gpointer data)
{
	g_ptr_array_add(data, g_strdup(message));
}
static void
tool_reported(Fixture *f, gconstpointer data)
{
	g_autofree gchar *directory = g_dir_make_tmp("ai-voice-tool-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(directory, "fixture.txt", NULL);
	g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s\"}", path);
	ToolSeen seen = {0};
	g_autoptr(GPtrArray) logged = g_ptr_array_new_with_free_func(g_free);
	guint handler, i, started = 0;
	g_assert_true(g_file_set_contents(path, "voice fixture content", -1, NULL));
	g_signal_connect(f->session, "tool", G_CALLBACK(on_tool), &seen);
	/* A tool that never finishes never reaches the transcript; its start is
	 * logged, so the log says which one a stuck turn was in. */
	handler = g_log_set_handler("ai-glib", G_LOG_LEVEL_INFO, capture_info, logged);
	if (data == NULL)
		ai_mock_provider_push_tool_use(f->provider, "read", input);
	else
		ai_mock_provider_push_tool_use(f->provider, "read",
									   "{\"path\":\"/definitely-missing-voice-fixture\"}");
	ai_mock_provider_push_text(f->provider, "Done.");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_log_remove_handler("ai-glib", handler);
	for (i = 0; i < logged->len; i++)
		if (g_str_has_prefix(g_ptr_array_index(logged, i), "Tool started: read"))
			started++;
	g_assert_cmpuint(started, ==, 1);
	g_signal_handlers_disconnect_by_data(f->session, &seen);
	g_assert_cmpuint(seen.count, ==, 1);
	g_assert_cmpstr(seen.name, ==, "read");
	g_assert_nonnull(strstr(seen.arguments, "\"path\""));
	if (data == NULL) {
		g_assert_false(seen.is_error);
		g_assert_nonnull(strstr(seen.result, "voice fixture content"));
	} else {
		g_assert_true(seen.is_error);
		g_assert_cmpstr(seen.result, !=, "");
	}
	g_free(seen.name);
	g_free(seen.arguments);
	g_free(seen.result);
	g_unlink(path);
	g_rmdir(directory);
}
/* A turn that ends with nothing to say must say so. Silence reads to a
 * caller as a dropped call, and they cannot see a log. */
static void
empty_reply_spoken(Fixture *f, gconstpointer data)
{
	g_object_set(f->session, "empty-reply-message", "I came up empty on that one.", NULL);
	g_test_expect_message("ai-glib", G_LOG_LEVEL_INFO,
						  "Provider turn ended with nothing to say*");
	ai_mock_provider_push_text(f->provider, "");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_test_assert_expected_messages();
	g_assert_cmpuint(f->tts->texts->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "I came up empty on that one.");
}
/* A reply that is only unpronounceable symbols is also nothing to say. */
static void
symbols_only_reply_spoken(Fixture *f, gconstpointer data)
{
	gchar *message = NULL;
	g_object_get(f->session, "empty-reply-message", &message, NULL);
	g_assert_nonnull(message);
	g_assert_cmpstr(message, !=, "");
	ai_mock_provider_push_text(f->provider, "\360\237\230\210");
	utterance(f, "caller");
	wait_replies(f, 1);
	g_assert_cmpuint(f->tts->texts->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, message);
	g_free(message);
}
static gchar *
spoken_all(Fixture *f)
{
	GString *all = g_string_new(NULL);
	guint i;
	for (i = 0; i < f->tts->texts->len; i++) {
		g_string_append(all, g_ptr_array_index(f->tts->texts, i));
		g_string_append_c(all, '\n');
	}
	return g_string_free(all, FALSE);
}
/* A model that writes the command instead of calling the tool: read aloud, a
 * shell command is noise. With speak-code off, fenced blocks and multi-word
 * spans are left out of speech and the prose around them is kept; a one-word
 * span is a file or a name and is spoken. */
static void
code_not_spoken(Fixture *f, gconstpointer data)
{
	gboolean skip = GPOINTER_TO_INT(data) == 2;
	g_autofree gchar *all = NULL;
	if (skip)
		g_object_set(f->session, "speak-code", FALSE, NULL);
	ai_mock_provider_push_text(f->provider,
							   "Here it is: `ls -la` right now.\n```bash\nssh host "
							   "'grep -ri garden notes'\n```\nI renamed it to "
							   "`v81-roadmap.org`. All set.");
	utterance(f, "caller");
	wait_replies(f, 2);
	all = spoken_all(f);
	if (skip) {
		g_assert_null(strstr(all, "ssh"));
		g_assert_null(strstr(all, "ls -la"));
		g_assert_null(strstr(all, "bash"));
		g_assert_nonnull(strstr(all, "Here it is"));
		g_assert_nonnull(strstr(all, "right now."));
		/* A one-word span is a name, not a command: say it. */
		g_assert_nonnull(strstr(all, "I renamed it to v81-roadmap.org."));
		g_assert_nonnull(strstr(all, "All set."));
	} else
		g_assert_nonnull(strstr(all, "ssh host"));
}
/* The closing backtick is the last thing streamed: the span still closes, and
 * the name in it is said. */
static void
code_span_ends_reply(Fixture *f, gconstpointer data)
{
	g_autofree gchar *all = NULL;
	g_object_set(f->session, "speak-code", FALSE, NULL);
	ai_mock_provider_push_text(f->provider, "The file is `notes.org`");
	utterance(f, "caller");
	wait_replies(f, 1);
	all = spoken_all(f);
	g_assert_nonnull(strstr(all, "notes.org"));
}
/* A reply that loops is stopped, not read out to the end: after repeat-limit
 * copies of one line, the rest of the reply is dropped and one line says so. */
static void
runaway_reply_stopped(Fixture *f, gconstpointer data)
{
	gboolean guard = GPOINTER_TO_INT(data) == 2;
	g_autofree gchar *all = NULL;
	if (guard)
		g_object_set(f->session, "repeat-limit", 2u, "repeat-message",
					 "I'm going in circles, so I'll stop there.", NULL);
	ai_mock_provider_push_text(f->provider,
							   "Let me look.\nGrep the notes.\nFind the file.\nGrep the "
							   "notes.\nGrep the notes.\nGrep the notes.\nMore after.");
	utterance(f, "caller");
	wait_replies(f, 3);
	all = spoken_all(f);
	if (guard) {
		g_assert_nonnull(strstr(all, "Let me look."));
		g_assert_nonnull(strstr(all, "Find the file."));
		g_assert_nonnull(strstr(all, "I'm going in circles, so I'll stop there."));
		g_assert_null(strstr(all, "More after."));
		/* Two copies spoken, the third is where it stopped. */
		g_assert_nonnull(strstr(all, "Grep the notes.\nFind the file.\nGrep the notes.\nI'm"));
	} else {
		g_assert_nonnull(strstr(all, "More after."));
		g_assert_null(strstr(all, "circles"));
	}
}
static void
on_command(AiVoiceSession *s, const gchar *name, gpointer data)
{
	g_ptr_array_add(data, g_strdup(name));
}
static void
said(Fixture *f, const gchar *text)
{
	g_signal_emit_by_name(f->stt, "transcript", "caller", text, TRUE);
	drain();
}
static void
settle(Fixture *f)
{
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	do {
		drain();
		g_usleep(1000);
	} while (ai_voice_session_get_state(f->session) != AI_VOICE_LISTENING &&
			 g_get_monotonic_time() < limit);
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_LISTENING);
}
/* Voice commands are off unless enabled: "mute" is just something to answer. */
static void
commands_off_by_default(Fixture *f, gconstpointer data)
{
	ai_mock_provider_push_text(f->provider, "Muting what?");
	said(f, "Mute.");
	settle(f);
	g_assert_cmpuint(f->tts->texts->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Muting what?");
}
/* Muted, the caller is not heard: nothing reaches the model, and nothing is
 * reported as said, until they unmute. A name in front is allowed. */
static void
mute_and_unmute(Fixture *f, gconstpointer data)
{
	g_autoptr(GPtrArray) commands = g_ptr_array_new_with_free_func(g_free);
	gboolean muted = FALSE;
	g_object_set(f->session, "voice-commands", TRUE, "assistant-names", "Ada, Aida, Ayda",
				 NULL);
	g_signal_connect(f->session, "command", G_CALLBACK(on_command), commands);
	said(f, "Hey Ayda, stop listening, please.");
	settle(f);
	g_object_get(f->session, "muted", &muted, NULL);
	g_assert_true(muted);
	g_assert_cmpuint(f->tts->texts->len, ==, 1); /* the acknowledgement */
	g_assert_cmpuint(f->speakers->len, ==, 0);
	said(f, "So anyway, the private thing is this.");
	settle(f);
	g_assert_cmpuint(f->tts->texts->len, ==, 1);
	g_assert_cmpuint(f->speakers->len, ==, 0);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	said(f, "Ada, unmute.");
	settle(f);
	g_object_get(f->session, "muted", &muted, NULL);
	g_assert_false(muted);
	g_assert_cmpuint(f->tts->texts->len, ==, 2);
	ai_mock_provider_push_text(f->provider, "Back.");
	said(f, "Are you there?");
	settle(f);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 2), ==, "Back.");
	g_assert_cmpuint(commands->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(commands, 0), ==, "mute");
	g_assert_cmpstr(g_ptr_array_index(commands, 1), ==, "unmute");
}
/* "Stop" silences the reply in progress and starts no new one. */
static void
stop_command(Fixture *f, gconstpointer data)
{
	g_autoptr(GPtrArray) commands = g_ptr_array_new_with_free_func(g_free);
	guint before;
	g_object_set(f->session, "voice-commands", TRUE, NULL);
	g_signal_connect(f->session, "command", G_CALLBACK(on_command), commands);
	speak_and_hold(f);
	before = ai_mock_provider_get_call_count(f->provider);
	said(f, "Stop talking.");
	g_task_return_boolean(f->tts->held, TRUE);
	g_clear_object(&f->tts->held);
	settle(f);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, before);
	g_assert_cmpuint(commands->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(commands, 0), ==, "stop");
	g_assert_cmpuint(f->tts->texts->len, ==, 2); /* nothing after the held line */
}
/* A command is the whole utterance, never a phrase inside one; hang-up is
 * reported for the application to act on. */
static void
command_needs_whole_utterance(Fixture *f, gconstpointer data)
{
	g_autoptr(GPtrArray) commands = g_ptr_array_new_with_free_func(g_free);
	g_object_set(f->session, "voice-commands", TRUE, NULL);
	g_signal_connect(f->session, "command", G_CALLBACK(on_command), commands);
	ai_mock_provider_push_text(f->provider, "Fair enough.");
	said(f, "I want to stop listening to that podcast.");
	settle(f);
	g_assert_cmpuint(commands->len, ==, 0);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Fair enough.");
	said(f, "Hang up.");
	settle(f);
	g_assert_cmpuint(commands->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(commands, 0), ==, "hangup");
	/* A polite lead-in is still the command, as a caller said it on a real call. */
	said(f, "Go ahead and hang up.");
	settle(f);
	said(f, "Can you stop talking, please?");
	settle(f);
	g_assert_cmpuint(commands->len, ==, 3);
	g_assert_cmpstr(g_ptr_array_index(commands, 1), ==, "hangup");
	g_assert_cmpstr(g_ptr_array_index(commands, 2), ==, "stop");
}
static gboolean
heard_note(Fixture *f, const gchar *needle)
{
	GList *l;
	for (l = ai_mock_provider_get_last_messages(f->provider); l != NULL; l = l->next) {
		g_autofree gchar *text = ai_message_get_text(l->data);
		if (ai_message_get_role(l->data) == AI_ROLE_USER && text != NULL &&
			strstr(text, needle) != NULL)
			return TRUE;
	}
	return FALSE;
}
/* A finished agent is not announced with a canned line: the model is told,
 * fetches the result itself and says it, with nobody having to ask. */
static void
background(Fixture *f, gconstpointer data)
{
	g_autoptr(AiBrigade) brigade = ai_brigade_new();
	g_autoptr(GObject) worker = g_object_new(test_agent_worker_get_type(), NULL);
	guint i;
	ai_brigade_set_worker(brigade, AI_AGENT_WORKER(worker));
	ai_conversation_set_brigade(f->conversation, brigade);
	ai_mock_provider_push_tool_use(f->provider, "agent_spawn",
								   "{\"prompt\":\"read background fixture\"}");
	ai_mock_provider_push_text(f->provider, "I started it.");
	ai_mock_provider_push_tool_use(f->provider, "agent_result",
								   "{\"agent_id\":\"agent-1\"}");
	ai_mock_provider_push_text(f->provider, "The background fixture result");
	utterance(f, "caller");
	wait_replies(f, 2);
	for (i = 0; i < f->tts->texts->len; i++)
		g_assert_null(strstr(g_ptr_array_index(f->tts->texts, i), "ask for its result"));
	g_assert_true(heard_note(f, "Background agent agent-1 finished"));
	g_assert_true(contains_tool_result(f, "The background fixture result"));
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, f->tts->texts->len - 1), ==,
					"The background fixture result");
	g_assert_null(ai_brigade_get(brigade, "agent-1"));
}
/* Asking for a result too early is the model's business, not the caller's:
 * "still running" is never read out. */
static void
early_result_silent(Fixture *f, gconstpointer data)
{
	guint i;
	ai_mock_provider_push_tool_use(f->provider, "agent_result",
								   "{\"agent_id\":\"agent-9\"}");
	ai_mock_provider_push_text(f->provider, "Still checking.");
	utterance(f, "caller");
	wait_replies(f, 1);
	for (i = 0; i < f->tts->texts->len; i++)
		g_assert_null(strstr(g_ptr_array_index(f->tts->texts, i), "tool reported an error"));
}
/* "Stop" while a finished agent's result is being said ends it; it is not
 * replayed the moment it is cut off, as it would be after a barge-in. */
static void
stop_during_notice(Fixture *f, gconstpointer data)
{
	g_autoptr(AiBrigade) brigade = ai_brigade_new();
	g_autoptr(GObject) worker = g_object_new(test_agent_worker_get_type(), NULL);
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	guint i, notices = 0;
	g_object_set(f->session, "voice-commands", TRUE, NULL);
	ai_brigade_set_worker(brigade, AI_AGENT_WORKER(worker));
	ai_conversation_set_brigade(f->conversation, brigade);
	ai_mock_provider_push_tool_use(f->provider, "agent_spawn",
								   "{\"prompt\":\"read background fixture\"}");
	ai_mock_provider_push_text(f->provider, "I started it.");
	ai_mock_provider_push_tool_use(f->provider, "agent_result",
								   "{\"agent_id\":\"agent-1\"}");
	ai_mock_provider_push_text(f->provider, "The agent found the fixture.");
	f->tts->hold_after = 2;
	utterance(f, "caller");
	while (f->tts->held == NULL && g_get_monotonic_time() < limit) {
		drain();
		g_usleep(1000);
	}
	g_assert_nonnull(f->tts->held);
	said(f, "Stop.");
	g_task_return_boolean(f->tts->held, TRUE);
	g_clear_object(&f->tts->held);
	settle(f);
	for (i = 0; i < f->tts->texts->len; i++)
		if (strstr(g_ptr_array_index(f->tts->texts, i), "The agent found the fixture.") !=
			NULL)
			notices++;
	g_assert_cmpuint(notices, ==, 1);
}
/* Muted, the caller is not heard -- and so cannot interrupt either, whether
 * words confirm the barge-in or sound alone would. */
static void
muted_speech_does_not_interrupt(Fixture *f, gconstpointer data)
{
	guint i, flushes;
	g_object_set(f->session, "voice-commands", TRUE, NULL);
	said(f, "Mute.");
	settle(f);
	flushes = f->transport->flushes;
	f->tts->hold_after = 2;
	ai_voice_session_say(f->session, "A notice.");
	g_assert_nonnull(f->tts->held);
	for (i = 0; i < 25; i++)
		frame(f, "caller", 1);
	g_signal_emit_by_name(f->stt, "transcript", "caller", "talking to someone else", TRUE);
	drain();
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpuint(f->transport->flushes, ==, flushes);
	g_object_set(f->session, "barge-in-confirm", FALSE, NULL);
	for (i = 0; i < 25; i++)
		frame(f, "caller", 1);
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpuint(f->transport->flushes, ==, flushes);
}
/* A word that starts softly -- an "f", an "h" -- is not speech to the
 * detector until its vowel. The audio just before speech was detected goes to
 * recognition too, or "Fai" is heard as "-ay" and becomes "say" or "Bay". */
static void
marked(Fixture *f, guint8 activity, guint8 marker)
{
	guint8 samples[320] = {0};
	g_autoptr(GBytes) pcm = NULL;
	samples[0] = activity;
	samples[1] = marker;
	pcm = g_bytes_new(samples, sizeof(samples));
	g_signal_emit_by_name(f->transport, "audio", "caller", pcm);
}
static void
onset_keeps_preroll(Fixture *f, gconstpointer data)
{
	guint i;
	/* 40 frames of quiet: only the last 300 ms, frames 11 to 40, come along. */
	for (i = 1; i <= 40; i++)
		marked(f, 0, i);
	marked(f, 1, 99);
	marked(f, 2, 100);
	g_assert_cmpuint(f->stt->audio->len, >=, 32 * 320);
	g_assert_cmpuint(f->stt->audio->data[1], ==, 11);
	g_assert_cmpuint(f->stt->audio->data[29 * 320 + 1], ==, 40);
	g_assert_cmpuint(f->stt->audio->data[30 * 320 + 1], ==, 99);
}
static void
stalled_turn(Fixture *f, gconstpointer data)
{
	g_autoptr(GObject) provider = g_object_new(test_stalled_provider_get_type(), NULL);
	TestStalledProvider *stalled = (TestStalledProvider *)provider;
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	ai_voice_session_stop(f->session);
	g_clear_object(&f->session);
	g_clear_object(&f->conversation);
	f->conversation = ai_conversation_new(provider);
	f->session = g_object_new(AI_TYPE_VOICE_SESSION, "transport", f->transport,
							  "recognizer", f->stt, "synthesizer", f->tts, "activity",
							  f->vad, "conversation", f->conversation, NULL);
	g_object_set(f->session, "barge-in-ms", 10, NULL);
	g_signal_emit_by_name(f->transport, "participant-joined", "caller", "Caller");
	if (data != NULL) {
		stalled->emit_text = FALSE;
		g_object_set(f->session, "turn-deadline-ms", 30, NULL);
		utterance(f, "caller");
		wait_replies(f, 1);
		g_assert_nonnull(strstr(g_ptr_array_index(f->tts->texts, 0), "taking too long"));
	} else {
		f->tts->hold_after = 1;
		utterance(f, "caller");
		while (f->tts->held == NULL && g_get_monotonic_time() < limit) {
			drain();
			g_usleep(1000);
		}
		g_assert_nonnull(f->tts->held);
		g_assert_cmpint(g_atomic_int_get(&stalled->cancelled), ==, 0);
		frame(f, "caller", 1);
		g_signal_emit_by_name(f->stt, "transcript", "caller", "never mind", FALSE);
		g_assert_true(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
		g_assert_cmpuint(f->transport->flushes, >=, 1);
	}
	g_assert_cmpint(g_atomic_int_get(&stalled->cancelled), ==, 1);
	/* Nothing was spoken, but the turn's assistant message is still in the
	 * history the next turn sends. Empty, a provider rejects it -- Claude
	 * answers every later turn of the call with a 400. */
	{
		GList *l;
		for (l = ai_conversation_get_messages(f->conversation); l != NULL; l = l->next) {
			g_autofree gchar *text = ai_message_get_text(l->data);
			if (ai_message_get_role(l->data) == AI_ROLE_ASSISTANT)
				g_assert_true(text != NULL && *text != '\0');
		}
	}
}

static void
say_non_silent(Fixture *f, gconstpointer data)
{
	guint8 samples[3200];
	guint i;
	for (i = 0; i < sizeof(samples); i += 2) {
		samples[i] = 0x40;
		samples[i + 1] = 0x1f;
	}
	f->tts->pcm = g_bytes_new(samples, sizeof(samples));
	ai_voice_session_say(f->session, "A generic greeting.");
	wait_replies(f, 1);
	g_assert_cmpuint(f->transport->non_silent_samples, ==, 1600);
}
static void
recognition_error_spoken(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error =
		g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "Recognition unavailable");
	g_object_set(f->session, "transcription-error-message", "Please repeat that.", NULL);
	frame(f, "caller", 1);
	g_signal_emit_by_name(f->stt, "error", "caller", error);
	wait_replies(f, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Please repeat that.");
	g_assert_cmpuint(f->speakers->len, ==, 0);
}
static void
silence_final(Fixture *f, gconstpointer data)
{
	frame(f, "caller", 1);
	g_signal_emit_by_name(f->stt, "transcript", "caller", " \t\r\n", TRUE);
	drain();
	g_assert_cmpuint(f->speakers->len, ==, 0);
	g_assert_cmpuint(f->tts->texts->len, ==, 0);
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_LISTENING);
}
static void
debounce_noise(Fixture *f, gconstpointer data)
{
	guint i, debounce;
	g_object_get(f->session, "barge-in-ms", &debounce, NULL);
	g_assert_cmpuint(debounce, ==, 250);
	for (i = 0; i < 24; i++)
		frame(f, "caller", 1);
	g_assert_cmpuint(g_hash_table_size(f->stt->active), ==, 0);
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_LISTENING);
	frame(f, "caller", 0);
	for (i = 0; i < 24; i++)
		frame(f, "caller", 1);
	g_assert_cmpuint(g_hash_table_size(f->stt->active), ==, 0);
	frame(f, "caller", 1);
	g_assert_true(g_hash_table_contains(f->stt->active, "caller"));
	/* The 25 frames of speech, and the 250 ms that came before them. */
	g_assert_cmpuint(f->stt->fed, ==, 50);
}
static void
debounce_notice(Fixture *f, gconstpointer data)
{
	guint i;
	f->tts->hold_after = 1;
	f->tts->delay_audio = TRUE;
	ai_voice_session_say(f->session, "A notice.");
	g_assert_nonnull(f->tts->held);
	for (i = 0; i < 24; i++)
		frame(f, "caller", 1);
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpuint(g_hash_table_size(f->stt->active), ==, 0);
	g_signal_emit_by_name(f->transport, "participant-joined", "second", "Second");
	frame(f, "second", 1);
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_test_expect_message(
		"ai-glib", G_LOG_LEVEL_INFO,
		"possible barge-in by Caller after 250 ms of speech, waiting for words");
	frame(f, "caller", 1);
	g_test_assert_expected_messages();
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_test_expect_message("ai-glib", G_LOG_LEVEL_INFO,
						  "barge-in by Caller confirmed by speech, cancelling speaking");
	g_signal_emit_by_name(f->stt, "transcript", "caller", "stop", FALSE);
	g_test_assert_expected_messages();
	g_assert_true(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_true(g_hash_table_contains(f->stt->active, "caller"));
	g_assert_cmpuint(f->stt->fed, ==, 25);
	g_assert_false(g_hash_table_contains(f->stt->active, "second"));
}
static void
media_recovery(Fixture *f, gconstpointer data)
{
	guint states;
	f->tts->hold_after = 1;
	ai_voice_session_say(f->session, "Continued notice.");
	g_assert_nonnull(f->tts->held);
	states = f->states->len;
	g_signal_emit_by_name(f->transport, "reconnecting");
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_SPEAKING);
	g_assert_cmpuint(f->states->len, ==, states);
	g_assert_cmpuint(f->transport->flushes, ==, 0);
	ai_voice_session_say(f->session, "Queued during recovery.");
	drain();
	g_assert_cmpuint(f->tts->texts->len, ==, 1);
	g_signal_emit_by_name(f->transport, "reconnected");
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_task_return_boolean(f->tts->held, TRUE);
	g_clear_object(&f->tts->held);
	f->tts->hold_after = 0;
	wait_replies(f, 2);
	ai_mock_provider_push_text(f->provider, "The next turn works.");
	utterance(f, "caller");
	wait_replies(f, 3);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 2), ==, "The next turn works.");
}

static void
iterate_for(guint milliseconds)
{
	gint64 until = g_get_monotonic_time() + (gint64)milliseconds * 1000;
	while (g_get_monotonic_time() < until) {
		drain();
		g_usleep(1000);
	}
}
static void
completed_provider_playback(Fixture *f, gconstpointer data)
{
	gint64 until = g_get_monotonic_time() + VOICE_WAIT_US;
	g_object_set(f->session, "turn-deadline-ms", 100, NULL);
	f->tts->hold_after = 1;
	ai_mock_provider_push_text(f->provider, "A complete long reply.");
	utterance(f, "caller");
	while (f->tts->held == NULL && g_get_monotonic_time() < until) {
		drain();
		g_usleep(1000);
	}
	g_assert_nonnull(f->tts->held);
	iterate_for(250);
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_SPEAKING);
	g_assert_cmpuint(f->tts->texts->len, ==, 1);
	g_task_return_boolean(f->tts->held, TRUE);
	g_clear_object(&f->tts->held);
	wait_replies(f, 1);
	sync_history(f);
	{
		GList *messages = ai_conversation_get_messages(f->conversation);
		g_autofree gchar *text = ai_message_get_text(g_list_last(messages)->data);
		g_assert_cmpstr(text, ==, "A complete long reply.");
	}
}
/* A TTS model handed nothing it can pronounce does not fail: it invents
 * several seconds of audio, identical on every call when it is seeded. */
typedef struct {
	const gchar *reply;
	const gchar *spoken[6];
} SpeakableCase;
static const SpeakableCase speakable_cases[] = {
	{"Let's get to work. \360\237\230\210", {"Let's get to work.", NULL}},
	{"Done! \360\237\230\210\360\237\224\245", {"Done!", NULL}},
	{"Hmm... okay then.", {"Hmm...", "okay then.", NULL}},
	{"Version 3.5 is out. Upgrade.", {"Version 3.5 is out.", "Upgrade.", NULL}},
	{"That is **really** it.\n\n---\n", {"That is really it.", NULL}},
	{"Shipped \342\234\205 and green.", {"Shipped and green.", NULL}},
	{"Wait?! Really?", {"Wait?!", "Really?", NULL}},
	{"He said \"stop.\" Then left.", {"He said \"stop.\"", "Then left.", NULL}},
	{"Steps:\n1. Pull the branch.\n2. Build it.",
	 {"Steps:", "1. Pull the branch.", "2. Build it.", NULL}},
	{"## Summary\n> All green.\n- One fix.\n* Two tests.",
	 {"Summary", "All green.", "One fix.", "Two tests.", NULL}},
	{"It is 5 - 3 degrees.", {"It is 5 - 3 degrees.", NULL}},
};
static void
speakable_segments(Fixture *f, gconstpointer data)
{
	const SpeakableCase *c = data;
	guint n = 0, i;
	while (c->spoken[n] != NULL)
		n++;
	ai_mock_provider_push_text(f->provider, c->reply);
	utterance(f, "caller");
	wait_replies(f, n);
	iterate_for(50);
	for (i = 0; i < f->tts->texts->len; i++)
		g_test_message("tts[%u] = '%s'", i, (gchar *)g_ptr_array_index(f->tts->texts, i));
	g_assert_cmpuint(f->tts->texts->len, ==, n);
	for (i = 0; i < n; i++)
		g_assert_cmpstr(g_ptr_array_index(f->tts->texts, i), ==, c->spoken[i]);
}
/* The same boundaries when the reply arrives a token at a time and the turn
 * has not finished: nothing is held back waiting for more, except a "3."
 * that may still become "3.5". */
static const gchar *const streamed_deltas[] = {
	"Let's get to work", ".", " ", "\360\237\230\210", " Version 3", ".", "5 is out",
	".", " Hmm", ".", ".", ".", " okay", ".", NULL};
static const gchar *const streamed_spoken[] = {
	"Let's get to work.", "Version 3.5 is out.", "Hmm...", "okay.", NULL};
/* A delta that ends on a period is not yet a sentence end: the next one
 * may continue a file name or a domain. Heard live as "garden." / "org)". */
static const gchar *const file_name_deltas[] = {
	"One note (garden", ".", "org) lists a plot", ".", " The other is bigger", ".", NULL};
static const gchar *const file_name_spoken[] = {
	"One note (garden.org) lists a plot.", "The other is bigger.", NULL};
static void
streamed_segments(Fixture *f, gconstpointer data)
{
	g_autoptr(GObject) provider = g_object_new(test_stalled_provider_get_type(), NULL);
	gint64 limit = g_get_monotonic_time() + VOICE_WAIT_US;
	guint i;
	const gchar *const *deltas = data != NULL ? file_name_deltas : streamed_deltas;
	const gchar *const *spoken = data != NULL ? file_name_spoken : streamed_spoken;
	guint expected = g_strv_length((gchar **)spoken);
	((TestStalledProvider *)provider)->deltas = deltas;
	ai_voice_session_stop(f->session);
	g_clear_object(&f->session);
	g_clear_object(&f->conversation);
	f->conversation = ai_conversation_new(provider);
	f->session = g_object_new(AI_TYPE_VOICE_SESSION, "transport", f->transport,
							  "recognizer", f->stt, "synthesizer", f->tts, "activity",
							  f->vad, "conversation", f->conversation, NULL);
	g_object_set(f->session, "barge-in-ms", 10, NULL);
	g_signal_emit_by_name(f->transport, "participant-joined", "caller", "Caller");
	utterance(f, "caller");
	while (f->tts->texts->len < expected && g_get_monotonic_time() < limit) {
		drain();
		g_usleep(1000);
	}
	iterate_for(50);
	for (i = 0; i < f->tts->texts->len; i++)
		g_test_message("tts[%u] = '%s'", i, (gchar *)g_ptr_array_index(f->tts->texts, i));
	iterate_for(400);
	g_assert_cmpuint(f->tts->texts->len, ==, expected);
	for (i = 0; spoken[i] != NULL; i++)
		g_assert_cmpstr(g_ptr_array_index(f->tts->texts, i), ==, spoken[i]);
}
/* What the assistant actually said, as the caller heard it: one report per
 * segment that produced audio, marked complete or cut off. */
typedef struct {
	GPtrArray *texts;
	GArray *complete;
} Spoken;
static void
on_spoken(AiVoiceSession *s, const gchar *text, gboolean complete, gpointer data)
{
	Spoken *spoken = data;
	g_ptr_array_add(spoken->texts, g_strdup(text));
	g_array_append_val(spoken->complete, complete);
}
static Spoken *
watch_spoken(Fixture *f)
{
	Spoken *spoken = g_new0(Spoken, 1);
	spoken->texts = g_ptr_array_new_with_free_func(g_free);
	spoken->complete = g_array_new(FALSE, FALSE, sizeof(gboolean));
	g_signal_connect(f->session, "spoken", G_CALLBACK(on_spoken), spoken);
	return spoken;
}
static void
spoken_free(Fixture *f, Spoken *spoken)
{
	g_signal_handlers_disconnect_by_data(f->session, spoken);
	g_ptr_array_unref(spoken->texts);
	g_array_unref(spoken->complete);
	g_free(spoken);
}
static void
spoken_complete(Fixture *f, gconstpointer data)
{
	Spoken *spoken = watch_spoken(f);
	ai_mock_provider_push_text(f->provider, "Hello Caller. Second line.");
	utterance(f, "caller");
	wait_replies(f, 2);
	g_assert_cmpuint(spoken->texts->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(spoken->texts, 0), ==, "Hello Caller.");
	g_assert_cmpstr(g_ptr_array_index(spoken->texts, 1), ==, "Second line.");
	g_assert_true(g_array_index(spoken->complete, gboolean, 0));
	g_assert_true(g_array_index(spoken->complete, gboolean, 1));
	spoken_free(f, spoken);
}
static void
spoken_interrupted(Fixture *f, gconstpointer data)
{
	Spoken *spoken = watch_spoken(f);
	speak_and_hold(f);
	g_signal_emit_by_name(f->stt, "transcript", "caller", "wait a moment", FALSE);
	g_task_return_boolean(f->tts->held, TRUE);
	g_clear_object(&f->tts->held);
	drain();
	g_assert_cmpuint(spoken->texts->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(spoken->texts, 0), ==, "First sentence.");
	g_assert_true(g_array_index(spoken->complete, gboolean, 0));
	g_assert_cmpstr(g_ptr_array_index(spoken->texts, 1), ==, "Unspoken ending.");
	g_assert_false(g_array_index(spoken->complete, gboolean, 1));
	spoken_free(f, spoken);
}
static void
silent_failure_not_spoken(Fixture *f, gconstpointer data)
{
	Spoken *spoken = watch_spoken(f);
	f->tts->hold_after = 1;
	f->tts->delay_audio = TRUE;
	g_object_set(f->session, "synthesis-error-message", "", NULL);
	ai_voice_session_say(f->session, "Never heard.");
	g_assert_nonnull(f->tts->held);
	g_task_return_new_error(f->tts->held, G_IO_ERROR, G_IO_ERROR_FAILED, "TTS down");
	g_clear_object(&f->tts->held);
	drain();
	/* No audio reached the caller, so nothing was said. */
	g_assert_cmpuint(spoken->texts->len, ==, 0);
	spoken_free(f, spoken);
}
/* While a tool runs and nothing has been said, one short line fills the
 * silence -- but only once it has gone on long enough to notice, and only
 * once per turn. It plays while the tool keeps working. */
static void
progress_setup(Fixture *f, guint delay_ms, guint provider_delay_ms)
{
	g_object_set(f->session, "tool-progress-message", "One moment, let me check.",
				 "tool-progress-delay-ms", delay_ms, NULL);
	ai_mock_provider_set_delay_ms(f->provider, provider_delay_ms);
}
static void
tool_progress_slow(Fixture *f, gconstpointer data)
{
	g_autofree gchar *directory = g_dir_make_tmp("ai-voice-progress-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(directory, "fixture.txt", NULL);
	g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s\"}", path);
	g_assert_true(g_file_set_contents(path, "content", -1, NULL));
	progress_setup(f, 50, 300);
	ai_mock_provider_push_tool_use(f->provider, "read", input);
	ai_mock_provider_push_tool_use(f->provider, "read", input);
	ai_mock_provider_push_text(f->provider, "Found nothing.");
	utterance(f, "caller");
	wait_replies(f, 2);
	iterate_for(100);
	g_unlink(path);
	g_rmdir(directory);
	/* Once, however many tools ran, and the answer after it. */
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "One moment, let me check.");
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, f->tts->texts->len - 1), ==,
					"Found nothing.");
	{
		guint i, fillers = 0;
		for (i = 0; i < f->tts->texts->len; i++)
			fillers += g_str_equal(g_ptr_array_index(f->tts->texts, i),
								   "One moment, let me check.");
		g_assert_cmpuint(fillers, ==, 1);
	}
}
static void
tool_progress_fast(Fixture *f, gconstpointer data)
{
	g_autofree gchar *directory = g_dir_make_tmp("ai-voice-progress-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(directory, "fixture.txt", NULL);
	g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s\"}", path);
	g_assert_true(g_file_set_contents(path, "quick", -1, NULL));
	/* The answer lands long before the delay: nothing to fill. */
	progress_setup(f, 2000, 0);
	ai_mock_provider_push_tool_use(f->provider, "read", input);
	ai_mock_provider_push_text(f->provider, "Quick answer.");
	utterance(f, "caller");
	wait_replies(f, 1);
	iterate_for(100);
	g_assert_cmpuint(f->tts->texts->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "Quick answer.");
	g_unlink(path);
	g_rmdir(directory);
}
static void
tool_progress_not_an_answer(Fixture *f, gconstpointer data)
{
	g_autofree gchar *directory = g_dir_make_tmp("ai-voice-progress-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(directory, "fixture.txt", NULL);
	g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s\"}", path);
	g_assert_true(g_file_set_contents(path, "content", -1, NULL));
	/* The filler is not a reply: a turn that then ends with nothing still
	 * says so. */
	progress_setup(f, 50, 300);
	g_object_set(f->session, "empty-reply-message", "I came up empty.", NULL);
	ai_mock_provider_push_tool_use(f->provider, "read", input);
	ai_mock_provider_push_text(f->provider, "");
	utterance(f, "caller");
	wait_replies(f, 2);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==, "One moment, let me check.");
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 1), ==, "I came up empty.");
	g_unlink(path);
	g_rmdir(directory);
}
static void
tool_progress_disabled(Fixture *f, gconstpointer data)
{
	progress_setup(f, 50, 300);
	g_object_set(f->session, "tool-progress-message", "", NULL);
	ai_mock_provider_push_tool_use(f->provider, "read", "{\"path\":\"/definitely-missing\"}");
	ai_mock_provider_push_text(f->provider, "Done.");
	utterance(f, "caller");
	wait_replies(f, 2);
	iterate_for(100);
	{
		guint i;
		for (i = 0; i < f->tts->texts->len; i++)
			g_assert_cmpstr(g_ptr_array_index(f->tts->texts, i), !=,
							"One moment, let me check.");
	}
}
/* Recognizers mark non-speech as [throat clearing], (coughs) or *sniff*.
 * Those are not words: alone they are silence, inside a sentence they are
 * dropped. */
static void
annotations_are_silence(Fixture *f, gconstpointer data)
{
	static const gchar *const noises[] = {"[throat clearing]", "(coughs)", "*sniff*",
										  "[BLANK_AUDIO]", " [Music] (laughs) ", NULL};
	guint i, heard = f->speakers->len;
	for (i = 0; noises[i] != NULL; i++) {
		frame(f, "caller", 1);
		g_signal_emit_by_name(f->stt, "transcript", "caller", noises[i], TRUE);
		drain();
	}
	g_assert_cmpuint(f->speakers->len, ==, heard);
	g_assert_cmpuint(f->tts->texts->len, ==, 0);
	g_assert_cmpuint(ai_mock_provider_get_call_count(f->provider), ==, 0);
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_LISTENING);
}
static void
annotations_stripped(Fixture *f, gconstpointer data)
{
	GList *messages;
	ai_mock_provider_push_text(f->provider, "Sure.");
	frame(f, "caller", 1);
	g_signal_emit_by_name(f->stt, "transcript", "caller",
						  "[clears throat] Okay, (coughs) do it.", TRUE);
	wait_replies(f, 1);
	messages = ai_mock_provider_get_last_messages(f->provider);
	g_assert_nonnull(messages);
	{
		g_autofree gchar *text = ai_message_get_text(g_list_last(messages)->data);
		g_assert_nonnull(strstr(text, "Okay, do it."));
		g_assert_null(strstr(text, "clears"));
		g_assert_null(strstr(text, "coughs"));
	}
}
/* A noise mark must not confirm an interruption either. */
static void
annotation_is_not_a_barge_in(Fixture *f, gconstpointer data)
{
	speak_and_hold(f);
	g_signal_emit_by_name(f->stt, "transcript", "caller", "[footsteps]", FALSE);
	g_assert_false(g_cancellable_is_cancelled(g_task_get_cancellable(f->tts->held)));
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_SPEAKING);
}
/* A long call must not resend every tool's full output forever. With
 * trim-tool-results-after set, output older than that many turns is
 * replaced by a short note; unset, history is untouched. */
static const gchar *
sent_tool_result(Fixture *f, const gchar *tool_use_id)
{
	GList *l, *b;
	for (l = ai_mock_provider_get_last_messages(f->provider); l != NULL; l = l->next)
		for (b = ai_message_get_content_blocks(l->data); b != NULL; b = b->next)
			if (AI_IS_TOOL_RESULT(b->data))
				return ai_tool_result_get_content(b->data);
	return NULL;
}
static void
turn(Fixture *f, guint expected_replies)
{
	utterance(f, "caller");
	wait_replies(f, expected_replies);
}
static void
tool_results_trimmed(Fixture *f, gconstpointer data)
{
	g_autofree gchar *directory = g_dir_make_tmp("ai-voice-trim-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(directory, "big.txt", NULL);
	g_autofree gchar *input = g_strdup_printf("{\"path\":\"%s\"}", path);
	GString *big = g_string_new(NULL);
	const gchar *sent;
	guint i;
	for (i = 0; i < 200; i++)
		g_string_append(big, "a line of notes that goes on for a while\n");
	g_assert_true(g_file_set_contents(path, big->str, -1, NULL));
	if (data != NULL)
		g_object_set(f->session, "trim-tool-results-after", 1u, NULL);
	ai_mock_provider_push_tool_use(f->provider, "read", input);
	ai_mock_provider_push_text(f->provider, "One.");
	turn(f, 1);
	ai_mock_provider_push_text(f->provider, "Two.");
	turn(f, 2);
	ai_mock_provider_push_text(f->provider, "Three.");
	turn(f, 3);
	/* The third turn's request is what the model saw. */
	sent = sent_tool_result(f, NULL);
	g_assert_nonnull(sent);
	if (data != NULL) {
		g_assert_cmpuint(strlen(sent), <, 300);
		g_assert_nonnull(strstr(sent, "trimmed"));
	} else
		g_assert_nonnull(strstr(sent, "a line of notes"));
	g_string_free(big, TRUE);
	g_unlink(path);
	g_rmdir(directory);
}
static void
recovery_pauses_deadline(Fixture *f, gconstpointer data)
{
	g_object_set(f->session, "turn-deadline-ms", 200, "deadline-message",
				 "Provider deadline expired.", NULL);
	ai_mock_provider_set_delay_ms(f->provider, 5000);
	ai_mock_provider_push_text(f->provider, "Too late.");
	utterance(f, "caller");
	iterate_for(60);
	g_signal_emit_by_name(f->transport, "reconnecting");
	iterate_for(300);
	g_assert_cmpuint(f->tts->texts->len, ==, 0);
	g_assert_cmpint(ai_voice_session_get_state(f->session), ==, AI_VOICE_THINKING);
	g_signal_emit_by_name(f->transport, "reconnected");
	iterate_for(60);
	g_assert_cmpuint(f->tts->texts->len, ==, 0);
	/* The remaining approximately 140 ms resumes, rather than a new 200 ms. */
	iterate_for(110);
	g_assert_cmpuint(f->tts->texts->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(f->tts->texts, 0), ==,
					"Provider deadline expired.");
	wait_replies(f, 1);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	{
		guint i;
		for (i = 0; i < G_N_ELEMENTS(speakable_cases); i++) {
			g_autofree gchar *path = g_strdup_printf("/voice/session/speakable/%u", i);
			g_test_add(path, Fixture, &speakable_cases[i], setup, speakable_segments,
					   teardown);
		}
	}
	g_test_add("/voice/session/completed-provider-playback", Fixture, NULL, setup,
			   completed_provider_playback, teardown);
	g_test_add("/voice/session/recovery-pauses-deadline", Fixture, NULL, setup,
			   recovery_pauses_deadline, teardown);
	g_test_add("/voice/session/media-recovery", Fixture, NULL, setup, media_recovery,
			   teardown);
	g_test_add("/voice/session/debounce-noise", Fixture, GINT_TO_POINTER(1), setup,
			   debounce_noise, teardown);
	g_test_add("/voice/session/debounce-notice", Fixture, GINT_TO_POINTER(1), setup,
			   debounce_notice, teardown);
	g_test_add("/voice/session/stt-error-spoken", Fixture, NULL, setup,
			   recognition_error_spoken, teardown);
	g_test_add("/voice/session/silence-final", Fixture, NULL, setup, silence_final,
			   teardown);
	g_test_add("/voice/session/say-non-silent-pcm", Fixture, NULL, setup, say_non_silent,
			   teardown);
	g_test_add("/voice/session/barge-in-pending-provider", Fixture, NULL, setup,
			   stalled_turn, teardown);
	g_test_add("/voice/session/never-answering-provider", Fixture, "deadline", setup,
			   stalled_turn, teardown);
	g_test_add("/voice/session/streamed-segments", Fixture, NULL, setup,
			   streamed_segments, teardown);
	g_test_add("/voice/session/streamed-file-name", Fixture, GINT_TO_POINTER(2), setup,
			   streamed_segments, teardown);
	g_test_add("/voice/session/tool-error-multibyte/0", Fixture, GUINT_TO_POINTER(0),
			   setup, tool_error_multibyte, teardown);
	g_test_add("/voice/session/tool-error-multibyte/1", Fixture, GUINT_TO_POINTER(2),
			   setup, tool_error_multibyte, teardown);
	g_test_add("/voice/session/spoken-complete", Fixture, NULL, setup, spoken_complete,
			   teardown);
	g_test_add("/voice/session/spoken-interrupted", Fixture, NULL, setup,
			   spoken_interrupted, teardown);
	g_test_add("/voice/session/silent-failure-not-spoken", Fixture, NULL, setup,
			   silent_failure_not_spoken, teardown);
	g_test_add("/voice/session/tool-reported", Fixture, NULL, setup, tool_reported,
			   teardown);
	g_test_add("/voice/session/tool-error-reported", Fixture, GINT_TO_POINTER(2), setup,
			   tool_reported, teardown);
	g_test_add("/voice/session/code-spoken-by-default", Fixture, GINT_TO_POINTER(3), setup,
			   code_not_spoken, teardown);
	g_test_add("/voice/session/code-not-spoken", Fixture, GINT_TO_POINTER(2), setup,
			   code_not_spoken, teardown);
	g_test_add("/voice/session/code-span-ends-reply", Fixture, NULL, setup,
			   code_span_ends_reply, teardown);
	g_test_add("/voice/session/runaway-reply-read-by-default", Fixture, GINT_TO_POINTER(3),
			   setup, runaway_reply_stopped, teardown);
	g_test_add("/voice/session/runaway-reply-stopped", Fixture, GINT_TO_POINTER(2), setup,
			   runaway_reply_stopped, teardown);
	g_test_add("/voice/session/commands-off-by-default", Fixture, NULL, setup,
			   commands_off_by_default, teardown);
	g_test_add("/voice/session/mute-and-unmute", Fixture, NULL, setup, mute_and_unmute,
			   teardown);
	g_test_add("/voice/session/stop-command", Fixture, NULL, setup, stop_command, teardown);
	g_test_add("/voice/session/stop-during-notice", Fixture, NULL, setup,
			   stop_during_notice, teardown);
	g_test_add("/voice/session/muted-speech-does-not-interrupt", Fixture, NULL, setup,
			   muted_speech_does_not_interrupt, teardown);
	g_test_add("/voice/session/command-needs-whole-utterance", Fixture, NULL, setup,
			   command_needs_whole_utterance, teardown);
	g_test_add("/voice/session/empty-reply-spoken", Fixture, NULL, setup,
			   empty_reply_spoken, teardown);
	g_test_add("/voice/session/symbols-only-reply-spoken", Fixture, NULL, setup,
			   symbols_only_reply_spoken, teardown);
	g_test_add("/voice/session/tool-progress-slow", Fixture, NULL, setup,
			   tool_progress_slow, teardown);
	g_test_add("/voice/session/tool-progress-fast", Fixture, NULL, setup,
			   tool_progress_fast, teardown);
	g_test_add("/voice/session/tool-progress-not-an-answer", Fixture, NULL, setup,
			   tool_progress_not_an_answer, teardown);
	g_test_add("/voice/session/tool-progress-disabled", Fixture, NULL, setup,
			   tool_progress_disabled, teardown);
	g_test_add("/voice/session/annotations-are-silence", Fixture, NULL, setup,
			   annotations_are_silence, teardown);
	g_test_add("/voice/session/annotations-stripped", Fixture, NULL, setup,
			   annotations_stripped, teardown);
	g_test_add("/voice/session/annotation-is-not-a-barge-in", Fixture, NULL, setup,
			   annotation_is_not_a_barge_in, teardown);
	g_test_add("/voice/session/tool-results-trimmed", Fixture, GINT_TO_POINTER(2), setup,
			   tool_results_trimmed, teardown);
	g_test_add("/voice/session/tool-results-kept-by-default", Fixture, NULL, setup,
			   tool_results_trimmed, teardown);
	g_test_add("/voice/session/full-turn", Fixture, NULL, setup, full_turn, teardown);
	g_test_add("/voice/session/barge-in", Fixture, NULL, setup, barge_in, teardown);
	g_test_add("/voice/session/barge-in-vad-only", Fixture, GINT_TO_POINTER(2), setup,
			   barge_in, teardown);
	g_test_add("/voice/session/echo-is-not-a-turn", Fixture, NULL, setup,
			   echo_is_not_a_turn, teardown);
	g_test_add("/voice/session/noise-is-not-a-turn", Fixture, NULL, setup,
			   noise_is_not_a_turn, teardown);
	g_test_add("/voice/session/final-words-interrupt", Fixture, NULL, setup,
			   final_words_interrupt, teardown);
	g_test_add("/voice/session/speakers", Fixture, NULL, setup, speakers, teardown);
	g_test_add("/voice/session/deadline", Fixture, NULL, setup, timeout_turn, teardown);
	g_test_add("/voice/session/onset-keeps-preroll", Fixture, NULL, setup,
			   onset_keeps_preroll, teardown);
	g_test_add("/voice/session/speakers-named", Fixture, NULL, setup, speakers_named,
			   teardown);
	g_test_add("/voice/session/speakers-in-order", Fixture, NULL, setup, speakers_in_order,
			   teardown);
	g_test_add_func("/voice/session/stop-with-reply-out", stop_with_reply_out);
	g_test_add("/voice/session/speakers-stop-pending", Fixture, NULL, setup,
			   speakers_stop_pending, teardown);
	g_test_add("/voice/session/speakers-mute-pending", Fixture, NULL, setup,
			   speakers_mute_pending, teardown);
	g_test_add("/voice/session/speakers-naming-timeout", Fixture, NULL, setup,
			   speakers_naming_timeout, teardown);
	g_test_add("/voice/session/speakers-stop-session", Fixture, NULL, setup,
			   speakers_stop_session, teardown);
	g_test_add("/voice/session/room-no-chime-while-naming", Fixture, NULL, setup,
			   room_no_chime_while_naming, teardown);
	g_test_add("/voice/session/room-mute-cancels-score", Fixture, NULL, setup,
			   room_mute_cancels_score, teardown);
	g_test_add("/voice/session/room-busy-still-scores", Fixture, NULL, setup,
			   room_busy_still_scores, teardown);
	g_test_add("/voice/session/room-custom-detector", Fixture, NULL, setup,
			   room_custom_detector, teardown);
	g_test_add("/voice/session/room-custom-judge", Fixture, NULL, setup, room_custom_judge,
			   teardown);
	g_test_add("/voice/session/room-roster-announced", Fixture, NULL, setup,
			   room_roster_announced, teardown);
	g_test_add("/voice/session/speakers-reported", Fixture, NULL, setup, speakers_reported,
			   teardown);
	g_test_add("/voice/session/promote-by-voice", Fixture, NULL, setup, promote_by_voice,
			   teardown);
	g_test_add("/voice/session/promote-refused", Fixture, NULL, setup, promote_refused,
			   teardown);
	g_test_add("/voice/session/promote-vetoed", Fixture, NULL, setup, promote_vetoed,
			   teardown);
	g_test_add_func("/voice/session/subclass", session_subclass);
	g_test_add("/voice/session/room-unaddressed-heard", Fixture, NULL, setup,
			   room_unaddressed_heard, teardown);
	g_test_add("/voice/session/room-chime-in", Fixture, NULL, setup, room_chime_in, teardown);
	g_test_add("/voice/session/room-soundalike-addressed", Fixture, NULL, setup,
			   room_soundalike_addressed, teardown);
	g_test_add("/voice/session/room-judge-sees-reply", Fixture, NULL, setup,
			   room_judge_sees_reply, teardown);
	g_test_add("/voice/session/room-chime-below", Fixture, NULL, setup, room_chime_below,
			   teardown);
	g_test_add("/voice/session/room-chime-superseded", Fixture, NULL, setup,
			   room_chime_superseded, teardown);
	g_test_add("/voice/session/deadline-in-tool", Fixture, NULL, setup, deadline_in_tool,
			   teardown);
	g_test_add("/voice/session/deadline-then-answers", Fixture, NULL, setup,
			   deadline_then_answers, teardown);
	g_test_add("/voice/session/deadline-in-tool-then-answers", Fixture, NULL, setup,
			   deadline_in_tool_then_answers, teardown);
	g_test_add("/voice/session/tool-error", Fixture, NULL, setup, tools, teardown);
	g_test_add("/voice/session/read-fixture", Fixture, NULL, setup, read_fixture,
			   teardown);
	g_test_add("/voice/session/background-agent", Fixture, NULL, setup, background,
			   teardown);
	g_test_add("/voice/session/early-result-silent", Fixture, NULL, setup,
			   early_result_silent, teardown);
	return g_test_run();
}
