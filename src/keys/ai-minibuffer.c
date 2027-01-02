/*
 * ai-minibuffer.c - Prompts, completion, the echo area, messages
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib. Ported from lattice's
 * lattice-minibuffer.c (same author, same licence), and extended.
 *
 * The toolkit-neutral state of the minibuffer at the bottom of a window,
 * as Emacs has it. A frontend only draws it (following ::changed and the
 * getters) and hands it keys.
 *
 *   - Prompts (ai_minibuffer_read()): a question, an input line with a
 *     cursor, candidates narrowed as you type (ai_fuzzy_match()), the
 *     selected one. Candidates are fixed, replaced by the caller as its
 *     answers come in (ai_minibuffer_set_candidates()), or computed from
 *     the input (ai_minibuffer_set_completer()).
 *     A prompt may also have a note under the matches, prompt actions
 *     (rows that do something while it stays open, always in view), a
 *     preview of what the selected candidate would do, several answers,
 *     and a history of its own, kept by the prompt's name.
 *   - Search prompts (ai_minibuffer_read_search()): no candidates; each
 *     change, and each "next" and "previous", goes to the caller, who
 *     searches in place and says how far in a note ("3 of 17").
 *   - The echo area (ai_minibuffer_echo()): a half-typed key sequence and
 *     every key that may follow (which-key), at once or after a delay.
 *   - Messages (ai_minibuffer_message()): for three seconds.
 *
 * Keys in a prompt (ai_minibuffer_handle_key()):
 *
 *   printable keys, SPC       type
 *   DEL / Delete, C-d         delete before / under the cursor
 *   Left C-b, Right C-f       move; Home C-a, End C-e to the ends
 *   C-K, M-k                  delete to the end (a terminal has no C-K)
 *   C-u                       clear
 *   C-w, M-DEL                delete a word; a path component counts
 *   TAB                       complete: the selected candidate's text; a
 *                             directory: descend into it
 *   C-j C-n Down, C-k C-p Up  the next / previous candidate
 *   Page_Down C-v, Page_Up M-v, M-<, M->   ten down / up, first / last
 *   C-SPC                     mark the candidate, where a prompt takes
 *                             several answers
 *   RET                       the marked candidates; else the selected one
 *                             (a directory: descend; a prompt action: do
 *                             it, the prompt stays); else the input
 *   M-RET                     the input as typed
 *   M-p, M-n                  the prompt's history, back and forth
 *   C-g, ESC                  cancel
 *
 * C-y is the frontend's: it pastes the clipboard with
 * ai_minibuffer_insert().
 *
 * Ordering: a label equal to the query first, then labels starting with
 * it, then labels matching it, then candidates matching only through
 * their detail; within each by score, then the shorter label, then the
 * original order. With nothing typed, the original order.
 *
 * Callbacks may do anything, close the prompt or drop the minibuffer
 * included: each one's data is referenced for the time it runs, and what
 * follows checks that the prompt is still the same one (prompt_serial).
 */

#include "config.h"

#include "keys/ai-minibuffer.h"
#include "keys/ai-key.h"
#include "keys/ai-keymap.h"

#include <gio/gio.h>
#include <string.h>

#define MESSAGE_SECONDS  (3)
#define PAGE_STEP        (10)
#define MAX_FILES        (5000)
#define MAX_INPUT_CHARS  (4096)
#define MAX_HISTORY      (100)

struct _AiCandidate
{
	AiCandidateKind  kind;
	gchar           *label;
	gchar           *detail;
	gchar           *value;
	gchar           *icon;
	gchar           *disabled_reason;
};

G_DEFINE_BOXED_TYPE(AiCandidate, ai_candidate, ai_candidate_copy, ai_candidate_free)

/* A callback and its data, kept while it runs even if it is replaced. */
typedef struct
{
	gint            ref;
	GCallback       func;
	gpointer        data;
	GDestroyNotify  destroy;
} Hook;

typedef struct
{
	AiCandidate *candidate;     /* in self->candidates */
	guint       *label_pos;
	gsize        n_label_pos;
	guint       *detail_pos;
	gsize        n_detail_pos;
	gint         group;
	gint         score;
	glong        label_len;
	guint        order;
} Match;

struct _AiMinibuffer
{
	GObject     parent_instance;

	/* the prompt */
	gboolean    open;
	guint       prompt_serial;   /* another one for every prompt */
	gchar      *name;            /* its history's, or NULL */
	gchar      *prompt;
	GString    *input;
	guint       input_serial;    /* another one for every edit */
	guint       cursor;          /* characters */
	GPtrArray  *candidates;      /* AiCandidate*: what matches are made of */
	gchar      *query;           /* what to match instead of the input, or NULL */
	GPtrArray  *matches;         /* Match* */
	gint        selected;
	gboolean    moved;           /* the user (or the prompt) chose the selection */
	gint        anchor;          /* the list row in view while an action is selected */
	gboolean    require_match;
	gboolean    prefer_input;
	gboolean    multiple;
	gboolean    searching;
	GPtrArray  *marked;          /* AiCandidate*, in the order they were marked */
	gchar      *note;            /* a line under the matches, or NULL */
	gchar      *shown_value;     /* the selection last told about */
	gboolean    previewed;       /* the preview has something to put back */
	gint        history_at;      /* -1: what was typed */
	gchar      *history_draft;   /* what was typed, while in the history */
	Hook       *completer;
	Hook       *action;
	Hook       *preview;
	Hook       *search;
	Hook       *done;

	GList      *answers;         /* AiCandidate*: the last prompt's */
	GHashTable *histories;       /* name -> GPtrArray of gchar*, newest first */

	/* the echo area */
	gchar      *sequence;
	GList      *echo_hints;      /* AiKeyHint* */
	gboolean    hints_shown;
	guint       which_key_delay;
	gboolean    plain_keys;      /* "Enter", not "RET" */
	GSource    *echo_source;

	/* a message */
	gchar      *message;
	GSource    *message_source;
};

/**
 * AiMinibuffer:
 *
 * What a prompt, a which-key list or a message looks like now, and what
 * typing does to it.
 */
G_DEFINE_FINAL_TYPE(AiMinibuffer, ai_minibuffer, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_WHICH_KEY_DELAY,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

enum
{
	SIGNAL_CHANGED,
	SIGNAL_INPUT_CHANGED,
	SIGNAL_SELECTION_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ── enums and candidates ────────────────────────────────────────────── */

GType
ai_candidate_kind_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ AI_CANDIDATE_PLAIN, "AI_CANDIDATE_PLAIN", "plain" },
		{ AI_CANDIDATE_SESSION, "AI_CANDIDATE_SESSION", "session" },
		{ AI_CANDIDATE_PROJECT, "AI_CANDIDATE_PROJECT", "project" },
		{ AI_CANDIDATE_FILE, "AI_CANDIDATE_FILE", "file" },
		{ AI_CANDIDATE_DIRECTORY, "AI_CANDIDATE_DIRECTORY", "directory" },
		{ AI_CANDIDATE_ACTION, "AI_CANDIDATE_ACTION", "action" },
		{ AI_CANDIDATE_MODEL, "AI_CANDIDATE_MODEL", "model" },
		{ AI_CANDIDATE_PROVIDER, "AI_CANDIDATE_PROVIDER", "provider" },
		{ AI_CANDIDATE_AGENT, "AI_CANDIDATE_AGENT", "agent" },
		{ AI_CANDIDATE_SKILL, "AI_CANDIDATE_SKILL", "skill" },
		{ AI_CANDIDATE_COMMAND, "AI_CANDIDATE_COMMAND", "command" },
		{ AI_CANDIDATE_BRANCH, "AI_CANDIDATE_BRANCH", "branch" },
		{ AI_CANDIDATE_MESSAGE, "AI_CANDIDATE_MESSAGE", "message" },
		{ AI_CANDIDATE_DIFF, "AI_CANDIDATE_DIFF", "diff" },
		{ AI_CANDIDATE_SETTING, "AI_CANDIDATE_SETTING", "setting" },
		{ AI_CANDIDATE_PROMPT_ACTION, "AI_CANDIDATE_PROMPT_ACTION", "prompt-action" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
	{
		GType type = g_enum_register_static(g_intern_static_string("AiCandidateKind"), values);

		g_once_init_leave(&type_id, type);
	}
	return type_id;
}

GType
ai_minibuffer_state_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ AI_MINIBUFFER_HIDDEN, "AI_MINIBUFFER_HIDDEN", "hidden" },
		{ AI_MINIBUFFER_ECHO, "AI_MINIBUFFER_ECHO", "echo" },
		{ AI_MINIBUFFER_MESSAGE, "AI_MINIBUFFER_MESSAGE", "message" },
		{ AI_MINIBUFFER_PROMPT, "AI_MINIBUFFER_PROMPT", "prompt" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
	{
		GType type = g_enum_register_static(g_intern_static_string("AiMinibufferState"), values);

		g_once_init_leave(&type_id, type);
	}
	return type_id;
}

/**
 * ai_candidate_new:
 * @kind: what it stands for
 * @label: what is shown and matched
 * @detail: (nullable): shown dimmed after it, matched too (at half weight)
 * @value: (nullable): what choosing it answers with; %NULL: @label
 *
 * Returns: (transfer full): a candidate
 *
 * Since: 0.32.0
 */
AiCandidate *
ai_candidate_new(
	AiCandidateKind  kind,
	const gchar     *label,
	const gchar     *detail,
	const gchar     *value
){
	AiCandidate *self;

	g_return_val_if_fail(label != NULL, NULL);
	self = g_new0(AiCandidate, 1);
	self->kind = kind;
	self->label = g_strdup(label);
	self->detail = g_strdup(detail);
	self->value = g_strdup(value != NULL ? value : label);
	return self;
}

/**
 * ai_candidate_copy:
 * @self: an #AiCandidate
 *
 * Returns: (transfer full): a copy
 *
 * Since: 0.32.0
 */
AiCandidate *
ai_candidate_copy(const AiCandidate *self)
{
	AiCandidate *copy;

	g_return_val_if_fail(self != NULL, NULL);
	copy = ai_candidate_new(self->kind, self->label, self->detail, self->value);
	copy->icon = g_strdup(self->icon);
	copy->disabled_reason = g_strdup(self->disabled_reason);
	return copy;
}

/**
 * ai_candidate_free:
 * @self: (nullable): an #AiCandidate
 *
 * Since: 0.32.0
 */
void
ai_candidate_free(AiCandidate *self)
{
	if (self == NULL)
		return;
	g_free(self->label);
	g_free(self->detail);
	g_free(self->value);
	g_free(self->icon);
	g_free(self->disabled_reason);
	g_free(self);
}

/**
 * ai_candidate_get_kind:
 * @self: an #AiCandidate
 *
 * Returns: what it stands for
 *
 * Since: 0.32.0
 */
AiCandidateKind
ai_candidate_get_kind(const AiCandidate *self)
{
	g_return_val_if_fail(self != NULL, AI_CANDIDATE_PLAIN);
	return self->kind;
}

/**
 * ai_candidate_get_label:
 * @self: an #AiCandidate
 *
 * Returns: the label
 *
 * Since: 0.32.0
 */
const gchar *
ai_candidate_get_label(const AiCandidate *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->label;
}

/**
 * ai_candidate_get_detail:
 * @self: an #AiCandidate
 *
 * Returns: (nullable): the detail
 *
 * Since: 0.32.0
 */
const gchar *
ai_candidate_get_detail(const AiCandidate *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->detail;
}

/**
 * ai_candidate_get_value:
 * @self: an #AiCandidate
 *
 * Returns: the value it answers with
 *
 * Since: 0.32.0
 */
const gchar *
ai_candidate_get_value(const AiCandidate *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->value;
}

/**
 * ai_candidate_set_icon:
 * @self: an #AiCandidate
 * @icon: (nullable): a picture to draw beside the label: a themed icon's
 *   name ("folder-symbolic") or the absolute path of a local file.
 *   Anything else, an address above all, is ignored and leaves none
 *
 * A frontend that can draw pictures shows it small; the others show the
 * label alone, or a glyph by the candidate's kind.
 *
 * Since: 0.32.0
 */
void
ai_candidate_set_icon(
	AiCandidate *self,
	const gchar *icon
){
	const gchar *p;
	gboolean good = icon != NULL && *icon != '\0';

	g_return_if_fail(self != NULL);
	if (good && !g_path_is_absolute(icon))
	{
		for (p = icon; *p != '\0' && good; p++)
			good = g_ascii_isalnum(*p) || *p == '-' || *p == '_' || (*p == '.' && p != icon);
	}
	g_free(self->icon);
	self->icon = good ? g_strdup(icon) : NULL;
}

/**
 * ai_candidate_get_icon:
 * @self: an #AiCandidate
 *
 * Returns: (nullable): its picture, or %NULL
 *
 * Since: 0.32.0
 */
const gchar *
ai_candidate_get_icon(const AiCandidate *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->icon;
}

/**
 * ai_candidate_set_disabled_reason:
 * @self: an #AiCandidate
 * @reason: (nullable): why it cannot be chosen now ("Nothing is running"),
 *   or %NULL when it can
 *
 * A disabled candidate is still listed, drawn dimmed: knowing that
 * something exists and why it is off is worth more than not finding it.
 * Choosing it says @reason and leaves the prompt open.
 *
 * Since: 0.32.0
 */
void
ai_candidate_set_disabled_reason(
	AiCandidate *self,
	const gchar *reason
){
	g_return_if_fail(self != NULL);
	if (self->disabled_reason == reason)
		return;
	g_free(self->disabled_reason);
	self->disabled_reason = g_strdup(reason);
}

/**
 * ai_candidate_get_disabled_reason:
 * @self: an #AiCandidate
 *
 * Returns: (nullable): why it cannot be chosen now, or %NULL when it can
 *
 * Since: 0.32.0
 */
const gchar *
ai_candidate_get_disabled_reason(const AiCandidate *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->disabled_reason;
}

/* ── callbacks ───────────────────────────────────────────────────────── */

static Hook *
hook_new(
	GCallback       func,
	gpointer        data,
	GDestroyNotify  destroy
){
	Hook *hook = g_new0(Hook, 1);

	hook->ref = 1;
	hook->func = func;
	hook->data = data;
	hook->destroy = destroy;
	return hook;
}

static Hook *
hook_ref(Hook *hook)
{
	if (hook != NULL)
		hook->ref++;
	return hook;
}

static void
hook_unref(Hook *hook)
{
	if (--hook->ref > 0)
		return;
	if (hook->destroy != NULL)
		hook->destroy(hook->data);
	g_free(hook);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Hook, hook_unref)

/* Puts @func in @slot, or only frees its data when no prompt is open. */
static void
hook_set(
	AiMinibuffer    *self,
	Hook           **slot,
	GCallback        func,
	gpointer         data,
	GDestroyNotify   destroy
){
	g_autoptr(Hook) old = *slot;

	*slot = NULL;
	if (self->open && func != NULL)
		*slot = hook_new(func, data, destroy);
	else if (destroy != NULL)
		destroy(data);
}

/* ── the object ──────────────────────────────────────────────────────── */

static void
match_free(gpointer data)
{
	Match *m = data;

	g_free(m->label_pos);
	g_free(m->detail_pos);
	g_free(m);
}

static void
candidates_free(GList *list)
{
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
}

static void
hints_free(GList *list)
{
	g_list_free_full(list, (GDestroyNotify)ai_key_hint_free);
}

static void
changed(AiMinibuffer *self)
{
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* A source is torn down by pointer: its id means nothing outside the
 * context it was attached to, and that need not be the one current now. */
static void
clear_source(GSource **source)
{
	if (*source == NULL)
		return;
	g_source_destroy(*source);
	g_clear_pointer(source, g_source_unref);
}

static GSource *
start_timer(
	AiMinibuffer *self,
	guint         ms,
	GSourceFunc   func
){
	GSource *source = g_timeout_source_new(ms);

	g_source_set_callback(source, func, self, NULL);
	g_source_attach(source, g_main_context_get_thread_default());
	return source;
}

/* Forgets the prompt. The hooks go last: freeing one may run code. */
static void
clear_prompt(AiMinibuffer *self)
{
	Hook *hooks[5];
	guint i;

	self->open = FALSE;
	self->prompt_serial++;
	g_clear_pointer(&self->name, g_free);
	g_clear_pointer(&self->prompt, g_free);
	g_string_truncate(self->input, 0);
	self->cursor = 0;
	g_ptr_array_set_size(self->matches, 0);
	g_ptr_array_set_size(self->candidates, 0);
	g_ptr_array_set_size(self->marked, 0);
	g_clear_pointer(&self->query, g_free);
	self->selected = -1;
	self->moved = FALSE;
	self->anchor = 0;
	self->require_match = FALSE;
	self->prefer_input = FALSE;
	self->multiple = FALSE;
	self->searching = FALSE;
	self->previewed = FALSE;
	self->history_at = -1;
	g_clear_pointer(&self->history_draft, g_free);
	g_clear_pointer(&self->shown_value, g_free);
	g_clear_pointer(&self->note, g_free);
	hooks[0] = (Hook *)g_steal_pointer(&self->completer);
	hooks[1] = (Hook *)g_steal_pointer(&self->action);
	hooks[2] = (Hook *)g_steal_pointer(&self->preview);
	hooks[3] = (Hook *)g_steal_pointer(&self->search);
	hooks[4] = (Hook *)g_steal_pointer(&self->done);
	for (i = 0; i < G_N_ELEMENTS(hooks); i++)
	{
		if (hooks[i] != NULL)
			hook_unref(hooks[i]);
	}
}

static void
ai_minibuffer_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiMinibuffer *self = AI_MINIBUFFER(object);

	switch (prop_id)
	{
		case PROP_WHICH_KEY_DELAY:
			g_value_set_uint(value, self->which_key_delay);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_minibuffer_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiMinibuffer *self = AI_MINIBUFFER(object);

	switch (prop_id)
	{
		case PROP_WHICH_KEY_DELAY:
			self->which_key_delay = g_value_get_uint(value);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_minibuffer_dispose(GObject *object)
{
	AiMinibuffer *self = AI_MINIBUFFER(object);

	clear_source(&self->message_source);
	clear_source(&self->echo_source);
	/* nobody is asked anything any more: the callbacks do not run */
	if (self->open)
		clear_prompt(self);
	G_OBJECT_CLASS(ai_minibuffer_parent_class)->dispose(object);
}

static void
ai_minibuffer_finalize(GObject *object)
{
	AiMinibuffer *self = AI_MINIBUFFER(object);

	g_string_free(self->input, TRUE);
	g_ptr_array_unref(self->matches);
	g_ptr_array_unref(self->candidates);
	g_ptr_array_unref(self->marked);
	candidates_free(self->answers);
	g_hash_table_unref(self->histories);
	g_free(self->sequence);
	hints_free(self->echo_hints);
	g_free(self->message);
	G_OBJECT_CLASS(ai_minibuffer_parent_class)->finalize(object);
}

static void
ai_minibuffer_class_init(AiMinibufferClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = ai_minibuffer_dispose;
	object_class->finalize = ai_minibuffer_finalize;
	object_class->get_property = ai_minibuffer_get_property;
	object_class->set_property = ai_minibuffer_set_property;

	/**
	 * AiMinibuffer:which-key-delay:
	 *
	 * Milliseconds a half-typed sequence waits before the keys that may
	 * follow are listed (`ui.which-key-delay`); the keys typed so far show
	 * at once. 0, the default, lists them at once too.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_WHICH_KEY_DELAY] = g_param_spec_uint(
		"which-key-delay", "Which-key delay", "Milliseconds before the keys that may follow are listed",
		0, 60000, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiMinibuffer::changed:
	 * @self: the minibuffer
	 *
	 * Anything shown changed: draw it again from the getters.
	 *
	 * Since: 0.32.0
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                       0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/**
	 * AiMinibuffer::input-changed:
	 * @self: the minibuffer
	 * @input: what is typed now
	 *
	 * The open prompt's input changed. A caller that looks its candidates
	 * up elsewhere starts here and answers with
	 * ai_minibuffer_set_candidates().
	 *
	 * Since: 0.32.0
	 */
	signals[SIGNAL_INPUT_CHANGED] = g_signal_new("input-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                             0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * AiMinibuffer::selection-changed:
	 * @self: the minibuffer
	 * @candidate: (nullable): the candidate under the selection now, or
	 *   %NULL when there is none or the prompt closed
	 *
	 * Another candidate is selected.
	 *
	 * Since: 0.32.0
	 */
	signals[SIGNAL_SELECTION_CHANGED] = g_signal_new("selection-changed", G_TYPE_FROM_CLASS(klass),
	                                                 G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                                 G_TYPE_NONE, 1, AI_TYPE_CANDIDATE);
}

static void
ai_minibuffer_init(AiMinibuffer *self)
{
	self->input = g_string_new(NULL);
	self->matches = g_ptr_array_new_with_free_func(match_free);
	self->candidates = g_ptr_array_new_with_free_func((GDestroyNotify)ai_candidate_free);
	self->marked = g_ptr_array_new_with_free_func((GDestroyNotify)ai_candidate_free);
	self->histories = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	self->selected = -1;
	self->history_at = -1;
}

/**
 * ai_minibuffer_new:
 *
 * Returns: (transfer full): an empty minibuffer (one per window)
 *
 * Since: 0.32.0
 */
AiMinibuffer *
ai_minibuffer_new(void)
{
	return g_object_new(AI_TYPE_MINIBUFFER, NULL);
}

/* ── matching ────────────────────────────────────────────────────────── */

static gint
compare_matches(
	gconstpointer a,
	gconstpointer b
){
	const Match *x = *(const Match * const *)a;
	const Match *y = *(const Match * const *)b;

	if (x->group != y->group)
		return x->group - y->group;
	if (x->score != y->score)
		return y->score - x->score;
	if (x->label_len != y->label_len)
		return x->label_len < y->label_len ? -1 : 1;
	return x->order < y->order ? -1 : (x->order > y->order ? 1 : 0);
}

/* A prompt action must stay at the end whatever it matches like. */
static gint
compare_actions_last(
	gconstpointer a,
	gconstpointer b
){
	const Match *x = *(const Match * const *)a;
	const Match *y = *(const Match * const *)b;
	gboolean ax = x->candidate->kind == AI_CANDIDATE_PROMPT_ACTION;
	gboolean ay = y->candidate->kind == AI_CANDIDATE_PROMPT_ACTION;

	if (ax != ay)
		return ax ? 1 : -1;
	if (ax)
		return x->order < y->order ? -1 : (x->order > y->order ? 1 : 0);
	return compare_matches(a, b);
}

/* Matches @c against @query, or NULL when it does not. */
static Match *
match_candidate_new(
	AiCandidate *c,
	guint        order,
	const gchar *query,
	const gchar *folded_query
){
	Match *m = g_new0(Match, 1);

	m->candidate = c;
	m->order = order;
	/* an action is offered whatever was typed: it is about the typing */
	if (*query == '\0' || c->kind == AI_CANDIDATE_PROMPT_ACTION)
		return m;
	m->label_len = g_utf8_strlen(c->label, -1);
	if (ai_fuzzy_match(query, c->label, &m->score, &m->label_pos, &m->n_label_pos))
	{
		g_autofree gchar *folded = g_utf8_casefold(c->label, -1);

		m->group = strcmp(folded, folded_query) == 0 ? 0 : (g_str_has_prefix(folded, folded_query) ? 1 : 2);
		return m;
	}
	if (c->detail != NULL && ai_fuzzy_match(query, c->detail, &m->score, &m->detail_pos, &m->n_detail_pos))
	{
		m->score /= 2;
		m->group = 3;
		return m;
	}
	match_free(m);
	return NULL;
}

/* The candidates again (a completer's), then the matches and selection. */
static void
refresh(AiMinibuffer *self)
{
	g_autofree gchar *query = NULL;
	g_autofree gchar *folded_query = NULL;
	guint i;

	if (self->completer != NULL)
	{
		g_autoptr(Hook) hook = hook_ref(self->completer);
		guint serial = self->prompt_serial;
		GList *list;
		GList *l;

		list = ((AiCompleter)hook->func)(self->input->str, &query, hook->data);
		if (serial != self->prompt_serial)
		{
			/* it closed the prompt it was asked for */
			candidates_free(list);
			return;
		}
		g_ptr_array_set_size(self->matches, 0);
		g_ptr_array_set_size(self->candidates, 0);
		for (l = list; l != NULL; l = l->next)
			g_ptr_array_add(self->candidates, l->data);
		g_list_free(list);
	}
	if (query == NULL)
		query = g_strdup(self->query != NULL ? self->query : self->input->str);
	g_strstrip(query);
	folded_query = g_utf8_casefold(query, -1);
	g_ptr_array_set_size(self->matches, 0);
	for (i = 0; i < self->candidates->len; i++)
	{
		Match *m = match_candidate_new(g_ptr_array_index(self->candidates, i), i, query, folded_query);

		if (m != NULL)
			g_ptr_array_add(self->matches, m);
	}
	g_ptr_array_sort(self->matches, compare_actions_last);
	self->selected = self->matches->len > 0 ? 0 : -1;
	self->moved = FALSE;
	self->anchor = 0;
}

/* The candidate of match @index (which is in range). */
static AiCandidate *
match_at(
	AiMinibuffer *self,
	guint         index
){
	return ((Match *)g_ptr_array_index(self->matches, index))->candidate;
}

/* The selected candidate, or NULL. */
static AiCandidate *
selected_candidate(AiMinibuffer *self)
{
	if (self->selected < 0 || (guint)self->selected >= self->matches->len)
		return NULL;
	return match_at(self, (guint)self->selected);
}

/* How many matches are list rows: all but the actions at the end. */
static guint
list_rows(AiMinibuffer *self)
{
	guint n = self->matches->len;

	while (n > 0 && match_at(self, n - 1)->kind == AI_CANDIDATE_PROMPT_ACTION)
		n--;
	return n;
}

/* Selects match @index and remembers which list row stays in view. */
static void
select_index(
	AiMinibuffer *self,
	gint          index
){
	self->selected = index;
	self->moved = TRUE;
	if (index >= 0 && (guint)index < list_rows(self))
		self->anchor = index;
}

/* Selects the candidate with @value; FALSE when none has it. */
static gboolean
select_value(
	AiMinibuffer *self,
	const gchar  *value
){
	guint i;

	for (i = 0; i < self->matches->len; i++)
	{
		if (strcmp(match_at(self, i)->value, value) == 0)
		{
			select_index(self, (gint)i);
			return TRUE;
		}
	}
	return FALSE;
}

/* Tells the preview and ::selection-changed, when it is another one. */
static void
tell_selection(AiMinibuffer *self)
{
	AiCandidate *now = selected_candidate(self);
	g_autoptr(AiCandidate) copy = NULL;
	g_autoptr(Hook) hook = NULL;
	guint serial = self->prompt_serial;

	if (g_strcmp0(now != NULL ? now->value : NULL, self->shown_value) == 0)
		return;
	g_free(self->shown_value);
	self->shown_value = g_strdup(now != NULL ? now->value : NULL);
	/* a copy: what is told may change the candidates */
	copy = now != NULL ? ai_candidate_copy(now) : NULL;
	hook = hook_ref(self->preview);
	if (hook != NULL)
	{
		self->previewed = copy != NULL;
		((AiPromptPreviewFunc)hook->func)(copy, hook->data);
	}
	if (serial == self->prompt_serial)
		g_signal_emit(self, signals[SIGNAL_SELECTION_CHANGED], 0, copy);
}

/* Runs the search, when this is one. */
static void
tell_search(
	AiMinibuffer *self,
	gint          direction
){
	g_autoptr(Hook) hook = hook_ref(self->search);
	g_autofree gchar *input = NULL;

	if (hook == NULL)
		return;
	input = g_strdup(self->input->str);
	((AiPromptSearchFunc)hook->func)(input, direction, hook->data);
}

/*
 * After anything that may have changed the prompt: matches it again when
 * the input is another one than at @input_serial, tells whom it concerns,
 * and has it drawn. Each step is skipped once the prompt is not the one
 * it was about.
 */
static void
update(
	AiMinibuffer *self,
	guint         input_serial
){
	g_autoptr(AiMinibuffer) hold = g_object_ref(self);
	guint serial = self->prompt_serial;

	if (self->input_serial != input_serial)
	{
		g_autofree gchar *input = g_strdup(self->input->str);

		g_clear_pointer(&self->query, g_free);
		refresh(self);
		if (self->open && self->prompt_serial == serial)
			tell_search(self, 0);
		if (self->open && self->prompt_serial == serial)
			g_signal_emit(self, signals[SIGNAL_INPUT_CHANGED], 0, input);
	}
	if (self->open && self->prompt_serial == serial)
		tell_selection(self);
	changed(self);
}

/* ── history ─────────────────────────────────────────────────────────── */

static GPtrArray *
history_of(
	AiMinibuffer *self,
	const gchar  *name,
	gboolean      create
){
	GPtrArray *list = name != NULL ? g_hash_table_lookup(self->histories, name) : NULL;

	if (list == NULL && create && name != NULL)
	{
		list = g_ptr_array_new_with_free_func(g_free);
		g_hash_table_insert(self->histories, g_strdup(name), list);
	}
	return list;
}

static void
history_add(
	AiMinibuffer *self,
	const gchar  *name,
	const gchar  *text
){
	GPtrArray *list;
	guint i;

	if (name == NULL || text == NULL || *text == '\0')
		return;
	list = history_of(self, name, TRUE);
	/* once, where it was used last */
	for (i = 0; i < list->len; i++)
	{
		if (strcmp(g_ptr_array_index(list, i), text) == 0)
		{
			g_ptr_array_remove_index(list, i);
			break;
		}
	}
	g_ptr_array_insert(list, 0, g_strdup(text));
	if (list->len > MAX_HISTORY)
		g_ptr_array_set_size(list, MAX_HISTORY);
}

static void
set_input(
	AiMinibuffer *self,
	const gchar  *text
){
	if (strcmp(self->input->str, text) == 0)
	{
		self->cursor = (guint)g_utf8_strlen(text, -1);
		return;
	}
	g_string_assign(self->input, text);
	self->cursor = (guint)g_utf8_strlen(text, -1);
	self->input_serial++;
}

/* M-p (by 1, older) and M-n (by -1, newer; past the newest: the draft). */
static void
history_move(
	AiMinibuffer *self,
	gint          by
){
	GPtrArray *list = history_of(self, self->name, FALSE);
	gint at = self->history_at + by;

	if (list == NULL || list->len == 0 || at < -1 || at >= (gint)list->len)
		return;
	if (self->history_at == -1)
	{
		g_free(self->history_draft);
		self->history_draft = g_strdup(self->input->str);
	}
	self->history_at = at;
	set_input(self, at == -1 ? self->history_draft : g_ptr_array_index(list, (guint)at));
}

/**
 * ai_minibuffer_dup_history:
 * @self: an #AiMinibuffer
 * @name: a prompt's name
 *
 * Returns: (transfer full) (element-type utf8): what was answered to the
 *   prompts of that name, the newest first
 *
 * Since: 0.32.0
 */
GList *
ai_minibuffer_dup_history(
	AiMinibuffer *self,
	const gchar  *name
){
	GPtrArray *list;
	GList *out = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	list = history_of(self, name, FALSE);
	for (i = 0; list != NULL && i < list->len; i++)
		out = g_list_prepend(out, g_strdup(g_ptr_array_index(list, i)));
	return g_list_reverse(out);
}

/**
 * ai_minibuffer_set_history:
 * @self: an #AiMinibuffer
 * @name: a prompt's name
 * @entries: (nullable) (element-type utf8) (transfer none): its history,
 *   the newest first; the first 100 are kept
 *
 * Puts back a history saved with ai_minibuffer_dup_history().
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_history(
	AiMinibuffer *self,
	const gchar  *name,
	GList        *entries
){
	GPtrArray *list;
	GList *l;

	g_return_if_fail(AI_IS_MINIBUFFER(self));
	g_return_if_fail(name != NULL);
	list = history_of(self, name, TRUE);
	g_ptr_array_set_size(list, 0);
	for (l = entries; l != NULL && list->len < MAX_HISTORY; l = l->next)
	{
		const gchar *text = l->data;

		/* a saved file is not ours to trust */
		if (text != NULL && *text != '\0' && g_utf8_validate(text, -1, NULL) &&
		    g_utf8_strlen(text, -1) <= MAX_INPUT_CHARS)
			g_ptr_array_add(list, g_strdup(text));
	}
	self->history_at = -1;
}

static gint
compare_names(
	gconstpointer a,
	gconstpointer b
){
	return strcmp(*(const gchar * const *)a, *(const gchar * const *)b);
}

/**
 * ai_minibuffer_list_histories:
 * @self: an #AiMinibuffer
 *
 * Returns: (transfer full) (array zero-terminated=1): the prompt names
 *   that have a history, to save them all
 *
 * Since: 0.32.0
 */
gchar **
ai_minibuffer_list_histories(AiMinibuffer *self)
{
	GPtrArray *names;
	GHashTableIter iter;
	gpointer key;

	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	names = g_ptr_array_new();
	g_hash_table_iter_init(&iter, self->histories);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(names, g_strdup(key));
	g_ptr_array_sort(names, compare_names);
	g_ptr_array_add(names, NULL);
	return (gchar **)g_ptr_array_free(names, FALSE);
}

/* ── prompts ─────────────────────────────────────────────────────────── */

/* Opens a prompt; nothing is told or drawn yet. */
static void
open_prompt(
	AiMinibuffer     *self,
	const gchar      *name,
	const gchar      *prompt,
	const gchar      *initial,
	AiPromptDoneFunc  done,
	gpointer          done_data,
	GDestroyNotify    done_destroy
){
	if (self->open)
		ai_minibuffer_cancel(self);
	/* its callback opened another one: that one goes without a word, or
	 * two callers could cancel each other for ever */
	if (self->open)
		clear_prompt(self);
	self->open = TRUE;
	self->prompt_serial++;
	self->name = g_strdup(name);
	self->prompt = g_strdup(prompt);
	g_string_assign(self->input, initial != NULL && g_utf8_validate(initial, -1, NULL) ? initial : "");
	self->cursor = (guint)g_utf8_strlen(self->input->str, -1);
	self->done = hook_new(G_CALLBACK(done), done_data, done_destroy);
	clear_source(&self->echo_source);
	g_clear_pointer(&self->sequence, g_free);
	hints_free((GList *)g_steal_pointer(&self->echo_hints));
	self->hints_shown = FALSE;
	/* an old message would read as being about the new question */
	clear_source(&self->message_source);
	g_clear_pointer(&self->message, g_free);
}

static void
take_candidates(
	AiMinibuffer *self,
	GList        *candidates
){
	GList *l;

	g_ptr_array_set_size(self->matches, 0);
	g_ptr_array_set_size(self->candidates, 0);
	for (l = candidates; l != NULL; l = l->next)
		g_ptr_array_add(self->candidates, ai_candidate_copy(l->data));
}

/**
 * ai_minibuffer_read:
 * @self: an #AiMinibuffer
 * @name: (nullable): what the prompt is ("switch-session"): its history's
 *   name (M-p), and how a frontend knows which one is open; %NULL: no
 *   history
 * @prompt: what is asked ("Switch to session:")
 * @initial: (nullable): the input to start with
 * @candidates: (nullable) (element-type AiCandidate) (transfer none): the
 *   candidates (copied)
 * @require_match: whether only a candidate answers (the input alone is
 *   "[No match]")
 * @done: (scope notified) (closure done_data) (destroy done_destroy): the
 *   answer, or %NULL when cancelled
 * @done_data: for @done
 * @done_destroy: frees @done_data
 *
 * Opens a prompt; a prompt already open is cancelled first. What else it
 * can do is set right after: ai_minibuffer_set_completer(),
 * ai_minibuffer_set_multiple(), ai_minibuffer_set_preview_func(),
 * ai_minibuffer_set_action_func(), ai_minibuffer_set_note(),
 * ai_minibuffer_select().
 *
 * Since: 0.32.0
 */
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
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	g_return_if_fail(prompt != NULL && done != NULL);
	open_prompt(self, name, prompt, initial, done, done_data, done_destroy);
	self->require_match = require_match;
	take_candidates(self, candidates);
	refresh(self);
	update(self, self->input_serial);
}

/**
 * ai_minibuffer_read_search:
 * @self: an #AiMinibuffer
 * @name: (nullable): what the prompt is ("search-transcript"), for its
 *   history
 * @prompt: what is asked ("Search:")
 * @initial: (nullable): the input to start with
 * @done: (scope notified) (closure done_data) (destroy done_destroy): RET
 *   gives what was searched for, to stay at the match; C-g %NULL, to go
 *   back to where the search began
 * @done_data: for @done
 * @done_destroy: frees @done_data
 *
 * Opens an incremental search: what is typed is looked for at once, in
 * place, by the function ai_minibuffer_set_search_func() sets. C-s, C-n
 * and Down go to the next match, C-r, C-p and Up to the previous one; C-s
 * with nothing typed brings the last search back. The caller says how far
 * it is with ai_minibuffer_set_note() ("3 of 17").
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_read_search(
	AiMinibuffer       *self,
	const gchar        *name,
	const gchar        *prompt,
	const gchar        *initial,
	AiPromptDoneFunc    done,
	gpointer            done_data,
	GDestroyNotify      done_destroy
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	g_return_if_fail(prompt != NULL && done != NULL);
	open_prompt(self, name, prompt, initial, done, done_data, done_destroy);
	self->searching = TRUE;
	update(self, self->input_serial);
}

/**
 * ai_minibuffer_set_search_func:
 * @self: an #AiMinibuffer with an open search prompt
 * @func: (nullable) (scope notified) (closure user_data)
 *   (destroy destroy): called on every change, and to move between matches
 * @user_data: for @func
 * @destroy: frees @user_data
 *
 * Says who searches. When the prompt started with something typed, @func
 * is called for that at once.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_search_func(
	AiMinibuffer       *self,
	AiPromptSearchFunc  func,
	gpointer            user_data,
	GDestroyNotify      destroy
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	hook_set(self, &self->search, G_CALLBACK(func), user_data, destroy);
	if (self->open && self->input->len > 0)
		tell_search(self, 0);
}

/**
 * ai_minibuffer_set_completer:
 * @self: an #AiMinibuffer with an open prompt
 * @completer: (nullable) (scope notified) (closure user_data)
 *   (destroy destroy): computes the candidates from the input; %NULL: the
 *   ones there are stay
 * @user_data: for @completer
 * @destroy: frees @user_data
 *
 * Has the open prompt's candidates computed again on every key.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_completer(
	AiMinibuffer   *self,
	AiCompleter     completer,
	gpointer        user_data,
	GDestroyNotify  destroy
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	hook_set(self, &self->completer, G_CALLBACK(completer), user_data, destroy);
	ai_minibuffer_refresh(self);
}

/* Matches again without a change of input, the chosen selection kept. */
static void
refresh_keeping_selection(AiMinibuffer *self)
{
	g_autofree gchar *selected = NULL;
	guint serial = self->prompt_serial;
	gint anchor = self->anchor;

	if (self->moved && selected_candidate(self) != NULL)
		selected = g_strdup(selected_candidate(self)->value);
	refresh(self);
	if (self->prompt_serial != serial)
		return;
	if (selected != NULL && select_value(self, selected) && (guint)self->selected >= list_rows(self))
		self->anchor = anchor;
	update(self, self->input_serial);
}

/**
 * ai_minibuffer_set_candidates:
 * @self: an #AiMinibuffer with an open prompt
 * @candidates: (nullable) (element-type AiCandidate) (transfer none): the
 *   candidates (copied)
 * @query: (nullable): what to match them against instead of the input,
 *   until the input changes; "": show all of them in this order, for
 *   results something else already matched
 *
 * Replaces the open prompt's candidates: answers that arrived. A
 * candidate the user moved to stays selected while it is still there.
 * Does nothing without an open prompt.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_candidates(
	AiMinibuffer *self,
	GList        *candidates,
	const gchar  *query
){
	g_autofree gchar *selected = NULL;
	gboolean moved;

	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (!self->open)
		return;
	/* the selection points into what is about to go */
	moved = self->moved;
	if (selected_candidate(self) != NULL)
		selected = g_strdup(selected_candidate(self)->value);
	if (self->completer != NULL)
		hook_unref((Hook *)g_steal_pointer(&self->completer));
	take_candidates(self, candidates);
	g_free(self->query);
	self->query = g_strdup(query);
	refresh(self);
	if (moved && selected != NULL)
		select_value(self, selected);
	update(self, self->input_serial);
}

/**
 * ai_minibuffer_refresh:
 * @self: an #AiMinibuffer
 *
 * Asks an open prompt's completer for its candidates again, without a
 * change of input: for a completer whose answers arrive later. A
 * candidate the user moved to stays selected while it is still there.
 * Does nothing without an open prompt.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_refresh(AiMinibuffer *self)
{
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (self->open)
		refresh_keeping_selection(self);
}

/**
 * ai_minibuffer_set_action_func:
 * @self: an #AiMinibuffer with an open prompt
 * @func: (nullable) (scope notified) (closure user_data)
 *   (destroy destroy): what choosing a %AI_CANDIDATE_PROMPT_ACTION
 *   candidate does; %NULL for nothing
 * @user_data: for @func
 * @destroy: frees @user_data
 *
 * Lets an open prompt offer rows that act without closing it (searching
 * older sessions too): RET on one calls @func, and the prompt stays open
 * with the typed words. Forgotten when the prompt closes.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_action_func(
	AiMinibuffer       *self,
	AiPromptActionFunc  func,
	gpointer            user_data,
	GDestroyNotify      destroy
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	hook_set(self, &self->action, G_CALLBACK(func), user_data, destroy);
}

/**
 * ai_minibuffer_set_preview_func:
 * @self: an #AiMinibuffer with an open prompt
 * @func: (nullable) (scope notified) (closure user_data)
 *   (destroy destroy): told whenever another candidate is selected
 * @user_data: for @func
 * @destroy: frees @user_data
 *
 * Shows what the selected candidate would do while the user moves (a
 * theme, a session). @func is not called for the candidate that is
 * selected now, so select the current theme first
 * (ai_minibuffer_select()) and nothing flickers. When the prompt is
 * cancelled after a preview, @func is called with %NULL: put things back.
 * When it is answered it is not; the answer says what to do.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_preview_func(
	AiMinibuffer        *self,
	AiPromptPreviewFunc  func,
	gpointer             user_data,
	GDestroyNotify       destroy
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	hook_set(self, &self->preview, G_CALLBACK(func), user_data, destroy);
	/* The first candidate was selected before there was anybody to tell:
	 * the next key tells it, also when that key selects the same one. */
	g_clear_pointer(&self->shown_value, g_free);
}

/**
 * ai_minibuffer_set_multiple:
 * @self: an #AiMinibuffer with an open prompt
 * @multiple: whether it takes several answers
 *
 * C-SPC then marks candidates, and RET answers with all of them:
 * ai_minibuffer_dup_answers() in the prompt's callback, whose value is
 * the first one.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_multiple(
	AiMinibuffer *self,
	gboolean      multiple
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (!self->open || self->multiple == !!multiple)
		return;
	self->multiple = !!multiple;
	if (!multiple)
		g_ptr_array_set_size(self->marked, 0);
	changed(self);
}

/**
 * ai_minibuffer_get_multiple:
 * @self: an #AiMinibuffer
 *
 * Returns: whether the open prompt takes several answers
 *
 * Since: 0.32.0
 */
gboolean
ai_minibuffer_get_multiple(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), FALSE);
	return self->multiple;
}

/* Where @c is among the marked, or -1. */
static gint
marked_index(
	AiMinibuffer      *self,
	const AiCandidate *c
){
	guint i;

	for (i = 0; i < self->marked->len; i++)
	{
		const AiCandidate *m = g_ptr_array_index(self->marked, i);

		if (m->kind == c->kind && strcmp(m->value, c->value) == 0)
			return (gint)i;
	}
	return -1;
}

/**
 * ai_minibuffer_is_marked:
 * @self: an #AiMinibuffer
 * @index: below ai_minibuffer_get_n_matches()
 *
 * Returns: whether the @index'th match is marked
 *
 * Since: 0.32.0
 */
gboolean
ai_minibuffer_is_marked(
	AiMinibuffer *self,
	guint         index
){
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), FALSE);
	return index < self->matches->len && marked_index(self, match_at(self, index)) >= 0;
}

/**
 * ai_minibuffer_get_n_marked:
 * @self: an #AiMinibuffer
 *
 * Returns: how many candidates are marked, those not matching now included
 *
 * Since: 0.32.0
 */
guint
ai_minibuffer_get_n_marked(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), 0);
	return self->marked->len;
}

/* Marks or unmarks match @index, when it can be an answer. */
static void
toggle_mark(
	AiMinibuffer *self,
	guint         index
){
	const AiCandidate *c = match_at(self, index);
	gint at;

	if (!self->multiple || c->kind == AI_CANDIDATE_DIRECTORY || c->kind == AI_CANDIDATE_PROMPT_ACTION ||
	    c->disabled_reason != NULL)
		return;
	at = marked_index(self, c);
	if (at >= 0)
		g_ptr_array_remove_index(self->marked, (guint)at);
	else
		g_ptr_array_add(self->marked, ai_candidate_copy(c));
}

/**
 * ai_minibuffer_toggle_mark:
 * @self: an #AiMinibuffer
 * @index: below ai_minibuffer_get_n_matches()
 *
 * Marks or unmarks a match, as C-SPC on it would: a Ctrl+click on its
 * row. Does nothing in a prompt that takes one answer.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_toggle_mark(
	AiMinibuffer *self,
	guint         index
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (!self->open || index >= self->matches->len)
		return;
	toggle_mark(self, index);
	changed(self);
}

/**
 * ai_minibuffer_dup_answers:
 * @self: an #AiMinibuffer
 *
 * What the last prompt was answered with: the marked candidates in the
 * order they were marked, or the one chosen. It is there from the
 * prompt's callback on, until another prompt is answered.
 *
 * Returns: (transfer full) (element-type AiCandidate): the candidates;
 *   %NULL when the prompt was cancelled, or answered with the input
 *
 * Since: 0.32.0
 */
GList *
ai_minibuffer_dup_answers(AiMinibuffer *self)
{
	GList *out = NULL;
	GList *l;

	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	for (l = self->answers; l != NULL; l = l->next)
		out = g_list_prepend(out, ai_candidate_copy(l->data));
	return g_list_reverse(out);
}

/**
 * ai_minibuffer_set_prefer_input:
 * @self: an #AiMinibuffer with an open prompt
 * @prefer_input: whether RET answers with what is typed
 *
 * For a prompt where the typed text is the answer and the candidates are
 * help (a command line, a new branch's name): RET takes the input, unless
 * the user moved to a candidate. TAB completes as ever.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_prefer_input(
	AiMinibuffer *self,
	gboolean      prefer_input
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (self->open)
		self->prefer_input = prefer_input;
}

/**
 * ai_minibuffer_set_note:
 * @self: an #AiMinibuffer with an open prompt
 * @note: (nullable): plain text under the matches, or %NULL for none
 *
 * Says something about the open prompt's matches as a whole (how far
 * back a search reached, "3 of 17"). It shows until the prompt closes or
 * the note is replaced.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_note(
	AiMinibuffer *self,
	const gchar  *note
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (!self->open || g_strcmp0(note, self->note) == 0)
		return;
	g_free(self->note);
	self->note = g_strdup(note);
	changed(self);
}

/**
 * ai_minibuffer_get_note:
 * @self: an #AiMinibuffer
 *
 * Returns: (nullable): the open prompt's note (plain text)
 *
 * Since: 0.32.0
 */
const gchar *
ai_minibuffer_get_note(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	return self->note;
}

/**
 * ai_minibuffer_get_require_match:
 * @self: an #AiMinibuffer
 *
 * Returns: %TRUE when what is typed only narrows the list down; %FALSE
 *   when it can be the answer, and without a prompt
 *
 * Since: 0.32.0
 */
gboolean
ai_minibuffer_get_require_match(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), FALSE);
	return self->open && self->require_match;
}

/* What M-p brings back for an answer: what a person would type again. */
static const gchar *
history_text(
	const gchar       *value,
	const AiCandidate *candidate
){
	if (candidate == NULL || candidate->kind == AI_CANDIDATE_FILE || candidate->kind == AI_CANDIDATE_DIRECTORY)
		return value;
	return candidate->label;
}

/*
 * Closes the prompt and answers. @candidate is NULL for an answer that is
 * the input, and @value for a cancelled prompt. The callback runs last,
 * so it may open another prompt.
 */
static void
finish(
	AiMinibuffer      *self,
	const gchar       *value,
	const AiCandidate *candidate
){
	g_autoptr(AiMinibuffer) hold = g_object_ref(self);
	g_autoptr(AiCandidate) chosen = candidate != NULL ? ai_candidate_copy(candidate) : NULL;
	g_autofree gchar *answer = g_strdup(value);
	g_autoptr(Hook) done = hook_ref(self->done);
	g_autoptr(Hook) preview = hook_ref(self->preview);
	gboolean put_back = self->previewed && value == NULL;
	gboolean had_selection = self->shown_value != NULL;
	guint i;

	candidates_free((GList *)g_steal_pointer(&self->answers));
	if (answer != NULL)
	{
		if (self->marked->len > 0)
		{
			for (i = 0; i < self->marked->len; i++)
				self->answers = g_list_append(self->answers, ai_candidate_copy(g_ptr_array_index(self->marked, i)));
		}
		else if (chosen != NULL)
			self->answers = g_list_append(NULL, ai_candidate_copy(chosen));
		history_add(self, self->name, history_text(answer, chosen));
	}
	clear_prompt(self);
	if (put_back)
		((AiPromptPreviewFunc)preview->func)(NULL, preview->data);
	if (had_selection && !self->open)
		g_signal_emit(self, signals[SIGNAL_SELECTION_CHANGED], 0, NULL);
	changed(self);
	((AiPromptDoneFunc)done->func)(answer, chosen, done->data);
}

/**
 * ai_minibuffer_select:
 * @self: an #AiMinibuffer
 * @value: a candidate's value
 *
 * Moves the selection to the candidate with @value, as the arrow keys
 * would: it stays there while more candidates arrive, until something is
 * typed.
 *
 * Returns: whether there is such a candidate
 *
 * Since: 0.32.0
 */
gboolean
ai_minibuffer_select(
	AiMinibuffer *self,
	const gchar  *value
){
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), FALSE);
	g_return_val_if_fail(value != NULL, FALSE);
	if (!self->open || !select_value(self, value))
		return FALSE;
	update(self, self->input_serial);
	return TRUE;
}

/**
 * ai_minibuffer_cancel:
 * @self: an #AiMinibuffer
 *
 * Closes an open prompt without an answer (its callback gets %NULL).
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_cancel(AiMinibuffer *self)
{
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (self->open)
		finish(self, NULL, NULL);
}

/* ── editing ─────────────────────────────────────────────────────────── */

/* The byte offset of character @chars in the input. */
static gsize
byte_at(
	AiMinibuffer *self,
	guint         chars
){
	return (gsize)(g_utf8_offset_to_pointer(self->input->str, chars) - self->input->str);
}

static guint
input_chars(AiMinibuffer *self)
{
	return (guint)g_utf8_strlen(self->input->str, -1);
}

/* Deletes characters [from, to) of the input; the cursor goes to @from. */
static void
delete_range(
	AiMinibuffer *self,
	guint         from,
	guint         to
){
	gsize a;
	gsize b;

	if (to <= from)
		return;
	a = byte_at(self, from);
	b = byte_at(self, to);
	g_string_erase(self->input, (gssize)a, (gssize)(b - a));
	self->cursor = from;
	self->input_serial++;
}

/* Types @text at the cursor; what does not fit is not typed at all. */
static void
insert(
	AiMinibuffer *self,
	const gchar  *text
){
	g_autoptr(GString) clean = NULL;
	const gchar *p;
	guint n;

	if (*text == '\0' || !g_utf8_validate(text, -1, NULL))
		return;
	clean = g_string_new(NULL);
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		g_string_append_unichar(clean, g_unichar_iscntrl(c) || c == 0x2028 || c == 0x2029 ? ' ' : c);
	}
	n = (guint)g_utf8_strlen(clean->str, -1);
	if (input_chars(self) + n > MAX_INPUT_CHARS)
		return;
	g_string_insert(self->input, (gssize)byte_at(self, self->cursor), clean->str);
	self->cursor += n;
	self->input_serial++;
}

/**
 * ai_minibuffer_insert:
 * @self: an #AiMinibuffer
 * @text: (nullable): text to type at the cursor (a paste: newlines and
 *   controls become spaces)
 *
 * Types text into the open prompt, as a paste does.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_insert(
	AiMinibuffer *self,
	const gchar  *text
){
	guint before;

	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (!self->open || text == NULL)
		return;
	before = self->input_serial;
	insert(self, text);
	update(self, before);
}

/* Whether @c separates words (a path component counts as one). */
static gboolean
separator(gunichar c)
{
	return c == '/' || c == ' ' || c == '-' || c == '_' || c == '.' || c == ':';
}

/* C-w: back over separators, then over the word. */
static void
delete_word(AiMinibuffer *self)
{
	g_autofree gunichar *chars = g_utf8_to_ucs4_fast(self->input->str, -1, NULL);
	guint i = self->cursor;

	while (i > 0 && separator(chars[i - 1]))
		i--;
	while (i > 0 && !separator(chars[i - 1]))
		i--;
	delete_range(self, i, self->cursor);
}

static void
move_selection(
	AiMinibuffer *self,
	gint          by
){
	gint n = (gint)self->matches->len;
	gboolean actions = list_rows(self) < self->matches->len;

	if (n == 0)
		return;
	/* actions sit under the list: one step up from the first row reaches
	 * them without walking through every match, and one step down leads
	 * back to the first row */
	if (actions && by == -1 && self->selected == 0)
		select_index(self, n - 1);
	else if (actions && by == 1 && self->selected == n - 1)
		select_index(self, 0);
	else
		select_index(self, CLAMP(self->selected + by, 0, n - 1));
}

/* A search's "next" (1) or "previous" (-1). */
static void
step_search(
	AiMinibuffer *self,
	gint          direction
){
	GPtrArray *list = history_of(self, self->name, FALSE);

	/* with nothing typed, the last search again */
	if (self->input->len == 0)
	{
		if (list != NULL && list->len > 0)
			set_input(self, g_ptr_array_index(list, 0));
		return;
	}
	tell_search(self, direction);
}

/* RET, and a click. May close the prompt. */
static void
accept(AiMinibuffer *self)
{
	AiCandidate *c = selected_candidate(self);

	if (c != NULL && c->kind == AI_CANDIDATE_PROMPT_ACTION)
	{
		/* a copy: the action may change the candidates */
		g_autoptr(AiCandidate) chosen = ai_candidate_copy(c);
		g_autoptr(Hook) hook = hook_ref(self->action);

		self->moved = TRUE;
		if (chosen->disabled_reason != NULL)
			ai_minibuffer_message(self, chosen->disabled_reason);
		else if (hook != NULL)
			((AiPromptActionFunc)hook->func)(chosen, hook->data);
		return;
	}
	if (self->marked->len > 0)
	{
		g_autoptr(AiCandidate) first = ai_candidate_copy(g_ptr_array_index(self->marked, 0));

		finish(self, first->value, first);
		return;
	}
	if (self->searching || (self->prefer_input && !self->moved))
		c = NULL;
	if (c != NULL)
	{
		if (c->disabled_reason != NULL)
			ai_minibuffer_message(self, c->disabled_reason);
		else if (c->kind == AI_CANDIDATE_DIRECTORY)
			set_input(self, c->value);
		else
			finish(self, c->value, c);
		return;
	}
	if (self->require_match)
	{
		ai_minibuffer_message(self, "[No match]");
		return;
	}
	finish(self, self->input->str, NULL);
}

/**
 * ai_minibuffer_choose:
 * @self: an #AiMinibuffer
 * @index: below ai_minibuffer_get_n_matches()
 *
 * Chooses a match as RET on it would: a click on its row.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_choose(
	AiMinibuffer *self,
	guint         index
){
	g_autoptr(AiMinibuffer) hold = NULL;
	guint serial;
	guint before;

	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (!self->open || index >= self->matches->len)
		return;
	hold = g_object_ref(self);
	serial = self->prompt_serial;
	before = self->input_serial;
	select_index(self, (gint)index);
	accept(self);
	if (self->open && self->prompt_serial == serial)
		update(self, before);
}

/* What an editing key does to the input. FALSE: it is not one. */
static gboolean
edit_key(
	AiMinibuffer *self,
	const gchar  *key
){
	guint n = input_chars(self);

	if (strcmp(key, "DEL") == 0)
	{
		if (self->cursor > 0)
			delete_range(self, self->cursor - 1, self->cursor);
	}
	else if (strcmp(key, "Delete") == 0 || strcmp(key, "C-d") == 0)
		delete_range(self, self->cursor, MIN(self->cursor + 1, n));
	else if (strcmp(key, "Left") == 0 || strcmp(key, "C-b") == 0)
		self->cursor = self->cursor > 0 ? self->cursor - 1 : 0;
	else if (strcmp(key, "Right") == 0 || strcmp(key, "C-f") == 0)
		self->cursor = MIN(self->cursor + 1, n);
	else if (strcmp(key, "Home") == 0 || strcmp(key, "C-a") == 0)
		self->cursor = 0;
	else if (strcmp(key, "End") == 0 || strcmp(key, "C-e") == 0)
		self->cursor = n;
	else if (strcmp(key, "C-K") == 0 || strcmp(key, "M-k") == 0)
		delete_range(self, self->cursor, n);
	else if (strcmp(key, "C-u") == 0)
		delete_range(self, 0, n);
	else if (strcmp(key, "C-w") == 0 || strcmp(key, "M-DEL") == 0)
		delete_word(self);
	else if (strcmp(key, "M-p") == 0)
		history_move(self, 1);
	else if (strcmp(key, "M-n") == 0)
		history_move(self, -1);
	else if (strcmp(key, "SPC") == 0)
		insert(self, " ");
	else if (g_utf8_strlen(key, -1) == 1)
		insert(self, key);
	else
		return FALSE;
	return TRUE;
}

/* What a key that moves does. */
static void
move_key(
	AiMinibuffer *self,
	const gchar  *key
){
	static const struct
	{
		const gchar *key;
		gint         by;
		gint         search;
	} moves[] = {
		{ "C-j", 1, 1 }, { "C-n", 1, 1 }, { "Down", 1, 1 }, { "C-s", 0, 1 },
		{ "C-k", -1, -1 }, { "C-p", -1, -1 }, { "Up", -1, -1 }, { "C-r", 0, -1 },
		{ "Page_Down", PAGE_STEP, 1 }, { "C-v", PAGE_STEP, 1 },
		{ "Page_Up", -PAGE_STEP, -1 }, { "M-v", -PAGE_STEP, -1 },
		{ "M-<", -G_MAXINT / 2, 0 }, { "M->", G_MAXINT / 2, 0 }
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(moves); i++)
	{
		if (strcmp(key, moves[i].key) != 0)
			continue;
		if (self->searching && moves[i].search != 0)
			step_search(self, moves[i].search);
		else if (!self->searching && moves[i].by != 0)
			move_selection(self, moves[i].by);
		return;
	}
}

/**
 * ai_minibuffer_handle_key:
 * @self: an #AiMinibuffer
 * @key: (nullable): a key's canonical name (ai_key_name())
 *
 * Handles a key while a prompt is open (see the top of this file).
 *
 * Returns: whether the key was the minibuffer's: every key is while a
 *   prompt is open, except C-y (the frontend pastes); none otherwise
 *
 * Since: 0.32.0
 */
gboolean
ai_minibuffer_handle_key(
	AiMinibuffer *self,
	const gchar  *key
){
	g_autoptr(AiMinibuffer) hold = NULL;
	guint serial;
	guint before;

	g_return_val_if_fail(AI_IS_MINIBUFFER(self), FALSE);
	if (!self->open || key == NULL || *key == '\0' || strcmp(key, "C-y") == 0)
		return FALSE;
	hold = g_object_ref(self);
	serial = self->prompt_serial;
	before = self->input_serial;
	if (strcmp(key, "C-g") == 0 || strcmp(key, "ESC") == 0)
	{
		ai_minibuffer_message(self, "Quit");
		if (self->open && self->prompt_serial == serial)
			finish(self, NULL, NULL);
		return TRUE;
	}
	if (strcmp(key, "RET") == 0)
		accept(self);
	else if (strcmp(key, "M-RET") == 0)
	{
		if (self->require_match)
			accept(self);
		else
			finish(self, self->input->str, NULL);
	}
	else if (strcmp(key, "TAB") == 0)
	{
		const AiCandidate *c = selected_candidate(self);

		/* an action has no text to complete to: the typed words stay */
		if (c != NULL && c->kind != AI_CANDIDATE_PROMPT_ACTION)
		{
			g_autofree gchar *text = g_strdup(c->kind == AI_CANDIDATE_FILE || c->kind == AI_CANDIDATE_DIRECTORY
			                                  ? c->value : c->label);

			set_input(self, text);
		}
	}
	else if (strcmp(key, "C-SPC") == 0)
	{
		if (self->multiple && self->selected >= 0)
		{
			toggle_mark(self, (guint)self->selected);
			if ((guint)self->selected + 1 < list_rows(self))
				move_selection(self, 1);
		}
	}
	else if (!edit_key(self, key))
		move_key(self, key);
	/* any other key (a chord the prompt has no use for) is swallowed */
	if (self->open && self->prompt_serial == serial)
		update(self, before);
	return TRUE;
}

/* ── the echo area and messages ──────────────────────────────────────── */

static gboolean
on_echo_timeout(gpointer user_data)
{
	AiMinibuffer *self = user_data;

	g_clear_pointer(&self->echo_source, g_source_unref);
	self->hints_shown = TRUE;
	changed(self);
	return G_SOURCE_REMOVE;
}

/**
 * ai_minibuffer_echo:
 * @self: an #AiMinibuffer
 * @sequence: (nullable): the half-typed keys ("C-x"); %NULL closes the
 *   echo area
 * @hints: (nullable) (element-type AiKeyHint) (transfer none): the keys
 *   that may follow (ai_keymap_dup_continuations())
 *
 * Shows a half-typed sequence at once and @hints after
 * #AiMinibuffer:which-key-delay. Once they show, the next key's list
 * follows without a delay.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_echo(
	AiMinibuffer *self,
	const gchar  *sequence,
	GList        *hints
){
	GList *copy = NULL;
	GList *l;

	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (sequence == NULL && self->sequence == NULL)
		return;
	for (l = sequence != NULL ? hints : NULL; l != NULL; l = l->next)
		copy = g_list_prepend(copy, ai_key_hint_copy(l->data));
	hints_free(self->echo_hints);
	self->echo_hints = g_list_reverse(copy);
	g_free(self->sequence);
	self->sequence = g_strdup(sequence);
	clear_source(&self->echo_source);
	if (sequence == NULL)
		self->hints_shown = FALSE;
	else if (self->which_key_delay == 0)
		self->hints_shown = TRUE;
	else if (!self->hints_shown)
		self->echo_source = start_timer(self, self->which_key_delay, on_echo_timeout);
	changed(self);
}

/**
 * ai_minibuffer_get_which_key_delay:
 * @self: an #AiMinibuffer
 *
 * Returns: #AiMinibuffer:which-key-delay
 *
 * Since: 0.32.0
 */
guint
ai_minibuffer_get_which_key_delay(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), 0);
	return self->which_key_delay;
}

/**
 * ai_minibuffer_set_which_key_delay:
 * @self: an #AiMinibuffer
 * @delay_ms: milliseconds; 0 for none
 *
 * Sets #AiMinibuffer:which-key-delay.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_which_key_delay(
	AiMinibuffer *self,
	guint         delay_ms
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	g_object_set(self, "which-key-delay", MIN(delay_ms, 60000u), NULL);
}

/**
 * ai_minibuffer_set_plain_keys:
 * @self: an #AiMinibuffer
 * @plain: whether ai_minibuffer_dup_hints() names keys as a desktop does
 *
 * "Enter", "Esc" and the arrows for somebody who has not chosen an editor's
 * keys; "RET", "C-g" and "C-j" for the others. Every key works either way.
 * #AiActions sets it from the profile of its keymap.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_set_plain_keys(
	AiMinibuffer *self,
	gboolean      plain
){
	g_return_if_fail(AI_IS_MINIBUFFER(self));
	self->plain_keys = plain != FALSE;
}

static gboolean
on_message_timeout(gpointer user_data)
{
	AiMinibuffer *self = user_data;

	g_clear_pointer(&self->message_source, g_source_unref);
	g_clear_pointer(&self->message, g_free);
	changed(self);
	return G_SOURCE_REMOVE;
}

/**
 * ai_minibuffer_message:
 * @self: an #AiMinibuffer
 * @text: (nullable): what to say (plain text), for three seconds; %NULL
 *   clears the message
 *
 * While a prompt is open the message is shown beside its input ("[No
 * match]"). "Quit" again while "Quit" still shows clears it instead: a
 * second C-g dismisses the message, as the user does not want to wait it
 * out.
 *
 * Since: 0.32.0
 */
void
ai_minibuffer_message(
	AiMinibuffer *self,
	const gchar  *text
){
	gchar *copy;

	g_return_if_fail(AI_IS_MINIBUFFER(self));
	if (text != NULL && !self->open && strcmp(text, "Quit") == 0 && g_strcmp0(self->message, "Quit") == 0)
		text = NULL;
	copy = g_strdup(text);
	clear_source(&self->message_source);
	g_free(self->message);
	self->message = copy;
	if (copy != NULL)
		self->message_source = start_timer(self, MESSAGE_SECONDS * 1000, on_message_timeout);
	changed(self);
}

/* ── getters ─────────────────────────────────────────────────────────── */

/**
 * ai_minibuffer_get_state:
 * @self: an #AiMinibuffer
 *
 * Returns: what to show: a prompt, else the echo area, else a message
 *
 * Since: 0.32.0
 */
AiMinibufferState
ai_minibuffer_get_state(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), AI_MINIBUFFER_HIDDEN);
	if (self->open)
		return AI_MINIBUFFER_PROMPT;
	if (self->sequence != NULL)
		return AI_MINIBUFFER_ECHO;
	if (self->message != NULL)
		return AI_MINIBUFFER_MESSAGE;
	return AI_MINIBUFFER_HIDDEN;
}

/**
 * ai_minibuffer_get_name:
 * @self: an #AiMinibuffer
 *
 * Returns: (nullable): the open prompt's name
 *
 * Since: 0.32.0
 */
const gchar *
ai_minibuffer_get_name(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	return self->name;
}

/**
 * ai_minibuffer_get_prompt:
 * @self: an #AiMinibuffer
 *
 * Returns: (nullable): the open prompt's question
 *
 * Since: 0.32.0
 */
const gchar *
ai_minibuffer_get_prompt(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	return self->prompt;
}

/**
 * ai_minibuffer_get_input:
 * @self: an #AiMinibuffer
 *
 * Returns: what is typed
 *
 * Since: 0.32.0
 */
const gchar *
ai_minibuffer_get_input(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	return self->input->str;
}

/**
 * ai_minibuffer_get_cursor:
 * @self: an #AiMinibuffer
 *
 * Returns: the cursor, in characters into the input
 *
 * Since: 0.32.0
 */
guint
ai_minibuffer_get_cursor(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), 0);
	return self->cursor;
}

/**
 * ai_minibuffer_get_searching:
 * @self: an #AiMinibuffer
 *
 * Returns: whether the open prompt is a search
 *   (ai_minibuffer_read_search()): it has no list to leave room for
 *
 * Since: 0.32.0
 */
gboolean
ai_minibuffer_get_searching(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), FALSE);
	return self->searching;
}

/**
 * ai_minibuffer_get_n_matches:
 * @self: an #AiMinibuffer
 *
 * Returns: how many candidates match the input
 *
 * Since: 0.32.0
 */
guint
ai_minibuffer_get_n_matches(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), 0);
	return self->matches->len;
}

/**
 * ai_minibuffer_get_match:
 * @self: an #AiMinibuffer
 * @index: below ai_minibuffer_get_n_matches()
 *
 * Returns: (transfer none) (nullable): the @index'th match, best first
 *
 * Since: 0.32.0
 */
const AiCandidate *
ai_minibuffer_get_match(
	AiMinibuffer *self,
	guint         index
){
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	return index < self->matches->len ? match_at(self, index) : NULL;
}

/**
 * ai_minibuffer_dup_match_positions:
 * @self: an #AiMinibuffer
 * @index: below ai_minibuffer_get_n_matches()
 * @detail: the detail's positions instead of the label's
 * @n_positions: (out): how many
 *
 * Returns: (transfer full) (nullable) (array length=n_positions): the
 *   character offsets the input matched, ascending, to highlight; %NULL
 *   when there are none
 *
 * Since: 0.32.0
 */
guint *
ai_minibuffer_dup_match_positions(
	AiMinibuffer *self,
	guint         index,
	gboolean      detail,
	gsize        *n_positions
){
	const Match *m;
	gsize n;

	g_return_val_if_fail(n_positions != NULL, NULL);
	*n_positions = 0;
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	if (index >= self->matches->len)
		return NULL;
	m = g_ptr_array_index(self->matches, index);
	n = detail ? m->n_detail_pos : m->n_label_pos;
	if (n == 0)
		return NULL;
	*n_positions = n;
	return g_memdup2(detail ? m->detail_pos : m->label_pos, n * sizeof(guint));
}

/**
 * ai_minibuffer_get_selected:
 * @self: an #AiMinibuffer
 *
 * Returns: the selected match, or -1
 *
 * Since: 0.32.0
 */
gint
ai_minibuffer_get_selected(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), -1);
	return self->selected;
}

/**
 * ai_minibuffer_get_n_actions:
 * @self: an #AiMinibuffer
 *
 * How many of the matches, at their end, are prompt actions
 * (%AI_CANDIDATE_PROMPT_ACTION). A frontend draws those under the list
 * and the note, whatever part of the list is in view.
 *
 * Returns: the number of actions
 *
 * Since: 0.32.0
 */
guint
ai_minibuffer_get_n_actions(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), 0);
	return self->matches->len - list_rows(self);
}

/**
 * ai_minibuffer_get_first_visible:
 * @self: an #AiMinibuffer
 * @rows: how many matches the frontend shows at once (its actions not
 *   counted: ai_minibuffer_get_n_actions())
 *
 * Returns: the first match to show so the selection is in view, near the
 *   middle when it can be
 *
 * Since: 0.32.0
 */
guint
ai_minibuffer_get_first_visible(
	AiMinibuffer *self,
	guint         rows
){
	gint first;
	gint n;

	g_return_val_if_fail(AI_IS_MINIBUFFER(self), 0);
	n = (gint)list_rows(self);
	if (self->selected < 0 || rows == 0 || n <= (gint)rows)
		return 0;
	/* on an action the list stays where it was */
	first = (self->selected < n ? self->selected : self->anchor) - (gint)rows / 2;
	return (guint)CLAMP(first, 0, n - (gint)rows);
}

/**
 * ai_minibuffer_get_sequence:
 * @self: an #AiMinibuffer
 *
 * Returns: (nullable): the half-typed keys the echo area shows, to draw
 *   as they are ("C-x-" from ai_actions_handle_key())
 *
 * Since: 0.32.0
 */
const gchar *
ai_minibuffer_get_sequence(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	return self->sequence;
}

static GList *
add_hint(
	GList       *list,
	const gchar *key,
	const gchar *description
){
	return g_list_append(list, ai_key_hint_new(key, NULL, description, FALSE));
}

/**
 * ai_minibuffer_dup_hints:
 * @self: an #AiMinibuffer
 *
 * The hint line: the prompt's keys, or the keys that may follow a
 * half-typed sequence once the delay is over.
 *
 * Returns: (transfer full) (element-type AiKeyHint): the hints, or %NULL
 *
 * Since: 0.32.0
 */
GList *
ai_minibuffer_dup_hints(AiMinibuffer *self)
{
	GList *out = NULL;
	GList *l;
	gboolean plain;

	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	plain = self->plain_keys;
	if (self->searching)
	{
		out = add_hint(out, plain ? "Ctrl+S/Ctrl+R" : "C-s/C-r", "next/previous");
		out = add_hint(out, plain ? "Enter" : "RET", "stay here");
		return add_hint(out, plain ? "Esc" : "C-g", "go back");
	}
	if (self->open)
	{
		out = add_hint(out, plain ? "Enter" : "RET", "accept");
		if (self->multiple)
			out = add_hint(out, plain ? "Ctrl+Space" : "C-SPC", "mark");
		if (self->candidates->len > 0 || self->completer != NULL)
		{
			out = add_hint(out, plain ? "Tab" : "TAB", "complete");
			out = add_hint(out, plain ? "Up/Down" : "C-j/C-k", "move");
		}
		if (!self->require_match && !self->prefer_input && self->matches->len > 0)
			out = add_hint(out, plain ? "Alt+Enter" : "M-RET", "as typed");
		if (history_of(self, self->name, FALSE) != NULL)
			out = add_hint(out, plain ? "Alt+P/Alt+N" : "M-p/M-n", "history");
		return add_hint(out, plain ? "Esc" : "C-g", "cancel");
	}
	for (l = self->hints_shown ? self->echo_hints : NULL; l != NULL; l = l->next)
		out = g_list_prepend(out, ai_key_hint_copy(l->data));
	return g_list_reverse(out);
}

/**
 * ai_minibuffer_get_message:
 * @self: an #AiMinibuffer
 *
 * Returns: (nullable): the message shown, or %NULL
 *
 * Since: 0.32.0
 */
const gchar *
ai_minibuffer_get_message(AiMinibuffer *self)
{
	g_return_val_if_fail(AI_IS_MINIBUFFER(self), NULL);
	return self->message;
}

/* ── file names ──────────────────────────────────────────────────────── */

/* One directory entry. */
typedef struct
{
	gchar    *name;
	gchar    *sort_key;
	gboolean  is_dir;
} FileEntry;

static void
file_entry_free(gpointer data)
{
	FileEntry *entry = data;

	g_free(entry->name);
	g_free(entry->sort_key);
	g_free(entry);
}

static gint
compare_entries(
	gconstpointer a,
	gconstpointer b
){
	const FileEntry *x = *(const FileEntry * const *)a;
	const FileEntry *y = *(const FileEntry * const *)b;

	if (x->is_dir != y->is_dir)
		return x->is_dir ? -1 : 1;
	return strcmp(x->sort_key, y->sort_key);
}

/* A directory's entries, sorted, directories first. Blocks. */
static GPtrArray *
list_directory(const gchar *path)
{
	GPtrArray *entries = g_ptr_array_new_with_free_func(file_entry_free);
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL && entries->len < MAX_FILES * 2)
	{
		g_autofree gchar *full = NULL;
		FileEntry *entry;

		if (!g_utf8_validate(name, -1, NULL))
			continue;
		full = g_build_filename(path, name, NULL);
		entry = g_new0(FileEntry, 1);
		entry->name = g_strdup(name);
		entry->sort_key = g_utf8_collate_key_for_filename(name, -1);
		entry->is_dir = g_file_test(full, G_FILE_TEST_IS_DIR);
		g_ptr_array_add(entries, entry);
	}
	g_ptr_array_sort(entries, compare_entries);
	return entries;
}

/*
 * Splits what was typed: @typed_dir up to and with the last '/', in the
 * user's own spelling, @tail after it, and the directory that means.
 */
static void
split_path(
	const gchar  *input,
	const gchar  *directory,
	gchar       **typed_dir,
	gchar       **tail,
	gchar       **real_dir
){
	const gchar *slash;

	if (strcmp(input, "~") == 0)
		input = "~/";
	slash = strrchr(input, '/');
	*typed_dir = slash != NULL ? g_strndup(input, (gsize)(slash - input + 1)) : g_strdup("");
	*tail = g_strdup(slash != NULL ? slash + 1 : input);
	*real_dir = ai_minibuffer_expand_path(**typed_dir != '\0' ? *typed_dir : ".", directory);
}

/* The candidates for @entries under @typed_dir. */
static GList *
file_candidates(
	GPtrArray   *entries,
	const gchar *typed_dir,
	const gchar *tail,
	gboolean     directories_only
){
	gboolean hidden = tail[0] == '.';
	GList *out = NULL;
	guint n = 0;
	guint i;

	/* a directory is the answer itself once nothing is typed after it */
	if (directories_only && *tail == '\0')
		out = g_list_prepend(out, ai_candidate_new(AI_CANDIDATE_PLAIN, ".", "this directory",
		                                           *typed_dir != '\0' ? typed_dir : "./"));
	for (i = 0; i < entries->len && n < MAX_FILES; i++)
	{
		const FileEntry *entry = g_ptr_array_index(entries, i);
		g_autofree gchar *shown = NULL;
		g_autofree gchar *value = NULL;

		if ((entry->name[0] == '.') != hidden || (directories_only && !entry->is_dir))
			continue;
		shown = entry->is_dir ? g_strconcat(entry->name, "/", NULL) : g_strdup(entry->name);
		value = g_strconcat(typed_dir, shown, NULL);
		out = g_list_prepend(out, ai_candidate_new(entry->is_dir ? AI_CANDIDATE_DIRECTORY : AI_CANDIDATE_FILE,
		                                           shown, NULL, value));
		n++;
	}
	return g_list_reverse(out);
}

/**
 * ai_minibuffer_expand_path:
 * @path: what was answered to a file prompt ("~/notes", "src/main.c")
 * @directory: (nullable): what a relative @path is relative to; %NULL:
 *   the current directory
 *
 * Returns: (transfer full): the absolute path, "~" expanded and "." and
 *   ".." folded; a trailing '/' is gone
 *
 * Since: 0.32.0
 */
gchar *
ai_minibuffer_expand_path(
	const gchar *path,
	const gchar *directory
){
	g_autofree gchar *home = NULL;

	g_return_val_if_fail(path != NULL, NULL);
	if (strcmp(path, "~") == 0 || g_str_has_prefix(path, "~/"))
	{
		home = g_build_filename(g_get_home_dir(), path + 1, NULL);
		path = home;
	}
	return g_canonicalize_filename(path, directory);
}

/**
 * ai_minibuffer_complete_files:
 * @input: (nullable): what is typed: a path ("~/Doc", "/etc/", "./src/m")
 * @directory: (nullable): what a relative path is relative to; %NULL: the
 *   current directory
 * @directories_only: whether to leave files out, and offer the directory
 *   itself as "." once @input ends in '/'
 * @query: (out) (optional) (transfer full) (nullable): the part to match:
 *   after the last '/'
 *
 * The entries of the directory @input names up to its last '/' (~ is the
 * home directory), directories first, each valued in the user's own
 * spelling ("~/Documents/"). Hidden entries only once the part after the
 * '/' starts with '.'. At most 5000.
 *
 * It reads the directory on the caller's thread: a frontend's prompt uses
 * ai_minibuffer_read_file(), which does not.
 *
 * Returns: (transfer full) (element-type AiCandidate): the entries
 *
 * Since: 0.32.0
 */
GList *
ai_minibuffer_complete_files(
	const gchar  *input,
	const gchar  *directory,
	gboolean      directories_only,
	gchar       **query
){
	g_autofree gchar *typed_dir = NULL;
	g_autofree gchar *tail = NULL;
	g_autofree gchar *real_dir = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	GList *out;

	split_path(input != NULL ? input : "", directory, &typed_dir, &tail, &real_dir);
	entries = list_directory(real_dir);
	out = file_candidates(entries, typed_dir, tail, directories_only);
	if (query != NULL)
		*query = (gchar *)g_steal_pointer(&tail);
	return out;
}

/*
 * A file prompt's state: the last directory listed (on a worker thread)
 * and its entries. The completer answers from it and, for a directory it
 * has not listed yet, starts the listing and answers nothing; the listing
 * refreshes the prompt when it is in. Only the loop's thread touches it.
 */
typedef struct
{
	gint       ref;
	GWeakRef   minibuffer;
	gchar     *directory;         /* what relative paths are relative to */
	gboolean   directories_only;
	gchar     *dir;               /* the directory listed, or NULL */
	GPtrArray *entries;           /* FileEntry* */
	gchar     *loading;           /* the directory being listed, or NULL */
} FileCompletion;

static void
file_completion_unref(gpointer data)
{
	FileCompletion *fc = data;

	if (--fc->ref > 0)
		return;
	g_weak_ref_clear(&fc->minibuffer);
	g_free(fc->directory);
	g_free(fc->dir);
	g_clear_pointer(&fc->entries, g_ptr_array_unref);
	g_free(fc->loading);
	g_free(fc);
}

static void
list_directory_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_task_return_pointer(task, list_directory(data), (GDestroyNotify)g_ptr_array_unref);
}

static void
on_directory_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	FileCompletion *fc = user_data;
	g_autoptr(AiMinibuffer) minibuffer = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	const gchar *dir = g_task_get_task_data(G_TASK(result));

	entries = g_task_propagate_pointer(G_TASK(result), NULL);
	if (g_strcmp0(fc->loading, dir) == 0)
	{
		g_free(fc->dir);
		fc->dir = (gchar *)g_steal_pointer(&fc->loading);
		g_clear_pointer(&fc->entries, g_ptr_array_unref);
		fc->entries = (GPtrArray *)g_steal_pointer(&entries);
		/* the prompt asks its completer again, which answers from this;
		 * unless it is another prompt by now */
		minibuffer = g_weak_ref_get(&fc->minibuffer);
		if (minibuffer != NULL && minibuffer->completer != NULL && minibuffer->completer->data == fc)
			ai_minibuffer_refresh(minibuffer);
	}
	file_completion_unref(fc);
}

/* The #AiCompleter of a file prompt. */
static GList *
complete_files_async(
	const gchar  *input,
	gchar       **query,
	gpointer      user_data
){
	FileCompletion *fc = user_data;
	g_autofree gchar *typed_dir = NULL;
	g_autofree gchar *tail = NULL;
	g_autofree gchar *real_dir = NULL;
	GList *out = NULL;

	split_path(input, fc->directory, &typed_dir, &tail, &real_dir);
	if (fc->entries != NULL && g_strcmp0(fc->dir, real_dir) == 0)
	{
		/* an older listing still on its way is not wanted any more */
		g_clear_pointer(&fc->loading, g_free);
		out = file_candidates(fc->entries, typed_dir, tail, fc->directories_only);
	}
	else if (g_strcmp0(fc->loading, real_dir) != 0)
	{
		g_autoptr(GTask) task = NULL;

		g_free(fc->loading);
		fc->loading = g_strdup(real_dir);
		fc->ref++;
		task = g_task_new(NULL, NULL, on_directory_listed, fc);
		g_task_set_source_tag(task, complete_files_async);
		g_task_set_task_data(task, g_strdup(real_dir), g_free);
		g_task_run_in_thread(task, list_directory_thread);
	}
	*query = (gchar *)g_steal_pointer(&tail);
	return out;
}

/**
 * ai_minibuffer_read_file:
 * @self: an #AiMinibuffer
 * @name: (nullable): what the prompt is ("find-file"), for its history
 * @prompt: what is asked ("Attach file:")
 * @initial: (nullable): the path to start with ("~/", "src/")
 * @directory: (nullable): what a relative path is relative to: the
 *   session's working directory; %NULL: the current one
 * @directories_only: whether a directory is asked for: files are left
 *   out, and "." answers with the directory typed
 * @done: (scope notified) (closure done_data) (destroy done_destroy): the
 *   answer as it was typed (ai_minibuffer_expand_path()), or %NULL when
 *   cancelled
 * @done_data: for @done
 * @done_destroy: frees @done_data
 *
 * Opens a prompt for a file's name, completed from the disk. Directories
 * are listed on a worker thread; until a listing is in there are no
 * candidates. The answer need not exist: M-RET answers with what is
 * typed.
 *
 * Since: 0.32.0
 */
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
){
	FileCompletion *fc;

	g_return_if_fail(AI_IS_MINIBUFFER(self));
	g_return_if_fail(prompt != NULL && done != NULL);
	fc = g_new0(FileCompletion, 1);
	fc->ref = 1;
	g_weak_ref_init(&fc->minibuffer, self);
	fc->directory = g_strdup(directory);
	fc->directories_only = directories_only;
	ai_minibuffer_read(self, name, prompt, initial, NULL, FALSE, done, done_data, done_destroy);
	ai_minibuffer_set_completer(self, complete_files_async, fc, file_completion_unref);
}
