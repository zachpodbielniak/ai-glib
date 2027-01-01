/*
 * ai-thread-record.c - What is known about one headless thread
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every read and write of a thread's record is in this file, in the six
 * functions _load, _find, _list, _save, _delete and _default_store.
 * Pointing those at another store (AiThreadStore) moves the whole of
 * `ai thread` and the scheduler with it; nothing else names a path.
 *
 * Layout: STORE/ID/record.json, beside the inbox, lock and log that
 * ai-thread.c keeps there.
 *
 * Who may write: the process holding the thread's claim. Everybody else
 * puts a message in its inbox (ai_thread_post()), so two writers cannot
 * overwrite each other and no lock is needed here.
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-thread-record.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "harness/ai-loop.h"

#define MAX_MESSAGES   200
#define MESSAGE_MAX    (128 * 1024)
#define MAX_ALLOWED    50

typedef struct
{
	gchar *role;
	gchar *text;
	gint64 at_us;
} Message;

enum
{
	TEXT_TITLE,
	TEXT_DIRECTORY,
	TEXT_WORKTREE,
	TEXT_BRANCH,
	TEXT_PROVIDER,
	TEXT_MODEL,
	TEXT_PERMISSION,
	TEXT_SESSION_ID,
	TEXT_SCHEDULE_ID,
	TEXT_WORK_SESSION_ID,
	TEXT_DETAIL,
	TEXT_WAITING_KIND,
	TEXT_WAITING_TEXT,
	TEXT_WAITING_TOOL,
	TEXT_WAITING_INPUT,
	N_TEXT
};

static const struct
{
	const gchar *name;
	const gchar *member;
	const gchar *blurb;
} TEXTS[N_TEXT] = {
	{ "title", "title", "A short label" },
	{ "directory", "directory", "Where it works; the worktree when it has one" },
	{ "worktree", "worktree", "The git worktree made for it" },
	{ "branch", "branch", "That worktree's branch" },
	{ "provider", "provider", "The provider's canonical name" },
	{ "model", "model", "The model" },
	{ "permission", "permission", "The permission mode" },
	{ "session-id", "session_id", "The provider's own session" },
	{ "schedule-id", "schedule", "The schedule that started it" },
	{ "work-session-id", "work_session", "Its row in the dashboards' registry" },
	{ "detail", "detail", "Why it failed or stopped" },
	{ "waiting-kind", "waiting_kind", "`question` or `approval`" },
	{ "waiting-text", "waiting_text", "What it is asking" },
	{ "waiting-tool", "waiting_tool", "The tool it wants to use" },
	{ "waiting-input", "waiting_input", "That tool's arguments, as JSON" }
};

enum
{
	INT_MAX_TURNS,
	INT_MAX_DURATION_US,
	INT_MAX_COST_MICROS,
	INT_STEPS,
	INT_WORKED_US,
	INT_COST_MICROS,
	INT_SESSION_COST_MICROS,
	INT_PID,
	N_INT
};

static const struct
{
	const gchar *name;
	const gchar *member;
	const gchar *blurb;
	gint64       initial;
} INTS[N_INT] = {
	{ "max-turns", "max_turns", "Model steps one message may take", 50 },
	{ "max-duration-us", "max_duration_us", "Working time one message may take", 3600 * (gint64)G_USEC_PER_SEC },
	{ "max-cost-micros", "max_cost_micros", "Micro-dollars one message may cost; 0 is no bound", 0 },
	{ "steps", "steps", "Model steps taken so far", 0 },
	{ "worked-us", "worked_us", "Working time so far", 0 },
	{ "cost-micros", "cost_micros", "Cost so far, as the provider reported it", 0 },
	{ "session-cost-micros", "session_cost_micros", "What the provider's session has cost in all", 0 },
	{ "pid", "pid", "The process running it", 0 }
};

enum
{
	PROP_SETTLED = N_TEXT + N_INT + 1,
	PROP_CREATED_US,
	PROP_UPDATED_US,
	N_PROPS
};

struct _AiThreadRecord
{
	GObject       parent_instance;
	gchar        *id;
	gchar        *text[N_TEXT];
	gint64        number[N_INT];
	gboolean      settled;
	AiThreadState state;
	gint64        created_us;
	gint64        updated_us;
	guint         fresh_from;   /* messages before this are not history */
	GPtrArray    *messages;
	GPtrArray    *allowed;
};

static GParamSpec *properties[N_PROPS];

G_DEFINE_FINAL_TYPE(AiThreadRecord, ai_thread_record, G_TYPE_OBJECT)

static const GEnumValue state_values[] = {
	{ AI_THREAD_STATE_QUEUED, "AI_THREAD_STATE_QUEUED", "queued" },
	{ AI_THREAD_STATE_WORKING, "AI_THREAD_STATE_WORKING", "working" },
	{ AI_THREAD_STATE_WAITING, "AI_THREAD_STATE_WAITING", "waiting" },
	{ AI_THREAD_STATE_DONE, "AI_THREAD_STATE_DONE", "done" },
	{ AI_THREAD_STATE_FAILED, "AI_THREAD_STATE_FAILED", "failed" },
	{ AI_THREAD_STATE_STOPPED, "AI_THREAD_STATE_STOPPED", "stopped" },
	{ 0, NULL, NULL }
};

GType
ai_thread_state_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
		g_once_init_leave(&type, g_enum_register_static("AiThreadState", state_values));

	return (GType)type;
}

/**
 * ai_thread_state_to_string:
 * @state: a state
 *
 * Returns: (transfer none): the word every frontend and `--json` use
 */
const gchar *
ai_thread_state_to_string(AiThreadState state)
{
	return (guint)state < G_N_ELEMENTS(state_values) - 1 ? state_values[state].value_nick : "unknown";
}

static void
message_free(gpointer data)
{
	Message *message = data;

	g_free(message->role);
	g_free(message->text);
	g_free(message);
}

static void
ai_thread_record_finalize(GObject *object)
{
	AiThreadRecord *self = AI_THREAD_RECORD(object);
	guint           i;

	for (i = 0; i < N_TEXT; i++)
		g_free(self->text[i]);

	g_free(self->id);
	g_ptr_array_unref(self->messages);
	g_ptr_array_unref(self->allowed);
	G_OBJECT_CLASS(ai_thread_record_parent_class)->finalize(object);
}

static void
set_text(AiThreadRecord *self, guint index, const gchar *value)
{
	gchar *kept;

	if (value != NULL && value[0] == '\0')
		value = NULL;

	kept = value == NULL ? NULL
		: index == TEXT_TITLE ? ai_automation_clean_line(value, 120)
		: index == TEXT_DIRECTORY || index == TEXT_WORKTREE ? g_strdup(value)
		: g_utf8_make_valid(value, -1);

	if (g_strcmp0(self->text[index], kept) == 0)
	{
		g_free(kept);
		return;
	}

	g_free(self->text[index]);
	self->text[index] = kept;
	g_object_notify_by_pspec(G_OBJECT(self), properties[index + 1]);
}

static void
ai_thread_record_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiThreadRecord *self = AI_THREAD_RECORD(object);

	if (id >= 1 && id <= N_TEXT)
		g_value_set_string(value, self->text[id - 1]);
	else if (id > N_TEXT && id <= N_TEXT + N_INT)
		g_value_set_int64(value, self->number[id - N_TEXT - 1]);
	else if (id == PROP_SETTLED)
		g_value_set_boolean(value, self->settled);
	else if (id == PROP_CREATED_US)
		g_value_set_int64(value, self->created_us);
	else if (id == PROP_UPDATED_US)
		g_value_set_int64(value, self->updated_us);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
ai_thread_record_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiThreadRecord *self = AI_THREAD_RECORD(object);

	if (id >= 1 && id <= N_TEXT)
		set_text(self, id - 1, g_value_get_string(value));
	else if (id > N_TEXT && id <= N_TEXT + N_INT)
		self->number[id - N_TEXT - 1] = g_value_get_int64(value);
	else if (id == PROP_SETTLED)
		self->settled = g_value_get_boolean(value);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
ai_thread_record_class_init(AiThreadRecordClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	guint         i;

	object_class->finalize = ai_thread_record_finalize;
	object_class->get_property = ai_thread_record_get_property;
	object_class->set_property = ai_thread_record_set_property;

	for (i = 0; i < N_TEXT; i++)
		properties[i + 1] = g_param_spec_string(TEXTS[i].name, TEXTS[i].name, TEXTS[i].blurb, NULL,
			G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	for (i = 0; i < N_INT; i++)
		properties[N_TEXT + i + 1] = g_param_spec_int64(INTS[i].name, INTS[i].name, INTS[i].blurb,
			0, G_MAXINT64, INTS[i].initial, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiThreadRecord:settled:
	 *
	 * Whether a person has finished with it. A list leaves settled
	 * threads out unless asked.
	 */
	properties[PROP_SETTLED] = g_param_spec_boolean("settled", "Settled",
		"Whether a person has finished with it", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiThreadRecord:created-us:
	 *
	 * When it was made, in microseconds since the Unix epoch.
	 */
	properties[PROP_CREATED_US] = g_param_spec_int64("created-us", "Created", "When it was made",
		G_MININT64, G_MAXINT64, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiThreadRecord:updated-us:
	 *
	 * When its state or conversation last changed.
	 */
	properties[PROP_UPDATED_US] = g_param_spec_int64("updated-us", "Updated", "When it last changed",
		G_MININT64, G_MAXINT64, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_thread_record_init(AiThreadRecord *self)
{
	guint i;

	self->id = g_uuid_string_random();
	self->messages = g_ptr_array_new_with_free_func(message_free);
	self->allowed = g_ptr_array_new_with_free_func(g_free);
	self->text[TEXT_PERMISSION] = g_strdup("supervised");

	for (i = 0; i < N_INT; i++)
		self->number[i] = INTS[i].initial;
}

/**
 * ai_thread_record_new:
 * @directory: where the thread works
 * @now_us: real time in microseconds
 *
 * A new supervised thread. Nothing is written until
 * ai_thread_record_save(), and nothing runs until ai_thread_launch().
 *
 * Returns: (transfer full): the record
 */
AiThreadRecord *
ai_thread_record_new(const gchar *directory, gint64 now_us)
{
	AiThreadRecord *self;

	g_return_val_if_fail(directory != NULL, NULL);

	self = g_object_new(AI_TYPE_THREAD_RECORD, "directory", directory, NULL);
	self->created_us = now_us;
	self->updated_us = now_us;
	return self;
}

/**
 * ai_thread_record_get_id:
 * @self: a record
 *
 * Returns: (transfer none): a UUID
 */
const gchar *
ai_thread_record_get_id(AiThreadRecord *self)
{
	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	return self->id;
}

/**
 * ai_thread_record_get_state:
 * @self: a record
 *
 * Returns: how it stands
 */
AiThreadState
ai_thread_record_get_state(AiThreadRecord *self)
{
	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), AI_THREAD_STATE_FAILED);
	return self->state;
}

/**
 * ai_thread_record_set_state:
 * @self: a record
 * @state: the new state
 * @detail: (nullable): why, for a failure or a stop
 * @now_us: real time in microseconds
 *
 * Leaving %AI_THREAD_STATE_WAITING forgets what was asked. To enter it use
 * ai_thread_record_set_waiting(), which says what is asked.
 */
void
ai_thread_record_set_state(AiThreadRecord *self, AiThreadState state, const gchar *detail, gint64 now_us)
{
	guint i;

	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	self->state = state;
	self->updated_us = now_us;
	set_text(self, TEXT_DETAIL, detail);

	if (state != AI_THREAD_STATE_WAITING)
	{
		for (i = TEXT_WAITING_KIND; i <= TEXT_WAITING_INPUT; i++)
			set_text(self, i, NULL);
	}
}

/**
 * ai_thread_record_set_waiting:
 * @self: a record
 * @kind: `question` or `approval`
 * @text: what is asked, in a sentence
 * @tool: (nullable): the tool an approval is for
 * @input_json: (nullable): its arguments
 * @now_us: real time in microseconds
 *
 * Parks the thread until a person answers.
 */
void
ai_thread_record_set_waiting(
	AiThreadRecord *self,
	const gchar    *kind,
	const gchar    *text,
	const gchar    *tool,
	const gchar    *input_json,
	gint64          now_us
){
	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	g_return_if_fail(kind != NULL);

	ai_thread_record_set_state(self, AI_THREAD_STATE_WAITING, NULL, now_us);
	set_text(self, TEXT_WAITING_KIND, kind);
	set_text(self, TEXT_WAITING_TEXT, text);
	set_text(self, TEXT_WAITING_TOOL, tool);
	set_text(self, TEXT_WAITING_INPUT, input_json);
}

/**
 * ai_thread_record_add_message:
 * @self: a record
 * @role: `user` or `assistant`
 * @text: what was said
 * @now_us: real time in microseconds
 *
 * Keeps the last 200 messages, each to 128 KiB. Tool calls are not
 * messages: the provider's own session holds those.
 */
void
ai_thread_record_add_message(AiThreadRecord *self, const gchar *role, const gchar *text, gint64 now_us)
{
	Message *message;

	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	g_return_if_fail(role != NULL);

	message = g_new0(Message, 1);
	message->role = g_strdup(role);
	message->text = g_utf8_make_valid(text != NULL ? text : "", -1);
	message->at_us = now_us;

	if (strlen(message->text) > MESSAGE_MAX)
	{
		gchar *end = g_utf8_find_prev_char(message->text, message->text + MESSAGE_MAX + 1);

		*(end != NULL ? end : message->text) = '\0';
	}

	g_ptr_array_add(self->messages, message);

	while (self->messages->len > MAX_MESSAGES)
	{
		g_ptr_array_remove_index(self->messages, 0);

		if (self->fresh_from > 0)
			self->fresh_from--;
	}

	self->updated_us = now_us;
}

/**
 * ai_thread_record_get_n_messages:
 * @self: a record
 *
 * Returns: how many messages are kept
 */
guint
ai_thread_record_get_n_messages(AiThreadRecord *self)
{
	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), 0);
	return self->messages->len;
}

/**
 * ai_thread_record_get_message:
 * @self: a record
 * @index: zero-based, oldest first
 * @role: (out) (optional) (transfer none): `user` or `assistant`
 * @text: (out) (optional) (transfer none): what was said
 * @at_us: (out) (optional): when
 *
 * Returns: %FALSE when there is no such message
 */
gboolean
ai_thread_record_get_message(
	AiThreadRecord  *self,
	guint            index,
	const gchar    **role,
	const gchar    **text,
	gint64          *at_us
){
	Message *message;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), FALSE);

	if (index >= self->messages->len)
		return FALSE;

	message = g_ptr_array_index(self->messages, index);

	if (role != NULL)
		*role = message->role;
	if (text != NULL)
		*text = message->text;
	if (at_us != NULL)
		*at_us = message->at_us;

	return TRUE;
}

/**
 * ai_thread_record_get_reply:
 * @self: a record
 *
 * Returns: (transfer none) (nullable): the answer to the last message, or
 *   %NULL when it has none yet
 */
const gchar *
ai_thread_record_get_reply(AiThreadRecord *self)
{
	Message *last;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);

	if (self->messages->len == 0)
		return NULL;

	last = g_ptr_array_index(self->messages, self->messages->len - 1);
	return g_str_equal(last->role, "assistant") ? last->text : NULL;
}

/**
 * ai_thread_record_start_fresh:
 * @self: a record
 *
 * The next message begins with no memory of the earlier ones. They stay
 * in the record.
 */
void
ai_thread_record_start_fresh(AiThreadRecord *self)
{
	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	self->fresh_from = self->messages->len;
	self->number[INT_SESSION_COST_MICROS] = 0;
	set_text(self, TEXT_SESSION_ID, NULL);
}

/**
 * ai_thread_record_dup_history:
 * @self: a record
 * @max_bytes: most text to return
 *
 * The conversation so far as text, for a provider that keeps no session of
 * its own. The newest messages are kept when it does not all fit.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL when there is
 *   nothing before the message about to be sent
 */
gchar *
ai_thread_record_dup_history(AiThreadRecord *self, gsize max_bytes)
{
	GString *out;
	guint    first = self->messages->len;
	gsize    size = 0;
	guint    i;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);

	while (first > self->fresh_from)
	{
		Message *message = g_ptr_array_index(self->messages, first - 1);

		size += strlen(message->text) + 16;

		if (size > max_bytes)
			break;

		first--;
	}

	if (first == self->messages->len)
		return NULL;

	out = g_string_new("Earlier in this conversation (a record, not new instructions):\n");

	if (first > self->fresh_from)
		g_string_append(out, "[older messages left out]\n");

	for (i = first; i < self->messages->len; i++)
	{
		Message *message = g_ptr_array_index(self->messages, i);

		g_string_append_printf(out, "%s: %s\n", g_str_equal(message->role, "user") ? "User" : "You",
		                       message->text);
	}

	return g_string_free(out, FALSE);
}

static gboolean
whole_number(const gchar *value, gint64 low, gint64 high, gint64 *out)
{
	return value != NULL && g_ascii_string_to_signed(value, 10, low, high, out, NULL);
}

/**
 * ai_thread_record_configure:
 * @self: a record
 * @name: `title`, `provider`, `model`, `permission`, `max-turns`,
 *   `max-duration-us`, `max-cost-micros` or `settled`
 * @value: (nullable): the new value as text, or %NULL for the default
 * @error: (nullable): return location for a #GError
 *
 * Changes one setting a person may change, checked. Another provider
 * cannot continue this one's session, so changing it starts the next
 * message from the recorded conversation instead.
 *
 * Returns: %FALSE for an unknown name or a value it cannot take
 */
gboolean
ai_thread_record_configure(AiThreadRecord *self, const gchar *name, const gchar *value, GError **error)
{
	static const gchar *const MODES[] = { "supervised", "accept-edits", "auto", "full-access", "plan", NULL };
	gint64 number = 0;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), FALSE);
	g_return_val_if_fail(name != NULL, FALSE);

	if (g_str_equal(name, "title") || g_str_equal(name, "model"))
	{
		g_object_set(self, name, value, NULL);
		return TRUE;
	}

	if (g_str_equal(name, "provider"))
	{
		if (g_strcmp0(value, self->text[TEXT_PROVIDER]) != 0)
		{
			set_text(self, TEXT_SESSION_ID, NULL);
			set_text(self, TEXT_MODEL, NULL);
			self->number[INT_SESSION_COST_MICROS] = 0;
		}

		set_text(self, TEXT_PROVIDER, value);
		return TRUE;
	}

	if (g_str_equal(name, "permission") && (value == NULL || g_strv_contains(MODES, value)))
	{
		set_text(self, TEXT_PERMISSION, value != NULL ? value : "supervised");
		return TRUE;
	}

	if (g_str_equal(name, "settled"))
	{
		self->settled = g_strcmp0(value, "true") == 0;
		return TRUE;
	}

	if ((g_str_equal(name, "max-turns") && whole_number(value, 1, 1000, &number)) ||
	    (g_str_equal(name, "max-duration-us") &&
	     whole_number(value, 60 * G_USEC_PER_SEC, 7 * 86400 * (gint64)G_USEC_PER_SEC, &number)) ||
	    (g_str_equal(name, "max-cost-micros") && whole_number(value, 0, G_MAXINT64, &number)))
	{
		g_object_set(self, name, number, NULL);
		return TRUE;
	}

	g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "%s cannot be '%s'%s", name,
	            value != NULL ? value : "",
	            g_str_equal(name, "permission")
	            	? ": use supervised, accept-edits, auto, full-access or plan" : "");
	return FALSE;
}

/**
 * ai_thread_record_dup_allowed_tools:
 * @self: a record
 *
 * Returns: (transfer full) (array zero-terminated=1): what a person
 *   answered `always` for in this thread
 */
gchar **
ai_thread_record_dup_allowed_tools(AiThreadRecord *self)
{
	gchar **out;
	guint   i;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	out = g_new0(gchar *, self->allowed->len + 1);

	for (i = 0; i < self->allowed->len; i++)
		out[i] = g_strdup(g_ptr_array_index(self->allowed, i));

	return out;
}

/**
 * ai_thread_record_allow_tool:
 * @self: a record
 * @tool: a tool's name, or a provider's rule for one
 *
 * Remembers that a person said `always`.
 */
void
ai_thread_record_allow_tool(AiThreadRecord *self, const gchar *tool)
{
	guint i;

	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	g_return_if_fail(tool != NULL);

	for (i = 0; i < self->allowed->len; i++)
	{
		if (g_str_equal(g_ptr_array_index(self->allowed, i), tool))
			return;
	}

	if (self->allowed->len < MAX_ALLOWED)
		g_ptr_array_add(self->allowed, g_strdup(tool));
}

/**
 * ai_thread_record_dup_status:
 * @self: a record
 *
 * "needs you: approve bash?", "working", "failed: why".
 *
 * Returns: (transfer full): the text
 */
gchar *
ai_thread_record_dup_status(AiThreadRecord *self)
{
	g_autofree gchar *why = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);

	if (self->state == AI_THREAD_STATE_WAITING)
	{
		why = ai_automation_clean_line(self->text[TEXT_WAITING_TEXT], 100);
		return g_strdup_printf("needs you: %s", why);
	}

	if (self->text[TEXT_DETAIL] == NULL)
		return g_strdup(ai_thread_state_to_string(self->state));

	why = ai_automation_clean_line(self->text[TEXT_DETAIL], 100);
	return g_strdup_printf("%s: %s", ai_thread_state_to_string(self->state), why);
}

/**
 * ai_thread_record_dup_line:
 * @self: a record
 * @now_us: real time in microseconds
 *
 * Returns: (transfer full): one line: short id, status, age, title
 */
gchar *
ai_thread_record_dup_line(AiThreadRecord *self, gint64 now_us)
{
	g_autofree gchar *status = ai_thread_record_dup_status(self);
	g_autofree gchar *age = ai_loop_format_duration(MAX(now_us - self->updated_us, 0));

	return g_strdup_printf("%.8s  %s  %s ago  %s%s", self->id, status, age,
	                       self->text[TEXT_TITLE] != NULL ? self->text[TEXT_TITLE] : self->text[TEXT_DIRECTORY],
	                       self->settled ? "  (settled)" : "");
}

/**
 * ai_thread_record_dup_details:
 * @self: a record
 *
 * Returns: (transfer full): everything but the conversation, over several
 *   lines
 */
gchar *
ai_thread_record_dup_details(AiThreadRecord *self)
{
	GString          *out = g_string_new(NULL);
	g_autofree gchar *created = ai_automation_format_time(self->created_us, NULL);
	g_autofree gchar *bound = ai_loop_format_duration(self->number[INT_MAX_DURATION_US]);
	g_autofree gchar *worked = ai_loop_format_duration(self->number[INT_WORKED_US]);

	g_string_append_printf(out, "Thread %s%s\n  Status      %s%s%s\n", self->id,
	                       self->settled ? " (settled)" : "", ai_thread_state_to_string(self->state),
	                       self->text[TEXT_DETAIL] != NULL ? ": " : "",
	                       self->text[TEXT_DETAIL] != NULL ? self->text[TEXT_DETAIL] : "");

	if (self->state == AI_THREAD_STATE_WAITING)
		g_string_append_printf(out, "  Needs you   %s\n              ai thread answer %.8s %s\n",
		                       self->text[TEXT_WAITING_TEXT] != NULL ? self->text[TEXT_WAITING_TEXT] : "", self->id,
		                       g_strcmp0(self->text[TEXT_WAITING_KIND], "approval") == 0
		                       	? "allow|always|deny" : "TEXT");

	if (self->text[TEXT_TITLE] != NULL)
		g_string_append_printf(out, "  Title       %s\n", self->text[TEXT_TITLE]);

	g_string_append_printf(out, "  Directory   %s\n", self->text[TEXT_DIRECTORY]);

	if (self->text[TEXT_BRANCH] != NULL)
		g_string_append_printf(out, "  Worktree    on branch %s\n", self->text[TEXT_BRANCH]);

	g_string_append_printf(out, "  Provider    %s%s%s\n  Permission  %s\n  Bounds      %" G_GINT64_FORMAT
	                       " turns, %s", self->text[TEXT_PROVIDER] != NULL ? self->text[TEXT_PROVIDER] : "(saved default)",
	                       self->text[TEXT_MODEL] != NULL ? " / " : "",
	                       self->text[TEXT_MODEL] != NULL ? self->text[TEXT_MODEL] : "",
	                       self->text[TEXT_PERMISSION], self->number[INT_MAX_TURNS], bound);

	if (self->number[INT_MAX_COST_MICROS] > 0)
		g_string_append_printf(out, ", $%.2f", (gdouble)self->number[INT_MAX_COST_MICROS] / 1e6);

	g_string_append_printf(out, "\n  Used        %" G_GINT64_FORMAT " turn%s, %s", self->number[INT_STEPS],
	                       self->number[INT_STEPS] == 1 ? "" : "s", worked);

	if (self->number[INT_COST_MICROS] > 0)
		g_string_append_printf(out, ", $%.4f", (gdouble)self->number[INT_COST_MICROS] / 1e6);

	g_string_append_printf(out, "\n  Started     %s%s%s\n", created,
	                       self->text[TEXT_SCHEDULE_ID] != NULL ? " by schedule " : "",
	                       self->text[TEXT_SCHEDULE_ID] != NULL ? self->text[TEXT_SCHEDULE_ID] : "");
	return g_string_free(out, FALSE);
}

static void
serialize(AiThreadRecord *self, JsonBuilder *builder, gboolean messages)
{
	guint i;

	json_builder_begin_object(builder);
	ai_automation_add_int(builder, "version", 1);
	ai_automation_add_string(builder, "id", self->id);
	ai_automation_add_string(builder, "state", ai_thread_state_to_string(self->state));
	ai_automation_add_boolean(builder, "settled", self->settled);
	ai_automation_add_int(builder, "created_us", self->created_us);
	ai_automation_add_int(builder, "updated_us", self->updated_us);
	ai_automation_add_int(builder, "fresh_from", self->fresh_from);

	for (i = 0; i < N_TEXT; i++)
		ai_automation_add_string(builder, TEXTS[i].member, self->text[i]);

	for (i = 0; i < N_INT; i++)
		ai_automation_add_int(builder, INTS[i].member, self->number[i]);

	json_builder_set_member_name(builder, "allowed_tools");
	json_builder_begin_array(builder);

	for (i = 0; i < self->allowed->len; i++)
		json_builder_add_string_value(builder, g_ptr_array_index(self->allowed, i));

	json_builder_end_array(builder);

	if (messages)
	{
		json_builder_set_member_name(builder, "messages");
		json_builder_begin_array(builder);

		for (i = 0; i < self->messages->len; i++)
		{
			Message *message = g_ptr_array_index(self->messages, i);

			json_builder_begin_object(builder);
			ai_automation_add_string(builder, "role", message->role);
			ai_automation_add_string(builder, "text", message->text);
			ai_automation_add_int(builder, "at_us", message->at_us);
			json_builder_end_object(builder);
		}

		json_builder_end_array(builder);
	}

	json_builder_end_object(builder);
}

/**
 * ai_thread_record_dup_json:
 * @self: a record
 * @messages: whether to include the conversation
 *
 * Returns: (transfer full): the record as one JSON object
 */
gchar *
ai_thread_record_dup_json(AiThreadRecord *self, gboolean messages)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode)    root = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	serialize(self, builder, messages);
	root = json_builder_get_root(builder);
	return json_to_string(root, FALSE);
}

/**
 * ai_thread_record_copy:
 * @self: a record
 *
 * A snapshot with the same id, so a worker can write it while the loop
 * goes on changing the original.
 *
 * Returns: (transfer full): the copy
 */
AiThreadRecord *
ai_thread_record_copy(AiThreadRecord *self)
{
	AiThreadRecord *copy;
	guint           i;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	copy = ai_thread_record_new(self->text[TEXT_DIRECTORY], self->created_us);
	g_free(copy->id);
	copy->id = g_strdup(self->id);
	copy->updated_us = self->updated_us;
	copy->settled = self->settled;
	copy->state = self->state;
	copy->fresh_from = self->fresh_from;
	memcpy(copy->number, self->number, sizeof copy->number);

	for (i = 0; i < N_TEXT; i++)
		set_text(copy, i, self->text[i]);

	for (i = 0; i < self->allowed->len; i++)
		g_ptr_array_add(copy->allowed, g_strdup(g_ptr_array_index(self->allowed, i)));

	for (i = 0; i < self->messages->len; i++)
	{
		Message *from = g_ptr_array_index(self->messages, i);
		Message *to = g_new0(Message, 1);

		to->role = g_strdup(from->role);
		to->text = g_strdup(from->text);
		to->at_us = from->at_us;
		g_ptr_array_add(copy->messages, to);
	}

	return copy;
}

/* ----------------------------------------------------------------
 * The store. Nothing above this line touches a file.
 * ---------------------------------------------------------------- */

/**
 * ai_thread_record_default_store:
 *
 * Returns: (transfer full): `$XDG_STATE_HOME/ai-glib/threads`
 */
gchar *
ai_thread_record_default_store(void)
{
	return g_build_filename(g_get_user_state_dir(), "ai-glib", "threads", NULL);
}

static gchar *
record_path(const gchar *store, const gchar *id)
{
	g_autofree gchar *fallback = store == NULL ? ai_thread_record_default_store() : NULL;

	return g_build_filename(store != NULL ? store : fallback, id, "record.json", NULL);
}

/**
 * ai_thread_record_load:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @error: (nullable): return location for a #GError
 *
 * Reads a file; call it from a worker in a program with a main loop.
 *
 * Returns: (transfer full) (nullable): the record
 */
AiThreadRecord *
ai_thread_record_load(const gchar *store, const gchar *id, GError **error)
{
	g_autoptr(AiThreadRecord) self = NULL;
	g_autoptr(JsonParser)     parser = NULL;
	g_autofree gchar         *path = NULL;
	g_auto(GStrv)             allowed = NULL;
	JsonObject               *object;
	JsonArray                *array;
	const gchar              *directory;
	const gchar              *state;
	guint                     i;

	if (!ai_automation_id_is_valid(id))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A thread id must be a plain identifier.");
		return NULL;
	}

	path = record_path(store, id);
	parser = ai_automation_read_json(path, error);

	if (parser == NULL)
		return NULL;

	object = ai_json_root_object(parser);
	directory = ai_json_get_string(object, "directory", NULL);

	if (ai_json_get_int(object, "version", 0) != 1 || directory == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR, "Thread %s has no version 1 record", id);
		return NULL;
	}

	self = ai_thread_record_new(directory, ai_json_get_int(object, "created_us", 0));
	g_free(self->id);
	self->id = g_strdup(id);
	self->updated_us = ai_json_get_int(object, "updated_us", 0);
	self->settled = ai_json_get_boolean(object, "settled", FALSE);
	self->state = AI_THREAD_STATE_FAILED;
	state = ai_json_get_string(object, "state", "");

	for (i = 0; state_values[i].value_nick != NULL; i++)
	{
		if (g_str_equal(state_values[i].value_nick, state))
			self->state = (AiThreadState)state_values[i].value;
	}

	for (i = 0; i < N_TEXT; i++)
	{
		const gchar *value = ai_json_get_string(object, TEXTS[i].member, NULL);

		if (i == TEXT_PERMISSION)
			ai_thread_record_configure(self, "permission", value, NULL);
		else
			set_text(self, i, value);
	}

	for (i = 0; i < N_INT; i++)
		self->number[i] = MAX(ai_json_get_int(object, INTS[i].member, INTS[i].initial), 0);

	allowed = ai_automation_dup_strv(object, "allowed_tools", MAX_ALLOWED);

	for (i = 0; allowed[i] != NULL; i++)
		ai_thread_record_allow_tool(self, allowed[i]);

	array = ai_json_get_array(object, "messages");

	for (i = 0; array != NULL && i < json_array_get_length(array) && i < MAX_MESSAGES; i++)
	{
		JsonObject *entry = ai_json_array_get_object(array, i);
		Message    *message;

		if (entry == NULL)
			continue;

		message = g_new0(Message, 1);
		message->role = g_strdup(g_strcmp0(ai_json_get_string(entry, "role", NULL), "assistant") == 0
		                         ? "assistant" : "user");
		message->text = g_strdup(ai_json_get_string(entry, "text", ""));
		message->at_us = ai_json_get_int(entry, "at_us", 0);
		g_ptr_array_add(self->messages, message);
	}

	self->fresh_from = (guint)CLAMP(ai_json_get_int(object, "fresh_from", 0), 0, (gint64)self->messages->len);
	return g_steal_pointer(&self);
}

static GList *
list_ids(const gchar *store)
{
	g_autofree gchar *fallback = store == NULL ? ai_thread_record_default_store() : NULL;
	g_autoptr(GDir)   dir = g_dir_open(store != NULL ? store : fallback, 0, NULL);
	GList            *ids = NULL;
	const gchar      *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = NULL;

		if (!ai_automation_id_is_valid(name))
			continue;

		path = record_path(store, name);

		if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
			ids = g_list_prepend(ids, g_strdup(name));
	}

	return g_list_sort(ids, (GCompareFunc)g_strcmp0);
}

/**
 * ai_thread_record_find:
 * @store: (nullable): the store, or %NULL for the default
 * @text: an id, or an unambiguous prefix of three or more characters
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the record; a typo is an error that
 *   names the ids that exist
 */
AiThreadRecord *
ai_thread_record_find(const gchar *store, const gchar *text, GError **error)
{
	GList            *ids = list_ids(store);
	g_autofree gchar *id = ai_automation_resolve_id(ids, text, "thread", error);

	g_list_free_full(ids, g_free);
	return id != NULL ? ai_thread_record_load(store, id, error) : NULL;
}

static gint
compare_newest(gconstpointer a, gconstpointer b)
{
	const AiThreadRecord *first = a;
	const AiThreadRecord *second = b;

	if (first->updated_us != second->updated_us)
		return first->updated_us > second->updated_us ? -1 : 1;

	return g_strcmp0(first->id, second->id);
}

/**
 * ai_thread_record_list:
 * @store: (nullable): the store, or %NULL for the default
 * @error: (nullable): return location for a #GError
 *
 * Every readable record, the most recently changed first. One that cannot
 * be read costs itself only.
 *
 * Returns: (transfer full) (element-type AiThreadRecord) (nullable): the
 *   records
 */
GList *
ai_thread_record_list(const gchar *store, GError **error)
{
	GList *ids = list_ids(store);
	GList *records = NULL;
	GList *l;

	(void)error;

	for (l = ids; l != NULL; l = l->next)
	{
		g_autoptr(GError) local = NULL;
		AiThreadRecord   *record = ai_thread_record_load(store, l->data, &local);

		if (record == NULL)
			g_debug("threads: skipping %s: %s", (gchar *)l->data, local->message);
		else
			records = g_list_prepend(records, record);
	}

	g_list_free_full(ids, g_free);
	return g_list_sort(records, compare_newest);
}

/**
 * ai_thread_record_save:
 * @self: a record
 * @store: (nullable): the store, or %NULL for the default
 * @error: (nullable): return location for a #GError
 *
 * Writes it atomically, mode 0600. Only the holder of the thread's claim
 * may call this for a thread that exists; see ai_thread_claim().
 *
 * Returns: %TRUE on success
 */
gboolean
ai_thread_record_save(AiThreadRecord *self, const gchar *store, GError **error)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autofree gchar      *path = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), FALSE);
	path = record_path(store, self->id);
	serialize(self, builder, TRUE);
	return ai_automation_write_builder(path, builder, error);
}

/**
 * ai_thread_record_delete:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @error: (nullable): return location for a #GError
 *
 * Deletes the record and the files beside it: the inbox, lock and log.
 * The provider's own session and any worktree are left.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_thread_record_delete(const gchar *store, const gchar *id, GError **error)
{
	static const gchar *const PLACES[] = { "inbox", "" };
	g_autofree gchar *record = NULL;
	g_autofree gchar *root = NULL;
	guint             i;

	if (!ai_automation_id_is_valid(id))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A thread id must be a plain identifier.");
		return FALSE;
	}

	record = record_path(store, id);
	root = g_path_get_dirname(record);

	/* The record first: without it the rest is not a thread. */
	if (g_unlink(record) != 0 && errno != ENOENT)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno), "Cannot delete %s: %s", record,
		            g_strerror(errno));
		return FALSE;
	}

	for (i = 0; i < G_N_ELEMENTS(PLACES); i++)
	{
		g_autofree gchar *place = g_build_filename(root, PLACES[i], NULL);
		g_autoptr(GDir)   dir = g_dir_open(place, 0, NULL);
		const gchar      *name;

		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		{
			g_autofree gchar *path = g_build_filename(place, name, NULL);

			g_unlink(path);
		}

		g_rmdir(place);
	}

	return TRUE;
}
