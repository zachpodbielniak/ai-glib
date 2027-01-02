/*
 * ai-thread-record.c - An AiThread as `ai thread` and the scheduler see it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A headless thread is a thread in AiThreadStore like any other: ai-tui,
 * ai-gui and `ai thread` have one list. This is a view of one, with what
 * only a run without a person needs (bounds, what it waits for, who runs
 * it) in the member "automation" of the thread's record. Everything else
 * is the thread's own, so a title given in a window is the title here.
 *
 * Beside the store's files, STORE/ID/ holds the inbox, the claim and the
 * log: those are files because two processes meet in them (ai-thread.c).
 *
 * Who may write "automation" and run turns: the process that holds the
 * claim. Everybody else puts a message in the inbox (ai_thread_post()).
 * The rest of a record merges, so pinning a running thread is fine.
 */

#include "config.h"

#include <string.h>

#include <glib/gstdio.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-thread-private.h"
#include "automation/ai-thread-record.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-permission-mode.h"
#include "harness/ai-loop.h"
#include "model/ai-message.h"
#include "store/ai-store-private.h"
#include "store/ai-thread-private.h"
#include "view/ai-view-blocks.h"

#define OWN            "automation"
#define MAX_ALLOWED    50

enum
{
	TEXT_TITLE,
	TEXT_DIRECTORY,
	TEXT_PROJECT,
	TEXT_WORKTREE,
	TEXT_BRANCH,
	TEXT_PROVIDER,
	TEXT_MODEL,
	TEXT_PERMISSION,
	TEXT_PERMISSION_NOTE,
	TEXT_WORKTREE_NOTE,
	TEXT_SESSION_ID,
	TEXT_SCHEDULE_ID,
	TEXT_WORK_SESSION_ID,
	TEXT_DETAIL,
	TEXT_WAITING_KIND,
	TEXT_QUESTION_ID,
	TEXT_WAITING_TEXT,
	TEXT_WAITING_TOOL,
	TEXT_WAITING_INPUT,
	N_TEXT
};

/* @field: the thread's own field; NULL for a member of "automation". */
static const struct
{
	const gchar *name;
	const gchar *member;
	const gchar *field;
	const gchar *blurb;
} TEXTS[N_TEXT] = {
	{ "title", "title", "title", "A short label" },
	{ "directory", "directory", "directory", "Where it works; the worktree when it has one" },
	{ "project", "project", "project", "The project, as AiWorkSession names one" },
	{ "worktree", "worktree", NULL, "The git worktree made for it" },
	{ "branch", "branch", "branch", "The branch it works on" },
	{ "provider", "provider", "provider", "The provider's canonical name" },
	{ "model", "model", "model", "The model" },
	{ "permission", "permission", "permission-mode", "The permission mode" },
	{ "permission-note", "permission_note", NULL, "Why a stricter mode is in force than the one asked for" },
	{ "worktree-note", "worktree_note", NULL, "What is missing in its worktree, such as a script that waits for approval" },
	{ "session-id", "session_id", "native-session-id", "The provider's own session" },
	{ "schedule-id", "schedule", NULL, "The schedule that started it" },
	{ "work-session-id", "work_session", NULL, "Its row in the dashboards' registry" },
	{ "detail", "detail", NULL, "Why it failed or stopped" },
	{ "waiting-kind", "waiting_kind", NULL, "`approval`, `question`, `plan`, `form` or `secret`" },
	{ "question-id", "question_id", NULL, "Which question that is; an answer names it" },
	{ "waiting-text", "waiting_text", NULL, "What it is asking" },
	{ "waiting-tool", "waiting_tool", NULL, "The tool it wants to use" },
	{ "waiting-input", "waiting_input", NULL, "That tool's arguments, as JSON, when a CLI was refused it" }
};

enum
{
	INT_MAX_TURNS,
	INT_MAX_DURATION_US,
	INT_MAX_COST_MICROS,
	INT_MAX_WAIT_US,
	INT_STEPS,
	INT_WORKED_US,
	INT_COST_MICROS,
	INT_SESSION_COST_MICROS,
	INT_ASKED_US,
	INT_RESUME_US,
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
	{ "max-wait-us", "max_wait_us", "How long its process stays while it waits for a person",
	  3600 * (gint64)G_USEC_PER_SEC },
	{ "steps", "steps", "Model steps taken so far", 0 },
	{ "worked-us", "worked_us", "Working time so far", 0 },
	{ "cost-micros", "cost_micros", "Cost so far, as the provider reported it", 0 },
	{ "session-cost-micros", "session_cost_micros", "What the provider's session has cost in all", 0 },
	{ "asked-us", "asked_us", "When it last asked something", 0 },
	{ "resume-us", "resume_us", "When it goes on by itself after a usage limit, or 0", 0 },
	{ "pid", "pid", "The process running it", 0 }
};

enum
{
	PROP_SETTLED = N_TEXT + N_INT + 1,
	PROP_EXTERNAL_INPUT,
	PROP_ALLOW_NETWORK,
	PROP_RESUME_AT_RESET,
	PROP_CREATED_US,
	PROP_UPDATED_US,
	N_PROPS
};

struct _AiThreadRecord
{
	GObject   parent_instance;
	AiThread *thread;
	gchar    *reply;       /* what get_reply() lent out */
};

static GParamSpec *properties[N_PROPS];

/**
 * AiThreadRecord:
 *
 * A thread as something that runs: its state, its bounds, what it asks.
 */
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

/* What only a headless run needs, or NULL. Never kept: a save replaces it. */
static JsonObject *
own(AiThreadRecord *self)
{
	return ai_json_get_object(ai_thread_get_data(self->thread), OWN);
}

static JsonObject *
need_own(AiThreadRecord *self)
{
	JsonObject *object = own(self);

	if (object == NULL)
	{
		object = json_object_new();
		json_object_set_object_member(ai_thread_get_data(self->thread), OWN, object);
	}

	return object;
}

static void
ai_thread_record_finalize(GObject *object)
{
	AiThreadRecord *self = AI_THREAD_RECORD(object);

	g_clear_object(&self->thread);
	g_free(self->reply);
	G_OBJECT_CLASS(ai_thread_record_parent_class)->finalize(object);
}

static const gchar *
text_of(AiThreadRecord *self, guint index)
{
	const gchar     *value = TEXTS[index].field != NULL ? ai_thread_get_field(self->thread, TEXTS[index].field)
		: ai_json_get_string(own(self), TEXTS[index].member, NULL);
	AiPermissionMode mode;

	/* A mode nobody wrote, or that this version does not know, is the
	 * one that asks. */
	if (index == TEXT_PERMISSION && (!ai_permission_mode_from_string(value, &mode) || mode == AI_PERMISSION_MODE_DEFAULT))
		return "supervised";

	return value;
}

static void
set_text(AiThreadRecord *self, guint index, const gchar *value)
{
	g_autofree gchar *kept = NULL;

	if (value != NULL && value[0] == '\0')
		value = NULL;

	kept = value == NULL ? NULL : index == TEXT_TITLE ? ai_automation_clean_line(value, 120)
		: g_utf8_make_valid(value, -1);

	if (g_strcmp0(text_of(self, index), kept) == 0)
		return;

	if (TEXTS[index].field != NULL)
		ai_thread_set_field(self->thread, TEXTS[index].field, kept);
	else
		ai_store_json_set_string(need_own(self), TEXTS[index].member, kept);

	g_object_notify_by_pspec(G_OBJECT(self), properties[index + 1]);
}

static gint64
number_of(AiThreadRecord *self, guint index)
{
	return MAX(ai_json_get_int(own(self), INTS[index].member, INTS[index].initial), 0);
}

static void
set_number(AiThreadRecord *self, guint index, gint64 value)
{
	json_object_set_int_member(need_own(self), INTS[index].member, value);
}

static gboolean
is_settled(AiThreadRecord *self)
{
	return ai_thread_get_lifecycle(self->thread, g_get_real_time()) == AI_THREAD_SETTLED;
}

static void
set_settled(AiThreadRecord *self, gboolean settled)
{
	if (settled != is_settled(self))
		ai_thread_set_lifecycle(self->thread, settled ? AI_THREAD_SETTLED : AI_THREAD_ACTIVE, 0, "person",
		                        g_get_real_time());
}

static void
ai_thread_record_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiThreadRecord *self = AI_THREAD_RECORD(object);

	if (id >= 1 && id <= N_TEXT)
		g_value_set_string(value, text_of(self, id - 1));
	else if (id > N_TEXT && id <= N_TEXT + N_INT)
		g_value_set_int64(value, number_of(self, id - N_TEXT - 1));
	else if (id == PROP_SETTLED)
		g_value_set_boolean(value, is_settled(self));
	else if (id == PROP_EXTERNAL_INPUT)
		g_value_set_boolean(value, ai_json_get_boolean(own(self), "external_input", FALSE));
	else if (id == PROP_ALLOW_NETWORK)
		g_value_set_boolean(value, ai_json_get_boolean(own(self), "allow_network", FALSE));
	else if (id == PROP_RESUME_AT_RESET)
		g_value_set_boolean(value, ai_json_get_boolean(own(self), "resume_at_reset", FALSE));
	else if (id == PROP_CREATED_US)
		g_value_set_int64(value, ai_thread_get_created(self->thread));
	else if (id == PROP_UPDATED_US)
		g_value_set_int64(value, ai_thread_get_updated(self->thread));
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
		set_number(self, id - N_TEXT - 1, g_value_get_int64(value));
	else if (id == PROP_SETTLED)
		set_settled(self, g_value_get_boolean(value));
	else if (id == PROP_EXTERNAL_INPUT)
	{
		/* What was read cannot be unread. */
		if (g_value_get_boolean(value))
			json_object_set_boolean_member(need_own(self), "external_input", TRUE);
	}
	else if (id == PROP_ALLOW_NETWORK)
		json_object_set_boolean_member(need_own(self), "allow_network", g_value_get_boolean(value));
	else if (id == PROP_RESUME_AT_RESET)
		json_object_set_boolean_member(need_own(self), "resume_at_reset", g_value_get_boolean(value));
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
	 * AiThreadRecord:external-input:
	 *
	 * Whether text that somebody else wrote has reached it: a webhook's
	 * body, a pull request, an issue. Such a text can tell the model to
	 * read a file and send it somewhere, so this thread asks before it
	 * uses the network, runs a command or reads outside its directory,
	 * in every mode, unless :allow-network. It is never taken back, and
	 * every later message is under it.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_EXTERNAL_INPUT] = g_param_spec_boolean("external-input", "External input",
		"Whether text somebody else wrote has reached it", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiThreadRecord:allow-network:
	 *
	 * Whether a person let an :external-input thread work in its own
	 * permission mode all the same. Only a schedule's owner does
	 * (#AiSchedule:allow-network), and nothing that arrives can.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_ALLOW_NETWORK] = g_param_spec_boolean("allow-network", "Allow network",
		"Whether external input does not make it ask more", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiThreadRecord:resume-at-reset:
	 *
	 * Whether a message that stopped at the account's usage limit goes on
	 * by itself, once, when the limit is over (#AiLimitRecovery). Nothing
	 * does unless somebody said so.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_RESUME_AT_RESET] = g_param_spec_boolean("resume-at-reset", "Resume at reset",
		"Whether it goes on by itself when a usage limit is over", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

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
	(void)self;
}

/* Takes @thread. */
static AiThreadRecord *
record_for(AiThread *thread)
{
	AiThreadRecord *self = g_object_new(AI_TYPE_THREAD_RECORD, NULL);

	self->thread = thread;
	return self;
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
	JsonObject     *data;

	g_return_val_if_fail(directory != NULL, NULL);

	self = record_for(ai_thread_new(NULL));
	data = ai_thread_get_data(self->thread);
	json_object_set_int_member(data, "created", now_us);
	json_object_set_int_member(data, "updated", now_us);
	json_object_set_int_member(data, "seen", now_us);
	set_text(self, TEXT_DIRECTORY, directory);
	ai_thread_set_field(self->thread, "permission-mode", "supervised");
	json_object_set_string_member(need_own(self), "state", ai_thread_state_to_string(AI_THREAD_STATE_QUEUED));
	return self;
}

/**
 * ai_thread_record_new_for_thread:
 * @thread: a thread from #AiThreadStore
 *
 * The same thread, seen from here. Changing one changes the other.
 *
 * Returns: (transfer full): the record
 *
 * Since: 0.33.0
 */
AiThreadRecord *
ai_thread_record_new_for_thread(AiThread *thread)
{
	g_return_val_if_fail(AI_IS_THREAD(thread), NULL);

	return record_for(g_object_ref(thread));
}

/**
 * ai_thread_record_get_thread:
 * @self: a record
 *
 * Returns: (transfer none): the thread in the store: its messages, blocks,
 *   usage, links, and whether it is pinned or unread
 *
 * Since: 0.33.0
 */
AiThread *
ai_thread_record_get_thread(AiThreadRecord *self)
{
	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	return self->thread;
}

/**
 * ai_thread_record_get_id:
 * @self: a record
 *
 * Returns: (transfer none): the thread's id, a UUID
 */
const gchar *
ai_thread_record_get_id(AiThreadRecord *self)
{
	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	return ai_thread_get_id(self->thread);
}

/* What the dashboards, the search and the other frontends read. */
static const gchar *
status_word(AiThreadState state)
{
	switch (state)
	{
	case AI_THREAD_STATE_WORKING:
		return "WORK";
	case AI_THREAD_STATE_WAITING:
		return "INPUT";
	case AI_THREAD_STATE_DONE:
		return "DONE";
	case AI_THREAD_STATE_FAILED:
		return "ERROR";
	case AI_THREAD_STATE_STOPPED:
		return "STOPPED";
	case AI_THREAD_STATE_QUEUED:
	default:
		return "IDLE";
	}
}

/**
 * ai_thread_record_get_state:
 * @self: a record
 *
 * A thread that a window used last stands as that window left it: failed
 * when its last turn did, done otherwise.
 *
 * Returns: how it stands
 */
AiThreadState
ai_thread_record_get_state(AiThreadRecord *self)
{
	const gchar  *word;
	const gchar  *status;
	AiThreadState state = AI_THREAD_STATE_FAILED;
	guint         i;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), AI_THREAD_STATE_FAILED);
	word = ai_json_get_string(own(self), "state", NULL);
	status = ai_thread_get_field(self->thread, "status");

	for (i = 0; word != NULL && state_values[i].value_nick != NULL; i++)
	{
		if (g_str_equal(state_values[i].value_nick, word))
			state = (AiThreadState)state_values[i].value;
	}

	/* The two are written together here, so a difference is somebody
	 * else's later word. */
	if (word == NULL || (status != NULL && !g_str_equal(status, status_word(state))))
		return g_strcmp0(status, "ERROR") == 0 ? AI_THREAD_STATE_FAILED : AI_THREAD_STATE_DONE;

	return state;
}

/**
 * ai_thread_record_set_state:
 * @self: a record
 * @state: the new state
 * @detail: (nullable): why, for a failure or a stop
 * @now_us: real time in microseconds
 *
 * Leaving %AI_THREAD_STATE_WAITING forgets what was asked. To enter it use
 * ai_thread_record_set_request(), which says what is asked.
 */
void
ai_thread_record_set_state(AiThreadRecord *self, AiThreadState state, const gchar *detail, gint64 now_us)
{
	guint i;

	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	json_object_set_string_member(need_own(self), "state", ai_thread_state_to_string(state));
	ai_thread_set_field(self->thread, "status", status_word(state));
	ai_thread_record_activity(self->thread, now_us);
	set_text(self, TEXT_DETAIL, detail);

	if (state != AI_THREAD_STATE_QUEUED)
		set_number(self, INT_RESUME_US, 0);

	if (state != AI_THREAD_STATE_WAITING)
	{
		for (i = TEXT_WAITING_KIND; i <= TEXT_WAITING_INPUT; i++)
			set_text(self, i, NULL);

		json_object_remove_member(need_own(self), "request");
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
 * Waits for a person after a turn that could not ask: a CLI that was
 * refused something, or ended with a question. See
 * ai_thread_record_set_request() for one that asks.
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
	json_object_remove_member(need_own(self), "request");
	set_number(self, INT_ASKED_US, now_us);

	{
		g_autofree gchar *id = g_uuid_string_random();

		set_text(self, TEXT_QUESTION_ID, id);
	}

	set_text(self, TEXT_WAITING_KIND, kind);
	set_text(self, TEXT_WAITING_TEXT, text);
	set_text(self, TEXT_WAITING_TOOL, tool);
	set_text(self, TEXT_WAITING_INPUT, input_json);
}

/* @request as ai_thread_request_to_json() writes one. */
void
ai_thread_record_set_request_json(AiThreadRecord *self, JsonNode *request, gint64 now_us)
{
	JsonObject       *object = json_node_get_object(request);
	g_autofree gchar *text = ai_thread_request_dup_line(object);

	ai_thread_record_set_waiting(self, ai_json_get_string(object, "kind", "approval"), text,
	                             ai_json_get_string(object, "tool", NULL), NULL, now_us);
	json_object_set_member(need_own(self), "request", ai_store_json_dup(request));
	set_text(self, TEXT_QUESTION_ID, ai_json_get_string(object, "id", NULL));
}

/**
 * ai_thread_record_set_request:
 * @self: a record
 * @interaction: what the agent asks
 * @now_us: real time in microseconds
 *
 * Waits for a person to answer @interaction. All of it that a person is to
 * be shown is kept, so that it can be answered from another program, or
 * after this one has ended: ai_thread_record_dup_interaction().
 *
 * Since: 0.33.0
 */
void
ai_thread_record_set_request(AiThreadRecord *self, AiInteraction *interaction, gint64 now_us)
{
	g_autoptr(JsonNode) node = NULL;

	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	g_return_if_fail(AI_IS_INTERACTION(interaction));
	node = ai_thread_request_to_json(interaction);
	ai_thread_record_set_request_json(self, node, now_us);
}

/* What it waits for, or NULL. */
JsonObject *
ai_thread_record_get_request(AiThreadRecord *self)
{
	return ai_json_get_object(own(self), "request");
}

/**
 * ai_thread_record_dup_interaction:
 * @self: a record
 *
 * What a waiting thread asks, as the object every frontend can already
 * show. It is a copy: answer it with its own functions, which check the
 * answer, and hand it to ai_thread_answer() from its `resolved` signal.
 *
 * Returns: (transfer full) (nullable): the request, or %NULL when the
 *   thread asks nothing
 *
 * Since: 0.33.0
 */
AiInteraction *
ai_thread_record_dup_interaction(AiThreadRecord *self)
{
	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);

	if (ai_thread_record_get_state(self) != AI_THREAD_STATE_WAITING)
		return NULL;

	if (ai_thread_record_get_request(self) != NULL)
		return ai_thread_request_from_json(ai_thread_record_get_request(self));

	return ai_thread_request_from_words(text_of(self, TEXT_QUESTION_ID), text_of(self, TEXT_WAITING_KIND), text_of(self, TEXT_WAITING_TEXT),
	                                    text_of(self, TEXT_WAITING_TOOL), text_of(self, TEXT_DIRECTORY));
}

/**
 * ai_thread_record_add_message:
 * @self: a record
 * @role: `user` or `assistant`
 * @text: what was said
 * @now_us: real time in microseconds
 *
 * Adds to what a model is sent and to what a person sees, both.
 */
void
ai_thread_record_add_message(AiThreadRecord *self, const gchar *role, const gchar *text, gint64 now_us)
{
	g_autoptr(AiMessage) message = NULL;
	g_autofree gchar    *valid = NULL;
	gboolean             user;

	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	g_return_if_fail(role != NULL);

	user = g_str_equal(role, "user");
	valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	message = user ? ai_message_new_user(valid) : ai_message_new_assistant(valid);
	ai_thread_append_message(self->thread, message, now_us);
	ai_thread_append_text_block(self->thread, user ? AI_VIEW_BLOCK_TURN : AI_VIEW_BLOCK_TEXT, valid, now_us);
}

/* The @index-th block somebody said something in. */
static gboolean
spoken(AiThreadRecord *self, guint index, AiViewBlockKind *kind, const gchar **text, gint64 *at_us)
{
	guint i;

	for (i = 0; ai_thread_get_block(self->thread, i, kind, text, at_us); i++)
	{
		if ((*kind == AI_VIEW_BLOCK_TURN || *kind == AI_VIEW_BLOCK_TEXT) && index-- == 0)
			return TRUE;
	}

	return FALSE;
}

/**
 * ai_thread_record_get_n_messages:
 * @self: a record
 *
 * Returns: how many things were said; 0 for a record from a list, which
 *   has no conversation
 */
guint
ai_thread_record_get_n_messages(AiThreadRecord *self)
{
	AiViewBlockKind kind;
	const gchar    *text;
	gint64          at_us;
	guint           n = 0;
	guint           i;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), 0);

	for (i = 0; ai_thread_get_block(self->thread, i, &kind, &text, &at_us); i++)
		n += kind == AI_VIEW_BLOCK_TURN || kind == AI_VIEW_BLOCK_TEXT;

	return n;
}

/**
 * ai_thread_record_get_message:
 * @self: a record
 * @index: zero-based, oldest first
 * @role: (out) (optional) (transfer none): `user` or `assistant`
 * @text: (out) (optional) (transfer none): what was said
 * @at_us: (out) (optional): when, or 0
 *
 * What was said, without tool calls; those are in
 * ai_thread_record_get_thread().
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
	AiViewBlockKind kind;
	const gchar    *said;
	gint64          when;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), FALSE);

	if (!spoken(self, index, &kind, &said, &when))
		return FALSE;

	if (role != NULL)
		*role = kind == AI_VIEW_BLOCK_TURN ? "user" : "assistant";
	if (text != NULL)
		*text = said;
	if (at_us != NULL)
		*at_us = when;

	return TRUE;
}

/**
 * ai_thread_record_get_reply:
 * @self: a record
 *
 * Returns: (transfer none) (nullable): the answer to the last message, or
 *   %NULL when it has none yet; valid until the next call
 */
const gchar *
ai_thread_record_get_reply(AiThreadRecord *self)
{
	GList *l;
	guint  i;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	g_clear_pointer(&self->reply, g_free);

	/* A message holds the whole answer; blocks are cut at tool calls. */
	for (l = g_list_last(ai_thread_get_messages(self->thread)); l != NULL; l = l->prev)
	{
		g_autofree gchar *text = ai_message_get_text(l->data);

		if (text == NULL || text[0] == '\0')
			continue;

		if (ai_message_get_role(l->data) != AI_ROLE_ASSISTANT)
			return NULL;

		self->reply = g_steal_pointer(&text);
		return self->reply;
	}

	/* ai-gui's old sessions have only what was shown. */
	for (i = ai_thread_get_n_blocks(self->thread); i > 0; i--)
	{
		AiViewBlockKind kind;
		const gchar    *text;

		if (!ai_thread_get_block(self->thread, i - 1, &kind, &text, NULL) || kind == AI_VIEW_BLOCK_TURN)
			break;

		if (kind == AI_VIEW_BLOCK_TEXT)
		{
			self->reply = g_strdup(text);
			break;
		}
	}

	return self->reply;
}

/**
 * ai_thread_record_start_fresh:
 * @self: a record
 *
 * The next message begins with no memory of the earlier ones. They stay
 * in the thread.
 */
void
ai_thread_record_start_fresh(AiThreadRecord *self)
{
	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	json_object_set_int_member(need_own(self), "fresh_from", ai_thread_get_n_messages(self->thread));
	set_number(self, INT_SESSION_COST_MICROS, 0);
	set_text(self, TEXT_SESSION_ID, NULL);
}

/**
 * ai_thread_record_list_history:
 * @self: a record
 *
 * What the next message follows: the thread's messages since it last
 * started fresh.
 *
 * Returns: (transfer full) (element-type AiMessage): the messages, oldest
 *   first
 *
 * Since: 0.33.0
 */
GList *
ai_thread_record_list_history(AiThreadRecord *self)
{
	GList *history = NULL;
	GList *l;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);

	for (l = g_list_nth(ai_thread_get_messages(self->thread),
	                    (guint)CLAMP(ai_json_get_int(own(self), "fresh_from", 0), 0, G_MAXINT32)); l != NULL; l = l->next)
		history = g_list_prepend(history, g_object_ref(l->data));

	return g_list_reverse(history);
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
 *   `max-duration-us`, `max-cost-micros`, `max-wait-us`, `settled`,
 *   `external-input` (only `true`), `allow-network` or `resume-at-reset`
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
	AiPermissionMode mode;
	gint64           number = 0;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), FALSE);
	g_return_val_if_fail(name != NULL, FALSE);

	if (g_str_equal(name, "title") || g_str_equal(name, "model"))
	{
		g_object_set(self, name, value, NULL);
		return TRUE;
	}

	if (g_str_equal(name, "provider"))
	{
		if (g_strcmp0(value, text_of(self, TEXT_PROVIDER)) != 0)
		{
			set_text(self, TEXT_SESSION_ID, NULL);
			set_text(self, TEXT_MODEL, NULL);
			set_number(self, INT_SESSION_COST_MICROS, 0);
		}

		set_text(self, TEXT_PROVIDER, value);
		return TRUE;
	}

	if (g_str_equal(name, "permission") &&
	    (value == NULL || (ai_permission_mode_from_string(value, &mode) && mode != AI_PERMISSION_MODE_DEFAULT)))
	{
		set_text(self, TEXT_PERMISSION, value != NULL ? ai_permission_mode_to_string(mode) : "supervised");
		set_text(self, TEXT_PERMISSION_NOTE, NULL);
		return TRUE;
	}

	if ((g_str_equal(name, "external-input") && g_strcmp0(value, "true") == 0) || g_str_equal(name, "allow-network") ||
	    g_str_equal(name, "resume-at-reset"))
	{
		g_object_set(self, name, g_strcmp0(value, "true") == 0, NULL);
		return TRUE;
	}

	if (g_str_equal(name, "settled"))
	{
		set_settled(self, g_strcmp0(value, "true") == 0);
		return TRUE;
	}

	if ((g_str_equal(name, "max-turns") && whole_number(value, 1, 1000, &number)) ||
	    (g_str_equal(name, "max-duration-us") &&
	     whole_number(value, 60 * G_USEC_PER_SEC, 7 * 86400 * (gint64)G_USEC_PER_SEC, &number)) ||
	    (g_str_equal(name, "max-wait-us") &&
	     whole_number(value, 0, 7 * 86400 * (gint64)G_USEC_PER_SEC, &number)) ||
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
	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	return ai_automation_dup_strv(own(self), "allowed_tools", MAX_ALLOWED);
}

/**
 * ai_thread_record_allow_tool:
 * @self: a record
 * @tool: a tool's name, or a provider's rule for one
 *
 * Remembers `always` for a provider that cannot ask, whose own allow-list
 * is the only way to tell it. What one that asks was allowed is in
 * #AiApprovalStore.
 */
void
ai_thread_record_allow_tool(AiThreadRecord *self, const gchar *tool)
{
	g_auto(GStrv) allowed = NULL;
	JsonArray    *array;
	guint         i;

	g_return_if_fail(AI_IS_THREAD_RECORD(self));
	g_return_if_fail(tool != NULL);
	allowed = ai_thread_record_dup_allowed_tools(self);

	if (g_strv_contains((const gchar *const *)allowed, tool) || g_strv_length(allowed) >= MAX_ALLOWED)
		return;

	array = json_array_new();

	for (i = 0; allowed[i] != NULL; i++)
		json_array_add_string_element(array, allowed[i]);

	json_array_add_string_element(array, tool);
	json_object_set_array_member(need_own(self), "allowed_tools", array);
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

	if (ai_thread_record_get_state(self) == AI_THREAD_STATE_WAITING)
	{
		why = ai_automation_clean_line(text_of(self, TEXT_WAITING_TEXT), 100);
		return g_strdup_printf("needs you: %s", why);
	}

	if (text_of(self, TEXT_DETAIL) == NULL)
		return g_strdup(ai_thread_state_to_string(ai_thread_record_get_state(self)));

	why = ai_automation_clean_line(text_of(self, TEXT_DETAIL), 100);
	return g_strdup_printf("%s: %s", ai_thread_state_to_string(ai_thread_record_get_state(self)), why);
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
	g_autofree gchar *age = ai_loop_format_duration(MAX(now_us - ai_thread_get_updated(self->thread), 0));
	g_autofree gchar *title = ai_automation_clean_line(text_of(self, TEXT_TITLE) != NULL ? text_of(self, TEXT_TITLE)
	                                                   : text_of(self, TEXT_DIRECTORY), 120);

	return g_strdup_printf("%.8s  %s  %s ago  %s%s", ai_thread_record_get_id(self), status, age, title,
	                       is_settled(self) ? "  (settled)" : "");
}

/* "  Label       value" when there is a value. */
static void
add_line(GString *out, const gchar *label, const gchar *value, const gchar *more)
{
	if (value != NULL)
		g_string_append_printf(out, "  %-11s %s%s\n", label, value, more != NULL ? more : "");
}

/**
 * ai_thread_record_dup_details:
 * @self: a record
 *
 * Everything but the conversation. A waiting thread's request is there in
 * full, with the commands that answer it.
 *
 * Returns: (transfer full): the text, over several lines
 */
gchar *
ai_thread_record_dup_details(AiThreadRecord *self)
{
	GString          *out = g_string_new(NULL);
	AiThreadState     state;
	g_autofree gchar *created = NULL;
	g_autofree gchar *bound = NULL;
	g_autofree gchar *worked = NULL;
	g_autofree gchar *model = NULL;
	g_autofree gchar *note = NULL;
	g_autofree gchar *schedule = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), NULL);
	state = ai_thread_record_get_state(self);
	created = ai_automation_format_time(ai_thread_get_created(self->thread), NULL);
	bound = ai_loop_format_duration(number_of(self, INT_MAX_DURATION_US));
	worked = ai_loop_format_duration(number_of(self, INT_WORKED_US));
	g_string_append_printf(out, "Thread %s%s\n  Status      %s%s%s\n", ai_thread_record_get_id(self),
	                       is_settled(self) ? " (settled)" : "", ai_thread_state_to_string(state),
	                       text_of(self, TEXT_DETAIL) != NULL ? ": " : "",
	                       text_of(self, TEXT_DETAIL) != NULL ? text_of(self, TEXT_DETAIL) : "");

	if (state == AI_THREAD_STATE_WAITING)
	{
		g_autoptr(AiInteraction) asked = ai_thread_record_dup_interaction(self);
		g_autofree gchar        *request = ai_thread_request_dup_text(asked, ai_thread_record_get_id(self));

		g_string_append_printf(out, "\n%s\n", request);
	}

	if (text_of(self, TEXT_MODEL) != NULL)
		model = g_strdup_printf(" / %s", text_of(self, TEXT_MODEL));

	if (text_of(self, TEXT_PERMISSION_NOTE) != NULL)
		note = g_strdup_printf(" (%s)", text_of(self, TEXT_PERMISSION_NOTE));

	if (text_of(self, TEXT_SCHEDULE_ID) != NULL)
		schedule = g_strdup_printf(" by schedule %s", text_of(self, TEXT_SCHEDULE_ID));

	add_line(out, "Title", text_of(self, TEXT_TITLE), NULL);
	add_line(out, "Directory", text_of(self, TEXT_DIRECTORY), NULL);
	add_line(out, text_of(self, TEXT_WORKTREE) != NULL ? "Worktree" : "Branch", text_of(self, TEXT_BRANCH), NULL);
	if (text_of(self, TEXT_WORKTREE_NOTE) != NULL)
	{
		g_auto(GStrv) lines = g_strsplit(text_of(self, TEXT_WORKTREE_NOTE), "\n", -1);
		guint         i;

		for (i = 0; lines[i] != NULL; i++)
			add_line(out, i == 0 ? "Not ready" : "", lines[i], NULL);
	}
	add_line(out, "Provider", text_of(self, TEXT_PROVIDER) != NULL ? text_of(self, TEXT_PROVIDER) : "(saved default)",
	         model);
	add_line(out, "Permission", text_of(self, TEXT_PERMISSION), note);

	if (ai_json_get_boolean(own(self), "external_input", FALSE))
		add_line(out, "Outside", ai_json_get_boolean(own(self), "allow_network", FALSE)
		         ? "it has read text from outside; its schedule allows the network"
		         : "it has read text from outside, so it asks before commands, the network and other directories", NULL);
	g_string_append_printf(out, "  Bounds      %" G_GINT64_FORMAT " turns, %s", number_of(self, INT_MAX_TURNS), bound);

	if (number_of(self, INT_MAX_COST_MICROS) > 0)
		g_string_append_printf(out, ", $%.2f", (gdouble)number_of(self, INT_MAX_COST_MICROS) / 1e6);

	if (ai_json_get_boolean(own(self), "resume_at_reset", FALSE))
		g_string_append(out, "; goes on once after a usage limit");

	g_string_append_printf(out, "\n  Used        %" G_GINT64_FORMAT " turn%s, %s", number_of(self, INT_STEPS),
	                       number_of(self, INT_STEPS) == 1 ? "" : "s", worked);

	if (number_of(self, INT_COST_MICROS) > 0)
		g_string_append_printf(out, ", $%.4f", (gdouble)number_of(self, INT_COST_MICROS) / 1e6);

	g_string_append_c(out, '\n');
	add_line(out, "Started", created, schedule);
	return g_string_free(out, FALSE);
}

static void
serialize(AiThreadRecord *self, JsonBuilder *builder, gboolean messages)
{
	g_auto(GStrv) allowed = ai_thread_record_dup_allowed_tools(self);
	const gchar  *role;
	const gchar  *text;
	gint64        at_us;
	guint         i;

	json_builder_begin_object(builder);
	ai_automation_add_int(builder, "version", 1);
	ai_automation_add_string(builder, "id", ai_thread_record_get_id(self));
	ai_automation_add_string(builder, "state", ai_thread_state_to_string(ai_thread_record_get_state(self)));
	ai_automation_add_boolean(builder, "settled", is_settled(self));
	ai_automation_add_boolean(builder, "external_input", ai_json_get_boolean(own(self), "external_input", FALSE));
	ai_automation_add_boolean(builder, "allow_network", ai_json_get_boolean(own(self), "allow_network", FALSE));
	ai_automation_add_boolean(builder, "resume_at_reset", ai_json_get_boolean(own(self), "resume_at_reset", FALSE));
	ai_automation_add_boolean(builder, "unread", ai_thread_get_unread(self->thread));
	ai_automation_add_int(builder, "created_us", ai_thread_get_created(self->thread));
	ai_automation_add_int(builder, "updated_us", ai_thread_get_updated(self->thread));

	for (i = 0; i < N_TEXT; i++)
		ai_automation_add_string(builder, TEXTS[i].member, text_of(self, i));

	for (i = 0; i < N_INT; i++)
		ai_automation_add_int(builder, INTS[i].member, number_of(self, i));

	ai_automation_add_strv(builder, "allowed_tools", (const gchar *const *)allowed);

	if (ai_thread_record_get_state(self) == AI_THREAD_STATE_WAITING && ai_thread_record_get_request(self) != NULL)
	{
		json_builder_set_member_name(builder, "request");
		json_builder_add_value(builder, ai_store_json_dup(json_object_get_member(own(self), "request")));
	}

	if (messages)
	{
		json_builder_set_member_name(builder, "messages");
		json_builder_begin_array(builder);

		for (i = 0; ai_thread_record_get_message(self, i, &role, &text, &at_us); i++)
		{
			json_builder_begin_object(builder);
			ai_automation_add_string(builder, "role", role);
			ai_automation_add_string(builder, "text", text);
			ai_automation_add_int(builder, "at_us", at_us);
			json_builder_end_object(builder);
		}

		json_builder_end_array(builder);
	}

	json_builder_end_object(builder);
}

/**
 * ai_thread_record_dup_json:
 * @self: a record
 * @messages: whether to include what was said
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

/* ----------------------------------------------------------------
 * The store. Nothing above this line touches a file.
 * ---------------------------------------------------------------- */

/**
 * ai_thread_record_default_store:
 *
 * Returns: (transfer full): ai_thread_store_default_directory(), the one
 *   every frontend uses
 */
gchar *
ai_thread_record_default_store(void)
{
	return ai_thread_store_default_directory();
}

/**
 * ai_thread_record_load:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @error: (nullable): return location for a #GError
 *
 * Reads files; call it from a worker in a program with a main loop.
 *
 * Returns: (transfer full) (nullable): the record, with its conversation
 */
AiThreadRecord *
ai_thread_record_load(const gchar *store, const gchar *id, GError **error)
{
	g_autoptr(AiThreadStore) threads = NULL;
	AiThread                *thread;

	if (!ai_automation_id_is_valid(id))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A thread id must be a plain identifier.");
		return NULL;
	}

	threads = ai_thread_store_new(store);
	thread = ai_thread_store_load(threads, id, NULL, error);
	return thread != NULL ? record_for(thread) : NULL;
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
	g_autolist(AiThreadRecord) records = ai_thread_record_list(store, NULL);
	g_autoptr(GList)           ids = NULL;
	g_autofree gchar          *id = NULL;
	GList                     *l;

	for (l = records; l != NULL; l = l->next)
		ids = g_list_prepend(ids, (gpointer)ai_thread_record_get_id(l->data));

	id = ai_automation_resolve_id(ids, text, "thread", error);
	return id != NULL ? ai_thread_record_load(store, id, error) : NULL;
}

static gint
compare_newest(gconstpointer a, gconstpointer b)
{
	gint64 first = ai_thread_get_updated(((const AiThreadRecord *)a)->thread);
	gint64 second = ai_thread_get_updated(((const AiThreadRecord *)b)->thread);

	if (first != second)
		return first > second ? -1 : 1;

	return g_strcmp0(ai_thread_get_id(((const AiThreadRecord *)a)->thread),
	                 ai_thread_get_id(((const AiThreadRecord *)b)->thread));
}

/**
 * ai_thread_record_list:
 * @store: (nullable): the store, or %NULL for the default
 * @error: (nullable): return location for a #GError
 *
 * Every thread, whichever program it is from, the most recently changed
 * first, without their conversations.
 *
 * Returns: (transfer full) (element-type AiThreadRecord) (nullable): the
 *   records
 */
GList *
ai_thread_record_list(const gchar *store, GError **error)
{
	g_autoptr(AiThreadStore) threads = ai_thread_store_new(store);
	GList                   *list = ai_thread_store_list(threads, NULL, error);
	GList                   *records = NULL;
	GList                   *l;

	for (l = list; l != NULL; l = l->next)
	{
		/* Its directory would have a name the store uses for a file. */
		if (ai_automation_id_is_valid(ai_thread_get_id(l->data)))
			records = g_list_prepend(records, record_for(g_object_ref(l->data)));
	}

	g_list_free_full(list, g_object_unref);
	return g_list_sort(records, compare_newest);
}

/**
 * ai_thread_record_save:
 * @self: a record
 * @store: (nullable): the store, or %NULL for the default
 * @error: (nullable): return location for a #GError
 *
 * Writes what changed, merged with what another program wrote meanwhile.
 * Only the holder of the thread's claim may call this for a thread that
 * exists; see ai_thread_claim().
 *
 * Returns: %TRUE on success
 */
gboolean
ai_thread_record_save(AiThreadRecord *self, const gchar *store, GError **error)
{
	g_autoptr(AiThreadStore) threads = NULL;

	g_return_val_if_fail(AI_IS_THREAD_RECORD(self), FALSE);
	threads = ai_thread_store_new(store);
	return ai_thread_store_save(threads, self->thread, NULL, error);
}

/**
 * ai_thread_record_delete:
 * @store: (nullable): the store, or %NULL for the default
 * @id: a whole id
 * @error: (nullable): return location for a #GError
 *
 * Moves the thread to the store's trash, where ai_thread_store_restore()
 * finds it, and deletes its inbox, lock and log. The provider's own
 * session and any worktree are left.
 *
 * Returns: %TRUE on success
 */
gboolean
ai_thread_record_delete(const gchar *store, const gchar *id, GError **error)
{
	static const gchar *const PLACES[] = { "inbox", "" };
	g_autoptr(AiThreadStore)  threads = NULL;
	g_autofree gchar         *root = NULL;
	guint                     i;

	if (!ai_automation_id_is_valid(id))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "A thread id must be a plain identifier.");
		return FALSE;
	}

	/* The record first: without it the rest is not a thread. */
	threads = ai_thread_store_new(store);

	if (!ai_thread_store_remove(threads, id, NULL, error))
		return FALSE;

	root = g_build_filename(ai_thread_store_get_directory(threads), id, NULL);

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
