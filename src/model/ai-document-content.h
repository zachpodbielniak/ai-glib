/*
 * ai-document-content.h - Document content block (a PDF or a text file)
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

#include "model/ai-content-block.h"

G_BEGIN_DECLS

#define AI_TYPE_DOCUMENT_CONTENT (ai_document_content_get_type())

G_DECLARE_FINAL_TYPE(AiDocumentContent, ai_document_content, AI, DOCUMENT_CONTENT, AiContentBlock)

AiDocumentContent *
ai_document_content_new(
	GBytes      *bytes,
	const gchar *media_type,
	const gchar *name
);

GBytes *
ai_document_content_get_bytes(AiDocumentContent *self);

const gchar *
ai_document_content_get_media_type(AiDocumentContent *self);

const gchar *
ai_document_content_get_name(AiDocumentContent *self);

gboolean
ai_document_content_is_text(AiDocumentContent *self);

gchar *
ai_document_content_dup_text(AiDocumentContent *self);

JsonNode *
ai_document_content_to_openai_part(AiDocumentContent *self);

JsonNode *
ai_document_content_to_gemini_part(AiDocumentContent *self);

G_END_DECLS
