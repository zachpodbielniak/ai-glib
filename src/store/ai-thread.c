/*
 * ai-thread.c - One conversation, as every frontend keeps it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The record is a JSON object that is edited in place, not a struct that is
 * filled from one: a member this version does not know stays where it is and
 * is written back.  Beside it is a copy of what the disk last held, which is
 * what makes a save a three-way merge when a second frontend has written in
 * between (ai_store_json_merge()).
 *
 * The conversation is a list of lines, one message or one block each, that
 * is only ever added to.  Adding is an append, so two processes adding to
 * one thread both keep what they wrote.  Taking back (a rewind, a
 * compaction) rewrites the file and is the one thing that can conflict.
 */

#include "config.h"

#include <string.h>

#include "store/ai-thread-private.h"
#include "store/ai-store-private.h"
#include "core/ai-cli-client.h"
#include "core/ai-client.h"
#include "core/ai-enums.h"
#include "core/ai-json-util.h"
#include "model/ai-tool-result.h"
#include "model/ai-tool-use.h"
#include "view/ai-view-blocks.h"
#include "view/ai-view-tool-block.h"

#define THREAD_TITLE_CHARS   (80)
#define THREAD_PREVIEW_CHARS (160)

/* A tool's output in a stored block is for reading again, not for the model:
 * the message beside it holds the whole of it. */
#define THREAD_MAX_RESULT    (64 * 1024)

typedef struct
{
	gchar           *line;       /* GRefString, no newline */
	gint64           time_us;
	AiMessage       *message;    /* a message, or NULL for a block */
	AiViewBlockKind  kind;
	gchar           *text;
	JsonNode        *detail;     /* the block's own object */
	gboolean         opaque;     /* a line of a later version's: kept as is */
} Entry;

struct _AiThread
{
	GObject parent_instance;

	gchar       *id;
	JsonNode    *data;
	JsonNode    *base;           /* as last read or written; NULL if never */
	GPtrArray   *entries;
	GPtrArray   *blocks;         /* borrowed from @entries */
	GList       *messages;       /* borrowed from @entries */
	guint        n_messages;
	guint        n_saved;        /* leading @entries that are on disk */
	gboolean     rewrite;
	gboolean     complete;
	gchar       *generation;
	goffset      size;
	guint        damaged;
	GHashTable  *files;
	AiThreadJob *job;
	GQueue       waiting;        /* GTask */
};

/**
 * AiThread:
 *
 * One conversation: messages, what is shown, the draft, links, usage and
 * where it is in its life.
 */
G_DEFINE_FINAL_TYPE(AiThread, ai_thread, G_TYPE_OBJECT)

/*
 * The plain string members.  One row is a property, a name for
 * ai_thread_get_field() and a key in the file, all the same word.
 */
static const struct
{
	const gchar *name;
	const gchar *blurb;
} fields[] = {
	{ "title",             "What the thread is called" },
	{ "project",           "The project it belongs to, as AiWorkSession names one" },
	{ "directory",         "The working directory" },
	{ "branch",            "The git branch it works on" },
	{ "provider",          "The canonical provider name, as the factory takes it" },
	{ "model",             "The model" },
	{ "effort",            "The reasoning effort" },
	{ "permission-mode",   "The permission mode" },
	{ "account",           "The CLI's account directory, when not the default" },
	{ "native-session-id", "The wrapped CLI's own session id" },
	{ "status",            "The last AiWorkSession status" },
	{ "parent",            "The thread this one was forked from" },
	{ "preview",           "The first line of the last prompt" }
};

enum
{
	PROP_0,
	PROP_FIRST_FIELD,
	PROP_ID = PROP_FIRST_FIELD + (gint)G_N_ELEMENTS(fields),
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
entry_free(gpointer data)
{
	Entry *entry = data;

	g_clear_pointer(&entry->line, g_ref_string_release);
	g_clear_object(&entry->message);
	g_clear_pointer(&entry->detail, json_node_unref);
	g_free(entry->text);
	g_free(entry);
}

static JsonObject *
data_of(AiThread *self)
{
	return json_node_get_object(self->data);
}

static JsonNode *
object_node(JsonObject *object)
{
	JsonNode *node = json_node_new(JSON_NODE_OBJECT);

	json_node_take_object(node, object);
	return node;
}

/* The named array of the record, made when it is not there. */
static JsonArray *
need_array(AiThread *self, const gchar *member)
{
	JsonArray *array = ai_json_get_array(data_of(self), member);

	if (array == NULL)
	{
		array = json_array_new();
		json_object_set_array_member(data_of(self), member, array);
	}

	return array;
}

static JsonObject *
nth_object(AiThread *self, const gchar *member, guint index_)
{
	return ai_json_array_get_object(ai_json_get_array(data_of(self), member),
	                                index_);
}

static guint
count(AiThread *self, const gchar *member)
{
	JsonArray *array = ai_json_get_array(data_of(self), member);

	return array != NULL ? json_array_get_length(array) : 0;
}

/* ================================================================
 * Fields
 * ================================================================ */

static gint
field_index(const gchar *name)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(fields); i++)
		if (g_strcmp0(fields[i].name, name) == 0)
			return (gint)i;

	return -1;
}

/**
 * ai_thread_get_field:
 * @self: a thread
 * @field: one of the string properties, by name
 *
 * Returns: (transfer none) (nullable): its value, valid until it is set
 *   again or the thread is saved
 */
const gchar *
ai_thread_get_field(AiThread *self, const gchar *field)
{
	g_return_val_if_fail(AI_IS_THREAD(self), NULL);
	g_return_val_if_fail(field_index(field) >= 0, NULL);

	return ai_json_get_string(data_of(self), field, NULL);
}

/**
 * ai_thread_set_field:
 * @self: a thread
 * @field: one of the string properties, by name
 * @value: (nullable): its value, or %NULL to unset it
 *
 * Sets a string member. `provider` takes the canonical name the factory
 * takes, never ai_provider_get_name(): that is a display name, and a thread
 * that stored one would reopen on the default provider.
 * ai_thread_set_provider() gets it right. Use ai_thread_set_title() for the
 * title; setting it here counts as a person naming the thread.
 *
 * Returns: whether the value changed
 */
gboolean
ai_thread_set_field(AiThread *self, const gchar *field, const gchar *value)
{
	gint index_;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	index_ = field_index(field);
	g_return_val_if_fail(index_ >= 0, FALSE);

	if (value != NULL && (value[0] == '\0' || !g_utf8_validate(value, -1, NULL)))
		value = NULL;

	if (g_strcmp0(ai_json_get_string(data_of(self), field, NULL), value) == 0)
		return FALSE;

	ai_store_json_set_string(data_of(self), field, value);

	if (g_str_equal(field, "title"))
		ai_store_json_set_string(data_of(self), "title-source",
		                         value != NULL ? "person" : NULL);

	g_object_notify_by_pspec(G_OBJECT(self),
	                         properties[PROP_FIRST_FIELD + index_]);
	return TRUE;
}

static const gchar *
read_string_property(GObject *object, const gchar *name, gchar **hold)
{
	GParamSpec *spec = g_object_class_find_property(
		G_OBJECT_GET_CLASS(object), name);

	if (spec == NULL || spec->value_type != G_TYPE_STRING
	    || (spec->flags & G_PARAM_READABLE) == 0)
		return NULL;

	g_object_get(object, name, hold, NULL);
	return *hold;
}

/**
 * ai_thread_set_provider:
 * @self: a thread
 * @provider: the provider the conversation is with
 *
 * Records what it takes to open the thread again on the same provider: the
 * canonical name, the model, and for a wrapped CLI its effort, its account
 * directory and its own session id. Call it after a turn as well as at the
 * start, since a CLI names its session only once it has run.
 */
void
ai_thread_set_provider(AiThread *self, AiProvider *provider)
{
	g_autofree gchar *effort = NULL;

	g_return_if_fail(AI_IS_THREAD(self));
	g_return_if_fail(AI_IS_PROVIDER(provider));

	ai_thread_set_field(self, "provider", ai_provider_type_to_string(
		ai_provider_get_provider_type(provider)));

	if (AI_IS_CLI_CLIENT(provider))
	{
		AiCliClient *cli = AI_CLI_CLIENT(provider);

		ai_thread_set_field(self, "model", ai_cli_client_get_model(cli));
		ai_thread_set_field(self, "account", ai_cli_client_get_config_dir(cli));
		ai_thread_set_field(self, "native-session-id",
		                    ai_cli_client_get_session_id(cli));
	}
	else
	{
		if (AI_IS_CLIENT(provider))
			ai_thread_set_field(self, "model",
			                    ai_client_get_model(AI_CLIENT(provider)));

		ai_thread_set_field(self, "account", NULL);
		ai_thread_set_field(self, "native-session-id", NULL);
	}

	ai_thread_set_field(self, "effort",
		read_string_property(G_OBJECT(provider), "effort-level", &effort));
}

/* ================================================================
 * Title
 * ================================================================ */

static const gchar *title_sources[] = { NULL, "prompt", "model", "person" };

/**
 * ai_thread_get_title_source:
 * @self: a thread
 *
 * Returns: who named it
 */
AiThreadTitleSource
ai_thread_get_title_source(AiThread *self)
{
	const gchar *source;
	guint i;

	g_return_val_if_fail(AI_IS_THREAD(self), AI_THREAD_TITLE_NONE);

	if (ai_json_get_string(data_of(self), "title", NULL) == NULL)
		return AI_THREAD_TITLE_NONE;

	source = ai_json_get_string(data_of(self), "title-source", "prompt");

	for (i = 1; i < G_N_ELEMENTS(title_sources); i++)
		if (g_str_equal(source, title_sources[i]))
			return (AiThreadTitleSource)i;

	/* A source a later version added: not ours to replace. */
	return AI_THREAD_TITLE_PERSON;
}

/**
 * ai_thread_set_title:
 * @self: a thread
 * @title: the title
 * @source: who it is from
 *
 * Names the thread, unless it already has a better name: a model's title
 * replaces one cut from the prompt, and only a person replaces a person's.
 *
 * Returns: whether the title was taken
 */
gboolean
ai_thread_set_title(
	AiThread            *self,
	const gchar         *title,
	AiThreadTitleSource  source
){
	AiThreadTitleSource current;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);
	g_return_val_if_fail(source > AI_THREAD_TITLE_NONE
	                     && source <= AI_THREAD_TITLE_PERSON, FALSE);

	current = ai_thread_get_title_source(self);

	if (title == NULL || title[0] == '\0' || source < current
	    || (source == AI_THREAD_TITLE_PROMPT && current == source))
		return FALSE;

	ai_thread_set_field(self, "title", title);
	json_object_set_string_member(data_of(self), "title-source",
	                              title_sources[source]);
	return TRUE;
}

/* ================================================================
 * Time, unread, lifecycle
 * ================================================================ */

/**
 * ai_thread_get_created:
 * @self: a thread
 *
 * Returns: when it was made, in microseconds since the epoch
 */
gint64
ai_thread_get_created(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	return ai_json_get_int(data_of(self), "created", 0);
}

/**
 * ai_thread_get_updated:
 * @self: a thread
 *
 * When something last happened in the conversation. Pinning, renaming or
 * reading it is not that, so the list does not reorder under a click.
 *
 * Returns: the time in microseconds since the epoch
 */
gint64
ai_thread_get_updated(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	return ai_json_get_int(data_of(self), "updated", 0);
}

static const gchar *lifecycle_names[] = {
	"pinned", "active", "snoozed", "settled", "archived"
};

static AiThreadLifecycle
lifecycle_from_name(const gchar *name)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(lifecycle_names); i++)
		if (g_strcmp0(name, lifecycle_names[i]) == 0)
			return (AiThreadLifecycle)i;

	return AI_THREAD_ACTIVE;
}

/**
 * ai_thread_get_lifecycle_details:
 * @self: a thread
 * @out_since_us: (out) (optional): when it was put there
 * @out_until_us: (out) (optional): for a snooze, when it ends; 0 for never
 * @out_who: (out) (optional) (transfer none) (nullable): who did it
 *
 * What was last decided, without asking whether a snooze has ended; that is
 * ai_thread_get_lifecycle().
 *
 * Returns: the lifecycle as recorded
 */
AiThreadLifecycle
ai_thread_get_lifecycle_details(
	AiThread     *self,
	gint64       *out_since_us,
	gint64       *out_until_us,
	const gchar **out_who
){
	JsonObject *record;

	g_return_val_if_fail(AI_IS_THREAD(self), AI_THREAD_ACTIVE);

	record = ai_json_get_object(data_of(self), "lifecycle");

	if (out_since_us != NULL)
		*out_since_us = ai_json_get_int(record, "since", 0);
	if (out_until_us != NULL)
		*out_until_us = ai_json_get_int(record, "until", 0);
	if (out_who != NULL)
		*out_who = ai_json_get_string(record, "by", NULL);

	return lifecycle_from_name(ai_json_get_string(record, "state", NULL));
}

/**
 * ai_thread_get_lifecycle:
 * @self: a thread
 * @now_us: the current time, in microseconds since the epoch
 *
 * Where the thread is now. A snooze whose time has come reads as what it
 * was before, without anything having to run at that moment.
 *
 * Returns: the lifecycle at @now_us
 */
AiThreadLifecycle
ai_thread_get_lifecycle(AiThread *self, gint64 now_us)
{
	AiThreadLifecycle state;
	gint64 until;

	g_return_val_if_fail(AI_IS_THREAD(self), AI_THREAD_ACTIVE);

	state = ai_thread_get_lifecycle_details(self, NULL, &until, NULL);

	if (state == AI_THREAD_SNOOZED && until > 0 && until <= now_us)
	{
		return g_strcmp0(ai_json_get_string(ai_json_get_object(data_of(self),
			"lifecycle"), "wake-to", NULL), "pinned") == 0
			? AI_THREAD_PINNED : AI_THREAD_ACTIVE;
	}

	return state;
}

/**
 * ai_thread_set_lifecycle:
 * @self: a thread
 * @lifecycle: where to put it
 * @until_us: for %AI_THREAD_SNOOZED, when to wake, or 0 for only on activity
 * @who: (nullable): who decided, such as `person` or `auto-settle`
 * @now_us: the current time
 *
 * Moves the thread, and remembers where it was so that one
 * ai_thread_undo_lifecycle() takes it back.
 *
 * Returns: whether anything changed
 */
gboolean
ai_thread_set_lifecycle(
	AiThread          *self,
	AiThreadLifecycle  lifecycle,
	gint64             until_us,
	const gchar       *who,
	gint64             now_us
){
	AiThreadLifecycle current;
	JsonObject *record;
	JsonObject *next;
	gint64 until;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);
	g_return_val_if_fail((guint)lifecycle < G_N_ELEMENTS(lifecycle_names), FALSE);

	if (lifecycle != AI_THREAD_SNOOZED)
		until_us = 0;

	current = ai_thread_get_lifecycle(self, now_us);
	ai_thread_get_lifecycle_details(self, NULL, &until, NULL);

	if (current == lifecycle
	    && (lifecycle != AI_THREAD_SNOOZED || until == until_us))
		return FALSE;

	next = json_object_new();
	json_object_set_string_member(next, "state", lifecycle_names[lifecycle]);
	json_object_set_int_member(next, "since", now_us);
	ai_store_json_set_string(next, "by", who);

	if (until_us > 0)
		json_object_set_int_member(next, "until", until_us);

	if (lifecycle == AI_THREAD_SNOOZED && current == AI_THREAD_PINNED)
		json_object_set_string_member(next, "wake-to", "pinned");

	record = ai_json_get_object(data_of(self), "lifecycle");

	if (record != NULL)
	{
		JsonNode *previous = ai_store_json_dup(
			json_object_get_member(data_of(self), "lifecycle"));

		/* One step: what came before that is gone. */
		json_object_remove_member(json_node_get_object(previous), "previous");
		json_object_set_member(next, "previous", previous);
	}
	else
	{
		json_object_set_object_member(next, "previous", json_object_new());
	}

	json_object_set_object_member(data_of(self), "lifecycle", next);
	return TRUE;
}

/**
 * ai_thread_can_undo_lifecycle:
 * @self: a thread
 *
 * Returns: whether ai_thread_undo_lifecycle() would do anything
 */
gboolean
ai_thread_can_undo_lifecycle(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	return ai_json_get_object(ai_json_get_object(data_of(self), "lifecycle"),
	                          "previous") != NULL;
}

/**
 * ai_thread_undo_lifecycle:
 * @self: a thread
 *
 * Takes back the last ai_thread_set_lifecycle(), including when and by whom
 * the thread was put where it was before. There is one step: a second call
 * does nothing.
 *
 * Returns: whether there was something to undo
 */
gboolean
ai_thread_undo_lifecycle(AiThread *self)
{
	JsonObject *previous;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	previous = ai_json_get_object(ai_json_get_object(data_of(self), "lifecycle"),
	                              "previous");

	if (previous == NULL)
		return FALSE;

	if (json_object_get_size(previous) == 0)
		json_object_remove_member(data_of(self), "lifecycle");
	else
		json_object_set_object_member(data_of(self), "lifecycle",
		                              json_object_ref(previous));

	return TRUE;
}

/**
 * ai_thread_record_activity:
 * @self: a thread
 * @now_us: the current time
 *
 * Something happened that a person may want to see: a turn ended, a
 * question was asked, a message arrived. Moves the thread up the list, and
 * wakes one that was snoozed or settled. An archived thread stays archived.
 *
 * Returns: whether it woke the thread
 */
gboolean
ai_thread_record_activity(AiThread *self, gint64 now_us)
{
	AiThreadLifecycle current;
	JsonObject *record;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	if (now_us > ai_thread_get_updated(self))
		json_object_set_int_member(data_of(self), "updated", now_us);

	current = ai_thread_get_lifecycle_details(self, NULL, NULL, NULL);

	if (current != AI_THREAD_SNOOZED && current != AI_THREAD_SETTLED)
		return FALSE;

	record = ai_json_get_object(data_of(self), "lifecycle");
	ai_thread_set_lifecycle(self,
		g_strcmp0(ai_json_get_string(record, "wake-to", NULL), "pinned") == 0
			? AI_THREAD_PINNED : AI_THREAD_ACTIVE, 0, "activity", now_us);
	return TRUE;
}

/**
 * ai_thread_mark_seen:
 * @self: a thread
 * @now_us: the current time
 *
 * Somebody is looking at it.
 */
void
ai_thread_mark_seen(AiThread *self, gint64 now_us)
{
	g_return_if_fail(AI_IS_THREAD(self));

	json_object_set_int_member(data_of(self), "seen",
		MAX(now_us, ai_thread_get_updated(self)));
	json_object_remove_member(data_of(self), "unread");
}

/**
 * ai_thread_mark_unread:
 * @self: a thread
 *
 * Marks it unread until ai_thread_mark_seen(), whatever was seen before.
 */
void
ai_thread_mark_unread(AiThread *self)
{
	g_return_if_fail(AI_IS_THREAD(self));

	json_object_set_boolean_member(data_of(self), "unread", TRUE);
}

/**
 * ai_thread_get_unread:
 * @self: a thread
 *
 * Returns: whether something happened since it was last seen
 */
gboolean
ai_thread_get_unread(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	return ai_json_get_boolean(data_of(self), "unread", FALSE)
		|| ai_thread_get_updated(self)
			> ai_json_get_int(data_of(self), "seen", 0);
}

/**
 * ai_thread_can_settle:
 * @self: a thread
 * @idle_us: how long without activity counts as finished
 * @now_us: the current time
 *
 * Whether a host's own rule may settle it: active, quiet for @idle_us, with
 * nothing running, nothing waiting for a person and nothing queued or half
 * written. Deciding to is the host's.
 *
 * Returns: whether it may be settled automatically
 */
gboolean
ai_thread_can_settle(AiThread *self, gint64 idle_us, gint64 now_us)
{
	const gchar *status;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	status = ai_thread_get_field(self, "status");

	return ai_thread_get_lifecycle(self, now_us) == AI_THREAD_ACTIVE
		&& now_us - ai_thread_get_updated(self) >= idle_us
		&& g_strcmp0(status, "INPUT") != 0
		&& g_strcmp0(status, "WORK") != 0
		&& ai_json_get_object(data_of(self), "queue") == NULL
		&& ai_json_get_object(data_of(self), "draft") == NULL;
}

/**
 * ai_thread_compare:
 * @a: a thread
 * @b: another
 * @now_us: the current time
 *
 * The order of the list: by group in the order of #AiThreadLifecycle, the
 * latest activity first, and the id so that the order is total. Every
 * frontend sorts with this, so they agree.
 *
 * Returns: negative, zero or positive, as strcmp()
 */
gint
ai_thread_compare(AiThread *a, AiThread *b, gint64 now_us)
{
	gint order;
	gint64 left;
	gint64 right;

	g_return_val_if_fail(AI_IS_THREAD(a), 0);
	g_return_val_if_fail(AI_IS_THREAD(b), 0);

	order = (gint)ai_thread_get_lifecycle(a, now_us)
		- (gint)ai_thread_get_lifecycle(b, now_us);

	if (order != 0)
		return order;

	left = ai_thread_get_updated(a);
	right = ai_thread_get_updated(b);

	if (left != right)
		return left > right ? -1 : 1;

	return g_strcmp0(a->id, b->id);
}

/* ================================================================
 * The conversation
 * ================================================================ */

static const gchar *block_names[] = {
	"turn", "text", "thinking", "tool", "status", "todo", "agent"
};

const gchar *
ai_thread_block_kind_name(AiViewBlockKind kind)
{
	return (guint)kind < G_N_ELEMENTS(block_names) ? block_names[kind] : "status";
}

AiViewBlockKind
ai_thread_block_kind_from_name(const gchar *name)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(block_names); i++)
		if (g_strcmp0(name, block_names[i]) == 0)
			return (AiViewBlockKind)i;

	return AI_VIEW_BLOCK_STATUS;
}

static void
forget_messages(AiThread *self)
{
	g_clear_pointer(&self->messages, g_list_free);
}

/* Put a finished entry at the end.  @entry is taken. */
static void
add_entry(AiThread *self, Entry *entry)
{
	g_ptr_array_add(self->entries, entry);

	if (entry->message != NULL)
	{
		self->n_messages++;
		forget_messages(self);
	}
	else if (!entry->opaque)
	{
		g_ptr_array_add(self->blocks, entry);
	}
}

/* The outer object of a line; @member is what it carries. */
static gchar *
make_line(const gchar *type, const gchar *member, JsonNode *value, gint64 time_us)
{
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *text = NULL;
	JsonObject *object = json_object_new();

	json_object_set_string_member(object, "type", type);

	if (time_us > 0)
		json_object_set_int_member(object, "time", time_us);

	json_object_set_member(object, member, value);
	node = object_node(object);
	text = ai_store_json_text(node, FALSE);
	return g_ref_string_new(text);
}

/* The first prompt names the thread and the last one is its preview.  A
 * /command is neither: it is not what the conversation is about. */
static void
note_prompt(AiThread *self, const gchar *text)
{
	g_autofree gchar *title = NULL;
	g_autofree gchar *preview = NULL;

	if (text == NULL || text[0] == '/' || text[0] == '\0')
		return;

	title = ai_store_first_line(text, THREAD_TITLE_CHARS);
	preview = ai_store_first_line(text, THREAD_PREVIEW_CHARS);
	ai_thread_set_title(self, title, AI_THREAD_TITLE_PROMPT);

	if (preview != NULL)
		ai_thread_set_field(self, "preview", preview);
}

/**
 * ai_thread_append_message:
 * @self: a thread
 * @message: a message of the portable history; kept by reference, so do not
 *   change it afterwards
 * @time_us: when it was sent, in microseconds since the epoch, or 0 for
 *   unknown
 *
 * Adds to what a model is sent when the thread is continued. Images are
 * written beside the thread when it is saved, not into it.
 */
void
ai_thread_append_message(AiThread *self, AiMessage *message, gint64 time_us)
{
	Entry *entry;
	JsonNode *node;

	g_return_if_fail(AI_IS_THREAD(self));
	g_return_if_fail(AI_IS_MESSAGE(message));

	node = ai_store_message_to_json(message, self->files);
	entry = g_new0(Entry, 1);
	entry->time_us = time_us;
	entry->message = g_object_ref(message);
	entry->line = make_line("message", "message", node, time_us);
	add_entry(self, entry);

	if (time_us > 0)
		ai_thread_record_activity(self, time_us);

	if (ai_message_get_role(message) == AI_ROLE_USER)
	{
		g_autofree gchar *text = NULL;
		GList *first = ai_message_get_content_blocks(message);

		if (first != NULL && !AI_IS_TOOL_RESULT(first->data))
		{
			text = ai_message_get_text(message);
			note_prompt(self, text);
		}
	}
}

/**
 * ai_thread_get_messages:
 * @self: a thread
 *
 * The portable history, for #AiConversation or a provider.
 *
 * Returns: (transfer none) (element-type AiMessage): the messages, oldest
 *   first; valid until the next change
 */
GList *
ai_thread_get_messages(AiThread *self)
{
	guint i;

	g_return_val_if_fail(AI_IS_THREAD(self), NULL);

	if (self->messages == NULL && self->n_messages > 0)
	{
		for (i = self->entries->len; i > 0; i--)
		{
			Entry *entry = g_ptr_array_index(self->entries, i - 1);

			if (entry->message != NULL)
				self->messages = g_list_prepend(self->messages, entry->message);
		}
	}

	return self->messages;
}

/**
 * ai_thread_get_n_messages:
 * @self: a thread
 *
 * Returns: how many messages it holds
 */
guint
ai_thread_get_n_messages(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	return self->n_messages;
}

static void
add_block_node(AiThread *self, AiViewBlockKind kind, JsonObject *object,
               gint64 time_us)
{
	Entry *entry = g_new0(Entry, 1);

	json_object_set_string_member(object, "kind", ai_thread_block_kind_name(kind));
	entry->kind = kind;
	entry->time_us = time_us;
	entry->text = g_strdup(ai_json_get_string(object, "text", ""));
	entry->detail = object_node(object);
	entry->line = make_line("block", "block", json_node_copy(entry->detail),
	                        time_us);
	add_entry(self, entry);

	if (time_us > 0)
		ai_thread_record_activity(self, time_us);

	if (kind == AI_VIEW_BLOCK_TURN)
		note_prompt(self, entry->text);
}

/**
 * ai_thread_append_text_block:
 * @self: a thread
 * @kind: what the block is
 * @text: its own words, never its rendering
 * @time_us: when, in microseconds since the epoch, or 0 for unknown
 *
 * Adds to what is shown. ai_thread_append_block() takes a view block and is
 * what a frontend wants; this is for a script with words of its own.
 */
void
ai_thread_append_text_block(
	AiThread        *self,
	AiViewBlockKind  kind,
	const gchar     *text,
	gint64           time_us
){
	JsonObject *object;
	g_autofree gchar *valid = NULL;

	g_return_if_fail(AI_IS_THREAD(self));
	g_return_if_fail(text != NULL);

	valid = g_utf8_make_valid(text, -1);
	object = json_object_new();
	json_object_set_string_member(object, "text", valid);
	add_block_node(self, kind, object, time_us);
}

/* Each call of a group, so that it comes back as a group and not as the
 * one line it was drawn as. */
static JsonArray *
calls_to_json(AiViewToolBlock *block)
{
	JsonArray *calls = json_array_new();
	guint i;

	for (i = 0; i < ai_view_tool_block_get_n_calls(block); i++)
	{
		AiToolCall *call = ai_view_tool_block_get_call(block, i);
		AiToolUse *use = ai_tool_call_get_tool_use(call);
		const gchar *result = ai_tool_call_get_result(call);
		JsonObject *object = json_object_new();

		ai_store_json_set_string(object, "id", ai_tool_call_get_id(call));
		ai_store_json_set_string(object, "name", ai_tool_call_get_name(call));

		if (use != NULL && ai_tool_use_get_input(use) != NULL)
			json_object_set_member(object, "input",
				ai_store_json_dup(ai_tool_use_get_input(use)));

		if (result != NULL)
		{
			g_autofree gchar *valid = g_utf8_make_valid(result,
				(gssize)strnlen(result, THREAD_MAX_RESULT));

			json_object_set_string_member(object, "result", valid);
			json_object_set_boolean_member(object, "error",
				ai_tool_call_get_is_error(call));
		}

		json_array_add_object_element(calls, object);
	}

	return calls;
}

/**
 * ai_thread_append_block:
 * @self: a thread
 * @block: a finished block of the transcript
 * @time_us: when, in microseconds since the epoch, or 0 for unknown
 *
 * Adds to what is shown when the thread is opened again. Append a block
 * once it is complete; one that is still growing would be stored as it is
 * now.
 *
 * What is stored is the block's own text where it has one. A turn renders
 * as `> what you typed`, so storing the rendering would add one `> ` every
 * time a thread was saved and opened. A group of tool calls is stored call
 * by call; a todo list or a list of agents only has its rendering.
 */
void
ai_thread_append_block(AiThread *self, AiViewBlock *block, gint64 time_us)
{
	JsonObject *object;
	g_autofree gchar *rendered = NULL;
	g_autofree gchar *valid = NULL;
	const gchar *text = NULL;

	g_return_if_fail(AI_IS_THREAD(self));
	g_return_if_fail(AI_IS_VIEW_BLOCK(block));

	object = json_object_new();

	if (AI_IS_VIEW_TURN_BLOCK(block))
		text = ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block));
	else if (AI_IS_VIEW_TEXT_BLOCK(block))
		text = ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block));
	else if (AI_IS_VIEW_THINKING_BLOCK(block))
		text = ai_view_thinking_block_get_text(AI_VIEW_THINKING_BLOCK(block));
	else if (AI_IS_VIEW_STATUS_BLOCK(block))
	{
		static const gchar *kinds[] = { "info", "usage", "error" };
		guint kind = (guint)ai_view_status_block_get_status_kind(
			AI_VIEW_STATUS_BLOCK(block));

		text = ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(block));
		json_object_set_string_member(object, "status",
			kinds[kind < G_N_ELEMENTS(kinds) ? kind : 0]);
	}
	else
	{
		text = rendered = ai_view_block_render_text(block, 0);

		if (AI_IS_VIEW_TOOL_BLOCK(block))
			json_object_set_array_member(object, "calls",
				calls_to_json(AI_VIEW_TOOL_BLOCK(block)));
	}

	valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	json_object_set_string_member(object, "text", valid);
	add_block_node(self, ai_view_block_get_kind(block), object, time_us);
}

/**
 * ai_thread_get_n_blocks:
 * @self: a thread
 *
 * Returns: how many blocks it holds
 */
guint
ai_thread_get_n_blocks(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	return self->blocks->len;
}

/**
 * ai_thread_get_block:
 * @self: a thread
 * @index_: which, from 0
 * @out_kind: (out) (optional): what it is
 * @out_text: (out) (optional) (transfer none): its words
 * @out_time_us: (out) (optional): when, or 0 for unknown
 *
 * Returns: %TRUE if there is a block at @index_
 */
gboolean
ai_thread_get_block(
	AiThread         *self,
	guint             index_,
	AiViewBlockKind  *out_kind,
	const gchar     **out_text,
	gint64           *out_time_us
){
	Entry *entry;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	if (index_ >= self->blocks->len)
		return FALSE;

	entry = g_ptr_array_index(self->blocks, index_);

	if (out_kind != NULL)
		*out_kind = entry->kind;
	if (out_text != NULL)
		*out_text = entry->text;
	if (out_time_us != NULL)
		*out_time_us = entry->time_us;

	return TRUE;
}

static AiViewBlock *
restore_tool_block(JsonArray *calls)
{
	AiViewBlock *block = ai_view_tool_block_new();
	guint i;

	for (i = 0; i < json_array_get_length(calls); i++)
	{
		JsonObject *object = ai_json_array_get_object(calls, i);
		const gchar *id = ai_json_get_string(object, "id", "");
		const gchar *result = ai_json_get_string(object, "result", NULL);
		g_autoptr(AiToolUse) use = ai_tool_use_new(id,
			ai_json_get_string(object, "name", "tool"),
			ai_json_get_node(object, "input"));
		g_autoptr(AiToolResult) finished = ai_tool_result_new(id,
			result != NULL ? result : "",
			ai_json_get_boolean(object, "error", FALSE));

		/* Finished even with no result: whatever was running it is gone. */
		ai_tool_call_finish(ai_view_tool_block_add_call(
			AI_VIEW_TOOL_BLOCK(block), use), finished);
	}

	return block;
}

/**
 * ai_thread_dup_view_block:
 * @self: a thread
 * @index_: which, from 0
 *
 * The block as a view block, complete, ready for an #AiTranscript.
 *
 * Returns: (transfer full) (nullable): a new block, or %NULL past the end
 */
AiViewBlock *
ai_thread_dup_view_block(AiThread *self, guint index_)
{
	Entry *entry;
	AiViewBlock *block;
	JsonObject *detail;
	JsonArray *calls;

	g_return_val_if_fail(AI_IS_THREAD(self), NULL);

	if (index_ >= self->blocks->len)
		return NULL;

	entry = g_ptr_array_index(self->blocks, index_);
	detail = json_node_get_object(entry->detail);
	calls = ai_json_get_array(detail, "calls");

	if (entry->kind == AI_VIEW_BLOCK_TURN)
	{
		block = ai_view_turn_block_new(entry->text);
	}
	else if (entry->kind == AI_VIEW_BLOCK_TEXT)
	{
		block = ai_view_text_block_new();
		ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), entry->text);
	}
	else if (entry->kind == AI_VIEW_BLOCK_THINKING)
	{
		block = ai_view_thinking_block_new();
		ai_view_thinking_block_append(AI_VIEW_THINKING_BLOCK(block), entry->text);
	}
	else if (entry->kind == AI_VIEW_BLOCK_TOOL && calls != NULL)
	{
		block = restore_tool_block(calls);
	}
	else
	{
		const gchar *status = ai_json_get_string(detail, "status", "info");

		block = ai_view_status_block_new(
			g_str_equal(status, "error") ? AI_VIEW_STATUS_ERROR
			: g_str_equal(status, "usage") ? AI_VIEW_STATUS_USAGE
			: AI_VIEW_STATUS_INFO, entry->text);
	}

	ai_view_block_set_complete(block, TRUE);
	return block;
}

/**
 * ai_thread_truncate:
 * @self: a thread with its conversation loaded
 * @n_messages: how many messages to keep from the start
 * @n_blocks: how many blocks to keep from the start
 *
 * Takes the end of the conversation back, for a rewind to a checkpoint or
 * for editing an earlier prompt. The next save rewrites the file; if
 * somebody else added to it in the meantime, that save keeps theirs and
 * this thread becomes a copy of its own (see ai_thread_store_save()).
 */
void
ai_thread_truncate(AiThread *self, guint n_messages, guint n_blocks)
{
	g_autoptr(GPtrArray) kept = NULL;
	guint messages = 0;
	guint blocks = 0;
	guint i;

	g_return_if_fail(AI_IS_THREAD(self));
	g_return_if_fail(self->complete);

	if (n_messages >= self->n_messages && n_blocks >= self->blocks->len)
		return;

	kept = g_ptr_array_new_with_free_func(entry_free);
	g_ptr_array_set_size(self->blocks, 0);

	for (i = 0; i < self->entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(self->entries, i);
		gboolean keep = entry->opaque || (entry->message != NULL
			? messages++ < n_messages : blocks++ < n_blocks);

		if (!keep)
		{
			entry_free(entry);
			continue;
		}

		g_ptr_array_add(kept, entry);

		if (entry->message == NULL && !entry->opaque)
			g_ptr_array_add(self->blocks, entry);
	}

	/* Every element was moved or freed above. */
	g_ptr_array_set_free_func(self->entries, NULL);
	g_ptr_array_unref(self->entries);
	self->entries = g_steal_pointer(&kept);
	self->n_messages = MIN(self->n_messages, n_messages);
	self->rewrite = TRUE;
	forget_messages(self);
}

/**
 * ai_thread_set_messages:
 * @self: a thread with its conversation loaded
 * @messages: (nullable) (element-type AiMessage): the new history
 * @time_us: when it was replaced
 *
 * Replaces the portable history and leaves what is shown alone: what a
 * compaction does. Saving rewrites the file, as for ai_thread_truncate().
 */
void
ai_thread_set_messages(AiThread *self, GList *messages, gint64 time_us)
{
	GList *iter;
	g_autoptr(GList) hold = NULL;

	g_return_if_fail(AI_IS_THREAD(self));
	g_return_if_fail(self->complete);

	/* @messages may well be the list this is about to throw away. */
	hold = g_list_copy_deep(messages, (GCopyFunc)(gpointer)g_object_ref, NULL);
	ai_thread_truncate(self, 0, G_MAXUINT);

	for (iter = hold; iter != NULL; iter = iter->next)
	{
		ai_thread_append_message(self, iter->data, time_us);
		g_object_unref(iter->data);
	}
}

/* ================================================================
 * Queue, draft and stashes
 * ================================================================ */

static void
add_files(AiThread *self, GHashTable *files)
{
	GHashTableIter iter;
	gpointer name;
	gpointer bytes;

	g_hash_table_iter_init(&iter, files);

	while (g_hash_table_iter_next(&iter, &name, &bytes))
		g_hash_table_insert(self->files, g_strdup(name), g_bytes_ref(bytes));
}

/**
 * ai_thread_set_queue:
 * @self: a thread
 * @queue: (nullable): what is waiting to be sent, or %NULL for nothing
 *
 * Records the prompts that have not been sent. Call it when the queue
 * changes and save the thread.
 */
void
ai_thread_set_queue(AiThread *self, AiPromptQueue *queue)
{
	g_autoptr(GHashTable) files = NULL;

	g_return_if_fail(AI_IS_THREAD(self));
	g_return_if_fail(queue == NULL || AI_IS_PROMPT_QUEUE(queue));

	if (queue == NULL || ai_prompt_queue_get_length(queue) == 0)
	{
		json_object_remove_member(data_of(self), "queue");
		return;
	}

	json_object_set_member(data_of(self), "queue",
	                       ai_prompt_queue_to_json(queue, &files));
	add_files(self, files);
}

/**
 * ai_thread_load_queue:
 * @self: a thread with its conversation loaded
 * @queue: where to put what was waiting
 *
 * Adds what was waiting to @queue and pauses it; see
 * ai_prompt_queue_load_json() for why.
 *
 * Returns: how many prompts were added
 */
guint
ai_thread_load_queue(AiThread *self, AiPromptQueue *queue)
{
	JsonNode *node;

	g_return_val_if_fail(AI_IS_THREAD(self), 0);
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(queue), 0);

	node = json_object_get_member(data_of(self), "queue");

	return node != NULL
		? ai_prompt_queue_load_json(queue, node, self->files) : 0;
}

static JsonObject *
words_to_json(AiThread *self, const gchar *text, GList *images, gint64 now_us)
{
	JsonObject *object = json_object_new();
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);

	json_object_set_string_member(object, "text", valid);
	json_object_set_int_member(object, "time", now_us);

	if (images != NULL)
		json_object_set_array_member(object, "images",
			ai_store_images_to_json(images, self->files));

	return object;
}

/**
 * ai_thread_set_draft:
 * @self: a thread
 * @text: (nullable): what is in the composer, or %NULL for nothing
 * @cursor: where the cursor is, in characters
 * @images: (nullable) (element-type AiImageContent): what is attached
 * @now_us: the current time
 *
 * Records what has been typed and not sent.
 */
void
ai_thread_set_draft(
	AiThread    *self,
	const gchar *text,
	gint         cursor,
	GList       *images,
	gint64       now_us
){
	JsonObject *draft;

	g_return_if_fail(AI_IS_THREAD(self));

	if ((text == NULL || text[0] == '\0') && images == NULL)
	{
		json_object_remove_member(data_of(self), "draft");
		return;
	}

	draft = words_to_json(self, text, images, now_us);
	json_object_set_int_member(draft, "cursor", cursor);
	json_object_set_object_member(data_of(self), "draft", draft);
}

/**
 * ai_thread_get_draft:
 * @self: a thread
 * @out_cursor: (out) (optional): where the cursor was, in characters
 * @out_images: (out) (optional) (transfer full) (element-type AiImageContent):
 *   what was attached; empty for a thread from a list
 *
 * Returns: (transfer none) (nullable): the draft's text, or %NULL if there
 *   is none
 */
const gchar *
ai_thread_get_draft(AiThread *self, gint *out_cursor, GList **out_images)
{
	JsonObject *draft;

	g_return_val_if_fail(AI_IS_THREAD(self), NULL);

	draft = ai_json_get_object(data_of(self), "draft");

	if (out_cursor != NULL)
		*out_cursor = (gint)CLAMP(ai_json_get_int(draft, "cursor", 0), 0,
		                          G_MAXINT);
	if (out_images != NULL)
		*out_images = ai_store_images_from_json(
			ai_json_get_array(draft, "images"), self->files);

	return ai_json_get_string(draft, "text", NULL);
}

static gint
find_named(AiThread *self, const gchar *list, const gchar *member,
           const gchar *value)
{
	guint i;

	for (i = 0; i < count(self, list); i++)
		if (g_strcmp0(ai_json_get_string(nth_object(self, list, i), member,
		                                 NULL), value) == 0)
			return (gint)i;

	return -1;
}

/**
 * ai_thread_add_stash:
 * @self: a thread
 * @name: (nullable): what to call it, or %NULL for its first line
 * @text: what was typed
 * @images: (nullable) (element-type AiImageContent): what was attached
 * @now_us: the current time
 *
 * Puts a draft aside under a name. A stash of the same name is replaced
 * when @name was given; a name made here is made different instead.
 *
 * Returns: (transfer full): the name it has
 */
gchar *
ai_thread_add_stash(
	AiThread    *self,
	const gchar *name,
	const gchar *text,
	GList       *images,
	gint64       now_us
){
	JsonObject *stash;
	g_autofree gchar *chosen = NULL;
	guint n;

	g_return_val_if_fail(AI_IS_THREAD(self), NULL);
	g_return_val_if_fail(text != NULL, NULL);

	if (name != NULL && name[0] != '\0')
	{
		chosen = g_utf8_make_valid(name, -1);
		ai_thread_remove_stash(self, chosen);
	}
	else
	{
		g_autofree gchar *line = ai_store_first_line(text, 40);

		chosen = g_strdup(line != NULL ? line : "stash");

		for (n = 2; find_named(self, "stashes", "name", chosen) >= 0; n++)
		{
			g_free(chosen);
			chosen = g_strdup_printf("%s (%u)", line != NULL ? line : "stash",
			                         n);
		}
	}

	stash = words_to_json(self, text, images, now_us);
	json_object_set_string_member(stash, "name", chosen);
	json_array_add_object_element(need_array(self, "stashes"), stash);
	return g_steal_pointer(&chosen);
}

/**
 * ai_thread_get_n_stashes:
 * @self: a thread
 *
 * Returns: how many stashes it has
 */
guint
ai_thread_get_n_stashes(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	return count(self, "stashes");
}

/**
 * ai_thread_get_stash:
 * @self: a thread
 * @index_: which, from 0, oldest first
 * @out_name: (out) (optional) (transfer none): its name
 * @out_text: (out) (optional) (transfer none): its text
 * @out_images: (out) (optional) (transfer full) (element-type AiImageContent):
 *   what was attached; empty for a thread from a list
 * @out_time_us: (out) (optional): when it was put aside
 *
 * Returns: %TRUE if there is a stash at @index_
 */
gboolean
ai_thread_get_stash(
	AiThread     *self,
	guint         index_,
	const gchar **out_name,
	const gchar **out_text,
	GList       **out_images,
	gint64       *out_time_us
){
	JsonObject *stash;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	stash = nth_object(self, "stashes", index_);

	if (stash == NULL)
		return FALSE;

	if (out_name != NULL)
		*out_name = ai_json_get_string(stash, "name", "");
	if (out_text != NULL)
		*out_text = ai_json_get_string(stash, "text", "");
	if (out_images != NULL)
		*out_images = ai_store_images_from_json(
			ai_json_get_array(stash, "images"), self->files);
	if (out_time_us != NULL)
		*out_time_us = ai_json_get_int(stash, "time", 0);

	return TRUE;
}

static gboolean
remove_named(AiThread *self, const gchar *list, const gchar *member,
             const gchar *value)
{
	gint index_ = find_named(self, list, member, value);

	if (index_ < 0)
		return FALSE;

	json_array_remove_element(ai_json_get_array(data_of(self), list),
	                          (guint)index_);

	if (count(self, list) == 0)
		json_object_remove_member(data_of(self), list);

	return TRUE;
}

/**
 * ai_thread_remove_stash:
 * @self: a thread
 * @name: the stash's name
 *
 * Returns: whether there was one
 */
gboolean
ai_thread_remove_stash(AiThread *self, const gchar *name)
{
	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);
	g_return_val_if_fail(name != NULL, FALSE);

	return remove_named(self, "stashes", "name", name);
}

/* ================================================================
 * Links, checkpoints and usage
 * ================================================================ */

/**
 * ai_thread_add_link:
 * @self: a thread
 * @url: a pull request, an issue, or anything else with an address
 * @relationship: (nullable): how it is related, as #AiWorkSession spells it
 * @title: (nullable): its title, when known
 * @state: (nullable): its state, when known
 *
 * Links something to the thread. A link already there is updated, and a
 * member given as %NULL keeps what it had.
 *
 * Returns: whether anything changed
 */
gboolean
ai_thread_add_link(
	AiThread    *self,
	const gchar *url,
	const gchar *relationship,
	const gchar *title,
	const gchar *state
){
	JsonObject *link;
	gint index_;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);
	g_return_val_if_fail(url != NULL && g_utf8_validate(url, -1, NULL), FALSE);

	index_ = find_named(self, "links", "url", url);

	if (index_ < 0)
	{
		link = json_object_new();
		json_object_set_string_member(link, "url", url);
		json_object_set_string_member(link, "relationship",
			relationship != NULL ? relationship : "related");
		ai_store_json_set_string(link, "title", title);
		ai_store_json_set_string(link, "state", state);
		json_array_add_object_element(need_array(self, "links"), link);
		return TRUE;
	}

	link = nth_object(self, "links", (guint)index_);

	if ((relationship == NULL || g_strcmp0(relationship,
	         ai_json_get_string(link, "relationship", NULL)) == 0)
	    && (title == NULL || g_strcmp0(title,
	         ai_json_get_string(link, "title", NULL)) == 0)
	    && (state == NULL || g_strcmp0(state,
	         ai_json_get_string(link, "state", NULL)) == 0))
		return FALSE;

	if (relationship != NULL)
		json_object_set_string_member(link, "relationship", relationship);
	if (title != NULL)
		json_object_set_string_member(link, "title", title);
	if (state != NULL)
		json_object_set_string_member(link, "state", state);

	return TRUE;
}

/**
 * ai_thread_remove_link:
 * @self: a thread
 * @url: the address
 *
 * Returns: whether it was linked
 */
gboolean
ai_thread_remove_link(AiThread *self, const gchar *url)
{
	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);
	g_return_val_if_fail(url != NULL, FALSE);

	return remove_named(self, "links", "url", url);
}

/**
 * ai_thread_get_n_links:
 * @self: a thread
 *
 * Returns: how many things are linked
 */
guint
ai_thread_get_n_links(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	return count(self, "links");
}

/**
 * ai_thread_get_link:
 * @self: a thread
 * @index_: which, from 0
 * @out_url: (out) (optional) (transfer none): the address
 * @out_relationship: (out) (optional) (transfer none): how it is related
 * @out_title: (out) (optional) (transfer none) (nullable): its title
 * @out_state: (out) (optional) (transfer none) (nullable): its state
 *
 * Returns: %TRUE if there is a link at @index_
 */
gboolean
ai_thread_get_link(
	AiThread     *self,
	guint         index_,
	const gchar **out_url,
	const gchar **out_relationship,
	const gchar **out_title,
	const gchar **out_state
){
	JsonObject *link;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	link = nth_object(self, "links", index_);

	if (link == NULL)
		return FALSE;

	if (out_url != NULL)
		*out_url = ai_json_get_string(link, "url", "");
	if (out_relationship != NULL)
		*out_relationship = ai_json_get_string(link, "relationship", "related");
	if (out_title != NULL)
		*out_title = ai_json_get_string(link, "title", NULL);
	if (out_state != NULL)
		*out_state = ai_json_get_string(link, "state", NULL);

	return TRUE;
}

/**
 * ai_thread_add_checkpoint:
 * @self: a thread
 * @checkpoint: the checkpoint's id, in whatever store keeps the files
 * @label: (nullable): what to call it
 * @n_messages: how many messages there were
 * @n_blocks: how many blocks there were
 * @time_us: when it was taken
 *
 * Ties a saved state of the files to a place in the conversation, so that
 * going back can take both back: the counts are what ai_thread_truncate()
 * takes.
 */
void
ai_thread_add_checkpoint(
	AiThread    *self,
	const gchar *checkpoint,
	const gchar *label,
	guint        n_messages,
	guint        n_blocks,
	gint64       time_us
){
	JsonObject *object;

	g_return_if_fail(AI_IS_THREAD(self));
	g_return_if_fail(checkpoint != NULL);

	remove_named(self, "checkpoints", "id", checkpoint);
	object = json_object_new();
	json_object_set_string_member(object, "id", checkpoint);
	ai_store_json_set_string(object, "label", label);
	json_object_set_int_member(object, "messages", n_messages);
	json_object_set_int_member(object, "blocks", n_blocks);
	json_object_set_int_member(object, "time", time_us);
	json_array_add_object_element(need_array(self, "checkpoints"), object);
}

/**
 * ai_thread_get_n_checkpoints:
 * @self: a thread
 *
 * Returns: how many checkpoints it has
 */
guint
ai_thread_get_n_checkpoints(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	return count(self, "checkpoints");
}

/**
 * ai_thread_get_checkpoint:
 * @self: a thread
 * @index_: which, from 0, oldest first
 * @out_checkpoint: (out) (optional) (transfer none): its id
 * @out_label: (out) (optional) (transfer none) (nullable): its label
 * @out_n_messages: (out) (optional): how many messages there were
 * @out_n_blocks: (out) (optional): how many blocks there were
 * @out_time_us: (out) (optional): when it was taken
 *
 * Returns: %TRUE if there is a checkpoint at @index_
 */
gboolean
ai_thread_get_checkpoint(
	AiThread     *self,
	guint         index_,
	const gchar **out_checkpoint,
	const gchar **out_label,
	guint        *out_n_messages,
	guint        *out_n_blocks,
	gint64       *out_time_us
){
	JsonObject *object;

	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	object = nth_object(self, "checkpoints", index_);

	if (object == NULL)
		return FALSE;

	if (out_checkpoint != NULL)
		*out_checkpoint = ai_json_get_string(object, "id", "");
	if (out_label != NULL)
		*out_label = ai_json_get_string(object, "label", NULL);
	if (out_n_messages != NULL)
		*out_n_messages = (guint)CLAMP(ai_json_get_int(object, "messages", 0), 0,
		                               G_MAXUINT);
	if (out_n_blocks != NULL)
		*out_n_blocks = (guint)CLAMP(ai_json_get_int(object, "blocks", 0), 0,
		                             G_MAXUINT);
	if (out_time_us != NULL)
		*out_time_us = ai_json_get_int(object, "time", 0);

	return TRUE;
}

static void
bump(JsonObject *object, const gchar *member, gint64 amount)
{
	if (amount > 0)
		json_object_set_int_member(object, member,
			ai_json_get_int(object, member, 0) + amount);
}

/**
 * ai_thread_add_usage:
 * @self: a thread
 * @usage: (nullable): what one turn used, or %NULL when it was not reported
 * @cost_micros: what it cost in millionths of a dollar, or -1 for unknown
 *
 * Adds one turn to the thread's totals. A turn whose cost is not known is
 * counted as one, so a total can say that it is not the whole of it.
 */
void
ai_thread_add_usage(AiThread *self, AiUsage *usage, gint64 cost_micros)
{
	JsonObject *totals;

	g_return_if_fail(AI_IS_THREAD(self));

	totals = ai_json_get_object(data_of(self), "usage");

	if (totals == NULL)
	{
		totals = json_object_new();
		json_object_set_object_member(data_of(self), "usage", totals);
	}

	bump(totals, "turns", 1);

	if (usage != NULL)
	{
		bump(totals, "input", ai_usage_get_input_tokens(usage));
		bump(totals, "output", ai_usage_get_output_tokens(usage));
		bump(totals, "cache-read", ai_usage_get_cache_read_tokens(usage));
		bump(totals, "cache-write", ai_usage_get_cache_write_tokens(usage));
	}

	if (cost_micros < 0)
		bump(totals, "unpriced", 1);
	else
		bump(totals, "cost-micros", cost_micros);
}

/**
 * ai_thread_get_usage:
 * @self: a thread
 * @out_input: (out) (optional): input tokens
 * @out_output: (out) (optional): output tokens
 * @out_cache_read: (out) (optional): tokens read from a cache
 * @out_cache_write: (out) (optional): tokens written to a cache
 * @out_cost_micros: (out) (optional): the known cost in millionths of a
 *   dollar, or -1 when no turn's cost is known
 * @out_unpriced: (out) (optional): how many turns have no known cost
 *
 * Returns: how many turns were counted
 */
guint
ai_thread_get_usage(
	AiThread *self,
	gint64   *out_input,
	gint64   *out_output,
	gint64   *out_cache_read,
	gint64   *out_cache_write,
	gint64   *out_cost_micros,
	guint    *out_unpriced
){
	JsonObject *totals;
	gint64 turns;
	gint64 unpriced;

	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	totals = ai_json_get_object(data_of(self), "usage");
	turns = ai_json_get_int(totals, "turns", 0);
	unpriced = ai_json_get_int(totals, "unpriced", 0);

	if (out_input != NULL)
		*out_input = ai_json_get_int(totals, "input", 0);
	if (out_output != NULL)
		*out_output = ai_json_get_int(totals, "output", 0);
	if (out_cache_read != NULL)
		*out_cache_read = ai_json_get_int(totals, "cache-read", 0);
	if (out_cache_write != NULL)
		*out_cache_write = ai_json_get_int(totals, "cache-write", 0);
	if (out_cost_micros != NULL)
		*out_cost_micros = unpriced >= turns
			? -1 : ai_json_get_int(totals, "cost-micros", 0);
	if (out_unpriced != NULL)
		*out_unpriced = (guint)CLAMP(unpriced, 0, G_MAXUINT);

	return (guint)CLAMP(turns, 0, G_MAXUINT);
}

/* ================================================================
 * Saving and loading, for the store
 * ================================================================ */

AiThreadJob *
ai_thread_job_ref(AiThreadJob *job)
{
	g_ref_count_inc(&job->refs);
	return job;
}

void
ai_thread_job_unref(AiThreadJob *job)
{
	if (!g_ref_count_dec(&job->refs))
		return;

	g_mutex_clear(&job->lock);
	g_cond_clear(&job->finished);
	g_free(job->id);
	g_clear_pointer(&job->base, json_node_unref);
	g_clear_pointer(&job->data, json_node_unref);
	g_clear_pointer(&job->lines, g_ptr_array_unref);
	g_free(job->generation);
	g_clear_pointer(&job->files, g_hash_table_unref);
	g_clear_pointer(&job->merged, json_node_unref);
	g_free(job->new_id);
	g_clear_error(&job->error);
	g_free(job);
}

AiThreadJob *
ai_thread_begin_save(AiThread *self)
{
	AiThreadJob *job = g_new0(AiThreadJob, 1);
	GHashTableIter iter;
	gpointer name;
	gpointer bytes;
	guint i;

	g_assert(self->job == NULL);

	g_ref_count_init(&job->refs);
	g_mutex_init(&job->lock);
	g_cond_init(&job->finished);
	job->id = g_strdup(self->id);
	job->base = ai_store_json_dup(self->base);
	job->data = ai_store_json_dup(self->data);
	job->rewrite = self->rewrite;
	job->generation = g_strdup(self->generation);
	job->size = self->size;
	job->n_entries = self->entries->len;
	job->lines = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_ref_string_release);

	for (i = self->rewrite ? 0 : self->n_saved; i < self->entries->len; i++)
	{
		Entry *entry = g_ptr_array_index(self->entries, i);

		g_ptr_array_add(job->lines, g_ref_string_acquire(entry->line));
	}

	job->files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                   (GDestroyNotify)g_bytes_unref);
	g_hash_table_iter_init(&iter, self->files);

	while (g_hash_table_iter_next(&iter, &name, &bytes))
		g_hash_table_insert(job->files, g_strdup(name), g_bytes_ref(bytes));

	self->rewrite = FALSE;
	self->job = ai_thread_job_ref(job);
	return job;
}

void
ai_thread_job_wait(AiThreadJob *job)
{
	g_mutex_lock(&job->lock);

	while (!job->done)
		g_cond_wait(&job->finished, &job->lock);

	g_mutex_unlock(&job->lock);
}

void
ai_thread_finish_save(AiThread *self, AiThreadJob *job)
{
	JsonNode *next;

	if (job->applied)
		return;

	job->applied = TRUE;
	g_clear_pointer(&self->job, ai_thread_job_unref);

	/* A disk can fill up between the two files: what was said is then on it,
	 * and must not be added a second time. */
	if (job->merged != NULL || (job->lines_done && job->new_id == NULL))
	{
		g_free(self->generation);
		self->generation = g_strdup(job->generation);
		self->size = job->size;

		if (!self->rewrite)
			self->n_saved = MIN(job->n_entries, self->entries->len);
	}
	else
	{
		self->rewrite = self->rewrite || job->rewrite;
	}

	if (job->merged == NULL)
		return;

	/* What was changed while the worker ran is ours against what it wrote. */
	next = ai_store_json_merge(job->data, self->data, job->merged);
	json_node_unref(self->data);
	self->data = next;
	g_clear_pointer(&self->base, json_node_unref);
	self->base = g_steal_pointer(&job->merged);

	if (job->new_id != NULL)
	{
		g_free(self->id);
		self->id = g_strdup(job->new_id);
		json_object_set_string_member(data_of(self), "id", self->id);
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ID]);
	}
}

AiThreadJob *
ai_thread_get_job(AiThread *self)
{
	return self->job;
}

GQueue *
ai_thread_get_waiting(AiThread *self)
{
	return &self->waiting;
}

JsonObject *
ai_thread_get_data(AiThread *self)
{
	return data_of(self);
}

AiThread *
ai_thread_new_from_record(const gchar *id, JsonNode *data, gboolean complete)
{
	AiThread *self = g_object_new(AI_TYPE_THREAD, NULL);

	g_free(self->id);
	self->id = g_strdup(id);
	json_node_unref(self->data);
	self->data = data;
	self->base = ai_store_json_dup(data);

	/* The name of the file is the id, whatever the file says. */
	json_object_set_string_member(data_of(self), "id", id);
	self->complete = complete;
	return self;
}

void
ai_thread_take_files(AiThread *self, GHashTable *files)
{
	g_hash_table_unref(self->files);
	self->files = files;
}

gboolean
ai_thread_load_line(AiThread *self, const gchar *line, gsize length)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *object;
	const gchar *type;
	Entry *entry;

	if (!json_parser_load_from_data(parser, line, (gssize)length, NULL))
		return FALSE;

	object = ai_json_root_object(parser);
	type = ai_json_get_string(object, "type", "");
	entry = g_new0(Entry, 1);
	entry->time_us = ai_json_get_int(object, "time", 0);
	entry->line = g_ref_string_new_len(line, (gssize)length);

	if (g_str_equal(type, "message"))
	{
		entry->message = ai_store_message_from_json(
			ai_json_get_node(object, "message"), self->files);
	}
	else if (g_str_equal(type, "block")
	         && ai_json_get_object(object, "block") != NULL)
	{
		JsonObject *block = ai_json_get_object(object, "block");

		entry->kind = ai_thread_block_kind_from_name(
			ai_json_get_string(block, "kind", NULL));
		entry->text = g_strdup(ai_json_get_string(block, "text", ""));
		entry->detail = ai_store_json_dup(ai_json_get_node(object, "block"));
	}
	else if (type[0] != '\0' && !g_str_equal(type, "block"))
	{
		entry->opaque = TRUE;
	}

	if (entry->message == NULL && entry->detail == NULL && !entry->opaque)
	{
		entry_free(entry);
		return FALSE;
	}

	add_entry(self, entry);
	return TRUE;
}

void
ai_thread_set_loaded(AiThread *self, const gchar *generation, goffset size,
                     guint damaged)
{
	g_free(self->generation);
	self->generation = g_strdup(generation);
	self->size = size;
	self->damaged = damaged;
	self->n_saved = self->entries->len;
}

/* ================================================================
 * Making one
 * ================================================================ */

/**
 * ai_thread_new:
 * @id: (nullable): its id, or %NULL for a new one
 *
 * A thread with nothing in it, and nothing on disk until it is saved. An id
 * may hold letters, digits, `.`, `_` and `-`; anything else is replaced by
 * a new id.
 *
 * Returns: (transfer full): a new thread
 */
AiThread *
ai_thread_new(const gchar *id)
{
	AiThread *self = g_object_new(AI_TYPE_THREAD, NULL);
	gint64 now = g_get_real_time();

	if (ai_store_id_is_valid(id))
	{
		g_free(self->id);
		self->id = g_strdup(id);
	}

	json_object_set_int_member(data_of(self), "version",
	                           AI_THREAD_FORMAT_VERSION);
	json_object_set_string_member(data_of(self), "id", self->id);
	json_object_set_int_member(data_of(self), "created", now);
	json_object_set_int_member(data_of(self), "updated", now);
	json_object_set_int_member(data_of(self), "seen", now);
	return self;
}

/**
 * ai_thread_fork:
 * @self: a thread with its conversation loaded
 * @n_messages: how many messages to take, or %G_MAXUINT for all
 * @n_blocks: how many blocks to take, or %G_MAXUINT for all
 *
 * A new thread that starts where this one was. It has the same project,
 * provider and title, its `parent` is this one, and it has no native
 * session: that belongs to the original, and both writing to it would mix
 * them.
 *
 * Returns: (transfer full): the new thread, not saved
 */
AiThread *
ai_thread_fork(AiThread *self, guint n_messages, guint n_blocks)
{
	static const gchar *copied[] = {
		"project", "directory", "branch", "provider", "model", "effort",
		"permission-mode", "account", "preview"
	};
	AiThread *fork;
	guint messages = 0;
	guint blocks = 0;
	guint i;
	AiThreadTitleSource source;

	g_return_val_if_fail(AI_IS_THREAD(self), NULL);

	fork = ai_thread_new(NULL);

	for (i = 0; i < G_N_ELEMENTS(copied); i++)
		ai_thread_set_field(fork, copied[i], ai_thread_get_field(self, copied[i]));

	source = ai_thread_get_title_source(self);

	if (source != AI_THREAD_TITLE_NONE)
		ai_thread_set_title(fork, ai_thread_get_field(self, "title"), source);

	ai_thread_set_field(fork, "parent", self->id);
	add_files(fork, self->files);

	for (i = 0; i < self->entries->len; i++)
	{
		Entry *from = g_ptr_array_index(self->entries, i);
		Entry *to;

		if (from->opaque || (from->message != NULL
		    ? messages++ >= n_messages : blocks++ >= n_blocks))
			continue;

		to = g_new0(Entry, 1);
		to->line = g_ref_string_acquire(from->line);
		to->time_us = from->time_us;
		to->message = from->message != NULL ? g_object_ref(from->message) : NULL;
		to->kind = from->kind;
		to->text = g_strdup(from->text);
		to->detail = ai_store_json_dup(from->detail);
		add_entry(fork, to);
	}

	return fork;
}

/**
 * ai_thread_new_from_native_session:
 * @session: a session a CLI kept
 * @directory: (nullable): the project it ran in
 * @title: (nullable): its title
 *
 * A thread made from another program's session: what was said as messages
 * and blocks, the tool calls as blocks, and the CLI's own session id, so
 * continuing it with that CLI resumes the original. The messages carry the
 * tool calls as text, which is what lets any other provider continue it
 * too. Nothing of the original is changed.
 *
 * Returns: (transfer full): the new thread, not saved
 */
AiThread *
ai_thread_new_from_native_session(
	AiNativeSession *session,
	const gchar     *directory,
	const gchar     *title
){
	g_autoptr(AiThread) self = NULL;
	g_autoptr(AiViewBlock) group = NULL;
	gint64 group_time = 0;
	gint64 first = 0;
	gint64 last = 0;
	GList *iter;
	guint n;
	guint i;

	g_return_val_if_fail(AI_IS_NATIVE_SESSION(session), NULL);

	self = ai_thread_new(NULL);
	ai_thread_set_field(self, "provider",
	                    ai_native_session_get_provider(session));
	ai_thread_set_field(self, "native-session-id",
	                    ai_native_session_get_session_id(session));
	ai_thread_set_field(self, "directory", directory);
	ai_thread_set_title(self, title, AI_THREAD_TITLE_PROMPT);

	for (iter = ai_native_session_get_messages(session); iter != NULL;
	     iter = iter->next)
		ai_thread_append_message(self, iter->data, 0);

	n = ai_native_session_get_n_items(session);

	for (i = 0; i <= n; i++)
	{
		AiNativeItemKind kind = AI_NATIVE_ITEM_USER;
		const gchar *text = NULL;
		const gchar *name = NULL;
		const gchar *id = NULL;
		gint64 when = 0;
		gboolean is_error = FALSE;
		gboolean more = ai_native_session_get_item(session, i, &kind, &text,
			&name, &id, &when, &is_error);

		if (when > 0)
		{
			first = first == 0 ? when : first;
			last = MAX(last, when);
		}

		/* Consecutive calls and their results are one group, which ends
		 * with the next thing anybody said. */
		if (group != NULL && (!more || kind <= AI_NATIVE_ITEM_ASSISTANT))
		{
			ai_view_block_set_complete(group, TRUE);
			ai_thread_append_block(self, group, group_time);
			g_clear_object(&group);
		}

		if (!more)
			break;

		if (kind <= AI_NATIVE_ITEM_ASSISTANT)
		{
			ai_thread_append_text_block(self, kind == AI_NATIVE_ITEM_USER
				? AI_VIEW_BLOCK_TURN : AI_VIEW_BLOCK_TEXT, text, when);
			continue;
		}

		if (group == NULL)
		{
			group = ai_view_tool_block_new();
			group_time = when;
		}

		if (kind == AI_NATIVE_ITEM_TOOL_CALL)
		{
			g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string(
				id != NULL ? id : "", name != NULL ? name : "tool", text);

			if (use != NULL)
				ai_view_tool_block_add_call(AI_VIEW_TOOL_BLOCK(group), use);
		}
		else if (id != NULL)
		{
			AiToolCall *call = ai_view_tool_block_find_call(
				AI_VIEW_TOOL_BLOCK(group), id);
			g_autoptr(AiToolResult) result = ai_tool_result_new(id,
				text != NULL ? text : "", is_error);

			if (call != NULL)
				ai_tool_call_finish(call, result);
		}
	}

	if (last > 0)
	{
		json_object_set_int_member(data_of(self), "created", first);
		json_object_set_int_member(data_of(self), "updated", last);
	}

	return g_steal_pointer(&self);
}

/**
 * ai_thread_get_id:
 * @self: a thread
 *
 * Returns: (transfer none): its id
 */
const gchar *
ai_thread_get_id(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), NULL);

	return self->id;
}

/**
 * ai_thread_get_complete:
 * @self: a thread
 *
 * Whether the conversation is here, or only the record about it. A thread
 * from a list has no messages and no blocks until it is loaded. It can
 * still be pinned, renamed, added to and saved.
 *
 * Returns: %TRUE if the conversation is loaded
 */
gboolean
ai_thread_get_complete(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	return self->complete;
}

/**
 * ai_thread_get_dirty:
 * @self: a thread
 *
 * Returns: whether there is anything a save would write
 */
gboolean
ai_thread_get_dirty(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), FALSE);

	return self->base == NULL || self->rewrite
		|| self->n_saved < self->entries->len
		|| !json_node_equal(self->base, self->data);
}

/**
 * ai_thread_get_damaged:
 * @self: a thread
 *
 * How much of the file could not be read: lines of the conversation that a
 * crash cut short or something else spoiled, and the record itself. What
 * could be read is all here.
 *
 * Returns: the number of damaged pieces, 0 for none
 */
guint
ai_thread_get_damaged(AiThread *self)
{
	g_return_val_if_fail(AI_IS_THREAD(self), 0);

	return self->damaged;
}

/* ================================================================
 * GObject
 * ================================================================ */

static void
ai_thread_get_property(GObject *object, guint id, GValue *value,
                       GParamSpec *spec)
{
	AiThread *self = AI_THREAD(object);

	if (id == PROP_ID)
		g_value_set_string(value, self->id);
	else if (id >= PROP_FIRST_FIELD && id < PROP_ID)
		g_value_set_string(value, ai_json_get_string(data_of(self),
			fields[id - PROP_FIRST_FIELD].name, NULL));
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
ai_thread_set_property(GObject *object, guint id, const GValue *value,
                       GParamSpec *spec)
{
	if (id >= PROP_FIRST_FIELD && id < PROP_ID)
		ai_thread_set_field(AI_THREAD(object),
			fields[id - PROP_FIRST_FIELD].name, g_value_get_string(value));
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
ai_thread_finalize(GObject *object)
{
	AiThread *self = AI_THREAD(object);

	g_free(self->id);
	g_clear_pointer(&self->data, json_node_unref);
	g_clear_pointer(&self->base, json_node_unref);
	g_list_free(self->messages);
	g_ptr_array_unref(self->blocks);
	g_ptr_array_unref(self->entries);
	g_hash_table_unref(self->files);
	g_free(self->generation);
	g_clear_pointer(&self->job, ai_thread_job_unref);
	g_queue_clear_full(&self->waiting, g_object_unref);

	G_OBJECT_CLASS(ai_thread_parent_class)->finalize(object);
}

static void
ai_thread_class_init(AiThreadClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	guint i;

	object_class->get_property = ai_thread_get_property;
	object_class->set_property = ai_thread_set_property;
	object_class->finalize = ai_thread_finalize;

	for (i = 0; i < G_N_ELEMENTS(fields); i++)
	{
		properties[PROP_FIRST_FIELD + i] = g_param_spec_string(fields[i].name,
			fields[i].name, fields[i].blurb, NULL,
			G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY
			| G_PARAM_STATIC_STRINGS);
	}

	properties[PROP_ID] = g_param_spec_string("id", "id",
		"The thread's id, and the name of its files", NULL,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_thread_init(AiThread *self)
{
	self->id = g_uuid_string_random();
	self->data = object_node(json_object_new());
	self->entries = g_ptr_array_new_with_free_func(entry_free);
	self->blocks = g_ptr_array_new();
	self->files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                    (GDestroyNotify)g_bytes_unref);
	self->complete = TRUE;
	self->size = -1;
	g_queue_init(&self->waiting);
}
