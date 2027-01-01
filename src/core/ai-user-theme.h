/*
 * ai-user-theme.h - Palettes from files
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

#include <gio/gio.h>

G_BEGIN_DECLS

#define AI_TYPE_USER_THEME (ai_user_theme_get_type())

/**
 * AiUserTheme:
 *
 * A named palette read from a file: eleven colours, the entries every style
 * tag is drawn in. Refcounted, and never changes.
 */
typedef struct _AiUserTheme AiUserTheme;

GType
ai_user_theme_get_type(void) G_GNUC_CONST;

AiUserTheme *
ai_user_theme_new_from_data(
	const gchar  *data,
	gssize        length,
	const gchar  *fallback_name,
	GError      **error
);

AiUserTheme *
ai_user_theme_new_from_file(
	const gchar  *path,
	GError      **error
);

AiUserTheme *
ai_user_theme_new_from_builtin(const gchar *name);

AiUserTheme *
ai_user_theme_ref(AiUserTheme *self);

void
ai_user_theme_unref(AiUserTheme *self);

const gchar *
ai_user_theme_get_name(AiUserTheme *self);

const gchar *
ai_user_theme_get_label(AiUserTheme *self);

const gchar *
ai_user_theme_get_path(AiUserTheme *self);

gboolean
ai_user_theme_get_dark(AiUserTheme *self);

gint
ai_user_theme_get_colour(
	AiUserTheme *self,
	const gchar *entry
);

gchar **
ai_user_theme_dup_warnings(AiUserTheme *self);

gchar *
ai_user_theme_to_yaml(AiUserTheme *self);

#define AI_TYPE_THEME_REGISTRY (ai_theme_registry_get_type())

G_DECLARE_FINAL_TYPE(AiThemeRegistry, ai_theme_registry, AI, THEME_REGISTRY, GObject)

AiThemeRegistry *
ai_theme_registry_get_default(void);

gchar *
ai_theme_registry_dup_user_dir(void);

guint
ai_theme_registry_load(AiThemeRegistry *self);

void
ai_theme_registry_load_async(
	AiThemeRegistry     *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_theme_registry_load_finish(
	AiThemeRegistry  *self,
	GAsyncResult     *result,
	GError          **error
);

void
ai_theme_registry_set_watching(
	AiThemeRegistry *self,
	gboolean         watching
);

gboolean
ai_theme_registry_get_watching(AiThemeRegistry *self);

guint
ai_theme_registry_get_n_themes(AiThemeRegistry *self);

AiUserTheme *
ai_theme_registry_get_theme(
	AiThemeRegistry *self,
	guint            index_
);

AiUserTheme *
ai_theme_registry_find(
	AiThemeRegistry *self,
	const gchar     *name
);

gchar *
ai_theme_registry_import(
	AiThemeRegistry  *self,
	const gchar      *path,
	gboolean          replace,
	GError          **error
);

gboolean
ai_theme_registry_remove(
	AiThemeRegistry  *self,
	const gchar      *name,
	GError          **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiUserTheme, ai_user_theme_unref)

G_END_DECLS
