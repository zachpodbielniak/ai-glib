/*
 * ai-actions.c - Named actions: what keys, M-x, `:` and slash commands run
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib. The registry half of lattice's
 * lattice-commands.c (same author, same licence), and extended.
 *
 * A frontend registers a handler for each action of the table
 * (ai-action-table.c) it can carry out. Everything that asks for one
 * comes through here and finds the same handler: a key
 * (ai_actions_handle_key()), M-x and a menu (ai_actions_run()), a slash
 * command (ai_actions_run_slash()) and vim's `:`
 * (ai_actions_run_command_line()).
 *
 * Five actions are about the keys themselves and are carried out here,
 * when there is a minibuffer: execute-command, command-line,
 * describe-bindings, describe-key and keyboard-quit. A frontend may
 * register its own over them; keyboard-quit usually has more to cancel.
 *
 * ai_actions_handle_key() is the whole of a frontend's key handling
 * outside its widgets: the open prompt first, then counts ("5k"), then
 * the keymap, the which-key list, and the action.
 */

#include "config.h"

#include "keys/ai-actions.h"
#include "keys/ai-action-table.h"
#include "keys/ai-action-table-private.h"
#include "keys/ai-key.h"

#include <string.h>

#define MAX_RECENT  (50)
#define MAX_COUNT   (9999)

typedef struct
{
	gint            ref;
	gchar          *name;
	gchar          *description;
	gchar          *group;
	AiActionFunc    func;
	gpointer        data;
	GDestroyNotify  destroy;
} Action;

struct _AiActions
{
	GObject              parent_instance;

	AiMinibuffer        *minibuffer;
	AiKeymap            *keymap;
	GHashTable          *actions;       /* name -> Action* */
	GPtrArray           *recent;        /* gchar*, the last one first */
	AiActionEnabledFunc  enabled;
	gpointer             enabled_data;
	GDestroyNotify       enabled_destroy;
	guint                count;         /* digits typed before a key, or 0 */
	gboolean             describing;    /* the next keys are only described */
};

/**
 * AiActions:
 *
 * Named things a frontend can do, run by a key, by M-x, by a slash command
 * or by name.
 */
G_DEFINE_FINAL_TYPE(AiActions, ai_actions, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_MINIBUFFER,
	PROP_KEYMAP,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

enum
{
	SIGNAL_ACTION_RUN,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/*
 * vim's own words for some of the actions. ":q" is the first of its
 * actions that can be done: a pane, when there are several, else the
 * program. Sessions are saved as they go, so ":wq" is ":q".
 */
static const struct
{
	const gchar *names;
	const gchar *actions;
} EX_COMMANDS[] = {
	{ "q|quit|wq|x|xit", "close-pane|quit" },
	{ "qa|qall|wqa|xa", "quit" },
	{ "w|write|sav|saveas", "export" },
	{ "e|edit|b|buffer|ls|buffers", "switch-session" },
	{ "enew|new", "new-session" },
	{ "bn|bnext", "next-session" },
	{ "bp|bprevious|bN", "previous-session" },
	{ "bd|bdelete", "close-session" },
	{ "sp|split", "split-below" },
	{ "vs|vsplit", "split-right" },
	{ "on|only", "close-other-panes" },
	{ "clo|close", "close-pane" },
	{ "cd|pwd", "change-directory" },
	{ "r|read", "find-file" },
	{ "ter|terminal", "terminal" },
	{ "colo|colorscheme", "themes" },
	{ "map|nmap", "describe-bindings" },
	{ "se|set|options", "preferences" },
	{ "h", "help" }
};

/* ── the object ──────────────────────────────────────────────────────── */

static Action *
action_ref(Action *action)
{
	action->ref++;
	return action;
}

static void
action_unref(gpointer data)
{
	Action *action = data;

	if (--action->ref > 0)
		return;
	if (action->destroy != NULL)
		action->destroy(action->data);
	g_free(action->name);
	g_free(action->description);
	g_free(action->group);
	g_free(action);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Action, action_unref)

static void
ai_actions_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiActions *self = AI_ACTIONS(object);

	switch (prop_id)
	{
		case PROP_MINIBUFFER:
			g_value_set_object(value, self->minibuffer);
			break;
		case PROP_KEYMAP:
			g_value_set_object(value, self->keymap);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_actions_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiActions *self = AI_ACTIONS(object);

	switch (prop_id)
	{
		case PROP_MINIBUFFER:
			self->minibuffer = g_value_dup_object(value);
			break;
		case PROP_KEYMAP:
			self->keymap = g_value_dup_object(value);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_actions_dispose(GObject *object)
{
	AiActions *self = AI_ACTIONS(object);
	GDestroyNotify destroy = self->enabled_destroy;

	self->enabled = NULL;
	self->enabled_destroy = NULL;
	if (destroy != NULL)
		destroy(self->enabled_data);
	self->enabled_data = NULL;
	g_hash_table_remove_all(self->actions);
	g_clear_object(&self->minibuffer);
	g_clear_object(&self->keymap);
	G_OBJECT_CLASS(ai_actions_parent_class)->dispose(object);
}

static void
ai_actions_finalize(GObject *object)
{
	AiActions *self = AI_ACTIONS(object);

	g_hash_table_unref(self->actions);
	g_ptr_array_unref(self->recent);
	G_OBJECT_CLASS(ai_actions_parent_class)->finalize(object);
}

static void
register_own(AiActions *self);

/* A prompt names its keys the way the profile's person knows them. */
static void
follow_profile(AiActions *self)
{
	if (self->minibuffer != NULL && self->keymap != NULL)
		ai_minibuffer_set_plain_keys(self->minibuffer,
		                             ai_keymap_get_profile(self->keymap) == AI_KEYMAP_PROFILE_NONE);
}

static void
ai_actions_constructed(GObject *object)
{
	AiActions *self = AI_ACTIONS(object);

	G_OBJECT_CLASS(ai_actions_parent_class)->constructed(object);
	if (self->keymap != NULL)
		g_signal_connect_object(self->keymap, "notify::profile", G_CALLBACK(follow_profile), self, G_CONNECT_SWAPPED);
	follow_profile(self);
	register_own(self);
}

static void
ai_actions_class_init(AiActionsClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->constructed = ai_actions_constructed;
	object_class->dispose = ai_actions_dispose;
	object_class->finalize = ai_actions_finalize;
	object_class->get_property = ai_actions_get_property;
	object_class->set_property = ai_actions_set_property;

	/**
	 * AiActions:minibuffer:
	 *
	 * Where prompts, half-typed keys and messages show, or %NULL.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_MINIBUFFER] = g_param_spec_object(
		"minibuffer", "Minibuffer", "Where prompts and messages show",
		AI_TYPE_MINIBUFFER, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

	/**
	 * AiActions:keymap:
	 *
	 * The keys that run the actions, or %NULL.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_KEYMAP] = g_param_spec_object(
		"keymap", "Keymap", "The keys that run the actions",
		AI_TYPE_KEYMAP, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiActions::action-run:
	 * @self: the registry
	 * @name: the action
	 * @argument: (nullable): its argument
	 *
	 * An action is about to be carried out.
	 *
	 * Since: 0.32.0
	 */
	signals[SIGNAL_ACTION_RUN] = g_signal_new("action-run", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                          0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
}

static void
ai_actions_init(AiActions *self)
{
	self->actions = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, action_unref);
	self->recent = g_ptr_array_new_with_free_func(g_free);
}

/**
 * ai_actions_new:
 * @minibuffer: (nullable): where prompts and messages show; without one
 *   there is no M-x, and messages go nowhere
 * @keymap: (nullable): the keys
 *
 * Returns: (transfer full): a registry with the actions about keys
 *   themselves, and nothing else yet
 *
 * Since: 0.32.0
 */
AiActions *
ai_actions_new(
	AiMinibuffer *minibuffer,
	AiKeymap     *keymap
){
	return g_object_new(AI_TYPE_ACTIONS, "minibuffer", minibuffer, "keymap", keymap, NULL);
}

static void
say(
	AiActions   *self,
	const gchar *text
){
	if (self->minibuffer != NULL)
		ai_minibuffer_message(self->minibuffer, text);
}

/* ── the registry ────────────────────────────────────────────────────── */

/**
 * ai_actions_register:
 * @self: an #AiActions
 * @name: the action's name: one of the table's (ai_action_list_names()),
 *   or a frontend's own; one already registered is replaced
 * @description: (nullable): what it does, one line; %NULL: the table's
 * @group: (nullable): the heading it is listed under; %NULL: the table's
 * @func: (scope notified) (closure user_data) (destroy destroy): carries
 *   it out
 * @user_data: for @func
 * @destroy: frees @user_data
 *
 * Adds an action, or replaces the handler of one that is there.
 *
 * Since: 0.32.0
 */
void
ai_actions_register(
	AiActions      *self,
	const gchar    *name,
	const gchar    *description,
	const gchar    *group,
	AiActionFunc    func,
	gpointer        user_data,
	GDestroyNotify  destroy
){
	Action *action;

	g_return_if_fail(AI_IS_ACTIONS(self));
	g_return_if_fail(ai_action_name_is_valid(name) && func != NULL);
	if (description == NULL)
		description = ai_action_get_description(name);
	if (group == NULL)
		group = ai_action_get_group(name);
	action = g_new0(Action, 1);
	action->ref = 1;
	action->name = g_strdup(name);
	action->description = g_strdup(description != NULL ? description : name);
	action->group = g_strdup(group != NULL ? group : "Other");
	action->func = func;
	action->data = user_data;
	action->destroy = destroy;
	g_hash_table_replace(self->actions, action->name, action);
}

/**
 * ai_actions_unregister:
 * @self: an #AiActions
 * @name: an action's name
 *
 * Forgets an action. Does nothing when it is not registered.
 *
 * Since: 0.32.0
 */
void
ai_actions_unregister(
	AiActions   *self,
	const gchar *name
){
	g_return_if_fail(AI_IS_ACTIONS(self));
	g_return_if_fail(name != NULL);
	g_hash_table_remove(self->actions, name);
}

/**
 * ai_actions_set_enabled_func:
 * @self: an #AiActions
 * @func: (nullable) (scope notified) (closure user_data)
 *   (destroy destroy): says what can be done now; %NULL: everything
 * @user_data: for @func
 * @destroy: frees @user_data
 *
 * An action that cannot be done is listed with the reason, and says it
 * when it is asked for, rather than doing nothing.
 *
 * Since: 0.32.0
 */
void
ai_actions_set_enabled_func(
	AiActions           *self,
	AiActionEnabledFunc  func,
	gpointer             user_data,
	GDestroyNotify       destroy
){
	GDestroyNotify old_destroy;
	gpointer old_data;

	g_return_if_fail(AI_IS_ACTIONS(self));
	old_destroy = self->enabled_destroy;
	old_data = self->enabled_data;
	self->enabled = func;
	self->enabled_data = user_data;
	self->enabled_destroy = destroy;
	if (old_destroy != NULL)
		old_destroy(old_data);
}

/**
 * ai_actions_has:
 * @self: an #AiActions
 * @name: (nullable): an action's name
 *
 * Returns: whether @name is registered
 *
 * Since: 0.32.0
 */
gboolean
ai_actions_has(
	AiActions   *self,
	const gchar *name
){
	g_return_val_if_fail(AI_IS_ACTIONS(self), FALSE);
	return name != NULL && g_hash_table_contains(self->actions, name);
}

/**
 * ai_actions_is_enabled:
 * @self: an #AiActions
 * @name: an action's name
 * @reason: (out) (optional) (nullable) (transfer full): why not, for a
 *   person
 *
 * Returns: whether @name is registered and can be done now
 *
 * Since: 0.32.0
 */
gboolean
ai_actions_is_enabled(
	AiActions    *self,
	const gchar  *name,
	gchar       **reason
){
	g_autofree gchar *why = NULL;

	if (reason != NULL)
		*reason = NULL;
	g_return_val_if_fail(AI_IS_ACTIONS(self), FALSE);
	g_return_val_if_fail(name != NULL, FALSE);
	if (!ai_actions_has(self, name))
		why = g_strdup_printf("%s is not available here", name);
	else if (self->enabled != NULL)
		why = self->enabled(self, name, self->enabled_data);
	if (why == NULL)
		return TRUE;
	if (reason != NULL)
		*reason = (gchar *)g_steal_pointer(&why);
	return FALSE;
}

/**
 * ai_actions_get_description:
 * @self: an #AiActions
 * @name: an action's name
 *
 * Returns: (transfer none) (nullable): what it does, or %NULL when it is
 *   not registered
 *
 * Since: 0.32.0
 */
const gchar *
ai_actions_get_description(
	AiActions   *self,
	const gchar *name
){
	const Action *action;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	g_return_val_if_fail(name != NULL, NULL);
	action = g_hash_table_lookup(self->actions, name);
	return action != NULL ? action->description : NULL;
}

/**
 * ai_actions_get_group:
 * @self: an #AiActions
 * @name: an action's name
 *
 * Returns: (transfer none) (nullable): the heading it is listed under, or
 *   %NULL when it is not registered
 *
 * Since: 0.32.0
 */
const gchar *
ai_actions_get_group(
	AiActions   *self,
	const gchar *name
){
	const Action *action;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	g_return_val_if_fail(name != NULL, NULL);
	action = g_hash_table_lookup(self->actions, name);
	return action != NULL ? action->group : NULL;
}

/* Splits "name argument"; the argument is NULL when there is none. */
static gchar *
split_line(
	const gchar  *line,
	gchar       **argument
){
	const gchar *space;
	const gchar *rest;

	while (*line == ' ')
		line++;
	*argument = NULL;
	space = strchr(line, ' ');
	if (space == NULL)
		return g_strdup(line);
	rest = space;
	while (*rest == ' ')
		rest++;
	if (*rest != '\0')
		*argument = g_strdup(rest);
	return g_strndup(line, (gsize)(space - line));
}

static void
remember(
	AiActions   *self,
	const gchar *name
){
	guint i;

	for (i = 0; i < self->recent->len; i++)
	{
		if (strcmp(g_ptr_array_index(self->recent, i), name) == 0)
		{
			g_ptr_array_remove_index(self->recent, i);
			break;
		}
	}
	g_ptr_array_insert(self->recent, 0, g_strdup(name));
	if (self->recent->len > MAX_RECENT)
		g_ptr_array_set_size(self->recent, MAX_RECENT);
}

/* Carries out @name, or says why not. */
static gboolean
run_action(
	AiActions   *self,
	const gchar *name,
	const gchar *argument
){
	g_autoptr(AiActions) hold = g_object_ref(self);
	g_autoptr(Action) action = NULL;
	g_autofree gchar *reason = NULL;

	if (!ai_actions_is_enabled(self, name, &reason))
	{
		say(self, reason);
		return FALSE;
	}
	action = action_ref(g_hash_table_lookup(self->actions, name));
	g_signal_emit(self, signals[SIGNAL_ACTION_RUN], 0, action->name, argument);
	action->func(self, argument, action->data);
	return TRUE;
}

/**
 * ai_actions_run:
 * @self: an #AiActions
 * @line: (nullable): an action's name, optionally followed by a space and
 *   its argument ("switch-session", "themes dracula")
 *
 * Carries out the action. One that is unknown, or cannot be done now,
 * says so in the minibuffer.
 *
 * Returns: whether an action ran
 *
 * Since: 0.32.0
 */
gboolean
ai_actions_run(
	AiActions   *self,
	const gchar *line
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *argument = NULL;

	g_return_val_if_fail(AI_IS_ACTIONS(self), FALSE);
	if (line == NULL)
		return FALSE;
	name = split_line(line, &argument);
	if (*name == '\0')
		return FALSE;
	return run_action(self, name, argument);
}

/**
 * ai_actions_run_slash:
 * @self: an #AiActions
 * @line: (nullable): a slash command as it was typed ("/model opus"), with
 *   or without the slash
 *
 * Carries out the action a built-in slash command stands for. An action's
 * own name works too ("/rewind-files"). One that cannot be done now says
 * so in the minibuffer.
 *
 * Returns: %FALSE when the command is not an action: a skill, a command
 *   from a file, or one the wrapped program knows
 *
 * Since: 0.32.0
 */
gboolean
ai_actions_run_slash(
	AiActions   *self,
	const gchar *line
){
	g_autofree gchar *slash = NULL;
	g_autofree gchar *argument = NULL;
	const gchar *name;

	g_return_val_if_fail(AI_IS_ACTIONS(self), FALSE);
	if (line == NULL)
		return FALSE;
	slash = split_line(*line == '/' ? line + 1 : line, &argument);
	name = ai_action_from_slash(slash);
	if (name == NULL)
		name = slash;
	if (!ai_actions_has(self, name))
		return FALSE;
	run_action(self, name, argument);
	return TRUE;
}

/* Whether @list ("q|quit") has @name. */
static gboolean
list_has(
	const gchar *list,
	const gchar *name
){
	g_auto(GStrv) words = g_strsplit(list, "|", -1);

	return g_strv_contains((const gchar * const *)words, name);
}

/* The first of @list's actions that can be done, else the last one that
 * exists, so that it can say why not. */
static gchar *
first_possible(
	AiActions   *self,
	const gchar *list
){
	g_auto(GStrv) names = g_strsplit(list, "|", -1);
	const gchar *found = NULL;
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		if (!ai_actions_has(self, names[i]))
			continue;
		found = names[i];
		if (ai_actions_is_enabled(self, found, NULL))
			break;
	}
	return g_strdup(found);
}

/**
 * ai_actions_run_command_line:
 * @self: an #AiActions
 * @line: (nullable): what was typed after vim's `:`, with or without it
 *
 * Carries out an editor command: `:q` (close the pane, else quit), `:qa`,
 * `:w [FILE]` (export), `:e NAME` and `:b NAME` (switch-session), `:enew`,
 * `:bn`, `:bp`, `:bd`, `:sp`, `:vs`, `:only`, `:cd DIR`, `:r FILE`
 * (attach), `:ter`, `:colo THEME`, `:map`, `:set`, `:h`; a number goes to
 * that turn and `$` to the last block; any action's name or built-in
 * slash command works too, with its argument. Anything else says so in
 * the minibuffer.
 *
 * Returns: whether an action ran
 *
 * Since: 0.32.0
 */
gboolean
ai_actions_run_command_line(
	AiActions   *self,
	const gchar *line
){
	g_autofree gchar *word = NULL;
	g_autofree gchar *argument = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *text = NULL;
	gsize len;
	gsize i;

	g_return_val_if_fail(AI_IS_ACTIONS(self), FALSE);
	if (line == NULL)
		return FALSE;
	while (*line == ' ' || *line == ':')
		line++;
	word = split_line(line, &argument);
	len = strlen(word);
	if (len == 0)
		return FALSE;
	if (strspn(word, "0123456789") == len)
		return run_action(self, "goto-turn", word);
	if (strcmp(word, "$") == 0)
		return run_action(self, "select-last", NULL);
	/* the bang adds nothing here: nothing is lost by leaving */
	if (len > 1 && word[len - 1] == '!')
		word[len - 1] = '\0';
	for (i = 0; i < G_N_ELEMENTS(EX_COMMANDS) && name == NULL; i++)
	{
		if (list_has(EX_COMMANDS[i].names, word))
			name = first_possible(self, EX_COMMANDS[i].actions);
	}
	if (name == NULL && ai_actions_has(self, word))
		name = g_strdup(word);
	if (name == NULL && ai_actions_has(self, ai_action_from_slash(word)))
		name = g_strdup(ai_action_from_slash(word));
	if (name != NULL)
		return run_action(self, name, argument);
	text = g_strdup_printf("Not a command: %s", word);
	say(self, text);
	return FALSE;
}

/* ── keys ────────────────────────────────────────────────────────────── */

/* The keys so far, and what may follow, in the echo area. */
static void
echo_pending(
	AiActions *self,
	gboolean   typing
){
	g_autoptr(GString) shown = g_string_new(self->describing ? "Describe key: " : NULL);
	const gchar *pending = ai_keymap_get_pending(self->keymap);
	GList *hints;
	GList *l;

	if (self->minibuffer == NULL)
		return;
	/* the dash after it says that more is expected, as in Emacs */
	if (self->count > 0)
		g_string_append_printf(shown, "%u%s", self->count, pending != NULL ? " " : "");
	g_string_append(shown, pending != NULL ? pending : "");
	g_string_append_c(shown, '-');
	hints = ai_keymap_dup_continuations(self->keymap, typing);
	for (l = hints; l != NULL; l = l->next)
	{
		const gchar *name = ai_key_hint_get_action(l->data);
		const gchar *description = name != NULL ? ai_actions_get_description(self, name) : NULL;
		AiKeyHint *better;

		/* the keymap knows the table's words; a frontend's own action
		 * has its words here */
		if (description == NULL || g_strcmp0(description, ai_key_hint_get_description(l->data)) == 0)
			continue;
		better = ai_key_hint_new(ai_key_hint_get_key(l->data), name, description, FALSE);
		ai_key_hint_free(l->data);
		l->data = better;
	}
	ai_minibuffer_echo(self->minibuffer, shown->str, hints);
	g_list_free_full(hints, (GDestroyNotify)ai_key_hint_free);
}

static void
close_echo(AiActions *self)
{
	if (self->minibuffer != NULL)
		ai_minibuffer_echo(self->minibuffer, NULL, NULL);
}

/**
 * ai_actions_reset:
 * @self: an #AiActions
 *
 * Forgets half-typed keys and a count: the focus moved, a click, a dialog
 * opened. An open prompt is not touched.
 *
 * Since: 0.32.0
 */
void
ai_actions_reset(AiActions *self)
{
	g_return_if_fail(AI_IS_ACTIONS(self));
	self->count = 0;
	self->describing = FALSE;
	if (self->keymap != NULL)
		ai_keymap_reset(self->keymap);
	close_echo(self);
}

/* A digit typed in the normal state: "5k", "12j". */
static gboolean
take_digit(
	AiActions   *self,
	const gchar *key,
	gboolean     typing
){
	guint digit;

	if (typing || !ai_keymap_is_modal(self->keymap) || ai_keymap_get_pending(self->keymap) != NULL ||
	    !g_ascii_isdigit(key[0]) || key[1] != '\0')
		return FALSE;
	digit = (guint)g_ascii_digit_value(key[0]);
	/* a 0 first is no count, and a digit somebody bound is theirs */
	if ((digit == 0 && self->count == 0) ||
	    ai_keymap_lookup(self->keymap, AI_KEYMAP_STATE_NORMAL, key) != NULL ||
	    ai_keymap_lookup(self->keymap, AI_KEYMAP_STATE_GLOBAL, key) != NULL)
		return FALSE;
	self->count = MIN(self->count * 10 + digit, (guint)MAX_COUNT);
	echo_pending(self, typing);
	return TRUE;
}

/* "C-x b runs switch-session: Switch to another session". */
static gchar *
describe(
	AiActions   *self,
	const gchar *keys,
	const gchar *action
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *argument = NULL;
	const gchar *description;

	name = split_line(action, &argument);
	description = ai_actions_get_description(self, name);
	if (description == NULL)
		return g_strdup_printf("%s runs %s, which is not available here", keys, action);
	return g_strdup_printf("%s runs %s: %s", keys, action, description);
}

/**
 * ai_actions_handle_key:
 * @self: an #AiActions with a keymap
 * @key: (nullable): the key's canonical name (ai_key_name(),
 *   ai_key_name_from_terminal())
 * @typing: whether the user is typing: the composer, or any other text
 *   widget, has the keyboard. Always %TRUE in a profile without modes
 *   (ai_keymap_is_modal())
 *
 * Gives a key to whoever it belongs to: the open prompt, a count, the
 * keymap. Half-typed keys and what may follow show in the minibuffer, and
 * a completed sequence runs its action. Call it before the widgets see
 * the key.
 *
 * Returns: %FALSE when the key is the frontend's own: it types, or C-y
 *   pastes into the open prompt
 *
 * Since: 0.32.0
 */
gboolean
ai_actions_handle_key(
	AiActions   *self,
	const gchar *key,
	gboolean     typing
){
	g_autoptr(AiActions) hold = NULL;
	g_autofree gchar *action = NULL;
	g_autofree gchar *keys = NULL;
	g_autofree gchar *text = NULL;
	guint count;

	g_return_val_if_fail(AI_IS_ACTIONS(self), FALSE);
	if (key == NULL || *key == '\0')
		return FALSE;
	if (self->minibuffer != NULL && ai_minibuffer_get_state(self->minibuffer) == AI_MINIBUFFER_PROMPT)
		return ai_minibuffer_handle_key(self->minibuffer, key);
	if (self->keymap == NULL)
		return FALSE;
	hold = g_object_ref(self);
	if (!self->describing && take_digit(self, key, typing))
		return TRUE;
	count = self->count;
	keys = ai_keymap_get_pending(self->keymap) != NULL
	       ? g_strconcat(ai_keymap_get_pending(self->keymap), " ", key, NULL) : g_strdup(key);
	switch (ai_keymap_feed(self->keymap, key, typing, &action))
	{
		case AI_KEY_RESULT_PENDING:
			echo_pending(self, typing);
			return TRUE;

		case AI_KEY_RESULT_ACTION:
			self->count = 0;
			close_echo(self);
			if (self->describing)
			{
				self->describing = FALSE;
				text = describe(self, keys, action);
				say(self, text);
				return TRUE;
			}
			if (count > 0 && ai_action_takes_count(action))
			{
				g_autofree gchar *number = g_strdup_printf("%u", count);

				run_action(self, action, number);
			}
			else
				ai_actions_run(self, action);
			return TRUE;

		case AI_KEY_RESULT_UNDEFINED:
			ai_actions_reset(self);
			text = g_strdup_printf("%s is undefined", action);
			say(self, text);
			return TRUE;

		case AI_KEY_RESULT_QUIT:
			ai_actions_reset(self);
			say(self, "Quit");
			return TRUE;

		case AI_KEY_RESULT_PASS:
		default:
			break;
	}
	if (self->describing)
	{
		ai_actions_reset(self);
		text = g_strdup_printf("%s is not bound", key);
		say(self, text);
		return TRUE;
	}
	if (count == 0)
		return FALSE;
	/* a count with nothing to count: C-g and ESC only drop it */
	ai_actions_reset(self);
	return strcmp(key, "C-g") == 0 || strcmp(key, "ESC") == 0;
}

/**
 * ai_actions_describe_key:
 * @self: an #AiActions
 * @sequence: the keys ("C-x b")
 * @typing: whether they are typed in the composer
 *
 * Returns: (transfer full): what they do, one sentence
 *
 * Since: 0.32.0
 */
gchar *
ai_actions_describe_key(
	AiActions   *self,
	const gchar *sequence,
	gboolean     typing
){
	g_autofree gchar *normal = NULL;
	const gchar *action = NULL;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	g_return_val_if_fail(sequence != NULL, NULL);
	normal = ai_key_sequence_normalize(sequence);
	if (normal == NULL)
		return g_strdup_printf("%s is not a key", sequence);
	if (self->keymap != NULL && !typing)
		action = ai_keymap_lookup(self->keymap, AI_KEYMAP_STATE_NORMAL, normal);
	if (self->keymap != NULL && action == NULL)
		action = ai_keymap_lookup(self->keymap, AI_KEYMAP_STATE_GLOBAL, normal);
	if (action == NULL)
		return g_strdup_printf("%s is not bound", normal);
	return describe(self, normal, action);
}

/* ── lists ───────────────────────────────────────────────────────────── */

/* Where @name is among the recent ones; past the end when it is not. */
static guint
recent_index(
	AiActions   *self,
	const gchar *name
){
	guint i;

	for (i = 0; i < self->recent->len; i++)
	{
		if (strcmp(g_ptr_array_index(self->recent, i), name) == 0)
			break;
	}
	return i;
}

/* What can be done before what cannot; the last used first; by name. */
static gint
compare_actions(
	gconstpointer a,
	gconstpointer b,
	gpointer      user_data
){
	AiActions *self = user_data;
	gboolean x_off = ai_candidate_get_disabled_reason(a) != NULL;
	gboolean y_off = ai_candidate_get_disabled_reason(b) != NULL;
	guint x;
	guint y;

	if (x_off != y_off)
		return x_off ? 1 : -1;
	x = recent_index(self, ai_candidate_get_value(a));
	y = recent_index(self, ai_candidate_get_value(b));
	if (x != y)
		return x < y ? -1 : 1;
	return strcmp(ai_candidate_get_value(a), ai_candidate_get_value(b));
}

/**
 * ai_actions_list:
 * @self: an #AiActions
 *
 * Every registered action, as M-x shows them: the label its name, the
 * detail what it does and the keys that run it ("Attach a file (C-x
 * C-f)"), the value its name. Those used last come first, those that
 * cannot be done now last, with the reason in the detail.
 *
 * Returns: (transfer full) (element-type AiCandidate): the actions
 *
 * Since: 0.32.0
 */
GList *
ai_actions_list(AiActions *self)
{
	GHashTableIter iter;
	gpointer value;
	GList *out = NULL;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	g_hash_table_iter_init(&iter, self->actions);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		const Action *action = value;
		g_autoptr(GString) detail = g_string_new(action->description);
		g_autofree gchar *keys = NULL;
		g_autofree gchar *reason = NULL;
		AiCandidate *candidate;

		if (self->keymap != NULL)
			keys = ai_keymap_where_is(self->keymap, action->name);
		if (keys != NULL)
		{
			g_autofree gchar *shown = ai_keymap_dup_shown(self->keymap, keys);

			g_string_append_printf(detail, " (%s)", shown);
		}
		if (!ai_actions_is_enabled(self, action->name, &reason))
			g_string_append_printf(detail, " -- %s", reason);
		candidate = ai_candidate_new(AI_CANDIDATE_ACTION, action->name, detail->str, action->name);
		ai_candidate_set_disabled_reason(candidate, reason);
		out = g_list_prepend(out, candidate);
	}
	return g_list_sort_with_data(out, compare_actions, self);
}

/**
 * ai_actions_list_bindings:
 * @self: an #AiActions
 *
 * Every key in force that runs a registered action, as describe-bindings
 * and a help page show them: the label the keys, the detail the action
 * and what it does, the value what to give ai_actions_run(). Keys that
 * work only out of the composer say so.
 *
 * Returns: (transfer full) (element-type AiCandidate): the keys, the
 *   user's own first
 *
 * Since: 0.32.0
 */
GList *
ai_actions_list_bindings(AiActions *self)
{
	GList *bindings;
	GList *out = NULL;
	GList *l;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	if (self->keymap == NULL)
		return NULL;
	bindings = ai_keymap_list_bindings(self->keymap);
	for (l = bindings; l != NULL; l = l->next)
	{
		const AiKeyHint *hint = l->data;
		const gchar *action = ai_key_hint_get_action(hint);
		g_autofree gchar *argument = NULL;
		g_autofree gchar *name = split_line(action, &argument);
		g_autofree gchar *detail = NULL;
		g_autofree gchar *reason = NULL;
		g_autofree gchar *shown = NULL;
		AiCandidate *candidate;

		if (!ai_actions_has(self, name))
			continue;
		detail = g_strdup_printf("%s: %s%s", action, ai_actions_get_description(self, name),
		                         ai_key_hint_get_state(hint) == AI_KEYMAP_STATE_NORMAL ? " (normal state)" : "");
		shown = ai_keymap_dup_shown(self->keymap, ai_key_hint_get_key(hint));
		candidate = ai_candidate_new(AI_CANDIDATE_ACTION, shown, detail, action);
		if (!ai_actions_is_enabled(self, name, &reason))
			ai_candidate_set_disabled_reason(candidate, reason);
		out = g_list_prepend(out, candidate);
	}
	g_list_free_full(bindings, (GDestroyNotify)ai_key_hint_free);
	return g_list_reverse(out);
}

typedef struct
{
	AiCandidate *candidate;
	gint         score;
} KeyHit;

static gint
compare_hits(
	gconstpointer a,
	gconstpointer b
){
	const KeyHit *x = a;
	const KeyHit *y = b;

	if (x->score != y->score)
		return x->score > y->score ? -1 : 1;
	return strcmp(ai_candidate_get_detail(x->candidate), ai_candidate_get_detail(y->candidate));
}

/**
 * ai_actions_search_keys:
 * @self: an #AiActions
 * @query: (nullable): words of what somebody wants to do, or a key
 *   ("C-f", "Ctrl+F")
 *
 * The actions with a key that go with @query, the best first: a settings
 * page shows them beside the settings it found.
 *
 * Returns: (transfer full) (element-type AiCandidate): per action its
 *   description as the label, its name as the detail and a key as the
 *   value
 *
 * Since: 0.32.0
 */
GList *
ai_actions_search_keys(
	AiActions   *self,
	const gchar *query
){
	g_autoptr(GArray) hits = NULL;
	GHashTableIter iter;
	gpointer value;
	GList *out = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	if (query == NULL || *query == '\0' || self->keymap == NULL)
		return NULL;
	hits = g_array_new(FALSE, FALSE, sizeof(KeyHit));
	g_hash_table_iter_init(&iter, self->actions);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		const Action *action = value;
		g_autofree gchar *keys = ai_keymap_where_is(self->keymap, action->name);
		g_autofree gchar *shown = NULL;
		g_autofree gchar *words = NULL;
		KeyHit hit = { NULL, 0 };

		if (keys == NULL)
			continue;
		shown = ai_key_sequence_describe(keys);
		words = g_strconcat(action->description, " ", action->name, NULL);
		/* the key itself, in either spelling */
		if (strcmp(keys, query) == 0 || g_ascii_strcasecmp(shown, query) == 0)
			hit.score = G_MAXINT;
		else if (!ai_fuzzy_match(query, words, &hit.score, NULL, NULL))
			continue;
		hit.candidate = ai_candidate_new(AI_CANDIDATE_ACTION, action->description, action->name, keys);
		g_array_append_val(hits, hit);
	}
	g_array_sort(hits, compare_hits);
	for (i = hits->len; i > 0; i--)
		out = g_list_prepend(out, g_array_index(hits, KeyHit, i - 1).candidate);
	return out;
}

/* The strings of @names, which it frees, sorted, as a strv. */
static gchar **
to_strv(GPtrArray *names)
{
	g_ptr_array_add(names, NULL);
	return (gchar **)g_ptr_array_free(names, FALSE);
}

/**
 * ai_actions_dup_missing:
 * @self: an #AiActions
 *
 * The table's actions this frontend has no handler for, so that a test of
 * the frontend can name each one it leaves out on purpose.
 *
 * Returns: (transfer full) (array zero-terminated=1): their names, in the
 *   table's order
 *
 * Since: 0.32.0
 */
gchar **
ai_actions_dup_missing(AiActions *self)
{
	GPtrArray *names;
	const AiActionRow *rows;
	gsize n;
	gsize i;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	names = g_ptr_array_new();
	rows = ai_action_table_rows(&n);
	for (i = 0; i < n; i++)
	{
		if (!ai_actions_has(self, rows[i].name))
			g_ptr_array_add(names, g_strdup(rows[i].name));
	}
	return to_strv(names);
}

/**
 * ai_actions_dup_unhandled:
 * @self: an #AiActions
 *
 * The actions a key is bound to that nobody registered: a typo in
 * `ui.bindings`, or an action of the other frontend.
 *
 * Returns: (transfer full) (array zero-terminated=1): their names, once
 *   each
 *
 * Since: 0.32.0
 */
gchar **
ai_actions_dup_unhandled(AiActions *self)
{
	GPtrArray *names;
	GList *bindings;
	GList *l;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	names = g_ptr_array_new();
	bindings = self->keymap != NULL ? ai_keymap_list_bindings(self->keymap) : NULL;
	for (l = bindings; l != NULL; l = l->next)
	{
		g_autofree gchar *argument = NULL;
		gchar *name = split_line(ai_key_hint_get_action(l->data), &argument);

		if (!ai_actions_has(self, name) && !g_ptr_array_find_with_equal_func(names, name, g_str_equal, NULL))
			g_ptr_array_add(names, name);
		else
			g_free(name);
	}
	g_list_free_full(bindings, (GDestroyNotify)ai_key_hint_free);
	return to_strv(names);
}

/**
 * ai_actions_dup_recent:
 * @self: an #AiActions
 *
 * Returns: (transfer full) (array zero-terminated=1): the actions chosen
 *   in M-x, the last one first, to save them
 *
 * Since: 0.32.0
 */
gchar **
ai_actions_dup_recent(AiActions *self)
{
	GPtrArray *names;
	guint i;

	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	names = g_ptr_array_new();
	for (i = 0; i < self->recent->len; i++)
		g_ptr_array_add(names, g_strdup(g_ptr_array_index(self->recent, i)));
	return to_strv(names);
}

/**
 * ai_actions_set_recent:
 * @self: an #AiActions
 * @names: (nullable) (array zero-terminated=1): from
 *   ai_actions_dup_recent(); what is no action's name is left out
 *
 * Puts back what ai_actions_dup_recent() gave, so M-x lists them first.
 *
 * Since: 0.32.0
 */
void
ai_actions_set_recent(
	AiActions           *self,
	const gchar * const *names
){
	guint i;

	g_return_if_fail(AI_IS_ACTIONS(self));
	g_ptr_array_set_size(self->recent, 0);
	for (i = 0; names != NULL && names[i] != NULL && self->recent->len < MAX_RECENT; i++)
	{
		if (ai_action_name_is_valid(names[i]) &&
		    !g_ptr_array_find_with_equal_func(self->recent, names[i], g_str_equal, NULL))
			g_ptr_array_add(self->recent, g_strdup(names[i]));
	}
}

/**
 * ai_actions_get_minibuffer:
 * @self: an #AiActions
 *
 * Returns: (transfer none) (nullable): the minibuffer
 *
 * Since: 0.32.0
 */
AiMinibuffer *
ai_actions_get_minibuffer(AiActions *self)
{
	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	return self->minibuffer;
}

/**
 * ai_actions_get_keymap:
 * @self: an #AiActions
 *
 * Returns: (transfer none) (nullable): the keymap
 *
 * Since: 0.32.0
 */
AiKeymap *
ai_actions_get_keymap(AiActions *self)
{
	g_return_val_if_fail(AI_IS_ACTIONS(self), NULL);
	return self->keymap;
}

/* ── the actions about keys ──────────────────────────────────────────── */

static void
free_candidates(GList *list)
{
	g_list_free_full(list, (GDestroyNotify)ai_candidate_free);
}

/* A reference to the registry for a prompt's callback. */
static gpointer
keep(AiActions *self)
{
	GWeakRef *ref = g_new0(GWeakRef, 1);

	g_weak_ref_init(ref, self);
	return ref;
}

static void
unkeep(gpointer data)
{
	g_weak_ref_clear(data);
	g_free(data);
}

/* An action was chosen from a list, or typed, with its argument. */
static void
on_action_chosen(
	const gchar       *value,
	const AiCandidate *candidate,
	gpointer           user_data
){
	g_autoptr(AiActions) self = g_weak_ref_get(user_data);
	g_autofree gchar *name = NULL;
	g_autofree gchar *argument = NULL;

	if (self == NULL || value == NULL)
		return;
	name = split_line(value, &argument);
	if (ai_actions_has(self, name) && strcmp(name, "execute-command") != 0)
		remember(self, name);
	ai_actions_run(self, value);
}

static void
do_execute_command(
	AiActions   *self,
	const gchar *argument,
	gpointer     user_data
){
	GList *list = ai_actions_list(self);
	gboolean plain = self->keymap != NULL && ai_keymap_get_profile(self->keymap) == AI_KEYMAP_PROFILE_NONE;

	/* M-x means nothing to somebody with desktop shortcuts */
	ai_minibuffer_read(self->minibuffer, "execute-command", plain ? "Run:" : "M-x", argument, list, FALSE,
	                   on_action_chosen, keep(self), unkeep);
	free_candidates(list);
}

static void
do_describe_bindings(
	AiActions   *self,
	const gchar *argument,
	gpointer     user_data
){
	GList *list = ai_actions_list_bindings(self);

	ai_minibuffer_read(self->minibuffer, "describe-bindings", "Keys:", argument, list, TRUE,
	                   on_action_chosen, keep(self), unkeep);
	free_candidates(list);
}

static void
do_describe_key(
	AiActions   *self,
	const gchar *argument,
	gpointer     user_data
){
	g_autofree gchar *text = NULL;

	if (argument != NULL)
	{
		text = ai_actions_describe_key(self, argument, FALSE);
		say(self, text);
		return;
	}
	if (self->keymap == NULL)
		return;
	self->describing = TRUE;
	ai_minibuffer_echo(self->minibuffer, "Describe key:", NULL);
}

static void
do_keyboard_quit(
	AiActions   *self,
	const gchar *argument,
	gpointer     user_data
){
	say(self, "Quit");
}

static void
on_command_line(
	const gchar       *value,
	const AiCandidate *candidate,
	gpointer           user_data
){
	g_autoptr(AiActions) self = g_weak_ref_get(user_data);

	if (self != NULL && value != NULL)
		ai_actions_run_command_line(self, value);
}

/* vim's ":": its own words first, then every action's name. */
static void
do_command_line(
	AiActions   *self,
	const gchar *argument,
	gpointer     user_data
){
	GList *list = NULL;
	GList *actions;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(EX_COMMANDS); i++)
	{
		g_auto(GStrv) names = g_strsplit(EX_COMMANDS[i].names, "|", -1);
		g_autofree gchar *action = first_possible(self, EX_COMMANDS[i].actions);

		if (action != NULL)
			list = g_list_prepend(list, ai_candidate_new(AI_CANDIDATE_COMMAND, names[0],
			                                             ai_actions_get_description(self, action), NULL));
	}
	actions = ai_actions_list(self);
	list = g_list_concat(g_list_reverse(list), actions);
	ai_minibuffer_read(self->minibuffer, "command-line", ":", argument, list, FALSE,
	                   on_command_line, keep(self), unkeep);
	/* ":w" is ":w", whatever else looks like it */
	ai_minibuffer_set_prefer_input(self->minibuffer, TRUE);
	free_candidates(list);
}

static void
register_own(AiActions *self)
{
	static const struct
	{
		const gchar  *name;
		AiActionFunc  func;
	} own[] = {
		{ "execute-command", do_execute_command },
		{ "command-line", do_command_line },
		{ "describe-bindings", do_describe_bindings },
		{ "describe-key", do_describe_key },
		{ "keyboard-quit", do_keyboard_quit }
	};
	gsize i;

	if (self->minibuffer == NULL)
		return;
	for (i = 0; i < G_N_ELEMENTS(own); i++)
		ai_actions_register(self, own[i].name, NULL, NULL, own[i].func, NULL, NULL);
}
