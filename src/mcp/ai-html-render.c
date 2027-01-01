/*
 * ai-html-render.c - A page an agent made to be looked at
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "ai-glib.h"
#include "mcp/ai-html-render.h"

#define RENDER_MAX_TITLE (200)
#define RENDER_MAX_TEXT  (32 * 1024)

/*
 * Nothing from the network, in or out.  Inline script and style are the
 * point of a self-contained page; with connect-src, form-action and every
 * fetch closed they have nowhere to send what they see.
 */
#define RENDER_CSP \
	"default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; " \
	"img-src data: blob:; media-src data: blob:; font-src data:; connect-src 'none'; " \
	"form-action 'none'; frame-src 'none'; object-src 'none'; base-uri 'none'"

struct _AiHtmlRender
{
	gchar *title;
	gchar *html;
	gchar *text;
};

G_DEFINE_BOXED_TYPE(AiHtmlRender, ai_html_render, ai_html_render_ref, ai_html_render_unref)

static gboolean
blank(const gchar *text)
{
	if (text == NULL)
		return TRUE;
	while (g_ascii_isspace(*text))
		text++;
	return *text == '\0';
}

/**
 * ai_html_render_new:
 * @title: (nullable): what to call it
 * @html: the document
 * @text: what it says, in plain text
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the page, or %NULL with @error set
 *   when it is empty or too large, is not UTF-8, or has no text
 *   alternative
 */
AiHtmlRender *
ai_html_render_new(
	const gchar  *title,
	const gchar  *html,
	const gchar  *text,
	GError      **error
){
	AiHtmlRender *self;
	gsize         length;

	if (blank(html))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "html is empty");
		return NULL;
	}
	length = strlen(html);
	if (length > AI_HTML_RENDER_MAX_BYTES)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "html is %" G_GSIZE_FORMAT " bytes; the limit is %d. Draw less, or draw it with script.",
		            length, AI_HTML_RENDER_MAX_BYTES);
		return NULL;
	}
	if (blank(text))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "text_alternative is required: a terminal shows it instead of the page");
		return NULL;
	}
	if (strlen(text) > RENDER_MAX_TEXT)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "text_alternative is longer than %d bytes", RENDER_MAX_TEXT);
		return NULL;
	}
	if (!g_utf8_validate(html, -1, NULL) || !g_utf8_validate(text, -1, NULL))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "the page is not valid UTF-8");
		return NULL;
	}

	self = g_atomic_rc_box_new0(AiHtmlRender);
	if (blank(title) || !g_utf8_validate(title, -1, NULL))
		self->title = g_strdup("Untitled page");
	else
		self->title = g_utf8_substring(title, 0, MIN(g_utf8_strlen(title, -1), RENDER_MAX_TITLE));
	g_strdelimit(self->title, "\r\n\t", ' ');
	self->html = g_strdup(html);
	self->text = g_strdup(text);

	return self;
}

/**
 * ai_html_render_ref: (skip)
 * @self: an #AiHtmlRender
 *
 * Returns: (transfer full): @self with another reference
 */
AiHtmlRender *
ai_html_render_ref(AiHtmlRender *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return g_atomic_rc_box_acquire(self);
}

static void
render_clear(gpointer data)
{
	AiHtmlRender *self = (AiHtmlRender *)data;

	g_free(self->title);
	g_free(self->html);
	g_free(self->text);
}

/**
 * ai_html_render_unref: (skip)
 * @self: (transfer full): an #AiHtmlRender
 *
 * Drops a reference.
 */
void
ai_html_render_unref(AiHtmlRender *self)
{
	if (self != NULL)
		g_atomic_rc_box_release_full(self, render_clear);
}

/**
 * ai_html_render_get_title:
 * @self: an #AiHtmlRender
 *
 * Returns: (transfer none): its title, one line
 */
const gchar *
ai_html_render_get_title(AiHtmlRender *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->title;
}

/**
 * ai_html_render_get_html:
 * @self: an #AiHtmlRender
 *
 * The document as the agent wrote it. It is untrusted: show it only in a
 * sandboxed web view with a unique origin, no access to the application,
 * and the policy of ai_html_render_get_csp().
 *
 * Returns: (transfer none): the HTML
 */
const gchar *
ai_html_render_get_html(AiHtmlRender *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->html;
}

/**
 * ai_html_render_get_text:
 * @self: an #AiHtmlRender
 *
 * Returns: (transfer none): what the page says, for a terminal or a
 *   screen reader
 */
const gchar *
ai_html_render_get_text(AiHtmlRender *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->text;
}

/**
 * ai_html_render_get_csp:
 * @self: an #AiHtmlRender
 *
 * Returns: (transfer none): the Content-Security-Policy to show it under:
 *   inline script and style, no network
 */
const gchar *
ai_html_render_get_csp(AiHtmlRender *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return RENDER_CSP;
}

/* ------------------------------------------------------------------
 * The tool
 * ------------------------------------------------------------------ */

typedef struct
{
	GWeakRef          executor;
	AiHtmlRenderFunc  func;
	gpointer          user_data;
	GDestroyNotify    user_data_free;
} RenderTool;

static void
render_tool_free(gpointer data)
{
	RenderTool *tool = (RenderTool *)data;

	g_weak_ref_clear(&tool->executor);
	if (tool->user_data_free != NULL)
		tool->user_data_free(tool->user_data);
	g_free(tool);
}

static gchar *
render_html(
	AiToolUse     *tool_use,
	GCancellable  *cancellable,
	GError       **error,
	gpointer       user_data
){
	RenderTool              *tool = (RenderTool *)user_data;
	g_autoptr(AiToolExecutor) executor = (AiToolExecutor *)g_weak_ref_get(&tool->executor);
	g_autoptr(AiHtmlRender)  render = NULL;

	(void)cancellable;

	/* The bit is the grant, also when it was cleared after registering. */
	if (executor == NULL || !(ai_tool_executor_get_features(executor) & AI_TOOL_FEATURE_HTML))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED, "showing HTML is switched off");
		return NULL;
	}

	render = ai_html_render_new(ai_tool_use_get_input_string(tool_use, "title"),
	                            ai_tool_use_get_input_string(tool_use, "html"),
	                            ai_tool_use_get_input_string(tool_use, "text_alternative"), error);
	if (render == NULL)
		return NULL;

	tool->func(render, ai_tool_use_get_id(tool_use), tool->user_data);
	return g_strdup_printf("The user can now see \"%s\".", render->title);
}

/**
 * ai_html_render_register:
 * @executor: the executor to offer the tool on
 * @func: (scope notified) (closure user_data) (destroy user_data_free):
 *   called with each page
 * @user_data: for @func
 * @user_data_free: (nullable): releases @user_data
 *
 * Offers the model `render_html`, if %AI_TOOL_FEATURE_HTML is set on
 * @executor. It is off by default and is not part of
 * %AI_TOOL_FEATURE_ALL: only a frontend that can show a page safely, or
 * shows the text alternative, has a use for it.
 *
 * Returns: %TRUE when the tool was offered; %FALSE, with @user_data
 *   released, when the feature is off
 */
gboolean
ai_html_render_register(
	AiToolExecutor   *executor,
	AiHtmlRenderFunc  func,
	gpointer          user_data,
	GDestroyNotify    user_data_free
){
	g_autoptr(AiTool)  definition = NULL;
	RenderTool        *tool;

	g_return_val_if_fail(AI_IS_TOOL_EXECUTOR(executor), FALSE);
	g_return_val_if_fail(func != NULL, FALSE);

	if (!(ai_tool_executor_get_features(executor) & AI_TOOL_FEATURE_HTML))
	{
		if (user_data_free != NULL)
			user_data_free(user_data);
		return FALSE;
	}

	definition = ai_tool_new("render_html",
		"Show the user a page you wrote: a chart, a table to explore, a diagram, a small interactive "
		"explanation. Use it when seeing is clearer than reading, not for ordinary answers. The document "
		"must be self-contained: inline CSS and JavaScript, images as data: URLs. It is shown without "
		"network access, so nothing may be loaded from elsewhere.");
	ai_tool_add_parameter(definition, "title", "string", "A short title", TRUE);
	ai_tool_add_parameter(definition, "html", "string", "The complete HTML document, at most 512 KiB", TRUE);
	ai_tool_add_parameter(definition, "text_alternative", "string",
		"The same content in plain text, for a terminal or a screen reader. Say what the page says; do not describe it.", TRUE);

	tool = g_new0(RenderTool, 1);
	g_weak_ref_init(&tool->executor, executor);
	tool->func = func;
	tool->user_data = user_data;
	tool->user_data_free = user_data_free;
	ai_tool_executor_register_callback(executor, definition, render_html, tool, render_tool_free);

	return TRUE;
}
