/*
 * ai-tui-page-answer.h - Showing and answering what an agent asks
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-tui-page-util.h"

G_BEGIN_DECLS

/* Everything there is to read before deciding, in full. */
void
ai_tui_build_question(gpointer page, AiInteraction *question);

/*
 * Asks for the answer: a choice of what is on offer with "Leave it open"
 * first, or each question in turn.  @answered is called once the
 * interaction has its answer, with a job that holds the interaction as
 * object and @id as text; never for one that was left open.
 */
void
ai_tui_answer(gpointer page, AiInteraction *question, const gchar *id, AiTuiAnswer answered);

G_END_DECLS
