/*
 * ai-document-content.c - Document content block (a PDF or a text file)
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Where each shape comes from:
 *
 * - Claude: the `document` block of the Messages API, with a `base64`
 *   source for a PDF and a `text` source for plain text
 *   (platform.claude.com, "PDF support" and "Citations").
 * - OpenAI: the `file` part of Chat Completions, which takes PDFs and
 *   nothing else (developers.openai.com, "PDF files"; the field names from
 *   openai-python's ChatCompletionContentPartParam).
 * - Gemini: `inlineData` with a MIME type; text goes as text (the Blob
 *   message of google/ai/generativelanguage/v1beta/content.proto says so).
 */

#include "config.h"

#include <string.h>

#include "model/ai-document-content.h"

struct _AiDocumentContent
{
	AiContentBlock  parent_instance;
	GBytes         *bytes;
	gchar          *media_type;
	gchar          *name;
};

G_DEFINE_TYPE(AiDocumentContent, ai_document_content, AI_TYPE_CONTENT_BLOCK)

static void
ai_document_content_finalize(GObject *object)
{
	AiDocumentContent *self = AI_DOCUMENT_CONTENT(object);

	g_clear_pointer(&self->bytes, g_bytes_unref);
	g_free(self->media_type);
	g_free(self->name);
	G_OBJECT_CLASS(ai_document_content_parent_class)->finalize(object);
}

static AiContentType
ai_document_content_get_content_type(AiContentBlock *block)
{
	(void)block;
	/* One past AI_CONTENT_TYPE_IMAGE; named there once the enumeration
	 * has it. Nothing in the library reads a document by this. */
	return (AiContentType)(AI_CONTENT_TYPE_IMAGE + 1);
}

static gchar *
dup_base64(AiDocumentContent *self)
{
	gsize length = 0;
	gconstpointer data = g_bytes_get_data(self->bytes, &length);

	return g_base64_encode(data, length);
}

static void
add_string(JsonBuilder *builder, const gchar *name, const gchar *value)
{
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
}

static JsonNode *
ai_document_content_to_json(AiContentBlock *block)
{
	AiDocumentContent *self = AI_DOCUMENT_CONTENT(block);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autofree gchar *data = NULL;
	gboolean text = ai_document_content_is_text(self);

	json_builder_begin_object(builder);
	add_string(builder, "type", "document");
	json_builder_set_member_name(builder, "source");
	json_builder_begin_object(builder);
	add_string(builder, "type", text ? "text" : "base64");
	/* text/plain is the only kind of text there is a source for. */
	add_string(builder, "media_type", text ? "text/plain" : self->media_type);
	if (text)
	{
		gsize length = 0;
		const gchar *bytes = g_bytes_get_data(self->bytes, &length);

		data = g_strndup(bytes, length);
	}
	else
		data = dup_base64(self);
	add_string(builder, "data", data);
	json_builder_end_object(builder);
	if (self->name != NULL)
		add_string(builder, "title", self->name);
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

static void
ai_document_content_class_init(AiDocumentContentClass *klass)
{
	AiContentBlockClass *content_class = AI_CONTENT_BLOCK_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = ai_document_content_finalize;
	content_class->get_content_type = ai_document_content_get_content_type;
	content_class->to_json = ai_document_content_to_json;
}

static void
ai_document_content_init(AiDocumentContent *self)
{
	(void)self;
}

/**
 * ai_document_content_new:
 * @bytes: (transfer none): the file's contents
 * @media_type: `application/pdf`, or a text type for UTF-8 text
 * @name: (nullable): what the file is called, which the model is told
 *
 * A document inside a message, for the models that read them. Which
 * providers do, and what becomes of a file for one that does not, is
 * decided by ai_attachment_choose(); a provider that does not know this
 * block leaves it out.
 *
 * Returns: (transfer full): a new #AiDocumentContent
 */
AiDocumentContent *
ai_document_content_new(
	GBytes      *bytes,
	const gchar *media_type,
	const gchar *name
){
	AiDocumentContent *self;

	g_return_val_if_fail(bytes != NULL, NULL);
	g_return_val_if_fail(media_type != NULL, NULL);

	self = g_object_new(AI_TYPE_DOCUMENT_CONTENT, NULL);
	self->bytes = g_bytes_ref(bytes);
	self->media_type = g_strdup(media_type);
	self->name = name != NULL && name[0] != '\0' ? g_strdup(name) : NULL;
	return self;
}

/**
 * ai_document_content_get_bytes:
 * @self: an #AiDocumentContent
 *
 * Returns: (transfer none): the contents
 */
GBytes *
ai_document_content_get_bytes(AiDocumentContent *self)
{
	g_return_val_if_fail(AI_IS_DOCUMENT_CONTENT(self), NULL);

	return self->bytes;
}

/**
 * ai_document_content_get_media_type:
 * @self: an #AiDocumentContent
 *
 * Returns: (transfer none): the MIME type
 */
const gchar *
ai_document_content_get_media_type(AiDocumentContent *self)
{
	g_return_val_if_fail(AI_IS_DOCUMENT_CONTENT(self), NULL);

	return self->media_type;
}

/**
 * ai_document_content_get_name:
 * @self: an #AiDocumentContent
 *
 * Returns: (transfer none) (nullable): what the file is called
 */
const gchar *
ai_document_content_get_name(AiDocumentContent *self)
{
	g_return_val_if_fail(AI_IS_DOCUMENT_CONTENT(self), NULL);

	return self->name;
}

/**
 * ai_document_content_is_text:
 * @self: an #AiDocumentContent
 *
 * Returns: whether the contents are text that can be sent as such
 */
gboolean
ai_document_content_is_text(AiDocumentContent *self)
{
	gsize length = 0;
	gconstpointer data;

	g_return_val_if_fail(AI_IS_DOCUMENT_CONTENT(self), FALSE);

	if (g_str_equal(self->media_type, "application/pdf"))
		return FALSE;
	data = g_bytes_get_data(self->bytes, &length);
	return length == 0 || g_utf8_validate(data, (gssize)length, NULL);
}

/**
 * ai_document_content_dup_text:
 * @self: an #AiDocumentContent
 *
 * A text document as part of a message: the contents between two lines that
 * say where it begins and ends and what it is called. For a provider that
 * has no document block.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL when it is not
 *   text
 */
gchar *
ai_document_content_dup_text(AiDocumentContent *self)
{
	g_autoptr(GString) out = NULL;
	gsize length = 0;
	const gchar *data;

	g_return_val_if_fail(AI_IS_DOCUMENT_CONTENT(self), NULL);

	if (!ai_document_content_is_text(self))
		return NULL;
	data = g_bytes_get_data(self->bytes, &length);
	out = g_string_new("<document");
	if (self->name != NULL)
	{
		g_autofree gchar *name = g_markup_escape_text(self->name, -1);

		g_string_append_printf(out, " name=\"%s\"", name);
	}
	g_string_append(out, ">\n");
	g_string_append_len(out, data, (gssize)length);
	if (length == 0 || data[length - 1] != '\n')
		g_string_append_c(out, '\n');
	g_string_append(out, "</document>");
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/**
 * ai_document_content_to_openai_part:
 * @self: an #AiDocumentContent
 *
 * The block as a content part of an OpenAI Chat Completions message: a
 * `file` part for a PDF, a `text` part for text.
 *
 * Returns: (transfer full) (nullable): the part, or %NULL for a document
 *   that API does not take
 */
JsonNode *
ai_document_content_to_openai_part(AiDocumentContent *self)
{
	g_autoptr(JsonBuilder) builder = NULL;
	g_autofree gchar *text = NULL;

	g_return_val_if_fail(AI_IS_DOCUMENT_CONTENT(self), NULL);

	text = ai_document_content_dup_text(self);
	if (text == NULL && !g_str_equal(self->media_type, "application/pdf"))
		return NULL;
	builder = json_builder_new();
	json_builder_begin_object(builder);
	if (text != NULL)
	{
		add_string(builder, "type", "text");
		add_string(builder, "text", text);
	}
	else
	{
		g_autofree gchar *encoded = dup_base64(self);
		g_autofree gchar *url = g_strconcat("data:", self->media_type, ";base64,", encoded, NULL);

		add_string(builder, "type", "file");
		json_builder_set_member_name(builder, "file");
		json_builder_begin_object(builder);
		/* Required beside file_data. */
		add_string(builder, "filename", self->name != NULL ? self->name : "document.pdf");
		add_string(builder, "file_data", url);
		json_builder_end_object(builder);
	}
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

/**
 * ai_document_content_to_gemini_part:
 * @self: an #AiDocumentContent
 *
 * The block as a part of a Gemini `generateContent` message: `inlineData`
 * for a PDF, `text` for text.
 *
 * Returns: (transfer full) (nullable): the part, or %NULL for a document
 *   that API does not take inline
 */
JsonNode *
ai_document_content_to_gemini_part(AiDocumentContent *self)
{
	g_autoptr(JsonBuilder) builder = NULL;
	g_autofree gchar *text = NULL;

	g_return_val_if_fail(AI_IS_DOCUMENT_CONTENT(self), NULL);

	text = ai_document_content_dup_text(self);
	if (text == NULL && !g_str_equal(self->media_type, "application/pdf"))
		return NULL;
	builder = json_builder_new();
	json_builder_begin_object(builder);
	if (text != NULL)
		add_string(builder, "text", text);
	else
	{
		g_autofree gchar *encoded = dup_base64(self);

		json_builder_set_member_name(builder, "inlineData");
		json_builder_begin_object(builder);
		add_string(builder, "mimeType", self->media_type);
		add_string(builder, "data", encoded);
		json_builder_end_object(builder);
	}
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}
