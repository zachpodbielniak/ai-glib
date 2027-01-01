/*
 * ai-automation-private.h - Files, tokens and quoting the automation code shares
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private. Every function here that touches a file may block: call it from
 * a worker or from a command-line program, never from a main loop.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-automation-private.h is private to ai-glib."
#endif

#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* A parsed store file larger than this is refused rather than read. */
#define AI_AUTOMATION_FILE_MAX (4 * 1024 * 1024)

gboolean
ai_automation_id_is_valid(const gchar *id);

gint
ai_automation_lock(
	const gchar *path,
	guint        wait_ms,
	GError     **error
);

gboolean
ai_automation_read(
	const gchar *path,
	gchar      **out_text,
	GError     **error
);

JsonParser *
ai_automation_read_json(
	const gchar *path,
	GError     **error
);

gboolean
ai_automation_write(
	const gchar *path,
	const gchar *data,
	gssize       length,
	GError     **error
);

gboolean
ai_automation_write_builder(
	const gchar *path,
	JsonBuilder *builder,
	GError     **error
);

gchar *
ai_automation_new_revision(void);

gchar *
ai_automation_new_token(void);

gboolean
ai_automation_equal(
	const gchar *a,
	const gchar *b
);

gchar *
ai_automation_neutralize(const gchar *text);

gchar *
ai_automation_wrap_external(
	const gchar *source,
	const gchar *text,
	gsize        max_bytes
);

gchar *
ai_automation_clean_line(
	const gchar *text,
	glong        max_chars
);

gchar *
ai_automation_format_time(
	gint64     when_us,
	GTimeZone *zone
);

void
ai_automation_add_string(
	JsonBuilder *builder,
	const gchar *name,
	const gchar *value
);

void
ai_automation_add_int(
	JsonBuilder *builder,
	const gchar *name,
	gint64       value
);

void
ai_automation_add_boolean(
	JsonBuilder *builder,
	const gchar *name,
	gboolean     value
);

void
ai_automation_add_strv(
	JsonBuilder        *builder,
	const gchar        *name,
	const gchar *const *values
);

gchar **
ai_automation_dup_strv(
	JsonObject  *object,
	const gchar *name,
	guint        max
);

gchar *
ai_automation_resolve_id(
	GList       *ids,
	const gchar *text,
	const gchar *noun,
	GError     **error
);

G_END_DECLS
