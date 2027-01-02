/*
 * ai-mcp-result.c - What an MCP server answered, as something a model reads
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Runs on the I/O thread.  Everything here came from a program we did not
 * write, so every size is bounded and every member is type-checked.
 */

#include "config.h"

#include <string.h>

#include "ai-glib.h"
#include "core/ai-json-util.h"
#include "mcp/ai-mcp-link-private.h"
#include "providers/ai-media-shared.h"

#define RESULT_MAX_TEXT   (256 * 1024)
#define RESULT_MAX_BLOCKS (256)
#define RESULT_MAX_IMAGES (8)
#define RESULT_MAX_IMAGE  (10 * 1024 * 1024)
#define RESULT_MAX_RAW    (1024 * 1024)

gchar *
ai_mcp_bounded_text(
	const gchar *text,
	gsize        max_bytes
){
	gsize            length = strlen(text);
	g_autofree gchar *cut = NULL;

	if (length <= max_bytes)
		return g_utf8_make_valid(text, (gssize)length);

	while (max_bytes > 0 && ((guchar)text[max_bytes] & 0xc0) == 0x80)
		max_bytes--;
	cut = g_utf8_make_valid(text, (gssize)max_bytes);
	return g_strdup_printf("%s [... %" G_GSIZE_FORMAT " bytes left out]", cut, length - max_bytes);
}

GBytes *
ai_mcp_decode_base64(
	const gchar *text,
	gsize        max_bytes
){
	guchar *data;
	gsize   length = 0;

	if (text == NULL || *text == '\0' || strlen(text) / 4 * 3 > max_bytes)
		return NULL;
	data = g_base64_decode(text, &length);
	if (length == 0)
	{
		g_free(data);
		return NULL;
	}
	return g_bytes_new_take(data, length);
}

static void
image_free(gpointer data)
{
	AiMcpImage *image = (AiMcpImage *)data;

	g_bytes_unref(image->bytes);
	g_free(image->mime_type);
	g_free(image);
}

void
ai_mcp_call_result_free(gpointer data)
{
	AiMcpCallResult *result = (AiMcpCallResult *)data;

	if (result == NULL)
		return;
	g_free(result->text);
	g_free(result->raw);
	g_ptr_array_unref(result->images);
	g_free(result);
}

static void
append_block(
	GString     *out,
	const gchar *text
){
	if (out->len > 0 && out->str[out->len - 1] != '\n')
		g_string_append_c(out, '\n');
	g_string_append(out, text);
}

/* The `{uri, mimeType, text | blob}` of an embedded or a read resource. */
static void
append_resource(
	GString    *out,
	JsonObject *resource
){
	g_autofree gchar *uri = ai_mcp_bounded_text(ai_json_get_string(resource, "uri", "(no uri)"), 1024);
	const gchar      *text = ai_json_get_string(resource, "text", NULL);
	const gchar      *blob = ai_json_get_string(resource, "blob", NULL);
	g_autofree gchar *line = NULL;

	if (text != NULL)
	{
		line = g_strdup_printf("[resource %s]", uri);
		append_block(out, line);
		append_block(out, text);
		return;
	}
	line = g_strdup_printf("[resource %s: %" G_GSIZE_FORMAT " bytes of %s, not shown]", uri,
	                       blob != NULL ? strlen(blob) / 4 * 3 : 0,
	                       ai_json_get_string(resource, "mimeType", "binary data"));
	append_block(out, line);
}

static const gchar *
sniff_image(GBytes *bytes)
{
	gsize         length = 0;
	gconstpointer data = g_bytes_get_data(bytes, &length);

	if (length >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0))
		return "image/gif";
	return ai_media_shared_sniff_image(data, length);
}

/* One content block. @images is NULL where pictures have nowhere to go. */
static void
append_content(
	GString    *out,
	JsonObject *block,
	GPtrArray  *images
){
	const gchar      *type = ai_json_get_string(block, "type", "");
	g_autofree gchar *line = NULL;

	if (g_str_equal(type, "text"))
	{
		append_block(out, ai_json_get_string(block, "text", ""));
	}
	else if (g_str_equal(type, "image"))
	{
		g_autoptr(GBytes) bytes = ai_mcp_decode_base64(ai_json_get_string(block, "data", NULL), RESULT_MAX_IMAGE);
		const gchar      *mime = NULL;

		/* What it is, not what the server calls it. */
		if (bytes != NULL)
			mime = sniff_image(bytes);
		if (mime == NULL)
		{
			append_block(out, "[an image that could not be read]");
			return;
		}
		if (images != NULL && images->len < RESULT_MAX_IMAGES)
		{
			AiMcpImage *image = g_new0(AiMcpImage, 1);

			image->bytes = g_bytes_ref(bytes);
			image->mime_type = g_strdup(mime);
			g_ptr_array_add(images, image);
			line = g_strdup_printf("[image: %s, %" G_GSIZE_FORMAT " bytes, shown to the user]",
			                       mime, g_bytes_get_size(bytes));
		}
		else
		{
			line = g_strdup_printf("[image: %s, %" G_GSIZE_FORMAT " bytes]", mime, g_bytes_get_size(bytes));
		}
		append_block(out, line);
	}
	else if (g_str_equal(type, "audio"))
	{
		append_block(out, "[audio, not shown]");
	}
	else if (g_str_equal(type, "resource_link"))
	{
		line = g_strdup_printf("[link: %s <%s>]",
		                       ai_json_get_string(block, "name", "resource"),
		                       ai_json_get_string(block, "uri", ""));
		append_block(out, line);
	}
	else if (g_str_equal(type, "resource"))
	{
		append_resource(out, ai_json_get_object(block, "resource"));
	}
	else
	{
		append_block(out, "[content of a kind this client does not know]");
	}
}

gpointer
ai_mcp_call_result_convert(
	JsonNode  *node,
	gpointer   data,
	GError   **error
){
	AiMcpCallResult    *result;
	g_autoptr(GString)  out = NULL;
	JsonObject         *object;
	JsonArray          *content;
	JsonObject         *structured;
	guint               i;

	if (!JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "the MCP tool result is not an object");
		return NULL;
	}

	object = json_node_get_object(node);
	content = ai_json_get_array(object, "content");
	structured = ai_json_get_object(object, "structuredContent");
	out = g_string_new(NULL);
	result = g_new0(AiMcpCallResult, 1);
	result->images = g_ptr_array_new_with_free_func(image_free);
	result->is_error = ai_json_get_boolean(object, "isError", FALSE);

	for (i = 0; content != NULL && i < MIN(json_array_get_length(content), RESULT_MAX_BLOCKS) &&
	     out->len <= RESULT_MAX_TEXT; i++)
	{
		JsonObject *block = ai_json_array_get_object(content, i);

		if (block != NULL)
			append_content(out, block, result->images);
	}

	/* A server that answers with structure is told to say it in text as
	 * well, so it is only needed when it did not. */
	if (out->len == 0 && structured != NULL)
	{
		g_autofree gchar *text = json_to_string(json_object_get_member(object, "structuredContent"), FALSE);

		g_string_append(out, text);
	}
	if (out->len == 0)
		g_string_append(out, result->is_error ? "the tool failed and did not say why" : "(no output)");

	result->text = ai_mcp_bounded_text(out->str, RESULT_MAX_TEXT);
	if (GPOINTER_TO_INT(data))
	{
		result->raw = json_to_string(node, FALSE);
		if (strlen(result->raw) > RESULT_MAX_RAW)
			g_clear_pointer(&result->raw, g_free);
	}
	return result;
}

gpointer
ai_mcp_contents_convert(
	JsonNode  *node,
	gpointer   data,
	GError   **error
){
	g_autoptr(GString) out = g_string_new(NULL);
	JsonArray         *contents = NULL;
	guint              i;

	(void)data;

	if (JSON_NODE_HOLDS_OBJECT(node))
		contents = ai_json_get_array(json_node_get_object(node), "contents");
	if (contents == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "the MCP resource has no contents");
		return NULL;
	}
	for (i = 0; i < json_array_get_length(contents) && out->len <= RESULT_MAX_TEXT; i++)
	{
		JsonObject *item = ai_json_array_get_object(contents, i);

		/* One text alone is just the text. */
		if (json_array_get_length(contents) == 1 && ai_json_get_string(item, "text", NULL) != NULL)
			g_string_append(out, ai_json_get_string(item, "text", ""));
		else if (item != NULL)
			append_resource(out, item);
	}
	return ai_mcp_bounded_text(out->str, RESULT_MAX_TEXT);
}

gpointer
ai_mcp_messages_convert(
	JsonNode  *node,
	gpointer   data,
	GError   **error
){
	g_autoptr(GString) out = g_string_new(NULL);
	JsonArray         *messages = NULL;
	guint              i;

	(void)data;

	if (JSON_NODE_HOLDS_OBJECT(node))
		messages = ai_json_get_array(json_node_get_object(node), "messages");
	if (messages == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "the MCP prompt has no messages");
		return NULL;
	}
	for (i = 0; i < json_array_get_length(messages) && out->len <= RESULT_MAX_TEXT; i++)
	{
		JsonObject *message = ai_json_array_get_object(messages, i);
		JsonObject *content = ai_json_get_object(message, "content");

		if (content == NULL)
			continue;
		/* A prompt becomes one user turn, so a part written for the
		 * assistant is labelled instead of passed off as the user's. */
		if (g_str_equal(ai_json_get_string(message, "role", "user"), "assistant"))
			append_block(out, "[assistant:]");
		append_content(out, content, NULL);
	}
	return ai_mcp_bounded_text(out->str, RESULT_MAX_TEXT);
}
