/*
 * ai-conversation-history.c - The history between turns
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What happens to a conversation's history when no turn is running: how
 * full the context is, replacing older turns with a summary, taking turns
 * back, putting a saved history in place, and what is done with a turn that
 * is over.
 *
 * Two lists are kept apart on purpose.  The transcript is what was said and
 * is never shortened by a compaction.  The messages are what the model is
 * sent.  A turn is found in both through the block that shows it, which
 * holds its message; that stays right whatever is taken out of either.
 */

#include "config.h"

#include <string.h>

#include "convenience/ai-provider-factory.h"
#include "convenience/ai-tool-executor-private.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-client.h"
#include "core/ai-error.h"
#include "core/ai-provider.h"
#include "core/ai-streamable.h"
#include "model/ai-document-content.h"
#include "model/ai-image-content.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-result.h"
#include "model/ai-tool-use.h"
#include "providers/ai-claude-client.h"
#include "view/ai-conversation-private.h"

/* Text is about four bytes a token; half a picture's most is as good a
 * guess as any.  https://platform.claude.com/docs/en/build-with-claude/vision */
#define BYTES_PER_TOKEN      4
#define IMAGE_TOKENS         1000

#define SUMMARY_MIN_TOKENS   4096
#define SUMMARY_TRIES        4
/* Before the cache is gone: the request has to have begun by then. */
#define IDLE_MARGIN_SECONDS  45

#define SEARCH_SCAN_MAX      (4 * 1024 * 1024)
#define SEARCH_LIMIT_MAX     20
#define SEARCH_QUERY_MAX     512
#define READ_MAX             (16 * 1024)

static const gchar SUMMARY_MARK[] = "[Summary of the conversation so far]";
static const gchar SUMMARY_ACK[] = "Understood. I will go on from this summary.";

static const gchar SUMMARY_PROMPT[] =
	"Stop working on the task for this one reply. The conversation is getting long, so its older "
	"part will be replaced with a summary that you write now. You will go on from that summary "
	"without seeing the original, so write down what you need:\n"
	"\n"
	"- what was asked for, in the person's own words where the wording matters, and every "
	"constraint or preference stated;\n"
	"- what was decided and why, and what was tried and did not work;\n"
	"- the state of the work: files read or changed with their paths, commands and their results, "
	"names, numbers, errors word for word;\n"
	"- what is unfinished, and the next step.\n"
	"\n"
	"Be exact and leave out pleasantries. Do not call any tool, and do not continue the task. "
	"Reply with the summary only.";

#define DEFINE_ENUM(function, TypeName, values)                              \
GType                                                                        \
function(void)                                                               \
{                                                                            \
	static gsize type_id = 0;                                                \
	if (g_once_init_enter(&type_id))                                         \
		g_once_init_leave(&type_id, g_enum_register_static(TypeName, values)); \
	return type_id;                                                          \
}

static const GEnumValue compact_values[] = {
	{ AI_COMPACT_NONE, "AI_COMPACT_NONE", "none" },
	{ AI_COMPACT_NATIVE, "AI_COMPACT_NATIVE", "native" },
	{ AI_COMPACT_SUMMARY, "AI_COMPACT_SUMMARY", "summary" },
	{ 0, NULL, NULL }
};

static const GEnumValue rewind_values[] = {
	{ AI_REWIND_NONE, "AI_REWIND_NONE", "none" },
	{ AI_REWIND_HISTORY, "AI_REWIND_HISTORY", "history" },
	{ AI_REWIND_NATIVE, "AI_REWIND_NATIVE", "native" },
	{ AI_REWIND_FRESH, "AI_REWIND_FRESH", "fresh" },
	{ 0, NULL, NULL }
};

static const GEnumValue change_values[] = {
	{ AI_HISTORY_RESTORED, "AI_HISTORY_RESTORED", "restored" },
	{ AI_HISTORY_COMPACTED, "AI_HISTORY_COMPACTED", "compacted" },
	{ AI_HISTORY_UNCOMPACTED, "AI_HISTORY_UNCOMPACTED", "uncompacted" },
	{ AI_HISTORY_REWOUND, "AI_HISTORY_REWOUND", "rewound" },
	{ AI_HISTORY_CLEARED, "AI_HISTORY_CLEARED", "cleared" },
	{ 0, NULL, NULL }
};

DEFINE_ENUM(ai_compact_method_get_type, "AiCompactMethod", compact_values)
DEFINE_ENUM(ai_rewind_method_get_type, "AiRewindMethod", rewind_values)
DEFINE_ENUM(ai_history_change_get_type, "AiHistoryChange", change_values)


enum
{
	PROP_COMPACT_AT = 200,
	PROP_COMPACT_IDLE,
	PROP_COMPACT_IDLE_FLOOR,
	PROP_COMPACT_KEEP_TURNS,
	PROP_CACHE_LIFETIME,
	PROP_PINNED_FACTS,
	PROP_HISTORY_TOOLS,
	PROP_SUGGEST_PROMPTS,
	PROP_SUGGESTED_PROMPT
};

enum { SIGNAL_HISTORY_CHANGED, SIGNAL_HOLD_COMPACTION, N_SIGNALS };
static guint signals[N_SIGNALS];

static GQuark
turn_message_quark(void)
{
	return g_quark_from_static_string("ai-conversation-turn-message");
}

static GQuark
turn_point_quark(void)
{
	return g_quark_from_static_string("ai-conversation-turn-point");
}

static GQuark
number_quark(void)
{
	return g_quark_from_static_string("ai-conversation-message-number");
}

static void
history_changed(AiConversation *self, AiHistoryChange change)
{
	g_signal_emit(self, signals[SIGNAL_HISTORY_CHANGED], 0, change);
}

/* ----------------------------------------------------------------
 * Counting
 * ---------------------------------------------------------------- */

static gint64
text_tokens(const gchar *text)
{
	return text != NULL ? (gint64)((strlen(text) + BYTES_PER_TOKEN - 1) / BYTES_PER_TOKEN) : 0;
}

static gint64
message_tokens(AiMessage *message)
{
	gint64 total = 4;
	GList *l;

	for (l = ai_message_get_content_blocks(message); l != NULL; l = l->next)
	{
		gpointer block = l->data;

		if (AI_IS_TEXT_CONTENT(block))
			total += text_tokens(ai_text_content_get_text(block));
		else if (AI_IS_TOOL_RESULT(block))
			total += text_tokens(ai_tool_result_get_content(block));
		else if (AI_IS_TOOL_USE(block))
		{
			JsonNode *input = ai_tool_use_get_input(block);
			g_autofree gchar *json = input != NULL ? json_to_string(input, FALSE) : NULL;

			total += text_tokens(ai_tool_use_get_name(block)) + text_tokens(json);
		}
		else if (AI_IS_IMAGE_CONTENT(block))
			total += IMAGE_TOKENS;
		else if (AI_IS_DOCUMENT_CONTENT(block))
		{
			GBytes *bytes = ai_document_content_get_bytes(block);

			/* A PDF's size says little, and a page is a picture at least. */
			total += ai_document_content_is_text(block) && bytes != NULL
				? (gint64)(g_bytes_get_size(bytes) / BYTES_PER_TOKEN) : IMAGE_TOKENS;
		}
	}
	return total;
}

/* Everything that would be sent: history, prompt and tools. */
static gint64
estimate_context(AiConversation *self)
{
	g_autofree gchar *prompt = ai_conversation_dup_effective_prompt_internal(self);
	gint64 total = text_tokens(prompt);
	GList *l;

	for (l = self->messages; l != NULL; l = l->next)
		total += message_tokens(l->data);
	if (self->local_tools)
		for (l = ai_tool_executor_get_tools(self->executor); l != NULL; l = l->next)
			total += text_tokens(ai_tool_get_name(l->data)) +
			         text_tokens(ai_tool_get_description(l->data)) + 50;
	return total;
}

static const gchar *
provider_model(GObject *provider)
{
	if (AI_IS_CLI_CLIENT(provider))
		return ai_cli_client_get_model(AI_CLI_CLIENT(provider));
	if (AI_IS_CLIENT(provider))
		return ai_client_get_model(AI_CLIENT(provider));
	return NULL;
}

static void
refresh_window(AiConversation *self)
{
	g_autofree gchar *name = NULL;
	gint64 window;

	if (self->provider == NULL ||
	    ai_context_meter_get_window_source(self->meter) == AI_CONTEXT_SOURCE_HOST)
		return;
	if (self->catalog == NULL)
		self->catalog = ai_model_catalog_new();
	/* A provider of the application's own may have no name. */
	if (AI_IS_PROVIDER(self->provider) &&
	    AI_PROVIDER_GET_IFACE(self->provider)->get_provider_type != NULL)
		name = ai_provider_factory_dup_name(self->provider);
	if (name == NULL)
	{
		ai_context_meter_set_window(self->meter, -1, AI_CONTEXT_SOURCE_UNKNOWN);
		return;
	}
	window = ai_model_catalog_get_context_window(self->catalog, name,
	                                             provider_model(self->provider));
	ai_context_meter_set_window(self->meter, window, AI_CONTEXT_SOURCE_CATALOG);
}

/*
 * The history is not what the last request had.  For an API it can be
 * counted; a wrapped program adds a prompt, tools and files of its own that
 * nobody here sees, so for it there is no number until its next turn.
 */
static void
refresh_tokens(AiConversation *self)
{
	if (AI_IS_CLI_CLIENT(self->provider))
		ai_context_meter_set_tokens(self->meter, -1, AI_CONTEXT_SOURCE_UNKNOWN);
	else
		ai_context_meter_set_tokens(self->meter, estimate_context(self),
		                            AI_CONTEXT_SOURCE_ESTIMATE);
}

/*
 * What is in the context after this, or -1.
 *
 * A provider that says it itself is believed.  Otherwise the sum of a
 * request's input and output is the conversation so far, as long as it was
 * one request: an API reports each, a wrapped program a whole turn, which is
 * one request only when it called no tool.  prompt_tokens (OpenAI, xAI),
 * promptTokenCount (Gemini), prompt_eval_count (Ollama) and input_tokens
 * (Codex) include what came from a cache:
 *   https://platform.openai.com/docs/guides/prompt-caching
 *   https://ai.google.dev/api/generate-content#UsageMetadata
 * Anthropic's leaves it out, and claude's clients say the whole themselves.
 */
static gint64
usage_context(AiConversation *self, AiUsage *usage)
{
	gint64 said = ai_usage_get_context_tokens(usage);

	if (said >= 0)
		return said;
	if (AI_IS_CLI_CLIENT(self->provider))
	{
		GType tmux = g_type_from_name("AiClaudeTmuxClient");

		if (self->turn_tools > 0 || (tmux != 0 &&
		    g_type_is_a(G_OBJECT_TYPE(self->provider), tmux)))
			return -1;
	}
	said = (gint64)MAX(ai_usage_get_input_tokens(usage), 0) +
	       MAX(ai_usage_get_output_tokens(usage), 0);
	return said > 0 ? said : -1;
}

static gint
add_count(gint a, gint b)
{
	if (a < 0 && b < 0)
		return -1;
	a = MAX(a, 0);
	b = MAX(b, 0);
	return a > G_MAXINT - b ? G_MAXINT : a + b;
}

void
ai_conversation_history_note_usage(
	AiConversation *self,
	AiUsage        *usage,
	gint64          cost_micros
){
	AiUsage *sum;
	gint64 tokens;

	if (usage == NULL)
		return;

	if (self->turn_usage == NULL)
		self->turn_cost = 0;
	sum = ai_usage_new(
		add_count(self->turn_usage != NULL ? ai_usage_get_input_tokens(self->turn_usage) : 0,
		          ai_usage_get_input_tokens(usage)),
		add_count(self->turn_usage != NULL ? ai_usage_get_output_tokens(self->turn_usage) : 0,
		          ai_usage_get_output_tokens(usage)));
	ai_usage_set_cache_tokens(sum,
		add_count(self->turn_usage != NULL ? ai_usage_get_cache_read_tokens(self->turn_usage) : -1,
		          ai_usage_get_cache_read_tokens(usage)),
		add_count(self->turn_usage != NULL ? ai_usage_get_cache_write_tokens(self->turn_usage) : -1,
		          ai_usage_get_cache_write_tokens(usage)));
	g_clear_pointer(&self->turn_usage, ai_usage_free);
	self->turn_usage = sum;
	self->turn_cost = cost_micros < 0 || self->turn_cost < 0 ? -1
		: self->turn_cost > G_MAXINT64 - cost_micros ? G_MAXINT64
		: self->turn_cost + cost_micros;

	/* A summary's own request is not what the next turn is sent. */
	if (self->compaction != NULL)
		return;

	if (ai_usage_get_context_window(usage) > 0 &&
	    ai_context_meter_get_window_source(self->meter) != AI_CONTEXT_SOURCE_HOST)
		ai_context_meter_set_window(self->meter, ai_usage_get_context_window(usage),
		                            AI_CONTEXT_SOURCE_PROVIDER);
	tokens = usage_context(self, usage);
	if (tokens >= 0)
	{
		self->context_said = TRUE;
		ai_context_meter_set_tokens(self->meter, tokens, AI_CONTEXT_SOURCE_PROVIDER);
	}
}

/* ----------------------------------------------------------------
 * Which message begins a turn
 * ---------------------------------------------------------------- */

static gboolean
message_is_summary(AiMessage *message)
{
	GList *l = ai_message_get_content_blocks(message);

	return l != NULL && AI_IS_TEXT_CONTENT(l->data) &&
	       ai_text_content_get_text(l->data) != NULL &&
	       (g_str_has_prefix(ai_text_content_get_text(l->data), SUMMARY_MARK) ||
	        g_str_equal(ai_text_content_get_text(l->data), SUMMARY_ACK));
}

/* A person's message, and not the results of tools, which an API is sent in
 * the same role. */
static gboolean
message_begins_turn(AiMessage *message)
{
	GList *l;

	if (ai_message_get_role(message) != AI_ROLE_USER || message_is_summary(message))
		return FALSE;
	for (l = ai_message_get_content_blocks(message); l != NULL; l = l->next)
		if (!AI_IS_TOOL_RESULT(l->data))
			return TRUE;
	return FALSE;
}

static AiMessage *
block_message(AiViewBlock *block)
{
	return g_object_get_qdata(G_OBJECT(block), turn_message_quark());
}

/* What a wrapped program's session was when a turn began. */
typedef struct
{
	gpointer  provider;	/* compared, never used */
	gchar    *session;
	gchar    *message;
} TurnPoint;

static void
turn_point_free(gpointer data)
{
	TurnPoint *point = data;

	g_free(point->session);
	g_free(point->message);
	g_free(point);
}

static gboolean
has_property(GObject *object, const gchar *name)
{
	return object != NULL &&
	       g_object_class_find_property(G_OBJECT_GET_CLASS(object), name) != NULL;
}

/* Messages that are of no more use to an undo. */
static void
forget_undo(AiConversation *self)
{
	self->undo_ready = FALSE;
	g_clear_list(&self->undo_messages, g_object_unref);
	g_clear_pointer(&self->undo_session, g_free);
}

static void
stop_idle(AiConversation *self)
{
	if (self->idle_source != NULL)
	{
		g_source_destroy(self->idle_source);
		g_clear_pointer(&self->idle_source, g_source_unref);
	}
}

static void
set_suggestion(AiConversation *self, const gchar *text)
{
	if (self->suggest_cancel != NULL)
	{
		g_cancellable_cancel(self->suggest_cancel);
		g_clear_object(&self->suggest_cancel);
	}
	if (g_strcmp0(self->suggested_prompt, text) == 0)
		return;
	g_free(self->suggested_prompt);
	self->suggested_prompt = g_strdup(text);
	g_object_notify(G_OBJECT(self), "suggested-prompt");
}

void
ai_conversation_history_turn_begins(
	AiConversation *self,
	AiViewBlock    *block,
	AiMessage      *message
){
	stop_idle(self);
	forget_undo(self);
	set_suggestion(self, NULL);
	self->turn_tools = 0;
	self->context_said = FALSE;
	g_clear_pointer(&self->turn_usage, ai_usage_free);

	g_object_set_qdata_full(G_OBJECT(block), turn_message_quark(),
	                        g_object_ref(message), g_object_unref);
	if (AI_IS_CLI_CLIENT(self->provider))
	{
		TurnPoint *point = g_new0(TurnPoint, 1);

		point->provider = self->provider;
		point->session = g_strdup(
			ai_cli_client_get_session_id(AI_CLI_CLIENT(self->provider)));
		if (has_property(self->provider, "last-message-id") && !self->fork_pending)
			g_object_get(self->provider, "last-message-id", &point->message, NULL);
		g_object_set_qdata_full(G_OBJECT(block), turn_point_quark(), point,
		                        turn_point_free);
	}
}

/* ----------------------------------------------------------------
 * Compaction
 * ---------------------------------------------------------------- */

typedef void (*CompactDone) (AiConversation *self,
                             const gchar    *message,
                             GError         *error);

typedef struct _AiCompaction
{
	AiConversation  *self;		/* owned */
	AiCompactMethod  method;
	gchar           *instructions;
	GList           *tail;		/* AiMessage: waiting to be sent, not part of it */
	guint            n_old;		/* messages to be summarised */
	guint            skip;		/* of them, left out of the request: too long */
	guint            tries;
	GList           *request;
	gint64           tokens;	/* the meter before it */
	AiContextSource  source;
	gchar           *session;
	gulong           boundary_id;
	gboolean         boundary;
	gboolean         abandoned;	/* the history was cleared under it */
	CompactDone      done;
} AiCompaction;

static void
compaction_free(AiCompaction *c)
{
	if (c->boundary_id != 0)
		g_signal_handler_disconnect(c->self->provider, c->boundary_id);
	g_clear_list(&c->request, g_object_unref);
	g_clear_list(&c->tail, g_object_unref);
	g_free(c->instructions);
	g_free(c->session);
	g_object_unref(c->self);
	g_free(c);
}

/* Only Claude Code says that /compact works without a terminal:
 * https://code.claude.com/docs/en/agent-sdk/slash-commands */
static gboolean
compacts_natively(GObject *provider)
{
	GType type = g_type_from_name("AiClaudeCodeClient");
	gboolean no_commands = FALSE;

	if (type == 0 || !g_type_is_a(G_OBJECT_TYPE(provider), type))
		return FALSE;
	g_object_get(provider, "disable-slash-commands", &no_commands, NULL);
	return !no_commands && !ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(provider));
}

/* Where the newest @keep turns of @messages begin. */
static guint
kept_from(GList *messages, guint keep)
{
	GList *l;
	guint index = g_list_length(messages);
	guint from = index;

	for (l = g_list_last(messages); l != NULL && keep > 0; l = l->prev)
	{
		index--;
		if (message_begins_turn(l->data))
		{
			from = index;
			keep--;
		}
	}
	return from;
}

static guint
count_turns(GList *messages)
{
	guint n = 0;

	for (; messages != NULL; messages = messages->next)
		n += message_begins_turn(messages->data) ? 1 : 0;
	return n;
}

/* The same, keeping fewer when the newest turns alone are half a window:
 * a summary of the rest would free nothing. */
static guint
compact_boundary(AiConversation *self, GList *messages)
{
	guint keep = self->compact_keep_turns;
	gint64 window = ai_context_meter_get_window(self->meter);

	for (;; keep--)
	{
		guint from = kept_from(messages, keep);
		gint64 tokens = 0;
		GList *l;

		for (l = g_list_nth(messages, from); l != NULL; l = l->next)
			tokens += message_tokens(l->data);
		if (keep == 0 || window <= 0 || tokens < window / 2)
			return from;
	}
}

/**
 * ai_conversation_get_compact_method:
 * @self: an #AiConversation
 * @reason: (out) (optional) (nullable) (transfer full): why it cannot, as a
 *   sentence for the person
 *
 * Claude Code compacts its own session. Any other provider's model is asked
 * for a summary: a wrapped program then starts a new session from it, which
 * has the summary and not what the program itself remembered.
 *
 * Returns: how the history would be compacted now
 *
 * Since: 0.33.0
 */
AiCompactMethod
ai_conversation_get_compact_method(
	AiConversation  *self,
	gchar          **reason
){
	const gchar *why = NULL;
	AiCompactMethod method = AI_COMPACT_NONE;

	g_return_val_if_fail(AI_IS_CONVERSATION(self), AI_COMPACT_NONE);

	if (reason != NULL)
		*reason = NULL;
	if (AI_IS_CLI_CLIENT(self->provider) &&
	    ai_cli_client_get_session_id(AI_CLI_CLIENT(self->provider)) == NULL)
		why = "There is no session to compact yet.";
	else if (AI_IS_CLI_CLIENT(self->provider) && compacts_natively(self->provider))
		method = AI_COMPACT_NATIVE;
	else if (compact_boundary(self, self->messages) == 0 || count_turns(self->messages) == 0)
		why = "There is nothing to compact yet: the newest turns are kept as they are.";
	else
		method = AI_COMPACT_SUMMARY;

	if (why != NULL && reason != NULL)
		*reason = g_strdup(why);
	return method;
}

/* What is true whatever a model remembers to write down. */
static void
append_pinned(AiConversation *self, GString *out)
{
	GPtrArray *todos = ai_tool_executor_get_todos(self->executor);
	guint i;

	if (self->pinned_facts != NULL && self->pinned_facts[0] != '\0')
		g_string_append_printf(out, "\n\n[Always keep in mind]\n%s", self->pinned_facts);

	if (self->work_session != NULL)
	{
		g_auto(GStrv) links = ai_work_session_dup_links(self->work_session);

		for (i = 0; links != NULL && links[i] != NULL; i++)
		{
			const gchar *title = ai_work_session_get_link_title(self->work_session, links[i]);

			g_string_append_printf(out, "%s- %s%s%s",
				i == 0 ? "\n\n[Linked work]\n" : "\n", links[i],
				title != NULL && *title != '\0' ? ": " : "",
				title != NULL ? title : "");
		}
	}

	for (i = 0; todos != NULL && i < todos->len; i++)
	{
		AiTodo *todo = g_ptr_array_index(todos, i);

		g_string_append_printf(out, "%s- [%s] %s", i == 0 ? "\n\n[Todo list]\n" : "\n",
			ai_todo_state_to_string(todo->state), todo->content);
	}

	if (self->history_tools && self->local_tools)
		g_string_append(out, "\n\nThe original messages can be looked up with "
		                     "history_search and history_read.");
}

static gchar *
token_words(gint64 tokens, AiContextSource source)
{
	g_autoptr(AiContextMeter) meter = ai_context_meter_new();
	g_autofree gchar *short_text = NULL;

	ai_context_meter_set_tokens(meter, tokens, AI_CONTEXT_SOURCE_PROVIDER);
	short_text = ai_context_meter_dup_short_text(meter);
	return g_strconcat(source == AI_CONTEXT_SOURCE_ESTIMATE ? "about " : "", short_text, NULL);
}

static void
archive_message(AiConversation *self, AiMessage *message)
{
	if (!message_is_summary(message))
		g_ptr_array_add(self->archive, g_object_ref(message));
}

/* The session is the one it was: nothing came of it. */
static void
compact_restore_session(AiConversation *self, const gchar *session)
{
	AiCliClient *cli;

	if (!AI_IS_CLI_CLIENT(self->provider))
		return;
	cli = AI_CLI_CLIENT(self->provider);
	if (ai_cli_client_get_fork_session(cli))
		ai_cli_client_set_fork_session(cli, FALSE);
	if (g_strcmp0(ai_cli_client_get_session_id(cli), session) != 0)
		ai_cli_client_set_session_id(cli, session);
}

static void
compact_end(AiConversation *self, const gchar *message, GError *error)
{
	AiCompaction *c = g_steal_pointer(&self->compaction);
	CompactDone done = c->done;
	g_autoptr(AiConversation) alive = g_object_ref(self);
	GList *l;

	if (error != NULL)
		compact_restore_session(self, c->session);

	/* What was waiting goes back to the end of the history. */
	for (l = c->tail; l != NULL; l = l->next)
		self->messages = g_list_append(self->messages, g_object_ref(l->data));
	compaction_free(c);
	done(self, message, error);
}

/* What an undo needs, until the next turn. */
static void
remember_undo(AiConversation *self)
{
	AiCompaction *c = self->compaction;

	forget_undo(self);
	self->undo_ready = TRUE;
	self->undo_method = c->method;
	self->undo_archive = self->archive->len;
	self->undo_session = g_strdup(c->session);
	self->undo_tokens = c->tokens;
	self->undo_source = c->source;
}

/* The summary stands for the older turns from here on. */
static void
compact_apply_summary(AiConversation *self, const gchar *summary)
{
	AiCompaction *c = self->compaction;
	g_autoptr(GString) text = g_string_new(SUMMARY_MARK);
	g_autofree gchar *line = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	GList *kept;
	GList *l;
	gint64 tokens;

	remember_undo(self);

	g_string_append(text, "\nIt stands for earlier messages that are not shown.\n");
	if (c->skip > 0)
		g_string_append(text, "The very first part was too long to be summarised and is "
		                      "missing from it.\n");
	g_string_append_printf(text, "\n%s", summary);
	append_pinned(self, text);

	for (l = self->messages; l != NULL; l = l->next)
		self->undo_messages = g_list_prepend(self->undo_messages, g_object_ref(l->data));
	self->undo_messages = g_list_reverse(self->undo_messages);

	kept = g_list_nth(self->messages, c->n_old);
	if (kept != NULL && kept->prev != NULL)
	{
		kept->prev->next = NULL;
		kept->prev = NULL;
	}
	for (l = self->messages; l != NULL && l != kept; l = l->next)
		archive_message(self, l->data);
	if (self->messages != kept)
		g_list_free_full(self->messages, g_object_unref);

	/* An answer between, because some APIs want the roles to take turns. */
	kept = g_list_prepend(kept, ai_message_new_assistant(SUMMARY_ACK));
	self->messages = g_list_prepend(kept, ai_message_new_user(text->str));

	if (AI_IS_CLI_CLIENT(self->provider))
	{
		ai_cli_client_set_session_id(AI_CLI_CLIENT(self->provider), NULL);
		if (has_property(self->provider, "continue-session"))
			g_object_set(self->provider, "continue-session", FALSE, NULL);
		ai_cli_client_mark_portable_context(AI_CLI_CLIENT(self->provider));
	}

	tokens = estimate_context(self);
	refresh_tokens(self);
	before = c->tokens >= 0 ? token_words(c->tokens, c->source) : NULL;
	after = token_words(tokens, AI_CONTEXT_SOURCE_ESTIMATE);
	line = before != NULL && !AI_IS_CLI_CLIENT(self->provider)
		? g_strdup_printf("Conversation compacted: %u earlier messages are now a summary "
		                  "(%s tokens before, %s after).", c->n_old, before, after)
		: g_strdup_printf("Conversation compacted: %u earlier messages are now a summary.",
		                  c->n_old);
	ai_conversation_say_internal(self, AI_VIEW_STATUS_INFO, line);
	history_changed(self, AI_HISTORY_COMPACTED);
	compact_end(self, line, NULL);
}

static void compact_request(AiConversation *self);

static gboolean
error_is_too_long(const GError *error)
{
	g_autofree gchar *lower = NULL;

	if (g_error_matches(error, AI_ERROR, AI_ERROR_CONTEXT_LENGTH_EXCEEDED))
		return TRUE;
	/* The status picks the code, and a 400 has none of its own. */
	if (!g_error_matches(error, AI_ERROR, AI_ERROR_INVALID_REQUEST) &&
	    !g_error_matches(error, AI_ERROR, AI_ERROR_NETWORK_ERROR))
		return FALSE;
	lower = g_utf8_strdown(error->message, -1);
	return strstr(lower, "too long") != NULL || strstr(lower, "context length") != NULL ||
	       strstr(lower, "context window") != NULL || strstr(lower, "maximum context") != NULL ||
	       strstr(lower, "token count") != NULL;
}

static void
on_summary(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiConversation *self = user_data;
	AiCompaction *c = self->compaction;
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	response = ai_provider_chat_finish(AI_PROVIDER(source), result, &error);
	if (response != NULL)
	{
		/* Unless an event said it already. */
		if (self->turn_usage == NULL)
			ai_conversation_history_note_usage(self, ai_response_get_usage(response),
			                                   ai_response_get_cost_micros(response));
		text = ai_response_get_text(response);
	}
	if (text != NULL)
		g_strstrip(text);
	if (error == NULL && self->cancellable != NULL)
		g_cancellable_set_error_if_cancelled(self->cancellable, &error);

	if (c->abandoned)
	{
		g_clear_error(&error);
		error = g_error_new_literal(AI_ERROR, AI_ERROR_CANCELLED,
			"the conversation was cleared while it was being compacted");
	}
	if (error == NULL && (text == NULL || *text == '\0'))
		error = g_error_new_literal(AI_ERROR, AI_ERROR_INVALID_RESPONSE,
			"the model wrote no summary; the conversation is as it was");

	if (error != NULL && error_is_too_long(error) && !AI_IS_CLI_CLIENT(source) &&
	    ++c->tries < SUMMARY_TRIES)
	{
		/* The older half of what is left goes unsummarised, from a turn on. */
		guint half = c->skip + (c->n_old - c->skip + 1) / 2;
		GList *l = g_list_nth(self->messages, half);

		while (half < c->n_old && l != NULL && !message_begins_turn(l->data))
		{
			half++;
			l = l->next;
		}
		if (half < c->n_old)
		{
			c->skip = half;
			compact_request(self);
			return;
		}
	}
	if (error != NULL)
		compact_end(self, NULL, g_steal_pointer(&error));
	else
		compact_apply_summary(self, text);
}

/* Cuts both ends off: the unsummarised front, and what is waiting. */
static void
compact_request(AiConversation *self)
{
	AiCompaction *c = self->compaction;
	g_autofree gchar *prompt = ai_conversation_dup_effective_prompt_internal(self);
	g_autoptr(GString) ask = g_string_new(SUMMARY_PROMPT);
	GList *l;

	if (c->instructions != NULL && c->instructions[0] != '\0')
		g_string_append_printf(ask, "\n\nThe person adds: %s", c->instructions);

	g_clear_list(&c->request, g_object_unref);
	/* A wrapped program has the rest in its session. */
	if (!AI_IS_CLI_CLIENT(self->provider))
		for (l = g_list_nth(self->messages, c->skip); l != NULL; l = l->next)
			c->request = g_list_prepend(c->request, g_object_ref(l->data));
	c->request = g_list_reverse(g_list_prepend(c->request, ai_message_new_user(ask->str)));

	/*
	 * The same prompt, tools and messages as a turn has, and the request at
	 * the end: what the provider has cached is then used, which is most of
	 * what this costs.
	 */
	ai_provider_chat_async(AI_PROVIDER(self->provider), c->request, prompt,
		MAX(self->max_tokens, SUMMARY_MIN_TOKENS),
		self->local_tools ? ai_tool_executor_get_tools(self->executor) : NULL,
		self->cancellable, on_summary, self);
}

static void
on_native_boundary(GObject *provider, gint before, gint after, gpointer user_data)
{
	AiConversation *self = user_data;

	(void)provider;
	(void)after;
	if (self->compaction != NULL)
	{
		self->compaction->boundary = TRUE;
		if (before > 0 && self->compaction->tokens < 0)
		{
			self->compaction->tokens = before;
			self->compaction->source = AI_CONTEXT_SOURCE_PROVIDER;
		}
	}
}

/* For a sentence; the same providers may have none. */
static const gchar *
provider_words(GObject *provider)
{
	return AI_PROVIDER_GET_IFACE(provider)->get_name != NULL
		? ai_provider_get_name(AI_PROVIDER(provider)) : "the provider";
}

static void
on_native_compacted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiConversation *self = user_data;
	AiCompaction *c = self->compaction;
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *before = NULL;

	response = AI_IS_STREAMABLE(source)
		? ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result, &error)
		: ai_provider_chat_finish(AI_PROVIDER(source), result, &error);

	if (error == NULL && !c->boundary)
	{
		/* It says why in place of an answer: "Not enough messages to
		 * compact." */
		g_autofree gchar *text = response != NULL ? ai_response_get_text(response) : NULL;

		error = g_error_new(AI_ERROR, AI_ERROR_INVALID_REQUEST, "Nothing was compacted%s%s",
			text != NULL && *text != '\0' ? ": " : ".",
			text != NULL && *text != '\0' ? text : "");
	}
	if (error != NULL)
	{
		compact_end(self, NULL, g_steal_pointer(&error));
		return;
	}

	remember_undo(self);
	/* What is left is known with the next turn. */
	refresh_tokens(self);
	before = c->tokens >= 0 ? token_words(c->tokens, c->source) : NULL;
	line = before != NULL
		? g_strdup_printf("Conversation compacted by %s (%s tokens before).",
		                  provider_words(source), before)
		: g_strdup_printf("Conversation compacted by %s.",
		                  provider_words(source));
	ai_conversation_say_internal(self, AI_VIEW_STATUS_INFO, line);
	history_changed(self, AI_HISTORY_COMPACTED);
	compact_end(self, line, NULL);
}

/* The program's own command, in a copy of its session: the one before it
 * stays whole on disk, which is what makes an undo possible. */
static void
compact_natively(AiConversation *self)
{
	AiCompaction *c = self->compaction;
	AiCliClient *cli = AI_CLI_CLIENT(self->provider);
	g_autofree gchar *command = NULL;

	command = c->instructions != NULL && c->instructions[0] != '\0'
		? g_strconcat("/compact ", c->instructions, NULL) : g_strdup("/compact");
	c->request = g_list_append(NULL, ai_message_new_user(command));
	c->boundary_id = g_signal_connect(cli, "context-compacted",
	                                  G_CALLBACK(on_native_boundary), self);
	if (has_property(G_OBJECT(cli), "resume-session-at"))
		g_object_set(cli, "resume-session-at", NULL, NULL);
	ai_cli_client_set_fork_session(cli, TRUE);

	/* Streamed even when turns are not: a turn with no words is an answer
	 * there, and something to ask again about here. */
	if (AI_IS_STREAMABLE(cli))
		ai_streamable_chat_stream_async(AI_STREAMABLE(cli), c->request, NULL,
			self->max_tokens, NULL, self->cancellable, on_native_compacted, self);
	else
		ai_provider_chat_async(AI_PROVIDER(cli), c->request, NULL,
			self->max_tokens, NULL, self->cancellable, on_native_compacted, self);
}

/* With the conversation marked busy.  @tail: whether the last message is a
 * turn that waits for this. */
static void
compact_start(
	AiConversation  *self,
	AiCompactMethod  method,
	const gchar     *instructions,
	gboolean         tail,
	CompactDone      done
){
	AiCompaction *c = g_new0(AiCompaction, 1);

	c->self = g_object_ref(self);
	c->method = method;
	c->instructions = g_strdup(instructions);
	if (c->instructions != NULL)
		g_strstrip(c->instructions);
	c->tokens = ai_context_meter_get_tokens(self->meter);
	c->source = ai_context_meter_get_tokens_source(self->meter);
	c->done = done;
	if (AI_IS_CLI_CLIENT(self->provider))
		c->session = g_strdup(ai_cli_client_get_session_id(AI_CLI_CLIENT(self->provider)));
	if (tail)
	{
		GList *last = g_list_last(self->messages);

		self->messages = g_list_remove_link(self->messages, last);
		c->tail = last;
	}
	/* A branch made meanwhile takes this much. */
	self->turn_history_length = g_list_length(self->messages);
	c->n_old = compact_boundary(self, self->messages);
	self->compaction = c;
	ai_conversation_set_activity_internal(self, "Compacting the conversation");

	if (method == AI_COMPACT_NATIVE)
		compact_natively(self);
	else
		compact_request(self);
}

static void record_usage(AiConversation *self);

/* ai_conversation_compact_async(), and the idle timer with no task. */
static void
on_compact_done(AiConversation *self, const gchar *message, GError *error)
{
	g_autoptr(GTask) task = g_steal_pointer(&self->compact_task);

	record_usage(self);
	g_clear_object(&self->cancellable);
	ai_conversation_set_activity_internal(self, NULL);
	ai_conversation_set_busy_internal(self, FALSE);
	if (task == NULL)
	{
		if (error != NULL)
			g_debug("idle compaction: %s", error->message);
		g_clear_error(&error);
	}
	else if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, g_strdup(message), g_free);
}

/**
 * ai_conversation_compact_async:
 * @self: an #AiConversation
 * @instructions: (nullable): what the summary should keep, in the person's
 *   words
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is done
 * @user_data: data for @callback
 *
 * Makes room in the context window, in the way
 * ai_conversation_get_compact_method() names.
 *
 * With a summary, the newest #AiConversation:compact-keep-turns turns stay
 * word for word, a turn being a person's message with every call and result
 * that followed, and the summary is given the linked work, the todo list and
 * #AiConversation:pinned-facts whether the model thought of them or not. The
 * transcript stays whole, and says what was done.
 *
 * It is a request of its own, and costs what reading the conversation once
 * costs. The conversation is #AiConversation:busy meanwhile and
 * ai_conversation_cancel() stops it. When it fails everything is as it was.
 *
 * Since: 0.33.0
 */
void
ai_conversation_compact_async(
	AiConversation      *self,
	const gchar         *instructions,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *reason = NULL;
	AiCompactMethod method;

	g_return_if_fail(AI_IS_CONVERSATION(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_conversation_compact_async);
	if (self->busy)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"Wait for the current turn to finish before compacting.");
		return;
	}
	method = ai_conversation_get_compact_method(self, &reason);
	if (method == AI_COMPACT_NONE)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST, "%s", reason);
		return;
	}

	stop_idle(self);
	self->compact_task = g_steal_pointer(&task);
	self->cancellable = cancellable != NULL ? g_object_ref(cancellable) : g_cancellable_new();
	g_clear_pointer(&self->turn_usage, ai_usage_free);
	ai_conversation_set_busy_internal(self, TRUE);
	compact_start(self, method, instructions, FALSE, on_compact_done);
}

/**
 * ai_conversation_compact_finish:
 * @self: an #AiConversation
 * @result: the #GAsyncResult
 * @message: (out) (optional) (nullable) (transfer full): what happened, as
 *   the transcript says it
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether the history was compacted
 *
 * Since: 0.33.0
 */
gboolean
ai_conversation_compact_finish(
	AiConversation  *self,
	GAsyncResult    *result,
	gchar          **message,
	GError         **error
){
	g_autofree gchar *line = NULL;

	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	if (message != NULL)
		*message = NULL;
	line = g_task_propagate_pointer(G_TASK(result), error);
	if (line == NULL)
		return FALSE;
	if (message != NULL)
		*message = g_steal_pointer(&line);
	return TRUE;
}

/**
 * ai_conversation_can_undo_compaction:
 * @self: an #AiConversation
 *
 * Returns: whether the last compaction can still be undone: until the next
 *   turn is sent
 *
 * Since: 0.33.0
 */
gboolean
ai_conversation_can_undo_compaction(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	return self->undo_ready && !self->busy;
}

/**
 * ai_conversation_undo_compaction:
 * @self: an #AiConversation
 * @error: (nullable): return location for a #GError
 *
 * Puts the history, and a wrapped program's session, back as they were.
 *
 * Returns: whether it was undone
 *
 * Since: 0.33.0
 */
gboolean
ai_conversation_undo_compaction(
	AiConversation  *self,
	GError         **error
){
	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	if (!ai_conversation_can_undo_compaction(self))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			self->busy ? "Wait for the current turn to finish first."
			           : "There is no compaction to undo: a turn was sent since, or there was none.");
		return FALSE;
	}

	stop_idle(self);
	if (self->undo_method == AI_COMPACT_SUMMARY)
	{
		g_list_free_full(self->messages, g_object_unref);
		self->messages = g_steal_pointer(&self->undo_messages);
		g_ptr_array_set_size(self->archive, (gint)self->undo_archive);
	}
	compact_restore_session(self, self->undo_session);
	ai_context_meter_set_tokens(self->meter, self->undo_tokens, self->undo_source);
	forget_undo(self);
	ai_conversation_say_internal(self, AI_VIEW_STATUS_INFO,
		"The compaction was undone: the model has the whole conversation again.");
	history_changed(self, AI_HISTORY_UNCOMPACTED);
	return TRUE;
}

/* ---- By itself ---- */

static gboolean
compaction_held(AiConversation *self)
{
	GList *open;
	gboolean hold = FALSE;

	if (self->brigade != NULL && ai_brigade_count_live(self->brigade) > 0)
		return TRUE;
	open = ai_conversation_list_interactions(self);
	hold = open != NULL;
	g_list_free_full(open, g_object_unref);
	if (!hold)
		g_signal_emit(self, signals[SIGNAL_HOLD_COMPACTION], 0, &hold);
	return hold;
}

/* The turn goes on whatever became of it: a history that is too long is
 * the provider's to refuse. */
static void
on_compacted_before_turn(AiConversation *self, const gchar *message, GError *error)
{
	AiConversationGo go = g_object_steal_data(G_OBJECT(self), "ai-conversation-go");

	(void)message;
	if (error != NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_autofree gchar *line = g_strdup_printf("The conversation was not compacted: %s",
		                                         error->message);

		ai_conversation_say_internal(self, AI_VIEW_STATUS_INFO, line);
	}
	g_clear_error(&error);
	go(self);
}

void
ai_conversation_history_before_request(
	AiConversation   *self,
	AiConversationGo  go
){
	AiCompactMethod method = AI_COMPACT_NONE;
	gdouble share = ai_context_meter_get_share(self->meter);

	if (self->compact_at > 0.0 && share >= self->compact_at)
	{
		/* The new turn is the last message, and is not summarised. */
		GList *last = g_list_last(self->messages);

		self->messages = g_list_remove_link(self->messages, last);
		method = ai_conversation_get_compact_method(self, NULL);
		self->messages = g_list_concat(self->messages, last);
	}
	if (method == AI_COMPACT_NONE)
	{
		go(self);
		return;
	}
	g_object_set_data(G_OBJECT(self), "ai-conversation-go", (gpointer)go);
	compact_start(self, method, NULL, TRUE, on_compacted_before_turn);
}

/* How long the provider keeps a prompt it has read, or 0 for unknown. */
static guint
cache_lifetime(AiConversation *self)
{
	guint seconds = 0;
	GType claude_code = g_type_from_name("AiClaudeCodeClient");

	if (self->cache_lifetime > 0)
		return self->cache_lifetime;
	if (AI_IS_CLAUDE_CLIENT(self->provider))
		g_object_get(self->provider, "cache-lifetime", &seconds, NULL);
	/* An hour on some plans; the shorter is right for all of them. */
	else if (claude_code != 0 && g_type_is_a(G_OBJECT_TYPE(self->provider), claude_code))
		seconds = 300;
	return seconds;
}

static gboolean
on_idle(gpointer user_data)
{
	AiConversation *self = user_data;
	AiCompactMethod method;

	g_clear_pointer(&self->idle_source, g_source_unref);
	if (self->busy || !self->compact_idle || compaction_held(self))
		return G_SOURCE_REMOVE;
	method = ai_conversation_get_compact_method(self, NULL);
	if (method == AI_COMPACT_NONE)
		return G_SOURCE_REMOVE;

	self->cancellable = g_cancellable_new();
	g_clear_pointer(&self->turn_usage, ai_usage_free);
	ai_conversation_set_busy_internal(self, TRUE);
	compact_start(self, method, NULL, FALSE, on_compact_done);
	return G_SOURCE_REMOVE;
}

/*
 * Reading the conversation once more is cheap while the provider still has
 * it, and the next turn after a long pause pays for all of it again.  The
 * lifetime counts from the start of the last request.
 */
static void
start_idle(AiConversation *self)
{
	guint lifetime;
	gint64 delay;

	stop_idle(self);
	if (!self->compact_idle ||
	    ai_context_meter_get_tokens(self->meter) < (gint64)self->compact_idle_floor)
		return;
	lifetime = cache_lifetime(self);
	if (lifetime == 0 || self->request_us == 0)
		return;
	delay = self->request_us + (gint64)lifetime * G_USEC_PER_SEC
		- MIN(IDLE_MARGIN_SECONDS, lifetime / 2) * (gint64)G_USEC_PER_SEC
		- g_get_monotonic_time();
	if (delay <= 0)
		return;
	self->idle_source = g_timeout_source_new((guint)MIN(delay / 1000, G_MAXUINT / 2));
	g_source_set_callback(self->idle_source, on_idle, self, NULL);
	g_source_attach(self->idle_source, g_main_context_get_thread_default());
}

/* ----------------------------------------------------------------
 * A turn that is over
 * ---------------------------------------------------------------- */

static void
on_ledger_added(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!ai_usage_ledger_add_finish(AI_USAGE_LEDGER(source), result, &error))
		g_debug("usage not written to the ledger: %s", error->message);
}

static void
record_usage(AiConversation *self)
{
	g_autoptr(AiUsage) usage = g_steal_pointer(&self->turn_usage);
	g_autoptr(AiUsageRecord) record = NULL;

	if (usage == NULL || self->ledger == NULL || !AI_IS_PROVIDER(self->provider) ||
	    AI_PROVIDER_GET_IFACE(self->provider)->get_provider_type == NULL)
		return;
	if (ai_usage_get_input_tokens(usage) == 0 && ai_usage_get_output_tokens(usage) == 0)
		return;
	record = ai_usage_record_new_for_turn(AI_PROVIDER(self->provider), usage,
	                                      self->turn_cost, g_get_real_time());
	g_object_set(record, "thread", self->ledger_thread,
	             "project", self->ledger_project, NULL);
	ai_usage_ledger_add_async(self->ledger, record, NULL, on_ledger_added, NULL);
}

static void
on_suggested(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) hold = user_data;
	AiConversation *self = g_task_get_source_object(hold);
	GCancellable *cancellable = g_task_get_cancellable(hold);
	g_autofree gchar *text = ai_text_generator_generate_finish(
		AI_TEXT_GENERATOR(source), result, NULL, NULL);

	/* A turn has begun since, or somebody turned it off. */
	if (self->suggest_cancel != cancellable)
		return;
	g_clear_object(&self->suggest_cancel);
	if (text != NULL && text[0] != '\0' && self->suggest_prompts)
		set_suggestion(self, text);
}

/* The last question and the last answer: enough to ask the next. */
static gchar *
suggestion_input(AiConversation *self)
{
	GString *out = g_string_new(NULL);
	GList *l;
	g_autofree gchar *answer = NULL;
	g_autofree gchar *question = NULL;

	for (l = g_list_last(self->messages); l != NULL && question == NULL; l = l->prev)
	{
		if (answer == NULL && ai_message_get_role(l->data) == AI_ROLE_ASSISTANT)
			answer = ai_message_get_text(l->data);
		else if (message_begins_turn(l->data))
			question = ai_message_get_text(l->data);
	}
	if (question != NULL)
		g_string_append_printf(out, "Person: %.2000s\n\n", question);
	if (answer != NULL)
	{
		gsize length = strlen(answer);
		const gchar *from = answer + (length > 4000 ? length - 4000 : 0);

		g_string_append_printf(out, "Assistant: %s", from);
	}
	{
		gchar *valid = g_utf8_make_valid(out->str, (gssize)out->len);

		g_string_free(out, TRUE);
		return valid;
	}
}

static void
suggest_next(AiConversation *self)
{
	g_autofree gchar *input = NULL;
	GTask *hold;

	if (!self->suggest_prompts || self->generator == NULL)
		return;
	input = suggestion_input(self);
	if (input[0] == '\0')
		return;
	self->suggest_cancel = g_cancellable_new();
	hold = g_task_new(self, self->suggest_cancel, NULL, NULL);
	ai_text_generator_generate_async(self->generator, AI_TEXT_NEXT_PROMPT, input,
	                                 self->suggest_cancel, on_suggested, hold);
}

/* A rewind's fork was this turn's to make. */
static void
settle_fork(AiConversation *self, const GError *error)
{
	AiCliClient *cli;

	if (!self->fork_pending)
		return;
	self->fork_pending = FALSE;
	if (!AI_IS_CLI_CLIENT(self->provider))
		return;
	cli = AI_CLI_CLIENT(self->provider);
	g_object_set(cli, "resume-session-at", NULL, NULL);
	if (error == NULL)
		return;
	/* The old session has the turns that were taken back, so it is not one
	 * to go on in, whether the program refused or somebody stopped it. */
	ai_cli_client_set_fork_session(cli, FALSE);
	ai_cli_client_set_session_id(cli, NULL);
	ai_cli_client_mark_portable_context(cli);
	ai_conversation_say_internal(self, AI_VIEW_STATUS_INFO,
		"The session could not be forked at that turn; the next one starts a new session "
		"with the conversation so far.");
}

void
ai_conversation_history_turn_ended(
	AiConversation *self,
	const GError   *error
){
	settle_fork(self, error);
	record_usage(self);
	if (!self->context_said && error == NULL)
	{
		gint64 tokens = ai_context_meter_get_tokens(self->meter);

		/* A wrapped program that says nothing leaves what it said before,
		 * which is now too little. */
		if (!AI_IS_CLI_CLIENT(self->provider))
			refresh_tokens(self);
		else if (tokens >= 0)
		{
			GList *l;

			for (l = g_list_nth(self->messages, self->turn_history_length); l != NULL; l = l->next)
				tokens += message_tokens(l->data);
			ai_context_meter_set_tokens(self->meter, tokens, AI_CONTEXT_SOURCE_ESTIMATE);
		}
	}
	if (error == NULL)
	{
		start_idle(self);
		suggest_next(self);
	}
}

/* ----------------------------------------------------------------
 * Another provider
 * ---------------------------------------------------------------- */

static void
on_model_changed(GObject *provider, GParamSpec *pspec, gpointer user_data)
{
	AiConversation *self = user_data;

	(void)pspec;
	if (provider == self->provider)
		refresh_window(self);
}

void
ai_conversation_history_provider_changed(AiConversation *self)
{
	stop_idle(self);
	forget_undo(self);
	self->fork_pending = FALSE;
	self->request_us = 0;
	if (has_property(self->provider, "model"))
		g_signal_connect_object(self->provider, "notify::model",
		                        G_CALLBACK(on_model_changed), self, 0);
	refresh_window(self);
	if (self->messages != NULL || self->carried_context != NULL)
		refresh_tokens(self);
	else
		ai_context_meter_set_tokens(self->meter, -1, AI_CONTEXT_SOURCE_UNKNOWN);
}

void
ai_conversation_history_archive(
	AiConversation *self,
	GList          *messages
){
	g_autoptr(GHashTable) known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	GList *l;
	guint i;

	for (i = 0; i < self->archive->len; i++)
	{
		gchar *text = ai_message_get_text(g_ptr_array_index(self->archive, i));

		if (text != NULL)
			g_hash_table_add(known, text);
	}
	for (l = self->messages; l != NULL; l = l->next)
	{
		gchar *text = ai_message_get_text(l->data);

		if (text != NULL)
			g_hash_table_add(known, text);
	}
	for (l = messages; l != NULL; l = l->next)
	{
		g_autofree gchar *text = ai_message_get_text(l->data);

		if (text == NULL || text[0] == '\0' || !g_hash_table_contains(known, text))
			archive_message(self, l->data);
	}
}

/*
 * A digest may take a quarter of the window.  Cut when it is sent and not
 * when it is gathered: a later provider may have room for all of it.  Three
 * bytes a token, because a digest is full of paths and code.
 */
gchar *
ai_conversation_history_dup_digest(AiConversation *self)
{
	gint64 window = ai_context_meter_get_window(self->meter);
	gsize limit;
	gsize length;
	const gchar *start;

	if (self->carried_context == NULL)
		return NULL;
	length = strlen(self->carried_context);
	limit = window > 0 ? (gsize)(window / 4) * 3 : length;
	if (length <= limit)
		return g_strdup(self->carried_context);

	start = self->carried_context + length - limit;
	while (*start != '\0' && (*start & 0xc0) == 0x80)
		start++;
	return g_strconcat("[Older carried context was left out: it does not fit this model.]\n",
	                   start, NULL);
}

void
ai_conversation_history_cleared(AiConversation *self)
{
	if (self->compaction != NULL && self->compaction->method == AI_COMPACT_SUMMARY)
		self->compaction->abandoned = TRUE;
	stop_idle(self);
	forget_undo(self);
	set_suggestion(self, NULL);
	g_ptr_array_set_size(self->archive, 0);
	ai_context_meter_set_tokens(self->meter, -1, AI_CONTEXT_SOURCE_UNKNOWN);
	history_changed(self, AI_HISTORY_CLEARED);
}

/* ----------------------------------------------------------------
 * Restoring and rewinding
 * ---------------------------------------------------------------- */

/**
 * ai_conversation_set_messages:
 * @self: an #AiConversation
 * @messages: (nullable) (element-type AiMessage) (transfer none): the history
 * @error: (nullable): return location for a #GError
 *
 * Takes a saved conversation's messages, such as ai_thread_get_messages()
 * returns, in place of the history, while no turn runs.
 *
 * Put the blocks into the transcript first: its newest turns are matched to
 * the messages', which makes them turns ai_conversation_rewind_to_turn()
 * knows, and older ones, which a compaction left without messages, can still
 * be found by `history_search`. A wrapped program without a session id is
 * given the messages with its next prompt; one with a session id has them,
 * so set that first.
 *
 * Returns: whether they were taken
 *
 * Since: 0.33.0
 */
gboolean
ai_conversation_set_messages(
	AiConversation  *self,
	GList           *messages,
	GError         **error
){
	GList *l;
	GList *copy = NULL;
	GList *turn;
	guint i;
	guint older;

	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	if (self->busy)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"Wait for the current turn to finish before replacing the history.");
		return FALSE;
	}
	for (l = messages; l != NULL; l = l->next)
	{
		if (!AI_IS_MESSAGE(l->data))
		{
			g_list_free_full(copy, g_object_unref);
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
				"The history has something in it that is not a message.");
			return FALSE;
		}
		copy = g_list_prepend(copy, g_object_ref(l->data));
	}

	stop_idle(self);
	forget_undo(self);
	set_suggestion(self, NULL);
	g_ptr_array_set_size(self->archive, 0);
	g_list_free_full(self->messages, g_object_unref);
	self->messages = g_list_reverse(copy);

	/* From the end, since a compaction takes from the front. */
	turn = g_list_last(self->messages);
	older = ai_transcript_get_n_blocks(self->transcript);
	for (i = older; i > 0; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(self->transcript, i - 1);

		if (!AI_IS_VIEW_TURN_BLOCK(block))
			continue;
		while (turn != NULL && !message_begins_turn(turn->data))
			turn = turn->prev;
		g_object_set_qdata(G_OBJECT(block), turn_point_quark(), NULL);
		g_object_set_qdata_full(G_OBJECT(block), turn_message_quark(),
			turn != NULL ? g_object_ref(turn->data) : NULL, g_object_unref);
		if (turn != NULL)
		{
			turn = turn->prev;
			older = i - 1;
		}
	}
	for (i = 0; i < older; i++)
	{
		AiViewBlock *block = ai_transcript_get_block(self->transcript, i);
		g_autoptr(AiMessage) message = NULL;

		if (AI_IS_VIEW_TURN_BLOCK(block))
			message = ai_message_new_user(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
		else if (AI_IS_VIEW_TEXT_BLOCK(block))
			message = ai_message_new_assistant(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block)));
		if (message != NULL)
			g_ptr_array_add(self->archive, g_steal_pointer(&message));
	}

	if (AI_IS_CLI_CLIENT(self->provider) && self->messages != NULL)
		ai_cli_client_mark_portable_context(AI_CLI_CLIENT(self->provider));
	if (self->messages != NULL)
		refresh_tokens(self);
	else
		ai_context_meter_set_tokens(self->meter, -1, AI_CONTEXT_SOURCE_UNKNOWN);
	history_changed(self, AI_HISTORY_RESTORED);
	return TRUE;
}

/**
 * ai_conversation_get_n_turns:
 * @self: an #AiConversation
 *
 * Returns: how many turns of this conversation the transcript shows
 *
 * Since: 0.33.0
 */
guint
ai_conversation_get_n_turns(AiConversation *self)
{
	guint n = 0;
	guint i;

	g_return_val_if_fail(AI_IS_CONVERSATION(self), 0);

	for (i = 0; i < ai_transcript_get_n_blocks(self->transcript); i++)
		n += block_message(ai_transcript_get_block(self->transcript, i)) != NULL ? 1 : 0;
	return n;
}

/**
 * ai_conversation_get_turn:
 * @self: an #AiConversation
 * @turn: which one, from 0
 * @out_block: (out) (optional) (nullable) (transfer none): the block that
 *   begins it
 * @out_message: (out) (optional) (nullable) (transfer none): what was sent,
 *   with its attachments: for "edit from here"
 *
 * Returns: %FALSE when there is no such turn
 *
 * Since: 0.33.0
 */
gboolean
ai_conversation_get_turn(
	AiConversation  *self,
	guint            turn,
	AiViewBlock    **out_block,
	AiMessage      **out_message
){
	guint i;

	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	if (out_block != NULL)
		*out_block = NULL;
	if (out_message != NULL)
		*out_message = NULL;
	for (i = 0; i < ai_transcript_get_n_blocks(self->transcript); i++)
	{
		AiViewBlock *block = ai_transcript_get_block(self->transcript, i);

		if (block_message(block) == NULL || turn-- > 0)
			continue;
		if (out_block != NULL)
			*out_block = block;
		if (out_message != NULL)
			*out_message = block_message(block);
		return TRUE;
	}
	return FALSE;
}

/**
 * ai_conversation_find_turn:
 * @self: an #AiConversation
 * @block: any block of the transcript
 *
 * Returns: the turn @block belongs to, or -1
 *
 * Since: 0.33.0
 */
gint
ai_conversation_find_turn(
	AiConversation *self,
	AiViewBlock    *block
){
	gint turn = -1;
	guint i;

	g_return_val_if_fail(AI_IS_CONVERSATION(self), -1);
	g_return_val_if_fail(AI_IS_VIEW_BLOCK(block), -1);

	for (i = 0; i < ai_transcript_get_n_blocks(self->transcript); i++)
	{
		AiViewBlock *here = ai_transcript_get_block(self->transcript, i);

		turn += block_message(here) != NULL ? 1 : 0;
		if (here == block)
			return turn;
	}
	return -1;
}

/* The session as it was when the turn began, or a new one. */
static AiRewindMethod
rewind_session(AiConversation *self, TurnPoint *point, gboolean keeps)
{
	AiCliClient *cli;

	if (!AI_IS_CLI_CLIENT(self->provider))
		return AI_REWIND_HISTORY;
	cli = AI_CLI_CLIENT(self->provider);
	if (has_property(G_OBJECT(cli), "continue-session"))
		g_object_set(cli, "continue-session", FALSE, NULL);

	if (keeps && point != NULL && point->provider == (gpointer)cli &&
	    point->session != NULL && point->message != NULL &&
	    has_property(G_OBJECT(cli), "resume-session-at") &&
	    ai_cli_client_get_session_persistence(cli))
	{
		ai_cli_client_set_session_id(cli, point->session);
		g_object_set(cli, "resume-session-at", point->message, NULL);
		ai_cli_client_set_fork_session(cli, TRUE);
		self->fork_pending = TRUE;
		return AI_REWIND_NATIVE;
	}

	self->fork_pending = FALSE;
	if (ai_cli_client_get_fork_session(cli))
		ai_cli_client_set_fork_session(cli, FALSE);
	ai_cli_client_set_session_id(cli, NULL);
	ai_cli_client_mark_portable_context(cli);
	return AI_REWIND_FRESH;
}

/**
 * ai_conversation_rewind_to_turn:
 * @self: an #AiConversation
 * @turn: the first turn to take back, from 0
 * @out_method: (out) (optional): what became of the provider's session
 * @message: (out) (optional) (nullable) (transfer full): the same as a
 *   sentence for the person
 * @error: (nullable): return location for a #GError
 *
 * Takes @turn and everything after it out of the history and the
 * transcript, as if it had not been said. To edit it or to try again, read
 * it with ai_conversation_get_turn() first and send it afterwards. Files the
 * model changed stay as they are: that is what #AiCheckpointStore is for.
 *
 * Claude Code's session is forked at that point with the next turn, so it
 * keeps what it did before; the session itself is not changed. Any other
 * wrapped program starts a new session with the kept history.
 *
 * Returns: whether it was rewound
 *
 * Since: 0.33.0
 */
gboolean
ai_conversation_rewind_to_turn(
	AiConversation  *self,
	guint            turn,
	AiRewindMethod  *out_method,
	gchar          **message,
	GError         **error
){
	AiViewBlock *block = NULL;
	AiMessage *first = NULL;
	TurnPoint *point;
	AiRewindMethod method;
	GList *dropped;
	guint position = 0;
	guint i;

	g_return_val_if_fail(AI_IS_CONVERSATION(self), FALSE);

	if (out_method != NULL)
		*out_method = AI_REWIND_NONE;
	if (message != NULL)
		*message = NULL;
	if (self->busy)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"Stop the current turn or wait for it before rewinding.");
		return FALSE;
	}
	if (!ai_conversation_get_turn(self, turn, &block, &first))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"There is no such turn in this conversation.");
		return FALSE;
	}
	dropped = g_list_find(self->messages, first);
	if (dropped == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			self->undo_ready && self->undo_method == AI_COMPACT_SUMMARY
				? "That turn is part of the summary now. Undo the compaction first."
				: "That turn is part of a summary now, and cannot be gone back to.");
		return FALSE;
	}

	stop_idle(self);
	forget_undo(self);
	set_suggestion(self, NULL);

	point = g_object_get_qdata(G_OBJECT(block), turn_point_quark());
	method = rewind_session(self, point, dropped->prev != NULL);

	if (dropped->prev != NULL)
	{
		dropped->prev->next = NULL;
		dropped->prev = NULL;
	}
	else
		self->messages = NULL;

	/* These are shown once and looked up later: not among what goes. */
	ai_transcript_find_block(self->transcript, block, &position);
	for (i = position; i < ai_transcript_get_n_blocks(self->transcript); i++)
	{
		AiViewBlock *gone = ai_transcript_get_block(self->transcript, i);

		if (gone == self->todo_block)
			self->todo_block = NULL;
		if (gone == self->agent_block)
			self->agent_block = NULL;
	}
	self->open_text = NULL;
	self->open_thinking = NULL;
	self->open_tools = NULL;
	g_hash_table_remove_all(self->plan_blocks);
	ai_transcript_truncate(self->transcript, position);
	g_list_free_full(dropped, g_object_unref);

	if (self->messages != NULL)
		refresh_tokens(self);
	else
		ai_context_meter_set_tokens(self->meter, -1, AI_CONTEXT_SOURCE_UNKNOWN);

	if (out_method != NULL)
		*out_method = method;
	if (message != NULL)
		*message = g_strdup(method == AI_REWIND_NATIVE
			? "Rewound. The next turn goes on in a fork of the session, with everything done before this point."
			: method == AI_REWIND_FRESH
				? (self->messages != NULL
					? "Rewound. The next turn starts a new session that is given the conversation so far."
					: "Rewound to the beginning. The next turn starts a new session.")
				: "Rewound.");
	history_changed(self, AI_HISTORY_REWOUND);
	return TRUE;
}

/* ----------------------------------------------------------------
 * history_search and history_read
 * ---------------------------------------------------------------- */

static guint
message_number(AiConversation *self, AiMessage *message)
{
	guint number = GPOINTER_TO_UINT(g_object_get_qdata(G_OBJECT(message), number_quark()));

	if (number == 0)
	{
		number = ++self->next_number;
		g_object_set_qdata(G_OBJECT(message), number_quark(), GUINT_TO_POINTER(number));
	}
	return number;
}

/* Every message but a summary, oldest first, each with its number. */
static GPtrArray *
history_all(AiConversation *self)
{
	GPtrArray *all = g_ptr_array_new();
	GList *l;
	guint i;

	for (i = 0; i < self->archive->len; i++)
		g_ptr_array_add(all, g_ptr_array_index(self->archive, i));
	for (l = self->messages; l != NULL; l = l->next)
		if (!message_is_summary(l->data))
			g_ptr_array_add(all, l->data);
	for (i = 0; i < all->len; i++)
		message_number(self, g_ptr_array_index(all, i));
	return all;
}

static gchar *
message_words(AiMessage *message)
{
	GString *out = g_string_new(NULL);
	GList *l;

	for (l = ai_message_get_content_blocks(message); l != NULL; l = l->next)
	{
		gpointer block = l->data;

		if (out->len > 0)
			g_string_append_c(out, '\n');
		if (AI_IS_TEXT_CONTENT(block))
			g_string_append(out, ai_text_content_get_text(block) != NULL
				? ai_text_content_get_text(block) : "");
		else if (AI_IS_TOOL_RESULT(block))
			g_string_append_printf(out, "[result of %s] %s",
				ai_tool_result_get_tool_name(block) != NULL
					? ai_tool_result_get_tool_name(block) : "a tool",
				ai_tool_result_get_content(block) != NULL
					? ai_tool_result_get_content(block) : "");
		else if (AI_IS_TOOL_USE(block))
		{
			JsonNode *input = ai_tool_use_get_input(block);
			g_autofree gchar *json = input != NULL ? json_to_string(input, FALSE) : NULL;

			g_string_append_printf(out, "[called %s] %s", ai_tool_use_get_name(block),
			                       json != NULL ? json : "");
		}
		else if (AI_IS_DOCUMENT_CONTENT(block))
			g_string_append_printf(out, "[document: %s]",
				ai_document_content_get_name(block) != NULL
					? ai_document_content_get_name(block) : "unnamed");
		else if (AI_IS_IMAGE_CONTENT(block))
			g_string_append(out, "[image]");
	}
	return g_string_free(out, FALSE);
}

/* On a character, at or after @at. */
static gsize
next_boundary(const gchar *text, gsize at, gsize length)
{
	while (at < length && (text[at] & 0xc0) == 0x80)
		at++;
	return MIN(at, length);
}

/* One line around the first of the words. */
static gchar *
excerpt(const gchar *text, const gchar *folded, const gchar *word)
{
	const gchar *hit = strstr(folded, word);
	gsize length = strlen(text);
	gsize at = 0;
	gsize from;
	gsize to;
	g_autofree gchar *piece = NULL;

	/* Folding can change lengths, so go by characters. */
	if (hit != NULL)
		at = (gsize)(g_utf8_offset_to_pointer(text,
			MIN(g_utf8_pointer_to_offset(folded, hit), g_utf8_strlen(text, -1))) - text);
	from = next_boundary(text, at > 80 ? at - 80 : 0, length);
	to = next_boundary(text, MIN(at + 200, length), length);
	piece = g_strndup(text + from, to - from);
	g_strdelimit(piece, "\r\n\t", ' ');
	return g_strconcat(from > 0 ? "..." : "", piece, to < length ? "..." : "", NULL);
}

static gchar *
history_search(AiConversation *self, AiToolUse *tool_use, GError **error)
{
	g_autoptr(GPtrArray) all = NULL;
	g_autoptr(GString) out = NULL;
	g_autofree gchar *folded_query = NULL;
	g_auto(GStrv) words = NULL;
	const gchar *query = ai_tool_use_get_input_string(tool_use, "query");
	gint limit = ai_tool_use_get_input_int(tool_use, "limit", 8);
	gsize scanned = 0;
	guint found = 0;
	guint i;

	if (query == NULL || strlen(query) > SEARCH_QUERY_MAX)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"history_search: give a query of at most 512 bytes");
		return NULL;
	}
	folded_query = g_utf8_casefold(query, -1);
	g_strdelimit(folded_query, "\t\r\n", ' ');
	g_strstrip(folded_query);
	words = g_strsplit(folded_query, " ", -1);
	if (folded_query[0] == '\0')
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"history_search: the query is empty");
		return NULL;
	}

	all = history_all(self);
	out = g_string_new(NULL);
	limit = CLAMP(limit, 1, SEARCH_LIMIT_MAX);
	for (i = all->len; i > 0 && found < (guint)limit; i--)
	{
		AiMessage *message = g_ptr_array_index(all, i - 1);
		g_autofree gchar *text = message_words(message);
		g_autofree gchar *folded = NULL;
		const gchar *first = NULL;
		gboolean match = TRUE;
		guint w;

		scanned += strlen(text);
		if (scanned > SEARCH_SCAN_MAX)
			break;
		folded = g_utf8_casefold(text, -1);
		for (w = 0; words[w] != NULL && match; w++)
		{
			if (words[w][0] == '\0')
				continue;
			if (first == NULL)
				first = words[w];
			match = strstr(folded, words[w]) != NULL;
		}
		if (!match)
			continue;
		{
			g_autofree gchar *line = excerpt(text, folded, first);

			g_string_append_printf(out, "#%u %s: %s\n", message_number(self, message),
				ai_role_to_string(ai_message_get_role(message)), line);
		}
		found++;
	}
	if (found == 0)
		g_string_append_printf(out, "No earlier message has all of: %s\n", query);
	else
		g_string_append(out, "Read one with history_read.\n");
	if (scanned > SEARCH_SCAN_MAX)
		g_string_append(out, "Older messages than these were not searched: there are too many.\n");
	return g_strdup(out->str);
}

static gchar *
history_read(AiConversation *self, AiToolUse *tool_use, GError **error)
{
	g_autoptr(GPtrArray) all = history_all(self);
	gint number = ai_tool_use_get_input_int(tool_use, "message", 0);
	gint offset = ai_tool_use_get_input_int(tool_use, "offset", 0);
	guint i;

	for (i = 0; i < all->len; i++)
	{
		AiMessage *message = g_ptr_array_index(all, i);
		g_autofree gchar *text = NULL;
		g_autofree gchar *piece = NULL;
		gsize length;
		gsize from;
		gsize to;

		if (number <= 0 || message_number(self, message) != (guint)number)
			continue;
		text = message_words(message);
		length = strlen(text);
		from = next_boundary(text, (gsize)MAX(offset, 0), length);
		to = next_boundary(text, MIN(from + READ_MAX, length), length);
		piece = g_strndup(text + from, to - from);
		return to < length
			? g_strdup_printf("#%d %s:\n%s\n[%" G_GSIZE_FORMAT " of %" G_GSIZE_FORMAT
			                  " bytes; go on with offset %" G_GSIZE_FORMAT "]", number,
			                  ai_role_to_string(ai_message_get_role(message)), piece,
			                  to, length, to)
			: g_strdup_printf("#%d %s:\n%s", number,
			                  ai_role_to_string(ai_message_get_role(message)), piece);
	}
	g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		"history_read: there is no message %d; history_search gives the numbers", number);
	return NULL;
}

static gchar *
on_history_tool(AiToolUse *tool_use, gpointer user_data, GError **error)
{
	return g_strcmp0(ai_tool_use_get_name(tool_use), "history_read") == 0
		? history_read(user_data, tool_use, error)
		: history_search(user_data, tool_use, error);
}

/* ----------------------------------------------------------------
 * Plumbing
 * ---------------------------------------------------------------- */

void
ai_conversation_history_init(AiConversation *self)
{
	self->meter = ai_context_meter_new();
	self->archive = g_ptr_array_new_with_free_func(g_object_unref);
	self->compact_keep_turns = 2;
	self->compact_idle_floor = 50000;
	ai_tool_executor_set_history_func(self->executor, on_history_tool, self);
}

void
ai_conversation_history_finalize(AiConversation *self)
{
	stop_idle(self);
	forget_undo(self);
	if (self->suggest_cancel != NULL)
		g_cancellable_cancel(self->suggest_cancel);
	g_clear_object(&self->suggest_cancel);
	if (self->executor != NULL)
		ai_tool_executor_set_history_func(self->executor, NULL, NULL);
	g_clear_pointer(&self->archive, g_ptr_array_unref);
	g_clear_pointer(&self->turn_usage, ai_usage_free);
	g_clear_pointer(&self->pinned_facts, g_free);
	g_clear_object(&self->meter);
	g_clear_object(&self->catalog);
	g_clear_object(&self->ledger);
	g_clear_object(&self->generator);
	g_clear_pointer(&self->ledger_thread, g_free);
	g_clear_pointer(&self->ledger_project, g_free);
	g_clear_pointer(&self->suggested_prompt, g_free);
}

gboolean
ai_conversation_history_get_property(
	AiConversation *self,
	const gchar    *name,
	GValue         *value
){
	if (g_str_equal(name, "compact-at"))
		g_value_set_double(value, self->compact_at);
	else if (g_str_equal(name, "compact-idle"))
		g_value_set_boolean(value, self->compact_idle);
	else if (g_str_equal(name, "compact-idle-floor"))
		g_value_set_uint(value, self->compact_idle_floor);
	else if (g_str_equal(name, "compact-keep-turns"))
		g_value_set_uint(value, self->compact_keep_turns);
	else if (g_str_equal(name, "cache-lifetime"))
		g_value_set_uint(value, self->cache_lifetime);
	else if (g_str_equal(name, "pinned-facts"))
		g_value_set_string(value, self->pinned_facts);
	else if (g_str_equal(name, "history-tools"))
		g_value_set_boolean(value, self->history_tools);
	else if (g_str_equal(name, "suggest-prompts"))
		g_value_set_boolean(value, self->suggest_prompts);
	else if (g_str_equal(name, "suggested-prompt"))
		g_value_set_string(value, self->suggested_prompt);
	else
		return FALSE;
	return TRUE;
}

gboolean
ai_conversation_history_set_property(
	AiConversation *self,
	const gchar    *name,
	const GValue   *value
){
	if (g_str_equal(name, "compact-at"))
	{
		self->compact_at = g_value_get_double(value);
		ai_context_meter_set_threshold(self->meter, self->compact_at);
	}
	else if (g_str_equal(name, "compact-idle"))
	{
		self->compact_idle = g_value_get_boolean(value);
		if (!self->compact_idle)
			stop_idle(self);
		else if (!self->busy)
			start_idle(self);
	}
	else if (g_str_equal(name, "compact-idle-floor"))
		self->compact_idle_floor = g_value_get_uint(value);
	else if (g_str_equal(name, "compact-keep-turns"))
		self->compact_keep_turns = g_value_get_uint(value);
	else if (g_str_equal(name, "cache-lifetime"))
		self->cache_lifetime = g_value_get_uint(value);
	else if (g_str_equal(name, "pinned-facts"))
	{
		g_free(self->pinned_facts);
		self->pinned_facts = g_value_dup_string(value);
	}
	else if (g_str_equal(name, "history-tools"))
	{
		AiToolFeatures features = ai_tool_executor_get_features(self->executor);

		self->history_tools = g_value_get_boolean(value);
		ai_tool_executor_set_features(self->executor, self->history_tools
			? features | AI_TOOL_FEATURE_HISTORY
			: features & ~(AiToolFeatures)AI_TOOL_FEATURE_HISTORY);
	}
	else if (g_str_equal(name, "suggest-prompts"))
	{
		self->suggest_prompts = g_value_get_boolean(value);
		if (!self->suggest_prompts)
			set_suggestion(self, NULL);
	}
	else
		return FALSE;
	return TRUE;
}

void
ai_conversation_history_class_init(GObjectClass *object_class)
{
	/**
	 * AiConversation:compact-at:
	 *
	 * The share of the context window at which the conversation is
	 * compacted by itself, before the next turn is sent, or 0, the default,
	 * for never. It needs #AiContextMeter to know both numbers.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_COMPACT_AT,
		g_param_spec_double("compact-at", "Compact at",
			"Share of the window at which to compact, or 0", 0.0, 1.0, 0.0,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation:compact-idle:
	 *
	 * Whether to compact a conversation nobody goes on with, shortly before
	 * the provider forgets the prompt it has cached. Reading it once more
	 * is cheap until then, and the next turn is cheap afterwards. Not while
	 * background agents work or a question is open, nor while a handler of
	 * #AiConversation::hold-compaction says so. Off by default: it is a
	 * request nobody asked for.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_COMPACT_IDLE,
		g_param_spec_boolean("compact-idle", "Compact when idle",
			"Compact before the provider's prompt cache expires", FALSE,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation:compact-idle-floor:
	 *
	 * #AiConversation:compact-idle leaves a conversation with fewer tokens
	 * than this alone.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_COMPACT_IDLE_FLOOR,
		g_param_spec_uint("compact-idle-floor", "Idle floor",
			"Fewest tokens to compact when idle", 0, G_MAXUINT, 50000,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation:compact-keep-turns:
	 *
	 * How many of the newest turns a summary leaves as they are.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_COMPACT_KEEP_TURNS,
		g_param_spec_uint("compact-keep-turns", "Kept turns",
			"Newest turns a compaction keeps word for word", 0, 100, 2,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation:cache-lifetime:
	 *
	 * How many seconds the provider caches a prompt for, or 0 for what
	 * ai-glib knows: #AiClaudeClient:cache-lifetime for Claude, five minutes
	 * for Claude Code, and nothing for the others, which are then not
	 * compacted when idle.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_CACHE_LIFETIME,
		g_param_spec_uint("cache-lifetime", "Cache lifetime",
			"Seconds the provider caches a prompt, or 0", 0, 7 * 24 * 3600, 0,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation:pinned-facts:
	 *
	 * What every summary has to say, beside the linked work and the todo
	 * list, which are always in it.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_PINNED_FACTS,
		g_param_spec_string("pinned-facts", "Pinned facts",
			"What a summary always includes", NULL,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation:history-tools:
	 *
	 * Whether the model is offered `history_search` and `history_read`, to
	 * look up messages of this conversation that it is no longer sent. They
	 * need #AiConversation:local-tools.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_HISTORY_TOOLS,
		g_param_spec_boolean("history-tools", "History tools",
			"Let the model look up earlier messages", FALSE,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation:suggest-prompts:
	 *
	 * Whether to have ai_conversation_get_text_generator() write a next
	 * prompt after each turn that went well.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_SUGGEST_PROMPTS,
		g_param_spec_boolean("suggest-prompts", "Suggest prompts",
			"Write a next prompt after a turn", FALSE,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation:suggested-prompt:
	 *
	 * What could be asked next, or %NULL. It goes when a turn is sent.
	 * Offer it; never send it unasked.
	 *
	 * Since: 0.33.0
	 */
	g_object_class_install_property(object_class, PROP_SUGGESTED_PROMPT,
		g_param_spec_string("suggested-prompt", "Suggested prompt",
			"What could be asked next", NULL,
			G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

	/**
	 * AiConversation::history-changed:
	 * @self: the conversation
	 * @change: an #AiHistoryChange
	 *
	 * ai_conversation_get_messages() is not what it was with something
	 * added: save all of it again. A turn's own messages do not emit this.
	 *
	 * Since: 0.33.0
	 */
	signals[SIGNAL_HISTORY_CHANGED] = g_signal_new("history-changed",
		G_OBJECT_CLASS_TYPE(object_class), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, AI_TYPE_HISTORY_CHANGE);

	/**
	 * AiConversation::hold-compaction:
	 * @self: the conversation
	 *
	 * Asked before an idle conversation is compacted.
	 *
	 * Returns: %TRUE while something is about to be sent, such as a queue
	 *   that is not empty or a loop that is due
	 *
	 * Since: 0.33.0
	 */
	signals[SIGNAL_HOLD_COMPACTION] = g_signal_new("hold-compaction",
		G_OBJECT_CLASS_TYPE(object_class), G_SIGNAL_RUN_LAST, 0,
		g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 0);
}

/**
 * ai_conversation_get_context_meter:
 * @self: an #AiConversation
 *
 * Returns: (transfer none): how full the context is
 *
 * Since: 0.33.0
 */
AiContextMeter *
ai_conversation_get_context_meter(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->meter;
}

/**
 * ai_conversation_get_model_catalog:
 * @self: an #AiConversation
 *
 * Returns: (transfer none) (nullable): where context windows are looked up
 *
 * Since: 0.33.0
 */
AiModelCatalog *
ai_conversation_get_model_catalog(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->catalog;
}

/**
 * ai_conversation_set_model_catalog:
 * @self: an #AiConversation
 * @catalog: (nullable): the catalog the program shares, or %NULL for the
 *   table ai-glib ships with
 *
 * Call it again when a list was refreshed, and the window is looked up anew.
 *
 * Since: 0.33.0
 */
void
ai_conversation_set_model_catalog(
	AiConversation *self,
	AiModelCatalog *catalog
){
	g_return_if_fail(AI_IS_CONVERSATION(self));

	g_set_object(&self->catalog, catalog);
	refresh_window(self);
}

/**
 * ai_conversation_send_blocks_finish:
 * @self: an #AiConversation
 * @result: the #GAsyncResult
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether the turn succeeded
 *
 * Since: 0.33.0
 */
gboolean
ai_conversation_send_blocks_finish(
	AiConversation  *self,
	GAsyncResult    *result,
	GError         **error
){
	return ai_conversation_send_finish(self, result, error);
}

/**
 * ai_conversation_send_input_blocks_finish:
 * @self: an #AiConversation
 * @result: the #GAsyncResult
 * @out_command: (out) (optional) (nullable) (transfer full): the built-in the
 *   frontend must run, or %NULL when a turn was sent
 * @error: (nullable): return location for a #GError
 *
 * Returns: whether the turn or the command's resolution succeeded
 *
 * Since: 0.33.0
 */
gboolean
ai_conversation_send_input_blocks_finish(
	AiConversation   *self,
	GAsyncResult     *result,
	AiCommandResult **out_command,
	GError          **error
){
	return ai_conversation_send_input_finish(self, result, out_command, error);
}

/**
 * ai_conversation_set_usage_ledger:
 * @self: an #AiConversation
 * @ledger: (nullable): where every turn's usage is written, or %NULL
 * @thread: (nullable): the conversation's id in the ledger
 * @project: (nullable): the project it is for
 *
 * Files one record for each turn in a ledger from now on.
 *
 * Since: 0.33.0
 */
void
ai_conversation_set_usage_ledger(
	AiConversation *self,
	AiUsageLedger  *ledger,
	const gchar    *thread,
	const gchar    *project
){
	g_return_if_fail(AI_IS_CONVERSATION(self));

	g_set_object(&self->ledger, ledger);
	g_free(self->ledger_thread);
	self->ledger_thread = g_strdup(thread);
	g_free(self->ledger_project);
	self->ledger_project = g_strdup(project);
}

/**
 * ai_conversation_get_usage_ledger:
 * @self: an #AiConversation
 *
 * Returns: (transfer none) (nullable): where usage is written
 *
 * Since: 0.33.0
 */
AiUsageLedger *
ai_conversation_get_usage_ledger(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->ledger;
}

/**
 * ai_conversation_set_text_generator:
 * @self: an #AiConversation
 * @generator: (nullable): who suggests the next prompt, or %NULL for nobody
 *
 * Says who suggests the next prompt.
 *
 * Since: 0.33.0
 */
void
ai_conversation_set_text_generator(
	AiConversation  *self,
	AiTextGenerator *generator
){
	g_return_if_fail(AI_IS_CONVERSATION(self));

	g_set_object(&self->generator, generator);
}

/**
 * ai_conversation_get_text_generator:
 * @self: an #AiConversation
 *
 * Returns: (transfer none) (nullable): who suggests the next prompt
 *
 * Since: 0.33.0
 */
AiTextGenerator *
ai_conversation_get_text_generator(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->generator;
}

/**
 * ai_conversation_get_suggested_prompt:
 * @self: an #AiConversation
 *
 * Returns: (transfer none) (nullable): what could be asked next
 *
 * Since: 0.33.0
 */
const gchar *
ai_conversation_get_suggested_prompt(AiConversation *self)
{
	g_return_val_if_fail(AI_IS_CONVERSATION(self), NULL);

	return self->suggested_prompt;
}

/**
 * ai_conversation_apply_config:
 * @self: an #AiConversation
 * @config: whose settings
 *
 * Takes what a person chose in their configuration for every conversation:
 * #AiConversation:compact-at and #AiConversation:compact-idle from
 * `context:`, and #AiConversation:suggest-prompts from
 * `text-generation.suggest-prompts`. All are off when nothing says, and each
 * is a request nobody typed, so a frontend does not choose them by itself.
 * Call it when a conversation is made and when the configuration was read
 * again.
 *
 * Since: 0.33.0
 */
void
ai_conversation_apply_config(
	AiConversation *self,
	AiConfig       *config
){
	g_return_if_fail(AI_IS_CONVERSATION(self));
	g_return_if_fail(AI_IS_CONFIG(config));

	g_object_set(self,
	             "compact-at", ai_config_get_compact_at(config),
	             "compact-idle", ai_config_get_compact_idle(config),
	             "suggest-prompts", ai_config_get_suggest_prompts(config),
	             NULL);
}
