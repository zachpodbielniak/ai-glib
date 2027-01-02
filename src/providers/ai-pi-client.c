/*
 * ai-pi-client.c - Pi coding agent CLI client (pi)
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Wraps the `pi` coding agent in `--mode json`: one prompt, one JSON event
 * per line, exit.  Written from Pi's own documentation (docs/json.md,
 * docs/session-format.md and `pi --help` of pi 0.73.1, MIT); see
 * docs/providers/pi.org.
 *
 * Three things are easy to get wrong:
 *
 *  1. The exit status says nothing.  Print mode sets a failing status only
 *     in text mode; in json mode a refused request exits 0 and the failure
 *     is `stopReason: "error"` on the assistant message.
 *  2. An errored message is not the end.  Pi retries overloads itself and
 *     says so with auto_retry_start *after* the agent_end of the failed
 *     attempt, so the outcome is known only when the output ends.
 *  3. Pi asks for no permission: every enabled tool runs.  There is no
 *     skip-permissions property because there is nothing to skip.
 */

#include "config.h"

#include <string.h>
#include <json-glib/json-glib.h>

#include "providers/ai-pi-client.h"
#include "providers/ai-pi-client-internal.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-cli-limit-private.h"
#include "core/ai-error.h"
#include "core/ai-event.h"
#include "core/ai-json-util.h"
#include "core/ai-subprocess-util.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-result.h"
#include "model/ai-tool-use.h"

/* How long `pi --list-models` may take. */
#define PI_LIST_MODELS_TIMEOUT_MS (20000)

struct _AiPiClient
{
	AiCliClient parent_instance;

	gchar    *model_provider;
	gchar    *tools;
	gchar    *skills;
	gchar    *extensions;
	gchar    *session_dir;
	gboolean  no_extensions;
	gboolean  no_skills;
	gboolean  no_context_files;
	gboolean  offline;
	gboolean  continue_session;

	/* The file --append-system-prompt names; ours to remove. */
	gchar    *system_prompt_path;

	/* What the run being read has said so far. */
	gchar        *last_error;
	AiStopReason  attempt_stop;
	gboolean      started;             /* this run said that it began */
	gboolean      message_streamed;
	gint64        input_tokens;
	gint64        output_tokens;
	gint64        cache_read;
	gint64        cache_write;
	gdouble       cost;
	gboolean      saw_cost;
};

static void ai_pi_client_provider_init(AiProviderInterface *iface);
static void ai_pi_client_streamable_init(AiStreamableInterface *iface);

/**
 * AiPiClient:
 *
 * The Pi coding agent, as a CLI provider.
 */
G_DEFINE_TYPE_WITH_CODE(AiPiClient, ai_pi_client, AI_TYPE_CLI_CLIENT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                              ai_pi_client_provider_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE,
                                              ai_pi_client_streamable_init))

enum
{
	PROP_0,
	PROP_MODEL_PROVIDER,
	PROP_TOOLS,
	PROP_SKILLS,
	PROP_EXTENSIONS,
	PROP_SESSION_DIR,
	PROP_NO_EXTENSIONS,
	PROP_NO_SKILLS,
	PROP_NO_CONTEXT_FILES,
	PROP_OFFLINE,
	PROP_CONTINUE_SESSION,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

/* The string property @prop_id is kept in, or NULL for a boolean one. */
static gchar **
string_slot(AiPiClient *self, guint prop_id)
{
	switch (prop_id)
	{
		case PROP_MODEL_PROVIDER: return &self->model_provider;
		case PROP_TOOLS:          return &self->tools;
		case PROP_SKILLS:         return &self->skills;
		case PROP_EXTENSIONS:     return &self->extensions;
		case PROP_SESSION_DIR:    return &self->session_dir;
		default:                  return NULL;
	}
}

static gboolean *
boolean_slot(AiPiClient *self, guint prop_id)
{
	switch (prop_id)
	{
		case PROP_NO_EXTENSIONS:    return &self->no_extensions;
		case PROP_NO_SKILLS:        return &self->no_skills;
		case PROP_NO_CONTEXT_FILES: return &self->no_context_files;
		case PROP_OFFLINE:          return &self->offline;
		case PROP_CONTINUE_SESSION: return &self->continue_session;
		default:                    return NULL;
	}
}

static void
ai_pi_client_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiPiClient *self = AI_PI_CLIENT(object);
	gchar **text = string_slot(self, prop_id);
	gboolean *flag = boolean_slot(self, prop_id);

	if (text != NULL)
		g_value_set_string(value, *text);
	else if (flag != NULL)
		g_value_set_boolean(value, *flag);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
}

static void
ai_pi_client_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiPiClient *self = AI_PI_CLIENT(object);
	gchar **text = string_slot(self, prop_id);
	gboolean *flag = boolean_slot(self, prop_id);

	if (text != NULL)
	{
		g_free(*text);
		*text = g_value_dup_string(value);
	}
	else if (flag != NULL)
		*flag = g_value_get_boolean(value);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
}

/* ── The command line ────────────────────────────────────────────── */

static gchar *
ai_pi_client_get_executable_path(AiCliClient *client)
{
	const gchar *env_path = g_getenv("PI_PATH");

	(void)client;

	return g_strdup(env_path != NULL && env_path[0] != '\0' ? env_path : "pi");
}

/*
 * Pi's --thinking for an effort level: off, minimal, low, medium, high,
 * xhigh.  There is no "max", so it folds onto xhigh.  An empty one passes nothing:
 * Pi then uses the level in its own settings.
 */
static const gchar *
pi_thinking_arg(const gchar *effort)
{
	if (effort == NULL || effort[0] == '\0')
		return NULL;
	if (!ai_effort_level_is_valid(effort))
	{
		g_message("pi: unknown effort level '%s'; omitting --thinking", effort);
		return NULL;
	}
	if (g_str_equal(effort, "max"))
		return "xhigh";

	return effort;
}

static void
emit_value_flag(GPtrArray *args, const gchar *flag, const gchar *value)
{
	if (value == NULL || value[0] == '\0')
		return;

	g_ptr_array_add(args, g_strdup(flag));
	g_ptr_array_add(args, g_strdup(value));
}

static void
emit_repeated_flag(GPtrArray *args, const gchar *flag, const gchar *csv)
{
	g_auto(GStrv) parts = NULL;
	guint i;

	if (csv == NULL || csv[0] == '\0')
		return;

	parts = g_strsplit(csv, ",", -1);
	for (i = 0; parts[i] != NULL; i++)
		emit_value_flag(args, flag, g_strstrip(parts[i]));
}

/* The launch wrote the file: remember it, so the next turn removes it. */
static void
on_system_prompt_spilled(
	AiCliClient *client,
	const gchar *word,
	const gchar *path,
	gpointer     user_data
){
	AiPiClient *self = AI_PI_CLIENT(client);

	(void)word;
	(void)user_data;

	if (self->system_prompt_path != NULL &&
	    g_strcmp0(self->system_prompt_path, path) != 0)
		ai_cli_unlink_in_background(self->system_prompt_path);
	g_free(self->system_prompt_path);
	self->system_prompt_path = g_strdup(path);
}

/*
 * The system prompt, appended to Pi's own.  The flag takes text or the name
 * of a file with the text, and always a file here: a prompt can outgrow one
 * argv word, it would show in `ps`, and Pi reads a text that happens to
 * name an existing file as that file.  Pi does not store it with the
 * session, so it goes on every turn.
 */
static gboolean
emit_system_prompt(AiPiClient *self, GPtrArray *args, const gchar *text)
{
	g_autoptr(GBytes) contents = NULL;
	g_autoptr(GError) error = NULL;
	gchar *word;

	ai_cli_client_retire_path(AI_CLI_CLIENT(self), self->system_prompt_path);
	g_clear_pointer(&self->system_prompt_path, g_free);

	if (text == NULL || text[0] == '\0')
		return TRUE;

	contents = g_bytes_new(text, strlen(text));
	word = ai_cli_client_spill(AI_CLI_CLIENT(self),
	                           "ai-glib-pi-system-prompt-XXXXXX", contents,
	                           on_system_prompt_spilled, NULL, &error);
	if (word == NULL)
	{
		g_message("pi: could not write the system prompt: %s", error->message);
		return FALSE;
	}

	g_ptr_array_add(args, g_strdup("--append-system-prompt"));
	g_ptr_array_add(args, word);

	return TRUE;
}

static void
emit_tool_args(AiPiClient *self, GPtrArray *args)
{
	if (ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
	{
		/*
		 * --no-tools covers built-in and extension tools; the extensions
		 * themselves are code Pi would load into its own process, so they
		 * go too.  Pi has no MCP client.
		 */
		g_ptr_array_add(args, g_strdup("--no-tools"));
		g_ptr_array_add(args, g_strdup("--no-extensions"));
		return;
	}

	emit_value_flag(args, "--tools", self->tools);
	if (self->no_extensions)
		g_ptr_array_add(args, g_strdup("--no-extensions"));
	emit_repeated_flag(args, "--extension", self->extensions);
}

/*
 * Which conversation to open.  --fork replaces --session and refuses
 * --continue, so a fork needs an id.  FALSE when one was asked for without.
 */
static gboolean
emit_session_args(AiPiClient *self, GPtrArray *args)
{
	AiCliClient *client = AI_CLI_CLIENT(self);
	const gchar *id = ai_cli_client_get_session_id(client);
	gboolean has_id = id != NULL && id[0] != '\0';

	emit_value_flag(args, "--session-dir", self->session_dir);

	if (!ai_cli_client_get_session_persistence(client))
	{
		g_ptr_array_add(args, g_strdup("--no-session"));
		return TRUE;
	}

	if (ai_cli_client_get_fork_session(client) && has_id)
		emit_value_flag(args, "--fork", id);
	else if (has_id)
		emit_value_flag(args, "--session", id);
	else if (self->continue_session && ai_cli_client_get_fork_session(client))
	{
		g_message("pi: a session is forked by its id; "
		          "--fork cannot be combined with --continue");
		return FALSE;
	}
	else if (self->continue_session)
		g_ptr_array_add(args, g_strdup("--continue"));

	return TRUE;
}

/* A new run: nothing of the last one's outcome or usage may leak in. */
static void
pi_run_reset(AiPiClient *self)
{
	g_clear_pointer(&self->last_error, g_free);
	self->attempt_stop = AI_STOP_REASON_NONE;
	self->started = FALSE;
	self->message_streamed = FALSE;
	self->input_tokens = 0;
	self->output_tokens = 0;
	self->cache_read = 0;
	self->cache_write = 0;
	self->cost = 0.0;
	self->saw_cost = FALSE;
}

static gchar **
ai_pi_client_build_argv(
	AiCliClient *client,
	GList       *messages,
	const gchar *system_prompt,
	gint         max_tokens,
	gboolean     streaming
){
	AiPiClient *self = AI_PI_CLIENT(client);
	g_autoptr(GPtrArray) args = g_ptr_array_new_with_free_func(g_free);
	const gchar *model = ai_cli_client_get_model(client);

	(void)messages;      /* the prompt goes on stdin */
	(void)max_tokens;    /* pi has no such flag */
	(void)streaming;     /* --mode json always streams */

	pi_run_reset(self);

	g_ptr_array_add(args, g_strdup("pi"));
	g_ptr_array_add(args, g_strdup("--mode"));
	g_ptr_array_add(args, g_strdup("json"));

	emit_value_flag(args, "--provider", self->model_provider);
	if (g_strcmp0(model, AI_PI_DEFAULT_MODEL) != 0)
		emit_value_flag(args, "--model", model);
	emit_value_flag(args, "--thinking",
	                pi_thinking_arg(ai_cli_client_get_effort_level(client)));

	if (!emit_session_args(self, args))
		return NULL;
	emit_tool_args(self, args);

	if (self->no_skills)
		g_ptr_array_add(args, g_strdup("--no-skills"));
	emit_repeated_flag(args, "--skill", self->skills);
	if (self->no_context_files)
		g_ptr_array_add(args, g_strdup("--no-context-files"));
	if (self->offline)
		g_ptr_array_add(args, g_strdup("--offline"));

	if (!emit_system_prompt(self, args, system_prompt))
		return NULL;

	g_ptr_array_add(args, NULL);

	return (gchar **)g_ptr_array_free(g_steal_pointer(&args), FALSE);
}

/* Pi reads a piped stdin to its end and takes it as the message. */
static gchar *
ai_pi_client_build_stdin(AiCliClient *client, GList *messages)
{
	GString *prompt = g_string_new("");
	GList *l;

	for (l = ai_cli_client_messages_for_prompt(client, messages);
	     l != NULL; l = l->next)
	{
		g_autofree gchar *text = ai_cli_client_project_message(l->data);

		if (text == NULL || text[0] == '\0')
			continue;
		if (prompt->len > 0)
			g_string_append(prompt, "\n\n");
		g_string_append(prompt, text);
	}

	ai_cli_client_append_turn_suffix(client, prompt);

	return g_string_free(prompt, FALSE);
}

/* ── Reading the events ──────────────────────────────────────────── */

/* The text blocks of a message or a tool result, joined. */
static gchar *
pi_content_text(JsonObject *obj)
{
	JsonArray *content = ai_json_get_array(obj, "content");
	GString *text = g_string_new("");
	guint n = content != NULL ? json_array_get_length(content) : 0;
	guint i;

	for (i = 0; i < n; i++)
	{
		JsonObject *block = ai_json_array_get_object(content, i);
		const gchar *part = ai_json_get_string(block, "text", NULL);

		if (part != NULL &&
		    g_strcmp0(ai_json_get_string(block, "type", NULL), "text") == 0)
			g_string_append(text, part);
	}

	return g_string_free(text, FALSE);
}

static gint
pi_tokens(gint64 value)
{
	return (gint)CLAMP(value, 0, G_MAXINT);
}

static gint64
pi_add_tokens(gint64 total, gint64 more)
{
	if (more <= 0)
		return total;

	return more > G_MAXINT - total ? G_MAXINT : total + more;
}

/* One model call's usage; a turn is the sum of its calls. */
static void
pi_count_usage(AiPiClient *self, AiResponse *response, JsonObject *message)
{
	JsonObject *usage = ai_json_get_object(message, "usage");
	JsonObject *cost;
	g_autoptr(AiUsage) total = NULL;

	if (usage == NULL)
		return;

	self->input_tokens = pi_add_tokens(self->input_tokens,
		ai_json_get_int(usage, "input", 0));
	self->output_tokens = pi_add_tokens(self->output_tokens,
		ai_json_get_int(usage, "output", 0));
	self->cache_read = pi_add_tokens(self->cache_read,
		ai_json_get_int(usage, "cacheRead", 0));
	self->cache_write = pi_add_tokens(self->cache_write,
		ai_json_get_int(usage, "cacheWrite", 0));

	cost = ai_json_get_object(usage, "cost");
	if (cost != NULL && ai_json_get_node(cost, "total") != NULL)
	{
		self->cost += ai_json_get_double(cost, "total", 0.0);
		self->saw_cost = TRUE;
	}

	total = ai_usage_new(pi_tokens(self->input_tokens),
	                     pi_tokens(self->output_tokens));
	ai_usage_set_cache_tokens(total, pi_tokens(self->cache_read),
	                          pi_tokens(self->cache_write));
	ai_response_set_usage(response, total);
	if (self->saw_cost)
		ai_response_set_cost_micros(response,
			ai_cli_client_cost_micros(self->cost));
}

/* A finished assistant message: its text, its usage and how it ended. */
static void
pi_message_end(
	AiPiClient *self,
	AiResponse *response,
	JsonObject *message,
	GPtrArray  *events
){
	const gchar *reason;
	g_autofree gchar *text = NULL;

	if (g_strcmp0(ai_json_get_string(message, "role", NULL), "assistant") != 0)
		return;

	pi_count_usage(self, response, message);

	reason = ai_json_get_string(message, "stopReason", "");
	if (g_str_equal(reason, "error") || g_str_equal(reason, "aborted"))
	{
		const gchar *why = ai_json_get_string(message, "errorMessage", NULL);

		g_free(self->last_error);
		self->last_error = why != NULL && why[0] != '\0'
			? g_strdup(why)
			: g_strdup_printf("the request was %s",
			                  g_str_equal(reason, "error") ? "refused" : "aborted");
		self->attempt_stop = AI_STOP_REASON_NONE;
		return;
	}

	g_clear_pointer(&self->last_error, g_free);
	self->attempt_stop = g_str_equal(reason, "length")
		? AI_STOP_REASON_MAX_TOKENS : AI_STOP_REASON_END_TURN;

	text = pi_content_text(message);
	if (text[0] != '\0')
	{
		g_autoptr(AiTextContent) block = ai_text_content_new(text);

		ai_response_add_content_block(response,
			(AiContentBlock *)g_steal_pointer(&block));
		if (!self->message_streamed)
			g_ptr_array_add(events, ai_event_new_text_delta(text));
	}
}

static void
pi_tool_event(JsonObject *obj, gboolean finished, GPtrArray *events)
{
	const gchar *id = ai_json_get_string(obj, "toolCallId", NULL);
	const gchar *name = ai_json_get_string(obj, "toolName", NULL);

	if (id == NULL || name == NULL)
		return;

	if (finished)
	{
		g_autofree gchar *text =
			pi_content_text(ai_json_get_object(obj, "result"));
		g_autoptr(AiToolResult) result = ai_tool_result_new_with_name(
			id, name, text, ai_json_get_boolean(obj, "isError", FALSE));

		g_ptr_array_add(events, ai_event_new_tool_finished(NULL, result));
	}
	else
	{
		g_autoptr(AiToolUse) use =
			ai_tool_use_new(id, name, ai_json_get_node(obj, "args"));

		g_ptr_array_add(events, ai_event_new_tool_started(use));
	}
}

static void
pi_message_update(AiPiClient *self, JsonObject *obj, GPtrArray *events)
{
	JsonObject *update = ai_json_get_object(obj, "assistantMessageEvent");
	const gchar *kind = ai_json_get_string(update, "type", "");
	const gchar *delta = ai_json_get_string(update, "delta", NULL);

	if (delta == NULL || delta[0] == '\0')
		return;

	if (g_str_equal(kind, "text_delta"))
	{
		self->message_streamed = TRUE;
		g_ptr_array_add(events, ai_event_new_text_delta(delta));
	}
	else if (g_str_equal(kind, "thinking_delta"))
		g_ptr_array_add(events, ai_event_new_thinking_delta(delta));
}

static gboolean
ai_pi_client_parse_stream_events(
	AiCliClient  *client,
	const gchar  *line,
	AiResponse   *response,
	GPtrArray    *events,
	GError      **error
){
	AiPiClient *self = AI_PI_CLIENT(client);
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;
	const gchar *type;

	(void)error;

	if (line == NULL || line[0] == '\0')
		return TRUE;

	/* An extension may print to stdout; a line that is not JSON is not ours. */
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, line, -1, NULL))
		return TRUE;
	obj = ai_json_root_object(parser);
	type = ai_json_get_string(obj, "type", NULL);
	if (type == NULL)
		return TRUE;

	if (g_str_equal(type, "session"))
	{
		const gchar *id = ai_json_get_string(obj, "id", NULL);

		if (id != NULL && id[0] != '\0' &&
		    ai_cli_client_get_session_persistence(client))
			ai_cli_client_set_session_id(client, id);
	}
	else if (g_str_equal(type, "agent_start"))
	{
		ai_response_set_stop_reason(response, AI_STOP_REASON_NONE);
		/* A retry starts Pi's agent again, and not the turn. */
		if (!self->started)
			g_ptr_array_add(events, ai_event_new(AI_EVENT_STREAM_START));
		self->started = TRUE;
	}
	else if (g_str_equal(type, "message_start"))
		self->message_streamed = FALSE;
	else if (g_str_equal(type, "message_update"))
		pi_message_update(self, obj, events);
	else if (g_str_equal(type, "message_end"))
		pi_message_end(self, response, ai_json_get_object(obj, "message"), events);
	else if (g_str_equal(type, "tool_execution_start"))
		pi_tool_event(obj, FALSE, events);
	else if (g_str_equal(type, "tool_execution_end"))
		pi_tool_event(obj, TRUE, events);
	else if (g_str_equal(type, "agent_end"))
	{
		/* NONE after a failed attempt; a retry may still follow. */
		ai_response_set_stop_reason(response, self->attempt_stop);
		g_ptr_array_add(events, ai_event_new_usage(
			ai_response_get_usage(response),
			ai_response_get_cost_micros(response)));
	}
	else if (g_str_equal(type, "auto_retry_start"))
	{
		g_autofree gchar *note = g_strdup_printf("Pi is retrying: %s",
			ai_json_get_string(obj, "errorMessage", "the request failed"));

		g_ptr_array_add(events, ai_event_new_status(note));
	}
	else if (g_str_equal(type, "compaction_start"))
		g_ptr_array_add(events, ai_event_new_status("Pi is compacting its context"));

	return TRUE;
}

static gboolean
ai_pi_client_parse_stream_line(
	AiCliClient  *client,
	const gchar  *line,
	AiResponse   *response,
	gchar       **delta_text,
	GError      **error
){
	g_autoptr(GPtrArray) events =
		g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);

	*delta_text = NULL;
	if (!ai_pi_client_parse_stream_events(client, line, response, events, error))
		return FALSE;
	*delta_text = ai_cli_client_events_to_delta(events);

	return TRUE;
}

/*
 * The output ended and the run did not: what Pi last said went wrong, or
 * that it stopped short.  Its exit status is 0 either way.
 */
static gboolean
pi_check_finished(AiPiClient *self, AiResponse *response, GError **error)
{
	if (ai_response_get_stop_reason(response) != AI_STOP_REASON_NONE)
		return TRUE;

	ai_cli_client_note_failed_usage(AI_CLI_CLIENT(self), response);
	if (self->last_error != NULL)
		g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION, "%s",
		            self->last_error);
	else
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
		                    "Pi's output ended before the turn did");

	return FALSE;
}

/* The synchronous path hands over the same event lines all at once. */
static AiResponse *
ai_pi_client_parse_json_output(
	AiCliClient *client,
	const gchar *json,
	GError     **error
){
	g_autoptr(AiResponse) response =
		ai_response_new("", ai_cli_client_get_model(client));
	g_auto(GStrv) lines = g_strsplit(json != NULL ? json : "", "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		g_autoptr(GPtrArray) events =
			g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);

		if (!ai_pi_client_parse_stream_events(client, lines[i], response,
		                                      events, error))
			return NULL;
	}

	if (!pi_check_finished(AI_PI_CLIENT(client), response, error))
		return NULL;

	return (AiResponse *)g_steal_pointer(&response);
}

/* ── GObject ─────────────────────────────────────────────────────── */

static void
ai_pi_client_finalize(GObject *object)
{
	AiPiClient *self = AI_PI_CLIENT(object);

	if (self->system_prompt_path != NULL &&
	    !ai_cli_client_is_spill_word(self->system_prompt_path))
		ai_cli_unlink_in_background(self->system_prompt_path);
	g_free(self->system_prompt_path);
	g_free(self->model_provider);
	g_free(self->tools);
	g_free(self->skills);
	g_free(self->extensions);
	g_free(self->session_dir);
	g_free(self->last_error);

	G_OBJECT_CLASS(ai_pi_client_parent_class)->finalize(object);
}

/*
 * Pi relays what the model's service answered, so the phrases are the
 * services'.  The first two are Pi's own ("No API key found for ...", its
 * docs/providers.md and `pi --list-models` with nothing signed in); the
 * rest are HTTP statuses' names and Anthropic's and OpenAI's published
 * error types.
 */
static const AiCliLimitPattern pi_limit_patterns[] = {
	{ AI_ERROR_INVALID_API_KEY, "no api key" },
	{ AI_ERROR_INVALID_API_KEY, "no models available" },
	{ AI_ERROR_INVALID_API_KEY, "authentication_error" },
	{ AI_ERROR_INVALID_API_KEY, "invalid_api_key" },
	{ AI_ERROR_INVALID_API_KEY, "unauthorized" },
	{ AI_ERROR_SESSION_LIMIT, "usage limit" },
	{ AI_ERROR_INSUFFICIENT_QUOTA, "insufficient_quota" },
	{ AI_ERROR_RATE_LIMITED, "rate_limit" },
	{ AI_ERROR_RATE_LIMITED, "rate limit" },
	{ AI_ERROR_RATE_LIMITED, "too many requests" },
	{ 0, NULL }
};

/* PI_CODING_AGENT_DIR holds auth.json, settings and sessions. */
static const gchar * const pi_config_dir_env[] = {
	"PI_CODING_AGENT_DIR", NULL
};

static void
install_string(guint id, const gchar *name, const gchar *nick, const gchar *blurb)
{
	properties[id] = g_param_spec_string(name, nick, blurb, NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
}

static void
install_boolean(guint id, const gchar *name, const gchar *nick, const gchar *blurb)
{
	properties[id] = g_param_spec_boolean(name, nick, blurb, FALSE,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
}

/* Pi has no approvals: what it may use, it uses. */
static const AiCliModeRow pi_modes[] = {
	{ AI_PERMISSION_MODE_FULL_ACCESS, TRUE, NULL, NULL },
	{ AI_PERMISSION_MODE_DEFAULT, FALSE, NULL, NULL }
};

static void
ai_pi_client_class_init(AiPiClientClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	AiCliClientClass *cli_class = AI_CLI_CLIENT_CLASS(klass);

	object_class->finalize = ai_pi_client_finalize;
	object_class->get_property = ai_pi_client_get_property;
	object_class->set_property = ai_pi_client_set_property;

	ai_cli_limit_register(G_TYPE_FROM_CLASS(klass), "pi", pi_limit_patterns);
	ai_cli_client_class_set_modes(cli_class, pi_modes, NULL,
		"pi runs every tool it has without asking; its tools setting is what "
		"limits it.");
	cli_class->get_executable_path = ai_pi_client_get_executable_path;
	cli_class->build_argv = ai_pi_client_build_argv;
	cli_class->build_stdin = ai_pi_client_build_stdin;
	cli_class->parse_json_output = ai_pi_client_parse_json_output;
	cli_class->parse_stream_line = ai_pi_client_parse_stream_line;
	cli_class->parse_stream_events = ai_pi_client_parse_stream_events;
	cli_class->check_exit_status = TRUE;
	cli_class->config_dir_env = pi_config_dir_env;
	/* `--fork <path|id>`, pi 0.73.1's --help. */
	cli_class->fork_support = AI_CLI_FORK_SUPPORT_AT_END;
	/* `--no-tools`: "Disable all tools by default (built-in and extension)". */
	cli_class->can_disable_tools = TRUE;
	cli_class->confine_tools_refusal =
		"pi has no MCP client, so with its own tools taken away it would "
		"have none; use tools-disabled for that";

	/**
	 * AiPiClient:model-provider:
	 *
	 * The service whose model to use (`--provider`), when
	 * #AiCliClient:model does not name it itself as "provider/model".
	 *
	 * Since: 0.33.0
	 */
	install_string(PROP_MODEL_PROVIDER, "model-provider", "Model Provider",
	               "The service the model belongs to (--provider)");
	/**
	 * AiPiClient:tools:
	 *
	 * The only tools Pi may use, comma-separated (`--tools`); %NULL for
	 * Pi's default set.  `read,grep,find,ls` is read-only.
	 *
	 * Since: 0.33.0
	 */
	install_string(PROP_TOOLS, "tools", "Tools",
	               "Comma-separated allowlist of tools (--tools)");
	/**
	 * AiPiClient:skills:
	 *
	 * Comma-separated skill files or directories to load (`--skill`).
	 *
	 * Since: 0.33.0
	 */
	install_string(PROP_SKILLS, "skills", "Skills",
	               "Comma-separated skill paths (--skill)");
	/**
	 * AiPiClient:extensions:
	 *
	 * Comma-separated extension files to load (`--extension`).
	 *
	 * Since: 0.33.0
	 */
	install_string(PROP_EXTENSIONS, "extensions", "Extensions",
	               "Comma-separated extension files (--extension)");
	/**
	 * AiPiClient:session-dir:
	 *
	 * Where Pi keeps its sessions (`--session-dir`).
	 *
	 * Since: 0.33.0
	 */
	install_string(PROP_SESSION_DIR, "session-dir", "Session Directory",
	               "Directory sessions are stored in (--session-dir)");
	/**
	 * AiPiClient:no-extensions:
	 *
	 * Whether extension discovery is off (`--no-extensions`).
	 *
	 * Since: 0.33.0
	 */
	install_boolean(PROP_NO_EXTENSIONS, "no-extensions", "No Extensions",
	                "Do not discover extensions (--no-extensions)");
	/**
	 * AiPiClient:no-skills:
	 *
	 * Whether skill discovery is off (`--no-skills`).
	 *
	 * Since: 0.33.0
	 */
	install_boolean(PROP_NO_SKILLS, "no-skills", "No Skills",
	                "Do not discover skills (--no-skills)");
	/**
	 * AiPiClient:no-context-files:
	 *
	 * Whether AGENTS.md and CLAUDE.md are left unread
	 * (`--no-context-files`).
	 *
	 * Since: 0.33.0
	 */
	install_boolean(PROP_NO_CONTEXT_FILES, "no-context-files", "No Context Files",
	                "Do not read AGENTS.md or CLAUDE.md (--no-context-files)");
	/**
	 * AiPiClient:offline:
	 *
	 * Whether Pi skips its own network work at startup, such as update
	 * checks (`--offline`).  Model calls still go out.
	 *
	 * Since: 0.33.0
	 */
	install_boolean(PROP_OFFLINE, "offline", "Offline",
	                "Skip network work at startup (--offline)");
	/**
	 * AiPiClient:continue-session:
	 *
	 * Continue the newest session of the working directory (`--continue`).
	 * An explicit #AiCliClient:session-id wins over it.
	 *
	 * Since: 0.33.0
	 */
	install_boolean(PROP_CONTINUE_SESSION, "continue-session", "Continue Session",
	                "Continue the most recent session (--continue)");

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_pi_client_init(AiPiClient *self)
{
	ai_cli_client_set_model(AI_CLI_CLIENT(self), AI_PI_DEFAULT_MODEL);
}

/* ── AiProvider ──────────────────────────────────────────────────── */

static AiProviderType
ai_pi_client_get_provider_type(AiProvider *provider)
{
	(void)provider;
	return AI_PROVIDER_PI;
}

static const gchar *
ai_pi_client_get_name(AiProvider *provider)
{
	(void)provider;
	return "Pi";
}

static const gchar *
ai_pi_client_get_default_model(AiProvider *provider)
{
	(void)provider;
	return AI_PI_DEFAULT_MODEL;
}

static void
ai_pi_client_chat_async(
	AiProvider          *provider,
	GList               *messages,
	const gchar         *system_prompt,
	gint                 max_tokens,
	GList               *tools,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	(void)tools;    /* Pi runs its own */

	ai_cli_client_stream_run_async(AI_CLI_CLIENT(provider), messages,
	                               system_prompt, max_tokens, cancellable,
	                               callback, user_data);
}

static AiResponse *
ai_pi_client_chat_finish(
	AiProvider    *provider,
	GAsyncResult  *result,
	GError       **error
){
	g_autoptr(AiResponse) response = NULL;
	GError *local_error = NULL;

	response = ai_cli_client_stream_run_finish(AI_CLI_CLIENT(provider),
	                                           result, error);
	if (response == NULL)
		return NULL;

	if (!pi_check_finished(AI_PI_CLIENT(provider), response, &local_error))
	{
		ai_cli_limit_reclassify(AI_CLI_CLIENT(provider), &local_error);
		g_propagate_error(error, local_error);
		return NULL;
	}

	return (AiResponse *)g_steal_pointer(&response);
}

static void
free_string_list(gpointer data)
{
	g_list_free_full(data, g_free);
}

GList *
ai_pi_client_parse_model_table(const gchar *text)
{
	g_auto(GStrv) lines = g_strsplit(text != NULL ? text : "", "\n", -1);
	gboolean in_table = FALSE;
	GList *models = NULL;
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		g_auto(GStrv) columns = g_strsplit_set(g_strstrip(lines[i]), " \t", 2);
		gchar *model;

		if (columns[0] == NULL || columns[1] == NULL)
			continue;
		model = g_strchug(columns[1]);
		model[strcspn(model, " \t")] = '\0';
		if (!in_table)
		{
			in_table = g_str_equal(columns[0], "provider") &&
			           g_str_equal(model, "model");
			continue;
		}
		models = g_list_prepend(models,
			g_strdup_printf("%s/%s", columns[0], model));
	}

	return g_list_reverse(models);
}

static void
on_models_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	GError *error = NULL;

	if (!ai_subprocess_communicate_tail_finish(G_SUBPROCESS(source), result,
	                                           &out, &err, &error))
	{
		ai_subprocess_kill_tree_async(G_SUBPROCESS(source),
		                              AI_SUBPROCESS_TREE_GRACE_MS);
		g_task_return_error(task, error);
		return;
	}
	if (!g_subprocess_get_successful(G_SUBPROCESS(source)))
	{
		g_task_return_error(task,
			ai_cli_client_new_exit_error(G_SUBPROCESS(source),
			                             AI_ERROR_CLI_EXECUTION, err, out));
		return;
	}

	g_task_return_pointer(task, ai_pi_client_parse_model_table(out),
	                      free_string_list);
}

static gchar **
build_models_argv(AiCliClient *client, gpointer data, gchar **out_stdin)
{
	const gchar *argv[] = { "pi", "--list-models", "--offline",
	                        "--no-extensions", NULL };

	(void)client;
	(void)data;
	*out_stdin = NULL;

	return g_strdupv((gchar **)argv);
}

/* The caller's cancel and our deadline both end at one cancellable. */
static gboolean
on_models_deadline(gpointer user_data)
{
	g_cancellable_cancel(G_CANCELLABLE(user_data));
	return G_SOURCE_REMOVE;
}

static void
cancel_relay(GCancellable *outer, gpointer inner)
{
	(void)outer;
	g_cancellable_cancel(G_CANCELLABLE(inner));
}

typedef struct
{
	GSource      *deadline;
	GCancellable *outer;
	gulong        relay;
} PiListing;

static void
pi_listing_free(gpointer data)
{
	PiListing *listing = data;

	if (listing->deadline != NULL)
	{
		g_source_destroy(listing->deadline);
		g_source_unref(listing->deadline);
	}
	if (listing->relay != 0)
		g_cancellable_disconnect(listing->outer, listing->relay);
	g_clear_object(&listing->outer);
	g_free(listing);
}

static void
on_models_prepared(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GCancellable) stop = g_cancellable_new();
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *input = NULL;
	GCancellable *outer = g_task_get_cancellable(task);
	PiListing *listing;
	GError *error = NULL;

	argv = ai_cli_client_prepare_launch_finish(AI_CLI_CLIENT(source), result,
	                                           &input, &error);
	/* Without a terminal pi prints the table on stderr (0.73.1). */
	if (argv != NULL)
		child = ai_cli_client_spawn(AI_CLI_CLIENT(source),
			(const gchar * const *)argv,
			G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE,
			&error);
	if (child == NULL)
	{
		g_task_return_error(task, error);
		return;
	}

	listing = g_new0(PiListing, 1);
	listing->deadline = g_timeout_source_new(PI_LIST_MODELS_TIMEOUT_MS);
	g_source_set_callback(listing->deadline, on_models_deadline,
	                      g_object_ref(stop), g_object_unref);
	g_source_attach(listing->deadline, g_main_context_get_thread_default());
	g_task_set_task_data(task, listing, pi_listing_free);

	ai_subprocess_communicate_tail_async(child, NULL, stop, on_models_read,
	                                     g_object_ref(task));
	if (outer != NULL)
	{
		listing->outer = g_object_ref(outer);
		listing->relay = g_cancellable_connect(outer, G_CALLBACK(cancel_relay),
		                                       g_object_ref(stop), g_object_unref);
	}
}

static void
ai_pi_client_list_models_async(
	AiProvider          *provider,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(provider, cancellable, callback, user_data);

	ai_cli_client_prepare_argv_async(AI_CLI_CLIENT(provider), build_models_argv,
	                                 NULL, cancellable, on_models_prepared, task);
}

static GList *
ai_pi_client_list_models_finish(
	AiProvider    *provider,
	GAsyncResult  *result,
	GError       **error
){
	(void)provider;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_pi_client_provider_init(AiProviderInterface *iface)
{
	iface->get_provider_type = ai_pi_client_get_provider_type;
	iface->get_name = ai_pi_client_get_name;
	iface->get_default_model = ai_pi_client_get_default_model;
	iface->chat_async = ai_pi_client_chat_async;
	iface->chat_finish = ai_pi_client_chat_finish;
	iface->list_models_async = ai_pi_client_list_models_async;
	iface->list_models_finish = ai_pi_client_list_models_finish;
}

static void
ai_pi_client_chat_stream_async(
	AiStreamable        *streamable,
	GList               *messages,
	const gchar         *system_prompt,
	gint                 max_tokens,
	GList               *tools,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ai_pi_client_chat_async(AI_PROVIDER(streamable), messages, system_prompt,
	                        max_tokens, tools, cancellable, callback, user_data);
}

static AiResponse *
ai_pi_client_chat_stream_finish(
	AiStreamable  *streamable,
	GAsyncResult  *result,
	GError       **error
){
	return ai_pi_client_chat_finish(AI_PROVIDER(streamable), result, error);
}

static void
ai_pi_client_streamable_init(AiStreamableInterface *iface)
{
	iface->chat_stream_async = ai_pi_client_chat_stream_async;
	iface->chat_stream_finish = ai_pi_client_chat_stream_finish;
}

/**
 * ai_pi_client_new:
 *
 * Creates a client for the Pi coding agent.  `pi` must be on `PATH`, or
 * named by `PI_PATH`.
 *
 * Returns: (transfer full): a new #AiPiClient
 *
 * Since: 0.33.0
 */
AiPiClient *
ai_pi_client_new(void)
{
	return (AiPiClient *)g_object_new(AI_TYPE_PI_CLIENT, NULL);
}

/**
 * ai_pi_client_new_with_config:
 * @config: an #AiConfig
 *
 * Creates a client for the Pi coding agent with the given configuration.
 *
 * Returns: (transfer full): a new #AiPiClient
 *
 * Since: 0.33.0
 */
AiPiClient *
ai_pi_client_new_with_config(AiConfig *config)
{
	return (AiPiClient *)g_object_new(AI_TYPE_PI_CLIENT, "config", config, NULL);
}
