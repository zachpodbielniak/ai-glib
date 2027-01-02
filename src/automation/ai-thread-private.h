/*
 * ai-thread-private.h - A thread's inbox, and what it asks, as files
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-thread-private.h is private to ai-glib."
#endif

#include <json-glib/json-glib.h>

#include "automation/ai-thread.h"
#include "core/ai-interaction.h"

G_BEGIN_DECLS

typedef struct
{
	gchar       *name;    /* the file, which is also the order */
	AiThreadPost kind;
	gchar       *text;
	GList       *files;   /* AiAttachment */
	gchar       *problem; /* why a file could not be read */
	gboolean     resumes; /* our own, after a usage limit */
} AiThreadItem;

void
ai_thread_item_free(AiThreadItem *item);

GList *
ai_thread_read_inbox(
	const gchar *store,
	const gchar *id,
	GHashTable  *seen
);

void
ai_thread_drop_item(
	const gchar *store,
	const gchar *id,
	const gchar *name
);

/* Whether something in @items moves a thread in @record's state on. */
gboolean
ai_thread_items_move(
	GList          *items,
	AiThreadRecord *record
);

/* As ai_thread_claim(), saying that it is the thread's own runner. */
gint
ai_thread_claim_to_run(
	const gchar  *store,
	const gchar  *id,
	guint         wait_ms,
	GError      **error
);

/* ---- what it asks: ai-thread-answer.c ---- */

JsonNode *
ai_thread_request_to_json(AiInteraction *interaction);

AiInteraction *
ai_thread_request_from_json(JsonObject *object);

AiInteraction *
ai_thread_request_from_words(
	const gchar *id,
	const gchar *kind,
	const gchar *text,
	const gchar *tool,
	const gchar *cwd
);

gboolean
ai_thread_request_same(
	JsonObject *a,
	JsonObject *b
);

gchar *
ai_thread_request_dup_line(JsonObject *request);

gchar *
ai_thread_request_dup_text(
	AiInteraction *interaction,
	const gchar   *thread_id
);

const gchar *
ai_thread_answer_get_question(AiInteraction *interaction);

gchar *
ai_thread_answer_dup_json(AiInteraction *interaction);

gboolean
ai_thread_answer_apply(
	AiInteraction  *interaction,
	JsonObject     *answer,
	GError        **error
);

gchar *
ai_thread_answer_dup_prompt(AiInteraction *interaction);

void
ai_thread_record_set_request_json(
	AiThreadRecord *self,
	JsonNode       *request,
	gint64          now_us
);

JsonObject *
ai_thread_record_get_request(AiThreadRecord *self);

G_END_DECLS
