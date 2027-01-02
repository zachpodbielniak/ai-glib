/*
 * ai-gui-util.h - Small shared helpers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

#define AI_GUI_AGENT_MAX 4

/**
 * AiGuiOptions:
 * @provider: (nullable): provider name from the command line
 * @model: (nullable): model id from the command line
 * @system: (nullable): system prompt
 * @effort: (nullable): reasoning effort for a CLI provider
 * @working_directory: (nullable): where mentions and tools resolve
 * @sets: (nullable): `PROP=VALUE` provider property overrides
 * @max_tokens: response bound
 * @stream: whether to stream a turn
 * @continue_session: resume the provider's most recent session
 * @skip_permissions: let a wrapped CLI run its tools unattended
 * @local_tools: run tools in this process (HTTP providers only)
 * @approve_all: approve every local tool call without asking
 * @expand: resolve `@` mentions and `/` commands
 * @agents: let the model start background agents
 * @dashboard: open on the project dashboard rather than a conversation
 *
 * The command line, in one struct.
 *
 * Every new session in the window starts from this, so a flag given once
 * at startup keeps applying to sessions created later — which is what a
 * person means by passing it.  The preferences dialog writes back into
 * the same struct, so the two cannot disagree.
 */
typedef struct
{
	gchar    *provider;
	gchar    *model;
	gchar    *system;
	gchar    *effort;
	gchar    *working_directory;
	gchar   **sets;
	gint      max_tokens;
	gboolean  stream;
	gboolean  continue_session;
	gboolean  skip_permissions;
	gboolean  local_tools;
	gboolean  approve_all;
	gboolean  expand;
	gboolean  agents;
	gboolean  dashboard;
	gchar    *permission_mode;   /* a word of AiPermissionMode, or NULL */
} AiGuiOptions;

AiGuiOptions *
ai_gui_options_copy(const AiGuiOptions *self);

/* Copy defaults for a fresh conversation, excluding native resume identity. */
AiGuiOptions *ai_gui_options_new_conversation(const AiGuiOptions *self);

void
ai_gui_options_free(AiGuiOptions *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiGuiOptions, ai_gui_options_free)

/**
 * ai_gui_value_from_string:
 * @value: (out caller-allocates): an uninitialised #GValue
 * @pspec: the property being written
 * @text: the text to parse
 *
 * Parses @text into @value according to @pspec's type.
 *
 * The same vocabulary `ai --set` accepts, on purpose: a person who has
 * learned that `--set effort-level=high` works should not have to learn a
 * second spelling to type it into the preferences dialog.
 *
 * Returns: %TRUE if @text parsed, %FALSE if it did not
 */
gboolean
ai_gui_value_from_string(
	GValue      *value,
	GParamSpec  *pspec,
	const gchar *text
);

/* "NAME='value' program 'a word'", as one would type it, for a person to
 * read and to copy.  @env may be NULL. */
gchar *
ai_gui_command_line(
	const gchar * const *argv,
	const gchar * const *env
);

/**
 * ai_gui_value_to_string:
 * @object: the object holding the property
 * @pspec: the property to read
 *
 * Returns: (transfer full): @pspec's current value, spelled the way
 *   ai_gui_value_from_string() would read it back
 */
gchar *
ai_gui_value_to_string(
	GObject    *object,
	GParamSpec *pspec
);

/**
 * ai_gui_format_relative_time:
 * @unix_time: seconds since the epoch, or 0
 *
 * Returns: (transfer full): "just now", "12m ago", "3d ago", or a date
 */
gchar *
ai_gui_format_relative_time(gint64 unix_time);

/* "14:05" or "2:05 PM", and "3 Jan" or "Jan 3", as the locale has them. */
gchar *
ai_gui_format_clock(GDateTime *then);

gchar *
ai_gui_format_day(GDateTime *then);

/**
 * ai_gui_snooze_until:
 * @word: "30m", "3h", "2d", "1w", "tonight", "tomorrow" or "monday"
 * @now_us: real time in microseconds
 *
 * A day begins at nine and an evening at six.
 *
 * Returns: when that is, or 0 when @word is not a time
 */
gint64
ai_gui_snooze_until(
	const gchar *word,
	gint64       now_us
);

/**
 * ai_gui_summarise_prompt:
 * @text: (nullable): what the user typed
 *
 * Turns a prompt into something that fits in a sidebar row.
 *
 * Returns: (transfer full): a single line, elided, never %NULL
 */
gchar *
ai_gui_summarise_prompt(const gchar *text);

/**
 * ai_gui_loops_edit_line:
 * @id: the loop or goal
 * @goal: which kind @id is
 * @interval: (nullable): a loop's new interval ("10m", "self-paced"),
 *   %NULL or blank to leave it
 * @prompt: (nullable): a loop's new prompt; %NULL to leave it, "" for
 *   the maintenance prompt
 * @turns: (nullable): a goal's new turn bound
 * @time: (nullable): a goal's new time bound ("4h")
 * @condition: (nullable): a goal's new condition
 *
 * What the loops view's edit fields mean, as the `/loop edit` or
 * `/goal edit` line the slash command would take. One parser decides
 * both, so the window cannot accept something the command refuses.
 *
 * Returns: (transfer full) (nullable): the line, or %NULL when nothing
 *   changed
 */
gchar *
ai_gui_loops_edit_line(
	const gchar *id,
	gboolean     goal,
	const gchar *interval,
	const gchar *prompt,
	const gchar *turns,
	const gchar *time,
	const gchar *condition
);

/**
 * ai_gui_loops_interval_text:
 * @interval_us: a loop's interval, 0 when self-paced
 *
 * Returns: (transfer full): "45m", "2h", "1d" or "self-paced" -- the
 *   form ai_gui_loops_edit_line() reads back
 */
gchar *
ai_gui_loops_interval_text(gint64 interval_us);

G_END_DECLS
