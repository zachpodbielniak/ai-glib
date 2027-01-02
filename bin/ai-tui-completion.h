/*
 * ai-tui-completion.h - The menu of /commands and @files
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The range and the candidates come from AiCompletionContext; this keeps
 * the highlight and edits the draft.
 */

#pragma once

#include "ai-tui-app.h"

/* How many candidates the menu shows at once. */
#define MENU_MAX_ROWS (10)

static void
completion_close(Session *s)
{
	g_clear_object(&s->candidates);
	s->candidate = 0;
	s->candidate_first = 0;
}

/*
 * Recompute the menu for whatever is under the cursor.  Purely passive:
 * it never inserts anything, which is what lets the menu appear the
 * moment "/" is typed without also editing the line.
 */
static void
completion_refresh(Session *s)
{
	if (s->completion == NULL || s->completion_dismissed)
		return;
	completion_close(s);
	if (s->draft.text->len == 0)
		return;
	s->candidates = ai_completion_context_query(s->completion, s->draft.text->str, s->draft.cursor);
	/* Nothing to offer is the same as no menu. */
	if (ai_completion_result_get_n_items(s->candidates) == 0)
		completion_close(s);
}

/* Move the highlight, wrapping.  FALSE when there is no menu: then the
 * key is the draft's. */
static gboolean
completion_select(Session *s, gint delta)
{
	guint n;

	if (s->candidates == NULL)
		return FALSE;
	n = ai_completion_result_get_n_items(s->candidates);
	s->candidate = (guint)((((gint64)s->candidate + delta) % n + n) % n);
	return TRUE;
}

/* A disk change updates an open slash menu without another keystroke. */
static void
on_resources_changed(AiResourceRegistry *registry, gpointer user_data)
{
	Session *s = user_data;

	if (s->draft.text->str[0] == '/')
	{
		completion_refresh(s);
		app_schedule_redraw(s->app);
	}
}

/*
 * Tab: take what is on offer.
 *
 * One candidate is inserted outright. Several get their common prefix
 * inserted the first time, if that adds anything, and step the highlight
 * afterwards --- so the first Tab makes progress and the second is a
 * choice rather than a repetition.
 */
static void
completion_advance(Session *s)
{
	guint n;

	if (s->completion == NULL)
	{
		return;
	}

	/* Escape then Tab means "actually, show me". */
	s->completion_dismissed = FALSE;

	if (s->candidates == NULL)
	{
		completion_refresh(s);
	}

	if (s->candidates == NULL)
	{
		return;
	}

	n = ai_completion_result_get_n_items(s->candidates);

	if (n == 1)
	{
		completion_accept(s);
		return;
	}

	{
		g_autofree gchar *prefix =
			ai_completion_result_get_common_prefix(s->candidates);
		guint             begin =
			ai_completion_result_get_start(s->candidates);
		guint             finish =
			ai_completion_result_get_end(s->candidates);

		if (prefix != NULL && strlen(prefix) > (gsize)(finish - begin))
		{
			g_string_erase(s->draft.text, (gssize)begin,
						   (gssize)(finish - begin));
			g_string_insert(s->draft.text, (gssize)begin, prefix);
			s->draft.cursor = begin + (guint)strlen(prefix);

			completion_refresh(s);
			return;
		}
	}

	s->candidate = (s->candidate + 1) % n;
}

/**
 * completion_is_exact_command:
 * @s: the session
 *
 * Whether accepting the selected command would leave the complete input
 * unchanged. Only a command at the end of the draft qualifies: Enter must
 * still accept partial names, a different selected command, and paths.
 *
 * Returns: %TRUE if Enter should submit instead of accepting completion
 */
static gboolean
completion_is_exact_command(Session *s)
{
	const gchar *text = NULL;
	guint start;
	guint end;

	if (s->candidates == NULL ||
		ai_completion_result_get_kind(s->candidates) != AI_COMPLETION_COMMAND ||
		!ai_completion_result_get_item_fields(s->candidates, s->candidate,
			&text, NULL, NULL, NULL, NULL))
		return FALSE;

	start = ai_completion_result_get_start(s->candidates);
	end = ai_completion_result_get_end(s->candidates);
	return start == 1 && end == s->draft.text->len && s->draft.cursor == end &&
		s->draft.text->str[0] == '/' && g_str_equal(s->draft.text->str + start, text);
}

/* Replace the queried range with the highlighted candidate. */
static void
completion_accept(Session *s)
{
	const gchar *text = NULL;
	guint        start;
	guint        end;
	gboolean     is_directory = FALSE;
	AiCompletionKind kind;

	if (s->candidates == NULL)
	{
		return;
	}

	if (!ai_completion_result_get_item_fields(s->candidates,
											  s->candidate, &text,
											  NULL, NULL, NULL, &is_directory))
	{
		completion_close(s);
		return;
	}

	kind = ai_completion_result_get_kind(s->candidates);
	start = ai_completion_result_get_start(s->candidates);
	end = ai_completion_result_get_end(s->candidates);

	/* The range came from the library; the frontend does not re-derive
	 * where the token began. */
	g_string_erase(s->draft.text, (gssize)start, (gssize)(end - start));
	g_string_insert(s->draft.text, (gssize)start, text);
	s->draft.cursor = start + (guint)strlen(text);

	/*
	 * A directory is a step into the tree, not a finished mention. The
	 * library already put a trailing slash on it; leaving the menu open
	 * is what lets the next Enter walk further without deleting that
	 * slash and typing it again.
	 *
	 * A command or skill is finished. A trailing space keeps the next
	 * character from becoming part of the name.
	 */
	if (is_directory)
	{
		s->completion_dismissed = FALSE;
		completion_refresh(s);
		return;
	}

	if (kind == AI_COMPLETION_COMMAND)
	{
		g_string_insert_c(s->draft.text, (gssize)s->draft.cursor, ' ');
		s->draft.cursor++;
	}

	completion_close(s);
}
