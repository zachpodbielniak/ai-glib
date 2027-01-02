/*
 * ai-gui-util.c - Small shared helpers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <langinfo.h>
#include <string.h>

#include "ai-gui-util.h"
#include "ai-gui-i18n.h"

gboolean
ai_gui_value_from_string(
	GValue      *value,
	GParamSpec  *pspec,
	const gchar *text
){
	GType type;
	gchar *end = NULL;

	g_return_val_if_fail(value != NULL, FALSE);
	g_return_val_if_fail(pspec != NULL, FALSE);
	g_return_val_if_fail(text != NULL, FALSE);

	type = G_PARAM_SPEC_VALUE_TYPE(pspec);
	g_value_init(value, type);

	if (type == G_TYPE_STRING)
	{
		g_value_set_string(value, text);
		return TRUE;
	}

	if (type == G_TYPE_BOOLEAN)
	{
		if (g_ascii_strcasecmp(text, "true") == 0 ||
		    g_ascii_strcasecmp(text, "yes") == 0 ||
		    g_ascii_strcasecmp(text, "on") == 0 ||
		    g_strcmp0(text, "1") == 0)
		{
			g_value_set_boolean(value, TRUE);
			return TRUE;
		}

		if (g_ascii_strcasecmp(text, "false") == 0 ||
		    g_ascii_strcasecmp(text, "no") == 0 ||
		    g_ascii_strcasecmp(text, "off") == 0 ||
		    g_strcmp0(text, "0") == 0)
		{
			g_value_set_boolean(value, FALSE);
			return TRUE;
		}

		return FALSE;
	}

	if (type == G_TYPE_INT || type == G_TYPE_UINT ||
	    type == G_TYPE_INT64 || type == G_TYPE_UINT64)
	{
		gint64 parsed = g_ascii_strtoll(text, &end, 10);

		if (end == text || *end != '\0')
			return FALSE;

		if (type == G_TYPE_INT)
			g_value_set_int(value, (gint)parsed);
		else if (type == G_TYPE_UINT)
			g_value_set_uint(value, (guint)parsed);
		else if (type == G_TYPE_INT64)
			g_value_set_int64(value, parsed);
		else
			g_value_set_uint64(value, (guint64)parsed);

		return TRUE;
	}

	if (type == G_TYPE_DOUBLE || type == G_TYPE_FLOAT)
	{
		gdouble parsed = g_ascii_strtod(text, &end);

		if (end == text || *end != '\0')
			return FALSE;

		if (type == G_TYPE_DOUBLE)
			g_value_set_double(value, parsed);
		else
			g_value_set_float(value, (gfloat)parsed);

		return TRUE;
	}

	if (G_TYPE_IS_ENUM(type))
	{
		GEnumClass *klass = g_type_class_ref(type);
		GEnumValue *entry = g_enum_get_value_by_nick(klass, text);

		if (entry == NULL)
			entry = g_enum_get_value_by_name(klass, text);

		if (entry != NULL)
			g_value_set_enum(value, entry->value);

		g_type_class_unref(klass);
		return entry != NULL;
	}

	return FALSE;
}

gchar *
ai_gui_value_to_string(
	GObject    *object,
	GParamSpec *pspec
){
	GValue value = G_VALUE_INIT;
	GType type;
	gchar *text = NULL;

	g_return_val_if_fail(G_IS_OBJECT(object), NULL);
	g_return_val_if_fail(pspec != NULL, NULL);

	type = G_PARAM_SPEC_VALUE_TYPE(pspec);
	g_value_init(&value, type);
	g_object_get_property(object, g_param_spec_get_name(pspec), &value);

	if (type == G_TYPE_STRING)
		text = g_strdup(g_value_get_string(&value) != NULL
		                ? g_value_get_string(&value) : "");
	else if (type == G_TYPE_BOOLEAN)
		text = g_strdup(g_value_get_boolean(&value) ? "true" : "false");
	else if (type == G_TYPE_INT)
		text = g_strdup_printf("%d", g_value_get_int(&value));
	else if (type == G_TYPE_UINT)
		text = g_strdup_printf("%u", g_value_get_uint(&value));
	else if (type == G_TYPE_INT64)
		text = g_strdup_printf("%" G_GINT64_FORMAT, g_value_get_int64(&value));
	else if (type == G_TYPE_UINT64)
		text = g_strdup_printf("%" G_GUINT64_FORMAT, g_value_get_uint64(&value));
	else if (type == G_TYPE_DOUBLE)
		text = g_strdup_printf("%g", g_value_get_double(&value));
	else if (type == G_TYPE_FLOAT)
		text = g_strdup_printf("%g", (gdouble)g_value_get_float(&value));
	else if (G_TYPE_IS_ENUM(type))
	{
		GEnumClass *klass = g_type_class_ref(type);
		GEnumValue *entry = g_enum_get_value(klass, g_value_get_enum(&value));

		text = g_strdup(entry != NULL ? entry->value_nick : "");
		g_type_class_unref(klass);
	}

	g_value_unset(&value);

	return text != NULL ? text : g_strdup("");
}

gchar *
ai_gui_format_relative_time(gint64 unix_time)
{
	gint64 now;
	gint64 delta;

	if (unix_time <= 0)
		return g_strdup("never");

	now = g_get_real_time() / G_USEC_PER_SEC;
	delta = now - unix_time;

	if (delta < 60)
		return g_strdup(_("just now"));

	if (delta < 3600)
		return g_strdup_printf(_("%dm ago"), (gint)(delta / 60));

	if (delta < 86400)
		return g_strdup_printf(_("%dh ago"), (gint)(delta / 3600));

	if (delta < 86400 * 7)
		return g_strdup_printf(_("%dd ago"), (gint)(delta / 86400));

	{
		g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(unix_time);

		return when != NULL ? g_date_time_format(when, "%Y-%m-%d")
		                    : g_strdup(_("a while ago"));
	}
}

gchar *
ai_gui_summarise_prompt(const gchar *text)
{
	const gchar *start;
	const gchar *newline;
	g_autofree gchar *line = NULL;
	g_autofree gchar *stripped = NULL;

	if (text == NULL || *text == '\0')
		return g_strdup("New session");

	/* The first non-blank line is what a person would call it. */
	start = text;
	while (*start == '\n' || *start == '\r' || *start == ' ' || *start == '\t')
		start++;

	newline = strchr(start, '\n');
	line = newline != NULL ? g_strndup(start, (gsize)(newline - start))
	                       : g_strdup(start);
	stripped = g_strdup(g_strstrip(line));

	if (*stripped == '\0')
		return g_strdup("New session");

	/*
	 * Elided on characters rather than bytes: a title cut mid-sequence is
	 * invalid UTF-8, and GTK renders that as a run of replacement glyphs
	 * rather than the words somebody typed.
	 */
	if (g_utf8_strlen(stripped, -1) > 60)
	{
		const gchar *end = g_utf8_offset_to_pointer(stripped, 60);

		return g_strdup_printf("%.*s…", (gint)(end - stripped), stripped);
	}

	return g_steal_pointer(&stripped);
}

AiGuiOptions *
ai_gui_options_copy(const AiGuiOptions *self)
{
	AiGuiOptions *copy;

	g_return_val_if_fail(self != NULL, NULL);

	copy = g_new0(AiGuiOptions, 1);
	copy->provider = g_strdup(self->provider);
	copy->model = g_strdup(self->model);
	copy->system = g_strdup(self->system);
	copy->effort = g_strdup(self->effort);
	copy->working_directory = g_strdup(self->working_directory);
	copy->sets = self->sets != NULL ? g_strdupv(self->sets) : NULL;
	copy->max_tokens = self->max_tokens;
	copy->stream = self->stream;
	copy->continue_session = self->continue_session;
	copy->skip_permissions = self->skip_permissions;
	copy->local_tools = self->local_tools;
	copy->approve_all = self->approve_all;
	copy->expand = self->expand;
	copy->agents = self->agents;
	copy->dashboard = self->dashboard;
	copy->permission_mode = g_strdup(self->permission_mode);

	return copy;
}

AiGuiOptions *
ai_gui_options_new_conversation(const AiGuiOptions *self)
{
	g_autoptr(AiGuiOptions) copy = ai_gui_options_copy(self);
	g_autoptr(GPtrArray) sets = g_ptr_array_new_with_free_func(g_free);
	guint i;
	copy->continue_session = FALSE;
	for (i = 0; copy->sets != NULL && copy->sets[i] != NULL; i++) {
		g_autofree gchar *name = g_strndup(copy->sets[i], strcspn(copy->sets[i], "="));
		g_strdelimit(name, "_", '-');
		if (g_str_equal(name, "session-id") || g_str_equal(name, "continue-session") ||
		    g_str_equal(name, "fork-session")) continue;
		g_ptr_array_add(sets, g_strdup(copy->sets[i]));
	}
	g_ptr_array_add(sets, NULL);
	g_strfreev(copy->sets);
	copy->sets = (gchar **)g_ptr_array_free(g_steal_pointer(&sets), FALSE);
	return g_steal_pointer(&copy);
}

void
ai_gui_options_free(AiGuiOptions *self)
{
	if (self == NULL)
		return;

	g_free(self->provider);
	g_free(self->model);
	g_free(self->system);
	g_free(self->effort);
	g_free(self->working_directory);
	g_strfreev(self->sets);
	g_free(self->permission_mode);
	g_free(self);
}

static gboolean
blank(const gchar *text)
{
	const gchar *cursor;

	for (cursor = text; cursor != NULL && *cursor != '\0'; cursor++)
		if (!g_ascii_isspace(*cursor))
			return FALSE;

	return TRUE;
}

gchar *
ai_gui_loops_edit_line(
	const gchar *id,
	gboolean     goal,
	const gchar *interval,
	const gchar *prompt,
	const gchar *turns,
	const gchar *time,
	const gchar *condition
){
	g_autoptr(GString) line = NULL;

	g_return_val_if_fail(id != NULL, NULL);

	line = g_string_new(NULL);
	g_string_printf(line, "edit %s", id);

	if (goal)
	{
		if (!blank(turns))
		{
			g_autofree gchar *count = g_strstrip(g_strdup(turns));
			g_string_append_printf(line, " --turns %s", count);
		}

		if (!blank(time))
		{
			g_autofree gchar *span = g_strstrip(g_strdup(time));
			g_string_append_printf(line, " --time %s", span);
		}

		/* Last: it takes the rest of the line. */
		if (!blank(condition))
		{
			g_autofree gchar *text = g_strstrip(g_strdup(condition));
			g_string_append_printf(line, " --condition %s", text);
		}
	}
	else
	{
		if (!blank(interval))
		{
			g_autofree gchar *every = g_strstrip(g_strdup(interval));

			if (g_ascii_strcasecmp(every, "self-paced") == 0)
				g_string_append(line, " --self-paced");
			else
				g_string_append_printf(line, " --every %s", every);
		}

		if (prompt != NULL)
		{
			g_autofree gchar *text = g_strstrip(g_strdup(prompt));

			g_string_append(line, " --prompt");

			if (*text != '\0')
				g_string_append_printf(line, " %s", text);
		}
	}

	if (line->len == strlen("edit ") + strlen(id))
		return NULL;

	return g_string_free(g_steal_pointer(&line), FALSE);
}

gchar *
ai_gui_loops_interval_text(gint64 interval_us)
{
	gint64 minutes = interval_us / (60 * G_USEC_PER_SEC);

	if (interval_us <= 0)
		return g_strdup("self-paced");

	if (minutes % (24 * 60) == 0)
		return g_strdup_printf("%" G_GINT64_FORMAT "d", minutes / (24 * 60));

	if (minutes % 60 == 0)
		return g_strdup_printf("%" G_GINT64_FORMAT "h", minutes / 60);

	return g_strdup_printf("%" G_GINT64_FORMAT "m", MAX(minutes, 1));
}

gint64
ai_gui_snooze_until(const gchar *word, gint64 now_us)
{
	g_autoptr(GDateTime) now = g_date_time_new_from_unix_local(now_us / G_USEC_PER_SEC);
	g_autoptr(GDateTime) then = NULL;
	g_autoptr(GDateTime) at = NULL;
	gchar *end = NULL;
	gint days = -1;
	gint hour = 9;
	gint64 n;

	if (word == NULL || now == NULL)
		return 0;
	if (g_str_equal(word, "tonight") || g_str_equal(word, "evening"))
	{
		/* this evening when it is still to come */
		days = g_date_time_get_hour(now) < 18 ? 0 : 1;
		hour = 18;
	}
	else if (g_str_equal(word, "tomorrow"))
		days = 1;
	else if (g_str_equal(word, "monday") || g_str_equal(word, "week"))
		days = 8 - g_date_time_get_day_of_week(now);
	if (days >= 0)
	{
		then = g_date_time_add_days(now, days);
		at = g_date_time_new_local(g_date_time_get_year(then), g_date_time_get_month(then),
			g_date_time_get_day_of_month(then), hour, 0, 0);
		return at != NULL ? g_date_time_to_unix(at) * G_USEC_PER_SEC : 0;
	}
	n = g_ascii_strtoll(word, &end, 10);
	if (n <= 0 || n > 10000 || end == word)
		return 0;
	if (g_str_equal(end, "m"))
		n *= 60;
	else if (g_str_equal(end, "h") || *end == '\0')
		n *= 3600;
	else if (g_str_equal(end, "d"))
		n *= 86400;
	else if (g_str_equal(end, "w"))
		n *= 7 * 86400;
	else
		return 0;
	return now_us + n * G_USEC_PER_SEC;
}

/* The locale's own format has the seconds and the year, which a row has no
 * room for: what is taken from it is the order and the clock. */
gchar *
ai_gui_format_clock(GDateTime *then)
{
	const gchar *format = nl_langinfo(T_FMT);

	return g_date_time_format(then, strstr(format, "%r") != NULL || strstr(format, "%I") != NULL ||
		strstr(format, "%l") != NULL ? "%-I:%M %p" : "%H:%M");
}

gchar *
ai_gui_format_day(GDateTime *then)
{
	const gchar *format = nl_langinfo(D_FMT);
	const gchar *month = strpbrk(format, "mbBD");
	const gchar *day = strpbrk(format, "de");

	/* %D is month/day/year */
	return g_date_time_format(then, month == NULL || (day != NULL && day < month) ? "%-d %b" : "%b %-d");
}

gchar *
ai_gui_command_line(
	const gchar * const *argv,
	const gchar * const *env
){
	g_autoptr(GString) line = g_string_new(NULL);
	guint i;

	for (i = 0; env != NULL && env[i] != NULL; i++)
	{
		const gchar *value = strchr(env[i], '=');
		g_autofree gchar *quoted = g_shell_quote(value != NULL ? value + 1 : "");

		g_string_append_printf(line, "%.*s=%s ", (gint)(value != NULL ? (gsize)(value - env[i]) : strlen(env[i])), env[i], quoted);
	}
	for (i = 0; argv[i] != NULL; i++)
	{
		gboolean plain = argv[i][0] != '\0' && strspn(argv[i],
			"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./@:=+,%") == strlen(argv[i]);
		g_autofree gchar *quoted = plain ? g_strdup(argv[i]) : g_shell_quote(argv[i]);

		g_string_append_printf(line, "%s%s", i > 0 ? " " : "", quoted);
	}
	return g_string_free(g_steal_pointer(&line), FALSE);
}
