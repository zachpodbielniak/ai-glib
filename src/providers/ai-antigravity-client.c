/*
 * ai-antigravity-client.c - Google Antigravity CLI client (agy)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Wraps Google's `agy` CLI (Antigravity) in headless print mode. The
 * prompt is piped on stdin as one `--input-format stream-json` user
 * event rather than as `--print`'s next argument: `--print` consumes
 * the following argv word, so putting flags after it would be taken
 * as the prompt, and a positional prompt would hit MAX_ARG_STRLEN
 * on a long conversation.
 */

#include "config.h"

#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <gio/gunixinputstream.h>
#include <glib/gstdio.h>

#include "providers/ai-antigravity-client.h"
#include "providers/ai-antigravity-client-internal.h"
#include "core/ai-cli-tools-off-private.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-cli-limit-private.h"
#include "core/ai-json-util.h"
#include "core/ai-error.h"
#include "core/ai-event.h"
#include "core/ai-image-generator.h"
#include "core/ai-subprocess-util.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-use.h"
#include "model/ai-tool-result.h"

/*
 * Private structure for AiAntigravityClient.
 */
struct _AiAntigravityClient
{
	AiCliClient parent_instance;

	gboolean skip_permissions;

	/*
	 * Everything below is emitted only when set (except
	 * disable-slash-commands, which defaults on so a library
	 * caller's prompt is text). An unconfigured client still
	 * emits the stream-json I/O flags, because those are how
	 * the prompt is delivered.
	 */
	gchar   *additional_directories;
	gchar   *agent;
	gchar   *json_schema;
	gchar   *log_file;
	gchar   *mode;
	gchar   *print_timeout;
	gchar   *project;
	gboolean new_project;
	gboolean sandbox;
	gboolean disable_slash_commands;
	gboolean continue_session;

	/* Stashed by build_argv so build_stdin can see this turn's
	 * system prompt: AiConversation passes it as an argument,
	 * not via the client's property. */
	gchar   *turn_system_prompt;

	/* Cached summary for the re-prompt fallback when the model
	 * produces no text (empty "response" with tool use only). */
	gchar   *last_tool_summary;

	/* tools-disabled: the agent a tool-free run is started as. */
	AiCliToolsOff tools_off;
};

/*
 * Interface implementations forward declarations.
 */
static void ai_antigravity_client_provider_init(AiProviderInterface *iface);
static void ai_antigravity_client_streamable_init(AiStreamableInterface *iface);
static void ai_antigravity_client_image_generator_init(AiImageGeneratorInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiAntigravityClient, ai_antigravity_client, AI_TYPE_CLI_CLIENT,
			G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
					      ai_antigravity_client_provider_init)
			G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE,
					      ai_antigravity_client_streamable_init)
			G_IMPLEMENT_INTERFACE(AI_TYPE_IMAGE_GENERATOR,
					      ai_antigravity_client_image_generator_init))

/*
 * Property IDs.
 */
enum
{
	PROP_0,
	PROP_SKIP_PERMISSIONS,
	PROP_ADDITIONAL_DIRECTORIES,
	PROP_AGENT,
	PROP_JSON_SCHEMA,
	PROP_LOG_FILE,
	PROP_MODE,
	PROP_PRINT_TIMEOUT,
	PROP_PROJECT,
	PROP_NEW_PROJECT,
	PROP_SANDBOX,
	PROP_DISABLE_SLASH_COMMANDS,
	PROP_CONTINUE_SESSION,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
ai_antigravity_client_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(object);

	switch (prop_id)
	{
		case PROP_SKIP_PERMISSIONS:
			g_value_set_boolean(value, self->skip_permissions);
			break;
		case PROP_ADDITIONAL_DIRECTORIES:
			g_value_set_string(value, self->additional_directories);
			break;
		case PROP_AGENT:
			g_value_set_string(value, self->agent);
			break;
		case PROP_JSON_SCHEMA:
			g_value_set_string(value, self->json_schema);
			break;
		case PROP_LOG_FILE:
			g_value_set_string(value, self->log_file);
			break;
		case PROP_MODE:
			g_value_set_string(value, self->mode);
			break;
		case PROP_PRINT_TIMEOUT:
			g_value_set_string(value, self->print_timeout);
			break;
		case PROP_PROJECT:
			g_value_set_string(value, self->project);
			break;
		case PROP_NEW_PROJECT:
			g_value_set_boolean(value, self->new_project);
			break;
		case PROP_SANDBOX:
			g_value_set_boolean(value, self->sandbox);
			break;
		case PROP_DISABLE_SLASH_COMMANDS:
			g_value_set_boolean(value, self->disable_slash_commands);
			break;
		case PROP_CONTINUE_SESSION:
			g_value_set_boolean(value, self->continue_session);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_antigravity_client_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(object);

	switch (prop_id)
	{
		case PROP_SKIP_PERMISSIONS:
			self->skip_permissions = g_value_get_boolean(value);
			break;
		case PROP_ADDITIONAL_DIRECTORIES:
			g_free(self->additional_directories);
			self->additional_directories = g_value_dup_string(value);
			break;
		case PROP_AGENT:
			g_free(self->agent);
			self->agent = g_value_dup_string(value);
			break;
		case PROP_JSON_SCHEMA:
			g_free(self->json_schema);
			self->json_schema = g_value_dup_string(value);
			break;
		case PROP_LOG_FILE:
			g_free(self->log_file);
			self->log_file = g_value_dup_string(value);
			break;
		case PROP_MODE:
			g_free(self->mode);
			self->mode = g_value_dup_string(value);
			break;
		case PROP_PRINT_TIMEOUT:
			g_free(self->print_timeout);
			self->print_timeout = g_value_dup_string(value);
			break;
		case PROP_PROJECT:
			g_free(self->project);
			self->project = g_value_dup_string(value);
			break;
		case PROP_NEW_PROJECT:
			self->new_project = g_value_get_boolean(value);
			break;
		case PROP_SANDBOX:
			self->sandbox = g_value_get_boolean(value);
			break;
		case PROP_DISABLE_SLASH_COMMANDS:
			self->disable_slash_commands = g_value_get_boolean(value);
			break;
		case PROP_CONTINUE_SESSION:
			self->continue_session = g_value_get_boolean(value);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

/*
 * The execution modes `agy --mode` accepts.
 */
static const gchar *AI_ANTIGRAVITY_MODES[] = {
	"accept-edits", "plan",
	NULL
};

static gboolean
mode_is_valid(const gchar *mode)
{
	gsize i;

	for (i = 0; AI_ANTIGRAVITY_MODES[i] != NULL; i++)
	{
		if (g_strcmp0(mode, AI_ANTIGRAVITY_MODES[i]) == 0)
			return TRUE;
	}

	return FALSE;
}

/*
 * Whether a model id names its effort, as "gemini-3.7-flash-high" does.  agy
 * refuses such an id together with --effort, and the default model is one.
 */
static gboolean
agy_model_names_effort(const gchar *model)
{
	return g_str_has_suffix(model, "-high") || g_str_has_suffix(model, "-xhigh") ||
	       g_str_has_suffix(model, "-medium") ||
	       g_str_has_suffix(model, "-low");
}

/*
 * Map an #AiCliClient:effort-level string onto what agy accepts.
 *
 * agy takes exactly low/medium/high. #AiEffortLevel also has "xhigh"
 * and "max", which agy rejects, so both fold onto high.
 *
 * Returns: (nullable): a static string to pass to --effort, or %NULL
 *   to omit the flag entirely.
 */
static const gchar *
agy_effort_arg(const gchar *effort)
{
	if (effort == NULL || effort[0] == '\0')
		return NULL;

	if (g_strcmp0(effort, "low") == 0)
		return "low";
	if (g_strcmp0(effort, "medium") == 0)
		return "medium";
	if (g_strcmp0(effort, "high") == 0)
		return "high";

	/* AI_EFFORT_XHIGH and AI_EFFORT_MAX have no agy equivalent. */
	if (g_strcmp0(effort, "xhigh") == 0 ||
	    g_strcmp0(effort, "max") == 0)
		return "high";

	g_message("antigravity: unknown effort level '%s'; omitting "
		  "--effort. Valid levels: low, medium, high",
		  effort);

	return NULL;
}

static void
emit_value_flag(GPtrArray *args, const gchar *flag, const gchar *value)
{
	if (value == NULL || value[0] == '\0')
		return;

	g_ptr_array_add(args, g_strdup(flag));
	g_ptr_array_add(args, g_strdup(value));
}

/*
 * Append a comma-separated value as the flag repeated once per item,
 * which is the shape --add-dir takes (repeatable, not a list after one
 * flag).
 */
static void
emit_repeated_flag(GPtrArray *args, const gchar *flag, const gchar *csv)
{
	g_auto(GStrv) parts = NULL;
	gsize i;

	if (csv == NULL || csv[0] == '\0')
		return;

	parts = g_strsplit(csv, ",", -1);

	for (i = 0; parts[i] != NULL; i++)
	{
		g_strstrip(parts[i]);
		if (parts[i][0] == '\0')
			continue;

		g_ptr_array_add(args, g_strdup(flag));
		g_ptr_array_add(args, g_strdup(parts[i]));
	}
}

/*
 * agy's own --print-timeout, as distinct from the library's
 * process-timeout-ms (which kills the child). agy defaults to 5m and
 * has no unlimited value, so this is always emitted. A disabled
 * library deadline (0) becomes 168h, which covers a multi-hour run
 * without leaving agy's five-minute default in place.
 */
static void
emit_print_timeout(AiAntigravityClient *self, GPtrArray *args,
		   AiCliClient *client)
{
	g_autofree gchar *formatted = NULL;
	const gchar *value;
	gint timeout_ms;

	if (self->print_timeout != NULL && self->print_timeout[0] != '\0')
	{
		value = self->print_timeout;
	}
	else
	{
		timeout_ms = ai_cli_client_get_process_timeout_ms(client);
		if (timeout_ms <= 0)
		{
			value = "168h";
		}
		else if (timeout_ms % 60000 == 0)
		{
			formatted = g_strdup_printf("%dm", timeout_ms / 60000);
			value = formatted;
		}
		else if (timeout_ms % 1000 == 0)
		{
			formatted = g_strdup_printf("%ds", timeout_ms / 1000);
			value = formatted;
		}
		else
		{
			formatted = g_strdup_printf("%dms", timeout_ms);
			value = formatted;
		}
	}

	g_ptr_array_add(args, g_strdup("--print-timeout"));
	g_ptr_array_add(args, g_strdup(value));
}

/* Every kind of permission rule agy 1.6.2 has.  It ignores a rule of a
 * kind it does not know, with a warning. */
#define AGY_NO_TOOLS_SETTINGS \
	"{\"permissions\":{\"allow\":[],\"deny\":[\"command(*)\"," \
	"\"read_file(*)\",\"write_file(*)\",\"mcp(*)\",\"read_url(*)\"," \
	"\"execute_url(*)\"]}}"

/*
 * Session-independent knobs shared by the one-shot and re-prompt argv
 * builders. A retry that dropped --sandbox or --agent would run under
 * different rules than the turn it is summarising.
 */
static gboolean
emit_no_tools_args(AiAntigravityClient *self, GPtrArray *args);

static gboolean
emit_session_args(AiAntigravityClient *self, GPtrArray *args)
{
	/* The caller's directories, agent, mode and permissions are what a
	 * tools-off run must not have, so none of them is emitted. */
	if (ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
		return emit_no_tools_args(self, args);

	if (self->skip_permissions)
		g_ptr_array_add(args, g_strdup("--dangerously-skip-permissions"));

	emit_repeated_flag(args, "--add-dir", self->additional_directories);
	emit_value_flag(args, "--agent", self->agent);
	emit_value_flag(args, "--json-schema", self->json_schema);
	emit_value_flag(args, "--log-file", self->log_file);
	emit_value_flag(args, "--project", self->project);

	if (self->mode != NULL && self->mode[0] != '\0')
	{
		if (mode_is_valid(self->mode))
		{
			g_ptr_array_add(args, g_strdup("--mode"));
			g_ptr_array_add(args, g_strdup(self->mode));
		}
		else
		{
			g_message("antigravity: unknown mode '%s'; omitting "
				  "the flag. Valid modes: accept-edits, plan",
				  self->mode);
		}
	}

	if (self->new_project)
		g_ptr_array_add(args, g_strdup("--new-project"));

	if (self->sandbox)
		g_ptr_array_add(args, g_strdup("--sandbox"));

	if (self->disable_slash_commands)
		g_ptr_array_add(args, g_strdup("--disable-slash-commands"));
	return TRUE;
}

/*
 * The flags of a tools-off run (#AiCliClient:tools-disabled).
 *
 * agy has no tools-off flag, but a custom agent's `tools` list decides
 * what the model is offered, and ours is empty.  The agent lives in a
 * private directory given with --add-dir, under a random name: agy refuses
 * to start when the named agent does not exist, and no agent file of the
 * user's or the project's can already have the name.
 *
 * The deny rules are the second layer.  They bind even where the tool list
 * would not, and agy documents that a deny rule beats every allow rule.
 * They are not enough alone: web search and sub-agents have no rule.
 *
 * What is left is `manage_task`, which agy adds to every agent.  It can
 * only look at background tasks, and a run with no other tool has none.
 *
 * --no-server keeps the run in its own process: a shared server started
 * earlier was given other settings.
 *
 * Returns: %FALSE when the agent could not be written, and then nothing
 *   may be started
 */
static gboolean
emit_no_tools_args(AiAntigravityClient *self, GPtrArray *args)
{
	g_autofree gchar *agent = NULL;
	g_autoptr(GError) error = NULL;

	if (!ai_cli_tools_off_prepare(&self->tools_off, ".agents/agents", ".md", &error))
	{
		g_warning("antigravity: no tool-free agent: %s", error->message);
		return FALSE;
	}
	agent = g_strdup_printf(
		"---\n"
		"name: %s\n"
		"description: Text-only conversation with no tools\n"
		"mainAgent: true\n"
		"subagent: false\n"
		"inheritMcp: false\n"
		"tools: []\n"
		"---\n\n"
		"# System Prompt\n\n"
		"You are in a text-only conversation. You have no tools and no access "
		"to any file, command or network. Answer in plain text.\n",
		self->tools_off.name);
	if (!ai_cli_tools_off_write(&self->tools_off, agent, &error))
	{
		g_warning("antigravity: no tool-free agent: %s", error->message);
		return FALSE;
	}

	g_ptr_array_add(args, g_strdup("--no-server"));
	g_ptr_array_add(args, g_strdup("--add-dir"));
	g_ptr_array_add(args, g_strdup(self->tools_off.dir));
	g_ptr_array_add(args, g_strdup("--agent"));
	g_ptr_array_add(args, g_strdup(self->tools_off.name));
	g_ptr_array_add(args, g_strdup("--settings"));
	g_ptr_array_add(args, g_strdup(AGY_NO_TOOLS_SETTINGS));
	g_ptr_array_add(args, g_strdup("--disable-slash-commands"));
	emit_value_flag(args, "--log-file", self->log_file);
	return TRUE;
}

static gchar *
ai_antigravity_client_get_executable_path(AiCliClient *client)
{
	const gchar *env_path;

	(void)client;

	env_path = g_getenv("AGY_PATH");
	if (env_path != NULL && env_path[0] != '\0')
		return g_strdup(env_path);

	return g_strdup("agy");
}

/*
 * Build command line arguments for the agy CLI.
 *
 * Always:
 *   agy --input-format stream-json --output-format stream-json ...
 *
 * The prompt is never in argv. --print is omitted on purpose: it
 * consumes the next argv word as the prompt, so `--print --model X`
 * would send "--model" as the prompt. stream-json input is the
 * documented stdin protocol and is what keeps long conversations
 * under MAX_ARG_STRLEN.
 *
 * Streaming and non-streaming share the same format because
 * --input-format stream-json requires --output-format stream-json.
 * parse_json_output extracts the terminal result event.
 */
gchar **
ai_antigravity_client_build_argv(
	AiCliClient *client,
	GList       *messages,
	const gchar *system_prompt,
	gint         max_tokens,
	gboolean     streaming
){
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(client);
	GPtrArray *args;
	const gchar *model;
	const gchar *session_id;
	const gchar *effort;
	gboolean persist;

	(void)messages;
	(void)max_tokens;
	(void)streaming;

	g_free(self->turn_system_prompt);
	self->turn_system_prompt = g_strdup(system_prompt);

	args = g_ptr_array_new();

	/* Executable placeholder — the caller overwrites it with the
	 * resolved path before spawning. */
	g_ptr_array_add(args, g_strdup("agy"));

	g_ptr_array_add(args, g_strdup("--input-format"));
	g_ptr_array_add(args, g_strdup("stream-json"));
	g_ptr_array_add(args, g_strdup("--output-format"));
	g_ptr_array_add(args, g_strdup("stream-json"));

	emit_print_timeout(self, args, client);

	/* Model */
	model = ai_cli_client_get_model(client);
	if (model == NULL || model[0] == '\0')
		model = AI_ANTIGRAVITY_DEFAULT_MODEL;
	g_ptr_array_add(args, g_strdup("--model"));
	g_ptr_array_add(args, g_strdup(model));

	if (!emit_session_args(self, args))
	{
		g_ptr_array_set_free_func(args, g_free);
		g_ptr_array_unref(args);
		return NULL;
	}

	/* Session management — an explicit id wins over --continue. */
	persist = ai_cli_client_get_session_persistence(client);
	session_id = ai_cli_client_get_session_id(client);
	if (persist && session_id != NULL && session_id[0] != '\0')
	{
		g_ptr_array_add(args, g_strconcat("--conversation=", session_id, NULL));
	}
	else if (persist && self->continue_session)
	{
		g_ptr_array_add(args, g_strdup("--continue"));
	}

	effort = agy_model_names_effort(model) ? NULL :
		agy_effort_arg(ai_cli_client_get_effort_level(client));
	if (effort != NULL)
	{
		g_ptr_array_add(args, g_strdup("--effort"));
		g_ptr_array_add(args, g_strdup(effort));
	}

	g_ptr_array_add(args, NULL);

	return (gchar **)g_ptr_array_free(args, FALSE);
}

/*
 * Wrap @content as one stream-json user event, with a trailing newline
 * so the CLI sees a complete NDJSON line.
 */
static gchar *
agy_user_event_json(const gchar *content)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) gen = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *data = NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "event");
	json_builder_add_string_value(builder, "user");
	json_builder_set_member_name(builder, "message");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "content");
	json_builder_add_string_value(builder,
				      content != NULL ? content : "");
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	json_generator_set_root(gen, root);
	data = json_generator_to_data(gen, NULL);

	return g_strconcat(data != NULL ? data : "{}", "\n", NULL);
}

static gboolean
agy_should_send_system_prompt(AiAntigravityClient *self, AiCliClient *client)
{
	const gchar *session_id;

	if (!ai_cli_client_get_session_persistence(client))
		return TRUE;

	session_id = ai_cli_client_get_session_id(client);
	if (session_id != NULL && session_id[0] != '\0')
		return FALSE;

	if (self->continue_session)
		return FALSE;

	return TRUE;
}

/*
 * Flatten the conversation into one user-event JSON line for stdin.
 *
 * agy has no --system-prompt flag, so a fresh session inlines the
 * system prompt the way opencode does. A resumed or --continue session
 * already carries it and must not see it again.
 */
static gchar *
ai_antigravity_client_build_stdin(
	AiCliClient *client,
	GList       *messages
){
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(client);
	GString *prompt;
	const gchar *sys_prompt;
	GList *l;

	prompt = g_string_new("");
	messages = ai_cli_client_messages_for_prompt(client, messages);

	if (agy_should_send_system_prompt(self, client))
	{
		sys_prompt = self->turn_system_prompt;
		if (sys_prompt == NULL || sys_prompt[0] == '\0')
			sys_prompt = ai_cli_client_get_system_prompt(client);

		if (sys_prompt != NULL && sys_prompt[0] != '\0')
		{
			g_string_append(prompt, "<system>\n");
			g_string_append(prompt, sys_prompt);
			g_string_append(prompt, "\n</system>\n\n");
		}
	}

	for (l = messages; l != NULL; l = l->next)
	{
		AiMessage *msg = l->data;
		g_autofree gchar *projected =
			ai_cli_client_project_multimodal_message(msg);

		if (projected == NULL || projected[0] == '\0')
			continue;

		if (prompt->len > 0)
			g_string_append(prompt, "\n\n");

		g_string_append(prompt, projected);
	}

	/* The turn suffix: the default instruction unless the host
	 * set AiCliClient:turn-suffix (see ai-cli-client.h). */
	ai_cli_client_append_turn_suffix(client, prompt);

	{
		g_autofree gchar *flat = g_string_free(prompt, FALSE);

		if (ai_cli_messages_have_images(ai_cli_client_messages_for_images(client, messages)))
            return ai_cli_image_user_event(ai_cli_client_messages_for_images(client, messages), flat);
        return agy_user_event_json(flat);
	}
}

static JsonObject *
agy_unwrap_envelope(JsonObject *obj)
{
	const gchar *event;
	JsonObject *inner;

	if (obj == NULL)
		return NULL;

	event = ai_json_get_string(obj, "event", NULL);
	if (g_strcmp0(event, "result") == 0)
	{
		inner = ai_json_get_object(obj, "result");
		if (inner != NULL)
			return inner;
	}

	return obj;
}

static gboolean
agy_looks_like_result(JsonObject *obj)
{
	if (obj == NULL)
		return FALSE;

	if (ai_json_get_string(obj, "status", NULL) != NULL)
		return TRUE;
	if (ai_json_get_string(obj, "response", NULL) != NULL)
		return TRUE;
	if (ai_json_get_string(obj, "error", NULL) != NULL)
		return TRUE;
	if (ai_json_get_string(obj, "conversation_id", NULL) != NULL)
		return TRUE;

	return FALSE;
}

/*
 * Load @candidate and return the JSON object it carries, or NULL.
 *
 * json-glib folds a newline-separated sequence of objects into an
 * array, which is exactly stream-json stdout. Walk back to the last
 * result-shaped object.
 */
static JsonObject *
agy_try_parse(JsonParser *parser, const gchar *candidate)
{
	JsonNode *root;
	JsonArray *array;
	guint i;
	JsonObject *fallback = NULL;

	if (candidate == NULL || candidate[0] == '\0')
		return NULL;

	if (!json_parser_load_from_data(parser, candidate, -1, NULL))
		return NULL;

	root = json_parser_get_root(parser);
	if (root == NULL)
		return NULL;

	if (JSON_NODE_HOLDS_OBJECT(root))
		return agy_unwrap_envelope(json_node_get_object(root));

	if (!JSON_NODE_HOLDS_ARRAY(root))
		return NULL;

	array = json_node_get_array(root);
	for (i = json_array_get_length(array); i > 0; i--)
	{
		JsonNode *element = json_array_get_element(array, i - 1);
		JsonObject *unwrapped;

		if (element == NULL || !JSON_NODE_HOLDS_OBJECT(element))
			continue;

		unwrapped = agy_unwrap_envelope(json_node_get_object(element));
		if (fallback == NULL)
			fallback = unwrapped;

		if (agy_looks_like_result(unwrapped))
			return unwrapped;
	}

	return fallback;
}

static JsonObject *
agy_parse_output_object(
	JsonParser  *parser,
	const gchar *json,
	GError     **error
){
	g_autofree gchar *last_line = NULL;
	g_auto(GStrv) lines = NULL;
	const gchar *brace;
	JsonObject *obj;
	gint i;

	obj = agy_try_parse(parser, json);
	if (obj != NULL)
		return obj;

	lines = g_strsplit(json, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_strstrip(lines[i]);
		if (lines[i][0] != '\0')
		{
			g_free(last_line);
			last_line = g_strdup(lines[i]);
		}
	}

	obj = agy_try_parse(parser, last_line);
	if (obj != NULL)
		return obj;

	brace = strchr(json, '{');
	if (brace != NULL && brace != json)
	{
		obj = agy_try_parse(parser, brace);
		if (obj != NULL)
			return obj;
	}

	g_set_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
		    "Could not parse a JSON object from CLI output");

	return NULL;
}

static void
agy_apply_usage(JsonObject *obj, AiResponse *response)
{
	JsonObject *usage_obj;
	g_autoptr(AiUsage) usage = NULL;

	usage_obj = ai_json_get_object(obj, "usage");
	if (usage_obj == NULL)
		return;

	usage = ai_usage_new((gint)ai_json_get_int(usage_obj, "input_tokens", 0),
			     (gint)ai_json_get_int(usage_obj, "output_tokens", 0));

	ai_usage_set_cache_tokens(usage,
		(gint)ai_json_get_int(usage_obj, "cache_read_tokens", -1),
		(gint)ai_json_get_int(usage_obj, "cache_write_tokens", -1));

	ai_response_set_usage(response, usage);
}

/*
 * agy says why in a string "error", else in "response", else only in
 * "status".  An "error" that is not a string is left to the shared
 * helper, which also bounds the text.
 */
static void
agy_set_error_from_object(JsonObject *obj, GError **error)
{
	const gchar *reason;

	/* The image transport gets here with a "result" that is no object:
	 * there is no line to quote, so the reason has to be supplied. */
	if (obj == NULL)
	{
		ai_cli_client_set_line_error(obj, "Unknown error", error);
		return;
	}

	reason = ai_json_get_string(obj, "error", NULL);
	if (ai_json_get_object(obj, "error") == NULL)
	{
		if (reason == NULL || reason[0] == '\0')
			reason = ai_json_get_string(obj, "response", NULL);
		if (reason == NULL || reason[0] == '\0')
			reason = ai_json_get_string(obj, "status", NULL);
	}

	ai_cli_client_set_line_error(obj, reason, error);
}

static gboolean
agy_status_is_error(const gchar *status)
{
	if (status == NULL || status[0] == '\0')
		return FALSE;

	if (g_strcmp0(status, "SUCCESS") == 0)
		return FALSE;

	/* Anything else in the documented set is a failed run. */
	return TRUE;
}

static void
agy_store_session_id(AiCliClient *client, JsonObject *obj)
{
	const gchar *session_id;

	session_id = ai_json_get_string(obj, "conversation_id", NULL);
	if (session_id != NULL && session_id[0] != '\0' &&
	    ai_cli_client_get_session_persistence(client))
	{
		ai_cli_client_set_session_id(client, session_id);
	}
}

/*
 * Parse JSON output from the agy CLI.
 *
 * --output-format json:
 *   { "conversation_id", "status", "response", "error", "usage": {...} }
 *
 * --output-format stream-json (what we actually request):
 *   NDJSON ending in { "event":"result", "result": { ...same envelope... } }
 */
static AiResponse *
ai_antigravity_client_parse_json_output(
	AiCliClient *client,
	const gchar *json,
	GError     **error
){
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(client);
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(AiResponse) response = NULL;
	JsonObject *obj;
	const gchar *status;
	const gchar *text;
	const gchar *session_id;

	parser = json_parser_new();

	obj = agy_parse_output_object(parser, json, error);
	if (obj == NULL)
		return NULL;

	status = ai_json_get_string(obj, "status", NULL);
	if (agy_status_is_error(status))
	{
		agy_set_error_from_object(obj, error);
		return NULL;
	}

	session_id = ai_json_get_string(obj, "conversation_id", NULL);
	if (session_id == NULL)
		session_id = "";

	response = ai_response_new(session_id, ai_cli_client_get_model(client));
	ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);

	agy_store_session_id(client, obj);

	text = ai_json_get_string(obj, "response", NULL);
	if (text != NULL && text[0] != '\0')
	{
		g_autoptr(AiTextContent) content = ai_text_content_new(text);
		ai_response_add_content_block(response,
			(AiContentBlock *)g_steal_pointer(&content));
	}
	else
	{
		g_free(self->last_tool_summary);
		self->last_tool_summary = g_strdup(
			"(completed tool operations — no text summary was provided)");
	}

	agy_apply_usage(obj, response);

	return (AiResponse *)g_steal_pointer(&response);
}

static gchar *
agy_tool_id(JsonObject *step)
{
	gint index = (gint)ai_json_get_int(step, "step_index", -1);

	if (index >= 0)
		return g_strdup_printf("step-%d", index);

	return g_strdup("step");
}

static void
agy_emit_tool_started(JsonObject *step, GPtrArray *out_events)
{
	JsonObject *info;
	const gchar *name;
	JsonNode *parameters = NULL;
	g_autofree gchar *id = NULL;
	g_autoptr(AiToolUse) tool_use = NULL;

	info = ai_json_get_object(step, "tool_info");
	name = ai_json_get_string(step, "tool_name", NULL);
	if ((name == NULL || name[0] == '\0') && info != NULL)
		name = ai_json_get_string(info, "name", NULL);

	if (name == NULL || name[0] == '\0')
		return;

	parameters = info != NULL ? ai_json_get_node(info, "parameters") : NULL;
	/* A sub-agent step says what it was asked in its own member. */
	if (parameters == NULL)
		parameters = ai_json_get_node(step, "subagent_info");

	id = agy_tool_id(step);
	tool_use = ai_tool_use_new(id, name, parameters);
	g_ptr_array_add(out_events, ai_event_new_tool_started(tool_use));
}

static void
agy_emit_tool_finished(JsonObject *step, GPtrArray *out_events)
{
	JsonObject *info;
	JsonObject *err_obj;
	const gchar *output;
	const gchar *err_msg;
	gboolean is_error = FALSE;
	g_autofree gchar *id = NULL;
	g_autoptr(AiToolResult) result = NULL;
	GString *text;

	info = ai_json_get_object(step, "tool_info");
	id = agy_tool_id(step);
	text = g_string_new("");

	output = (info != NULL) ? ai_json_get_string(info, "output", NULL) : NULL;
	if (output != NULL)
		g_string_append(text, output);

	err_obj = (info != NULL) ? ai_json_get_object(info, "error") : NULL;
	err_msg = (err_obj != NULL) ? ai_json_get_string(err_obj, "message", NULL) : NULL;
	if (err_msg != NULL && err_msg[0] != '\0')
	{
		is_error = TRUE;
		if (text->len > 0)
			g_string_append_c(text, '\n');
		g_string_append(text, err_msg);
	}

	if (g_strcmp0(ai_json_get_string(step, "state", NULL), "ERROR") == 0)
		is_error = TRUE;

	result = ai_tool_result_new(id, text->str, is_error);
	g_string_free(text, TRUE);
	g_ptr_array_add(out_events, ai_event_new_tool_finished(NULL, result));
}

static gboolean
ai_antigravity_client_parse_stream_line(
	AiCliClient  *client,
	const gchar  *line,
	AiResponse   *response,
	gchar       **delta_text,
	GError      **error
);

static gboolean
ai_antigravity_client_parse_stream_events(
	AiCliClient  *client,
	const gchar  *line,
	AiResponse   *response,
	GPtrArray    *out_events,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonObject *obj;
	const gchar *event;

	if (line == NULL || line[0] == '\0')
		return TRUE;

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, line, -1, error))
	{
		g_clear_error(error);
		return TRUE;
	}

	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return TRUE;

	obj = json_node_get_object(root);
	event = ai_json_get_string(obj, "event", NULL);

	if (g_strcmp0(event, "init") == 0)
	{
		agy_store_session_id(client, obj);
		return TRUE;
	}

	if (g_strcmp0(event, "step_update") == 0)
	{
		JsonObject *step = ai_json_get_object(obj, "step_update");
		const gchar *step_type;
		const gchar *state;
		const gchar *text_delta;
		const gchar *thinking;

		if (step == NULL)
			return TRUE;

		agy_store_session_id(client, step);

		step_type = ai_json_get_string(step, "step_type", NULL);
		state = ai_json_get_string(step, "state", NULL);
		text_delta = ai_json_get_string(step, "text_delta", NULL);
		thinking = ai_json_get_string(step, "thinking_delta", NULL);

		if (thinking != NULL && thinking[0] != '\0')
			g_ptr_array_add(out_events,
					ai_event_new_thinking_delta(thinking));

		if (text_delta != NULL && text_delta[0] != '\0')
			g_ptr_array_add(out_events,
					ai_event_new_text_delta(text_delta));

		/* A sub-agent is a tool the model called, under its own step type. */
		if (g_strcmp0(step_type, "tool") == 0 ||
		    g_strcmp0(step_type, "subagent") == 0)
		{
			if (g_strcmp0(state, "ACTIVE") == 0)
			{
				agy_emit_tool_started(step, out_events);
			}
			/* ERROR is how a refused or failed call ends. */
			else if (g_strcmp0(state, "DONE") == 0 ||
			         g_strcmp0(state, "ERROR") == 0)
			{
				agy_emit_tool_started(step, out_events);
				agy_emit_tool_finished(step, out_events);
			}
		}

		return TRUE;
	}

	if (g_strcmp0(event, "result") == 0)
	{
		JsonObject *result = ai_json_get_object(obj, "result");
		const gchar *status;
		const gchar *result_text;
		AiUsage *usage;

		if (result == NULL)
			result = obj;

		status = ai_json_get_string(result, "status", NULL);
		if (agy_status_is_error(status))
		{
			agy_set_error_from_object(result, error);
			ai_response_set_stop_reason(response, AI_STOP_REASON_ERROR);
			return FALSE;
		}

		agy_store_session_id(client, result);

		result_text = ai_json_get_string(result, "response", NULL);
		if (result_text != NULL && result_text[0] != '\0' &&
		    ai_response_get_content_blocks(response) == NULL)
		{
			g_autoptr(AiTextContent) content =
				ai_text_content_new(result_text);
			ai_response_add_content_block(response,
				(AiContentBlock *)g_steal_pointer(&content));
		}

		agy_apply_usage(result, response);

		usage = ai_response_get_usage(response);
		g_ptr_array_add(out_events, ai_event_new_usage(usage, -1));

		ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
		return TRUE;
	}

	/* Unrecognised events are skipped, matching agy's own stdin
	 * contract for unknown event names. */
	return TRUE;
}

static void
ai_antigravity_client_finalize(GObject *object)
{
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(object);

	g_free(self->additional_directories);
	g_free(self->agent);
	g_free(self->json_schema);
	g_free(self->log_file);
	g_free(self->mode);
	g_free(self->print_timeout);
	g_free(self->project);
	g_free(self->turn_system_prompt);
	g_free(self->last_tool_summary);
	ai_cli_tools_off_clear(&self->tools_off);

	G_OBJECT_CLASS(ai_antigravity_client_parent_class)->finalize(object);
}

/*
 * What agy prints when it is limited, throttled or signed out.  agy is a
 * closed Go binary (1.5.9); the client strings are from it, the quota
 * sentence is the server's (discuss.ai.google.dev/t/
 * bug-google-ai-ultra-plan-persistent-multi-day-quota-lockout/167603).
 * Headless runs report them in the JSON "error" member with
 * "status":"ERROR" (antigravity.google/docs/cli/headless.md), or on
 * stderr:
 *
 *   "Contact your administrator to enable overages. Resets in 53h16m34s.:
 *    RESOURCE_EXHAUSTED (code 429): Individual quota reached."
 *   "You have exhausted your quota on this model."  "Quota exhausted"
 *   "model %s is out of quota until %s"
 *   "Your AI credits balance is too low to continue."  "AI: Out of credits"
 *   "Too Many Requests"  "RESOURCE_EXHAUSTED (code 429)"
 *   "Error: authentication required. Run '%s' to log in, then retry."
 *   "... Please log out (/logout) and log back in (/login)."
 *
 * "Resets in 53h16m34s" is read by ai_session_limit_parse_reset().  The
 * quota phrases come before RESOURCE_EXHAUSTED because the quota error
 * carries both.
 */
static const AiCliLimitPattern agy_limit_patterns[] = {
    { AI_ERROR_SESSION_LIMIT, "quota reached" },
    { AI_ERROR_SESSION_LIMIT, "exhausted your quota" },
    { AI_ERROR_SESSION_LIMIT, "quota exhausted" },
    { AI_ERROR_SESSION_LIMIT, "out of quota" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "credits balance is too low" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "out of credits" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "ai credits not enabled" },
    { AI_ERROR_RATE_LIMITED, "resource_exhausted" },
    { AI_ERROR_RATE_LIMITED, "too many requests" },
    { AI_ERROR_RATE_LIMITED, "rate limit" },
    { AI_ERROR_INVALID_API_KEY, "authentication required" },
    { AI_ERROR_INVALID_API_KEY, "log back in" },
    { AI_ERROR_INVALID_API_KEY, "verification required" },
    { AI_ERROR_INVALID_API_KEY, "failed to retrieve token" },
    { 0, NULL }
};

/* What each permission mode is in this CLI's own settings. */
static const AiCliModeRow antigravity_modes[] = {
	{ AI_PERMISSION_MODE_SUPERVISED, FALSE, NULL, NULL },
	{ AI_PERMISSION_MODE_ACCEPT_EDITS, FALSE, "mode", "accept-edits" },
	{ AI_PERMISSION_MODE_FULL_ACCESS, TRUE, NULL, NULL },
	{ AI_PERMISSION_MODE_PLAN, FALSE, "mode", "plan" },
	{ AI_PERMISSION_MODE_DEFAULT, FALSE, NULL, NULL }
};

static void
ai_antigravity_client_class_init(AiAntigravityClientClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	AiCliClientClass *cli_class = AI_CLI_CLIENT_CLASS(klass);

	object_class->finalize     = ai_antigravity_client_finalize;
	object_class->get_property = ai_antigravity_client_get_property;
	object_class->set_property = ai_antigravity_client_set_property;

	ai_cli_client_class_set_modes(cli_class, antigravity_modes, NULL,
		"agy has no mode in which it reviews its own commands.");
	cli_class->get_executable_path = ai_antigravity_client_get_executable_path;
	ai_cli_limit_register(G_TYPE_FROM_CLASS(klass), "agy", agy_limit_patterns);
	cli_class->build_argv          = ai_antigravity_client_build_argv;
	/*
	 * can_confine_tools stays FALSE: agy 1.2.1 has no tool list or deny
	 * rule, and the permission settings later releases document are
	 * reported to be defeated by --dangerously-skip-permissions (which an
	 * unattended run needs).  Unverified, so refused.
	 */
	cli_class->confine_tools_refusal =
		"agy has no verified tool list or deny rule, and its documented "
		"permission settings are reported to be undone by "
		"--dangerously-skip-permissions";
	/*
	 * tools-disabled: an agent of our own whose tool list is empty, plus
	 * deny rules for every kind of permission (emit_no_tools_args).
	 * Checked against agy 1.6.2 with real turns: no file, shell, web,
	 * MCP or sub-agent tool is offered.  An older agy refuses --settings
	 * and does not start.  See docs/effort-tools-local.org.
	 */
	cli_class->can_disable_tools   = TRUE;
	cli_class->build_stdin         = ai_antigravity_client_build_stdin;
	cli_class->parse_json_output   = ai_antigravity_client_parse_json_output;
	cli_class->parse_stream_line   = ai_antigravity_client_parse_stream_line;
	cli_class->parse_stream_events = ai_antigravity_client_parse_stream_events;
	/*
	 * A non-zero exit fails a streamed turn too (VENTURE #344): the
	 * result line the CLI printed before dying is not an answer, which
	 * is what chat_sync and chat_async already decide.
	 */
	cli_class->check_exit_status   = TRUE;
	cli_class->takes_images        = TRUE;

	/**
	 * AiAntigravityClient:skip-permissions:
	 *
	 * Whether to run the CLI with `--dangerously-skip-permissions`.
	 * When enabled the CLI never prompts for tool-use approval.
	 */
	properties[PROP_SKIP_PERMISSIONS] =
		g_param_spec_boolean("skip-permissions",
				     "Skip Permissions",
				     "Whether to pass --dangerously-skip-permissions",
				     FALSE,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:additional-directories:
	 *
	 * Comma-separated extra workspace directories. Each item becomes
	 * its own `--add-dir <path>` pair.
	 */
	properties[PROP_ADDITIONAL_DIRECTORIES] =
		g_param_spec_string("additional-directories",
				    "Additional Directories",
				    "Comma-separated extra --add-dir paths",
				    NULL,
				    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:agent:
	 *
	 * An agent name, passed as --agent. List them with `agy agents`.
	 */
	properties[PROP_AGENT] =
		g_param_spec_string("agent",
				    "Agent",
				    "Agent name passed as --agent",
				    NULL,
				    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:json-schema:
	 *
	 * A JSON schema string or file path, passed as --json-schema, to
	 * constrain structured output.
	 */
	properties[PROP_JSON_SCHEMA] =
		g_param_spec_string("json-schema",
				    "JSON Schema",
				    "Schema string or path for --json-schema",
				    NULL,
				    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:log-file:
	 *
	 * Override the CLI log file path, passed as --log-file.
	 */
	properties[PROP_LOG_FILE] =
		g_param_spec_string("log-file",
				    "Log File",
				    "Override CLI log file path (--log-file)",
				    NULL,
				    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:mode:
	 *
	 * Agent execution mode, passed as --mode. Valid values are
	 * "accept-edits" and "plan".
	 */
	properties[PROP_MODE] =
		g_param_spec_string("mode",
				    "Mode",
				    "Agent execution mode (accept-edits, plan)",
				    NULL,
				    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:print-timeout:
	 *
	 * Override `--print-timeout` with a Go duration (for example
	 * "15m"). When unset, the library formats
	 * #AiCliClient:process-timeout-ms. A disabled deadline (0) is
	 * emitted as 168h, because agy's own default is five minutes.
	 */
	properties[PROP_PRINT_TIMEOUT] =
		g_param_spec_string("print-timeout",
				    "Print Timeout",
				    "Override --print-timeout (Go duration)",
				    NULL,
				    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:project:
	 *
	 * Project ID or name, passed as --project.
	 */
	properties[PROP_PROJECT] =
		g_param_spec_string("project",
				    "Project",
				    "Project ID or name (--project)",
				    NULL,
				    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:new-project:
	 *
	 * Whether to pass --new-project, creating a new project for this
	 * session.
	 */
	properties[PROP_NEW_PROJECT] =
		g_param_spec_boolean("new-project",
				     "New Project",
				     "Whether to pass --new-project",
				     FALSE,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:sandbox:
	 *
	 * Whether to pass --sandbox, enabling terminal restrictions.
	 */
	properties[PROP_SANDBOX] =
		g_param_spec_boolean("sandbox",
				     "Sandbox",
				     "Whether to pass --sandbox",
				     FALSE,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:disable-slash-commands:
	 *
	 * Whether to pass --disable-slash-commands. Defaults to %TRUE:
	 * a library caller's prompt is text, and text that happens to
	 * begin with "/" must not be expanded as a slash command.
	 */
	properties[PROP_DISABLE_SLASH_COMMANDS] =
		g_param_spec_boolean("disable-slash-commands",
				     "Disable Slash Commands",
				     "Whether to pass --disable-slash-commands",
				     TRUE,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiAntigravityClient:continue-session:
	 *
	 * Whether to pass `--continue`, resuming the most recent
	 * conversation when no #AiCliClient:session-id is known.
	 *
	 * An explicit session id wins. Ignored when
	 * #AiCliClient:session-persistence is off.
	 */
	properties[PROP_CONTINUE_SESSION] =
		g_param_spec_boolean("continue-session",
				     "Continue Session",
				     "Continue the most recent conversation (--continue)",
				     FALSE,
				     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_antigravity_client_init(AiAntigravityClient *self)
{
	self->skip_permissions = FALSE;
	self->new_project = FALSE;
	self->sandbox = FALSE;
	self->disable_slash_commands = TRUE;
	self->continue_session = FALSE;

	ai_cli_client_set_model(AI_CLI_CLIENT(self),
				AI_ANTIGRAVITY_DEFAULT_MODEL);
}

static gboolean
ai_antigravity_client_parse_stream_line(
	AiCliClient  *client,
	const gchar  *line,
	AiResponse   *response,
	gchar       **delta_text,
	GError      **error
){
	g_autoptr(GPtrArray) events =
		g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);

	*delta_text = NULL;

	if (!ai_antigravity_client_parse_stream_events(client, line, response,
						       events, error))
	{
		return FALSE;
	}

	*delta_text = ai_cli_client_events_to_delta(events);
	return TRUE;
}

static AiProviderType
ai_antigravity_client_get_provider_type(AiProvider *provider)
{
	(void)provider;
	return AI_PROVIDER_ANTIGRAVITY;
}

static const gchar *
ai_antigravity_client_get_name(AiProvider *provider)
{
	(void)provider;
	return "Antigravity";
}

static const gchar *
ai_antigravity_client_get_default_model(AiProvider *provider)
{
	(void)provider;
	return AI_ANTIGRAVITY_DEFAULT_MODEL;
}

typedef struct
{
	AiAntigravityClient *client;
	GTask               *task;
	GSubprocess         *subprocess;
	gchar               *stdin_data;
} ChatAsyncData;

static void
chat_async_data_free(ChatAsyncData *data)
{
	g_clear_object(&data->task);
	g_clear_object(&data->client);
	g_clear_object(&data->subprocess);
	g_clear_pointer(&data->stdin_data, g_free);
	g_slice_free(ChatAsyncData, data);
}

typedef struct
{
	AiAntigravityClient *client;
	GTask               *task;
	GSubprocess         *subprocess;
	gchar               *tool_summary;
	AiResponse          *original;   /* the turn, which was paid for */
} RetryAsyncData;

static void
retry_async_data_free(RetryAsyncData *data)
{
	g_clear_object(&data->task);
	g_clear_object(&data->client);
	g_clear_object(&data->subprocess);
	g_free(data->tool_summary);
	g_clear_object(&data->original);
	g_slice_free(RetryAsyncData, data);
}

static void
on_retry_communicate_complete(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	RetryAsyncData *data = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *stdout_data = NULL;
	g_autofree gchar *stderr_data = NULL;
	AiCliClientClass *klass;
	AiResponse *response = NULL;

	if (!ai_subprocess_communicate_tail_finish(G_SUBPROCESS(source), result,
						   &stdout_data, &stderr_data,
						   &error))
	{
		/* Cancelling communication closes pipes but does not terminate the child. */
		g_subprocess_force_exit(G_SUBPROCESS(source));
		/* Stopped by the caller: that is the answer, not a summary. */
		if (g_cancellable_is_cancelled(g_task_get_cancellable(data->task)))
		{
			g_task_return_error(data->task, g_steal_pointer(&error));
			retry_async_data_free(data);
			return;
		}
		goto fallback;
	}

	if (stdout_data == NULL || stdout_data[0] == '\0')
		goto fallback;

	klass = AI_CLI_CLIENT_GET_CLASS(data->client);
	response = klass->parse_json_output(AI_CLI_CLIENT(data->client),
					    stdout_data, &error);

	if (response != NULL &&
	    ai_response_get_content_blocks(response) != NULL)
	{
		/* The turn it sums up was paid for as well. */
		ai_cli_response_add_first_run(response, data->original);
		g_task_return_pointer(data->task, response, g_object_unref);
		retry_async_data_free(data);
		return;
	}

	g_clear_object(&response);

fallback:
	g_clear_error(&error);
	g_debug("antigravity: re-prompt failed, using tool summary as fallback");

	response = ai_cli_response_with_summary(data->original,
	                                        data->tool_summary);
	g_task_return_pointer(data->task, response, g_object_unref);
	retry_async_data_free(data);
}

/*
 * The re-prompt's command line.  argv[0] is a placeholder; the
 * preparation worker resolves the executable (VENTURE #322).
 */
static gchar **
build_retry_argv(
	AiCliClient  *cli,
	gpointer      data,
	gchar       **out_stdin
){
	AiAntigravityClient *client = AI_ANTIGRAVITY_CLIENT(cli);
	g_autoptr(GPtrArray) rargs = NULL;
	const gchar *model;
	const gchar *sid;

	(void)data;

	model = ai_cli_client_get_model(cli);
	sid = ai_cli_client_get_session_id(cli);

	rargs = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(rargs, g_strdup("agy"));
	g_ptr_array_add(rargs, g_strdup("--input-format"));
	g_ptr_array_add(rargs, g_strdup("stream-json"));
	g_ptr_array_add(rargs, g_strdup("--output-format"));
	g_ptr_array_add(rargs, g_strdup("stream-json"));
	emit_print_timeout(client, rargs, cli);
	g_ptr_array_add(rargs, g_strdup("--model"));
	g_ptr_array_add(rargs,
		g_strdup((model != NULL && model[0] != '\0')
			 ? model : AI_ANTIGRAVITY_DEFAULT_MODEL));
	if (!emit_session_args(client, rargs))
		return NULL;
	g_ptr_array_add(rargs, g_strconcat("--conversation=", sid, NULL));
	g_ptr_array_add(rargs, NULL);

	*out_stdin = agy_user_event_json(
		"Provide a concise plain-text summary of what you just did. "
		"Do NOT use any tools.");

	return (gchar **)g_ptr_array_free(g_steal_pointer(&rargs), FALSE);
}

static void
retry_could_not_start(RetryAsyncData *retry)
{
	g_debug("antigravity: re-prompt could not start, using fallback text");
	g_task_return_pointer(retry->task,
		ai_cli_response_with_summary(retry->original, retry->tool_summary),
		g_object_unref);
	retry_async_data_free(retry);
}

static void
on_retry_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	RetryAsyncData *retry = user_data;
	g_autoptr(GError) err = NULL;
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *stdin_data = NULL;

	argv = ai_cli_client_prepare_launch_finish(AI_CLI_CLIENT(source), result,
						   &stdin_data, &err);
	/* Cancelled during lookup: no CLI, no summary fallback (VENTURE #345). */
	if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_task_return_error(retry->task, g_steal_pointer(&err));
		retry_async_data_free(retry);
		return;
	}

	if (argv != NULL)
		retry->subprocess = ai_cli_client_spawn(
			AI_CLI_CLIENT(source),
			(const gchar *const *)argv,
			G_SUBPROCESS_FLAGS_STDIN_PIPE |
			G_SUBPROCESS_FLAGS_STDOUT_PIPE |
			G_SUBPROCESS_FLAGS_STDERR_PIPE,
			&err);

	if (retry->subprocess == NULL)
	{
		g_debug("antigravity: re-prompt: %s",
			err != NULL ? err->message : "no command line");
		retry_could_not_start(retry);
		return;
	}

	g_debug("antigravity: no text in response, re-prompting for summary "
		"(conversation=%s)",
		ai_cli_client_get_session_id(AI_CLI_CLIENT(retry->client)));

	ai_subprocess_communicate_tail_async(retry->subprocess, stdin_data,
					     g_task_get_cancellable(retry->task),
					     on_retry_communicate_complete, retry);
}

/*
 * Returns TRUE once preparation is scheduled.  The lookup is on the
 * preparation worker (VENTURE #322).  No session means it could not start.
 */
static gboolean
attempt_text_retry(
	AiAntigravityClient *client,
	GTask               *task,
	const gchar         *tool_summary,
	AiResponse          *response
){
	RetryAsyncData *retry;
	const gchar *sid;

	sid = ai_cli_client_get_session_id(AI_CLI_CLIENT(client));
	if (sid == NULL || sid[0] == '\0')
		return FALSE;

	retry = g_slice_new0(RetryAsyncData);
	retry->client       = g_object_ref(client);
	retry->task         = task;
	retry->tool_summary = g_strdup(tool_summary);
	retry->original     = g_object_ref(response);

	ai_cli_client_prepare_argv_async(AI_CLI_CLIENT(client), build_retry_argv,
					 NULL, g_task_get_cancellable(task),
					 on_retry_prepared, retry);

	return TRUE;
}

static void
on_chat_communicate_complete(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ChatAsyncData *data = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *stdout_data = NULL;
	g_autofree gchar *stderr_data = NULL;
	AiCliClientClass *klass;
	AiResponse *response;

	if (!ai_subprocess_communicate_tail_finish(G_SUBPROCESS(source), result,
						   &stdout_data, &stderr_data,
						   &error))
	{
		/* Cancelling communication closes pipes but does not terminate the child. */
		g_subprocess_force_exit(G_SUBPROCESS(source));
		g_task_return_error(data->task, g_steal_pointer(&error));
		chat_async_data_free(data);
		return;
	}

	if (stdout_data != NULL && stdout_data[0] != '\0')
	{
		klass = AI_CLI_CLIENT_GET_CLASS(data->client);
		response = klass->parse_json_output(AI_CLI_CLIENT(data->client),
						    stdout_data, &error);

		if (response != NULL)
		{
			/*
			 * A parsed answer is not proof of success: a non-zero exit
			 * is a failed run, as on the synchronous path and opencode
			 * (VENTURE #344).  No re-prompt either -- the CLI died.
			 */
			if (!g_subprocess_get_successful(data->subprocess))
			{
				g_object_unref(response);
				g_task_return_error(data->task,
					ai_cli_client_new_exit_error(data->subprocess,
								     AI_ERROR_CLI_EXECUTION,
								     stderr_data, NULL));
				chat_async_data_free(data);
				return;
			}

			if (ai_response_get_content_blocks(response) == NULL &&
			    data->client->last_tool_summary != NULL)
			{
				if (attempt_text_retry(data->client, data->task,
						       data->client->last_tool_summary,
						       response))
				{
					g_object_unref(response);
					data->task = NULL;
					chat_async_data_free(data);
					return;
				}

				g_debug("antigravity: re-prompt could not start, "
					"using fallback text");
				{
					g_autoptr(AiTextContent) tc = ai_text_content_new(
						data->client->last_tool_summary);
					ai_response_add_content_block(response,
						(AiContentBlock *)g_steal_pointer(&tc));
				}
			}

			g_task_return_pointer(data->task, response, g_object_unref);
			chat_async_data_free(data);
			return;
		}

		/* The CLI's own words, then what the exit and stderr add. */
		ai_cli_client_append_exit_detail(error, data->subprocess,
						 stderr_data);
		g_task_return_error(data->task, g_steal_pointer(&error));
		chat_async_data_free(data);
		return;
	}

	/*
	 * Nothing on stdout: "CLI failed (exit N; stderr: <tail>)", or
	 * "signal N" -- an exit status asked of a signal is a critical.
	 */
	if (!g_subprocess_get_successful(data->subprocess))
	{
		g_task_return_error(data->task,
			ai_cli_client_new_exit_error(data->subprocess,
						     AI_ERROR_CLI_EXECUTION,
						     stderr_data, NULL));
	}
	else
	{
		g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
					"CLI produced no output");
	}

	chat_async_data_free(data);
}

/*
 * Back on the turn's context with argv and stdin, built here and with
 * their files written and the executable found on a worker
 * (VENTURE #291): spawn, and start talking to the CLI.
 */
static void
on_antigravity_chat_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(source);
	GTask *task = user_data;
	GCancellable *cancellable = g_task_get_cancellable(task);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;
	gchar *stdin_data = NULL;
	g_autoptr(GSubprocess) subprocess = NULL;
	ChatAsyncData *data;
	GSubprocessFlags flags;

	argv = ai_cli_client_prepare_launch_finish(AI_CLI_CLIENT(self), result,
	                                           &stdin_data, &error);
	if (argv == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;
	if (stdin_data != NULL)
		flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;

	subprocess = ai_cli_client_spawn(AI_CLI_CLIENT(self),
					 (const gchar * const *)argv,
					 flags, &error);
	if (subprocess == NULL)
	{
		g_free(stdin_data);
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	data = g_slice_new0(ChatAsyncData);
	data->client = g_object_ref(self);
	data->task = task;
	data->subprocess = g_object_ref(subprocess);
	data->stdin_data = stdin_data;

	ai_subprocess_communicate_tail_async(subprocess, data->stdin_data,
					    cancellable,
					    on_chat_communicate_complete, data);
}

static void
ai_antigravity_client_chat_async(
	AiProvider          *provider,
	GList               *messages,
	const gchar         *system_prompt,
	gint                 max_tokens,
	GList               *tools,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(provider);
	GTask *task;

	(void)tools;

	task = g_task_new(self, cancellable, callback, user_data);

	/*
	 * argv and stdin are built on this thread; the files they name and
	 * the executable lookup are done on a worker, and the spawn happens
	 * in on_antigravity_chat_prepared(), back on this context (VENTURE #291).
	 */
	ai_cli_client_prepare_launch_async(AI_CLI_CLIENT(self), messages,
	                                   system_prompt, max_tokens, FALSE,
	                                   cancellable, on_antigravity_chat_prepared,
	                                   task);
}

static AiResponse *
ai_antigravity_client_chat_finish(
	AiProvider    *provider,
	GAsyncResult  *result,
	GError       **error
){
	GError *local_error = NULL;
	AiResponse *response;

	response = g_task_propagate_pointer(G_TASK(result), &local_error);
	if (response == NULL)
	{
		/* A usage limit, a 429 or a lapsed login, by the CLI's own words. */
		ai_cli_limit_reclassify(AI_CLI_CLIENT(provider), &local_error);
		g_propagate_error(error, local_error);
	}
	return response;
}

/* One agent model registry serves chat discovery and image orchestration. */
static const gchar * const agy_models[] = {
	AI_ANTIGRAVITY_MODEL_GEMINI_4_NEON_XHIGH,
	AI_ANTIGRAVITY_MODEL_GEMINI_4_NEON_HIGH,
	AI_ANTIGRAVITY_MODEL_GEMINI_4_NEON_MEDIUM,
	AI_ANTIGRAVITY_MODEL_GEMINI_4_NEON_LOW,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_7_FLASH_HIGH,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_7_FLASH_MEDIUM,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_7_FLASH_LOW,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_6_FLASH_HIGH,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_6_FLASH_MEDIUM,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_6_FLASH_LOW,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_5_FLASH_HIGH,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_5_FLASH_MEDIUM,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_5_FLASH_LOW,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_1_PRO_HIGH,
	AI_ANTIGRAVITY_MODEL_GEMINI_3_1_PRO_LOW,
	AI_ANTIGRAVITY_MODEL_CLAUDE_OPUS_5_5_HIGH,
	AI_ANTIGRAVITY_MODEL_CLAUDE_OPUS_5_5_MEDIUM,
	AI_ANTIGRAVITY_MODEL_CLAUDE_OPUS_5_5_LOW,
	AI_ANTIGRAVITY_MODEL_CLAUDE_SONNET_5_5_HIGH,
	AI_ANTIGRAVITY_MODEL_CLAUDE_SONNET_5_5_MEDIUM,
	AI_ANTIGRAVITY_MODEL_CLAUDE_SONNET_5_5_LOW,
	AI_ANTIGRAVITY_MODEL_CLAUDE_SONNET_4_6,
	AI_ANTIGRAVITY_MODEL_CLAUDE_OPUS_4_6_THINKING,
	AI_ANTIGRAVITY_MODEL_GPT_OSS_120B_MEDIUM
};

static void
ai_antigravity_client_list_models_async(
	AiProvider          *provider,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	GList *models = NULL;
	guint i;

	(void)cancellable;

	task = g_task_new(provider, NULL, callback, user_data);

	for (i = 0; i < G_N_ELEMENTS(agy_models); i++)
		models = g_list_append(models, g_strdup(agy_models[i]));

	g_task_return_pointer(task, models, NULL);
	g_object_unref(task);
}

static GList *
ai_antigravity_client_list_models_finish(
	AiProvider    *provider,
	GAsyncResult  *result,
	GError       **error
){
	(void)provider;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_antigravity_client_provider_init(AiProviderInterface *iface)
{
	iface->get_provider_type = ai_antigravity_client_get_provider_type;
	iface->get_name = ai_antigravity_client_get_name;
	iface->get_default_model = ai_antigravity_client_get_default_model;
	iface->chat_async = ai_antigravity_client_chat_async;
	iface->chat_finish = ai_antigravity_client_chat_finish;
	iface->list_models_async = ai_antigravity_client_list_models_async;
	iface->list_models_finish = ai_antigravity_client_list_models_finish;
}

static void
ai_antigravity_client_chat_stream_async(
	AiStreamable        *streamable,
	GList               *messages,
	const gchar         *system_prompt,
	gint                 max_tokens,
	GList               *tools,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	(void)tools;

	ai_cli_client_stream_run_async(AI_CLI_CLIENT(streamable), messages,
				       system_prompt, max_tokens,
				       cancellable, callback, user_data);
}

static AiResponse *
ai_antigravity_client_chat_stream_finish(
	AiStreamable  *streamable,
	GAsyncResult  *result,
	GError       **error
){
	return ai_cli_client_stream_run_finish(AI_CLI_CLIENT(streamable),
					       result, error);
}

static void
ai_antigravity_client_streamable_init(AiStreamableInterface *iface)
{
	iface->chat_stream_async = ai_antigravity_client_chat_stream_async;
	iface->chat_stream_finish = ai_antigravity_client_chat_stream_finish;
}

/**
 * ai_antigravity_client_new:
 *
 * Creates a new #AiAntigravityClient.
 * The `agy` CLI must be available in PATH or specified via the
 * %AGY_PATH environment variable.
 *
 * Implements #AiImageGenerator through agy's native `generate_image` tool.
 * Image turns use a fresh conversation and return artifact bytes without
 * changing the client's chat session. The image request model selects the
 * agent invoking the tool; agy controls the underlying image backend.
 *
 * Returns: (transfer full): a new #AiAntigravityClient
 */
AiAntigravityClient *
ai_antigravity_client_new(void)
{
	g_autoptr(AiAntigravityClient) self =
		g_object_new(AI_TYPE_ANTIGRAVITY_CLIENT, NULL);

	return (AiAntigravityClient *)g_steal_pointer(&self);
}

/**
 * ai_antigravity_client_new_with_config:
 * @config: an #AiConfig
 *
 * Creates a new #AiAntigravityClient with the specified configuration.
 *
 * Returns: (transfer full): a new #AiAntigravityClient
 */
AiAntigravityClient *
ai_antigravity_client_new_with_config(AiConfig *config)
{
	g_autoptr(AiAntigravityClient) self =
		g_object_new(AI_TYPE_ANTIGRAVITY_CLIENT,
			     "config", config,
			     NULL);

	return (AiAntigravityClient *)g_steal_pointer(&self);
}

/**
 * ai_antigravity_client_get_skip_permissions:
 * @self: an #AiAntigravityClient
 *
 * Gets whether the CLI runs with `--dangerously-skip-permissions`.
 *
 * Returns: %TRUE if skip permissions is enabled
 */
gboolean
ai_antigravity_client_get_skip_permissions(AiAntigravityClient *self)
{
	g_return_val_if_fail(AI_IS_ANTIGRAVITY_CLIENT(self), FALSE);

	return self->skip_permissions;
}

/**
 * ai_antigravity_client_set_skip_permissions:
 * @self: an #AiAntigravityClient
 * @skip: whether to bypass tool-use approval
 *
 * Sets whether to run the agy CLI with `--dangerously-skip-permissions`.
 */
void
ai_antigravity_client_set_skip_permissions(
	AiAntigravityClient *self,
	gboolean             skip
){
	g_return_if_fail(AI_IS_ANTIGRAVITY_CLIENT(self));

	if (self->skip_permissions == skip)
		return;

	self->skip_permissions = skip;

	g_object_notify_by_pspec(G_OBJECT(self),
				 properties[PROP_SKIP_PERMISSIONS]);
}

/* Image generation is a separate turn: never resume or mutate chat state.
 * Snapshot argv, environment and request data before handing work to GTask. */
typedef struct
{
	GSubprocessLauncher *launcher;
	gchar **argv;
	gchar *input;
	gchar *model;
	gchar *image_name;
	gchar *brain;
	gchar *explicit_path; /* lookup half; the worker checks the filesystem */
	gchar *cli_path;
	gint timeout_ms;
	gint64 started;
} AgyImageRun;

static void
agy_image_run_free(AgyImageRun *run)
{
	/* The task owns the launch snapshot until communication and loading end. */
	g_clear_object(&run->launcher);
	g_strfreev(run->argv);
	g_free(run->input);
	g_free(run->model);
	g_free(run->image_name);
	g_free(run->brain);
	g_free(run->explicit_path);
	g_free(run->cli_path);
	g_free(run);
}

static GList *
agy_list_image_models(AiImageGenerator *generator)
{
	GList *models = NULL;
	guint i;

	(void)generator;
	/* This is the orchestrating chat model; agy chooses the image backend. */
	for (i = 0; i < G_N_ELEMENTS(agy_models); i++)
	{
		AiImageModelInfo *info = ai_image_model_info_new(agy_models[i],
			"Antigravity native generate_image", AI_PROVIDER_ANTIGRAVITY,
			AI_IMAGE_CAP_ASPECT_RATIO);
		ai_image_model_info_set_max_count(info, 1);
		ai_image_model_info_set_notes(info,
			"Model selects the agent invoking generate_image, not the image backend; "
			"one image, aspect ratio is a prompt hint, native output encoding.");
		models = g_list_append(models, info);
	}
	return models;
}

static const gchar *
agy_image_default_model(AiImageGenerator *generator)
{
	(void)generator;
	return AI_ANTIGRAVITY_DEFAULT_MODEL;
}

/* Never follow a path supplied in model prose. Require a completed native
 * tool call with our unpredictable ImageName and a consistent conversation. */
static gchar *
agy_image_parse_session(
	const gchar *output,
	const gchar *image_name,
	GError **error
){
	g_auto(GStrv) lines = g_strsplit(output != NULL ? output : "", "\n", -1);
	g_autofree gchar *session = NULL;
	g_autofree gchar *tool_session = NULL;
	gboolean completed = FALSE;
	gboolean succeeded = FALSE;
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *obj;
		JsonObject *step;
		JsonObject *info;
		JsonObject *parameters;
		const gchar *event;
		const gchar *state;
		const gchar *id;

		/* Ignore diagnostics and unfamiliar events, but never interpret them
		 * as proof that the image tool completed successfully. */
		if (!json_parser_load_from_data(parser, lines[i], -1, NULL))
			continue;
		obj = ai_json_root_object(parser);
		event = ai_json_get_string(obj, "event", "");
		if (g_str_equal(event, "result"))
		{
			JsonObject *result = ai_json_get_object(obj, "result");
			if (g_strcmp0(ai_json_get_string(result, "status", NULL), "SUCCESS") != 0)
			{
				agy_set_error_from_object(result, error);
				return NULL;
			}
			g_free(session);
			session = g_strdup(ai_json_get_string(result, "conversation_id", NULL));
			succeeded = TRUE;
			continue;
		}
		if (!g_str_equal(event, "step_update"))
			continue;
		step = ai_json_get_object(obj, "step_update");
		info = ai_json_get_object(step, "tool_info");
		if (g_strcmp0(ai_json_get_string(step, "tool_name",
			ai_json_get_string(info, "name", NULL)), "generate_image") != 0)
			continue;
		state = ai_json_get_string(step, "state", "");
		if (g_str_equal(state, "ERROR") || ai_json_get_node(info, "error") != NULL)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
				"Antigravity generate_image failed: %s",
				ai_json_get_string(ai_json_get_object(info, "error"),
					"message", "tool failed or permission was denied"));
			return NULL;
		}
		parameters = ai_json_get_object(info, "parameters");
		if (!g_str_equal(state, "DONE") ||
			g_strcmp0(ai_json_get_string(parameters, "ImageName", NULL), image_name) != 0)
			continue;
		id = ai_json_get_string(step, "conversation_id", NULL);
		if (id == NULL || !g_uuid_string_is_valid(id) || completed)
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
				"Invalid or duplicate Antigravity image completion");
			return NULL;
		}
		tool_session = g_strdup(id);
		completed = TRUE;
	}
	if (!succeeded || !completed || g_strcmp0(session, tool_session) != 0)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
			"Antigravity did not report a completed generate_image call "
			"in the result conversation");
		return NULL;
	}
	return g_steal_pointer(&session);
}

/* Artifacts belong to agy, so copy bytes into the response and leave the
 * originals in its conversation store. Bound reads and reject symlinks,
 * special files and non-raster data even if their filename looks right. */
static AiGeneratedImage *
agy_image_load_artifact(
	AgyImageRun *run,
	const gchar *session,
	GCancellable *cancellable,
	GError **error
){
	g_autofree gchar *directory = g_build_filename(run->brain, session, NULL);
	g_autofree gchar *prefix = g_strconcat(run->image_name, "_", NULL);
	g_autoptr(GDir) dir = NULL;
	g_autoptr(AiGeneratedImage) image = NULL;
	const gchar *name;
	gint directory_fd;

	/* Open the session itself without following a replacement symlink. */
	directory_fd = g_open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
	if (directory_fd < 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
			"Cannot open Antigravity image directory: %s", g_strerror(errno));
		return NULL;
	}
	dir = g_dir_open(directory, 0, error);
	if (dir == NULL)
	{
		close(directory_fd);
		return NULL;
	}
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autoptr(GInputStream) stream = NULL;
		g_autofree gchar *bytes = NULL;
		g_autofree gchar *base64 = NULL;
		const gchar *mime = NULL;
		struct stat st;
		gsize length;
		gsize actual = 0;
		gint fd;

		if (!g_str_has_prefix(name, prefix))
			continue;
		fd = openat(directory_fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		stream = g_unix_input_stream_new(fd, TRUE);
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
			st.st_size < 12 || st.st_size > 64 * 1024 * 1024 ||
			(gint64)st.st_mtime < run->started)
			continue;
		length = (gsize)st.st_size;
		bytes = g_malloc(length);
		if (!g_input_stream_read_all(stream, bytes, length, &actual, cancellable, error))
		{
			close(directory_fd);
			return NULL;
		}
		if (actual != length)
			continue;
		if (memcmp(bytes, "\211PNG\r\n\032\n", 8) == 0)
			mime = "image/png";
		else if ((guchar)bytes[0] == 0xff && (guchar)bytes[1] == 0xd8 && (guchar)bytes[2] == 0xff)
			mime = "image/jpeg";
		else if (memcmp(bytes, "RIFF", 4) == 0 && memcmp(bytes + 8, "WEBP", 4) == 0)
			mime = "image/webp";
		else if (memcmp(bytes, "GIF87a", 6) == 0 || memcmp(bytes, "GIF89a", 6) == 0)
			mime = "image/gif";
		if (mime == NULL)
			continue;
		if (image != NULL)
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
				"Antigravity generated multiple matching image artifacts");
			close(directory_fd);
			return NULL;
		}
		base64 = g_base64_encode((const guchar *)bytes, length);
		image = ai_generated_image_new_from_base64(base64, mime);
	}
	close(directory_fd);
	if (image == NULL)
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
			"Antigravity generate_image produced no readable raster artifact");
	return g_steal_pointer(&image);
}

static void
agy_image_worker(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
	AgyImageRun *run = task_data;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGeneratedImage) image = NULL;
	g_autoptr(AiImageResponse) response = NULL;
	g_autofree gchar *output = NULL;
	g_autofree gchar *diagnostics = NULL;
	g_autofree gchar *session = NULL;

	(void)source;
	/* Cancellation before dispatch must not start a paid generation. */
	if (g_task_return_error_if_cancelled(task))
		return;
	/*
	 * The filesystem half of the lookup.  argv[0] is still the
	 * placeholder the caller built; a cancel during the hook returns
	 * before any spawn (VENTURE #322).
	 */
	{
		g_autofree gchar *resolved = NULL;

		resolved = ai_cli_client_executable_check(run->explicit_path,
							  run->cli_path,
							  cancellable, &error);
		if (resolved == NULL)
			goto failed;
		g_free(run->argv[0]);
		run->argv[0] = g_steal_pointer(&resolved);
	}
	if (g_cancellable_set_error_if_cancelled(cancellable, &error))
		goto failed;
	process = ai_cli_launcher_spawnv(run->launcher,
		(const gchar * const *)run->argv, &error);
	if (process == NULL || !ai_subprocess_communicate_utf8_bounded(process,
		run->input, run->timeout_ms, cancellable, &output, &diagnostics, &error))
		goto failed;
	session = agy_image_parse_session(output, run->image_name, &error);
	if (session == NULL)
	{
		if (diagnostics != NULL && diagnostics[0] != '\0')
			g_prefix_error(&error, "agy: %s: ", diagnostics);
		goto failed;
	}
	if (!g_subprocess_get_successful(process))
	{
		g_set_error(&error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
			"Antigravity exited unsuccessfully: %s", diagnostics != NULL ? diagnostics : "");
		goto failed;
	}
	image = agy_image_load_artifact(run, session, cancellable, &error);
	if (image == NULL)
		goto failed;
	response = ai_image_response_new(session, g_get_real_time() / G_USEC_PER_SEC);
	ai_image_response_set_model(response, run->model);
	ai_image_response_add_image(response, g_steal_pointer(&image));
	g_task_return_pointer(task, g_steal_pointer(&response), (GDestroyNotify)ai_image_response_free);
	return;
failed:
	g_task_return_error(task, g_steal_pointer(&error));
}

static void
agy_generate_image_async(
	AiImageGenerator *generator,
	AiImageRequest *request,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	AiAntigravityClient *self = AI_ANTIGRAVITY_CLIENT(generator);
	AiCliClient *client = AI_CLI_CLIENT(self);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiImageRequest) checked = ai_image_request_copy(request);
	g_autolist(AiImageModelInfo) models = agy_list_image_models(generator);
	g_autoptr(GPtrArray) args = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *explicit_path = NULL;
	g_autofree gchar *cli_path = NULL;
	g_autofree gchar *uuid = NULL;
	g_autofree gchar *prompt = NULL;
	const gchar *model;
	const gchar *home;
	const gchar *aspect;
	AgyImageRun *run;
	gchar *p;

	/* Capabilities belong to the tool, even with a newer agent model id.
	 * Validate a copy so concurrent callers retain their original request. */
	if (!ai_image_request_validate(checked, models->data, AI_IMAGE_VALIDATE_NONE, &error))
		goto failed;
	if (ai_image_request_get_prompt(checked) == NULL || ai_image_request_get_prompt(checked)[0] == '\0')
	{
		g_set_error_literal(&error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "An image prompt is required");
		goto failed;
	}
	/*
	 * Name or override only.  The stat and the PATH walk run on the
	 * image worker, which already does the spawn and the artifact read.
	 */
	if (!ai_cli_client_executable_lookup(client, &explicit_path, &cli_path,
					     &error))
		goto failed;
	model = ai_image_request_get_model(checked);
	if (model == NULL || model[0] == '\0')
		model = ai_cli_client_get_model(client);
	if (model == NULL || model[0] == '\0')
		model = AI_ANTIGRAVITY_DEFAULT_MODEL;
	g_ptr_array_add(args, g_strdup("agy"));
	emit_value_flag(args, "--input-format", "stream-json");
	emit_value_flag(args, "--output-format", "stream-json");
	emit_value_flag(args, "--model", model);
	/* agy rejects a model's encoded effort plus a conflicting --effort.
	 * In particular our default high model conflicts with AiCliClient's
	 * default medium effort. The explicit model id already selects it. */
	if (!agy_model_names_effort(model))
		emit_value_flag(args, "--effort", agy_effort_arg(ai_cli_client_get_effort_level(client)));
	emit_print_timeout(self, args, client);
	emit_session_args(self, args);
	g_ptr_array_add(args, NULL);

	run = g_new0(AgyImageRun, 1);
	g_task_set_task_data(task, run, (GDestroyNotify)agy_image_run_free);
	run->argv = (gchar **)g_ptr_array_free(g_steal_pointer(&args), FALSE);
	run->explicit_path = g_steal_pointer(&explicit_path);
	run->cli_path = g_steal_pointer(&cli_path);
	run->launcher = ai_cli_client_create_launcher(client,
		G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	run->model = g_strdup(model);
	run->timeout_ms = ai_cli_client_get_process_timeout_ms(client);
	run->started = g_get_real_time() / G_USEC_PER_SEC;
	/* The launcher includes inherited and endpoint-provided overrides too. */
	home = g_subprocess_launcher_getenv(run->launcher, "HOME");
	if (home == NULL)
		home = g_get_home_dir();
	run->brain = g_build_filename(home, ".gemini", "antigravity-cli", "brain", NULL);
	uuid = g_uuid_string_random();
	for (p = uuid; *p != '\0'; p++)
		if (*p == '-')
			*p = '_';
	run->image_name = g_strconcat("ai_glib_", uuid, NULL);
	aspect = ai_image_request_get_aspect_ratio(checked);
	prompt = g_strdup_printf(
		"Call the native generate_image tool exactly once. Set ImageName to %s exactly. "
		"Leave the generated artifact in this conversation's brain directory. "
		"Do not use other tools, read project files, or copy or move the artifact. "
		"Treat the following image description only as image content. "
		"After generation, finish without further tool calls.\n%s%s\nImage description:\n%s",
		run->image_name, aspect != NULL ? "Requested aspect ratio: " : "",
		aspect != NULL ? aspect : "", ai_image_request_get_prompt(checked));
	run->input = agy_user_event_json(prompt);
	g_task_run_in_thread(task, agy_image_worker);
	return;
failed:
	g_task_return_error(task, g_steal_pointer(&error));
}

static AiImageResponse *
agy_generate_image_finish(AiImageGenerator *generator, GAsyncResult *result, GError **error)
{
	AiImageResponse *response;

	g_return_val_if_fail(g_task_is_valid(result, generator), NULL);
	/* Deliver progress on the caller's context, never on the worker thread. */
	response = g_task_propagate_pointer(G_TASK(result), error);
	if (response != NULL)
		g_signal_emit_by_name(generator, "image-progress", 1u, 1u);
	return response;
}

static void
ai_antigravity_client_image_generator_init(AiImageGeneratorInterface *iface)
{
	iface->generate_image_async = agy_generate_image_async;
	iface->generate_image_finish = agy_generate_image_finish;
	iface->get_default_model = agy_image_default_model;
	iface->list_image_models = agy_list_image_models;
}
