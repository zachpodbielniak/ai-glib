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

/* Refuses a launch when tools-disabled is set on a class that cannot
 * honour it.  Every path that starts a CLI calls it. */
gboolean ai_cli_client_check_tools_internal(AiCliClient *self, GError **error);
GList *ai_cli_client_messages_for_images(AiCliClient *self, GList *messages);
gchar *ai_cli_image_user_event(GList *messages, const gchar *text);
gchar *ai_cli_user_event(GList *messages, const gchar *text, const gchar *uuid);

gboolean
ai_cli_client_mcp_config_has_host(const gchar *path, gboolean toml);

gchar *
ai_cli_client_project_message(AiMessage *message);

gchar *
ai_cli_client_project_multimodal_message(AiMessage *message);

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
