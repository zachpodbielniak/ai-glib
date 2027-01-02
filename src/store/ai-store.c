/*
 * ai-store.c - What every file in the store layer needs
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "store/ai-store-private.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "model/ai-document-content.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-result.h"
#include "model/ai-tool-use.h"

/* How long a writer waits for another one.  Every critical section here is
 * one small read and one small write, so a holder that takes this long is
 * stopped or stuck, and waiting for ever would hang an exit. */
#define STORE_LOCK_TIMEOUT_US (10 * G_USEC_PER_SEC)
#define STORE_LOCK_POLL_US    (5 * 1000)

/* ================================================================
 * Files
 * ================================================================ */

static gboolean
errno_error(GError **error, const gchar *what, const gchar *path)
{
	gint saved = errno;

	g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
	            "cannot %s %s: %s", what, path, g_strerror(saved));
	return FALSE;
}

/*
 * ai_store_id_is_valid: whether @id may become a file name.
 *
 * Ids arrive from files other programs wrote.  Letters, digits, '.', '_'
 * and '-', never leading with '.', so no id is a path, a hidden file or one
 * of the store's own.
 */
gboolean
ai_store_id_is_valid(const gchar *id)
{
	const gchar *p;

	if (id == NULL || !g_ascii_isalnum(id[0]) || strlen(id) > 128)
		return FALSE;

	for (p = id; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && strchr("._-", *p) == NULL)
			return FALSE;

	return TRUE;
}

gboolean
ai_store_make_directory(const gchar *path, GError **error)
{
	if (g_mkdir_with_parents(path, 0700) != 0)
		return errno_error(error, "create", path);

	return TRUE;
}

/*
 * ai_store_lock: take the lock file at @path, waiting a bounded time.
 *
 * Polled rather than blocked on, so a cancellable works.  The lock file is
 * never removed: a second process may be holding the inode, and a lock on a
 * name that has been replaced excludes nobody.  Returns -1 on failure.
 */
gint
ai_store_lock(
	const gchar   *path,
	gboolean       exclusive,
	GCancellable  *cancellable,
	GError       **error
){
	gint64 deadline = g_get_monotonic_time() + STORE_LOCK_TIMEOUT_US;
	gint fd = g_open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);

	if (fd < 0)
	{
		errno_error(error, "open", path);
		return -1;
	}

	while (flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0)
	{
		if (errno != EWOULDBLOCK && errno != EINTR)
		{
			errno_error(error, "lock", path);
			close(fd);
			return -1;
		}

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
		{
			close(fd);
			return -1;
		}

		if (g_get_monotonic_time() >= deadline)
		{
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
			            "%s is held by another process", path);
			close(fd);
			return -1;
		}

		g_usleep(STORE_LOCK_POLL_US);
	}

	return fd;
}

void
ai_store_unlock(gint fd)
{
	if (fd >= 0)
		close(fd);
}

/*
 * ai_store_read_file: a regular file of at most @limit bytes.
 *
 * Opened and then checked on the descriptor: a name can be changed between
 * two looks at it, and a FIFO left in the directory would block the open.
 */
gchar *
ai_store_read_file(
	const gchar  *path,
	gsize         limit,
	gsize        *out_length,
	GError      **error
){
	g_autofree gchar *buffer = NULL;
	struct stat status;
	gsize length = 0;
	gint fd = g_open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0);

	if (fd < 0)
	{
		errno_error(error, "open", path);
		return NULL;
	}

	if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)
	    || (guint64)status.st_size > limit)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is not a regular file of at most %" G_GSIZE_FORMAT
		            " bytes", path, limit);
		close(fd);
		return NULL;
	}

	buffer = g_malloc((gsize)status.st_size + 1);

	while (length < (gsize)status.st_size)
	{
		gssize got = read(fd, buffer + length, (gsize)status.st_size - length);

		if (got < 0 && errno == EINTR)
			continue;

		if (got < 0)
		{
			errno_error(error, "read", path);
			close(fd);
			return NULL;
		}

		if (got == 0)
			break;

		length += (gsize)got;
	}

	close(fd);
	buffer[length] = '\0';

	if (out_length != NULL)
		*out_length = length;

	return g_steal_pointer(&buffer);
}

/* Whole or not at all, and only for this user. */
gboolean
ai_store_write_file(
	const gchar  *path,
	const gchar  *text,
	gssize        length,
	GError      **error
){
	return g_file_set_contents_full(path, text, length,
		G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

static gboolean
write_all(gint fd, const gchar *text, gsize length)
{
	while (length > 0)
	{
		gssize wrote = write(fd, text, length);

		if (wrote < 0 && errno == EINTR)
			continue;

		if (wrote < 0)
			return FALSE;

		text += wrote;
		length -= (gsize)wrote;
	}

	return TRUE;
}

/*
 * ai_store_append_file: add whole lines to a line file, under its lock.
 *
 * @header starts a file that is new or empty.  A file whose last line was
 * cut off by a crash gets a newline first, so the damage stays one line
 * instead of swallowing the next one too.  A write that fails part-way is
 * taken back.
 */
gboolean
ai_store_append_file(
	const gchar  *path,
	const gchar  *header,
	const gchar  *text,
	gsize         length,
	goffset      *out_size,
	GError      **error
){
	struct stat status;
	gchar last = '\n';
	gint fd = g_open(path, O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
	                 0600);

	if (fd < 0)
		return errno_error(error, "open", path);

	if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode))
	{
		close(fd);
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is not a regular file", path);
		return FALSE;
	}

	if (status.st_size > 0 && pread(fd, &last, 1, status.st_size - 1) != 1)
	{
		errno_error(error, "read", path);
		close(fd);
		return FALSE;
	}

	if ((status.st_size == 0 && header != NULL
	     && !write_all(fd, header, strlen(header)))
	    || (last != '\n' && !write_all(fd, "\n", 1))
	    || !write_all(fd, text, length) || fdatasync(fd) != 0)
	{
		errno_error(error, "write", path);

		if (ftruncate(fd, status.st_size) != 0)
			g_debug("store: could not take back a partial write to %s", path);

		close(fd);
		return FALSE;
	}

	if (out_size != NULL && fstat(fd, &status) == 0)
		*out_size = status.st_size;

	close(fd);
	return TRUE;
}

/* A file that holds one JSON object, or an error saying what it is. */
JsonNode *
ai_store_read_json(const gchar *path, gsize limit, GError **error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *text = NULL;
	gsize length = 0;

	text = ai_store_read_file(path, limit, &length, error);

	if (text == NULL)
		return NULL;

	if (!g_utf8_validate(text, (gssize)length, NULL))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR,
		            "%s is not UTF-8 text", path);
		return NULL;
	}

	if (!json_parser_load_from_data(parser, text, (gssize)length, error))
		return NULL;

	if (ai_json_root_object(parser) == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR,
		            "%s is not a JSON object", path);
		return NULL;
	}

	return json_parser_steal_root(parser);
}

/* ================================================================
 * JSON
 * ================================================================ */

gchar *
ai_store_json_text(JsonNode *node, gboolean pretty)
{
	return json_to_string(node, pretty);
}

/*
 * ai_store_json_dup: a copy that shares nothing.
 *
 * json_node_copy() takes a reference to the object inside, so a "copy" kept
 * to compare against later changes along with the original.
 */
JsonNode *
ai_store_json_dup(JsonNode *node)
{
	JsonNode *copy;

	if (node == NULL)
		return NULL;

	if (JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject *from = json_node_get_object(node);
		JsonObject *to = json_object_new();
		g_autoptr(GList) members = json_object_get_members(from);
		GList *iter;

		for (iter = members; iter != NULL; iter = iter->next)
		{
			json_object_set_member(to, iter->data,
				ai_store_json_dup(json_object_get_member(from, iter->data)));
		}

		copy = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(copy, to);
		return copy;
	}

	if (JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *from = json_node_get_array(node);
		guint length = json_array_get_length(from);
		JsonArray *to = json_array_sized_new(length);
		guint i;

		for (i = 0; i < length; i++)
			json_array_add_element(to,
				ai_store_json_dup(json_array_get_element(from, i)));

		copy = json_node_new(JSON_NODE_ARRAY);
		json_node_take_array(copy, to);
		return copy;
	}

	return json_node_copy(node);
}

static gboolean
same(JsonNode *a, JsonNode *b)
{
	if (a == NULL || b == NULL)
		return a == b;

	return json_node_equal(a, b);
}

static gint
find_element(JsonArray *array, JsonNode *element)
{
	guint i;

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
		if (same(json_array_get_element(array, i), element))
			return (gint)i;

	return -1;
}

/* Theirs, without what we removed and with what we added. */
static JsonNode *
merge_arrays(JsonArray *base, JsonArray *ours, JsonArray *theirs)
{
	JsonArray *merged = json_array_new();
	JsonNode *node;
	guint i;

	for (i = 0; i < json_array_get_length(theirs); i++)
	{
		JsonNode *element = json_array_get_element(theirs, i);

		if (find_element(base, element) < 0 || find_element(ours, element) >= 0)
			json_array_add_element(merged, ai_store_json_dup(element));
	}

	for (i = 0; i < json_array_get_length(ours); i++)
	{
		JsonNode *element = json_array_get_element(ours, i);

		if (find_element(base, element) < 0
		    && find_element(merged, element) < 0)
			json_array_add_element(merged, ai_store_json_dup(element));
	}

	node = json_node_new(JSON_NODE_ARRAY);
	json_node_take_array(node, merged);
	return node;
}

static gboolean
is_integer(JsonNode *node)
{
	return node != NULL && JSON_NODE_HOLDS_VALUE(node)
		&& json_node_get_value_type(node) == G_TYPE_INT64;
}

static JsonNode *merge_objects(JsonObject *base, JsonObject *ours,
                               JsonObject *theirs, gboolean counters);

/* Members that are one decision: half of each side would be neither. */
static gboolean
is_atomic(const gchar *member)
{
	return g_str_equal(member, "lifecycle") || g_str_equal(member, "draft");
}

static gboolean
is_latest(const gchar *member)
{
	return g_str_equal(member, "updated") || g_str_equal(member, "activity")
		|| g_str_equal(member, "seen");
}

static JsonNode *
merge_member(
	const gchar *member,
	JsonNode    *base,
	JsonNode    *ours,
	JsonNode    *theirs,
	gboolean     counters
){
	if (same(ours, base))
		return ai_store_json_dup(theirs);

	if (same(theirs, base))
		return ai_store_json_dup(ours);

	/* Two counters that read the same after both went up are two changes,
	 * not one. */
	counters = counters || g_str_equal(member, "usage");

	if (!counters && same(ours, theirs))
		return ai_store_json_dup(ours);

	if (ours == NULL || theirs == NULL || is_atomic(member))
		return ai_store_json_dup(ours);

	if (is_integer(ours) && is_integer(theirs))
	{
		gint64 a = json_node_get_int(ours);
		gint64 b = json_node_get_int(theirs);
		JsonNode *node = json_node_new(JSON_NODE_VALUE);

		if (counters)
			a = b + (a - (is_integer(base) ? json_node_get_int(base) : 0));
		else if (is_latest(member))
			a = MAX(a, b);

		json_node_set_int(node, a);
		return node;
	}

	if (JSON_NODE_HOLDS_ARRAY(ours) && JSON_NODE_HOLDS_ARRAY(theirs))
	{
		return merge_arrays(base != NULL && JSON_NODE_HOLDS_ARRAY(base)
			? json_node_get_array(base) : NULL,
			json_node_get_array(ours), json_node_get_array(theirs));
	}

	if (JSON_NODE_HOLDS_OBJECT(ours) && JSON_NODE_HOLDS_OBJECT(theirs))
	{
		return merge_objects(base != NULL && JSON_NODE_HOLDS_OBJECT(base)
			? json_node_get_object(base) : NULL,
			json_node_get_object(ours), json_node_get_object(theirs),
			counters);
	}

	return ai_store_json_dup(ours);
}

static JsonNode *
merge_objects(
	JsonObject *base,
	JsonObject *ours,
	JsonObject *theirs,
	gboolean    counters
){
	JsonObject *merged = json_object_new();
	JsonObject *sides[2];
	JsonNode *node;
	guint side;

	sides[0] = theirs;
	sides[1] = ours;

	for (side = 0; side < 2; side++)
	{
		g_autoptr(GList) members = json_object_get_members(sides[side]);
		GList *iter;

		for (iter = members; iter != NULL; iter = iter->next)
		{
			const gchar *member = iter->data;

			if (json_object_get_member(merged, member) != NULL)
				continue;

			node = merge_member(member,
				base != NULL ? json_object_get_member(base, member) : NULL,
				json_object_get_member(ours, member),
				json_object_get_member(theirs, member), counters);

			if (node != NULL)
				json_object_set_member(merged, member, node);
		}
	}

	node = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(node, merged);
	return node;
}

/*
 * ai_store_json_merge: two objects that both started from @base.
 *
 * Two frontends can have one thread open.  What only one of them changed is
 * that one's; of what both changed, lists keep both sides' additions and
 * removals, counters under "usage" add up, the clocks take the later, and
 * anything else is @ours -- the one being written now.  A member neither
 * side knows is carried through like any other.
 */
JsonNode *
ai_store_json_merge(JsonNode *base, JsonNode *ours, JsonNode *theirs)
{
	return merge_objects(base != NULL ? json_node_get_object(base) : NULL,
	                     json_node_get_object(ours),
	                     json_node_get_object(theirs), FALSE);
}

/* NULL removes the member: absent is how every reader here spells unset. */
void
ai_store_json_set_string(
	JsonObject  *object,
	const gchar *member,
	const gchar *value
){
	if (value == NULL)
		json_object_remove_member(object, member);
	else
		json_object_set_string_member(object, member, value);
}

/* ================================================================
 * Images beside a record
 * ================================================================ */

/* The name an image was given, kept on the image itself: saving the same
 * picture twice must not write it twice. */
#define IMAGE_NAME_KEY "ai-store-image-name"

gboolean
ai_store_image_name_is_valid(const gchar *name)
{
	return ai_store_id_is_valid(name) && strstr(name, "..") == NULL;
}

static const gchar *
image_name(AiImageContent *content, const gchar *mime_type)
{
	const gchar *known = g_object_get_data(G_OBJECT(content), IMAGE_NAME_KEY);
	g_autofree gchar *uuid = NULL;
	const gchar *extension = "bin";

	if (known != NULL)
		return known;

	if (g_strcmp0(mime_type, "image/png") == 0)
		extension = "png";
	else if (g_strcmp0(mime_type, "image/jpeg") == 0)
		extension = "jpg";
	else if (g_strcmp0(mime_type, "image/gif") == 0)
		extension = "gif";
	else if (g_strcmp0(mime_type, "image/webp") == 0)
		extension = "webp";

	uuid = g_uuid_string_random();
	g_object_set_data_full(G_OBJECT(content), IMAGE_NAME_KEY,
	                       g_strdup_printf("%s.%s", uuid, extension), g_free);
	return g_object_get_data(G_OBJECT(content), IMAGE_NAME_KEY);
}

/*
 * One image as a reference.  The bytes go into @files under that name for
 * whoever does the writing; nothing here touches a disk or hashes anything,
 * so it is safe on a main loop.
 */
static JsonObject *
image_to_json(AiImageContent *content, GHashTable *files)
{
	AiImage *image = ai_image_content_get_image(content);
	GBytes *bytes = image != NULL ? ai_image_get_bytes(image) : NULL;
	JsonObject *object = json_object_new();

	json_object_set_string_member(object, "type", "image");

	if (image == NULL)
		return object;

	ai_store_json_set_string(object, "mime", ai_image_get_mime_type(image));
	ai_store_json_set_string(object, "name", ai_image_get_filename(image));
	ai_store_json_set_string(object, "role", ai_image_get_role(image));
	ai_store_json_set_string(object, "uri", ai_image_get_uri(image));

	if (bytes != NULL && g_bytes_get_size(bytes) > AI_STORE_MAX_IMAGE)
	{
		json_object_set_boolean_member(object, "omitted", TRUE);
	}
	else if (bytes != NULL && g_bytes_get_size(bytes) > 0)
	{
		const gchar *name = image_name(content, ai_image_get_mime_type(image));

		json_object_set_string_member(object, "file", name);

		if (files != NULL)
			g_hash_table_insert(files, g_strdup(name), g_bytes_ref(bytes));
	}

	return object;
}

/* NULL when the bytes are gone: an image that cannot be shown or sent is
 * not an attachment any more. */
static AiImageContent *
image_from_json(JsonObject *object, GHashTable *files)
{
	const gchar *name = ai_json_get_string(object, "file", NULL);
	const gchar *uri = ai_json_get_string(object, "uri", NULL);
	GBytes *bytes = name != NULL && files != NULL
		? g_hash_table_lookup(files, name) : NULL;
	g_autoptr(AiImage) image = NULL;
	g_autoptr(AiImageContent) content = NULL;

	if (bytes == NULL && uri == NULL)
		return NULL;

	if (bytes != NULL)
	{
		image = ai_image_new_from_bytes(bytes,
			ai_json_get_string(object, "mime", "image/png"));
	}
	else
	{
		g_autoptr(GBytes) empty = g_bytes_new_static("", 0);

		image = ai_image_new_from_bytes(empty,
			ai_json_get_string(object, "mime", "image/png"));
	}

	if (image == NULL)
		return NULL;

	ai_image_set_filename(image, ai_json_get_string(object, "name", NULL));
	ai_image_set_role(image, ai_json_get_string(object, "role", NULL));
	ai_image_set_uri(image, uri);
	content = ai_image_content_new(image);

	if (bytes != NULL)
		g_object_set_data_full(G_OBJECT(content), IMAGE_NAME_KEY,
		                       g_strdup(name), g_free);

	return g_steal_pointer(&content);
}

/* A document, in the same way: its bytes beside the record. */
static JsonObject *
document_to_json(AiDocumentContent *content, GHashTable *files)
{
	GBytes *bytes = ai_document_content_get_bytes(content);
	JsonObject *object = json_object_new();

	json_object_set_string_member(object, "type", "document");
	ai_store_json_set_string(object, "mime", ai_document_content_get_media_type(content));
	ai_store_json_set_string(object, "name", ai_document_content_get_name(content));

	if (bytes != NULL && g_bytes_get_size(bytes) > AI_STORE_MAX_IMAGE)
		json_object_set_boolean_member(object, "omitted", TRUE);
	else if (bytes != NULL && g_bytes_get_size(bytes) > 0)
	{
		const gchar *name = g_object_get_data(G_OBJECT(content), IMAGE_NAME_KEY);

		if (name == NULL)
		{
			g_autofree gchar *uuid = g_uuid_string_random();

			g_object_set_data_full(G_OBJECT(content), IMAGE_NAME_KEY,
			                       g_strconcat(uuid, ".bin", NULL), g_free);
			name = g_object_get_data(G_OBJECT(content), IMAGE_NAME_KEY);
		}
		json_object_set_string_member(object, "file", name);
		if (files != NULL)
			g_hash_table_insert(files, g_strdup(name), g_bytes_ref(bytes));
	}
	return object;
}

static AiDocumentContent *
document_from_json(JsonObject *object, GHashTable *files)
{
	const gchar *name = ai_json_get_string(object, "file", NULL);
	GBytes *bytes = name != NULL && files != NULL
		? g_hash_table_lookup(files, name) : NULL;
	AiDocumentContent *content;

	if (bytes == NULL)
		return NULL;
	content = ai_document_content_new(bytes,
		ai_json_get_string(object, "mime", "text/plain"),
		ai_json_get_string(object, "name", NULL));
	g_object_set_data_full(G_OBJECT(content), IMAGE_NAME_KEY, g_strdup(name), g_free);
	return content;
}

/* Everything that can go with a prompt: images, documents and text. */
JsonArray *
ai_store_images_to_json(GList *images, GHashTable *files)
{
	JsonArray *array = json_array_new();
	GList *iter;

	for (iter = images; iter != NULL; iter = iter->next)
	{
		if (AI_IS_IMAGE_CONTENT(iter->data))
			json_array_add_object_element(array,
				image_to_json(iter->data, files));
		else if (AI_IS_DOCUMENT_CONTENT(iter->data))
			json_array_add_object_element(array,
				document_to_json(iter->data, files));
		else if (AI_IS_TEXT_CONTENT(iter->data))
		{
			JsonObject *text = json_object_new();

			json_object_set_string_member(text, "type", "text");
			ai_store_json_set_string(text, "text",
				ai_text_content_get_text(iter->data));
			json_array_add_object_element(array, text);
		}
	}

	return array;
}

GList *
ai_store_images_from_json(JsonArray *images, GHashTable *files)
{
	GList *list = NULL;
	guint i;

	for (i = 0; images != NULL && i < json_array_get_length(images); i++)
	{
		JsonObject *object = ai_json_array_get_object(images, i);
		const gchar *type = ai_json_get_string(object, "type", "image");
		gpointer content = g_str_equal(type, "document")
			? (gpointer)document_from_json(object, files)
			: g_str_equal(type, "text")
				? (gpointer)ai_text_content_new(ai_json_get_string(object, "text", ""))
				: (gpointer)image_from_json(object, files);

		if (content != NULL)
			list = g_list_prepend(list, content);
	}

	return g_list_reverse(list);
}

/* Every image or document file @node names, however deep, as owned keys of @names. */
void
ai_store_collect_image_names(JsonNode *node, GHashTable *names)
{
	if (node == NULL)
		return;

	if (JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *array = json_node_get_array(node);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++)
			ai_store_collect_image_names(json_array_get_element(array, i),
			                             names);
	}
	else if (JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject *object = json_node_get_object(node);
		g_autoptr(GList) members = NULL;
		GList *iter;

		if (g_strcmp0(ai_json_get_string(object, "type", NULL), "image") == 0 ||
		    g_strcmp0(ai_json_get_string(object, "type", NULL), "document") == 0)
		{
			const gchar *name = ai_json_get_string(object, "file", NULL);

			if (ai_store_image_name_is_valid(name))
				g_hash_table_add(names, g_strdup(name));

			return;
		}

		members = json_object_get_members(object);

		for (iter = members; iter != NULL; iter = iter->next)
			ai_store_collect_image_names(
				json_object_get_member(object, iter->data), names);
	}
}

/* ================================================================
 * Messages
 * ================================================================ */

/*
 * ai_store_message_to_json: the message without its images' bytes.
 *
 * ai_message_to_json() writes what a provider is sent, which has an image
 * as base64 and drops the two things only one provider needs back: a tool
 * result's tool name and a call's thought signature.
 */
JsonNode *
ai_store_message_to_json(AiMessage *message, GHashTable *files)
{
	JsonObject *object = json_object_new();
	JsonArray *content = json_array_new();
	JsonNode *node = json_node_new(JSON_NODE_OBJECT);
	GList *iter;

	for (iter = ai_message_get_content_blocks(message); iter != NULL;
	     iter = iter->next)
	{
		JsonNode *block;

		if (AI_IS_IMAGE_CONTENT(iter->data))
		{
			json_array_add_object_element(content,
				image_to_json(iter->data, files));
			continue;
		}
		if (AI_IS_DOCUMENT_CONTENT(iter->data))
		{
			json_array_add_object_element(content,
				document_to_json(iter->data, files));
			continue;
		}

		block = ai_content_block_to_json(iter->data);

		if (block != NULL && JSON_NODE_HOLDS_OBJECT(block))
		{
			JsonObject *fields = json_node_get_object(block);

			if (AI_IS_TOOL_RESULT(iter->data))
				ai_store_json_set_string(fields, "tool_name",
					ai_tool_result_get_tool_name(iter->data));
			else if (AI_IS_TOOL_USE(iter->data))
				ai_store_json_set_string(fields, "thought_signature",
					ai_tool_use_get_thought_signature(iter->data));
		}

		if (block != NULL)
			json_array_add_element(content, block);
	}

	json_object_set_string_member(object, "role",
		ai_role_to_string(ai_message_get_role(message)));
	json_object_set_array_member(object, "content", content);
	json_node_take_object(node, object);
	return node;
}

AiMessage *
ai_store_message_from_json(JsonNode *node, GHashTable *files)
{
	JsonObject *object = node != NULL && JSON_NODE_HOLDS_OBJECT(node)
		? json_node_get_object(node) : NULL;
	const gchar *role = ai_json_get_string(object, "role", NULL);
	JsonArray *content = ai_json_get_array(object, "content");
	g_autoptr(AiMessage) message = NULL;
	guint i;

	if (role == NULL)
		return NULL;

	if (content == NULL)
		return ai_message_new_from_json(node, NULL);

	message = ai_message_new(ai_role_from_string(role));

	for (i = 0; i < json_array_get_length(content); i++)
	{
		JsonObject *fields = ai_json_array_get_object(content, i);
		const gchar *type = ai_json_get_string(fields, "type", "");

		if (g_str_equal(type, "image"))
		{
			AiImageContent *image = image_from_json(fields, files);

			if (image != NULL)
				ai_message_add_content_block(message, AI_CONTENT_BLOCK(image));
			else
				ai_message_add_text(message, "[image no longer available]");
		}
		else if (g_str_equal(type, "document"))
		{
			AiDocumentContent *document = document_from_json(fields, files);

			if (document != NULL)
				ai_message_add_content_block(message, AI_CONTENT_BLOCK(document));
			else
				ai_message_add_text(message, "[document no longer available]");
		}
		else if (g_str_equal(type, "text"))
		{
			ai_message_add_text(message, ai_json_get_string(fields, "text", ""));
		}
		else if (g_str_equal(type, "tool_use"))
		{
			AiToolUse *use = ai_tool_use_new(ai_json_get_string(fields, "id", ""),
				ai_json_get_string(fields, "name", ""),
				ai_json_get_node(fields, "input"));

			g_object_set(use, "thought-signature",
				ai_json_get_string(fields, "thought_signature", NULL), NULL);
			ai_message_add_content_block(message, AI_CONTENT_BLOCK(use));
		}
		else if (g_str_equal(type, "tool_result"))
		{
			ai_message_add_content_block(message, AI_CONTENT_BLOCK(
				ai_tool_result_new_with_name(
					ai_json_get_string(fields, "tool_use_id", ""),
					ai_json_get_string(fields, "tool_name", NULL),
					ai_json_get_string(fields, "content", ""),
					ai_json_get_boolean(fields, "is_error", FALSE))));
		}
	}

	return g_steal_pointer(&message);
}

/* ================================================================
 * Words
 * ================================================================ */

/*
 * ai_store_first_line: a name made from what somebody typed.
 *
 * The first line with anything in it, runs of space collapsed, leading
 * markdown dropped, cut at a word when there is one near the limit.
 */
gchar *
ai_store_first_line(const gchar *text, guint max_chars)
{
	g_autofree gchar *valid = NULL;
	g_autoptr(GString) line = g_string_new(NULL);
	const gchar *p;
	guint chars = 0;
	gsize last_space = 0;

	if (text == NULL)
		return NULL;

	/* A prompt can be megabytes; its first line is near the start. */
	valid = g_utf8_make_valid(text, (gssize)strnlen(text, 4096));

	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (c == '\n' && line->len > 0)
			break;

		if (g_unichar_isspace(c) || g_unichar_iscntrl(c))
		{
			if (line->len > 0 && line->str[line->len - 1] != ' ')
			{
				last_space = line->len;
				g_string_append_c(line, ' ');
				chars++;
			}
			continue;
		}

		if (line->len == 0 && strchr("#>*-`", (gint)MIN(c, 127)) != NULL)
			continue;

		if (chars >= max_chars)
		{
			if (last_space > line->len / 2)
				g_string_truncate(line, last_space);

			g_string_append(line, "...");
			break;
		}

		g_string_append_unichar(line, c);
		chars++;
	}

	g_strchomp(line->str);
	return line->str[0] != '\0' ? g_strdup(line->str) : NULL;
}
