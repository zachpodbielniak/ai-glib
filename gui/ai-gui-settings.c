/*
 * ai-gui-settings.c - The handful of preferences that belong to the window
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#include "core/ai-json-util.h"
#include "core/ai-theme.h"

#include "ai-gui-settings.h"

/* A settings file that has grown past this is not a settings file. */
#define AI_GUI_SETTINGS_MAX_BYTES (512 * 1024)

static const gchar *const COLOR_SCHEMES[] = { "system", "light", "dark" };

static gboolean
settings_scheme_is_known(const gchar *name)
{
	gsize i;

	if (name == NULL)
		return FALSE;

	for (i = 0; i < G_N_ELEMENTS(COLOR_SCHEMES); i++)
	{
		if (g_str_equal(name, COLOR_SCHEMES[i]))
			return TRUE;
	}

	return FALSE;
}

gchar *
ai_gui_settings_default_directory(void)
{
	return g_build_filename(g_get_user_data_dir(), "ai-glib", "gui", NULL);
}

static gchar *
settings_path(const gchar *directory)
{
	g_autofree gchar *fallback = NULL;

	if (directory == NULL)
	{
		fallback = ai_gui_settings_default_directory();
		directory = fallback;
	}

	return g_build_filename(directory, "settings.json", NULL);
}

/* ---- One table says what is saved ---- */

typedef enum
{
	SETTING_TEXT,
	SETTING_BOOL,
	SETTING_INT,
	SETTING_LIST
} SettingKind;

typedef struct
{
	const gchar *name;
	SettingKind  kind;
	gsize        offset;
	gint         least;
	gint         most;
} Setting;

#define FIELD(name, kind, member, least, most) \
	{ name, SETTING_##kind, G_STRUCT_OFFSET(AiGuiSettings, member), least, most }

static const Setting SETTINGS[] = {
	FIELD("follow-scheme",  BOOL, follow_scheme, 0, 0),
	FIELD("light-theme",    TEXT, light_theme, 0, 0),
	FIELD("dark-theme",     TEXT, dark_theme, 0, 0),
	FIELD("font",           TEXT, font, 0, 0),
	FIELD("mono-font",      TEXT, mono_font, 0, 0),
	FIELD("font-size",      INT,  font_size, 0, 40),
	FIELD("zoom",           INT,  zoom, 50, 300),
	FIELD("compact",        BOOL, compact, 0, 0),
	FIELD("motion",         TEXT, motion, 0, 0),
	FIELD("opaque",         BOOL, opaque, 0, 0),
	FIELD("width",          INT,  width, 0, 16384),
	FIELD("height",         INT,  height, 0, 16384),
	FIELD("maximized",      BOOL, maximized, 0, 0),
	FIELD("sidebar-width",  INT,  sidebar_width, 0, 4096),
	FIELD("side-width",     INT,  side_width, 0, 8192),
	FIELD("sidebar-hidden", BOOL, sidebar_hidden, 0, 0),
	FIELD("side-shown",     BOOL, side_shown, 0, 0),
	FIELD("show-archived",  BOOL, show_archived, 0, 0),
	FIELD("keep-process",   BOOL, keep_process, 0, 0),
	FIELD("semantic-colours", BOOL, semantic_colours, 0, 0),
	FIELD("suggest-prompts", BOOL, suggest_prompts, 0, 0),
	FIELD("voice-input",    TEXT, voice_input, 0, 0),
	FIELD("voice-output",   TEXT, voice_output, 0, 0),
	FIELD("set-up",         BOOL, set_up, 0, 0),
	FIELD("panels",         LIST, panels, 0, 0),
	FIELD("panes",          LIST, panes, 0, 0),
	FIELD("collapsed",      LIST, collapsed, 0, 0),
	FIELD("project-order",  LIST, project_order, 0, 0),
	FIELD("recent-actions", LIST, recent_actions, 0, 0)
};

/* No list here is long; one that is was not written by this. */
#define SETTINGS_LIST_MAX (200)

static gchar **
settings_read_list(JsonArray *array)
{
	GPtrArray *list = g_ptr_array_new();
	guint n = MIN(json_array_get_length(array), SETTINGS_LIST_MAX);
	guint i;

	for (i = 0; i < n; i++)
	{
		JsonNode *node = json_array_get_element(array, i);

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			g_ptr_array_add(list, g_strdup(json_node_get_string(node)));
	}
	g_ptr_array_add(list, NULL);
	return (gchar **)g_ptr_array_free(list, FALSE);
}

static void
settings_read(AiGuiSettings *self, JsonObject *object)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(SETTINGS); i++)
	{
		const Setting *setting = &SETTINGS[i];
		gpointer member = G_STRUCT_MEMBER_P(self, setting->offset);

		switch (setting->kind)
		{
			case SETTING_TEXT:
			{
				const gchar *text = ai_json_get_string(object, setting->name, NULL);

				if (text != NULL && *text != '\0')
				{
					g_free(*(gchar **)member);
					*(gchar **)member = g_strdup(text);
				}
				break;
			}
			case SETTING_BOOL:
				*(gboolean *)member = ai_json_get_boolean(object, setting->name, *(gboolean *)member);
				break;
			case SETTING_INT:
			{
				gint64 value = ai_json_get_int(object, setting->name, *(gint *)member);

				if (value >= setting->least && value <= setting->most)
					*(gint *)member = (gint)value;
				break;
			}
			case SETTING_LIST:
			default:
			{
				JsonArray *array = ai_json_get_array(object, setting->name);

				if (array != NULL)
				{
					g_strfreev(*(gchar ***)member);
					*(gchar ***)member = settings_read_list(array);
				}
				break;
			}
		}
	}
}

static void
free_history(gpointer data)
{
	g_list_free_full(data, g_free);
}

static void
settings_read_histories(AiGuiSettings *self, JsonObject *histories)
{
	JsonObjectIter iter;
	const gchar *name;
	JsonNode *node;

	json_object_iter_init(&iter, histories);
	while (json_object_iter_next(&iter, &name, &node))
	{
		g_auto(GStrv) lines = NULL;
		GList *list = NULL;
		guint i;

		if (!JSON_NODE_HOLDS_ARRAY(node) || g_hash_table_size(self->histories) >= 64)
			continue;
		lines = settings_read_list(json_node_get_array(node));
		for (i = 0; lines[i] != NULL; i++)
			list = g_list_prepend(list, g_strdup(lines[i]));
		g_hash_table_replace(self->histories, g_strdup(name), g_list_reverse(list));
	}
}

AiGuiSettings *
ai_gui_settings_load(const gchar *directory)
{
	AiGuiSettings *self = g_new0(AiGuiSettings, 1);
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = settings_path(directory);
	JsonObject *object;
	GStatBuf info;

	/*
	 * The first theme is the default, in both front-ends: whatever
	 * AI_THEMES lists first. Naming it here would be a second answer.
	 */
	self->theme = g_strdup(ai_theme_get(0)->name);
	self->color_scheme = g_strdup("system");
	self->light_theme = g_strdup("catppuccin-latte");
	self->dark_theme = g_strdup(ai_theme_get(0)->name);
	self->motion = g_strdup("system");
	self->zoom = 100;
	self->keep_process = TRUE;
	self->semantic_colours = TRUE;
	self->histories = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, free_history);

	if (g_stat(path, &info) != 0 || info.st_size > AI_GUI_SETTINGS_MAX_BYTES)
		return self;

	parser = json_parser_new();

	if (!json_parser_load_from_file(parser, path, &error))
	{
		g_debug("ai-gui: ignoring %s: %s", path, error->message);
		return self;
	}

	object = ai_json_root_object(parser);

	if (object == NULL)
	{
		g_debug("ai-gui: ignoring %s: not a JSON object", path);
		return self;
	}

	{
		const gchar *theme = ai_json_get_string(object, "theme", NULL);

		/*
		 * A palette this build does not have is not an error worth
		 * reporting: a file written by a newer ai-gui, or an older one,
		 * should still start. It falls back and says so to the log.
		 */
		if (theme != NULL && ai_theme_find(theme, NULL) != NULL)
		{
			g_free(self->theme);
			self->theme = g_strdup(theme);
			/* A file from before there was a mark for it was only ever
			 * written when somebody had chosen. */
			self->theme_chosen = ai_json_get_boolean(object, "theme-chosen", TRUE);
		}
		else if (theme != NULL)
		{
			g_debug("ai-gui: unknown saved theme '%s'; using %s", theme,
			        self->theme);
		}
	}

	{
		const gchar *scheme = ai_json_get_string(object, "color-scheme", NULL);

		if (settings_scheme_is_known(scheme))
		{
			g_free(self->color_scheme);
			self->color_scheme = g_strdup(scheme);
		}
		else if (scheme != NULL)
		{
			g_debug("ai-gui: unknown saved colour scheme '%s'; using %s",
			        scheme, self->color_scheme);
		}
	}

	settings_read(self, object);
	if (ai_theme_find(self->light_theme, NULL) == NULL)
	{
		g_free(self->light_theme);
		self->light_theme = g_strdup("catppuccin-latte");
	}
	if (ai_theme_find(self->dark_theme, NULL) == NULL)
	{
		g_free(self->dark_theme);
		self->dark_theme = g_strdup(ai_theme_get(0)->name);
	}
	if (ai_json_get_object(object, "histories") != NULL)
		settings_read_histories(self, ai_json_get_object(object, "histories"));

	return self;
}

static void
settings_write_list(JsonBuilder *builder, gchar **list)
{
	guint i;

	json_builder_begin_array(builder);
	for (i = 0; list != NULL && list[i] != NULL && i < SETTINGS_LIST_MAX; i++)
		json_builder_add_string_value(builder, list[i]);
	json_builder_end_array(builder);
}

gchar *
ai_gui_settings_to_data(AiGuiSettings *self)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	gsize i;

	g_return_val_if_fail(self != NULL, NULL);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "theme");
	json_builder_add_string_value(builder, self->theme);
	json_builder_set_member_name(builder, "theme-chosen");
	json_builder_add_boolean_value(builder, self->theme_chosen);
	json_builder_set_member_name(builder, "color-scheme");
	json_builder_add_string_value(builder, self->color_scheme);
	for (i = 0; i < G_N_ELEMENTS(SETTINGS); i++)
	{
		const Setting *setting = &SETTINGS[i];
		gconstpointer member = G_STRUCT_MEMBER_P(self, setting->offset);

		if (setting->kind == SETTING_TEXT && *(gchar * const *)member == NULL)
			continue;
		json_builder_set_member_name(builder, setting->name);
		switch (setting->kind)
		{
			case SETTING_TEXT:
				json_builder_add_string_value(builder, *(gchar * const *)member);
				break;
			case SETTING_BOOL:
				json_builder_add_boolean_value(builder, *(const gboolean *)member);
				break;
			case SETTING_INT:
				json_builder_add_int_value(builder, *(const gint *)member);
				break;
			case SETTING_LIST:
			default:
				settings_write_list(builder, *(gchar ** const *)member);
				break;
		}
	}
	json_builder_set_member_name(builder, "histories");
	json_builder_begin_object(builder);
	g_hash_table_iter_init(&iter, self->histories);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		GList *line;

		json_builder_set_member_name(builder, key);
		json_builder_begin_array(builder);
		for (line = value; line != NULL; line = line->next)
			json_builder_add_string_value(builder, line->data);
		json_builder_end_array(builder);
	}
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	json_generator_set_pretty(generator, TRUE);
	json_generator_set_root(generator, root);
	return json_generator_to_data(generator, NULL);
}

gchar *
ai_gui_settings_dup_path(const gchar *directory)
{
	return settings_path(directory);
}

gboolean
ai_gui_settings_save(
	AiGuiSettings  *self,
	const gchar    *directory,
	GError        **error
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = settings_path(directory);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_return_val_if_fail(self != NULL, FALSE);

	if (g_mkdir_with_parents(parent, 0700) != 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "cannot create %s", parent);
		return FALSE;
	}
	text = ai_gui_settings_to_data(self);

	/* Replaced atomically: a half-written settings file read on the next
	 * start would lose every value, not one. */
	return g_file_set_contents_full(path, text, -1,
	                                G_FILE_SET_CONTENTS_CONSISTENT |
	                                G_FILE_SET_CONTENTS_DURABLE,
	                                0600, error);
}

void
ai_gui_settings_set_theme(
	AiGuiSettings *self,
	const gchar   *theme
){
	g_return_if_fail(self != NULL);

	if (theme == NULL || ai_theme_find(theme, NULL) == NULL)
		return;

	g_free(self->theme);
	self->theme = g_strdup(theme);
	self->theme_chosen = TRUE;
}

const gchar *
ai_gui_settings_get_theme_for(const AiGuiSettings *self, gboolean dark)
{
	g_return_val_if_fail(self != NULL, NULL);

	if (!self->follow_scheme)
		return self->theme;
	return dark ? self->dark_theme : self->light_theme;
}

gint
ai_gui_settings_step_zoom(gint zoom, gint direction)
{
	static const gint steps[] = { 50, 67, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300 };
	gint i;

	if (direction == 0)
		return 100;
	if (direction > 0)
	{
		for (i = 0; i < (gint)G_N_ELEMENTS(steps); i++)
			if (steps[i] > zoom)
				return steps[i];
		return steps[G_N_ELEMENTS(steps) - 1];
	}
	for (i = (gint)G_N_ELEMENTS(steps) - 1; i >= 0; i--)
		if (steps[i] < zoom)
			return steps[i];
	return steps[0];
}

void
ai_gui_settings_set_color_scheme(
	AiGuiSettings *self,
	const gchar   *color_scheme
){
	g_return_if_fail(self != NULL);

	if (!settings_scheme_is_known(color_scheme))
		return;

	g_free(self->color_scheme);
	self->color_scheme = g_strdup(color_scheme);
}

void
ai_gui_settings_free(AiGuiSettings *self)
{
	gsize i;

	if (self == NULL)
		return;

	g_free(self->theme);
	g_free(self->color_scheme);
	for (i = 0; i < G_N_ELEMENTS(SETTINGS); i++)
	{
		gpointer member = G_STRUCT_MEMBER_P(self, SETTINGS[i].offset);

		if (SETTINGS[i].kind == SETTING_TEXT)
			g_free(*(gchar **)member);
		else if (SETTINGS[i].kind == SETTING_LIST)
			g_strfreev(*(gchar ***)member);
	}
	g_clear_pointer(&self->histories, g_hash_table_unref);
	g_free(self);
}
