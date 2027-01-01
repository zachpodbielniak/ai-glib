/*
 * ai-action-table.h - The names of everything a frontend can be asked to do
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

gchar **
ai_action_list_names(void);

gboolean
ai_action_is_known(const gchar *name);

const gchar *
ai_action_get_description(const gchar *name);

const gchar *
ai_action_get_group(const gchar *name);

const gchar *
ai_action_get_argument_hint(const gchar *name);

gchar **
ai_action_dup_slash_names(const gchar *name);

gboolean
ai_action_takes_count(const gchar *name);

const gchar *
ai_action_from_slash(const gchar *slash);

gboolean
ai_action_name_is_valid(const gchar *name);

G_END_DECLS
