/*
 * ai-claude-code-client.c - Claude Code CLI client
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "providers/ai-claude-code-client.h"
#include "providers/ai-claude-code-client-internal.h"
#include "providers/ai-claude-launch.h"
#include "providers/ai-claude-interact.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-interactive.h"
#include "core/ai-subprocess-util.h"
#include "core/ai-cli-limit-private.h"
#include "core/ai-cli-steer-private.h"
#include "core/ai-json-util.h"
#include "providers/ai-claude-sandbox-private.h"
#include "core/ai-error.h"
#include "core/ai-session-limit.h"
#include "core/ai-event.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-use.h"
#include "model/ai-tool-result.h"

/*
 * Private structure for AiClaudeCodeClient.
 */
/* Five minutes: a long pause in a call, and not a process left for a day. */
#define CC_KEEP_PROCESS_IDLE_MS (5 * 60 * 1000)

struct _AiClaudeCodeClient
{
    AiCliClient parent_instance;
    gchar *sandbox;

    gdouble  total_cost;
    gboolean skip_permissions;
    gchar   *mcp_config_path;    /* nullable: --mcp-config <path> */
    gchar   *saved_mcp_config_path;
    gboolean endpoint_config_active;
    gint     last_input_tokens;  /* the last result's input_tokens, -1 before any */

    /*
     * The account's session limit, seen in this run's output.
     *
     * A usage limit is not a failed request: the CLI never contacts the
     * API, writes one assistant message of its own naming no model, and
     * exits non-zero.  From the exit status alone that is
     * indistinguishable from any other failure, so it was retried at
     * once and every retry hit the same wall -- for a limit whose own
     * message said it would not clear for hours.
     *
     * Recorded as the output is parsed and read when the exit is
     * handled, because those are two different places and only the
     * first one can see it.
     */
    gboolean session_limited;
    gint64   session_limit_reset;   /* Unix seconds, or 0 if not stated */

    /*
     * Tool access short of --dangerously-skip-permissions. Each is emitted
     * only when set, so an unconfigured client builds the same argv it
     * always did.
     */
    gchar   *permission_mode;
    gchar   *allowed_tools;
    gchar   *disallowed_tools;
    gchar   *additional_directories;

    /*
     * The rest of what `claude --print` accepts. Each is emitted only when
     * set, so an unconfigured client builds the same argv it always did.
     */
    gchar   *agent;
    gchar   *agents_json;
    gchar   *append_system_prompt;
    gchar   *fallback_model;
    gchar   *json_schema;
    gchar   *settings;
    gchar   *setting_sources;
    gchar   *tools;
    gchar   *betas;
    gchar   *autocompact;
    gchar   *plugin_dirs;
    gchar   *plugin_urls;
    gchar   *debug_filter;
    gchar   *debug_file;
    gdouble  max_budget_usd;          /* 0 means "unset" */
    gboolean strict_mcp_config;
    gboolean disable_slash_commands;
    gboolean include_partial_messages;
    gboolean include_hook_events;
    gboolean forward_subagent_text;
    gboolean drop_refused_drafts;
    gboolean exclude_dynamic_system_prompt_sections;
    gboolean debug;
    gboolean bare;
    gboolean safe_mode;
    gboolean continue_session;
    gchar   *resume_session_at;
    gchar   *last_message_id;
    gboolean steerable;
    gboolean keep_process;
    guint    keep_process_idle_ms;

    /* Cached summary for the re-prompt fallback when the AI
     * produces no text (empty "result" with tool use only). */
    gchar *last_tool_summary;

    /*
     * Where the two system prompts were spilled for the turn being
     * built, so they can be removed again.
     *
     * The client owns them rather than the turn: the re-prompt path
     * builds a second command line from the same client and re-emits
     * --append-system-prompt-file, so a file freed with the first
     * turn's data would be named to a process that had not read it yet.
     */
    gchar *system_prompt_path;
    gchar *append_system_prompt_path;

    /*
     * Whether the command line being built reads stream-json on stdin, so
     * build_stdin (called right after build_argv, without its streaming
     * flag) writes a JSON user event instead of plain text.  Streaming
     * always does: that is what keeps a turn steerable.
     */
    gboolean stdin_json;
};

/*
 * Interface implementations forward declarations.
 */
static void ai_claude_code_client_provider_init(AiProviderInterface *iface);
static void ai_claude_code_client_streamable_init(AiStreamableInterface *iface);
static void ai_claude_code_client_steerable_init(AiSteerableInterface *iface);
static void ai_claude_code_client_interactive_init(AiInteractiveInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiClaudeCodeClient, ai_claude_code_client, AI_TYPE_CLI_CLIENT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                              ai_claude_code_client_provider_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE,
                                              ai_claude_code_client_streamable_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STEERABLE,
                                              ai_claude_code_client_steerable_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_INTERACTIVE,
                                              ai_claude_code_client_interactive_init))

/*
 * Property IDs.
 */
enum
{
    PROP_0,
    PROP_TOTAL_COST,
    PROP_SANDBOX,
    PROP_SKIP_PERMISSIONS,
    PROP_MCP_CONFIG_PATH,
    PROP_PERMISSION_MODE,
    PROP_ALLOWED_TOOLS,
    PROP_DISALLOWED_TOOLS,
    PROP_ADDITIONAL_DIRECTORIES,
    PROP_AGENT,
    PROP_AGENTS_JSON,
    PROP_APPEND_SYSTEM_PROMPT,
    PROP_FALLBACK_MODEL,
    PROP_JSON_SCHEMA,
    PROP_SETTINGS,
    PROP_SETTING_SOURCES,
    PROP_TOOLS,
    PROP_BETAS,
    PROP_AUTOCOMPACT,
    PROP_PLUGIN_DIRS,
    PROP_PLUGIN_URLS,
    PROP_DEBUG_FILTER,
    PROP_DEBUG_FILE,
    PROP_MAX_BUDGET_USD,
    PROP_STRICT_MCP_CONFIG,
    PROP_DISABLE_SLASH_COMMANDS,
    PROP_INCLUDE_PARTIAL_MESSAGES,
    PROP_INCLUDE_HOOK_EVENTS,
    PROP_FORWARD_SUBAGENT_TEXT,
    PROP_DROP_REFUSED_DRAFTS,
    PROP_EXCLUDE_DYNAMIC_SYSTEM_PROMPT_SECTIONS,
    PROP_DEBUG,
    PROP_BARE,
    PROP_SAFE_MODE,
    PROP_CONTINUE_SESSION,
    PROP_STEERABLE,
    PROP_RESUME_SESSION_AT,
    PROP_LAST_MESSAGE_ID,
    PROP_KEEP_PROCESS,
    PROP_KEEP_PROCESS_IDLE_MS,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

/*
 * Signal IDs for AiClaudeCodeClient-specific events.
 */
enum
{
    SIGNAL_CONTEXT_COMPACTED,
    N_CC_SIGNALS
};

static guint cc_signals[N_CC_SIGNALS];

static void
ai_claude_code_client_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(object);

    switch (prop_id)
    {
        case PROP_TOTAL_COST:
            g_value_set_double(value, self->total_cost);
            break;
        case PROP_SANDBOX:
            g_value_set_string(value, self->sandbox);
            break;
        case PROP_SKIP_PERMISSIONS:
            g_value_set_boolean(value, self->skip_permissions);
            break;
        case PROP_MCP_CONFIG_PATH:
            g_value_set_string(value, self->mcp_config_path);
            break;
        case PROP_PERMISSION_MODE:
            g_value_set_string(value, self->permission_mode);
            break;
        case PROP_ALLOWED_TOOLS:
            g_value_set_string(value, self->allowed_tools);
            break;
        case PROP_DISALLOWED_TOOLS:
            g_value_set_string(value, self->disallowed_tools);
            break;
        case PROP_ADDITIONAL_DIRECTORIES:
            g_value_set_string(value, self->additional_directories);
            break;
        case PROP_AGENT:
            g_value_set_string(value, self->agent);
            break;
        case PROP_AGENTS_JSON:
            g_value_set_string(value, self->agents_json);
            break;
        case PROP_APPEND_SYSTEM_PROMPT:
            g_value_set_string(value, self->append_system_prompt);
            break;
        case PROP_FALLBACK_MODEL:
            g_value_set_string(value, self->fallback_model);
            break;
        case PROP_JSON_SCHEMA:
            g_value_set_string(value, self->json_schema);
            break;
        case PROP_SETTINGS:
            g_value_set_string(value, self->settings);
            break;
        case PROP_SETTING_SOURCES:
            g_value_set_string(value, self->setting_sources);
            break;
        case PROP_TOOLS:
            g_value_set_string(value, self->tools);
            break;
        case PROP_BETAS:
            g_value_set_string(value, self->betas);
            break;
        case PROP_AUTOCOMPACT:
            g_value_set_string(value, self->autocompact);
            break;
        case PROP_PLUGIN_DIRS:
            g_value_set_string(value, self->plugin_dirs);
            break;
        case PROP_PLUGIN_URLS:
            g_value_set_string(value, self->plugin_urls);
            break;
        case PROP_DEBUG_FILTER:
            g_value_set_string(value, self->debug_filter);
            break;
        case PROP_DEBUG_FILE:
            g_value_set_string(value, self->debug_file);
            break;
        case PROP_MAX_BUDGET_USD:
            g_value_set_double(value, self->max_budget_usd);
            break;
        case PROP_STRICT_MCP_CONFIG:
            g_value_set_boolean(value, self->strict_mcp_config);
            break;
        case PROP_DISABLE_SLASH_COMMANDS:
            g_value_set_boolean(value, self->disable_slash_commands);
            break;
        case PROP_INCLUDE_PARTIAL_MESSAGES:
            g_value_set_boolean(value, self->include_partial_messages);
            break;
        case PROP_INCLUDE_HOOK_EVENTS:
            g_value_set_boolean(value, self->include_hook_events);
            break;
        case PROP_FORWARD_SUBAGENT_TEXT:
            g_value_set_boolean(value, self->forward_subagent_text);
            break;
        case PROP_DROP_REFUSED_DRAFTS:
            g_value_set_boolean(value, self->drop_refused_drafts);
            break;
        case PROP_EXCLUDE_DYNAMIC_SYSTEM_PROMPT_SECTIONS:
            g_value_set_boolean(value,
                self->exclude_dynamic_system_prompt_sections);
            break;
        case PROP_DEBUG:
            g_value_set_boolean(value, self->debug);
            break;
        case PROP_BARE:
            g_value_set_boolean(value, self->bare);
            break;
        case PROP_SAFE_MODE:
            g_value_set_boolean(value, self->safe_mode);
            break;
        case PROP_CONTINUE_SESSION:
            g_value_set_boolean(value, self->continue_session);
            break;
        case PROP_RESUME_SESSION_AT:
            g_value_set_string(value, self->resume_session_at);
            break;
        case PROP_LAST_MESSAGE_ID:
            g_value_set_string(value, self->last_message_id);
            break;
        case PROP_STEERABLE:
            g_value_set_boolean(value, self->steerable);
            break;
        case PROP_KEEP_PROCESS:
            g_value_set_boolean(value, self->keep_process);
            break;
        case PROP_KEEP_PROCESS_IDLE_MS:
            g_value_set_uint(value, self->keep_process_idle_ms);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_claude_code_client_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(object);

    switch (prop_id)
    {
        case PROP_SANDBOX:
            g_free(self->sandbox);
            self->sandbox = g_value_dup_string(value);
            break;
        case PROP_SKIP_PERMISSIONS:
            self->skip_permissions = g_value_get_boolean(value);
            break;
        case PROP_MCP_CONFIG_PATH:
            g_free(self->mcp_config_path);
            self->mcp_config_path = g_value_dup_string(value);
            break;
        case PROP_PERMISSION_MODE:
            g_free(self->permission_mode);
            self->permission_mode = g_value_dup_string(value);
            break;
        case PROP_ALLOWED_TOOLS:
            g_free(self->allowed_tools);
            self->allowed_tools = g_value_dup_string(value);
            break;
        case PROP_DISALLOWED_TOOLS:
            g_free(self->disallowed_tools);
            self->disallowed_tools = g_value_dup_string(value);
            break;
        case PROP_ADDITIONAL_DIRECTORIES:
            g_free(self->additional_directories);
            self->additional_directories = g_value_dup_string(value);
            break;
        case PROP_AGENT:
            g_free(self->agent);
            self->agent = g_value_dup_string(value);
            break;
        case PROP_AGENTS_JSON:
            g_free(self->agents_json);
            self->agents_json = g_value_dup_string(value);
            break;
        case PROP_APPEND_SYSTEM_PROMPT:
            g_free(self->append_system_prompt);
            self->append_system_prompt = g_value_dup_string(value);
            break;
        case PROP_FALLBACK_MODEL:
            g_free(self->fallback_model);
            self->fallback_model = g_value_dup_string(value);
            break;
        case PROP_JSON_SCHEMA:
            g_free(self->json_schema);
            self->json_schema = g_value_dup_string(value);
            break;
        case PROP_SETTINGS:
            g_free(self->settings);
            self->settings = g_value_dup_string(value);
            break;
        case PROP_SETTING_SOURCES:
            g_free(self->setting_sources);
            self->setting_sources = g_value_dup_string(value);
            break;
        case PROP_TOOLS:
            g_free(self->tools);
            self->tools = g_value_dup_string(value);
            break;
        case PROP_BETAS:
            g_free(self->betas);
            self->betas = g_value_dup_string(value);
            break;
        case PROP_AUTOCOMPACT:
            g_free(self->autocompact);
            self->autocompact = g_value_dup_string(value);
            break;
        case PROP_PLUGIN_DIRS:
            g_free(self->plugin_dirs);
            self->plugin_dirs = g_value_dup_string(value);
            break;
        case PROP_PLUGIN_URLS:
            g_free(self->plugin_urls);
            self->plugin_urls = g_value_dup_string(value);
            break;
        case PROP_DEBUG_FILTER:
            g_free(self->debug_filter);
            self->debug_filter = g_value_dup_string(value);
            break;
        case PROP_DEBUG_FILE:
            g_free(self->debug_file);
            self->debug_file = g_value_dup_string(value);
            break;
        case PROP_MAX_BUDGET_USD:
            self->max_budget_usd = g_value_get_double(value);
            break;
        case PROP_STRICT_MCP_CONFIG:
            self->strict_mcp_config = g_value_get_boolean(value);
            break;
        case PROP_DISABLE_SLASH_COMMANDS:
            self->disable_slash_commands = g_value_get_boolean(value);
            break;
        case PROP_INCLUDE_PARTIAL_MESSAGES:
            self->include_partial_messages = g_value_get_boolean(value);
            break;
        case PROP_INCLUDE_HOOK_EVENTS:
            self->include_hook_events = g_value_get_boolean(value);
            break;
        case PROP_FORWARD_SUBAGENT_TEXT:
            self->forward_subagent_text = g_value_get_boolean(value);
            break;
        case PROP_DROP_REFUSED_DRAFTS:
            self->drop_refused_drafts = g_value_get_boolean(value);
            break;
        case PROP_EXCLUDE_DYNAMIC_SYSTEM_PROMPT_SECTIONS:
            self->exclude_dynamic_system_prompt_sections =
                g_value_get_boolean(value);
            break;
        case PROP_DEBUG:
            self->debug = g_value_get_boolean(value);
            break;
        case PROP_BARE:
            self->bare = g_value_get_boolean(value);
            break;
        case PROP_SAFE_MODE:
            self->safe_mode = g_value_get_boolean(value);
            break;
        case PROP_CONTINUE_SESSION:
            self->continue_session = g_value_get_boolean(value);
            break;
        case PROP_RESUME_SESSION_AT:
            g_free(self->resume_session_at);
            self->resume_session_at = g_value_dup_string(value);
            break;
        case PROP_STEERABLE:
            self->steerable = g_value_get_boolean(value);
            /* Tells the shared stream reader to keep stdin open. */
            ai_cli_steer_set_open_input(AI_CLI_CLIENT(self),
                                        self->steerable || self->keep_process);
            break;
        case PROP_KEEP_PROCESS:
            self->keep_process = g_value_get_boolean(value);
            /* The next prompt goes in on the same stdin, so it stays open. */
            ai_cli_steer_set_open_input(AI_CLI_CLIENT(self),
                                        self->steerable || self->keep_process);
            if (!self->keep_process)
                ai_cli_client_keep_process(AI_CLI_CLIENT(self), NULL, 0);
            break;
        case PROP_KEEP_PROCESS_IDLE_MS:
            self->keep_process_idle_ms = g_value_get_uint(value);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

/*
 * The permission modes the claude CLI accepts. Validated here rather than
 * passed straight through so a typo produces one clear warning instead of a
 * subprocess that exits non-zero with the CLI's own usage text.
 */
static const gchar *AI_CLAUDE_PERMISSION_MODES[] = {
    "acceptEdits", "auto", "bypassPermissions", "manual", "dontAsk", "plan",
    NULL
};

static gboolean
permission_mode_is_valid(const gchar *mode)
{
    gsize i;

    for (i = 0; AI_CLAUDE_PERMISSION_MODES[i] != NULL; i++)
    {
        if (g_strcmp0(mode, AI_CLAUDE_PERMISSION_MODES[i]) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Append a comma-separated value as one flag followed by each item as its
 * own argv word, which is the shape --allowedTools and --add-dir take.
 * Empty items are dropped; an all-empty list emits nothing at all rather
 * than a dangling flag.
 */
static void
emit_list_flag(GPtrArray *args, const gchar *flag, const gchar *csv)
{
    g_auto(GStrv) parts = NULL;
    gsize i;
    gboolean emitted_flag = FALSE;

    if (csv == NULL || csv[0] == '\0')
        return;

    parts = g_strsplit(csv, ",", -1);

    for (i = 0; parts[i] != NULL; i++)
    {
        g_strstrip(parts[i]);
        if (parts[i][0] == '\0')
            continue;

        if (!emitted_flag)
        {
            g_ptr_array_add(args, g_strdup(flag));
            emitted_flag = TRUE;
        }

        g_ptr_array_add(args, g_strdup(parts[i]));
    }
}

/*
 * Emit the tool-permission arguments shared by the one-shot and resume
 * argv builders.
 *
 * --dangerously-skip-permissions wins when both are set: the two say
 * different things about the same session and the CLI should not be left to
 * arbitrate. Saying so is the point -- a caller that set a narrow mode and
 * silently got a full bypass is exactly the failure worth surfacing.
 */
static void
emit_permission_args(AiClaudeCodeClient *self, GPtrArray *args)
{
    if (self->skip_permissions)
    {
        if (self->permission_mode != NULL && self->permission_mode[0] != '\0')
        {
            g_message("claude-code: skip-permissions and permission-mode '%s' "
                      "are both set; using --dangerously-skip-permissions",
                      self->permission_mode);
        }

        g_ptr_array_add(args, g_strdup("--dangerously-skip-permissions"));
    }
    else if (self->permission_mode != NULL && self->permission_mode[0] != '\0')
    {
        if (permission_mode_is_valid(self->permission_mode))
        {
            g_ptr_array_add(args, g_strdup("--permission-mode"));
            g_ptr_array_add(args, g_strdup(self->permission_mode));
        }
        else
        {
            g_message("claude-code: unknown permission mode '%s'; omitting "
                      "the flag. Valid modes: acceptEdits, auto, "
                      "bypassPermissions, manual, dontAsk, plan",
                      self->permission_mode);
        }
    }

    /* The injected parent grants only its published allowlist. Preserve
     * caller rules and let explicit deny rules keep their precedence. */
    if (ai_cli_client_mcp_config_has_host(self->mcp_config_path, FALSE))
    {
        g_autofree gchar *allowed = g_strconcat(
            self->allowed_tools != NULL ? self->allowed_tools : "",
            ",mcp__ai_host__*", NULL);
        emit_list_flag(args, "--allowedTools", allowed);
    }
    else
        emit_list_flag(args, "--allowedTools", self->allowed_tools);
    if (ai_cli_client_confined_internal(AI_CLI_CLIENT(self)))
    {
        /*
         * #AiCliClient:confine-tools: the built-in list is ours, not the
         * caller's -- a caller's `tools` naming Bash would hand it back
         * -- and the disallowed list is the caller's plus ours, since a
         * longer deny list only ever takes more away.
         */
        g_autofree gchar *disallowed = g_strconcat(
            self->disallowed_tools != NULL ? self->disallowed_tools : "",
            ",", AI_CLAUDE_CONFINE_DISALLOWED, NULL);

        if (self->tools != NULL && self->tools[0] != '\0')
            g_message("claude-code: confine-tools is set; ignoring the "
                      "tools property '%s'", self->tools);
        emit_list_flag(args, "--disallowedTools", disallowed);
        emit_list_flag(args, "--add-dir", self->additional_directories);
        g_ptr_array_add(args, g_strdup("--tools"));
        g_ptr_array_add(args, g_strdup(AI_CLAUDE_CONFINE_TOOLS));
        return;
    }
    emit_list_flag(args, "--disallowedTools", self->disallowed_tools);
    emit_list_flag(args, "--add-dir", self->additional_directories);
    emit_list_flag(args, "--tools", self->tools);
}

/*
 * The MCP servers of a session whose sources are the host's alone
 * (#AiCliClient:exclusive-mcp-config, #AiCliClient:confine-tools): the
 * exclusive file and the client's own mcp-config-path.  --strict-mcp-config
 * drops every other source.  The working directory's `.mcp.json` is one of
 * those and is never named here: a confined agent writes that file from
 * inside its computer, and claude would start what it names on this
 * machine.  Checked against claude 2.1.355: the session lists exactly the
 * servers in the files named here.
 */
static void
emit_isolated_mcp_args(AiClaudeCodeClient *self, GPtrArray *args)
{
    const gchar *exclusive =
        ai_cli_client_get_exclusive_mcp_config(AI_CLI_CLIENT(self));

    g_ptr_array_add(args, g_strdup("--strict-mcp-config"));
    if (exclusive != NULL)
    {
        g_ptr_array_add(args, g_strdup("--mcp-config"));
        g_ptr_array_add(args, g_strdup(exclusive));
    }
    if (self->mcp_config_path != NULL && self->mcp_config_path[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--mcp-config"));
        g_ptr_array_add(args, g_strdup(self->mcp_config_path));
    }
}

/*
 * Everything that decides which tools the session has, for the one-shot
 * turn and the re-prompt alike: tools off, confined, or the caller's own
 * permission flags and MCP config.  One function, because the re-prompt
 * used to emit the permission flags and the MCP config whatever the
 * mode, and a retried turn is still a turn of the same session.
 */
static void
emit_tool_access_args(AiClaudeCodeClient *self, GPtrArray *args)
{
    if (ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
    {
        /*
         * No tools at all (#AiCliClient:tools-disabled): `--tools ""`
         * removes every built-in tool (Bash, the file tools, WebFetch,
         * Task, ...), and --strict-mcp-config with no --mcp-config loads
         * no MCP server from any settings file or plugin.  The permission
         * flags and the session's own MCP config are left out entirely,
         * so nothing re-grants a tool.  emit_session_args() adds the rest:
         * --disable-slash-commands, and --settings carrying deny rules for
         * Read and the other file, shell and web tools -- without the Read
         * rule claude still reads a file named as `@path` in the prompt.
         * Checked against claude 2.1.345 with a loopback API stub.
         */
        g_ptr_array_add(args, g_strdup("--tools"));
        g_ptr_array_add(args, g_strdup(""));
        g_ptr_array_add(args, g_strdup("--strict-mcp-config"));
        return;
    }

    /* Tool access: skip-permissions, or a permission mode and allow-lists. */
    emit_permission_args(self, args);

    if (ai_cli_client_mcp_isolated_internal(AI_CLI_CLIENT(self)))
    {
        emit_isolated_mcp_args(self, args);
        return;
    }

    /* Extra MCP servers for this session. */
    if (self->mcp_config_path != NULL && self->mcp_config_path[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--mcp-config"));
        g_ptr_array_add(args, g_strdup(self->mcp_config_path));
    }
}

/*
 * Append a comma-separated value as the flag repeated once per item,
 * which is the shape --plugin-dir and --plugin-url take (they accumulate
 * rather than accepting a list).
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
 * Remove whatever was spilled for the previous turn.
 *
 * Called before each spill and again at finalize, so at most one pair of
 * files exists per client at any moment and none survives it.  A daemon
 * runs one client per agent for weeks; "cleaned up when the process
 * exits" would be one file per agent per turn in /tmp until it did.
 *
 * Through ai_cli_client_retire_path(): inside an asynchronous launch the
 * unlink is done by the launch's worker, not on the caller's thread
 * (VENTURE #291).  On a synchronous launch it is done here.  Finalize
 * does not call this: it hands each real path to
 * ai_cli_unlink_in_background() and does not wait (VENTURE #322).
 */
static void
clear_prompt_spills(AiClaudeCodeClient *self)
{
    ai_cli_client_retire_path(AI_CLI_CLIENT(self), self->system_prompt_path);
    g_clear_pointer(&self->system_prompt_path, g_free);

    ai_cli_client_retire_path(AI_CLI_CLIENT(self),
                              self->append_system_prompt_path);
    g_clear_pointer(&self->append_system_prompt_path, g_free);
}

/*
 * A spilled prompt file is written: keep its path in the slot
 * (system_prompt_path or append_system_prompt_path) so
 * clear_prompt_spills() can find it again.  Runs on the thread that
 * built argv.  The slot is normally empty here -- build_argv cleared it
 * -- but a second turn started on the same client before the first one's
 * files were written can have filled it since; that file is removed off
 * this thread rather than leaked.
 */
static void
on_prompt_spilled(AiCliClient *client, const gchar *word, const gchar *path,
                  gpointer user_data)
{
    gchar **slot = user_data;

    (void)client;
    (void)word;

    if (*slot != NULL && g_strcmp0(*slot, path) != 0)
        ai_cli_unlink_in_background(*slot);
    g_free(*slot);
    *slot = g_strdup(path);
}

/*
 * Emit a system prompt as `<flag>-file <path>` rather than as its own
 * argv word.
 *
 * The kernel caps a *single* argument at MAX_ARG_STRLEN -- 32 pages,
 * 131,072 bytes -- which is not ARG_MAX and which no headroom in the
 * total will buy back.  A system prompt is assembled by concatenating
 * an agent's identity files, so it grows with what the product itself
 * writes, and past that figure execve refuses with E2BIG: the agent
 * answers "Failed to execute child process (Argument list too long)"
 * and can never start again.  The user prompt was moved to stdin for
 * this exact reason and the comment saying so is at the bottom of
 * build_argv(); the rule had been applied to one of the two.
 *
 * Unconditionally, not above a size threshold.  A branch that only runs
 * past 128KB is exercised by nobody until the day it breaks, which is
 * how the inline form survived this long -- one path means an
 * unsupported flag or an unwritable temporary directory surfaces on the
 * first turn instead of at scale.
 *
 * The file is a private temporary (0600, O_EXCL): the text is the
 * agent's whole system prompt.  ai_cli_client_spill() writes it -- now
 * on a synchronous launch, on a worker before the spawn on an
 * asynchronous one, where the word emitted here is a placeholder the
 * base replaces with the path (VENTURE #291).  The path reaches @slot
 * through on_prompt_spilled().
 */
static gboolean
emit_prompt_file_flag(AiClaudeCodeClient *self, GPtrArray *args,
                      const gchar *flag, gchar **slot,
                      const gchar *template, const gchar *text,
                      GError **error)
{
    g_autoptr(GBytes) contents = NULL;
    gchar *word;

    if (text == NULL || text[0] == '\0')
        return TRUE;

    contents = g_bytes_new(text, strlen(text));
    word = ai_cli_client_spill(AI_CLI_CLIENT(self), template, contents,
                               on_prompt_spilled, slot, error);
    if (word == NULL)
        return FALSE;

    g_ptr_array_add(args, g_strdup(flag));
    g_ptr_array_add(args, word);

    return TRUE;
}

/*
 * Emit a flag with a value, when the value is set.
 */
static void
emit_value_flag(GPtrArray *args, const gchar *flag, const gchar *value)
{
    if (value == NULL || value[0] == '\0')
        return;

    g_ptr_array_add(args, g_strdup(flag));
    g_ptr_array_add(args, g_strdup(value));
}

/*
 * Emit the session-independent knobs: which agent and tools the session
 * gets, where its settings and plugins come from, what it may spend, and
 * the diagnostics.
 *
 * Shared with the re-prompt path, so a follow-up runs under the same
 * settings, budget and plugin set as the turn it is summarising.
 */
static gboolean
emit_session_args(AiClaudeCodeClient *self, GPtrArray *args, GError **error)
{
    emit_value_flag(args, "--agent", self->agent);
    emit_value_flag(args, "--agents", self->agents_json);

    if (!emit_prompt_file_flag(self, args, "--append-system-prompt-file",
                               &self->append_system_prompt_path,
                               "ai-glib-append-system-prompt-XXXXXX",
                               self->append_system_prompt, error))
        return FALSE;

    emit_value_flag(args, "--fallback-model", self->fallback_model);
    emit_value_flag(args, "--json-schema", self->json_schema);
    if (ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
    {
        /*
         * Tools off: the caller's settings (and sandbox switch) with the
         * tools-off deny rules merged in.  The Read rule is what stops an
         * `@path` in the prompt from being expanded into the file.
         */
        g_autofree gchar *sandboxed = NULL;
        g_autofree gchar *settings = NULL;

        sandboxed = ai_claude_sandbox_settings(self->settings, self->sandbox, error);
        if (sandboxed == NULL && error != NULL && *error != NULL) return FALSE;
        settings = ai_claude_no_tools_settings(sandboxed, error);
        if (settings == NULL) return FALSE;
        emit_value_flag(args, "--settings", settings);
    }
    else if (ai_cli_client_confined_internal(AI_CLI_CLIENT(self)))
    {
        /*
         * Confined: the caller's settings (hooks included -- a host's
         * PreToolUse policy hook stays a second layer) with the confine
         * deny rules merged in.  The rules are what still holds if a
         * later claude grows a built-in `--tools` does not know to drop.
         */
        g_autofree gchar *sandboxed = NULL;
        g_autofree gchar *settings = NULL;

        sandboxed = ai_claude_sandbox_settings(self->settings, self->sandbox, error);
        if (sandboxed == NULL && error != NULL && *error != NULL) return FALSE;
        settings = ai_claude_deny_settings(sandboxed, AI_CLAUDE_CONFINE_DENY, error);
        if (settings == NULL) return FALSE;
        emit_value_flag(args, "--settings", settings);
    }
    else if (self->sandbox != NULL)
    {
        g_autofree gchar *settings = ai_claude_sandbox_settings(self->settings, self->sandbox, error);
        if (settings == NULL) return FALSE;
        emit_value_flag(args, "--settings", settings);
    }
    else
        emit_value_flag(args, "--settings", self->settings);
    if (ai_cli_client_confined_internal(AI_CLI_CLIENT(self)))
    {
        /*
         * The project's and the local settings are files in the working
         * directory, which a confined agent writes: their hooks, and the
         * skills, commands and agents beside them, are commands claude
         * runs on this machine.  Emitted even when nothing is left, since
         * leaving the flag out means every source.  --settings, the host's
         * own, is not one of these sources and still applies.
         */
        g_ptr_array_add(args, g_strdup("--setting-sources"));
        g_ptr_array_add(args, g_strdup(
            ai_claude_confined_setting_sources(self->setting_sources)));
    }
    else
        emit_value_flag(args, "--setting-sources", self->setting_sources);
    emit_value_flag(args, "--autocompact", self->autocompact);

    emit_list_flag(args, "--betas", self->betas);
    emit_repeated_flag(args, "--plugin-dir", self->plugin_dirs);
    emit_repeated_flag(args, "--plugin-url", self->plugin_urls);

    if (self->max_budget_usd > 0.0)
    {
        /*
         * Locale-independent: %f would emit a comma for the decimal
         * separator under a locale that uses one, and claude parses this
         * as a number.
         */
        gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

        g_ascii_dtostr(buf, sizeof buf, self->max_budget_usd);
        g_ptr_array_add(args, g_strdup("--max-budget-usd"));
        g_ptr_array_add(args, g_strdup(buf));
    }

    /* Tools off, confined and an exclusive MCP config emit it themselves
     * (emit_tool_access_args). */
    if (self->strict_mcp_config &&
        !ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)) &&
        !ai_cli_client_mcp_isolated_internal(AI_CLI_CLIENT(self)))
        g_ptr_array_add(args, g_strdup("--strict-mcp-config"));

    /* Tools off also turns off every slash command and skill. */
    if (self->disable_slash_commands ||
        ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
        g_ptr_array_add(args, g_strdup("--disable-slash-commands"));

    if (self->exclude_dynamic_system_prompt_sections)
        g_ptr_array_add(args,
            g_strdup("--exclude-dynamic-system-prompt-sections"));

    if (self->bare)
        g_ptr_array_add(args, g_strdup("--bare"));

    if (self->safe_mode)
        g_ptr_array_add(args, g_strdup("--safe-mode"));

    /*
     * --debug takes an optional filter. A filter on its own is enough to
     * mean "debug with this filter"; the boolean covers the plain case.
     */
    if (self->debug_filter != NULL && self->debug_filter[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--debug"));
        g_ptr_array_add(args, g_strdup(self->debug_filter));
    }
    else if (self->debug)
    {
        g_ptr_array_add(args, g_strdup("--debug"));
    }

    emit_value_flag(args, "--debug-file", self->debug_file);

    return TRUE;
}

/*
 * Get the executable path for the claude CLI.
 *
 * For a normal model this is the CLAUDE_CODE_PATH env override, else
 * "claude". For an "ollama/<model>" transport model it is the launcher
 * binary instead (OLLAMA_PATH env, else "ollama") -- the base CLI pipeline
 * resolves this and overwrites argv[0], so it must agree with the program
 * token build_argv emits. Both decisions live in ai_claude_launch_*.
 */
static gchar *
ai_claude_code_client_get_executable_path(AiCliClient *client)
{
    return ai_claude_launch_executable_name(ai_cli_client_get_model(client));
}

/*
 * The words build_argv() uses to say which conversation to open.  A kept
 * process has it open already; see ai_cli_client_keep_process().
 */
static guint
cc_conversation_words(const gchar *word)
{
    if (g_str_has_prefix(word, "--resume=") ||
        g_str_has_prefix(word, "--resume-session-at=") ||
        g_str_equal(word, "--continue") ||
        g_str_equal(word, "--fork-session"))
        return 1;

    return g_str_equal(word, "--system-prompt-file") ? 2 : 0;
}

/*
 * Build command line arguments for the claude CLI.
 *
 * Non-streaming: claude --print --output-format stream-json --verbose --model <model> --system-prompt "..." "prompt"
 * Streaming: claude --print --output-format stream-json --verbose --model <model> "prompt"
 */
gchar **
ai_claude_code_client_build_argv(
    AiCliClient *client,
    GList       *messages,
    const gchar *system_prompt,
    gint         max_tokens,
    gboolean     streaming
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(client);
    GPtrArray *args;
    const gchar *model;
    const gchar *session_id;
    gboolean persist;
    gboolean open_input;
    gboolean asks;
    g_autofree gchar *program = NULL;
    g_autoptr(GError) spill_error = NULL;

    (void)max_tokens;  /* Claude Code CLI doesn't have a max tokens flag */

    model = ai_cli_client_get_model(client);

    /*
     * The previous turn's spills go before this one's are written, so a
     * client that has run a thousand turns is holding two files rather
     * than two thousand.
     */
    clear_prompt_spills(self);

    args = g_ptr_array_new();

    /*
     * Program token + (in Ollama mode) the `ollama launch claude --model
     * <m> --` wrapper. The program token is a placeholder the base CLI
     * pipeline overwrites with the resolved executable path; everything
     * appended below is the claude arg tail (rides after the `--` in
     * Ollama mode).
     */
    program = ai_claude_launch_executable_name(model);
    ai_claude_launch_emit_tokens(args, model, program);

    /* Print mode (required for non-interactive use) */
    g_ptr_array_add(args, g_strdup("--print"));

    emit_tool_access_args(self, args);

    /*
     * stream-json input for images, and for a streamed turn when the
     * client is "steerable".
     *
     * Streamed, it is what makes the turn steerable: stdin stays open
     * after the prompt, a second user event written mid-turn reaches the
     * model before its next call, and --replay-user-messages echoes each
     * event back (carrying the "uuid" we gave it) at the moment claude
     * takes it -- the acknowledgement a steer waits for, and how a turn
     * in a kept process ("keep-process") knows its own output from what
     * the last turn left.  Checked against
     * claude 2.1.325 with a control run; see docs/steering.org.  Both
     * flags are --print-only and need stream-json output, which a
     * streamed turn always has.
     */
    asks = streaming && ai_cli_client_asks_internal(client, self->skip_permissions);
    if (streaming)
        ai_cli_steer_set_protocol_input(client, asks);
    open_input = streaming && (self->steerable || self->keep_process || asks);
    self->stdin_json = open_input ||
        ai_cli_messages_have_images(ai_cli_client_messages_for_images(client, messages));
    if (self->stdin_json)
    {
        g_ptr_array_add(args, g_strdup("--input-format"));
        g_ptr_array_add(args, g_strdup("stream-json"));
    }
    if (open_input)
        g_ptr_array_add(args, g_strdup("--replay-user-messages"));

    /*
     * Somebody listens for AiInteractive::interaction: claude asks over
     * the open stdin instead of refusing what it would have asked about.
     * "stdio" is the value the Agent SDK passes; see ai-claude-interact.c.
     */
    if (asks)
    {
        g_ptr_array_add(args, g_strdup("--permission-prompt-tool"));
        g_ptr_array_add(args, g_strdup("stdio"));
    }

    /*
     * Not with a spending limit: claude counts --max-budget-usd over the
     * process, and a limit on one turn would become one on them all.
     */
    if (streaming)
        ai_cli_client_keep_process(client,
            self->keep_process && self->max_budget_usd <= 0.0 &&
            ai_cli_client_get_session_persistence(client)
                ? cc_conversation_words : NULL,
            self->keep_process_idle_ms);

    /*
     * Output format: stream-json, streamed or not.
     *
     * `--output-format json` writes only the result envelope, whose
     * "result" is the turn's *last* assistant message -- a turn that
     * answered, called a tool and then said one more line lost the
     * answer (ai-glib #23).  stream-json writes every message of the
     * turn, so the non-streaming reader can assemble the same blocks
     * the stream parser does; claude requires --verbose with it in
     * --print mode.
     */
    g_ptr_array_add(args, g_strdup("--output-format"));
    g_ptr_array_add(args, g_strdup("stream-json"));
    g_ptr_array_add(args, g_strdup("--verbose"));

    if (streaming || ai_cli_messages_have_images(ai_cli_client_messages_for_images(client, messages)))
    {
        /*
         * These three only mean anything with stream-json, and claude
         * rejects them elsewhere, so they are gated on the format rather
         * than left to the caller to remember.  A plain non-streaming
         * turn leaves them off, as it always did.
         */
        if (self->include_partial_messages)
            g_ptr_array_add(args, g_strdup("--include-partial-messages"));

        if (self->include_hook_events)
            g_ptr_array_add(args, g_strdup("--include-hook-events"));

        if (self->forward_subagent_text)
            g_ptr_array_add(args, g_strdup("--forward-subagent-text"));
    }

    /* Agent, settings, plugins, budget and diagnostics. */
    if (!emit_session_args(self, args, &spill_error))
    {
        g_warning("claude-code: %s", spill_error->message);
        g_ptr_array_add(args, NULL);
        g_strfreev((gchar **)g_ptr_array_free(args, FALSE));
        return NULL;
    }

    /*
     * Model. Omitted in Ollama mode -- there the model is carried solely
     * by `ollama launch --model <suffix>` (emitted above), and re-passing
     * it to claude would be wrong.
     */
    if (ai_claude_launch_should_emit_claude_model(model))
    {
        const gchar *claude_model =
            (model != NULL) ? model : AI_CLAUDE_CODE_DEFAULT_MODEL;
        g_ptr_array_add(args, g_strdup("--model"));
        g_ptr_array_add(args, g_strdup(claude_model));
    }

    /* Session management - resolve session_id before system prompt */
    persist = ai_cli_client_get_session_persistence(client);
    session_id = ai_cli_client_get_session_id(client);
    if (persist && session_id != NULL && session_id[0] != '\0')
    {
        /*
         * Resume an existing session. Do NOT pass --system-prompt
         * because the session already has it from the initial call.
         * Re-sending it wastes tokens and re-injects the full prompt.
         */
        g_ptr_array_add(args, g_strconcat("--resume=", session_id, NULL));

        /*
         * Branch the resumed conversation instead of extending it. Only
         * valid alongside --resume or --continue, which is why it lives
         * here.  #AiCliClient:fork-session is one-shot: the base clears
         * it once this turn succeeds.
         */
        if (ai_cli_client_get_fork_session(client))
        {
            g_ptr_array_add(args, g_strdup("--fork-session"));

            /* Only with a fork: without one it would cut the session itself. */
            if (self->resume_session_at != NULL)
                g_ptr_array_add(args, g_strconcat("--resume-session-at=",
                                                  self->resume_session_at, NULL));
        }
    }
    else if (persist && self->continue_session)
    {
        /*
         * No id to resume, but the caller asked to pick up where this
         * directory left off. As with --resume the conversation already
         * carries its system prompt, so it is not re-sent -- and claude
         * accepts --fork-session here too.
         */
        g_ptr_array_add(args, g_strdup("--continue"));

        if (ai_cli_client_get_fork_session(client))
            g_ptr_array_add(args, g_strdup("--fork-session"));
    }
    else
    {
        /*
         * New session — pass the system prompt to prime it.
         * Only sent on the first call; subsequent calls use --resume.
         */
        if (!emit_prompt_file_flag(self, args, "--system-prompt-file",
                                   &self->system_prompt_path,
                                   "ai-glib-system-prompt-XXXXXX",
                                   system_prompt, &spill_error))
        {
            g_warning("claude-code: %s", spill_error->message);
            g_ptr_array_add(args, NULL);
            g_strfreev((gchar **)g_ptr_array_free(args, FALSE));
            return NULL;
        }
    }
    if (!persist)
    {
        g_ptr_array_add(args, g_strdup("--no-session-persistence"));
    }

    /* Effort level */
    {
        const gchar *effort = ai_cli_client_get_effort_level(client);
        if (effort != NULL && effort[0] != '\0')
        {
            g_ptr_array_add(args, g_strdup("--effort"));
            g_ptr_array_add(args, g_strdup(effort));
        }
    }

    /*
     * Prompt is piped via stdin (build_stdin) to avoid ARG_MAX limits
     * on large prompts. Do not append it to argv.
     */

    /* NULL terminate */
    g_ptr_array_add(args, NULL);

    return (gchar **)g_ptr_array_free(args, FALSE);
}

/*
 * Build the prompt string to pipe via stdin to the claude CLI.
 * This avoids the ARG_MAX limit for large prompts. The claude CLI
 * reads from stdin when no positional prompt argument is given.
 */
static gchar *
ai_claude_code_client_build_stdin(
    AiCliClient *client,
    GList       *messages
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(client);
    GString *prompt;
    GList *l;

    prompt = g_string_new("");
    messages = ai_cli_client_messages_for_prompt(client, messages);
    for (l = messages; l != NULL; l = l->next)
    {
        AiMessage *msg = l->data;
        g_autofree gchar *projected = ai_cli_client_project_multimodal_message(msg);

        if (projected != NULL && projected[0] != '\0')
        {
            if (prompt->len > 0)
            {
                g_string_append(prompt, "\n\n");
            }

            g_string_append(prompt, projected);
        }
    }

    /* Instruct the AI to always produce a plain text response */
    /* The turn suffix: the default instruction unless the host
     * set AiCliClient:turn-suffix (see ai-cli-client.h). */
    ai_cli_client_append_turn_suffix(client, prompt);

    if (self->stdin_json)
    {
        g_autofree gchar *flat = g_string_free(prompt, FALSE);
        g_autofree gchar *uuid = g_uuid_string_random();

        return ai_cli_user_event(ai_cli_client_messages_for_images(client, messages),
                                 flat, uuid);
    }
    return g_string_free(prompt, FALSE);
}

/*
 * cc_compact_pre_tokens:
 * @obj: a {"type":"system","subtype":"compact_boundary"} line
 *
 * What the CLI says the context held before it compacted:
 * compact_metadata.pre_tokens, as stream-json spells it, or
 * compactMetadata.preTokens, as the session's own JSONL does.
 *
 * Returns: that count, or 0 when the line does not carry a usable one --
 *   still a compaction, with the size unknown
 */
static gint
cc_compact_pre_tokens(JsonObject *obj)
{
    JsonObject *meta = ai_json_get_object(obj, "compact_metadata");
    gint64 pre = ai_json_get_int(meta, "pre_tokens", 0);

    if (pre <= 0)
    {
        meta = ai_json_get_object(obj, "compactMetadata");
        pre = ai_json_get_int(meta, "preTokens", 0);
    }
    return (gint)CLAMP(pre, 0, G_MAXINT);
}

/*
 * check_and_emit_compaction:
 * @self: an #AiClaudeCodeClient
 * @pre_tokens: compact_metadata.pre_tokens of a compact_boundary line
 *   seen in this result's run, 0 when that line gave no size, or -1 when
 *   the run had no compact_boundary line
 * @input_tokens: the input token count from the current response
 *
 * Emits "context-compacted" when, and only when, the CLI said it
 * compacted: a compact_boundary line, which Claude Code writes on the
 * stream-json output both paths read.
 *
 * It used to infer compaction from input_tokens dropping between two
 * results (VENTURE #827).  That count is the turn's uncached input
 * summed over every model call the turn made, so it falls whenever a
 * turn makes fewer calls than the one before, or reads more from the
 * cache -- most turns -- and libreclaw ran its compaction hook on
 * ordinary ones.
 *
 * The previous count is @pre_tokens, or the last result's input_tokens
 * when the line gave none (-1 when there was no earlier result).
 */
static void
check_and_emit_compaction(
    AiClaudeCodeClient *self,
    gint                pre_tokens,
    gint                input_tokens
){
    if (pre_tokens >= 0)
    {
        g_signal_emit(self, cc_signals[SIGNAL_CONTEXT_COMPACTED], 0,
                      pre_tokens > 0 ? pre_tokens : self->last_input_tokens,
                      input_tokens);
    }
    self->last_input_tokens = input_tokens;
}

/*
 * With --json-schema the CLI puts the constrained JSON in
 * "structured_output" and leaves "result" empty. That JSON is the
 * text the caller asked for. A schema may root an object, an array,
 * or a scalar, so this takes whatever node is present rather than
 * requiring an object.
 *
 * Returns TRUE when a text block was added.
 */
static gboolean
cc_add_structured_output(
    AiResponse *response,
    JsonObject *obj
){
    JsonNode *node;
    g_autofree gchar *structured = NULL;
    g_autoptr(AiTextContent) content = NULL;

    node = ai_json_get_node(obj, "structured_output");
    if (node == NULL)
        return FALSE;

    structured = json_to_string(node, FALSE);
    if (structured == NULL || structured[0] == '\0')
        return FALSE;

    content = ai_text_content_new(structured);
    ai_response_add_content_block(response,
        (AiContentBlock *)g_steal_pointer(&content));
    return TRUE;
}

/*
 * The token counts of one result line, or NULL when it has none.  They
 * are that turn's alone, unlike total_cost_usd, which is the session's
 * running total.
 */
static AiUsage *
cc_result_usage(JsonObject *obj)
{
    JsonObject *usage_obj = ai_json_get_object(obj, "usage");
    AiUsage *usage;

    if (usage_obj == NULL)
        return NULL;

    usage = ai_usage_new(
        (gint)ai_json_get_int(usage_obj, "input_tokens", 0),
        (gint)ai_json_get_int(usage_obj, "output_tokens", 0));
    ai_usage_set_cache_tokens(usage,
        (gint)ai_json_get_int(usage_obj, "cache_read_input_tokens", -1),
        (gint)ai_json_get_int(usage_obj, "cache_creation_input_tokens", -1));

    return usage;
}

/*
 * What a non-streaming turn's output says, read once -- off the main
 * loop on the async path -- and turned into a response afterwards on the
 * caller's thread.  Defined with the turn state below.
 */
typedef struct _CcTranscript CcTranscript;

static CcTranscript *cc_transcript_read(const gchar *output,
                                        gboolean drop_refused_drafts,
                                        GError **error);
static void cc_set_session_limit_error(GError **error, gint64 reset);
static void cc_transcript_free(CcTranscript *transcript);
static AiResponse *cc_response_from_transcript(AiClaudeCodeClient *self,
                                               CcTranscript       *transcript,
                                               GError            **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CcTranscript, cc_transcript_free)

/*
 * Parse the output of a non-streaming claude run.
 *
 * Since ai-glib #23 that is stream-json (see build_argv): the turn's
 * system, assistant and user lines, then a result envelope:
 * {
 *     "type": "result",
 *     "result": "the turn's last message",
 *     "structured_output": { ... },
 *     "session_id": "uuid",
 *     "usage": {"input_tokens": N, "output_tokens": N},
 *     "total_cost_usd": 0.001
 * }
 *
 * A lone envelope (`--output-format json`, which the summary re-prompt
 * still uses) is read too, and so is a JSON array of the same lines.
 * The response's text is every stretch of text the turn wrote, a block
 * each and in order; "result" only when it wrote none.
 * structured_output is present when the caller set --json-schema; it
 * wins over both.
 */
static AiResponse *
ai_claude_code_client_parse_json_output(
    AiCliClient *client,
    const gchar *json,
    GError     **error
){
    g_autoptr(CcTranscript) transcript = NULL;

    transcript = cc_transcript_read(
        json, AI_CLAUDE_CODE_CLIENT(client)->drop_refused_drafts, error);
    if (transcript == NULL)
        return NULL;

    return cc_response_from_transcript(AI_CLAUDE_CODE_CLIENT(client),
                                       transcript, error);
}

/*
 * Emit one Anthropic content block as events.
 *
 * The three kinds are kept apart deliberately. Text is the answer; thinking
 * is not, and used to be dropped here on exactly that reasoning -- it is now
 * reported under its own kind so a frontend can show what a caller
 * assembling the answer must still exclude. tool_use was dropped too, under
 * a comment saying the caller handled it, and no caller did.
 */
static void
cc_emit_content_block(
    JsonObject *block,
    GPtrArray  *out_events
){
    const gchar *block_type;

    if (block == NULL)
        return;

    block_type = ai_json_get_string(block, "type", NULL);

    if (g_strcmp0(block_type, "text") == 0)
    {
        const gchar *text = ai_json_get_string(block, "text", NULL);

        if (text != NULL && text[0] != '\0')
            g_ptr_array_add(out_events, ai_event_new_text_delta(text));
    }
    else if (g_strcmp0(block_type, "thinking") == 0)
    {
        const gchar *text = ai_json_get_string(block, "thinking", NULL);

        if (text != NULL && text[0] != '\0')
            g_ptr_array_add(out_events, ai_event_new_thinking_delta(text));
    }
    else if (g_strcmp0(block_type, "tool_use") == 0)
    {
        const gchar *id = ai_json_get_string(block, "id", NULL);
        const gchar *name = ai_json_get_string(block, "name", NULL);
        JsonNode *input;
        g_autoptr(AiToolUse) tool_use = NULL;

        if (name == NULL || name[0] == '\0')
            return;

        input = ai_json_get_node(block, "input");

        tool_use = ai_tool_use_new(id != NULL ? id : "", name,
                                   input);

        g_ptr_array_add(out_events, ai_event_new_tool_started(tool_use));
    }
    else if (g_strcmp0(block_type, "tool_result") == 0)
    {
        /*
         * The CLI reports results on a "user" line, because that is how the
         * transcript models a tool answering the model. Its content is
         * either a plain string or an array of blocks.
         */
        const gchar *id = ai_json_get_string(block, "tool_use_id", NULL);
        gboolean is_error = ai_json_get_boolean(block, "is_error", FALSE);
        g_autoptr(GString) text = g_string_new(NULL);
        g_autoptr(AiToolResult) result = NULL;
        JsonNode *content;

        content = ai_json_get_node(block, "content");

        if (content != NULL && JSON_NODE_HOLDS_VALUE(content) &&
            json_node_get_value_type(content) == G_TYPE_STRING)
        {
            g_string_append(text, json_node_get_string(content));
        }
        else if (content != NULL && JSON_NODE_HOLDS_ARRAY(content))
        {
            JsonArray *parts = json_node_get_array(content);
            guint n = json_array_get_length(parts);
            guint i;

            for (i = 0; i < n; i++)
            {
                const gchar *part_text =
                    ai_json_get_string(ai_json_array_get_object(parts, i),
                                       "text", NULL);

                if (part_text != NULL)
                    g_string_append(text, part_text);
            }
        }

        result = ai_tool_result_new(id != NULL ? id : "", text->str, is_error);
        g_ptr_array_add(out_events, ai_event_new_tool_finished(NULL, result));
    }
}

/*
 * Walk the content array of an Anthropic message, emitting each block.
 */
static void
cc_emit_message_content(
    JsonObject *message,
    GPtrArray  *out_events
){
    JsonArray *blocks;
    guint n;
    guint i;

    blocks = ai_json_get_array(message, "content");

    if (blocks == NULL)
        return;

    n = json_array_get_length(blocks);

    for (i = 0; i < n; i++)
        cc_emit_content_block(ai_json_array_get_object(blocks, i), out_events);
}

/*
 * The tool results of a user line, as events.
 *
 * Only those.  Any text on such a line was written by the CLI or a hook
 * -- "Stop hook feedback:", a sub-agent's prompt -- and went out as a
 * text delta, so whoever was watching the turn read a hook's refusal as
 * the model's own words (VENTURE #930).
 */
static void
cc_emit_tool_results(
    JsonObject *message,
    GPtrArray  *out_events
){
    JsonArray *blocks;
    guint n;
    guint i;

    blocks = ai_json_get_array(message, "content");

    if (blocks == NULL)
        return;

    n = json_array_get_length(blocks);

    for (i = 0; i < n; i++)
    {
        JsonObject *block = ai_json_array_get_object(blocks, i);

        if (g_strcmp0(ai_json_get_string(block, "type", NULL),
                      "tool_result") == 0)
            cc_emit_content_block(block, out_events);
    }
}

/*
 * The first text block of a message, borrowed.
 *
 * A limit message carries exactly one, but the shape is a content array
 * like any other, so this walks rather than assuming index zero.
 */
static const gchar *
cc_first_text(JsonObject *message)
{
    JsonArray *blocks;
    guint n;
    guint i;

    blocks = ai_json_get_array(message, "content");

    if (blocks == NULL)
        return NULL;

    n = json_array_get_length(blocks);

    for (i = 0; i < n; i++)
    {
        JsonObject *block = ai_json_array_get_object(blocks, i);

        if (g_strcmp0(ai_json_get_string(block, "type", NULL), "text") == 0)
            return ai_json_get_string(block, "text", NULL);
    }

    return NULL;
}

/*
 * The kinds of failure the CLI names in an assistant line's "error" that
 * can be the account's session limit.  Claude Code marks every message
 * it writes in place of an API answer -- a limit, a login that is gone,
 * a refused request -- with the same synthetic model and zero tokens,
 * and says which it was in the line's "error" ("authentication_failed",
 * "invalid_request", "server_error", ...).  A limit is "rate_limit";
 * "billing_error" and "unknown" are kept as a limit so that nothing that
 * was one before is missed.
 */
static const gchar * const CC_LIMIT_LINE_ERRORS[] = {
    "rate_limit", "billing_error", "unknown", NULL
};

/*
 * Whether @line_obj, an assistant line, names a failure that is not a
 * limit.  A line with no "error" (a transcript written to disk has none)
 * rules nothing out: the synthetic shape alone decides, as it always
 * did.  A non-string "error" rules nothing out either.
 */
static gboolean
cc_line_error_is_not_a_limit(JsonObject *line_obj)
{
    JsonNode *node;
    const gchar *kind;
    guint i;

    if (line_obj == NULL || !json_object_has_member(line_obj, "error"))
        return FALSE;

    node = json_object_get_member(line_obj, "error");
    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return FALSE;

    kind = json_node_get_string(node);
    for (i = 0; CC_LIMIT_LINE_ERRORS[i] != NULL; i++)
        if (g_strcmp0(kind, CC_LIMIT_LINE_ERRORS[i]) == 0)
            return FALSE;

    return TRUE;
}

/*
 * Notices the account's session limit in an assistant message.
 *
 * The CLI answers a limit without reaching the API: it writes one
 * message naming AI_SESSION_LIMIT_SYNTHETIC_MODEL, reports every token
 * counter as zero, and exits non-zero.  The exit status alone says only
 * that something went wrong, which is why this was retried immediately
 * and indefinitely against a wall that would not move for hours.
 *
 * The reset time is in the text, so it is parsed here while the text is
 * in hand.  ai-glib owns both halves so that the agent and the
 * supervisor above it read the same answer rather than each writing
 * their own matcher against a sentence somebody may reword.
 *
 * @line_obj is the whole line, for its "error": the CLI writes a login
 * that is gone in the same synthetic shape, and that is a refusal of a
 * different kind (cc_line_error_is_not_a_limit()).  Read as a limit it
 * was reported as "the session usage limit is reached" with the CLI's
 * own words dropped, once the non-streaming path read stream-json.
 */
static gboolean
cc_message_is_session_limit(
    JsonObject *line_obj,
    JsonObject *msg_obj,
    gint64      now,
    gint64     *reset_out
){
    JsonObject *usage_obj;
    const gchar *model;
    gint64 input_tokens = 0;
    gint64 output_tokens = 0;
    gint64 cache_creation = 0;
    gint64 cache_read = 0;

    if (msg_obj == NULL)
        return FALSE;

    model = ai_json_get_string(msg_obj, "model", NULL);
    usage_obj = ai_json_get_object(msg_obj, "usage");

    if (usage_obj != NULL)
    {
        input_tokens = ai_json_get_int(usage_obj, "input_tokens", 0);
        output_tokens = ai_json_get_int(usage_obj, "output_tokens", 0);
        cache_creation = ai_json_get_int(usage_obj, "cache_creation_input_tokens", 0);
        cache_read = ai_json_get_int(usage_obj, "cache_read_input_tokens", 0);
    }

    if (!ai_session_limit_looks_synthetic(model, input_tokens, output_tokens,
                                          cache_creation, cache_read))
        return FALSE;

    if (cc_line_error_is_not_a_limit(line_obj))
        return FALSE;

    /*
     * A limit with no stated reset is still a limit.  The reset stays 0
     * and every layer above treats that as "unknown", which is a
     * different thing from "no limit" and must not be confused with it.
     */
    if (reset_out != NULL)
    {
        const gchar *text = cc_first_text(msg_obj);
        gint64 reset = 0;

        if (text != NULL &&
            ai_session_limit_parse_reset(text, now, &reset))
            *reset_out = reset;
        else
            *reset_out = 0;
    }

    return TRUE;
}

gboolean
ai_claude_code_line_is_session_limit(
    const gchar *line,
    gint64       now,
    gint64      *reset_out
){
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *obj;
    JsonObject *msg_obj;

    if (line == NULL || line[0] == '\0')
        return FALSE;

    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, line, -1, NULL))
        return FALSE;

    obj = ai_json_root_object(parser);

    if (obj == NULL)
        return FALSE;

    if (g_strcmp0(ai_json_get_string(obj, "type", NULL), "assistant") != 0)
        return FALSE;

    msg_obj = ai_json_get_object(obj, "message");

    return cc_message_is_session_limit(obj, msg_obj, now, reset_out);
}

gboolean
ai_claude_code_client_get_session_limit(
    AiCliClient *self,
    gint64      *reset_out
){
    AiClaudeCodeClient *client;

    g_return_val_if_fail(AI_IS_CLAUDE_CODE_CLIENT(self), FALSE);

    client = AI_CLAUDE_CODE_CLIENT(self);
    if (reset_out != NULL)
        *reset_out = client->session_limit_reset;
    return client->session_limited;
}

static void
cc_note_session_limit(
    AiClaudeCodeClient *self,
    JsonObject         *line_obj,
    JsonObject         *msg_obj,
    gint64              rejected_reset
){
    g_autoptr(GError) error = NULL;
    gint64 reset = 0;

    if (self == NULL || msg_obj == NULL)
        return;

    if (!cc_message_is_session_limit(
            line_obj, msg_obj, g_get_real_time() / G_USEC_PER_SEC, &reset))
        return;

    if (rejected_reset > 0)
        reset = rejected_reset;
    self->session_limited = TRUE;
    self->session_limit_reset = reset;

    /*
     * The base class completes a streamed run and cannot see the flag,
     * so it is told: the run ends with the same error the non-streaming
     * path returns (VENTURE #297).
     */
    cc_set_session_limit_error(&error, reset);
    ai_cli_stream_set_failure(error);
}

/*
 * What one streamed run has seen of its own turn boundaries.
 *
 * Claude Code can run more than one turn in a process.  It ends a turn
 * with a `result` line; if a sub-agent or background shell it started
 * is still going, it does not exit but waits for it, and when it
 * finishes runs a second turn *by itself* -- no prompt arrives, the
 * `<task-notification>` is enqueued inside the CLI -- and writes a
 * second `result`.  A steer written too late for the first turn is run
 * the same way.  The reader reads to EOF, so all of it arrives here; the
 * parser has to know which turn a line belongs to.
 *
 * Kept on the response, which is the one object that is per run: the
 * vfunc is handed the line and the response and nothing else, and the
 * client outlives every run it makes.
 *
 * @results:      `result` lines seen so far
 * @after_result: the last line was a turn boundary, and no line of a
 *                later turn has arrived yet
 * @open_tasks:   task_id -> description, background work started and
 *                not yet reported back
 * @task_tools:   task_id -> the tool_use_id that started it
 * @tool_outputs: tool_use_id -> the file a background command writes to,
 *                as its tool_result names it
 * @finished:     what reported back since the last boundary, for the
 *                reason a later turn gives
 * @steered:      a steer was echoed since the last boundary
 * @stretch:      the text the turn has written since its last boundary
 *                (a tool call, a tool result, a result), not yet a block
 * @turn_texts:   the stretches of this turn already closed, in order
 * @partial_text: text sent on from partial messages whose whole message
 *                has not come yet; see cc_fit_text_events()
 * @partial_thinking: the same, for thinking
 *
 * @stretch and @turn_texts are how a turn's text is assembled (ai-glib #23): one
 * block per stretch of text, closed at each tool call (and the user line
 * of tool results that answers it), so nothing the turn said is lost to
 * "result", which holds only the last message.
 *
 * Any other user line -- the "Stop hook feedback:" a blocking Stop hook
 * sends when drafts are kept, or anything else the CLI injects that is
 * not a tool result -- is not a boundary: what the model says after it
 * joins the last block, a blank line apart, so "Yellow." then "ok" is
 * one block "Yellow.\n\nok" and a consumer that settles on a reply's
 * last part settles on the answer (clawtilla VENTURE #231).  With
 * #AiClaudeCodeClient:drop-refused-drafts that feedback throws away
 * @stretch and @turn_texts instead: see cc_turn_note_user().  A later turn of the run is appended
 * to the last block the same way (VENTURE #58).
 *
 * The non-streaming reader (cc_transcript_read()) keeps a state of its
 * own and runs the same functions over the same lines, so the two paths
 * cannot disagree.
 */
typedef struct
{
    guint       results;
    gboolean    login_ended;  /* see cc_note_login() */
    gboolean    after_result;
    GHashTable *open_tasks;
    GHashTable *task_tools;
    GHashTable *tool_outputs;
    GString    *finished;
    gboolean    steered;
    GString    *stretch;
    GPtrArray  *turn_texts;
    GString    *partial_text;
    GString    *partial_thinking;
    gchar      *model;          /* that answered; see cc_note_model() */
    gint        compact_pre_tokens; /* see check_and_emit_compaction(); -1 none */
    gint64      rejected_reset;     /* see cc_note_rate_limit_event(); 0 none */
    gint64      context_tokens;     /* see cc_note_context(); -1 none */
    gchar      *message_id;         /* the last message's "uuid" */
} CcRunState;

/*
 * What the context holds after the message on @line.  The Messages API
 * counts a request's input in three parts -- input_tokens, what came from
 * the cache and what was written to it -- and their sum with the output is
 * the conversation so far.  https://platform.claude.com/docs/en/build-with-claude/prompt-caching
 * A result line has the sum over every request of the turn instead, so the
 * last message is the one to ask.  A message claude wrote itself has zeros.
 */
static void
cc_note_context(CcRunState *state, JsonObject *line, JsonObject *msg_obj)
{
    JsonObject *usage = ai_json_get_object(msg_obj, "usage");
    const gchar *id = ai_json_get_string(line, "uuid", NULL);
    gint64 tokens;

    if (id != NULL && id[0] != '\0')
    {
        g_free(state->message_id);
        state->message_id = g_strdup(id);
    }
    if (usage == NULL)
        return;
    tokens = MAX(ai_json_get_int(usage, "input_tokens", 0), 0)
        + MAX(ai_json_get_int(usage, "cache_read_input_tokens", 0), 0)
        + MAX(ai_json_get_int(usage, "cache_creation_input_tokens", 0), 0);
    if (tokens > 0)
        state->context_tokens = tokens
            + MAX(ai_json_get_int(usage, "output_tokens", 0), 0);
}

/*
 * Claude Code writes a login that is gone where the answer would have
 * been, with "error":"authentication_failed" on the line.  That member
 * decides, not the sentence beside it, which is for a person and may be
 * reworded.  A later message without it means the turn got through after
 * all; a sub-agent's line says nothing about the turn.
 *
 * Returns: whether the login is gone, as far as the turn has said
 */
static gboolean
cc_note_login(CcRunState *state, JsonObject *line_obj)
{
    if (ai_json_get_string(line_obj, "parent_tool_use_id", NULL) == NULL)
        state->login_ended = g_strcmp0(
            ai_json_get_string(line_obj, "error", NULL),
            "authentication_failed") == 0;
    return state->login_ended;
}

/* The failure is the sign-in's: the code says so, the words stay claude's. */
static void
cc_error_is_login(GError **error)
{
    if (error != NULL &&
        g_error_matches(*error, AI_ERROR, AI_ERROR_CLI_EXECUTION))
        (*error)->code = AI_ERROR_INVALID_API_KEY;
}

static void
cc_run_state_free(gpointer data)
{
    CcRunState *state = data;

    g_hash_table_unref(state->open_tasks);
    g_hash_table_unref(state->task_tools);
    g_hash_table_unref(state->tool_outputs);
    g_string_free(state->finished, TRUE);
    g_string_free(state->stretch, TRUE);
    g_ptr_array_unref(state->turn_texts);
    g_string_free(state->partial_text, TRUE);
    g_string_free(state->partial_thinking, TRUE);
    g_free(state->model);
    g_free(state->message_id);
    g_free(state);
}

/* A run state of its own, for a reader that has no response to keep it on. */
static CcRunState *
cc_run_state_new(void)
{
    CcRunState *state = g_new0(CcRunState, 1);

    state->open_tasks = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, g_free);
    state->task_tools = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, g_free);
    state->tool_outputs = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, g_free);
    state->finished = g_string_new(NULL);
    state->stretch = g_string_new(NULL);
    state->turn_texts = g_ptr_array_new_with_free_func(g_free);
    state->partial_text = g_string_new(NULL);
    state->partial_thinking = g_string_new(NULL);
    state->compact_pre_tokens = -1;
    state->context_tokens = -1;
    return state;
}

static CcRunState *
cc_run_state(AiResponse *response)
{
    static GQuark quark = 0;
    CcRunState *state;

    if (quark == 0)
        quark = g_quark_from_static_string("ai-claude-code-run-state");

    state = g_object_get_qdata(G_OBJECT(response), quark);

    if (state == NULL)
    {
        state = cc_run_state_new();
        g_object_set_qdata_full(G_OBJECT(response), quark, state,
                                cc_run_state_free);
    }

    return state;
}

/*
 * Makes the events of one assistant line, from @first on, say what the
 * line adds to what has been heard, so that the text events of a turn add
 * up to its text.
 *
 * What partial messages said already is taken out: with
 * include-partial-messages the whole message follows its own pieces, and
 * whoever listened heard every sentence twice (VENTURE #1047).  Compared
 * rather than skipped, because words that came in no piece are only in the
 * whole message.
 *
 * And a block that joins the one before it (@joins, or two on this line)
 * brings the blank line cc_turn_append() puts between them: "Yellow." and,
 * after a Stop hook, "ok" went out as "Yellow.ok".
 */
static void
cc_fit_text_events(
    CcRunState *state,
    GPtrArray  *events,
    guint       first,
    gboolean    joins
){
    guint i;

    for (i = first; i < events->len; i++)
    {
        AiEvent *event = g_ptr_array_index(events, i);
        AiEventKind kind = ai_event_get_kind(event);
        const gchar *text = ai_event_get_text(event);
        gboolean is_text = kind == AI_EVENT_TEXT_DELTA;
        g_autofree gchar *fitted = NULL;
        GString *said;

        if (kind == AI_EVENT_TOOL_STARTED)
            joins = FALSE;
        if ((!is_text && kind != AI_EVENT_THINKING_DELTA) || text == NULL)
            continue;

        said = is_text ? state->partial_text : state->partial_thinking;
        if (said->len > 0 && g_str_has_prefix(said->str, text))
        {
            g_string_erase(said, 0, (gssize)strlen(text));
            g_ptr_array_remove_index(events, i--);
        }
        else if (said->len > 0 && g_str_has_prefix(text, said->str))
        {
            fitted = g_strdup(text + said->len);
            g_string_truncate(said, 0);
        }
        else
        {
            g_string_truncate(said, 0);
            if (is_text && joins)
                fitted = g_strconcat("\n\n", text, NULL);
        }

        if (fitted != NULL)
        {
            g_ptr_array_index(events, i) = is_text
                ? ai_event_new_text_delta(fitted)
                : ai_event_new_thinking_delta(fitted);
            ai_event_unref(event);
        }
        if (is_text)
            joins = TRUE;
    }
}

/*
 * Claude Code ends a turn with an empty "result" once a Stop hook has
 * refused CLAUDE_CODE_STOP_HOOK_BLOCK_CAP (default nine) drafts in a row,
 * and says so in a notification.  With refused drafts dropped the turn
 * then has no reply at all, so it is said out loud, on every path; a
 * message, not a warning, because a hook that never accepts is the
 * caller's setup, not a bug here.
 *
 * A line with parent_tool_use_id set is a sub-agent's hook: it is logged,
 * and says nothing about the reply the main turn is writing.
 *
 * Returns: %TRUE when @obj says this turn was ended that way, for the
 *          response's #AiResponse:stop-hook-capped
 */
static gboolean
cc_note_block_cap(
    JsonObject  *obj,
    const gchar *subtype
){
    if (g_strcmp0(subtype, "notification") != 0 ||
        g_strcmp0(ai_json_get_string(obj, "key", NULL),
                  "stop-hook-block-cap") != 0)
        return FALSE;

    g_message("claude-code: session %s: stop-hook-block-cap: %s",
              ai_json_get_string(obj, "session_id", "(unknown)"),
              ai_json_get_string(obj, "text", ""));

    return ai_json_get_string(obj, "parent_tool_use_id", NULL) == NULL;
}

/*
 * Closes the stretch of text that is open, if there is one: what the
 * turn wrote up to here is one block, and what it writes next another.
 */
static void
cc_turn_close_stretch(CcRunState *state)
{
    if (state->stretch->len == 0)
        return;

    g_ptr_array_add(state->turn_texts,
                    g_strndup(state->stretch->str, state->stretch->len));
    g_string_truncate(state->stretch, 0);
}

/*
 * Adds one text block of an assistant message to the open stretch.  Two
 * text blocks with nothing between them are one stretch, a blank line
 * apart -- the way Claude Code itself joins them into "result".
 */
static void
cc_turn_append(CcRunState *state, const gchar *text)
{
    if (text == NULL || text[0] == '\0')
        return;

    if (state->stretch->len > 0)
        g_string_append(state->stretch, "\n\n");
    g_string_append(state->stretch, text);
}

/*
 * Which model wrote this message.  The setting may be an alias such as
 * "opus", which has stood for different models over time (VENTURE #1082).
 * A line Claude Code made up itself -- a limit, an API error -- names
 * "<synthetic>", which answered nothing.
 */
static void
cc_note_model(CcRunState *state, JsonObject *msg_obj)
{
    const gchar *model = ai_json_get_string(msg_obj, "model", NULL);

    if (model == NULL || model[0] == '\0' ||
        g_strcmp0(model, AI_SESSION_LIMIT_SYNTHETIC_MODEL) == 0)
        return;

    g_free(state->model);
    state->model = g_strdup(model);
}

/*
 * Makes @response name the model that answered: @model, as the run's own
 * messages had it, or else what the result line's "modelUsage" says.
 * That lists every model the run used, small ones for side work too, so
 * the one that wrote the most stands; its key can end in the context
 * window it ran with, "claude-opus-5-6[1m]", which is no part of the
 * name.  With neither, the configured name stays.
 */
static void
cc_response_set_model(
    AiResponse  *response,
    const gchar *model,
    JsonObject  *result
){
    g_autofree gchar *listed = NULL;

    if (model == NULL)
    {
        JsonObject *used = ai_json_get_object(result, "modelUsage");
        g_autoptr(GList) names = used != NULL
            ? json_object_get_members(used) : NULL;
        gint64 most = -1;
        GList *iter;

        for (iter = names; iter != NULL; iter = iter->next)
        {
            JsonObject *of = ai_json_get_object(used, iter->data);
            gint64 wrote = of != NULL
                ? ai_json_get_int(of, "outputTokens", 0) : 0;

            if (wrote > most)
            {
                most = wrote;
                model = iter->data;
            }
        }

        if (model != NULL)
        {
            listed = g_strndup(model, strcspn(model, "["));
            model = listed;
        }
    }

    if (model != NULL && model[0] != '\0')
        g_object_set(response, "model", model, NULL);
}

/*
 * One assistant line, for the turn's text: its text blocks go into the
 * open stretch and a tool call closes it.
 *
 * A line with parent_tool_use_id set is a sub-agent's, forwarded by
 * --forward-subagent-text: the sub-agent talking to the model that
 * started it, not the reply, so it is not the turn's text.  Its deltas
 * are still emitted as events by the caller.
 */
static void
cc_turn_note_assistant(
    CcRunState *state,
    JsonObject *line,
    JsonObject *msg_obj
){
    JsonArray *content;
    guint i;

    if (ai_json_get_string(line, "parent_tool_use_id", NULL) != NULL)
        return;

    /* After the sub-agents are out: theirs may be another model. */
    cc_note_model(state, msg_obj);
    cc_note_context(state, line, msg_obj);

    /* Flat shape: {"message": {"type": "text", "text": ...}} */
    if (g_strcmp0(ai_json_get_string(msg_obj, "type", NULL), "text") == 0)
    {
        cc_turn_append(state, ai_json_get_string(msg_obj, "text", NULL));
        return;
    }

    content = ai_json_get_array(msg_obj, "content");
    if (content == NULL)
        return;

    for (i = 0; i < json_array_get_length(content); i++)
    {
        JsonNode *node = json_array_get_element(content, i);
        const gchar *block_type;
        JsonObject *block;

        if (!JSON_NODE_HOLDS_OBJECT(node))
            continue;
        block = json_node_get_object(node);
        block_type = ai_json_get_string(block, "type", NULL);

        if (g_strcmp0(block_type, "text") == 0)
            cc_turn_append(state, ai_json_get_string(block, "text", NULL));
        else if (g_strcmp0(block_type, "tool_use") == 0 ||
                 g_strcmp0(block_type, "server_tool_use") == 0)
            cc_turn_close_stretch(state);
    }
}

/*
 * Whether a user message carries a tool result: the answer to a tool
 * call, which is a boundary in the turn's text.  Anything else on a user
 * line -- Stop hook feedback, a plain string -- is not.
 */
static gboolean
cc_user_message_is_tool_result(JsonObject *msg_obj)
{
    JsonArray *content;
    guint i;

    content = ai_json_get_array(msg_obj, "content");
    if (content == NULL)
        return FALSE;

    for (i = 0; i < json_array_get_length(content); i++)
    {
        JsonNode *node = json_array_get_element(content, i);

        if (JSON_NODE_HOLDS_OBJECT(node) &&
            g_strcmp0(ai_json_get_string(json_node_get_object(node),
                                         "type", NULL), "tool_result") == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * What a blocking Stop hook said, when @line is the user line Claude Code
 * hands its refusal to the model in; NULL for any other line.
 *
 * A line with parent_tool_use_id set is a sub-agent's own refusal: it
 * says nothing about the reply the main turn is writing.  The content is
 * an array of blocks, or a plain string, which the CLI also writes for a
 * user line.
 */
static const gchar *
cc_stop_hook_feedback(
    JsonObject *line,
    JsonObject *msg_obj
){
    const gchar *text;

    if (ai_json_get_string(line, "parent_tool_use_id", NULL) != NULL)
        return NULL;

    text = cc_first_text(msg_obj);
    if (text == NULL)
        text = ai_json_get_string(msg_obj, "content", NULL);

    if (text == NULL || !g_str_has_prefix(text, "Stop hook feedback:"))
        return NULL;

    return text;
}

/*
 * One user line (not a replay of our own words), for the turn's text.
 *
 * A tool result closes the open stretch: the tool call before it already
 * did, so this only matters for a result whose call was not seen.
 *
 * With @drop_refused_drafts, the "Stop hook feedback:" of a blocking Stop
 * hook throws away all the turn has written.
 *
 * Anything else -- and the Stop hook's feedback when drafts are kept --
 * is not a boundary.  What the model says next joins the last block, a
 * blank line apart, exactly as it did before #23 (clawtilla VENTURE
 * #231): so when nothing is open the last closed block is reopened, and
 * the "ok" lands after the answer rather than as a block of its own.  A
 * line that no text follows changes nothing: the reopened block closes
 * again as it was.
 *
 * Returns: (transfer none) (nullable): what the hook said when the line
 *          refused a draft that was dropped, borrowed from @msg_obj
 */
static const gchar *
cc_turn_note_user(
    CcRunState *state,
    JsonObject *line,
    JsonObject *msg_obj,
    gboolean    drop_refused_drafts
){
    if (cc_user_message_is_tool_result(msg_obj))
    {
        cc_turn_close_stretch(state);
        return NULL;
    }

    if (drop_refused_drafts)
    {
        const gchar *feedback = cc_stop_hook_feedback(line, msg_obj);

        if (feedback != NULL)
        {
            g_string_truncate(state->stretch, 0);
            g_ptr_array_set_size(state->turn_texts, 0);
            return feedback;
        }
    }

    if (state->stretch->len == 0 && state->turn_texts->len > 0)
    {
        guint last = state->turn_texts->len - 1;

        g_string_assign(state->stretch,
                        g_ptr_array_index(state->turn_texts, last));
        g_ptr_array_remove_index(state->turn_texts, last);
    }

    return NULL;
}

/*
 * The text a turn ends with, at its result line: every stretch it wrote,
 * in order, or @result_text alone when it wrote none -- "result" is the
 * turn's last message, so it is only the answer when nothing else is.
 * The turn's stretches are handed over and the state starts afresh.
 *
 * Returns: (transfer full) (element-type utf8): the texts, possibly empty
 */
static GPtrArray *
cc_turn_take_texts(
    CcRunState  *state,
    const gchar *result_text
){
    GPtrArray *texts;

    cc_turn_close_stretch(state);

    texts = state->turn_texts;
    state->turn_texts = g_ptr_array_new_with_free_func(g_free);

    if (texts->len == 0 && result_text != NULL && result_text[0] != '\0')
        g_ptr_array_add(texts, g_strdup(result_text));

    return texts;
}

/*
 * A later turn's texts as one string, a blank line apart: a turn after
 * the first is appended to the reply as one piece (VENTURE #58; see
 * ai_cli_stream_append_turn_text()).
 *
 * Returns: (transfer full) (nullable): the joined text, NULL when empty
 */
static gchar *
cc_turn_join_texts(GPtrArray *texts)
{
    g_autoptr(GString) joined = NULL;
    guint i;

    if (texts->len == 0)
        return NULL;

    joined = g_string_new(NULL);
    for (i = 0; i < texts->len; i++)
    {
        if (joined->len > 0)
            g_string_append(joined, "\n\n");
        g_string_append(joined, g_ptr_array_index(texts, i));
    }

    return g_string_free(g_steal_pointer(&joined), FALSE);
}

/* Each text a block of its own, in order. */
static void
cc_response_add_texts(
    AiResponse *response,
    GPtrArray  *texts
){
    guint i;

    for (i = 0; i < texts->len; i++)
    {
        g_autoptr(AiTextContent) content =
            ai_text_content_new(g_ptr_array_index(texts, i));

        ai_response_add_content_block(response,
            (AiContentBlock *)g_steal_pointer(&content));
    }
}

/*
 * The transcript of a non-streaming run.
 *
 * @envelope: the result envelope the response is built from -- the first
 *            result that failed, else the last; for output that is one
 *            JSON object, that object, whatever it is
 * @texts:    the reply's text blocks, in order, as the stream parser
 *            would have added them for the same lines; empty for a lone
 *            envelope, whose "result" is then the text
 * @session_limited: an assistant line was the account's session limit
 *            (cc_message_is_session_limit()), as cc_note_session_limit()
 *            notes it on the stream
 * @session_limit_reset: its reset, Unix seconds, or 0 when not stated
 * @stop_hook_capped: a Stop hook's refusals ended a turn
 *            (cc_note_block_cap())
 * @earlier_usage: (element-type AiUsage): what the turns before the
 *            envelope's own used, one each
 * @model: (nullable): the model the run's last message names
 *
 * Built by cc_transcript_read(), which touches nothing but the output it
 * is given, so it can run on a worker thread: a transcript holds every
 * tool result of the turn and can be large, and the async path must not
 * parse it on the main loop.
 */
struct _CcTranscript
{
    JsonNode  *envelope;
    GPtrArray *texts;
    GPtrArray *earlier_usage;
    gboolean   session_limited;
    gint64     session_limit_reset;
    gboolean   login_ended;        /* as the last message left it */
    gboolean   stop_hook_capped;
    gint       compact_pre_tokens; /* see check_and_emit_compaction(); -1 none */
    gint64     context_tokens;     /* see cc_note_context(); -1 none */
    gchar     *message_id;
    gchar     *model;
};

static void
cc_transcript_free(CcTranscript *transcript)
{
    if (transcript == NULL)
        return;

    g_clear_pointer(&transcript->envelope, json_node_unref);
    g_ptr_array_unref(transcript->texts);
    g_ptr_array_unref(transcript->earlier_usage);
    g_free(transcript->model);
    g_free(transcript->message_id);
    g_free(transcript);
}

static void
cc_transcript_set_envelope(
    CcTranscript *transcript,
    JsonObject   *obj
){
    g_clear_pointer(&transcript->envelope, json_node_unref);
    transcript->envelope = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(transcript->envelope, obj);
}

/*
 * cc_note_rate_limit_event:
 *
 * The line Claude Code writes when the API tells it where the account
 * stands, before the limit's own message (2.1.355):
 *
 *   {"type":"rate_limit_event","rate_limit_info":{"status":"rejected",
 *    "resetsAt":1798524000,"rateLimitType":"seven_day",...}}
 *
 * It names the moment itself, where the message has a sentence to be read,
 * so a limited run takes its reset from here.  Only a "rejected" one: the
 * same line reports a window that still has room.  On its own it is not a
 * limit, since a run can go on past it on extra usage.
 */
static void
cc_note_rate_limit_event(CcRunState *state, JsonObject *obj)
{
    JsonObject *info = ai_json_get_object(obj, "rate_limit_info");
    gint64 reset;

    if (info == NULL ||
        g_strcmp0(ai_json_get_string(info, "status", NULL), "rejected") != 0)
        return;

    reset = ai_json_get_int(info, "resetsAt", 0);
    if (reset > g_get_real_time() / G_USEC_PER_SEC)
        state->rejected_reset = reset;
}

/*
 * One line of a transcript.  The same turn rules as the stream parser:
 * see ai_claude_code_client_parse_stream_events().
 */
static void
cc_transcript_take_line(
    CcTranscript *transcript,
    CcRunState   *state,
    JsonObject   *obj,
    gboolean      drop_refused_drafts
){
    const gchar *type = ai_json_get_string(obj, "type", NULL);

    if (g_strcmp0(type, "assistant") == 0)
    {
        JsonObject *msg_obj = ai_json_get_object(obj, "message");
        gint64 reset = 0;

        if (msg_obj == NULL)
            return;

        /*
         * The account's session limit, as the stream parser notes it.
         * Kept on the transcript, not the client: this may run on a
         * worker, and the client is applied back on the caller's thread
         * (cc_transcript_apply_limit()).
         */
        if (cc_message_is_session_limit(
                obj, msg_obj, g_get_real_time() / G_USEC_PER_SEC, &reset))
        {
            transcript->session_limited = TRUE;
            transcript->session_limit_reset =
                state->rejected_reset > 0 ? state->rejected_reset : reset;
        }

        transcript->login_ended = cc_note_login(state, obj);
        cc_turn_note_assistant(state, obj, msg_obj);
    }
    else if (g_strcmp0(type, "rate_limit_event") == 0)
    {
        cc_note_rate_limit_event(state, obj);
    }
    else if (g_strcmp0(type, "user") == 0)
    {
        JsonObject *msg_obj = ai_json_get_object(obj, "message");

        /* Our own words echoed back are not a boundary of the model's. */
        if (!ai_json_get_boolean(obj, "isReplay", FALSE) && msg_obj != NULL)
            cc_turn_note_user(state, obj, msg_obj, drop_refused_drafts);
    }
    else if (g_strcmp0(type, "system") == 0)
    {
        if (cc_note_block_cap(obj, ai_json_get_string(obj, "subtype", NULL)))
            transcript->stop_hook_capped = TRUE;

        /* The CLI saying it compacted; reported with the result. */
        if (g_strcmp0(ai_json_get_string(obj, "subtype", NULL),
                      "compact_boundary") == 0)
            transcript->compact_pre_tokens = cc_compact_pre_tokens(obj);
    }
    else if (g_strcmp0(type, "result") == 0)
    {
        g_autoptr(GPtrArray) texts = NULL;
        g_autofree gchar *joined = NULL;

        /* A failed turn is the answer, and nothing after it changes that. */
        if (transcript->envelope != NULL &&
            ai_json_get_boolean(json_node_get_object(transcript->envelope),
                                "is_error", FALSE))
            return;

        /* This line replaces the last turn's, whose tokens still count. */
        if (transcript->envelope != NULL)
        {
            AiUsage *earlier = cc_result_usage(
                json_node_get_object(transcript->envelope));

            if (earlier != NULL)
                g_ptr_array_add(transcript->earlier_usage, earlier);
        }

        cc_transcript_set_envelope(transcript, obj);

        if (ai_json_get_boolean(obj, "is_error", FALSE))
            return;

        state->results++;
        texts = cc_turn_take_texts(state,
                                   ai_json_get_string(obj, "result", NULL));

        if (state->results == 1)
        {
            guint i;

            for (i = 0; i < texts->len; i++)
                g_ptr_array_add(transcript->texts,
                                g_strdup(g_ptr_array_index(texts, i)));
            return;
        }

        /* A later turn: appended to the last block (VENTURE #58). */
        joined = cc_turn_join_texts(texts);
        if (joined == NULL)
            return;

        if (transcript->texts->len > 0)
        {
            guint last = transcript->texts->len - 1;
            gchar *both = g_strconcat(g_ptr_array_index(transcript->texts,
                                                        last),
                                      "\n\n", joined, NULL);

            g_free(g_ptr_array_index(transcript->texts, last));
            g_ptr_array_index(transcript->texts, last) = both;
        }
        else
        {
            g_ptr_array_add(transcript->texts, g_steal_pointer(&joined));
        }
    }
}

/*
 * Reads a non-streaming run's stdout: one JSON object (a lone envelope),
 * a JSON array of lines, or stream-json -- one JSON object per line.
 * Never accepts a transcript with no result line in it: a run cut off
 * part way has no answer to give.  @drop_refused_drafts: the client's
 * #AiClaudeCodeClient:drop-refused-drafts.
 *
 * Thread-safe: reads @output and nothing else.
 *
 * Returns: (transfer full) (nullable): the transcript, or NULL with
 *          @error set
 */
static CcTranscript *
cc_transcript_read(
    const gchar *output,
    gboolean     drop_refused_drafts,
    GError     **error
){
    g_autoptr(JsonParser) parser = json_parser_new();
    CcTranscript *transcript;
    CcRunState *state;
    JsonNode *root = NULL;

    transcript = g_new0(CcTranscript, 1);
    transcript->texts = g_ptr_array_new_with_free_func(g_free);
    transcript->earlier_usage = g_ptr_array_new_with_free_func(
        (GDestroyNotify)ai_usage_free);
    transcript->compact_pre_tokens = -1;
    transcript->context_tokens = -1;
    state = cc_run_state_new();

    if (json_parser_load_from_data(parser, output, -1, NULL))
        root = json_parser_get_root(parser);

    if (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
    {
        /* A lone envelope, or a lone something-else for the caller to judge. */
        cc_transcript_set_envelope(transcript, json_node_get_object(root));
    }
    else if (root != NULL && JSON_NODE_HOLDS_ARRAY(root))
    {
        JsonArray *lines = json_node_get_array(root);
        guint i;

        for (i = 0; i < json_array_get_length(lines); i++)
        {
            JsonNode *node = json_array_get_element(lines, i);

            if (JSON_NODE_HOLDS_OBJECT(node))
                cc_transcript_take_line(transcript, state,
                                        json_node_get_object(node),
                                        drop_refused_drafts);
        }
    }
    else
    {
        g_auto(GStrv) lines = g_strsplit(output, "\n", -1);
        guint i;

        for (i = 0; lines[i] != NULL; i++)
        {
            g_autoptr(JsonParser) line_parser = NULL;
            JsonObject *obj;

            if (lines[i][0] == '\0')
                continue;

            line_parser = json_parser_new();
            if (!json_parser_load_from_data(line_parser, lines[i], -1, NULL))
                continue;

            /* A bare `null` line has no root: ai_json_root_object() says so. */
            obj = ai_json_root_object(line_parser);
            if (obj != NULL)
                cc_transcript_take_line(transcript, state, obj,
                                        drop_refused_drafts);
        }
    }

    transcript->model = g_steal_pointer(&state->model);
    transcript->message_id = g_steal_pointer(&state->message_id);
    transcript->context_tokens = state->context_tokens;
    cc_run_state_free(state);

    if (transcript->envelope == NULL && transcript->session_limited)
    {
        /* A limit with no result line after it is still the limit. */
        cc_set_session_limit_error(error, transcript->session_limit_reset);
        cc_transcript_free(transcript);
        return NULL;
    }

    if (transcript->envelope == NULL)
    {
        cc_transcript_free(transcript);
        g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
                            "Expected a Claude result JSON object");
        return NULL;
    }

    return transcript;
}

/*
 * The error a run that hit the account's session limit ends with: the
 * sentence a person reads, then the notice a supervisor matches, both
 * from ai-session-limit.h so every layer describes it the same way.
 */
static void
cc_set_session_limit_error(
    GError **error,
    gint64   reset
){
    g_autofree gchar *why = ai_session_limit_format(reset);
    g_autofree gchar *notice = ai_session_limit_notice_new(reset);

    g_set_error(error, AI_ERROR, AI_ERROR_SESSION_LIMIT, "%s %s",
                why, notice);
}

/*
 * The response a transcript makes, with what it tells the client --
 * session id, cost, compaction, a session limit -- applied.  Runs on the
 * caller's thread.
 *
 * A transcript whose run hit the account's session limit makes no
 * response: it is %AI_ERROR_SESSION_LIMIT, ahead of whatever its result
 * line says (the CLI ends such a run with a failed result too, and that
 * reads as any other failure).  The client's session_limited is set from
 * the transcript either way, so it is this run's, as the stream parser's
 * is.
 */
static AiResponse *
cc_response_from_transcript(
    AiClaudeCodeClient *self,
    CcTranscript       *transcript,
    GError            **error
){
    AiCliClient *client = AI_CLI_CLIENT(self);
    JsonObject *obj = json_node_get_object(transcript->envelope);
    const gchar *type;
    const gchar *result_text;
    const gchar *session_id;
    gdouble total_cost;
    gint64 total_micros;
    g_autoptr(AiResponse) response = NULL;

    /* This run's limit, or none: a client is reused across runs. */
    self->session_limited = transcript->session_limited;
    self->session_limit_reset = transcript->session_limit_reset;

    if (transcript->session_limited)
    {
        cc_set_session_limit_error(error, transcript->session_limit_reset);
        return NULL;
    }

    /* Check type */
    type = ai_json_get_string(obj, "type", "");
    if (g_strcmp0(type, "result") != 0)
    {
        /* Check for error */
        if (json_object_has_member(obj, "error"))
        {
            /*
             * Presence, not shape, decides an error envelope: a CLI that
             * answered {"error": 500} has still said it failed, and the
             * generic wording is a better answer than a critical.
             */
            const gchar *err_msg = ai_json_get_string(obj, "error",
                                                      "Unknown error");
            g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
                        "CLI error: %s", err_msg);
        }
        else
        {
            g_set_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
                        "Unexpected response type: %s", type);
        }
        return NULL;
    }

    /*
     * "is_error": true is Claude Code saying the turn failed: a login that
     * is gone, an API error, a run cut off at --max-turns. It still writes
     * a result line, with the reason in "errors" or "result", and exits 1.
     * An empty "result" here is no answer to re-prompt for.
     */
    if (ai_json_get_boolean(obj, "is_error", FALSE))
    {
        ai_cli_client_set_line_error(obj, NULL, error);
        if (transcript->login_ended)
            cc_error_is_login(error);
        return NULL;
    }

    /* Create response */
    session_id = ai_json_get_string(obj, "session_id", "");
    response = ai_response_new(session_id, ai_cli_client_get_model(client));
    ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
    ai_response_set_stop_hook_capped(response, transcript->stop_hook_capped);
    cc_response_set_model(response, transcript->model, obj);

    /* Store session ID for continuity - ONLY if persistence is enabled */
    if (session_id[0] != '\0' && ai_cli_client_get_session_persistence(client))
    {
        ai_cli_client_set_session_id(client, session_id);
    }

    /*
     * Parse result text. structured_output wins when present; see
     * cc_add_structured_output().
     */
    result_text = ai_json_get_string(obj, "result", "");
    if (!cc_add_structured_output(response, obj))
    {
        if (transcript->texts->len > 0)
        {
            /* Every stretch the turn wrote (ai-glib #23). */
            cc_response_add_texts(response, transcript->texts);
        }
        else if (result_text[0] != '\0')
        {
            g_autoptr(AiTextContent) content = ai_text_content_new(result_text);
            ai_response_add_content_block(response, (AiContentBlock *)g_steal_pointer(&content));
        }
        else
        {
            /*
             * Empty result — Claude finished with tool calls but produced no
             * text summary. Store a flag so the completion callback can attempt
             * a re-prompt for synthesized text. If that also fails we return
             * this generic message as a last resort.
             */
            g_free(self->last_tool_summary);
            self->last_tool_summary = g_strdup(
                "(completed tool operations — no text summary was provided)");
        }
    }

    /* Parse usage and check for context compaction */
    {
        g_autoptr(AiUsage) usage = cc_result_usage(obj);
        guint i;

        for (i = 0; i < transcript->earlier_usage->len; i++)
            ai_cli_response_add_usage(
                response, g_ptr_array_index(transcript->earlier_usage, i));

        g_set_str(&self->last_message_id, transcript->message_id);
        if (usage != NULL)
        {
            ai_usage_set_context(usage, transcript->context_tokens, -1);
            ai_cli_response_add_usage(response, usage);

            /* The size of the context is the last turn's, not the sum's. */
            check_and_emit_compaction(self, transcript->compact_pre_tokens,
                                      ai_usage_get_input_tokens(usage));
        }
    }

    total_cost = ai_json_get_double(obj, "total_cost_usd", -1.0);
    total_micros = ai_cli_client_cost_micros(total_cost);
    if (total_micros >= 0) {
        self->total_cost = total_cost;
        ai_response_set_session_cost_micros(response, total_micros);
    }

    return (AiResponse *)g_steal_pointer(&response);
}


static gint
cc_compare_strings(gconstpointer a, gconstpointer b)
{
    return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/*
 * "id (description), id (description)", sorted so the note reads the same
 * every time.  A task whose output file is known says where it is:
 * "id (description) [output: PATH]", so whoever reads the note can still
 * read what the work wrote.
 */
static gchar *
cc_describe_open_tasks(CcRunState *state)
{
    g_autoptr(GPtrArray) parts = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_hash_table_iter_init(&iter, state->open_tasks);

    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        const gchar *description = value;
        const gchar *tool = g_hash_table_lookup(state->task_tools, key);
        const gchar *output = tool != NULL
            ? g_hash_table_lookup(state->tool_outputs, tool) : NULL;
        GString *part = g_string_new(key);

        if (description != NULL && description[0] != '\0')
            g_string_append_printf(part, " (%s)", description);

        if (output != NULL)
            g_string_append_printf(part, " [output: %s]", output);

        g_ptr_array_add(parts, g_string_free(part, FALSE));
    }

    g_ptr_array_sort(parts, cc_compare_strings);
    g_ptr_array_add(parts, NULL);

    return g_strjoinv(", ", (gchar **)parts->pdata);
}

/*
 * Background work starting and finishing.
 *
 * task_started is emitted for foreground sub-agents too, and those report
 * back before the turn's `result`.  Only work the CLI says is awaited, or
 * says is not backgrounded, is left out; anything else is tracked, because
 * a task wrongly tracked costs nothing when it finishes in time, and one
 * wrongly ignored is the lost report this exists for.
 */
static void
cc_note_task_line(
    JsonObject  *obj,
    const gchar *subtype,
    AiResponse  *response
){
    CcRunState *state;
    const gchar *task_id = ai_json_get_string(obj, "task_id", NULL);

    if (task_id == NULL || task_id[0] == '\0' || response == NULL)
        return;

    state = cc_run_state(response);

    if (g_strcmp0(subtype, "task_started") == 0)
    {
        const gchar *description = ai_json_get_string(obj, "description", NULL);
        const gchar *tool_use_id = ai_json_get_string(obj, "tool_use_id", NULL);

        if (ai_json_get_boolean(obj, "awaited", FALSE))
            return;

        if (json_object_has_member(obj, "is_backgrounded") &&
            !ai_json_get_boolean(obj, "is_backgrounded", TRUE))
            return;

        g_hash_table_replace(state->open_tasks, g_strdup(task_id),
                             g_strdup(description != NULL ? description : ""));

        if (tool_use_id != NULL && tool_use_id[0] != '\0')
            g_hash_table_replace(state->task_tools, g_strdup(task_id),
                                 g_strdup(tool_use_id));
        return;
    }

    /* task_notification: the work reported back, whatever its status. */
    if (!g_hash_table_remove(state->open_tasks, task_id))
        return;

    if (state->results > 0)
    {
        const gchar *status = ai_json_get_string(obj, "status", NULL);

        if (state->finished->len > 0)
            g_string_append(state->finished, ", ");

        g_string_append(state->finished, task_id);

        if (status != NULL && status[0] != '\0')
            g_string_append_printf(state->finished, " (%s)", status);

        /* Nothing left open: the run is no longer waiting on anything. */
        if (g_hash_table_size(state->open_tasks) == 0)
            ai_cli_stream_await_background(0, NULL);
    }
}

/*
 * Where a background command writes.
 *
 * Claude Code answers a Bash command it runs in the background, or moves
 * there at its timeout, with a tool_result that names the file:
 * "... Output is being written to: PATH. You will be notified ...".  The
 * path runs to the next space; the sentence's full stop is not part of it.
 */
static void
cc_note_tool_outputs(
    JsonObject *msg_obj,
    AiResponse *response
){
    static const gchar marker[] = "Output is being written to: ";
    JsonArray *content;
    guint n;
    guint i;

    if (response == NULL)
        return;

    content = ai_json_get_array(msg_obj, "content");
    if (content == NULL)
        return;

    n = json_array_get_length(content);

    for (i = 0; i < n; i++)
    {
        JsonObject *block = ai_json_array_get_object(content, i);
        const gchar *id;
        const gchar *text = NULL;
        const gchar *start;
        const gchar *end;
        JsonNode *node;

        if (block == NULL ||
            g_strcmp0(ai_json_get_string(block, "type", NULL),
                      "tool_result") != 0)
            continue;

        id = ai_json_get_string(block, "tool_use_id", NULL);
        node = ai_json_get_node(block, "content");

        if (id == NULL || node == NULL)
            continue;

        if (JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING)
        {
            text = json_node_get_string(node);
        }
        else if (JSON_NODE_HOLDS_ARRAY(node) &&
                 json_array_get_length(json_node_get_array(node)) > 0)
        {
            text = ai_json_get_string(
                ai_json_array_get_object(json_node_get_array(node), 0),
                "text", NULL);
        }

        if (text == NULL || (start = strstr(text, marker)) == NULL)
            continue;

        start += sizeof(marker) - 1;
        end = start;
        while (*end != '\0' && !g_ascii_isspace(*end))
            end++;
        if (end > start && end[-1] == '.')
            end--;

        if (end > start)
            g_hash_table_replace(cc_run_state(response)->tool_outputs,
                                 g_strdup(id),
                                 g_strndup(start, (gsize)(end - start)));
    }
}

/*
 * A line of a turn that began after a `result`: say so, once.
 */
static void
cc_note_turn_line(
    AiResponse *response,
    GPtrArray  *out_events
){
    CcRunState *state;
    g_autofree gchar *reason = NULL;

    if (response == NULL)
        return;

    state = cc_run_state(response);

    if (!state->after_result)
        return;

    state->after_result = FALSE;
    ai_cli_stream_turn_over(FALSE);

    if (state->finished->len > 0)
        reason = g_strdup_printf("background work finished: %s",
                                 state->finished->str);
    else if (state->steered)
        reason = g_strdup("a steer arrived after the turn's result");
    else
        reason = g_strdup("the CLI started another turn by itself");

    g_string_truncate(state->finished, 0);
    state->steered = FALSE;

    g_ptr_array_add(out_events, ai_event_new_turn_continued(reason));
}

/*
 * Translate a system line into at most one STATUS event.
 *
 * AI_EVENT_STATUS is "something worth telling a human". Claude Code
 * now emits a lot of type=system lines that are not that:
 * thinking_tokens while the model is reasoning, task_started /
 * task_notification for background work, hook progress, and more.
 * Relaying every subtype as "claude: <subtype>" painted the same
 * spinner line into the transcript on every heartbeat -- the TUI
 * shows each STATUS as its own "○ …" block, and conversation does
 * not coalesce them.
 *
 * Session id is captured by the caller before this runs, so dropping
 * a line here does not lose resume. Unknown subtypes are dropped
 * on purpose: a denylist would lag every new heartbeat Claude adds.
 */
static void
cc_emit_system_status(
    JsonObject  *obj,
    const gchar *subtype,
    GPtrArray   *out_events
){
    const gchar *text = NULL;
    g_autofree gchar *owned = NULL;

    if (subtype == NULL || subtype[0] == '\0')
        return;

    if (g_strcmp0(subtype, "init") == 0)
    {
        owned = g_strdup("claude: init");
        text = owned;
    }
    else if (g_strcmp0(subtype, "informational") == 0)
    {
        /* The banner itself, not "claude: informational". */
        text = ai_json_get_string(obj, "content", NULL);
    }
    else if (g_strcmp0(subtype, "compact_boundary") == 0)
    {
        owned = g_strdup("Context compacted");
        text = owned;
    }
    else if (g_strcmp0(subtype, "worker_shutting_down") == 0)
    {
        const gchar *reason = ai_json_get_string(obj, "reason", NULL);

        if (reason != NULL && reason[0] != '\0')
            owned = g_strdup_printf("claude: shutting down (%s)", reason);
        else
            owned = g_strdup("claude: shutting down");
        text = owned;
    }
    else if (g_strcmp0(subtype, "status") == 0)
    {
        const gchar *status = ai_json_get_string(obj, "status", NULL);

        if (g_strcmp0(status, "compacting") == 0)
        {
            owned = g_strdup("Compacting context");
            text = owned;
        }
    }

    if (text != NULL && text[0] != '\0')
        g_ptr_array_add(out_events, ai_event_new_status(text));
}

/*
 * Parse a single NDJSON line from `claude --print --output-format stream-json`
 * into events.
 *
 * The lines that matter:
 *   {"type":"system","subtype":"init",...}  -> STATUS (session chatter
 *     such as thinking_tokens / task_started is dropped; see
 *     cc_emit_system_status())
 *   {"type":"assistant","message":{...}}    -> text / thinking / tool_use
 *   {"type":"user","message":{...}}         -> tool_result
 *   {"type":"stream_event","event":{...}}   -> token-level deltas, only with
 *                                              --include-partial-messages
 *   {"type":"result",...}                   -> session, usage, cost
 *
 * Reading msg_obj->text instead of walking message.content once found
 * nothing on every event, so a streamed reply arrived empty while the run
 * itself reported success. The content array is the shape the CLI actually
 * emits.
 *
 * When --include-partial-messages is on, both stream_event and the
 * whole-message assistant line describe the same text. What the deltas said
 * is not said again (cc_fit_text_events()); the whole message is still walked
 * for its tool_use blocks, whose input is complete only there, and
 * TOOL_STARTED may therefore be emitted twice for one id -- consumers key on
 * the id and update.
 */
static gboolean
ai_claude_code_client_parse_stream_events(
    AiCliClient  *client,
    const gchar  *line,
    AiResponse   *response,
    GPtrArray    *out_events,
    GError      **error
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(client);
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *obj;
    const gchar *type;

    if (line == NULL || line[0] == '\0')
    {
        return TRUE;
    }

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, line, -1, error))
    {
        /* Non-JSON lines can be ignored (e.g., blank lines) */
        g_clear_error(error);
        return TRUE;
    }

    /*
     * A bare `null` document parses successfully and yields a NULL root, and
     * JSON_NODE_HOLDS_OBJECT() would dereference it -- a critical, which is
     * fatal under G_DEBUG=fatal-warnings. Subprocess stdout is untrusted, so
     * the NULL check comes first; ai_json_root_object() is that check, in
     * one place rather than at each of the parsers that needs it.
     */
    obj = ai_json_root_object(parser);

    if (obj == NULL)
    {
        return TRUE;
    }
    type = ai_json_get_string(obj, "type", NULL);

    if (ai_claude_interact_line(client, obj, out_events))
        return TRUE;

    /*
     * A process kept from the last turn, which has not taken this turn's
     * prompt yet.  Its echo and what claude says about the session count;
     * a message or a result is the last turn's.
     */
    if (ai_cli_stream_is_stale() &&
        g_strcmp0(type, "system") != 0 &&
        g_strcmp0(type, "rate_limit_event") != 0 &&
        !(g_strcmp0(type, "user") == 0 &&
          ai_json_get_boolean(obj, "isReplay", FALSE)))
    {
        g_debug("claude-code: ignoring a %s line from an earlier turn",
                type != NULL ? type : "nameless");
        return TRUE;
    }

    if (g_strcmp0(type, "system") == 0)
    {
        const gchar *subtype = ai_json_get_string(obj, "subtype", NULL);
        const gchar *session_id = ai_json_get_string(obj, "session_id", NULL);

        /*
         * The init line is the first thing a run says, and carries the
         * session id well before the result line does. Capturing it here
         * means a run interrupted mid-turn can still be resumed.
         */
        if (session_id != NULL && session_id[0] != '\0' &&
            ai_cli_client_get_session_persistence(client))
        {
            ai_cli_client_set_session_id(client, session_id);
        }

        if (g_strcmp0(subtype, "task_started") == 0 ||
            g_strcmp0(subtype, "task_notification") == 0)
            cc_note_task_line(obj, subtype, response);

        /* The CLI saying it compacted; reported with the result. */
        if (g_strcmp0(subtype, "compact_boundary") == 0)
            cc_run_state(response)->compact_pre_tokens =
                cc_compact_pre_tokens(obj);

        if (cc_note_block_cap(obj, subtype) && response != NULL)
            ai_response_set_stop_hook_capped(response, TRUE);
        cc_emit_system_status(obj, subtype, out_events);
    }
    else if (g_strcmp0(type, "rate_limit_event") == 0)
    {
        if (response != NULL)
            cc_note_rate_limit_event(cc_run_state(response), obj);
    }
    else if (g_strcmp0(type, "assistant") == 0)
    {
        JsonObject *msg_obj = ai_json_get_object(obj, "message");
        const gchar *msg_type;
        guint before;
        gboolean joins = FALSE;

        if (msg_obj == NULL)
            return TRUE;

        cc_note_turn_line(response, out_events);
        before = out_events->len;

        cc_note_session_limit(self, obj, msg_obj, response != NULL
                              ? cc_run_state(response)->rejected_reset : 0);

        if (response != NULL)
        {
            /* A sub-agent's words join nothing: they are not the turn's. */
            cc_note_login(cc_run_state(response), obj);
            joins = cc_run_state(response)->stretch->len > 0 &&
                ai_json_get_string(obj, "parent_tool_use_id", NULL) == NULL;
            cc_turn_note_assistant(cc_run_state(response), obj, msg_obj);
        }

        msg_type = ai_json_get_string(msg_obj, "type", NULL);

        if (g_strcmp0(msg_type, "text") == 0)
        {
            /* Flat shape: {"message": {"type": "text", "text": ...}} */
            const gchar *text = ai_json_get_string(msg_obj, "text", NULL);

            if (text != NULL && text[0] != '\0')
                g_ptr_array_add(out_events, ai_event_new_text_delta(text));
        }
        else
        {
            cc_emit_message_content(msg_obj, out_events);
        }
        if (response != NULL)
            cc_fit_text_events(cc_run_state(response), out_events, before,
                               joins);
    }
    else if (g_strcmp0(type, "user") == 0)
    {
        /* Tool results come back as a user message full of tool_result. */
        JsonObject *msg_obj = ai_json_get_object(obj, "message");

        /*
         * --replay-user-messages: claude echoing a user event we wrote,
         * at the moment it takes it.  For a steer that is the delivery
         * receipt.  It is our own words, never the model's, so it emits
         * nothing -- walking it would put the prompt into the reply.
         */
        if (ai_json_get_boolean(obj, "isReplay", FALSE))
        {
            ai_cli_stream_note_prompt(ai_json_get_string(obj, "uuid", NULL));
            ai_cli_steer_channel_resolve(ai_cli_steer_current(),
                                         ai_json_get_string(obj, "uuid", NULL),
                                         AI_STEER_DELIVERED, NULL);

            /* A late steer is the next turn's prompt: the reason for it. */
            if (response != NULL && cc_run_state(response)->after_result)
            {
                cc_run_state(response)->steered = TRUE;
                ai_cli_stream_turn_over(FALSE);
            }
            return TRUE;
        }

        if (msg_obj != NULL)
        {
            const gchar *feedback = NULL;

            /*
             * Tool results are a boundary in the turn's text (ai-glib
             * #23).  The "Stop hook feedback:" a blocking Stop hook sends
             * is not: the CLI goes on with the turn the model had ended,
             * and what it says next -- often "ok", the whole of "result"
             * -- joins the answer's block, so the answer is neither lost
             * nor followed by an "ok" of its own (clawtilla VENTURE #231).
             * Unless refused drafts are dropped; see cc_turn_note_user().
             */
            if (response != NULL)
                feedback = cc_turn_note_user(cc_run_state(response), obj,
                                             msg_obj,
                                             self->drop_refused_drafts);

            cc_note_turn_line(response, out_events);
            if (feedback != NULL)
                g_ptr_array_add(out_events,
                                ai_event_new_draft_refused(feedback));
            cc_note_tool_outputs(msg_obj, response);
            cc_emit_tool_results(msg_obj, out_events);
        }
    }
    else if (g_strcmp0(type, "stream_event") == 0)
    {
        JsonObject *event = ai_json_get_object(obj, "event");
        const gchar *event_type;

        if (event == NULL)
            return TRUE;

        cc_note_turn_line(response, out_events);

        event_type = ai_json_get_string(event, "type", NULL);

        if (g_strcmp0(event_type, "content_block_start") == 0)
        {
            JsonObject *block = ai_json_get_object(event, "content_block");

            if (block != NULL &&
                g_strcmp0(ai_json_get_string(block, "type", NULL), "tool_use") == 0)
                cc_emit_content_block(block, out_events);
        }
        else if (g_strcmp0(event_type, "content_block_delta") == 0)
        {
            JsonObject *delta = ai_json_get_object(event, "delta");
            const gchar *delta_type;

            if (delta == NULL)
                return TRUE;

            delta_type = ai_json_get_string(delta, "type", NULL);

            if (g_strcmp0(delta_type, "text_delta") == 0)
            {
                const gchar *text = ai_json_get_string(delta, "text", NULL);

                if (text != NULL && text[0] != '\0')
                {
                    CcRunState *state = response != NULL
                        ? cc_run_state(response) : NULL;
                    g_autofree gchar *joined = NULL;

                    /* A block's first words, with one open before it: see
                     * cc_fit_text_events(). */
                    if (state != NULL && state->partial_text->len == 0 &&
                        state->stretch->len > 0 &&
                        ai_json_get_string(obj, "parent_tool_use_id",
                                           NULL) == NULL)
                        joined = g_strconcat("\n\n", text, NULL);

                    g_ptr_array_add(out_events, ai_event_new_text_delta(
                        joined != NULL ? joined : text));
                    if (state != NULL)
                        g_string_append(state->partial_text, text);
                }
            }
            else if (g_strcmp0(delta_type, "thinking_delta") == 0)
            {
                const gchar *text = ai_json_get_string(delta, "thinking", NULL);

                if (text != NULL && text[0] != '\0')
                {
                    g_ptr_array_add(out_events,
                                    ai_event_new_thinking_delta(text));
                    if (response != NULL)
                        g_string_append(
                            cc_run_state(response)->partial_thinking, text);
                }
            }
            else if (g_strcmp0(delta_type, "input_json_delta") == 0)
            {
                const gchar *fragment = ai_json_get_string(delta, "partial_json", NULL);

                if (fragment != NULL && fragment[0] != '\0')
                    g_ptr_array_add(
                        out_events,
                        ai_event_new_tool_input_delta(NULL, fragment));
            }
        }
    }
    else if (g_strcmp0(type, "result") == 0)
    {
        const gchar *result_text = ai_json_get_string(obj, "result", NULL);
        const gchar *session_id = ai_json_get_string(obj, "session_id", NULL);
        g_autoptr(AiUsage) usage = NULL;
        gdouble session_total;
        CcRunState *state;
        g_autoptr(GPtrArray) texts = NULL;

        /* A failed turn: see ai_claude_code_client_parse_json_output(). */
        if (ai_json_get_boolean(obj, "is_error", FALSE))
        {
            ai_cli_client_set_line_error(obj, NULL, error);
            if (response != NULL && cc_run_state(response)->login_ended)
                cc_error_is_login(error);
            return FALSE;
        }

        state = cc_run_state(response);
        state->results++;
        cc_response_set_model(response, state->model, obj);

        /* Store session ID - ONLY if persistence is enabled */
        if (session_id != NULL && session_id[0] != '\0' &&
            ai_cli_client_get_session_persistence(client))
        {
            ai_cli_client_set_session_id(client, session_id);
        }

        /*
         * The turn's text: every stretch it wrote, a block each and in
         * order, with "result" -- which is only the turn's last message
         * -- as the fallback when it wrote none (ai-glib #23).  Taken
         * here, whatever wins below, so the next turn starts afresh.
         */
        texts = cc_turn_take_texts(state, result_text);

        /*
         * structured_output wins when present.  Adding content blocks
         * here also stops stream_run_complete() from flushing the
         * accumulated deltas as a second copy of the same text: the
         * parser assembles this response, not the deltas.
         *
         * A later turn's result is the exception to "only when there is
         * no block yet".  That guard exists so the first result does
         * not duplicate a block something else already added; applied
         * to the second result too it threw away every turn after the
         * first -- the report a background sub-agent's notification
         * produced, the answer to a late steer -- while the reader went
         * on reading them to EOF.  VENTURE #58.  A later turn is
         * appended to the last block as one piece, as it always was.
         */
        if (cc_add_structured_output(response, obj))
        {
            /* The structured value is the answer. */
        }
        else if (state->results > 1)
        {
            g_autofree gchar *joined = cc_turn_join_texts(texts);

            ai_cli_stream_append_turn_text(response, joined);
        }
        else if (ai_response_get_content_blocks(response) == NULL)
        {
            cc_response_add_texts(response, texts);
        }

        /*
         * The boundary.  With background work still open the CLI is not
         * about to exit: it will run another turn when that work is done,
         * and the reader keeps going -- bounded by background-wait-ms.
         */
        state->after_result = TRUE;
        state->steered = FALSE;
        g_string_truncate(state->finished, 0);

        if (g_hash_table_size(state->open_tasks) > 0)
        {
            g_autofree gchar *what = cc_describe_open_tasks(state);

            /* Its process ends with this run, so there is a reader until
             * that work has reported back. */
            ai_cli_stream_release_process();
            ai_cli_stream_await_background(
                g_hash_table_size(state->open_tasks), what);
        }
        else
        {
            ai_cli_stream_await_background(0, NULL);
            ai_cli_stream_turn_over(TRUE);
        }

        /* Update usage and check for context compaction */
        usage = cc_result_usage(obj);
        g_set_str(&self->last_message_id, state->message_id);
        if (usage != NULL)
            ai_usage_set_context(usage, state->context_tokens, -1);
        session_total = ai_json_get_double(obj, "total_cost_usd", -1.0);

        if (usage != NULL)
        {
            /*
             * Added, not set: a later turn of the process reports only its
             * own tokens, and a report after background work of a few
             * hundred stood for the turn of ninety thousand before it.
             */
            ai_cli_response_add_usage(response, usage);
            check_and_emit_compaction(self, state->compact_pre_tokens,
                                      ai_usage_get_input_tokens(usage));
            /* A later turn of the run reports only its own. */
            state->compact_pre_tokens = -1;

            g_ptr_array_add(out_events, ai_event_new_usage(usage, -1));
        }

        if (ai_cli_client_cost_micros(session_total) >= 0)
        {
            self->total_cost = session_total;
            ai_response_set_session_cost_micros(response,
                ai_cli_client_cost_micros(session_total));
        }

        ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);

        /*
         * The turn is over: close stdin so claude exits, unless a steer
         * is still on its way in -- written but not yet echoed.  Claude
         * runs that as a follow-on turn in the same process, and stdin
         * closes once its echo arrives.  With "keep-process" stdin stays
         * open instead, and the run ends here.
         */
        ai_cli_steer_channel_settle(ai_cli_steer_current());
    }

    return TRUE;
}

/*
 * The pre-event contract, kept because callers and tests still use it.
 * A projection of parse_stream_events rather than a second implementation,
 * so the two can never disagree about what a line meant.
 */
static gboolean
ai_claude_code_client_parse_stream_line(
    AiCliClient  *client,
    const gchar  *line,
    AiResponse   *response,
    gchar       **delta_text,
    GError      **error
){
    g_autoptr(GPtrArray) events =
        g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);

    *delta_text = NULL;

    if (!ai_claude_code_client_parse_stream_events(client, line, response,
                                                   events, error))
    {
        return FALSE;
    }

    *delta_text = ai_cli_client_events_to_delta(events);
    return TRUE;
}

/*
 * Destructor — free instance data.
 */
static void
ai_claude_code_client_finalize(GObject *object)
{
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(object);

    g_free(self->sandbox);
    g_free(self->last_tool_summary);
    g_free(self->resume_session_at);
    g_free(self->last_message_id);
    g_free(self->mcp_config_path);
    g_free(self->permission_mode);
    g_free(self->allowed_tools);
    g_free(self->disallowed_tools);
    g_free(self->additional_directories);
    g_free(self->agent);
    g_free(self->agents_json);
    g_free(self->append_system_prompt);
    g_free(self->fallback_model);
    g_free(self->json_schema);
    g_free(self->settings);
    g_free(self->setting_sources);
    g_free(self->tools);
    g_free(self->betas);
    g_free(self->autocompact);
    g_free(self->plugin_dirs);
    g_free(self->plugin_urls);
    g_free(self->debug_filter);
    g_free(self->debug_file);

    /*
     * Last chance to take the two system prompts out of the temporary
     * directory.  Every ordinary path already removed them at the start
     * of the next turn; this is the client that ran one turn and was
     * dropped, which is every short-lived tool built on this library.
     * The unlink is file I/O, so a worker does it and finalize does not
     * wait (VENTURE #322).  A spill placeholder was never a file.
     * clear_prompt_spills() would unlink on this thread.
     */
    if (self->system_prompt_path != NULL &&
        !ai_cli_client_is_spill_word(self->system_prompt_path))
        ai_cli_unlink_in_background(self->system_prompt_path);
    g_clear_pointer(&self->system_prompt_path, g_free);

    if (self->append_system_prompt_path != NULL &&
        !ai_cli_client_is_spill_word(self->append_system_prompt_path))
        ai_cli_unlink_in_background(self->append_system_prompt_path);
    g_clear_pointer(&self->append_system_prompt_path, g_free);

    g_free(self->saved_mcp_config_path);
    G_OBJECT_CLASS(ai_claude_code_client_parent_class)->finalize(object);
}

/*
 * claude-code takes extra MCP servers as a config file named by
 * --mcp-config, so delivery is the existing property.  The interface is
 * a second door onto the same state rather than a parallel path.
 */
static const gchar * const claude_code_endpoint_kinds[] = {
    AI_ENDPOINT_KIND_ENV,
    AI_ENDPOINT_KIND_MCP_CONFIG,
    NULL
};

static gboolean
ai_claude_code_client_endpoint_applied(
    AiCliClient            *client,
    const AiAgentEndpoint  *endpoint,
    GError                **error
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(client);

    (void)error;

    /* Preserve the caller's property across replacement and revocation. */
    if (self->endpoint_config_active)
    {
        ai_claude_code_client_set_mcp_config_path(self, self->saved_mcp_config_path);
        g_clear_pointer(&self->saved_mcp_config_path, g_free);
        self->endpoint_config_active = FALSE;
    }

    if (endpoint != NULL
        && g_strcmp0(endpoint->kind, AI_ENDPOINT_KIND_MCP_CONFIG) == 0)
    {
        self->saved_mcp_config_path = g_strdup(self->mcp_config_path);
        self->endpoint_config_active = TRUE;
        ai_claude_code_client_set_mcp_config_path(self, endpoint->value);
    }

    return TRUE;
}

/*
 * Claude Code reads its login, settings and session store from
 * CLAUDE_CONFIG_DIR, falling back to ~/.claude and ~/.claude.json.
 */
static const gchar * const claude_code_config_dir_env[] = { "CLAUDE_CONFIG_DIR", NULL };

/* What each permission mode is in this CLI's own settings. */
static const AiCliModeRow claude_code_modes[] = {
    { AI_PERMISSION_MODE_SUPERVISED, FALSE, "permission-mode", "manual" },
    { AI_PERMISSION_MODE_ACCEPT_EDITS, FALSE, "permission-mode", "acceptEdits" },
    { AI_PERMISSION_MODE_AUTO, FALSE, "permission-mode", "auto" },
    { AI_PERMISSION_MODE_FULL_ACCESS, TRUE, NULL, NULL },
    { AI_PERMISSION_MODE_PLAN, FALSE, "permission-mode", "plan" },
    { AI_PERMISSION_MODE_DEFAULT, FALSE, NULL, NULL }
};

static void
ai_claude_code_client_class_init(AiClaudeCodeClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    AiCliClientClass *cli_class = AI_CLI_CLIENT_CLASS(klass);

    object_class->finalize     = ai_claude_code_client_finalize;
    object_class->get_property = ai_claude_code_client_get_property;
    object_class->set_property = ai_claude_code_client_set_property;

    /* Override virtual methods */
    ai_cli_client_class_set_modes(cli_class, claude_code_modes, NULL,
        NULL);
    cli_class->get_executable_path = ai_claude_code_client_get_executable_path;
    cli_class->endpoint_applied = ai_claude_code_client_endpoint_applied;
    cli_class->endpoint_kinds = claude_code_endpoint_kinds;
    cli_class->config_dir_env = claude_code_config_dir_env;
    /* Claude Code defers MCP tools behind its own tool search. */
    cli_class->searches_tools = TRUE;
    cli_class->takes_images = TRUE;
    cli_class->can_disable_tools = TRUE;
    /* --tools, --disallowedTools, deny rules and --strict-mcp-config;
     * see emit_tool_access_args(). */
    cli_class->can_confine_tools = TRUE;
    /*
     * --fork-session, with --resume or --continue (Claude Code 2.1.337's
     * --help: "When resuming, create a new session ID instead of reusing
     * the original").  The forked run reports the new id on its init and
     * result lines, which the parsers already record.
     */
    cli_class->fork_support = AI_CLI_FORK_SUPPORT_AT_END;
    cli_class->build_argv = ai_claude_code_client_build_argv;
    cli_class->build_stdin = ai_claude_code_client_build_stdin;
    cli_class->parse_json_output = ai_claude_code_client_parse_json_output;
    cli_class->parse_stream_line = ai_claude_code_client_parse_stream_line;
    cli_class->parse_stream_events = ai_claude_code_client_parse_stream_events;

    /**
     * AiClaudeCodeClient:total-cost:
     *
     * The total cost in USD from the last response.
     */
    properties[PROP_TOTAL_COST] =
        g_param_spec_double("total-cost",
                            "Total Cost",
                            "The total cost in USD from the last response",
                            0.0, G_MAXDOUBLE, 0.0,
                            G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:skip-permissions:
     *
     * Whether to pass --dangerously-skip-permissions to the claude CLI.
     * When enabled, the CLI will not prompt for tool-use approval,
     * allowing fully autonomous operation.
     */
    properties[PROP_SANDBOX] = g_param_spec_string(
        "sandbox", "Sandbox", "Native Bash sandbox: enabled or disabled; NULL inherits settings",
        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    properties[PROP_SKIP_PERMISSIONS] =
        g_param_spec_boolean("skip-permissions",
                             "Skip Permissions",
                             "Whether to pass --dangerously-skip-permissions to the CLI",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /*
     * Path to an extra MCP server config, emitted as `--mcp-config
     * <path>`.  Deliberately additive: without --strict-mcp-config the
     * session keeps whatever servers its workspace .mcp.json already
     * declares and gains these as well, so pointing this at a
     * per-session file cannot clobber a user-authored one.
     */
    properties[PROP_MCP_CONFIG_PATH] =
        g_param_spec_string("mcp-config-path",
                            "MCP Config Path",
                            "Path passed to claude as --mcp-config",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:permission-mode:
     *
     * The CLI's --permission-mode. Grants tool use without the blanket
     * bypass of #AiClaudeCodeClient:skip-permissions -- "acceptEdits" in
     * particular lets the model edit files under the working directory
     * while still refusing everything else.
     *
     * The working directory, not this property, is the boundary that
     * matters: every mode that can write can write anywhere the process
     * can reach. See #AiCliClient:working-directory.
     */
    properties[PROP_PERMISSION_MODE] =
        g_param_spec_string("permission-mode",
                            "Permission Mode",
                            "CLI --permission-mode (acceptEdits, auto, "
                            "bypassPermissions, manual, dontAsk, plan)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:allowed-tools:
     *
     * Comma-separated tool names for --allowedTools, e.g. "Read,Edit,Write".
     * Each becomes its own argv word.
     */
    properties[PROP_ALLOWED_TOOLS] =
        g_param_spec_string("allowed-tools",
                            "Allowed Tools",
                            "Comma-separated tool names for --allowedTools",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:disallowed-tools:
     *
     * Comma-separated tool names for --disallowedTools.
     */
    properties[PROP_DISALLOWED_TOOLS] =
        g_param_spec_string("disallowed-tools",
                            "Disallowed Tools",
                            "Comma-separated tool names for --disallowedTools",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:additional-directories:
     *
     * Comma-separated paths for --add-dir, for trees the model must read
     * that sit outside the working directory.
     */
    properties[PROP_ADDITIONAL_DIRECTORIES] =
        g_param_spec_string("additional-directories",
                            "Additional Directories",
                            "Comma-separated paths for --add-dir",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:agent:
     *
     * The agent to run as, passed as `--agent`. Overrides the `agent`
     * setting for this session only.
     */
    properties[PROP_AGENT] =
        g_param_spec_string("agent", "Agent",
                            "Agent for the session (--agent)", NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:agents-json:
     *
     * A JSON object defining custom subagents, passed as `--agents`, e.g.
     * `{"reviewer": {"description": "Reviews code", "prompt": "..."}}`.
     */
    properties[PROP_AGENTS_JSON] =
        g_param_spec_string("agents-json", "Agents JSON",
                            "JSON object defining custom agents (--agents)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:append-system-prompt:
     *
     * Text appended to the default system prompt, passed as
     * `--append-system-prompt`.
     *
     * Unlike #AiCliClient:system-prompt this adds to the default prompt
     * rather than replacing it, and it is sent on every turn rather than
     * only when a session is created.
     */
    properties[PROP_APPEND_SYSTEM_PROMPT] =
        g_param_spec_string("append-system-prompt", "Append System Prompt",
                            "Text appended to the default system prompt",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:fallback-model:
     *
     * Model(s) to fall back to when the primary is overloaded or
     * unavailable, passed as `--fallback-model`. A comma-separated list is
     * tried in order. Only meaningful in print mode, which is the only
     * mode this client uses.
     */
    properties[PROP_FALLBACK_MODEL] =
        g_param_spec_string("fallback-model", "Fallback Model",
                            "Model(s) to fall back to (--fallback-model)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:json-schema:
     *
     * A JSON Schema the reply must validate against, passed as
     * `--json-schema`. The CLI stores the constrained value in
     * `structured_output` and leaves `result` empty; both parsers
     * serialise that member into the response text.
     */
    properties[PROP_JSON_SCHEMA] =
        g_param_spec_string("json-schema", "JSON Schema",
                            "JSON Schema for structured output",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:settings:
     *
     * A settings JSON file path or JSON string, passed as `--settings`.
     */
    properties[PROP_SETTINGS] =
        g_param_spec_string("settings", "Settings",
                            "Settings file path or JSON string (--settings)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:setting-sources:
     *
     * Comma-separated setting sources to load (user, project, local),
     * passed as `--setting-sources`. Use this to stop a run picking up
     * settings from a repository it does not control.
     */
    properties[PROP_SETTING_SOURCES] =
        g_param_spec_string("setting-sources", "Setting Sources",
                            "Setting sources to load (--setting-sources)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:tools:
     *
     * Comma-separated built-in tool names, passed as `--tools`. This
     * selects which built-ins exist at all, where
     * #AiClaudeCodeClient:allowed-tools decides which of the existing ones
     * may run without approval.
     */
    properties[PROP_TOOLS] =
        g_param_spec_string("tools", "Tools",
                            "Comma-separated built-in tools (--tools)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:betas:
     *
     * Comma-separated beta headers for API requests, passed as `--betas`.
     * API-key users only.
     */
    properties[PROP_BETAS] =
        g_param_spec_string("betas", "Betas",
                            "Comma-separated beta headers (--betas)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:autocompact:
     *
     * Auto-compact window size, passed as `--autocompact`: "auto", or a
     * token count between 100k and 1M.
     *
     * Compaction is what #AiClaudeCodeClient::context-compacted reports
     * after the fact; this is the knob that governs when it happens.
     */
    properties[PROP_AUTOCOMPACT] =
        g_param_spec_string("autocompact", "Autocompact",
                            "Auto-compact window size (--autocompact)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:plugin-dirs:
     *
     * Comma-separated plugin directories or .zip paths for this session,
     * each emitted as its own `--plugin-dir`.
     */
    properties[PROP_PLUGIN_DIRS] =
        g_param_spec_string("plugin-dirs", "Plugin Dirs",
                            "Comma-separated plugin paths (--plugin-dir)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:plugin-urls:
     *
     * Comma-separated plugin .zip URLs for this session, each emitted as
     * its own `--plugin-url`. These are fetched and run, so point them
     * only at sources you trust.
     */
    properties[PROP_PLUGIN_URLS] =
        g_param_spec_string("plugin-urls", "Plugin URLs",
                            "Comma-separated plugin URLs (--plugin-url)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:debug-filter:
     *
     * A category filter for `--debug`, e.g. "api,hooks" or "!1p,!file".
     * Setting this enables debug mode on its own; see
     * #AiClaudeCodeClient:debug for the unfiltered case.
     */
    properties[PROP_DEBUG_FILTER] =
        g_param_spec_string("debug-filter", "Debug Filter",
                            "Category filter for --debug",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:debug-file:
     *
     * Path for claude's own debug log, passed as `--debug-file`. Setting
     * it implicitly enables debug mode. The log goes to this file rather
     * than to stderr, so it does not disturb the parsed output.
     */
    properties[PROP_DEBUG_FILE] =
        g_param_spec_string("debug-file", "Debug File",
                            "Path for claude's debug log (--debug-file)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:max-budget-usd:
     *
     * A ceiling in USD on what this run may spend on API calls, passed as
     * `--max-budget-usd`. Zero, the default, omits the flag.
     *
     * The most direct bound available on an autonomous run: unlike a turn
     * limit it caps the thing that actually costs money.
     */
    properties[PROP_MAX_BUDGET_USD] =
        g_param_spec_double("max-budget-usd", "Max Budget USD",
                            "Spend ceiling in USD (--max-budget-usd)",
                            0.0, G_MAXDOUBLE, 0.0,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:strict-mcp-config:
     *
     * Whether to pass `--strict-mcp-config`, using only the servers from
     * #AiClaudeCodeClient:mcp-config-path and ignoring every other MCP
     * configuration.
     *
     * Without it --mcp-config is additive: the session keeps whatever
     * servers the workspace's own .mcp.json declares and gains these as
     * well.
     */
    properties[PROP_STRICT_MCP_CONFIG] =
        g_param_spec_boolean("strict-mcp-config", "Strict MCP Config",
                             "Use only the servers from --mcp-config",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:disable-slash-commands:
     *
     * Whether to pass `--disable-slash-commands`, disabling all skills.
     */
    properties[PROP_DISABLE_SLASH_COMMANDS] =
        g_param_spec_boolean("disable-slash-commands", "Disable Slash Commands",
                             "Whether to disable all skills",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:include-partial-messages:
     *
     * Whether to pass `--include-partial-messages` when streaming, making
     * claude emit partial chunks as they arrive rather than whole
     * messages. Ignored for non-streaming calls, where claude rejects it.
     */
    properties[PROP_INCLUDE_PARTIAL_MESSAGES] =
        g_param_spec_boolean("include-partial-messages",
                             "Include Partial Messages",
                             "Emit partial chunks while streaming",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:include-hook-events:
     *
     * Whether to pass `--include-hook-events` when streaming, adding hook
     * lifecycle events to the output stream. Ignored for non-streaming
     * calls.
     */
    properties[PROP_INCLUDE_HOOK_EVENTS] =
        g_param_spec_boolean("include-hook-events", "Include Hook Events",
                             "Include hook lifecycle events while streaming",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:forward-subagent-text:
     *
     * Whether to pass `--forward-subagent-text` when streaming, forwarding
     * subagent text and thinking as messages with parent_tool_use_id set.
     * Ignored for non-streaming calls.
     */
    properties[PROP_FORWARD_SUBAGENT_TEXT] =
        g_param_spec_boolean("forward-subagent-text", "Forward Subagent Text",
                             "Forward subagent output while streaming",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:drop-refused-drafts:
     *
     * What becomes of a draft a blocking Stop hook refused.  Off (the
     * default), it stays in the reply and what the model writes next
     * joins it, so "Yellow.", a refusal and "ok" read "Yellow.\n\nok"
     * (clawtilla VENTURE #231).  On, it is dropped: the reply is only
     * what the model writes after the last "Stop hook feedback:", for a
     * hook that refuses a draft so the model writes a better one.  A
     * streamed turn then says so with %AI_EVENT_DRAFT_REFUSED.
     *
     * Since: 0.25.8
     */
    properties[PROP_DROP_REFUSED_DRAFTS] =
        g_param_spec_boolean("drop-refused-drafts", "Drop Refused Drafts",
                             "Leave a draft a Stop hook refused out of the reply",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:exclude-dynamic-system-prompt-sections:
     *
     * Whether to pass `--exclude-dynamic-system-prompt-sections`, moving
     * per-machine sections (cwd, env, memory paths, git status) out of the
     * system prompt and into the first user message.
     *
     * Worth setting for a fleet of identical runs: it is what lets them
     * share a prompt cache rather than each carrying a unique prefix.
     * Only applies with the default system prompt.
     */
    properties[PROP_EXCLUDE_DYNAMIC_SYSTEM_PROMPT_SECTIONS] =
        g_param_spec_boolean("exclude-dynamic-system-prompt-sections",
                             "Exclude Dynamic System Prompt Sections",
                             "Move per-machine sections out of the system prompt",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:debug:
     *
     * Whether to pass `--debug`. #AiClaudeCodeClient:debug-filter narrows
     * it to particular categories and enables it on its own.
     */
    properties[PROP_DEBUG] =
        g_param_spec_boolean("debug", "Debug",
                             "Whether to enable claude's debug mode",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:bare:
     *
     * Whether to pass `--bare`: skip hooks, LSP, plugin sync, auto-memory
     * and CLAUDE.md discovery, and read Anthropic auth strictly from
     * ANTHROPIC_API_KEY.
     *
     * The most predictable way to run: what the session sees is what this
     * client passed, not whatever the host machine happens to have
     * configured.
     */
    properties[PROP_BARE] =
        g_param_spec_boolean("bare", "Bare",
                             "Skip hooks, plugins and auto-discovery (--bare)",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:safe-mode:
     *
     * Whether to pass `--safe-mode`, starting with all customizations
     * (CLAUDE.md, skills, plugins, hooks, MCP servers, commands, agents)
     * disabled. Auth, model selection, built-in tools and permissions
     * still work.
     */
    properties[PROP_SAFE_MODE] =
        g_param_spec_boolean("safe-mode", "Safe Mode",
                             "Start with all customizations disabled",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:continue-session:
     *
     * Whether to pass `--continue`, resuming the most recent conversation
     * in the working directory when no #AiCliClient:session-id is known.
     *
     * An explicit session id wins: the two name different conversations,
     * and silently preferring the wrong one is worse than either. Ignored
     * when #AiCliClient:session-persistence is off, which asks for a fresh
     * conversation every time.
     *
     * #AiCliClient:fork-session applies here as well as to
     * `--resume`.
     */
    properties[PROP_CONTINUE_SESSION] =
        g_param_spec_boolean("continue-session", "Continue Session",
                             "Continue the most recent conversation (--continue)",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:steerable:
     *
     * Whether a streamed turn can be steered (#AiSteerable).
     *
     * When %TRUE, ai_streamable_chat_stream_async() runs claude with
     * `--input-format stream-json --replay-user-messages`, writes the
     * prompt as a JSON user event and keeps stdin open until the `result`
     * line, so ai_steerable_steer_async() can add words to the running
     * turn.  When %FALSE (the default) a streamed turn is exactly what it
     * was before: the prompt as text on stdin, closed at once.  It is
     * opt-in because a stand-in for claude that reads stdin to EOF before
     * answering -- the usual shape of a test double -- would wait forever
     * on an open pipe.  Steering a client with this off is refused with
     * %AI_STEER_ERROR_NOT_STEERABLE.
     */
    properties[PROP_STEERABLE] =
        g_param_spec_boolean("steerable", "Steerable",
                             "Keep stdin open during a streamed turn so it can be steered",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:resume-session-at:
     *
     * The message after which the next fork begins, as the Agent SDK's
     * resumeSessionAt takes it: everything up to and including it is
     * copied, and nothing after it.  Used only together with
     * #AiCliClient:fork-session and a session id, so that no session loses
     * anything by it, and with no effect once that fork was made.  See
     * #AiClaudeCodeClient:last-message-id for where the id comes from.
     *
     * Since: 0.32.0
     */
    properties[PROP_RESUME_SESSION_AT] =
        g_param_spec_string("resume-session-at", "Resume session at",
                            "The message the next fork of the session ends with",
                            NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:last-message-id:
     *
     * The id of the last message of the last turn, or %NULL.
     *
     * Since: 0.32.0
     */
    properties[PROP_LAST_MESSAGE_ID] =
        g_param_spec_string("last-message-id", "Last message",
                            "The id of the last message of the last turn",
                            NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:keep-process:
     *
     * Whether claude stays running between streamed turns, so that a turn
     * does not wait for it to start: a voice call, say, where every
     * sentence is a turn.
     *
     * The turn ends at its `result` line instead of when claude exits, and
     * the next ai_streamable_chat_stream_async() writes its prompt into the
     * same process.  That happens only while everything claude was started
     * with is the same -- model, effort, tools, settings, environment,
     * directory -- and #AiCliClient:session-id is still the conversation
     * the process holds.  Anything else, a turn that is not streamed, a
     * failed or cancelled turn, and one that left background work running
     * start a new process, which resumes the conversation as before.  So
     * does a kept process that has died; the caller sees only a slower
     * turn.
     *
     * claude reads its settings, MCP servers and instruction files when it
     * starts.  After changing one of those in place, call
     * ai_claude_code_client_end_kept_process().
     *
     * Needs #AiCliClient:session-persistence, and does nothing while
     * #AiClaudeCodeClient:max-budget-usd is set.  Off by default, for the
     * reason #AiClaudeCodeClient:steerable gives: stdin stays open.  It
     * does not by itself make a turn steerable.
     *
     * Since: 0.29
     */
    properties[PROP_KEEP_PROCESS] =
        g_param_spec_boolean("keep-process", "Keep Process",
                             "Keep claude running between streamed turns",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiClaudeCodeClient:keep-process-idle-ms:
     *
     * How long a kept process waits for another turn before it is let go,
     * in milliseconds; 0 is no limit.  Read when a turn starts.
     *
     * Since: 0.29
     */
    properties[PROP_KEEP_PROCESS_IDLE_MS] =
        g_param_spec_uint("keep-process-idle-ms", "Keep Process Idle (ms)",
                          "How long a kept process waits for another turn",
                          0, G_MAXINT, CC_KEEP_PROCESS_IDLE_MS,
                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, N_PROPS, properties);

    /**
     * AiClaudeCodeClient::context-compacted:
     * @self: the client that detected compaction
     * @previous_tokens: the input token count before compaction
     * @current_tokens: the input token count after compaction
     *
     * Emitted when the CLI reports that it compacted the context: a
     * `{"type":"system","subtype":"compact_boundary"}` line in the run,
     * reported when the run's result arrives.  @previous_tokens is the
     * line's compact_metadata.pre_tokens, or the previous result's
     * input_tokens when the line gives none (-1 if there was none);
     * @current_tokens is this result's input_tokens.  This fires during
     * both synchronous and streaming chat calls, from within the
     * response parsing path.
     *
     * Before 0.23.1 it was inferred from input_tokens dropping between
     * two results, which happens on most ordinary turns (VENTURE #827).
     */
    cc_signals[SIGNAL_CONTEXT_COMPACTED] =
        g_signal_new("context-compacted",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST,
                     0,
                     NULL, NULL,
                     NULL,
                     G_TYPE_NONE, 2,
                     G_TYPE_INT,
                     G_TYPE_INT);
}

static void
ai_claude_code_client_init(AiClaudeCodeClient *self)
{
    self->total_cost = 0.0;
    self->skip_permissions = FALSE;
    self->last_input_tokens = -1;
    self->keep_process_idle_ms = CC_KEEP_PROCESS_IDLE_MS;

    /* Set default model */
    ai_cli_client_set_model(AI_CLI_CLIENT(self), AI_CLAUDE_CODE_DEFAULT_MODEL);
}

/*
 * AiProvider interface implementation
 */

static AiProviderType
ai_claude_code_client_get_provider_type(AiProvider *provider)
{
    (void)provider;
    return AI_PROVIDER_CLAUDE_CODE;
}

static const gchar *
ai_claude_code_client_get_name(AiProvider *provider)
{
    (void)provider;
    return "Claude Code";
}

static const gchar *
ai_claude_code_client_get_default_model(AiProvider *provider)
{
    (void)provider;
    return AI_CLAUDE_CODE_DEFAULT_MODEL;
}

/*
 * Async chat completion callback data.
 */
typedef struct
{
    AiClaudeCodeClient *client;
    GTask              *task;
    GSubprocess        *subprocess;
    gchar              *stdin_data;
    AiCliForkTurn      *fork_turn;   /* NULL unless this turn forks */
} ChatAsyncData;

static void
chat_async_data_free(ChatAsyncData *data)
{
    /*
     * g_task_return_*() does NOT consume the reference chat_async() took
     * from g_task_new(); the async function owns it until the operation is
     * finished with. The early-error paths unref directly, so only the
     * completion paths -- which hand the task to `data` -- came through
     * here, and every one of them leaked a GTask and its result.
     *
     * Safe against the retry hand-off, which sets data->task to NULL before
     * freeing precisely so the task survives into the second attempt.
     *
     * A fork still held here was never settled as a success, so every
     * failure path settles it as a failure just by freeing.
     */
    if (data->fork_turn != NULL)
        ai_cli_client_fork_turn_end(AI_CLI_CLIENT(data->client),
                                    g_steal_pointer(&data->fork_turn), NULL);
    g_clear_object(&data->task);
    g_clear_object(&data->client);
    g_clear_object(&data->subprocess);
    g_clear_pointer(&data->stdin_data, g_free);
    g_slice_free(ChatAsyncData, data);
}

/*
 * Retry data — used when the AI made tool calls but produced no text.
 * We re-prompt asking for a plain-text summary; if that also fails we
 * fall back to the generic tool_summary string.
 */
typedef struct
{
    AiClaudeCodeClient *client;
    GTask              *task;
    GSubprocess        *subprocess;
    gchar              *tool_summary;
    AiResponse         *original;     /* the turn, which was paid for */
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

    if (!g_subprocess_get_successful(data->subprocess))
        goto fallback;

    if (stdout_data == NULL || stdout_data[0] == '\0')
        goto fallback;

    klass = AI_CLI_CLIENT_GET_CLASS(data->client);
    response = klass->parse_json_output(AI_CLI_CLIENT(data->client),
                                         stdout_data, &error);

    if (response != NULL &&
        ai_response_get_content_blocks(response) != NULL)
    {
        /* Re-prompt succeeded — return the synthesized text */
        /* The turn it sums up was paid for as well. */
        ai_cli_response_add_first_run(response, data->original);
        g_task_return_pointer(data->task, response, g_object_unref);
        retry_async_data_free(data);
        return;
    }

    g_clear_object(&response);

fallback:
    g_clear_error(&error);
    g_debug("claude-code: re-prompt failed, using tool summary as fallback");

    response = ai_cli_response_with_summary(data->original,
                                            data->tool_summary);
    g_task_return_pointer(data->task, response, g_object_unref);
    retry_async_data_free(data);
}

/*
 * The re-prompt's command line: resume the session, same agent,
 * settings, plugins and budget as the turn being retried.  An
 * AiCliArgvBuilder, so it runs on the turn's thread under a spill plan:
 * emit_session_args() may spill --append-system-prompt-file, and that
 * file is written on the preparation's worker (VENTURE #291).
 */
static gchar **
build_retry_argv(
    AiCliClient  *cli,
    gpointer      data,
    gchar       **out_stdin
){
    AiClaudeCodeClient *client = AI_CLAUDE_CODE_CLIENT(cli);
    g_autoptr(GError) err = NULL;
    g_autoptr(GPtrArray) rargs = NULL;
    g_autofree gchar *program = NULL;
    const gchar *model;
    const gchar *sid;

    (void)data;

    model = ai_cli_client_get_model(cli);
    sid   = ai_cli_client_get_session_id(cli);

    rargs = g_ptr_array_new_with_free_func(g_free);
    /*
     * Program token (a placeholder the preparation replaces with the
     * resolved executable -- ollama in Ollama mode, claude otherwise)
     * plus, in Ollama mode, the `launch claude --model <suffix> --`
     * wrapper.
     */
    program = ai_claude_launch_executable_name(model);
    ai_claude_launch_emit_tokens(rargs, model, program);
    g_ptr_array_add(rargs, g_strdup("--print"));
    emit_tool_access_args(client, rargs);
    g_ptr_array_add(rargs, g_strdup("--output-format"));
    g_ptr_array_add(rargs, g_strdup("json"));
    /* claude's own --model is omitted in Ollama mode (see build_argv). */
    if (ai_claude_launch_should_emit_claude_model(model))
    {
        g_ptr_array_add(rargs, g_strdup("--model"));
        g_ptr_array_add(rargs,
            g_strdup(model ? model : AI_CLAUDE_CODE_DEFAULT_MODEL));
    }
    /* Same agent, settings, plugins and budget as the turn being retried. */
    if (!emit_session_args(client, rargs, &err))
    {
        g_warning("claude-code: %s", err->message);
        return NULL;
    }
    g_ptr_array_add(rargs, g_strconcat("--resume=", sid, NULL));
    g_ptr_array_add(rargs, NULL);

    *out_stdin = g_strdup("Provide a concise plain-text summary of what "
                          "you just did. Do NOT use any tools.");

    return (gchar **)g_ptr_array_free(g_steal_pointer(&rargs), FALSE);
}

/*
 * The re-prompt could not be started: answer with the turn itself and
 * the generic tool summary as its text, as when it could not be built.
 */
static void
retry_could_not_start(RetryAsyncData *retry)
{
    g_debug("claude-code: re-prompt could not start, using fallback text");
    g_task_return_pointer(retry->task,
        ai_cli_response_with_summary(retry->original, retry->tool_summary),
        g_object_unref);
    retry_async_data_free(retry);
}

/* Back on the turn's context with the re-prompt's command line: spawn. */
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
    /* Cancelled during lookup: no CLI, no summary fallback. */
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
        g_debug("claude-code: re-prompt: %s",
                err != NULL ? err->message : "no command line");
        retry_could_not_start(retry);
        return;
    }

    g_debug("claude-code: no text in response, re-prompting for summary "
            "(session=%s)",
            ai_cli_client_get_session_id(AI_CLI_CLIENT(retry->client)));

    ai_subprocess_communicate_tail_async(retry->subprocess, stdin_data,
                                         g_task_get_cancellable(retry->task),
                                         on_retry_communicate_complete, retry);
}

/*
 * Attempt to re-prompt Claude for a plain-text summary of its tool work.
 * Returns TRUE if the retry was started (task ownership transferred to
 * the retry callbacks, which answer with @response and the tool summary
 * if the re-prompt cannot be spawned after all), FALSE if it could not
 * start.  Requires an active session ID to resume the conversation.
 *
 * The command line is built here; its files and the executable lookup
 * are done off this thread (VENTURE #291), and the spawn follows in
 * on_retry_prepared().
 */
static gboolean
attempt_text_retry(
    AiClaudeCodeClient *client,
    GTask              *task,
    const gchar        *tool_summary,
    AiResponse         *response
){
    RetryAsyncData *retry;
    const gchar *sid;

    sid = ai_cli_client_get_session_id(AI_CLI_CLIENT(client));

    /* Can only re-prompt if we have a session to resume */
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

/*
 * A failed turn settles its fork -- the original session id back, the
 * fork still asked for -- before the task is answered, so the caller's
 * callback, which can run inside g_task_return_*(), sees what the turn
 * left.  Freeing the data would settle it too, but only afterwards.
 */
static void
fork_turn_failed(ChatAsyncData *data)
{
    if (data->fork_turn != NULL)
        ai_cli_client_fork_turn_end(AI_CLI_CLIENT(data->client),
                                    g_steal_pointer(&data->fork_turn), NULL);
}

/*
 * The rest of an async turn once its output has been read: the exit
 * status, the response, the summary re-prompt.  On the main loop, with
 * the transcript already parsed on a worker.
 *
 * @transcript: (nullable): the run's stdout read, NULL when there was
 *              none or it held no result line
 * @read_error: (nullable): why it could not be read
 * @had_output: whether the run wrote anything to stdout
 */
static void
chat_turn_settle(
    ChatAsyncData *data,
    const gchar   *stderr_data,
    CcTranscript  *transcript,
    GError        *read_error,
    gboolean       had_output
){
    g_autoptr(GError) error = NULL;
    AiResponse *response;

    /*
     * The limit the worker read from the transcript, applied to the
     * client here on the turn's own context: stream-json carries the
     * CLI's assistant lines, so the non-streaming path sees the limit
     * message the stream parser does.  A transcript the worker refused
     * for being a limit with no result line says so in its error.
     */
    if (transcript != NULL)
    {
        data->client->session_limited = transcript->session_limited;
        data->client->session_limit_reset = transcript->session_limit_reset;
    }
    else if (g_error_matches(read_error, AI_ERROR, AI_ERROR_SESSION_LIMIT))
    {
        gint64 reset = 0;

        data->client->session_limited = TRUE;
        data->client->session_limit_reset =
            ai_session_limit_notice_parse(read_error->message, &reset)
            ? reset : 0;
    }

    /*
     * A session limit first, whatever the exit status says.  It is not a
     * failure of this request -- nothing was asked and nothing was billed
     * -- and retrying it before the stated reset cannot succeed, so it
     * must be distinguishable from every other failure before anything
     * upstream decides whether to try again.
     *
     * One string for two audiences (cc_set_session_limit_error()): the
     * sentence a person reads and the notice a supervisor matches,
     * composed at the source.  Re-deriving the reset from the prose
     * silently produced "no reset", because the sentence reads "resets
     * at 18:50" and the time parser expects a clock after "resets".
     */
    if (data->client->session_limited)
    {
        fork_turn_failed(data);
        cc_set_session_limit_error(&error, data->client->session_limit_reset);
        g_task_return_error(data->task, g_steal_pointer(&error));
        chat_async_data_free(data);
        return;
    }

    /* Check exit status */
    if (!g_subprocess_get_successful(data->subprocess))
    {
        gint error_code = AI_ERROR_CLI_EXECUTION;

        /*
         * Claude Code says why a turn failed in its result line on stdout,
         * with stderr empty. The parser's error is that reason.
         */
        if (transcript != NULL)
        {
            g_autoptr(AiResponse) parsed = NULL;

            parsed = cc_response_from_transcript(data->client, transcript,
                                                 &error);
            if (parsed == NULL &&
                (g_error_matches(error, AI_ERROR, AI_ERROR_CLI_EXECUTION) ||
                 g_error_matches(error, AI_ERROR, AI_ERROR_INVALID_API_KEY)))
            {
                /* The CLI's own words, then what the exit and stderr add. */
                ai_cli_client_append_exit_detail(error, data->subprocess,
                                                 stderr_data);
                fork_turn_failed(data);
                g_task_return_error(data->task, g_steal_pointer(&error));
                chat_async_data_free(data);
                return;
            }
            g_clear_error(&error);
        }

        /* Check if this is a context-window-full error */
        if (stderr_data != NULL &&
            (strstr(stderr_data, "context") != NULL ||
             strstr(stderr_data, "window") != NULL ||
             strstr(stderr_data, "tokens") != NULL ||
             strstr(stderr_data, "max_tokens") != NULL ||
             strstr(stderr_data, "maximum tokens") != NULL))
        {
            error_code = AI_ERROR_CONTEXT_LENGTH_EXCEEDED;
        }

        /*
         * "CLI failed (exit N; stderr: <tail>)" -- or "signal N", which
         * asking for an exit status would have turned into a critical.
         */
        fork_turn_failed(data);
        g_task_return_error(data->task,
            ai_cli_client_new_exit_error(data->subprocess, error_code,
                                         stderr_data, NULL));
        chat_async_data_free(data);
        return;
    }

    /* Parse output */
    if (!had_output)
    {
        fork_turn_failed(data);
        g_task_return_new_error(data->task, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
                                "CLI produced no output");
        chat_async_data_free(data);
        return;
    }

    if (transcript == NULL)
    {
        fork_turn_failed(data);
        g_task_return_error(data->task, read_error != NULL
            ? g_error_copy(read_error)
            : g_error_new_literal(AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
                                  "Expected a Claude result JSON object"));
        chat_async_data_free(data);
        return;
    }

    response = cc_response_from_transcript(data->client, transcript, &error);

    if (response == NULL)
    {
        fork_turn_failed(data);
        g_task_return_error(data->task, g_steal_pointer(&error));
        chat_async_data_free(data);
        return;
    }

    /*
     * The turn itself is over, and the fork with it.  Settled before any
     * summary retry: that resumes the copy's id, which is already the
     * client's session id, and never forks again.
     */
    ai_cli_client_fork_turn_end(AI_CLI_CLIENT(data->client),
                                g_steal_pointer(&data->fork_turn), response);

    /*
     * If the AI only made tool calls without synthesizing text, attempt
     * a follow-up prompt asking it to summarize; fall back to the generic
     * tool_summary message if the retry can't start.
     *
     * Not for a turn whose every draft a Stop hook refused: it did write
     * text, and a summary of it, or a line saying there was none, would
     * put words in the reply that the hook never accepted (VENTURE #975).
     */
    if (ai_response_get_content_blocks(response) == NULL &&
        !ai_response_get_stop_hook_capped(response) &&
        data->client->last_tool_summary != NULL)
    {
        if (attempt_text_retry(data->client, data->task,
                                data->client->last_tool_summary,
                                response))
        {
            g_object_unref(response);
            data->task = NULL;   /* retry owns the task now */
            chat_async_data_free(data);
            return;
        }

        /* Retry couldn't start — inject tool_summary as text directly */
        g_debug("claude-code: re-prompt could not start, using fallback text");
        {
            g_autoptr(AiTextContent) tc = ai_text_content_new(
                data->client->last_tool_summary);
            ai_response_add_content_block(response,
                (AiContentBlock *)g_steal_pointer(&tc));
        }
    }

    g_task_return_pointer(data->task, response, g_object_unref);
    chat_async_data_free(data);
}

/*
 * A turn's output on its way to a worker and back: the turn, what the
 * worker reads, and the stderr the settle step still reads.
 */
typedef struct
{
    ChatAsyncData *data;
    gchar         *stderr_data;
    gchar         *stdout_data;
    gboolean       drop_refused_drafts;
} ChatReadData;

/*
 * Worker: parse a turn's stdout.  A stream-json transcript holds every
 * tool result of the turn and can run to megabytes, so it is not parsed
 * on the main loop.  cc_transcript_read() touches nothing but the string.
 */
static void
chat_read_transcript_thread(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    ChatReadData *read = task_data;
    GError *error = NULL;
    CcTranscript *transcript;

    (void)source_object;
    (void)cancellable;

    transcript = cc_transcript_read(read->stdout_data,
                                    read->drop_refused_drafts, &error);
    if (transcript == NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, transcript,
                              (GDestroyNotify)cc_transcript_free);
}

/* Back on the turn's own context with the transcript: settle the turn. */
static void
on_chat_transcript_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ChatReadData *read = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(CcTranscript) transcript = NULL;

    (void)source;

    transcript = g_task_propagate_pointer(G_TASK(result), &error);
    chat_turn_settle(read->data, read->stderr_data, transcript, error, TRUE);

    g_free(read->stderr_data);
    g_free(read->stdout_data);
    g_free(read);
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
    ChatReadData *read;
    GTask *read_task;

    if (!ai_subprocess_communicate_tail_finish(G_SUBPROCESS(source), result,
                                               &stdout_data, &stderr_data, &error))
    {
		/* Cancelling communication closes pipes but does not terminate the child. */
		g_subprocess_force_exit(G_SUBPROCESS(source));
        fork_turn_failed(data);
        g_task_return_error(data->task, g_steal_pointer(&error));
        chat_async_data_free(data);
        return;
    }

    if (stdout_data == NULL || stdout_data[0] == '\0')
    {
        chat_turn_settle(data, stderr_data, NULL, NULL, FALSE);
        return;
    }

    /*
     * Parsed on a worker (ai-glib #23): the callback runs on the
     * context this turn was started from, usually the main loop.  The
     * read task is made here, so its callback comes back to the same
     * context.
     */
    read = g_new0(ChatReadData, 1);
    read->data = data;
    read->stderr_data = g_steal_pointer(&stderr_data);
    read->stdout_data = g_steal_pointer(&stdout_data);
    read->drop_refused_drafts = data->client->drop_refused_drafts;

    read_task = g_task_new(NULL, NULL, on_chat_transcript_read, read);
    g_task_set_source_tag(read_task, on_chat_communicate_complete);
    g_task_set_task_data(read_task, read, NULL);
    g_task_run_in_thread(read_task, chat_read_transcript_thread);
    g_object_unref(read_task);
}

/*
 * Back on the turn's context with argv and stdin, built here and with
 * their files written and the executable found on a worker
 * (VENTURE #291): spawn, and start talking to the CLI.
 */
static void
on_claude_code_chat_prepared(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(source);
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

    /* Spawn subprocess — add STDIN_PIPE if we have stdin data */
    flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;
    if (stdin_data != NULL)
    {
        flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
    }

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

    /*
     * A limit belongs to the run that hit it.
     *
     * Cleared here rather than left standing, because a client is
     * reused: without this the first limit would make every later run
     * report one, including the ones after the reset had passed, and
     * the agent would never be allowed to work again.
     */
    self->session_limited = FALSE;
    self->session_limit_reset = 0;

    /* Set up callback data */
    data = g_slice_new0(ChatAsyncData);
    data->client = g_object_ref(self);
    data->task = task;
    data->subprocess = g_object_ref(subprocess);
    data->stdin_data = stdin_data;  /* ownership transferred */
    data->fork_turn = ai_cli_client_fork_turn_begin(AI_CLI_CLIENT(self));

    /* Start async communication — pipe prompt via stdin */
    ai_subprocess_communicate_tail_async(subprocess, data->stdin_data,
                                        cancellable,
                                        on_chat_communicate_complete, data);
}

static void
ai_claude_code_client_chat_async(
    AiProvider          *provider,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(provider);
    GTask *task;

    (void)tools;  /* Tools not yet supported via CLI */

    task = g_task_new(self, cancellable, callback, user_data);

    /*
     * argv and stdin are built on this thread; the files they name and
     * the executable lookup are done on a worker, and the spawn happens
     * in on_claude_code_chat_prepared(), back on this context (VENTURE #291).
     */
    ai_cli_client_prepare_launch_async(AI_CLI_CLIENT(self), messages,
                                       system_prompt, max_tokens, FALSE,
                                       cancellable, on_claude_code_chat_prepared,
                                       task);
}

static AiResponse *
ai_claude_code_client_chat_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    GError *local_error = NULL;
    AiResponse *response;

    response = g_task_propagate_pointer(G_TASK(result), &local_error);

    if (response == NULL)
    {
        /* A conversation that is gone, as the other two paths report it. */
        ai_cli_limit_reclassify(AI_CLI_CLIENT(provider), &local_error);
        g_propagate_error(error, local_error);
    }

    return response;
}

static void
ai_claude_code_client_list_models_async(
    AiProvider          *provider,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    GTask *task;
    GList *models = NULL;

    (void)cancellable;

    /* Return static list of model aliases, then the pinned Claude 5 IDs */
    task = g_task_new(provider, NULL, callback, user_data);

    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_FABLE));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_OPUS));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_SONNET));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_HAIKU));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_FABLE_5_2));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_FABLE_5_1));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_FABLE_5));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_OPUS_5_6));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_OPUS_5_5));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_OPUS_5));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_SONNET_5_6));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_SONNET_5_5));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_SONNET_5));
    models = g_list_append(models, g_strdup(AI_CLAUDE_CODE_MODEL_HAIKU_5_5));

    g_task_return_pointer(task, models, NULL);
    g_object_unref(task);
}

static GList *
ai_claude_code_client_list_models_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_claude_code_client_provider_init(AiProviderInterface *iface)
{
    iface->get_provider_type = ai_claude_code_client_get_provider_type;
    iface->get_name = ai_claude_code_client_get_name;
    iface->get_default_model = ai_claude_code_client_get_default_model;
    iface->chat_async = ai_claude_code_client_chat_async;
    iface->chat_finish = ai_claude_code_client_chat_finish;
    iface->list_models_async = ai_claude_code_client_list_models_async;
    iface->list_models_finish = ai_claude_code_client_list_models_finish;
}

/*
 * AiStreamable interface implementation
 *
 * The read loop lives in AiCliClient. All this client contributes is the
 * translation from its wire format into events -- the parse_stream_events
 * vfunc above. Spawning, line reading, signal emission, the deadline and
 * the response assembly are shared with every other CLI wrapper.
 */

static void
ai_claude_code_client_chat_stream_async(
    AiStreamable        *streamable,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiClaudeCodeClient *self = AI_CLAUDE_CODE_CLIENT(streamable);

    (void)tools;  /* Tools not yet supported via CLI */

    /*
     * A limit belongs to the run that hit it, streamed or not: cleared
     * here as chat_async clears it, or a reused client reports an old
     * limit from ai_claude_code_client_get_session_limit() for ever.
     */
    self->session_limited = FALSE;
    self->session_limit_reset = 0;

    ai_cli_client_stream_run_async(AI_CLI_CLIENT(streamable), messages,
                                   system_prompt, max_tokens,
                                   cancellable, callback, user_data);
}

static AiResponse *
ai_claude_code_client_chat_stream_finish(
    AiStreamable  *streamable,
    GAsyncResult  *result,
    GError       **error
){
    return ai_cli_client_stream_run_finish(AI_CLI_CLIENT(streamable),
                                           result, error);
}

static void
ai_claude_code_client_streamable_init(AiStreamableInterface *iface)
{
    iface->chat_stream_async = ai_claude_code_client_chat_stream_async;
    iface->chat_stream_finish = ai_claude_code_client_chat_stream_finish;
}

/*
 * AiSteerable: words into a streamed turn.
 *
 * A steer is one more stream-json user event on the open stdin, with a
 * fresh "uuid".  Claude takes it before its next model call and echoes
 * it back (--replay-user-messages), which is the DELIVERED.  Written but
 * never echoed before the run ends is INDETERMINATE; nothing written is
 * REFUSED.  Only a streamed turn is steerable -- chat_async and
 * chat_sync close stdin with the prompt, and a steer finds no turn.
 */
static gchar *
cc_build_steer(
    AiCliClient        *client,
    AiCliSteerChannel  *channel,
    const gchar        *text,
    gchar             **ack_key,
    GError            **error
){
    g_autofree gchar *uuid = g_uuid_string_random();
    gchar *line;

    (void)client;
    (void)channel;
    (void)error;

    line = ai_cli_user_event(NULL, text, uuid);
    *ack_key = g_steal_pointer(&uuid);

    return line;
}

static gchar *
ai_claude_code_client_dup_turn_id(AiSteerable *steerable)
{
    return ai_cli_steer_dup_turn_id(AI_CLI_CLIENT(steerable));
}

static void
ai_claude_code_client_steer_async(
    AiSteerable         *steerable,
    const gchar         *turn_id,
    const gchar         *text,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    if (!AI_CLAUDE_CODE_CLIENT(steerable)->steerable)
    {
        g_autoptr(GTask) task = g_task_new(steerable, cancellable, callback, user_data);

        g_task_set_source_tag(task, ai_cli_steer_async);
        g_task_return_new_error(task, AI_STEER_ERROR, AI_STEER_ERROR_NOT_STEERABLE,
                                "this client's turns are not steerable; set "
                                "AiClaudeCodeClient:steerable before the turn starts");
        return;
    }

    /* No ack timeout: the echo comes when claude reaches its next model
     * call, which can be a long tool run away, and the run's own end
     * answers anything still waiting. */
    ai_cli_steer_async(AI_CLI_CLIENT(steerable), turn_id, text,
                       cc_build_steer, 0, cancellable, callback, user_data);
}

static AiSteerResult
ai_claude_code_client_steer_finish(
    AiSteerable   *steerable,
    GAsyncResult  *result,
    GError       **error
){
    return ai_cli_steer_finish(AI_CLI_CLIENT(steerable), result, error);
}

/* A streamed turn asks, unless it was told to do everything unasked. */
static gboolean
ai_claude_code_client_can_ask(
    AiInteractive     *interactive,
    AiInteractionKind  kind
){
    return !AI_CLAUDE_CODE_CLIENT(interactive)->skip_permissions &&
           kind != AI_INTERACTION_SECRET;
}

static const gchar *
ai_claude_code_client_ask_refusal(AiInteractive *interactive)
{
    (void)interactive;
    return "Everything is allowed, so claude asks nothing.";
}

static void
ai_claude_code_client_interactive_init(AiInteractiveInterface *iface)
{
    iface->can_ask = ai_claude_code_client_can_ask;
    iface->refusal = ai_claude_code_client_ask_refusal;
}

static void
ai_claude_code_client_steerable_init(AiSteerableInterface *iface)
{
    iface->can_steer    = TRUE;
    iface->dup_turn_id  = ai_claude_code_client_dup_turn_id;
    iface->steer_async  = ai_claude_code_client_steer_async;
    iface->steer_finish = ai_claude_code_client_steer_finish;
}

/*
 * Public API
 */

/**
 * ai_claude_code_client_new:
 *
 * Creates a new #AiClaudeCodeClient.
 * The claude CLI must be available in PATH or specified via
 * %CLAUDE_CODE_PATH environment variable.
 *
 * Returns: (transfer full): a new #AiClaudeCodeClient
 */
AiClaudeCodeClient *
ai_claude_code_client_new(void)
{
    g_autoptr(AiClaudeCodeClient) self = g_object_new(AI_TYPE_CLAUDE_CODE_CLIENT, NULL);

    return (AiClaudeCodeClient *)g_steal_pointer(&self);
}

/**
 * ai_claude_code_client_new_with_config:
 * @config: an #AiConfig
 *
 * Creates a new #AiClaudeCodeClient with the specified configuration.
 *
 * Returns: (transfer full): a new #AiClaudeCodeClient
 */
AiClaudeCodeClient *
ai_claude_code_client_new_with_config(AiConfig *config)
{
    g_autoptr(AiClaudeCodeClient) self = g_object_new(AI_TYPE_CLAUDE_CODE_CLIENT,
                                                       "config", config,
                                                       NULL);

    return (AiClaudeCodeClient *)g_steal_pointer(&self);
}

/**
 * ai_claude_code_client_get_total_cost:
 * @self: an #AiClaudeCodeClient
 *
 * Gets the total cost in USD from the last response.
 *
 * Returns: the total cost in USD, or 0.0 if not available
 */
gdouble
ai_claude_code_client_get_total_cost(AiClaudeCodeClient *self)
{
    g_return_val_if_fail(AI_IS_CLAUDE_CODE_CLIENT(self), 0.0);

    return self->total_cost;
}

/**
 * ai_claude_code_client_get_skip_permissions:
 * @self: an #AiClaudeCodeClient
 *
 * Gets whether --dangerously-skip-permissions is enabled.
 *
 * Returns: %TRUE if skip permissions is enabled
 */
gboolean
ai_claude_code_client_get_skip_permissions(AiClaudeCodeClient *self)
{
    g_return_val_if_fail(AI_IS_CLAUDE_CODE_CLIENT(self), FALSE);

    return self->skip_permissions;
}

/**
 * ai_claude_code_client_set_skip_permissions:
 * @self: an #AiClaudeCodeClient
 * @skip: whether to pass --dangerously-skip-permissions
 *
 * Sets whether to pass --dangerously-skip-permissions to the
 * claude CLI. When enabled, the CLI will not prompt for
 * tool-use approval, allowing fully autonomous operation.
 */
void
ai_claude_code_client_set_skip_permissions(
    AiClaudeCodeClient *self,
    gboolean            skip
){
    g_return_if_fail(AI_IS_CLAUDE_CODE_CLIENT(self));

    self->skip_permissions = skip;

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_SKIP_PERMISSIONS]);
}

/**
 * ai_claude_code_client_get_mcp_config_path:
 * @self: an #AiClaudeCodeClient
 *
 * Returns: (transfer none) (nullable): the configured MCP config path
 *
 * Since: 0.2.0
 */
const gchar *
ai_claude_code_client_get_mcp_config_path(AiClaudeCodeClient *self)
{
    g_return_val_if_fail(AI_IS_CLAUDE_CODE_CLIENT(self), NULL);

    return self->mcp_config_path;
}

/**
 * ai_claude_code_client_set_mcp_config_path:
 * @self: an #AiClaudeCodeClient
 * @path: (nullable): path to an MCP server config, or %NULL to clear
 *
 * Makes the client pass `--mcp-config @path` to claude, adding those
 * servers on top of whatever the workspace already configures.
 *
 * Since: 0.2.0
 */
void
ai_claude_code_client_set_mcp_config_path(AiClaudeCodeClient *self,
                                          const gchar        *path)
{
    g_return_if_fail(AI_IS_CLAUDE_CODE_CLIENT(self));

    if (g_strcmp0(self->mcp_config_path, path) == 0)
        return;

    g_free(self->mcp_config_path);
    self->mcp_config_path = g_strdup(path);
    g_object_notify_by_pspec(G_OBJECT(self),
                             properties[PROP_MCP_CONFIG_PATH]);
}

/**
 * ai_claude_code_client_has_kept_process:
 * @self: an #AiClaudeCodeClient
 *
 * Whether a claude process is running and waiting for the next streamed
 * turn; see #AiClaudeCodeClient:keep-process.  %FALSE while a turn is
 * using it.
 *
 * Returns: %TRUE if one is waiting
 *
 * Since: 0.29
 */
gboolean
ai_claude_code_client_has_kept_process(AiClaudeCodeClient *self)
{
    g_return_val_if_fail(AI_IS_CLAUDE_CODE_CLIENT(self), FALSE);

    return ai_cli_client_has_kept_process(AI_CLI_CLIENT(self));
}

/**
 * ai_claude_code_client_end_kept_process:
 * @self: an #AiClaudeCodeClient
 *
 * Ends the process #AiClaudeCodeClient:keep-process is keeping, if there
 * is one, and does not keep the process of a turn that is running now.
 * The next turn starts a new one and resumes the conversation.
 *
 * For when a conversation is over, or a file claude reads as it starts has
 * changed.  Returns at once: claude is told by closing its input, and
 * killed if it has not gone within five seconds.
 *
 * Since: 0.29
 */
void
ai_claude_code_client_end_kept_process(AiClaudeCodeClient *self)
{
    g_return_if_fail(AI_IS_CLAUDE_CODE_CLIENT(self));

    ai_cli_client_end_kept_process(AI_CLI_CLIENT(self));
}
