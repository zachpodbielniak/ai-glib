/*
 * ai-attachment.h - A file or a paste that goes with a message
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

#include <gio/gio.h>

#include "core/ai-provider.h"
#include "model/ai-content-block.h"

G_BEGIN_DECLS

/**
 * AI_ATTACHMENT_PASTE_LIMIT:
 *
 * A paste larger than this, in bytes, is better an attachment than a part
 * of what is being typed.
 */
#define AI_ATTACHMENT_PASTE_LIMIT (32 * 1024)

/**
 * AiAttachmentKind:
 * @AI_ATTACHMENT_IMAGE: a PNG, JPEG, GIF or WebP picture
 * @AI_ATTACHMENT_PDF: a PDF
 * @AI_ATTACHMENT_TEXT: UTF-8 text of any kind
 * @AI_ATTACHMENT_OTHER: anything else
 *
 * What an attachment is, by its contents and not its name.
 */
typedef enum
{
	AI_ATTACHMENT_IMAGE = 0,
	AI_ATTACHMENT_PDF,
	AI_ATTACHMENT_TEXT,
	AI_ATTACHMENT_OTHER
} AiAttachmentKind;

/**
 * AiAttachmentDelivery:
 * @AI_ATTACHMENT_AS_IMAGE: in the message, as an image
 * @AI_ATTACHMENT_AS_DOCUMENT: in the message, as a document
 * @AI_ATTACHMENT_AS_TEXT: in the message, as more text
 * @AI_ATTACHMENT_AS_FILE: on the disk, with its path in the message
 *
 * How an attachment gets to a model.
 */
typedef enum
{
	AI_ATTACHMENT_AS_IMAGE = 0,
	AI_ATTACHMENT_AS_DOCUMENT,
	AI_ATTACHMENT_AS_TEXT,
	AI_ATTACHMENT_AS_FILE
} AiAttachmentDelivery;

#define AI_TYPE_ATTACHMENT (ai_attachment_get_type())

G_DECLARE_FINAL_TYPE(AiAttachment, ai_attachment, AI, ATTACHMENT, GObject)

AiAttachment *
ai_attachment_new_from_bytes(
	GBytes      *bytes,
	const gchar *name
);

AiAttachment *
ai_attachment_new_from_text(
	const gchar *text,
	const gchar *name
);

AiAttachment *
ai_attachment_load(
	const gchar  *path,
	GError      **error
);

void
ai_attachment_load_async(
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

AiAttachment *
ai_attachment_load_finish(
	GAsyncResult  *result,
	GError       **error
);

const gchar *
ai_attachment_get_name(AiAttachment *self);

const gchar *
ai_attachment_get_path(AiAttachment *self);

const gchar *
ai_attachment_get_media_type(AiAttachment *self);

AiAttachmentKind
ai_attachment_get_kind(AiAttachment *self);

guint64
ai_attachment_get_size(AiAttachment *self);

GBytes *
ai_attachment_get_bytes(AiAttachment *self);

gchar *
ai_attachment_dup_description(AiAttachment *self);

AiAttachmentDelivery
ai_attachment_choose(
	AiAttachment *self,
	AiProvider   *provider
);

AiContentBlock *
ai_attachment_to_content(
	AiAttachment         *self,
	AiAttachmentDelivery  delivery
);

gchar *
ai_attachment_dup_reference(
	AiAttachment *self,
	const gchar  *path
);

#define AI_TYPE_ATTACHMENT_STORE (ai_attachment_store_get_type())

G_DECLARE_FINAL_TYPE(AiAttachmentStore, ai_attachment_store, AI, ATTACHMENT_STORE, GObject)

AiAttachmentStore *
ai_attachment_store_new(const gchar *directory);

const gchar *
ai_attachment_store_get_directory(AiAttachmentStore *self);

gchar *
ai_attachment_store_save(
	AiAttachmentStore  *self,
	AiAttachment       *attachment,
	const gchar        *working_directory,
	GError            **error
);

void
ai_attachment_store_prepare_async(
	AiAttachmentStore   *self,
	GList               *attachments,
	AiProvider          *provider,
	const gchar         *working_directory,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_attachment_store_prepare_finish(
	AiAttachmentStore  *self,
	GAsyncResult       *result,
	GList             **out_blocks,
	gchar             **out_text,
	GError            **error
);

guint
ai_attachment_store_clean(
	AiAttachmentStore *self,
	guint              max_age_days,
	guint64            max_bytes
);

G_END_DECLS
