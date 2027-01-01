/*
 * ai-transcript-folder-private.h - Events into transcript blocks
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-transcript-folder-private.h is an internal header"
#endif

#include "core/ai-event.h"
#include "model/ai-message.h"
#include "model/ai-response.h"
#include "view/ai-transcript.h"

G_BEGIN_DECLS

/*
 * The same folding AiConversation does, for a run that is not one.
 * tests/test-agent-transcript.c drives one script through both and
 * compares the text, which is what keeps the two from drifting until the
 * conversation uses this one.
 */
typedef struct
{
	AiTranscript *transcript;   /* owned */
	AiViewBlock  *open_text;    /* borrowed from the transcript */
	AiViewBlock  *open_thinking;
	AiViewBlock  *open_tools;
} AiTranscriptFolder;

AiTranscriptFolder *ai_transcript_folder_new(void);
void ai_transcript_folder_free(AiTranscriptFolder *self);

/* Whatever was being written is over. */
void ai_transcript_folder_close(AiTranscriptFolder *self);

/* What somebody said to it. */
void ai_transcript_folder_add_turn(AiTranscriptFolder *self, const gchar *text);

void ai_transcript_folder_add_event(AiTranscriptFolder *self, AiEvent *event);

/* A reply that did not stream. */
void ai_transcript_folder_add_response(AiTranscriptFolder *self,
                                       AiResponse *response,
                                       gboolean with_tools);

/* A message from a saved history. */
void ai_transcript_folder_add_message(AiTranscriptFolder *self,
                                      AiMessage *message);

G_END_DECLS
