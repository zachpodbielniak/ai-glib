/*
 * test-ai-user-theme.c - Palettes from files
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The configuration and data folders are temporary. A suite that read the
 * developer's themes would pass or fail by whose machine ran it.
 */

#include <string.h>

#include <glib/gstdio.h>

#include <math.h>
#include <ai-glib.h>

#include "core/ai-theme.h"

static gchar *sandbox;

static const gchar OWN[] =
	"name: Night Owl\nlabel: \"Night \\\"Owl\\\"\"\ncolors:\n  background: \"#011627\"\n  text: \"#d6deeb\"\n"
	"  accent: '#c792ea'\n  red: \"#f55\"\n";

static AiUserTheme *
read_theme(const gchar *data)
{
	g_autoptr(GError) error = NULL;
	AiUserTheme *theme = ai_user_theme_new_from_data(data, -1, "file", &error);

	g_assert_no_error(error);
	return theme;
}

static gboolean
warns(AiUserTheme *theme, const gchar *about)
{
	g_auto(GStrv) warnings = ai_user_theme_dup_warnings(theme);
	guint i;

	for (i = 0; warnings[i] != NULL; i++)
		if (strstr(warnings[i], about) != NULL)
			return TRUE;
	return FALSE;
}

static void
test_own(void)
{
	g_autoptr(AiUserTheme) theme = read_theme(OWN);
	g_autoptr(AiUserTheme) again = NULL;
	g_autofree gchar *yaml = ai_user_theme_to_yaml(theme);
	static const gchar * const ENTRIES[] = {
		"background", "surface", "text", "muted", "accent", "cyan", "green", "yellow", "red", "number", "function"
	};
	guint i;

	g_assert_cmpstr(ai_user_theme_get_name(theme), ==, "night-owl");
	g_assert_cmpstr(ai_user_theme_get_label(theme), ==, "Night \"Owl\"");
	g_assert_true(ai_user_theme_get_dark(theme));
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "background"), ==, 0x011627);
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "red"), ==, 0xff5555);
	g_assert_cmpint(ai_user_theme_get_colour(theme, "mauve"), ==, -1);
	again = read_theme(yaml);
	g_assert_cmpstr(ai_user_theme_get_label(again), ==, "Night \"Owl\"");
	for (i = 0; i < G_N_ELEMENTS(ENTRIES); i++)
	{
		g_assert_cmpint(ai_user_theme_get_colour(theme, ENTRIES[i]), >=, 0);
		g_assert_cmpint(ai_user_theme_get_colour(theme, ENTRIES[i]), ==, ai_user_theme_get_colour(again, ENTRIES[i]));
	}
}

static void
test_base16(void)
{
	static const gchar old[] =
		"scheme: \"Ocean\"\nauthor: \"x\"\nbase00: \"2b303b\"\nbase01: \"343d46\"\nbase02: \"4f5b66\"\nbase03: \"65737e\"\n"
		"base04: \"a7adba\"\nbase05: \"c0c5ce\"\nbase06: \"dfe1e8\"\nbase07: \"eff1f5\"\nbase08: \"bf616a\"\nbase09: \"d08770\"\n"
		"base0A: \"ebcb8b\"\nbase0B: \"000012\"\nbase0C: \"96b5b4\"\nbase0D: \"8fa1b3\"\nbase0E: \"1e1020\"\nbase0F: \"ab7967\"\n";
	static const gchar new24[] =
		"system: \"base24\"\nname: \"Day\"\nvariant: \"light\"\npalette:\n  base00: \"#ffffff\"\n  base01: \"#eeeeee\"\n"
		"  base04: \"#dddddd\"\n  base05: \"#000000\"\n  base08: \"#aa0000\"\n  base09: \"#aa5500\"\n  base0A: \"#886600\"\n"
		"  base0B: \"#006600\"\n  base0C: \"#006666\"\n  base0D: \"#0000aa\"\n  base0E: \"#660066\"\n  base10: \"#ffffff\"\n";
	g_autoptr(AiUserTheme) theme = read_theme(old);
	g_autoptr(AiUserTheme) day = read_theme(new24);

	g_assert_cmpstr(ai_user_theme_get_name(theme), ==, "file");
	g_assert_cmpstr(ai_user_theme_get_label(theme), ==, "Ocean");
	/* Scalars that YAML would make a number of. */
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "green"), ==, 0x000012);
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "accent"), ==, 0x1e1020);
	g_assert_true(warns(theme, "accent #1e1020"));
	g_assert_cmpstr(ai_user_theme_get_label(day), ==, "Day");
	g_assert_false(ai_user_theme_get_dark(day));
	/* Black is not "no colour", and a base04 nobody could read is not used. */
	g_assert_cmpint(ai_user_theme_get_colour(day, "text"), !=, 0);
	g_assert_cmphex((guint)ai_user_theme_get_colour(day, "muted"), !=, 0xdddddd);
	g_assert_false(warns(day, "muted"));
}

static void
test_vscode(void)
{
	g_autoptr(AiUserTheme) theme = read_theme(
		"// a theme\n{\n  \"name\": \"Night // Owl\", /* here */\n  \"type\": \"dark\",\n  \"colors\": {\n"
		"    \"editor.background\": \"#101010\",\n    \"editor.foreground\": \"#FFFFFF80\",\n"
		"    \"foreground\": \"#eeeeee\",\n    \"activityBarBadge.background\": \"#222222\",\n"
		"    \"button.background\": \"#44aaff\",\n    \"terminal.ansiRed\": \"#ff4444\",\n  },\n"
		"  \"tokenColors\": [\n    { \"settings\": { \"foreground\": \"#ffffff\" } },\n"
		"    { \"scope\": \"comment, string\", \"settings\": { \"foreground\": \"#88cc88\" } },\n"
		"    { \"scope\": [\"constant.numeric\", 7], \"settings\": { \"foreground\": \"#ffaa00\" } },\n"
		"    { \"scope\": \"entity.name.function\", \"settings\": { \"fontStyle\": \"\", \"foreground\": \"#00ccff\" } },\n  ],\n}\n");

	g_assert_cmpstr(ai_user_theme_get_name(theme), ==, "night-owl");
	g_assert_cmpstr(ai_user_theme_get_label(theme), ==, "Night // Owl");
	/* See-through white over nearly black. */
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "text"), ==, 0x888888);
	/* The badge cannot be read on this background, the button can. */
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "accent"), ==, 0x44aaff);
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "green"), ==, 0x88cc88);
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "number"), ==, 0xffaa00);
	g_assert_cmphex((guint)ai_user_theme_get_colour(theme, "function"), ==, 0x00ccff);
}

static void
test_malformed(void)
{
	static const struct
	{
		const gchar *data;
		const gchar *message;
	} CASES[] = {
		{ "", "no keys" }, { "just words", "no keys" }, { "- a\n- b\n", "no keys" }, { "a: [1", "not YAML" },
		{ "colors: 7\n", "no \"colors\"" }, { "colors: {}\n", "no background" },
		{ "colors:\n  background: \"#000000\"\n", "no text" },
		{ "colors:\n  background: #000000\n  text: \"#fff\"\n", "needs quotes" },
		{ "colors:\n  background: \"#00000g\"\n", "not a colour" }, { "colors:\n  background: \"#12345\"\n", "not a colour" },
		{ "colors:\n  background: [1]\n", "no value" },
		{ "colors:\n  background: \"#123456\"\n  text: \"#123456\"\n", "colour of its background" },
		{ "base00: \"000000\"\n", "base01 is missing" }, { "{", "not JSON" }, { "{\"colors\": []}", "no \"colors\"" },
		{ "{\"colors\": {}}", "no background" }, { "{\"include\": \"./x.json\"}", "includes another file" },
		{ "{\"colors\": {\"editor.background\": 7}}", "no background" }, { "/* open", "no \"colors\"" },
		{ "{\"colors\": {\"editor.background\": \"#000000\"}, \"tokenColors\": [null, [], {\"scope\": null}]}", NULL }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(AiUserTheme) theme = ai_user_theme_new_from_data(CASES[i].data, -1, NULL, &error);

		if (CASES[i].message == NULL)
		{
			g_assert_no_error(error);
			continue;
		}
		g_assert_null(theme);
		g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
		if (strstr(error->message, CASES[i].message) == NULL)
			g_error("%s: \"%s\", not \"%s\"", CASES[i].data, error->message, CASES[i].message);
	}
}

/* Nothing that arrives in a file ends the program. */
static void
test_damaged(void)
{
	static const gchar * const WHOLE[] = {
		OWN, "{\"name\":\"n\",\"colors\":{\"editor.background\":\"#111111\",\"editor.foreground\":\"#eee\"},"
		"\"tokenColors\":[{\"scope\":[\"comment\"],\"settings\":{\"foreground\":\"#999\"}}]} // end"
	};
	g_autoptr(GRand) rand = g_rand_new_with_seed(0x7e57);
	g_autofree gchar *deep = g_strnfill(200000, '[');
	guint i;
	guint k;

	for (i = 0; i < 4000; i++)
	{
		g_autofree gchar *data = g_strdup(WHOLE[i % 2]);
		gsize length = strlen(data);
		g_autoptr(AiUserTheme) theme = NULL;

		for (k = (guint)g_rand_int_range(rand, 1, 4); k > 0; k--)
			data[g_rand_int_range(rand, 0, (gint32)length)] = (gchar)g_rand_int_range(rand, 1, 127);
		if (i % 5 == 0)
			data[g_rand_int_range(rand, 0, (gint32)length)] = '\0';
		theme = ai_user_theme_new_from_data(data, -1, NULL, NULL);
	}
	g_assert_null(ai_user_theme_new_from_data(deep, -1, NULL, NULL));
	deep[0] = '{';
	g_assert_null(ai_user_theme_new_from_data(deep, -1, NULL, NULL));
	g_assert_null(ai_user_theme_new_from_data("\xff\xfe", -1, NULL, NULL));
}

static void
test_builtins(void)
{
	guint i;

	for (i = 0; i < ai_theme_count(); i++)
	{
		const AiTheme *builtin = ai_theme_get(i);
		g_autoptr(AiUserTheme) theme = ai_user_theme_new_from_builtin(builtin->name);
		g_autofree gchar *yaml = NULL;
		g_autoptr(AiUserTheme) copy = NULL;

		if (ai_theme_is_native(builtin))
		{
			g_assert_null(theme);
			continue;
		}
		yaml = ai_user_theme_to_yaml(theme);
		copy = read_theme(yaml);
		/* It does not take the place of the one it was made from. */
		g_assert_true(g_str_has_suffix(ai_user_theme_get_name(copy), "-user"));
		g_assert_true(warns(copy, "built-in"));
		g_assert_cmpint(ai_user_theme_get_colour(copy, "function"), ==, (gint)builtin->function);
		if (warns(copy, "hard to read"))
			g_assert_cmpstr(builtin->name, ==, "catppuccin-latte");
	}
	g_assert_null(ai_user_theme_new_from_builtin("nothing"));
}

static gdouble
luminance_of(guint colour)
{
	gdouble part[3];
	guint i;

	for (i = 0; i < 3; i++)
	{
		part[i] = (gdouble)((colour >> (16 - 8 * i)) & 255) / 255.0;
		part[i] = part[i] <= 0.03928 ? part[i] / 12.92 : pow((part[i] + 0.055) / 1.055, 2.4);
	}
	return 0.2126 * part[0] + 0.7152 * part[1] + 0.0722 * part[2];
}

static gdouble
contrast_of(guint a, guint b)
{
	gdouble first = luminance_of(a), second = luminance_of(b);

	return (MAX(first, second) + 0.05) / (MIN(first, second) + 0.05);
}

/* The changed words of a diff can be read in every palette, and told from
 * the rest of their line without any colour. */
static void
test_changed_words(void)
{
	static const AiStyleTag WORDS[][2] = {
		{ AI_STYLE_ADDED_WORD, AI_STYLE_ADDED }, { AI_STYLE_REMOVED_WORD, AI_STYLE_REMOVED }
	};
	guint i, k;

	for (k = 0; k < G_N_ELEMENTS(WORDS); k++)
	{
		g_assert_cmpint(ai_theme_role_for_tag(WORDS[k][0]), ==, ai_theme_role_for_tag(WORDS[k][1]));
		g_assert_cmpint(ai_theme_emphasis_for_tag(WORDS[k][0]), !=, ai_theme_emphasis_for_tag(WORDS[k][1]));
		g_assert_cmpint(ai_style_tag_from_string(ai_style_tag_to_string(WORDS[k][0])), ==, WORDS[k][0]);
	}
	for (i = 0; i < G_N_ELEMENTS(AI_THEMES); i++)
	{
		const AiTheme *theme = &AI_THEMES[i];
		const guint inks[] = { theme->green, theme->red };

		for (k = 0; k < G_N_ELEMENTS(inks) && !ai_theme_is_native(theme); k++)
			/* WCAG's least for bold text is 3; latte's published green is a shade under. */
			if (contrast_of(inks[k], theme->background) < 2.95)
			{
				g_test_message("%s: #%06x is %.2f", theme->name, inks[k], contrast_of(inks[k], theme->background));
				g_test_fail();
			}
	}
}

/* ================================================================
 * The registry
 * ================================================================ */

static void
count(gpointer object, gpointer user_data)
{
	(void)object;
	(*(guint *)user_data)++;
}

static void
write_theme(const gchar *folder, const gchar *name, const gchar *data)
{
	g_autofree gchar *path = g_build_filename(folder, name, NULL);

	g_assert_cmpint(g_mkdir_with_parents(folder, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, data, -1, NULL));
}

static void
test_registry(void)
{
	AiThemeRegistry *registry = ai_theme_registry_get_default();
	g_autofree gchar *user = ai_theme_registry_dup_user_dir();
	g_autofree gchar *system = g_build_filename(sandbox, "share", "ai-glib", "themes", NULL);
	g_autofree gchar *outside = g_build_filename(sandbox, "Owl Two.json", NULL);
	g_autofree gchar *name = NULL;
	g_autoptr(GError) error = NULL;
	guint builtins = (guint)G_N_ELEMENTS(AI_THEMES);
	guint changed = 0;
	guint index = 0;
	gulong handler = g_signal_connect(registry, "changed", G_CALLBACK(count), &changed);
	const AiTheme *owl;

	g_assert_true(g_str_has_prefix(user, sandbox));
	g_assert_cmpuint(ai_theme_count(), ==, builtins);
	g_assert_cmpuint(ai_theme_registry_load(registry), ==, 0);
	g_assert_cmpuint(changed, ==, 0);

	write_theme(system, "a.yaml", "name: night-owl\ncolors: {background: '#000011', text: '#ffffff'}\n");
	write_theme(system, "b.yaml", "name: b\ncolors: {background: '#000022', text: '#ffffff'}\n");
	write_theme(user, "owl.yaml", OWN);
	write_theme(user, "notes.txt", "not looked at");
	write_theme(user, "bad.yaml", "colors: 1\n");
	g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, "*bad.yaml*");
	g_assert_cmpuint(ai_theme_registry_load(registry), ==, 2);
	g_test_assert_expected_messages();
	g_assert_cmpuint(changed, ==, 1);
	/* The same lookup the built-in ones are found with. */
	g_assert_cmpuint(ai_theme_count(), ==, builtins + 2);
	owl = ai_theme_find("night-owl", &index);
	g_assert_cmpuint(index, ==, builtins);
	g_assert_true(ai_theme_get(index) == owl);
	g_assert_cmphex(owl->background, ==, 0x011627);
	g_assert_true(ai_theme_is_dark(owl));
	g_assert_cmpstr(ai_theme_get(0)->name, ==, "catppuccin-mocha");
	g_assert_true(ai_theme_get(builtins + 2) == ai_theme_get(0));

	/* Changed in place: a window keeps the pointer. */
	{
		g_autofree gchar *bad = g_build_filename(user, "bad.yaml", NULL);

		g_assert_cmpint(g_unlink(bad), ==, 0);
	}
	write_theme(user, "owl.yaml", "name: night-owl\ncolors: {background: '#020202', text: '#ffffff'}\n");
	ai_theme_registry_load(registry);
	g_assert_cmpuint(changed, ==, 2);
	g_assert_cmphex(owl->background, ==, 0x020202);
	ai_theme_registry_load(registry);
	g_assert_cmpuint(changed, ==, 2);

	write_theme(sandbox, "Owl Two.json", "{\"name\":\"Owl Two\",\"colors\":{\"editor.background\":\"#111111\"}}");
	name = ai_theme_registry_import(registry, outside, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(name, ==, "owl-two");
	g_assert_nonnull(ai_theme_find("owl-two", NULL));
	g_assert_null(ai_theme_registry_import(registry, outside, FALSE, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	g_clear_error(&error);
	g_free(name);
	name = ai_theme_registry_import(registry, outside, TRUE, &error);
	g_assert_no_error(error);
	g_assert_null(ai_theme_registry_import(registry, sandbox, TRUE, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	g_assert_true(ai_theme_registry_remove(registry, "owl-two", &error));
	g_assert_false(ai_theme_registry_remove(registry, "b", &error));
	g_clear_error(&error);
	g_assert_false(ai_theme_registry_remove(registry, "../x", NULL));
	/* The one that is gone still has its colours for whoever draws it. */
	g_assert_true(ai_theme_registry_remove(registry, "night-owl", NULL));
	g_assert_cmphex(owl->background, ==, 0x000011);
	g_assert_cmpuint(ai_theme_registry_get_n_themes(registry), ==, 2);
	g_signal_handler_disconnect(registry, handler);
}

static gboolean
on_beat(gpointer user_data)
{
	(*(guint *)user_data)++;
	return G_SOURCE_CONTINUE;
}

static gboolean
on_late(gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/* A theme shows when its file is saved, and the loop goes on meanwhile. */
static void
test_watching(void)
{
	AiThemeRegistry *registry = ai_theme_registry_get_default();
	g_autofree gchar *user = ai_theme_registry_dup_user_dir();
	guint changed = 0;
	guint beats = 0;
	gboolean late = FALSE;
	gulong handler = g_signal_connect(registry, "changed", G_CALLBACK(count), &changed);
	guint beat = g_timeout_add(10, on_beat, &beats);
	guint limit = g_timeout_add_seconds(20, on_late, &late);

	g_assert_cmpint(g_mkdir_with_parents(user, 0700), ==, 0);
	ai_theme_registry_set_watching(registry, TRUE);
	g_assert_true(ai_theme_registry_get_watching(registry));
	write_theme(user, "live.yaml", "name: live\ncolors: {background: '#000000', text: '#ffffff'}\n");
	while (changed == 0 && !late)
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(late);
	g_assert_cmpuint(beats, >, 3);
	g_assert_nonnull(ai_theme_find("live", NULL));
	ai_theme_registry_set_watching(registry, FALSE);
	g_source_remove(beat);
	g_source_remove(limit);
	g_signal_handler_disconnect(registry, handler);
}

/* The files in data/themes are themes, and can be read. */
static void
test_shipped(void)
{
	g_autofree gchar *folder = g_build_filename(g_getenv("AI_TEST_SRCDIR") != NULL ? g_getenv("AI_TEST_SRCDIR") : ".", "data", "themes", NULL);
	g_autoptr(GDir) dir = g_dir_open(folder, 0, NULL);
	const gchar *name;
	guint n = 0;

	if (dir == NULL)
	{
		g_test_skip("not run from the source folder");
		return;
	}
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(folder, name, NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(AiUserTheme) theme = ai_user_theme_new_from_file(path, &error);
		g_auto(GStrv) warnings = NULL;

		g_assert_no_error(error);
		warnings = ai_user_theme_dup_warnings(theme);
		if (warnings[0] != NULL)
			g_error("%s: %s", name, warnings[0]);
		g_assert_true(g_str_has_prefix(name, ai_user_theme_get_name(theme)));
		n++;
	}
	g_assert_cmpuint(n, >, 0);
}

static void
remove_tree(const gchar *path)
{
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		remove_tree(child);
	}
	g_remove(path);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *config = NULL;
	g_autofree gchar *share = NULL;
	gint status;

	g_test_init(&argc, &argv, NULL);
	sandbox = g_dir_make_tmp("ai-theme-XXXXXX", NULL);
	g_assert_nonnull(sandbox);
	config = g_build_filename(sandbox, "config", NULL);
	share = g_build_filename(sandbox, "share", NULL);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_CONFIG_HOME", config, TRUE);
	g_setenv("XDG_DATA_DIRS", share, TRUE);
	g_test_add_func("/ai-glib/user-theme/builtins", test_builtins);
	g_test_add_func("/ai-glib/user-theme/changed-words", test_changed_words);
	g_test_add_func("/ai-glib/user-theme/own", test_own);
	g_test_add_func("/ai-glib/user-theme/base16", test_base16);
	g_test_add_func("/ai-glib/user-theme/vscode", test_vscode);
	g_test_add_func("/ai-glib/user-theme/malformed", test_malformed);
	g_test_add_func("/ai-glib/user-theme/damaged", test_damaged);
	g_test_add_func("/ai-glib/user-theme/shipped", test_shipped);
	g_test_add_func("/ai-glib/user-theme/registry", test_registry);
	g_test_add_func("/ai-glib/user-theme/watching", test_watching);
	status = g_test_run();
	remove_tree(sandbox);
	g_free(sandbox);
	return status;
}
