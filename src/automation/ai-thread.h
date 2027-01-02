/*
 * ai-thread.h - Headless threads: starting, sending, answering, waiting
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

#include "automation/ai-thread-record.h"

G_BEGIN_DECLS

/**
 * AiThreadPost:
 * @AI_THREAD_POST_SEND: a message; it waits for the turn in progress
 * @AI_THREAD_POST_FRESH: a message that begins with no memory of the
 *   earlier ones
 * @AI_THREAD_POST_STEER: words for the turn in progress; a message when
 *   there is none or its provider cannot take them
 * @AI_THREAD_POST_ANSWER: the answer to one question; only
 *   ai_thread_answer() can send it, since it has to name the question
 * @AI_THREAD_POST_STOP: stop the turn and forget the messages waiting
 * @AI_THREAD_POST_CONFIGURE: `name=value`, for ai_thread_record_configure()
 *
 * What can be put in a thread's inbox.
 */
typedef enum
{
	AI_THREAD_POST_SEND,
	AI_THREAD_POST_FRESH,
	AI_THREAD_POST_STEER,
	AI_THREAD_POST_ANSWER,
	AI_THREAD_POST_STOP,
	AI_THREAD_POST_CONFIGURE
} AiThreadPost;

#define AI_TYPE_THREAD_POST (ai_thread_post_get_type())
GType
ai_thread_post_get_type(void) G_GNUC_CONST;

gchar *
ai_thread_find_program(GError **error);

gboolean
ai_thread_post(
	const gchar   *store,
	const gchar   *id,
	AiThreadPost   kind,
	const gchar   *text,
	gint64         now_us,
	GError       **error
);

gboolean
ai_thread_post_files(
	const gchar         *store,
	const gchar         *id,
	AiThreadPost         kind,
	const gchar         *text,
	const gchar *const  *files,
	gint64               now_us,
	GError             **error
);

gboolean
ai_thread_answer(
	const gchar    *store,
	const gchar    *id,
	AiInteraction  *interaction,
	gint64          now_us,
	GError        **error
);

gboolean
ai_thread_answer_words(
	AiInteraction       *interaction,
	const gchar *const  *words,
	const gchar         *because,
	GError             **error
);

gchar *
ai_thread_dup_holder(
	const gchar *store,
	const gchar *id
);

gint
ai_thread_claim(
	const gchar  *store,
	const gchar  *id,
	guint         wait_ms,
	GError      **error
);

gboolean
ai_thread_is_running(
	const gchar *store,
	const gchar *id
);

gboolean
ai_thread_launch(
	const gchar  *store,
	const gchar  *id,
	const gchar  *program,
	GError      **error
);

gboolean
ai_thread_start_files(
	AiThreadRecord      *record,
	const gchar         *store,
	const gchar         *prompt,
	const gchar *const  *files,
	const gchar         *program,
	gint64               now_us,
	GError             **error
);

gboolean
ai_thread_start(
	AiThreadRecord  *record,
	const gchar     *store,
	const gchar     *prompt,
	const gchar     *program,
	gint64           now_us,
	GError         **error
);

gboolean
ai_thread_configure(
	const gchar  *store,
	const gchar  *id,
	const gchar  *name,
	const gchar  *value,
	gint64        now_us,
	GError      **error
);

AiThreadRecord *
ai_thread_peek(
	const gchar  *store,
	const gchar  *id,
	gint64        now_us,
	GError      **error
);

AiThreadRecord *
ai_thread_wait(
	const gchar   *store,
	const gchar   *id,
	gint64         timeout_ms,
	GCancellable  *cancellable,
	GError       **error
);

gboolean
ai_thread_create_worktree(
	AiThreadRecord  *record,
	GError         **error
);

gboolean
ai_thread_remove(
	const gchar  *store,
	const gchar  *id,
	gchar       **out_notice,
	GError      **error
);

G_END_DECLS
