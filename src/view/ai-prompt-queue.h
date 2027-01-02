/*
 * ai-prompt-queue.h - Bounded FIFO of follow-up submissions
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "model/ai-image-content.h"

G_BEGIN_DECLS

#define AI_TYPE_PROMPT_QUEUE (ai_prompt_queue_get_type())
G_DECLARE_FINAL_TYPE(AiPromptQueue, ai_prompt_queue, AI, PROMPT_QUEUE, GObject)

AiPromptQueue *
ai_prompt_queue_new(void);

guint
ai_prompt_queue_get_length(AiPromptQueue *self);

gboolean
ai_prompt_queue_push(
    AiPromptQueue  *self,
    const gchar    *text,
    GList          *images,
    gboolean        separate,
    GError        **error
);

const gchar *
ai_prompt_queue_peek(
    AiPromptQueue  *self,
    GList         **images
);

gchar *
ai_prompt_queue_pop(
    AiPromptQueue  *self,
    GList         **images
);

void
ai_prompt_queue_clear(AiPromptQueue *self);

const gchar *
ai_prompt_queue_get(
    AiPromptQueue  *self,
    guint           index,
    GList         **images
);

gboolean
ai_prompt_queue_replace(
    AiPromptQueue  *self,
    guint           index,
    const gchar    *text,
    gboolean        separate,
    GError        **error
);

gboolean
ai_prompt_queue_remove(
    AiPromptQueue *self,
    guint          index
);

gboolean
ai_prompt_queue_get_paused(AiPromptQueue *self);

void
ai_prompt_queue_set_paused(
    AiPromptQueue *self,
    gboolean       paused
);

JsonNode *
ai_prompt_queue_to_json(
    AiPromptQueue  *self,
    GHashTable    **out_files
);

guint
ai_prompt_queue_load_json(
    AiPromptQueue *self,
    JsonNode      *node,
    GHashTable    *files
);

G_END_DECLS
