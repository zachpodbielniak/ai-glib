/*
 * ai-store-private.h - What every file in the store layer needs
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private: NOT installed.  Files on disk (locking, bounded reads, atomic
 * writes), JSON (deep copies and the three-way merge), images kept beside a
 * record rather than in it, and messages with those images in them.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "model/ai-image-content.h"
#include "model/ai-message.h"

G_BEGIN_DECLS

/* One image beside a record, and all of them together. */
#define AI_STORE_MAX_IMAGE  ((gsize)(20 * 1024 * 1024))
#define AI_STORE_MAX_IMAGES ((gsize)(512 * 1024 * 1024))

/* ---- Files ---- */

gboolean
ai_store_id_is_valid(const gchar *id);

gboolean
ai_store_make_directory(const gchar *path, GError **error);

gint
ai_store_lock(const gchar *path, gboolean exclusive, GCancellable *cancellable,
              GError **error);

void
ai_store_unlock(gint fd);

gchar *
ai_store_read_file(const gchar *path, gsize limit, gsize *out_length,
                   GError **error);

gboolean
ai_store_write_file(const gchar *path, const gchar *text, gssize length,
                    GError **error);

gboolean
ai_store_append_file(const gchar *path, const gchar *header,
                     const gchar *text, gsize length, goffset *out_size,
                     GError **error);

JsonNode *
ai_store_read_json(const gchar *path, gsize limit, GError **error);

/* ---- JSON ---- */

gchar *
ai_store_json_text(JsonNode *node, gboolean pretty);

JsonNode *
ai_store_json_dup(JsonNode *node);

JsonNode *
ai_store_json_merge(JsonNode *base, JsonNode *ours, JsonNode *theirs);

void
ai_store_json_set_string(JsonObject *object, const gchar *member,
                         const gchar *value);

/* ---- Images beside a record ---- */

gboolean
ai_store_image_name_is_valid(const gchar *name);

JsonArray *
ai_store_images_to_json(GList *images, GHashTable *files);

GList *
ai_store_images_from_json(JsonArray *images, GHashTable *files);

void
ai_store_collect_image_names(JsonNode *node, GHashTable *names);

/* ---- Messages ---- */

JsonNode *
ai_store_message_to_json(AiMessage *message, GHashTable *files);

AiMessage *
ai_store_message_from_json(JsonNode *node, GHashTable *files);

/* ---- Time ---- */

/* GLib has both of these from 2.80; the library asks for 2.70. */
static inline gint64
ai_store_time_to_us(GDateTime *when)
{
	return g_date_time_to_unix(when) * G_USEC_PER_SEC
		+ g_date_time_get_microsecond(when);
}

static inline GDateTime *
ai_store_time_from_us(gint64 us, gboolean local)
{
	return local ? g_date_time_new_from_unix_local(us / G_USEC_PER_SEC)
		: g_date_time_new_from_unix_utc(us / G_USEC_PER_SEC);
}

/* ---- Words ---- */

gchar *
ai_store_first_line(const gchar *text, guint max_chars);

G_END_DECLS
