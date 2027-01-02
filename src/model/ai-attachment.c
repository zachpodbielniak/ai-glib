/*
 * ai-attachment.c - A file or a paste that goes with a message
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A model gets a file in one of two ways: inside the message, when its API
 * has somewhere to put that kind of file, or as a path it can open with its
 * tools. Which one is decided here, once, for every frontend.
 *
 * The file itself is read and never written. What is saved is a copy, in a
 * folder that is emptied of old ones; the one exception is a file that is
 * in the working folder already, where the agent should see and change the
 * file and not a copy of it.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "core/ai-cli-client.h"
#include "core/ai-error.h"
#include "model/ai-attachment.h"
#include "model/ai-document-content.h"
#include "model/ai-image-content.h"
#include "model/ai-text-content.h"
#include "providers/ai-claude-client.h"
#include "providers/ai-gemini-client.h"
#include "providers/ai-openai-client.h"
#include "providers/ai-openai-compatible-client.h"

/* A file past this is not read, only pointed at. */
#define MAX_READ (G_GINT64_CONSTANT(50) * 1024 * 1024)
#define MAX_INLINE_IMAGE (5 * 1024 * 1024)
#define MAX_INLINE_PDF (20 * 1024 * 1024)
#define MAX_INLINE_TEXT (256 * 1024)
#define MAX_NAME (120)
#define SNIFF_SIZE (4096)
#define DEFAULT_AGE_DAYS (7)
#define DEFAULT_TOTAL (G_GUINT64_CONSTANT(256) * 1024 * 1024)

struct _AiAttachment
{
	GObject           parent_instance;
	gchar            *name;
	gchar            *path;         /* where it was, or NULL for a paste */
	gchar            *media_type;
	AiAttachmentKind  kind;
	guint64           size;
	GBytes           *bytes;        /* NULL when it is too large to read */
};

/**
 * AiAttachment:
 *
 * One file or paste, recognised by its contents.
 */
G_DEFINE_TYPE(AiAttachment, ai_attachment, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_NAME,
	PROP_PATH,
	PROP_MEDIA_TYPE,
	PROP_SIZE,
	N_PROPERTIES
};

static GParamSpec *properties[N_PROPERTIES];

static void
ai_attachment_finalize(GObject *object)
{
	AiAttachment *self = AI_ATTACHMENT(object);

	g_free(self->name);
	g_free(self->path);
	g_free(self->media_type);
	g_clear_pointer(&self->bytes, g_bytes_unref);
	G_OBJECT_CLASS(ai_attachment_parent_class)->finalize(object);
}

static void
ai_attachment_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiAttachment *self = AI_ATTACHMENT(object);

	switch (id)
	{
		case PROP_NAME:       g_value_set_string(value, self->name); break;
		case PROP_PATH:       g_value_set_string(value, self->path); break;
		case PROP_MEDIA_TYPE: g_value_set_string(value, self->media_type); break;
		case PROP_SIZE:       g_value_set_uint64(value, self->size); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec); break;
	}
}

static void
ai_attachment_class_init(AiAttachmentClass *klass)
{
	const GParamFlags flags = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS;
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = ai_attachment_finalize;
	object_class->get_property = ai_attachment_get_property;
	/**
	 * AiAttachment:name:
	 *
	 * What it is called, without a folder.
	 */
	properties[PROP_NAME] = g_param_spec_string("name", "Name", "What it is called", NULL, flags);
	/**
	 * AiAttachment:path:
	 *
	 * The file it was read from, or %NULL.
	 */
	properties[PROP_PATH] = g_param_spec_string("path", "Path", "The file it was read from", NULL, flags);
	/**
	 * AiAttachment:media-type:
	 *
	 * Its MIME type.
	 */
	properties[PROP_MEDIA_TYPE] = g_param_spec_string("media-type", "Media type", "Its MIME type", NULL, flags);
	/**
	 * AiAttachment:size:
	 *
	 * Its size in bytes.
	 */
	properties[PROP_SIZE] = g_param_spec_uint64("size", "Size", "Its size in bytes", 0, G_MAXUINT64, 0, flags);
	g_object_class_install_properties(object_class, N_PROPERTIES, properties);
}

static void
ai_attachment_init(AiAttachment *self)
{
	self->kind = AI_ATTACHMENT_OTHER;
}

/* ================================================================
 * What it is
 * ================================================================ */

/* A name that is safe as a file's and fits on a line. */
static gchar *
clean_name(const gchar *name, const gchar *fallback)
{
	g_autofree gchar *base = name != NULL && name[0] != '\0' ? g_path_get_basename(name) : g_strdup(fallback);
	g_autofree gchar *valid = g_utf8_make_valid(base, -1);
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *p;
	const gchar *dot;

	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (c == '/' || !g_unichar_isprint(c))
			g_string_append_c(out, '_');
		else
			g_string_append_unichar(out, c);
	}
	/* Cut in the middle, so it still ends in what kind of file it is. */
	dot = strrchr(out->str, '.');
	if (out->len > MAX_NAME)
	{
		g_autofree gchar *suffix = dot != NULL && strlen(dot) <= 12 ? g_strdup(dot) : g_strdup("");
		gsize cut = MAX_NAME - strlen(suffix);

		while (cut > 0 && ((guchar)out->str[cut] & 0xc0) == 0x80)
			cut--;
		g_string_truncate(out, cut);
		g_string_append(out, suffix);
	}
	while (out->len > 0 && out->str[0] == '.')
		g_string_erase(out, 0, 1);
	if (out->len == 0)
		g_string_append(out, fallback);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static const gchar *
image_type(const guint8 *p, gsize size)
{
	if (size >= 8 && memcmp(p, "\211PNG\r\n\032\n", 8) == 0)
		return "image/png";
	if (size >= 3 && p[0] == 0xff && p[1] == 0xd8 && p[2] == 0xff)
		return "image/jpeg";
	if (size >= 6 && (memcmp(p, "GIF87a", 6) == 0 || memcmp(p, "GIF89a", 6) == 0))
		return "image/gif";
	if (size >= 12 && memcmp(p, "RIFF", 4) == 0 && memcmp(p + 8, "WEBP", 4) == 0)
		return "image/webp";
	return NULL;
}

/* Settle kind and media type from the contents. @whole is FALSE when @data
 * is only the beginning. */
static void
sniff(AiAttachment *self, const guint8 *data, gsize size, gboolean whole)
{
	const gchar *type = image_type(data, size);
	const gchar *end = NULL;
	g_autofree gchar *guess = NULL;
	g_autofree gchar *mime = NULL;

	if (type != NULL)
	{
		self->kind = AI_ATTACHMENT_IMAGE;
		self->media_type = g_strdup(type);
		return;
	}
	if (size >= 5 && memcmp(data, "%PDF-", 5) == 0)
	{
		self->kind = AI_ATTACHMENT_PDF;
		self->media_type = g_strdup("application/pdf");
		return;
	}
	guess = g_content_type_guess(self->name, data, MIN(size, SNIFF_SIZE), NULL);
	mime = guess != NULL ? g_content_type_get_mime_type(guess) : NULL;
	if (size == 0 || (memchr(data, '\0', size) == NULL &&
	                  (g_utf8_validate((const gchar *)data, (gssize)size, &end) ||
	                   (!whole && (gsize)((const guint8 *)end - data) + 4 > size))))
	{
		/* Text, whatever the name says: a .png full of HTML is HTML. */
		self->kind = AI_ATTACHMENT_TEXT;
		if (mime == NULL || g_str_has_prefix(mime, "image/png") || g_str_has_prefix(mime, "image/jpeg") ||
		    g_str_has_prefix(mime, "image/gif") || g_str_has_prefix(mime, "image/webp") ||
		    g_str_equal(mime, "application/octet-stream") || g_str_equal(mime, "application/x-zerosize") ||
		    g_str_equal(mime, "application/pdf"))
		{
			g_free(mime);
			mime = g_strdup("text/plain");
		}
		self->media_type = g_steal_pointer(&mime);
		return;
	}
	self->kind = AI_ATTACHMENT_OTHER;
	/* The name's word for it, unless that is a kind it is not. */
	if (mime == NULL || g_str_has_prefix(mime, "text/") || g_str_has_prefix(mime, "image/png") ||
	    g_str_has_prefix(mime, "image/jpeg") || g_str_equal(mime, "application/pdf"))
		self->media_type = g_strdup("application/octet-stream");
	else
		self->media_type = g_steal_pointer(&mime);
}

/**
 * ai_attachment_new_from_bytes:
 * @bytes: (transfer none): the contents, as from a clipboard
 * @name: (nullable): what to call it
 *
 * Returns: (transfer full): a new #AiAttachment
 */
AiAttachment *
ai_attachment_new_from_bytes(
	GBytes      *bytes,
	const gchar *name
){
	AiAttachment *self;
	gconstpointer data;
	gsize size = 0;

	g_return_val_if_fail(bytes != NULL, NULL);

	self = g_object_new(AI_TYPE_ATTACHMENT, NULL);
	self->name = clean_name(name, "attachment");
	self->bytes = g_bytes_ref(bytes);
	data = g_bytes_get_data(bytes, &size);
	self->size = size;
	sniff(self, data != NULL ? data : (gconstpointer)"", size, TRUE);
	if (name == NULL || name[0] == '\0')
	{
		static const gchar * const NAMES[] = { "image", "document.pdf", "text.txt", "attachment" };

		g_free(self->name);
		self->name = self->kind == AI_ATTACHMENT_IMAGE ? g_strconcat("image.", self->media_type + 6, NULL)
			: g_strdup(NAMES[self->kind]);
	}
	return self;
}

/**
 * ai_attachment_new_from_text:
 * @text: what was pasted
 * @name: (nullable): what to call it
 *
 * A paste as an attachment. A frontend does this with one that is larger
 * than %AI_ATTACHMENT_PASTE_LIMIT, which nobody is going to edit in a
 * message.
 *
 * Returns: (transfer full): a new #AiAttachment
 */
AiAttachment *
ai_attachment_new_from_text(
	const gchar *text,
	const gchar *name
){
	g_autoptr(GBytes) bytes = NULL;

	g_return_val_if_fail(text != NULL, NULL);

	bytes = g_bytes_new(text, strlen(text));
	return ai_attachment_new_from_bytes(bytes, name != NULL ? name : "pasted text.txt");
}

/**
 * ai_attachment_load:
 * @path: a file
 * @error: return location for a #GError
 *
 * Reads a file to attach. One that is larger than 50 MiB is not read: it
 * can still be attached, as a path.
 *
 * Reads here and now; see ai_attachment_load_async().
 *
 * Returns: (transfer full) (nullable): a new #AiAttachment, or %NULL with
 *   @error set
 */
AiAttachment *
ai_attachment_load(
	const gchar  *path,
	GError      **error
){
	g_autoptr(AiAttachment) self = NULL;
	g_autofree guint8 *data = NULL;
	struct stat info;
	gsize wanted;
	gsize size = 0;
	gint fd;

	g_return_val_if_fail(path != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	/* Looked at after it is open, and without waiting for the other end
	 * of a pipe that has the name of a file. */
	fd = g_open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY, 0);
	if (fd < 0 || fstat(fd, &info) != 0)
	{
		gint saved = errno;

		if (fd >= 0)
			close(fd);
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved), "%s: %s", path, g_strerror(saved));
		return NULL;
	}
	if (!S_ISREG(info.st_mode))
	{
		close(fd);
		g_set_error(error, G_IO_ERROR, S_ISDIR(info.st_mode) ? G_IO_ERROR_IS_DIRECTORY : G_IO_ERROR_NOT_REGULAR_FILE,
		            "%s: %s", path, S_ISDIR(info.st_mode) ? "this is a folder" : "not a file");
		return NULL;
	}
	wanted = info.st_size <= MAX_READ ? (gsize)info.st_size : SNIFF_SIZE;
	data = g_malloc(wanted + 1);
	while (size < wanted)
	{
		gssize got = read(fd, data + size, wanted - size);

		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0)
		{
			gint saved = errno;

			close(fd);
			g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved), "%s: %s", path, g_strerror(saved));
			return NULL;
		}
		if (got == 0)
			break;
		size += (gsize)got;
	}
	close(fd);
	self = g_object_new(AI_TYPE_ATTACHMENT, NULL);
	self->path = g_canonicalize_filename(path, NULL);
	self->name = clean_name(path, "attachment");
	sniff(self, data, size, info.st_size <= MAX_READ);
	if (info.st_size <= MAX_READ)
	{
		self->size = size;
		self->bytes = g_bytes_new_take(g_steal_pointer(&data), size);
	}
	else
		self->size = (guint64)info.st_size;
	return g_steal_pointer(&self);
}

static void
load_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GError *error = NULL;
	AiAttachment *self = ai_attachment_load(data, &error);

	(void)source;
	(void)cancellable;
	if (self != NULL)
		g_task_return_pointer(task, self, g_object_unref);
	else
		g_task_return_error(task, error);
}

/**
 * ai_attachment_load_async:
 * @path: a file
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it has been read
 * @user_data: data for @callback
 *
 * ai_attachment_load() on a worker thread.
 */
void
ai_attachment_load_async(
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(path != NULL);

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_attachment_load_async);
	g_task_set_task_data(task, g_strdup(path), g_free);
	g_task_run_in_thread(task, load_thread);
}

/**
 * ai_attachment_load_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the #AiAttachment, or %NULL with
 *   @error set
 */
AiAttachment *
ai_attachment_load_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * ai_attachment_get_name:
 * @self: an #AiAttachment
 *
 * Returns: (transfer none): what it is called, without a folder
 */
const gchar *
ai_attachment_get_name(AiAttachment *self)
{
	g_return_val_if_fail(AI_IS_ATTACHMENT(self), "");
	return self->name;
}

/**
 * ai_attachment_get_path:
 * @self: an #AiAttachment
 *
 * Returns: (transfer none) (nullable): the file it was read from, or %NULL
 *   for a paste
 */
const gchar *
ai_attachment_get_path(AiAttachment *self)
{
	g_return_val_if_fail(AI_IS_ATTACHMENT(self), NULL);
	return self->path;
}

/**
 * ai_attachment_get_media_type:
 * @self: an #AiAttachment
 *
 * Returns: (transfer none): its MIME type
 */
const gchar *
ai_attachment_get_media_type(AiAttachment *self)
{
	g_return_val_if_fail(AI_IS_ATTACHMENT(self), "");
	return self->media_type;
}

/**
 * ai_attachment_get_kind:
 * @self: an #AiAttachment
 *
 * Returns: what it is, by its contents
 */
AiAttachmentKind
ai_attachment_get_kind(AiAttachment *self)
{
	g_return_val_if_fail(AI_IS_ATTACHMENT(self), AI_ATTACHMENT_OTHER);
	return self->kind;
}

/**
 * ai_attachment_get_size:
 * @self: an #AiAttachment
 *
 * Returns: its size in bytes
 */
guint64
ai_attachment_get_size(AiAttachment *self)
{
	g_return_val_if_fail(AI_IS_ATTACHMENT(self), 0);
	return self->size;
}

/**
 * ai_attachment_get_bytes:
 * @self: an #AiAttachment
 *
 * Returns: (transfer none) (nullable): the contents, or %NULL for a file
 *   that was too large to read
 */
GBytes *
ai_attachment_get_bytes(AiAttachment *self)
{
	g_return_val_if_fail(AI_IS_ATTACHMENT(self), NULL);
	return self->bytes;
}

/**
 * ai_attachment_dup_description:
 * @self: an #AiAttachment
 *
 * What to show beside a message: "report.pdf, 1.2 MB".
 *
 * Returns: (transfer full): the text
 */
gchar *
ai_attachment_dup_description(AiAttachment *self)
{
	g_autofree gchar *size = NULL;

	g_return_val_if_fail(AI_IS_ATTACHMENT(self), g_strdup(""));

	size = g_format_size(self->size);
	return g_strdup_printf("%s, %s", self->name, size);
}

/* ================================================================
 * How it gets there
 * ================================================================ */

/*
 * The providers whose request builder writes an AiDocumentContent. One that
 * is not here sends a PDF as a note that there was one, so
 * a class is added with its serialiser and not before.
 */
static gboolean
takes_documents(AiProvider *provider)
{
	/* An OpenAI-compatible server may not take the file part. */
	return AI_IS_CLAUDE_CLIENT(provider) || AI_IS_GEMINI_CLIENT(provider) ||
	       (AI_IS_OPENAI_CLIENT(provider) && !AI_IS_OPENAI_COMPATIBLE_CLIENT(provider));
}

/**
 * ai_attachment_choose:
 * @self: an #AiAttachment
 * @provider: (transfer none): who the message goes to
 *
 * How @provider should be given this attachment.
 *
 * A program that runs here (#AiCliClient) opens files itself, and is told
 * where they are; only a picture goes with the message, for the ones that
 * take them. A model behind an HTTP API gets what its API has a place for
 * and what is small enough, and otherwise a path, which is of use to it
 * when it has tools.
 *
 * Returns: the way to send it
 */
AiAttachmentDelivery
ai_attachment_choose(
	AiAttachment *self,
	AiProvider   *provider
){
	gboolean cli;

	g_return_val_if_fail(AI_IS_ATTACHMENT(self), AI_ATTACHMENT_AS_FILE);
	g_return_val_if_fail(AI_IS_PROVIDER(provider), AI_ATTACHMENT_AS_FILE);

	if (self->bytes == NULL || self->size == 0)
		return AI_ATTACHMENT_AS_FILE;
	cli = AI_IS_CLI_CLIENT(provider);
	switch (self->kind)
	{
		case AI_ATTACHMENT_IMAGE:
			if (self->size > MAX_INLINE_IMAGE || (cli && !ai_cli_client_takes_images(AI_CLI_CLIENT(provider))))
				return AI_ATTACHMENT_AS_FILE;
			return AI_ATTACHMENT_AS_IMAGE;
		case AI_ATTACHMENT_PDF:
			return !cli && self->size <= MAX_INLINE_PDF && takes_documents(provider)
				? AI_ATTACHMENT_AS_DOCUMENT : AI_ATTACHMENT_AS_FILE;
		case AI_ATTACHMENT_TEXT:
			if (cli || self->size > MAX_INLINE_TEXT)
				return AI_ATTACHMENT_AS_FILE;
			return takes_documents(provider) ? AI_ATTACHMENT_AS_DOCUMENT : AI_ATTACHMENT_AS_TEXT;
		case AI_ATTACHMENT_OTHER:
		default:
			return AI_ATTACHMENT_AS_FILE;
	}
}

/**
 * ai_attachment_to_content:
 * @self: an #AiAttachment
 * @delivery: what ai_attachment_choose() said
 *
 * The attachment as a block of a message.
 *
 * Returns: (transfer full) (nullable): the block, or %NULL for
 *   %AI_ATTACHMENT_AS_FILE and for a way this kind cannot be sent
 */
AiContentBlock *
ai_attachment_to_content(
	AiAttachment         *self,
	AiAttachmentDelivery  delivery
){
	g_return_val_if_fail(AI_IS_ATTACHMENT(self), NULL);

	if (self->bytes == NULL)
		return NULL;
	switch (delivery)
	{
		case AI_ATTACHMENT_AS_IMAGE:
			return self->kind == AI_ATTACHMENT_IMAGE
				? AI_CONTENT_BLOCK(ai_image_content_new_from_bytes(self->bytes, self->media_type)) : NULL;
		case AI_ATTACHMENT_AS_DOCUMENT:
			return self->kind == AI_ATTACHMENT_PDF || self->kind == AI_ATTACHMENT_TEXT
				? AI_CONTENT_BLOCK(ai_document_content_new(self->bytes, self->media_type, self->name)) : NULL;
		case AI_ATTACHMENT_AS_TEXT:
		{
			g_autoptr(AiDocumentContent) document = NULL;
			g_autofree gchar *text = NULL;

			if (self->kind != AI_ATTACHMENT_TEXT)
				return NULL;
			document = ai_document_content_new(self->bytes, self->media_type, self->name);
			text = ai_document_content_dup_text(document);
			return text != NULL ? AI_CONTENT_BLOCK(ai_text_content_new(text)) : NULL;
		}
		case AI_ATTACHMENT_AS_FILE:
		default:
			return NULL;
	}
}

/**
 * ai_attachment_dup_reference:
 * @self: an #AiAttachment
 * @path: where the file is for whoever reads the message
 *
 * The line that says where an attachment is: its name, what it is, how
 * large, and the path. Not an `@` mention: those are expanded on the way,
 * which would put into the message what was kept out of it.
 *
 * Returns: (transfer full): the line
 */
gchar *
ai_attachment_dup_reference(
	AiAttachment *self,
	const gchar  *path
){
	g_autofree gchar *size = NULL;

	g_return_val_if_fail(AI_IS_ATTACHMENT(self), g_strdup(""));
	g_return_val_if_fail(path != NULL, g_strdup(""));

	size = g_format_size(self->size);
	return g_strdup_printf("Attached file \"%s\" (%s, %s): %s", self->name, self->media_type, size, path);
}

/* ================================================================
 * The copies
 * ================================================================ */

struct _AiAttachmentStore
{
	GObject  parent_instance;
	gchar   *directory;
};

/**
 * AiAttachmentStore:
 *
 * Copies for agents that open files, and everything between attachments
 * and a message.
 */
G_DEFINE_TYPE(AiAttachmentStore, ai_attachment_store, G_TYPE_OBJECT)

static void
ai_attachment_store_finalize(GObject *object)
{
	g_free(AI_ATTACHMENT_STORE(object)->directory);
	G_OBJECT_CLASS(ai_attachment_store_parent_class)->finalize(object);
}

static void
ai_attachment_store_class_init(AiAttachmentStoreClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_attachment_store_finalize;
}

static void
ai_attachment_store_init(AiAttachmentStore *self)
{
	(void)self;
}

/**
 * ai_attachment_store_new:
 * @directory: (nullable): a folder that is only for this, or %NULL for
 *   `$XDG_STATE_HOME/ai-glib/attachments`
 *
 * The folder attachments are copied to when a model is to open them.
 *
 * Returns: (transfer full): a new #AiAttachmentStore
 */
AiAttachmentStore *
ai_attachment_store_new(const gchar *directory)
{
	AiAttachmentStore *self = g_object_new(AI_TYPE_ATTACHMENT_STORE, NULL);

	self->directory = directory != NULL ? g_canonicalize_filename(directory, NULL)
		: g_build_filename(g_get_user_state_dir(), "ai-glib", "attachments", NULL);
	return self;
}

/**
 * ai_attachment_store_get_directory:
 * @self: an #AiAttachmentStore
 *
 * Returns: (transfer none): the folder. An agent in a sandbox has to be
 *   let into it
 */
const gchar *
ai_attachment_store_get_directory(AiAttachmentStore *self)
{
	g_return_val_if_fail(AI_IS_ATTACHMENT_STORE(self), NULL);
	return self->directory;
}

static gboolean
is_inside(const gchar *path, const gchar *folder)
{
	g_autofree gchar *real_path = NULL;
	g_autofree gchar *real_folder = NULL;
	gsize length;

	if (path == NULL || folder == NULL)
		return FALSE;
	real_path = g_malloc0(PATH_MAX + 1);
	real_folder = g_malloc0(PATH_MAX + 1);
	if (realpath(path, real_path) == NULL || realpath(folder, real_folder) == NULL)
		return FALSE;
	length = strlen(real_folder);
	return strncmp(real_path, real_folder, length) == 0 && (real_path[length] == '/' || g_str_equal(real_folder, "/"));
}

/**
 * ai_attachment_store_save:
 * @self: an #AiAttachmentStore
 * @attachment: (transfer none): what to save
 * @working_directory: (nullable): where the agent works
 * @error: return location for a #GError
 *
 * Makes sure there is a file the agent can open, and says where. That is a
 * copy, readable by its owner only, in a folder of its own so that it keeps
 * its name. A file that is under @working_directory already, or was too
 * large to read, is not copied: its own path is the answer.
 *
 * Writes here and now; see ai_attachment_store_prepare_async().
 *
 * Returns: (transfer full) (nullable): an absolute path, or %NULL with
 *   @error set
 */
gchar *
ai_attachment_store_save(
	AiAttachmentStore  *self,
	AiAttachment       *attachment,
	const gchar        *working_directory,
	GError            **error
){
	g_autofree gchar *folder = NULL;
	g_autofree gchar *target = NULL;
	gconstpointer data;
	gsize size = 0;

	g_return_val_if_fail(AI_IS_ATTACHMENT_STORE(self), NULL);
	g_return_val_if_fail(AI_IS_ATTACHMENT(attachment), NULL);

	if (attachment->path != NULL && (attachment->bytes == NULL || is_inside(attachment->path, working_directory)))
		return g_strdup(attachment->path);
	if (g_mkdir_with_parents(self->directory, 0700) != 0)
	{
		gint saved = errno;

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved), "%s: %s", self->directory, g_strerror(saved));
		return NULL;
	}
	folder = g_build_filename(self->directory, "XXXXXX", NULL);
	if (g_mkdtemp_full(folder, 0700) == NULL)
	{
		gint saved = errno;

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved), "%s: %s", self->directory, g_strerror(saved));
		return NULL;
	}
	target = g_build_filename(folder, attachment->name, NULL);
	data = g_bytes_get_data(attachment->bytes, &size);
	if (!g_file_set_contents_full(target, data != NULL ? data : "", (gssize)size, G_FILE_SET_CONTENTS_NONE, 0600, error))
	{
		g_rmdir(folder);
		return NULL;
	}
	return g_steal_pointer(&target);
}

typedef struct
{
	GList                *attachments;
	AiAttachmentDelivery *deliveries;
	gchar                *working_directory;
	GList                *blocks;
	GString              *text;
} PrepareJob;

static void
prepare_job_free(gpointer data)
{
	PrepareJob *job = data;

	g_list_free_full(job->attachments, g_object_unref);
	g_list_free_full(job->blocks, g_object_unref);
	g_free(job->deliveries);
	g_free(job->working_directory);
	g_string_free(job->text, TRUE);
	g_free(job);
}

static void
prepare_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	PrepareJob *job = data;
	GList *l;
	guint i;

	(void)cancellable;
	for (l = job->attachments, i = 0; l != NULL; l = l->next, i++)
	{
		AiContentBlock *block = ai_attachment_to_content(l->data, job->deliveries[i]);

		if (block == NULL)
		{
			GError *error = NULL;
			g_autofree gchar *path = ai_attachment_store_save(source, l->data, job->working_directory, &error);
			g_autofree gchar *line = NULL;

			if (path == NULL)
			{
				g_task_return_error(task, error);
				return;
			}
			line = ai_attachment_dup_reference(l->data, path);
			g_string_append_printf(job->text, "%s%s", job->text->len > 0 ? "\n" : "", line);
			continue;
		}
		job->blocks = g_list_append(job->blocks, block);
	}
	/* After the new ones are in: they are the youngest. */
	ai_attachment_store_clean(source, 0, 0);
	g_task_return_boolean(task, TRUE);
}

/**
 * ai_attachment_store_prepare_async:
 * @self: an #AiAttachmentStore
 * @attachments: (element-type AiAttachment) (transfer none): what goes with
 *   the message
 * @provider: (transfer none): who it goes to
 * @working_directory: (nullable): where the agent works
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when they are ready
 * @user_data: data for @callback
 *
 * Everything between a list of attachments and a message: decides for each
 * how it is sent, makes the blocks, saves the copies on a worker thread,
 * and removes old ones.
 */
void
ai_attachment_store_prepare_async(
	AiAttachmentStore   *self,
	GList               *attachments,
	AiProvider          *provider,
	const gchar         *working_directory,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	PrepareJob *job;
	GList *l;
	guint i;

	g_return_if_fail(AI_IS_ATTACHMENT_STORE(self));
	g_return_if_fail(AI_IS_PROVIDER(provider));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_attachment_store_prepare_async);
	job = g_new0(PrepareJob, 1);
	job->attachments = g_list_copy_deep(attachments, (GCopyFunc)(void (*)(void))g_object_ref, NULL);
	job->deliveries = g_new0(AiAttachmentDelivery, g_list_length(attachments) + 1);
	job->working_directory = g_strdup(working_directory);
	job->text = g_string_new(NULL);
	/* Here and not on the thread: the provider belongs to this one. */
	for (l = attachments, i = 0; l != NULL; l = l->next, i++)
		job->deliveries[i] = ai_attachment_choose(l->data, provider);
	g_task_set_task_data(task, job, prepare_job_free);
	g_task_run_in_thread(task, prepare_thread);
}

/**
 * ai_attachment_store_prepare_finish:
 * @self: an #AiAttachmentStore
 * @result: the #GAsyncResult
 * @out_blocks: (out) (optional) (transfer full) (element-type AiContentBlock): the
 *   blocks to add to the message
 * @out_text: (out) (optional) (nullable) (transfer full): lines to add to what was
 *   typed, one for each attachment that is a file, or %NULL
 * @error: return location for a #GError
 *
 * Returns: %FALSE with @error set when a copy could not be saved, and the
 *   message should not go without it
 */
gboolean
ai_attachment_store_prepare_finish(
	AiAttachmentStore  *self,
	GAsyncResult       *result,
	GList             **out_blocks,
	gchar             **out_text,
	GError            **error
){
	PrepareJob *job;

	g_return_val_if_fail(AI_IS_ATTACHMENT_STORE(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	if (out_blocks != NULL) *out_blocks = NULL;
	if (out_text != NULL)   *out_text = NULL;
	job = g_task_get_task_data(G_TASK(result));
	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;
	if (out_blocks != NULL)
		*out_blocks = g_steal_pointer(&job->blocks);
	if (out_text != NULL && job->text->len > 0)
		*out_text = g_strdup(job->text->str);
	return TRUE;
}

typedef struct
{
	gchar   *path;
	gint64   time;
	guint64  size;
} Saved;

static void
saved_free(gpointer data)
{
	Saved *saved = data;

	g_free(saved->path);
	g_free(saved);
}

static gint
compare_saved(gconstpointer a, gconstpointer b)
{
	const Saved *left = *(const Saved * const *)a;
	const Saved *right = *(const Saved * const *)b;

	return left->time > right->time ? -1 : left->time < right->time;
}

/* The folders this makes: six characters, with one file in each. Nothing
 * that does not look like one is touched. */
static gboolean
is_copy_folder(const gchar *name)
{
	guint i;

	for (i = 0; i < 6; i++)
		if (!g_ascii_isalnum(name[i]))
			return FALSE;
	return name[6] == '\0';
}

/**
 * ai_attachment_store_clean:
 * @self: an #AiAttachmentStore
 * @max_age_days: how old a copy may be, or 0 for seven days
 * @max_bytes: how much there may be in all, or 0 for 256 MiB
 *
 * Removes copies that are too old, and then the oldest of the rest until
 * what is left fits. One less than an hour old always stays. The copy of an old message may be one of them; its
 * original is where it was.
 *
 * ai_attachment_store_prepare_async() does this with both defaults. Works
 * on the disk, here and now.
 *
 * Returns: how many were removed
 */
guint
ai_attachment_store_clean(
	AiAttachmentStore *self,
	guint              max_age_days,
	guint64            max_bytes
){
	g_autoptr(GPtrArray) copies = g_ptr_array_new_with_free_func(saved_free);
	g_autoptr(GDir) dir = NULL;
	gint64 oldest;
	gint64 recent = g_get_real_time() / G_USEC_PER_SEC - 3600;
	guint64 total = 0;
	const gchar *name;
	guint removed = 0;
	guint i;

	g_return_val_if_fail(AI_IS_ATTACHMENT_STORE(self), 0);

	oldest = g_get_real_time() / G_USEC_PER_SEC - (gint64)(max_age_days > 0 ? max_age_days : DEFAULT_AGE_DAYS) * 86400;
	if (max_bytes == 0)
		max_bytes = DEFAULT_TOTAL;
	dir = g_dir_open(self->directory, 0, NULL);
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *folder = NULL;
		g_autoptr(GDir) inner = NULL;
		const gchar *file;
		struct stat info;
		Saved *saved;

		if (!is_copy_folder(name))
			continue;
		folder = g_build_filename(self->directory, name, NULL);
		if (lstat(folder, &info) != 0 || !S_ISDIR(info.st_mode))
			continue;
		saved = g_new0(Saved, 1);
		saved->time = info.st_mtime;
		inner = g_dir_open(folder, 0, NULL);
		while (inner != NULL && (file = g_dir_read_name(inner)) != NULL)
		{
			g_autofree gchar *path = g_build_filename(folder, file, NULL);

			if (lstat(path, &info) == 0)
				saved->size += (guint64)info.st_size;
		}
		saved->path = g_steal_pointer(&folder);
		g_ptr_array_add(copies, saved);
	}
	g_ptr_array_sort(copies, compare_saved);
	for (i = 0; i < copies->len; i++)
	{
		Saved *saved = g_ptr_array_index(copies, i);
		g_autoptr(GDir) inner = NULL;
		const gchar *file;

		total += saved->size;
		/* One from just now is in a message that has hardly been read. */
		if (saved->time >= recent || (saved->time >= oldest && total <= max_bytes))
			continue;
		inner = g_dir_open(saved->path, 0, NULL);
		while (inner != NULL && (file = g_dir_read_name(inner)) != NULL)
		{
			g_autofree gchar *path = g_build_filename(saved->path, file, NULL);

			g_unlink(path);
		}
		if (g_rmdir(saved->path) == 0)
			removed++;
	}
	return removed;
}
