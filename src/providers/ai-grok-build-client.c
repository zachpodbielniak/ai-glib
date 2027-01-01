/*
 * ai-grok-build-client.c - Grok Build CLI client
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Wraps xAI's `grok` CLI (Grok Build TUI) in headless mode. The prompt is
 * piped on stdin and read back through `--prompt-file /dev/stdin`, which is
 * the C equivalent of the shell's `--prompt-file <(echo ...)`: no temporary
 * file, no ARG_MAX ceiling, and nothing sensitive in the process listing.
 */

#include "config.h"

#include <math.h>
#include <string.h>

#include "providers/ai-grok-build-client.h"
#include "providers/ai-grok-media.h"
#include "providers/ai-grok-home-overlay.h"
#include "providers/ai-grok-build-client-internal.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-subprocess-util.h"
#include "core/ai-cli-limit-private.h"
#include "core/ai-json-util.h"
#include "core/ai-error.h"
#include "core/ai-event.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-result.h"
#include "model/ai-tool-use.h"

/*
 * The prompt source handed to grok. grok accepts any readable path here --
 * a regular file, a process substitution fifo, or this -- and the base CLI
 * pipeline already writes build_stdin()'s output into the child's stdin.
 */
#define GROK_BUILD_PROMPT_FILE "/dev/stdin"

/*
 * Private structure for AiGrokBuildClient.
 */
struct _AiGrokBuildClient
{
    AiCliClient parent_instance;

    gdouble  total_cost;
    gboolean skip_permissions;
    gboolean host_mcp_granted;

    /*
     * Everything below is emitted only when set, so an unconfigured client
     * builds the shortest argv grok will accept.
     */
    gchar   *permission_mode;
    gchar   *allowed_tools;
    gchar   *tools;
    gchar   *disallowed_tools;
    gchar   *sandbox;
    gint     max_turns;          /* 0 means "unset" */
    gchar   *agent;
    gchar   *rules;
    gboolean disable_web_search;
    gboolean verbatim;
    gboolean continue_session;

    /* Cached summary for the re-prompt fallback when the model produces
     * no text (empty "text" with tool use only). */
    gchar   *last_tool_summary;

    /* Temporary GROK_HOME standing in for the user's, so an endpoint can
     * add MCP servers without writing to their home or repository. */
    gchar   *home_overlay;
    gchar   *saved_grok_home;   /* the caller's own GROK_HOME, or NULL */
    gchar   *overlay_home;      /* the home the overlay stands for */
    gchar   *overlay_fragment;   /* the endpoint's TOML, for a rebuild */
    gboolean overlay_isolated;
};

/*
 * Interface implementations forward declarations.
 */
static void ai_grok_build_client_provider_init(AiProviderInterface *iface);
static void ai_grok_build_client_streamable_init(AiStreamableInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiGrokBuildClient, ai_grok_build_client, AI_TYPE_CLI_CLIENT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                              ai_grok_build_client_provider_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE,
                                              ai_grok_build_client_streamable_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_IMAGE_GENERATOR, ai_grok_media_image_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_VIDEO_GENERATOR, ai_grok_media_video_init))

/*
 * Property IDs.
 */
enum
{
    PROP_0,
    PROP_TOTAL_COST,
    PROP_SKIP_PERMISSIONS,
    PROP_PERMISSION_MODE,
    PROP_ALLOWED_TOOLS,
    PROP_TOOLS,
    PROP_DISALLOWED_TOOLS,
    PROP_SANDBOX,
    PROP_MAX_TURNS,
    PROP_AGENT,
    PROP_RULES,
    PROP_DISABLE_WEB_SEARCH,
    PROP_VERBATIM,
    PROP_CONTINUE_SESSION,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
ai_grok_build_client_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(object);

    switch (prop_id)
    {
        case PROP_TOTAL_COST:
            g_value_set_double(value, self->total_cost);
            break;
        case PROP_SKIP_PERMISSIONS:
            g_value_set_boolean(value, self->skip_permissions);
            break;
        case PROP_PERMISSION_MODE:
            g_value_set_string(value, self->permission_mode);
            break;
        case PROP_TOOLS:
            g_value_set_string(value, self->tools);
            break;
        case PROP_ALLOWED_TOOLS:
            g_value_set_string(value, self->allowed_tools);
            break;
        case PROP_DISALLOWED_TOOLS:
            g_value_set_string(value, self->disallowed_tools);
            break;
        case PROP_SANDBOX:
            g_value_set_string(value, self->sandbox);
            break;
        case PROP_MAX_TURNS:
            g_value_set_int(value, self->max_turns);
            break;
        case PROP_AGENT:
            g_value_set_string(value, self->agent);
            break;
        case PROP_RULES:
            g_value_set_string(value, self->rules);
            break;
        case PROP_DISABLE_WEB_SEARCH:
            g_value_set_boolean(value, self->disable_web_search);
            break;
        case PROP_VERBATIM:
            g_value_set_boolean(value, self->verbatim);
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
ai_grok_build_client_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(object);

    switch (prop_id)
    {
        case PROP_SKIP_PERMISSIONS:
            self->skip_permissions = g_value_get_boolean(value);
            break;
        case PROP_PERMISSION_MODE:
            g_free(self->permission_mode);
            self->permission_mode = g_value_dup_string(value);
            break;
        case PROP_TOOLS:
            g_free(self->tools);
            self->tools = g_value_dup_string(value);
            break;
        case PROP_ALLOWED_TOOLS:
            g_free(self->allowed_tools);
            self->allowed_tools = g_value_dup_string(value);
            break;
        case PROP_DISALLOWED_TOOLS:
            g_free(self->disallowed_tools);
            self->disallowed_tools = g_value_dup_string(value);
            break;
        case PROP_SANDBOX:
            g_free(self->sandbox);
            self->sandbox = g_value_dup_string(value);
            break;
        case PROP_MAX_TURNS:
            self->max_turns = g_value_get_int(value);
            break;
        case PROP_AGENT:
            g_free(self->agent);
            self->agent = g_value_dup_string(value);
            break;
        case PROP_RULES:
            g_free(self->rules);
            self->rules = g_value_dup_string(value);
            break;
        case PROP_DISABLE_WEB_SEARCH:
            self->disable_web_search = g_value_get_boolean(value);
            break;
        case PROP_VERBATIM:
            self->verbatim = g_value_get_boolean(value);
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
 * The permission modes the grok CLI accepts. Validated here rather than
 * passed straight through so a typo produces one clear warning instead of a
 * subprocess that exits with the CLI's own usage text.
 */
static const gchar *AI_GROK_BUILD_PERMISSION_MODES[] = {
    "default", "acceptEdits", "auto", "dontAsk", "bypassPermissions", "plan",
    NULL
};

static gboolean
permission_mode_is_valid(const gchar *mode)
{
    gsize i;

    for (i = 0; AI_GROK_BUILD_PERMISSION_MODES[i] != NULL; i++)
    {
        if (g_strcmp0(mode, AI_GROK_BUILD_PERMISSION_MODES[i]) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Map an #AiCliClient:effort-level string onto what grok accepts.
 *
 * grok takes exactly low/medium/high/xhigh. #AiEffortLevel also has "max",
 * which grok rejects -- and rejects in the worst possible way: it prints
 * {"type":"error",...} and still exits 0, so without this mapping the run
 * would look successful and produce nothing. "max" folds onto the highest
 * level grok has; anything else is dropped with a warning.
 *
 * Returns: (nullable): a static string to pass to --reasoning-effort, or
 *   %NULL to omit the flag entirely.
 */
static const gchar *
grok_effort_arg(const gchar *effort)
{
    if (effort == NULL || effort[0] == '\0')
        return NULL;

    if (g_strcmp0(effort, "low") == 0)
        return "low";
    if (g_strcmp0(effort, "medium") == 0)
        return "medium";
    if (g_strcmp0(effort, "high") == 0)
        return "high";
    if (g_strcmp0(effort, "xhigh") == 0)
        return "xhigh";

    /* AI_EFFORT_MAX has no grok equivalent; xhigh is the nearest. */
    if (g_strcmp0(effort, "max") == 0)
        return "xhigh";

    g_message("grok-build: unknown effort level '%s'; omitting "
              "--reasoning-effort. Valid levels: low, medium, high, xhigh",
              effort);

    return NULL;
}

/*
 * Append a comma-separated value as the flag repeated once per item, which
 * is the shape grok's --allow and --deny rules take. Empty items are
 * dropped; an all-empty list emits nothing rather than a dangling flag.
 */
static void
emit_rule_flag(GPtrArray *args, const gchar *flag, const gchar *csv)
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
 * Emit the tool-permission arguments shared by the one-shot and retry argv
 * builders.
 *
 * skip-permissions wins when both are set: the two say different things
 * about the same session and the CLI should not be left to arbitrate. A
 * caller that set a narrow mode and silently got a full bypass is exactly
 * the failure worth surfacing.
 */
static void
emit_permission_args(AiGrokBuildClient *self, GPtrArray *args)
{
    if (ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
    {
        /*
         * No tools (#AiCliClient:tools-disabled).  Two layers, each enough
         * on its own against grok 1.0.106 (checked with a loopback API
         * stub that makes the model call tools anyway):
         *
         * - the tool list is emptied: `--tools todo_write` keeps one
         *   built-in, and `--disallowed-tools` removes it and the two MCP
         *   gateways (search_tool, use_tool) that --tools does not cover,
         *   so the model is offered no tool and a call it makes anyway is
         *   answered "Tool not found";
         * - `--deny '*'` is a permission rule matching every tool, MCP
         *   tools included; it beats --allow rules, --always-approve and
         *   bypassPermissions, and it also stops grok expanding an
         *   `@path` in the prompt into the file.
         *
         * The first layer alone fails open if todo_write is ever renamed
         * (an unknown --tools name restricts nothing); the deny rule
         * does not.  --no-subagents is belt and braces;
         * emit_execution_args() adds --disable-web-search.  No permission
         * mode, --always-approve or --allow is emitted.
         */
        g_ptr_array_add(args, g_strdup("--tools"));
        g_ptr_array_add(args, g_strdup("todo_write"));
        g_ptr_array_add(args, g_strdup("--disallowed-tools"));
        g_ptr_array_add(args, g_strdup("todo_write,search_tool,use_tool"));
        g_ptr_array_add(args, g_strdup("--deny"));
        g_ptr_array_add(args, g_strdup("*"));
        g_ptr_array_add(args, g_strdup("--no-subagents"));
        return;
    }

    if (self->skip_permissions)
    {
        if (self->permission_mode != NULL && self->permission_mode[0] != '\0' &&
            g_strcmp0(self->permission_mode, "bypassPermissions") != 0)
        {
            g_message("grok-build: skip-permissions and permission-mode '%s' "
                      "are both set; using bypassPermissions",
                      self->permission_mode);
        }

        g_ptr_array_add(args, g_strdup("--permission-mode"));
        g_ptr_array_add(args, g_strdup("bypassPermissions"));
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
            g_message("grok-build: unknown permission mode '%s'; omitting "
                      "the flag. Valid modes: default, acceptEdits, auto, "
                      "dontAsk, bypassPermissions, plan",
                      self->permission_mode);
        }
    }

    if (ai_cli_client_confined_internal(AI_CLI_CLIENT(self)))
    {
        /*
         * Confined (#AiCliClient:confine-tools).  Checked against grok
         * 1.0.106 with a stub MCP server and the real model:
         *
         * - `--tools todo_write` leaves todo_write as the only built-in;
         *   the model's tool list was todo_write, search_tool and
         *   use_tool, the last two being the MCP gateways --tools does
         *   not cover, so MCP tools stay reachable.  bash, read, edit and
         *   grep are hidden, not refused.
         * - The deny rules are the second layer, and they hold under
         *   bypassPermissions.  Read and Grep are scoped to paths:
         *   `--deny Read` unscoped also refused search_tool ("deny rule
         *   on read"), which leaves a confined agent unable to find its
         *   own tools.  Read scoped to the root ("/" and "**") did not.
         * - --no-subagents: a subagent is another set of the same tools.
         *
         * The caller's `tools` is ignored -- naming bash there would hand
         * it back -- and its allow and deny rules still apply; a deny
         * rule beats any allow rule.  What grok reads by itself -- MCP
         * servers, hooks and settings of the working directory, MCP
         * servers of the user's -- is left out at spawn, by
         * ai_grok_build_client_spawn().
         */
        static const gchar * const confine_deny[] = {
            "Bash", "Read(/**)", "Edit(/**)", "Grep(/**)", "WebFetch", NULL
        };
        guint i;

        if (self->tools != NULL && self->tools[0] != '\0')
            g_message("grok-build: confine-tools is set; ignoring the "
                      "tools property '%s'", self->tools);
        g_ptr_array_add(args, g_strdup("--tools"));
        g_ptr_array_add(args, g_strdup("todo_write"));
        emit_rule_flag(args, "--allow", self->allowed_tools);
        if (self->host_mcp_granted)
            emit_rule_flag(args, "--allow", "MCPTool(ai_host__*)");
        emit_rule_flag(args, "--deny", self->disallowed_tools);
        for (i = 0; confine_deny[i] != NULL; i++)
        {
            g_ptr_array_add(args, g_strdup("--deny"));
            g_ptr_array_add(args, g_strdup(confine_deny[i]));
        }
        g_ptr_array_add(args, g_strdup("--no-subagents"));
        return;
    }

    if (self->tools != NULL) {
        g_ptr_array_add(args, g_strdup("--tools"));
        g_ptr_array_add(args, g_strdup(self->tools));
    }
    emit_rule_flag(args, "--allow", self->allowed_tools);
    /* Authorize the published parent allowlist even in normal mode. This
     * shared builder also covers resumed and text-synthesis retry turns. */
    if (self->host_mcp_granted)
        emit_rule_flag(args, "--allow", "MCPTool(ai_host__*)");
    emit_rule_flag(args, "--deny", self->disallowed_tools);
}

/*
 * grok waits ten minutes for background work unless told otherwise, takes
 * whole seconds and refuses 0, which is #AiCliClient:background-wait-ms's
 * "no limit".
 */
#define GROK_BUILD_UNLIMITED_WAIT_SECONDS 2147483647

static void
emit_background_wait_args(AiGrokBuildClient *self, GPtrArray *args)
{
    gint wait_ms = ai_cli_client_get_background_wait_ms(AI_CLI_CLIENT(self));
    gint seconds = GROK_BUILD_UNLIMITED_WAIT_SECONDS;

    if (wait_ms > 0)
        seconds = wait_ms / 1000 + (wait_ms % 1000 != 0 ? 1 : 0);

    g_ptr_array_add(args, g_strdup("--background-wait-timeout"));
    g_ptr_array_add(args, g_strdup_printf("%d", seconds));
}

/*
 * Emit the session-independent execution knobs: sandbox profile, turn
 * budget, agent profile, extra rules, and the two booleans.
 */
static void
emit_execution_args(AiGrokBuildClient *self, GPtrArray *args)
{
    if (self->sandbox != NULL && self->sandbox[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--sandbox"));
        g_ptr_array_add(args, g_strdup(self->sandbox));
    }

    if (self->max_turns > 0)
    {
        g_ptr_array_add(args, g_strdup("--max-turns"));
        g_ptr_array_add(args, g_strdup_printf("%d", self->max_turns));
    }

    if (self->agent != NULL && self->agent[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--agent"));
        g_ptr_array_add(args, g_strdup(self->agent));
    }

    if (self->rules != NULL && self->rules[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--rules"));
        g_ptr_array_add(args, g_strdup(self->rules));
    }

    /* Tools off turns web search and fetch off as well; grok refuses a
     * repeated flag, so it is emitted once for either reason. */
    if (self->disable_web_search ||
        ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
    {
        g_ptr_array_add(args, g_strdup("--disable-web-search"));
    }

    /*
     * --verbatim stops grok from reinterpreting the prompt -- a library
     * caller's text that happens to begin with "/" is a prompt, not a slash
     * command. Hence the TRUE default.
     */
    if (self->verbatim)
    {
        g_ptr_array_add(args, g_strdup("--verbatim"));
    }

    emit_background_wait_args(self, args);
}

/*
 * Get the executable path for the grok CLI.
 * Checks the GROK_PATH environment variable first, then falls back to
 * searching PATH for "grok".
 */
static gchar *
ai_grok_build_client_get_executable_path(AiCliClient *client)
{
    const gchar *env_path;

    (void)client;

    env_path = g_getenv("GROK_PATH");
    if (env_path != NULL && env_path[0] != '\0')
    {
        return g_strdup(env_path);
    }

    return g_strdup("grok");
}

/*
 * Build command line arguments for the grok CLI.
 *
 * Non-streaming:
 *   grok --prompt-file /dev/stdin --output-format json --model <model> ...
 * Streaming:
 *   grok --prompt-file /dev/stdin --output-format streaming-messages-json
 *        --include-partial-messages --model <model> ...
 */
gchar **
ai_grok_build_client_build_argv(
    AiCliClient *client,
    GList       *messages,
    const gchar *system_prompt,
    gint         max_tokens,
    gboolean     streaming
){
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(client);
    GPtrArray *args;
    const gchar *model;
    const gchar *session_id;
    const gchar *effort;
    gboolean persist;

    (void)messages;    /* prompt goes via stdin */
    (void)max_tokens;  /* grok has no max tokens flag */

    args = g_ptr_array_new();

    /* Executable placeholder — the caller overwrites it with the
     * resolved path before spawning. */
    g_ptr_array_add(args, g_strdup("grok"));

    /*
     * Prompt source. The prompt itself never enters argv: build_stdin()
     * produces it, the caller pipes it in, and grok reads it back here.
     */
    g_ptr_array_add(args, g_strdup("--prompt-file"));
    g_ptr_array_add(args, g_strdup(GROK_BUILD_PROMPT_FILE));

    /* Output format */
    if (streaming)
    {
        /*
         * streaming-messages-json is the Anthropic Messages wire format;
         * --include-partial-messages is what turns whole messages into
         * per-token text_delta events.
         */
        g_ptr_array_add(args, g_strdup("--output-format"));
        g_ptr_array_add(args, g_strdup("streaming-messages-json"));
        g_ptr_array_add(args, g_strdup("--include-partial-messages"));
    }
    else
    {
        g_ptr_array_add(args, g_strdup("--output-format"));
        g_ptr_array_add(args, g_strdup("json"));
    }

    /* Model */
    model = ai_cli_client_get_model(client);
    if (model == NULL || model[0] == '\0')
        model = AI_GROK_BUILD_DEFAULT_MODEL;
    g_ptr_array_add(args, g_strdup("--model"));
    g_ptr_array_add(args, g_strdup(model));

    /* Tool access: a full bypass, or a permission mode and rule lists. */
    emit_permission_args(self, args);

    /* Sandbox, turn budget, agent profile, extra rules, booleans. */
    emit_execution_args(self, args);

    /* Session management — resolve session_id before the system prompt */
    persist = ai_cli_client_get_session_persistence(client);
    session_id = ai_cli_client_get_session_id(client);
    if (persist && session_id != NULL && session_id[0] != '\0')
    {
        /*
         * Resume an existing session. Do NOT pass the system prompt: the
         * session already carries it from the initial call, and re-sending
         * it wastes tokens and re-injects the whole prompt.
         */
        g_ptr_array_add(args, g_strconcat("--resume=", session_id, NULL));
    }
    else if (persist && self->continue_session)
    {
        /*
         * No id to resume, but the caller asked to pick up where this
         * directory left off. Like --resume, the session already carries
         * its system prompt, so it is not re-sent.
         */
        g_ptr_array_add(args, g_strdup("--continue"));
    }
    else if (system_prompt != NULL && system_prompt[0] != '\0')
    {
        /* New session — prime it with the system prompt. */
        g_ptr_array_add(args, g_strdup("--system-prompt-override"));
        g_ptr_array_add(args, g_strdup(system_prompt));
    }

    /* Reasoning effort */
    effort = grok_effort_arg(ai_cli_client_get_effort_level(client));
    if (effort != NULL)
    {
        g_ptr_array_add(args, g_strdup("--reasoning-effort"));
        g_ptr_array_add(args, g_strdup(effort));
    }

    /* NULL terminate */
    g_ptr_array_add(args, NULL);

    return (gchar **)g_ptr_array_free(args, FALSE);
}

/*
 * Build the prompt to pipe via stdin to the grok CLI, which reads it back
 * through `--prompt-file /dev/stdin`. Piping rather than passing argv
 * avoids the ARG_MAX limit on large conversations.
 */
static gchar *
ai_grok_build_client_build_stdin(
    AiCliClient *client,
    GList       *messages
){
    GString *prompt;
    GList *l;

    prompt = g_string_new("");
    messages = ai_cli_client_messages_for_prompt(client, messages);

    for (l = messages; l != NULL; l = l->next)
    {
        AiMessage *msg = l->data;
        g_autofree gchar *projected = ai_cli_client_project_message(msg);

        if (projected != NULL && projected[0] != '\0')
        {
            if (prompt->len > 0)
            {
                g_string_append(prompt, "\n\n");
            }

            g_string_append(prompt, projected);
        }
    }

    /* Instruct the model to always produce a plain text response */
    /* The turn suffix: the default instruction unless the host
     * set AiCliClient:turn-suffix (see ai-cli-client.h). */
    ai_cli_client_append_turn_suffix(client, prompt);

    return g_string_free(prompt, FALSE);
}

/*
 * Look a string member up under two spellings.
 *
 * grok's --output-format json speaks camelCase ("sessionId", "stopReason")
 * while its NDJSON result line speaks snake_case ("session_id",
 * "stop_reason"). Accepting both lets one parser serve either.
 */
static const gchar *
grok_string_member(
    JsonObject  *obj,
    const gchar *primary,
    const gchar *fallback
){
    const gchar *value;

    value = ai_json_get_string(obj, primary, NULL);
    if (value != NULL)
        return value;

    return ai_json_get_string(obj, fallback, NULL);
}

/*
 * Pull the usage counts out of an object's "usage" member, if it has one
 * shaped the way we expect, and attach them to @response.
 */
static void
grok_apply_usage(JsonObject *obj, AiResponse *response)
{
    JsonObject *usage_obj;
    g_autoptr(AiUsage) usage = NULL;

    usage_obj = ai_json_get_object(obj, "usage");
    if (usage_obj == NULL)
        return;

    usage = ai_usage_new((gint)ai_json_get_int(usage_obj, "input_tokens", 0),
                         (gint)ai_json_get_int(usage_obj, "output_tokens", 0));

    ai_response_set_usage(response, usage);
}

/*
 * grok_cost_micros:
 * @obj: a result object (--output-format json, or the stream's result line)
 * @zero_is_unknown: TRUE for streaming-messages-json
 *
 * The cost grok reports for this invocation, in micro-dollars, or -1.
 *
 * grok's headless documentation (user-guide/14-headless-mode.md, grok
 * 1.0.112) is what decides each rule here:
 *
 * - total_cost_usd covers the invocation -- every turn the run made --
 *   and "summing per-invocation ticks matches the server's usage export".
 *   It is not a session running total as Claude Code's is, so it is the
 *   turn's cost (VENTURE #833, which asked whether it was).
 * - total_cost_usd_ticks is the same figure in exact integer ticks, 10^10
 *   to the dollar; it is preferred when present.
 * - cost_is_partial or usage_is_incomplete true means the figure misses
 *   some calls.  The json format then omits the floats; reading only
 *   them, a figure grok still wrote would be taken as complete.
 * - In streaming-messages-json an unknown cost "falls back to 0", and the
 *   field stays present and 0 when partial, so 0 there is unknown, never
 *   free.
 */
static gint64
grok_cost_micros(JsonObject *obj, gboolean zero_is_unknown)
{
    gdouble ticks;
    gint64 micros;

    if (ai_json_get_boolean(obj, "cost_is_partial", FALSE) ||
        ai_json_get_boolean(obj, "usage_is_incomplete", FALSE))
        return -1;

    ticks = ai_json_get_double(obj, "total_cost_usd_ticks", -1.0);
    if (isfinite(ticks) && ticks >= 0.0)
    {
        /* 10^4 ticks to the micro-dollar; clamped before the cast. */
        if (ticks / 10000.0 >= (gdouble)G_MAXINT64)
            micros = G_MAXINT64;
        else
            micros = (gint64)(ticks / 10000.0 + 0.5);
    }
    else
    {
        micros = ai_cli_client_cost_micros(
            ai_json_get_double(obj, "total_cost_usd", -1.0));
    }

    if (zero_is_unknown && micros == 0)
        return -1;
    return micros;
}

/*
 * Turn an error-shaped object into a GError.
 *
 * Two shapes reach here: the standalone {"type":"error","message":...} grok
 * prints for a rejected argument, and a result line whose "is_error" is
 * true. grok puts that line's reason in "errors", and a turn that ended
 * early may give only its "subtype".
 */
static void
grok_set_error_from_object(JsonObject *obj, GError **error)
{
    ai_cli_client_set_line_error(obj,
                                 grok_string_member(obj, "message", "error"),
                                 error);
}

/*
 * Whether an object reports a failed turn without saying so in "type" or
 * "is_error".  grok's --output-format json carries a failed prompt's
 * reason (an API 403, say) as a top-level "error" -- a string, or an API
 * envelope's object -- and exits 1; a successful run has no "error"
 * member.  Read as a response it was an empty answer, which chat_async
 * returned as a success or re-prompted for a summary (VENTURE #205).
 */
static gboolean
grok_object_carries_error(JsonObject *obj)
{
    const gchar *text;

    if (ai_json_get_object(obj, "error") != NULL)
        return TRUE;

    text = ai_json_get_string(obj, "error", NULL);
    return text != NULL && text[0] != '\0';
}

#define GROK_BUILD_WAIT_RAN_OUT "the wait for background work ran out after "
#define GROK_BUILD_WAIT_RAN_OUT_HINT ". Pass --background-wait-timeout "

/*
 * What a failed result line says of the background work grok stopped
 * waiting for, without its advice on flags the caller never typed -- or
 * NULL when the line has any other error, alone or beside this one.
 */
static gchar *
grok_dup_background_wait_over(JsonObject *obj)
{
    JsonArray *errors = ai_json_get_array(obj, "errors");
    const gchar *reported = grok_string_member(obj, "message", "error");
    const gchar *reason;
    const gchar *hint;

    if (errors == NULL || json_array_get_length(errors) != 1 ||
        (reported != NULL && reported[0] != '\0') ||
        grok_object_carries_error(obj))
        return NULL;

    reason = ai_json_array_get_string(errors, 0, NULL);
    if (reason == NULL || !g_str_has_prefix(reason, GROK_BUILD_WAIT_RAN_OUT))
        return NULL;

    hint = strstr(reason, GROK_BUILD_WAIT_RAN_OUT_HINT);

    return hint != NULL ? g_strndup(reason, hint - reason) : g_strdup(reason);
}

static gboolean
grok_kept_answer_without_background(JsonObject *obj, GPtrArray *out_events)
{
    g_autofree gchar *reason = grok_dup_background_wait_over(obj);

    return reason != NULL &&
           ai_cli_stream_end_without_background(reason, out_events);
}

/*
 * Load @candidate and return the JSON object it carries, or NULL.
 *
 * Three things make this less obvious than it looks:
 *
 *   - an empty document loads successfully with a NULL root, so the root is
 *     what must be checked, not the return value;
 *   - json-glib folds a newline-separated *sequence* of objects into a
 *     single array, which is exactly what NDJSON output parses as -- the
 *     last object in it is the result line, so that is the one to take;
 *   - anything else (a bare scalar, an array of numbers) is not a response.
 */
static JsonObject *
grok_try_parse(JsonParser *parser, const gchar *candidate)
{
    JsonNode *root;
    JsonArray *array;
    guint i;

    if (candidate == NULL || candidate[0] == '\0')
        return NULL;

    if (!json_parser_load_from_data(parser, candidate, -1, NULL))
        return NULL;

    root = json_parser_get_root(parser);
    if (root == NULL)
        return NULL;

    if (JSON_NODE_HOLDS_OBJECT(root))
        return json_node_get_object(root);

    if (!JSON_NODE_HOLDS_ARRAY(root))
        return NULL;

    /* NDJSON: walk back to the last object, which is the result line. */
    array = json_node_get_array(root);
    for (i = json_array_get_length(array); i > 0; i--)
    {
        JsonNode *element = json_array_get_element(array, i - 1);

        if (element != NULL && JSON_NODE_HOLDS_OBJECT(element))
            return json_node_get_object(element);
    }

    return NULL;
}

/*
 * Parse a JSON object out of the CLI's stdout.
 *
 * grok normally prints one pretty-printed object, but it does not promise
 * that is all stdout carries, and an argument error prints a single-line
 * {"type":"error",...} instead -- sometimes with a zero exit status. Three
 * attempts, cheapest first:
 *
 *   1. the whole buffer, which covers both the normal case and NDJSON
 *      (see grok_try_parse for how a sequence collapses to its last
 *      object);
 *   2. the last non-empty line, for output whose earlier lines are not
 *      JSON at all;
 *   3. from the first "{" to the end, which catches a pretty-printed
 *      object preceded by a banner or upgrade notice -- the line-based
 *      attempt cannot help there, because the object spans lines.
 *
 * Anything still unparseable is a parse error naming the problem, not a
 * silent empty response.
 */
static JsonObject *
grok_parse_output_object(
    JsonParser  *parser,
    const gchar *json,
    GError     **error
){
    g_autofree gchar *last_line = NULL;
    g_auto(GStrv) lines = NULL;
    const gchar *brace;
    JsonObject *obj;
    gint i;

    obj = grok_try_parse(parser, json);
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

    obj = grok_try_parse(parser, last_line);
    if (obj != NULL)
        return obj;

    brace = strchr(json, '{');
    if (brace != NULL && brace != json)
    {
        obj = grok_try_parse(parser, brace);
        if (obj != NULL)
            return obj;
    }

    g_set_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
                "Could not parse a JSON object from CLI output");

    return NULL;
}

/*
 * Parse JSON output from the grok CLI.
 *
 * Expected format (--output-format json):
 * {
 *     "text": "response text",
 *     "stopReason": "end_turn",
 *     "sessionId": "uuid",
 *     "usage": {"input_tokens": N, "output_tokens": N, ...},
 *     "total_cost_usd": 0.007
 * }
 *
 * An error instead arrives as {"type":"error","message":"..."} — on stdout,
 * and not always with a non-zero exit status, so it is checked first and
 * independently of how the process exited.
 */
static AiResponse *
ai_grok_build_client_parse_json_output(
    AiCliClient *client,
    const gchar *json,
    GError     **error
){
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(client);
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(AiResponse) response = NULL;
    JsonObject *obj;
    const gchar *type;
    const gchar *text;
    const gchar *session_id;
    const gchar *stop_reason;

    parser = json_parser_new();

    obj = grok_parse_output_object(parser, json, error);
    if (obj == NULL)
    {
        return NULL;
    }

    /*
     * Errors first — they can arrive with a zero exit status, so this check
     * is what stands between a rejected argument and a run that reports
     * success with an empty response.
     *
     * Two shapes: a standalone error object, and a result line flagged with
     * "is_error". The second only appears in the NDJSON stream, but the
     * fallbacks above can land us on one, so both are handled here.
     */
    type = ai_json_get_string(obj, "type", NULL);
    if (g_strcmp0(type, "error") == 0 ||
        ai_json_get_boolean(obj, "is_error", FALSE) ||
        grok_object_carries_error(obj))
    {
        grok_set_error_from_object(obj, error);
        return NULL;
    }

    /* Create response */
    session_id = grok_string_member(obj, "sessionId", "session_id");
    if (session_id == NULL)
        session_id = "";

    response = ai_response_new(session_id, ai_cli_client_get_model(client));

    stop_reason = grok_string_member(obj, "stopReason", "stop_reason");
    if (stop_reason != NULL)
    {
        AiStopReason reason = ai_stop_reason_from_string(stop_reason);

        ai_response_set_stop_reason(response,
            reason != AI_STOP_REASON_NONE ? reason : AI_STOP_REASON_END_TURN);
    }
    else
    {
        ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
    }

    /* Store session ID for continuity — ONLY if persistence is enabled */
    if (session_id[0] != '\0' && ai_cli_client_get_session_persistence(client))
    {
        ai_cli_client_set_session_id(client, session_id);
    }

    /* Response text. "result" is the NDJSON result line's spelling. */
    text = grok_string_member(obj, "text", "result");
    if (text != NULL && text[0] != '\0')
    {
        g_autoptr(AiTextContent) content = ai_text_content_new(text);
        ai_response_add_content_block(response,
            (AiContentBlock *)g_steal_pointer(&content));
    }
    else
    {
        /*
         * Empty text — the model finished on tool calls without a summary.
         * Flag it so the completion callback can re-prompt for one; if that
         * also fails this string is returned as a last resort.
         */
        g_free(self->last_tool_summary);
        self->last_tool_summary = g_strdup(
            "(completed tool operations — no text summary was provided)");
    }

    /* Usage */
    grok_apply_usage(obj, response);

    /*
     * The invocation's cost (see grok_cost_micros()), on the response as
     * the streamed path puts it there: this path used to keep it only in
     * total-cost, so a non-streaming caller saw -1 (VENTURE #833).  A
     * figure that is no cost leaves the last total-cost standing.
     */
    {
        gint64 micros = grok_cost_micros(obj, FALSE);

        if (micros >= 0)
        {
            self->total_cost = (gdouble)micros / 1000000.0;
            ai_response_set_cost_micros(response, micros);
        }
    }

    return (AiResponse *)g_steal_pointer(&response);
}

static gboolean
ai_grok_build_client_parse_stream_line(
    AiCliClient  *client,
    const gchar  *line,
    AiResponse   *response,
    gchar       **delta_text,
    GError      **error
);

/*
 * grok serialises Vec<u8> fields as a JSON array of integers. A node is a
 * byte only when it is a number in 0..255 --- anything else is a different
 * shape, not a truncated one, and the caller must not treat it as text.
 */
static gboolean
grok_json_node_byte(
    JsonNode *node,
    guint8   *out
){
    GType value_type;
    gint64 value;

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
        return FALSE;

    value_type = json_node_get_value_type(node);
    if (value_type == G_TYPE_INT64 || value_type == G_TYPE_INT)
        value = json_node_get_int(node);
    else if (value_type == G_TYPE_DOUBLE)
        value = (gint64)json_node_get_double(node);
    else
        return FALSE;

    if (value < 0 || value > 255)
        return FALSE;

    *out = (guint8)value;
    return TRUE;
}

/* Decode a serde bytes array into UTF-8, or NULL when the array is not bytes. */
static gchar *
grok_bytes_array_to_utf8(JsonArray *array)
{
    guint n;
    guint i;
    g_autoptr(GString) bytes = NULL;

    if (array == NULL)
        return NULL;

    n = json_array_get_length(array);
    bytes = g_string_sized_new(n);
    for (i = 0; i < n; i++)
    {
        guint8 byte;

        if (!grok_json_node_byte(json_array_get_element(array, i), &byte))
            return NULL;
        g_string_append_c(bytes, (gchar)byte);
    }

    return g_utf8_make_valid(bytes->str, bytes->len);
}

/*
 * A grok ToolsToolOutput member is either a string or Vec<u8>. Prefer the
 * string so output_for_prompt wins over the parallel byte array.
 */
static gchar *
grok_flatten_output_member(
    JsonObject  *obj,
    const gchar *member
){
    const gchar *text = ai_json_get_string(obj, member, NULL);

    if (text != NULL)
        return g_strdup(text);

    return grok_bytes_array_to_utf8(ai_json_get_array(obj, member));
}

/*
 * Pull displayable text out of grok's tagged tool envelope:
 *   {"type":"Bash","output":[104,105], "output_for_prompt":"hi"}
 * Nested objects (ReadFile.FileContent.content, ListDir.Content.content)
 * are the same idea for tools whose payload is not a byte array.
 */
static gchar *
grok_flatten_tool_envelope(JsonObject *obj)
{
    gchar *text;
    const gchar *nested_names[] = { "FileContent", "Content", "Result", NULL };
    guint i;

    if (obj == NULL)
        return NULL;

    text = g_strdup(ai_json_get_string(obj, "output_for_prompt", NULL));
    if (text != NULL)
        return text;

    text = grok_flatten_output_member(obj, "output");
    if (text != NULL)
        return text;

    text = grok_flatten_output_member(obj, "stdout");
    if (text != NULL)
        return text;

    text = g_strdup(ai_json_get_string(obj, "text", NULL));
    if (text != NULL)
        return text;

    for (i = 0; nested_names[i] != NULL; i++)
    {
        JsonObject *nested = ai_json_get_object(obj, nested_names[i]);

        text = g_strdup(ai_json_get_string(nested, "content",
            ai_json_get_string(nested, "text", NULL)));
        if (text != NULL)
            return text;
    }

    return NULL;
}

/*
 * Flatten a tool_result `content` node into UTF-8.
 *
 * grok's streaming-messages-json often puts the serde ToolsToolOutput value
 * here --- an object, or a JSON string of that object --- whose `output`
 * field is a byte array. Copying that JSON verbatim is what made the TUI
 * print `[104,101,114,100,114,...]` instead of the command's stdout.
 *
 * Anthropic's shapes still work: a plain string, or an array of `{text}`.
 * A JSON string that is not a grok envelope is left alone, so a tool that
 * genuinely returned `{"temp":72}` is not unwrapped.
 */
static gchar *
grok_tool_result_text(JsonNode *content)
{
    if (content == NULL)
        return g_strdup("");

    if (JSON_NODE_HOLDS_VALUE(content) &&
        json_node_get_value_type(content) == G_TYPE_STRING)
    {
        const gchar *str = json_node_get_string(content);
        gchar *flat = NULL;

        if (str != NULL && str[0] == '{')
        {
            g_autoptr(JsonParser) parser = json_parser_new();

            if (json_parser_load_from_data(parser, str, -1, NULL))
                flat = grok_flatten_tool_envelope(ai_json_root_object(parser));
        }

        if (flat != NULL)
            return flat;

        return g_strdup(str != NULL ? str : "");
    }

    if (JSON_NODE_HOLDS_OBJECT(content))
    {
        gchar *flat = grok_flatten_tool_envelope(json_node_get_object(content));

        return flat != NULL ? flat : g_strdup("");
    }

    if (JSON_NODE_HOLDS_ARRAY(content))
    {
        JsonArray *parts = json_node_get_array(content);
        g_autoptr(GString) text = g_string_new(NULL);
        gchar *bytes;
        guint i;
        guint n = json_array_get_length(parts);

        for (i = 0; i < n; i++)
        {
            const gchar *piece = ai_json_get_string(
                ai_json_array_get_object(parts, i), "text", NULL);

            if (piece != NULL)
                g_string_append(text, piece);
        }

        if (text->len > 0)
            return g_string_free((GString *)g_steal_pointer(&text), FALSE);

        bytes = grok_bytes_array_to_utf8(parts);
        if (bytes != NULL)
            return bytes;

        return g_string_free((GString *)g_steal_pointer(&text), FALSE);
    }

    return g_strdup("");
}

/*
 * Turn one Anthropic tool_use block into an AI_EVENT_TOOL_STARTED.
 *
 * Shared by the content_block_start path, where the input is still empty,
 * and the whole-message path, where it is complete. Both emit for the same
 * id on purpose; consumers key on the id and update.
 */
static void
grok_emit_tool_use_block(
    JsonObject *block,
    GPtrArray  *out_events
){
    const gchar *id;
    const gchar *name;
    JsonNode *input;
    g_autoptr(AiToolUse) tool_use = NULL;

    id = ai_json_get_string(block, "id", NULL);
    name = ai_json_get_string(block, "name", NULL);

    if (name == NULL || name[0] == '\0')
    {
        return;
    }

    input = ai_json_get_node(block, "input");

    tool_use = ai_tool_use_new(id != NULL ? id : "",
                               name,
                               input);

    g_ptr_array_add(out_events, ai_event_new_tool_started(tool_use));
}

/*
 * Parse a single NDJSON line from streaming output into events.
 *
 * With --include-partial-messages grok emits Anthropic-shaped events:
 *   {"type":"stream_event","event":{"type":"content_block_start",
 *    "content_block":{"type":"tool_use","id":..,"name":..}}} -> TOOL_STARTED
 *   {"type":"stream_event","event":{"type":"content_block_delta",
 *    "delta":{"type":"text_delta","text":"..."}}}            -> TEXT_DELTA
 *    "delta":{"type":"thinking_delta","thinking":"..."}      -> THINKING_DELTA
 *    "delta":{"type":"input_json_delta","partial_json":".."} -> TOOL_INPUT_DELTA
 *   {"type":"assistant","message":{...}}                     -> tool_use only
 *   {"type":"result",...}                                    -> USAGE, session
 *
 * The whole-message "assistant" line repeats text already delivered as
 * deltas, so its text is still ignored -- acting on it would double every
 * streamed reply. Its tool_use blocks are not ignored: they are the only
 * place the *complete* arguments appear, since content_block_start carries
 * the name with an empty input and the rest arrives as input_json_delta
 * fragments that are not individually valid JSON. Emitting TOOL_STARTED
 * twice for one id is deliberate and documented -- consumers key on the id
 * and update, so the second one simply fills in what the first could not
 * know yet.
 */
static gboolean
ai_grok_build_client_parse_stream_events(
    AiCliClient  *client,
    const gchar  *line,
    AiResponse   *response,
    GPtrArray    *out_events,
    GError      **error
){
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(client);
    g_autoptr(JsonParser) parser = NULL;
    JsonNode *root;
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

    root = json_parser_get_root(parser);

    /*
     * A bare `null` document parses successfully and yields a NULL root, and
     * JSON_NODE_HOLDS_OBJECT() would dereference it -- a critical, which is
     * fatal under G_DEBUG=fatal-warnings. Subprocess stdout is untrusted, so
     * the NULL check comes first.
     */
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
    {
        return TRUE;
    }

    obj = json_node_get_object(root);
    if (!ai_grok_media_parse_event(client, obj, error))
        return FALSE;
    type = ai_json_get_string(obj, "type", NULL);

    /* An untyped line with an "error" member: see grok_object_carries_error(). */
    if (g_strcmp0(type, "error") == 0 ||
        (type == NULL && grok_object_carries_error(obj)))
    {
        grok_set_error_from_object(obj, error);
        ai_response_set_stop_reason(response, AI_STOP_REASON_ERROR);
        return FALSE;
    }

    if (g_strcmp0(type, "stream_event") == 0)
    {
        JsonObject *event;
        const gchar *event_type;

        event = ai_json_get_object(obj, "event");
        if (event == NULL)
            return TRUE;

        event_type = ai_json_get_string(event, "type", NULL);

        if (g_strcmp0(event_type, "content_block_start") == 0)
        {
            /*
             * A tool call announcing itself. The input is normally an empty
             * object here; the arguments follow as input_json_delta.
             */
            JsonObject *block = ai_json_get_object(event, "content_block");

            if (block != NULL &&
                g_strcmp0(ai_json_get_string(block, "type", NULL), "tool_use") == 0)
            {
                grok_emit_tool_use_block(block, out_events);
            }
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
                    g_ptr_array_add(out_events, ai_event_new_text_delta(text));
            }
            else if (g_strcmp0(delta_type, "thinking_delta") == 0)
            {
                /*
                 * Reasoning used to be dropped here on the grounds that it
                 * is not the answer. That is still true, and is now
                 * expressed by giving it its own kind rather than by
                 * discarding it -- a frontend can collapse what a caller
                 * assembling the answer must exclude.
                 */
                const gchar *text = ai_json_get_string(delta, "thinking", NULL);

                if (text != NULL && text[0] != '\0')
                    g_ptr_array_add(out_events,
                                    ai_event_new_thinking_delta(text));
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
    else if (g_strcmp0(type, "assistant") == 0)
    {
        /*
         * Text here would double the deltas, but the tool_use blocks carry
         * the assembled arguments and appear nowhere else.
         */
        JsonObject *message = ai_json_get_object(obj, "message");
        JsonArray *blocks = ai_json_get_array(message, "content");

        if (blocks != NULL)
        {
            guint n = json_array_get_length(blocks);
            guint i;

            for (i = 0; i < n; i++)
            {
                JsonNode *bn = json_array_get_element(blocks, i);
                JsonObject *b;

                if (bn == NULL || !JSON_NODE_HOLDS_OBJECT(bn))
                    continue;

                b = json_node_get_object(bn);

                if (g_strcmp0(ai_json_get_string(b, "type", NULL), "tool_use") == 0)
                    grok_emit_tool_use_block(b, out_events);
            }
        }
    }
    else if (g_strcmp0(type, "user") == 0)
    {
        /* Anthropic-shaped tool replies carry the command output that the
         * transcript needs; ignoring these leaves every call running forever. */
        JsonArray *blocks = ai_json_get_array(ai_json_get_object(obj, "message"), "content");
        guint i;

        for (i = 0; blocks != NULL && i < json_array_get_length(blocks); i++)
        {
            JsonObject *block = ai_json_array_get_object(blocks, i);
            g_autofree gchar *text = NULL;
            g_autoptr(AiToolResult) result = NULL;

            if (g_strcmp0(ai_json_get_string(block, "type", NULL), "tool_result") != 0)
                continue;

            text = grok_tool_result_text(ai_json_get_node(block, "content"));
            result = ai_tool_result_new(ai_json_get_string(block, "tool_use_id", ""),
                                        text != NULL ? text : "",
                                        ai_json_get_boolean(block, "is_error", FALSE));
            g_ptr_array_add(out_events, ai_event_new_tool_finished(NULL, result));
        }
    }
    else if (g_strcmp0(type, "result") == 0)
    {
        /* Final result with session and usage info */
        const gchar *result_text = grok_string_member(obj, "result", "text");
        const gchar *session_id = grok_string_member(obj, "session_id",
                                                     "sessionId");

        /*
         * A run that failed part-way through still emits a result line, with
         * is_error set and the reason in "result". Reporting it as a normal
         * end-of-turn would hand the caller the failure text as if it were
         * the answer.
         *
         * One such line is not a failed turn: grok answered, then gave up
         * on background work that was still running, and wrote no other
         * result line.
         */
        if (ai_json_get_boolean(obj, "is_error", FALSE) &&
            !grok_kept_answer_without_background(obj, out_events))
        {
            grok_set_error_from_object(obj, error);
            ai_response_set_stop_reason(response, AI_STOP_REASON_ERROR);
            return FALSE;
        }

        /* Store session ID — ONLY if persistence is enabled */
        if (session_id != NULL && session_id[0] != '\0' &&
            ai_cli_client_get_session_persistence(client))
        {
            ai_cli_client_set_session_id(client, session_id);
        }

        /* Add the final text if the deltas never produced any */
        if (result_text != NULL && result_text[0] != '\0' &&
            ai_response_get_content_blocks(response) == NULL)
        {
            g_autoptr(AiTextContent) content = ai_text_content_new(result_text);
            ai_response_add_content_block(response,
                (AiContentBlock *)g_steal_pointer(&content));
        }

        /* Usage */
        grok_apply_usage(obj, response);

        /*
         * Report the counts as an event too. -1 rather than 0 when grok
         * says nothing about cost: zero would read as "this turn was free".
         */
        {
            AiUsage *usage = ai_response_get_usage(response);
            /* This stream writes 0 for an unknown or partial cost. */
            gint64 micros = grok_cost_micros(obj, TRUE);

            g_ptr_array_add(out_events, ai_event_new_usage(usage, micros));

            /* The CLI's own figure is the one that accounts for everything
             * it billed (cache reads included); it is this invocation's. */
            if (micros >= 0)
            {
                self->total_cost = (gdouble)micros / 1000000.0;
                ai_response_set_cost_micros(response, micros);
            }
        }

        /*
         * Prefer the reported stop reason; a truncated turn is not an
         * end_turn, and a caller checking for AI_STOP_REASON_MAX_TOKENS
         * needs to see it.
         */
        {
            const gchar *stop = grok_string_member(obj, "stop_reason",
                                                   "stopReason");
            AiStopReason reason = ai_stop_reason_from_string(stop);

            ai_response_set_stop_reason(response,
                reason != AI_STOP_REASON_NONE ? reason
                                              : AI_STOP_REASON_END_TURN);
        }
    }

    return TRUE;
}

/*
 * Overlay I/O (VENTURE #322).
 *
 * Creating and destroying a GROK_HOME overlay reads and writes a
 * directory.  The worker does that.  The caller, afterwards, is the
 * only one that touches the client's env and the stored path.
 * endpoint_applied() joins the worker so apply still finishes before it
 * returns; the async entry below does not.
 */
typedef struct
{
    gchar *old_overlay;
    gchar *old_home;          /* the home @old_overlay stands for */
    gchar *source_home;       /* the caller's GROK_HOME, to put back */
    gchar *home;              /* the home the new overlay stands for */
    gchar *fragment;          /* path of the endpoint's file, or NULL */
    gchar *fragment_text;     /* what it holds, kept for a rebuild */
    gboolean isolated;        /* leave out the home's own MCP servers */
    gboolean revoke_only;
    gchar *created;
    gboolean host_granted;
} GrokOverlayJob;

static void
grok_overlay_job_free(gpointer data)
{
    GrokOverlayJob *job = data;

    g_free(job->old_overlay);
    g_free(job->old_home);
    g_free(job->source_home);
    g_free(job->home);
    g_free(job->fragment);
    g_free(job->fragment_text);
    g_free(job->created);
    g_free(job);
}

/*
 * The home grok would use if no overlay were installed.  @own is the
 * GROK_HOME the caller set, if any.  The rest comes from what the child
 * inherits, which is not this process's once a base environment is set:
 * an overlay of the wrong home hands grok another account's login.
 */
static gchar *
grok_dup_real_home(AiCliClient *client, const gchar *own)
{
    g_autofree gchar *user_home = NULL;

    if (own == NULL || own[0] == '\0')
        own = ai_cli_client_inherited_env_internal(client, "GROK_HOME");
    if (own != NULL && own[0] != '\0')
        return g_strdup(own);

    user_home = ai_cli_client_dup_home_internal(client);
    return g_build_filename(user_home, ".grok", NULL);
}

static GrokOverlayJob *
grok_overlay_job_new(AiGrokBuildClient *self, const gchar *fragment,
                     gboolean revoke_only)
{
    GrokOverlayJob *job = g_new0(GrokOverlayJob, 1);
    AiCliClient *client = AI_CLI_CLIENT(self);

    job->old_overlay = g_strdup(self->home_overlay);
    job->old_home = g_strdup(self->overlay_home);
    /*
     * While an overlay is installed, GROK_HOME is the overlay.  The
     * next one is built from the home we saved, which is what a revoke
     * restores.
     */
    if (self->home_overlay != NULL)
        job->source_home = g_strdup(self->saved_grok_home);
    else
        job->source_home = g_strdup(ai_cli_client_get_env(client, "GROK_HOME"));
    job->home = grok_dup_real_home(client, job->source_home);
    job->revoke_only = revoke_only;
    job->isolated = ai_cli_client_mcp_isolated_internal(client);
    if (!revoke_only)
        job->fragment = g_strdup(fragment);
    return job;
}

static void
grok_overlay_worker(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    GrokOverlayJob *job = task_data;
    GError *error = NULL;
    gboolean cancelled;

    (void)source_object;

    ai_cli_client_invoke_fs_hook(cancellable);
    cancelled = g_cancellable_set_error_if_cancelled(cancellable, &error);
    /* A directory we already own is removed even when the apply is cancelled. */
    if (job->old_overlay != NULL)
        ai_grok_home_overlay_destroy(job->old_overlay, job->old_home);
    if (cancelled)
    {
        g_task_return_error(task, error);
        return;
    }
    if (job->revoke_only)
    {
        g_task_return_boolean(task, TRUE);
        return;
    }

    if (job->fragment != NULL && job->fragment[0] != '\0')
    {
        if (!g_file_get_contents(job->fragment, &job->fragment_text, NULL,
                                 &error))
        {
            g_task_return_error(task, error);
            return;
        }
        job->host_granted = ai_cli_client_mcp_config_has_host(job->fragment,
                                                              TRUE);
    }
    job->created = ai_grok_home_overlay_create_full(job->home,
                                                    job->fragment_text,
                                                    job->isolated, &error);
    if (job->created == NULL)
    {
        g_task_return_error(task, error);
        return;
    }
    g_task_return_boolean(task, TRUE);
}

/* The previous overlay's directory is already gone.  Restore its env. */
static void
grok_overlay_commit_old(AiGrokBuildClient *self, GrokOverlayJob *job)
{
    AiCliClient *client = AI_CLI_CLIENT(self);

    if (job->old_overlay == NULL)
        return;

    g_clear_pointer(&self->home_overlay, g_free);
    g_clear_pointer(&self->overlay_home, g_free);
    if (self->saved_grok_home != NULL)
        ai_cli_client_set_env(client, "GROK_HOME", self->saved_grok_home);
    else
        ai_cli_client_unset_env(client, "GROK_HOME");
    g_clear_pointer(&self->saved_grok_home, g_free);
}

/* An endpoint was applied or revoked: what a rebuild adds is its text. */
static void
grok_overlay_keep_fragment(AiGrokBuildClient *self, GrokOverlayJob *job)
{
    g_free(self->overlay_fragment);
    self->overlay_fragment = g_strdup(job->fragment_text);
}

static void
grok_overlay_commit_new(AiGrokBuildClient *self, GrokOverlayJob *job)
{
    AiCliClient *client = AI_CLI_CLIENT(self);

    if (job->created == NULL)
        return;

    self->saved_grok_home = g_strdup(job->source_home);
    self->overlay_home = g_strdup(job->home);
    self->home_overlay = g_steal_pointer(&job->created);
    self->overlay_isolated = job->isolated;
    ai_cli_client_set_env(client, "GROK_HOME", self->home_overlay);
    self->host_mcp_granted = job->host_granted;
}

static void
grok_overlay_destroy_thread(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    GPtrArray *paths = task_data;

    (void)source_object;

    ai_cli_client_invoke_fs_hook(cancellable);
    ai_grok_home_overlay_destroy(g_ptr_array_index(paths, 0),
                                 g_ptr_array_index(paths, 1));
    g_task_return_boolean(task, TRUE);
}

static void
grok_overlay_destroy_in_background(
    const gchar *path,
    const gchar *source_home
){
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    GTask *task;

    g_ptr_array_add(paths, g_strdup(path));
    g_ptr_array_add(paths, g_strdup(source_home));

    task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_source_tag(task, grok_overlay_destroy_in_background);
    g_task_set_task_data(task, paths, (GDestroyNotify)g_ptr_array_unref);
    g_task_run_in_thread(task, grok_overlay_destroy_thread);
    g_object_unref(task);
}

/*
 * The overlay a launch needs, whatever was set since the last endpoint
 * was applied: isolated when the client is (confined, or given an
 * exclusive MCP config), and there at all even when no endpoint ever was.
 * The home it stands for is the one the client's environment names now, so
 * an account chosen after the overlay was made is not run without it.
 *
 * On the launching thread, and once per change: a few links and one small
 * file.  FALSE refuses the launch.
 */
static gboolean
grok_overlay_ensure(AiGrokBuildClient *self, GError **error)
{
    AiCliClient *client = AI_CLI_CLIENT(self);
    gboolean isolated = ai_cli_client_mcp_isolated_internal(client);
    const gchar *home = ai_cli_client_get_env(client, "GROK_HOME");
    GrokOverlayJob *job;
    GTask *task;
    gboolean ok;

    if (self->home_overlay == NULL && !isolated)
        return TRUE;
    if (self->home_overlay != NULL && self->overlay_isolated == isolated &&
        g_strcmp0(home, self->home_overlay) == 0)
    {
        /* Ours, but the environment under it may have moved the home. */
        g_autofree gchar *real = grok_dup_real_home(client,
                                                    self->saved_grok_home);

        if (g_strcmp0(real, self->overlay_home) == 0)
            return TRUE;
    }

    if (self->home_overlay != NULL && g_strcmp0(home, self->home_overlay) != 0)
    {
        /* Another account: the old overlay goes with the home it was made
         * from, so a login renewed in it is not saved into the new one. */
        grok_overlay_destroy_in_background(self->home_overlay,
                                           self->overlay_home);
        g_clear_pointer(&self->home_overlay, g_free);
        g_clear_pointer(&self->overlay_home, g_free);
        g_clear_pointer(&self->saved_grok_home, g_free);
    }
    job = grok_overlay_job_new(self, NULL,
                               !isolated && self->overlay_fragment == NULL);
    job->fragment_text = g_strdup(self->overlay_fragment);
    job->host_granted = self->host_mcp_granted;
    task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, job, grok_overlay_job_free);
    g_task_run_in_thread_sync(task, grok_overlay_worker);
    ok = g_task_propagate_boolean(task, error);
    grok_overlay_commit_old(self, job);
    if (ok)
        grok_overlay_commit_new(self, job);
    g_object_unref(task);
    return ok;
}

/*
 * grok, with the overlay the client's settings need.  Isolated, folder
 * trust is also switched on by name, over a config that turned it off, and
 * the MCP servers of ~/.claude.json and Cursor's files are left out: those
 * live in $HOME, which the overlay does not stand for.  Checked against
 * grok 1.0.116 with MCP servers and hooks planted in every one of these
 * places: none was started, and the endpoint's were.
 */
static GSubprocess *
ai_grok_build_client_spawn(
    AiCliClient          *client,
    const gchar * const  *argv,
    GSubprocessFlags      flags,
    GError              **error
){
    g_autoptr(GSubprocessLauncher) launcher = NULL;

    if (!grok_overlay_ensure(AI_GROK_BUILD_CLIENT(client), error))
    {
        g_prefix_error(error, "grok was not started: ");
        return NULL;
    }
    launcher = ai_cli_client_create_launcher(client, flags);
    if (ai_cli_client_mcp_isolated_internal(client))
    {
        g_subprocess_launcher_setenv(launcher, "GROK_FOLDER_TRUST", "1", TRUE);
        g_subprocess_launcher_setenv(launcher, "GROK_CLAUDE_MCPS_ENABLED", "0", TRUE);
        g_subprocess_launcher_setenv(launcher, "GROK_CURSOR_MCPS_ENABLED", "0", TRUE);
    }
    return ai_cli_launcher_spawnv(launcher, argv, error);
}

/*
 * Destructor — free instance data.
 */
static void
ai_grok_build_client_finalize(GObject *object)
{
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(object);

    g_free(self->last_tool_summary);
    g_free(self->permission_mode);
    g_free(self->allowed_tools);
    g_free(self->disallowed_tools);
    g_free(self->tools);
    g_free(self->sandbox);
    g_free(self->agent);
    g_free(self->rules);
    g_free(self->overlay_fragment);

    /*
     * An overlay outliving the client would leak a directory per run.
     * Destroying it is file I/O, so it goes to a worker; finalize does
     * not wait (VENTURE #322).
     */
    if (self->home_overlay != NULL)
    {
        grok_overlay_destroy_in_background(self->home_overlay,
                                           self->overlay_home);
        g_clear_pointer(&self->home_overlay, g_free);
    }

    g_free(self->saved_grok_home);
    g_free(self->overlay_home);
    G_OBJECT_CLASS(ai_grok_build_client_parent_class)->finalize(object);
}

/*
 * grok has no per-invocation flag for extra MCP servers on the code path
 * this client drives.  `grok agent --plugin-dir` exists and is
 * documented as the Agent-SDK injection point, but it lives on the
 * `agent` subcommand, which has no --prompt-file, no --output-format,
 * no --resume and no --permission-mode: it is the ACP transport, a
 * different protocol.  Moving there would discard the argv builder, the
 * session handling and the whole streaming parser in exchange for one
 * flag, so delivery is an overlay GROK_HOME instead.  See
 * ai-grok-home-overlay.c for why that keeps auth and sessions working.
 */
static const gchar * const grok_build_endpoint_kinds[] = {
    AI_ENDPOINT_KIND_ENV,
    AI_ENDPOINT_KIND_MCP_CONFIG_GROK,
    NULL
};

static gboolean
ai_grok_build_client_endpoint_applied(
    AiCliClient            *client,
    const AiAgentEndpoint  *endpoint,
    GError                **error
){
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(client);
    gboolean revoke_only;
    GrokOverlayJob *job;
    GTask *task;
    gboolean ok;

    /*
     * Joins the worker.  apply() is still finished when it returns, which
     * every current caller relies on.  A main loop that must keep
     * dispatching uses ai_grok_build_client_prepare_overlay_async().
     */
    revoke_only = endpoint == NULL
        || g_strcmp0(endpoint->kind, AI_ENDPOINT_KIND_MCP_CONFIG_GROK) != 0;
    self->host_mcp_granted = FALSE;
    job = grok_overlay_job_new(self,
                               revoke_only ? NULL : endpoint->value,
                               revoke_only);
    task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, job, grok_overlay_job_free);
    g_task_run_in_thread_sync(task, grok_overlay_worker);
    ok = g_task_propagate_boolean(task, error);
    grok_overlay_commit_old(self, job);
    if (ok)
        grok_overlay_commit_new(self, job);
    grok_overlay_keep_fragment(self, job);
    g_object_unref(task);
    return ok;
}

void
ai_grok_build_client_prepare_overlay_async(
    AiCliClient         *self,
    const gchar         *fragment_path,
    gboolean             revoke_only,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiGrokBuildClient *client = AI_GROK_BUILD_CLIENT(self);
    GrokOverlayJob *job;
    GTask *task;

    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    job = grok_overlay_job_new(client, fragment_path, revoke_only);
    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, ai_grok_build_client_prepare_overlay_async);
    g_task_set_check_cancellable(task, FALSE);
    g_task_set_task_data(task, job, grok_overlay_job_free);
    g_task_run_in_thread(task, grok_overlay_worker);
    g_object_unref(task);
}

gboolean
ai_grok_build_client_prepare_overlay_finish(
    AiCliClient   *self,
    GAsyncResult  *result,
    GError       **error
){
    AiGrokBuildClient *client = AI_GROK_BUILD_CLIENT(self);
    GrokOverlayJob *job;
    gboolean ok;

    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    job = g_task_get_task_data(G_TASK(result));
    ok = g_task_propagate_boolean(G_TASK(result), error);
    client->host_mcp_granted = FALSE;
    grok_overlay_commit_old(client, job);
    if (ok)
        grok_overlay_commit_new(client, job);
    grok_overlay_keep_fragment(client, job);
    return ok;
}

/* ai_tool_endpoint_consumer_apply_async()'s hook.  Always taken: even a
 * revoke removes an overlay directory. */
static gboolean
grok_build_endpoint_prepare(
    AiCliClient           *self,
    const AiAgentEndpoint *endpoint,
    GCancellable          *cancellable,
    GAsyncReadyCallback    callback,
    gpointer               user_data
){
    gboolean revoke_only = endpoint == NULL
        || g_strcmp0(endpoint->kind, AI_ENDPOINT_KIND_MCP_CONFIG_GROK) != 0;

    ai_grok_build_client_prepare_overlay_async(self,
                                               revoke_only ? NULL : endpoint->value,
                                               revoke_only, cancellable,
                                               callback, user_data);
    return TRUE;
}

/*
 * What grok prints when it is limited, throttled or signed out.  Read out
 * of grok 1.0.77 (50ca579fa996), the binary's strings: the headless
 * prompt-outcome and status texts in crates/codegen/xai-grok-pager
 * (src/headless/prompt_outcome.rs, src/app/dispatch/status.rs) and the
 * login messages in xai_grok_login.  They reach us as the "message" of a
 * {"type":"error"} line or the "result" of an is_error result line:
 *
 *   "You hit your weekly limit."         "You hit your free usage limit."
 *   "Purchase credits to keep using Grok Build"   "run out of credits"
 *   "You've hit the rate limit for your plan."    "Rate limited (...)"
 *   "Not logged in. Run `grok login`."   "...; re-run authentication to
 *   try again"  "HTTP 401 Unauthorized"  "Unauthorized (401) from ..."
 *
 * grok writes "(Retry-After: N)" after a throttled request, which
 * ai_session_limit_parse_reset() reads as N seconds.
 */
static const AiCliLimitPattern grok_build_limit_patterns[] = {
    { AI_ERROR_SESSION_LIMIT, "hit your weekly limit" },
    { AI_ERROR_SESSION_LIMIT, "hit your free usage limit" },
    { AI_ERROR_SESSION_LIMIT, "hit your usage limit" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "out of credits" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "purchase credits" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "status 402" },
    { AI_ERROR_RATE_LIMITED, "hit the rate limit" },
    { AI_ERROR_RATE_LIMITED, "rate limited" },
    { AI_ERROR_RATE_LIMITED, "rate limit exceeded" },
    { AI_ERROR_RATE_LIMITED, "too many requests" },
    { AI_ERROR_RATE_LIMITED, "http 429" },
    { AI_ERROR_INVALID_API_KEY, "not logged in" },
    { AI_ERROR_INVALID_API_KEY, "grok login" },
    { AI_ERROR_INVALID_API_KEY, "not authenticated" },
    { AI_ERROR_INVALID_API_KEY, "re-run authentication" },
    { AI_ERROR_INVALID_API_KEY, "401 unauthorized" },
    { AI_ERROR_INVALID_API_KEY, "unauthorized (401)" },
    { 0, NULL }
};

/*
 * grok keeps its login and config under GROK_HOME, which the MCP overlay
 * already starts from, so an account and an endpoint compose.
 */
static const gchar * const grok_build_config_dir_env[] = { "GROK_HOME", NULL };

/* What each permission mode is in this CLI's own settings. */
static const AiCliModeRow grok_build_modes[] = {
    { AI_PERMISSION_MODE_SUPERVISED, FALSE, "permission-mode", "default" },
    { AI_PERMISSION_MODE_ACCEPT_EDITS, FALSE, "permission-mode", "acceptEdits" },
    { AI_PERMISSION_MODE_AUTO, FALSE, "permission-mode", "auto" },
    { AI_PERMISSION_MODE_FULL_ACCESS, TRUE, NULL, NULL },
    { AI_PERMISSION_MODE_PLAN, FALSE, "permission-mode", "plan" },
    { AI_PERMISSION_MODE_DEFAULT, FALSE, NULL, NULL }
};

static void
ai_grok_build_client_class_init(AiGrokBuildClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    AiCliClientClass *cli_class = AI_CLI_CLIENT_CLASS(klass);

    object_class->finalize     = ai_grok_build_client_finalize;
    object_class->get_property = ai_grok_build_client_get_property;
    object_class->set_property = ai_grok_build_client_set_property;

    /* Override virtual methods */
    ai_cli_client_class_set_modes(cli_class, grok_build_modes, NULL,
        NULL);
    cli_class->get_executable_path = ai_grok_build_client_get_executable_path;
    cli_class->endpoint_applied    = ai_grok_build_client_endpoint_applied;
    ai_cli_client_class_set_endpoint_prepare(cli_class, grok_build_endpoint_prepare,
                                             ai_grok_build_client_prepare_overlay_finish);
    cli_class->endpoint_kinds      = grok_build_endpoint_kinds;
    cli_class->config_dir_env = grok_build_config_dir_env;
    ai_cli_limit_register(G_TYPE_FROM_CLASS(klass), "grok", grok_build_limit_patterns);
    /*
     * grok exposes MCP tools to its model only through two meta-tools,
     * search_tool and use_tool (its bundled MCP guide, "Tool Discovery",
     * in grok 1.0.77), so it searches its catalogue itself.
     */
    cli_class->searches_tools = TRUE;
    /* Tools off is honoured; see emit_permission_args(). */
    cli_class->can_disable_tools = TRUE;
    /* --tools todo_write, deny rules and --no-subagents; see
     * emit_permission_args(). */
    cli_class->can_confine_tools = TRUE;
    cli_class->build_argv          = ai_grok_build_client_build_argv;
    cli_class->build_stdin         = ai_grok_build_client_build_stdin;
    cli_class->spawn               = ai_grok_build_client_spawn;
    cli_class->parse_json_output   = ai_grok_build_client_parse_json_output;
    cli_class->parse_stream_line   = ai_grok_build_client_parse_stream_line;
    cli_class->parse_stream_events = ai_grok_build_client_parse_stream_events;

    /**
     * AiGrokBuildClient:total-cost:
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
     * AiGrokBuildClient:skip-permissions:
     *
     * Whether to run the CLI with `--permission-mode bypassPermissions`.
     * When enabled the CLI never prompts for tool-use approval, allowing
     * fully autonomous operation.
     */
    properties[PROP_SKIP_PERMISSIONS] =
        g_param_spec_boolean("skip-permissions",
                             "Skip Permissions",
                             "Whether to run the CLI with bypassPermissions",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:permission-mode:
     *
     * The CLI's --permission-mode. Grants tool use without the blanket
     * bypass of #AiGrokBuildClient:skip-permissions -- "acceptEdits" in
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
                            "CLI --permission-mode (default, acceptEdits, "
                            "auto, dontAsk, bypassPermissions, plan)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:tools:
     *
     * Comma-separated built-in tools exposed to the agent via --tools.
     * This controls availability; allowed-tools controls permission rules.
     */
    properties[PROP_TOOLS] =
        g_param_spec_string("tools", "Tools", "Built-in tool allowlist (--tools)",
                            NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:allowed-tools:
     *
     * Comma-separated permission rules for --allow. Each becomes its own
     * `--allow <rule>` pair, matching how grok takes repeated rules.
     */
    properties[PROP_ALLOWED_TOOLS] =
        g_param_spec_string("allowed-tools",
                            "Allowed Tools",
                            "Comma-separated permission rules for --allow",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:disallowed-tools:
     *
     * Comma-separated permission rules for --deny.
     */
    properties[PROP_DISALLOWED_TOOLS] =
        g_param_spec_string("disallowed-tools",
                            "Disallowed Tools",
                            "Comma-separated permission rules for --deny",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:sandbox:
     *
     * The sandbox profile passed as --sandbox, bounding filesystem and
     * network access. The profile must already exist in ~/.grok/sandbox.toml
     * or .grok/sandbox.toml -- grok refuses to start on an unknown name
     * rather than running unsandboxed.
     */
    properties[PROP_SANDBOX] =
        g_param_spec_string("sandbox",
                            "Sandbox",
                            "Sandbox profile passed as --sandbox",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:max-turns:
     *
     * Maximum number of agent turns, passed as --max-turns. Zero, the
     * default, leaves the flag off and lets the CLI decide.
     */
    properties[PROP_MAX_TURNS] =
        g_param_spec_int("max-turns",
                         "Max Turns",
                         "Maximum agent turns (--max-turns); 0 to omit",
                         0, G_MAXINT, 0,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:agent:
     *
     * An agent name or definition file path, passed as --agent.
     */
    properties[PROP_AGENT] =
        g_param_spec_string("agent",
                            "Agent",
                            "Agent name or definition path (--agent)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:rules:
     *
     * Extra rules appended to the system prompt, passed as --rules. Unlike
     * #AiCliClient:system-prompt these are additive rather than a
     * replacement, and they survive a --resume.
     */
    properties[PROP_RULES] =
        g_param_spec_string("rules",
                            "Rules",
                            "Extra rules appended to the system prompt",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:disable-web-search:
     *
     * Whether to pass --disable-web-search, removing the web search and
     * web fetch tools from the session.
     */
    properties[PROP_DISABLE_WEB_SEARCH] =
        g_param_spec_boolean("disable-web-search",
                             "Disable Web Search",
                             "Whether to pass --disable-web-search",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:verbatim:
     *
     * Whether to pass --verbatim, sending the prompt exactly as given.
     *
     * Defaults to %TRUE: a library caller's prompt is text, and text that
     * happens to begin with "/" must not be taken for a slash command.
     */
    properties[PROP_VERBATIM] =
        g_param_spec_boolean("verbatim",
                             "Verbatim",
                             "Whether to send the prompt exactly as given",
                             TRUE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiGrokBuildClient:continue-session:
     *
     * Whether to pass `--continue`, resuming the most recent session for
     * the working directory when no #AiCliClient:session-id is known.
     *
     * An explicit session id wins: the two name different sessions, and
     * silently preferring the wrong one is worse than either. Ignored when
     * #AiCliClient:session-persistence is off, which asks for a fresh
     * session every time.
     */
    properties[PROP_CONTINUE_SESSION] =
        g_param_spec_boolean("continue-session",
                             "Continue Session",
                             "Continue the most recent session (--continue)",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_grok_build_client_init(AiGrokBuildClient *self)
{
    self->total_cost = 0.0;
    self->skip_permissions = FALSE;
    self->max_turns = 0;
    self->disable_web_search = FALSE;
    self->verbatim = TRUE;

    /* Set default model */
    ai_cli_client_set_model(AI_CLI_CLIENT(self), AI_GROK_BUILD_DEFAULT_MODEL);

    /*
     * A tool call ends the text block it interrupted.
     *
     * grok executes tools inside the subprocess, so one turn can carry a
     * preamble, the calls, and then the answer.  Those are two things
     * the model wrote and they used to arrive as one content block
     * holding both, concatenated with nothing between them -- the
     * operator read "...before confirming.Yes. Live session..." and
     * asked whether it should have been two messages.
     *
     * Safe for this backend specifically because its deltas carry the
     * whole answer and its "result" line only *back-fills* when the
     * deltas produced nothing: `result_text != NULL && ... &&
     * ai_response_get_content_blocks(response) == NULL`, a few hundred
     * lines up.  So splitting earlier costs that line nothing it was
     * contributing.
     */
    ai_cli_client_set_splits_text_at_tool_use(AI_CLI_CLIENT(self), TRUE);
}

/*
 * The pre-event contract, kept because callers and tests still use it.
 * It is a projection of parse_stream_events, not a second implementation:
 * one parser means the two can never disagree about what a line meant.
 */
static gboolean
ai_grok_build_client_parse_stream_line(
    AiCliClient  *client,
    const gchar  *line,
    AiResponse   *response,
    gchar       **delta_text,
    GError      **error
){
    g_autoptr(GPtrArray) events =
        g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);

    *delta_text = NULL;

    if (!ai_grok_build_client_parse_stream_events(client, line, response,
                                                  events, error))
    {
        return FALSE;
    }

    *delta_text = ai_cli_client_events_to_delta(events);
    return TRUE;
}

/*
 * AiProvider interface implementation
 */

static AiProviderType
ai_grok_build_client_get_provider_type(AiProvider *provider)
{
    (void)provider;
    return AI_PROVIDER_GROK_BUILD;
}

static const gchar *
ai_grok_build_client_get_name(AiProvider *provider)
{
    (void)provider;
    return "Grok Build";
}

static const gchar *
ai_grok_build_client_get_default_model(AiProvider *provider)
{
    (void)provider;
    return AI_GROK_BUILD_DEFAULT_MODEL;
}

/*
 * Async chat completion callback data.
 */
typedef struct
{
    AiGrokBuildClient *client;
    GTask             *task;
    GSubprocess       *subprocess;
    gchar             *stdin_data;
} ChatAsyncData;

static void
chat_async_data_free(ChatAsyncData *data)
{
    /*
     * g_task_return_*() does NOT consume the reference chat_async() took
     * from g_task_new(); the async function owns it until the operation is
     * finished with.
     *
     * Safe against the retry hand-off, which sets data->task to NULL before
     * freeing precisely so the task survives into the second attempt.
     */
    g_clear_object(&data->task);
    g_clear_object(&data->client);
    g_clear_object(&data->subprocess);
    g_clear_pointer(&data->stdin_data, g_free);
    g_slice_free(ChatAsyncData, data);
}

/*
 * Retry data — used when the model made tool calls but produced no text.
 * We re-prompt asking for a plain-text summary; if that also fails we fall
 * back to the generic tool_summary string.
 */
typedef struct
{
    AiGrokBuildClient *client;
    GTask             *task;
    GSubprocess       *subprocess;
    gchar             *tool_summary;
    AiResponse        *original;   /* the turn, which was paid for */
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

    /*
     * Exit status is not consulted here: grok reports some failures as a
     * JSON error object with a zero status, and parse_json_output already
     * turns those into a GError. A non-zero status with parseable output
     * would have produced that error too.
     */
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
    g_debug("grok-build: re-prompt failed, using tool summary as fallback");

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
    AiGrokBuildClient *client = AI_GROK_BUILD_CLIENT(cli);
    g_autoptr(GPtrArray) rargs = NULL;
    const gchar *model;
    const gchar *sid;

    (void)data;

    model = ai_cli_client_get_model(cli);
    sid = ai_cli_client_get_session_id(cli);

    rargs = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rargs, g_strdup("grok"));
    g_ptr_array_add(rargs, g_strdup("--prompt-file"));
    g_ptr_array_add(rargs, g_strdup(GROK_BUILD_PROMPT_FILE));
    g_ptr_array_add(rargs, g_strdup("--output-format"));
    g_ptr_array_add(rargs, g_strdup("json"));
    g_ptr_array_add(rargs, g_strdup("--model"));
    g_ptr_array_add(rargs,
        g_strdup((model != NULL && model[0] != '\0')
                 ? model : AI_GROK_BUILD_DEFAULT_MODEL));
    emit_permission_args(client, rargs);
    emit_execution_args(client, rargs);
    g_ptr_array_add(rargs, g_strconcat("--resume=", sid, NULL));
    g_ptr_array_add(rargs, NULL);

    *out_stdin = g_strdup(
        "Provide a concise plain-text summary of what you just did. "
        "Do NOT use any tools.");

    return (gchar **)g_ptr_array_free(g_steal_pointer(&rargs), FALSE);
}

static void
retry_could_not_start(RetryAsyncData *retry)
{
    g_debug("grok-build: re-prompt could not start, using fallback text");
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
        g_debug("grok-build: re-prompt: %s",
                err != NULL ? err->message : "no command line");
        retry_could_not_start(retry);
        return;
    }

    g_debug("grok-build: no text in response, re-prompting for summary "
            "(session=%s)",
            ai_cli_client_get_session_id(AI_CLI_CLIENT(retry->client)));
    ai_subprocess_communicate_tail_async(retry->subprocess, stdin_data,
                                         g_task_get_cancellable(retry->task),
                                         on_retry_communicate_complete, retry);
}

/*
 * Returns TRUE once preparation is scheduled.  Requires a session to
 * resume.  The lookup runs on the preparation worker (VENTURE #322).
 */
static gboolean
attempt_text_retry(
    AiGrokBuildClient *client,
    GTask             *task,
    const gchar       *tool_summary,
    AiResponse        *response
){
    RetryAsyncData *retry;
    const gchar *sid;

    sid = ai_cli_client_get_session_id(AI_CLI_CLIENT(client));
    if (sid == NULL || sid[0] == '\0')
        return FALSE;

    retry = g_slice_new0(RetryAsyncData);
    retry->client = g_object_ref(client);
    retry->task = task;
    retry->tool_summary = g_strdup(tool_summary);
    retry->original = g_object_ref(response);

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

    /*
     * Parse before judging the exit status. grok reports argument errors as
     * a JSON error object on stdout and still exits 0, and reports others
     * with a non-zero status *and* the same object -- so the parsed message
     * is a better error than the status is in both cases. Only fall back to
     * the status when there is nothing parseable to report.
     */
    if (stdout_data != NULL && stdout_data[0] != '\0')
    {
        klass = AI_CLI_CLIENT_GET_CLASS(data->client);
        response = klass->parse_json_output(AI_CLI_CLIENT(data->client),
                                            stdout_data, &error);

        if (response != NULL)
        {
            /*
             * If the model only made tool calls without synthesizing text,
             * attempt a follow-up prompt asking it to summarize; fall back
             * to the generic tool_summary message if the retry can't start.
             */
            if (ai_response_get_content_blocks(response) == NULL &&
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

                /* Retry couldn't start — inject the summary as text */
                g_debug("grok-build: re-prompt could not start, using "
                          "fallback text");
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

        /*
         * Parsed as an error — report that, not the exit status, and
         * then what the exit and stderr add to it.
         */
        ai_cli_client_append_exit_detail(error, data->subprocess,
                                         stderr_data);
        g_task_return_error(data->task, g_steal_pointer(&error));
        chat_async_data_free(data);
        return;
    }

    /* Nothing on stdout: the exit status and stderr are all we have. */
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
on_grok_build_chat_prepared(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(source);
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

    /* Set up callback data */
    data = g_slice_new0(ChatAsyncData);
    data->client = g_object_ref(self);
    data->task = task;
    data->subprocess = g_object_ref(subprocess);
    data->stdin_data = stdin_data;  /* ownership transferred */

    /* Start async communication — pipe the prompt via stdin */
    ai_subprocess_communicate_tail_async(subprocess, data->stdin_data,
                                        cancellable,
                                        on_chat_communicate_complete, data);
}

static void
ai_grok_build_client_chat_async(
    AiProvider          *provider,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiGrokBuildClient *self = AI_GROK_BUILD_CLIENT(provider);
    GTask *task;

    (void)tools;  /* Tools not yet supported via CLI */

    task = g_task_new(self, cancellable, callback, user_data);

    /*
     * argv and stdin are built on this thread; the files they name and
     * the executable lookup are done on a worker, and the spawn happens
     * in on_grok_build_chat_prepared(), back on this context (VENTURE #291).
     */
    ai_cli_client_prepare_launch_async(AI_CLI_CLIENT(self), messages,
                                       system_prompt, max_tokens, FALSE,
                                       cancellable, on_grok_build_chat_prepared,
                                       task);
}

static AiResponse *
ai_grok_build_client_chat_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    GError *local_error = NULL;
    AiResponse *response;

    response = g_task_propagate_pointer(G_TASK(result), &local_error);
    if (response == NULL)
    {
        /* A usage limit, a 429 or a lapsed login, by grok's own words. */
        ai_cli_limit_reclassify(AI_CLI_CLIENT(provider), &local_error);
        g_propagate_error(error, local_error);
    }
    return response;
}

static void
ai_grok_build_client_list_models_async(
    AiProvider          *provider,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    GTask *task;
    GList *models = NULL;

    (void)cancellable;

    /*
     * Static list. `grok models` is the authoritative answer and needs a
     * network round trip; these are the ids the CLI ships with.
     */
    task = g_task_new(provider, NULL, callback, user_data);

    models = g_list_append(models, g_strdup(AI_GROK_BUILD_MODEL_GROK_4_7));
    models = g_list_append(models,
                           g_strdup(AI_GROK_BUILD_MODEL_GROK_4_7_BUILD_FAST));
    models = g_list_append(models, g_strdup(AI_GROK_BUILD_MODEL_GROK_4_6));
    models = g_list_append(models, g_strdup(AI_GROK_BUILD_MODEL_GROK_4_5));

    g_task_return_pointer(task, models, NULL);
    g_object_unref(task);
}

static GList *
ai_grok_build_client_list_models_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_grok_build_client_provider_init(AiProviderInterface *iface)
{
    iface->get_provider_type = ai_grok_build_client_get_provider_type;
    iface->get_name = ai_grok_build_client_get_name;
    iface->get_default_model = ai_grok_build_client_get_default_model;
    iface->chat_async = ai_grok_build_client_chat_async;
    iface->chat_finish = ai_grok_build_client_chat_finish;
    iface->list_models_async = ai_grok_build_client_list_models_async;
    iface->list_models_finish = ai_grok_build_client_list_models_finish;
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
ai_grok_build_client_chat_stream_async(
    AiStreamable        *streamable,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    (void)tools;  /* Tools not yet supported via CLI */

    ai_cli_client_stream_run_async(AI_CLI_CLIENT(streamable), messages,
                                   system_prompt, max_tokens,
                                   cancellable, callback, user_data);
}

static AiResponse *
ai_grok_build_client_chat_stream_finish(
    AiStreamable  *streamable,
    GAsyncResult  *result,
    GError       **error
){
    return ai_cli_client_stream_run_finish(AI_CLI_CLIENT(streamable),
                                           result, error);
}

static void
ai_grok_build_client_streamable_init(AiStreamableInterface *iface)
{
    iface->chat_stream_async = ai_grok_build_client_chat_stream_async;
    iface->chat_stream_finish = ai_grok_build_client_chat_stream_finish;
}

/*
 * Public API
 */

/**
 * ai_grok_build_client_new:
 *
 * Creates a new #AiGrokBuildClient.
 * The grok CLI must be available in PATH or specified via the
 * %GROK_PATH environment variable.
 *
 * Returns: (transfer full): a new #AiGrokBuildClient
 */
AiGrokBuildClient *
ai_grok_build_client_new(void)
{
    g_autoptr(AiGrokBuildClient) self = g_object_new(AI_TYPE_GROK_BUILD_CLIENT,
                                                     NULL);

    return (AiGrokBuildClient *)g_steal_pointer(&self);
}

/**
 * ai_grok_build_client_new_with_config:
 * @config: an #AiConfig
 *
 * Creates a new #AiGrokBuildClient with the specified configuration.
 *
 * Returns: (transfer full): a new #AiGrokBuildClient
 */
AiGrokBuildClient *
ai_grok_build_client_new_with_config(AiConfig *config)
{
    g_autoptr(AiGrokBuildClient) self = g_object_new(AI_TYPE_GROK_BUILD_CLIENT,
                                                     "config", config,
                                                     NULL);

    return (AiGrokBuildClient *)g_steal_pointer(&self);
}

/**
 * ai_grok_build_client_get_total_cost:
 * @self: an #AiGrokBuildClient
 *
 * Gets the total cost in USD from the last response.
 *
 * Returns: the total cost in USD, or 0.0 if not available
 */
gdouble
ai_grok_build_client_get_total_cost(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), 0.0);

    return self->total_cost;
}

/**
 * ai_grok_build_client_get_skip_permissions:
 * @self: an #AiGrokBuildClient
 *
 * Gets whether the CLI runs with `--permission-mode bypassPermissions`.
 *
 * Returns: %TRUE if skip permissions is enabled
 */
gboolean
ai_grok_build_client_get_skip_permissions(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), FALSE);

    return self->skip_permissions;
}

/**
 * ai_grok_build_client_set_skip_permissions:
 * @self: an #AiGrokBuildClient
 * @skip: whether to bypass tool-use approval
 *
 * Sets whether to run the grok CLI with `--permission-mode
 * bypassPermissions`. When enabled the CLI never prompts for tool-use
 * approval, allowing fully autonomous operation.
 */
void
ai_grok_build_client_set_skip_permissions(
    AiGrokBuildClient *self,
    gboolean           skip
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (self->skip_permissions == skip)
        return;

    self->skip_permissions = skip;

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_SKIP_PERMISSIONS]);
}

/**
 * ai_grok_build_client_get_permission_mode:
 * @self: an #AiGrokBuildClient
 *
 * Returns: (transfer none) (nullable): the configured permission mode
 */
const gchar *
ai_grok_build_client_get_permission_mode(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), NULL);

    return self->permission_mode;
}

/**
 * ai_grok_build_client_set_permission_mode:
 * @self: an #AiGrokBuildClient
 * @mode: (nullable): a grok permission mode, or %NULL to clear
 *
 * Sets the CLI's `--permission-mode`. Valid modes are "default",
 * "acceptEdits", "auto", "dontAsk", "bypassPermissions" and "plan";
 * anything else is dropped with a warning when the argv is built.
 */
void
ai_grok_build_client_set_permission_mode(
    AiGrokBuildClient *self,
    const gchar       *mode
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (g_strcmp0(self->permission_mode, mode) == 0)
        return;

    g_free(self->permission_mode);
    self->permission_mode = g_strdup(mode);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PERMISSION_MODE]);
}

/**
 * ai_grok_build_client_get_allowed_tools:
 * @self: an #AiGrokBuildClient
 *
 * Returns: (transfer none) (nullable): the comma-separated allow rules
 */
const gchar *
ai_grok_build_client_get_allowed_tools(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), NULL);

    return self->allowed_tools;
}

/**
 * ai_grok_build_client_set_allowed_tools:
 * @self: an #AiGrokBuildClient
 * @tools: (nullable): comma-separated permission rules, or %NULL to clear
 *
 * Sets the rules passed as `--allow`. Each comma-separated item becomes
 * its own `--allow <rule>` pair.
 */
void
ai_grok_build_client_set_allowed_tools(
    AiGrokBuildClient *self,
    const gchar       *tools
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (g_strcmp0(self->allowed_tools, tools) == 0)
        return;

    g_free(self->allowed_tools);
    self->allowed_tools = g_strdup(tools);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ALLOWED_TOOLS]);
}

/**
 * ai_grok_build_client_get_disallowed_tools:
 * @self: an #AiGrokBuildClient
 *
 * Returns: (transfer none) (nullable): the comma-separated deny rules
 */
const gchar *
ai_grok_build_client_get_disallowed_tools(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), NULL);

    return self->disallowed_tools;
}

/**
 * ai_grok_build_client_set_disallowed_tools:
 * @self: an #AiGrokBuildClient
 * @tools: (nullable): comma-separated permission rules, or %NULL to clear
 *
 * Sets the rules passed as `--deny`.
 */
void
ai_grok_build_client_set_disallowed_tools(
    AiGrokBuildClient *self,
    const gchar       *tools
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (g_strcmp0(self->disallowed_tools, tools) == 0)
        return;

    g_free(self->disallowed_tools);
    self->disallowed_tools = g_strdup(tools);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_DISALLOWED_TOOLS]);
}

/**
 * ai_grok_build_client_get_sandbox:
 * @self: an #AiGrokBuildClient
 *
 * Returns: (transfer none) (nullable): the configured sandbox profile
 */
const gchar *
ai_grok_build_client_get_sandbox(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), NULL);

    return self->sandbox;
}

/**
 * ai_grok_build_client_set_sandbox:
 * @self: an #AiGrokBuildClient
 * @profile: (nullable): a sandbox profile name, or %NULL to clear
 *
 * Sets the profile passed as `--sandbox`. The profile must already be
 * defined in `~/.grok/sandbox.toml` or `.grok/sandbox.toml` — grok refuses
 * to start on an unknown name rather than running unsandboxed.
 */
void
ai_grok_build_client_set_sandbox(
    AiGrokBuildClient *self,
    const gchar       *profile
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (g_strcmp0(self->sandbox, profile) == 0)
        return;

    g_free(self->sandbox);
    self->sandbox = g_strdup(profile);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_SANDBOX]);
}

/**
 * ai_grok_build_client_get_max_turns:
 * @self: an #AiGrokBuildClient
 *
 * Returns: the configured turn budget, or 0 when unset
 */
gint
ai_grok_build_client_get_max_turns(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), 0);

    return self->max_turns;
}

/**
 * ai_grok_build_client_set_max_turns:
 * @self: an #AiGrokBuildClient
 * @max_turns: the maximum number of agent turns, or 0 to omit the flag
 *
 * Bounds how many turns the agent may take before it must stop.
 */
void
ai_grok_build_client_set_max_turns(
    AiGrokBuildClient *self,
    gint               max_turns
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));
    g_return_if_fail(max_turns >= 0);

    if (self->max_turns == max_turns)
        return;

    self->max_turns = max_turns;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MAX_TURNS]);
}

/**
 * ai_grok_build_client_get_agent:
 * @self: an #AiGrokBuildClient
 *
 * Returns: (transfer none) (nullable): the configured agent
 */
const gchar *
ai_grok_build_client_get_agent(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), NULL);

    return self->agent;
}

/**
 * ai_grok_build_client_set_agent:
 * @self: an #AiGrokBuildClient
 * @agent: (nullable): an agent name or definition path, or %NULL to clear
 *
 * Sets the agent passed as `--agent`.
 */
void
ai_grok_build_client_set_agent(
    AiGrokBuildClient *self,
    const gchar       *agent
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (g_strcmp0(self->agent, agent) == 0)
        return;

    g_free(self->agent);
    self->agent = g_strdup(agent);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_AGENT]);
}

/**
 * ai_grok_build_client_get_rules:
 * @self: an #AiGrokBuildClient
 *
 * Returns: (transfer none) (nullable): the configured extra rules
 */
const gchar *
ai_grok_build_client_get_rules(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), NULL);

    return self->rules;
}

/**
 * ai_grok_build_client_set_rules:
 * @self: an #AiGrokBuildClient
 * @rules: (nullable): extra rules, or %NULL to clear
 *
 * Sets rules appended to the system prompt via `--rules`. Unlike
 * #AiCliClient:system-prompt these are additive rather than a replacement,
 * and they are re-sent when a session is resumed.
 */
void
ai_grok_build_client_set_rules(
    AiGrokBuildClient *self,
    const gchar       *rules
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (g_strcmp0(self->rules, rules) == 0)
        return;

    g_free(self->rules);
    self->rules = g_strdup(rules);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_RULES]);
}

/**
 * ai_grok_build_client_get_disable_web_search:
 * @self: an #AiGrokBuildClient
 *
 * Returns: %TRUE if the web search and fetch tools are disabled
 */
gboolean
ai_grok_build_client_get_disable_web_search(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), FALSE);

    return self->disable_web_search;
}

/**
 * ai_grok_build_client_set_disable_web_search:
 * @self: an #AiGrokBuildClient
 * @disable: whether to remove the web tools
 *
 * Sets whether to pass `--disable-web-search`, removing the web search and
 * web fetch tools from the session.
 */
void
ai_grok_build_client_set_disable_web_search(
    AiGrokBuildClient *self,
    gboolean           disable
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (self->disable_web_search == disable)
        return;

    self->disable_web_search = disable;
    g_object_notify_by_pspec(G_OBJECT(self),
                             properties[PROP_DISABLE_WEB_SEARCH]);
}

/**
 * ai_grok_build_client_get_verbatim:
 * @self: an #AiGrokBuildClient
 *
 * Returns: %TRUE if the prompt is sent exactly as given
 */
gboolean
ai_grok_build_client_get_verbatim(AiGrokBuildClient *self)
{
    g_return_val_if_fail(AI_IS_GROK_BUILD_CLIENT(self), TRUE);

    return self->verbatim;
}

/**
 * ai_grok_build_client_set_verbatim:
 * @self: an #AiGrokBuildClient
 * @verbatim: whether to pass --verbatim
 *
 * Sets whether the prompt is sent exactly as given. Enabled by default:
 * a caller's prompt is text, and text that happens to begin with "/" must
 * not be taken for a slash command.
 */
void
ai_grok_build_client_set_verbatim(
    AiGrokBuildClient *self,
    gboolean           verbatim
){
    g_return_if_fail(AI_IS_GROK_BUILD_CLIENT(self));

    if (self->verbatim == verbatim)
        return;

    self->verbatim = verbatim;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_VERBATIM]);
}
