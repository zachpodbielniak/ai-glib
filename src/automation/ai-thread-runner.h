/*
 * ai-thread-runner.h - The process that works through one headless thread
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

#define AI_TYPE_THREAD_RUNNER (ai_thread_runner_get_type())

G_DECLARE_FINAL_TYPE(AiThreadRunner, ai_thread_runner, AI, THREAD_RUNNER, GObject)

AiThreadRunner *
ai_thread_runner_new(
	const gchar *store,
	const gchar *id
);

gboolean
ai_thread_runner_run(
	AiThreadRunner  *self,
	GCancellable    *cancellable,
	GError         **error
);

G_END_DECLS
