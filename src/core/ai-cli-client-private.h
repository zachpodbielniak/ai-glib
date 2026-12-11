/*
 * ai-cli-client-private.h - Helpers shared by CLI provider implementations
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include "core/ai-cli-client.h"

G_BEGIN_DECLS

gboolean ai_cli_messages_have_images(GList *messages);

/*
 * Spawn from a launcher built by ai_cli_client_create_launcher().  The
 * child reports its process group and a pidfd before it execs, so a
 * kill still reaches the group after GLib reaps the child.  Every
 * in-tree spawn from such a launcher goes through here.
 */
GSubprocess *
ai_cli_launcher_spawnv(
    GSubprocessLauncher  *launcher,
    const gchar * const  *argv,
    GError              **error
);

/* Refuses a launch when tools-disabled is set on a class that cannot
 * honour it.  Every path that starts a CLI calls it. */
gboolean ai_cli_client_check_tools_internal(AiCliClient *self, GError **error);
GList *ai_cli_client_messages_for_images(AiCliClient *self, GList *messages);
gchar *ai_cli_image_user_event(GList *messages, const gchar *text);
gchar *ai_cli_user_event(GList *messages, const gchar *text, const gchar *uuid);

gboolean
ai_cli_client_mcp_config_has_host(const gchar *path, gboolean toml);

/*
 * How a CLI that failed says so.  Every failed run's GError ends with
 * " (exit N; stderr: <last 4 KiB>)" -- or "signal N" -- whatever the
 * message before it came from.  See docs/api-reference/ai-cli-client.org
 * ("Failure messages").
 */
gchar *
ai_cli_client_describe_exit(
    GSubprocess *subprocess,
    const gchar *stderr_data,
    const gchar *stdout_data
);

void
ai_cli_client_append_exit_detail(
    GError      *error,
    GSubprocess *subprocess,
    const gchar *stderr_data
);

GError *
ai_cli_client_new_exit_error(
    GSubprocess *subprocess,
    gint         code,
    const gchar *stderr_data,
    const gchar *stdout_data
);

gchar *
ai_cli_client_project_message(AiMessage *message);

gchar *
ai_cli_client_project_multimodal_message(AiMessage *message);

/*
 * ai_cli_client_set_line_error:
 * @obj: a line the CLI wrote to say a run failed
 * @reason: (nullable): a reason the caller already found on @obj
 * @error: return location for the error
 *
 * Sets an %AI_ERROR_CLI_EXECUTION error that says why the run failed.
 * The reason is @reason, else the "message" of an "error" object, else
 * the entries of "errors" joined with "; ", else "result" (or "text"
 * when there is no "result"), else "subtype".  A "code" on the line, or
 * on its "error" object, goes in front -- "permission-denied: <reason>"
 * -- unless the reason already contains it.  A line with no reason is
 * quoted after "Unknown error:", so the failure can still be diagnosed.
 * The reason, the code and the quoted line are each cut to 512 bytes on
 * a character boundary, with "..." appended.
 */
void
ai_cli_client_set_line_error(
    JsonObject   *obj,
    const gchar  *reason,
    GError      **error
);

/*
 * ai_cli_client_cost_micros:
 * @dollars: a cost in US dollars, as a CLI reported it
 *
 * Converts @dollars to millionths of a dollar, truncating.  The figure is
 * whatever the CLI wrote -- JSON's 1e400 reads as infinity -- and casting
 * a double that does not fit a #gint64 is undefined.
 *
 * Returns: the cost in micro-dollars, %G_MAXINT64 when it is too large
 * to hold, or -1 (unknown) when it is negative or not finite
 */
gint64
ai_cli_client_cost_micros(gdouble dollars);

void
ai_cli_client_mark_portable_context(AiCliClient *self);

GList *
ai_cli_client_messages_for_prompt(
    AiCliClient *self,
    GList       *messages
);

/*
 * For stream parsers: a turn boundary inside one run.  See
 * ai-cli-client.c and docs/providers/claude-code.org ("Background work
 * and late turns").
 */
void
ai_cli_stream_await_background(
    guint        n_open,
    const gchar *what
);

/*
 * For stream parsers: the run has failed, and is to end with a copy of
 * @error whatever its exit status or result line says.  See
 * ai-cli-client.c.
 */
void
ai_cli_stream_set_failure(const GError *error);

void
ai_cli_stream_append_turn_text(
    AiResponse  *response,
    const gchar *text
);

/*
 * One turn run with #AiCliClient:fork-session on.  Begun by whatever
 * runs a turn -- the base's synchronous and streamed paths, and a
 * subclass's own chat_async -- and ended exactly once with what the turn
 * produced.  See ai-cli-client.c ("The one-shot fork").
 */
typedef struct _AiCliForkTurn AiCliForkTurn;

AiCliForkTurn *
ai_cli_client_fork_turn_begin(AiCliClient *self);

void
ai_cli_client_fork_turn_end(
    AiCliClient   *self,
    AiCliForkTurn *turn,
    AiResponse    *response
);

AiResponse *
ai_cli_client_chat_sync_pipeline(
    AiCliClient   *self,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
);

G_END_DECLS
