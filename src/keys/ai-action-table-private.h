/*
 * ai-action-table-private.h - The action table's rows, for the keymap
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#ifndef AI_GLIB_COMPILATION
#error "ai-action-table-private.h is private to ai-glib."
#endif

#include <glib.h>

G_BEGIN_DECLS

/*
 * One action and its keys. Every keys column holds '|'-separated
 * sequences, the one to show first. An empty column is NULL.
 */
typedef struct
{
	const gchar *name;
	const gchar *group;
	const gchar *description;
	const gchar *slash;       /* '|'-separated slash commands, no slash */
	const gchar *argument;    /* what may follow the name, for help */
	gboolean     count;       /* a count ("5k") is its argument */
	const gchar *anywhere;    /* global, in every profile */
	const gchar *desktop;     /* global, profile none in a window */
	const gchar *terminal;    /* global, profile none in a terminal */
	const gchar *chord;       /* global, profiles doom and emacs */
	const gchar *leader;      /* after C-c (doom, emacs), SPC and M-SPC
	                           * (doom) and g (vim) */
	const gchar *normal;      /* out of the composer, doom and vim */
} AiActionRow;

const AiActionRow *
ai_action_table_rows(gsize *n_rows);

const AiActionRow *
ai_action_table_find(const gchar *name);

/* What which-key calls a leader group ("b" is "+session"), by its key. */
typedef struct
{
	const gchar *key;
	const gchar *label;
} AiActionGroupLabel;

const AiActionGroupLabel *
ai_action_table_leader_labels(gsize *n_labels);

G_END_DECLS
