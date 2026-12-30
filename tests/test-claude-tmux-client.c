/*
 * test-claude-tmux-client.c - Unit tests for AiClaudeTmuxClient
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Coverage focus: the helpers that can be exercised without spawning
 * the real `claude` binary.  End-to-end tmux orchestration is
 * verified by manual integration testing — these tests cover the
 * pieces that determine whether the response we hand back to the
 * caller (and thus to matrix) is correct:
 *
 *   - cwd-encoding for transcript subdirectory lookup
 *   - JSONL path assembly (with and without project-dir override)
 *   - JSONL parser for every assistant-entry shape we've observed
 *     in real claude transcripts (text-only, tool_use mixed in,
 *     thinking blocks, missing usage, multiple entries, etc.)
 *   - Class plumbing (properties, defaults, provider interface)
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <string.h>
#include <unistd.h>
#include <utime.h>

#include "providers/ai-claude-tmux-client.h"
#include "providers/ai-claude-tmux-client-internal.h"
#include "core/ai-provider.h"
#include "core/ai-config.h"
#include "core/ai-error.h"
#include "model/ai-message.h"
#include "model/ai-response.h"
#include "model/ai-text-content.h"
#include "model/ai-usage.h"

/* ================================================================== */
/* build_session_argv: Ollama transport + regression locks            */
/* ================================================================== */

#define AT(argv, i) ((const gchar *) g_ptr_array_index((argv), (i)))

/*
 * Non-ollama fresh session: byte-for-byte the historical argv -- claude
 * runs directly with its own --model -- behind the "-L <socket>" prefix.
 */
static void
test_tmux_session_argv_plain_fresh(void)
{
    g_autoptr(GPtrArray) argv = ai_claude_tmux_client_build_session_argv(
        "tmux", "sock", "sess", "/work", "/usr/bin/claude",
        /* resuming */ FALSE, "SID", "/tmp/settings.json",
        "sonnet", NULL, FALSE, NULL, NULL);

    g_assert_cmpstr(AT(argv, 0), ==, "tmux");
    g_assert_cmpstr(AT(argv, 1), ==, "-L");
    g_assert_cmpstr(AT(argv, 2), ==, "sock");
    g_assert_cmpstr(AT(argv, 3), ==, "new-session");
    g_assert_cmpstr(AT(argv, 4), ==, "-d");
    g_assert_cmpstr(AT(argv, 5), ==, "-s");
    g_assert_cmpstr(AT(argv, 6), ==, "sess");
    g_assert_cmpstr(AT(argv, 7), ==, "-c");
    g_assert_cmpstr(AT(argv, 8), ==, "/work");
    g_assert_cmpstr(AT(argv, 9), ==, "--");
    g_assert_cmpstr(AT(argv, 10), ==, "/usr/bin/claude");
    g_assert_cmpstr(AT(argv, 11), ==, "--session-id=SID");
    g_assert_cmpstr(AT(argv, 12), ==, "--settings");
    g_assert_cmpstr(AT(argv, 13), ==, "/tmp/settings.json");
    g_assert_cmpstr(AT(argv, 14), ==, "--model");
    g_assert_cmpstr(AT(argv, 15), ==, "sonnet");
    g_assert_null(g_ptr_array_index(argv, 16));
}

/*
 * The socket flag itself.  -L is a tmux *server* option, so it has to sit
 * between the binary and the subcommand; anywhere else and tmux either
 * rejects it or reads it as an argument to new-session.  Getting this
 * wrong silently puts the session back on the user's default socket,
 * which is what let a LibreClaw teardown reap a user's own tmux session.
 */
static void
test_tmux_session_argv_dedicated_socket(void)
{
    g_autoptr(GPtrArray) argv = ai_claude_tmux_client_build_session_argv(
        "tmux", "libreclaw", "sess", "/work", "/usr/bin/claude",
        /* resuming */ FALSE, "SID", "/tmp/settings.json",
        "sonnet", NULL, FALSE, NULL, NULL);

    g_assert_cmpstr(AT(argv, 1), ==, "-L");
    g_assert_cmpstr(AT(argv, 2), ==, "libreclaw");
    g_assert_cmpstr(AT(argv, 3), ==, "new-session");

    /* And never the shared socket a bare `tmux` uses. */
    g_assert_cmpstr(AT(argv, 2), !=, "default");
}

/* TRUE if @flag appears anywhere in @argv. */
static gboolean
argv_has(GPtrArray *argv, const gchar *flag)
{
    guint i;

    for (i = 0; i < argv->len; i++)
    {
        if (g_strcmp0((const gchar *) g_ptr_array_index(argv, i), flag) == 0)
        {
            return TRUE;
        }
    }
    return FALSE;
}

/*
 * The prompt paste MUST be bracketed.
 *
 * tmux(1): paste-buffer "replaces any linefeed (LF) characters with a
 * separator, by default carriage return (CR)".  A CR is Enter.  So
 * without -p a multi-line prompt is not pasted at all — it is typed and
 * submitted line by line: the first line starts a turn, the remainder
 * queue behind it, and the draft box is left EMPTY.
 *
 * The damage shows up far from the cause.  The submit-Enter retry loop
 * then presses Enter into an empty box until it exhausts its ladder, and
 * anything appended after the user's text (a trailing policy directive,
 * for instance) never reaches the model as part of the prompt.  It reads
 * as "the TUI swallowed the keystroke", which is not what happened.
 *
 * One missing character caused all of that, so it gets its own test.
 */
static void
test_tmux_paste_argv_is_bracketed(void)
{
    g_autoptr(GPtrArray) argv = ai_claude_tmux_client_build_paste_argv(
        "tmux", "libreclaw", "buf-1", "sess");

    g_assert_true(argv_has(argv, "-p"));
}

static void
test_tmux_paste_argv_keeps_linefeeds(void)
{
    g_autoptr(GPtrArray) argv = ai_claude_tmux_client_build_paste_argv(
        "tmux", "libreclaw", "buf-1", "sess");

    /* -r suppresses the LF->CR rewrite, so the draft holds the author's
     * newlines rather than carriage returns. */
    g_assert_true(argv_has(argv, "-r"));
}

static void
test_tmux_paste_argv_targets_and_cleans_up(void)
{
    g_autoptr(GPtrArray) argv = ai_claude_tmux_client_build_paste_argv(
        "tmux", "libreclaw", "buf-1", "sess");

    g_assert_cmpstr(AT(argv, 0), ==, "tmux");
    g_assert_cmpstr(AT(argv, 1), ==, "-L");
    g_assert_cmpstr(AT(argv, 2), ==, "libreclaw");
    g_assert_cmpstr(AT(argv, 3), ==, "paste-buffer");

    g_assert_true(argv_has(argv, "buf-1"));
    g_assert_true(argv_has(argv, "sess"));

    /* -d: the buffer is deleted after pasting.  Leaking one per turn
     * would grow tmux's buffer list for the life of the server. */
    g_assert_true(argv_has(argv, "-d"));
}

/*
 * Delivery passes exist because an exhausted Enter ladder means the
 * draft box is empty, and no further Enter can fix that — the prompt has
 * to be pasted again.  A default of 1 would silently restore the old
 * single-shot behaviour.
 */
static void
test_tmux_delivery_passes_default_and_setter(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();

    g_assert_cmpint(
        ai_claude_tmux_client_get_max_prompt_delivery_passes(client),
        ==, 3);

    ai_claude_tmux_client_set_max_prompt_delivery_passes(client, 5);
    g_assert_cmpint(
        ai_claude_tmux_client_get_max_prompt_delivery_passes(client),
        ==, 5);

    /* Reachable as a property too, so a binding can set it. */
    {
        gint via_prop = 0;

        g_object_get(client, "max-prompt-delivery-passes", &via_prop, NULL);
        g_assert_cmpint(via_prop, ==, 5);

        g_object_set(client, "max-prompt-delivery-passes", 2, NULL);
        g_assert_cmpint(
            ai_claude_tmux_client_get_max_prompt_delivery_passes(client),
            ==, 2);
    }
}

/*
 * Ollama fresh session: claude is wrapped by `ollama launch claude
 * --model <suffix> --` after the tmux `--`, and claude's own --model is
 * omitted. (OLLAMA_PATH unset for determinism.)
 */
static void
test_tmux_session_argv_ollama_fresh(void)
{
    g_autofree gchar *old_ollama = g_strdup(g_getenv("OLLAMA_PATH"));
    g_autoptr(GPtrArray) argv = NULL;

    g_unsetenv("OLLAMA_PATH");
    argv = ai_claude_tmux_client_build_session_argv(
        "tmux", "sock", "sess", "/work", "/usr/bin/claude",
        /* resuming */ FALSE, "SID", "/tmp/settings.json",
        "ollama/glm-5.2:cloud", NULL, FALSE, NULL, NULL);

    g_assert_cmpstr(AT(argv, 9), ==, "--");
    g_assert_cmpstr(AT(argv, 10), ==, "ollama");
    g_assert_cmpstr(AT(argv, 11), ==, "launch");
    g_assert_cmpstr(AT(argv, 12), ==, "claude");
    g_assert_cmpstr(AT(argv, 13), ==, "--model");
    g_assert_cmpstr(AT(argv, 14), ==, "glm-5.2:cloud");
    g_assert_cmpstr(AT(argv, 15), ==, "--");
    g_assert_cmpstr(AT(argv, 16), ==, "--session-id=SID");
    g_assert_cmpstr(AT(argv, 17), ==, "--settings");
    g_assert_cmpstr(AT(argv, 18), ==, "/tmp/settings.json");
    /* No claude --model after the wrapper. */
    g_assert_null(g_ptr_array_index(argv, 19));

    if (old_ollama != NULL)
        g_setenv("OLLAMA_PATH", old_ollama, TRUE);
}

/* Ollama resume: --resume replaces --session-id; wrapper unchanged. */
static void
test_tmux_session_argv_ollama_resume(void)
{
    g_autofree gchar *old_ollama = g_strdup(g_getenv("OLLAMA_PATH"));
    g_autoptr(GPtrArray) argv = NULL;

    g_unsetenv("OLLAMA_PATH");
    argv = ai_claude_tmux_client_build_session_argv(
        "tmux", "sock", "sess", "/work", "/usr/bin/claude",
        /* resuming */ TRUE, "SID", "/tmp/settings.json",
        "ollama/x", NULL, FALSE, NULL, NULL);

    g_assert_cmpstr(AT(argv, 10), ==, "ollama");
    g_assert_cmpstr(AT(argv, 15), ==, "--");
    g_assert_cmpstr(AT(argv, 16), ==, "--resume=SID");

    if (old_ollama != NULL)
        g_setenv("OLLAMA_PATH", old_ollama, TRUE);
}

/*
 * Ollama + effort + skip-permissions: both land at the tail (after the
 * claude args), still no claude --model.
 */
static void
test_tmux_session_argv_ollama_effort_skip(void)
{
    g_autofree gchar *old_ollama = g_strdup(g_getenv("OLLAMA_PATH"));
    g_autoptr(GPtrArray) argv = NULL;
    guint i;
    gint model_count = 0, effort_idx = -1, skip_idx = -1;

    g_unsetenv("OLLAMA_PATH");
    argv = ai_claude_tmux_client_build_session_argv(
        "tmux", "sock", "sess", "/work", "/usr/bin/claude",
        /* resuming */ FALSE, "SID", "/tmp/settings.json",
        "ollama/x", "high", TRUE, NULL, NULL);

    for (i = 0; i < argv->len && g_ptr_array_index(argv, i) != NULL; i++)
    {
        const gchar *tok = AT(argv, i);
        if (g_strcmp0(tok, "--model") == 0)
            model_count++;
        else if (g_strcmp0(tok, "--effort") == 0)
            effort_idx = (gint) i;
        else if (g_strcmp0(tok, "--dangerously-skip-permissions") == 0)
            skip_idx = (gint) i;
    }

    /* Exactly one --model (the ollama wrapper's). */
    g_assert_cmpint(model_count, ==, 1);
    g_assert_cmpint(effort_idx, >, 0);
    g_assert_cmpstr(AT(argv, effort_idx + 1), ==, "high");
    g_assert_cmpint(skip_idx, >, effort_idx);

    if (old_ollama != NULL)
        g_setenv("OLLAMA_PATH", old_ollama, TRUE);
}

/* ================================================================== */
/* Class / type basics                                                 */
/* ================================================================== */

static void
test_new(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
    g_assert_nonnull(client);
    g_assert_true(AI_IS_CLAUDE_TMUX_CLIENT(client));
    g_assert_true(AI_IS_CLI_CLIENT(client));
    g_assert_true(AI_IS_PROVIDER(client));
}

static void
test_new_with_config(void)
{
    g_autoptr(AiConfig) cfg = ai_config_new();
    g_autoptr(AiClaudeTmuxClient) client =
        ai_claude_tmux_client_new_with_config(cfg);
    g_assert_nonnull(client);
    g_assert_true(AI_IS_CLAUDE_TMUX_CLIENT(client));
}

static void
test_default_model(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
    const gchar *m = ai_cli_client_get_model(AI_CLI_CLIENT(client));
    g_assert_cmpstr(m, ==, AI_CLAUDE_TMUX_DEFAULT_MODEL);
    g_assert_cmpstr(m, ==, "sonnet");
}

static void
tmux_models_done(GObject *source, GAsyncResult *result, gpointer data)
{
    const gchar *expected[] = {
        "fable", "opus", "sonnet", "haiku",
        "claude-fable-5-2", "claude-fable-5-1", "claude-fable-5",
        "claude-opus-5-6", "claude-opus-5-5", "claude-opus-5",
        "claude-sonnet-5-6", "claude-sonnet-5-5", "claude-sonnet-5",
        "claude-haiku-5-5"
    };
    g_autoptr(GError) error = NULL;
    GList *models = ai_provider_list_models_finish(AI_PROVIDER(source), result, &error);
    GList *item;
    guint i = 0;

    g_assert_no_error(error);
    g_assert_cmpuint(g_list_length(models), ==, G_N_ELEMENTS(expected));
    for (item = models; item != NULL; item = item->next)
        g_assert_cmpstr(item->data, ==, expected[i++]);
    g_list_free_full(models, g_free);
    g_main_loop_quit(data);
}

static void
test_lists_opus_5_5(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);

    ai_provider_list_models_async(AI_PROVIDER(client), NULL, tmux_models_done, loop);
    g_main_loop_run(loop);
}

static void
test_provider_interface(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
    AiProvider *p = AI_PROVIDER(client);

    g_assert_cmpstr(ai_provider_get_default_model(p), ==, "sonnet");
    g_assert_nonnull(ai_provider_get_name(p));
    /* Distinct from CLAUDE_CODE — billing model differs. */
    g_assert_cmpint(ai_provider_get_provider_type(p), ==,
                    AI_PROVIDER_CLAUDE_TMUX);

    /* Round-trip the enum value through the string helpers — guards
     * against the string-table drifting out of sync with the enum. */
    g_assert_cmpstr(ai_provider_type_to_string(AI_PROVIDER_CLAUDE_TMUX),
                    ==, "claude-tmux");
    g_assert_cmpint(ai_provider_type_from_string("claude-tmux"), ==,
                    AI_PROVIDER_CLAUDE_TMUX);
    g_assert_cmpint(ai_provider_type_from_string("claude_tmux"), ==,
                    AI_PROVIDER_CLAUDE_TMUX);
    g_assert_cmpint(ai_provider_type_from_string("CLAUDE-TMUX"), ==,
                    AI_PROVIDER_CLAUDE_TMUX);
}

/* ================================================================== */
/* Property setters / getters                                          */
/* ================================================================== */

static void
test_tmux_path_property(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();

    /* Default: NULL (search PATH). */
    g_assert_null(ai_claude_tmux_client_get_tmux_path(c));

    ai_claude_tmux_client_set_tmux_path(c, "/opt/local/bin/tmux");
    g_assert_cmpstr(ai_claude_tmux_client_get_tmux_path(c), ==,
                    "/opt/local/bin/tmux");

    /* Setting to NULL restores default. */
    ai_claude_tmux_client_set_tmux_path(c, NULL);
    g_assert_null(ai_claude_tmux_client_get_tmux_path(c));
}

static void
test_claude_project_dir_property(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();

    g_assert_null(ai_claude_tmux_client_get_claude_project_dir(c));

    ai_claude_tmux_client_set_claude_project_dir(c, "/tmp/fake-claude");
    g_assert_cmpstr(ai_claude_tmux_client_get_claude_project_dir(c), ==,
                    "/tmp/fake-claude");

    ai_claude_tmux_client_set_claude_project_dir(c, NULL);
    g_assert_null(ai_claude_tmux_client_get_claude_project_dir(c));
}

static void
test_timeouts(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();

    g_assert_cmpint(ai_claude_tmux_client_get_turn_timeout_ms(c), ==,
                    600000);
    g_assert_cmpint(ai_claude_tmux_client_get_startup_timeout_ms(c), ==,
                    15000);

    ai_claude_tmux_client_set_turn_timeout_ms(c, 1234);
    g_assert_cmpint(ai_claude_tmux_client_get_turn_timeout_ms(c), ==, 1234);

    ai_claude_tmux_client_set_startup_timeout_ms(c, 5678);
    g_assert_cmpint(ai_claude_tmux_client_get_startup_timeout_ms(c), ==,
                    5678);
}

static void
test_skip_permissions(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();
    g_assert_false(ai_claude_tmux_client_get_skip_permissions(c));
    ai_claude_tmux_client_set_skip_permissions(c, TRUE);
    g_assert_true(ai_claude_tmux_client_get_skip_permissions(c));
    ai_claude_tmux_client_set_skip_permissions(c, FALSE);
    g_assert_false(ai_claude_tmux_client_get_skip_permissions(c));
}

static void
test_keep_artifacts(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();
    g_assert_false(ai_claude_tmux_client_get_keep_artifacts(c));
    ai_claude_tmux_client_set_keep_artifacts(c, TRUE);
    g_assert_true(ai_claude_tmux_client_get_keep_artifacts(c));
}

static void
test_prompt_resend_interval(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();

    /* Default: 2 sec — the per-attempt wait for a user entry to show
     * up in the transcript before re-pressing Enter. */
    g_assert_cmpint(ai_claude_tmux_client_get_prompt_resend_interval_ms(c),
                    ==, 2000);

    ai_claude_tmux_client_set_prompt_resend_interval_ms(c, 750);
    g_assert_cmpint(ai_claude_tmux_client_get_prompt_resend_interval_ms(c),
                    ==, 750);
}

static void
test_max_prompt_send_attempts(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();

    /* Default: 5 Enter keystrokes before the turn fails. */
    g_assert_cmpint(ai_claude_tmux_client_get_max_prompt_send_attempts(c),
                    ==, 5);

    ai_claude_tmux_client_set_max_prompt_send_attempts(c, 12);
    g_assert_cmpint(ai_claude_tmux_client_get_max_prompt_send_attempts(c),
                    ==, 12);
}

static void
test_dismiss_resume_prompt(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();

    /* Default: on — claude's resume-mode picker is auto-dismissed. */
    g_assert_true(ai_claude_tmux_client_get_dismiss_resume_prompt(c));

    ai_claude_tmux_client_set_dismiss_resume_prompt(c, FALSE);
    g_assert_false(ai_claude_tmux_client_get_dismiss_resume_prompt(c));

    ai_claude_tmux_client_set_dismiss_resume_prompt(c, TRUE);
    g_assert_true(ai_claude_tmux_client_get_dismiss_resume_prompt(c));
}

static void
test_prompt_send_exponential_backoff(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();

    /* Default: on — each retry doubles the per-attempt wait. */
    g_assert_true(
        ai_claude_tmux_client_get_prompt_send_exponential_backoff(c));

    ai_claude_tmux_client_set_prompt_send_exponential_backoff(c, FALSE);
    g_assert_false(
        ai_claude_tmux_client_get_prompt_send_exponential_backoff(c));

    ai_claude_tmux_client_set_prompt_send_exponential_backoff(c, TRUE);
    g_assert_true(
        ai_claude_tmux_client_get_prompt_send_exponential_backoff(c));
}

static void
test_prompt_send_exponential_backoff_property(void)
{
    /*
     * Property-bag round-trip — confirms the GParamSpec is installed
     * and the get_property/set_property handlers reach the right
     * field.  Necessary because g_object_set/get is how libreclaw
     * (and external introspection) drives this knob.
     */
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();
    gboolean v;

    g_object_set(c, "prompt-send-exponential-backoff", FALSE, NULL);
    g_object_get(c, "prompt-send-exponential-backoff", &v, NULL);
    g_assert_false(v);

    g_object_set(c, "prompt-send-exponential-backoff", TRUE, NULL);
    g_object_get(c, "prompt-send-exponential-backoff", &v, NULL);
    g_assert_true(v);
}

static void
test_command_timeout_ms_default(void)
{
    /*
     * The default MUST be non-zero: 0 means "no deadline on tmux
     * plumbing commands", which is the exact unbounded wait that
     * once froze a libreclaw session behind a wedged tmux server.
     */
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();

    g_assert_cmpint(
        ai_claude_tmux_client_get_command_timeout_ms(c), ==, 30000);
}

static void
test_command_timeout_ms_property(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();
    gint v;

    g_object_set(c, "command-timeout-ms", 5000, NULL);
    g_object_get(c, "command-timeout-ms", &v, NULL);
    g_assert_cmpint(v, ==, 5000);

    ai_claude_tmux_client_set_command_timeout_ms(c, 0);
    g_assert_cmpint(
        ai_claude_tmux_client_get_command_timeout_ms(c), ==, 0);
}

static void
test_total_cost_initial(void)
{
    g_autoptr(AiClaudeTmuxClient) c = ai_claude_tmux_client_new();
    g_assert_cmpfloat(ai_claude_tmux_client_get_total_cost(c), ==, 0.0);
}

/* ================================================================== */
/* encode_cwd                                                          */
/* ================================================================== */

static void
test_encode_cwd_typical(void)
{
    g_autofree gchar *out;
    out = ai_claude_tmux_client_encode_cwd("/home/zach/work");
    g_assert_cmpstr(out, ==, "-home-zach-work");
}

static void
test_encode_cwd_var_home(void)
{
    /* The real-world path on Fedora Silverblue, the exact pattern
     * claude uses for clawd's workspace. */
    g_autofree gchar *out;
    out = ai_claude_tmux_client_encode_cwd("/var/home/zach/Documents/clawd");
    g_assert_cmpstr(out, ==, "-var-home-zach-Documents-clawd");
}

static void
test_encode_cwd_root(void)
{
    g_autofree gchar *out;
    out = ai_claude_tmux_client_encode_cwd("/");
    g_assert_cmpstr(out, ==, "-");
}

static void
test_encode_cwd_empty(void)
{
    /* Edge case: empty string in == empty string out.  Not a valid
     * cwd but the encoder is total. */
    g_autofree gchar *out;
    out = ai_claude_tmux_client_encode_cwd("");
    g_assert_cmpstr(out, ==, "");
}

static void
test_encode_cwd_trailing_slash(void)
{
    /* We do NOT normalize trailing slashes — exact mirror only. */
    g_autofree gchar *out;
    out = ai_claude_tmux_client_encode_cwd("/foo/bar/");
    g_assert_cmpstr(out, ==, "-foo-bar-");
}

static void
test_encode_cwd_double_slash(void)
{
    /* Double slashes pass through (each becomes a dash). */
    g_autofree gchar *out;
    out = ai_claude_tmux_client_encode_cwd("/foo//bar");
    g_assert_cmpstr(out, ==, "-foo--bar");
}

static void
test_encode_cwd_punctuation(void)
{
    /* Claude replaces these too; looking for the path with only its
     * slashes replaced never found the transcript of ~/.dotfiles. */
    g_autofree gchar *out;
    out = ai_claude_tmux_client_encode_cwd("/home/.config/my-app_2 b");
    g_assert_cmpstr(out, ==, "-home--config-my-app-2-b");
}

static void
test_encode_cwd_unicode(void)
{
    /* One dash a character, not one a byte; two for a surrogate pair. */
    g_autofree gchar *out;
    out = ai_claude_tmux_client_encode_cwd("/home/\xC3\xA9/\xF0\x9F\x98\x80");
    g_assert_cmpstr(out, ==, "-home-----");
}

/* ================================================================== */
/* compute_jsonl_path                                                  */
/* ================================================================== */

static void
test_compute_jsonl_path_default_root(void)
{
    /* When project_dir is NULL we fall back to $HOME/.claude/projects. */
    g_autofree gchar *path;
    g_autofree gchar *expected;
    const gchar *home = g_get_home_dir();

    path = ai_claude_tmux_client_compute_jsonl_path(
        NULL, "/home/zach/work", "abc-uuid");

    expected = g_build_filename(home, ".claude", "projects",
                                "-home-zach-work",
                                "abc-uuid.jsonl", NULL);
    g_assert_cmpstr(path, ==, expected);
}

/* ================================================================== */
/* find_latest_session_id (continue-session)                           */
/* ================================================================== */

/*
 * Write an empty transcript for @session_id under @root/@cwd's project
 * folder, and stamp it with @mtime so "newest" is deterministic rather
 * than dependent on how fast the test runs.
 */
static void
write_transcript(const gchar *root, const gchar *cwd,
                 const gchar *session_id, time_t mtime)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *dir = NULL;
    g_autoptr(GError) error = NULL;
    struct utimbuf times;

    path = ai_claude_tmux_client_compute_jsonl_path(root, cwd, session_id);
    dir = g_path_get_dirname(path);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);

    g_file_set_contents(path, "{}\n", -1, &error);
    g_assert_no_error(error);

    times.actime = mtime;
    times.modtime = mtime;
    g_assert_cmpint(g_utime(path, &times), ==, 0);
}

static void
remove_transcript(const gchar *root, const gchar *cwd,
                  const gchar *session_id)
{
    g_autofree gchar *path =
        ai_claude_tmux_client_compute_jsonl_path(root, cwd, session_id);

    g_remove(path);
}

/*
 * continue-session resolves the id itself rather than passing claude's
 * --continue, because everything downstream is keyed by session id and
 * --continue never reports which session it picked. The newest transcript
 * in the directory's project folder is that session.
 */
static void
test_find_latest_session_id_picks_newest(void)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *found = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *cwd = "/home/zach/work";

    root = g_dir_make_tmp("ai-glib-tmux-XXXXXX", &error);
    g_assert_no_error(error);

    write_transcript(root, cwd, "older-session", 1000000);
    write_transcript(root, cwd, "newest-session", 2000000);
    write_transcript(root, cwd, "middle-session", 1500000);

    found = ai_claude_tmux_client_find_latest_session_id(root, cwd);
    g_assert_cmpstr(found, ==, "newest-session");

    remove_transcript(root, cwd, "older-session");
    remove_transcript(root, cwd, "newest-session");
    remove_transcript(root, cwd, "middle-session");
}

/* Nothing to continue is not an error: the caller starts fresh. */
static void
test_find_latest_session_id_empty(void)
{
    g_autofree gchar *root = NULL;
    g_autoptr(GError) error = NULL;

    root = g_dir_make_tmp("ai-glib-tmux-XXXXXX", &error);
    g_assert_no_error(error);

    /* No project folder at all. */
    g_assert_null(ai_claude_tmux_client_find_latest_session_id(
        root, "/home/zach/never-used"));

    g_rmdir(root);
}

/* Only transcripts count; a stray file in the folder is not a session. */
static void
test_find_latest_session_id_ignores_non_transcripts(void)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *found = NULL;
    g_autofree gchar *stray = NULL;
    g_autofree gchar *dir = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *cwd = "/home/zach/work2";

    root = g_dir_make_tmp("ai-glib-tmux-XXXXXX", &error);
    g_assert_no_error(error);

    write_transcript(root, cwd, "real-session", 1000000);

    /* Newer, but not a transcript. */
    {
        g_autofree gchar *path = ai_claude_tmux_client_compute_jsonl_path(
            root, cwd, "x");
        dir = g_path_get_dirname(path);
    }
    stray = g_build_filename(dir, "notes.txt", NULL);
    g_file_set_contents(stray, "hi", -1, &error);
    g_assert_no_error(error);

    found = ai_claude_tmux_client_find_latest_session_id(root, cwd);
    g_assert_cmpstr(found, ==, "real-session");

    g_remove(stray);
    remove_transcript(root, cwd, "real-session");
}

/* The property exists and round-trips; it is off by default. */
static void
test_continue_session_property(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
    gboolean value = TRUE;

    g_object_get(client, "continue-session", &value, NULL);
    g_assert_false(value);

    g_object_set(client, "continue-session", TRUE, NULL);
    g_object_get(client, "continue-session", &value, NULL);
    g_assert_true(value);
}

static void
test_compute_jsonl_path_empty_project_dir_uses_default(void)
{
    /* Empty-string project_dir behaves like NULL. */
    g_autofree gchar *a;
    g_autofree gchar *b;
    a = ai_claude_tmux_client_compute_jsonl_path(NULL, "/x", "u");
    b = ai_claude_tmux_client_compute_jsonl_path("",   "/x", "u");
    g_assert_cmpstr(a, ==, b);
}

static void
test_compute_jsonl_path_explicit_root(void)
{
    g_autofree gchar *path;
    path = ai_claude_tmux_client_compute_jsonl_path(
        "/tmp/fake-claude", "/var/home/zach/Documents/clawd",
        "deadbeef-1234");
    g_assert_cmpstr(path, ==,
        "/tmp/fake-claude/-var-home-zach-Documents-clawd/"
        "deadbeef-1234.jsonl");
}

static void
test_compute_jsonl_path_root_cwd(void)
{
    g_autofree gchar *path;
    path = ai_claude_tmux_client_compute_jsonl_path(
        "/tmp/r", "/", "uu");
    g_assert_cmpstr(path, ==, "/tmp/r/-/uu.jsonl");
}

/* ================================================================== */
/* parse_jsonl                                                         */
/* ================================================================== */

/*
 * The transcript shape (from real claude transcripts on this host):
 *   {"type":"assistant","sessionId":"...",
 *    "message":{"role":"assistant","content":[{"type":"text","text":"..."}],
 *               "model":"...","stop_reason":"end_turn",
 *               "usage":{"input_tokens":N,"output_tokens":N}},
 *    ...}
 *
 * The parser must:
 *   - skip non-assistant entries (queue-operation, user, attachment, ...)
 *   - tolerate malformed lines (partial writes)
 *   - prefer the LAST assistant entry (turn may have multiple)
 *   - concatenate every text block; ignore tool_use / thinking blocks
 *   - extract usage from message.usage
 *   - extract cost from either top-level or message-level total_cost_usd
 */

static const gchar *VALID_TRANSCRIPT_SIMPLE =
    /* irrelevant queue entry (must be ignored) */
    "{\"type\":\"queue-operation\",\"operation\":\"x\","
        "\"sessionId\":\"abc\",\"timestamp\":\"t\"}\n"
    /* user turn */
    "{\"type\":\"user\",\"sessionId\":\"abc\","
        "\"message\":{\"role\":\"user\","
        "\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}}\n"
    /* assistant turn */
    "{\"type\":\"assistant\",\"sessionId\":\"abc\","
        "\"message\":{\"role\":\"assistant\","
        "\"content\":[{\"type\":\"text\",\"text\":\"hello!\"}],"
        "\"model\":\"claude-opus-4-7\","
        "\"stop_reason\":\"end_turn\","
        "\"usage\":{\"input_tokens\":12,\"output_tokens\":34}}}\n";

static void
test_parse_jsonl_simple(void)
{
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    AiUsage *usage;
    gdouble cost = -1.0;

    r = ai_claude_tmux_client_parse_jsonl(
        VALID_TRANSCRIPT_SIMPLE, NULL, &cost, &error);
    g_assert_no_error(error);
    g_assert_nonnull(r);

    g_assert_cmpstr(ai_response_get_id(r), ==, "abc");
    text = ai_response_get_text(r);
    g_assert_cmpstr(text, ==, "hello!");

    usage = ai_response_get_usage(r);
    g_assert_nonnull(usage);
    g_assert_cmpint(ai_usage_get_input_tokens(usage), ==, 12);
    g_assert_cmpint(ai_usage_get_output_tokens(usage), ==, 34);

    g_assert_cmpint(ai_response_get_stop_reason(r), ==,
                    AI_STOP_REASON_END_TURN);

    /* No cost field in the fixture. */
    g_assert_cmpfloat(cost, ==, 0.0);
}

/*
 * With no model given, the transcript names the one that answered, and a
 * line Claude Code made up itself is not one (VENTURE #1082).
 */
static void
test_parse_jsonl_model_is_the_answering_one(void)
{
    g_autofree gchar *text = g_strconcat(
        VALID_TRANSCRIPT_SIMPLE,
        "{\"type\":\"assistant\",\"sessionId\":\"abc\","
            "\"message\":{\"role\":\"assistant\","
            "\"model\":\"<synthetic>\",\"content\":["
            "{\"type\":\"text\",\"text\":\"API Error\"}]}}\n", NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(AiResponse) r = NULL;
    gdouble cost = 0.0;

    r = ai_claude_tmux_client_parse_jsonl(text, NULL, &cost, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(ai_response_get_model(r), ==, "claude-opus-4-7");
}

static void
test_parse_jsonl_explicit_model_override(void)
{
    /* When the caller passes a model, the AiResponse records it
     * (instead of the model field from the transcript). */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;

    r = ai_claude_tmux_client_parse_jsonl(
        VALID_TRANSCRIPT_SIMPLE, "sonnet", NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(r);
    g_assert_cmpstr(ai_response_get_model(r), ==, "sonnet");
}

static void
test_parse_jsonl_no_assistant(void)
{
    /* Transcript that has user entries but no assistant entry should
     * fail — there's no response to return. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;

    const gchar *t =
        "{\"type\":\"user\",\"sessionId\":\"x\",\"message\":{\"role\":\"user\","
        "\"content\":[{\"type\":\"text\",\"text\":\"hello\"}]}}\n";

    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    g_assert_null(r);
    g_assert_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR);
}

static void
test_parse_jsonl_empty(void)
{
    /* Empty transcript → no assistant entry → error. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;

    r = ai_claude_tmux_client_parse_jsonl("", NULL, NULL, &error);
    g_assert_null(r);
    g_assert_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR);
}

static void
test_parse_jsonl_skips_corrupt_lines(void)
{
    /* A half-written line in the middle of the file must be skipped
     * without aborting parsing.  This race actually happens — claude
     * writes the transcript incrementally and we tail-read it. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    const gchar *t =
        /* A truncated line — claude was mid-write when we read.  Note
         * the trailing \n so g_strsplit sees this as its own line. */
        "{\"type\":\"queue-operation\",\n"
        /* Well-formed line that must still be parsed. */
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\",\"text\":\"survived\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(r);
    text = ai_response_get_text(r);
    g_assert_cmpstr(text, ==, "survived");
}

static void
test_parse_jsonl_blank_lines(void)
{
    /* Blank lines must be tolerated.  Empty input → no assistant, but
     * blank lines mixed with valid content must not break parsing. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    const gchar *t =
        "\n\n"
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\",\"text\":\"ok\"}]}}\n"
        "\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    g_assert_no_error(error);
    text = ai_response_get_text(r);
    g_assert_cmpstr(text, ==, "ok");
}

static void
test_parse_jsonl_multiple_assistant_entries(void)
{
    /* A single turn may produce multiple assistant entries when the
     * model calls tools mid-turn.  We want the LAST one (it carries
     * the final text reply). */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\",\"text\":\"thinking aloud...\"},"
                         "{\"type\":\"tool_use\",\"id\":\"u1\","
                          "\"name\":\"Bash\",\"input\":{}}],"
            "\"stop_reason\":\"tool_use\"}}\n"
        "{\"type\":\"user\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"user\","
            "\"content\":[{\"type\":\"tool_result\","
                          "\"tool_use_id\":\"u1\","
                          "\"content\":\"output\"}]}}\n"
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\",\"text\":\"FINAL answer\"}],"
            "\"stop_reason\":\"end_turn\","
            "\"usage\":{\"input_tokens\":100,\"output_tokens\":5}}}\n";

    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    g_assert_no_error(error);
    text = ai_response_get_text(r);
    g_assert_cmpstr(text, ==, "FINAL answer");
}

static void
test_parse_jsonl_tool_use_only(void)
{
    /* Assistant entry with only a tool_use block (no text).  Parser
     * should still produce a (textless) AiResponse, not an error. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"tool_use\",\"id\":\"u1\","
                          "\"name\":\"Bash\",\"input\":{}}],"
            "\"stop_reason\":\"tool_use\"}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(r);
    /* Empty / no text content. */
    text = ai_response_get_text(r);
    g_assert_true(text == NULL || text[0] == '\0');
}

static void
test_parse_jsonl_multiple_text_blocks(void)
{
    /* Multiple text blocks in the same message — concatenate in order. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\",\"text\":\"first \"},"
                         "{\"type\":\"text\",\"text\":\"second \"},"
                         "{\"type\":\"text\",\"text\":\"third\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    text = ai_response_get_text(r);
    g_assert_cmpstr(text, ==, "first second third");
}

static void
test_parse_jsonl_ignores_thinking(void)
{
    /* Thinking blocks are internal-only — never relayed to the user.
     * Same goes for redacted_thinking and any future internal block. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"thinking\","
                          "\"text\":\"reasoning here\"},"
                         "{\"type\":\"text\",\"text\":\"hi user\"},"
                         "{\"type\":\"redacted_thinking\","
                          "\"text\":\"hidden\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    text = ai_response_get_text(r);
    g_assert_cmpstr(text, ==, "hi user");
}

static void
test_parse_jsonl_multiline_text(void)
{
    /* Newlines inside text blocks are preserved verbatim — matrix
     * formatting depends on them. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\","
                          "\"text\":\"line one\\nline two\\nline three\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    text = ai_response_get_text(r);
    g_assert_cmpstr(text, ==, "line one\nline two\nline three");
}

static void
test_parse_jsonl_utf8_text(void)
{
    /* Non-ASCII content must round-trip cleanly. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    /* "café — résumé ✓" expressed as \uXXXX so the source file stays
     * plain ASCII. */
    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\","
                          "\"text\":\"caf\\u00e9 \\u2014 r\\u00e9sum\\u00e9 \\u2713\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    text = ai_response_get_text(r);
    /* Should decode to UTF-8 bytes: caf<C3 A9> <E2 80 94> r<C3 A9>sum<C3 A9> <E2 9C 93> */
    g_assert_cmpstr(text, ==,
        "caf\xC3\xA9 \xE2\x80\x94 r\xC3\xA9sum\xC3\xA9 \xE2\x9C\x93");
}

static void
test_parse_jsonl_usage_missing(void)
{
    /* If the assistant entry has no usage field, the AiResponse has
     * no usage attached.  Caller treats absence as "unknown cost". */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(r);
    g_assert_null(ai_response_get_usage(r));
}

static void
test_parse_jsonl_cost_toplevel(void)
{
    /* Some transcripts attach total_cost_usd at the top level, some
     * at the message level — parser must accept both. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    gdouble cost = -1.0;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"total_cost_usd\":0.0042,"
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, &cost, &error);
    g_assert_no_error(error);
    g_assert_cmpfloat(cost, >=, 0.0042 - 1e-9);
    g_assert_cmpfloat(cost, <=, 0.0042 + 1e-9);
}

static void
test_parse_jsonl_cost_message_level(void)
{
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    gdouble cost = -1.0;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"total_cost_usd\":0.123,"
            "\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, &cost, &error);
    g_assert_no_error(error);
    g_assert_cmpfloat(cost, >=, 0.123 - 1e-9);
    g_assert_cmpfloat(cost, <=, 0.123 + 1e-9);
}

static void
test_parse_jsonl_cost_absent(void)
{
    /* No cost field anywhere → cost_out is set to 0.0 (not left
     * uninitialized). */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    gdouble cost = -1.0;

    r = ai_claude_tmux_client_parse_jsonl(
        VALID_TRANSCRIPT_SIMPLE, NULL, &cost, &error);
    g_assert_no_error(error);
    g_assert_cmpfloat(cost, ==, 0.0);
}

static void
test_parse_jsonl_cost_out_null(void)
{
    /* Cost output parameter is optional. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;

    r = ai_claude_tmux_client_parse_jsonl(
        VALID_TRANSCRIPT_SIMPLE, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(r);
}

static void
test_parse_jsonl_session_id_from_assistant(void)
{
    /* sessionId at the top level of the assistant entry is captured. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"my-uuid-123\","
            "\"message\":{\"role\":\"assistant\","
            "\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(ai_response_get_id(r), ==, "my-uuid-123");
}

static void
test_parse_jsonl_message_with_no_content_array(void)
{
    /* Defensive: an assistant entry whose message has no content
     * field at all.  Still a valid entry shape — produce a textless
     * response, not an error. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"assistant\","
            "\"stop_reason\":\"end_turn\"}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(r);
    text = ai_response_get_text(r);
    g_assert_true(text == NULL || text[0] == '\0');
}

static void
test_parse_jsonl_wrong_role_skipped(void)
{
    /* Defensive: a type:"assistant" entry whose role isn't actually
     * "assistant" must be skipped (some future shape might use type
     * to mean something else). */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;

    const gchar *t =
        "{\"type\":\"assistant\",\"sessionId\":\"s\","
            "\"message\":{\"role\":\"system\","
            "\"content\":[{\"type\":\"text\",\"text\":\"nope\"}]}}\n";
    r = ai_claude_tmux_client_parse_jsonl(t, NULL, NULL, &error);
    /* No valid assistant entry → error. */
    g_assert_null(r);
    g_assert_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR);
}

static void
test_parse_jsonl_null_content(void)
{
    /* The C contract says content must not be NULL.  Cover the
     * defensive return-NULL behaviour. */
    g_autoptr(AiResponse) r = NULL;
    g_autoptr(GError) error = NULL;

    /* Programmatic NULL is rejected by g_return_val_if_fail; using
     * a critical handler trap makes the test deterministic. */
    if (g_test_subprocess())
    {
        r = ai_claude_tmux_client_parse_jsonl(NULL, NULL, NULL, &error);
        g_assert_null(r);
        return;
    }
    g_test_trap_subprocess(NULL, 0,
        G_TEST_SUBPROCESS_INHERIT_STDOUT |
        G_TEST_SUBPROCESS_INHERIT_STDERR);
    g_test_trap_assert_failed();
}

/* ================================================================== */
/* jsonl_has_accepted_prompt                                           */
/* ================================================================== */

/*
 * The submit-Enter loop polls this to decide whether the Enter
 * keystroke registered.  Acceptance has two shapes: a real
 * (non-compaction-summary) type:"user" entry, OR a
 * queue-operation/enqueue entry — the prompt was submitted while
 * claude was busy (e.g. auto-compacting a large resumed session) and
 * is safely queued.  Mistaking the queued case for a swallowed
 * keystroke is what caused us to retry 5x and kill claude
 * mid-compaction.
 */

static void
test_accepted_prompt_user_entry(void)
{
    /* claude was idle: the prompt became a real user turn. */
    const gchar *slice =
        "{\"type\":\"user\",\"message\":{\"role\":\"user\","
        "\"content\":[{\"type\":\"text\",\"text\":\"hello\"}]}}\n";
    g_assert_true(ai_claude_tmux_client_jsonl_has_accepted_prompt(slice));
}

static void
test_accepted_prompt_enqueued(void)
{
    /* claude was busy: the prompt was queued, not lost.  This is the
     * exact entry shape that previously read as "not ingested". */
    const gchar *slice =
        "{\"type\":\"queue-operation\",\"operation\":\"enqueue\","
        "\"content\":\"Current time: ...\\n\\nclawdbot: you alive?\"}\n";
    g_assert_true(ai_claude_tmux_client_jsonl_has_accepted_prompt(slice));
}

static void
test_accepted_prompt_compact_summary_excluded(void)
{
    /* A finished auto-compaction logs its summary as type:"user" with
     * isCompactSummary:true — claude talking to itself, NOT our
     * prompt landing.  Must not count as acceptance. */
    const gchar *slice =
        "{\"type\":\"system\",\"subtype\":\"compact_boundary\","
        "\"compactMetadata\":{\"trigger\":\"auto\"}}\n"
        "{\"type\":\"user\",\"isCompactSummary\":true,"
        "\"message\":{\"role\":\"user\",\"content\":\"<summary>\"}}\n";
    g_assert_false(ai_claude_tmux_client_jsonl_has_accepted_prompt(slice));
}

static void
test_accepted_prompt_dequeue_not_accepted(void)
{
    /* Only enqueue is acceptance; a dequeue marker alone is not. */
    const gchar *slice =
        "{\"type\":\"queue-operation\",\"operation\":\"dequeue\"}\n";
    g_assert_false(ai_claude_tmux_client_jsonl_has_accepted_prompt(slice));
}

static void
test_accepted_prompt_metadata_only(void)
{
    /* Resume-time metadata churn with no submission — not accepted. */
    const gchar *slice =
        "{\"type\":\"ai-title\",\"aiTitle\":\"Some title\"}\n"
        "{\"type\":\"permission-mode\","
        "\"permissionMode\":\"bypassPermissions\"}\n";
    g_assert_false(ai_claude_tmux_client_jsonl_has_accepted_prompt(slice));
}

static void
test_accepted_prompt_regression_slice(void)
{
    /* The actual post-watermark slice from the logged failure: a
     * queue-operation/enqueue followed by ai-title + permission-mode
     * metadata.  The old check looked only for type:"user" and so
     * declared the prompt lost; this must now read as accepted. */
    const gchar *slice =
        "{\"type\":\"queue-operation\",\"operation\":\"enqueue\","
        "\"timestamp\":\"2026-05-14T18:58:08.875Z\","
        "\"content\":\"clawdbot: you alive buddy?\"}\n"
        "{\"type\":\"ai-title\","
        "\"aiTitle\":\"Merge attachment download feature\"}\n"
        "{\"type\":\"permission-mode\","
        "\"permissionMode\":\"bypassPermissions\"}\n";
    g_assert_true(ai_claude_tmux_client_jsonl_has_accepted_prompt(slice));
}

static void
test_accepted_prompt_tolerates_corrupt_line(void)
{
    /* A half-written line (we tail-read a file claude writes
     * incrementally) must be skipped, not abort the scan. */
    const gchar *slice =
        "{\"type\":\"queue-operation\",\"operati\n"   /* truncated */
        "{\"type\":\"queue-operation\",\"operation\":\"enqueue\","
        "\"content\":\"x\"}\n";
    g_assert_true(ai_claude_tmux_client_jsonl_has_accepted_prompt(slice));
}

static void
test_accepted_prompt_empty(void)
{
    /* Empty slice — nothing written past the watermark yet. */
    g_assert_false(ai_claude_tmux_client_jsonl_has_accepted_prompt(""));
}

static void
test_accepted_prompt_summary_then_real_prompt(void)
{
    /* A compaction finishes (summary) and THEN our queued prompt is
     * dequeued into a real user turn — acceptance, found past the
     * compaction summary that precedes it. */
    const gchar *slice =
        "{\"type\":\"user\",\"isCompactSummary\":true,"
        "\"message\":{\"role\":\"user\",\"content\":\"<summary>\"}}\n"
        "{\"type\":\"user\",\"message\":{\"role\":\"user\","
        "\"content\":[{\"type\":\"text\",\"text\":\"the real prompt\"}]}}\n";
    g_assert_true(ai_claude_tmux_client_jsonl_has_accepted_prompt(slice));
}

/* ================================================================== */
/* cancellation                                                        */
/* ================================================================== */

typedef struct
{
    GMainLoop  *loop;
    AiResponse *response;   /* NULL on cancel/error */
    GError     *error;      /* set on cancel/error */
    gboolean    done;
} CancelTestCtx;

static void
on_cancelled_chat_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    CancelTestCtx *ctx = user_data;

    ctx->response = ai_provider_chat_finish(AI_PROVIDER(source),
                                            result, &ctx->error);
    ctx->done = TRUE;
    g_main_loop_quit(ctx->loop);
}

/*
 * A turn whose GCancellable is ALREADY cancelled before the worker
 * thread starts must fail fast AND — crucially — must never spawn a
 * tmux/claude session.  This is the hermetic half of the !stop/!kill
 * fix: the early-cancel guard returns before any process is launched.
 *
 * We prove "no spawn" by pointing the client's tmux binary at a fake
 * shell script that drops a marker file the instant it is invoked.  If
 * the guard works the marker never appears.  (GTask normalises the
 * reported error of any cancelled task to G_IO_ERROR_CANCELLED, so we
 * assert on that rather than the provider's own AI_ERROR_CANCELLED.)
 *
 * The other half — killing a session already in flight — is exercised
 * by manual integration testing, like the rest of the orchestration.
 */
static void
test_chat_precancelled_returns_cancelled(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
    g_autoptr(GCancellable) cancellable = g_cancellable_new();
    g_autoptr(AiMessage) msg = ai_message_new_user("hello");
    g_autoptr(GError) write_err = NULL;
    g_autofree gchar *tmpdir = NULL;
    g_autofree gchar *marker = NULL;
    g_autofree gchar *fake_tmux = NULL;
    g_autofree gchar *script = NULL;
    GList *messages = NULL;
    CancelTestCtx ctx = { 0 };

    tmpdir = g_dir_make_tmp("ai-glib-tmux-cancel-XXXXXX", &write_err);
    g_assert_no_error(write_err);
    marker = g_build_filename(tmpdir, "tmux-was-invoked", NULL);
    fake_tmux = g_build_filename(tmpdir, "fake-tmux", NULL);

    /* A fake tmux: touch the marker on ANY invocation, then succeed. */
    script = g_strdup_printf("#!/bin/sh\ntouch '%s'\nexit 0\n", marker);
    g_file_set_contents(fake_tmux, script, -1, &write_err);
    g_assert_no_error(write_err);
    g_assert_cmpint(g_chmod(fake_tmux, 0755), ==, 0);

    g_object_set(client, "tmux-path", fake_tmux, NULL);

    ctx.loop = g_main_loop_new(NULL, FALSE);
    messages = g_list_append(messages, msg);

    /* Cancel up front: this models a !kill landing before the queued
     * GTask is picked up by the thread pool. */
    g_cancellable_cancel(cancellable);

    ai_provider_chat_async(AI_PROVIDER(client), messages,
                           NULL, 0, NULL, cancellable,
                           on_cancelled_chat_finish, &ctx);

    g_main_loop_run(ctx.loop);

    g_assert_true(ctx.done);
    g_assert_null(ctx.response);
    g_assert_nonnull(ctx.error);
    g_assert_error(ctx.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

    /* The decisive check: the fake tmux must NEVER have run. */
    g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));

    g_clear_error(&ctx.error);
    g_list_free(messages);
    g_main_loop_unref(ctx.loop);

    g_unlink(fake_tmux);
    g_rmdir(tmpdir);
}

/* ================================================================== */
/* Dedicated tmux socket (-L)                                          */
/* ================================================================== */

/*
 * Background: every tmux command this client runs used to omit -L, so it
 * landed on the *default* server socket ($TMUX_TMPDIR/tmux-<uid>/default)
 * — the very same server a user gets from a bare `tmux`.  Our sessions sat
 * next to the user's hand-started ones on one shared server process, and
 * anything that killed that server took the user's work with it.  That is
 * not hypothetical: it cost a live working session on fai-vm.
 *
 * A dedicated socket makes the two physically invisible to each other.
 * The two tests below lock that shut from both ends — every argv we build,
 * and the socket that actually appears on disk.
 */

/*
 * The socket name is a property, so an embedder can brand it ("libreclaw")
 * — but it must never be settable to nothing.  An empty socket name would
 * emit a bare "-L" followed by the subcommand, which tmux reads as a
 * socket literally named "new-session"; worse, any code that treated
 * empty as "no -L" would silently drop us back onto the shared default
 * server.  Empty and NULL therefore both snap back to the default.
 */
static void
test_socket_name_property(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
    g_autofree gchar *via_prop = NULL;

    /* Default is a private socket, never tmux's shared "default". */
    g_assert_cmpstr(ai_claude_tmux_client_get_socket_name(client), ==,
                    AI_CLAUDE_TMUX_DEFAULT_SOCKET);
    g_assert_cmpstr(ai_claude_tmux_client_get_socket_name(client), !=,
                    "default");

    ai_claude_tmux_client_set_socket_name(client, "libreclaw");
    g_assert_cmpstr(ai_claude_tmux_client_get_socket_name(client), ==,
                    "libreclaw");

    /* Round-trips through the GObject property too (bindings use this). */
    g_object_get(client, "socket-name", &via_prop, NULL);
    g_assert_cmpstr(via_prop, ==, "libreclaw");

    g_object_set(client, "socket-name", "other", NULL);
    g_assert_cmpstr(ai_claude_tmux_client_get_socket_name(client), ==,
                    "other");

    /* Empty and NULL both restore the default rather than clearing it. */
    ai_claude_tmux_client_set_socket_name(client, "");
    g_assert_cmpstr(ai_claude_tmux_client_get_socket_name(client), ==,
                    AI_CLAUDE_TMUX_DEFAULT_SOCKET);

    ai_claude_tmux_client_set_socket_name(client, "libreclaw");
    ai_claude_tmux_client_set_socket_name(client, NULL);
    g_assert_cmpstr(ai_claude_tmux_client_get_socket_name(client), ==,
                    AI_CLAUDE_TMUX_DEFAULT_SOCKET);
}

/*
 * Drive one turn against a fake tmux that records every argv it is handed,
 * then assert EVERY invocation carried "-L <socket>".
 *
 * This has to hold for all of them, not just new-session: a stray
 * `kill-session` or `send-keys` without -L is aimed straight at the user's
 * server.
 *
 * The turn itself is expected to fail — the fake tmux never starts a real
 * claude, so the SessionStart ready-file never appears and the turn ends at
 * the startup deadline.  We only care about what got spawned on the way.
 */
static void
test_socket_every_invocation_uses_dedicated_socket(void)
{
    g_autoptr(AiClaudeTmuxClient) client = ai_claude_tmux_client_new();
    g_autoptr(AiMessage) msg = ai_message_new_user("hello");
    g_autoptr(GError) err = NULL;
    g_autofree gchar *tmpdir = NULL;
    g_autofree gchar *logfile = NULL;
    g_autofree gchar *fake_tmux = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *log_contents = NULL;
    g_auto(GStrv) lines = NULL;
    GList *messages = NULL;
    CancelTestCtx ctx = { 0 };
    guint i;
    guint seen = 0;

    tmpdir = g_dir_make_tmp("ai-glib-tmux-socket-XXXXXX", &err);
    g_assert_no_error(err);
    logfile = g_build_filename(tmpdir, "tmux-argv.log", NULL);
    fake_tmux = g_build_filename(tmpdir, "fake-tmux", NULL);

    /*
     * Record the whole argv, one invocation per line.  has-session must
     * exit non-zero, otherwise the orphan reaper concludes there is a
     * stale session to kill and the log gains a turn-dependent line.
     */
    script = g_strdup_printf(
        "#!/bin/sh\n"
        "printf '%%s\\n' \"$*\" >> '%s'\n"
        "for a in \"$@\"; do\n"
        "  if [ \"$a\" = has-session ]; then exit 1; fi\n"
        "done\n"
        "exit 0\n",
        logfile);
    g_file_set_contents(fake_tmux, script, -1, &err);
    g_assert_no_error(err);
    g_assert_cmpint(g_chmod(fake_tmux, 0755), ==, 0);

    g_object_set(client,
                 "tmux-path", fake_tmux,
                 "socket-name", "test-socket",
                 "startup-timeout-ms", 1200,
                 "command-timeout-ms", 5000,
                 NULL);

    ctx.loop = g_main_loop_new(NULL, FALSE);
    messages = g_list_append(messages, msg);

    ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 0, NULL,
                           NULL, on_cancelled_chat_finish, &ctx);
    g_main_loop_run(ctx.loop);

    g_assert_true(ctx.done);
    /* Expected: claude never became ready behind the fake tmux. */
    g_clear_error(&ctx.error);
    g_clear_object(&ctx.response);

    g_file_get_contents(logfile, &log_contents, NULL, &err);
    g_assert_no_error(err);

    lines = g_strsplit(log_contents, "\n", -1);
    for (i = 0; lines[i] != NULL; i++)
    {
        if (lines[i][0] == '\0')
            continue;
        seen++;
        if (!g_str_has_prefix(lines[i], "-L test-socket "))
        {
            g_test_fail_printf(
                "tmux invoked without '-L test-socket' — this command "
                "would hit the user's own default socket: 'tmux %s'",
                lines[i]);
        }
    }

    /* Guard against a vacuous pass: the fake tmux really did run. */
    g_assert_cmpuint(seen, >, 0);

    /*
     * The server is also made durable up front.  Without `exit-empty off`
     * the tmux server exits with its last session — i.e. after every turn
     * — and each replacement server is born into whatever cgroup that
     * turn happened to run in, dying with it and taking any sibling
     * sessions along.
     */
    g_assert_nonnull(strstr(log_contents, "start-server"));
    g_assert_nonnull(strstr(log_contents, "set-option -s exit-empty off"));

    g_list_free(messages);
    g_main_loop_unref(ctx.loop);
    g_unlink(logfile);
    g_unlink(fake_tmux);
    g_rmdir(tmpdir);
}

/*
 * Kill every tmux server holding a socket in @socket_dir, so a failed run
 * cannot strand a server.  Safe by construction: @socket_dir lives under
 * the test's private TMUX_TMPDIR, so the user's real sockets are not in it.
 */
static void
kill_tmux_servers_in(const gchar *socket_dir)
{
    g_autoptr(GDir) dir = g_dir_open(socket_dir, 0, NULL);
    const gchar *name;

    if (dir == NULL)
        return;

    while ((name = g_dir_read_name(dir)) != NULL)
    {
        const gchar *argv[] = { "tmux", "-L", name, "kill-server", NULL };
        g_spawn_sync(NULL, (gchar **) argv, NULL,
                     G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL
                         | G_SPAWN_STDERR_TO_DEV_NULL,
                     NULL, NULL, NULL, NULL, NULL, NULL);
    }
}

/*
 * The reported symptom, reproduced against a real tmux: after a turn, the
 * default socket must not exist at all.
 *
 * Hermetic and zero-risk — TMUX_TMPDIR is redirected into a private temp
 * dir for the duration, so this test can neither see nor disturb the
 * developer's (or CI's) real tmux sessions.  claude is stubbed by a script
 * that just sleeps, which keeps the session alive long enough to inspect;
 * debug-preserve-tmux stops the failure path from tearing it down first.
 */
static void
test_socket_real_tmux_never_touches_default_socket(void)
{
    g_autoptr(AiClaudeTmuxClient) client = NULL;
    g_autoptr(AiMessage) msg = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *old_tmux_tmpdir = NULL;
    g_autofree gchar *old_claude_path = NULL;
    g_autofree gchar *tmpdir = NULL;
    g_autofree gchar *fake_claude = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *socket_dir = NULL;
    g_autofree gchar *default_sock = NULL;
    g_autofree gchar *ours_sock = NULL;
    GList *messages = NULL;
    CancelTestCtx ctx = { 0 };
    gboolean default_existed;
    gboolean ours_existed;

    {
        /* transfer full — must be freed even though we only test != NULL */
        g_autofree gchar *tmux_bin = g_find_program_in_path("tmux");
        if (tmux_bin == NULL)
        {
            g_test_skip("tmux not on PATH");
            return;
        }
    }

    old_tmux_tmpdir = g_strdup(g_getenv("TMUX_TMPDIR"));
    old_claude_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));

    tmpdir = g_dir_make_tmp("ai-glib-tmux-realsock-XXXXXX", &err);
    g_assert_no_error(err);
    fake_claude = g_build_filename(tmpdir, "fake-claude", NULL);

    /* Ignore every argument, just stay alive so the session persists. */
    script = g_strdup("#!/bin/sh\nexec sleep 30\n");
    g_file_set_contents(fake_claude, script, -1, &err);
    g_assert_no_error(err);
    g_assert_cmpint(g_chmod(fake_claude, 0755), ==, 0);

    g_setenv("TMUX_TMPDIR", tmpdir, TRUE);
    g_setenv("CLAUDE_CODE_PATH", fake_claude, TRUE);

    client = ai_claude_tmux_client_new();
    msg = ai_message_new_user("hello");
    g_object_set(client,
                 "startup-timeout-ms", 1500,
                 "command-timeout-ms", 5000,
                 "debug-preserve-tmux", TRUE,
                 NULL);

    ctx.loop = g_main_loop_new(NULL, FALSE);
    messages = g_list_append(messages, msg);

    ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 0, NULL,
                           NULL, on_cancelled_chat_finish, &ctx);
    g_main_loop_run(ctx.loop);
    g_assert_true(ctx.done);
    g_clear_error(&ctx.error);
    g_clear_object(&ctx.response);

    socket_dir = g_strdup_printf("%s/tmux-%u", tmpdir, (guint) getuid());
    default_sock = g_build_filename(socket_dir, "default", NULL);
    ours_sock = g_build_filename(
        socket_dir, ai_claude_tmux_client_get_socket_name(client), NULL);
    default_existed = g_file_test(default_sock, G_FILE_TEST_EXISTS);
    ours_existed = g_file_test(ours_sock, G_FILE_TEST_EXISTS);

    /* Tear the server down before asserting, so a failure cannot leak it. */
    kill_tmux_servers_in(socket_dir);

    if (old_tmux_tmpdir != NULL)
        g_setenv("TMUX_TMPDIR", old_tmux_tmpdir, TRUE);
    else
        g_unsetenv("TMUX_TMPDIR");
    if (old_claude_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", old_claude_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");

    /*
     * THE assertion.  A default socket here means we spawned onto the
     * shared server — the exact condition that reaped a user's session.
     */
    if (default_existed)
    {
        g_test_fail_printf(
            "tmux spawned on the DEFAULT socket (%s): LibreClaw is sharing "
            "a server with the user's own tmux sessions", default_sock);
    }

    /*
     * Guard against a vacuous pass: "no default socket" is only evidence
     * of isolation if we actually started a server somewhere.  Had the
     * turn died before reaching tmux, neither socket would exist and the
     * check above would pass while proving nothing.
     */
    if (!ours_existed)
    {
        g_test_fail_printf(
            "no tmux server on our own socket (%s) either — the turn never "
            "reached tmux, so this test proved nothing", ours_sock);
    }

    g_list_free(messages);
    g_main_loop_unref(ctx.loop);
    g_unlink(fake_claude);
}

/* ================================================================== */
/* sentinel / inactivity wait                                          */
/* ================================================================== */

/* Sentinel already present before the wait begins -> immediate success. */
static void
test_sentinel_or_idle_sentinel_present(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree gchar *tmpdir =
        g_dir_make_tmp("ai-glib-idle-pre-XXXXXX", &err);
    g_autofree gchar *sentinel = NULL;
    g_autofree gchar *activity = NULL;
    gboolean ok;

    g_assert_no_error(err);
    sentinel = g_build_filename(tmpdir, "done", NULL);
    activity = g_build_filename(tmpdir, "transcript.jsonl", NULL);

    /* Sentinel exists up front; the function must return at once. */
    g_file_set_contents(sentinel, "", 0, &err);
    g_assert_no_error(err);

    ok = ai_claude_tmux_client_wait_for_sentinel_or_idle(
             sentinel, activity, 5000, NULL, &err);

    g_assert_no_error(err);
    g_assert_true(ok);

    g_unlink(sentinel);
    g_rmdir(tmpdir);
}

/* An already-cancelled cancellable -> AI_ERROR_CANCELLED, fast. */
static void
test_sentinel_or_idle_cancelled(void)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GCancellable) cancellable = g_cancellable_new();
    g_autofree gchar *tmpdir =
        g_dir_make_tmp("ai-glib-idle-cancel-XXXXXX", &err);
    g_autofree gchar *sentinel = NULL;
    g_autofree gchar *activity = NULL;
    gboolean ok;

    g_assert_no_error(err);
    sentinel = g_build_filename(tmpdir, "done", NULL);
    activity = g_build_filename(tmpdir, "transcript.jsonl", NULL);

    g_cancellable_cancel(cancellable);

    ok = ai_claude_tmux_client_wait_for_sentinel_or_idle(
             sentinel, activity, 5000, cancellable, &err);

    g_assert_false(ok);
    g_assert_error(err, AI_ERROR, AI_ERROR_CANCELLED);

    g_rmdir(tmpdir);
}

/* No sentinel and no transcript growth -> times out after the idle
 * budget with AI_ERROR_TIMEOUT. */
static void
test_sentinel_or_idle_times_out_when_silent(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree gchar *tmpdir =
        g_dir_make_tmp("ai-glib-idle-silent-XXXXXX", &err);
    g_autofree gchar *sentinel = NULL;
    g_autofree gchar *activity = NULL;
    gboolean ok;

    g_assert_no_error(err);
    sentinel = g_build_filename(tmpdir, "done", NULL);
    activity = g_build_filename(tmpdir, "transcript.jsonl", NULL);

    /* A static (never-growing) transcript models a wedged turn. */
    g_file_set_contents(activity, "stuck\n", -1, &err);
    g_assert_no_error(err);

    ok = ai_claude_tmux_client_wait_for_sentinel_or_idle(
             sentinel, activity, 150, NULL, &err);

    g_assert_false(ok);
    g_assert_error(err, AI_ERROR, AI_ERROR_TIMEOUT);

    g_unlink(activity);
    g_rmdir(tmpdir);
}

typedef struct
{
    gchar *activity_path;
    gchar *sentinel_path;
    gint   steps;
    gint   step_sleep_ms;
} IdleActivityCtx;

static gpointer
idle_activity_thread(gpointer data)
{
    IdleActivityCtx *c = data;
    GString *buf = g_string_new(NULL);
    gint i;

    /* Grow the transcript repeatedly — each write is claude making
     * progress on a long turn — then touch the sentinel to finish. */
    for (i = 0; i < c->steps; i++) {
        g_usleep((gulong)c->step_sleep_ms * 1000);
        g_string_append(buf, "more transcript data\n");
        g_file_set_contents(c->activity_path, buf->str, buf->len, NULL);
    }
    g_file_set_contents(c->sentinel_path, "", 0, NULL);

    g_string_free(buf, TRUE);
    return NULL;
}

/*
 * The decisive test for the fix: a turn that runs far longer than the
 * idle budget but keeps the transcript growing must NOT time out.  With
 * a 300 ms idle budget and growth every 150 ms, a hard wall-clock
 * timeout would have fired at 300 ms — well before the sentinel appears
 * at ~600 ms — and killed the turn.  The inactivity reset keeps it alive
 * until completion.
 */
static void
test_sentinel_or_idle_activity_keeps_alive(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree gchar *tmpdir =
        g_dir_make_tmp("ai-glib-idle-active-XXXXXX", &err);
    g_autofree gchar *sentinel = NULL;
    g_autofree gchar *activity = NULL;
    IdleActivityCtx c = { 0 };
    GThread *th;
    gboolean ok;

    g_assert_no_error(err);
    sentinel = g_build_filename(tmpdir, "done", NULL);
    activity = g_build_filename(tmpdir, "transcript.jsonl", NULL);

    g_file_set_contents(activity, "", 0, &err);
    g_assert_no_error(err);

    c.activity_path = activity;
    c.sentinel_path = sentinel;
    c.steps = 4;
    c.step_sleep_ms = 150;

    th = g_thread_new("idle-activity", idle_activity_thread, &c);

    ok = ai_claude_tmux_client_wait_for_sentinel_or_idle(
             sentinel, activity, 300, NULL, &err);

    g_thread_join(th);

    g_assert_no_error(err);
    g_assert_true(ok);

    g_unlink(activity);
    g_unlink(sentinel);
    g_rmdir(tmpdir);
}

/* ================================================================== */
/* main                                                                */
/* ================================================================== */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* class basics */
    g_test_add_func("/claude-tmux/new", test_new);
    g_test_add_func("/claude-tmux/new-with-config", test_new_with_config);
    g_test_add_func("/claude-tmux/default-model", test_default_model);
    g_test_add_func("/claude-tmux/lists-opus-5-5", test_lists_opus_5_5);
    g_test_add_func("/claude-tmux/provider-interface", test_provider_interface);
    g_test_add_func("/claude-tmux/cancel/precancelled-no-spawn",
                    test_chat_precancelled_returns_cancelled);

    /* sentinel / inactivity wait */
    g_test_add_func("/claude-tmux/idle/sentinel-present",
                    test_sentinel_or_idle_sentinel_present);
    g_test_add_func("/claude-tmux/idle/cancelled",
                    test_sentinel_or_idle_cancelled);
    g_test_add_func("/claude-tmux/idle/times-out-when-silent",
                    test_sentinel_or_idle_times_out_when_silent);
    g_test_add_func("/claude-tmux/idle/activity-keeps-alive",
                    test_sentinel_or_idle_activity_keeps_alive);

    /* properties */
    g_test_add_func("/claude-tmux/prop/tmux-path", test_tmux_path_property);
    g_test_add_func("/claude-tmux/prop/claude-project-dir",
                    test_claude_project_dir_property);
    g_test_add_func("/claude-tmux/prop/timeouts", test_timeouts);
    g_test_add_func("/claude-tmux/prop/skip-permissions",
                    test_skip_permissions);
    g_test_add_func("/claude-tmux/prop/keep-artifacts", test_keep_artifacts);
    g_test_add_func("/claude-tmux/prop/prompt-resend-interval",
                    test_prompt_resend_interval);
    g_test_add_func("/claude-tmux/prop/max-prompt-send-attempts",
                    test_max_prompt_send_attempts);
    g_test_add_func("/claude-tmux/prop/dismiss-resume-prompt",
                    test_dismiss_resume_prompt);
    g_test_add_func("/claude-tmux/prop/prompt-send-exponential-backoff",
                    test_prompt_send_exponential_backoff);
    g_test_add_func("/claude-tmux/prop/prompt-send-exp-backoff-gobject",
                    test_prompt_send_exponential_backoff_property);
    g_test_add_func("/claude-tmux/prop/command-timeout-ms-default",
                    test_command_timeout_ms_default);
    g_test_add_func("/claude-tmux/prop/command-timeout-ms",
                    test_command_timeout_ms_property);
    g_test_add_func("/claude-tmux/prop/total-cost-initial",
                    test_total_cost_initial);

    /* encode_cwd */
    g_test_add_func("/claude-tmux/encode-cwd/typical",
                    test_encode_cwd_typical);
    g_test_add_func("/claude-tmux/encode-cwd/var-home",
                    test_encode_cwd_var_home);
    g_test_add_func("/claude-tmux/encode-cwd/root", test_encode_cwd_root);
    g_test_add_func("/claude-tmux/encode-cwd/empty", test_encode_cwd_empty);
    g_test_add_func("/claude-tmux/encode-cwd/trailing-slash",
                    test_encode_cwd_trailing_slash);
    g_test_add_func("/claude-tmux/encode-cwd/double-slash",
                    test_encode_cwd_double_slash);
    g_test_add_func("/claude-tmux/encode-cwd/dots-and-dashes",
                    test_encode_cwd_punctuation);
    g_test_add_func("/claude-tmux/encode-cwd/unicode",
                    test_encode_cwd_unicode);

    /* continue-session */
    g_test_add_func("/claude-tmux/continue-session/picks-newest",
                    test_find_latest_session_id_picks_newest);
    g_test_add_func("/claude-tmux/continue-session/empty",
                    test_find_latest_session_id_empty);
    g_test_add_func("/claude-tmux/continue-session/ignores-non-transcripts",
                    test_find_latest_session_id_ignores_non_transcripts);
    g_test_add_func("/claude-tmux/continue-session/property",
                    test_continue_session_property);

    /* compute_jsonl_path */
    g_test_add_func("/claude-tmux/jsonl-path/default-root",
                    test_compute_jsonl_path_default_root);
    g_test_add_func("/claude-tmux/jsonl-path/empty-project-dir",
                    test_compute_jsonl_path_empty_project_dir_uses_default);
    g_test_add_func("/claude-tmux/jsonl-path/explicit-root",
                    test_compute_jsonl_path_explicit_root);
    g_test_add_func("/claude-tmux/jsonl-path/root-cwd",
                    test_compute_jsonl_path_root_cwd);

    /* parse_jsonl */
    g_test_add_func("/claude-tmux/parse/simple", test_parse_jsonl_simple);
    g_test_add_func("/claude-tmux/parse/explicit-model-override",
                    test_parse_jsonl_explicit_model_override);
    g_test_add_func("/claude-tmux/parse-jsonl/model-is-the-answering-one",
                    test_parse_jsonl_model_is_the_answering_one);
    g_test_add_func("/claude-tmux/parse/no-assistant",
                    test_parse_jsonl_no_assistant);
    g_test_add_func("/claude-tmux/parse/empty", test_parse_jsonl_empty);
    g_test_add_func("/claude-tmux/parse/skips-corrupt-lines",
                    test_parse_jsonl_skips_corrupt_lines);
    g_test_add_func("/claude-tmux/parse/blank-lines",
                    test_parse_jsonl_blank_lines);
    g_test_add_func("/claude-tmux/parse/multiple-assistant",
                    test_parse_jsonl_multiple_assistant_entries);
    g_test_add_func("/claude-tmux/parse/tool-use-only",
                    test_parse_jsonl_tool_use_only);
    g_test_add_func("/claude-tmux/parse/multiple-text-blocks",
                    test_parse_jsonl_multiple_text_blocks);
    g_test_add_func("/claude-tmux/parse/ignores-thinking",
                    test_parse_jsonl_ignores_thinking);
    g_test_add_func("/claude-tmux/parse/multiline-text",
                    test_parse_jsonl_multiline_text);
    g_test_add_func("/claude-tmux/parse/utf8-text",
                    test_parse_jsonl_utf8_text);
    g_test_add_func("/claude-tmux/parse/usage-missing",
                    test_parse_jsonl_usage_missing);
    g_test_add_func("/claude-tmux/parse/cost-toplevel",
                    test_parse_jsonl_cost_toplevel);
    g_test_add_func("/claude-tmux/parse/cost-message-level",
                    test_parse_jsonl_cost_message_level);
    g_test_add_func("/claude-tmux/parse/cost-absent",
                    test_parse_jsonl_cost_absent);
    g_test_add_func("/claude-tmux/parse/cost-out-null",
                    test_parse_jsonl_cost_out_null);
    g_test_add_func("/claude-tmux/parse/session-id-from-assistant",
                    test_parse_jsonl_session_id_from_assistant);
    g_test_add_func("/claude-tmux/parse/no-content-array",
                    test_parse_jsonl_message_with_no_content_array);
    g_test_add_func("/claude-tmux/parse/wrong-role-skipped",
                    test_parse_jsonl_wrong_role_skipped);
    g_test_add_func("/claude-tmux/parse/null-content-rejected",
                    test_parse_jsonl_null_content);

    /* jsonl_has_accepted_prompt */
    g_test_add_func("/claude-tmux/accepted-prompt/user-entry",
                    test_accepted_prompt_user_entry);
    g_test_add_func("/claude-tmux/accepted-prompt/enqueued",
                    test_accepted_prompt_enqueued);
    g_test_add_func("/claude-tmux/accepted-prompt/compact-summary-excluded",
                    test_accepted_prompt_compact_summary_excluded);
    g_test_add_func("/claude-tmux/accepted-prompt/dequeue-not-accepted",
                    test_accepted_prompt_dequeue_not_accepted);
    g_test_add_func("/claude-tmux/accepted-prompt/metadata-only",
                    test_accepted_prompt_metadata_only);
    g_test_add_func("/claude-tmux/accepted-prompt/regression-slice",
                    test_accepted_prompt_regression_slice);
    g_test_add_func("/claude-tmux/accepted-prompt/tolerates-corrupt-line",
                    test_accepted_prompt_tolerates_corrupt_line);
    g_test_add_func("/claude-tmux/accepted-prompt/empty",
                    test_accepted_prompt_empty);
    g_test_add_func("/claude-tmux/accepted-prompt/summary-then-real-prompt",
                    test_accepted_prompt_summary_then_real_prompt);

    g_test_add_func("/claude-tmux/session-argv/plain-fresh",
                    test_tmux_session_argv_plain_fresh);
    g_test_add_func("/claude-tmux/session-argv/ollama-fresh",
                    test_tmux_session_argv_ollama_fresh);
    g_test_add_func("/claude-tmux/session-argv/ollama-resume",
                    test_tmux_session_argv_ollama_resume);
    g_test_add_func("/claude-tmux/session-argv/ollama-effort-skip",
                    test_tmux_session_argv_ollama_effort_skip);

    g_test_add_func("/claude-tmux/session-argv/dedicated-socket",
                    test_tmux_session_argv_dedicated_socket);

    g_test_add_func("/claude-tmux/paste-argv/bracketed",
                    test_tmux_paste_argv_is_bracketed);
    g_test_add_func("/claude-tmux/paste-argv/keeps-linefeeds",
                    test_tmux_paste_argv_keeps_linefeeds);
    g_test_add_func("/claude-tmux/paste-argv/target-and-cleanup",
                    test_tmux_paste_argv_targets_and_cleans_up);
    g_test_add_func("/claude-tmux/delivery-passes/default-and-setter",
                    test_tmux_delivery_passes_default_and_setter);

    /* Dedicated socket: never share the user's default tmux server. */
    g_test_add_func("/claude-tmux/socket/name-property",
                    test_socket_name_property);
    g_test_add_func("/claude-tmux/socket/every-invocation-has-L",
                    test_socket_every_invocation_uses_dedicated_socket);
    g_test_add_func("/claude-tmux/socket/real-tmux-avoids-default",
                    test_socket_real_tmux_never_touches_default_socket);

    return g_test_run();
}
