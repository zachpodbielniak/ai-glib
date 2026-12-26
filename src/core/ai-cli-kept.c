/*
 * ai-cli-kept.c - A CLI process kept between two turns
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-cli-kept-private.h"
#include "core/ai-subprocess-util.h"

struct _AiCliKept
{
    gint              ref_count;    /* atomic */
    gint              claimed;      /* atomic; set once, by whoever wins */

    GSubprocess      *subprocess;
    GDataInputStream *output;       /* holds any line read ahead */
    gchar            *key;
    gchar            *session_id;
    GSource          *idle_source;  /* on the keeper's context, or NULL */
};

static gint kept_linger_ms;         /* atomic; 0: the default */

static AiCliKept *
kept_ref(AiCliKept *kept)
{
    g_atomic_int_inc(&kept->ref_count);
    return kept;
}

/*
 * The keeper: one thread, for the life of the program, whose only work is
 * two kinds of timer.  A turn's own context will not do.  libreclaw runs
 * each streamed turn on a private context that nobody iterates again, so
 * a limit armed there would never come due.
 */
static gpointer
keeper_main(gpointer data)
{
    GMainContext *context = data;
    g_autoptr(GMainLoop) loop = g_main_loop_new(context, FALSE);

    g_main_context_push_thread_default(context);
    g_main_loop_run(loop);
    g_main_context_pop_thread_default(context);

    return NULL;
}

/* The keeper's context, or NULL when its thread could not be made. */
static GMainContext *
keeper_context(void)
{
    static gsize ready = 0;
    static GMainContext *context = NULL;

    if (g_once_init_enter(&ready))
    {
        g_autoptr(GError) error = NULL;
        GThread *thread;

        context = g_main_context_new();
        thread = g_thread_try_new("ai-cli-keeper", keeper_main, context,
                                  &error);
        if (thread == NULL)
        {
            g_message("ai-cli: no thread to keep a CLI process with, so each "
                      "turn starts its own: %s", error->message);
            g_clear_pointer(&context, g_main_context_unref);
        }
        else
        {
            g_thread_unref(thread);
        }
        g_once_init_leave(&ready, 1);
    }

    return context;
}

gboolean
ai_cli_kept_available(void)
{
    return keeper_context() != NULL;
}

/* On the keeper: no turn came. */
static gboolean
on_kept_idle(gpointer user_data)
{
    AiCliKept *kept = user_data;

    if (ai_cli_kept_claim(kept))
    {
        g_debug("ai-cli: letting go of a CLI process no turn has used");
        ai_cli_kept_let_go(kept);
    }

    return G_SOURCE_REMOVE;
}

AiCliKept *
ai_cli_kept_new(
    GSubprocess      *subprocess,
    GDataInputStream *output,
    const gchar      *key,
    const gchar      *session_id,
    guint             idle_ms
){
    AiCliKept *kept;

    g_return_val_if_fail(G_IS_SUBPROCESS(subprocess), NULL);
    g_return_val_if_fail(G_IS_DATA_INPUT_STREAM(output), NULL);

    kept = g_new0(AiCliKept, 1);
    kept->ref_count = 1;
    kept->subprocess = g_object_ref(subprocess);
    kept->output = g_object_ref(output);
    kept->key = g_strdup(key);
    kept->session_id = g_strdup(session_id);

    if (idle_ms > 0 && keeper_context() != NULL)
    {
        kept->idle_source = g_timeout_source_new(idle_ms);
        g_source_set_callback(kept->idle_source, on_kept_idle, kept_ref(kept),
                              (GDestroyNotify)ai_cli_kept_unref);
        g_source_attach(kept->idle_source, keeper_context());
    }

    return kept;
}

void
ai_cli_kept_unref(AiCliKept *kept)
{
    if (kept == NULL || !g_atomic_int_dec_and_test(&kept->ref_count))
        return;

    /* The source holds a reference, so it is finished by now. */
    g_clear_pointer(&kept->idle_source, g_source_unref);
    g_clear_object(&kept->output);
    g_clear_object(&kept->subprocess);
    g_free(kept->key);
    g_free(kept->session_id);
    g_free(kept);
}

gboolean
ai_cli_kept_claim(AiCliKept *kept)
{
    g_return_val_if_fail(kept != NULL, FALSE);

    if (!g_atomic_int_compare_and_exchange(&kept->claimed, 0, 1))
        return FALSE;

    /* Harmless from inside its own callback. */
    if (kept->idle_source != NULL)
        g_source_destroy(kept->idle_source);

    return TRUE;
}

gboolean
ai_cli_kept_is_idle(AiCliKept *kept)
{
    g_return_val_if_fail(kept != NULL, FALSE);

    /* The identifier goes once GLib has reaped it: it ended by itself. */
    return g_atomic_int_get(&kept->claimed) == 0 &&
           g_subprocess_get_identifier(kept->subprocess) != NULL;
}

gboolean
ai_cli_kept_matches(
    AiCliKept   *kept,
    const gchar *key,
    const gchar *session_id
){
    g_return_val_if_fail(kept != NULL, FALSE);

    return session_id != NULL && session_id[0] != '\0' &&
           g_strcmp0(kept->session_id, session_id) == 0 &&
           g_strcmp0(kept->key, key) == 0;
}

GSubprocess *
ai_cli_kept_get_subprocess(AiCliKept *kept)
{
    g_return_val_if_fail(kept != NULL, NULL);

    return kept->subprocess;
}

GDataInputStream *
ai_cli_kept_get_output(AiCliKept *kept)
{
    g_return_val_if_fail(kept != NULL, NULL);

    return kept->output;
}

/* On the keeper: told to go a while ago, and still here. */
static gboolean
on_kept_linger(gpointer user_data)
{
    GSubprocess *subprocess = user_data;

    if (g_subprocess_get_identifier(subprocess) != NULL)
    {
        g_debug("ai-cli: a CLI process outlived its closed input; killing it");
        ai_subprocess_kill_tree_async(subprocess, AI_SUBPROCESS_TREE_GRACE_MS);
    }

    return G_SOURCE_REMOVE;
}

void
ai_cli_kept_let_go(AiCliKept *kept)
{
    g_autoptr(GSource) source = NULL;
    GOutputStream *input;
    guint linger = (guint)g_atomic_int_get(&kept_linger_ms);

    g_return_if_fail(kept != NULL);
    g_return_if_fail(g_atomic_int_get(&kept->claimed) != 0);

    input = g_subprocess_get_stdin_pipe(kept->subprocess);
    if (input != NULL)
        g_output_stream_close(input, NULL, NULL);

    if (g_subprocess_get_identifier(kept->subprocess) == NULL)
        return;

    source = g_timeout_source_new(linger > 0 ? linger : AI_CLI_KEPT_LINGER_MS);
    g_source_set_callback(source, on_kept_linger,
                          g_object_ref(kept->subprocess), g_object_unref);
    g_source_attach(source, keeper_context());
}

void
ai_cli_kept_set_linger_ms(guint linger_ms)
{
    g_atomic_int_set(&kept_linger_ms, (gint)linger_ms);
}
