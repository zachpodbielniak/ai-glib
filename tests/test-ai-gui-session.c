/*
 * test-ai-gui-session.c - The ai-gui session model and its store
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * These link gui/ai-gui-session.c and gui/ai-gui-session-store.c
 * directly, without GTK. That is possible because neither of them
 * includes a toolkit header, and it is the reason they do not: a suite
 * that needed a display would pass or fail by whose machine ran it,
 * exactly as one reading the developer's real ~/.claude would.
 *
 * HOME and the working directory are sandboxed here for the same
 * reason. The harness layer scans both.
 */

#include <glib.h>
#include <glib/gstdio.h>

#include <ai-glib.h>

#include "ai-gui-session-store.h"
#include "ai-gui-util.h"
#include "ai-gui-work.h"

typedef struct
{
	gchar *home;
	gchar *sessions;
	gchar *registry;
	gchar *cwd;
	gchar *original_cwd;
} Fixture;

static AiGuiOptions *
fixture_options(Fixture *fixture)
{
	AiGuiOptions *options = g_new0(AiGuiOptions, 1);

	options->provider = g_strdup("ollama");
	options->working_directory = g_strdup(fixture->cwd);
	options->max_tokens = 2048;
	options->stream = TRUE;
	options->expand = TRUE;
	options->agents = FALSE;

	return options;
}

/* Until @condition or ten seconds. */
#define WAIT_FOR(condition) G_STMT_START { \
	gint64 wait_until_ = g_get_monotonic_time() + 10 * G_USEC_PER_SEC; \
	while (!(condition) && g_get_monotonic_time() < wait_until_) \
		g_main_context_iteration(NULL, FALSE); \
	g_assert_cmpint(g_get_monotonic_time(), <, wait_until_); \
} G_STMT_END

static void
flag_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
}

/* A session that answers from a mock. */
static AiGuiSession *
mock_session(Fixture *fixture, AiMockProvider **out_mock)
{
	g_autoptr(AiGuiOptions) options = fixture_options(fixture);
	g_autoptr(GError) error = NULL;
	AiGuiSession *session = ai_gui_session_new(options, "ollama", NULL, &error);
	AiMockProvider *mock = ai_mock_provider_new();

	g_assert_no_error(error);
	ai_gui_session_set_work_directory(session, fixture->registry);
	g_assert_true(ai_conversation_set_provider(ai_gui_session_get_conversation(session), G_OBJECT(mock), &error));
	g_assert_no_error(error);
	if (out_mock != NULL)
		*out_mock = mock;
	else
		g_object_unref(mock);
	return session;
}

static void
say(AiGuiSession *session, const gchar *text)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(ai_gui_session_send(session, text, NULL, &error));
	g_assert_no_error(error);
	WAIT_FOR(!ai_gui_session_get_busy(session));
}

static void
on_loaded(AiGuiSessionStore *store, guint n, gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
}

/* What the next start of the application finds. */
static AiGuiSessionStore *
load_store(Fixture *fixture)
{
	g_autoptr(AiGuiOptions) options = fixture_options(fixture);
	AiGuiSessionStore *store = ai_gui_session_store_new(fixture->sessions);
	gboolean loaded = FALSE;

	g_signal_connect(store, "loaded", G_CALLBACK(on_loaded), &loaded);
	ai_gui_session_store_load(store, options);
	WAIT_FOR(loaded);
	g_signal_handlers_disconnect_by_func(store, G_CALLBACK(on_loaded), &loaded);
	return store;
}

static void
close_store(AiGuiSessionStore *store)
{
	gboolean done = FALSE;

	ai_gui_session_store_close_async(store, 2000, flag_done, &done);
	WAIT_FOR(done);
}

static void
open_session(AiGuiSessionStore *store, AiGuiSession *session)
{
	gboolean done = FALSE;

	ai_gui_session_open_async(session, ai_gui_session_store_get_threads(store), NULL, flag_done, &done);
	WAIT_FOR(done);
	g_assert_true(ai_gui_session_get_open(session));
}

static void
fixture_set_up(
	Fixture       *fixture,
	gconstpointer  data
){
	fixture->original_cwd = g_get_current_dir();
	fixture->home = g_dir_make_tmp("ai-gui-test-XXXXXX", NULL);
	g_assert_nonnull(fixture->home);

	fixture->sessions = g_build_filename(fixture->home, "sessions", NULL);
	fixture->registry = g_build_filename(fixture->home, "registry", NULL);
	fixture->cwd = g_build_filename(fixture->home, "project", NULL);
	g_assert_cmpint(g_mkdir_with_parents(fixture->cwd, 0700), ==, 0);

	g_setenv("HOME", fixture->home, TRUE);
	g_setenv("XDG_DATA_HOME", fixture->home, TRUE);
	g_setenv("XDG_CONFIG_HOME", fixture->home, TRUE);
	g_setenv("XDG_STATE_HOME", fixture->home, TRUE);
	g_setenv("XDG_CACHE_HOME", fixture->home, TRUE);
	g_setenv("GIT_CONFIG_GLOBAL", "/dev/null", TRUE);
	g_assert_cmpint(g_chdir(fixture->cwd), ==, 0);
}

static void
fixture_tear_down(
	Fixture       *fixture,
	gconstpointer  data
){
	g_autofree gchar *remove = g_strdup_printf("rm -rf '%s'", fixture->home);

	/* what the session still had running finds nobody, and ends */
	while (g_main_context_iteration(NULL, FALSE));
	g_chdir(fixture->original_cwd);
	g_spawn_command_line_sync(remove, NULL, NULL, NULL, NULL);

	g_free(fixture->original_cwd);
	g_free(fixture->home);
	g_free(fixture->sessions);
	g_free(fixture->registry);
	g_free(fixture->cwd);
}

/* ---------------------------------------------------------------- */

static void
test_session_basics(
	Fixture       *fixture,
	gconstpointer  data
){
	g_autoptr(AiGuiOptions) options = fixture_options(fixture);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiSession) session = NULL;

	session = ai_gui_session_new(options, "ollama", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(session);

	g_assert_nonnull(ai_gui_session_get_id(session));
	g_assert_nonnull(ai_gui_session_get_conversation(session));
	g_assert_nonnull(ai_gui_session_get_transcript(session));
	g_assert_nonnull(ai_gui_session_get_completion(session));
	g_assert_nonnull(ai_gui_session_get_commands(session));
	g_assert_false(ai_gui_session_get_busy(session));
	g_assert_cmpuint(ai_gui_session_get_queued(session), ==, 0);
	g_assert_cmpstr(ai_gui_session_get_working_directory(session), ==,
	                fixture->cwd);

	/* A name somebody typed survives; the automatic one would not. */
	ai_gui_session_set_title(session, "Deploy notes");
	g_assert_cmpstr(ai_gui_session_get_title(session), ==, "Deploy notes");
}

/*
 * The saved provider must be the factory's name, not the display name:
 * "Claude Code" opens the default provider, silently.
 */
static void
test_session_provider_is_canonical(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiOptions) options = fixture_options(fixture);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiSession) session = ai_gui_session_new(options, "claude-code", NULL, &error);

	g_assert_no_error(error);
	ai_gui_session_sync_thread(session);
	g_assert_cmpstr(ai_thread_get_field(ai_gui_session_get_thread(session), "provider"), ==, "claude-code");
	g_assert_cmpstr(ai_gui_session_get_provider_name(session), ==, "Claude Code");
	g_assert_cmpstr(ai_gui_provider_label("no-such-thing"), ==, "no-such-thing");
}

/*
 * What was said, what was not sent and what was queued are there after the
 * application was closed and opened again, as they were.
 */
static void
test_round_trip(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSessionStore) store = ai_gui_session_store_new(fixture->sessions);
	g_autoptr(AiGuiSessionStore) again = NULL;
	g_autoptr(AiGuiSession) session = NULL;
	g_autoptr(AiMockProvider) mock = NULL;
	g_autofree gchar *id = NULL;
	AiGuiSession *restored;
	AiTranscript *transcript;
	AiViewBlock *first;
	gint cursor = 0;

	session = mock_session(fixture, &mock);
	ai_mock_provider_push_text(mock, "Forty-two.");
	ai_gui_session_store_add(store, session);
	say(session, "> what is it?");
	ai_gui_session_set_draft(session, "and why", 4, NULL);
	ai_prompt_queue_set_paused(ai_gui_session_get_queue(session), TRUE);
	g_assert_true(ai_gui_session_send(session, "queued one", NULL, NULL));
	ai_gui_session_set_lifecycle(session, AI_THREAD_PINNED, 0);
	id = g_strdup(ai_gui_session_get_id(session));
	close_store(store);
	g_assert_false(ai_gui_session_get_open(session));

	again = load_store(fixture);
	g_assert_cmpuint(ai_gui_session_store_get_n_sessions(again), ==, 1);
	restored = ai_gui_session_store_lookup(again, id);
	g_assert_nonnull(restored);
	/* a row, and nothing that runs */
	g_assert_false(ai_gui_session_get_open(restored));
	g_assert_null(ai_gui_session_get_conversation(restored));
	g_assert_true(ai_gui_session_get_pinned(restored));
	g_assert_cmpstr(ai_gui_session_get_field(restored, "preview"), !=, NULL);

	ai_thread_set_field(ai_gui_session_get_thread(restored), "provider", "ollama");
	open_session(again, restored);
	transcript = ai_gui_session_get_transcript(restored);
	first = ai_transcript_get_block(transcript, 0);
	g_assert_true(AI_IS_VIEW_TURN_BLOCK(first));
	/* the words, not the drawing of them: no "> " more each time */
	g_assert_cmpstr(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(first)), ==, "> what is it?");
	g_assert_cmpstr(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(ai_transcript_get_block(transcript, 1))),
		==, "Forty-two.");
	g_assert_cmpstr(ai_gui_session_get_draft(restored, &cursor, NULL), ==, "and why");
	g_assert_cmpint(cursor, ==, 4);
	g_assert_cmpuint(ai_gui_session_get_queued(restored), ==, 1);
	/* the turn it waited for ended with the program that held it */
	g_assert_true(ai_prompt_queue_get_paused(ai_gui_session_get_queue(restored)));
	close_store(again);
	g_assert_cmpuint(ai_thread_get_n_messages(ai_gui_session_get_thread(restored)), ==, 2);
}

/* Looking at a new conversation and leaving is nothing to keep. */
static void
test_blank_is_not_saved(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSessionStore) store = ai_gui_session_store_new(fixture->sessions);
	g_autoptr(AiGuiSessionStore) again = NULL;
	g_autoptr(AiGuiSession) blank = mock_session(fixture, NULL);
	g_autoptr(AiGuiSession) named = mock_session(fixture, NULL);

	ai_gui_session_store_add(store, blank);
	ai_gui_session_store_add(store, named);
	ai_gui_session_set_title(named, "Kept");
	close_store(store);
	again = load_store(fixture);
	g_assert_cmpuint(ai_gui_session_store_get_n_sessions(again), ==, 1);
	g_assert_cmpstr(ai_gui_session_get_title(ai_gui_session_store_get(again, 0)), ==, "Kept");
}

/* One unreadable file hides itself and nothing else. */
static void
test_store_skips_bad_files(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSessionStore) store = ai_gui_session_store_new(fixture->sessions);
	g_autoptr(AiGuiSessionStore) again = NULL;
	g_autoptr(AiGuiSession) session = mock_session(fixture, NULL);
	g_autofree gchar *bad = g_build_filename(fixture->sessions, "9b2f4c1e-0000-4000-8000-000000000000.json", NULL);

	ai_gui_session_store_add(store, session);
	ai_gui_session_set_title(session, "Good");
	close_store(store);
	g_assert_true(g_file_set_contents(bad, "{ not json", -1, NULL));
	again = load_store(fixture);
	g_assert_cmpuint(ai_gui_session_store_get_n_sessions(again), >=, 1);
	g_assert_nonnull(ai_gui_session_store_lookup(again, ai_gui_session_get_id(session)));
}

/* Removed is out of the list and the next start, until it is undone. */
static void
test_store_remove_and_undo(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSessionStore) store = NULL;
	g_autoptr(AiGuiSession) session = mock_session(fixture, NULL);
	g_autofree gchar *id = g_strdup(ai_gui_session_get_id(session));
	g_autofree gchar *record = g_strdup_printf("%s/%s.json", fixture->sessions, id);

	store = load_store(fixture);
	g_assert_false(ai_gui_session_store_undo_remove(store));
	ai_gui_session_store_add(store, session);
	ai_gui_session_set_title(session, "Going");
	WAIT_FOR(g_file_test(record, G_FILE_TEST_EXISTS));
	g_assert_true(ai_gui_session_store_remove(store, session));
	g_assert_cmpuint(ai_gui_session_store_get_n_sessions(store), ==, 0);
	WAIT_FOR(!g_file_test(record, G_FILE_TEST_EXISTS));
	g_assert_true(ai_gui_session_store_undo_remove(store));
	WAIT_FOR(ai_gui_session_store_lookup(store, id) != NULL);
	g_assert_cmpstr(ai_gui_session_get_title(ai_gui_session_store_lookup(store, id)), ==, "Going");
	close_store(store);
}

typedef struct
{
	guint position;
	guint removed;
	guint added;
	guint calls;
} Change;

static void
on_items_changed(GListModel *model, guint position, guint removed, guint added, gpointer user_data)
{
	Change *change = user_data;

	change->position = position;
	change->removed = removed;
	change->added = added;
	change->calls++;
}

static void
test_store_is_a_list_model(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSessionStore) store = ai_gui_session_store_new(fixture->sessions);
	g_autoptr(AiGuiSession) first = mock_session(fixture, NULL);
	g_autoptr(AiGuiSession) second = mock_session(fixture, NULL);
	g_autoptr(GObject) item = NULL;
	Change change = { 0, 0, 0, 0 };
	guint position = 9;

	g_signal_connect(store, "items-changed", G_CALLBACK(on_items_changed), &change);
	ai_gui_session_store_add(store, first);
	ai_gui_session_store_add(store, second);
	g_assert_cmpuint(change.calls, ==, 2);
	g_assert_cmpuint(change.added, ==, 1);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(store)), ==, 2);
	item = g_list_model_get_item(G_LIST_MODEL(store), 0);
	g_assert_true(item == G_OBJECT(second));
	g_assert_true(ai_gui_session_store_find(store, first, &position));
	g_assert_cmpuint(position, ==, 1);
	g_assert_true(g_list_model_get_item_type(G_LIST_MODEL(store)) == AI_GUI_TYPE_SESSION);
	ai_gui_session_store_remove(store, first);
	g_assert_cmpuint(change.removed, ==, 1);
	g_assert_cmpuint(change.position, ==, 1);
	close_store(store);
}

/* Who needs the person, and in what order. */
static void
test_next_waiting(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSessionStore) store = ai_gui_session_store_new(fixture->sessions);
	g_autoptr(AiGuiSession) done = mock_session(fixture, NULL);
	g_autoptr(AiGuiSession) failed = mock_session(fixture, NULL);
	g_autoptr(AiGuiSession) here = mock_session(fixture, NULL);

	ai_gui_session_store_add(store, done);
	ai_gui_session_store_add(store, failed);
	ai_gui_session_store_add(store, here);
	g_assert_null(ai_gui_session_store_next_waiting(store, here));
	ai_gui_session_mark_unread(done);
	g_assert_true(ai_gui_session_store_next_waiting(store, here) == done);
	ai_thread_set_field(ai_gui_session_get_thread(failed), "status", "ERROR");
	ai_gui_session_mark_unread(failed);
	g_assert_cmpint(ai_gui_session_get_state(failed), ==, AI_GUI_SESSION_FAILED);
	g_assert_true(ai_gui_session_store_next_waiting(store, here) == failed);
	ai_gui_session_mark_seen(failed);
	g_assert_true(ai_gui_session_store_next_waiting(store, here) == done);
	ai_gui_session_set_lifecycle(done, AI_THREAD_ARCHIVED, 0);
	g_assert_null(ai_gui_session_store_next_waiting(store, here));
	close_store(store);
}

/* Put away and brought back, one step. */
static void
test_lifecycle(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSession) session = mock_session(fixture, NULL);
	gint64 now = g_get_real_time();

	g_assert_cmpint(ai_gui_session_get_lifecycle(session), ==, AI_THREAD_ACTIVE);
	ai_gui_session_set_lifecycle(session, AI_THREAD_ARCHIVED, 0);
	g_assert_cmpint(ai_gui_session_get_lifecycle(session), ==, AI_THREAD_ARCHIVED);
	g_assert_true(ai_gui_session_undo_lifecycle(session));
	g_assert_cmpint(ai_gui_session_get_lifecycle(session), ==, AI_THREAD_ACTIVE);
	g_assert_false(ai_gui_session_undo_lifecycle(session));
	ai_gui_session_set_lifecycle(session, AI_THREAD_SNOOZED, now + (gint64)3600 * G_USEC_PER_SEC);
	g_assert_cmpint(ai_gui_session_get_lifecycle(session), ==, AI_THREAD_SNOOZED);
	ai_gui_session_set_pinned(session, TRUE);
	g_assert_true(ai_gui_session_get_pinned(session));
}

static void
run_git(Fixture *fixture, const gchar *arguments)
{
	g_autofree gchar *line = g_strdup_printf(
		"git -C '%s' -c user.name=t -c user.email=t@example.org %s", fixture->cwd, arguments);
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	gint status = 0;

	g_assert_true(g_spawn_command_line_sync(line, &out, &err, &status, NULL));
	g_assert_cmpint(status, ==, 0);
}

/* A snapshot before and after every turn, filed under the thread's id,
 * which is the dashboard record's as well: a restore would otherwise take
 * its own session for somebody else's. */
static void
test_checkpoints(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *file = g_build_filename(fixture->cwd, "a.txt", NULL);
	g_autoptr(AiGuiSession) session = NULL;
	g_autoptr(AiMockProvider) mock = NULL;
	g_autoptr(AiCheckpoint) before = NULL;
	g_autoptr(AiCheckpoint) after = NULL;
	g_autoptr(GError) error = NULL;
	AiCheckpointStore *store;

	g_assert_true(g_file_set_contents(file, "one\n", -1, NULL));
	run_git(fixture, "init -q");
	run_git(fixture, "add a.txt");
	run_git(fixture, "commit -qm first");
	session = mock_session(fixture, &mock);
	ai_mock_provider_push_text(mock, "done");
	WAIT_FOR(ai_gui_session_get_field(session, "branch") != NULL);
	g_assert_cmpstr(ai_work_session_get_id(ai_gui_session_get_work(session)), ==, ai_gui_session_get_id(session));
	say(session, "change it");
	store = ai_gui_session_get_checkpoints(session);
	g_assert_nonnull(store);
	before = ai_checkpoint_store_get_for_turn(store, 1, AI_CHECKPOINT_BEFORE_TURN, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(before);
	WAIT_FOR((after = ai_checkpoint_store_get_for_turn(store, 1, AI_CHECKPOINT_AFTER_TURN, NULL, NULL)) != NULL);
	g_assert_cmpuint(ai_thread_get_n_checkpoints(ai_gui_session_get_thread(session)), ==, 1);
}

/* Outside a repository there are none, and no line about it. */
static void
test_no_checkpoints(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiMockProvider) mock = NULL;
	g_autoptr(AiGuiSession) session = mock_session(fixture, &mock);

	ai_mock_provider_push_text(mock, "hello");
	say(session, "hi");
	g_assert_null(ai_gui_session_get_checkpoints(session));
	g_assert_cmpuint(ai_transcript_get_n_blocks(ai_gui_session_get_transcript(session)), ==, 2);
}

/* A new conversation from this one: its words, a name that says so, and
 * nothing of it written into the first. */
static void
test_fork(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiMockProvider) mock = NULL;
	g_autoptr(AiGuiSession) session = mock_session(fixture, &mock);
	g_autoptr(AiGuiSession) fork = NULL;

	ai_mock_provider_push_text(mock, "first answer");
	ai_mock_provider_push_text(mock, "second answer");
	say(session, "first");
	say(session, "second");
	fork = ai_gui_session_fork(session, 2, 2);
	g_assert_false(ai_gui_session_get_open(fork));
	g_assert_cmpstr(ai_gui_session_get_id(fork), !=, ai_gui_session_get_id(session));
	g_assert_cmpstr(ai_gui_session_get_field(fork, "parent"), ==, ai_gui_session_get_id(session));
	g_assert_cmpuint(ai_thread_get_n_messages(ai_gui_session_get_thread(fork)), ==, 2);
	g_assert_cmpuint(ai_thread_get_n_messages(ai_gui_session_get_thread(session)), ==, 4);
}

static void
on_notice(AiGuiSession *session, const gchar *text, gpointer user_data)
{
	gchar **notice = user_data;

	g_free(*notice);
	*notice = g_strdup(text);
}

/* What an engine cannot take in the middle of a turn is queued, and the
 * person is told. */
static void
test_steer_falls_back(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSession) session = mock_session(fixture, NULL);
	g_autofree gchar *notice = NULL;

	g_signal_connect(session, "notice", G_CALLBACK(on_notice), &notice);
	g_assert_false(ai_gui_session_can_steer(session));
	ai_prompt_queue_set_paused(ai_gui_session_get_queue(session), TRUE);
	ai_gui_session_steer(session, "also this");
	g_assert_cmpuint(ai_gui_session_get_queued(session), ==, 1);
	g_assert_nonnull(notice);
	g_assert_nonnull(strstr(notice, "queued"));
}

/* ---- Interactions ---- */

typedef struct
{
	AiInteraction     *interaction;
	AiGuiSession      *session;
	AiGuiSessionStore *store;
	AiGuiSession      *elsewhere;
	guint             *ran;
} Asked;

/* A local tool's request is waited for in a loop inside the turn's own
 * callback, so the person answers from that loop and not from the test. */
static gboolean
answer_it(gpointer user_data)
{
	Asked *asked = user_data;
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(ai_gui_session_get_state(asked->session), ==, AI_GUI_SESSION_WAITING);
	g_assert_true(ai_gui_session_store_next_waiting(asked->store, asked->elsewhere) == asked->session);
	g_assert_cmpuint(*asked->ran, ==, 0);
	g_assert_true(ai_interaction_allow(asked->interaction, AI_INTERACTION_CHOICE_ALLOW_ONCE, &error));
	g_assert_no_error(error);
	return G_SOURCE_REMOVE;
}

static gboolean
take_interaction(AiGuiSession *session, AiInteraction *interaction, gpointer user_data)
{
	Asked *asked = user_data;

	asked->session = session;
	g_set_object(&asked->interaction, interaction);
	g_timeout_add(50, answer_it, asked);
	return TRUE;
}

static gchar *
on_dangerous_tool(AiToolUse *use, GCancellable *cancellable, GError **error, gpointer user_data)
{
	(*(guint *)user_data)++;
	return g_strdup("ran");
}

/* A local tool's request goes to the one queue, the session says that it
 * waits, and nothing has run before the answer. */
static void
test_interaction(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiSessionStore) store = ai_gui_session_store_new(fixture->sessions);
	g_autoptr(AiMockProvider) mock = NULL;
	g_autoptr(AiGuiSession) session = mock_session(fixture, &mock);
	g_autoptr(AiGuiSession) other = mock_session(fixture, NULL);
	g_autoptr(AiTool) tool = ai_tool_new("dangerous", "Does something");
	g_autoptr(GError) error = NULL;
	guint ran = 0;
	Asked asked = { NULL, NULL, store, other, NULL };

	asked.ran = &ran;

	ai_gui_session_store_add(store, other);
	ai_gui_session_store_add(store, session);
	ai_gui_session_store_set_interaction_func(store, take_interaction, &asked);
	ai_conversation_set_local_tools(ai_gui_session_get_conversation(session), TRUE);
	ai_tool_executor_register_callback(ai_conversation_get_executor(ai_gui_session_get_conversation(session)),
		tool, on_dangerous_tool, &ran, NULL);
	ai_gui_session_set_access_mode(session, AI_PERMISSION_MODE_SUPERVISED, NULL);
	ai_mock_provider_push_tool_use(mock, "dangerous", NULL);
	ai_mock_provider_push_text(mock, "finished");
	g_assert_true(ai_gui_session_send(session, "do it", NULL, &error));
	g_assert_no_error(error);
	WAIT_FOR(!ai_gui_session_get_busy(session));
	g_assert_true(asked.session == session);
	g_assert_cmpuint(ran, ==, 1);
	g_assert_cmpint(ai_gui_session_get_state(session), ==, AI_GUI_SESSION_IDLE);
	g_clear_object(&asked.interaction);
	close_store(store);
}

/* ---- The loop ---- */

typedef struct
{
	gint64 last;
	gint64 longest;
} Beat;

static gboolean
on_beat(gpointer user_data)
{
	Beat *beat = user_data;
	gint64 now = g_get_monotonic_time();

	beat->longest = MAX(beat->longest, now - beat->last);
	beat->last = now;
	return G_SOURCE_CONTINUE;
}

/* Reading five hundred records and opening one does not hold the loop. */
static void
test_loading_keeps_beating(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiThreadStore) threads = ai_thread_store_new(fixture->sessions);
	g_autoptr(AiGuiSessionStore) store = NULL;
	Beat beat = { 0, 0 };
	guint source;
	guint i;

	for (i = 0; i < 500; i++)
	{
		g_autoptr(AiThread) thread = ai_thread_new(NULL);

		ai_thread_set_field(thread, "provider", "ollama");
		ai_thread_set_field(thread, "title", "one of many");
		ai_thread_append_text_block(thread, AI_VIEW_BLOCK_TURN, "hello", g_get_real_time());
		g_assert_true(ai_thread_store_save(threads, thread, NULL, NULL));
	}
	beat.last = g_get_monotonic_time();
	source = g_timeout_add(2, on_beat, &beat);
	store = load_store(fixture);
	g_assert_cmpuint(ai_gui_session_store_get_n_sessions(store), ==, 500);
	open_session(store, ai_gui_session_store_get(store, 250));
	g_source_remove(source);
	/* a worker may take as long as it likes; the loop may not */
	g_assert_cmpint(beat.longest, <, 400 * 1000);
	close_store(store);
}

/* ---- The dashboard ---- */

/*
 * Registration runs git, so it is asynchronous, and until it has answered
 * the working directory stands in for the project.
 */
static void
test_session_registers_with_the_dashboard(
	Fixture       *fixture,
	gconstpointer  data
){
	g_autoptr(AiGuiOptions) options = fixture_options(fixture);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiSession) session = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	AiWorkSession *work = NULL;
	gint64 deadline;

	session = ai_gui_session_new(options, "ollama", NULL, &error);
	g_assert_no_error(error);

	/*
	 * Set before the loop is ever iterated. The registration worker's
	 * completion callback is dispatched on the main context, so it
	 * cannot have run yet -- this is ordering, not a race.
	 */
	ai_gui_session_set_work_directory(session, fixture->registry);

	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while ((work = ai_gui_session_get_work(session)) == NULL &&
	       g_get_monotonic_time() < deadline)
	{
		g_main_context_iteration(NULL, FALSE);
	}

	g_assert_nonnull(work);

	ai_gui_session_publish_work(session);

	rows = ai_gui_work_list(fixture->registry, &error);
	g_assert_no_error(error);
	g_assert_nonnull(rows);
	g_assert_cmpuint(rows->len, ==, 1);

	{
		AiWorkSession *row = g_ptr_array_index(rows, 0);

		/* The canonical provider name, as everywhere else: the factory
		 * wants `ollama`, never the display name. */
		g_assert_cmpstr(ai_work_session_get_field(row, "provider"), ==,
		                "ollama");
		g_assert_cmpstr(ai_work_session_get_field(row, "directory"), ==,
		                fixture->cwd);
		g_assert_cmpstr(ai_work_session_get_field(row, "status"), ==, "IDLE");
		g_assert_true(ai_gui_work_is_live(row));
	}

	/* A normal exit keeps the metadata and drops liveness, so the row
	 * stays visible and resumable rather than vanishing. */
	ai_gui_session_release_work(session);
	g_clear_pointer(&rows, g_ptr_array_unref);

	rows = ai_gui_work_list(fixture->registry, NULL);
	g_assert_nonnull(rows);
	g_assert_cmpuint(rows->len, ==, 1);
	g_assert_false(ai_gui_work_is_live(g_ptr_array_index(rows, 0)));
}
static void
test_session_project_falls_back(
	Fixture       *fixture,
	gconstpointer  data
){
	g_autoptr(AiGuiOptions) options = fixture_options(fixture);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiSession) session = NULL;
	g_autofree gchar *elsewhere = NULL;

	session = ai_gui_session_new(options, "ollama", NULL, &error);
	g_assert_no_error(error);

	g_assert_cmpstr(ai_gui_session_get_project(session), ==, fixture->cwd);

	/* A /cd moves the row immediately rather than leaving it under the
	 * project it has just left for as long as git takes to answer. */
	elsewhere = g_build_filename(fixture->home, "other", NULL);
	g_assert_cmpint(g_mkdir_with_parents(elsewhere, 0700), ==, 0);
	ai_gui_session_set_working_directory(session, elsewhere);

	g_assert_cmpstr(ai_gui_session_get_project(session), ==, elsewhere);
}

/* The window's subtitle names the project first, with the library's label,
 * so the chat header, the sidebar heading and `ai project` agree. */
static void
test_session_subtitle(
	Fixture       *fixture,
	gconstpointer  data
){
	g_autoptr(AiGuiOptions) options = fixture_options(fixture);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiSession) session = NULL;
	g_autofree gchar *subtitle = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *expected = NULL;

	session = ai_gui_session_new(options, "ollama", NULL, &error);
	g_assert_no_error(error);

	label = ai_project_label_for_path(ai_gui_session_get_project(session));
	expected = g_strdup_printf("%s · %s · ", label,
		ai_gui_session_get_provider_name(session));
	subtitle = ai_gui_session_dup_subtitle(session);
	g_assert_true(g_str_has_prefix(subtitle, expected));
	g_assert_null(strchr(subtitle, '\n'));
}

static void
test_linked_work_round_trip(Fixture *fixture, gconstpointer data)
{
	static const gchar *url = "https://github.com/team/project/issues/9";
	g_autoptr(AiGuiSessionStore) store = ai_gui_session_store_new(fixture->sessions);
	g_autoptr(AiGuiSessionStore) again = NULL;
	g_autoptr(AiGuiSession) session = mock_session(fixture, NULL);
	g_autoptr(AiWorkSession) attached = NULL;
	g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
	g_autofree gchar *text = NULL;
	g_autofree gchar *stub = g_build_filename(fixture->home, "gh", NULL);
	g_autofree gchar *old_path = g_strdup(g_getenv("PATH"));
	g_autofree gchar *path = g_strconcat(fixture->home, ":", old_path, NULL);
	g_autoptr(GError) error = NULL;
	AiGuiSession *restored;

	ai_gui_session_store_add(store, session);
	g_assert_true(ai_work_session_add_link_full(ai_gui_session_get_work(session), url, "assigned", NULL));
	ai_gui_session_sync_thread(session);
	ai_thread_set_field(ai_gui_session_get_thread(session), "provider", "ollama");
	close_store(store);
	again = load_store(fixture);
	restored = ai_gui_session_store_lookup(again, ai_gui_session_get_id(session));
	g_assert_nonnull(restored);
	ai_thread_set_field(ai_gui_session_get_thread(restored), "provider", "ollama");
	ai_gui_session_set_work_directory(restored, fixture->registry);
	open_session(again, restored);
	/* there before git has said anything about the project */
	g_object_get(ai_gui_session_get_conversation(restored), "work-session", &attached, NULL);
	g_assert_nonnull(attached);
	g_assert_cmpstr(ai_work_session_get_link_relationship(attached, url), ==, "assigned");
	g_assert_true(g_file_set_contents(stub, "#!/bin/sh\nprintf '%s' '{\"title\":\"GUI_LINK_RESTORED\",\"state\":\"open\",\"body\":\"Linked description\",\"comments\":[]}'\n", -1, NULL));
	g_chmod(stub, 0700);
	g_setenv("PATH", path, TRUE);
	g_assert_true(ai_conversation_set_provider(ai_gui_session_get_conversation(restored), G_OBJECT(provider), &error));
	g_assert_no_error(error);
	say(restored, "Read the linked issue");
	g_assert_cmpuint(ai_mock_provider_get_call_count(provider), ==, 1);
	text = ai_message_get_text(g_list_last(ai_mock_provider_get_last_messages(provider))->data);
	g_assert_nonnull(strstr(text, "GUI_LINK_RESTORED"));
	g_assert_nonnull(strstr(text, url));
	g_setenv("PATH", old_path, TRUE);
	close_store(again);
}

/* ---- Helpers ---- */

static void
test_value_from_string(void)
{
	g_autoptr(AiOllamaClient) client = ai_ollama_client_new();
	GParamSpec *pspec;
	GValue value = G_VALUE_INIT;

	pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(client), "model");
	g_assert_nonnull(pspec);
	g_assert_true(ai_gui_value_from_string(&value, pspec, "llama3.2"));
	g_assert_cmpstr(g_value_get_string(&value), ==, "llama3.2");
	g_value_unset(&value);

	pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(client),
	                                     "max-tokens");
	g_assert_nonnull(pspec);
	g_assert_true(ai_gui_value_from_string(&value, pspec, "512"));
	g_assert_cmpint(g_value_get_int(&value), ==, 512);
	g_value_unset(&value);

	/* Trailing rubbish is a refusal, not a silently truncated number. */
	g_assert_false(ai_gui_value_from_string(&value, pspec, "512x"));
	g_value_unset(&value);
}

/*
 * Elided on characters, not bytes.
 *
 * A title cut mid-sequence is invalid UTF-8, which GTK renders as a run
 * of replacement glyphs rather than the words somebody typed.
 */
static void
test_summarise_prompt(void)
{
	g_autofree gchar *empty = ai_gui_summarise_prompt(NULL);
	g_autofree gchar *blank = ai_gui_summarise_prompt("\n\n   \n");
	g_autofree gchar *first = ai_gui_summarise_prompt("  first line\nsecond");
	g_autofree gchar *wide = NULL;
	g_autofree gchar *long_utf8 = NULL;
	gsize i;
	GString *builder = g_string_new(NULL);

	g_assert_cmpstr(empty, ==, "New session");
	g_assert_cmpstr(blank, ==, "New session");
	g_assert_cmpstr(first, ==, "first line");

	for (i = 0; i < 100; i++)
		g_string_append(builder, "\xe6\xbc\xa2");

	long_utf8 = g_string_free(builder, FALSE);
	wide = ai_gui_summarise_prompt(long_utf8);

	g_assert_true(g_utf8_validate(wide, -1, NULL));
	g_assert_cmpint(g_utf8_strlen(wide, -1), ==, 61);
}

/* A turn that ends while the queue editor is open calls the same pump as
 * resume. Pausing has to keep the submission where the editor indexed it. */
static void
test_paused_send_stays_queued(Fixture *fixture, gconstpointer data)
{
	g_autoptr(AiGuiOptions) options = fixture_options(fixture);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiSession) session = ai_gui_session_new(options, "ollama", NULL, &error);
	AiPromptQueue *queue;

	g_assert_no_error(error);
	g_assert_nonnull(session);
	queue = ai_gui_session_get_queue(session);
	ai_prompt_queue_set_paused(queue, TRUE);
	g_assert_true(ai_gui_session_send(session, "stay queued", NULL, &error));
	g_assert_no_error(error);
	g_assert_false(ai_gui_session_get_busy(session));
	g_assert_cmpuint(ai_prompt_queue_get_length(queue), ==, 1);
	g_assert_cmpstr(ai_prompt_queue_get(queue, 0, NULL), ==, "stay queued");
	g_assert_cmpuint(ai_gui_session_get_queued(session), ==, 1);
}

static void
test_new_conversation_options(void)
{
	g_autoptr(AiGuiOptions) original = g_new0(AiGuiOptions, 1);
	g_autoptr(AiGuiOptions) next = NULL;
	original->continue_session = TRUE;
	original->sets = g_strsplit("session-id=other-project;continue-session;fork_session=true;effort-level=high", ";", -1);
	next = ai_gui_options_new_conversation(original);
	g_assert_false(next->continue_session);
	g_assert_cmpuint(g_strv_length(next->sets), ==, 1);
	g_assert_cmpstr(next->sets[0], ==, "effort-level=high");
	g_assert_true(original->continue_session);
	g_assert_cmpuint(g_strv_length(original->sets), ==, 4);
}

/* A call nobody can be asked about is refused, not left to the executor's
 * policy, which is to allow. */
static void
test_session_approval_needs_a_window(Fixture *fixture, gconstpointer data)
{
	AiGuiOptions *options = fixture_options(fixture);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGuiSession) session =
		ai_gui_session_new(options, "ollama", NULL, &error);
	g_autoptr(AiToolUse) use = ai_tool_use_new("id", "bash", NULL);
	gint answer = 0;

	g_assert_no_error(error);
	g_signal_emit_by_name(ai_gui_session_get_conversation(session),
	                      "approval-requested", use, &answer);
	g_assert_cmpint(answer, ==, AI_TOOL_APPROVAL_DENY);

	ai_gui_options_free(options);
}

#define ADD(path, test) \
	g_test_add("/ai-gui/" path, Fixture, NULL, fixture_set_up, test, fixture_tear_down)

gint
main(
	gint   argc,
	gchar *argv[]
){
	g_test_init(&argc, &argv, NULL);
	ADD("session/basics", test_session_basics);
	ADD("session/provider-is-canonical", test_session_provider_is_canonical);
	ADD("session/round-trip", test_round_trip);
	ADD("session/lifecycle", test_lifecycle);
	ADD("session/checkpoints", test_checkpoints);
	ADD("session/no-checkpoints", test_no_checkpoints);
	ADD("session/fork", test_fork);
	ADD("session/steer-falls-back", test_steer_falls_back);
	ADD("session/interaction", test_interaction);
	ADD("session/paused-send-stays-queued", test_paused_send_stays_queued);
	ADD("session/linked-work-round-trip", test_linked_work_round_trip);
	ADD("session/approval-needs-a-window", test_session_approval_needs_a_window);
	ADD("session/registers-with-the-dashboard", test_session_registers_with_the_dashboard);
	ADD("session/project-falls-back", test_session_project_falls_back);
	ADD("session/subtitle", test_session_subtitle);
	ADD("store/blank-is-not-saved", test_blank_is_not_saved);
	ADD("store/skips-bad-files", test_store_skips_bad_files);
	ADD("store/remove-and-undo", test_store_remove_and_undo);
	ADD("store/list-model", test_store_is_a_list_model);
	ADD("store/next-waiting", test_next_waiting);
	ADD("store/loading-keeps-beating", test_loading_keeps_beating);
	g_test_add_func("/ai-gui/session/new-conversation-options", test_new_conversation_options);
	g_test_add_func("/ai-gui/util/value-from-string", test_value_from_string);
	g_test_add_func("/ai-gui/util/summarise-prompt", test_summarise_prompt);
	return g_test_run();
}
