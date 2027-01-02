/*
 * ai-actions.h - Named actions: what keys, M-x, `:` and slash commands run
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

#include "keys/ai-keymap.h"
#include "keys/ai-minibuffer.h"

G_BEGIN_DECLS

#define AI_TYPE_ACTIONS (ai_actions_get_type())
G_DECLARE_FINAL_TYPE(AiActions, ai_actions, AI, ACTIONS, GObject)

/**
 * AiActionFunc:
 * @actions: the registry
 * @argument: (nullable): what followed the action's name ("M-x name
 *   arg", "/name arg", a count), or %NULL
 * @user_data: the action's data
 *
 * Carries out an action.
 *
 * Since: 0.33.0
 */
typedef void (*AiActionFunc)(
	AiActions   *actions,
	const gchar *argument,
	gpointer     user_data
);

/**
 * AiActionEnabledFunc:
 * @actions: the registry
 * @name: an action's name
 * @user_data: the predicate's data
 *
 * Says whether an action can be carried out now. It is asked about every
 * action when M-x opens: it must look at state the frontend already has.
 *
 * Returns: (transfer full) (nullable): why not, for a person ("Nothing is
 *   running"), or %NULL when it can
 *
 * Since: 0.33.0
 */
typedef gchar *(*AiActionEnabledFunc)(
	AiActions   *actions,
	const gchar *name,
	gpointer     user_data
);

AiActions *
ai_actions_new(
	AiMinibuffer *minibuffer,
	AiKeymap     *keymap
);

void
ai_actions_register(
	AiActions      *self,
	const gchar    *name,
	const gchar    *description,
	const gchar    *group,
	AiActionFunc    func,
	gpointer        user_data,
	GDestroyNotify  destroy
);

void
ai_actions_unregister(
	AiActions   *self,
	const gchar *name
);

void
ai_actions_set_enabled_func(
	AiActions           *self,
	AiActionEnabledFunc  func,
	gpointer             user_data,
	GDestroyNotify       destroy
);

gboolean
ai_actions_has(
	AiActions   *self,
	const gchar *name
);

gboolean
ai_actions_is_enabled(
	AiActions    *self,
	const gchar  *name,
	gchar       **reason
);

const gchar *
ai_actions_get_description(
	AiActions   *self,
	const gchar *name
);

const gchar *
ai_actions_get_group(
	AiActions   *self,
	const gchar *name
);

gboolean
ai_actions_run(
	AiActions   *self,
	const gchar *line
);

gboolean
ai_actions_run_slash(
	AiActions   *self,
	const gchar *line
);

gboolean
ai_actions_run_command_line(
	AiActions   *self,
	const gchar *line
);

gboolean
ai_actions_handle_key(
	AiActions   *self,
	const gchar *key,
	gboolean     typing
);

void
ai_actions_reset(AiActions *self);

gchar *
ai_actions_describe_key(
	AiActions   *self,
	const gchar *sequence,
	gboolean     typing
);

GList *
ai_actions_list(AiActions *self);

GList *
ai_actions_list_bindings(AiActions *self);

GList *
ai_actions_search_keys(
	AiActions   *self,
	const gchar *query
);

gchar **
ai_actions_dup_missing(AiActions *self);

gchar **
ai_actions_dup_unhandled(AiActions *self);

gchar **
ai_actions_dup_recent(AiActions *self);

void
ai_actions_set_recent(
	AiActions           *self,
	const gchar * const *names
);

AiMinibuffer *
ai_actions_get_minibuffer(AiActions *self);

AiKeymap *
ai_actions_get_keymap(AiActions *self);

G_END_DECLS
