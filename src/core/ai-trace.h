/*
 * ai-trace.h - Where a turn's time went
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

G_BEGIN_DECLS

#define AI_TYPE_TRACE (ai_trace_get_type())

G_DECLARE_FINAL_TYPE(AiTrace, ai_trace, AI, TRACE, GObject)

AiTrace *
ai_trace_new(const gchar *path);

AiTrace *
ai_trace_get_default(void);

void
ai_trace_set_default(AiTrace *self);

const gchar *
ai_trace_get_path(AiTrace *self);

guint64
ai_trace_begin(
	AiTrace     *self,
	const gchar *name,
	guint64      parent
);

void
ai_trace_set_text(
	AiTrace     *self,
	guint64      span,
	const gchar *name,
	const gchar *value
);

void
ai_trace_set_number(
	AiTrace     *self,
	guint64      span,
	const gchar *name,
	gint64       value
);

void
ai_trace_end(
	AiTrace     *self,
	guint64      span,
	const gchar *failure
);

guint
ai_trace_watch_loop(
	AiTrace      *self,
	GMainContext *context
);

void
ai_trace_unwatch_loop(
	AiTrace *self,
	guint    watch
);

gboolean
ai_trace_flush(
	AiTrace *self,
	guint    timeout_ms
);

gchar *
ai_trace_default_path(void);

gchar *
ai_trace_dup_waterfall(
	const gchar  *path,
	guint         max_traces,
	guint         width,
	GError      **error
);

G_END_DECLS
