/*
 * ai-cron-private.h - Cron fields and time spans, shared
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private. /loop (ai-loop.c) and schedules (automation/ai-schedule.c) read
 * the same five fields and the same "10m" spans, so the parser exists once.
 * What each does with them differs on purpose: a loop walks the machine's
 * local clock, a schedule has a time zone of its own.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-cron-private.h is private to ai-glib."
#endif

#include <errno.h>
#include <string.h>
#include <time.h>

#include <glib.h>

#include "core/ai-error.h"

G_BEGIN_DECLS

typedef struct
{
	gboolean any;
	gboolean on[64];
} AiCronField;

typedef struct
{
	AiCronField minute;
	AiCronField hour;
	AiCronField dom;
	AiCronField month;
	AiCronField dow;
} AiCron;

static inline gboolean
ai_cron_parse_number(const gchar *text, const gchar **end, gint64 *out)
{
	gchar *stopped = NULL;
	gint64 value;

	errno = 0;
	value = g_ascii_strtoll(text, &stopped, 10);

	if (stopped == text || errno == ERANGE || value < 0)
	{
		return FALSE;
	}

	*end = stopped;
	*out = value;
	return TRUE;
}

static inline void
ai_cron_field_set(AiCronField *field, gint value)
{
	if (value >= 0 && value < (gint)G_N_ELEMENTS(field->on))
	{
		field->on[value] = TRUE;
	}
}

static inline gboolean
ai_cron_field_fill(AiCronField *field, gint lo, gint hi, gint start, gint end, gint step, GError **error)
{
	gint value;

	if (step < 1 || start < lo || end > hi || start > end)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "Interval does not fit a cron field.");
		return FALSE;
	}

	for (value = start; value <= end; value += step)
	{
		ai_cron_field_set(field, value);
	}

	return TRUE;
}

static inline gboolean
ai_cron_parse_part(AiCronField *field, gint lo, gint hi, const gchar *text, GError **error)
{
	const gchar *end = NULL;
	gint64       start;
	gint64       stop;
	gint64       step = 1;

	if (g_strcmp0(text, "*") == 0)
	{
		field->any = TRUE;
		return TRUE;
	}

	if (g_str_has_prefix(text, "*/"))
	{
		if (!ai_cron_parse_number(text + 2, &end, &step) || *end != '\0')
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			                    "Invalid cron step.");
			return FALSE;
		}

		return ai_cron_field_fill(field, lo, hi, lo, hi, (gint)step, error);
	}

	if (!ai_cron_parse_number(text, &end, &start))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "Invalid cron field.");
		return FALSE;
	}

	stop = start;

	if (*end == '-')
	{
		if (!ai_cron_parse_number(end + 1, &end, &stop))
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			                    "Invalid cron range.");
			return FALSE;
		}
	}

	if (*end == '/')
	{
		if (!ai_cron_parse_number(end + 1, &end, &step))
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			                    "Invalid cron step.");
			return FALSE;
		}
	}

	if (*end != '\0')
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "Invalid cron field.");
		return FALSE;
	}

	/* 7 is Sunday, the same day as 0. */
	if (lo == 0 && hi == 7)
	{
		if (start == 7)
		{
			start = 0;
		}

		if (stop == 7)
		{
			stop = 0;
		}

		if (start == 0 && stop == 0)
		{
			ai_cron_field_set(field, 0);
			return TRUE;
		}
	}

	return ai_cron_field_fill(field, lo, hi, (gint)start, (gint)stop, (gint)step, error);
}

static inline gboolean
ai_cron_parse_field(AiCronField *field, gint lo, gint hi, const gchar *text, GError **error)
{
	g_auto(GStrv) parts = NULL;
	guint         i;

	memset(field, 0, sizeof *field);
	parts = g_strsplit(text, ",", -1);

	for (i = 0; parts[i] != NULL; i++)
	{
		if (parts[i][0] == '\0' ||
		    !ai_cron_parse_part(field, lo, hi, parts[i], error))
		{
			if (error != NULL && *error == NULL)
			{
				g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
				                    "Invalid cron field.");
			}

			return FALSE;
		}
	}

	return TRUE;
}

static inline gboolean
ai_cron_parse(AiCron *cron, const gchar *text, GError **error)
{
	g_autofree gchar *copy = NULL;
	g_auto(GStrv)     fields = NULL;
	g_autoptr(GPtrArray) kept = NULL;
	guint             n;

	memset(cron, 0, sizeof *cron);
	copy = g_strstrip(g_strdup(text != NULL ? text : ""));
	fields = g_strsplit_set(copy, " \t", -1);
	/* g_strsplit_set keeps empty tokens around repeated spaces. Drop them. */
	kept = g_ptr_array_new_with_free_func(g_free);

	for (n = 0; fields[n] != NULL; n++)
	{
		if (fields[n][0] != '\0')
		{
			g_ptr_array_add(kept, g_strdup(fields[n]));
		}
	}

	g_ptr_array_add(kept, NULL);
	g_strfreev(fields);
	fields = (GStrv)g_ptr_array_free(g_steal_pointer(&kept), FALSE);

	n = g_strv_length(fields);

	if (n != 5 ||
	    !ai_cron_parse_field(&cron->minute, 0, 59, fields[0], error) ||
	    !ai_cron_parse_field(&cron->hour, 0, 23, fields[1], error) ||
	    !ai_cron_parse_field(&cron->dom, 1, 31, fields[2], error) ||
	    !ai_cron_parse_field(&cron->month, 1, 12, fields[3], error) ||
	    !ai_cron_parse_field(&cron->dow, 0, 7, fields[4], error))
	{
		if (error != NULL && *error == NULL)
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			                    "A cron expression needs five fields.");
		}

		return FALSE;
	}

	return TRUE;
}

static inline gboolean
ai_cron_field_hit(const AiCronField *field, gint value)
{
	if (field->any)
	{
		return TRUE;
	}

	if (value < 0 || value >= (gint)G_N_ELEMENTS(field->on))
	{
		return FALSE;
	}

	return field->on[value];
}

static inline gboolean
ai_cron_matches(const AiCron *cron, const struct tm *when)
{
	gboolean dom_ok;
	gboolean dow_ok;
	gboolean day_ok;

	if (!ai_cron_field_hit(&cron->minute, when->tm_min) ||
	    !ai_cron_field_hit(&cron->hour, when->tm_hour) ||
	    !ai_cron_field_hit(&cron->month, when->tm_mon + 1))
	{
		return FALSE;
	}

	dom_ok = ai_cron_field_hit(&cron->dom, when->tm_mday);
	dow_ok = ai_cron_field_hit(&cron->dow, when->tm_wday);

	/* Both day fields constrained: either one is enough (vixie cron). */
	if (!cron->dom.any && !cron->dow.any)
	{
		day_ok = dom_ok || dow_ok;
	}
	else
	{
		day_ok = dom_ok && dow_ok;
	}

	return day_ok;
}

static inline gboolean
ai_cron_unit_seconds(const gchar *token, gint64 *factor)
{
	if (g_ascii_strcasecmp(token, "s") == 0 ||
	    g_ascii_strcasecmp(token, "sec") == 0 ||
	    g_ascii_strcasecmp(token, "secs") == 0 ||
	    g_ascii_strcasecmp(token, "second") == 0 ||
	    g_ascii_strcasecmp(token, "seconds") == 0)
	{
		*factor = 1;
		return TRUE;
	}

	if (g_ascii_strcasecmp(token, "m") == 0 ||
	    g_ascii_strcasecmp(token, "min") == 0 ||
	    g_ascii_strcasecmp(token, "mins") == 0 ||
	    g_ascii_strcasecmp(token, "minute") == 0 ||
	    g_ascii_strcasecmp(token, "minutes") == 0)
	{
		*factor = 60;
		return TRUE;
	}

	if (g_ascii_strcasecmp(token, "h") == 0 ||
	    g_ascii_strcasecmp(token, "hr") == 0 ||
	    g_ascii_strcasecmp(token, "hrs") == 0 ||
	    g_ascii_strcasecmp(token, "hour") == 0 ||
	    g_ascii_strcasecmp(token, "hours") == 0)
	{
		*factor = 3600;
		return TRUE;
	}

	if (g_ascii_strcasecmp(token, "d") == 0 ||
	    g_ascii_strcasecmp(token, "day") == 0 ||
	    g_ascii_strcasecmp(token, "days") == 0)
	{
		*factor = 86400;
		return TRUE;
	}

	return FALSE;
}

static inline gboolean
ai_cron_parse_duration(const gchar *text, gint64 *seconds)
{
	const gchar *end = NULL;
	gint64       value;
	gint64       factor = 0;

	if (text == NULL || !ai_cron_parse_number(text, &end, &value) || value <= 0 || value > 1000000)
	{
		return FALSE;
	}

	if (*end == '\0' || !ai_cron_unit_seconds(end, &factor))
	{
		return FALSE;
	}

	*seconds = value * factor;
	return TRUE;
}

G_END_DECLS
