/*
 * ai-thread-query-private.h - What somebody typed into the search box
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.  Private: NOT installed.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <glib.h>

G_BEGIN_DECLS

/* One word, or one quoted phrase: folded tokens that must be consecutive. */
typedef struct
{
	GPtrArray *tokens;     /* gchar* */
	gboolean   prefix;     /* the last token may go on */
} AiQueryTerm;

typedef enum
{
	AI_QUERY_IS_WAITING  = 1 << 0,
	AI_QUERY_IS_UNREAD   = 1 << 1,
	AI_QUERY_IS_PINNED   = 1 << 2,
	AI_QUERY_IS_ACTIVE   = 1 << 3,
	AI_QUERY_IS_SNOOZED  = 1 << 4,
	AI_QUERY_IS_SETTLED  = 1 << 5,
	AI_QUERY_IS_ARCHIVED = 1 << 6
} AiQueryIs;

typedef struct
{
	GPtrArray *terms;      /* AiQueryTerm* */
	GPtrArray *projects;   /* folded gchar*, any of which */
	GPtrArray *providers;  /* folded gchar*, any of which */
	gint64     after_us;   /* 0 for none */
	gint64     before_us;  /* 0 for none */
	guint      is;         /* AiQueryIs */
} AiThreadQuery;

/* What is searched and filtered on, apart from the words. */
typedef struct
{
	const gchar *project;
	const gchar *directory;
	const gchar *provider;
	gint64       updated;
	gint64       until;
	gint         lifecycle;
	gint         wake_to;
	gboolean     waiting;
	gboolean     unread;
} AiQueryFacts;

typedef struct
{
	gsize start;
	gsize length;
} AiQuerySpan;

AiThreadQuery *
ai_thread_query_parse(const gchar *text, GDateTime *now);

void
ai_thread_query_free(AiThreadQuery *query);

gboolean
ai_thread_query_accepts(AiThreadQuery *query, const AiQueryFacts *facts,
                        gint64 now_us);

/* The words of @text, folded, each between single spaces, with one at each
 * end.  Returns how many in @out_n. */
gchar *
ai_query_fold_text(const gchar *text, gsize limit, guint *out_n);

/* How often @term is in such a text. */
guint
ai_query_count(const AiQueryTerm *term, const gchar *folded);

gchar *
ai_thread_query_to_match(AiThreadQuery *query);

/* Spans of any term in @text.  @limit bounds how many. */
GArray *
ai_thread_query_spans(AiThreadQuery *query, const gchar *text, guint limit);

/* A piece of @body around the first match, and the spans in it. */
gchar *
ai_thread_query_snippet(AiThreadQuery *query, const gchar *body,
                        GArray **out_spans);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(AiThreadQuery, ai_thread_query_free)

G_END_DECLS
