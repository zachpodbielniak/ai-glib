/*
 * ai-wire-log.h - Recording what a provider said, for replay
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

G_BEGIN_DECLS

#define AI_TYPE_WIRE_LOG (ai_wire_log_get_type())

G_DECLARE_FINAL_TYPE(AiWireLog, ai_wire_log, AI, WIRE_LOG, GObject)

AiWireLog *
ai_wire_log_new(const gchar *directory);

AiWireLog *
ai_wire_log_new_for_file(const gchar *path);

AiWireLog *
ai_wire_log_get_default(void);

void
ai_wire_log_set_default(AiWireLog *self);

void
ai_wire_log_attach(
	AiWireLog *self,
	GObject   *client
);

const gchar *
ai_wire_log_get_directory(AiWireLog *self);

gchar *
ai_wire_log_dup_path(
	AiWireLog *self,
	GObject   *client
);

void
ai_wire_log_note_turn(
	AiWireLog   *self,
	GObject     *client,
	const gchar *prompt,
	const gchar *system_prompt,
	gboolean     streaming
);

gboolean
ai_wire_log_flush(
	AiWireLog *self,
	guint      timeout_ms
);

gchar *
ai_wire_log_redact(
	const gchar         *text,
	const gchar * const *secrets
);

/**
 * AiWireKind:
 * @AI_WIRE_TURN: what the caller asked for: a prompt, a system prompt and
 *   whether the answer was streamed
 * @AI_WIRE_SPAWN: a CLI was started
 * @AI_WIRE_STDIN: one line written to it
 * @AI_WIRE_STDIN_EOF: its stdin was closed
 * @AI_WIRE_STDOUT: one line it wrote
 * @AI_WIRE_STDERR: one line of its stderr
 * @AI_WIRE_EXIT: it ended
 * @AI_WIRE_REQUEST: an HTTP request was sent
 * @AI_WIRE_RESPONSE: the status and headers came back
 * @AI_WIRE_BODY: one line of the response body
 * @AI_WIRE_END: the response body is complete
 * @AI_WIRE_DROPPED: the recording stopped or skipped something here
 *
 * What one record of a recording is.
 */
typedef enum
{
	AI_WIRE_TURN,
	AI_WIRE_SPAWN,
	AI_WIRE_STDIN,
	AI_WIRE_STDIN_EOF,
	AI_WIRE_STDOUT,
	AI_WIRE_STDERR,
	AI_WIRE_EXIT,
	AI_WIRE_REQUEST,
	AI_WIRE_RESPONSE,
	AI_WIRE_BODY,
	AI_WIRE_END,
	AI_WIRE_DROPPED
} AiWireKind;

const gchar *
ai_wire_kind_to_string(AiWireKind kind);

#define AI_TYPE_WIRE_RECORDING (ai_wire_recording_get_type())

G_DECLARE_FINAL_TYPE(AiWireRecording, ai_wire_recording, AI, WIRE_RECORDING, GObject)

AiWireRecording *
ai_wire_recording_new_from_file(
	const gchar  *path,
	GError      **error
);

const gchar *
ai_wire_recording_get_provider(AiWireRecording *self);

const gchar *
ai_wire_recording_get_header(
	AiWireRecording *self,
	const gchar     *name
);

GList *
ai_wire_recording_dup_settings(AiWireRecording *self);

guint
ai_wire_recording_get_n_records(AiWireRecording *self);

guint
ai_wire_recording_get_n_exchanges(AiWireRecording *self);

gboolean
ai_wire_recording_get_record(
	AiWireRecording  *self,
	guint             index,
	AiWireKind       *kind,
	guint            *exchange,
	gint64           *offset_us,
	const gchar     **text
);

const gchar *
ai_wire_recording_get_record_field(
	AiWireRecording *self,
	guint            index,
	const gchar     *name
);

gint64
ai_wire_recording_get_record_number(
	AiWireRecording *self,
	guint            index,
	const gchar     *name,
	gint64           fallback
);

guint
ai_wire_recording_sanitize(
	AiWireRecording     *self,
	const gchar * const *secrets
);

gboolean
ai_wire_recording_save(
	AiWireRecording  *self,
	const gchar      *path,
	GError          **error
);

gchar *
ai_wire_recording_dup_description(AiWireRecording *self);

G_END_DECLS
