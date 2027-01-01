/*
 * ai-turn-index.h - The turns of a transcript: what was asked, when, and what it took
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

#include "view/ai-transcript.h"

G_BEGIN_DECLS

#define AI_TYPE_TURN (ai_turn_get_type())

G_DECLARE_FINAL_TYPE(AiTurn, ai_turn, AI, TURN, GObject)

guint64
ai_turn_get_block_id(AiTurn *self);

const gchar *
ai_turn_get_title(AiTurn *self);

guint
ai_turn_get_position(AiTurn *self);

guint
ai_turn_get_n_blocks(AiTurn *self);

gint64
ai_turn_get_started_at(AiTurn *self);

gint64
ai_turn_get_duration_us(AiTurn *self);

gboolean
ai_turn_get_running(AiTurn *self);

guint
ai_turn_get_n_tools(AiTurn *self);

guint
ai_turn_get_n_failed(AiTurn *self);

guint
ai_turn_get_n_errors(AiTurn *self);

guint
ai_turn_get_lines_added(AiTurn *self);

guint
ai_turn_get_lines_removed(AiTurn *self);

gchar *
ai_turn_dup_summary(AiTurn *self);

#define AI_TYPE_TURN_INDEX (ai_turn_index_get_type())

G_DECLARE_FINAL_TYPE(AiTurnIndex, ai_turn_index, AI, TURN_INDEX, GObject)

AiTurnIndex *
ai_turn_index_new(AiTranscript *transcript);

AiTranscript *
ai_turn_index_get_transcript(AiTurnIndex *self);

guint
ai_turn_index_get_n_turns(AiTurnIndex *self);

AiTurn *
ai_turn_index_get_turn(
	AiTurnIndex *self,
	guint        index_
);

gint
ai_turn_index_find(
	AiTurnIndex *self,
	guint        position
);

gint
ai_turn_index_next(
	AiTurnIndex *self,
	guint        position
);

gint
ai_turn_index_previous(
	AiTurnIndex *self,
	guint        position
);

gboolean
ai_turn_index_get_busy(AiTurnIndex *self);

void
ai_turn_index_set_busy(
	AiTurnIndex *self,
	gboolean     busy
);

AiRenderedText *
ai_turn_index_render(
	AiTurnIndex *self,
	guint        width,
	guint        height,
	guint        position,
	guint       *out_first
);

G_END_DECLS
