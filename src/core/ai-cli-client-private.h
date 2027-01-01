/*
 * ai-cli-client-private.h - Helpers shared by CLI provider implementations
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include "core/ai-cli-client.h"

G_BEGIN_DECLS

gboolean ai_cli_messages_have_images(GList *messages);

/*
 * Spawn from a launcher built by ai_cli_client_create_launcher().  The
 * child reports its process group and a pidfd before it execs, so a
 * kill still reaches the group after GLib reaps the child.  Every
 * in-tree spawn from such a launcher goes through here.
 */
GSubprocess *
ai_cli_launcher_spawnv(
    GSubprocessLauncher  *launcher,
    const gchar * const  *argv,
    GError              **error
);

/*
 * How a class spells each AiPermissionMode in its own settings.  A mode
 * sets skip-permissions to @skip and @property (when it names one) to
 * @value; a property another row sets and this one does not is put back
 * to NULL when it still holds that row's value.  The argv is then built
 * from those settings as it always was, so there is one way to say each
 * thing to a CLI.  Ends with a row of AI_PERMISSION_MODE_DEFAULT.
 *
 * A mode with no row is one the CLI does not enforce by itself: it is
 * refused, never approximated by something looser.
 */
typedef struct
{
    AiPermissionMode  mode;
    gboolean          skip;
    const gchar      *property;
    const gchar      *value;
} AiCliModeRow;

/*
 * Says no to a mode that has a row but that this instance, as it is set
 * up, cannot enforce.  Returns why (static), or NULL when it can.
 */
typedef const gchar * (*AiCliModeCheck) (AiCliClient      *self,
                                         AiPermissionMode  mode);

/* @missing is the sentence for a mode without a row. */
void
ai_cli_client_class_set_modes(
    AiCliClientClass   *klass,
    const AiCliModeRow *rows,
    AiCliModeCheck      check,
    const gchar        *missing
);

/*
 * Whether this run asks a person: somebody listens, and the settings do
 * not say to do everything unasked.
 */
gboolean
ai_cli_client_asks_internal(AiCliClient *self, gboolean skip_permissions);

/* Refuses a launch when tools-disabled is set on a class that cannot
 * honour it.  Every path that starts a CLI calls it. */
gboolean ai_cli_client_check_tools_internal(AiCliClient *self, GError **error);
/* Whether an argv builder applies its confine-tools mapping: the switch
 * is set and tools-disabled (stricter) is not. */
gboolean ai_cli_client_confined_internal(AiCliClient *self);
/* Whether the CLI's own MCP sources must be left out: confined, or
 * exclusive-mcp-config names the one file to use. */
gboolean ai_cli_client_mcp_isolated_internal(AiCliClient *self);
/* The variable the CLI starts with, before ai_cli_client_set_env() and an
 * endpoint: the base environment's, or this process's without one. */
const gchar *ai_cli_client_inherited_env_internal(AiCliClient *self, const gchar *name);
/* The home directory the CLI will use, for finding its files. */
gchar *ai_cli_client_dup_home_internal(AiCliClient *self);
GList *ai_cli_client_messages_for_images(AiCliClient *self, GList *messages);
gchar *ai_cli_image_user_event(GList *messages, const gchar *text);
gchar *ai_cli_user_event(GList *messages, const gchar *text, const gchar *uuid);

gboolean
ai_cli_client_mcp_config_has_host(const gchar *path, gboolean toml);

/*
 * How a CLI that failed says so.  Every failed run's GError ends with
 * " (exit N; stderr: <last 4 KiB>)" -- or "signal N" -- whatever the
 * message before it came from.  See docs/api-reference/ai-cli-client.org
 * ("Failure messages").
 */
gchar *
ai_cli_client_describe_exit(
    GSubprocess *subprocess,
    const gchar *stderr_data,
    const gchar *stdout_data
);

void
ai_cli_client_append_exit_detail(
    GError      *error,
    GSubprocess *subprocess,
    const gchar *stderr_data
);

GError *
ai_cli_client_new_exit_error(
    GSubprocess *subprocess,
    gint         code,
    const gchar *stderr_data,
    const gchar *stdout_data
);

gchar *
ai_cli_client_project_message(AiMessage *message);

gchar *
ai_cli_client_project_multimodal_message(AiMessage *message);

/*
 * ai_cli_client_set_line_error:
 * @obj: a line the CLI wrote to say a run failed
 * @reason: (nullable): a reason the caller already found on @obj
 * @error: return location for the error
 *
 * Sets an %AI_ERROR_CLI_EXECUTION error that says why the run failed.
 * The reason is @reason, else the "message" of an "error" object, else
 * the entries of "errors" joined with "; ", else "result" (or "text"
 * when there is no "result"), else "subtype".  A "code" on the line, or
 * on its "error" object, goes in front -- "permission-denied: <reason>"
 * -- unless the reason already contains it.  A line with no reason is
 * quoted after "Unknown error:", so the failure can still be diagnosed.
 * The reason, the code and the quoted line are each cut to 512 bytes on
 * a character boundary, with "..." appended.
 */
void
ai_cli_client_set_line_error(
    JsonObject   *obj,
    const gchar  *reason,
    GError      **error
);

/*
 * ai_cli_client_cost_micros:
 * @dollars: a cost in US dollars, as a CLI reported it
 *
 * Converts @dollars to millionths of a dollar, truncating.  The figure is
 * whatever the CLI wrote -- JSON's 1e400 reads as infinity -- and casting
 * a double that does not fit a #gint64 is undefined.
 *
 * Returns: the cost in micro-dollars, %G_MAXINT64 when it is too large
 * to hold, or -1 (unknown) when it is negative or not finite
 */
gint64
ai_cli_client_cost_micros(gdouble dollars);

void
ai_cli_client_mark_portable_context(AiCliClient *self);

GList *
ai_cli_client_messages_for_prompt(
    AiCliClient *self,
    GList       *messages
);

/*
 * For stream parsers: a turn boundary inside one run.  See
 * ai-cli-client.c and docs/providers/claude-code.org ("Background work
 * and late turns").
 */
void
ai_cli_stream_await_background(
    guint        n_open,
    const gchar *what
);

/*
 * For stream parsers: the CLI itself stopped waiting for its background
 * work.  See ai-cli-client.c.
 */
gboolean
ai_cli_stream_end_without_background(
    const gchar *reason,
    GPtrArray   *out_events
);

/*
 * For stream parsers: the run has failed, and is to end with a copy of
 * @error whatever its exit status or result line says.  See
 * ai-cli-client.c.
 */
void
ai_cli_stream_set_failure(const GError *error);

/*
 * Keeping a CLI's process between streamed turns; see
 * ai_cli_client_keep_process() in ai-cli-client.c.
 *
 * AiCliKeptSkip answers for one argv word: how many words from it on only
 * say which conversation to open, and so do not matter to a process that
 * has it open already.  0 for any other word.
 */
typedef guint (*AiCliKeptSkip) (const gchar *word);

void
ai_cli_client_keep_process(
    AiCliClient   *self,
    AiCliKeptSkip  skip,
    guint          idle_ms
);

/*
 * For a CLI whose first line opens a handshake (codex app-server, ACP),
 * which a process that is already up has behind it.
 *
 * @warm gives the line for a kept process instead of the one build_stdin
 * returned, and @cold undoes it when the turn has to start over in a new
 * process.  The warm line must ask for nothing but an answer: until the
 * parser calls ai_cli_stream_prompt_taken() the process may be replaced,
 * and is, when AI_CLI_WARM_TIMEOUT_MS pass.  So a turn is never begun
 * twice: the prompt goes in only after the process has proved it is there.
 *
 * @detail is what else has to be the same for the process to be used --
 * settings that travel in the protocol and not in argv.
 */
#define AI_CLI_WARM_TIMEOUT_MS (10000)

typedef gchar * (*AiCliWarmInput) (AiCliClient *self);
typedef void    (*AiCliColdInput) (AiCliClient *self);

void
ai_cli_client_set_warm_start(
    AiCliClient    *self,
    AiCliWarmInput  warm,
    AiCliColdInput  cold,
    const gchar    *detail
);

/* For a parser: whether the run it is parsing for began in a kept process. */
gboolean
ai_cli_client_warm_internal(AiCliClient *self);

/* For such a parser: the process answered; what follows is this turn's. */
void
ai_cli_stream_prompt_taken(void);

void
ai_cli_client_end_kept_process(AiCliClient *self);

gboolean
ai_cli_client_has_kept_process(AiCliClient *self);

/* What a stream parser says about it, from inside one line's parse. */
void
ai_cli_stream_note_prompt(const gchar *uuid);

gboolean
ai_cli_stream_is_stale(void);

void
ai_cli_stream_turn_over(gboolean over);

void
ai_cli_stream_release_process(void);

void
ai_cli_stream_append_turn_text(
    AiResponse  *response,
    const gchar *text
);

/*
 * One turn run with #AiCliClient:fork-session on.  Begun by whatever
 * runs a turn -- the base's synchronous and streamed paths, and a
 * subclass's own chat_async -- and ended exactly once with what the turn
 * produced.  See ai-cli-client.c ("The one-shot fork").
 */
typedef struct _AiCliForkTurn AiCliForkTurn;

AiCliForkTurn *
ai_cli_client_fork_turn_begin(AiCliClient *self);

void
ai_cli_client_fork_turn_end(
    AiCliClient   *self,
    AiCliForkTurn *turn,
    AiResponse    *response
);

AiResponse *
ai_cli_client_chat_sync_pipeline(
    AiCliClient   *self,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
);

/*
 * Files a launch writes, kept off the caller's thread (VENTURE #291).
 * See ai-cli-client.c ("Preparing a launch off the caller's thread") and
 * docs/api-reference/ai-cli-client.org ("Launch preparation").
 *
 * build_argv and build_stdin run on the thread that started the turn,
 * because they read and write the client's own state.  Any file they
 * need -- a system prompt too long for one argv word, an image a CLI
 * only takes by path -- is asked for with ai_cli_client_spill().  On an
 * asynchronous launch that call writes nothing: it returns a
 * placeholder word, and the base writes the file on a worker before the
 * spawn, puts the path where the placeholder was in argv, and only then
 * calls @commit, back on the starting thread.  On a synchronous launch
 * (already blocking by contract) the file is written at once and
 * @commit runs before ai_cli_client_spill() returns.
 */

/*
 * AiCliSpillCommit:
 * @self: the client
 * @word: what ai_cli_client_spill() returned for this file -- the path
 *   itself on a synchronous launch, the placeholder otherwise
 * @path: the file now written; the callee copies it if it keeps it
 * @user_data: as given to ai_cli_client_spill()
 *
 * Takes ownership of a written file: from here on removing it is the
 * subclass's job (ai_cli_client_retire_path()).  Runs on the thread that
 * built the argv.
 */
typedef void (*AiCliSpillCommit)(AiCliClient *self,
                                 const gchar *word,
                                 const gchar *path,
                                 gpointer     user_data);

gchar *
ai_cli_client_spill(
    AiCliClient       *self,
    const gchar       *tmpl,
    GBytes            *contents,
    AiCliSpillCommit   commit,
    gpointer           user_data,
    GError           **error
);

void
ai_cli_client_retire_path(
    AiCliClient *self,
    const gchar *path
);

gboolean
ai_cli_client_is_spill_word(const gchar *word);

void
ai_cli_unlink_in_background(const gchar *path);

/*
 * AiCliArgvBuilder:
 * @self: the client
 * @data: as given to ai_cli_client_prepare_argv_async()
 * @out_stdin: (out): the stdin text, if the launch has one
 *
 * Builds a command line whose argv[0] is a placeholder for the resolved
 * executable.  Runs on the caller's thread, under a spill plan.
 */
typedef gchar ** (*AiCliArgvBuilder)(AiCliClient  *self,
                                     gpointer      data,
                                     gchar       **out_stdin);

void
ai_cli_client_prepare_argv_async(
    AiCliClient         *self,
    AiCliArgvBuilder     builder,
    gpointer             builder_data,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

void
ai_cli_client_prepare_launch_async(
    AiCliClient         *self,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    gboolean             streaming,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

gchar **
ai_cli_client_prepare_launch_finish(
    AiCliClient   *self,
    GAsyncResult  *result,
    gchar        **out_stdin,
    GError       **error
);

/*
 * Test seam: called after every spilled file is written, on the thread
 * that wrote it, with the path and the launch's cancellable (%NULL on a
 * synchronous launch).  Not in any public header or the GIR.
 */
typedef void (*AiCliSpillHook)(const gchar  *path,
                               GCancellable *cancellable,
                               gpointer      user_data);

void
ai_cli_client_set_spill_hook(
    AiCliSpillHook hook,
    gpointer       user_data
);

/*
 * AiCliResolveHook:
 * @cancellable: (nullable): the launch's cancellable
 * @user_data: as given to ai_cli_client_set_resolve_hook()
 *
 * Called at the start of the filesystem half of executable resolution,
 * on the thread that does it, before any g_file_test() or PATH walk
 * (VENTURE #322).  Not in any public header or the GIR.  Set it around
 * one asynchronous operation and clear it after: worker threads read it
 * without a lock.  A synchronous ai_cli_client_resolve_executable() also
 * runs it, on its caller.
 */
typedef void (*AiCliResolveHook)(GCancellable *cancellable,
                                 gpointer      user_data);

void
ai_cli_client_set_resolve_hook(
    AiCliResolveHook hook,
    gpointer         user_data
);

/*
 * AiCliFsHook:
 * @cancellable: (nullable): the operation's cancellable
 * @user_data: as given to ai_cli_client_set_fs_hook()
 *
 * Called on the worker that is about to do file I/O that is not an
 * executable lookup: ACP fs/read and fs/write, an ACP, grok or Codex
 * endpoint apply (VENTURE #413), and a background unlink (VENTURE #322).
 * Same lifetime rules as the resolve hook.
 */
typedef void (*AiCliFsHook)(GCancellable *cancellable,
                            gpointer      user_data);

void
ai_cli_client_set_fs_hook(
    AiCliFsHook hook,
    gpointer    user_data
);

void
ai_cli_client_invoke_fs_hook(GCancellable *cancellable);

/*
 * The two halves of ai_cli_client_resolve_executable().  Lookup reads
 * the client and stays on the caller's thread.  Check touches the
 * filesystem and may run on any thread; it runs the resolve hook, then
 * refuses a cancelled @cancellable before any file test.
 */
gboolean
ai_cli_client_executable_lookup(
    AiCliClient  *self,
    gchar       **out_explicit,
    gchar       **out_name,
    GError      **error
);

gchar *
ai_cli_client_executable_check(
    const gchar  *explicit_path,
    const gchar  *cli_path,
    GCancellable *cancellable,
    GError      **error
);

/*
 * How a subclass whose endpoint_applied does file I/O takes part in
 * ai_tool_endpoint_consumer_apply_async() (VENTURE #413).
 *
 * @prepare_async starts the I/O on a worker and returns %TRUE, or returns
 * %FALSE without starting anything when @endpoint needs no I/O (a revoke,
 * an environment-only kind); the base then runs endpoint_applied inline.
 * @prepare_finish runs on the caller's context and commits the client's
 * own state, clearing it on failure, exactly as endpoint_applied would.
 * The base stores the endpoint and notifies around it.  Registered from
 * class_init; a subclass inherits its parent's.  AiCliClientClass has no
 * room left for a vfunc, hence type data.
 */
typedef gboolean (*AiCliEndpointPrepareAsync)(AiCliClient           *self,
                                              const AiAgentEndpoint *endpoint,
                                              GCancellable          *cancellable,
                                              GAsyncReadyCallback    callback,
                                              gpointer               user_data);
typedef gboolean (*AiCliEndpointPrepareFinish)(AiCliClient   *self,
                                               GAsyncResult  *result,
                                               GError       **error);

void
ai_cli_client_class_set_endpoint_prepare(
    AiCliClientClass          *klass,
    AiCliEndpointPrepareAsync  prepare_async,
    AiCliEndpointPrepareFinish prepare_finish
);

/*
 * Asynchronous forms of the three endpoint applies whose synchronous
 * vfunc still joins its worker, so a caller that needs the snapshot
 * before apply returns keeps that contract.  These do not: the callback
 * runs on the thread-default context and is what a main loop calls.
 * Finish applies the result to the client.  One apply at a time.
 */
void
ai_acp_client_prepare_endpoint_async(
    AiCliClient         *self,
    const gchar         *path,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

gboolean
ai_acp_client_prepare_endpoint_finish(
    AiCliClient   *self,
    GAsyncResult  *result,
    GError       **error
);

void
ai_grok_build_client_prepare_overlay_async(
    AiCliClient         *self,
    const gchar         *fragment_path,
    gboolean             revoke_only,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

void
ai_codex_cli_client_prepare_endpoint_async(
    AiCliClient         *self,
    const gchar         *path,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

gboolean
ai_codex_cli_client_prepare_endpoint_finish(
    AiCliClient   *self,
    GAsyncResult  *result,
    GError       **error
);

gboolean
ai_grok_build_client_prepare_overlay_finish(
    AiCliClient   *self,
    GAsyncResult  *result,
    GError       **error
);

/* See ai_cli_client_steal_failed_usage(). */
void
ai_cli_client_note_failed_usage(
    AiCliClient *self,
    AiResponse  *response
);

/*
 * Adds @usage to what @response already says it used.  One process can
 * run several turns, and each reports only its own tokens.  A sum with an
 * unknown cache count in it is unknown, and no count passes G_MAXINT.
 */
void
ai_cli_response_add_usage(
    AiResponse    *response,
    const AiUsage *usage
);

/*
 * Adds what @first cost to @response: its tokens and its price.  For a
 * reply made by a second run of the CLI, the summary re-prompt, whose
 * first run was paid for as well.  Either price unknown is the sum
 * unknown, not the other half.
 */
void
ai_cli_response_add_first_run(
    AiResponse *response,
    AiResponse *first
);

/*
 * @first with @summary for its text: the reply of a turn whose summary
 * re-prompt came to nothing.  Keeps what @first says it cost.
 *
 * Returns: (transfer full): a reference to @first
 */
AiResponse *
ai_cli_response_with_summary(
    AiResponse  *first,
    const gchar *summary
);

/*
 * The directory under ~/.claude/projects that claude keeps a working
 * directory's transcripts in.  Defined in ai-native-session.c; everything
 * that looks for a claude transcript has to use this one.
 */
gchar *
ai_claude_encode_directory(const gchar *directory);

G_END_DECLS
