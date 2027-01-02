/*
 * ai-action-table.c - The names of everything a frontend can be asked to do
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One table. An action's name, its group and description, the slash
 * command that means the same, and its keys in every profile are one row,
 * and the keymap, M-x, describe-bindings, the slash dispatcher and the
 * documentation all read that row. Frontends register handlers against
 * the names (AiActions); they never invent one of their own for something
 * that is here.
 *
 * How the keys columns become a profile (ai-keymap.c):
 *
 *   anywhere  always, in every profile
 *   desktop   profile none, in a window
 *   terminal  profile none, in a terminal
 *   chord     profiles doom and emacs, also while typing
 *   leader    the second key, the same one everywhere: after C-c in doom
 *             and emacs, after SPC (and M-SPC while typing) in doom, after
 *             g in vim
 *   normal    profiles doom and vim, out of the composer
 *
 * Three rules the test suite holds the table to:
 *
 *   - No leader sequence starts with "g": vim's "g g" is select-first.
 *     Doom's people still get SPC g for git: the keymap mirrors "v" there.
 *   - No sequence in a column may begin another one the same profile has:
 *     the shorter of the two could never run.
 *   - The terminal column and the chord column hold only keys a terminal
 *     can send. C-i is TAB, C-m is RET, and Ctrl+Shift+P is Ctrl+P.
 */

#include "config.h"

#include "keys/ai-action-table.h"
#include "keys/ai-action-table-private.h"

#include <string.h>

static const AiActionRow ACTIONS[] = {
	/* ---- Keys and help ---- */
	{ "execute-command", "Keys and help",
	  "Run any action by name",
	  NULL, "[NAME [ARGUMENT]]", FALSE,
	  NULL, "C-P|C-p", "C-p", "M-x", ":", NULL },
	{ "command-line", "Keys and help",
	  "Type an editor command (:q, :w, :e NAME, :N)",
	  NULL, "[COMMAND]", FALSE,
	  NULL, NULL, NULL, NULL, NULL, ":" },
	{ "keyboard-quit", "Keys and help",
	  "Cancel what is half done",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, "C-g", NULL, NULL },
	{ "describe-bindings", "Keys and help",
	  "List every key in force and what it does",
	  NULL, NULL, FALSE,
	  "F1", NULL, NULL, "C-h b", "h b", NULL },
	{ "describe-key", "Keys and help",
	  "Say what the next key does",
	  NULL, "[KEYS]", FALSE,
	  NULL, NULL, NULL, "C-h k", "h k", NULL },
	{ "help", "Keys and help",
	  "Show help",
	  "help", NULL, FALSE,
	  NULL, "C-?", "C-o", "C-h h", "h h", NULL },
	{ "commands", "Keys and help",
	  "List slash commands and what shadows what",
	  "commands", NULL, FALSE,
	  NULL, NULL, NULL, NULL, "h c", NULL },
	{ "reload", "Keys and help",
	  "Read commands, skills and agents from disk again",
	  "reload", NULL, FALSE,
	  NULL, NULL, NULL, NULL, "h r", NULL },
	{ "update", "Keys and help",
	  "Update ai-glib, or say whether there is an update",
	  "update", "[status]", FALSE,
	  NULL, NULL, NULL, NULL, "h u", NULL },
	{ "quit", "Keys and help",
	  "Leave",
	  "quit|exit", NULL, FALSE,
	  NULL, "C-q", NULL, "C-x C-c", "q q", "Z Z" },

	/* ---- Sessions ---- */
	{ "switch-session", "Sessions",
	  "Switch to another session",
	  NULL, "[NAME]", FALSE,
	  NULL, "C-k", "C-x b", "C-x b|C-x C-b", "b b|SPC|,", NULL },
	{ "next-waiting", "Sessions",
	  "Jump to the session that needs you",
	  NULL, NULL, FALSE,
	  NULL, "C-J", "M-j", "C-c C-j", "j|b j", NULL },
	{ "new-session", "Sessions",
	  "Start a session in this directory",
	  NULL, "[DIRECTORY]", FALSE,
	  NULL, "C-n", "C-x n", NULL, "b c", NULL },
	{ "new-session-worktree", "Sessions",
	  "Start a session in a new git worktree",
	  NULL, "[BRANCH]", FALSE,
	  NULL, "C-N", NULL, NULL, "b w", NULL },
	{ "next-session", "Sessions",
	  "Go to the next session",
	  NULL, NULL, TRUE,
	  NULL, "C-Page_Down", "C-x >", "C-x >|C-x Right", "b n", "J" },
	{ "previous-session", "Sessions",
	  "Go to the previous session",
	  NULL, NULL, TRUE,
	  NULL, "C-Page_Up", "C-x <", "C-x <|C-x Left", "b p", "K" },
	{ "close-session", "Sessions",
	  "Close this session",
	  NULL, NULL, FALSE,
	  NULL, "C-w", "C-x k", "C-x k", "b k", NULL },
	{ "rename-session", "Sessions",
	  "Rename this session",
	  NULL, "[TITLE]", FALSE,
	  NULL, "F2", NULL, NULL, "b r", NULL },
	{ "pin-session", "Sessions",
	  "Pin or unpin this session",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "b .", NULL },
	{ "snooze-session", "Sessions",
	  "Hide this session until later",
	  NULL, "[TIME]", FALSE,
	  NULL, NULL, NULL, NULL, "b z", NULL },
	{ "settle-session", "Sessions",
	  "Mark this session done, or not",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "b s", NULL },
	{ "archive-session", "Sessions",
	  "Archive this session, or bring it back",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "b a", NULL },
	{ "fork-session", "Sessions",
	  "Start a new session from this point",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "b f|e f", "F" },
	{ "clear-session", "Sessions",
	  "Empty the transcript and the history",
	  "clear", NULL, FALSE,
	  NULL, NULL, NULL, NULL, "b x", NULL },
	{ "reset-session", "Sessions",
	  "Start over in this session",
	  "reset", NULL, FALSE,
	  NULL, NULL, NULL, NULL, "b X", NULL },
	{ "export", "Sessions",
	  "Write the transcript to a file as text, markdown or org",
	  "export", "[text|markdown|org] [PATH]", FALSE,
	  NULL, "C-E", NULL, "C-x C-s", "b e|f s", NULL },
	{ "save-transcript", "Sessions",
	  "Write the transcript to a plain text file",
	  "save", "PATH", FALSE,
	  NULL, NULL, NULL, "C-x C-w", NULL, NULL },
	{ "import-sessions", "Sessions",
	  "Go on with a session of Claude Code, Codex or another program",
	  NULL, "[all]", FALSE,
	  NULL, NULL, NULL, NULL, "b I", NULL },
	{ "dashboard", "Sessions",
	  "Show or hide the dashboard",
	  "dashboard", NULL, FALSE,
	  "C-\\", NULL, NULL, NULL, "d", NULL },

	/* ---- Projects ---- */
	{ "switch-project", "Projects",
	  "Switch to another project",
	  NULL, "[NAME]", FALSE,
	  NULL, "C-K", NULL, NULL, "p p", NULL },
	{ "open-project", "Projects",
	  "Open a directory as a project",
	  "project", "[DIRECTORY]", FALSE,
	  NULL, "C-O", NULL, NULL, "p o", NULL },
	{ "change-directory", "Projects",
	  "Show or change the working directory",
	  "cwd", "[PATH]", FALSE,
	  NULL, NULL, NULL, NULL, "p c", NULL },
	{ "files", "Projects",
	  "Browse the project's files",
	  NULL, "[PATH]", FALSE,
	  NULL, "F4", NULL, "C-x d", "p f|f f", NULL },
	{ "project-scripts", "Projects",
	  "Run one of the project's scripts",
	  NULL, "[NAME]", FALSE,
	  NULL, "F5", NULL, NULL, "p s", NULL },
	{ "dev-servers", "Projects",
	  "Show the running dev servers and their ports",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "p d", NULL },
	{ "issues", "Projects",
	  "Browse the project's issues",
	  NULL, "[SEARCH]", FALSE,
	  NULL, NULL, NULL, NULL, "p i", NULL },
	{ "linked-items", "Projects",
	  "List the issues and pull requests linked here",
	  "links", NULL, FALSE,
	  NULL, NULL, NULL, NULL, "p l", NULL },
	{ "link-issue", "Projects",
	  "Link or unlink an issue",
	  "issue", "link|unlink URL", FALSE,
	  NULL, NULL, NULL, NULL, "p I", NULL },
	{ "link-pr", "Projects",
	  "Link or unlink a pull request",
	  "pr", "link|unlink URL", FALSE,
	  NULL, NULL, NULL, NULL, "p P", NULL },
	{ "work-on-issue", "Projects",
	  "Take a linked issue or pull request as the assignment",
	  "work", "[URL]", FALSE,
	  NULL, NULL, NULL, NULL, "p t", NULL },
	{ "worktrees", "Projects",
	  "List this repository's worktrees",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "p w", NULL },
	{ "worktree-clean", "Projects",
	  "Remove worktrees that are finished with",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "p W", NULL },

	/* ---- Search ---- */
	{ "search-transcript", "Search",
	  "Search this transcript as you type",
	  NULL, "[TEXT]", FALSE,
	  NULL, "C-f", "C-f", "C-s", "s s|/", "/" },
	{ "search-next", "Search",
	  "Go to the next match",
	  NULL, NULL, TRUE,
	  NULL, "F3", "F3", NULL, "s n", "n" },
	{ "search-previous", "Search",
	  "Go to the previous match",
	  NULL, NULL, TRUE,
	  NULL, "S-F3", NULL, NULL, "s p", "N" },
	{ "search-sessions", "Search",
	  "Search every session, old ones too",
	  NULL, "[TEXT]", FALSE,
	  NULL, "C-F", NULL, NULL, "s S|s a", "?" },

	/* ---- Transcript ---- */
	{ "select-next", "Transcript",
	  "Select the next block",
	  NULL, NULL, TRUE,
	  NULL, NULL, "C-n", NULL, NULL, "j" },
	{ "select-previous", "Transcript",
	  "Select the previous block",
	  NULL, NULL, TRUE,
	  NULL, NULL, NULL, NULL, NULL, "k" },
	{ "select-first", "Transcript",
	  "Select the first block",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, NULL, "g g" },
	{ "select-last", "Transcript",
	  "Select the last block",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, NULL, "G" },
	{ "select-none", "Transcript",
	  "Select nothing",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, NULL, "ESC" },
	{ "next-turn", "Transcript",
	  "Go to the next turn",
	  NULL, NULL, TRUE,
	  NULL, "M-Down", "M-Down", "C-c C-n", "e n", "}" },
	{ "previous-turn", "Transcript",
	  "Go to the previous turn",
	  NULL, NULL, TRUE,
	  NULL, "M-Up", "M-Up", "C-c C-p", "e p", "{" },
	{ "goto-turn", "Transcript",
	  "Go to a turn by its number",
	  NULL, "NUMBER", TRUE,
	  NULL, NULL, NULL, NULL, "e g", NULL },
	{ "follow-latest", "Transcript",
	  "Go to the latest output and follow it",
	  NULL, NULL, FALSE,
	  NULL, "C-End", "C-l", "C-l", NULL, NULL },
	{ "scroll-half-down", "Transcript",
	  "Scroll half a page down",
	  NULL, NULL, TRUE,
	  NULL, NULL, NULL, NULL, NULL, "C-d" },
	{ "scroll-half-up", "Transcript",
	  "Scroll half a page up",
	  NULL, NULL, TRUE,
	  NULL, NULL, NULL, NULL, NULL, "C-u" },
	{ "scroll-line-down", "Transcript",
	  "Scroll a line down",
	  NULL, NULL, TRUE,
	  NULL, NULL, NULL, NULL, NULL, "C-e" },
	{ "scroll-line-up", "Transcript",
	  "Scroll a line up",
	  NULL, NULL, TRUE,
	  NULL, NULL, NULL, NULL, NULL, "C-y" },
	{ "toggle-block", "Transcript",
	  "Expand or collapse the selected block",
	  NULL, NULL, FALSE,
	  NULL, NULL, "C-b", "C-c C-o", "e t", "TAB|z a" },
	{ "block-actions", "Transcript",
	  "Choose what to do with the selected block",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "e a", "RET" },
	{ "copy-block", "Transcript",
	  "Copy the selected block",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "e c", "y" },
	{ "copy-code", "Transcript",
	  "Copy a code block of the selected block",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "e y", "Y" },
	{ "copy-selection", "Transcript",
	  "Copy the selected text",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, "M-w", NULL, NULL },
	{ "quote-block", "Transcript",
	  "Quote the selected block in the draft",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "e q", ">" },
	{ "copy-prompt-link", "Transcript",
	  "Copy a link to the selected prompt",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "e l", NULL },
	{ "read-aloud", "Transcript",
	  "Read the selected block aloud, or stop",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "e s", NULL },
	{ "expand", "Transcript",
	  "Show what a line would send, without sending it",
	  "expand", "LINE", FALSE,
	  NULL, NULL, NULL, NULL, "e x", NULL },
	{ "todos", "Transcript",
	  "Show the todo list",
	  "todos", NULL, FALSE,
	  NULL, NULL, NULL, NULL, "o t", NULL },

	/* ---- Turns ---- */
	{ "send", "Turns",
	  "Send the draft",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, "C-c C-c", NULL, NULL },
	{ "queue-message", "Turns",
	  "Send the draft after the running turn",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, "C-c C-q", "i q", NULL },
	{ "steer", "Turns",
	  "Put the draft into the running turn",
	  NULL, "[TEXT]", FALSE,
	  NULL, "C-RET", NULL, "C-c C-s", "i s", NULL },
	{ "stop", "Turns",
	  "Stop the running turn",
	  NULL, NULL, FALSE,
	  NULL, "C-X", NULL, "C-c C-k", "k", NULL },
	{ "retry", "Turns",
	  "Send the last prompt again",
	  NULL, NULL, FALSE,
	  NULL, "C-R", NULL, "C-c C-r", "e r", "r" },
	{ "edit-from-here", "Turns",
	  "Edit a prompt and continue from there",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "e e", "e" },
	{ "rewind-files", "Turns",
	  "Put the files back as they were at this turn",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "e u", "u" },
	{ "side-question", "Turns",
	  "Ask a side question without disturbing the turn",
	  "btw", "QUESTION", FALSE,
	  NULL, NULL, NULL, "C-c C-b", "i b", NULL },
	{ "edit-queue", "Turns",
	  "Edit the queued messages",
	  "queue", NULL, FALSE,
	  "M-q", NULL, NULL, NULL, "i l", NULL },
	{ "decide", "Turns",
	  "Classify text with a decision model",
	  "decide", "--question QUESTION TEXT", FALSE,
	  NULL, NULL, NULL, NULL, "o !", NULL },

	/* ---- Waiting for you ---- */
	{ "approve", "Waiting for you",
	  "Allow what is waiting for permission",
	  NULL, NULL, FALSE,
	  NULL, "M-y", "M-y", NULL, "y", NULL },
	{ "approve-always", "Waiting for you",
	  "Allow it, and do not ask again for exactly this",
	  NULL, NULL, FALSE,
	  NULL, "M-a", "M-a", NULL, "Y", NULL },
	{ "deny", "Waiting for you",
	  "Refuse what is waiting for permission",
	  NULL, "[REASON]", FALSE,
	  NULL, "M-n", "M-n", NULL, "n", NULL },
	{ "answer-question", "Waiting for you",
	  "Answer the question that is waiting",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "r", NULL },
	{ "review-plan", "Waiting for you",
	  "Read the proposed plan, and accept or send it back",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "R", NULL },

	/* ---- Draft ---- */
	{ "focus-composer", "Draft",
	  "Go to the draft",
	  NULL, NULL, FALSE,
	  NULL, "C-l", NULL, NULL, "i i", "i|a|o" },
	{ "edit-in-editor", "Draft",
	  "Write the draft in your editor",
	  NULL, NULL, FALSE,
	  NULL, "C-g", "C-g", "C-c C-e", "'|i e", NULL },
	{ "clear-draft", "Draft",
	  "Empty the draft",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, "C-c C-u", "i x", NULL },
	{ "stash-draft", "Draft",
	  "Put the draft aside",
	  NULL, NULL, FALSE,
	  NULL, "C-S", "M-s", "C-c C-z", "i z", NULL },
	{ "pop-stash", "Draft",
	  "Bring a stashed draft back",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, "C-c C-y", "i p", NULL },
	{ "find-file", "Draft",
	  "Attach a file",
	  NULL, "[PATH]", FALSE,
	  NULL, "C-o", NULL, "C-x C-f|C-c C-a", "f a|.|i f", NULL },
	{ "attach-clipboard", "Draft",
	  "Attach the picture on the clipboard",
	  NULL, NULL, FALSE,
	  NULL, "C-V", "C-v", "C-c C-v", "f v|i v", NULL },
	{ "attach-window-capture", "Draft",
	  "Attach a picture of a window",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "f w|i w", NULL },
	{ "dictate", "Draft",
	  "Dictate into the draft, or stop",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, "C-c C-d", "i d", NULL },

	/* ---- Model and permissions ---- */
	{ "switch-model", "Model and permissions",
	  "Choose the model",
	  "model", "[MODEL]", FALSE,
	  NULL, "C-M", "M-m", NULL, "m m", NULL },
	{ "switch-provider", "Model and permissions",
	  "Choose the provider",
	  "provider", "[PROVIDER]", FALSE,
	  NULL, NULL, NULL, NULL, "m p", NULL },
	{ "switch-effort", "Model and permissions",
	  "Choose the reasoning effort",
	  "effort", "[LEVEL]", FALSE,
	  NULL, NULL, NULL, NULL, "m e", NULL },
	{ "permission-mode", "Model and permissions",
	  "Choose what runs without asking",
	  NULL, "[MODE]", FALSE,
	  NULL, NULL, NULL, NULL, "m a", NULL },
	{ "cycle-permission-mode", "Model and permissions",
	  "Go to the next permission mode",
	  NULL, NULL, FALSE,
	  "S-TAB", NULL, NULL, NULL, "m n", NULL },
	{ "plan-mode", "Model and permissions",
	  "Plan before acting, or stop planning",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "m l", NULL },
	{ "tools", "Model and permissions",
	  "List the tools the model can call",
	  "tools", NULL, FALSE,
	  NULL, NULL, NULL, NULL, "m t", NULL },
	{ "mcp-servers", "Model and permissions",
	  "Show the MCP servers and their tools",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "m s", NULL },
	{ "approvals", "Model and permissions",
	  "Show what you always allow, and take it back",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "m r", NULL },
	{ "providers", "Model and permissions",
	  "Show whether each provider is installed and signed in",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "m h", NULL },

	/* ---- Changes ---- */
	{ "diff-turn", "Changes",
	  "Show what this turn changed",
	  NULL, NULL, FALSE,
	  NULL, "F7", "F7", NULL, "v t", "D" },
	{ "diff-uncommitted", "Changes",
	  "Show every uncommitted change",
	  NULL, NULL, FALSE,
	  NULL, "F8", "F8", NULL, "v u|v v", NULL },
	{ "diff-branch", "Changes",
	  "Show what this branch changed",
	  NULL, "[BASE]", FALSE,
	  NULL, NULL, NULL, NULL, "v b", NULL },
	{ "diff-commits", "Changes",
	  "Show this branch's commits",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "v l", NULL },
	{ "comment-on-diff", "Changes",
	  "Comment on the selected lines of a diff",
	  NULL, "[TEXT]", FALSE,
	  NULL, NULL, NULL, NULL, "v ;", "c" },
	{ "git-commit", "Changes",
	  "Commit the changes",
	  NULL, "[MESSAGE]", FALSE,
	  NULL, NULL, NULL, NULL, "v c", NULL },
	{ "git-push", "Changes",
	  "Push this branch",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "v p", NULL },
	{ "create-pr", "Changes",
	  "Open a pull request for this branch",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "v r", NULL },
	{ "review-pr", "Changes",
	  "Check out a pull request and review it",
	  NULL, "[NUMBER|URL]", FALSE,
	  NULL, NULL, NULL, NULL, "v R", NULL },
	{ "merge-pr", "Changes",
	  "Merge this branch's pull request",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "v m", NULL },

	/* ---- Agents and schedules ---- */
	{ "agents", "Agents and schedules",
	  "Show the background agents and what they do",
	  "running", NULL, FALSE,
	  NULL, "C-G", NULL, NULL, "a a", NULL },
	{ "open-agent", "Agents and schedules",
	  "Open an agent's transcript",
	  NULL, "[ID]", FALSE,
	  NULL, NULL, NULL, NULL, "a o", NULL },
	{ "message-agent", "Agents and schedules",
	  "Send a message to an agent",
	  NULL, "[ID [TEXT]]", FALSE,
	  NULL, NULL, NULL, NULL, "a m", NULL },
	{ "fan-out", "Agents and schedules",
	  "Give one task to several agents",
	  NULL, "[TASK]", FALSE,
	  NULL, NULL, NULL, NULL, "a f", NULL },
	{ "kill-agent", "Agents and schedules",
	  "Stop an agent",
	  "kill", "[ID|all]", FALSE,
	  NULL, NULL, NULL, NULL, "a k", NULL },
	{ "agent-profiles", "Agents and schedules",
	  "List the agents you can start",
	  "agents", NULL, FALSE,
	  NULL, NULL, NULL, NULL, "a l", NULL },
	{ "skills", "Agents and schedules",
	  "List the skills",
	  "skills", "[NAME]", FALSE,
	  NULL, NULL, NULL, NULL, "a s", NULL },
	{ "loops", "Agents and schedules",
	  "Show the loops, or start one",
	  "loop", "[INTERVAL] [PROMPT]", FALSE,
	  NULL, "C-L", NULL, NULL, "l l", NULL },
	{ "goals", "Agents and schedules",
	  "Show the goals, or start one",
	  "goal", "[CONDITION]", FALSE,
	  NULL, NULL, NULL, NULL, "l g", NULL },
	{ "schedules", "Agents and schedules",
	  "Show what is scheduled",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "l s", NULL },
	{ "threads", "Agents and schedules",
	  "Show the threads that run without a window",
	  NULL, "[ID]", FALSE,
	  NULL, NULL, NULL, NULL, "l t", NULL },
	{ "resume-at-reset", "Agents and schedules",
	  "Continue when the usage limit resets",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "l r", NULL },

	/* ---- Context ---- */
	{ "context", "Context",
	  "Show what fills the context window",
	  "context", "[clear]", FALSE,
	  NULL, NULL, NULL, NULL, "x x", NULL },
	{ "compact", "Context",
	  "Summarise the history to free context",
	  "compact", "[INSTRUCTIONS|undo]", FALSE,
	  NULL, NULL, NULL, NULL, "x c", NULL },
	{ "usage", "Context",
	  "Show usage and what is left of it",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "x u", NULL },

	/* ---- Window ---- */
	{ "split-right", "Window",
	  "Show another session beside this one",
	  NULL, "[SESSION]", FALSE,
	  NULL, NULL, NULL, "C-x 3", "w v", NULL },
	{ "split-below", "Window",
	  "Show another session below this one",
	  NULL, "[SESSION]", FALSE,
	  NULL, NULL, NULL, "C-x 2", "w s", NULL },
	{ "other-pane", "Window",
	  "Go to the next pane",
	  NULL, NULL, FALSE,
	  NULL, "F6", "F6", "C-x o", "w w", NULL },
	{ "close-pane", "Window",
	  "Close this pane",
	  NULL, NULL, FALSE,
	  NULL, "C-W", NULL, "C-x 0", "w d", NULL },
	{ "close-other-panes", "Window",
	  "Close every other pane",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, "C-x 1", "w o", NULL },
	{ "pop-out", "Window",
	  "Open this session in its own window",
	  NULL, NULL, FALSE,
	  NULL, NULL, NULL, NULL, "w p", NULL },
	{ "terminal", "Window",
	  "Show or hide the terminal",
	  NULL, NULL, FALSE,
	  NULL, "C-`", NULL, "C-c C-t", "o o", NULL },
	{ "toggle-sidebar", "Window",
	  "Show or hide the session list",
	  NULL, NULL, FALSE,
	  NULL, "F9", "C-x s", "C-x s", "t s", NULL },
	{ "toggle-panel", "Window",
	  "Show or hide the details panel",
	  NULL, NULL, FALSE,
	  NULL, "C-B", "C-x p", "C-x p", "t p", NULL },
	{ "themes", "Window",
	  "Choose a theme",
	  NULL, "[THEME]", FALSE,
	  NULL, "C-T", NULL, NULL, "t T", NULL },
	{ "next-theme", "Window",
	  "Use the next theme",
	  NULL, NULL, FALSE,
	  NULL, "C-t", "C-t", NULL, "t t", NULL },
	{ "preferences", "Window",
	  "Change the settings",
	  NULL, NULL, FALSE,
	  NULL, "C-,", NULL, NULL, "o p", NULL },
};

/* The leader's groups. "v" is version control: "g" is taken (see above). */
static const AiActionGroupLabel LEADER_LABELS[] = {
	{ "a", "+agents" },
	{ "b", "+session" },
	{ "e", "+message" },
	{ "f", "+file" },
	{ "h", "+help" },
	{ "i", "+draft" },
	{ "l", "+loops" },
	{ "m", "+model" },
	{ "o", "+open" },
	{ "p", "+project" },
	{ "q", "+quit" },
	{ "s", "+search" },
	{ "t", "+toggle" },
	{ "v", "+git" },
	{ "w", "+window" },
	{ "x", "+context" }
};

/* Private: every row, in the order they are listed to people. */
const AiActionRow *
ai_action_table_rows(gsize *n_rows)
{
	*n_rows = G_N_ELEMENTS(ACTIONS);
	return ACTIONS;
}

/* Private: the row of @name, or NULL. */
const AiActionRow *
ai_action_table_find(const gchar *name)
{
	gsize i;

	if (name == NULL)
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(ACTIONS); i++)
	{
		if (strcmp(ACTIONS[i].name, name) == 0)
			return &ACTIONS[i];
	}
	return NULL;
}

/* Private: the leader's group labels. */
const AiActionGroupLabel *
ai_action_table_leader_labels(gsize *n_labels)
{
	*n_labels = G_N_ELEMENTS(LEADER_LABELS);
	return LEADER_LABELS;
}

/**
 * ai_action_list_names:
 *
 * Every canonical action, in the order the documentation lists them:
 * grouped, the commonest first. A frontend registers a handler for each
 * one it can carry out (ai_actions_register()).
 *
 * Returns: (transfer full) (array zero-terminated=1): the names
 *
 * Since: 0.33.0
 */
gchar **
ai_action_list_names(void)
{
	gchar **names = g_new0(gchar *, G_N_ELEMENTS(ACTIONS) + 1);
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(ACTIONS); i++)
		names[i] = g_strdup(ACTIONS[i].name);
	return names;
}

/**
 * ai_action_is_known:
 * @name: (nullable): an action's name
 *
 * Returns: whether @name is a canonical action
 *
 * Since: 0.33.0
 */
gboolean
ai_action_is_known(const gchar *name)
{
	return ai_action_table_find(name) != NULL;
}

/**
 * ai_action_get_description:
 * @name: (nullable): an action's name
 *
 * Returns: (transfer none) (nullable): what it does, one line, or %NULL
 *   when @name is not a canonical action
 *
 * Since: 0.33.0
 */
const gchar *
ai_action_get_description(const gchar *name)
{
	const AiActionRow *row = ai_action_table_find(name);

	return row != NULL ? row->description : NULL;
}

/**
 * ai_action_get_group:
 * @name: (nullable): an action's name
 *
 * Returns: (transfer none) (nullable): the heading it is listed under
 *   ("Sessions"), or %NULL when @name is not a canonical action
 *
 * Since: 0.33.0
 */
const gchar *
ai_action_get_group(const gchar *name)
{
	const AiActionRow *row = ai_action_table_find(name);

	return row != NULL ? row->group : NULL;
}

/**
 * ai_action_get_argument_hint:
 * @name: (nullable): an action's name
 *
 * Returns: (transfer none) (nullable): what may follow the name
 *   ("[NAME]"; no brackets: it is needed), or %NULL for nothing
 *
 * Since: 0.33.0
 */
const gchar *
ai_action_get_argument_hint(const gchar *name)
{
	const AiActionRow *row = ai_action_table_find(name);

	return row != NULL ? row->argument : NULL;
}

/**
 * ai_action_dup_slash_names:
 * @name: (nullable): an action's name
 *
 * Returns: (transfer full) (array zero-terminated=1): the slash commands
 *   that mean the same, without the slash; empty when there is none
 *
 * Since: 0.33.0
 */
gchar **
ai_action_dup_slash_names(const gchar *name)
{
	const AiActionRow *row = ai_action_table_find(name);

	if (row == NULL || row->slash == NULL)
		return g_new0(gchar *, 1);
	return g_strsplit(row->slash, "|", -1);
}

/**
 * ai_action_takes_count:
 * @name: (nullable): an action's name
 *
 * Whether digits typed before its key are its argument: "5k" runs
 * select-previous with the argument "5".
 *
 * Returns: %TRUE when a count means something to it
 *
 * Since: 0.33.0
 */
gboolean
ai_action_takes_count(const gchar *name)
{
	const AiActionRow *row = ai_action_table_find(name);

	return row != NULL && row->count;
}

/* Whether @name is one of the '|'-separated words of @list. */
static gboolean
list_has(
	const gchar *list,
	const gchar *name
){
	g_auto(GStrv) words = NULL;

	if (list == NULL)
		return FALSE;
	words = g_strsplit(list, "|", -1);
	return g_strv_contains((const gchar * const *)words, name);
}

/**
 * ai_action_from_slash:
 * @slash: (nullable): a slash command's name, with or without its slash
 *
 * Returns: (transfer none) (nullable): the action that does the same, or
 *   %NULL when the command is not one of the built-in ones
 *
 * Since: 0.33.0
 */
const gchar *
ai_action_from_slash(const gchar *slash)
{
	gsize i;

	if (slash == NULL)
		return NULL;
	if (*slash == '/')
		slash++;
	if (*slash == '\0')
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(ACTIONS); i++)
	{
		if (list_has(ACTIONS[i].slash, slash))
			return ACTIONS[i].name;
	}
	return NULL;
}

/**
 * ai_action_name_is_valid:
 * @name: (nullable): a name
 *
 * Whether @name could be an action's: lower-case letters, digits and
 * dashes, starting with a letter, 64 characters at most. It need not be
 * in the table: frontends may have actions of their own.
 *
 * Returns: whether the name is well formed
 *
 * Since: 0.33.0
 */
gboolean
ai_action_name_is_valid(const gchar *name)
{
	const gchar *p;

	if (name == NULL || !g_ascii_islower(*name) || strlen(name) > 64)
		return FALSE;
	for (p = name; *p != '\0'; p++)
	{
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '-')
			return FALSE;
	}
	return TRUE;
}
