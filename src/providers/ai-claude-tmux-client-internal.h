/*
 * ai-claude-tmux-client-internal.h - test/introspection seam for the
 *                                    Claude Code (tmux) client
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API. Exposes
 * the tmux `new-session` argv builder so unit tests (and the `ai` CLI's
 * --dry-run) can assert the exact command line that would be spawned,
 * including the Ollama transport rewrite, without launching tmux/claude.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-claude-tmux-client-internal.h is an internal header"
#endif

#include <glib.h>

#include "providers/ai-claude-tmux-client.h"

G_BEGIN_DECLS

/*
 * Build the argv for
 *   tmux -L SOCKET new-session -d -s NAME -c CWD -- <program> <claude args>
 *
 * -L pins the session to our own tmux server so it can never share one
 * with (or be reaped alongside) the user's default-socket sessions.
 *
 * For a normal model <program> is @claude_exec_path. For an
 * "ollama/<model>" transport model the program becomes the launcher and
 * the claude args are wrapped:
 *   tmux ... -- ollama launch claude --model <suffix> -- <claude args>
 * with claude's own "--model" omitted.
 *
 * @resuming_existing_session: TRUE selects "--resume", FALSE "--session-id".
 * @effort: (nullable): per-turn effort level, or NULL/"" to omit.
 * @mcp_config_path: (nullable): emitted as --mcp-config, or NULL to omit.
 *
 * Returns: (transfer full): a NULL-terminated #GPtrArray (free func g_free);
 *   free with g_ptr_array_unref().
 */
GPtrArray *
ai_claude_tmux_client_build_session_argv(
    const gchar *tmux_bin,
    const gchar *socket_name,
    const gchar *session_name,
    const gchar *cwd,
    const gchar *claude_exec_path,
    gboolean     resuming_existing_session,
    const gchar *session_id,
    const gchar *settings_path,
    const gchar *model,
    const gchar *effort,
    gboolean     skip_permissions,
    const gchar *mcp_config_path,
    const gchar *permission_mode
);

/*
 * As ai_claude_tmux_client_build_session_argv(); @tools_disabled emits
 * the tools-off flags in place of the permission and MCP flags, and
 * @confine_tools (#AiCliClient:confine-tools, ignored when
 * @tools_disabled is set) keeps the permission flags but limits the
 * built-ins and what is read from @cwd: `--tools`, `--disallowedTools`,
 * `--setting-sources user` and `--strict-mcp-config`.
 * @exclusive_mcp_config (#AiCliClient:exclusive-mcp-config) is passed as
 * `--mcp-config` with `--strict-mcp-config`, confined or not; @cwd's
 * `.mcp.json` is then never read.
 */
GPtrArray *
ai_claude_tmux_client_build_session_argv_full(
    const gchar *tmux_bin,
    const gchar *socket_name,
    const gchar *session_name,
    const gchar *cwd,
    const gchar *claude_exec_path,
    gboolean     resuming_existing_session,
    const gchar *session_id,
    const gchar *settings_path,
    const gchar *model,
    const gchar *effort,
    gboolean     skip_permissions,
    const gchar *mcp_config_path,
    const gchar *permission_mode,
    gboolean     tools_disabled,
    gboolean     confine_tools,
    const gchar *exclusive_mcp_config
);

/* The prompt as pasted (always, whatever the tool settings): no control
 * characters, and never beginning with a TUI command character ("!",
 * "/") -- "!" is the TUI's own shell, which no tool flag removes. */
gchar *
ai_claude_tmux_client_guard_prompt(const gchar *text);

/* What is pasted into the TUI for a turn's prompt or a steer: always
 * ai_claude_tmux_client_guard_prompt()'s output (VENTURE #826). */
gchar *
ai_claude_tmux_client_prompt_for_paste(
    AiClaudeTmuxClient *self,
    const gchar        *text
);

/*
 * Merge caller settings (a path or a JSON string) into the generated
 * --settings JSON: hook arrays appended per event, other keys only where
 * the generated settings lack them.
 */
gchar *
ai_claude_tmux_client_merge_settings(
    const gchar  *base_json,
    const gchar  *extra,
    GError      **error
);

/*
 * What the pane's claude is to have in its environment, as shell lines:
 * none of the tmux server's GIT_*, then the host's that keep git from a
 * repository in the working directory, then @caller_env, then
 * @endpoint_env.  The
 * shared tmux server is the pane's parent, so the client's environment does
 * not get there any other way.
 */
gchar *
ai_claude_tmux_client_build_session_env(
    GHashTable *caller_env,
    GHashTable *endpoint_env
);

/*
 * Has the command of an argv from build_session_argv() started by a shell
 * that reads those lines from @env_path first, and removes the file.
 */
void
ai_claude_tmux_client_insert_session_env(
    GPtrArray   *argv,
    const gchar *env_path
);

/*
 * Build the argv for
 *   tmux -L SOCKET paste-buffer -b BUF -t SESSION -d -p -r
 *
 * Exposed for one reason: "-p" is load-bearing and invisible.  Without
 * it tmux rewrites every LF in the prompt to CR, so a multi-line prompt
 * is submitted line by line and the draft box ends up empty — a failure
 * that surfaces far downstream as "the submit keystroke was swallowed".
 * A test that asserts the flag is present is the only thing that stops
 * it being dropped again.
 *
 * Returns: (transfer full): a NULL-terminated #GPtrArray (free func g_free);
 *   free with g_ptr_array_unref().
 */
/*
 * Return the session id of the newest transcript in @cwd's project
 * folder, or NULL when there is none.
 *
 * This is how continue-session is implemented: claude's own --continue
 * picks the most recent conversation but never says which, and this
 * client needs the id to find the transcript it reads.
 *
 * @project_dir: (nullable): override for ~/.claude/projects.
 *
 * Returns: (transfer full) (nullable): the session id, free with g_free().
 */
gchar *
ai_claude_tmux_client_find_latest_session_id(
    const gchar *project_dir,
    const gchar *cwd
);

GPtrArray *
ai_claude_tmux_client_build_paste_argv(
    const gchar *tmux_bin,
    const gchar *socket_name,
    const gchar *buffer_name,
    const gchar *session_name
);

gchar *
ai_claude_tmux_client_build_prompt(GList *messages);

gchar *
ai_claude_tmux_client_build_prompt_for(
    AiCliClient *client,
    GList       *messages
);

/*
 * Whether @jsonl_slice contains a top-level `"type":"assistant"` entry
 * whose inner `message.stop_reason` is terminal --- anything other than
 * `tool_use`, which is the intermediate state of a tool chain.
 *
 * Exposed for the same reason
 * ai_claude_tmux_client_jsonl_has_accepted_prompt() is: the turn loop
 * polls this against a file `claude` is still appending to, so a
 * half-written line and a line whose fields changed type are the
 * ordinary inputs rather than the exotic ones, and a test cannot present
 * either through a transcript it does not write itself.
 *
 * Returns: %TRUE if the slice shows a finished assistant turn
 */
gboolean
ai_claude_tmux_client_jsonl_has_terminal_stop(const gchar *jsonl_slice);

/*
 * Steering, read from the transcript.  claude's TUI logs a line typed
 * while it is busy as a `queue-operation` `enqueue`, and logs a `remove`
 * (reason `absorbed_mid_turn`) when it hands the line to the running
 * turn -- checked against claude 2.1.325.
 *
 * has_enqueue: whether @jsonl_slice holds an enqueue -- the steer was
 * submitted.  pending_queued: enqueues not yet removed or dequeued, i.e.
 * steered words the TUI is still holding; a turn is not over while any
 * remain, because claude runs them as soon as the current turn stops.
 */
gboolean
ai_claude_tmux_client_jsonl_has_enqueue(const gchar *jsonl_slice);

guint
ai_claude_tmux_client_jsonl_pending_queued(const gchar *jsonl_slice);

/*
 * The live-turn record a steer targets, opened by a turn once its prompt
 * is accepted and settled when its Stop hook fires.  Exposed so a test
 * can drive the steer against a fake tmux and a transcript it writes,
 * without a real claude behind them.
 */
void
ai_claude_tmux_client_open_live_turn(
    AiClaudeTmuxClient *self,
    const gchar        *tmux_bin,
    const gchar        *socket_name,
    const gchar        *session_name,
    const gchar        *session_id,
    const gchar        *jsonl_path,
    const gchar        *runtime_dir,
    goffset             watermark
);

gboolean
ai_claude_tmux_client_settle_live_turn(
    AiClaudeTmuxClient *self,
    const gchar        *jsonl_path,
    goffset             watermark
);

G_END_DECLS
