/*
 * ai-gui-html.h - A page an agent made, where it can do no harm
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * With webkitgtk-6.0 (Fedora: webkitgtk6.0-devel) pages are shown; without
 * it every page has its text, which the library requires of it.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

/* Lets the agents of @executor show a page with render_html, and keeps
 * the pages for their rows.  Nothing without WebKit. */
void
ai_gui_html_watch(AiToolExecutor *executor);

/* A page came, for the call @tool_use_id: often after the call's row was
 * drawn. */
typedef void (*AiGuiHtmlFunc)(
	GObject     *owner,
	const gchar *tool_use_id
);

/* @func is called for every page until @owner is gone. */
void
ai_gui_html_listen(
	GObject       *owner,
	AiGuiHtmlFunc  func
);

/* MCP Apps of @tools, where a page can be shown.  Before they are started:
 * a server is told then whether this program shows any. */
void
ai_gui_html_watch_servers(AiMcpTools *tools);

/* A server's page for a tool call (AiMcpTools::app-ready). */
void
ai_gui_html_offer_app(AiMcpApp *app);

/* The card for the page of a call, or NULL when it has none: its title,
 * its text, and a button that opens it. */
GtkWidget *
ai_gui_html_card_new(const gchar *tool_use_id);

/* Whether pages can be shown here. */
gboolean
ai_gui_html_available(void);

/* ---- what the tests look at ---- */

/* The page around a page: a frame of its own origin with @html in it, and
 * nothing of ours within its reach but messages. */
gchar *
ai_gui_html_wrap(const gchar *html);

/* @csp without any host: what is in force until the person agreed.
 * @out_hosts gets the hosts that were taken out, or NULL. */
gchar *
ai_gui_html_without_network(
	const gchar   *csp,
	gchar       ***out_hosts
);

G_END_DECLS
