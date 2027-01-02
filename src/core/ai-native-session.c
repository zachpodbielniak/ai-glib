/*
 * ai-native-session.c - Read a wrapped CLI's own session transcript
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Why this exists
 * ---------------
 * A CLI wrapper does most of its work in its own process.  ai-glib sees
 * the prompt it sent and the final text that came back; it does not see
 * the fourteen tool calls in between, and when a session was resumed
 * with `--continue` it did not see the backlog either.  The portable
 * #AiMessage history is therefore a strict subset of what the wrapped
 * program actually knows, and switching providers on that subset drops
 * the difference silently --- the new model answers confidently from a
 * conversation it only half received, which reads as a bad model rather
 * than as missing context.
 *
 * Every one of these programs already writes the full record to disk.
 * This file reads it back.
 *
 * The compaction boundary
 * -----------------------
 * A long session gets compacted: the harness replaces the transcript
 * prefix with a summary and continues.  Everything before that boundary
 * is, by the harness's own decision, superseded --- and it is also the
 * bulk of the bytes.  So the read starts at the *last* compaction
 * boundary and takes everything after it.  Each harness marks the
 * boundary differently, and each marker below was confirmed against real
 * transcripts rather than inferred:
 *
 *   claude-code / claude-tmux  `isCompactSummary: true` on a record, or
 *                              `type:"system", subtype:"compact_boundary"`
 *   codex                      `type:"compacted"`, whose payload carries
 *                              `replacement_history` --- the post-compaction
 *                              history in full, so it seeds the result
 *   grok-build                 `sessionUpdate: "compaction_checkpoint"`,
 *                              and `auto_compact_completed`
 *
 * opencode, cursor and antigravity have no marker that was confirmed, so
 * they are read whole.  That is more than needed and never less, which is
 * the safe side of not knowing.
 *
 * A transcript with no boundary is not an error and not empty: it means
 * nothing has been compacted, so the whole file is the history since the
 * last compaction.  That fallback is the common case.
 *
 * These files are not ours
 * ------------------------
 * Same category as subprocess stdout and the harness layer's markdown: a
 * malformed record costs itself and nothing else.  A line that does not
 * parse, a record of an unknown shape, a member of the wrong type --- all
 * skipped with a g_debug.  One bad line must not hide four hundred good
 * ones, and must not abort a `G_DEBUG=fatal-warnings` run.  Every member
 * is read through core/ai-json-util.h for that reason.
 *
 * The hard failures are the ones where continuing would lie: a file that
 * cannot be read at all, and a file past the size bound.  Silently
 * importing the first 32 MiB of a 90 MiB transcript would hand the model
 * a conversation that stops mid-sentence with no indication it was cut.
 */

#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#include "core/ai-native-session.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-provider.h"
#include "model/ai-message.h"
#include "model/ai-text-content.h"

#ifdef AI_HAVE_SQLITE
#include "core/ai-sqlite-private.h"
#endif

/*
 * A transcript is a local file this library did not write, so the bound
 * is about arithmetic and memory rather than about trust.  64 MiB is far
 * past any real session and still comfortably addressable.
 */
#define NATIVE_SESSION_MAX_BYTES ((gsize)(64 * 1024 * 1024))

/* Tool arguments and results are summarised, not reproduced.  A 300 KiB
 * file read pasted back into a system prompt is the whole context window
 * spent on something the new provider can simply read again. */
#define NATIVE_SESSION_MAX_BLOB (2048)

/* The same two in the item list, which a frontend draws and a thread store
 * keeps: more than a model needs, still not a whole file. */
#define NATIVE_SESSION_MAX_ITEM_BLOB (64 * 1024)

/* How much of a transcript is read to name it in a list.  codex's first
 * record carries its whole base instructions, which is what sets this. */
#define NATIVE_SESSION_HEAD_BYTES (512 * 1024)

/* Characters of the first prompt used as a title. */
#define NATIVE_SESSION_TITLE_CHARS (80)

typedef struct
{
	AiNativeItemKind  kind;
	gint64            time_us;   /* 0 when the record states none */
	gchar            *text;      /* prose, arguments as JSON, or output */
	gchar            *name;      /* tool name */
	gchar            *id;        /* tool call id */
	gboolean          is_error;
} NativeItem;

static void
native_item_free(gpointer data)
{
	NativeItem *item = data;

	g_free(item->text);
	g_free(item->name);
	g_free(item->id);
	g_free(item);
}

struct _AiNativeSession
{
	GObject parent_instance;

	gchar               *provider;
	gchar               *session_id;
	gchar               *path;
	AiNativeSessionKind  kind;
	GList               *messages;    /* AiMessage, owned, in order */
	/*
	 * call id -> tool name.  Every one of these formats names the tool
	 * on the *call* and identifies the result only by id, so a result
	 * rendered on its own would read "[Tool result: (unnamed)]" --- the
	 * id is meaningless to a model that never saw the call frame.
	 */
	GHashTable          *tool_names;
	GPtrArray           *items;       /* NativeItem, in order */
	gint64               record_time; /* of the record being collected */
	gboolean             results_missing;
	gboolean             compacted;
	guint                dropped;
};

G_DEFINE_FINAL_TYPE(AiNativeSession, ai_native_session, G_TYPE_OBJECT)

static void
ai_native_session_finalize(GObject *object)
{
	AiNativeSession *self = AI_NATIVE_SESSION(object);

	g_clear_pointer(&self->provider, g_free);
	g_clear_pointer(&self->session_id, g_free);
	g_clear_pointer(&self->path, g_free);
	g_clear_pointer(&self->tool_names, g_hash_table_unref);
	g_clear_pointer(&self->items, g_ptr_array_unref);
	g_list_free_full(g_steal_pointer(&self->messages), g_object_unref);

	G_OBJECT_CLASS(ai_native_session_parent_class)->finalize(object);
}

static void
ai_native_session_class_init(AiNativeSessionClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_native_session_finalize;
}

static void
ai_native_session_init(AiNativeSession *self)
{
	self->kind = AI_NATIVE_SESSION_UNSUPPORTED;
	self->tool_names = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                         g_free, g_free);
	self->items = g_ptr_array_new_with_free_func(native_item_free);
}

/* ================================================================
 * Building the message list
 * ================================================================ */

static gchar *truncate_blob(const gchar *text, gsize limit);

/*
 * add_item: record what happened as itself, beside the text projection.
 *
 * The messages are what another model is sent; the items are what a
 * frontend draws and a thread store keeps, where a tool call is a tool call
 * and not a labelled line.  Consecutive prose from one side is one item for
 * the reason the messages coalesce.
 */
static void
add_item(
	AiNativeSession  *self,
	AiNativeItemKind  kind,
	const gchar      *name,
	const gchar      *id,
	const gchar      *text,
	gboolean          is_error
){
	NativeItem *item;

	if (kind <= AI_NATIVE_ITEM_ASSISTANT && self->items->len > 0)
	{
		item = g_ptr_array_index(self->items, self->items->len - 1);

		if (item->kind == kind)
		{
			gchar *joined = g_strconcat(item->text, text, NULL);

			g_free(item->text);
			item->text = joined;
			return;
		}
	}

	item = g_new0(NativeItem, 1);
	item->kind = kind;
	item->time_us = self->record_time;
	item->name = g_strdup(name);
	item->id = g_strdup(id);
	item->is_error = is_error;
	item->text = kind <= AI_NATIVE_ITEM_ASSISTANT
		? g_strdup(text)
		: truncate_blob(text, NATIVE_SESSION_MAX_ITEM_BLOB);
	g_ptr_array_add(self->items, item);
}

/*
 * fold_message: add one role/text pair, coalescing into the previous
 * message when the role matches.
 *
 * Every one of these formats emits an assistant turn as many records ---
 * streamed chunks for grok, one record per content block for claude, a
 * reasoning item and a message item for codex.  Appending each as its own
 * #AiMessage would turn one answer into nine, and a history of nine
 * consecutive assistant turns is a shape no provider ever produces, which
 * some of them reject outright.
 */
static void
fold_message(
	AiNativeSession *self,
	AiRole           role,
	const gchar     *text
){
	AiMessage *previous;

	if (text == NULL || text[0] == '\0')
	{
		return;
	}

	previous = self->messages != NULL
		? AI_MESSAGE(g_list_last(self->messages)->data)
		: NULL;

	/*
	 * A second text block on the same message, rather than a rebuilt
	 * message: ai_message_get_text() already concatenates every text
	 * block, so this is the coalescing, and it costs one allocation
	 * instead of re-flattening a message that may already be megabytes.
	 */
	if (previous != NULL && ai_message_get_role(previous) == role)
	{
		ai_message_add_text(previous, text);
		return;
	}

	previous = ai_message_new(role);
	ai_message_add_text(previous, text);
	self->messages = g_list_append(self->messages, previous);
}

/* Prose: one item, and folded into the message list. */
static void
append_message(
	AiNativeSession *self,
	AiRole           role,
	const gchar     *text
){
	if (text == NULL || text[0] == '\0')
	{
		return;
	}

	add_item(self, role == AI_ROLE_USER
	                       ? AI_NATIVE_ITEM_USER : AI_NATIVE_ITEM_ASSISTANT,
	         NULL, NULL, text, FALSE);
	fold_message(self, role, text);
}

/*
 * truncate_blob: bound one tool argument or result.
 *
 * Returns a newly allocated string that is either @text or its first
 * @limit bytes with a marker.  The cut is made on a
 * UTF-8 character boundary: the result is spliced into a system prompt,
 * and a prompt ending in half a character is rejected by some providers
 * and mangled by the rest.
 */
static gchar *
truncate_blob(const gchar *text, gsize limit)
{
	const gchar *end;

	if (text == NULL)
	{
		return NULL;
	}

	if (strlen(text) <= limit)
	{
		return g_strdup(text);
	}

	/*
	 * g_utf8_find_prev_char() needs a valid string to walk back through.
	 * A transcript can contain anything, so fall back to a byte cut with
	 * the invalid tail scrubbed rather than trusting the walk.
	 */
	if (!g_utf8_validate(text, (gssize)limit, &end))
	{
		g_autofree gchar *raw = g_strndup(text, (gsize)(end - text));
		return g_strdup_printf("%s... [truncated]", raw);
	}

	{
		g_autofree gchar *raw = g_strndup(text, limit);
		return g_strdup_printf("%s... [truncated]", raw);
	}
}

/* Render a tool call the way docs/provider-switching.org already
 * describes the CLI projection, so a reader sees one vocabulary. */
static void
append_tool_call(
	AiNativeSession *self,
	const gchar     *name,
	const gchar     *id,
	const gchar     *arguments
){
	g_autofree gchar *bounded = truncate_blob(arguments, NATIVE_SESSION_MAX_BLOB);
	g_autofree gchar *line = NULL;

	if (name == NULL || name[0] == '\0')
	{
		name = "(unnamed)";
	}

	if (id != NULL && id[0] != '\0')
	{
		g_hash_table_insert(self->tool_names, g_strdup(id),
		                    g_strdup(name));
	}

	line = g_strdup_printf("[Tool call: %s; id=%s; arguments=%s]",
	                       name,
	                       id != NULL ? id : "",
	                       bounded != NULL ? bounded : "{}");
	add_item(self, AI_NATIVE_ITEM_TOOL_CALL, name, id, arguments, FALSE);
	fold_message(self, AI_ROLE_ASSISTANT, line);
}

static void
append_tool_result(
	AiNativeSession *self,
	const gchar     *name,
	const gchar     *id,
	const gchar     *result,
	gboolean         is_error
){
	g_autofree gchar *bounded = truncate_blob(result, NATIVE_SESSION_MAX_BLOB);
	g_autofree gchar *line = NULL;

	if (name == NULL && id != NULL)
	{
		name = g_hash_table_lookup(self->tool_names, id);
	}

	line = g_strdup_printf("[Tool result: %s; id=%s; error=%s]\n%s\n"
	                       "[End tool result]",
	                       name != NULL ? name : "(unnamed)",
	                       id != NULL ? id : "",
	                       is_error ? "true" : "false",
	                       bounded != NULL ? bounded : "");
	add_item(self, AI_NATIVE_ITEM_TOOL_RESULT, name, id, result, is_error);
	fold_message(self, AI_ROLE_USER, line);
}

/*
 * node_to_text: flatten any JSON node to something a model can read.
 *
 * Tool arguments and results are typed differently by every harness and
 * sometimes by every tool --- a string here, an object there, an array of
 * content blocks in a third place.  Rather than a branch per shape, a
 * string node yields its own text (so the common case is not wrapped in
 * quotes) and anything else is serialised.
 */
static gchar *
node_to_text(JsonNode *node)
{
	g_autoptr(JsonGenerator) generator = NULL;

	if (node == NULL || JSON_NODE_HOLDS_NULL(node))
	{
		return NULL;
	}

	if (JSON_NODE_HOLDS_VALUE(node)
	    && json_node_get_value_type(node) == G_TYPE_STRING)
	{
		return g_strdup(json_node_get_string(node));
	}

	generator = json_generator_new();
	json_generator_set_root(generator, node);

	return json_generator_to_data(generator, NULL);
}

/* ================================================================
 * The line splitter
 * ================================================================ */

/*
 * for_each_record: parse @contents as JSONL and hand each object to @func.
 *
 * Two passes run over the same file --- one to find the last compaction
 * boundary, one to collect the records after it --- so this exists rather
 * than a split into a GStrv, which would double the peak memory of a
 * transcript already allowed to reach 64 MiB.
 *
 * A line that is empty, that does not parse, or whose root is not an
 * object is skipped.  A partially written last line is the normal state
 * of a transcript belonging to a program that is still running.
 */
typedef gboolean (*RecordFunc)(JsonObject *record, guint index, gpointer data);

/* claude and codex stamp every record; the others say nothing, and nothing
 * is what 0 means. */
static gint64
record_time(JsonObject *record)
{
	const gchar          *stamp = ai_json_get_string(record, "timestamp", NULL);
	g_autoptr(GDateTime)  time = stamp != NULL
		? g_date_time_new_from_iso8601(stamp, NULL) : NULL;

	return time != NULL ? g_date_time_to_unix(time) * G_USEC_PER_SEC
		+ g_date_time_get_microsecond(time) : 0;
}

static void
for_each_record(
	AiNativeSession *session,
	const gchar     *contents,
	RecordFunc       func,
	gpointer         data
){
	const gchar *line = contents;
	guint        index = 0;

	while (*line != '\0')
	{
		const gchar *end = strchr(line, '\n');
		gsize        length = end != NULL
			? (gsize)(end - line)
			: strlen(line);
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *record;

		if (length > 0)
		{
			if (json_parser_load_from_data(parser, line, (gssize)length,
			                               NULL)
			    && (record = ai_json_root_object(parser)) != NULL)
			{
				if (session != NULL)
				{
					session->record_time = record_time(record);
				}

				if (!func(record, index, data))
				{
					return;
				}
			}

			index++;
		}

		if (end == NULL)
		{
			return;
		}

		line = end + 1;
	}
}

/* ================================================================
 * Per-harness readers
 * ================================================================ */

typedef struct
{
	AiNativeSession *session;
	guint            boundary;    /* first record index to keep */
	gboolean         found;
	/*
	 * codex: the history the compaction marker carries.  Deep-copied,
	 * because the JsonNode it comes from belongs to the per-line
	 * JsonParser inside for_each_record(), which is gone by the time the
	 * scan pass returns.  Borrowing it here was a use-after-free that
	 * surfaced as a Json critical on a valid document.
	 */
	JsonNode        *replacement;
} ReadState;

/* -------- claude-code and claude-tmux -------- */

static gboolean
claude_is_boundary(JsonObject *record)
{
	const gchar *type;

	if (ai_json_get_boolean(record, "isCompactSummary", FALSE))
	{
		return TRUE;
	}

	type = ai_json_get_string(record, "type", "");

	return g_str_equal(type, "system")
		&& g_strcmp0(ai_json_get_string(record, "subtype", ""),
		             "compact_boundary") == 0;
}

static gboolean
claude_scan(JsonObject *record, guint index, gpointer data)
{
	ReadState *state = data;

	if (claude_is_boundary(record))
	{
		state->boundary = index;
		state->found = TRUE;
	}

	return TRUE;
}

/*
 * claude_content: fold one message's content array into the session.
 *
 * `message.content` is an array of blocks in every record but the
 * type:"system" ones, where it is a bare string.  Both shapes appear in
 * real transcripts, so both are handled rather than one being treated as
 * corruption.
 */
static void
claude_content(
	AiNativeSession *self,
	JsonObject      *message,
	AiRole           role
){
	JsonArray   *blocks;
	const gchar *plain;
	guint        i;

	plain = ai_json_get_string(message, "content", NULL);

	if (plain != NULL)
	{
		append_message(self, role, plain);
		return;
	}

	blocks = ai_json_get_array(message, "content");

	if (blocks == NULL)
	{
		return;
	}

	for (i = 0; i < json_array_get_length(blocks); i++)
	{
		JsonObject  *block = ai_json_array_get_object(blocks, i);
		const gchar *type;

		if (block == NULL)
		{
			continue;
		}

		type = ai_json_get_string(block, "type", "");

		if (g_str_equal(type, "text"))
		{
			append_message(self, role,
			               ai_json_get_string(block, "text", NULL));
		}
		else if (g_str_equal(type, "thinking"))
		{
			/*
			 * Reasoning is deliberately dropped.  It is the largest
			 * part of a modern transcript and the least useful to a
			 * different model, which did not produce it and cannot
			 * continue it --- several providers reject another model's
			 * thinking blocks outright.
			 */
			continue;
		}
		else if (g_str_equal(type, "tool_use"))
		{
			g_autofree gchar *arguments =
				node_to_text(ai_json_get_node(block, "input"));

			append_tool_call(self,
			                 ai_json_get_string(block, "name", NULL),
			                 ai_json_get_string(block, "id", NULL),
			                 arguments);
		}
		else if (g_str_equal(type, "tool_result"))
		{
			g_autofree gchar *text =
				node_to_text(ai_json_get_node(block, "content"));

			append_tool_result(self, NULL,
			                   ai_json_get_string(block, "tool_use_id",
			                                      NULL),
			                   text,
			                   ai_json_get_boolean(block, "is_error",
			                                       FALSE));
		}
		else if (g_str_equal(type, "image"))
		{
			/* Binary content cannot survive a text projection; say so
			 * rather than dropping it without trace. */
			append_message(self, role, "[image omitted]");
		}
	}
}

static gboolean
claude_collect(JsonObject *record, guint index, gpointer data)
{
	ReadState   *state = data;
	JsonObject  *message;
	const gchar *type;
	AiRole       role;

	if (state->found && index <= state->boundary)
	{
		/* The summary record itself is kept: it *is* the compacted
		 * history, and dropping it would discard the very thing the
		 * boundary was created to preserve. */
		if (index < state->boundary)
		{
			state->session->dropped++;
			return TRUE;
		}
	}

	/*
	 * A sidechain is a subagent's own transcript, interleaved into the
	 * parent file.  It is not part of this conversation, and folding it
	 * in makes the main thread read as though it argued with itself.
	 */
	if (ai_json_get_boolean(record, "isSidechain", FALSE))
	{
		return TRUE;
	}

	type = ai_json_get_string(record, "type", "");

	if (g_str_equal(type, "user"))
	{
		role = AI_ROLE_USER;
	}
	else if (g_str_equal(type, "assistant"))
	{
		role = AI_ROLE_ASSISTANT;
	}
	else
	{
		/* Every other type is harness bookkeeping --- titles, latches,
		 * queue operations, file snapshots, cost state. */
		return TRUE;
	}

	message = ai_json_get_object(record, "message");

	if (message == NULL)
	{
		return TRUE;
	}

	claude_content(state->session, message, role);

	return TRUE;
}

/* -------- codex -------- */

static gboolean
codex_scan(JsonObject *record, guint index, gpointer data)
{
	ReadState *state = data;

	if (g_strcmp0(ai_json_get_string(record, "type", ""), "compacted") == 0)
	{
		JsonNode *history = ai_json_get_node(
			ai_json_get_object(record, "payload"), "replacement_history");

		state->boundary = index;
		state->found = TRUE;
		g_clear_pointer(&state->replacement, json_node_unref);

		if (history != NULL)
		{
			state->replacement = json_node_copy(history);
		}
	}

	return TRUE;
}

/*
 * codex_item: fold one `response_item` payload into the session.
 *
 * Shared by the live records and by the `replacement_history` array the
 * compaction marker carries, because they hold the same item shape.  A
 * second implementation for the replacement path is exactly the drift
 * this codebase has already paid for once.
 */
static void
codex_item(AiNativeSession *self, JsonObject *item)
{
	const gchar *type;
	const gchar *role;
	JsonArray   *content;
	guint        i;

	if (item == NULL)
	{
		return;
	}

	type = ai_json_get_string(item, "type", "");

	if (g_str_equal(type, "function_call")
	    || g_str_equal(type, "custom_tool_call"))
	{
		g_autofree gchar *arguments =
			node_to_text(ai_json_get_node(item, "arguments"));

		if (arguments == NULL)
		{
			arguments = node_to_text(ai_json_get_node(item, "input"));
		}

		append_tool_call(self, ai_json_get_string(item, "name", NULL),
		                 ai_json_get_string(item, "call_id", NULL),
		                 arguments);
		return;
	}

	if (g_str_equal(type, "function_call_output")
	    || g_str_equal(type, "custom_tool_call_output"))
	{
		g_autofree gchar *text =
			node_to_text(ai_json_get_node(item, "output"));

		append_tool_result(self, NULL,
		                   ai_json_get_string(item, "call_id", NULL),
		                   text, FALSE);
		return;
	}

	if (!g_str_equal(type, "message") && !g_str_equal(type, "agent_message"))
	{
		/* `reasoning` lands here and is dropped for the same reason
		 * claude's thinking blocks are. */
		return;
	}

	role = ai_json_get_string(item, "role", "assistant");

	/*
	 * A `developer` item is codex's own system scaffolding --- skills
	 * instructions, multi-agent role text, sandbox policy.  It describes
	 * how codex is configured, not what the conversation was about, and
	 * carrying it to another provider would tell that provider it has
	 * tools and rules it does not have.
	 */
	if (g_str_equal(role, "developer") || g_str_equal(role, "system"))
	{
		return;
	}

	content = ai_json_get_array(item, "content");

	if (content == NULL)
	{
		append_message(self,
		               g_str_equal(role, "user")
		                       ? AI_ROLE_USER : AI_ROLE_ASSISTANT,
		               ai_json_get_string(item, "text", NULL));
		return;
	}

	for (i = 0; i < json_array_get_length(content); i++)
	{
		JsonObject *block = ai_json_array_get_object(content, i);

		if (block == NULL)
		{
			continue;
		}

		append_message(self,
		               g_str_equal(role, "user")
		                       ? AI_ROLE_USER : AI_ROLE_ASSISTANT,
		               ai_json_get_string(block, "text", NULL));
	}
}

static gboolean
codex_collect(JsonObject *record, guint index, gpointer data)
{
	ReadState *state = data;

	if (state->found && index <= state->boundary)
	{
		if (index < state->boundary)
		{
			state->session->dropped++;
		}

		return TRUE;
	}

	if (g_strcmp0(ai_json_get_string(record, "type", ""), "response_item")
	    != 0)
	{
		return TRUE;
	}

	codex_item(state->session, ai_json_get_object(record, "payload"));

	return TRUE;
}

/* -------- grok-build -------- */

/*
 * Grok writes ACP session/update frames.  Text arrives as chunks that
 * must be folded --- append_message() already does that by role, so a
 * chunk is simply appended and coalesces with its neighbours.
 */
static gboolean
grok_scan(JsonObject *record, guint index, gpointer data)
{
	ReadState   *state = data;
	JsonObject  *update;
	const gchar *kind;

	update = ai_json_get_object(ai_json_get_object(record, "params"),
	                            "update");
	kind = ai_json_get_string(update, "sessionUpdate", "");

	if (g_str_equal(kind, "compaction_checkpoint")
	    || g_str_equal(kind, "auto_compact_completed"))
	{
		state->boundary = index;
		state->found = TRUE;
	}

	return TRUE;
}

/* The text of an ACP content node, which is `{"type":"text","text":...}`
 * when it is text at all. */
static const gchar *
grok_content_text(JsonObject *update, const gchar *member)
{
	return ai_json_get_string(ai_json_get_object(update, member), "text",
	                          NULL);
}

static gboolean
grok_collect(JsonObject *record, guint index, gpointer data)
{
	ReadState   *state = data;
	JsonObject  *update;
	const gchar *kind;

	if (state->found && index <= state->boundary)
	{
		if (index < state->boundary)
		{
			state->session->dropped++;
		}

		/*
		 * The checkpoint frame carries no summary text of its own ---
		 * the summary lives in a separate checkpoint file that the CLI
		 * reloads.  A `session_recap` after the boundary is what a
		 * reader actually sees, and it is collected normally below.
		 */
		return TRUE;
	}

	update = ai_json_get_object(ai_json_get_object(record, "params"),
	                            "update");

	if (update == NULL)
	{
		return TRUE;
	}

	kind = ai_json_get_string(update, "sessionUpdate", "");

	if (g_str_equal(kind, "user_message_chunk"))
	{
		append_message(state->session, AI_ROLE_USER,
		               grok_content_text(update, "content"));
	}
	else if (g_str_equal(kind, "agent_message_chunk"))
	{
		append_message(state->session, AI_ROLE_ASSISTANT,
		               grok_content_text(update, "content"));
	}
	else if (g_str_equal(kind, "session_recap"))
	{
		g_autofree gchar *line = NULL;
		const gchar      *summary =
			ai_json_get_string(update, "summary", NULL);

		if (summary != NULL)
		{
			line = g_strdup_printf("[Session recap: %s]", summary);
			append_message(state->session, AI_ROLE_ASSISTANT, line);
		}
	}
	else if (g_str_equal(kind, "tool_call"))
	{
		g_autofree gchar *arguments =
			node_to_text(ai_json_get_node(update, "rawInput"));

		append_tool_call(state->session,
		                 ai_json_get_string(update, "title",
		                     ai_json_get_string(update, "kind", NULL)),
		                 ai_json_get_string(update, "toolCallId", NULL),
		                 arguments);
	}

	/*
	 * `tool_call_update` is skipped: it is the progress and completion
	 * stream for a call already recorded, at two frames per call, and it
	 * repeats the whole payload each time.  Folding those in doubles the
	 * import for nothing a different model can act on.
	 */

	return TRUE;
}

/* -------- cursor and antigravity -------- */

/* Neither format has a compaction marker this library has seen, so the
 * whole file is the history: more than needed, never less. */
static gboolean
no_boundary_scan(JsonObject *record, guint index, gpointer data)
{
	return FALSE;
}

/* The text between two tags, or all of it when the tags are not there. */
static gchar *
text_between(const gchar *text, const gchar *open_tag, const gchar *close_tag)
{
	const gchar *start;
	const gchar *end;

	if (text == NULL)
	{
		return NULL;
	}

	start = strstr(text, open_tag);

	if (start == NULL)
	{
		return g_strdup(text);
	}

	start += strlen(open_tag);
	end = strstr(start, close_tag);

	return g_strstrip(end != NULL
		? g_strndup(start, (gsize)(end - start)) : g_strdup(start));
}

/*
 * Cursor: one record per message, `{"role":..., "message":{"content":[]}}`.
 * What the person typed is wrapped in <user_query>, beside context cursor
 * added itself; only the query is the conversation.
 */
static gboolean
cursor_collect(JsonObject *record, guint index, gpointer data)
{
	ReadState   *state = data;
	const gchar *role = ai_json_get_string(record, "role", "");
	JsonArray   *content = ai_json_get_array(
		ai_json_get_object(record, "message"), "content");
	guint        i;

	if (content == NULL)
	{
		return TRUE;
	}

	if (g_str_equal(role, "user"))
	{
		g_autoptr(GString) raw = g_string_new(NULL);
		g_autofree gchar  *text = NULL;

		for (i = 0; i < json_array_get_length(content); i++)
		{
			g_string_append(raw, ai_json_get_string(
				ai_json_array_get_object(content, i), "text", ""));
		}

		text = text_between(raw->str, "<user_query>", "</user_query>");
		append_message(state->session, AI_ROLE_USER, text);
		return TRUE;
	}

	if (!g_str_equal(role, "assistant"))
	{
		return TRUE;
	}

	for (i = 0; i < json_array_get_length(content); i++)
	{
		JsonObject  *part = ai_json_array_get_object(content, i);
		const gchar *type = ai_json_get_string(part, "type", "");

		if (g_str_equal(type, "text"))
		{
			append_message(state->session, AI_ROLE_ASSISTANT,
			               ai_json_get_string(part, "text", NULL));
		}
		else if (g_str_equal(type, "tool_use") || g_str_equal(type, "tool_call"))
		{
			g_autofree gchar *arguments =
				node_to_text(ai_json_get_node(part, "input"));

			append_tool_call(state->session,
			                 ai_json_get_string(part, "name", NULL),
			                 ai_json_get_string(part, "id",
			                     ai_json_get_string(part, "toolCallId", NULL)),
			                 arguments);
		}
	}

	return TRUE;
}

/*
 * Antigravity: one record per step.  The calls carry no id, so they are
 * numbered; nothing refers to one later.
 */
static gboolean
antigravity_collect(JsonObject *record, guint index, gpointer data)
{
	ReadState   *state = data;
	const gchar *type = ai_json_get_string(record, "type", "");
	JsonArray   *calls;
	guint        i;

	if (g_str_equal(type, "USER_INPUT"))
	{
		g_autofree gchar *text = text_between(
			ai_json_get_string(record, "content", NULL),
			"<USER_REQUEST>", "</USER_REQUEST>");

		append_message(state->session, AI_ROLE_USER, text);
		return TRUE;
	}

	if (!g_str_equal(type, "PLANNER_RESPONSE")
	    && !g_str_equal(type, "MODEL_RESPONSE"))
	{
		return TRUE;
	}

	append_message(state->session, AI_ROLE_ASSISTANT,
	               ai_json_get_string(record, "content", NULL));
	calls = ai_json_get_array(record, "tool_calls");

	for (i = 0; calls != NULL && i < json_array_get_length(calls); i++)
	{
		JsonObject       *call = ai_json_array_get_object(calls, i);
		g_autofree gchar *id = g_strdup_printf("agy-%u-%u", index, i);
		g_autofree gchar *arguments =
			node_to_text(ai_json_get_node(call, "args"));

		append_tool_call(state->session,
		                 ai_json_get_string(call, "name", NULL), id,
		                 arguments);
	}

	return TRUE;
}

/* -------- opencode -------- */

#ifdef AI_HAVE_SQLITE

/* One `part` row, with the `message` row it belongs to. */
static void
opencode_part(AiNativeSession *self, JsonObject *message, JsonObject *part)
{
	const gchar *type = ai_json_get_string(part, "type", "");
	const gchar *role = ai_json_get_string(message, "role", "");

	if (g_str_equal(type, "text"))
	{
		append_message(self, g_str_equal(role, "user")
		                             ? AI_ROLE_USER : AI_ROLE_ASSISTANT,
		               ai_json_get_string(part, "text", NULL));
	}
	else if (g_str_equal(type, "tool"))
	{
		JsonObject       *tool_state = ai_json_get_object(part, "state");
		const gchar      *status = ai_json_get_string(tool_state, "status", "");
		const gchar      *id = ai_json_get_string(part, "callID",
			ai_json_get_string(part, "id", NULL));
		const gchar      *name = ai_json_get_string(part, "tool", NULL);
		gboolean          failed = g_str_equal(status, "error")
			|| g_str_equal(status, "failed");
		g_autofree gchar *arguments =
			node_to_text(ai_json_get_node(tool_state, "input"));

		append_tool_call(self, name, id, arguments);

		if (failed || g_str_equal(status, "completed"))
		{
			append_tool_result(self, name, id,
				ai_json_get_string(tool_state, "output",
					ai_json_get_string(tool_state, "error", "")),
				failed);
		}
	}
	/* `reasoning` is dropped here as everywhere. */
}

/*
 * opencode_read: one session out of opencode.db.
 *
 * Every session shares the file, so unlike the others this needs the id.
 * A row that is not JSON costs itself; a database that stops answering is
 * an error, because the rows already read are a conversation that ends
 * early with nothing to say so.
 */
static gboolean
opencode_read(
	AiNativeSession  *self,
	const gchar      *path,
	const gchar      *session_id,
	GError          **error
){
	g_autoptr(sqlite3)      db = ai_sqlite_open_foreign(path, NULL, error);
	g_autoptr(sqlite3_stmt) statement = NULL;
	gsize                   total = 0;
	gint                    status;

	if (db == NULL)
	{
		return FALSE;
	}

	if (sqlite3_prepare_v2(db,
		"SELECT m.data, p.data, p.time_created FROM part p "
		"JOIN message m ON m.id = p.message_id "
		"WHERE p.session_id = ?1 ORDER BY p.time_created, p.id",
		-1, &statement, NULL) != SQLITE_OK)
	{
		return ai_sqlite_error(db, NULL, "opencode's database", error);
	}

	sqlite3_bind_text(statement, 1, session_id, -1, SQLITE_TRANSIENT);

	while ((status = sqlite3_step(statement)) == SQLITE_ROW)
	{
		const gchar          *message_text =
			(const gchar *)sqlite3_column_text(statement, 0);
		const gchar          *part_text =
			(const gchar *)sqlite3_column_text(statement, 1);
		g_autoptr(JsonParser) message = json_parser_new();
		g_autoptr(JsonParser) part = json_parser_new();

		if (message_text == NULL || part_text == NULL
		    || !g_utf8_validate(part_text, -1, NULL)
		    || !json_parser_load_from_data(message, message_text, -1, NULL)
		    || !json_parser_load_from_data(part, part_text, -1, NULL))
		{
			g_debug("opencode: skipping a part that is not JSON");
			continue;
		}

		total += strlen(part_text);

		if (total > NATIVE_SESSION_MAX_BYTES)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "opencode session is larger than the %u MiB import limit",
			            (guint)(NATIVE_SESSION_MAX_BYTES / (1024 * 1024)));
			return FALSE;
		}

		/* Milliseconds in every row opencode writes. */
		self->record_time = sqlite3_column_int64(statement, 2) * 1000;
		opencode_part(self, ai_json_root_object(message),
		              ai_json_root_object(part));
	}

	if (status != SQLITE_DONE)
	{
		return ai_sqlite_error(db, NULL, "opencode's database", error);
	}

	return TRUE;
}

#endif /* AI_HAVE_SQLITE */

/* ================================================================
 * The reader table --- this is the registration
 * ================================================================ */

typedef struct _ListContext ListContext;

typedef struct
{
	const gchar         *provider;   /* the canonical name `ai -p` takes */
	const gchar         *type_name;  /* G_OBJECT_TYPE_NAME of the client */
	AiNativeSessionKind  kind;
	RecordFunc           scan;
	RecordFunc           collect;
	const gchar         *root_env;   /* the CLI's own directory ... */
	const gchar         *root_path;  /* ... or this, under its HOME */
	const gchar         *root_suffix; /* appended to @root_env's value */
	void               (*find)(ListContext *context);
	RecordFunc           describe;   /* name a session from its head */
	gboolean             keeps_results;
} NativeReader;

static void     find_claude(ListContext *context);
static void     find_codex(ListContext *context);
static void     find_grok(ListContext *context);
static void     find_cursor(ListContext *context);
static void     find_antigravity(ListContext *context);
static gboolean describe_claude(JsonObject *record, guint index, gpointer data);
static gboolean describe_codex(JsonObject *record, guint index, gpointer data);
static gboolean describe_grok(JsonObject *record, guint index, gpointer data);
static gboolean describe_cursor(JsonObject *record, guint index, gpointer data);
static gboolean describe_antigravity(JsonObject *record, guint index,
                                     gpointer data);

/*
 * Teaching this about another harness is one struct literal plus its two
 * callbacks, the same pattern as AiToolStyle and AiImageModelInfo.
 *
 * cursor and antigravity also keep SQLite stores (`chats/<id>/store.db`,
 * `conversations/<id>.db`).  Those are not read: their contents are
 * undocumented blobs.  What is read is the JSONL transcript each writes
 * beside them, whose calls name no result -- the digest says so.
 *
 * opencode's reader needs sqlite3; without it the row is not here and the
 * provider reports AI_NATIVE_SESSION_UNSUPPORTED.
 */
static const NativeReader readers[] = {
	{ "claude-code", "AiClaudeCodeClient",
	  AI_NATIVE_SESSION_JSONL, claude_scan, claude_collect,
	  "CLAUDE_CONFIG_DIR", ".claude", NULL, find_claude, describe_claude, TRUE },
	{ "claude-tmux", "AiClaudeTmuxClient",
	  AI_NATIVE_SESSION_JSONL, claude_scan, claude_collect,
	  "CLAUDE_CONFIG_DIR", ".claude", NULL, find_claude, describe_claude, TRUE },
	{ "codex-cli",   "AiCodexCliClient",
	  AI_NATIVE_SESSION_JSONL, codex_scan,  codex_collect,
	  "CODEX_HOME", ".codex", NULL, find_codex, describe_codex, TRUE },
	{ "grok-build",  "AiGrokBuildClient",
	  AI_NATIVE_SESSION_JSONL, grok_scan,   grok_collect,
	  "GROK_HOME", ".grok", NULL, find_grok, describe_grok, TRUE },
	{ "cursor", "AiCursorClient",
	  AI_NATIVE_SESSION_JSONL, no_boundary_scan, cursor_collect,
	  NULL, ".cursor", NULL, find_cursor, describe_cursor, FALSE },
	{ "antigravity", "AiAntigravityClient",
	  AI_NATIVE_SESSION_JSONL, no_boundary_scan, antigravity_collect,
	  NULL, ".gemini/antigravity-cli", NULL, find_antigravity,
	  describe_antigravity, FALSE },
#ifdef AI_HAVE_SQLITE
	{ "opencode", "AiOpenCodeClient",
	  AI_NATIVE_SESSION_SQLITE, NULL, NULL,
	  "XDG_DATA_HOME", ".local/share/opencode", "opencode", NULL, NULL, TRUE },
#endif
};

/*
 * Matched on the canonical provider name --- the one `ai -p` and
 * `/provider` accept --- or on the client's C type name.
 *
 * Not on ai_provider_get_name(), which returns a *display* name ("Claude
 * Code", "Grok Build"): a table keyed on those would silently stop
 * matching the day somebody improved the capitalisation, and the symptom
 * would be a provider switch that quietly carried no context.  The type
 * name is what the client actually is, and reaching it needs no provider
 * header here --- core/ including providers/ is the wrong way round.
 */
static const NativeReader *
reader_for(const gchar *provider)
{
	gsize i;

	if (provider == NULL)
	{
		return NULL;
	}

	for (i = 0; i < G_N_ELEMENTS(readers); i++)
	{
		if (g_str_equal(readers[i].provider, provider)
		    || g_str_equal(readers[i].type_name, provider))
		{
			return &readers[i];
		}
	}

	/* What a user types, for the two whose canonical name differs. */
	if (g_str_equal(provider, "codex"))
	{
		return reader_for("codex-cli");
	}

	if (g_str_equal(provider, "agy"))
	{
		return reader_for("antigravity");
	}

	return NULL;
}

/**
 * ai_native_session_kind_for_provider:
 * @provider: (nullable): a provider name as ai_provider_get_name() gives it
 *
 * Whether this library can read @provider's private session store.
 *
 * Callers use this to decide whether to offer native import at all,
 * without paying for a directory scan that will find nothing.
 *
 * Returns: the store's kind, or %AI_NATIVE_SESSION_UNSUPPORTED
 */
AiNativeSessionKind
ai_native_session_kind_for_provider(const gchar *provider)
{
	const NativeReader *reader = reader_for(provider);

	return reader != NULL ? reader->kind : AI_NATIVE_SESSION_UNSUPPORTED;
}

/* ================================================================
 * Reading a file
 * ================================================================ */

/**
 * ai_native_session_read_file:
 * @provider: the provider name the transcript belongs to
 * @path: the transcript file, or the database that holds the session
 * @session_id: (nullable): the native session id, recorded for the caller;
 *   required when the store is %AI_NATIVE_SESSION_SQLITE, where one file
 *   holds every session
 * @error: return location for a #GError
 *
 * Reads @path as @provider's native transcript, keeping everything from
 * the last compaction boundary onward.
 *
 * Separate from ai_cli_client_read_native_session() so that a caller with
 * a path already in hand --- and every test --- does not have to
 * reproduce a harness's directory layout to exercise the parser.
 *
 * Returns: (transfer full) (nullable): the session, or %NULL on error
 */
AiNativeSession *
ai_native_session_read_file(
	const gchar  *provider,
	const gchar  *path,
	const gchar  *session_id,
	GError      **error
){
	const NativeReader   *reader;
	g_autoptr(AiNativeSession) self = NULL;
	g_autofree gchar     *contents = NULL;
	gsize                 length = 0;
	GStatBuf              info;
	ReadState             state;

	g_return_val_if_fail(provider != NULL, NULL);
	g_return_val_if_fail(path != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	reader = reader_for(provider);

	if (reader == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		            "%s keeps no readable session transcript", provider);
		return NULL;
	}

#ifdef AI_HAVE_SQLITE
	if (reader->kind == AI_NATIVE_SESSION_SQLITE)
	{
		if (session_id == NULL || session_id[0] == '\0')
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            "%s keeps every session in one file; name the session",
			            provider);
			return NULL;
		}

		self = g_object_new(AI_TYPE_NATIVE_SESSION, NULL);
		self->provider = g_strdup(provider);
		self->path = g_strdup(path);
		self->session_id = g_strdup(session_id);
		self->kind = reader->kind;

		if (!opencode_read(self, path, session_id, error))
		{
			return NULL;
		}

		return (AiNativeSession *)g_steal_pointer(&self);
	}
#endif

	/*
	 * Checked before the read rather than after: g_file_get_contents()
	 * on a runaway transcript would allocate the whole thing first and
	 * only then be told it was too big.
	 */
	if (g_stat(path, &info) == 0
	    && (gsize)info.st_size > NATIVE_SESSION_MAX_BYTES)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s transcript is larger than the %u MiB import limit",
		            provider,
		            (guint)(NATIVE_SESSION_MAX_BYTES / (1024 * 1024)));
		return NULL;
	}

	if (!g_file_get_contents(path, &contents, &length, error))
	{
		return NULL;
	}

	/*
	 * A NUL byte would truncate every subsequent strchr() walk without
	 * saying so, producing a short import that looks like a short
	 * session.  Invalid UTF-8 is the same hard failure the harness layer
	 * makes it, because everything downstream assumes otherwise.
	 */
	if (memchr(contents, '\0', length) != NULL
	    || !g_utf8_validate(contents, (gssize)length, NULL))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
		            "%s transcript is not valid UTF-8 text", provider);
		return NULL;
	}

	self = g_object_new(AI_TYPE_NATIVE_SESSION, NULL);
	self->provider = g_strdup(provider);
	self->path = g_strdup(path);
	self->session_id = g_strdup(session_id);
	self->kind = reader->kind;
	self->results_missing = !reader->keeps_results;

	state.session = self;
	state.boundary = 0;
	state.found = FALSE;
	state.replacement = NULL;

	for_each_record(NULL, contents, reader->scan, &state);

	self->compacted = state.found;

	/*
	 * codex hands the post-compaction history to the marker itself, so
	 * that array is the history and the records after it are the
	 * continuation.  Seeding from it before the collect pass is what
	 * makes the two join up in order.
	 */
	if (state.replacement != NULL
	    && JSON_NODE_HOLDS_ARRAY(state.replacement))
	{
		JsonArray *items = json_node_get_array(state.replacement);
		guint      i;

		for (i = 0; i < json_array_get_length(items); i++)
		{
			codex_item(self, ai_json_array_get_object(items, i));
		}
	}

	for_each_record(self, contents, reader->collect, &state);

	g_clear_pointer(&state.replacement, json_node_unref);

	return (AiNativeSession *)g_steal_pointer(&self);
}

/* ================================================================
 * Locating a client's transcript
 * ================================================================ */

static gchar *
client_cwd(AiCliClient *client)
{
	const gchar *directory = ai_cli_client_get_working_directory(client);

	if (directory != NULL && directory[0] != '\0')
	{
		return g_canonicalize_filename(directory, NULL);
	}

	return g_get_current_dir();
}

/*
 * same_directory: whether two paths name the same place.
 *
 * String equality is not enough on this project's own target platform:
 * /home/zach and /var/home/zach are the same directory through a
 * symlink, and a session recorded under one spelling would be invisible
 * to a lookup using the other.
 */
static gboolean
same_directory(const gchar *left, const gchar *right)
{
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;

	if (left == NULL || right == NULL)
	{
		return FALSE;
	}

	if (g_str_equal(left, right))
	{
		return TRUE;
	}

	a = realpath(left, NULL);
	b = realpath(right, NULL);

	return a != NULL && b != NULL && g_str_equal(a, b);
}

/*
 * Claude names the directory after the path with every character that is not
 * an ASCII letter or digit replaced by a dash: `/`, `.` and `_`, and also
 * spaces and accented letters.  It counts characters the way JavaScript
 * does, so one outside the basic plane is two.
 */
gchar *
ai_claude_encode_directory(const gchar *directory)
{
	g_autofree gchar *valid = NULL;
	GString          *encoded = g_string_new(NULL);
	const gchar      *p;

	g_return_val_if_fail(directory != NULL, NULL);

	valid = g_utf8_make_valid(directory, -1);
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(encoded, *p);
		else
			g_string_append(encoded,
			                g_utf8_get_char(p) > 0xffff ? "--" : "-");
	}

	return g_string_free(encoded, FALSE);
}

/*
 * newest_in_directory: the most recently modified entry matching @suffix.
 *
 * Used when no session id is pinned.  Modification time rather than name
 * order, because none of these harnesses names a transcript in a way that
 * sorts chronologically, and the newest one is what `--continue` would
 * have resumed.
 */
static gchar *
newest_in_directory(
	const gchar  *directory,
	const gchar  *suffix,
	gchar       **out_id
){
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	g_autofree gchar *best = NULL;
	g_autofree gchar *best_id = NULL;
	gint64            best_time = 0;
	const gchar      *name;

	if (dir == NULL)
	{
		return NULL;
	}

	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = NULL;
		GStatBuf          info;

		if (!g_str_has_suffix(name, suffix))
		{
			continue;
		}

		path = g_build_filename(directory, name, NULL);

		if (g_stat(path, &info) != 0 || !S_ISREG(info.st_mode))
		{
			continue;
		}

		if ((gint64)info.st_mtime <= best_time)
		{
			continue;
		}

		best_time = (gint64)info.st_mtime;
		g_free(best);
		best = g_steal_pointer(&path);
		g_free(best_id);
		best_id = g_strndup(name, strlen(name) - strlen(suffix));
	}

	if (best != NULL && out_id != NULL)
	{
		*out_id = g_steal_pointer(&best_id);
	}

	return g_steal_pointer(&best);
}

static gchar *
locate_claude(AiCliClient *client, gchar **out_id)
{
	g_autofree gchar *home = ai_cli_client_dup_home_internal(client);
	g_autofree gchar *cwd = client_cwd(client);
	g_autofree gchar *encoded = ai_claude_encode_directory(cwd);
	g_autofree gchar *directory = NULL;
	const gchar      *wanted = ai_cli_client_get_session_id(client);
	const gchar      *base = ai_cli_client_lookup_env(client, "CLAUDE_CONFIG_DIR");

	if (base != NULL && base[0] != '\0')
	{
		directory = g_build_filename(base, "projects", encoded, NULL);
	}
	else
	{
		directory = g_build_filename(home, ".claude", "projects", encoded,
		                             NULL);
	}

	if (wanted != NULL && wanted[0] != '\0')
	{
		g_autofree gchar *name = g_strconcat(wanted, ".jsonl", NULL);
		gchar            *path = g_build_filename(directory, name, NULL);

		*out_id = g_strdup(wanted);

		return path;
	}

	return newest_in_directory(directory, ".jsonl", out_id);
}

/*
 * locate_codex: codex files a rollout under sessions/YYYY/MM/DD, so the
 * id is not enough to build a path and the tree has to be walked.  The
 * id is the last field of the filename; the cwd lives inside the file's
 * session_meta rather than in the path, so a pinned id is matched by name.
 * An unpinned one goes through locate_listed(), which reads that cwd: the
 * newest rollout overall is usually another project's conversation.
 */
static gchar *
locate_codex_walk(
	const gchar  *directory,
	const gchar  *wanted,
	gint64       *best_time,
	gchar       **out_id,
	gchar       **best
){
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	const gchar    *name;

	if (dir == NULL)
	{
		return *best;
	}

	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(directory, name, NULL);
		GStatBuf          info;

		if (g_stat(path, &info) != 0)
		{
			continue;
		}

		if (S_ISDIR(info.st_mode))
		{
			locate_codex_walk(path, wanted, best_time, out_id, best);
			continue;
		}

		if (!g_str_has_suffix(name, ".jsonl"))
		{
			continue;
		}

		if (wanted != NULL && wanted[0] != '\0')
		{
			g_autofree gchar *needle = g_strconcat(wanted, ".jsonl", NULL);

			if (!g_str_has_suffix(name, needle))
			{
				continue;
			}
		}

		if ((gint64)info.st_mtime <= *best_time)
		{
			continue;
		}

		*best_time = (gint64)info.st_mtime;
		g_free(*best);
		*best = g_steal_pointer(&path);
		g_free(*out_id);
		*out_id = wanted != NULL && wanted[0] != '\0'
			? g_strdup(wanted)
			: g_strndup(name, strlen(name) - strlen(".jsonl"));
	}

	return *best;
}

static gchar *
locate_codex(AiCliClient *client, gchar **out_id)
{
	g_autofree gchar *home = ai_cli_client_dup_home_internal(client);
	g_autofree gchar *root = NULL;
	const gchar      *base = ai_cli_client_lookup_env(client, "CODEX_HOME");
	const gchar      *wanted = ai_cli_client_get_session_id(client);
	gchar            *best = NULL;
	gint64            best_time = 0;

	if (base != NULL && base[0] != '\0')
	{
		root = g_build_filename(base, "sessions", NULL);
	}
	else
	{
		root = g_build_filename(home, ".codex", "sessions", NULL);
	}

	locate_codex_walk(root, wanted, &best_time, out_id, &best);

	return best;
}

/*
 * locate_grok: sessions are bucketed by percent-encoded cwd, with a
 * `.cwd` marker file inside the bucket for the cases where the encoding
 * does not round-trip.  Both are checked, because a bucket recorded
 * under /home and a client running in /var/home is the normal state on
 * this project's own platform.
 */
static gchar *
locate_grok(AiCliClient *client, gchar **out_id)
{
	g_autofree gchar *home = ai_cli_client_dup_home_internal(client);
	g_autofree gchar *cwd = client_cwd(client);
	g_autofree gchar *root = NULL;
	const gchar      *base = ai_cli_client_lookup_env(client, "GROK_HOME");
	const gchar      *wanted = ai_cli_client_get_session_id(client);
	g_autoptr(GDir)   buckets = NULL;
	g_autofree gchar *best = NULL;
	gint64            best_time = 0;
	const gchar      *bucket_name;

	if (base != NULL && base[0] != '\0')
	{
		root = g_build_filename(base, "sessions", NULL);
	}
	else
	{
		root = g_build_filename(home, ".grok", "sessions", NULL);
	}

	buckets = g_dir_open(root, 0, NULL);

	if (buckets == NULL)
	{
		return NULL;
	}

	while ((bucket_name = g_dir_read_name(buckets)) != NULL)
	{
		g_autofree gchar *decoded = g_uri_unescape_string(bucket_name, NULL);
		g_autofree gchar *bucket = g_build_filename(root, bucket_name, NULL);
		g_autofree gchar *marker = g_build_filename(bucket, ".cwd", NULL);
		g_autofree gchar *recorded = NULL;
		g_autoptr(GDir)   sessions = NULL;
		const gchar      *name;

		if (!same_directory(decoded, cwd))
		{
			if (!g_file_get_contents(marker, &recorded, NULL, NULL)
			    || !same_directory(g_strchomp(recorded), cwd))
			{
				continue;
			}
		}

		sessions = g_dir_open(bucket, 0, NULL);

		if (sessions == NULL)
		{
			continue;
		}

		while ((name = g_dir_read_name(sessions)) != NULL)
		{
			g_autofree gchar *path = NULL;
			GStatBuf          info;

			if (wanted != NULL && wanted[0] != '\0'
			    && !g_str_equal(wanted, name))
			{
				continue;
			}

			path = g_build_filename(bucket, name, "updates.jsonl", NULL);

			if (g_stat(path, &info) != 0 || !S_ISREG(info.st_mode))
			{
				continue;
			}

			if ((gint64)info.st_mtime <= best_time)
			{
				continue;
			}

			best_time = (gint64)info.st_mtime;
			g_free(best);
			best = g_steal_pointer(&path);
			g_free(*out_id);
			*out_id = g_strdup(name);
		}
	}

	return g_steal_pointer(&best);
}

/* ================================================================
 * Listing what there is to import
 * ================================================================ */

struct _AiNativeSessionInfo
{
	GObject parent_instance;

	gchar    *provider;
	gchar    *session_id;
	gchar    *path;
	gchar    *directory;
	gchar    *title;
	gint64    updated;     /* microseconds since the epoch */
	guint64   size;
	gboolean  hidden;      /* a subagent's own file: not a conversation */
};

/**
 * AiNativeSessionInfo:
 *
 * A session another program keeps, as it is listed before it is read.
 */
G_DEFINE_FINAL_TYPE(AiNativeSessionInfo, ai_native_session_info, G_TYPE_OBJECT)

static void
ai_native_session_info_finalize(GObject *object)
{
	AiNativeSessionInfo *self = AI_NATIVE_SESSION_INFO(object);

	g_free(self->provider);
	g_free(self->session_id);
	g_free(self->path);
	g_free(self->directory);
	g_free(self->title);

	G_OBJECT_CLASS(ai_native_session_info_parent_class)->finalize(object);
}

static void
ai_native_session_info_class_init(AiNativeSessionInfoClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_native_session_info_finalize;
}

static void
ai_native_session_info_init(AiNativeSessionInfo *self)
{
}

struct _ListContext
{
	const NativeReader *reader;
	const gchar        *root;
	const gchar        *directory;   /* only this project, or NULL */
	const gchar        *wanted;      /* only this id, or NULL */
	GPtrArray          *found;       /* AiNativeSessionInfo */
};

/* A regular file within the read bound; a symlink in these trees is not
 * something the CLI wrote. */
static AiNativeSessionInfo *
add_candidate(ListContext *context, const gchar *path, const gchar *id)
{
	AiNativeSessionInfo *info;
	GStatBuf             status;

	if (context->wanted != NULL && !g_str_equal(context->wanted, id))
	{
		return NULL;
	}

	if (g_lstat(path, &status) != 0 || !S_ISREG(status.st_mode)
	    || (gsize)status.st_size > NATIVE_SESSION_MAX_BYTES)
	{
		return NULL;
	}

	info = g_object_new(AI_TYPE_NATIVE_SESSION_INFO, NULL);
	info->provider = g_strdup(context->reader->provider);
	info->session_id = g_strdup(id);
	info->path = g_strdup(path);
	info->updated = (gint64)status.st_mtime * G_USEC_PER_SEC;
	info->size = (guint64)status.st_size;
	g_ptr_array_add(context->found, info);

	return info;
}

static void
find_claude_in(ListContext *context, const gchar *directory)
{
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	const gchar    *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		if (g_str_has_suffix(name, ".jsonl"))
		{
			g_autofree gchar *path = g_build_filename(directory, name, NULL);
			g_autofree gchar *id = g_strndup(name, strlen(name) - 6);

			add_candidate(context, path, id);
		}
	}
}

static void
find_claude(ListContext *context)
{
	g_autofree gchar *projects =
		g_build_filename(context->root, "projects", NULL);
	g_autoptr(GDir)   dir = NULL;
	const gchar      *name;

	if (context->directory != NULL)
	{
		g_autofree gchar *real = realpath(context->directory, NULL);
		g_autofree gchar *given = ai_claude_encode_directory(context->directory);
		g_autofree gchar *resolved = real != NULL
			? ai_claude_encode_directory(real) : NULL;
		g_autofree gchar *first = g_build_filename(projects, given, NULL);

		find_claude_in(context, first);

		if (resolved != NULL && !g_str_equal(resolved, given))
		{
			g_autofree gchar *second =
				g_build_filename(projects, resolved, NULL);

			find_claude_in(context, second);
		}

		return;
	}

	dir = g_dir_open(projects, 0, NULL);

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *bucket = g_build_filename(projects, name, NULL);

		find_claude_in(context, bucket);
	}
}

/* sessions/YYYY/MM/DD: four levels, and no deeper whatever is there. */
static void
find_codex_in(ListContext *context, const gchar *directory, guint depth)
{
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	const gchar    *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(directory, name, NULL);

		if (g_str_has_prefix(name, "rollout-")
		    && g_str_has_suffix(name, ".jsonl"))
		{
			g_autofree gchar *id = g_strndup(name, strlen(name) - 6);

			add_candidate(context, path, id);
		}
		else if (depth < 3 && !g_file_test(path, G_FILE_TEST_IS_SYMLINK)
		         && g_file_test(path, G_FILE_TEST_IS_DIR))
		{
			find_codex_in(context, path, depth + 1);
		}
	}
}

static void
find_codex(ListContext *context)
{
	g_autofree gchar *sessions =
		g_build_filename(context->root, "sessions", NULL);

	find_codex_in(context, sessions, 0);
}

static void
find_grok(ListContext *context)
{
	g_autofree gchar *root = g_build_filename(context->root, "sessions", NULL);
	g_autoptr(GDir)   buckets = g_dir_open(root, 0, NULL);
	const gchar      *name;

	while (buckets != NULL && (name = g_dir_read_name(buckets)) != NULL)
	{
		g_autofree gchar *bucket = g_build_filename(root, name, NULL);
		g_autofree gchar *marker = g_build_filename(bucket, ".cwd", NULL);
		g_autofree gchar *directory = NULL;
		g_autoptr(GDir)   sessions = NULL;
		const gchar      *id;

		if (g_file_get_contents(marker, &directory, NULL, NULL))
		{
			g_strchomp(directory);
		}
		else
		{
			directory = g_uri_unescape_string(name, NULL);
		}

		if (context->directory != NULL
		    && !same_directory(directory, context->directory))
		{
			continue;
		}

		sessions = g_dir_open(bucket, 0, NULL);

		while (sessions != NULL && (id = g_dir_read_name(sessions)) != NULL)
		{
			g_autofree gchar    *path =
				g_build_filename(bucket, id, "updates.jsonl", NULL);
			AiNativeSessionInfo *info = add_candidate(context, path, id);

			if (info != NULL && g_utf8_validate(directory, -1, NULL))
			{
				info->directory = g_strdup(directory);
			}
		}
	}
}

/* Cursor's own encoding: no leading slash, and only slashes replaced.  It
 * does not reverse, so a listing of everything cannot name the project. */
static gchar *
cursor_encode_directory(const gchar *directory)
{
	while (*directory == '/')
	{
		directory++;
	}

	return g_strdelimit(g_strdup(directory), "/", '-');
}

static void
find_cursor_in(ListContext *context, const gchar *bucket)
{
	g_autofree gchar *transcripts =
		g_build_filename(bucket, "agent-transcripts", NULL);
	g_autoptr(GDir)   dir = g_dir_open(transcripts, 0, NULL);
	const gchar      *id;

	while (dir != NULL && (id = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar    *name = g_strconcat(id, ".jsonl", NULL);
		g_autofree gchar    *path =
			g_build_filename(transcripts, id, name, NULL);
		AiNativeSessionInfo *info = add_candidate(context, path, id);

		if (info != NULL)
		{
			info->directory = g_strdup(context->directory);
		}
	}
}

static void
find_cursor(ListContext *context)
{
	g_autofree gchar *projects =
		g_build_filename(context->root, "projects", NULL);
	g_autoptr(GDir)   dir = NULL;
	const gchar      *name;

	if (context->directory != NULL)
	{
		g_autofree gchar *real = realpath(context->directory, NULL);
		g_autofree gchar *given = cursor_encode_directory(context->directory);
		g_autofree gchar *resolved = real != NULL
			? cursor_encode_directory(real) : NULL;
		g_autofree gchar *first = g_build_filename(projects, given, NULL);

		find_cursor_in(context, first);

		if (resolved != NULL && !g_str_equal(resolved, given))
		{
			g_autofree gchar *second =
				g_build_filename(projects, resolved, NULL);

			find_cursor_in(context, second);
		}

		return;
	}

	dir = g_dir_open(projects, 0, NULL);

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *bucket = g_build_filename(projects, name, NULL);

		find_cursor_in(context, bucket);
	}
}

/*
 * Antigravity files every conversation under brain/<id> and names the
 * project only in an index of the last conversation per workspace.  So a
 * listing for one project offers what the index names, and a listing of
 * everything offers the rest with no directory rather than a guessed one.
 */
static void
find_antigravity(ListContext *context)
{
	g_autofree gchar     *index_path = g_build_filename(context->root, "cache",
		"last_conversations.json", NULL);
	g_autofree gchar     *brain = g_build_filename(context->root, "brain", NULL);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GHashTable) workspaces = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GDir)       dir = g_dir_open(brain, 0, NULL);
	GStatBuf              status;
	const gchar          *id;

	if (g_stat(index_path, &status) == 0
	    && (gsize)status.st_size <= NATIVE_SESSION_MAX_BYTES
	    && json_parser_load_from_file(parser, index_path, NULL))
	{
		JsonObject       *index = ai_json_root_object(parser);
		g_autoptr(GList)  members = index != NULL
			? json_object_get_members(index) : NULL;
		GList            *iter;

		for (iter = members; iter != NULL; iter = iter->next)
		{
			const gchar *value = ai_json_get_string(index, iter->data, NULL);

			if (value != NULL)
			{
				g_hash_table_insert(workspaces, (gpointer)value, iter->data);
			}
		}
	}

	while (dir != NULL && (id = g_dir_read_name(dir)) != NULL)
	{
		const gchar         *workspace = g_hash_table_lookup(workspaces, id);
		g_autofree gchar    *path = NULL;
		AiNativeSessionInfo *info;

		if (context->directory != NULL && context->wanted == NULL
		    && !same_directory(workspace, context->directory))
		{
			continue;
		}

		path = g_build_filename(brain, id, ".system_generated", "logs",
		                        "transcript.jsonl", NULL);
		info = add_candidate(context, path, id);

		if (info != NULL)
		{
			info->directory = g_strdup(workspace);
		}
	}
}

/*
 * set_title: the first line of the first prompt.
 *
 * Text a CLI put there itself -- environment blocks, command wrappers, the
 * AGENTS.md codex pastes in -- starts with a tag or that heading, and would
 * name every session the same.
 */
static gboolean
set_title(AiNativeSessionInfo *info, const gchar *text)
{
	g_auto(GStrv)     lines = NULL;
	guint             i;

	if (info->title != NULL || text == NULL || text[0] == '<'
	    || g_str_has_prefix(text, "# AGENTS.md"))
	{
		return FALSE;
	}

	lines = g_strsplit(text, "\n", 16);

	for (i = 0; lines[i] != NULL; i++)
	{
		g_strstrip(lines[i]);

		if (lines[i][0] != '\0')
		{
			if (g_utf8_strlen(lines[i], -1) > NATIVE_SESSION_TITLE_CHARS)
			{
				g_autofree gchar *cut = g_utf8_substring(lines[i], 0,
					NATIVE_SESSION_TITLE_CHARS - 3);

				info->title = g_strconcat(cut, "...", NULL);
			}
			else
			{
				info->title = g_strdup(lines[i]);
			}

			return TRUE;
		}
	}

	return FALSE;
}

/* The first text of a content array, or the content itself. */
static const gchar *
first_text(JsonObject *message)
{
	JsonArray   *content = ai_json_get_array(message, "content");
	const gchar *text = ai_json_get_string(message, "content", NULL);
	guint        i;

	for (i = 0; text == NULL && content != NULL
	     && i < json_array_get_length(content); i++)
	{
		text = ai_json_get_string(ai_json_array_get_object(content, i),
		                          "text", NULL);
	}

	return text;
}

/* Each describe callback returns FALSE once there is nothing more to learn. */
static gboolean
describe_claude(JsonObject *record, guint index, gpointer data)
{
	AiNativeSessionInfo *info = data;

	if (ai_json_get_boolean(record, "isSidechain", FALSE))
	{
		info->hidden = TRUE;
		return FALSE;
	}

	if (info->directory == NULL)
	{
		info->directory = g_strdup(ai_json_get_string(record, "cwd", NULL));
	}

	if (g_str_equal(ai_json_get_string(record, "type", ""), "user")
	    && !ai_json_get_boolean(record, "isMeta", FALSE))
	{
		set_title(info, first_text(ai_json_get_object(record, "message")));
	}

	return info->directory == NULL || info->title == NULL;
}

static gboolean
describe_codex(JsonObject *record, guint index, gpointer data)
{
	AiNativeSessionInfo *info = data;
	const gchar         *type = ai_json_get_string(record, "type", "");
	JsonObject          *payload = ai_json_get_object(record, "payload");

	if (g_str_equal(type, "session_meta"))
	{
		const gchar *id = ai_json_get_string(payload, "session_id",
			ai_json_get_string(payload, "id", NULL));

		if (id != NULL && id[0] != '\0')
		{
			g_free(info->session_id);
			info->session_id = g_strdup(id);
		}

		if (info->directory == NULL)
		{
			info->directory =
				g_strdup(ai_json_get_string(payload, "cwd", NULL));
		}
	}
	else if (g_str_equal(type, "response_item")
	         && g_strcmp0(ai_json_get_string(payload, "role", NULL), "user") == 0)
	{
		set_title(info, first_text(payload));
	}
	else if (g_str_equal(type, "event_msg")
	         && g_str_equal(ai_json_get_string(payload, "type", ""),
	                        "user_message"))
	{
		set_title(info, ai_json_get_string(payload, "message", NULL));
	}

	return info->title == NULL;
}

static gboolean
describe_grok(JsonObject *record, guint index, gpointer data)
{
	AiNativeSessionInfo *info = data;
	JsonObject          *update = ai_json_get_object(
		ai_json_get_object(record, "params"), "update");

	if (g_str_equal(ai_json_get_string(update, "sessionUpdate", ""),
	                "user_message_chunk"))
	{
		set_title(info, grok_content_text(update, "content"));
	}

	return info->title == NULL;
}

static gboolean
describe_cursor(JsonObject *record, guint index, gpointer data)
{
	AiNativeSessionInfo *info = data;

	if (g_str_equal(ai_json_get_string(record, "role", ""), "user"))
	{
		g_autofree gchar *text = text_between(
			first_text(ai_json_get_object(record, "message")),
			"<user_query>", "</user_query>");

		set_title(info, text);
	}

	return info->title == NULL;
}

static gboolean
describe_antigravity(JsonObject *record, guint index, gpointer data)
{
	AiNativeSessionInfo *info = data;

	if (g_str_equal(ai_json_get_string(record, "type", ""), "USER_INPUT"))
	{
		g_autofree gchar *text = text_between(
			ai_json_get_string(record, "content", NULL),
			"<USER_REQUEST>", "</USER_REQUEST>");

		set_title(info, text);
	}

	return info->title == NULL;
}

/* The start of a file, cut back to its last whole line. */
static gchar *
read_head(const gchar *path)
{
	g_autoptr(GFile)            file = g_file_new_for_path(path);
	g_autoptr(GFileInputStream) stream = g_file_read(file, NULL, NULL);
	g_autofree gchar           *buffer = NULL;
	gchar                      *end;
	gsize                       length = 0;

	if (stream == NULL)
	{
		return NULL;
	}

	buffer = g_malloc(NATIVE_SESSION_HEAD_BYTES + 1);

	if (!g_input_stream_read_all(G_INPUT_STREAM(stream), buffer,
	                             NATIVE_SESSION_HEAD_BYTES, &length, NULL,
	                             NULL))
	{
		return NULL;
	}

	buffer[length] = '\0';

	if (length == NATIVE_SESSION_HEAD_BYTES
	    && (end = strrchr(buffer, '\n')) != NULL)
	{
		end[1] = '\0';
	}

	return g_utf8_validate(buffer, -1, NULL)
		? g_steal_pointer(&buffer) : NULL;
}

static gint
newest_first(gconstpointer a, gconstpointer b)
{
	const AiNativeSessionInfo *left = *(AiNativeSessionInfo * const *)a;
	const AiNativeSessionInfo *right = *(AiNativeSessionInfo * const *)b;

	if (left->updated != right->updated)
	{
		return left->updated > right->updated ? -1 : 1;
	}

	return g_strcmp0(left->session_id, right->session_id);
}

#ifdef AI_HAVE_SQLITE

/* opencode's sessions are rows; a child session is a subagent's. */
static gboolean
list_opencode(
	ListContext   *context,
	GCancellable  *cancellable,
	GError       **error
){
	g_autofree gchar       *path =
		g_build_filename(context->root, "opencode.db", NULL);
	g_autoptr(sqlite3)      db = NULL;
	g_autoptr(sqlite3_stmt) statement = NULL;
	gint                    status;

	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
	{
		return TRUE;
	}

	db = ai_sqlite_open_foreign(path, cancellable, error);

	if (db == NULL)
	{
		return FALSE;
	}

	/* parent_id arrived later than the rest; a database without it has
	 * no child sessions to tell apart. */
	if (sqlite3_prepare_v2(db,
		"SELECT id, directory, title, time_updated, parent_id FROM session",
		-1, &statement, NULL) != SQLITE_OK
	    && sqlite3_prepare_v2(db,
		"SELECT id, directory, title, time_updated, NULL FROM session",
		-1, &statement, NULL) != SQLITE_OK)
	{
		return ai_sqlite_error(db, cancellable, "opencode's database", error);
	}

	while ((status = sqlite3_step(statement)) == SQLITE_ROW)
	{
		const gchar         *id =
			(const gchar *)sqlite3_column_text(statement, 0);
		const gchar         *directory =
			(const gchar *)sqlite3_column_text(statement, 1);
		const gchar         *title =
			(const gchar *)sqlite3_column_text(statement, 2);
		const gchar         *parent =
			(const gchar *)sqlite3_column_text(statement, 4);
		AiNativeSessionInfo *info;

		if (id == NULL || !g_utf8_validate(id, -1, NULL)
		    || (parent != NULL && parent[0] != '\0')
		    || (context->wanted != NULL && !g_str_equal(context->wanted, id))
		    || (context->directory != NULL
		        && !same_directory(directory, context->directory)))
		{
			continue;
		}

		info = g_object_new(AI_TYPE_NATIVE_SESSION_INFO, NULL);
		info->provider = g_strdup(context->reader->provider);
		info->session_id = g_strdup(id);
		info->path = g_strdup(path);
		info->updated = sqlite3_column_int64(statement, 3) * 1000;

		if (directory != NULL && g_utf8_validate(directory, -1, NULL))
			info->directory = g_strdup(directory);
		if (title != NULL && g_utf8_validate(title, -1, NULL))
			info->title = g_strdup(title);

		g_ptr_array_add(context->found, info);
	}

	return status == SQLITE_DONE
		|| ai_sqlite_error(db, cancellable, "opencode's database", error);
}

#endif /* AI_HAVE_SQLITE */

static GList *
list_with(
	const NativeReader  *reader,
	const gchar         *root,
	const gchar         *directory,
	const gchar         *wanted,
	guint                limit,
	GCancellable        *cancellable,
	GError             **error
){
	g_autoptr(GPtrArray) found = g_ptr_array_new_with_free_func(g_object_unref);
	ListContext          context = { reader, root, directory, wanted, found };
	GList               *result = NULL;
	guint                taken = 0;
	guint                i;

#ifdef AI_HAVE_SQLITE
	if (reader->find == NULL && !list_opencode(&context, cancellable, error))
	{
		return NULL;
	}
#endif

	if (reader->find != NULL)
	{
		reader->find(&context);
	}

	/* Newest first before any file is opened, so a limit bounds the reads
	 * and not only the answer. */
	g_ptr_array_sort(found, newest_first);

	for (i = 0; i < found->len && (limit == 0 || taken < limit); i++)
	{
		AiNativeSessionInfo *info = g_ptr_array_index(found, i);

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
		{
			g_list_free_full(result, g_object_unref);
			return NULL;
		}

		if (reader->describe != NULL)
		{
			g_autofree gchar *head = read_head(info->path);

			if (head != NULL)
			{
				for_each_record(NULL, head, reader->describe, info);
			}
		}

		/* Two projects can share an encoded name; the file says which. */
		if (info->hidden
		    || (directory != NULL && info->directory != NULL
		        && !same_directory(info->directory, directory)))
		{
			continue;
		}

		result = g_list_prepend(result, g_object_ref(info));
		taken++;
	}

	return g_list_reverse(result);
}

/**
 * ai_native_session_list:
 * @provider: a provider name this library can read
 * @root: the CLI's own directory, as ai_cli_client_dup_native_session_root()
 *   gives it
 * @directory: (nullable): only sessions of this project, or %NULL for all
 * @limit: at most this many, or 0 for no limit
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * What @provider has on disk that could be imported, newest first.
 *
 * Reads the start of each file for its title, so this belongs on a worker
 * thread; ai_cli_client_list_native_sessions_async() is that. A directory
 * that does not exist is an empty list, not an error. A subagent's own file
 * is left out. ai_native_session_info_get_directory() is %NULL where the
 * store does not say which project a session belongs to.
 *
 * Returns: (transfer full) (element-type AiNativeSessionInfo): the sessions
 */
GList *
ai_native_session_list(
	const gchar   *provider,
	const gchar   *root,
	const gchar   *directory,
	guint          limit,
	GCancellable  *cancellable,
	GError       **error
){
	const NativeReader *reader;

	g_return_val_if_fail(provider != NULL, NULL);
	g_return_val_if_fail(root != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	reader = reader_for(provider);

	if (reader == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		            "%s keeps no readable session transcript", provider);
		return NULL;
	}

	return list_with(reader, root, directory, NULL, limit, cancellable, error);
}

static gchar *
reader_root(const NativeReader *reader, AiCliClient *client)
{
	const gchar      *base = reader->root_env != NULL
		? ai_cli_client_lookup_env(client, reader->root_env) : NULL;
	g_autofree gchar *home = NULL;

	if (base != NULL && base[0] != '\0')
	{
		return g_build_filename(base, reader->root_suffix, NULL);
	}

	home = ai_cli_client_dup_home_internal(client);

	return g_build_filename(home, reader->root_path, NULL);
}

/**
 * ai_cli_client_dup_native_session_root:
 * @client: an #AiCliClient
 *
 * Where @client's CLI keeps its sessions, from the environment that client
 * gives it: two accounts have two roots.
 *
 * Returns: (transfer full) (nullable): the directory, or %NULL for a
 *   provider whose store cannot be read
 */
gchar *
ai_cli_client_dup_native_session_root(AiCliClient *client)
{
	const NativeReader *reader;

	g_return_val_if_fail(AI_IS_CLI_CLIENT(client), NULL);

	reader = reader_for(G_OBJECT_TYPE_NAME(client));

	return reader != NULL ? reader_root(reader, client) : NULL;
}

typedef struct
{
	const NativeReader *reader;
	gchar              *root;
	gchar              *directory;
	guint               limit;
} ListJob;

static void
list_job_free(gpointer data)
{
	ListJob *job = data;

	g_free(job->root);
	g_free(job->directory);
	g_free(job);
}

static void
info_list_free(gpointer data)
{
	g_list_free_full(data, g_object_unref);
}

static void
list_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	ListJob           *job = data;
	g_autoptr(GError)  error = NULL;
	GList             *list = list_with(job->reader, job->root, job->directory,
		NULL, job->limit, cancellable, &error);

	if (error != NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
	}
	else
	{
		g_task_return_pointer(task, list, info_list_free);
	}
}

/**
 * ai_cli_client_list_native_sessions_async:
 * @client: an #AiCliClient
 * @directory: (nullable): only sessions of this project, or %NULL for all
 * @limit: at most this many, or 0 for no limit
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * Lists what @client's CLI has on disk, without blocking the caller. See
 * ai_native_session_list().
 */
void
ai_cli_client_list_native_sessions_async(
	AiCliClient         *client,
	const gchar         *directory,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask)    task = NULL;
	const NativeReader *reader;
	ListJob            *job;

	g_return_if_fail(AI_IS_CLI_CLIENT(client));

	task = g_task_new(client, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_cli_client_list_native_sessions_async);
	reader = reader_for(G_OBJECT_TYPE_NAME(client));

	if (reader == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		                        "%s keeps no readable session transcript",
		                        ai_provider_get_name(AI_PROVIDER(client)));
		return;
	}

	job = g_new0(ListJob, 1);
	job->reader = reader;
	job->root = reader_root(reader, client);
	job->directory = g_strdup(directory);
	job->limit = limit;
	g_task_set_task_data(task, job, list_job_free);
	g_task_run_in_thread(task, list_thread);
}

/**
 * ai_cli_client_list_native_sessions_finish:
 * @client: an #AiCliClient
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type AiNativeSessionInfo): the sessions
 */
GList *
ai_cli_client_list_native_sessions_finish(
	AiCliClient   *client,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, client), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * ai_native_session_info_get_provider:
 * @self: an #AiNativeSessionInfo
 *
 * Returns: (transfer none): the canonical provider name
 */
const gchar *
ai_native_session_info_get_provider(AiNativeSessionInfo *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION_INFO(self), NULL);

	return self->provider;
}

/**
 * ai_native_session_info_get_session_id:
 * @self: an #AiNativeSessionInfo
 *
 * Returns: (transfer none): the id the CLI resumes it by
 */
const gchar *
ai_native_session_info_get_session_id(AiNativeSessionInfo *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION_INFO(self), NULL);

	return self->session_id;
}

/**
 * ai_native_session_info_get_path:
 * @self: an #AiNativeSessionInfo
 *
 * Returns: (transfer none): the file that holds it
 */
const gchar *
ai_native_session_info_get_path(AiNativeSessionInfo *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION_INFO(self), NULL);

	return self->path;
}

/**
 * ai_native_session_info_get_directory:
 * @self: an #AiNativeSessionInfo
 *
 * Returns: (transfer none) (nullable): the project it ran in, or %NULL when
 *   the store does not say
 */
const gchar *
ai_native_session_info_get_directory(AiNativeSessionInfo *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION_INFO(self), NULL);

	return self->directory;
}

/**
 * ai_native_session_info_get_title:
 * @self: an #AiNativeSessionInfo
 *
 * Returns: (transfer none) (nullable): the CLI's title, or the first line of
 *   the first prompt
 */
const gchar *
ai_native_session_info_get_title(AiNativeSessionInfo *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION_INFO(self), NULL);

	return self->title;
}

/**
 * ai_native_session_info_get_updated:
 * @self: an #AiNativeSessionInfo
 *
 * Returns: when it last changed, in microseconds since the epoch
 */
gint64
ai_native_session_info_get_updated(AiNativeSessionInfo *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION_INFO(self), 0);

	return self->updated;
}

/**
 * ai_native_session_info_get_size:
 * @self: an #AiNativeSessionInfo
 *
 * Returns: the transcript's size in bytes, or 0 where sessions share a file
 */
guint64
ai_native_session_info_get_size(AiNativeSessionInfo *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION_INFO(self), 0);

	return self->size;
}

/**
 * ai_native_session_info_read:
 * @self: an #AiNativeSessionInfo
 * @error: return location for a #GError
 *
 * Reads the session @self names. Reads a file, so not on a main loop.
 *
 * Returns: (transfer full) (nullable): the session, or %NULL on error
 */
AiNativeSession *
ai_native_session_info_read(
	AiNativeSessionInfo  *self,
	GError              **error
){
	g_return_val_if_fail(AI_IS_NATIVE_SESSION_INFO(self), NULL);

	return ai_native_session_read_file(self->provider, self->path,
	                                   self->session_id, error);
}

/* The locator for a store with no faster way in: what the list finds for
 * this project, or the pinned id wherever it is. */
static gchar *
locate_listed(AiCliClient *client, const NativeReader *reader, gchar **out_id)
{
	g_autofree gchar *root = reader_root(reader, client);
	g_autofree gchar *cwd = client_cwd(client);
	const gchar      *wanted = ai_cli_client_get_session_id(client);
	GList            *list;
	gchar            *path = NULL;

	if (wanted != NULL && wanted[0] == '\0')
	{
		wanted = NULL;
	}

	list = list_with(reader, root, cwd, wanted, 1, NULL, NULL);

	if (list != NULL)
	{
		AiNativeSessionInfo *info = list->data;

		path = g_strdup(info->path);
		*out_id = g_strdup(info->session_id);
		g_list_free_full(list, g_object_unref);
	}

	return path;
}

/**
 * ai_cli_client_read_native_session:
 * @client: an #AiCliClient
 * @error: return location for a #GError
 *
 * Finds and reads @client's own session transcript.
 *
 * The transcript is located from the client's working directory,
 * `session-id` and environment --- the same three things the wrapped
 * program itself used to choose the file --- so a client configured to
 * run somewhere reads the history it made there.  With no `session-id`
 * set, the most recently modified transcript for that directory is used,
 * which is the one `--continue` would have resumed.
 *
 * Fails with %AI_ERROR_NOT_SUPPORTED for a provider whose store this
 * library cannot read, and with %AI_ERROR_CLI_NOT_FOUND when there is no
 * transcript yet --- a first turn that has not run is not an error
 * condition callers should log loudly.
 *
 * Returns: (transfer full) (nullable): the session, or %NULL on error
 */
AiNativeSession *
ai_cli_client_read_native_session(
	AiCliClient  *client,
	GError      **error
){
	const NativeReader *reader;
	g_autofree gchar   *path = NULL;
	g_autofree gchar   *id = NULL;

	g_return_val_if_fail(AI_IS_CLI_CLIENT(client), NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	reader = reader_for(G_OBJECT_TYPE_NAME(client));

	if (reader == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		            "%s keeps no readable session transcript",
		            ai_provider_get_name(AI_PROVIDER(client)));
		return NULL;
	}

	if (g_str_has_prefix(reader->provider, "claude"))
	{
		path = locate_claude(client, &id);
	}
	else if (g_str_equal(reader->provider, "codex-cli")
	         && ai_cli_client_get_session_id(client) != NULL
	         && ai_cli_client_get_session_id(client)[0] != '\0')
	{
		path = locate_codex(client, &id);
	}
	else if (g_str_equal(reader->provider, "grok-build"))
	{
		path = locate_grok(client, &id);
	}
	else
	{
		path = locate_listed(client, reader, &id);
	}

	if (path == NULL || !g_file_test(path, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND,
		            "no %s session transcript for this directory",
		            reader->provider);
		return NULL;
	}

	return ai_native_session_read_file(reader->provider, path, id, error);
}

/* ================================================================
 * Accessors and projection
 * ================================================================ */

/**
 * ai_native_session_get_provider:
 * @self: an #AiNativeSession
 *
 * Returns: (transfer none): the provider the transcript came from
 */
const gchar *
ai_native_session_get_provider(AiNativeSession *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), NULL);

	return self->provider;
}

/**
 * ai_native_session_get_session_id:
 * @self: an #AiNativeSession
 *
 * Returns: (transfer none) (nullable): the native session id, if known
 */
const gchar *
ai_native_session_get_session_id(AiNativeSession *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), NULL);

	return self->session_id;
}

/**
 * ai_native_session_get_path:
 * @self: an #AiNativeSession
 *
 * Returns: (transfer none): the file the history was read from
 */
const gchar *
ai_native_session_get_path(AiNativeSession *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), NULL);

	return self->path;
}

/**
 * ai_native_session_get_kind:
 * @self: an #AiNativeSession
 *
 * Returns: how the store was held
 */
AiNativeSessionKind
ai_native_session_get_kind(AiNativeSession *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self),
	                     AI_NATIVE_SESSION_UNSUPPORTED);

	return self->kind;
}

/**
 * ai_native_session_get_messages:
 * @self: an #AiNativeSession
 *
 * The history since the last compaction, oldest first.
 *
 * Returns: (transfer none) (element-type AiMessage): the messages
 */
GList *
ai_native_session_get_messages(AiNativeSession *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), NULL);

	return self->messages;
}

/**
 * ai_native_session_get_compacted:
 * @self: an #AiNativeSession
 *
 * Whether a compaction boundary was found and used as the start.
 *
 * %FALSE means the whole transcript was taken, which is what a session
 * that has never been compacted should yield --- not an error, and not
 * an empty result.
 *
 * Returns: %TRUE if the history starts at a compaction boundary
 */
gboolean
ai_native_session_get_compacted(AiNativeSession *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), FALSE);

	return self->compacted;
}

/**
 * ai_native_session_get_dropped:
 * @self: an #AiNativeSession
 *
 * Returns: how many records before the compaction boundary were skipped
 */
guint
ai_native_session_get_dropped(AiNativeSession *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), 0);

	return self->dropped;
}

/**
 * ai_native_session_to_context_text:
 * @self: an #AiNativeSession
 * @max_bytes: a byte ceiling for the result, or 0 for no limit
 *
 * Renders the whole history as labelled text for a system prompt.
 *
 * Equivalent to ai_native_session_to_context_text_full() with no
 * exclusions.
 *
 * Returns: (transfer full) (nullable): the digest, or %NULL if empty
 */
gchar *
ai_native_session_to_context_text(
	AiNativeSession *self,
	gsize            max_bytes
){
	return ai_native_session_to_context_text_full(self, NULL, max_bytes);
}

/*
 * message_key: the identity used to recognise a message already held.
 *
 * Role and text, because that is all a caller's portable history and a
 * native transcript reliably share: ids, timestamps and block structure
 * differ between the two records of the same exchange.
 */
static gchar *
message_key(AiMessage *message)
{
	g_autofree gchar *text = ai_message_get_text(message);

	return g_strdup_printf("%d\n%s", (gint)ai_message_get_role(message),
	                       text != NULL ? text : "");
}

/**
 * ai_native_session_to_context_text_full:
 * @self: an #AiNativeSession
 * @exclude: (nullable) (element-type AiMessage): history the caller already has
 * @max_bytes: a byte ceiling for the result, or 0 for no limit
 *
 * Renders the history as labelled text for a system prompt.
 *
 * Any message matching one in @exclude by role and text is left out. A
 * caller that already holds part of this conversation as portable
 * #AiMessage history would otherwise send it twice --- once as messages
 * and once inside the digest --- which reads to the model as the user
 * having asked the same thing twice.  What survives the filter is
 * exactly the part the caller never saw: the CLI's own tool calls, and
 * any backlog from a session it resumed.
 *
 * When the rendering exceeds @max_bytes the *oldest* messages are
 * dropped, not the newest, and a marker says so.  Recency is what a
 * continuing conversation needs; a digest trimmed from the other end
 * would preserve the opening pleasantries and lose the thing just being
 * worked on.  The cut is always at a message boundary, so the result
 * never ends mid-exchange.
 *
 * Returns: (transfer full) (nullable): the digest, or %NULL if empty
 */
gchar *
ai_native_session_to_context_text_full(
	AiNativeSession *self,
	GList           *exclude,
	gsize            max_bytes
){
	g_autoptr(GPtrArray) rendered = NULL;
	g_autoptr(GHashTable) known = NULL;
	g_autoptr(GString)   out = NULL;
	GList               *iter;
	gsize                total = 0;
	guint                first = 0;
	guint                i;

	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), NULL);

	if (self->messages == NULL)
	{
		return NULL;
	}

	known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (iter = exclude; iter != NULL; iter = iter->next)
	{
		if (AI_IS_MESSAGE(iter->data))
		{
			g_hash_table_add(known, message_key(AI_MESSAGE(iter->data)));
		}
	}

	rendered = g_ptr_array_new_with_free_func(g_free);

	for (iter = self->messages; iter != NULL; iter = iter->next)
	{
		AiMessage        *message = AI_MESSAGE(iter->data);
		g_autofree gchar *text = ai_message_get_text(message);
		g_autofree gchar *key = NULL;
		const gchar      *label;

		if (text == NULL || text[0] == '\0')
		{
			continue;
		}

		key = message_key(message);

		if (g_hash_table_contains(known, key))
		{
			continue;
		}

		switch (ai_message_get_role(message))
		{
			case AI_ROLE_USER:
				label = "User";
				break;
			case AI_ROLE_ASSISTANT:
				label = "Assistant";
				break;
			default:
				label = "System";
				break;
		}

		g_ptr_array_add(rendered, g_strdup_printf("%s: %s", label, text));
	}

	if (rendered->len == 0)
	{
		return NULL;
	}

	/*
	 * Size the tail first, then render it.  Building the whole string and
	 * cutting it afterwards would mean allocating the very thing the
	 * limit exists to avoid.
	 */
	if (max_bytes > 0)
	{
		for (i = rendered->len; i > 0; i--)
		{
			gsize size = strlen(g_ptr_array_index(rendered, i - 1)) + 2;

			if (total + size > max_bytes && i < rendered->len)
			{
				first = i;
				break;
			}

			total += size;
		}
	}

	out = g_string_new(NULL);
	g_string_append_printf(out,
		"The following is the conversation so far, carried over from the "
		"%s CLI session%s%s. It is a text projection of that session's own "
		"transcript: tool calls and their results are labelled rather than "
		"replayed as native tool events. Continue this conversation.\n\n",
		self->provider,
		self->session_id != NULL ? " " : "",
		self->session_id != NULL ? self->session_id : "");

	if (self->results_missing)
	{
		g_string_append(out,
			"[That CLI's transcript names its tool calls but not their "
			"results.]\n\n");
	}

	if (self->compacted)
	{
		g_string_append(out,
			"[Earlier turns were compacted away by that CLI and are "
			"unavailable.]\n\n");
	}

	if (first > 0)
	{
		g_string_append_printf(out,
			"[%u earlier message%s omitted to fit the context limit.]\n\n",
			first, first == 1 ? "" : "s");
	}

	for (i = first; i < rendered->len; i++)
	{
		g_string_append(out, g_ptr_array_index(rendered, i));
		g_string_append(out, "\n\n");
	}

	return g_strdup(out->str);
}

/**
 * ai_native_session_get_n_items:
 * @self: an #AiNativeSession
 *
 * How many things happened in the session.
 *
 * The messages are a text projection for another model; the items are the
 * same history with each tool call and each result as itself, which is what
 * a frontend draws and a thread store keeps.
 *
 * Returns: the number of items
 */
guint
ai_native_session_get_n_items(AiNativeSession *self)
{
	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), 0);

	return self->items->len;
}

/**
 * ai_native_session_get_item:
 * @self: an #AiNativeSession
 * @index_: which item, from 0
 * @out_kind: (out) (optional): what it is
 * @out_text: (out) (optional) (transfer none) (nullable): the prose, a
 *   call's arguments as JSON, or a result's output
 * @out_name: (out) (optional) (transfer none) (nullable): the tool's name
 * @out_id: (out) (optional) (transfer none) (nullable): the call's id
 * @out_time_us: (out) (optional): when, in microseconds since the epoch,
 *   or 0 when the transcript does not say
 * @out_is_error: (out) (optional): whether a result was a failure
 *
 * Reads one item. Borrowed strings live as long as @self.
 *
 * Returns: %TRUE if there is an item at @index_
 */
gboolean
ai_native_session_get_item(
	AiNativeSession   *self,
	guint              index_,
	AiNativeItemKind  *out_kind,
	const gchar      **out_text,
	const gchar      **out_name,
	const gchar      **out_id,
	gint64            *out_time_us,
	gboolean          *out_is_error
){
	NativeItem *item;

	g_return_val_if_fail(AI_IS_NATIVE_SESSION(self), FALSE);

	if (index_ >= self->items->len)
	{
		return FALSE;
	}

	item = g_ptr_array_index(self->items, index_);

	if (out_kind != NULL)
		*out_kind = item->kind;
	if (out_text != NULL)
		*out_text = item->text;
	if (out_name != NULL)
		*out_name = item->name;
	if (out_id != NULL)
		*out_id = item->id;
	if (out_time_us != NULL)
		*out_time_us = item->time_us;
	if (out_is_error != NULL)
		*out_is_error = item->is_error;

	return TRUE;
}
