/*
 * test-cli-offload.c - file I/O that a turn still did on the caller
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #322 and #345.  The #291 preparation worker resolves the
 * executable for the turn itself.  These tests are the paths that
 * still did that lookup, or some other file I/O, on the caller's
 * context afterwards: an empty-text re-prompt, opencode's model list,
 * an antigravity image, a native usage query, an ACP file request, an
 * ACP or grok endpoint apply, and the unlink at finalize.
 *
 * A seam (ai_cli_client_set_resolve_hook / ai_cli_client_set_fs_hook,
 * private) holds that step.  A 10 ms timeout on the caller's context
 * has to keep firing, and the hold has to be on some other thread.  No
 * test path component starts with "subprocess": GLib skips those.
 */

#include <stdlib.h>
#include <string.h>
#include <locale.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-cli-report.h"
#include "core/ai-error.h"
#include "core/ai-image-generator.h"
#include "model/ai-image-request.h"
#include "model/ai-message.h"
#include "model/ai-response.h"
#include "model/ai-image-content.h"
#include "providers/ai-cursor-client.h"
#include "providers/ai-antigravity-client.h"
#include "providers/ai-opencode-client.h"
#include "providers/ai-grok-build-client.h"
#include "providers/ai-claude-code-client.h"
#include "providers/ai-codex-cli-client.h"
#include "providers/ai-acp-client.h"

#define TICKS_WANTED (8)
#define HOLD_LIMIT_US (3 * G_USEC_PER_SEC)

#define STUB_SCRIPT \
	"#!/bin/bash\n" \
	"d='%s'\n" \
	"n=$(cat \"$d/count\" 2>/dev/null || echo 0)\n" \
	"n=$((n+1))\n" \
	"echo \"$n\" > \"$d/count\"\n" \
	"if [[ -f \"$d/stdout.$n\" ]]; then cat \"$d/stdout.$n\"\n" \
	"elif [[ -f \"$d/stdout\" ]]; then cat \"$d/stdout\"; fi\n" \
	"exit \"$(cat \"$d/exit\" 2>/dev/null || echo 0)\"\n"

typedef struct
{
	GMutex        lock;
	GCond         cond;
	GMainContext *caller;
	guint         calls;
	guint         hold_on;       /* the call that waits for ticks; 0 never */
	guint         cancel_on;     /* the call that cancels; 0 never */
	gboolean      on_caller;
	GThread      *hook_thread;
	guint         ticks;
	guint         ticks_at_start;
	guint         ticks_at_end;
	gboolean      holding;
	gboolean      released;
	gboolean      sampled;     /* ticks_at_end stored; the tick sets released first */
} Probe;

static Probe probe;

typedef struct
{
	gboolean    done;
	AiResponse *response;
	GError     *error;
} TurnOutcome;

typedef GObject *(*MakeClient)(void);

static void
probe_reset(guint hold_on, guint cancel_on)
{
	ai_cli_client_set_resolve_hook(NULL, NULL);
	ai_cli_client_set_fs_hook(NULL, NULL);
	ai_cli_client_set_spill_hook(NULL, NULL);

	g_mutex_lock(&probe.lock);
	probe.caller = g_main_context_default();
	probe.calls = 0;
	probe.hold_on = hold_on;
	probe.cancel_on = cancel_on;
	probe.on_caller = FALSE;
	probe.hook_thread = NULL;
	probe.ticks = 0;
	probe.ticks_at_start = 0;
	probe.ticks_at_end = 0;
	probe.holding = FALSE;
	probe.released = FALSE;
	probe.sampled = FALSE;
	g_mutex_unlock(&probe.lock);
}

/*
 * Runs on the thread that is about to touch the filesystem.  The call
 * numbered hold_on waits until the caller's timeout has been seen
 * TICKS_WANTED more times.  A hold on the caller's own thread never
 * sees one: that loop is not iterating while it waits.
 */
static void
hook_body(GCancellable *cancellable)
{
	gboolean hold = FALSE;
	gint64 deadline;

	g_mutex_lock(&probe.lock);
	probe.calls++;
	if (g_main_context_is_owner(probe.caller))
		probe.on_caller = TRUE;
	probe.hook_thread = g_thread_self();
	if (probe.cancel_on != 0 && probe.calls == probe.cancel_on &&
	    cancellable != NULL)
	{
		g_mutex_unlock(&probe.lock);
		g_cancellable_cancel(cancellable);
		return;
	}
	if (probe.hold_on != 0 && probe.calls == probe.hold_on)
		hold = TRUE;
	if (hold)
	{
		probe.holding = TRUE;
		probe.ticks_at_start = probe.ticks;
		deadline = g_get_monotonic_time() + HOLD_LIMIT_US;
		while (!probe.released)
		{
			if (!g_cond_wait_until(&probe.cond, &probe.lock, deadline))
				break;
		}
		probe.ticks_at_end = probe.ticks;
		probe.holding = FALSE;
		probe.sampled = TRUE;
	}
	g_mutex_unlock(&probe.lock);
}

static void
on_resolve(GCancellable *cancellable, gpointer user_data)
{
	(void)user_data;
	hook_body(cancellable);
}

static void
on_fs(GCancellable *cancellable, gpointer user_data)
{
	(void)user_data;
	hook_body(cancellable);
}

static gboolean
on_tick(gpointer user_data)
{
	(void)user_data;

	g_mutex_lock(&probe.lock);
	probe.ticks++;
	if (probe.holding &&
	    probe.ticks - probe.ticks_at_start >= TICKS_WANTED)
	{
		probe.released = TRUE;
		g_cond_broadcast(&probe.cond);
	}
	g_mutex_unlock(&probe.lock);
	return G_SOURCE_CONTINUE;
}

static GSource *
start_ticks(void)
{
	GSource *timer = g_timeout_source_new(10);

	g_source_set_callback(timer, on_tick, NULL, NULL);
	g_source_attach(timer, g_main_context_default());
	return timer;
}

static void
stop_ticks(GSource *timer)
{
	g_source_destroy(timer);
	g_source_unref(timer);
}

/*
 * on_tick() sets released before the worker stores ticks_at_end.
 * Waiting for that flag alone races the sample.  sampled is set after it.
 */
static void
wait_sampled(void)
{
	gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	gboolean sampled = FALSE;

	while (!sampled && g_get_monotonic_time() < deadline)
	{
		g_main_context_iteration(NULL, TRUE);
		g_mutex_lock(&probe.lock);
		sampled = probe.sampled;
		g_mutex_unlock(&probe.lock);
	}
	g_assert_true(sampled);
}

static void
pump_until(gboolean *flag)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (!*flag && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(*flag);
}

static void
assert_held_off_caller(guint min_calls)
{
	guint calls;
	guint during;
	gboolean on_caller;
	GThread *hook_thread;

	g_mutex_lock(&probe.lock);
	calls = probe.calls;
	during = probe.ticks_at_end - probe.ticks_at_start;
	on_caller = probe.on_caller;
	hook_thread = probe.hook_thread;
	g_mutex_unlock(&probe.lock);

	g_test_message("calls %u, on caller %d, ticks while held %u",
	               calls, on_caller, during);
	g_assert_cmpuint(calls, >=, min_calls);
	g_assert_false(on_caller);
	g_assert_true(hook_thread != g_thread_self());
	g_assert_cmpuint(during, >=, TICKS_WANTED);
}

static gchar *
write_stub(const gchar *dir, const gchar *name)
{
	g_autofree gchar *script = g_strdup_printf(STUB_SCRIPT, dir);
	gchar *path = g_build_filename(dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_set_contents(path, script, -1, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	return path;
}

static void
write_file(const gchar *dir, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_set_contents(path, text, -1, &error));
	g_assert_no_error(error);
}

static gchar *
read_file(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return NULL;
	return text;
}

static void
remove_dir(const gchar *dir)
{
	const gchar *names[] = {
		"count", "stdout", "stdout.1", "stdout.2", "exit",
		"stub", "cursor-agent", "agy", "opencode", "grok", "claude",
		"codex", "a.txt", "mcp.json", "fragment.toml", "config.toml",
		NULL
	};
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(dir, names[i], NULL);
		g_unlink(path);
	}
	g_rmdir(dir);
}

static void
on_chat(GObject *source, GAsyncResult *result, gpointer user_data)
{
	TurnOutcome *outcome = user_data;

	outcome->response = ai_provider_chat_finish(AI_PROVIDER(source), result,
	                                            &outcome->error);
	outcome->done = TRUE;
}

static void
on_stream(GObject *source, GAsyncResult *result, gpointer user_data)
{
	TurnOutcome *outcome = user_data;

	outcome->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
	                                                     result, &outcome->error);
	outcome->done = TRUE;
}

static void
wire_client(AiCliClient *client, const gchar *exe)
{
	ai_cli_client_set_executable_path(client, exe);
	ai_cli_client_set_model(client, "test-model");
	ai_cli_client_set_session_persistence(client, TRUE);
	ai_cli_client_set_process_timeout_ms(client, 5000);
}

/*
 * One chat whose first answer has no text, so the client prepares a
 * re-prompt.  hold_on 2 is that preparation (the turn's own lookup is
 * call 1).  cancel_on 2 cancels during it: no second CLI.
 */
static void
run_retry(MakeClient make, const gchar *exe_name,
          const gchar *first, const gchar *second, gboolean cancel,
          const gchar *expect_text)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *exe = NULL;
	g_autoptr(GObject) client = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("do the thing");
	g_autoptr(GCancellable) cancel_op = cancel ? g_cancellable_new() : NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *count = NULL;
	TurnOutcome outcome = { FALSE, NULL, NULL };
	GList messages = { NULL, NULL, NULL };
	GSource *timer;

	g_assert_nonnull(dir);
	exe = write_stub(dir, exe_name);
	write_file(dir, "stdout.1", first);
	if (second != NULL)
		write_file(dir, "stdout.2", second);

	client = make();
	wire_client(AI_CLI_CLIENT(client), exe);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);
	messages.data = message;

	probe_reset(cancel ? 0 : 2, cancel ? 2 : 0);
	ai_cli_client_set_resolve_hook(on_resolve, NULL);
	timer = start_ticks();

	ai_provider_chat_async(AI_PROVIDER(client), &messages, NULL, 0, NULL,
	                       cancel_op, on_chat, &outcome);
	pump_until(&outcome.done);

	stop_ticks(timer);
	ai_cli_client_set_resolve_hook(NULL, NULL);

	count = read_file(dir, "count");
	if (cancel)
	{
		g_assert_error(outcome.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
		g_assert_null(outcome.response);
		g_assert_cmpstr(count, ==, "1\n");
		g_mutex_lock(&probe.lock);
		g_assert_cmpuint(probe.calls, >=, 2);
		g_assert_false(probe.on_caller);
		g_mutex_unlock(&probe.lock);
	}
	else
	{
		g_assert_no_error(outcome.error);
		g_assert_nonnull(outcome.response);
		text = ai_response_get_text(outcome.response);
		g_assert_cmpstr(text, ==, expect_text);
		g_assert_cmpstr(count, ==, "2\n");
		assert_held_off_caller(2);
	}

	g_clear_object(&outcome.response);
	g_clear_error(&outcome.error);
	remove_dir(dir);
}

static GObject *
make_cursor(void)
{
	return G_OBJECT(ai_cursor_client_new());
}

static GObject *
make_antigravity(void)
{
	return G_OBJECT(ai_antigravity_client_new());
}

static GObject *
make_opencode(void)
{
	return G_OBJECT(ai_opencode_client_new());
}

static GObject *
make_grok(void)
{
	return G_OBJECT(ai_grok_build_client_new());
}

static const gchar *CURSOR_EMPTY =
	"{\"type\":\"result\",\"session_id\":\"sess-1\",\"is_error\":false,\"result\":\"\"}\n";
static const gchar *CURSOR_TEXT =
	"{\"type\":\"result\",\"session_id\":\"sess-1\",\"is_error\":false,\"result\":\"did the thing\"}\n";
static const gchar *AGY_EMPTY =
	"{\"event\":\"result\",\"result\":{\"conversation_id\":\"sess-1\",\"status\":\"SUCCESS\",\"response\":\"\"}}\n";
static const gchar *AGY_TEXT =
	"{\"event\":\"result\",\"result\":{\"conversation_id\":\"sess-1\",\"status\":\"SUCCESS\",\"response\":\"did the thing\"}}\n";
static const gchar *OC_TOOL =
	"{\"type\":\"tool_use\",\"sessionID\":\"sess-1\",\"part\":{\"tool\":\"bash\",\"state\":{\"status\":\"completed\",\"input\":{\"command\":\"true\"},\"output\":\"ok\"}}}\n";
static const gchar *OC_TEXT =
	"{\"type\":\"text\",\"sessionID\":\"sess-1\",\"part\":{\"text\":\"did the thing\"}}\n";

static void
test_cursor_retry_ticks(void)
{
	run_retry(make_cursor, "cursor-agent", CURSOR_EMPTY, CURSOR_TEXT,
	          FALSE, "did the thing");
}

static void
test_cursor_retry_cancel(void)
{
	run_retry(make_cursor, "cursor-agent", CURSOR_EMPTY, CURSOR_TEXT,
	          TRUE, NULL);
}

static void
test_antigravity_retry_ticks(void)
{
	run_retry(make_antigravity, "agy", AGY_EMPTY, AGY_TEXT,
	          FALSE, "did the thing");
}

static void
test_antigravity_retry_cancel(void)
{
	run_retry(make_antigravity, "agy", AGY_EMPTY, AGY_TEXT, TRUE, NULL);
}

static void
test_opencode_retry_ticks(void)
{
	run_retry(make_opencode, "opencode", OC_TOOL, OC_TEXT,
	          FALSE, "did the thing");
}

static void
test_opencode_retry_cancel(void)
{
	run_retry(make_opencode, "opencode", OC_TOOL, OC_TEXT, TRUE, NULL);
}

static void
test_grok_retry_ticks(void)
{
	run_retry(make_grok, "grok", CURSOR_EMPTY, CURSOR_TEXT,
	          FALSE, "did the thing");
}

typedef struct
{
	gboolean  done;
	GList    *models;
	GError   *error;
} ModelsOutcome;

static void
on_models(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ModelsOutcome *outcome = user_data;

	outcome->models = ai_provider_list_models_finish(AI_PROVIDER(source),
	                                                 result, &outcome->error);
	outcome->done = TRUE;
}

static void
test_opencode_models(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *exe = NULL;
	g_autoptr(AiOpenCodeClient) client = NULL;
	ModelsOutcome outcome = { FALSE, NULL, NULL };
	GSource *timer;

	g_assert_nonnull(dir);
	exe = write_stub(dir, "opencode");
	write_file(dir, "stdout", "prov/model\n");
	client = ai_opencode_client_new();
	wire_client(AI_CLI_CLIENT(client), exe);

	probe_reset(1, 0);
	ai_cli_client_set_resolve_hook(on_resolve, NULL);
	timer = start_ticks();

	ai_provider_list_models_async(AI_PROVIDER(client), NULL, on_models,
	                              &outcome);
	pump_until(&outcome.done);

	stop_ticks(timer);
	ai_cli_client_set_resolve_hook(NULL, NULL);

	g_assert_no_error(outcome.error);
	g_assert_nonnull(outcome.models);
	g_assert_cmpstr(outcome.models->data, ==, "prov/model");
	assert_held_off_caller(1);

	g_list_free_full(outcome.models, g_free);
	remove_dir(dir);
}

typedef struct
{
	gboolean         done;
	AiImageResponse *response;
	GError          *error;
} ImageOutcome;

static void
on_image(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ImageOutcome *outcome = user_data;

	outcome->response = ai_image_generator_generate_image_finish(
		AI_IMAGE_GENERATOR(source), result, &outcome->error);
	outcome->done = TRUE;
}

/* The image lookup's filesystem half is the worker's first resolve hook. */
static void
test_antigravity_image_ticks(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *exe = NULL;
	g_autoptr(AiAntigravityClient) client = NULL;
	g_autoptr(AiImageRequest) request = ai_image_request_new("a red square");
	ImageOutcome outcome = { FALSE, NULL, NULL };
	GSource *timer;

	g_assert_nonnull(dir);
	exe = write_stub(dir, "agy");
	write_file(dir, "stdout", "\n");
	client = ai_antigravity_client_new();
	wire_client(AI_CLI_CLIENT(client), exe);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 1000);

	probe_reset(1, 0);
	ai_cli_client_set_resolve_hook(on_resolve, NULL);
	timer = start_ticks();

	ai_image_generator_generate_image_async(AI_IMAGE_GENERATOR(client),
	                                        request, NULL, on_image, &outcome);
	pump_until(&outcome.done);

	stop_ticks(timer);
	ai_cli_client_set_resolve_hook(NULL, NULL);

	/* The stub is not agy.  The callback ran, and the hold was off-caller. */
	g_assert_true(outcome.done);
	assert_held_off_caller(1);

	if (outcome.response != NULL)
		ai_image_response_free(outcome.response);
	g_clear_error(&outcome.error);
	remove_dir(dir);
}

typedef struct
{
	gboolean done;
	GError  *error;
	gboolean ok;
} BoolOutcome;

static void
on_endpoint(GObject *source, GAsyncResult *result, gpointer user_data)
{
	BoolOutcome *outcome = user_data;

	outcome->ok = ai_acp_client_prepare_endpoint_finish(AI_CLI_CLIENT(source),
	                                                    result, &outcome->error);
	outcome->done = TRUE;
}

static void
test_acp_endpoint_ticks(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *cfg = NULL;
	g_autoptr(AiAcpClient) client = ai_acp_client_new();
	BoolOutcome outcome = { FALSE, NULL, FALSE };
	GSource *timer;

	g_assert_nonnull(dir);
	cfg = g_build_filename(dir, "mcp.json", NULL);
	g_assert_true(g_file_set_contents(cfg,
		"{\"mcpServers\":{\"x\":{\"command\":\"true\"}}}", -1, NULL));

	probe_reset(1, 0);
	ai_cli_client_set_fs_hook(on_fs, NULL);
	timer = start_ticks();

	ai_acp_client_prepare_endpoint_async(AI_CLI_CLIENT(client), cfg, NULL,
	                                     on_endpoint, &outcome);
	pump_until(&outcome.done);

	stop_ticks(timer);
	ai_cli_client_set_fs_hook(NULL, NULL);

	g_assert_no_error(outcome.error);
	g_assert_true(outcome.ok);
	assert_held_off_caller(1);

	remove_dir(dir);
}

static void
on_codex_endpoint(GObject *source, GAsyncResult *result, gpointer user_data)
{
	BoolOutcome *outcome = user_data;

	outcome->ok = ai_codex_cli_client_prepare_endpoint_finish(
		AI_CLI_CLIENT(source), result, &outcome->error);
	outcome->done = TRUE;
}

/*
 * Codex reads its MCP grant file on a worker (VENTURE #413): the caller's
 * loop keeps ticking while the read is held, a good file is accepted, and
 * a malformed one is refused from the same worker.
 */
static void
test_codex_endpoint_ticks(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *grant = NULL;
	g_autofree gchar *bad = NULL;
	g_autoptr(AiCodexCliClient) client = ai_codex_cli_client_new();
	BoolOutcome outcome = { FALSE, NULL, FALSE };
	BoolOutcome refused = { FALSE, NULL, FALSE };
	GSource *timer;

	g_assert_nonnull(dir);
	grant = g_build_filename(dir, "grant.toml", NULL);
	g_assert_true(g_file_set_contents(grant,
		"mcp_servers.x.command = \"true\"\n", -1, NULL));
	bad = g_build_filename(dir, "bad.toml", NULL);
	g_assert_true(g_file_set_contents(bad, "model = \"o3\"\n", -1, NULL));

	probe_reset(1, 0);
	ai_cli_client_set_fs_hook(on_fs, NULL);
	timer = start_ticks();

	ai_codex_cli_client_prepare_endpoint_async(AI_CLI_CLIENT(client), grant,
	                                           NULL, on_codex_endpoint,
	                                           &outcome);
	pump_until(&outcome.done);

	stop_ticks(timer);
	ai_cli_client_set_fs_hook(NULL, NULL);

	g_assert_no_error(outcome.error);
	g_assert_true(outcome.ok);
	assert_held_off_caller(1);

	ai_codex_cli_client_prepare_endpoint_async(AI_CLI_CLIENT(client), bad,
	                                           NULL, on_codex_endpoint,
	                                           &refused);
	pump_until(&refused.done);
	g_assert_false(refused.ok);
	g_assert_error(refused.error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&refused.error);

	g_unlink(grant);
	g_unlink(bad);
	remove_dir(dir);
}

static void
on_overlay(GObject *source, GAsyncResult *result, gpointer user_data)
{
	BoolOutcome *outcome = user_data;

	outcome->ok = ai_grok_build_client_prepare_overlay_finish(
		AI_CLI_CLIENT(source), result, &outcome->error);
	outcome->done = TRUE;
}

static void
wait_gone(const gchar *path)
{
	gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

	while (path != NULL && g_file_test(path, G_FILE_TEST_EXISTS) &&
	       g_get_monotonic_time() < deadline)
		g_usleep(1000);
}

static void
test_grok_overlay_ticks(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *home = NULL;
	g_autofree gchar *fragment = NULL;
	g_autofree gchar *overlay = NULL;
	g_autoptr(AiGrokBuildClient) client = NULL;
	BoolOutcome outcome = { FALSE, NULL, FALSE };
	GSource *timer;

	g_assert_nonnull(dir);
	home = g_build_filename(dir, "home", NULL);
	fragment = g_build_filename(dir, "fragment.toml", NULL);
	g_assert_cmpint(g_mkdir(home, 0700), ==, 0);
	{
		g_autofree gchar *home_config = g_build_filename(home, "config.toml", NULL);

		g_assert_true(g_file_set_contents(home_config, "model=\"saved\"\n", -1, NULL));
	}
	g_assert_true(g_file_set_contents(fragment,
		"[mcp_servers.ai_host]\ncommand=\"true\"\n", -1, NULL));

	client = ai_grok_build_client_new();
	ai_cli_client_set_env(AI_CLI_CLIENT(client), "GROK_HOME", home);

	probe_reset(1, 0);
	ai_cli_client_set_fs_hook(on_fs, NULL);
	timer = start_ticks();

	ai_grok_build_client_prepare_overlay_async(AI_CLI_CLIENT(client),
	                                           fragment, FALSE, NULL,
	                                           on_overlay, &outcome);
	pump_until(&outcome.done);

	stop_ticks(timer);
	ai_cli_client_set_fs_hook(NULL, NULL);

	g_assert_no_error(outcome.error);
	g_assert_true(outcome.ok);
	assert_held_off_caller(1);

	overlay = g_strdup(ai_cli_client_get_env(AI_CLI_CLIENT(client), "GROK_HOME"));
	g_clear_object(&client);
	wait_gone(overlay);
	g_assert_false(g_file_test(overlay, G_FILE_TEST_EXISTS));

	{
		g_autofree gchar *home_config = g_build_filename(home, "config.toml", NULL);

		g_unlink(home_config);
	}
	g_rmdir(home);
	remove_dir(dir);
}

/* The public asynchronous apply (VENTURE #413). */
static void
on_apply(GObject *source, GAsyncResult *result, gpointer user_data)
{
	BoolOutcome *outcome = user_data;

	outcome->ok = ai_tool_endpoint_consumer_apply_finish(
		AI_TOOL_ENDPOINT_CONSUMER(source), result, &outcome->error);
	outcome->done = TRUE;
}

typedef struct
{
	guint    count;
	gboolean off_caller;
} NotifySeen;

static void
on_tool_endpoint_notify(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	NotifySeen *seen = user_data;

	(void)object;
	(void)pspec;
	seen->count++;
	if (!g_main_context_is_owner(g_main_context_default()))
		seen->off_caller = TRUE;
}

static gboolean
apply_async_wait(AiToolEndpointConsumer *consumer, const AiAgentEndpoint *endpoint,
                 GError **error)
{
	BoolOutcome outcome = { FALSE, NULL, FALSE };

	ai_tool_endpoint_consumer_apply_async(consumer, endpoint, NULL, on_apply, &outcome);
	pump_until(&outcome.done);
	if (outcome.error != NULL)
		g_propagate_error(error, outcome.error);
	return outcome.ok;
}

/*
 * ai_tool_endpoint_consumer_apply_async() on each client whose apply
 * reads a file: the read is held on a worker while the caller's 10 ms
 * timer keeps firing, and the endpoint is stored and notified on the
 * caller once.  Then a revoke, a refused grant (no endpoint left in
 * force), and the synchronous apply on the same client, which still
 * works and still blocks until it is done.
 */
static void
test_public_apply_async(gconstpointer data)
{
	const gchar *which = data;
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *grant = NULL;
	g_autofree gchar *missing = NULL;
	g_autofree gchar *home = NULL;
	g_autofree gchar *home_config = NULL;
	g_autoptr(GObject) object = NULL;
	g_autoptr(AiAgentEndpoint) endpoint = NULL;
	g_autoptr(AiAgentEndpoint) refused = NULL;
	g_autoptr(GError) error = NULL;
	AiToolEndpointConsumer *consumer;
	BoolOutcome outcome = { FALSE, NULL, FALSE };
	NotifySeen seen = { 0, FALSE };
	const gchar *kind;
	GSource *timer;

	g_assert_nonnull(dir);
	grant = g_build_filename(dir, "grant", NULL);
	missing = g_build_filename(dir, "no-such-grant", NULL);
	if (g_str_equal(which, "acp"))
	{
		object = G_OBJECT(ai_acp_client_new());
		kind = AI_ENDPOINT_KIND_MCP_CONFIG;
		g_assert_true(g_file_set_contents(grant,
			"{\"mcpServers\":{\"x\":{\"command\":\"true\"}}}", -1, NULL));
	}
	else if (g_str_equal(which, "codex"))
	{
		object = G_OBJECT(ai_codex_cli_client_new());
		kind = AI_ENDPOINT_KIND_MCP_CONFIG_CODEX;
		g_assert_true(g_file_set_contents(grant,
			"mcp_servers.x.command = \"true\"\n", -1, NULL));
	}
	else
	{
		home = g_build_filename(dir, "home", NULL);
		home_config = g_build_filename(home, "config.toml", NULL);
		g_assert_cmpint(g_mkdir(home, 0700), ==, 0);
		g_assert_true(g_file_set_contents(home_config, "model=\"saved\"\n", -1, NULL));
		object = G_OBJECT(ai_grok_build_client_new());
		ai_cli_client_set_env(AI_CLI_CLIENT(object), "GROK_HOME", home);
		kind = AI_ENDPOINT_KIND_MCP_CONFIG_GROK;
		g_assert_true(g_file_set_contents(grant,
			"[mcp_servers.ai_host]\ncommand=\"true\"\n", -1, NULL));
	}
	consumer = AI_TOOL_ENDPOINT_CONSUMER(object);
	endpoint = ai_agent_endpoint_new(kind, grant);
	refused = ai_agent_endpoint_new(kind, missing);
	g_signal_connect(object, "notify::tool-endpoint",
	                 G_CALLBACK(on_tool_endpoint_notify), &seen);

	/* Held on a worker; the caller keeps dispatching. */
	probe_reset(1, 0);
	ai_cli_client_set_fs_hook(on_fs, NULL);
	timer = start_ticks();
	ai_tool_endpoint_consumer_apply_async(consumer, endpoint, NULL, on_apply, &outcome);
	g_assert_null(ai_tool_endpoint_consumer_get_endpoint(consumer));
	pump_until(&outcome.done);
	stop_ticks(timer);
	ai_cli_client_set_fs_hook(NULL, NULL);

	g_assert_no_error(outcome.error);
	g_assert_true(outcome.ok);
	assert_held_off_caller(1);
	g_assert_nonnull(ai_tool_endpoint_consumer_get_endpoint(consumer));
	g_assert_cmpstr(ai_tool_endpoint_consumer_get_endpoint(consumer)->value, ==, grant);
	g_assert_cmpuint(seen.count, ==, 1);
	g_assert_false(seen.off_caller);

	/* Revoke. */
	g_assert_true(apply_async_wait(consumer, NULL, &error));
	g_assert_no_error(error);
	g_assert_null(ai_tool_endpoint_consumer_get_endpoint(consumer));

	/* A refused grant leaves nothing in force. */
	g_assert_true(apply_async_wait(consumer, endpoint, &error));
	g_assert_false(apply_async_wait(consumer, refused, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_null(ai_tool_endpoint_consumer_get_endpoint(consumer));

	/* An unsupported kind is refused before any work. */
	{
		g_autoptr(AiAgentEndpoint) wrong = ai_agent_endpoint_new("no-such-kind", grant);

		g_assert_false(apply_async_wait(consumer, wrong, &error));
		g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
		g_clear_error(&error);
	}

	/* The synchronous apply still works. */
	g_assert_true(ai_tool_endpoint_consumer_apply(consumer, endpoint, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(ai_tool_endpoint_consumer_get_endpoint(consumer)->value, ==, grant);
	g_assert_true(ai_tool_endpoint_consumer_clear(consumer, &error));
	g_assert_no_error(error);
	g_assert_null(ai_tool_endpoint_consumer_get_endpoint(consumer));

	g_signal_handlers_disconnect_by_data(object, &seen);
	g_clear_object(&object);
	g_unlink(grant);
	if (home_config != NULL)
	{
		g_unlink(home_config);
		g_rmdir(home);
	}
	remove_dir(dir);
}

/* A CLI with no file to read for its endpoint is applied inline, with the
 * answer still delivered through the callback. */
static void
test_public_apply_async_inline(void)
{
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(AiAgentEndpoint) endpoint =
		ai_agent_endpoint_new(AI_ENDPOINT_KIND_MCP_CONFIG, "/nonexistent/mcp.json");
	AiToolEndpointConsumer *consumer = AI_TOOL_ENDPOINT_CONSUMER(client);
	g_autoptr(GError) error = NULL;

	g_assert_true(apply_async_wait(consumer, endpoint, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(ai_claude_code_client_get_mcp_config_path(client), ==,
	                "/nonexistent/mcp.json");
	g_assert_true(apply_async_wait(consumer, NULL, &error));
	g_assert_null(ai_tool_endpoint_consumer_get_endpoint(consumer));
}

typedef struct
{
	gboolean     done;
	AiCliReport *report;
	GError      *error;
} ReportOutcome;

static void
on_report(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ReportOutcome *outcome = user_data;

	outcome->report = ai_cli_client_query_report_finish(AI_CLI_CLIENT(source),
	                                                    result, &outcome->error);
	outcome->done = TRUE;
}

/* The query worker's resolve hook.  The stub exits; the RPC then fails. */
static void
test_report_resolve_ticks(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *exe = NULL;
	g_autoptr(AiGrokBuildClient) client = NULL;
	ReportOutcome outcome = { FALSE, NULL, NULL };
	GSource *timer;

	g_assert_nonnull(dir);
	exe = write_stub(dir, "grok");
	write_file(dir, "stdout", "\n");
	client = ai_grok_build_client_new();
	wire_client(AI_CLI_CLIENT(client), exe);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 400);

	probe_reset(1, 0);
	ai_cli_client_set_resolve_hook(on_resolve, NULL);
	timer = start_ticks();

	ai_cli_client_query_report_async(AI_CLI_CLIENT(client),
	                                 AI_CLI_REPORT_USAGE, 1, NULL,
	                                 on_report, &outcome);
	pump_until(&outcome.done);

	stop_ticks(timer);
	ai_cli_client_set_resolve_hook(NULL, NULL);

	g_assert_nonnull(outcome.error);
	g_assert_null(outcome.report);
	assert_held_off_caller(1);

	g_clear_error(&outcome.error);
	remove_dir(dir);
}

/* A direct background unlink, which is what finalize calls. */
static void
test_unlink_background_ticks(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	g_autofree gchar *path = NULL;
	GSource *timer;

	g_assert_nonnull(dir);
	path = g_build_filename(dir, "a.txt", NULL);
	g_assert_true(g_file_set_contents(path, "x", -1, NULL));

	probe_reset(1, 0);
	ai_cli_client_set_fs_hook(on_fs, NULL);
	timer = start_ticks();
	ai_cli_unlink_in_background(path);
	wait_sampled();

	stop_ticks(timer);
	ai_cli_client_set_fs_hook(NULL, NULL);

	assert_held_off_caller(1);
	wait_gone(path);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	remove_dir(dir);
}

/*
 * Sync build_argv writes the file on this thread (the blocking API).
 * Finalize's unlink of that file is the worker the hook holds.
 */
static void
test_claude_finalize_unlink(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	AiClaudeCodeClient *client;
	g_autoptr(AiMessage) message = ai_message_new_user("hi");
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *prompt_path = NULL;
	GList messages = { NULL, NULL, NULL };
	GSource *timer;
	guint i;

	AiCliClientClass *klass;

	g_assert_nonnull(dir);
	client = ai_claude_code_client_new();
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);
	messages.data = message;
	klass = AI_CLI_CLIENT_GET_CLASS(client);
	argv = klass->build_argv(AI_CLI_CLIENT(client), &messages,
	                         "Be brief.", 64, FALSE);
	g_assert_nonnull(argv);
	for (i = 0; argv[i] != NULL; i++)
	{
		if (g_strcmp0(argv[i], "--system-prompt-file") == 0 &&
		    argv[i + 1] != NULL)
		{
			prompt_path = g_strdup(argv[i + 1]);
			break;
		}
	}
	g_assert_nonnull(prompt_path);
	g_assert_true(g_file_test(prompt_path, G_FILE_TEST_EXISTS));

	probe_reset(1, 0);
	ai_cli_client_set_fs_hook(on_fs, NULL);
	timer = start_ticks();
	g_object_unref(client);
	wait_sampled();

	stop_ticks(timer);
	ai_cli_client_set_fs_hook(NULL, NULL);

	assert_held_off_caller(1);
	wait_gone(prompt_path);
	g_assert_false(g_file_test(prompt_path, G_FILE_TEST_EXISTS));
	remove_dir(dir);
}

static void
test_codex_finalize_unlink(void)
{
	static const guint8 png[] = {
		0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 'x'
	};
	g_autofree gchar *dir = g_dir_make_tmp("ai-offload-XXXXXX", NULL);
	AiCodexCliClient *client;
	g_autoptr(AiMessage) message = ai_message_new_user("look");
	g_autoptr(GBytes) bytes = g_bytes_new_static(png, sizeof png);
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *image_path = NULL;
	GList messages = { NULL, NULL, NULL };
	AiCliClientClass *klass;
	GSource *timer;
	guint i;

	g_assert_nonnull(dir);
	ai_message_add_content_block(message, AI_CONTENT_BLOCK(
		ai_image_content_new_from_bytes(bytes, "image/png")));
	messages.data = message;
	client = ai_codex_cli_client_new();
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), dir);
	klass = AI_CLI_CLIENT_GET_CLASS(client);
	argv = klass->build_argv(AI_CLI_CLIENT(client), &messages, NULL, 0, FALSE);
	g_assert_nonnull(argv);
	for (i = 0; argv[i] != NULL; i++)
	{
		if (g_strcmp0(argv[i], "--image") == 0 && argv[i + 1] != NULL)
		{
			image_path = g_strdup(argv[i + 1]);
			break;
		}
	}
	g_assert_nonnull(image_path);
	g_assert_true(g_file_test(image_path, G_FILE_TEST_EXISTS));

	probe_reset(1, 0);
	ai_cli_client_set_fs_hook(on_fs, NULL);
	timer = start_ticks();
	g_object_unref(client);
	wait_sampled();

	stop_ticks(timer);
	ai_cli_client_set_fs_hook(NULL, NULL);

	assert_held_off_caller(1);
	wait_gone(image_path);
	g_assert_false(g_file_test(image_path, G_FILE_TEST_EXISTS));
	remove_dir(dir);
}

/* fs/read_text_file on a worker, reply from the run's context. */
static void
test_acp_fs_ticks(void)
{
	g_autofree gchar *made = g_dir_make_tmp("ai-offload-acp-XXXXXX", NULL);
	g_autofree gchar *dir = NULL;
	g_autofree gchar *work = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *agent_src = NULL;
	g_autofree gchar *agent = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *script_path = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("hi");
	AiAcpClient *client;
	const gchar *argv[4];
	TurnOutcome outcome = { FALSE, NULL, NULL };
	GList messages = { NULL, NULL, NULL };
	GSource *timer;
	gchar *converted;
	gsize length = 0;

	g_assert_nonnull(made);
	dir = realpath(made, NULL);
	g_assert_nonnull(dir);
	work = g_build_filename(dir, "work", NULL);
	g_assert_cmpint(g_mkdir(work, 0700), ==, 0);
	file = g_build_filename(work, "a.txt", NULL);
	g_assert_true(g_file_set_contents(file, "hello\n", -1, &error));
	g_assert_no_error(error);

	g_assert_true(g_file_get_contents("tests/fixtures/fake-acp-agent.bash",
	                                  &agent_src, &length, &error));
	g_assert_no_error(error);
	agent = g_build_filename(dir, "agent", NULL);
	g_assert_true(g_file_set_contents(agent, agent_src, (gssize)length, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(agent, 0700), ==, 0);

	script = g_strdup_printf(
		"read\n"
		"send {'jsonrpc':'2.0','id':1,'result':{'protocolVersion':1,'agentCapabilities':{'loadSession':false,'promptCapabilities':{'image':false,'embeddedContext':false},'mcpCapabilities':{'http':false,'sse':false}},'agentInfo':{'name':'fake','version':'0'},'authMethods':[]}}\n"
		"read\n"
		"send {'jsonrpc':'2.0','id':2,'result':{'sessionId':'sess-1'}}\n"
		"read\n"
		"send {'jsonrpc':'2.0','id':30,'method':'fs/read_text_file','params':{'sessionId':'sess-1','path':'%s'}}\n"
		"read\n"
		"send {'jsonrpc':'2.0','id':3,'result':{'stopReason':'end_turn'}}\n"
		"eof\n",
		file);
	for (converted = script; *converted != '\0'; converted++)
		if (*converted == '\'')
			*converted = '"';
	script_path = g_build_filename(dir, "script", NULL);
	g_assert_true(g_file_set_contents(script_path, script, -1, &error));
	g_assert_no_error(error);

	argv[0] = agent;
	argv[1] = "--acp";
	argv[2] = "two words";
	argv[3] = NULL;
	client = ai_acp_client_new_for_command(argv);
	ai_cli_client_set_env(AI_CLI_CLIENT(client), "FAKE_ACP_DIR", dir);
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(client), FALSE);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), work);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(client), 15000);
	messages.data = message;

	probe_reset(1, 0);
	ai_cli_client_set_fs_hook(on_fs, NULL);
	timer = start_ticks();

	ai_streamable_chat_stream_async(AI_STREAMABLE(client), &messages, NULL, 0,
	                                NULL, NULL, on_stream, &outcome);
	pump_until(&outcome.done);

	stop_ticks(timer);
	ai_cli_client_set_fs_hook(NULL, NULL);

	g_assert_no_error(outcome.error);
	g_assert_nonnull(outcome.response);
	assert_held_off_caller(1);

	g_clear_object(&outcome.response);
	g_object_unref(client);
	g_unlink(file);
	g_unlink(agent);
	g_unlink(script_path);
	g_rmdir(work);
	g_rmdir(made);
}

int
main(int argc, char **argv)
{
	gint status;

	setlocale(LC_ALL, "");
	g_mutex_init(&probe.lock);
	g_cond_init(&probe.cond);
	g_assert_true(g_main_context_acquire(g_main_context_default()));
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/cli-offload/cursor/retry-ticks", test_cursor_retry_ticks);
	g_test_add_func("/cli-offload/cursor/retry-cancel", test_cursor_retry_cancel);
	g_test_add_func("/cli-offload/antigravity/retry-ticks",
	                test_antigravity_retry_ticks);
	g_test_add_func("/cli-offload/antigravity/retry-cancel",
	                test_antigravity_retry_cancel);
	g_test_add_func("/cli-offload/opencode/retry-ticks", test_opencode_retry_ticks);
	g_test_add_func("/cli-offload/opencode/retry-cancel",
	                test_opencode_retry_cancel);
	g_test_add_func("/cli-offload/grok-build/retry-ticks", test_grok_retry_ticks);
	g_test_add_func("/cli-offload/opencode/models-ticks", test_opencode_models);
	g_test_add_func("/cli-offload/antigravity/image-ticks",
	                test_antigravity_image_ticks);
	g_test_add_func("/cli-offload/acp/endpoint-ticks", test_acp_endpoint_ticks);
	g_test_add_func("/cli-offload/acp/fs-ticks", test_acp_fs_ticks);
	g_test_add_func("/cli-offload/codex/endpoint-ticks", test_codex_endpoint_ticks);
	g_test_add_data_func("/cli-offload/apply-async/acp", "acp", test_public_apply_async);
	g_test_add_data_func("/cli-offload/apply-async/codex", "codex", test_public_apply_async);
	g_test_add_data_func("/cli-offload/apply-async/grok-build", "grok", test_public_apply_async);
	g_test_add_func("/cli-offload/apply-async/inline", test_public_apply_async_inline);
	g_test_add_func("/cli-offload/grok-build/overlay-ticks",
	                test_grok_overlay_ticks);
	g_test_add_func("/cli-offload/report/resolve-ticks", test_report_resolve_ticks);
	g_test_add_func("/cli-offload/unlink/background", test_unlink_background_ticks);
	g_test_add_func("/cli-offload/claude/finalize-unlink",
	                test_claude_finalize_unlink);
	g_test_add_func("/cli-offload/codex/finalize-unlink",
	                test_codex_finalize_unlink);

	status = g_test_run();
	g_main_context_release(g_main_context_default());
	return status;
}
