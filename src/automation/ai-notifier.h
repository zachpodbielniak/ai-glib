/*
 * ai-notifier.h - Tells a person who is looking elsewhere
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

#include "core/ai-config.h"

G_BEGIN_DECLS

/**
 * AiNotifyKind:
 * @AI_NOTIFY_KIND_NEEDS_YOU: an approval or a question is waiting
 * @AI_NOTIFY_KIND_FINISHED: work finished
 * @AI_NOTIFY_KIND_FAILED: work failed
 * @AI_NOTIFY_KIND_LIMIT_RESET: a usage limit is over
 * @AI_NOTIFY_KIND_PULL_REQUEST: a watched pull request changed
 *
 * Why a person is told.
 */
typedef enum
{
	AI_NOTIFY_KIND_NEEDS_YOU,
	AI_NOTIFY_KIND_FINISHED,
	AI_NOTIFY_KIND_FAILED,
	AI_NOTIFY_KIND_LIMIT_RESET,
	AI_NOTIFY_KIND_PULL_REQUEST
} AiNotifyKind;

#define AI_TYPE_NOTIFY_KIND (ai_notify_kind_get_type())
GType
ai_notify_kind_get_type(void) G_GNUC_CONST;

const gchar *
ai_notify_kind_to_string(AiNotifyKind kind);

/**
 * AiNotifyTerminal:
 * @AI_NOTIFY_TERMINAL_NONE: nothing
 * @AI_NOTIFY_TERMINAL_BELL: the bell
 * @AI_NOTIFY_TERMINAL_OSC9: `OSC 9`, which iTerm2, WezTerm, foot, Ghostty
 *   and Windows Terminal show as a notification
 * @AI_NOTIFY_TERMINAL_OSC777: `OSC 777;notify`, which urxvt, foot, Ghostty
 *   and WezTerm show with a title
 *
 * How ::terminal tells a terminal.
 */
typedef enum
{
	AI_NOTIFY_TERMINAL_NONE,
	AI_NOTIFY_TERMINAL_BELL,
	AI_NOTIFY_TERMINAL_OSC9,
	AI_NOTIFY_TERMINAL_OSC777
} AiNotifyTerminal;

#define AI_TYPE_NOTIFY_TERMINAL (ai_notify_terminal_get_type())
GType
ai_notify_terminal_get_type(void) G_GNUC_CONST;

#define AI_TYPE_NOTIFIER (ai_notifier_get_type())

G_DECLARE_FINAL_TYPE(AiNotifier, ai_notifier, AI, NOTIFIER, GObject)

AiNotifier *
ai_notifier_new(void);

void
ai_notifier_set_kind_enabled(
	AiNotifier   *self,
	AiNotifyKind  kind,
	gboolean      enabled
);

void
ai_notifier_set_command_argv(
	AiNotifier         *self,
	const gchar *const *argv
);

void
ai_notifier_configure(
	AiNotifier *self,
	AiConfig   *config
);

gboolean
ai_notifier_get_kind_enabled(
	AiNotifier   *self,
	AiNotifyKind  kind
);

gboolean
ai_notifier_set_command(
	AiNotifier   *self,
	const gchar  *command,
	GError      **error
);

gboolean
ai_notifier_notify(
	AiNotifier   *self,
	AiNotifyKind  kind,
	const gchar  *key,
	const gchar  *title,
	const gchar  *content,
	gint64        now_us
);

void
ai_notifier_flush(
	AiNotifier *self,
	gint64      now_us
);

void
ai_notifier_withdraw(
	AiNotifier  *self,
	const gchar *key
);

G_END_DECLS
