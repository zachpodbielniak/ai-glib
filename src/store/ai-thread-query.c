/*
 * ai-thread-query.c - What somebody typed into the search box
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The words are cut and folded here the way SQLite's `unicode61
 * remove_diacritics 2` does it, because both searches have to agree on what
 * a word is: letters and digits, lower case, without their marks.
 */

#include "config.h"

#include <string.h>

#include "store/ai-thread-query-private.h"
#include "store/ai-store-private.h"
#include "store/ai-thread.h"
#include "core/ai-cli-client.h"

#define SNIPPET_BEFORE (48)
#define SNIPPET_CHARS  (180)
#define SNIPPET_SPANS  (16)

/* ================================================================
 * Words
 * ================================================================ */

static gboolean
is_word(gunichar c)
{
	return c < 128 ? g_ascii_isalnum((gchar)c)
		: g_unichar_isalnum(c) || g_unichar_ismark(c)
			|| g_unichar_type(c) == G_UNICODE_PRIVATE_USE;
}

/* Lower case, without marks, onto @out. */
static void
fold_into(GString *out, const gchar *word, gsize length)
{
	g_autofree gchar *plain = NULL;
	const gchar *p;
	gsize i;

	for (i = 0; i < length && (guchar)word[i] < 128; i++)
		;

	if (i == length)
	{
		for (i = 0; i < length; i++)
			g_string_append_c(out, g_ascii_tolower(word[i]));
		return;
	}

	plain = g_utf8_normalize(word, (gssize)length, G_NORMALIZE_NFD);

	for (p = plain; p != NULL && *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (!g_unichar_ismark(c))
			g_string_append_unichar(out, g_unichar_tolower(c));
	}
}

/* The next word at or after *@p; FALSE at the end. */
static gboolean
next_word(const gchar **p, const gchar *end, const gchar **out_start,
          gsize *out_length)
{
	const gchar *at = *p;

	while (at < end && !is_word(g_utf8_get_char(at)))
		at = g_utf8_next_char(at);

	if (at >= end)
		return FALSE;

	*out_start = at;

	while (at < end && is_word(g_utf8_get_char(at)))
		at = g_utf8_next_char(at);

	*out_length = (gsize)(at - *out_start);
	*p = at;
	return TRUE;
}

gchar *
ai_query_fold_text(const gchar *text, gsize limit, guint *out_n)
{
	GString *out = g_string_new(" ");
	const gchar *p = text != NULL ? text : "";
	const gchar *end = p + strlen(p);
	const gchar *word;
	gsize length;
	guint n = 0;

	while (out->len < limit && next_word(&p, end, &word, &length))
	{
		fold_into(out, word, length);
		g_string_append_c(out, ' ');
		n++;
	}

	if (out_n != NULL)
		*out_n = n;

	return g_string_free(out, FALSE);
}

/* ================================================================
 * Parsing
 * ================================================================ */

static void
term_free(gpointer data)
{
	AiQueryTerm *term = data;

	g_ptr_array_unref(term->tokens);
	g_free(term);
}

void
ai_thread_query_free(AiThreadQuery *query)
{
	g_ptr_array_unref(query->terms);
	g_ptr_array_unref(query->projects);
	g_ptr_array_unref(query->providers);
	g_free(query);
}

static gchar *
fold_plain(const gchar *text)
{
	GString *out = g_string_new(NULL);

	fold_into(out, text, strlen(text));
	return g_string_free(out, FALSE);
}

static void
add_term(AiThreadQuery *query, const gchar *text, gboolean prefix)
{
	AiQueryTerm *term = g_new0(AiQueryTerm, 1);
	const gchar *p = text;
	const gchar *end = text + strlen(text);
	const gchar *word;
	gsize length;

	term->tokens = g_ptr_array_new_with_free_func(g_free);

	while (next_word(&p, end, &word, &length))
	{
		GString *folded = g_string_new(NULL);

		fold_into(folded, word, length);

		if (folded->len > 0)
			g_ptr_array_add(term->tokens, g_string_free(folded, FALSE));
		else
			g_string_free(folded, TRUE);
	}

	/* "foo-" is the word foo with something typed after it: done. */
	term->prefix = prefix && (end == text || end[-1] == '*'
		|| is_word(g_utf8_get_char(g_utf8_prev_char(end))));

	if (term->tokens->len > 0)
		g_ptr_array_add(query->terms, term);
	else
		term_free(term);
}

/*
 * A date as people write one: 2026-09-08, 2026-09, 2026, today, yesterday,
 * 3h, 7d, 2w.  0 for anything else, which while typing is usually the
 * first half of one.
 */
static gint64
parse_when(const gchar *text, GDateTime *now)
{
	g_autoptr(GDateTime) when = NULL;
	gint year = 0;
	gint month = 1;
	gint day = 1;
	gchar *end = NULL;
	guint64 amount;

	if (g_ascii_strcasecmp(text, "today") == 0
	    || g_ascii_strcasecmp(text, "yesterday") == 0)
	{
		g_autoptr(GDateTime) midnight = g_date_time_new(
			g_date_time_get_timezone(now), g_date_time_get_year(now),
			g_date_time_get_month(now), g_date_time_get_day_of_month(now),
			0, 0, 0);

		when = g_date_time_add_days(midnight,
			g_ascii_tolower(text[0]) == 'y' ? -1 : 0);
		return ai_store_time_to_us(when);
	}

	amount = g_ascii_strtoull(text, &end, 10);

	if (end != text && end[0] != '\0' && end[1] == '\0' && amount < 100000)
	{
		switch (g_ascii_tolower(end[0]))
		{
			case 'h': when = g_date_time_add_hours(now, -(gint)amount); break;
			case 'd': when = g_date_time_add_days(now, -(gint)amount); break;
			case 'w': when = g_date_time_add_weeks(now, -(gint)amount); break;
			default: break;
		}

		return when != NULL ? ai_store_time_to_us(when) : 0;
	}

	if (strlen(text) == 4 || strlen(text) == 7 || strlen(text) == 10)
	{
		gchar **parts = g_strsplit(text, "-", 4);
		guint n = g_strv_length(parts);
		guint i;
		gboolean ok = n >= 1 && n <= 3;

		for (i = 0; ok && i < n; i++)
		{
			const gchar *p;

			ok = strlen(parts[i]) == (i == 0 ? 4 : 2);

			for (p = parts[i]; ok && *p != '\0'; p++)
				ok = g_ascii_isdigit(*p);
		}

		if (ok)
		{
			year = (gint)g_ascii_strtoll(parts[0], NULL, 10);
			month = n > 1 ? (gint)g_ascii_strtoll(parts[1], NULL, 10) : 1;
			day = n > 2 ? (gint)g_ascii_strtoll(parts[2], NULL, 10) : 1;

			if (g_date_valid_dmy((GDateDay)day, (GDateMonth)month,
			                     (GDateYear)year))
				when = g_date_time_new(g_date_time_get_timezone(now), year,
				                       month, day, 0, 0, 0);
		}

		g_strfreev(parts);
	}

	return when != NULL ? ai_store_time_to_us(when) : 0;
}

/* TRUE when @word was a filter.  One whose value is not (yet) valid is
 * still one: it filters nothing, rather than being searched for. */
static gboolean
add_filter(AiThreadQuery *query, const gchar *name, gsize name_length,
           const gchar *value, GDateTime *now)
{
	static const struct { const gchar *name; AiQueryIs is; } states[] = {
		{ "waiting", AI_QUERY_IS_WAITING }, { "unread", AI_QUERY_IS_UNREAD },
		{ "pinned", AI_QUERY_IS_PINNED }, { "active", AI_QUERY_IS_ACTIVE },
		{ "snoozed", AI_QUERY_IS_SNOOZED }, { "settled", AI_QUERY_IS_SETTLED },
		{ "archived", AI_QUERY_IS_ARCHIVED }
	};
	guint i;

	if (name_length == 7 && g_ascii_strncasecmp(name, "project", 7) == 0)
	{
		if (value[0] != '\0')
			g_ptr_array_add(query->projects, fold_plain(value));
	}
	else if (name_length == 8 && g_ascii_strncasecmp(name, "provider", 8) == 0)
	{
		if (value[0] != '\0')
			g_ptr_array_add(query->providers, fold_plain(value));
	}
	else if (name_length == 5 && g_ascii_strncasecmp(name, "after", 5) == 0)
	{
		query->after_us = parse_when(value, now);
	}
	else if (name_length == 6 && g_ascii_strncasecmp(name, "before", 6) == 0)
	{
		query->before_us = parse_when(value, now);
	}
	else if (name_length == 2 && g_ascii_strncasecmp(name, "is", 2) == 0)
	{
		for (i = 0; i < G_N_ELEMENTS(states); i++)
			if (g_ascii_strcasecmp(value, states[i].name) == 0)
				query->is |= states[i].is;
	}
	else
	{
		return FALSE;
	}

	return TRUE;
}

/*
 * ai_thread_query_parse: words, "phrases" and name:value filters.
 *
 * Every word has to be there.  The last one is taken as the beginning of a
 * word unless it was finished with a space or a quote, since a search runs
 * on every key; `word*` says the same of any other.
 */
AiThreadQuery *
ai_thread_query_parse(const gchar *text, GDateTime *now)
{
	AiThreadQuery *query = g_new0(AiThreadQuery, 1);
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	const gchar *p = valid;

	query->terms = g_ptr_array_new_with_free_func(term_free);
	query->projects = g_ptr_array_new_with_free_func(g_free);
	query->providers = g_ptr_array_new_with_free_func(g_free);

	while (*p != '\0')
	{
		g_autoptr(GString) word = g_string_new(NULL);
		const gchar *start;
		gssize colon = -1;
		gboolean quoted = FALSE;
		gboolean was_quoted = FALSE;

		while (g_unichar_isspace(g_utf8_get_char(p)))
			p = g_utf8_next_char(p);

		start = p;

		while (*p != '\0'
		       && (quoted || !g_unichar_isspace(g_utf8_get_char(p))))
		{
			if (*p == '"')
			{
				/* A quote opens at the start of a word or a value. */
				if (!quoted && p != start && (gssize)word->len != colon + 1)
					break;

				quoted = !quoted;
				was_quoted = TRUE;
				p++;

				if (!quoted)
					break;

				continue;
			}

			if (*p == ':' && colon < 0 && !quoted && word->len > 0)
				colon = (gssize)word->len;

			g_string_append_unichar(word, g_utf8_get_char(p));
			p = g_utf8_next_char(p);
		}

		if (word->len == 0)
			continue;

		if (colon > 0 && add_filter(query, word->str, (gsize)colon,
		                            word->str + colon + 1, now))
			continue;

		add_term(query, word->str, !was_quoted
			&& (*p == '\0' || g_str_has_suffix(word->str, "*")));
	}

	return query;
}

/* ================================================================
 * Filters
 * ================================================================ */

static gboolean
any_in(GPtrArray *wanted, const gchar *value)
{
	g_autofree gchar *folded = value != NULL ? fold_plain(value) : NULL;
	guint i;

	for (i = 0; folded != NULL && i < wanted->len; i++)
		if (strstr(folded, g_ptr_array_index(wanted, i)) != NULL)
			return TRUE;

	return FALSE;
}

gboolean
ai_thread_query_accepts(AiThreadQuery *query, const AiQueryFacts *facts,
                        gint64 now_us)
{
	gint lifecycle = facts->lifecycle;
	guint places = query->is & ~(guint)(AI_QUERY_IS_WAITING | AI_QUERY_IS_UNREAD);
	guint place;

	if (query->projects->len > 0 && !any_in(query->projects, facts->project)
	    && !any_in(query->projects, facts->directory))
		return FALSE;

	if (query->providers->len > 0 && !any_in(query->providers, facts->provider))
		return FALSE;

	if ((query->after_us > 0 && facts->updated < query->after_us)
	    || (query->before_us > 0 && facts->updated >= query->before_us))
		return FALSE;

	if ((query->is & AI_QUERY_IS_WAITING) != 0 && !facts->waiting)
		return FALSE;

	if ((query->is & AI_QUERY_IS_UNREAD) != 0 && !facts->unread)
		return FALSE;

	if (lifecycle == AI_THREAD_SNOOZED && facts->until > 0
	    && facts->until <= now_us)
		lifecycle = facts->wake_to;

	place = lifecycle == AI_THREAD_PINNED ? AI_QUERY_IS_PINNED
		: lifecycle == AI_THREAD_SNOOZED ? AI_QUERY_IS_SNOOZED
		: lifecycle == AI_THREAD_SETTLED ? AI_QUERY_IS_SETTLED
		: lifecycle == AI_THREAD_ARCHIVED ? AI_QUERY_IS_ARCHIVED
		: AI_QUERY_IS_ACTIVE;

	/* Put away means not found, unless that is what was asked for. */
	return places != 0 ? (places & place) != 0
		: place != AI_QUERY_IS_ARCHIVED;
}

/* ================================================================
 * Matching
 * ================================================================ */

guint
ai_query_count(const AiQueryTerm *term, const gchar *folded)
{
	g_autoptr(GString) needle = g_string_new(NULL);
	const gchar *at = folded;
	guint count = 0;
	guint i;

	for (i = 0; i < term->tokens->len; i++)
	{
		g_string_append_c(needle, ' ');
		g_string_append(needle, g_ptr_array_index(term->tokens, i));
	}

	if (!term->prefix)
		g_string_append_c(needle, ' ');

	while ((at = strstr(at, needle->str)) != NULL)
	{
		count++;
		at++;
	}

	return count;
}

/* The same query in FTS5's language.  A token is letters and digits only,
 * so there is nothing in one to quote. */
gchar *
ai_thread_query_to_match(AiThreadQuery *query)
{
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < query->terms->len; i++)
	{
		AiQueryTerm *term = g_ptr_array_index(query->terms, i);
		guint j;

		g_string_append(out, i > 0 ? " AND \"" : "\"");

		for (j = 0; j < term->tokens->len; j++)
		{
			if (j > 0)
				g_string_append_c(out, ' ');
			g_string_append(out, g_ptr_array_index(term->tokens, j));
		}

		g_string_append(out, term->prefix ? "\"*" : "\"");
	}

	return g_string_free(out, FALSE);
}

static gboolean
token_matches(const AiQueryTerm *term, guint position, const gchar *folded)
{
	const gchar *wanted = g_ptr_array_index(term->tokens, position);

	return term->prefix && position + 1 == term->tokens->len
		? g_str_has_prefix(folded, wanted) : g_str_equal(folded, wanted);
}

/* The length of the match of @term at the word at @start, or 0. */
static gsize
match_at(const AiQueryTerm *term, const gchar *start, const gchar *end,
         GString *scratch)
{
	const gchar *p = start;
	const gchar *word = start;
	gsize length = 0;
	guint i;

	for (i = 0; i < term->tokens->len; i++)
	{
		if (!next_word(&p, end, &word, &length))
			return 0;

		g_string_truncate(scratch, 0);
		fold_into(scratch, word, length);

		if (!token_matches(term, i, scratch->str))
			return 0;
	}

	return (gsize)(word + length - start);
}

static GArray *
spans_in(AiThreadQuery *query, const gchar *text, const gchar *end, guint limit)
{
	GArray *spans = g_array_new(FALSE, FALSE, sizeof(AiQuerySpan));
	g_autoptr(GString) scratch = g_string_new(NULL);
	const gchar *p = text;
	const gchar *word;
	gsize length;

	while (query->terms->len > 0 && spans->len < limit
	       && next_word(&p, end, &word, &length))
	{
		gsize best = 0;
		guint i;

		for (i = 0; i < query->terms->len; i++)
			best = MAX(best, match_at(g_ptr_array_index(query->terms, i), word,
			                          end, scratch));

		if (best > 0)
		{
			AiQuerySpan span;

			span.start = (gsize)(word - text);
			span.length = best;
			g_array_append_val(spans, span);
			p = word + best;
		}
	}

	return spans;
}

GArray *
ai_thread_query_spans(AiThreadQuery *query, const gchar *text, guint limit)
{
	return spans_in(query, text, text + strlen(text), limit);
}

gchar *
ai_thread_query_snippet(AiThreadQuery *query, const gchar *body,
                        GArray **out_spans)
{
	const gchar *end = body + strlen(body);
	g_autoptr(GArray) first = spans_in(query, body, end, 1);
	GString *out = g_string_new(NULL);
	const gchar *start = body;
	const gchar *p;
	guint chars = 0;
	guint i;

	if (first->len > 0)
	{
		start = body + g_array_index(first, AiQuerySpan, 0).start;

		for (i = 0; i < SNIPPET_BEFORE && start > body; i++)
			start = g_utf8_prev_char(start);

		/* To the start of a word, unless that is where it is. */
		if (start > body)
		{
			const gchar *match = body + g_array_index(first, AiQuerySpan, 0).start;

			while (start < match && !g_unichar_isspace(g_utf8_get_char(start)))
				start = g_utf8_next_char(start);

			g_string_append(out, "\xe2\x80\xa6");
		}
	}

	/* One line, whatever it was. */
	for (p = start; p < end && chars < SNIPPET_CHARS; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_isspace(c) || g_unichar_iscntrl(c))
		{
			if (out->len > 0 && out->str[out->len - 1] != ' ')
				g_string_append_c(out, ' ');
			continue;
		}

		g_string_append_unichar(out, c);
		chars++;
	}

	if (p < end)
		g_string_append(out, "\xe2\x80\xa6");

	g_strchomp(out->str);
	*out_spans = spans_in(query, out->str, out->str + strlen(out->str),
	                      SNIPPET_SPANS);
	return g_string_free(out, FALSE);
}
