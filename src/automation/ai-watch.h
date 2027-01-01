/*
 * ai-watch.h - Watches one pull or merge request and says what changed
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

G_BEGIN_DECLS

/**
 * AiWatchKind:
 * @AI_WATCH_KIND_CHECKS_PASSED: every check finished and none failed
 * @AI_WATCH_KIND_CHECKS_FAILED: a check failed that had not before
 * @AI_WATCH_KIND_REVIEW: a review that is not an approval
 * @AI_WATCH_KIND_APPROVED: an approving review
 * @AI_WATCH_KIND_COMMENT: a comment
 * @AI_WATCH_KIND_CONFLICT: it no longer merges cleanly
 * @AI_WATCH_KIND_MERGED: it was merged; the watch ends
 * @AI_WATCH_KIND_CLOSED: it was closed without merging; the watch ends
 *
 * What changed.
 */
typedef enum
{
	AI_WATCH_KIND_CHECKS_PASSED,
	AI_WATCH_KIND_CHECKS_FAILED,
	AI_WATCH_KIND_REVIEW,
	AI_WATCH_KIND_APPROVED,
	AI_WATCH_KIND_COMMENT,
	AI_WATCH_KIND_CONFLICT,
	AI_WATCH_KIND_MERGED,
	AI_WATCH_KIND_CLOSED
} AiWatchKind;

#define AI_TYPE_WATCH_KIND (ai_watch_kind_get_type())
GType
ai_watch_kind_get_type(void) G_GNUC_CONST;

const gchar *
ai_watch_kind_to_string(AiWatchKind kind);

#define AI_TYPE_WATCH_CHANGE (ai_watch_change_get_type())

G_DECLARE_FINAL_TYPE(AiWatchChange, ai_watch_change, AI, WATCH_CHANGE, GObject)

AiWatchKind
ai_watch_change_get_kind(AiWatchChange *self);

const gchar *
ai_watch_change_get_summary(AiWatchChange *self);

const gchar *
ai_watch_change_get_author(AiWatchChange *self);

const gchar *
ai_watch_change_get_text(AiWatchChange *self);

#define AI_TYPE_WATCH (ai_watch_get_type())

G_DECLARE_FINAL_TYPE(AiWatch, ai_watch, AI, WATCH, GObject)

AiWatch *
ai_watch_new(
	const gchar  *url,
	GError      **error
);

const gchar *
ai_watch_get_url(AiWatch *self);

const gchar *
ai_watch_get_title(AiWatch *self);

const gchar *
ai_watch_get_finished_reason(AiWatch *self);

void
ai_watch_start(AiWatch *self);

void
ai_watch_stop(AiWatch *self);

void
ai_watch_tick(
	AiWatch *self,
	gint64   now_us
);

gint64
ai_watch_get_next_poll_us(AiWatch *self);

gboolean
ai_watch_has_changes(AiWatch *self);

GList *
ai_watch_take_changes(AiWatch *self);

gchar *
ai_watch_dup_prompt(
	AiWatch *self,
	GList   *changes
);

gchar *
ai_watch_dup_state(AiWatch *self);

void
ai_watch_restore_state(
	AiWatch     *self,
	const gchar *state
);

G_END_DECLS
