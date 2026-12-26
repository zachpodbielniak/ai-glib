/*
 * ai-claude-code-client.h - Claude Code CLI client
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

#include "core/ai-cli-client.h"
#include "core/ai-config.h"

G_BEGIN_DECLS

#define AI_TYPE_CLAUDE_CODE_CLIENT (ai_claude_code_client_get_type())

G_DECLARE_FINAL_TYPE(AiClaudeCodeClient, ai_claude_code_client, AI, CLAUDE_CODE_CLIENT, AiCliClient)

/**
 * AI_CLAUDE_CODE_DEFAULT_MODEL:
 *
 * The default model for Claude Code clients.
 */
#define AI_CLAUDE_CODE_DEFAULT_MODEL "sonnet"

/*
 * Claude Code CLI model aliases.
 * These map to the --model argument of the claude CLI. The short aliases
 * float: the CLI resolves each to the newest model of that tier.
 */
#define AI_CLAUDE_CODE_MODEL_FABLE      "fable"
#define AI_CLAUDE_CODE_MODEL_OPUS       "opus"
#define AI_CLAUDE_CODE_MODEL_SONNET     "sonnet"
#define AI_CLAUDE_CODE_MODEL_HAIKU      "haiku"

/*
 * Claude 5 generation model IDs (5 to 5.6), also valid --model arguments.
 *
 * Use these to pin a generation instead of floating with the aliases above.
 * 1M context is the default and the maximum for this generation, so no
 * "[1m]"/"-1m" suffix exists or is accepted. The minor version follows a
 * hyphen, not a dot: "claude-opus-5-6". Haiku went from 4.5 to 5.5; there
 * is no "claude-haiku-5".
 */
#define AI_CLAUDE_CODE_MODEL_FABLE_5_2  "claude-fable-5-2"
#define AI_CLAUDE_CODE_MODEL_FABLE_5_1  "claude-fable-5-1"
#define AI_CLAUDE_CODE_MODEL_FABLE_5    "claude-fable-5"
#define AI_CLAUDE_CODE_MODEL_OPUS_5_6   "claude-opus-5-6"
#define AI_CLAUDE_CODE_MODEL_OPUS_5_5   "claude-opus-5-5"
#define AI_CLAUDE_CODE_MODEL_OPUS_5     "claude-opus-5"
#define AI_CLAUDE_CODE_MODEL_SONNET_5_6 "claude-sonnet-5-6"
#define AI_CLAUDE_CODE_MODEL_SONNET_5_5 "claude-sonnet-5-5"
#define AI_CLAUDE_CODE_MODEL_SONNET_5   "claude-sonnet-5"
#define AI_CLAUDE_CODE_MODEL_HAIKU_5_5  "claude-haiku-5-5"


AiClaudeCodeClient *
ai_claude_code_client_new(void);

AiClaudeCodeClient *
ai_claude_code_client_new_with_config(AiConfig *config);

gdouble
ai_claude_code_client_get_total_cost(AiClaudeCodeClient *self);

gboolean
ai_claude_code_client_get_skip_permissions(AiClaudeCodeClient *self);

void
ai_claude_code_client_set_skip_permissions(
    AiClaudeCodeClient *self,
    gboolean            skip
);

const gchar *
ai_claude_code_client_get_mcp_config_path(AiClaudeCodeClient *self);

void
ai_claude_code_client_set_mcp_config_path(AiClaudeCodeClient *self,
                                          const gchar        *path);

gboolean
ai_claude_code_client_has_kept_process(AiClaudeCodeClient *self);

void
ai_claude_code_client_end_kept_process(AiClaudeCodeClient *self);

G_END_DECLS
