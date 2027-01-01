/*
 * ai-cli-client.h - Base client class for CLI-based providers
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "core/ai-permission-mode.h"
#include "core/ai-config.h"
#include "core/ai-tool-endpoint.h"
#include "core/ai-tool-endpoint-consumer.h"
#include "core/ai-provider.h"
#include "core/ai-streamable.h"
#include "core/ai-steerable.h"
#include "model/ai-message.h"
#include "model/ai-response.h"

G_BEGIN_DECLS

/**
 * AI_CLI_ARG_LIMIT:
 *
 * How long a single `execve` argument may be, in bytes.
 *
 * `MAX_ARG_STRLEN`: 32 pages, and *not* `ARG_MAX`, which is the total and
 * is 2MB on an ordinary machine.  Room in the total buys nothing -- the
 * kernel refuses the whole call over one long word -- which is why the
 * failure reads as impossible until you know the per-argument limit
 * exists.
 *
 * The limit counts the terminating NUL, so the longest argument that
 * works is one byte short of this.  Measured rather than recalled:
 * 131071 bytes in one argument runs, 131072 is `E2BIG`.
 */
#define AI_CLI_ARG_LIMIT (131072)

/**
 * AI_CLI_CLIENT_DEFAULT_BACKGROUND_WAIT_MS:
 *
 * The default for #AiCliClient:background-wait-ms: thirty minutes.
 *
 * How long a streamed run keeps reading after the CLI ended a turn with
 * background work of its own still open -- a sub-agent, a background
 * shell -- before it stops the CLI and reports the work as abandoned.
 * Long enough for a review sub-agent (the one that found this needed
 * fourteen minutes), short enough that a background job that never ends
 * does not hold the session for good.
 *
 * Since: 0.16.1
 */
#define AI_CLI_CLIENT_DEFAULT_BACKGROUND_WAIT_MS (30 * 60 * 1000)

/**
 * AiCliForkSupport:
 * @AI_CLI_FORK_SUPPORT_NONE: the CLI cannot branch a session it resumes;
 *   #AiCliClient:fork-session is refused and no fork flag is ever passed
 * @AI_CLI_FORK_SUPPORT_AT_END: the CLI can resume a session as a copy --
 *   a new session holding the whole of the original, continued from its
 *   end -- leaving the original untouched
 *
 * Whether, and how, a CLI forks a session it resumes.  A class datum
 * (#AiCliClientClass.fork_support), read through
 * ai_cli_client_supports_fork().
 *
 * Only forking at the end exists today.  Forking at an earlier turn is
 * not offered by any CLI ai-glib wraps; it would be a further value, not
 * a change to these.
 *
 * Since: 0.17.0
 */
typedef enum
{
    AI_CLI_FORK_SUPPORT_NONE = 0,
    AI_CLI_FORK_SUPPORT_AT_END = 1
} AiCliForkSupport;

GType ai_cli_fork_support_get_type(void);
#define AI_TYPE_CLI_FORK_SUPPORT (ai_cli_fork_support_get_type())

#define AI_TYPE_CLI_CLIENT (ai_cli_client_get_type())

G_DECLARE_DERIVABLE_TYPE(AiCliClient, ai_cli_client, AI, CLI_CLIENT, GObject)

/**
 * AiCliClientClass:
 * @parent_class: the parent class
 * @get_executable_path: gets the path to the CLI executable
 * @build_argv: builds the command line arguments for the CLI
 * @parse_json_output: parses the JSON output from the CLI
 * @parse_stream_line: parses a single NDJSON line from streaming output
 * @build_stdin: builds the stdin data to pipe to the CLI subprocess,
 *   or returns %NULL if the prompt is passed via argv instead
 * @chat_sync: full override of the argv/spawn/parse pipeline
 * @parse_stream_events: parses a single NDJSON line into #AiEvent values
 * @spawn: launches the CLI, so a subclass can add environment or other
 *   launcher setup
 * @endpoint_applied: delivers an already-validated tool endpoint the way
 *   this particular CLI takes one
 * @endpoint_kinds: the #AiAgentEndpoint kinds this class accepts
 * @check_exit_status: whether streaming requires a successful process exit
 *   even after a complete answer.  Without it a failed exit is still a
 *   failed run unless @parse_stream_events gave the response a stop reason,
 *   which is how a parser says it read the CLI's own end of the turn
 * @searches_tools: whether the CLI searches its MCP tools itself instead of
 *   loading every tool's schema up front
 * @config_dir_env: the variables a config directory sets, or %NULL when this
 *   CLI cannot run under a separate account
 * @session_id_is_text: whether a session id reaches this CLI only inside its
 *   protocol, so that ai_cli_session_id_is_text() is what one must be and not
 *   ai_cli_session_id_is_valid().  Since: 0.28.0
 * @fork_support: whether this CLI can resume a session as a copy, which
 *   decides whether #AiCliClient:fork-session is accepted.  The classes that
 *   set %AI_CLI_FORK_SUPPORT_AT_END, and the CLI version whose `--help` it
 *   was checked against: #AiClaudeCodeClient (`--fork-session` with
 *   `--resume` or `--continue`; Claude Code 2.1.337) and #AiOpenCodeClient
 *   (`--fork` with `--session` or `--continue`; opencode 1.19.6).  Every
 *   other class is %AI_CLI_FORK_SUPPORT_NONE.  Since: 0.17.0
 *
 * Class structure for #AiCliClient.
 * Subclasses should override the virtual methods to implement CLI-specific
 * argument building and output parsing.
 */
struct _AiCliClientClass
{
    GObjectClass parent_class;

    /* Virtual methods for subclasses */
    gchar *      (*get_executable_path) (AiCliClient    *self);
    gchar **     (*build_argv)          (AiCliClient    *self,
                                         GList          *messages,
                                         const gchar    *system_prompt,
                                         gint            max_tokens,
                                         gboolean        streaming);
    AiResponse * (*parse_json_output)   (AiCliClient    *self,
                                         const gchar    *json,
                                         GError        **error);
    gboolean     (*parse_stream_line)   (AiCliClient    *self,
                                         const gchar    *line,
                                         AiResponse     *response,
                                         gchar         **delta_text,
                                         GError        **error);
    gchar *      (*build_stdin)         (AiCliClient    *self,
                                         GList          *messages);

    /*
     * Subclasses with a fundamentally different chat flow (e.g. the
     * tmux client, which doesn't directly spawn the CLI) can override
     * chat_sync to take full control.  When non-NULL, this is called
     * by ai_cli_client_chat_sync() instead of the default
     * argv/spawn/parse pipeline.
     */
    AiResponse * (*chat_sync)           (AiCliClient    *self,
                                         GList          *messages,
                                         GCancellable   *cancellable,
                                         GError        **error);

    /*
     * The richer successor to parse_stream_line: appends zero or more
     * #AiEvent values to @out_events instead of returning one delta string.
     *
     * A subclass that leaves this NULL still works -- the default
     * implementation calls parse_stream_line and wraps its delta in an
     * %AI_EVENT_TEXT_DELTA -- but it will only ever report text, which is
     * how every CLI wrapper behaved before this existed.
     */
    gboolean     (*parse_stream_events) (AiCliClient    *self,
                                         const gchar    *line,
                                         AiResponse     *response,
                                         GPtrArray      *out_events,
                                         GError        **error);

    /*
     * Launches the CLI. The default honours "working-directory"; override
     * only to add something else, as opencode does for OPENCODE_PERMISSION.
     */
    GSubprocess * (*spawn)              (AiCliClient          *self,
                                         const gchar * const  *argv,
                                         GSubprocessFlags      flags,
                                         GError              **error);

    /*
     * Per-CLI delivery of a tool endpoint the base has already validated
     * against @endpoint_kinds and stored.  @endpoint is %NULL when the
     * endpoint is being revoked, and an implementation MUST undo there
     * exactly what it did on apply -- a temporary directory removed, an
     * environment variable unset -- or a revoked credential outlives the
     * run that owned it.
     *
     * Leave NULL for a CLI whose only delivery is the environment: the
     * base applies AiAgentEndpoint.env at spawn for every subclass.
     */
    gboolean      (*endpoint_applied)   (AiCliClient           *self,
                                         const AiAgentEndpoint *endpoint,
                                         GError               **error);

    /*
     * Static, NULL-terminated, and must list AI_ENDPOINT_KIND_ENV.  A
     * class datum rather than a vfunc because the answer is a
     * compile-time constant per class; GtkWidgetClass:css_name is the
     * same shape.  NULL means environment delivery only.
     */
    const gchar * const *endpoint_kinds;

    /* Reserved for future expansion */
    gboolean check_exit_status;

    /*
     * Whether this CLI looks MCP tools up itself as it needs them rather
     * than putting every tool's schema in the model's context.  Claude
     * Code does (its tool search); a host that curates tools for a CLI
     * reads this through ai_cli_client_searches_tools() to know whether
     * the CLI will cope with a large catalogue on its own.  FALSE unless
     * a class sets it.  It sits in the padding after check_exit_status
     * on LP64 targets, so the class size is unchanged there.
     */
    gboolean searches_tools;

    /*
     * How this CLI is pointed at a separate account: the environment
     * variables ai_cli_client_set_config_dir() sets.  Static and
     * NULL-terminated; each entry is "VAR" (set to the directory itself)
     * or "VAR=sub" (set to <directory>/sub).  NULL means the CLI keeps its
     * login somewhere no variable moves, and a config directory is
     * refused rather than accepted and ignored.  It took the place of the
     * last reserved pointer, so the class size is unchanged.
     */
    const gchar * const *config_dir_env;

    /*
     * Whether this CLI can resume a session as a copy of it.  NONE
     * unless a class sets it; a NONE class refuses fork-session.  There
     * was no padding or reserved slot left -- searches_tools took the
     * last padding and config_dir_env the last reserved pointer -- so
     * this is appended and the class grows by one word on LP64.  A
     * subclass built outside ai-glib against an older header must be
     * rebuilt (0.17.0 is a minor bump for that reason).
     */
    AiCliForkSupport fork_support;

    /*
     * Whether this CLI runs somewhere other than below this process, so
     * nothing applied at spawn but the environment reaches it.
     * ai_cli_client_set_cgroup() refuses such a class rather than let
     * its CLI escape the group it was asked to run in.  It sits in the
     * padding after fork_support on LP64 targets, so the class size is
     * unchanged there.
     */
    gboolean cli_outside_tree;

    /*
     * Whether this CLI honours #AiCliClient:tools-disabled: it can be run
     * with no built-in tool and no MCP server, guaranteed by its own
     * flags.  FALSE unless a class sets it; a FALSE class refuses to run
     * with tools-disabled set.  Appended, so the class grows by a word on
     * LP64 (0.19.0 is a minor bump).  Since: 0.19.0
     */
    gboolean can_disable_tools;

    /*
     * Whether this CLI honours #AiCliClient:confine-tools: its own shell,
     * file and web-fetch tools can be taken away by its own flags while
     * MCP tools stay.  FALSE unless a class sets it; a FALSE class
     * refuses to run with confine-tools set.  It sits in the padding
     * after can_disable_tools on LP64 targets.  Since: 0.23.0
     */
    gboolean can_confine_tools;

    /*
     * Why a class that cannot confine its tools cannot, as a sentence for
     * a person (static).  Read through
     * ai_cli_client_get_confine_tools_refusal().  Appended, so the class
     * grows by a word on LP64 (0.23.0 is a minor bump).  Since: 0.23.0
     */
    const gchar *confine_tools_refusal;

    /*
     * Whether a session id goes to this CLI inside its protocol and never
     * in a command line: any text ai_cli_session_id_is_text() takes will
     * do.  Appended, so the class grows by a word on LP64.  Since: 0.28.0
     */
    gboolean session_id_is_text;

    /*
     * Whether an #AiImageContent in the newest message reaches the model
     * as a picture.  FALSE unless a class sets it; a FALSE class tells
     * the model only that there was one, so a host has to say where the
     * file is.  It sits in the padding after session_id_is_text on
     * LP64 targets.  Since: 0.30.0
     */
    gboolean takes_images;
};

AiConfig *
ai_cli_client_get_config(AiCliClient *self);

gboolean
ai_cli_client_can_disable_tools(AiCliClient *self);

gboolean
ai_cli_client_get_tools_disabled(AiCliClient *self);

gboolean
ai_cli_client_can_confine_tools(AiCliClient *self);

const gchar *
ai_cli_client_get_confine_tools_refusal(AiCliClient *self);

gboolean
ai_cli_client_get_confine_tools(AiCliClient *self);

void
ai_cli_client_set_confine_tools(
    AiCliClient *self,
    gboolean     confine
);

AiPermissionMode
ai_cli_client_get_access_mode(AiCliClient *self);

AiPermissionMode
ai_cli_client_set_access_mode(
    AiCliClient       *self,
    AiPermissionMode   mode,
    gchar            **reason
);

gboolean
ai_cli_client_supports_access_mode(
    AiCliClient       *self,
    AiPermissionMode   mode,
    gchar            **reason
);

const gchar *
ai_cli_client_get_exclusive_mcp_config(AiCliClient *self);

void
ai_cli_client_set_exclusive_mcp_config(
    AiCliClient *self,
    const gchar *path
);

AiUsage *
ai_cli_client_steal_failed_usage(
    AiCliClient *self,
    gint64      *cost_micros
);

void
ai_cli_client_set_tools_disabled(
    AiCliClient *self,
    gboolean     disabled
);

const gchar *
ai_cli_client_get_model(AiCliClient *self);

void
ai_cli_client_set_model(
    AiCliClient *self,
    const gchar *model
);

gint
ai_cli_client_get_max_tokens(AiCliClient *self);

void
ai_cli_client_set_max_tokens(
    AiCliClient *self,
    gint         max_tokens
);

const gchar *
ai_cli_client_get_system_prompt(AiCliClient *self);

void
ai_cli_client_set_system_prompt(
    AiCliClient *self,
    const gchar *system_prompt
);

void
ai_cli_client_set_env(
    AiCliClient *self,
    const gchar *key,
    const gchar *value
);

void
ai_cli_client_unset_env(
    AiCliClient *self,
    const gchar *key
);

const gchar *
ai_cli_client_get_env(
    AiCliClient *self,
    const gchar *key
);

GHashTable *
ai_cli_client_get_environment(AiCliClient *self);

void
ai_cli_client_set_environment(
    AiCliClient *self,
    GHashTable  *env
);

gboolean
ai_cli_client_set_base_environ(
    AiCliClient         *self,
    const gchar * const *envp,
    GError             **error
);

const gchar * const *
ai_cli_client_get_base_environ(AiCliClient *self);

const gchar *
ai_cli_client_lookup_env(
    AiCliClient *self,
    const gchar *name
);

gboolean
ai_cli_client_set_cgroup(
    AiCliClient  *self,
    const gchar  *cgroup_dir,
    GError      **error
);

GSubprocessLauncher *
ai_cli_client_create_launcher(
    AiCliClient      *self,
    GSubprocessFlags  flags
);

const AiAgentEndpoint *
ai_cli_client_get_tool_endpoint(AiCliClient *self);

gboolean
ai_cli_client_set_config_dir(
    AiCliClient  *self,
    const gchar  *config_dir,
    GError      **error
);

const gchar *
ai_cli_client_get_config_dir(AiCliClient *self);

gboolean
ai_cli_client_supports_config_dir(AiCliClient *self);

gboolean
ai_cli_client_searches_tools(AiCliClient *self);

gboolean
ai_cli_client_takes_images(AiCliClient *self);

gboolean
ai_cli_client_supports_fork(AiCliClient *self);

gboolean
ai_cli_client_get_fork_session(AiCliClient *self);

void
ai_cli_client_set_fork_session(
    AiCliClient *self,
    gboolean     fork_session
);

const gchar *
ai_cli_client_get_executable_path(AiCliClient *self);

void
ai_cli_client_set_executable_path(
    AiCliClient *self,
    const gchar *path
);

/**
 * AI_CLI_SESSION_ID_MAX:
 *
 * The longest session id ai_cli_session_id_is_valid() accepts, in bytes.
 */
#define AI_CLI_SESSION_ID_MAX (128)

gboolean
ai_cli_session_id_is_valid(const gchar *session_id);

/**
 * AI_CLI_SESSION_ID_TEXT_MAX:
 *
 * The longest session id ai_cli_session_id_is_text() accepts, in bytes.
 */
#define AI_CLI_SESSION_ID_TEXT_MAX (1024)

gboolean
ai_cli_session_id_is_text(const gchar *session_id);

const gchar *
ai_cli_client_get_session_id(AiCliClient *self);

void
ai_cli_client_set_session_id(
    AiCliClient *self,
    const gchar *session_id
);

gboolean
ai_cli_client_get_session_persistence(AiCliClient *self);

void
ai_cli_client_set_session_persistence(
    AiCliClient *self,
    gboolean     persist
);

gboolean
ai_cli_client_get_splits_text_at_tool_use(AiCliClient *self);

void
ai_cli_client_set_splits_text_at_tool_use(
    AiCliClient *self,
    gboolean     splits
);

const gchar *
ai_cli_client_get_working_directory(AiCliClient *self);

void
ai_cli_client_set_working_directory(
    AiCliClient *self,
    const gchar *directory
);

gint
ai_cli_client_get_process_timeout_ms(AiCliClient *self);

void
ai_cli_client_set_process_timeout_ms(
    AiCliClient *self,
    gint         timeout_ms
);

gint
ai_cli_client_get_background_wait_ms(AiCliClient *self);

void
ai_cli_client_set_background_wait_ms(
    AiCliClient *self,
    gint         wait_ms
);

const gchar *
ai_cli_client_get_effort_level(AiCliClient *self);

void
ai_cli_client_set_effort_level(
    AiCliClient *self,
    const gchar *effort_level
);

/**
 * AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX:
 *
 * The text every CLI provider appends to a turn's prompt when no
 * #AiCliClient:turn-suffix is set: an instruction to always end the
 * turn with a plain text response.  It starts with two newlines so it
 * stands apart from the user's text.
 *
 * Since: 0.17.1
 */
#define AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX \
	"\n\nIMPORTANT: Always include a plain text response. " \
	"Tool use is fine, but you MUST provide a text summary of " \
	"your work when finished. Never end your turn on tool calls alone."

const gchar *
ai_cli_client_get_turn_suffix(AiCliClient *self);

void
ai_cli_client_set_turn_suffix(
    AiCliClient *self,
    const gchar *turn_suffix
);

const gchar *
ai_cli_client_get_effective_turn_suffix(AiCliClient *self);

void
ai_cli_client_append_turn_suffix(
    AiCliClient *self,
    GString     *prompt
);

AiResponse *
ai_cli_client_chat_sync(
    AiCliClient   *self,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
);

gchar *
ai_cli_client_resolve_executable(
    AiCliClient  *self,
    GError      **error
);

gchar *
ai_cli_client_format_exit_error(
    gint         exit_status,
    const gchar *stderr_data,
    const gchar *stdout_data
);

gchar *
ai_cli_client_events_to_delta(GPtrArray *events);

GSubprocess *
ai_cli_client_spawn(
    AiCliClient          *self,
    const gchar * const  *argv,
    GSubprocessFlags      flags,
    GError              **error
);

void
ai_cli_client_stream_run_async(
    AiCliClient         *self,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

AiResponse *
ai_cli_client_stream_run_finish(
    AiCliClient   *self,
    GAsyncResult  *result,
    GError       **error
);

G_END_DECLS
