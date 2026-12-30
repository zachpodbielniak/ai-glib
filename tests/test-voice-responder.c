/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "voice-mocks.h"
#include <dlfcn.h>
#include <glib/gstdio.h>

/*
 * An agent that is not a conversation: it answers only when the test says
 * so, and writes down everything the session tells it.
 */
typedef struct {
	GObject parent;
	GPtrArray *log; /* "submit 1 text", "interrupt 1 barge-in", ... */
	gboolean joins, finish_on_interrupt, stopped;
	guint64 turn;
} TestResponder;
typedef GObjectClass TestResponderClass;
static void
responder_iface(AiVoiceResponderInterface *iface);
G_DEFINE_TYPE_WITH_CODE(TestResponder, test_responder, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_VOICE_RESPONDER, responder_iface))
static void
responder_finalize(GObject *object)
{
	g_ptr_array_unref(((TestResponder *)object)->log);
	G_OBJECT_CLASS(test_responder_parent_class)->finalize(object);
}
static void
test_responder_class_init(TestResponderClass *c)
{
	c->finalize = responder_finalize;
}
static void
test_responder_init(TestResponder *r)
{
	r->log = g_ptr_array_new_with_free_func(g_free);
}
static void
r_submit(AiVoiceResponder *self, guint64 turn, const gchar *text)
{
	TestResponder *r = (TestResponder *)self;
	r->turn = turn;
	g_ptr_array_add(r->log, g_strdup_printf("submit %" G_GUINT64_FORMAT " %s", turn, text));
}
static gboolean
r_join(AiVoiceResponder *self, guint64 running, guint64 turn, const gchar *text)
{
	TestResponder *r = (TestResponder *)self;
	g_ptr_array_add(r->log, g_strdup_printf("join %" G_GUINT64_FORMAT ">%" G_GUINT64_FORMAT
											" %s", running, turn, text));
	if (r->joins)
		r->turn = turn;
	return r->joins;
}
static void
r_spoken(AiVoiceResponder *self, guint64 turn, const gchar *text)
{
	g_ptr_array_add(((TestResponder *)self)->log,
					g_strdup_printf("spoken %" G_GUINT64_FORMAT " %s", turn, text));
}
static void
r_interrupt(AiVoiceResponder *self, guint64 turn, AiVoiceInterruptReason reason)
{
	TestResponder *r = (TestResponder *)self;
	g_autofree gchar *name = g_enum_to_string(AI_TYPE_VOICE_INTERRUPT_REASON, (gint)reason);
	g_ptr_array_add(r->log, g_strdup_printf("interrupt %" G_GUINT64_FORMAT " %s", turn,
											name + strlen("AI_VOICE_INTERRUPT_")));
	if (r->finish_on_interrupt)
		ai_voice_responder_emit_finished(self, turn, NULL, NULL);
}
static void
r_stop(AiVoiceResponder *self)
{
	((TestResponder *)self)->stopped = TRUE;
}
static void
responder_iface(AiVoiceResponderInterface *iface)
{
	iface->submit = r_submit;
	iface->join = r_join;
	iface->spoken = r_spoken;
	iface->interrupt = r_interrupt;
	iface->stop = r_stop;
}

/* A recognizer the test speaks for: nothing is heard until heard(). */
typedef GObject SilentRecognizer;
typedef GObjectClass SilentRecognizerClass;
static void
silent_iface(AiSpeechRecognizerInterface *iface);
G_DEFINE_TYPE_WITH_CODE(SilentRecognizer, silent_recognizer, G_TYPE_OBJECT,
						G_IMPLEMENT_INTERFACE(AI_TYPE_SPEECH_RECOGNIZER, silent_iface))
static void
silent_recognizer_class_init(SilentRecognizerClass *c)
{
}
static void
silent_recognizer_init(SilentRecognizer *s)
{
}
static gboolean
silent_begin(AiSpeechRecognizer *self, const gchar *speaker, GError **error)
{
	return TRUE;
}
static gboolean
silent_feed(AiSpeechRecognizer *self, const gchar *speaker, GBytes *pcm, GError **error)
{
	return TRUE;
}
static void
silent_end(AiSpeechRecognizer *self, const gchar *speaker)
{
}
static void
silent_iface(AiSpeechRecognizerInterface *iface)
{
	iface->begin = silent_begin;
	iface->feed = silent_feed;
	iface->end = silent_end;
	iface->cancel = silent_end;
}

typedef struct {
	TestTransport *transport;
	GObject *stt, *vad;
	TestSynthesizer *tts;
	TestResponder *agent;
	AiVoiceSession *session;
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	f->transport = g_object_new(test_transport_get_type(), NULL);
	f->stt = g_object_new(silent_recognizer_get_type(), NULL);
	f->tts = g_object_new(test_synthesizer_get_type(), NULL);
	f->vad = g_object_new(test_activity_get_type(), NULL);
	f->agent = g_object_new(test_responder_get_type(), NULL);
	f->session = ai_voice_session_new_with_responder(
		AI_AUDIO_TRANSPORT(f->transport), AI_SPEECH_RECOGNIZER(f->stt),
		AI_SPEECH_SYNTHESIZER(f->tts), AI_VOICE_ACTIVITY(f->vad),
		AI_VOICE_RESPONDER(f->agent));
	g_object_set(f->session, "barge-in-ms", 10, NULL);
	g_signal_emit_by_name(f->transport, "participant-joined", "caller", "Caller");
}
static void
drain(void)
{
	while (g_main_context_iteration(NULL, FALSE))
		;
}
static void
release_held(Fixture *f)
{
	f->tts->hold_after = 0;
	if (f->tts->held != NULL) {
		g_task_return_boolean(f->tts->held, TRUE);
		g_clear_object(&f->tts->held);
	}
	drain();
}
static void
teardown(Fixture *f, gconstpointer data)
{
	ai_voice_session_stop(f->session);
	g_assert_true(f->agent->stopped);
	release_held(f);
	g_assert_finalize_object(f->session);
	g_object_unref(f->transport);
	g_object_unref(f->stt);
	g_object_unref(f->tts);
	g_object_unref(f->vad);
	g_assert_finalize_object(f->agent);
}
static void
sound(Fixture *f)
{
	guint8 samples[320] = {AI_VOICE_ACTIVITY_SPEECH};
	g_autoptr(GBytes) pcm = g_bytes_new(samples, sizeof(samples));
	g_signal_emit_by_name(f->transport, "audio", "caller", pcm);
}
static void
heard(Fixture *f, const gchar *text)
{
	sound(f);
	g_signal_emit_by_name(f->stt, "transcript", "caller", text, TRUE);
	drain();
}
static void
text(Fixture *f, const gchar *words)
{
	ai_voice_responder_emit_text(AI_VOICE_RESPONDER(f->agent), f->agent->turn, words);
	drain();
}
static void
finish(Fixture *f, guint64 turn)
{
	ai_voice_responder_emit_finished(AI_VOICE_RESPONDER(f->agent), turn, NULL, NULL);
	drain();
}
static void
assert_log(Fixture *f, const gchar *expected)
{
	g_autofree gchar *got = NULL;
	g_ptr_array_add(f->agent->log, NULL);
	got = g_strjoinv("|", (gchar **)f->agent->log->pdata);
	g_ptr_array_set_size(f->agent->log, f->agent->log->len - 1);
	g_assert_cmpstr(got, ==, expected);
}
static void
assert_said(Fixture *f, const gchar *expected)
{
	g_autofree gchar *got = NULL;
	g_ptr_array_add(f->tts->texts, NULL);
	got = g_strjoinv("|", (gchar **)f->tts->texts->pdata);
	g_ptr_array_set_size(f->tts->texts, f->tts->texts->len - 1);
	g_assert_cmpstr(got, ==, expected);
}
#define STATE(f) ai_voice_session_get_state((f)->session)

/* Words are spoken as they are written, before the turn is over. */
static void
test_streams(Fixture *f, gconstpointer data)
{
	heard(f, "What time is it?");
	assert_log(f, "submit 1 [Caller]: What time is it?");
	g_assert_cmpint(STATE(f), ==, AI_VOICE_THINKING);
	text(f, "It is no");
	assert_said(f, "");
	text(f, "on! And su");
	assert_said(f, "It is noon!");
	text(f, "nny.");
	finish(f, 1);
	assert_said(f, "It is noon!|And sunny.");
	assert_log(f, "submit 1 [Caller]: What time is it?|spoken 1 It is noon!|"
				  "spoken 1 It is noon! And sunny.");
	g_assert_cmpint(STATE(f), ==, AI_VOICE_LISTENING);
}
/* A reply that never streamed is spoken from the finish. */
static void
test_whole_reply(Fixture *f, gconstpointer data)
{
	heard(f, "Hello");
	ai_voice_responder_emit_finished(AI_VOICE_RESPONDER(f->agent), 1, "Hi there.", NULL);
	drain();
	assert_said(f, "Hi there.");
}
static void
test_failure_is_said(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "no agent");
	heard(f, "Hello");
	ai_voice_responder_emit_finished(AI_VOICE_RESPONDER(f->agent), 1, NULL, error);
	drain();
	assert_said(f, "There was an error: no agent");
	g_assert_cmpint(STATE(f), ==, AI_VOICE_LISTENING);
}
/* Talked over: the agent hears where it was cut off, keeps working, and the
 * caller's words wait for it. */
static void
test_barge_in_waits(Fixture *f, gconstpointer data)
{
	heard(f, "Tell me a story");
	f->tts->hold_after = 2;
	text(f, "Once there was a fox! It ran! ");
	heard(f, "A shorter one");
	assert_log(f, "submit 1 [Caller]: Tell me a story|spoken 1 Once there was a fox!|"
				  "interrupt 1 BARGE_IN");
	release_held(f);
	/* asked once, refused, not asked again */
	drain();
	assert_log(f, "submit 1 [Caller]: Tell me a story|spoken 1 Once there was a fox!|"
				  "interrupt 1 BARGE_IN|join 1>3 [Caller]: A shorter one");
	text(f, "Old words! ");
	assert_said(f, "Once there was a fox!|It ran!");
	finish(f, 1);
	g_assert_cmpstr(g_ptr_array_index(f->agent->log, f->agent->log->len - 1), ==,
					"submit 3 [Caller]: A shorter one");
	g_assert_cmpuint(f->agent->log->len, ==, 5);
	text(f, "Fox! ");
	assert_said(f, "Once there was a fox!|It ran!|Fox!");
}
/* An agent that can take words mid-turn goes on under a new number. */
static void
test_barge_in_joins(Fixture *f, gconstpointer data)
{
	guint64 old;
	f->agent->joins = TRUE;
	heard(f, "Book a table");
	old = f->agent->turn;
	heard(f, "For four");
	assert_log(f, "submit 1 [Caller]: Book a table|interrupt 1 BARGE_IN|"
				  "join 1>3 [Caller]: For four");
	g_assert_cmpint(STATE(f), ==, AI_VOICE_THINKING);
	/* late words and a late end under the old number are nobody's */
	ai_voice_responder_emit_text(AI_VOICE_RESPONDER(f->agent), old, "For two! ");
	finish(f, old);
	g_assert_cmpint(STATE(f), ==, AI_VOICE_THINKING);
	text(f, "Booked for four.");
	finish(f, 3);
	assert_said(f, "Booked for four.");
	g_assert_cmpint(STATE(f), ==, AI_VOICE_LISTENING);
}
/* "Stop" is a different thing from talking over, and nothing said before it
 * is answered after it -- even by an agent that finishes on the spot. */
static void
test_stop_command(Fixture *f, gconstpointer data)
{
	g_object_set(f->session, "voice-commands", TRUE, NULL);
	heard(f, "Read the news");
	heard(f, "And the weather");
	f->agent->finish_on_interrupt = TRUE;
	heard(f, "Stop");
	assert_log(f, "submit 1 [Caller]: Read the news|interrupt 1 BARGE_IN|"
				  "join 1>3 [Caller]: And the weather|interrupt 1 COMMAND");
	g_assert_cmpint(STATE(f), ==, AI_VOICE_LISTENING);
	assert_said(f, "");
}
/* A cough: sound with no words in it. */
static void
test_cough_while_thinking(Fixture *f, gconstpointer data)
{
	gboolean confirm = GPOINTER_TO_INT(data);
	g_object_set(f->session, "thinking-barge-in-confirm", confirm, NULL);
	heard(f, "Think hard");
	heard(f, "[cough]");
	if (!confirm) {
		assert_log(f, "submit 1 [Caller]: Think hard|interrupt 1 BARGE_IN");
		return;
	}
	assert_log(f, "submit 1 [Caller]: Think hard");
	g_assert_cmpint(STATE(f), ==, AI_VOICE_THINKING);
	text(f, "Done.");
	finish(f, 1);
	assert_said(f, "Done.");
	/* words still interrupt */
	heard(f, "Again");
	sound(f);
	g_signal_emit_by_name(f->stt, "transcript", "caller", "wait", FALSE);
	g_assert_cmpstr(g_ptr_array_index(f->agent->log, f->agent->log->len - 1), ==,
					"interrupt 2 BARGE_IN");
}
/* The turn is over but its last words are still playing. */
static void
test_cut_off_after_finish(Fixture *f, gconstpointer data)
{
	heard(f, "Hello");
	f->tts->hold_after = 1;
	text(f, "Good morning to you!");
	finish(f, 1);
	heard(f, "Never mind that");
	assert_log(f, "submit 1 [Caller]: Hello|interrupt 1 BARGE_IN");
	release_held(f);
	g_assert_cmpstr(g_ptr_array_index(f->agent->log, 2), ==,
					"submit 3 [Caller]: Never mind that");
}
/* A line of the session's own being talked over is not the agent's turn. */
static void
test_notice_is_not_a_turn(Fixture *f, gconstpointer data)
{
	heard(f, "Hello");
	text(f, "Hi.");
	finish(f, 1);
	f->tts->hold_after = 2;
	ai_voice_session_say(f->session, "One minute left.");
	heard(f, "Thanks for that");
	assert_log(f, "submit 1 [Caller]: Hello|spoken 1 Hi.");
}
static void
test_deadline(Fixture *f, gconstpointer data)
{
	gint64 limit = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	g_object_set(f->session, "turn-deadline-ms", 5, "deadline-message", "Too slow.", NULL);
	heard(f, "Hello");
	while (f->tts->texts->len == 0 && g_get_monotonic_time() < limit)
		g_main_context_iteration(NULL, TRUE);
	drain();
	assert_said(f, "Too slow.");
	assert_log(f, "submit 1 [Caller]: Hello|interrupt 1 DEADLINE");
}
static void
test_runaway(Fixture *f, gconstpointer data)
{
	g_object_set(f->session, "repeat-limit", 1, "repeat-message", "", NULL);
	heard(f, "Hello");
	text(f, "Again! Again! Again! ");
	assert_said(f, "Again!");
	g_assert_cmpstr(g_ptr_array_index(f->agent->log, 1), ==, "interrupt 1 RUNAWAY");
}
/* A notice is a turn, once, behind the one under way. */
static void
test_notice(Fixture *f, gconstpointer data)
{
	heard(f, "Hello");
	ai_voice_responder_emit_notice(AI_VOICE_RESPONDER(f->agent), "[Note]: done");
	ai_voice_responder_emit_notice(AI_VOICE_RESPONDER(f->agent), "[Note]: done");
	drain();
	g_assert_cmpuint(f->agent->log->len, ==, 1);
	finish(f, 1);
	finish(f, 1);
	assert_log(f, "submit 1 [Caller]: Hello|submit 2 [Note]: done");
	finish(f, 2);
	g_assert_cmpuint(f->agent->log->len, ==, 2);
}
/* Stopping mid-reply tells the agent, then is deaf to it. */
static void
test_stop_mid_reply(Fixture *f, gconstpointer data)
{
	heard(f, "Hello");
	f->tts->hold_after = 1;
	text(f, "Well now! ");
	ai_voice_session_stop(f->session);
	assert_log(f, "submit 1 [Caller]: Hello|interrupt 1 SHUTDOWN");
	g_assert_true(f->agent->stopped);
	text(f, "Still here! ");
	finish(f, 1);
	assert_said(f, "Well now!");
}
/* The default is still a conversation, and still trims. */
static void
test_default_responder(void)
{
	g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
	g_autoptr(AiConversation) conversation = ai_conversation_new(G_OBJECT(provider));
	g_autoptr(GObject) transport = g_object_new(test_transport_get_type(), NULL);
	g_autoptr(GObject) stt = g_object_new(test_recognizer_get_type(), NULL);
	g_autoptr(GObject) tts = g_object_new(test_synthesizer_get_type(), NULL);
	g_autoptr(GObject) vad = g_object_new(test_activity_get_type(), NULL);
	g_autoptr(AiVoiceSession) session = ai_voice_session_new(
		AI_AUDIO_TRANSPORT(transport), AI_SPEECH_RECOGNIZER(stt), AI_SPEECH_SYNTHESIZER(tts),
		AI_VOICE_ACTIVITY(vad), conversation);
	g_autoptr(AiVoiceResponder) responder = NULL;
	guint trim = 0;
	gboolean confirm = TRUE;
	g_object_set(session, "trim-tool-results-after", 7, NULL);
	g_object_get(session, "responder", &responder, "thinking-barge-in-confirm", &confirm, NULL);
	g_assert_true(AI_IS_CONVERSATION_RESPONDER(responder));
	g_assert_false(confirm);
	g_object_get(responder, "trim-tool-results-after", &trim, NULL);
	g_assert_cmpuint(trim, ==, 7);
	ai_voice_session_stop(session);
	/* a stopped responder is deaf, not broken */
	ai_voice_responder_submit(responder, 9, "hello");
	ai_voice_responder_stop(responder);
	drain();
}
/* The least a responder can be. */
static void
test_bare_interface(void)
{
	g_autoptr(GObject) bare = g_object_new(test_responder_get_type(), NULL);
	AiVoiceResponderInterface *iface = AI_VOICE_RESPONDER_GET_IFACE(bare);
	AiVoiceResponderInterface saved = *iface;
	guint finished = 0;
	g_signal_connect_swapped(bare, "finished", G_CALLBACK(g_atomic_int_inc), &finished);
	iface->submit = NULL;
	iface->join = NULL;
	iface->spoken = NULL;
	iface->interrupt = NULL;
	iface->stop = NULL;
	ai_voice_responder_submit(AI_VOICE_RESPONDER(bare), 1, "hello");
	g_assert_cmpuint(finished, ==, 1);
	g_assert_false(ai_voice_responder_join(AI_VOICE_RESPONDER(bare), 1, 2, "hello"));
	ai_voice_responder_spoken(AI_VOICE_RESPONDER(bare), 1, "hello");
	ai_voice_responder_interrupt(AI_VOICE_RESPONDER(bare), 1, AI_VOICE_INTERRUPT_ERROR);
	ai_voice_responder_stop(AI_VOICE_RESPONDER(bare));
	*iface = saved;
}

#define CASE(path, func, data) \
	g_test_add("/voice/responder/" path, Fixture, data, setup, func, teardown)
/* The greeting is talked over while a slow voice is still making it: the
 * caller's words go to the agent then, and not when it has been made
 * (VENTURE #1072). */
static void
test_slow_greeting(Fixture *f, gconstpointer data)
{
	static const gchar *const files[] = {"model.onnx", "voices.bin", "tokens.txt",
										 "lexicon.txt"};
	g_autofree gchar *dir = g_dir_make_tmp("ai-slow-voice-XXXXXX", NULL);
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *here = g_path_get_dirname(self);
	g_autofree gchar *library = g_build_filename(here, "libfake-sherpa.so", NULL);
	g_autoptr(GError) error = NULL;
	AiSherpaSynthesizer *tts;
	AiVoiceSession *session;
	gint *held;
	guint i;
	for (i = 0; i < G_N_ELEMENTS(files); i++) {
		g_autofree gchar *path = g_build_filename(dir, files[i], NULL);
		g_assert_true(g_file_set_contents(path, "", 0, NULL));
	}
	g_setenv("AI_SHERPA_LIBRARY", library, TRUE);
	tts = ai_sherpa_synthesizer_new(dir, &error);
	g_assert_no_error(error);
	held = dlsym(dlopen(library, RTLD_NOW), "fake_held");
	g_assert_nonnull(held);
	session = ai_voice_session_new_with_responder(
		AI_AUDIO_TRANSPORT(f->transport), AI_SPEECH_RECOGNIZER(f->stt),
		AI_SPEECH_SYNTHESIZER(tts), AI_VOICE_ACTIVITY(f->vad), AI_VOICE_RESPONDER(f->agent));
	/* the fixture's own hears nothing of this */
	ai_voice_session_stop(f->session);
	g_object_set(session, "barge-in-ms", 10, NULL);
	g_signal_emit_by_name(f->transport, "participant-joined", "caller", "Caller");
	ai_voice_session_say(session, "held, a long greeting.");
	while (g_atomic_int_get(held) == 0)
		g_usleep(500);
	heard(f, "Hello?");
	assert_log(f, "submit 2 [Caller]: Hello?");
	g_assert_cmpint(g_atomic_int_get(held), ==, 1); /* still at it */
	g_atomic_int_set(held, 0);
	ai_voice_session_stop(session);
	g_object_add_weak_pointer(G_OBJECT(tts), (gpointer *)&tts);
	g_object_unref(tts);
	g_object_unref(session);
	while (tts != NULL)
		g_main_context_iteration(NULL, TRUE);
	for (i = 0; i < G_N_ELEMENTS(files); i++) {
		g_autofree gchar *path = g_build_filename(dir, files[i], NULL);
		g_remove(path);
	}
	g_rmdir(dir);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	CASE("streams", test_streams, NULL);
	CASE("whole-reply", test_whole_reply, NULL);
	CASE("failure-is-said", test_failure_is_said, NULL);
	CASE("barge-in-waits", test_barge_in_waits, NULL);
	CASE("barge-in-joins", test_barge_in_joins, NULL);
	CASE("stop-command", test_stop_command, NULL);
	CASE("cough-while-thinking", test_cough_while_thinking, GINT_TO_POINTER(TRUE));
	CASE("cough-without-confirm", test_cough_while_thinking, GINT_TO_POINTER(FALSE));
	CASE("cut-off-after-finish", test_cut_off_after_finish, NULL);
	CASE("notice-is-not-a-turn", test_notice_is_not_a_turn, NULL);
	CASE("deadline", test_deadline, NULL);
	CASE("runaway", test_runaway, NULL);
	CASE("notice", test_notice, NULL);
	CASE("stop-mid-reply", test_stop_mid_reply, NULL);
	CASE("slow-greeting", test_slow_greeting, NULL);
	g_test_add_func("/voice/responder/default", test_default_responder);
	g_test_add_func("/voice/responder/bare-interface", test_bare_interface);
	return g_test_run();
}
