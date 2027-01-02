/*
 * ai-gui-content.c - What a piece of content is, and how to carry it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>

#include <glib/gstdio.h>

#include "ai-gui-content.h"
#include "ai-gui-i18n.h"

/* How much of a file is enough to tell an image from a text file from a
 * binary. Every signature below fits inside it. */
#define AI_GUI_CONTENT_SNIFF_BYTES (512)

const gchar *
ai_gui_content_sniff_image(
	gconstpointer data,
	gsize         size
){
	const guint8 *bytes = data;

	if (bytes == NULL)
		return NULL;

	if (size >= 8 && memcmp(bytes, "\211PNG\r\n\032\n", 8) == 0)
		return "image/png";

	if (size >= 3 && bytes[0] == 0xff && bytes[1] == 0xd8 && bytes[2] == 0xff)
		return "image/jpeg";

	if (size >= 6 && (memcmp(bytes, "GIF87a", 6) == 0 ||
	                  memcmp(bytes, "GIF89a", 6) == 0))
	{
		return "image/gif";
	}

	if (size >= 12 && memcmp(bytes, "RIFF", 4) == 0 &&
	    memcmp(bytes + 8, "WEBP", 4) == 0)
	{
		return "image/webp";
	}

	return NULL;
}

AiImageContent *
ai_gui_content_image_from_bytes(
	GBytes  *bytes,
	GError **error
){
	const gchar *mime;
	gconstpointer data;
	gsize size = 0;

	g_return_val_if_fail(bytes != NULL, NULL);

	data = g_bytes_get_data(bytes, &size);

	if (size == 0)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		                    _("That file is empty."));
		return NULL;
	}

	if (size > AI_GUI_CONTENT_MAX_IMAGE_BYTES)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
			_("That image is %.1f MiB; attachments are limited to %d MiB."),
			(gdouble)size / (1024.0 * 1024.0),
			AI_GUI_CONTENT_MAX_IMAGE_BYTES / (1024 * 1024));
		return NULL;
	}

	mime = ai_gui_content_sniff_image(data, size);

	if (mime == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			_("Not a PNG, JPEG, GIF or WebP image."));
		return NULL;
	}

	return ai_image_content_new_from_bytes(bytes, mime);
}

AiImageContent *
ai_gui_content_image_from_file(
	const gchar  *path,
	GError      **error
){
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *data = NULL;
	gsize size = 0;
	GStatBuf info;

	g_return_val_if_fail(path != NULL, NULL);

	/*
	 * Bounded before it is read, not after. g_file_get_contents() on a
	 * named pipe or a very large file would have committed the memory
	 * before anybody could refuse it.
	 */
	if (g_stat(path, &info) != 0 || !S_ISREG(info.st_mode))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE,
		                    _("Not a regular file."));
		return NULL;
	}

	if (info.st_size > AI_GUI_CONTENT_MAX_IMAGE_BYTES)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
			_("That image is %.1f MiB; attachments are limited to %d MiB."),
			(gdouble)info.st_size / (1024.0 * 1024.0),
			AI_GUI_CONTENT_MAX_IMAGE_BYTES / (1024 * 1024));
		return NULL;
	}

	if (!g_file_get_contents(path, &data, &size, error))
		return NULL;

	bytes = g_bytes_new_take(g_steal_pointer(&data), size);

	return ai_gui_content_image_from_bytes(bytes, error);
}

AiGuiContentKind
ai_gui_content_classify(
	const gchar  *path,
	const gchar **out_mime
){
	gchar buffer[AI_GUI_CONTENT_SNIFF_BYTES];
	const gchar *mime;
	GStatBuf info;
	FILE *handle;
	gsize read_bytes;

	if (out_mime != NULL)
		*out_mime = NULL;

	if (path == NULL || g_stat(path, &info) != 0 || !S_ISREG(info.st_mode))
		return AI_GUI_CONTENT_UNKNOWN;

	handle = g_fopen(path, "rb");

	if (handle == NULL)
		return AI_GUI_CONTENT_UNKNOWN;

	read_bytes = fread(buffer, 1, sizeof buffer, handle);
	fclose(handle);

	if (read_bytes == 0)
		return AI_GUI_CONTENT_UNKNOWN;

	mime = ai_gui_content_sniff_image(buffer, read_bytes);

	if (mime != NULL)
	{
		if (out_mime != NULL)
			*out_mime = mime;

		return AI_GUI_CONTENT_IMAGE;
	}

	/*
	 * Text is decided by the bytes too. An embedded NUL is the tell: it
	 * is legal in a file and impossible in the strings every widget
	 * downstream assumes, so showing one would truncate the preview
	 * silently at the first one.
	 */
	if (memchr(buffer, '\0', read_bytes) != NULL)
		return AI_GUI_CONTENT_UNKNOWN;

	{
		const gchar *end = NULL;

		if (g_utf8_validate_len(buffer, read_bytes, &end))
			return AI_GUI_CONTENT_TEXT;

		/*
		 * A prefix that ends mid-character is still text: the cut landed
		 * inside a multi-byte sequence, which says nothing about the
		 * file. Anything else invalid does.
		 */
		if (end != NULL && (gsize)(end - buffer) + 4 >= read_bytes &&
		    read_bytes == sizeof buffer)
		{
			return AI_GUI_CONTENT_TEXT;
		}
	}

	return AI_GUI_CONTENT_UNKNOWN;
}

gchar *
ai_gui_content_read_text(
	const gchar  *path,
	gboolean     *out_truncated,
	GError      **error
){
	g_autofree gchar *data = NULL;
	gsize size = 0;
	gsize keep;

	if (out_truncated != NULL)
		*out_truncated = FALSE;

	g_return_val_if_fail(path != NULL, NULL);

	if (!g_file_get_contents(path, &data, &size, error))
		return NULL;

	keep = MIN(size, (gsize)AI_GUI_CONTENT_MAX_TEXT_BYTES);

	if (keep < size && out_truncated != NULL)
		*out_truncated = TRUE;

	/*
	 * Never split a character at the cut. A label handed invalid UTF-8
	 * draws a run of replacement glyphs where the last line should be.
	 */
	while (keep > 0 && !g_utf8_validate_len(data, keep, NULL))
		keep--;

	return g_strndup(data, keep);
}

gchar *
ai_gui_content_resolve_path(
	const gchar *base,
	const gchar *reference
){
	g_autofree gchar *trimmed = NULL;
	g_autofree gchar *expanded = NULL;
	gchar *candidate;
	gsize length;

	if (reference == NULL || *reference == '\0')
		return NULL;

	trimmed = g_strdup(reference);
	g_strstrip(trimmed);

	if (*trimmed == '@')
		memmove(trimmed, trimmed + 1, strlen(trimmed));

	length = strlen(trimmed);

	/* Quotes around a path with a space, as the mention syntax writes
	 * them, and as a tool target echoes them back. */
	if (length >= 2 && (trimmed[0] == '"' || trimmed[0] == '\'') &&
	    trimmed[length - 1] == trimmed[0])
	{
		trimmed[length - 1] = '\0';
		memmove(trimmed, trimmed + 1, length - 1);
		length -= 2;
	}

	/*
	 * Trailing sentence punctuation. A path really ending in one of
	 * these still resolves, because the undecorated spelling is tried
	 * first and only a miss falls through to stripping.
	 */
	if (!g_file_test(trimmed, G_FILE_TEST_EXISTS))
	{
		while (length > 0 && strchr(".,;:)]}", trimmed[length - 1]) != NULL)
			trimmed[--length] = '\0';
	}

	if (*trimmed == '\0')
		return NULL;

	if (trimmed[0] == '~' && (trimmed[1] == '/' || trimmed[1] == '\0'))
	{
		expanded = g_build_filename(g_get_home_dir(),
		                            trimmed[1] != '\0' ? trimmed + 2 : "",
		                            NULL);
	}
	else if (g_path_is_absolute(trimmed))
	{
		expanded = g_strdup(trimmed);
	}
	else if (base != NULL)
	{
		expanded = g_build_filename(base, trimmed, NULL);
	}
	else
	{
		expanded = g_strdup(trimmed);
	}

	if (!g_file_test(expanded, G_FILE_TEST_IS_REGULAR))
		return NULL;

	candidate = g_canonicalize_filename(expanded, NULL);

	return candidate;
}

gchar **
ai_gui_content_code_blocks(const gchar *markdown)
{
	g_autoptr(GPtrArray) blocks = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(AiMarkupDoc) doc = NULL;
	guint i;

	/* The renderer's own parser decides what a fence is.  One that never
	 * closed is still the code somebody wants to copy. */
	doc = ai_markup_doc_new(markdown != NULL ? markdown : "");
	for (i = 0; i < ai_markup_doc_get_n_blocks(doc); i++)
	{
		AiMarkupBlock *block = ai_markup_doc_get_block(doc, i);
		AiMarkupKind kind = ai_markup_block_get_kind(block);
		g_autofree gchar *code = NULL;

		if (kind != AI_MARKUP_CODE && kind != AI_MARKUP_DIAGRAM)
			continue;
		code = ai_markup_block_dup_content(block);
		if (code == NULL || *code == '\0')
		{
			/* An empty fence that is closed is an empty block. */
			if (!ai_markup_block_get_complete(block))
				continue;
			g_ptr_array_add(blocks, g_strdup(""));
			continue;
		}
		g_ptr_array_add(blocks, g_str_has_suffix(code, "\n")
			? g_steal_pointer(&code) : g_strconcat(code, "\n", NULL));
	}
	g_ptr_array_add(blocks, NULL);

	return (gchar **)g_ptr_array_free(g_steal_pointer(&blocks), FALSE);
}

/* ================================================================
 * Which run of bytes was clicked
 * ================================================================ */

static gboolean
content_tag_is_openable(AiStyleTag tag)
{
	return tag == AI_STYLE_TOOL_TARGET || tag == AI_STYLE_MENTION ||
	       tag == AI_STYLE_LINK;
}

gchar *
ai_gui_content_span_at(
	AiRenderedText *rendered,
	guint           index,
	AiStyleTag     *out_tag
){
	const gchar *text;
	guint n_spans;
	guint i;

	g_return_val_if_fail(rendered != NULL, NULL);

	text = ai_rendered_text_get_text(rendered);
	n_spans = ai_rendered_text_get_n_spans(rendered);

	if (text == NULL || index >= ai_rendered_text_get_length(rendered))
		return NULL;

	for (i = 0; i < n_spans; i++)
	{
		AiStyleTag tag = AI_STYLE_DEFAULT;
		guint start = 0;
		guint len = 0;

		if (!ai_rendered_text_get_span(rendered, i, &start, &len, &tag))
			continue;

		if (index < start || index >= start + len)
			continue;

		/*
		 * The first span covering the offset decides, openable or not.
		 * Spans do not overlap, so a later one cannot cover it too --
		 * and falling through to keep looking would let a click on
		 * ordinary prose find a path further along the line.
		 */
		if (!content_tag_is_openable(tag))
			return NULL;

		if (out_tag != NULL)
			*out_tag = tag;

		/* A label can say anything; where it goes is what counts. */
		if (tag == AI_STYLE_LINK &&
		    ai_rendered_text_get_link_at(rendered, index) != NULL)
			return g_strdup(ai_rendered_text_get_link_at(rendered, index));

		return g_strndup(text + start, len);
	}

	return NULL;
}

/* ================================================================
 * Attachments, remembered beside their block
 * ================================================================ */

#define AI_GUI_CONTENT_IMAGE_KEY "ai-gui-images"

static void
content_images_free(gpointer data)
{
	g_list_free_full(data, g_object_unref);
}

void
ai_gui_content_attach_images(
	GObject *object,
	GList   *images
){
	GList *copy = NULL;
	GList *iter;

	g_return_if_fail(G_IS_OBJECT(object));

	if (images == NULL)
		return;

	/*
	 * A reference each, held by the block. The caller's list is its own
	 * --- it is about to be handed to the conversation, which takes its
	 * own references too.
	 */
	for (iter = images; iter != NULL; iter = iter->next)
		copy = g_list_append(copy, g_object_ref(iter->data));

	g_object_set_data_full(object, AI_GUI_CONTENT_IMAGE_KEY, copy,
	                       content_images_free);
}

GList *
ai_gui_content_get_images(GObject *object)
{
	g_return_val_if_fail(G_IS_OBJECT(object), NULL);

	return g_object_get_data(object, AI_GUI_CONTENT_IMAGE_KEY);
}

/* ================================================================
 * What a tool call was about
 * ================================================================ */

gchar *
ai_gui_content_split_location(
	const gchar *reference,
	guint       *out_line
){
	g_autofree gchar *path = NULL;
	gchar *colon;
	guint64 numbers[2] = { 0, 0 };
	guint n = 0;

	g_return_val_if_fail(reference != NULL, NULL);
	if (out_line != NULL)
		*out_line = 0;
	path = g_strdup(reference);

	colon = strstr(path, "#L");
	if (colon != NULL && g_ascii_isdigit(colon[2]))
	{
		if (out_line != NULL)
			*out_line = (guint)MIN(g_ascii_strtoull(colon + 2, NULL, 10), G_MAXINT);
		*colon = '\0';
		return g_steal_pointer(&path);
	}
	while (n < 2 && (colon = strrchr(path, ':')) != NULL && colon != path)
	{
		gchar *end = NULL;

		if (!g_ascii_isdigit(colon[1]))
			break;
		numbers[n] = g_ascii_strtoull(colon + 1, &end, 10);
		/* ":12-20" is a range; its first line is where to go. */
		if (*end == '-' && g_ascii_isdigit(end[1]))
			end += 1 + strspn(end + 1, "0123456789");
		if (*end != '\0')
			break;
		*colon = '\0';
		n++;
	}
	if (out_line != NULL && n > 0)
		*out_line = (guint)MIN(numbers[n - 1], G_MAXINT);
	return g_steal_pointer(&path);
}

void
ai_gui_hit_free(AiGuiHit *self)
{
	if (self == NULL)
		return;
	g_free(self->path);
	g_free(self->text);
	g_free(self);
}

/* A word that could be a path: something before the colon, no sentence. */
static gboolean
looks_like_path(
	const gchar *text,
	gsize        len
){
	gboolean mark = FALSE;
	gsize i;

	if (len == 0 || len > 1024)
		return FALSE;
	for (i = 0; i < len; i++)
	{
		if ((guchar)text[i] < ' ' || text[i] == '<' || text[i] == '>' || text[i] == '"')
			return FALSE;
		if (text[i] == '/' || text[i] == '.')
			mark = TRUE;
		if (text[i] == ' ' && !mark)
			return FALSE;
	}
	return mark;
}

GPtrArray *
ai_gui_content_parse_hits(
	const gchar *result,
	guint        max,
	guint       *out_more
){
	g_autoptr(GPtrArray) hits = NULL;
	const gchar *line = result;
	guint total = 0;
	guint matched = 0;

	if (out_more != NULL)
		*out_more = 0;
	if (result == NULL)
		return NULL;
	hits = g_ptr_array_new_with_free_func((GDestroyNotify)ai_gui_hit_free);

	while (*line != '\0')
	{
		const gchar *end = strchr(line, '\n');
		gsize len = end != NULL ? (gsize)(end - line) : strlen(line);
		const gchar *colon;
		AiGuiHit *hit = NULL;

		while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' '))
			len--;
		if (len == 0)
			goto next;
		total++;

		/* The first colon with digits after it ends the path. */
		for (colon = memchr(line, ':', len); colon != NULL;
		     colon = memchr(colon + 1, ':', len - (gsize)(colon + 1 - line)))
		{
			gsize at = (gsize)(colon - line) + 1;
			gsize digits = at;

			while (digits < len && g_ascii_isdigit(line[digits]))
				digits++;
			if (digits == at || digits - at > 9 ||
			    (digits < len && line[digits] != ':' && line[digits] != '-'))
				continue;
			if (!looks_like_path(line, (gsize)(colon - line)))
				break;
			hit = g_new0(AiGuiHit, 1);
			hit->path = g_strndup(line, (gsize)(colon - line));
			hit->line = (guint)g_ascii_strtoull(line + at, NULL, 10);
			if (digits + 1 < len)
				hit->text = g_strndup(line + digits + 1, MIN(len - digits - 1, 400));
			break;
		}
		if (hit == NULL && memchr(line, ':', len) == NULL && looks_like_path(line, len))
		{
			hit = g_new0(AiGuiHit, 1);
			hit->path = g_strndup(line, len);
		}
		if (hit != NULL)
		{
			matched++;
			if (hit->text != NULL)
			{
				gchar *valid = g_utf8_make_valid(g_strstrip(hit->text), -1);

				g_free(hit->text);
				hit->text = valid;
			}
			if (hits->len < max)
				g_ptr_array_add(hits, hit);
			else
				ai_gui_hit_free(hit);
		}
next:
		if (end == NULL)
			break;
		line = end + 1;
	}

	/* Three lines in four, or it is something else and a list of it would
	 * hide the rest. */
	if (matched == 0 || matched * 4 < total * 3)
		return NULL;
	if (out_more != NULL)
		*out_more = total - hits->len;
	return g_steal_pointer(&hits);
}

/* The old and the new text under the names the tools use. */
static const gchar *
input_text(
	JsonObject  *input,
	const gchar *const *names
){
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		JsonNode *node = json_object_get_member(input, names[i]);

		if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
		    json_node_get_value_type(node) == G_TYPE_STRING)
			return json_node_get_string(node);
	}
	return NULL;
}

static const gchar *const OLD_NAMES[] = { "old_string", "old_text", "oldText", "old_str", NULL };
static const gchar *const NEW_NAMES[] = { "new_string", "new_text", "newText", "new_str", NULL };
static const gchar *const WHOLE_NAMES[] = { "content", "contents", "file_text", "new_source", NULL };
static const gchar *const PATCH_NAMES[] = { "patch", "diff", "unified_diff", "patch_text", NULL };

AiDiff *
ai_gui_content_call_diff(AiToolCall *call)
{
	AiToolUse *use;
	JsonNode *root;
	JsonNode *node;
	JsonObject *input;
	const gchar *path;
	const gchar *before;
	const gchar *after;
	const gchar *text;

	g_return_val_if_fail(AI_IS_TOOL_CALL(call), NULL);

	use = ai_tool_call_get_tool_use(call);
	root = use != NULL ? ai_tool_use_get_input(use) : NULL;
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return NULL;
	input = json_node_get_object(root);
	path = ai_tool_call_get_target(call);
	if (path == NULL || *path == '\0')
		path = "file";

	text = input_text(input, PATCH_NAMES);
	if (text != NULL)
	{
		AiDiff *diff = ai_diff_new_from_patch(text, -1, NULL);

		if (diff != NULL && ai_diff_get_n_files(diff) > 0)
			return diff;
		g_clear_object(&diff);
	}

	before = input_text(input, OLD_NAMES);
	after = input_text(input, NEW_NAMES);
	if (before != NULL && after != NULL)
		return ai_diff_new_from_texts(path, before, after, 3, FALSE);

	/* Several replacements in one file: joined, each after the other,
	 * with a line between that both sides have. */
	node = json_object_get_member(input, "edits");
	if (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
	{
		g_autoptr(GString) old_all = g_string_new(NULL);
		g_autoptr(GString) new_all = g_string_new(NULL);
		JsonArray *edits = json_node_get_array(node);
		guint i;

		for (i = 0; i < json_array_get_length(edits); i++)
		{
			JsonNode *item = json_array_get_element(edits, i);

			if (!JSON_NODE_HOLDS_OBJECT(item))
				continue;
			before = input_text(json_node_get_object(item), OLD_NAMES);
			after = input_text(json_node_get_object(item), NEW_NAMES);
			if (before == NULL || after == NULL)
				continue;
			if (old_all->len + new_all->len > 0)
			{
				g_string_append(old_all, "\n\xe2\x80\xa6\n");
				g_string_append(new_all, "\n\xe2\x80\xa6\n");
			}
			g_string_append(old_all, before);
			g_string_append(new_all, after);
		}
		if (old_all->len + new_all->len > 0)
			return ai_diff_new_from_texts(path, old_all->str, new_all->str, 3, FALSE);
	}

	text = ai_tool_call_get_category(call) == AI_TOOL_CATEGORY_FILE_WRITE
		? input_text(input, WHOLE_NAMES) : NULL;
	return text != NULL ? ai_diff_new_from_texts(path, "", text, 3, FALSE) : NULL;
}

AiGuiLinkKind
ai_gui_content_link_kind(const gchar *target)
{
	g_autofree gchar *scheme = NULL;
	const gchar *p;

	if (target == NULL || *target == '\0' || !g_utf8_validate(target, -1, NULL))
		return AI_GUI_LINK_REFUSED;

	/* Nothing that is not drawn, or that turns the line around: the
	 * address is shown before it is opened and must be all there. */
	for (p = target; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c) || g_unichar_type(c) == G_UNICODE_FORMAT ||
		    g_unichar_type(c) == G_UNICODE_LINE_SEPARATOR ||
		    g_unichar_type(c) == G_UNICODE_PARAGRAPH_SEPARATOR)
			return AI_GUI_LINK_REFUSED;
	}
	if (*target == '#')
		return AI_GUI_LINK_ANCHOR;
	scheme = g_uri_parse_scheme(target);
	if (scheme == NULL || strlen(scheme) == 1)
		return AI_GUI_LINK_FILE;
	if (g_ascii_strcasecmp(scheme, "http") == 0 || g_ascii_strcasecmp(scheme, "https") == 0 ||
	    g_ascii_strcasecmp(scheme, "mailto") == 0)
		return AI_GUI_LINK_WEB;
	if (g_ascii_strcasecmp(scheme, "file") == 0)
	{
		g_autofree gchar *path = ai_gui_content_link_path(target);

		return path != NULL ? AI_GUI_LINK_FILE : AI_GUI_LINK_REFUSED;
	}

	/* "src/a.c:12" has no scheme a browser knows, but it has a place. */
	p = strchr(target, ':');
	if (p != NULL && g_ascii_isdigit(p[1]) && strchr(target, '/') == NULL && strchr(scheme, '.') != NULL)
		return AI_GUI_LINK_FILE;
	return AI_GUI_LINK_REFUSED;
}

gchar *
ai_gui_content_link_path(const gchar *target)
{
	if (target == NULL || *target == '\0')
		return NULL;
	if (g_ascii_strncasecmp(target, "file:", 5) == 0)
	{
		g_autofree gchar *host = NULL;
		gchar *path = g_filename_from_uri(target, &host, NULL);

		if (host != NULL && *host != '\0' && g_ascii_strcasecmp(host, "localhost") != 0)
			g_clear_pointer(&path, g_free);
		return path;
	}
	if (strchr(target, '%') != NULL)
	{
		gchar *plain = g_uri_unescape_string(target, NULL);

		if (plain != NULL)
			return plain;
	}
	return g_strdup(target);
}

AiGuiErrorKind
ai_gui_content_error_kind(const gchar *text)
{
	static const struct
	{
		const gchar    *words;
		AiGuiErrorKind  kind;
	} WORDS[] = {
		{ "session usage limit",     AI_GUI_ERROR_LIMIT },
		{ "usage limit",             AI_GUI_ERROR_LIMIT },
		{ "rate limit",              AI_GUI_ERROR_LIMIT },
		{ "quota",                   AI_GUI_ERROR_LIMIT },
		{ "too many requests",       AI_GUI_ERROR_LIMIT },
		{ "context length",          AI_GUI_ERROR_CONTEXT },
		{ "context window",          AI_GUI_ERROR_CONTEXT },
		{ "prompt is too long",      AI_GUI_ERROR_CONTEXT },
		{ "maximum context",         AI_GUI_ERROR_CONTEXT },
		{ "api key",                 AI_GUI_ERROR_SIGN_IN },
		{ "not logged in",           AI_GUI_ERROR_SIGN_IN },
		{ "not signed in",           AI_GUI_ERROR_SIGN_IN },
		{ "log in",                  AI_GUI_ERROR_SIGN_IN },
		{ "login",                   AI_GUI_ERROR_SIGN_IN },
		{ "sign in",                 AI_GUI_ERROR_SIGN_IN },
		{ "unauthorized",            AI_GUI_ERROR_SIGN_IN },
		{ "authentication",          AI_GUI_ERROR_SIGN_IN },
		{ "cancelled",               AI_GUI_ERROR_CANCELLED },
		{ "interrupted",             AI_GUI_ERROR_CANCELLED }
	};
	g_autofree gchar *folded = NULL;
	guint i;

	if (text == NULL)
		return AI_GUI_ERROR_OTHER;
	folded = g_ascii_strdown(text, -1);
	for (i = 0; i < G_N_ELEMENTS(WORDS); i++)
		if (strstr(folded, WORDS[i].words) != NULL)
			return WORDS[i].kind;
	return AI_GUI_ERROR_OTHER;
}
