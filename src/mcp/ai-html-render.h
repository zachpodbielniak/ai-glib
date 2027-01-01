/*
 * ai-html-render.h - A page an agent made to be looked at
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

#include <glib-object.h>

#include "convenience/ai-tool-executor.h"

G_BEGIN_DECLS

/**
 * AI_HTML_RENDER_MAX_BYTES:
 *
 * The largest page `render_html` takes.
 */
#define AI_HTML_RENDER_MAX_BYTES (512 * 1024)

/**
 * AiHtmlRender:
 *
 * A self-contained HTML document an agent published with the
 * `render_html` tool, and the same thing said in text for a place that
 * cannot show HTML. Immutable. The library never renders it.
 */
typedef struct _AiHtmlRender AiHtmlRender;

#define AI_TYPE_HTML_RENDER (ai_html_render_get_type())

GType
ai_html_render_get_type(void);

AiHtmlRender *
ai_html_render_new(
	const gchar  *title,
	const gchar  *html,
	const gchar  *text,
	GError      **error
);

AiHtmlRender *
ai_html_render_ref(AiHtmlRender *self);

void
ai_html_render_unref(AiHtmlRender *self);

const gchar *
ai_html_render_get_title(AiHtmlRender *self);

const gchar *
ai_html_render_get_html(AiHtmlRender *self);

const gchar *
ai_html_render_get_text(AiHtmlRender *self);

const gchar *
ai_html_render_get_csp(AiHtmlRender *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiHtmlRender, ai_html_render_unref)

/**
 * AiHtmlRenderFunc:
 * @render: the page; keep a reference to show it later
 * @tool_use_id: (nullable): the call that made it
 * @user_data: what was given to ai_html_render_register()
 *
 * Shows a page, or its text alternative. Called on the thread that runs
 * the tools. It should return at once.
 */
typedef void (*AiHtmlRenderFunc)(
	AiHtmlRender *render,
	const gchar  *tool_use_id,
	gpointer      user_data
);

gboolean
ai_html_render_register(
	AiToolExecutor   *executor,
	AiHtmlRenderFunc  func,
	gpointer          user_data,
	GDestroyNotify    user_data_free
);

G_END_DECLS
