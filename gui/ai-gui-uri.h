/*
 * ai-gui-uri.h - ai-glib:// links
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * ai-glib://new?prompt=TEXT&provider=NAME&model=ID&dir=/PATH
 *
 * A link is somebody else's text. It opens a draft for the person to
 * read; it sends nothing, changes no permission mode, and has no
 * parameter that could. No GTK: tests/test-ai-gui-shell.c links it.
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * AiGuiUri:
 * @prompt: (nullable): what to put in the composer, cleaned
 * @provider: (nullable): a name for the factory, not checked
 * @model: (nullable): a model id, not checked
 * @directory: (nullable): an absolute path, not checked to exist
 * @n_hidden: how many characters nobody can see were taken out of @prompt
 */
typedef struct
{
	gchar *prompt;
	gchar *provider;
	gchar *model;
	gchar *directory;
	guint  n_hidden;
} AiGuiUri;

gboolean
ai_gui_uri_is_ours(const gchar *text);

/**
 * ai_gui_uri_parse:
 *
 * Returns: (transfer full) (nullable): %NULL for another address, an
 *   action other than `new`, a directory that is not absolute, or text
 *   that is not UTF-8 or longer than 64 KiB
 */
AiGuiUri *
ai_gui_uri_parse(
	const gchar  *text,
	GError      **error
);

/* A link that opens @prompt. Without the directory: it is this machine's. */
gchar *
ai_gui_uri_format(
	const gchar *prompt,
	const gchar *provider,
	const gchar *model
);

/* @text without the characters that change what is read but not what is
 * sent: bidirectional overrides, zero-width ones, tags, controls. */
gchar *
ai_gui_uri_clean(
	const gchar *text,
	guint       *out_removed
);

void
ai_gui_uri_free(AiGuiUri *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiGuiUri, ai_gui_uri_free)

G_END_DECLS
