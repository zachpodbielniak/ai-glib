/*
 * ai-minibuffer.h - Prompts, completion, the echo area, messages
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * AiCandidateKind:
 * @AI_CANDIDATE_PLAIN: a choice
 * @AI_CANDIDATE_SESSION: a session (value: its id)
 * @AI_CANDIDATE_PROJECT: a project (value: its directory)
 * @AI_CANDIDATE_FILE: a file (value: its path)
 * @AI_CANDIDATE_DIRECTORY: a directory (value: its path with a trailing
 *   '/'): RET and TAB descend into it
 * @AI_CANDIDATE_ACTION: a named action, as M-x lists them (value: its name)
 * @AI_CANDIDATE_MODEL: a model (value: its id)
 * @AI_CANDIDATE_PROVIDER: a provider (value: its canonical name)
 * @AI_CANDIDATE_AGENT: a background agent or an agent profile
 * @AI_CANDIDATE_SKILL: a skill (value: its name)
 * @AI_CANDIDATE_COMMAND: a slash command (value: its name)
 * @AI_CANDIDATE_BRANCH: a git branch, a worktree or a commit
 * @AI_CANDIDATE_MESSAGE: a turn or a message found by search
 * @AI_CANDIDATE_DIFF: a changed file or a diff
 * @AI_CANDIDATE_SETTING: a setting (value: its key)
 * @AI_CANDIDATE_PROMPT_ACTION: something to do while the prompt stays
 *   open (ai_minibuffer_set_action_func()): "Search older sessions too".
 *   They come last in the candidates and are drawn under the others,
 *   always in view
 *
 * What a candidate stands for, for its icon or colour. Append-only.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_CANDIDATE_PLAIN,
	AI_CANDIDATE_SESSION,
	AI_CANDIDATE_PROJECT,
	AI_CANDIDATE_FILE,
	AI_CANDIDATE_DIRECTORY,
	AI_CANDIDATE_ACTION,
	AI_CANDIDATE_MODEL,
	AI_CANDIDATE_PROVIDER,
	AI_CANDIDATE_AGENT,
	AI_CANDIDATE_SKILL,
	AI_CANDIDATE_COMMAND,
	AI_CANDIDATE_BRANCH,
	AI_CANDIDATE_MESSAGE,
	AI_CANDIDATE_DIFF,
	AI_CANDIDATE_SETTING,
	AI_CANDIDATE_PROMPT_ACTION
} AiCandidateKind;

GType
ai_candidate_kind_get_type(void);

#define AI_TYPE_CANDIDATE_KIND (ai_candidate_kind_get_type())

/**
 * AiCandidate:
 *
 * One choice in a prompt: a label, a dimmed detail, the value it answers
 * with, its kind.
 *
 * Since: 0.32.0
 */
typedef struct _AiCandidate AiCandidate;

GType
ai_candidate_get_type(void);

#define AI_TYPE_CANDIDATE (ai_candidate_get_type())

AiCandidate *
ai_candidate_new(
	AiCandidateKind  kind,
	const gchar     *label,
	const gchar     *detail,
	const gchar     *value
);

AiCandidate *
ai_candidate_copy(const AiCandidate *self);

void
ai_candidate_free(AiCandidate *self);

AiCandidateKind
ai_candidate_get_kind(const AiCandidate *self);

const gchar *
ai_candidate_get_label(const AiCandidate *self);

const gchar *
ai_candidate_get_detail(const AiCandidate *self);

const gchar *
ai_candidate_get_value(const AiCandidate *self);

void
ai_candidate_set_icon(
	AiCandidate *self,
	const gchar *icon
);

const gchar *
ai_candidate_get_icon(const AiCandidate *self);

void
ai_candidate_set_disabled_reason(
	AiCandidate *self,
	const gchar *reason
);

const gchar *
ai_candidate_get_disabled_reason(const AiCandidate *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiCandidate, ai_candidate_free)

/**
 * AiMinibufferState:
 * @AI_MINIBUFFER_HIDDEN: nothing to show
 * @AI_MINIBUFFER_ECHO: a key sequence is half typed (the which-key list)
 * @AI_MINIBUFFER_MESSAGE: a message, for a few seconds
 * @AI_MINIBUFFER_PROMPT: a prompt reads an answer
 *
 * What the minibuffer shows.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_MINIBUFFER_HIDDEN,
	AI_MINIBUFFER_ECHO,
	AI_MINIBUFFER_MESSAGE,
	AI_MINIBUFFER_PROMPT
} AiMinibufferState;

GType
ai_minibuffer_state_get_type(void);

#define AI_TYPE_MINIBUFFER_STATE (ai_minibuffer_state_get_type())

/**
 * AiCompleter:
 * @input: what is typed
 * @query: (out) (transfer full) (nullable): what to match the candidates
 *   against (a file prompt: the part after the last '/'); %NULL: @input
 * @user_data: the completer's data
 *
 * Computes a prompt's candidates from its input. It runs on every key, on
 * the loop: it must not read a file or wait for anything. One whose
 * answers arrive later returns what it has and calls
 * ai_minibuffer_refresh() when there is more.
 *
 * Returns: (transfer full) (element-type AiCandidate): the candidates, in
 *   the order they show before anything is typed
 *
 * Since: 0.32.0
 */
typedef GList *(*AiCompleter)(
	const gchar  *input,
	gchar       **query,
	gpointer      user_data
);

/**
 * AiPromptDoneFunc:
 * @value: (nullable): the answer (a candidate's value, or the input), or
 *   %NULL when the prompt was cancelled
 * @candidate: (nullable): the candidate chosen, or %NULL
 * @user_data: the prompt's data
 *
 * A prompt finished. It is closed already, so this may open the next one.
 * For a prompt that takes several answers see ai_minibuffer_dup_answers().
 *
 * Since: 0.32.0
 */
typedef void (*AiPromptDoneFunc)(
	const gchar       *value,
	const AiCandidate *candidate,
	gpointer           user_data
);

/**
 * AiPromptActionFunc:
 * @candidate: the %AI_CANDIDATE_PROMPT_ACTION candidate chosen
 * @user_data: the prompt's data
 *
 * A prompt action was chosen; the prompt is still open, with what was
 * typed.
 *
 * Since: 0.32.0
 */
typedef void (*AiPromptActionFunc)(
	const AiCandidate *candidate,
	gpointer           user_data
);

/**
 * AiPromptPreviewFunc:
 * @candidate: (nullable): the candidate under the selection now, or %NULL
 *   when there is none any more: nothing matches, or the prompt was
 *   cancelled
 * @user_data: the preview's data
 *
 * Shows what choosing @candidate would do (a theme, a session), or puts
 * back what was there before when it is %NULL.
 *
 * Since: 0.32.0
 */
typedef void (*AiPromptPreviewFunc)(
	const AiCandidate *candidate,
	gpointer           user_data
);

/**
 * AiPromptSearchFunc:
 * @input: what is searched for
 * @direction: 0 when @input changed; 1 to go to the next match, -1 to go
 *   to the one before
 * @user_data: the search's data
 *
 * A search prompt (ai_minibuffer_read_search()) changed.
 *
 * Since: 0.32.0
 */
typedef void (*AiPromptSearchFunc)(
	const gchar *input,
	gint         direction,
	gpointer     user_data
);

#define AI_TYPE_MINIBUFFER (ai_minibuffer_get_type())
G_DECLARE_FINAL_TYPE(AiMinibuffer, ai_minibuffer, AI, MINIBUFFER, GObject)

AiMinibuffer *
ai_minibuffer_new(void);

void
ai_minibuffer_read(
	AiMinibuffer     *self,
	const gchar      *name,
	const gchar      *prompt,
	const gchar      *initial,
	GList            *candidates,
	gboolean          require_match,
	AiPromptDoneFunc  done,
	gpointer          done_data,
	GDestroyNotify    done_destroy
);

void
ai_minibuffer_read_file(
	AiMinibuffer     *self,
	const gchar      *name,
	const gchar      *prompt,
	const gchar      *initial,
	const gchar      *directory,
	gboolean          directories_only,
	AiPromptDoneFunc  done,
	gpointer          done_data,
	GDestroyNotify    done_destroy
);

void
ai_minibuffer_read_search(
	AiMinibuffer       *self,
	const gchar        *name,
	const gchar        *prompt,
	const gchar        *initial,
	AiPromptDoneFunc    done,
	gpointer            done_data,
	GDestroyNotify      done_destroy
);

void
ai_minibuffer_set_search_func(
	AiMinibuffer       *self,
	AiPromptSearchFunc  func,
	gpointer            user_data,
	GDestroyNotify      destroy
);

void
ai_minibuffer_set_completer(
	AiMinibuffer   *self,
	AiCompleter     completer,
	gpointer        user_data,
	GDestroyNotify  destroy
);

void
ai_minibuffer_set_candidates(
	AiMinibuffer *self,
	GList        *candidates,
	const gchar  *query
);

void
ai_minibuffer_set_action_func(
	AiMinibuffer       *self,
	AiPromptActionFunc  func,
	gpointer            user_data,
	GDestroyNotify      destroy
);

void
ai_minibuffer_set_preview_func(
	AiMinibuffer        *self,
	AiPromptPreviewFunc  func,
	gpointer             user_data,
	GDestroyNotify       destroy
);

void
ai_minibuffer_set_multiple(
	AiMinibuffer *self,
	gboolean      multiple
);

gboolean
ai_minibuffer_get_multiple(AiMinibuffer *self);

gboolean
ai_minibuffer_is_marked(
	AiMinibuffer *self,
	guint         index
);

guint
ai_minibuffer_get_n_marked(AiMinibuffer *self);

void
ai_minibuffer_toggle_mark(
	AiMinibuffer *self,
	guint         index
);

GList *
ai_minibuffer_dup_answers(AiMinibuffer *self);

void
ai_minibuffer_set_prefer_input(
	AiMinibuffer *self,
	gboolean      prefer_input
);

void
ai_minibuffer_set_note(
	AiMinibuffer *self,
	const gchar  *note
);

const gchar *
ai_minibuffer_get_note(AiMinibuffer *self);

gboolean
ai_minibuffer_get_require_match(AiMinibuffer *self);

void
ai_minibuffer_refresh(AiMinibuffer *self);

gboolean
ai_minibuffer_select(
	AiMinibuffer *self,
	const gchar  *value
);

void
ai_minibuffer_choose(
	AiMinibuffer *self,
	guint         index
);

void
ai_minibuffer_cancel(AiMinibuffer *self);

gboolean
ai_minibuffer_handle_key(
	AiMinibuffer *self,
	const gchar  *key
);

void
ai_minibuffer_insert(
	AiMinibuffer *self,
	const gchar  *text
);

void
ai_minibuffer_echo(
	AiMinibuffer *self,
	const gchar  *sequence,
	GList        *hints
);

void
ai_minibuffer_message(
	AiMinibuffer *self,
	const gchar  *text
);

guint
ai_minibuffer_get_which_key_delay(AiMinibuffer *self);

void
ai_minibuffer_set_plain_keys(
	AiMinibuffer *self,
	gboolean      plain
);

void
ai_minibuffer_set_which_key_delay(
	AiMinibuffer *self,
	guint         delay_ms
);

AiMinibufferState
ai_minibuffer_get_state(AiMinibuffer *self);

const gchar *
ai_minibuffer_get_name(AiMinibuffer *self);

const gchar *
ai_minibuffer_get_prompt(AiMinibuffer *self);

const gchar *
ai_minibuffer_get_input(AiMinibuffer *self);

guint
ai_minibuffer_get_cursor(AiMinibuffer *self);

gboolean
ai_minibuffer_get_searching(AiMinibuffer *self);

guint
ai_minibuffer_get_n_matches(AiMinibuffer *self);

const AiCandidate *
ai_minibuffer_get_match(
	AiMinibuffer *self,
	guint         index
);

guint *
ai_minibuffer_dup_match_positions(
	AiMinibuffer *self,
	guint         index,
	gboolean      detail,
	gsize        *n_positions
);

gint
ai_minibuffer_get_selected(AiMinibuffer *self);

guint
ai_minibuffer_get_n_actions(AiMinibuffer *self);

guint
ai_minibuffer_get_first_visible(
	AiMinibuffer *self,
	guint         rows
);

const gchar *
ai_minibuffer_get_sequence(AiMinibuffer *self);

GList *
ai_minibuffer_dup_hints(AiMinibuffer *self);

const gchar *
ai_minibuffer_get_message(AiMinibuffer *self);

GList *
ai_minibuffer_dup_history(
	AiMinibuffer *self,
	const gchar  *name
);

void
ai_minibuffer_set_history(
	AiMinibuffer *self,
	const gchar  *name,
	GList        *entries
);

gchar **
ai_minibuffer_list_histories(AiMinibuffer *self);

GList *
ai_minibuffer_complete_files(
	const gchar  *input,
	const gchar  *directory,
	gboolean      directories_only,
	gchar       **query
);

gchar *
ai_minibuffer_expand_path(
	const gchar *path,
	const gchar *directory
);

G_END_DECLS
