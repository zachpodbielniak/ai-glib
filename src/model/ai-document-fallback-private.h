/*
 * ai-document-fallback-private.h - A document for a provider without a place for it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-document-fallback-private.h is an internal header"
#endif

#include "model/ai-document-content.h"

G_BEGIN_DECLS

/*
 * What a provider that cannot take @document is told instead: the text of
 * one that is text, and otherwise that there was a file, which, and that
 * it is not here.  A conversation that moves to another provider keeps its
 * documents in the history, and one that is left out without a word reads
 * to the model as a person talking about nothing.
 */
static inline gchar *
ai_document_content_dup_fallback_internal(AiDocumentContent *document)
{
	gchar *text = ai_document_content_dup_text(document);
	const gchar *name = ai_document_content_get_name(document);
	g_autofree gchar *shown = NULL;
	g_autofree gchar *type = NULL;

	if (text != NULL)
		return text;
	shown = g_markup_escape_text(name != NULL ? name : "unnamed", -1);
	type = g_markup_escape_text(ai_document_content_get_media_type(document), -1);
	return g_strdup_printf("<document name=\"%s\" type=\"%s\" bytes=\"%" G_GSIZE_FORMAT
		"\">\nThis file cannot be shown to you here.\n</document>",
		shown, type, g_bytes_get_size(ai_document_content_get_bytes(document)));
}

G_END_DECLS
