/*
 * ai-user-theme.c - Palettes from files
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Three kinds of file give the eleven colours of an AiTheme: ai-glib's own
 * YAML, a base16 or base24 scheme, and a VS Code colour theme. They are
 * read into AiUserTheme, and AiThemeRegistry puts what it found behind the
 * lookup both front-ends already use (ai-theme.h), so a palette from a file
 * is picked, cycled to and remembered like one that was compiled in.
 *
 * These files are written by hand and downloaded from strangers. A bad one
 * costs itself and a line that says why, and nothing in one is more than a
 * colour: no path, no include, no style.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <yaml-glib.h>

#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-theme.h"
#include "core/ai-user-theme.h"

#define MAX_FILE_SIZE (1024 * 1024)
#define MAX_FILES (256)
#define MAX_NAME (64)
#define MAX_LABEL (80)
#define RELOAD_DELAY_MS (250)
#define COLOUR_UNSET (G_MAXUINT)

typedef enum
{
	ENTRY_BACKGROUND = 0,
	ENTRY_SURFACE,
	ENTRY_TEXT,
	ENTRY_MUTED,
	ENTRY_ACCENT,
	ENTRY_CYAN,
	ENTRY_GREEN,
	ENTRY_YELLOW,
	ENTRY_RED,
	ENTRY_NUMBER,
	ENTRY_FUNCTION,
	N_ENTRIES
} Entry;

static const gchar * const ENTRY_NAMES[N_ENTRIES] = {
	"background", "surface", "text", "muted", "accent", "cyan", "green", "yellow", "red", "number", "function"
};

struct _AiUserTheme
{
	gint       ref_count;
	gchar     *name;
	gchar     *label;
	gchar     *path;
	guint      colours[N_ENTRIES];
	GPtrArray *warnings;
};

G_DEFINE_BOXED_TYPE(AiUserTheme, ai_user_theme, ai_user_theme_ref, ai_user_theme_unref)

/* ================================================================
 * Colours
 * ================================================================ */

static guint
mix(guint a, guint b, gdouble part)
{
	guint out = 0;
	gint shift;

	for (shift = 16; shift >= 0; shift -= 8)
	{
		gdouble from = (gdouble)((a >> shift) & 255);
		gdouble to = (gdouble)((b >> shift) & 255);

		out |= (guint)(from + (to - from) * part + 0.5) << shift;
	}
	return out;
}

static gdouble
luminance(guint colour)
{
	static const gdouble WEIGHTS[3] = { 0.2126, 0.7152, 0.0722 };
	gdouble sum = 0.0;
	gint i;

	for (i = 0; i < 3; i++)
	{
		gdouble part = (gdouble)((colour >> (16 - 8 * i)) & 255) / 255.0;

		sum += WEIGHTS[i] * (part <= 0.03928 ? part / 12.92 : pow((part + 0.055) / 1.055, 2.4));
	}
	return sum;
}

/* WCAG's contrast ratio, from 1 to 21. */
static gdouble
contrast(guint a, guint b)
{
	gdouble first = luminance(a);
	gdouble second = luminance(b);

	return (MAX(first, second) + 0.05) / (MIN(first, second) + 0.05);
}

/*
 * `#rgb`, `#rrggbb`, `#rrggbbaa`, with or without the `#`. A see-through
 * colour is laid over @under, which is where it would be seen.
 */
static gboolean
parse_colour(const gchar *text, guint under, guint *out)
{
	guint digits[8];
	guint n = 0;
	guint colour;

	if (text == NULL)
		return FALSE;
	if (*text == '#')
		text++;
	else if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
		text += 2;
	for (; *text != '\0'; text++, n++)
	{
		if (n == 8 || !g_ascii_isxdigit(*text))
			return FALSE;
		digits[n] = (guint)g_ascii_xdigit_value(*text);
	}
	if (n == 3 || n == 4)
	{
		colour = digits[0] * 17 << 16 | digits[1] * 17 << 8 | digits[2] * 17;
		if (n == 4)
			colour = mix(under, colour, digits[3] / 15.0);
	}
	else if (n == 6 || n == 8)
	{
		colour = (digits[0] * 16 + digits[1]) << 16 | (digits[2] * 16 + digits[3]) << 8 |
			(digits[4] * 16 + digits[5]);
		if (n == 8)
			colour = mix(under, colour, (digits[6] * 16 + digits[7]) / 255.0);
	}
	else
		return FALSE;
	*out = colour;
	return TRUE;
}

/* ================================================================
 * Names
 * ================================================================ */

/* A file name and a word for `--theme`: lower-case letters, digits and
 * single dashes. */
static gchar *
slug(const gchar *text)
{
	g_autofree gchar *ascii = g_str_to_ascii(text, "C");
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *p;

	for (p = ascii; *p != '\0' && out->len < MAX_NAME; p++)
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(out, g_ascii_tolower(*p));
		else if (*p != '?' && out->len > 0 && out->str[out->len - 1] != '-')
			g_string_append_c(out, '-');
	}
	while (out->len > 0 && out->str[out->len - 1] == '-')
		g_string_truncate(out, out->len - 1);
	if (out->len == 0)
	{
		g_autofree gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);

		g_string_append_printf(out, "theme-%.8s", sum);
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static gboolean
is_builtin(const gchar *name)
{
	guint i;

	if (g_str_equal(name, "system"))
		return TRUE;
	for (i = 0; i < G_N_ELEMENTS(AI_THEMES); i++)
		if (g_str_equal(name, AI_THEMES[i].name))
			return TRUE;
	return FALSE;
}

/* @text on one line, for a menu. */
static gchar *
clean_label(const gchar *text)
{
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *p;
	guint n = 0;

	for (p = text; *p != '\0' && n < MAX_LABEL; p = g_utf8_next_char(p), n++)
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_isprint(c))
			g_string_append_unichar(out, c);
	}
	g_strstrip(out->str);
	return g_strdup(out->str);
}

/* ================================================================
 * A theme
 * ================================================================ */

static AiUserTheme *
theme_new(void)
{
	AiUserTheme *self = g_new0(AiUserTheme, 1);
	guint i;

	self->ref_count = 1;
	self->warnings = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < N_ENTRIES; i++)
		self->colours[i] = COLOUR_UNSET;
	return self;
}

static void
theme_set_name(AiUserTheme *self, const gchar *name, const gchar *label)
{
	g_free(self->name);
	g_free(self->label);
	self->name = slug(name);
	self->label = clean_label(label);
	if (self->label[0] == '\0')
	{
		g_free(self->label);
		self->label = g_strdup(self->name);
	}
	/* A file cannot take the place of a palette that comes with us: the
	 * name somebody has in their settings has to go on meaning it. */
	if (is_builtin(self->name))
	{
		g_autofree gchar *own = g_strconcat(self->name, "-user", NULL);

		g_ptr_array_add(self->warnings, g_strdup_printf("\"%s\" is a built-in theme; this one is called \"%s\"",
		                                                self->name, own));
		g_free(self->name);
		self->name = g_steal_pointer(&own);
	}
}

static void G_GNUC_PRINTF(2, 3)
theme_fail(GError **error, const gchar *format, ...)
{
	g_autofree gchar *message = NULL;
	va_list args;

	va_start(args, format);
	message = g_strdup_vprintf(format, args);
	va_end(args);
	g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "theme: %s", message);
}

/* Fill in what the file left out and look at what it did say. */
static gboolean
theme_complete(AiUserTheme *self, GError **error)
{
	guint *c = self->colours;
	gboolean dark;
	guint i;

	if (c[ENTRY_BACKGROUND] == COLOUR_UNSET || c[ENTRY_TEXT] == COLOUR_UNSET)
	{
		theme_fail(error, "\"%s\" has no %s colour", self->label,
		           c[ENTRY_BACKGROUND] == COLOUR_UNSET ? "background" : "text");
		return FALSE;
	}
	/* Nought is how a palette says it has no colours at all. */
	if (c[ENTRY_TEXT] == 0)
		c[ENTRY_TEXT] = 0x010101;
	if (c[ENTRY_BACKGROUND] == c[ENTRY_TEXT])
	{
		theme_fail(error, "\"%s\" has text in the colour of its background", self->label);
		return FALSE;
	}
	dark = luminance(c[ENTRY_BACKGROUND]) < luminance(c[ENTRY_TEXT]);
	if (c[ENTRY_SURFACE] == COLOUR_UNSET)
		c[ENTRY_SURFACE] = mix(c[ENTRY_BACKGROUND], c[ENTRY_TEXT], 0.1);
	if (c[ENTRY_MUTED] == COLOUR_UNSET)
		c[ENTRY_MUTED] = mix(c[ENTRY_TEXT], c[ENTRY_BACKGROUND], 0.3);
	if (c[ENTRY_GREEN] == COLOUR_UNSET)
		c[ENTRY_GREEN] = dark ? 0x8fce7a : 0x2e7d32;
	if (c[ENTRY_YELLOW] == COLOUR_UNSET)
		c[ENTRY_YELLOW] = dark ? 0xe5c07b : 0x8a6100;
	if (c[ENTRY_RED] == COLOUR_UNSET)
		c[ENTRY_RED] = dark ? 0xf07178 : 0xb3261e;
	if (c[ENTRY_CYAN] == COLOUR_UNSET)
		c[ENTRY_CYAN] = dark ? 0x7fd1de : 0x0b6e7c;
	if (c[ENTRY_ACCENT] == COLOUR_UNSET)
		c[ENTRY_ACCENT] = c[ENTRY_FUNCTION] != COLOUR_UNSET ? c[ENTRY_FUNCTION] : c[ENTRY_CYAN];
	if (c[ENTRY_NUMBER] == COLOUR_UNSET)
		c[ENTRY_NUMBER] = c[ENTRY_YELLOW];
	if (c[ENTRY_FUNCTION] == COLOUR_UNSET)
		c[ENTRY_FUNCTION] = c[ENTRY_ACCENT];
	for (i = ENTRY_TEXT; i < N_ENTRIES; i++)
	{
		gdouble ratio = contrast(c[i], c[ENTRY_BACKGROUND]);
		gdouble least = i == ENTRY_TEXT ? 4.5 : 3.0;

		if (ratio < least)
			g_ptr_array_add(self->warnings, g_strdup_printf(
				"%s #%06x is hard to read on #%06x: a contrast of %.1f, and %.1f is the least that is comfortable",
				ENTRY_NAMES[i], c[i], c[ENTRY_BACKGROUND], ratio, least));
	}
	return TRUE;
}

/* ================================================================
 * YAML
 * ================================================================ */

static const gchar *
yaml_text(YamlMapping *mapping, const gchar *key)
{
	YamlNode *node = yaml_mapping_get_member(mapping, key);

	return node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR ? yaml_node_get_scalar(node) : NULL;
}

static YamlMapping *
yaml_mapping_at(YamlMapping *mapping, const gchar *key)
{
	YamlNode *node = yaml_mapping_get_member(mapping, key);

	return node != NULL && yaml_node_get_node_type(node) == YAML_NODE_MAPPING ? yaml_node_get_mapping(node) : NULL;
}

/* base00 to base0F by what the scheme says each is for. */
static gboolean
read_base16(AiUserTheme *self, YamlMapping *palette, GError **error)
{
	static const struct
	{
		Entry        entry;
		const gchar *key;
	} SLOTS[] = {
		{ ENTRY_BACKGROUND, "base00" }, { ENTRY_SURFACE, "base01" }, { ENTRY_TEXT, "base05" },
		{ ENTRY_MUTED, "base04" }, { ENTRY_ACCENT, "base0E" }, { ENTRY_CYAN, "base0C" },
		{ ENTRY_GREEN, "base0B" }, { ENTRY_YELLOW, "base0A" }, { ENTRY_RED, "base08" },
		{ ENTRY_NUMBER, "base09" }, { ENTRY_FUNCTION, "base0D" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(SLOTS); i++)
	{
		const gchar *text = yaml_text(palette, SLOTS[i].key);

		if (!parse_colour(text, 0, &self->colours[SLOTS[i].entry]))
		{
			theme_fail(error, "%s is %s%s%s, not a colour", SLOTS[i].key,
			           text != NULL ? "\"" : "", text != NULL ? text : "missing", text != NULL ? "\"" : "");
			return FALSE;
		}
	}
	/* Some schemes have a base04 meant for a status bar. The text colour
	 * taken back a little is quiet, and can be read. */
	if (contrast(self->colours[ENTRY_MUTED], self->colours[ENTRY_BACKGROUND]) < 3.0)
		self->colours[ENTRY_MUTED] = mix(self->colours[ENTRY_TEXT], self->colours[ENTRY_BACKGROUND], 0.3);
	return TRUE;
}

static gboolean
read_own(AiUserTheme *self, YamlMapping *root, YamlMapping *colours, GError **error)
{
	static const gchar * const KEYS[] = { "name", "label", "author", "variant", "colors", "colours", NULL };
	g_autoptr(GList) names = yaml_mapping_get_members(root);
	g_autoptr(GList) entries = yaml_mapping_get_members(colours);
	GList *l;
	guint i;

	for (l = names; l != NULL; l = l->next)
		if (!g_strv_contains(KEYS, l->data))
			g_ptr_array_add(self->warnings, g_strdup_printf("\"%s\" is not a key of a theme", (const gchar *)l->data));
	for (l = entries; l != NULL; l = l->next)
	{
		const gchar *key = l->data;
		const gchar *text = yaml_text(colours, key);

		for (i = 0; i < N_ENTRIES; i++)
			if (g_str_equal(key, ENTRY_NAMES[i]))
				break;
		if (i == N_ENTRIES)
		{
			g_ptr_array_add(self->warnings, g_strdup_printf("\"%s\" is not a colour of a theme", key));
			continue;
		}
		if (text == NULL || text[0] == '\0')
		{
			/* `text: #ffffff` is a key and a comment. */
			theme_fail(error, "%s has no value; a colour needs quotes, as in \"#1e1e2e\"", key);
			return FALSE;
		}
		if (!parse_colour(text, self->colours[ENTRY_BACKGROUND] != COLOUR_UNSET ? self->colours[ENTRY_BACKGROUND] : 0,
		                  &self->colours[i]))
		{
			theme_fail(error, "%s is \"%s\", not a colour like \"#1e1e2e\"", key, text);
			return FALSE;
		}
	}
	return TRUE;
}

static AiUserTheme *
read_yaml(const gchar *data, gsize length, const gchar *fallback, GError **error)
{
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(AiUserTheme) self = theme_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *mapping;
	YamlMapping *colours;
	const gchar *name;
	const gchar *label;

	if (!yaml_parser_load_from_data(parser, data, (gssize)length, &local))
	{
		theme_fail(error, "not YAML: %s", local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		theme_fail(error, "not a theme: the file has no keys");
		return NULL;
	}
	mapping = yaml_node_get_mapping(root);
	name = yaml_text(mapping, "name");
	label = yaml_text(mapping, "label");
	/* base16 had `scheme` at the top and now has `name`, for what a menu
	 * shows; its identifier is the file name. */
	if (yaml_mapping_has_member(mapping, "base00") || yaml_text(mapping, "system") != NULL)
	{
		if (yaml_text(mapping, "scheme") != NULL)
			label = yaml_text(mapping, "scheme");
		else if (name != NULL)
			label = name;
		if (fallback != NULL)
			name = fallback;
		else
			name = label;
	}
	if (name == NULL || name[0] == '\0')
		name = fallback != NULL ? fallback : "theme";
	theme_set_name(self, name, label != NULL ? label : name);
	colours = yaml_mapping_at(mapping, "palette");
	if (colours == NULL && yaml_mapping_has_member(mapping, "base00"))
		colours = mapping;
	if (colours != NULL)
	{
		if (!read_base16(self, colours, error))
			return NULL;
	}
	else
	{
		colours = yaml_mapping_at(mapping, "colors");
		if (colours == NULL)
			colours = yaml_mapping_at(mapping, "colours");
		if (colours == NULL)
		{
			theme_fail(error, "not a theme: there is no \"colors\", and no base16 palette");
			return NULL;
		}
		if (!read_own(self, mapping, colours, error))
			return NULL;
	}
	return theme_complete(self, error) ? g_steal_pointer(&self) : NULL;
}

/* ================================================================
 * VS Code
 * ================================================================ */

/* JSON as VS Code reads it: comments, and a comma after the last one. */
static gchar *
plain_json(const gchar *data, gsize length)
{
	GString *out = g_string_sized_new(length + 1);
	gsize i = 0;

	while (i < length)
	{
		gchar c = data[i];

		if (c == '"')
		{
			gsize start = i++;

			while (i < length && data[i] != '"')
				i += data[i] == '\\' ? 2 : 1;
			i = MIN(i + 1, length);
			g_string_append_len(out, data + start, (gssize)(i - start));
		}
		else if (c == '/' && i + 1 < length && data[i + 1] == '/')
			while (i < length && data[i] != '\n')
				i++;
		else if (c == '/' && i + 1 < length && data[i + 1] == '*')
		{
			i += 2;
			while (i + 1 < length && !(data[i] == '*' && data[i + 1] == '/'))
				i++;
			i = MIN(i + 2, length);
		}
		else
		{
			if (c == ']' || c == '}')
			{
				gsize end = out->len;

				while (end > 0 && g_ascii_isspace(out->str[end - 1]))
					end--;
				if (end > 0 && out->str[end - 1] == ',')
					g_string_truncate(out, end - 1);
			}
			g_string_append_c(out, c);
			i++;
		}
	}
	return g_string_free(out, FALSE);
}

static gboolean
scope_matches(const gchar *scopes, const gchar *wanted)
{
	g_auto(GStrv) list = g_strsplit(scopes, ",", -1);
	guint i;

	for (i = 0; list[i] != NULL; i++)
		if (g_str_equal(g_strstrip(list[i]), wanted))
			return TRUE;
	return FALSE;
}

static const gchar *
token_colour(JsonArray *rules, const gchar *wanted)
{
	guint n = rules != NULL ? json_array_get_length(rules) : 0;
	guint i;

	for (i = 0; i < n; i++)
	{
		JsonObject *rule = ai_json_array_get_object(rules, i);
		const gchar *colour = ai_json_get_string(ai_json_get_object(rule, "settings"), "foreground", NULL);
		const gchar *scope = ai_json_get_string(rule, "scope", NULL);
		JsonArray *scopes = ai_json_get_array(rule, "scope");
		guint count = scopes != NULL ? json_array_get_length(scopes) : 0;
		guint k;

		if (colour == NULL)
			continue;
		if (scope != NULL && scope_matches(scope, wanted))
			return colour;
		for (k = 0; k < count; k++)
			if (scope_matches(ai_json_array_get_string(scopes, k, ""), wanted))
				return colour;
	}
	return NULL;
}

/*
 * The first colour of a list of places to look that can be read on the
 * background: a name with a capital or without a dot in front is one of
 * the workbench's colours, one that starts with `@` a token's.
 */
static guint
pick(JsonObject *colours, JsonArray *rules, const gchar * const *places, guint background, gdouble least)
{
	guint first = COLOUR_UNSET;
	guint i;

	for (i = 0; places[i] != NULL; i++)
	{
		const gchar *text = places[i][0] == '@' ? token_colour(rules, places[i] + 1)
			: ai_json_get_string(colours, places[i], NULL);
		guint colour = 0;

		if (!parse_colour(text, background != COLOUR_UNSET ? background : 0, &colour))
			continue;
		if (background == COLOUR_UNSET || contrast(colour, background) >= least)
			return colour;
		if (first == COLOUR_UNSET)
			first = colour;
	}
	return first;
}

static AiUserTheme *
read_vscode(const gchar *data, gsize length, const gchar *fallback, GError **error)
{
	static const gchar * const PLACES[N_ENTRIES][8] = {
		{ "editor.background", "window.background", "sideBar.background", NULL },
		{ "editorWidget.background", "sideBar.background", "input.background", "editorGroupHeader.tabsBackground", NULL },
		{ "editor.foreground", "foreground", "@source", NULL },
		{ "descriptionForeground", "sideBar.foreground", "editorLineNumber.activeForeground", "@comment", NULL },
		{ "activityBarBadge.background", "button.background", "textLink.foreground", "focusBorder", "@keyword", "@keyword.control", NULL },
		{ "terminal.ansiCyan", "terminal.ansiBrightCyan", "@support", "@entity.name.tag", NULL },
		{ "terminal.ansiGreen", "gitDecoration.addedResourceForeground", "terminal.ansiBrightGreen", "@string", NULL },
		{ "terminal.ansiYellow", "editorWarning.foreground", "terminal.ansiBrightYellow", "@entity.name.type", NULL },
		{ "terminal.ansiRed", "errorForeground", "editorError.foreground", "terminal.ansiBrightRed", "@invalid", NULL },
		{ "@constant.numeric", "@constant", NULL },
		{ "@entity.name.function", "@support.function", "@meta.function-call", NULL }
	};
	g_autofree gchar *json = plain_json(data, length);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(AiUserTheme) self = theme_new();
	g_autoptr(GError) local = NULL;
	JsonObject *root;
	JsonObject *colours;
	const gchar *name;
	guint i;

	if (!json_parser_load_from_data(parser, json, -1, &local))
	{
		theme_fail(error, "not JSON: %s", local->message);
		return NULL;
	}
	root = ai_json_root_object(parser);
	colours = ai_json_get_object(root, "colors");
	if (colours == NULL)
	{
		theme_fail(error, "not a VS Code colour theme: there is no \"colors\"%s",
		           root != NULL && json_object_has_member(root, "include") ? " (it includes another file, which is not read)" : "");
		return NULL;
	}
	name = ai_json_get_string(root, "name", fallback != NULL ? fallback : "theme");
	theme_set_name(self, name, name);
	if (json_object_has_member(root, "include"))
		g_ptr_array_add(self->warnings, g_strdup("it includes another file, which is not read"));
	self->colours[ENTRY_BACKGROUND] = pick(colours, NULL, PLACES[ENTRY_BACKGROUND], COLOUR_UNSET, 0);
	for (i = ENTRY_SURFACE; i < N_ENTRIES; i++)
		self->colours[i] = pick(colours, ai_json_get_array(root, "tokenColors"), PLACES[i],
		                        self->colours[ENTRY_BACKGROUND],
		                        i == ENTRY_SURFACE ? 0 : i == ENTRY_TEXT ? 4.5 : 3.0);
	/* A theme that names none of them leaves them to the editor. */
	if (self->colours[ENTRY_TEXT] == COLOUR_UNSET && self->colours[ENTRY_BACKGROUND] != COLOUR_UNSET)
		self->colours[ENTRY_TEXT] = luminance(self->colours[ENTRY_BACKGROUND]) < 0.2 ? 0xd4d4d4 : 0x1f1f1f;
	return theme_complete(self, error) ? g_steal_pointer(&self) : NULL;
}

/* ================================================================
 * Public: a theme
 * ================================================================ */

/**
 * ai_user_theme_new_from_data:
 * @data: (array length=length) (element-type guint8): the contents of a
 *   theme file
 * @length: its length in bytes, or -1 when @data ends with a nul
 * @fallback_name: (nullable): a name for a file that does not say its own
 * @error: return location for a #GError
 *
 * Reads a palette. What kind of file it is shows in the contents: JSON is a
 * VS Code colour theme, with the comments VS Code allows; YAML with a
 * `base00` is base16 or base24; any other YAML is ai-glib's own, documented
 * in docs/themes.org.
 *
 * Colours a file leaves out are made from the ones it has. One that is
 * hard to read is a warning, not an error.
 *
 * Returns: (transfer full) (nullable): a new #AiUserTheme, or %NULL with
 *   @error set
 */
AiUserTheme *
ai_user_theme_new_from_data(
	const gchar  *data,
	gssize        length,
	const gchar  *fallback_name,
	GError      **error
){
	gsize size;
	gsize i = 0;

	g_return_val_if_fail(data != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	size = length < 0 ? strlen(data) : (gsize)length;
	if (size > MAX_FILE_SIZE)
	{
		theme_fail(error, "larger than a theme can be");
		return NULL;
	}
	if (!g_utf8_validate(data, (gssize)size, NULL))
	{
		theme_fail(error, "not a text file");
		return NULL;
	}
	if (size >= 3 && memcmp(data, "\xef\xbb\xbf", 3) == 0)
	{
		data += 3;
		size -= 3;
	}
	while (i < size && g_ascii_isspace(data[i]))
		i++;
	if (i < size && (data[i] == '{' || (data[i] == '/' && i + 1 < size && (data[i + 1] == '/' || data[i + 1] == '*'))))
		return read_vscode(data, size, fallback_name, error);
	return read_yaml(data, size, fallback_name, error);
}

/* A file that is a file, and not a large one. Looked at after it is open,
 * so what is read is what was looked at. */
static gchar *
read_small_file(const gchar *path, gsize *out_length, GError **error)
{
	g_autofree gchar *data = NULL;
	struct stat info;
	gsize length = 0;
	gint fd;

	fd = g_open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY, 0);
	if (fd < 0)
	{
		gint saved = errno;

		theme_fail(error, "%s: %s", path, g_strerror(saved));
		return NULL;
	}
	if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size > MAX_FILE_SIZE)
	{
		theme_fail(error, "%s: not a file a theme could be in", path);
		close(fd);
		return NULL;
	}
	data = g_malloc((gsize)info.st_size + 1);
	while (length < (gsize)info.st_size)
	{
		gssize got = read(fd, data + length, (gsize)info.st_size - length);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		length += (gsize)got;
	}
	close(fd);
	data[length] = '\0';
	*out_length = length;
	return g_steal_pointer(&data);
}

/**
 * ai_user_theme_new_from_file:
 * @path: a theme file
 * @error: return location for a #GError
 *
 * ai_user_theme_new_from_data() for a file. Reads it here and now; on a
 * main loop use #AiThemeRegistry.
 *
 * Returns: (transfer full) (nullable): a new #AiUserTheme, or %NULL with
 *   @error set
 */
AiUserTheme *
ai_user_theme_new_from_file(
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *data = NULL;
	g_autofree gchar *stem = NULL;
	g_autoptr(GError) local = NULL;
	AiUserTheme *self;
	gchar *dot;
	gsize length = 0;

	g_return_val_if_fail(path != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	data = read_small_file(path, &length, error);
	if (data == NULL)
		return NULL;
	stem = g_path_get_basename(path);
	dot = strrchr(stem, '.');
	if (dot != NULL && dot != stem)
		*dot = '\0';
	if (!g_utf8_validate(stem, -1, NULL))
	{
		g_free(stem);
		stem = g_strdup("theme");
	}
	self = ai_user_theme_new_from_data(data, (gssize)length, stem, &local);
	if (self == NULL)
	{
		g_propagate_prefixed_error(error, g_steal_pointer(&local), "%s: ", path);
		return NULL;
	}
	self->path = g_strdup(path);
	return self;
}

/**
 * ai_user_theme_new_from_builtin:
 * @name: a built-in palette
 *
 * A built-in palette as a theme that can be written out, to begin one of
 * your own from.
 *
 * Returns: (transfer full) (nullable): a new #AiUserTheme, or %NULL when
 *   there is no such palette or it names no colours
 */
AiUserTheme *
ai_user_theme_new_from_builtin(const gchar *name)
{
	const AiTheme *theme = NULL;
	AiUserTheme *self;
	guint i;

	g_return_val_if_fail(name != NULL, NULL);

	for (i = 0; i < G_N_ELEMENTS(AI_THEMES); i++)
		if (g_str_equal(name, AI_THEMES[i].name))
			theme = &AI_THEMES[i];
	if (ai_theme_is_native(theme))
		return NULL;
	self = theme_new();
	self->name = g_strdup(theme->name);
	self->label = g_strdup(theme->name);
	self->colours[ENTRY_BACKGROUND] = theme->background;
	self->colours[ENTRY_SURFACE] = theme->surface;
	self->colours[ENTRY_TEXT] = theme->text;
	self->colours[ENTRY_MUTED] = theme->muted;
	self->colours[ENTRY_ACCENT] = theme->accent;
	self->colours[ENTRY_CYAN] = theme->cyan;
	self->colours[ENTRY_GREEN] = theme->green;
	self->colours[ENTRY_YELLOW] = theme->yellow;
	self->colours[ENTRY_RED] = theme->red;
	self->colours[ENTRY_NUMBER] = theme->number;
	self->colours[ENTRY_FUNCTION] = theme->function;
	return self;
}

/**
 * ai_user_theme_ref:
 * @self: an #AiUserTheme
 *
 * Returns: (transfer full): @self with one more reference
 */
AiUserTheme *
ai_user_theme_ref(AiUserTheme *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * ai_user_theme_unref:
 * @self: an #AiUserTheme
 *
 * Drops a reference, freeing @self when the last one goes.
 */
void
ai_user_theme_unref(AiUserTheme *self)
{
	g_return_if_fail(self != NULL);

	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->name);
	g_free(self->label);
	g_free(self->path);
	g_ptr_array_unref(self->warnings);
	g_free(self);
}

/**
 * ai_user_theme_get_name:
 * @self: an #AiUserTheme
 *
 * Returns: (transfer none): the word `--theme` takes: lower-case letters,
 *   digits and dashes
 */
const gchar *
ai_user_theme_get_name(AiUserTheme *self)
{
	g_return_val_if_fail(self != NULL, "");

	return self->name;
}

/**
 * ai_user_theme_get_label:
 * @self: an #AiUserTheme
 *
 * Returns: (transfer none): the name as its author wrote it
 */
const gchar *
ai_user_theme_get_label(AiUserTheme *self)
{
	g_return_val_if_fail(self != NULL, "");

	return self->label;
}

/**
 * ai_user_theme_get_path:
 * @self: an #AiUserTheme
 *
 * Returns: (transfer none) (nullable): the file it was read from
 */
const gchar *
ai_user_theme_get_path(AiUserTheme *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->path;
}

/**
 * ai_user_theme_get_dark:
 * @self: an #AiUserTheme
 *
 * Returns: whether the background is darker than the text
 */
gboolean
ai_user_theme_get_dark(AiUserTheme *self)
{
	g_return_val_if_fail(self != NULL, FALSE);

	return luminance(self->colours[ENTRY_BACKGROUND]) < luminance(self->colours[ENTRY_TEXT]);
}

/**
 * ai_user_theme_get_colour:
 * @self: an #AiUserTheme
 * @entry: `background`, `surface`, `text`, `muted`, `accent`, `cyan`,
 *   `green`, `yellow`, `red`, `number` or `function`
 *
 * Returns: the colour as 0xRRGGBB, or -1 for another word
 */
gint
ai_user_theme_get_colour(
	AiUserTheme *self,
	const gchar *entry
){
	guint i;

	g_return_val_if_fail(self != NULL, -1);

	for (i = 0; i < N_ENTRIES; i++)
		if (g_strcmp0(entry, ENTRY_NAMES[i]) == 0)
			return (gint)self->colours[i];
	return -1;
}

/**
 * ai_user_theme_dup_warnings:
 * @self: an #AiUserTheme
 *
 * What is worth telling the person who wrote the file: a colour that is
 * hard to read, a key that means nothing.
 *
 * Returns: (transfer full) (array zero-terminated=1): sentences, possibly
 *   none
 */
gchar **
ai_user_theme_dup_warnings(AiUserTheme *self)
{
	gchar **out;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	out = g_new0(gchar *, self->warnings->len + 1);
	for (i = 0; i < self->warnings->len; i++)
		out[i] = g_strdup(g_ptr_array_index(self->warnings, i));
	return out;
}

/**
 * ai_user_theme_to_yaml:
 * @self: an #AiUserTheme
 *
 * Writes the palette in ai-glib's own format, every entry in it.
 *
 * Returns: (transfer full): the contents of a theme file
 */
gchar *
ai_user_theme_to_yaml(AiUserTheme *self)
{
	g_autoptr(GString) out = NULL;
	const gchar *p;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	out = g_string_new("# An ai-glib theme; see docs/themes.org.\n");
	g_string_append_printf(out, "name: \"%s\"\nlabel: \"", self->name);
	for (p = self->label; *p != '\0'; p++)
	{
		if (*p == '"' || *p == '\\')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);
	}
	g_string_append(out, "\"\ncolors:\n");
	for (i = 0; i < N_ENTRIES; i++)
		g_string_append_printf(out, "  %s: \"#%06x\"\n", ENTRY_NAMES[i], self->colours[i]);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/* ================================================================
 * The registry
 * ================================================================ */

struct _AiThemeRegistry
{
	GObject     parent_instance;
	GPtrArray  *themes;      /* AiUserTheme */
	GPtrArray  *palettes;    /* const AiTheme, the same in the same order */
	GPtrArray  *monitors;
	GSource    *reload;
	guint       generation;
	gboolean    watching;
};

/**
 * AiThemeRegistry:
 *
 * The themes in the theme folders, followed as they are edited.
 */
G_DEFINE_TYPE(AiThemeRegistry, ai_theme_registry, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static AiThemeRegistry *default_registry = NULL;

/*
 * Every palette there has been, by name. One is never taken out: a window
 * that is drawing with a theme whose file was just deleted goes on drawing
 * with it. There are as many as there were names, and they are small.
 */
static GHashTable *interned = NULL;

static const AiTheme *
intern_palette(AiUserTheme *theme)
{
	AiTheme *palette;

	if (interned == NULL)
		interned = g_hash_table_new(g_str_hash, g_str_equal);
	palette = g_hash_table_lookup(interned, theme->name);
	if (palette == NULL)
	{
		palette = g_new0(AiTheme, 1);
		palette->name = g_intern_string(theme->name);
		g_hash_table_insert(interned, (gpointer)palette->name, palette);
	}
	palette->background = theme->colours[ENTRY_BACKGROUND];
	palette->surface = theme->colours[ENTRY_SURFACE];
	palette->text = theme->colours[ENTRY_TEXT];
	palette->muted = theme->colours[ENTRY_MUTED];
	palette->accent = theme->colours[ENTRY_ACCENT];
	palette->cyan = theme->colours[ENTRY_CYAN];
	palette->green = theme->colours[ENTRY_GREEN];
	palette->yellow = theme->colours[ENTRY_YELLOW];
	palette->red = theme->colours[ENTRY_RED];
	palette->number = theme->colours[ENTRY_NUMBER];
	palette->function = theme->colours[ENTRY_FUNCTION];
	return palette;
}

guint
ai_user_theme_count_internal(void)
{
	return default_registry != NULL ? default_registry->palettes->len : 0;
}

const AiTheme *
ai_user_theme_nth_internal(guint index)
{
	return index < ai_user_theme_count_internal() ? g_ptr_array_index(default_registry->palettes, index) : NULL;
}

static void
drop_reload(AiThemeRegistry *self)
{
	if (self->reload != NULL)
	{
		g_source_destroy(self->reload);
		g_clear_pointer(&self->reload, g_source_unref);
	}
}

static void
ai_theme_registry_finalize(GObject *object)
{
	AiThemeRegistry *self = AI_THEME_REGISTRY(object);

	drop_reload(self);
	g_ptr_array_unref(self->monitors);
	g_ptr_array_unref(self->themes);
	g_ptr_array_unref(self->palettes);
	G_OBJECT_CLASS(ai_theme_registry_parent_class)->finalize(object);
}

static void
ai_theme_registry_class_init(AiThemeRegistryClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_theme_registry_finalize;
	/**
	 * AiThemeRegistry::changed:
	 * @self: the registry
	 *
	 * The themes are not what they were: a file was added, changed or
	 * removed. The palette in use may have other colours now, so a frontend
	 * applies its theme again.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
monitor_free(gpointer data)
{
	g_file_monitor_cancel(data);
	g_object_unref(data);
}

static void
ai_theme_registry_init(AiThemeRegistry *self)
{
	self->themes = g_ptr_array_new_with_free_func((GDestroyNotify)ai_user_theme_unref);
	self->palettes = g_ptr_array_new();
	self->monitors = g_ptr_array_new_with_free_func(monitor_free);
}

/**
 * ai_theme_registry_get_default:
 *
 * The registry behind the theme lookup of both frontends. It is empty
 * until it is loaded; use it on the main thread.
 *
 * Returns: (transfer none): the registry
 */
AiThemeRegistry *
ai_theme_registry_get_default(void)
{
	if (default_registry == NULL)
		default_registry = g_object_new(AI_TYPE_THEME_REGISTRY, NULL);
	return default_registry;
}

/**
 * ai_theme_registry_dup_user_dir:
 *
 * Returns: (transfer full): where a person's own themes go:
 *   `$XDG_CONFIG_HOME/ai-glib/themes`
 */
gchar *
ai_theme_registry_dup_user_dir(void)
{
	return g_build_filename(g_get_user_config_dir(), "ai-glib", "themes", NULL);
}

/* The folders themes are in, the person's own first. */
static gchar **
theme_dirs(void)
{
	const gchar * const *system = g_get_system_data_dirs();
	GPtrArray *dirs = g_ptr_array_new();
	guint i;

	g_ptr_array_add(dirs, ai_theme_registry_dup_user_dir());
	for (i = 0; system[i] != NULL; i++)
		g_ptr_array_add(dirs, g_build_filename(system[i], "ai-glib", "themes", NULL));
	g_ptr_array_add(dirs, NULL);
	return (gchar **)g_ptr_array_free(dirs, FALSE);
}

static gboolean
is_theme_file(const gchar *name)
{
	return name[0] != '.' && (g_str_has_suffix(name, ".yaml") || g_str_has_suffix(name, ".yml") ||
	                          g_str_has_suffix(name, ".json"));
}

static gint
compare_names(gconstpointer a, gconstpointer b)
{
	return strcmp(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* Read every theme there is. Touches nothing but the disk, so it can be
 * on a thread. */
static GPtrArray *
scan_themes(const gchar * const *dirs)
{
	GPtrArray *found = g_ptr_array_new_with_free_func((GDestroyNotify)ai_user_theme_unref);
	g_autoptr(GHashTable) names = g_hash_table_new(g_str_hash, g_str_equal);
	guint i;
	guint k;

	for (i = 0; dirs[i] != NULL; i++)
	{
		g_autoptr(GDir) dir = g_dir_open(dirs[i], 0, NULL);
		g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_free);
		const gchar *name;

		while (dir != NULL && files->len < MAX_FILES && (name = g_dir_read_name(dir)) != NULL)
			if (is_theme_file(name))
				g_ptr_array_add(files, g_build_filename(dirs[i], name, NULL));
		g_ptr_array_sort(files, compare_names);
		for (k = 0; k < files->len; k++)
		{
			g_autoptr(GError) error = NULL;
			g_autoptr(AiUserTheme) theme = ai_user_theme_new_from_file(g_ptr_array_index(files, k), &error);

			if (theme == NULL)
			{
				/* Said out loud, or the theme is missing for no reason. */
				g_message("%s", error->message);
				continue;
			}
			/* The person's own comes before the system's. */
			if (g_hash_table_contains(names, theme->name))
			{
				g_debug("theme: %s: there is a \"%s\" already", theme->path, theme->name);
				continue;
			}
			g_hash_table_add(names, theme->name);
			g_ptr_array_add(found, g_steal_pointer(&theme));
		}
	}
	return found;
}

static gboolean
same_themes(GPtrArray *a, GPtrArray *b)
{
	guint i;

	if (a->len != b->len)
		return FALSE;
	for (i = 0; i < a->len; i++)
	{
		AiUserTheme *left = g_ptr_array_index(a, i);
		AiUserTheme *right = g_ptr_array_index(b, i);

		if (!g_str_equal(left->name, right->name) || !g_str_equal(left->label, right->label) ||
		    g_strcmp0(left->path, right->path) != 0 ||
		    memcmp(left->colours, right->colours, sizeof(left->colours)) != 0)
			return FALSE;
	}
	return TRUE;
}

/* @found is taken. */
static void
apply_themes(AiThemeRegistry *self, GPtrArray *found)
{
	gboolean same = same_themes(self->themes, found);
	guint i;

	g_ptr_array_unref(self->themes);
	self->themes = found;
	if (same)
		return;
	g_ptr_array_set_size(self->palettes, 0);
	for (i = 0; i < found->len; i++)
		g_ptr_array_add(self->palettes, (gpointer)intern_palette(g_ptr_array_index(found, i)));
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * ai_theme_registry_load:
 * @self: an #AiThemeRegistry
 *
 * Reads the theme folders: `ai-glib/themes` in the user's configuration
 * and in each of the system's data folders (`/usr/share`). For start-up,
 * before there is a loop to hold up; see ai_theme_registry_load_async().
 *
 * A file that is not a theme is skipped with a message.
 *
 * Returns: how many themes there are
 */
guint
ai_theme_registry_load(AiThemeRegistry *self)
{
	g_auto(GStrv) dirs = NULL;

	g_return_val_if_fail(AI_IS_THEME_REGISTRY(self), 0);

	dirs = theme_dirs();
	self->generation++;
	apply_themes(self, scan_themes((const gchar * const *)dirs));
	return self->themes->len;
}

typedef struct
{
	gchar **dirs;
	guint   generation;
} LoadJob;

static void
load_job_free(gpointer data)
{
	LoadJob *job = data;

	g_strfreev(job->dirs);
	g_free(job);
}

static void
load_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	LoadJob *job = data;

	(void)source;
	(void)cancellable;
	g_task_return_pointer(task, scan_themes((const gchar * const *)job->dirs), (GDestroyNotify)g_ptr_array_unref);
}

/**
 * ai_theme_registry_load_async:
 * @self: an #AiThemeRegistry
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the folders have been read
 * @user_data: data for @callback
 *
 * ai_theme_registry_load() on a worker thread. #AiThemeRegistry::changed is
 * emitted from ai_theme_registry_load_finish() when something is new.
 */
void
ai_theme_registry_load_async(
	AiThemeRegistry     *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	LoadJob *job;

	g_return_if_fail(AI_IS_THEME_REGISTRY(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_theme_registry_load_async);
	job = g_new0(LoadJob, 1);
	job->dirs = theme_dirs();
	job->generation = ++self->generation;
	g_task_set_task_data(task, job, load_job_free);
	g_task_run_in_thread(task, load_thread);
}

/**
 * ai_theme_registry_load_finish:
 * @self: an #AiThemeRegistry
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Takes over what ai_theme_registry_load_async() read, unless another load
 * was begun since.
 *
 * Returns: %FALSE with @error set when it was cancelled
 */
gboolean
ai_theme_registry_load_finish(
	AiThemeRegistry  *self,
	GAsyncResult     *result,
	GError          **error
){
	GPtrArray *found;
	LoadJob *job;

	g_return_val_if_fail(AI_IS_THEME_REGISTRY(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	job = g_task_get_task_data(G_TASK(result));
	found = g_task_propagate_pointer(G_TASK(result), error);
	if (found == NULL)
		return FALSE;
	if (job->generation == self->generation)
		apply_themes(self, found);
	else
		g_ptr_array_unref(found);
	return TRUE;
}

static void
on_reloaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	(void)user_data;
	ai_theme_registry_load_finish(AI_THEME_REGISTRY(source), result, NULL);
}

static gboolean
on_reload_due(gpointer user_data)
{
	AiThemeRegistry *self = user_data;

	g_clear_pointer(&self->reload, g_source_unref);
	ai_theme_registry_load_async(self, NULL, on_reloaded, NULL);
	return G_SOURCE_REMOVE;
}

/* An editor writes a file in several steps; wait for the last of them. */
static void
on_folder_changed(GFileMonitor *monitor, GFile *file, GFile *other, GFileMonitorEvent event, gpointer user_data)
{
	AiThemeRegistry *self = user_data;
	g_autoptr(GMainContext) context = g_main_context_ref_thread_default();

	(void)monitor;
	(void)file;
	(void)other;
	(void)event;
	drop_reload(self);
	self->reload = g_timeout_source_new(RELOAD_DELAY_MS);
	g_source_set_callback(self->reload, on_reload_due, self, NULL);
	g_source_attach(self->reload, context);
}

/**
 * ai_theme_registry_set_watching:
 * @self: an #AiThemeRegistry
 * @watching: whether to follow the folders
 *
 * Follows the theme folders, so a theme that is being written shows each
 * time it is saved. Needs a main loop on the calling thread. A folder that
 * does not exist yet is followed too.
 */
void
ai_theme_registry_set_watching(
	AiThemeRegistry *self,
	gboolean         watching
){
	g_auto(GStrv) dirs = NULL;
	guint i;

	g_return_if_fail(AI_IS_THEME_REGISTRY(self));

	watching = watching != FALSE;
	if (self->watching == watching)
		return;
	self->watching = watching;
	g_ptr_array_set_size(self->monitors, 0);
	drop_reload(self);
	if (!watching)
		return;
	dirs = theme_dirs();
	for (i = 0; dirs[i] != NULL; i++)
	{
		g_autoptr(GFile) folder = g_file_new_for_path(dirs[i]);
		GFileMonitor *monitor = g_file_monitor_directory(folder, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);

		if (monitor == NULL)
			continue;
		g_signal_connect_object(monitor, "changed", G_CALLBACK(on_folder_changed), self, 0);
		g_ptr_array_add(self->monitors, monitor);
	}
}

/**
 * ai_theme_registry_get_watching:
 * @self: an #AiThemeRegistry
 *
 * Returns: whether the theme folders are followed
 */
gboolean
ai_theme_registry_get_watching(AiThemeRegistry *self)
{
	g_return_val_if_fail(AI_IS_THEME_REGISTRY(self), FALSE);

	return self->watching;
}

/**
 * ai_theme_registry_get_n_themes:
 * @self: an #AiThemeRegistry
 *
 * Returns: how many themes came from files
 */
guint
ai_theme_registry_get_n_themes(AiThemeRegistry *self)
{
	g_return_val_if_fail(AI_IS_THEME_REGISTRY(self), 0);

	return self->themes->len;
}

/**
 * ai_theme_registry_get_theme:
 * @self: an #AiThemeRegistry
 * @index_: which theme
 *
 * Returns: (transfer none) (nullable): the theme, or %NULL past the end
 */
AiUserTheme *
ai_theme_registry_get_theme(
	AiThemeRegistry *self,
	guint            index_
){
	g_return_val_if_fail(AI_IS_THEME_REGISTRY(self), NULL);

	return index_ < self->themes->len ? g_ptr_array_index(self->themes, index_) : NULL;
}

/**
 * ai_theme_registry_find:
 * @self: an #AiThemeRegistry
 * @name: (nullable): a theme's name
 *
 * Returns: (transfer none) (nullable): the theme from a file with that name
 */
AiUserTheme *
ai_theme_registry_find(
	AiThemeRegistry *self,
	const gchar     *name
){
	guint i;

	g_return_val_if_fail(AI_IS_THEME_REGISTRY(self), NULL);

	for (i = 0; i < self->themes->len; i++)
	{
		AiUserTheme *theme = g_ptr_array_index(self->themes, i);

		if (g_strcmp0(theme->name, name) == 0)
			return theme;
	}
	return NULL;
}

/**
 * ai_theme_registry_import:
 * @self: an #AiThemeRegistry
 * @path: a theme file of any of the kinds
 *   ai_user_theme_new_from_data() reads
 * @replace: whether to replace a theme of the same name
 * @error: return location for a #GError
 *
 * Converts a theme to ai-glib's own format and puts it in the user's
 * folder. What is stored is the eleven colours and the name, written anew,
 * and nothing else of the file. Reads and writes here and now.
 *
 * Returns: (transfer full) (nullable): the theme's name, or %NULL with
 *   @error set
 */
gchar *
ai_theme_registry_import(
	AiThemeRegistry  *self,
	const gchar      *path,
	gboolean          replace,
	GError          **error
){
	g_autoptr(AiUserTheme) theme = NULL;
	g_autofree gchar *folder = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *yaml = NULL;
	AiUserTheme *present;

	g_return_val_if_fail(AI_IS_THEME_REGISTRY(self), NULL);
	g_return_val_if_fail(path != NULL, NULL);

	theme = ai_user_theme_new_from_file(path, error);
	if (theme == NULL)
		return NULL;
	folder = ai_theme_registry_dup_user_dir();
	file = g_strconcat(theme->name, ".yaml", NULL);
	target = g_build_filename(folder, file, NULL);
	present = ai_theme_registry_find(self, theme->name);
	if (!replace && (g_file_test(target, G_FILE_TEST_EXISTS) ||
	                 (present != NULL && present->path != NULL && g_str_has_prefix(present->path, folder))))
	{
		theme_fail(error, "there is a theme called \"%s\" already", theme->name);
		return NULL;
	}
	if (g_mkdir_with_parents(folder, 0700) != 0)
	{
		gint saved = errno;

		theme_fail(error, "%s: %s", folder, g_strerror(saved));
		return NULL;
	}
	yaml = ai_user_theme_to_yaml(theme);
	if (!g_file_set_contents_full(target, yaml, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error))
		return NULL;
	ai_theme_registry_load(self);
	return g_strdup(theme->name);
}

/**
 * ai_theme_registry_remove:
 * @self: an #AiThemeRegistry
 * @name: a theme's name
 * @error: return location for a #GError
 *
 * Deletes a theme's file from the user's folder. One of the system's stays.
 *
 * Returns: %TRUE when it is gone
 */
gboolean
ai_theme_registry_remove(
	AiThemeRegistry  *self,
	const gchar      *name,
	GError          **error
){
	g_autofree gchar *folder = NULL;
	g_autofree gchar *parent = NULL;
	AiUserTheme *theme;

	g_return_val_if_fail(AI_IS_THEME_REGISTRY(self), FALSE);

	theme = ai_theme_registry_find(self, name);
	folder = ai_theme_registry_dup_user_dir();
	parent = theme != NULL && theme->path != NULL ? g_path_get_dirname(theme->path) : NULL;
	if (g_strcmp0(parent, folder) != 0)
	{
		theme_fail(error, "\"%s\" is not one of your own themes", name != NULL ? name : "");
		return FALSE;
	}
	if (g_unlink(theme->path) != 0)
	{
		gint saved = errno;

		theme_fail(error, "%s: %s", theme->path, g_strerror(saved));
		return FALSE;
	}
	ai_theme_registry_load(self);
	return TRUE;
}
