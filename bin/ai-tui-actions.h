/*
 * ai-tui-actions.h - What each named action does here
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One table of name and function.  A key, M-x, a slash command, ":" and a
 * click all end in the same function; the names, their keys and their
 * words are the library's (src/keys/ai-action-table.c).  With an argument
 * an action does it at once, without one it asks.
 */

#pragma once

#include "ai-tui-app.h"

#define ACTION(name) static void name(AiActions *actions, const gchar *argument, gpointer user_data)

static gint
count_of(const gchar *argument)
{
	return argument != NULL ? (gint)CLAMP(g_ascii_strtoll(argument, NULL, 10), 1, 9999) : 1;
}

/* ================================================================
 * The selected block
 * ================================================================ */

static AiTranscript *
shown_transcript(App *app)
{
	return ai_conversation_get_transcript(app->s->conversation);
}

/* The selected one, or the last that says something. */
static AiViewBlock *
target_block(App *app, gint *index)
{
	AiTranscript *transcript = shown_transcript(app);
	gint i = app->s->selected;

	if (i < 0)
		for (i = (gint)ai_transcript_get_n_blocks(transcript) - 1; i >= 0; i--)
			if (ai_view_block_get_kind(ai_transcript_get_block(transcript, (guint)i)) != AI_VIEW_BLOCK_STATUS)
				break;
	if (i < 0 || i >= (gint)ai_transcript_get_n_blocks(transcript))
		return NULL;
	if (index != NULL)
		*index = i;
	return ai_transcript_get_block(transcript, (guint)i);
}

static void
show_block(App *app, guint index)
{
	Session *s = app->s;
	guint first, last;
	gint height = app->transcript.h;

	if (height <= 0 || !ai_tui_rows_find_block(s->rows, index, &first, &last))
		return;
	if ((gint)first < s->scroll)
		s->scroll = (gint)first;
	else if ((gint)last >= s->scroll + height)
		s->scroll = MIN((gint)first, (gint)last - height + 1);
	else
		return;
	s->follow = FALSE;
}

static void
select_block(App *app, gint index)
{
	Session *s = app->s;
	gint n = (gint)ai_transcript_get_n_blocks(shown_transcript(app));

	if (n == 0)
		return;
	s->selected = CLAMP(index, 0, n - 1);
	show_block(app, (guint)s->selected);
	app_schedule_redraw(app);
}

/* The next block that folds, round the end; -1 when none does. */
static gint
next_folding(App *app)
{
	AiTranscript *transcript = shown_transcript(app);
	gint n = (gint)ai_transcript_get_n_blocks(transcript), i;

	for (i = 1; i <= n; i++)
	{
		gint at = (app->s->selected + i) % n;
		AiViewBlockKind kind = ai_view_block_get_kind(ai_transcript_get_block(transcript, (guint)at));

		if (kind == AI_VIEW_BLOCK_TOOL || kind == AI_VIEW_BLOCK_THINKING)
			return at;
	}
	return -1;
}

ACTION(act_select_next)
{
	App *app = user_data;

	/* Ctrl+N without a profile has always gone from one tool block to the
	 * next; the arrows take it from there block by block. */
	if (argument == NULL && !app->by_arrow && ai_keymap_get_profile(app->keymap) == AI_KEYMAP_PROFILE_NONE && next_folding(app) >= 0)
	{
		select_block(app, next_folding(app));
		return;
	}
	select_block(app, app->s->selected < 0 ? 0 : app->s->selected + count_of(argument));
}

ACTION(act_select_previous)
{
	App *app = user_data;
	gint n = (gint)ai_transcript_get_n_blocks(shown_transcript(app));

	select_block(app, app->s->selected < 0 ? n - 1 : app->s->selected - count_of(argument));
}

ACTION(act_select_first) { select_block(user_data, 0); }
ACTION(act_select_last)
{
	select_block(user_data, G_MAXINT / 2);
	((App *)user_data)->s->follow = TRUE;
}

ACTION(act_select_none)
{
	App *app = user_data;

	app->s->selected = -1;
	app->sel_anchor_row = -1;
	g_clear_pointer(&app->search, g_free);
	app_schedule_redraw(app);
}

static void
go_to_turn(App *app, gint turn)
{
	Session *s = app->s;
	guint n = ai_turn_index_get_n_turns(s->turns), first, last;
	AiTurn *to;

	if (n == 0)
	{
		app_message(app, "No turns yet");
		return;
	}
	turn = CLAMP(turn, 0, (gint)n - 1);
	to = ai_turn_index_get_turn(s->turns, (guint)turn);
	s->selected = (gint)ai_turn_get_position(to);
	s->follow = FALSE;
	if (ai_tui_rows_find_block(s->rows, (guint)s->selected, &first, &last))
		s->scroll = (gint)first;
	{
		g_autofree gchar *summary = ai_turn_dup_summary(to);

		app_message(app, "Turn %d of %u%s%s", turn + 1, n, *summary != '\0' ? ": " : "", summary);
	}
	app_schedule_redraw(app);
}

/* The turn the top of the screen, or the selection, is in. */
static gint
current_turn(App *app)
{
	Session *s = app->s;
	const AiTuiScreenRow *row = ai_tui_rows_get(s->rows, (guint)MAX(0, s->scroll));

	if (s->selected >= 0)
		return ai_turn_index_find(s->turns, (guint)s->selected);
	return row != NULL ? ai_turn_index_find(s->turns, row->block_index) : -1;
}

ACTION(act_next_turn) { go_to_turn(user_data, current_turn(user_data) + count_of(argument)); }

ACTION(act_previous_turn)
{
	App *app = user_data;
	gint now = current_turn(app), count = count_of(argument);

	/* Back to the beginning of this one first. */
	if (now >= 0 && app->s->selected >= 0 &&
	    app->s->selected > (gint)ai_turn_get_position(ai_turn_index_get_turn(app->s->turns, (guint)now)))
		count--;
	if (app->s->selected < 0 && app->s->follow)
		count--;
	go_to_turn(app, now - count);
}

static void
on_turn_number(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		go_to_turn(user_data, (gint)g_ascii_strtoll(value, NULL, 10) - 1);
}

ACTION(act_goto_turn)
{
	App *app = user_data;
	guint n = ai_turn_index_get_n_turns(app->s->turns), i;
	GList *list = NULL;

	if (argument != NULL)
	{
		go_to_turn(app, (gint)g_ascii_strtoll(argument, NULL, 10) - 1);
		return;
	}
	for (i = 0; i < n; i++)
	{
		AiTurn *turn = ai_turn_index_get_turn(app->s->turns, i);
		g_autofree gchar *number = g_strdup_printf("%u", i + 1);
		g_autofree gchar *label = g_strdup_printf("%u  %s", i + 1, ai_turn_get_title(turn));
		g_autofree gchar *summary = ai_turn_dup_summary(turn);

		list = add_candidate(list, AI_CANDIDATE_MESSAGE, label, summary, number);
	}
	ai_minibuffer_read(app->minibuffer, "goto-turn", "Turn:", NULL, list, FALSE, on_turn_number, app, NULL);
	free_candidates(list);
}

ACTION(act_follow)
{
	App *app = user_data;

	app->s->follow = TRUE;
	app->s->selected = -1;
	g_clear_pointer(&app->search, g_free);
	app_message(app, "Following latest output");
	app_schedule_redraw(app);
}

static void
scroll_transcript(App *app, gint delta)
{
	Session *s = app->s;
	gint bottom = MAX(0, (gint)s->row_count - app->transcript.h);

	/* Each event is clamped: a burst at the top must not pile up an
	 * invisible offset. Reaching the bottom follows the output again. */
	s->scroll = CLAMP((s->follow ? bottom : s->scroll) + delta, 0, bottom);
	s->follow = s->scroll == bottom;
	app_schedule_redraw(app);
}

ACTION(act_half_down) { scroll_transcript(user_data, count_of(argument) * MAX(1, ((App *)user_data)->transcript.h / 2)); }
ACTION(act_half_up) { scroll_transcript(user_data, -count_of(argument) * MAX(1, ((App *)user_data)->transcript.h / 2)); }
ACTION(act_line_down) { scroll_transcript(user_data, count_of(argument)); }
ACTION(act_line_up) { scroll_transcript(user_data, -count_of(argument)); }

ACTION(act_toggle_block)
{
	App *app = user_data;
	AiTranscript *transcript = shown_transcript(app);
	gint i = app->s->selected;
	AiViewBlock *block;

	/* Nothing selected: the last thing that has more to show. */
	if (i < 0)
		for (i = (gint)ai_transcript_get_n_blocks(transcript) - 1; i >= 0; i--)
		{
			AiViewBlockKind kind = ai_view_block_get_kind(ai_transcript_get_block(transcript, (guint)i));

			if (kind == AI_VIEW_BLOCK_TOOL || kind == AI_VIEW_BLOCK_THINKING)
				break;
		}
	if (i < 0)
		return;
	app->s->selected = i;
	block = ai_transcript_get_block(transcript, (guint)i);
	ai_view_block_set_expanded(block, !ai_view_block_get_expanded(block));
	app_schedule_redraw(app);
}

/* ---- copying and quoting ---- */

/* A block's own words where it has them, its rendering where not. */
static gchar *
block_source(AiViewBlock *block)
{
	if (AI_IS_VIEW_TURN_BLOCK(block))
		return g_strdup(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
	if (AI_IS_VIEW_TEXT_BLOCK(block))
		return g_strdup(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block)));
	if (AI_IS_VIEW_THINKING_BLOCK(block))
		return g_strdup(ai_view_thinking_block_get_text(AI_VIEW_THINKING_BLOCK(block)));
	if (AI_IS_VIEW_STATUS_BLOCK(block))
		return g_strdup(ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(block)));
	if (AI_IS_VIEW_PLAN_BLOCK(block))
		return ai_plan_to_markdown(ai_view_plan_block_get_plan(AI_VIEW_PLAN_BLOCK(block)));
	{
		g_autoptr(AiRenderedText) rendered = ai_view_block_render_expanded(block, 0);

		return g_strdup(ai_rendered_text_get_text(rendered));
	}
}

static gchar *selection_text(App *app);

ACTION(act_read_aloud)
{
	App *app = user_data;
	AiViewBlock *block = target_block(app, NULL);
	g_autofree gchar *text = block != NULL ? block_source(block) : NULL;

	read_aloud(app, text);
}

ACTION(act_dictate) { dictation_toggle(user_data); }

ACTION(act_copy_block)
{
	App *app = user_data;
	g_autofree gchar *dragged = selection_text(app);
	AiViewBlock *block = target_block(app, NULL);
	g_autofree gchar *text = dragged != NULL ? NULL : block != NULL ? block_source(block) : NULL;

	app_copy(app, dragged != NULL ? dragged : text, dragged != NULL ? "the selection" : "the block");
}

ACTION(act_copy_selection)
{
	App *app = user_data;
	g_autofree gchar *text = selection_text(app);

	if (text == NULL)
	{
		act_copy_block(actions, argument, user_data);
		return;
	}
	app_copy(app, text, "the selection");
}

static GList *
code_of(AiViewBlock *block)
{
	g_autofree gchar *source = block_source(block);
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new(source);
	GList *blocks = ai_markup_doc_dup_blocks(doc), *l, *code = NULL;

	for (l = blocks; l != NULL; l = l->next)
	{
		AiMarkupKind kind = ai_markup_block_get_kind(l->data);

		if (kind == AI_MARKUP_CODE || kind == AI_MARKUP_DIAGRAM)
			code = g_list_append(code, ai_markup_block_dup_content(l->data));
	}
	g_list_free_full(blocks, (GDestroyNotify)ai_markup_block_unref);
	return code;
}

static void
on_code_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		app_copy(user_data, value, "the code");
}

ACTION(act_copy_code)
{
	App *app = user_data;
	AiViewBlock *block = target_block(app, NULL);
	GList *code = block != NULL ? code_of(block) : NULL, *list = NULL, *l;

	if (code == NULL)
		app_message(app, "No code in this block");
	else if (code->next == NULL)
		app_copy(app, code->data, "the code");
	else
	{
		for (l = code; l != NULL; l = l->next)
		{
			g_autofree gchar *line = ai_tui_fit(l->data, 70);

			list = add_candidate(list, AI_CANDIDATE_PLAIN, line, NULL, l->data);
		}
		ai_minibuffer_read(app->minibuffer, NULL, "Copy which code:", NULL, list, TRUE, on_code_chosen, app, NULL);
		free_candidates(list);
	}
	g_list_free_full(code, g_free);
}

ACTION(act_quote)
{
	App *app = user_data;
	Session *s = app->s;
	AiViewBlock *block = target_block(app, NULL);
	g_autofree gchar *dragged = selection_text(app);
	g_autofree gchar *source = NULL;
	g_autofree gchar *quoted = NULL;
	g_autoptr(AiQuote) quote = NULL;

	if (block == NULL)
		return;
	if (dragged != NULL)
	{
		g_auto(GStrv) lines = g_strsplit(dragged, "\n", -1);
		g_autofree gchar *joined = g_strjoinv("\n> ", lines);

		quoted = g_strconcat("> ", joined, "\n", NULL);
	}
	else
	{
		source = block_source(block);
		quote = ai_quote_new_from_source(block, 0, (guint)strlen(source));
		quoted = quote != NULL ? ai_quote_format(quote, AI_EXPORT_FORMAT_MARKDOWN) : NULL;
	}
	if (quoted == NULL)
		return;
	if (s->draft.text->len > 0 && s->draft.text->str[s->draft.text->len - 1] != '\n')
		ai_tui_composer_insert(&s->draft, "\n\n");
	ai_tui_composer_insert(&s->draft, quoted);
	ai_tui_composer_insert(&s->draft, g_str_has_suffix(quoted, "\n") ? "\n" : "\n\n");
	app->normal = FALSE;
	app->page_focus = FALSE;
	app->sel_anchor_row = -1;
	composer_changed(s);
}

/* ================================================================
 * Going back
 * ================================================================ */

/* The prompt the selection belongs to, or the last one; its block. */
static AiViewBlock *
target_prompt(App *app, gint *index)
{
	AiTranscript *transcript = shown_transcript(app);
	gint i = app->s->selected >= 0 ? app->s->selected : (gint)ai_transcript_get_n_blocks(transcript) - 1;

	for (; i >= 0; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, (guint)i);

		if (ai_view_block_get_kind(block) == AI_VIEW_BLOCK_TURN)
		{
			*index = i;
			return block;
		}
	}
	return NULL;
}

/* The checkpoint taken before the prompt at transcript block @index. */
static guint
checkpoint_before(Session *s, gint index)
{
	guint position = session_thread_position(s, (guint)index), i;
	guint number = 0;

	for (i = 0; i < ai_thread_get_n_checkpoints(s->thread); i++)
	{
		const gchar *name = NULL;
		guint n_blocks = 0;

		if (ai_thread_get_checkpoint(s->thread, i, &name, NULL, NULL, &n_blocks, NULL) && n_blocks == position)
			number = (guint)g_ascii_strtoull(name, NULL, 10);
	}
	return number;
}

/* The turn that transcript block @index belongs to, as the snapshots count
 * them; -1 for one from before they were taken. */
static gint
session_turn_number(Session *s, guint index)
{
	AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
	gint turn = -1;
	guint position, i;

	while (index > 0 && ai_view_block_get_kind(ai_transcript_get_block(transcript, index)) != AI_VIEW_BLOCK_TURN)
		index--;
	position = session_thread_position(s, index);
	for (i = 0; i < ai_thread_get_n_checkpoints(s->thread); i++)
	{
		guint n_blocks = 0;

		if (ai_thread_get_checkpoint(s->thread, i, NULL, NULL, NULL, &n_blocks, NULL) && n_blocks == position)
			turn = (gint)i + 1;
	}
	return turn;
}

typedef struct
{
	Session          *session;
	guint             number;
	gint              block;          /* rewind the words to here too; -1: files only */
	AiCheckpointPlan *plan;
} Rewind;

static void
rewind_free(gpointer data)
{
	Rewind *rewind = data;

	g_clear_object(&rewind->plan);
	session_unref(rewind->session);
	g_free(rewind);
}

static void
rewind_words(Session *s, gint index)
{
	AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
	AiViewBlock *block = ai_transcript_get_block(transcript, (guint)index);
	g_autofree gchar *text = NULL;
	g_autofree gchar *message = NULL;
	g_autoptr(GError) error = NULL;
	AiRewindMethod how = AI_REWIND_NONE;
	guint keep = session_thread_position(s, (guint)index);
	gint turn;

	if (block == NULL || !AI_IS_VIEW_TURN_BLOCK(block))
		return;
	turn = ai_conversation_find_turn(s->conversation, block);
	text = g_strdup(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
	if (turn < 0 || !ai_conversation_rewind_to_turn(s->conversation, (guint)turn, &how, &message, &error))
	{
		say(s, "Not rewound: %s", error != NULL ? error->message : "this prompt is not part of the history");
		return;
	}
	session_rewrite_thread(s, keep);
	s->selected = -1;
	s->follow = TRUE;
	if (!ai_tui_composer_is_blank(&s->draft))
		g_free(ai_thread_add_stash(s->thread, NULL, s->draft.text->str, NULL, g_get_real_time()));
	ai_tui_composer_set(&s->draft, text);
	s->app->normal = FALSE;
	composer_changed(s);
	app_message(s->app, "%s", message != NULL ? message : "Edit the prompt and send it");
}

static void
on_restored(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Rewind *rewind = user_data;
	Session *s = rewind->session;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiCheckpointPlan) done = ai_checkpoint_store_restore_finish(AI_CHECKPOINT_STORE(source), result, &error);

	s->app->busy_work--;
	if (!s->closing)
	{
		if (done == NULL)
			say(s, "The files are as they were: %s", error->message);
		else
		{
			guint failed = ai_checkpoint_plan_get_n_failed(done);
			AiCheckpoint *safety = ai_checkpoint_plan_get_safety(done);

			say(s, "Files put back%s. What was there is checkpoint %u; rewind-files there undoes this.",
				failed > 0 ? ", except some that could not be written" : "",
				safety != NULL ? ai_checkpoint_get_number(safety) : 0);
			if (rewind->block >= 0)
				rewind_words(s, rewind->block);
		}
	}
	rewind_free(rewind);
}

static void
on_rewind_answer(gchar choice, gpointer data)
{
	Rewind *rewind = data;
	Session *s = rewind->session;
	Rewind *go;
	g_auto(GStrv) others = NULL;

	if (s->closing || choice == 'n')
		return;
	if (choice == 'w')
	{
		rewind_words(s, rewind->block);
		return;
	}
	/* The card, and with it this answer's data, goes now. */
	go = g_new0(Rewind, 1);
	go->session = session_ref(s);
	go->block = rewind->block;
	go->plan = g_object_ref(rewind->plan);
	others = ai_checkpoint_plan_dup_other_sessions(rewind->plan);
	s->app->busy_work++;
	ai_checkpoint_store_restore_async(s->checkpoints, go->plan,
		others != NULL && others[0] != NULL ? AI_CHECKPOINT_RESTORE_SHARED : AI_CHECKPOINT_RESTORE_NONE,
		NULL, on_restored, go);
}

static void
plan_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Rewind *rewind = data;
	AiCheckpointStore *store = AI_CHECKPOINT_STORE(source);
	GError *error = NULL;
	g_autoptr(AiCheckpoint) target = ai_checkpoint_store_get(store, rewind->number, cancellable, &error);

	if (target != NULL)
		rewind->plan = ai_checkpoint_store_plan_restore(store, target, cancellable, &error);
	if (rewind->plan != NULL)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_planned(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Rewind *rewind = user_data;
	Session *s = rewind->session;
	g_autoptr(GError) error = NULL;
	gboolean ok = g_task_propagate_boolean(G_TASK(result), &error);
	static const gchar * const MARKS[] = { "make   ", "change ", "delete ", "keep   " };
	static const AiStyleTag TAGS[] = { AI_STYLE_ADDED, AI_STYLE_STATUS, AI_STYLE_REMOVED, AI_STYLE_DIM };
	g_auto(GStrv) others = NULL;
	g_autofree gchar *summary = NULL;
	AiRenderedText *body;
	guint i;

	s->app->busy_work--;
	if (s->closing || !ok)
	{
		if (!s->closing && rewind->block >= 0)
		{
			/* No files to put back: the words alone. */
			rewind_words(s, rewind->block);
			say(s, "The files were left as they are: %s", error->message);
		}
		else if (!s->closing)
			app_message(s->app, "%s", error->message);
		rewind_free(rewind);
		return;
	}
	if (ai_checkpoint_plan_get_n_changes(rewind->plan) == 0)
	{
		if (rewind->block >= 0)
			rewind_words(s, rewind->block);
		else
			app_message(s->app, "The files are as they were then");
		rewind_free(rewind);
		return;
	}
	body = ai_rendered_text_new();
	ai_rendered_text_append(body, rewind->block >= 0 ? "Go back to before this prompt\n" : "Put the files back\n", AI_STYLE_STRONG);
	summary = ai_checkpoint_plan_dup_summary(rewind->plan);
	ai_rendered_text_append_printf(body, AI_STYLE_DEFAULT, "%s\n", summary);
	others = ai_checkpoint_plan_dup_other_sessions(rewind->plan);
	if (others != NULL && others[0] != NULL)
		ai_rendered_text_append_printf(body, AI_STYLE_TODO_ACTIVE,
			"%u other session%s in this directory; what %s did goes back too.\n", g_strv_length(others),
			others[1] != NULL ? "s work" : " works", others[1] != NULL ? "they" : "it");
	for (i = 0; i < ai_checkpoint_plan_get_n_changes(rewind->plan); i++)
	{
		const gchar *path = NULL, *detail = NULL;
		AiCheckpointAction action = AI_CHECKPOINT_ACTION_KEEP;
		g_autofree gchar *name = NULL;

		ai_checkpoint_plan_get_change(rewind->plan, i, &path, &action, &detail, NULL);
		name = ai_visible_text(path, AI_VISIBLE_COMMAND | AI_VISIBLE_LINE, NULL);
		ai_rendered_text_append(body, MARKS[action], TAGS[action]);
		ai_rendered_text_append_printf(body, AI_STYLE_DEFAULT, "%s%s%s\n", name, detail != NULL ? "  " : "", detail != NULL ? detail : "");
	}
	ask_add(s->app, s, ai_tui_ask_new_own("Put the files back?", body, rewind->block >= 0
		? "y=Conversation and files|w=Conversation only|n=Stay here" : "y=Put them back|n=Leave them",
		on_rewind_answer, rewind, rewind_free));
	s->app->ask_focus = TRUE;
}

static void
begin_rewind(App *app, gboolean words)
{
	Session *s = app->s;
	gint index = -1;
	AiViewBlock *block = target_prompt(app, &index);
	guint number = block != NULL ? checkpoint_before(s, index) : 0;
	Rewind *rewind;
	g_autoptr(GTask) task = NULL;

	if (block == NULL)
	{
		app_message(app, "There is no prompt to go back to");
		return;
	}
	if (number == 0 || s->checkpoints == NULL || s->no_checkpoints)
	{
		if (words)
			rewind_words(s, index);
		else
			app_message(app, "There is no snapshot of the files at that prompt");
		return;
	}
	rewind = g_new0(Rewind, 1);
	rewind->session = session_ref(s);
	rewind->number = number;
	rewind->block = words ? index : -1;
	app->busy_work++;
	task = g_task_new(s->checkpoints, app->cancel, on_planned, rewind);
	g_task_set_task_data(task, rewind, NULL);
	g_task_run_in_thread(task, plan_thread);
}

ACTION(act_edit_from_here) { begin_rewind(user_data, TRUE); }

ACTION(act_rewind_files)
{
	App *app = user_data;

	if (argument != NULL && g_ascii_isdigit(*argument) && app->s->checkpoints != NULL)
	{
		/* By the number of a checkpoint: how a restore is undone. */
		Rewind *rewind = g_new0(Rewind, 1);
		g_autoptr(GTask) task = NULL;

		rewind->session = session_ref(app->s);
		rewind->number = (guint)g_ascii_strtoull(argument, NULL, 10);
		rewind->block = -1;
		app->busy_work++;
		task = g_task_new(app->s->checkpoints, app->cancel, on_planned, rewind);
		g_task_set_task_data(task, rewind, NULL);
		g_task_run_in_thread(task, plan_thread);
		return;
	}
	begin_rewind(app, FALSE);
}

ACTION(act_retry)
{
	App *app = user_data;
	gint index = -1;
	AiViewBlock *block = target_prompt(app, &index);

	if (block == NULL)
	{
		app_message(app, "There is nothing to send again");
		return;
	}
	{
		Session *s = app->s;
		AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
		g_autofree gchar *text = g_strdup(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
		gint turn = shown_transcript(app) == transcript ? ai_conversation_find_turn(s->conversation, block) : -1;
		guint keep = session_thread_position(s, (guint)index), i;
		GList *blocks = NULL;
		gboolean last = TRUE;

		for (i = (guint)index + 1; i < ai_transcript_get_n_blocks(transcript); i++)
			last = last && ai_view_block_get_kind(ai_transcript_get_block(transcript, i)) != AI_VIEW_BLOCK_TURN;
		/* What came with it goes with it again. */
		if (turn >= 0)
		{
			AiMessage *message = NULL;
			GList *l;

			if (ai_conversation_get_turn(s->conversation, (guint)turn, NULL, &message) && message != NULL)
				for (l = ai_message_get_content_blocks(message); l != NULL; l = l->next)
					if (!AI_IS_TEXT_CONTENT(l->data))
						blocks = g_list_append(blocks, g_object_ref(l->data));
		}
		/* The last one in place of its answer.  An earlier one is asked
		 * again at the end: what followed it is not thrown away unasked,
		 * which is what edit-from-here is for. */
		if (turn >= 0 && last && ai_conversation_rewind_to_turn(s->conversation, (guint)turn, NULL, NULL, NULL))
			session_rewrite_thread(s, keep);
		s->selected = -1;
		s->follow = TRUE;
		session_begin(s, text, blocks, FALSE);
	}
}

ACTION(act_fork)
{
	App *app = user_data;
	Session *s = app->s;
	guint n_messages = G_MAXUINT, n_blocks = G_MAXUINT;

	/* At the selected prompt: up to it; otherwise all of it. */
	if (s->selected >= 0)
	{
		gint index = -1;
		AiViewBlock *block = target_prompt(app, &index);
		gint turn = block != NULL ? ai_conversation_find_turn(s->conversation, block) : -1;
		AiMessage *message = NULL;

		if (turn >= 0 && ai_conversation_get_turn(s->conversation, (guint)turn, NULL, &message) && message != NULL)
		{
			n_messages = (guint)MAX(0, g_list_index(ai_conversation_get_messages(s->conversation), message));
			n_blocks = session_thread_position(s, (guint)index);
		}
	}
	session_fork(s, n_messages, n_blocks);
}

static void
on_block_action(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	if (value != NULL)
		ai_actions_run(app->actions, value);
}

ACTION(act_block_actions)
{
	App *app = user_data;
	static const gchar * const NAMES[] = { "toggle-block", "copy-block", "copy-code", "quote-block", "edit-from-here",
		"rewind-files", "fork-session", "retry", "diff-turn", "read-aloud", "copy-prompt-link" };
	GList *list = NULL;
	guint i;

	if (target_block(app, NULL) == NULL)
		return;
	for (i = 0; i < G_N_ELEMENTS(NAMES); i++)
	{
		g_autofree gchar *reason = NULL;

		if (!ai_actions_has(app->actions, NAMES[i]) || !ai_actions_is_enabled(app->actions, NAMES[i], &reason))
			continue;
		list = add_candidate(list, AI_CANDIDATE_ACTION, ai_action_get_description(NAMES[i]), NAMES[i], NAMES[i]);
	}
	ai_minibuffer_read(app->minibuffer, NULL, "With this block:", NULL, list, TRUE, on_block_action, app, NULL);
	free_candidates(list);
}

/* ================================================================
 * Sessions
 * ================================================================ */

ACTION(act_switch_session)
{
	App *app = user_data;
	const gchar *id = argument != NULL ? find_session_id(app, argument) : NULL;

	/* One that was saved a moment ago is not in the list yet. */
	if (id == NULL && argument != NULL && g_uuid_string_is_valid(argument))
		id = argument;
	if (id != NULL)
		session_open(app, id);
	else if (argument != NULL)
		app_message(app, "No session is called \"%s\"", argument);
	else
		pick_session(app, NULL, "Switch to session:");
}

ACTION(act_next_waiting)
{
	App *app = user_data;
	guint i;

	for (i = 0; i < app->asks->len; i++)
	{
		Ask *ask = g_ptr_array_index(app->asks, i);

		if (ask->session == app->s && app->ask_focus)
			continue;
		if (ask->session != app->s)
			session_switch(app, ask->session);
		app->page_focus = FALSE;
		app->dashboard = FALSE;
		app->ask_focus = TRUE;
		app_schedule_redraw(app);
		return;
	}
	/* A headless one, or one of another program, that is not open here. */
	{
		g_autoptr(GPtrArray) items = app_list_items(app, FALSE);

		for (i = 0; i < items->len; i++)
		{
			AiTuiListItem *item = g_ptr_array_index(items, i);

			if (item->mark == AI_TUI_MARK_WAITING && !item->open)
			{
				session_open(app, item->id);
				return;
			}
		}
	}
	app_message(app, asks_count(app, app->s) > 0 ? "This is the one that waits" : "No session is waiting for you");
}

ACTION(act_new_session)
{
	App *app = user_data;
	g_autofree gchar *path = argument != NULL ? resolve_command_path(app->s, argument) : NULL;

	if (path != NULL && !g_file_test(path, G_FILE_TEST_IS_DIR))
		app_message(app, "No such directory: %s", argument);
	else
		session_start(app, path, NULL);
}

static void
on_worktree_branch(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		session_start_in_worktree(((App *)user_data)->s, value);
}

ACTION(act_new_worktree)
{
	App *app = user_data;

	if (argument != NULL)
		session_start_in_worktree(app->s, argument);
	else
		ai_minibuffer_read(app->minibuffer, "worktree-branch", "New branch (empty: one is named for you):", NULL, NULL, FALSE,
			on_worktree_branch, app, NULL);
}

static void
step_session(App *app, gint step)
{
	g_autoptr(GPtrArray) items = app_list_items(app, FALSE);
	guint i;

	for (i = 0; i < items->len; i++)
		if (g_strcmp0(((AiTuiListItem *)g_ptr_array_index(items, i))->id, app->s->id) == 0)
		{
			gint to = ((gint)i + step) % (gint)items->len;

			to = to < 0 ? to + (gint)items->len : to;
			session_open(app, ((AiTuiListItem *)g_ptr_array_index(items, to))->id);
			return;
		}
}

ACTION(act_next_session) { step_session(user_data, count_of(argument)); }
ACTION(act_previous_session) { step_session(user_data, -count_of(argument)); }

static void
on_close_answer(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	if (g_strcmp0(value, "close") == 0)
		session_close_by_person(app, app->s);
}

ACTION(act_close_session)
{
	App *app = user_data;
	GList *list = NULL;

	if (!app_is_busy(app->s))
	{
		session_close_by_person(app, app->s);
		return;
	}
	list = add_candidate(list, AI_CANDIDATE_PLAIN, "Keep it open", NULL, "keep");
	list = add_candidate(list, AI_CANDIDATE_PLAIN, "Stop the turn and close it", "it stays in the list", "close");
	ai_minibuffer_read(app->minibuffer, NULL, "A turn is running:", NULL, list, TRUE, on_close_answer, app, NULL);
	free_candidates(list);
}

static void
on_new_title(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;

	if (value == NULL)
		return;
	if (*value == '\0')
		session_forget_title(app->s);
	else
	{
		ai_thread_set_title(app->s->thread, value, AI_THREAD_TITLE_PERSON);
		g_object_set(app->s->work, "title", value, NULL);
	}
	session_save(app->s);
	work_publish(app->s);
	app_list_changed(app);
}

static void setup_begin(App *app);

ACTION(act_setup) { setup_begin(user_data); }
ACTION(act_take_over) { session_take_over(((App *)user_data)->s, NULL); }

ACTION(act_rename)
{
	App *app = user_data;

	if (argument != NULL)
		on_new_title(argument, NULL, app);
	else
		ai_minibuffer_read(app->minibuffer, "rename-session", "Title:", ai_thread_get_field(app->s->thread, "title"),
			NULL, FALSE, on_new_title, app, NULL);
}

ACTION(act_pin) { app_set_lifecycle(user_data, ((App *)user_data)->s->thread, AI_THREAD_PINNED, 0); }
ACTION(act_settle) { app_set_lifecycle(user_data, ((App *)user_data)->s->thread, AI_THREAD_SETTLED, 0); }
ACTION(act_archive) { app_set_lifecycle(user_data, ((App *)user_data)->s->thread, AI_THREAD_ARCHIVED, 0); }

static void
on_snooze(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) until = NULL;
	gchar *unit = NULL;
	gint64 n;

	if (value == NULL)
		return;
	n = g_ascii_strtoll(value, &unit, 10);
	if (g_str_equal(value, "tomorrow") || g_str_equal(value, "monday"))
	{
		gint days = g_str_equal(value, "tomorrow") ? 1 : 8 - g_date_time_get_day_of_week(now);
		g_autoptr(GDateTime) day = g_date_time_add_days(now, days);

		until = g_date_time_new_local(g_date_time_get_year(day), g_date_time_get_month(day),
			g_date_time_get_day_of_month(day), 9, 0, 0);
	}
	else if (n > 0 && unit != NULL)
		until = *unit == 'd' ? g_date_time_add_days(now, (gint)MIN(n, 3650))
			: *unit == 'h' ? g_date_time_add_hours(now, (gint)MIN(n, 87600)) : g_date_time_add_minutes(now, (gint)MIN(n, 5256000));
	if (until == NULL)
	{
		app_message(app, "Say 30m, 3h, 2d, tomorrow or monday");
		return;
	}
	app_set_lifecycle(app, app->s->thread, AI_THREAD_SNOOZED, g_date_time_to_unix(until) * G_USEC_PER_SEC);
}

ACTION(act_snooze)
{
	App *app = user_data;
	static const gchar * const TIMES[][2] = { { "1h", "in an hour" }, { "4h", "later today" },
		{ "tomorrow", "at nine" }, { "monday", "at nine" }, { "7d", "in a week" } };
	GList *list = NULL;
	guint i;

	if (argument != NULL)
	{
		on_snooze(argument, NULL, app);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(TIMES); i++)
		list = add_candidate(list, AI_CANDIDATE_PLAIN, TIMES[i][0], TIMES[i][1], TIMES[i][0]);
	ai_minibuffer_read(app->minibuffer, "snooze-session", "Hide it for:", NULL, list, FALSE, on_snooze, app, NULL);
	free_candidates(list);
}

ACTION(act_undo_session)
{
	App *app = user_data;
	AiThread *thread = app->undo_id != NULL ? app_find_thread(app, app->undo_id) : NULL;

	if (thread == NULL || !ai_thread_can_undo_lifecycle(thread) || !ai_thread_undo_lifecycle(thread))
	{
		app_message(app, "Nothing to undo");
		return;
	}
	app_save_thread(app, thread);
	app_message(app, "Undone: \"%s\"", ai_thread_get_field(thread, "title") != NULL ? ai_thread_get_field(thread, "title") : "New session");
}

ACTION(act_clear) { session_clear_transcript(((App *)user_data)->s); }
ACTION(act_reset) { session_reset(((App *)user_data)->s); }

ACTION(act_export)
{
	App *app = user_data;

	if (argument == NULL && app->dump_loop == NULL)
	{
		GList *list = NULL;

		list = add_candidate(list, AI_CANDIDATE_PLAIN, "export markdown", NULL, "export markdown");
		list = add_candidate(list, AI_CANDIDATE_PLAIN, "export org", NULL, "export org");
		list = add_candidate(list, AI_CANDIDATE_PLAIN, "export text", NULL, "export text");
		ai_minibuffer_read(app->minibuffer, NULL, "Export as:", NULL, list, TRUE, on_block_action, app, NULL);
		free_candidates(list);
		return;
	}
	export_transcript(app->s, argument);
}

ACTION(act_save) { save_transcript(((App *)user_data)->s, argument); }
ACTION(act_dashboard) { work_toggle(user_data); }

/* ================================================================
 * Projects
 * ================================================================ */

ACTION(act_switch_project) { pick_project(user_data); }

ACTION(act_open_project)
{
	App *app = user_data;
	g_autofree gchar *path = argument != NULL && *argument != '\0' ? resolve_command_path(app->s, argument) : NULL;

	if (app->dump_loop != NULL)
		say(app->s, "Projects require an interactive session.");
	else if (path == NULL)
	{
		/* /project alone has always been the dashboard. */
		if (app->tmux_socket != NULL || app->dashboard)
			work_toggle(app);
		else
			work_ask_project(app);
	}
	else if (g_file_test(path, G_FILE_TEST_IS_DIR))
	{
		g_autoptr(AiWorkSession) project = g_object_new(AI_TYPE_WORK_SESSION, "directory", path, NULL);

		work_launch(app, project, FALSE);
	}
	else
		say(app->s, "Project directory does not exist.");
}

static void
on_directory(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		change_directory(((App *)user_data)->s, value);
}

ACTION(act_cwd)
{
	App *app = user_data;

	/* As a command it says where one is; as a key it asks where to. */
	if (argument != NULL || app->dump_loop != NULL || app->from_slash)
		change_directory(app->s, argument);
	else
		ai_minibuffer_read_file(app->minibuffer, "change-directory", "Work in:", NULL,
			ai_conversation_get_working_directory(app->s->conversation), TRUE, on_directory, app, NULL);
}

ACTION(act_links)
{
	App *app = user_data;
	Session *s = app->s;
	g_auto(GStrv) links = ai_work_session_dup_links(s->work);
	guint i;

	if (app->dump_loop != NULL)
	{
		say(s, "Links require an interactive session.");
		return;
	}
	for (i = 0; links[i] != NULL; i++)
		say(s, "%u: %s", i + 1, links[i]);
	if (i == 0)
		say(s, "No links. /issue link URL or /pr link URL");
}

static void
link_command(Session *s, const gchar *argument)
{
	g_auto(GStrv) parts = g_strsplit(argument != NULL ? argument : "", " ", 2);
	g_autoptr(GError) error = NULL;

	if (s->app->dump_loop != NULL)
	{
		say(s, "Links require an interactive session.");
		return;
	}
	if (g_strcmp0(parts[0], "link") == 0 && parts[1] != NULL)
	{
		if (ai_work_session_add_link(s->work, g_strstrip(parts[1]), &error))
		{
			say(s, "Linked %s", parts[1]);
			ai_thread_add_link(s->thread, parts[1], "related", NULL, NULL);
			work_fetch_link(s, parts[1], FALSE);
		}
		else
			say(s, "%s", error->message);
	}
	else if (g_strcmp0(parts[0], "unlink") == 0 && parts[1] != NULL)
	{
		gboolean gone = ai_work_session_remove_link(s->work, g_strstrip(parts[1]));

		ai_thread_remove_link(s->thread, parts[1]);
		say(s, "%s", gone ? "Link removed." : "Link not found.");
	}
	else
	{
		act_links(s->app->actions, NULL, s->app);
		return;
	}
	work_publish(s);
	session_save_soon(s);
}

static void
on_link_url(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	g_autofree gchar *line = NULL;

	if (value == NULL || *value == '\0')
		return;
	line = g_strconcat("link ", value, NULL);
	link_command(((App *)user_data)->s, line);
}

ACTION(act_link)
{
	App *app = user_data;

	if (argument != NULL || app->dump_loop != NULL || app->from_slash)
		link_command(app->s, argument);
	else
		ai_minibuffer_read(app->minibuffer, "link-issue", "Link this address:", NULL, NULL, FALSE, on_link_url, app, NULL);
}

static void
on_assignment(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	Session *s = ((App *)user_data)->s;
	g_autoptr(GError) error = NULL;

	if (value == NULL)
		return;
	if (ai_work_session_add_link(s->work, value, &error))
	{
		work_fetch_link(s, value, TRUE);
		say(s, "Loading assignment; your draft is preserved.");
	}
	else
		say(s, "%s", error->message);
}

ACTION(act_work)
{
	App *app = user_data;
	g_auto(GStrv) links = ai_work_session_dup_links(app->s->work);
	GList *list = NULL;
	guint i;

	if (app->dump_loop != NULL)
	{
		say(app->s, "Assignments require an interactive session.");
		return;
	}
	if (argument != NULL || (app->from_slash && links[0] == NULL))
	{
		on_assignment(argument != NULL ? argument : "", NULL, app);
		return;
	}
	for (i = 0; links[i] != NULL; i++)
		list = add_candidate(list, AI_CANDIDATE_PLAIN, links[i], ai_work_session_get_link_title(app->s->work, links[i]), links[i]);
	ai_minibuffer_read(app->minibuffer, "work-on-issue", "Work on:", NULL, list, FALSE, on_assignment, app, NULL);
	free_candidates(list);
}

/* ================================================================
 * Search, draft, turns
 * ================================================================ */

ACTION(act_search) { begin_search(user_data, argument); }

ACTION(act_search_next)
{
	App *app = user_data;

	if (app->search == NULL || *app->search == '\0')
		begin_search(app, NULL);
	else
		search_step(app, app->search, 1);
}

ACTION(act_search_previous)
{
	App *app = user_data;

	if (app->search == NULL || *app->search == '\0')
		begin_search(app, NULL);
	else
		search_step(app, app->search, -1);
}

ACTION(act_search_sessions) { pick_by_text(user_data, argument); }

ACTION(act_send) { session_submit(((App *)user_data)->s, FALSE); }

ACTION(act_queue)
{
	App *app = user_data;
	Session *s = app->s;
	g_autofree gchar *line = g_strstrip(g_strdup(s->draft.text->str));

	if (!app_is_busy(s))
		session_submit(s, FALSE);
	else if (s->attachments != NULL)
		session_submit(s, g_str_equal(busy_action(s, TRUE), "queue"));
	else if (*line == '\0')
		app_message(app, "The draft is empty");
	else if (session_enqueue(s, line, NULL))
		session_take_draft(s, line);
}

ACTION(act_steer)
{
	App *app = user_data;
	Session *s = app->s;
	g_autofree gchar *line = g_strstrip(g_strdup(argument != NULL ? argument : s->draft.text->str));

	if (*line == '\0')
		app_message(app, "The draft is empty");
	else if (!app_is_busy(s))
		session_submit(s, FALSE);
	else if (!session_steer(s, line))
	{
		app_message(app, "This provider takes no words during a turn; queued");
		if (session_enqueue(s, line, NULL) && argument == NULL)
			session_take_draft(s, line);
	}
	else if (argument == NULL)
		session_take_draft(s, line);
}

ACTION(act_stop)
{
	App *app = user_data;

	if (!app_is_busy(app->s) && !app->s->decision_pending)
		app_message(app, "Nothing is running");
	else
		session_stop(app->s);
}

static void
on_side(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL && *value != '\0')
		app_side_question(((App *)user_data)->s, value);
}

ACTION(act_side_question)
{
	App *app = user_data;

	if (app->dump_loop != NULL)
		say(app->s, "/btw is available in the interactive composer");
	else if (argument != NULL)
		app_side_question(app->s, argument);
	else
		ai_minibuffer_read(app->minibuffer, "side-question", "Ask aside:", NULL, NULL, FALSE, on_side, app, NULL);
}

ACTION(act_edit_queue)
{
	App *app = user_data;

	if (app->dump_loop != NULL)
		say(app->s, "Queue editing requires an interactive session.");
	else
		page_open(app, "queue", NULL);
}

ACTION(act_decide) { start_decision(((App *)user_data)->s, argument); }

ACTION(act_approve) { asks_choose(user_data, 'y', NULL); }
ACTION(act_approve_always) { asks_choose(user_data, 'a', NULL); }
ACTION(act_deny) { asks_choose(user_data, 'n', argument); }

ACTION(act_answer)
{
	App *app = user_data;

	if (asks_front(app, app->s) == NULL)
	{
		act_next_waiting(actions, NULL, user_data);
		return;
	}
	app->ask_focus = TRUE;
	app->page_focus = FALSE;
	app_schedule_redraw(app);
}

ACTION(act_review_plan)
{
	App *app = user_data;
	AiTranscript *transcript = shown_transcript(app);
	gint i;

	for (i = (gint)ai_transcript_get_n_blocks(transcript) - 1; i >= 0; i--)
		if (AI_IS_VIEW_PLAN_BLOCK(ai_transcript_get_block(transcript, (guint)i)))
		{
			ai_view_block_set_expanded(ai_transcript_get_block(transcript, (guint)i), TRUE);
			select_block(app, i);
			if (asks_front(app, app->s) != NULL)
				app->ask_focus = TRUE;
			return;
		}
	app_message(app, "No plan has been proposed");
}

ACTION(act_focus_composer)
{
	App *app = user_data;

	app->normal = FALSE;
	app->page_focus = FALSE;
	app->ask_focus = FALSE;
	app->s->selected = -1;
	app_schedule_redraw(app);
}

static void edit_in_editor(App *app);
ACTION(act_editor) { edit_in_editor(user_data); }

ACTION(act_clear_draft)
{
	App *app = user_data;

	ai_tui_composer_key(&app->s->draft, "C-u");
	g_clear_list(&app->s->attachments, g_object_unref);
	completion_close(app->s);
	composer_changed(app->s);
}

ACTION(act_stash)
{
	App *app = user_data;
	Session *s = app->s;
	g_autofree gchar *name = NULL;

	if (ai_tui_composer_is_blank(&s->draft))
	{
		ai_actions_run(actions, "pop-stash");
		return;
	}
	name = ai_thread_add_stash(s->thread, NULL, s->draft.text->str, NULL, g_get_real_time());
	ai_tui_composer_set(&s->draft, NULL);
	composer_changed(s);
	app_message(app, "Put aside; pop-stash brings it back");
}

ACTION(act_pop_stash) { pick_stash(user_data); }

ACTION(act_find_file)
{
	App *app = user_data;

	if (argument != NULL)
	{
		g_autofree gchar *path = resolve_command_path(app->s, argument);

		session_attach_path(app->s, path);
	}
	else
		pick_files(app);
}

ACTION(act_attach_clipboard)
{
	App *app = user_data;

	if (app->s->queue_edit >= 0)
		app_message(app, "A queued message keeps its attachments; edit its text here");
	else
		session_paste_image(app->s);
}

/* ================================================================
 * Model and context
 * ================================================================ */

/* A trimmed argument, or NULL when there is none. */
static gchar *
word_of(const gchar *argument)
{
	g_autofree gchar *word = argument != NULL ? g_strstrip(g_strdup(argument)) : NULL;

	return word != NULL && *word != '\0' ? g_steal_pointer(&word) : NULL;
}

ACTION(act_model)
{
	App *app = user_data;
	g_autofree gchar *word = word_of(argument);

	if (word != NULL)
		apply_model(app->s, word);
	else if (app->dump_loop != NULL)
		show_models(app->s);
	else
		pick_model(app);
}

ACTION(act_provider)
{
	App *app = user_data;
	g_autofree gchar *word = word_of(argument);

	if (word != NULL)
		apply_provider(app->s, word);
	else if (app->dump_loop != NULL)
		show_providers(app->s, ai_conversation_get_provider(app->s->conversation));
	else
		pick_provider(app);
}

ACTION(act_effort)
{
	App *app = user_data;
	g_autofree gchar *word = word_of(argument);

	if (word != NULL)
		apply_effort(app->s, word);
	else if (app->dump_loop != NULL)
		show_effort(app->s, ai_conversation_get_provider(app->s->conversation));
	else
		pick_effort(app);
}

ACTION(act_mode)
{
	App *app = user_data;
	AiPermissionMode mode;

	if (argument == NULL)
		pick_mode(app);
	else if (ai_permission_mode_from_string(argument, &mode))
		apply_mode(app->s, mode);
	else
		app_message(app, "No mode is called \"%s\"", argument);
}

ACTION(act_cycle_mode) { cycle_mode(((App *)user_data)->s); }

ACTION(act_plan)
{
	App *app = user_data;
	gboolean planning = ai_conversation_get_plan_mode(app->s->conversation);

	apply_mode(app->s, planning ? AI_PERMISSION_MODE_SUPERVISED : AI_PERMISSION_MODE_PLAN);
}

ACTION(act_tools) { show_tools(((App *)user_data)->s); }

ACTION(act_mcp)
{
	App *app = user_data;
	Session *s = app->s;
	g_autoptr(GString) out = g_string_new("MCP servers\n");
	GList *servers = s->mcp != NULL ? ai_mcp_tools_list_servers(s->mcp) : NULL, *l;

	for (l = servers; l != NULL; l = l->next)
		g_string_append_printf(out, "  %-20s %-10s %3u tools  %s%s%s\n", ai_mcp_server_get_name(l->data),
			ai_mcp_server_state_to_string(ai_mcp_server_get_state(l->data)), ai_mcp_server_get_n_tools(l->data),
			ai_mcp_server_get_source(l->data), ai_mcp_server_get_error(l->data) != NULL ? "  " : "",
			ai_mcp_server_get_error(l->data) != NULL ? ai_mcp_server_get_error(l->data) : "");
	if (servers == NULL)
		g_string_append(out, s->mcp != NULL ? "  none configured (ai-glib/mcp.json, .mcp.json)\n"
			: "  this provider runs its own; --local-tools starts them here\n");
	say(s, "%s", out->str);
	g_list_free_full(servers, (GDestroyNotify)ai_mcp_server_unref);
}

ACTION(act_context)
{
	g_autofree gchar *word = word_of(argument);

	show_context(((App *)user_data)->s, word);
}

ACTION(act_undo_compaction);

static void
on_compacted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	gboolean ok = ai_conversation_compact_finish(AI_CONVERSATION(source), result, &message, &error);

	s->app->busy_work--;
	s->sending = FALSE;
	if (!s->closing)
	{
		if (ok)
			say(s, "%s%s", message != NULL ? message : "The history was compacted.",
				ai_conversation_can_undo_compaction(s->conversation) ? " /compact undo takes it back." : "");
		else if (!send_error_is_cancelled(error))
			say(s, "Not compacted: %s", error->message);
		session_flush_queue(s);
	}
	app_sync_herdr(s);
	app_schedule_redraw(s->app);
	session_unref(s);
}

ACTION(act_compact)
{
	App *app = user_data;
	Session *s = app->s;
	g_autofree gchar *word = word_of(argument);
	g_autofree gchar *reason = NULL;

	if (g_strcmp0(word, "undo") == 0)
	{
		act_undo_compaction(actions, NULL, user_data);
		return;
	}
	if (app_is_busy(s))
	{
		app_message(app, "A turn is running");
		return;
	}
	if (ai_conversation_get_compact_method(s->conversation, &reason) == AI_COMPACT_NONE)
	{
		app_message(app, "%s", reason != NULL ? reason : "This history cannot be compacted");
		return;
	}
	s->sending = TRUE;
	g_clear_object(&s->cancellable);
	s->cancellable = g_cancellable_new();
	app->busy_work++;
	app_message(app, "Compacting the history...");
	ai_conversation_compact_async(s->conversation, word, s->cancellable, on_compacted, session_ref(s));
}

ACTION(act_undo_compaction)
{
	App *app = user_data;
	g_autoptr(GError) error = NULL;

	if (ai_conversation_undo_compaction(app->s->conversation, &error))
		app_message(app, "The whole history is back");
	else
		app_message(app, "%s", error->message);
}

ACTION(act_resume_at_reset)
{
	App *app = user_data;
	Session *s = app->s;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	if (s->limit == NULL)
		return;
	if (ai_limit_recovery_get_state(s->limit) == AI_LIMIT_RECOVERY_WAITING)
	{
		ai_limit_recovery_cancel(s->limit);
		app_message(app, "It will not go on by itself");
		return;
	}
	if (!ai_limit_recovery_can_accept(s->limit))
		app_message(app, "No usage limit has been reached");
	else if (!ai_limit_recovery_accept(s->limit, g_get_real_time(), &error))
		app_message(app, "%s", error->message);
	else
	{
		text = ai_limit_recovery_dup_text(s->limit, g_get_real_time());
		say(s, "%s", text != NULL ? text : "It goes on when the limit is over.");
	}
}

/* ================================================================
 * Agents, loops
 * ================================================================ */

ACTION(act_agents) { show_running(((App *)user_data)->s); }

static AiBrigade *
brigade_of(App *app)
{
	AiBrigade *brigade = ai_conversation_get_brigade(app->s->conversation);

	if (brigade == NULL)
		app_message(app, "Background agents are not enabled");
	return brigade;
}

static GList *
agent_candidates(App *app, gboolean live)
{
	AiBrigade *brigade = ai_conversation_get_brigade(app->s->conversation);
	g_autoptr(GList) agents = brigade != NULL ? ai_brigade_list(brigade) : NULL;
	GList *list = NULL, *l;

	for (l = agents; l != NULL; l = l->next)
	{
		AiAgentState state = ai_agent_get_state(l->data);
		g_autofree gchar *detail = g_strdup_printf("%s  %s", ai_agent_state_to_string(state),
			ai_agent_get_description(l->data) != NULL ? ai_agent_get_description(l->data) : "");

		if (live && !ai_agent_state_is_live(state))
			continue;
		list = add_candidate(list, AI_CANDIDATE_AGENT, ai_agent_get_id(l->data), detail, ai_agent_get_id(l->data));
	}
	return list;
}

static void
on_kill(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	if (value != NULL)
		kill_agent(((App *)user_data)->s, value);
}

ACTION(act_kill)
{
	App *app = user_data;
	GList *list;

	if (argument != NULL || app->dump_loop != NULL || app->from_slash)
	{
		kill_agent(app->s, argument);
		return;
	}
	list = agent_candidates(app, TRUE);
	if (list == NULL)
	{
		app_message(app, "No agent is running");
		return;
	}
	list = add_candidate(list, AI_CANDIDATE_AGENT, "all", "every one of them", "all");
	ai_minibuffer_read(app->minibuffer, NULL, "Stop agent:", NULL, list, TRUE, on_kill, app, NULL);
	free_candidates(list);
}

static void
send_to_agent(App *app, const gchar *id, const gchar *text)
{
	AiBrigade *brigade = brigade_of(app);
	g_autoptr(GError) error = NULL;
	static const gchar * const SAID[] = { NULL, "It is being told now", "It will be told when it can listen", "It is working again" };
	AiAgentSendResult how;

	if (brigade == NULL)
		return;
	how = ai_brigade_send(brigade, id, text, &error);
	if (error != NULL)
		app_message(app, "%s", error->message);
	else
		app_message(app, "%s: %s", id, (guint)how < G_N_ELEMENTS(SAID) && SAID[how] != NULL ? SAID[how] : "sent");
}

static void
on_agent_words(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	g_autofree gchar *id = g_strdup(g_object_get_data(G_OBJECT(app->minibuffer), "ai-tui-agent"));

	if (value != NULL && *value != '\0' && id != NULL)
		send_to_agent(app, id, value);
}

static void
on_agent_to_tell(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	g_autofree gchar *prompt = NULL;

	if (value == NULL)
		return;
	g_object_set_data_full(G_OBJECT(app->minibuffer), "ai-tui-agent", g_strdup(value), g_free);
	prompt = g_strdup_printf("Tell %s:", value);
	ai_minibuffer_read(app->minibuffer, "message-agent", prompt, NULL, NULL, FALSE, on_agent_words, app, NULL);
}

ACTION(act_message_agent)
{
	App *app = user_data;
	g_auto(GStrv) parts = g_strsplit(argument != NULL ? argument : "", " ", 2);
	GList *list;

	if (parts[0] != NULL && parts[1] != NULL)
	{
		send_to_agent(app, parts[0], parts[1]);
		return;
	}
	if (parts[0] != NULL && *parts[0] != '\0')
	{
		on_agent_to_tell(parts[0], NULL, app);
		return;
	}
	list = agent_candidates(app, FALSE);
	if (list == NULL)
		app_message(app, "There are no agents");
	else
		ai_minibuffer_read(app->minibuffer, NULL, "Tell which agent:", NULL, list, TRUE, on_agent_to_tell, app, NULL);
	free_candidates(list);
}

ACTION(act_profiles) { list_resources(((App *)user_data)->s, AI_RESOURCE_AGENT, "Agents"); }
ACTION(act_skills) { list_resources(((App *)user_data)->s, AI_RESOURCE_SKILL, "Skills"); }
ACTION(act_commands) { list_resources(((App *)user_data)->s, AI_RESOURCE_COMMAND, "Commands from disk"); }
ACTION(act_loops) { loop_command(((App *)user_data)->s, "loop", argument); }
ACTION(act_goals) { loop_command(((App *)user_data)->s, "goal", argument); }

/* ================================================================
 * The window
 * ================================================================ */

ACTION(act_sidebar)
{
	App *app = user_data;

	app->show_sidebar = !app->show_sidebar;
	app_message(app, "%s", !app->show_sidebar ? "Session list hidden" : COLS >= SIDEBAR_FROM ? "Session list shown"
		: "Session list on (widen the terminal)");
	app_schedule_redraw(app);
}

ACTION(act_panel)
{
	App *app = user_data;

	app->show_panel = !app->show_panel;
	app_message(app, "%s", !app->show_panel ? "Panel hidden" : COLS >= PANEL_FROM && LINES >= 20 ? "Panel shown"
		: "Panel enabled (widen terminal)");
	app_schedule_redraw(app);
}

ACTION(act_themes)
{
	App *app = user_data;
	const AiTheme *theme = argument != NULL ? ai_theme_find(argument, NULL) : NULL;

	if (argument == NULL)
		pick_theme(app);
	else if (theme == NULL)
		app_message(app, "No theme is called \"%s\"", argument);
	else
	{
		app->theme_before = theme;
		on_theme_chosen(theme->name, NULL, app);
	}
}

ACTION(act_next_theme)
{
	App *app = user_data;
	guint i, at = 0;

	for (i = 0; i < ai_theme_count(); i++)
		if (ai_theme_get(i) == app->theme)
			at = i;
	apply_theme(app, ai_theme_get((at + 1) % ai_theme_count()));
	app_message(app, "Theme: %s", app->theme->name);
}

ACTION(act_preferences) { pick_setting(user_data); }

/* The keyboard goes round: draft, card, page. */
ACTION(act_other_pane)
{
	App *app = user_data;
	gboolean card = asks_front(app, app->s) != NULL, page = page_top(app) != NULL;

	if (app->page_focus)
		app->page_focus = FALSE;
	else if (app->ask_focus)
	{
		app->ask_focus = FALSE;
		app->page_focus = page;
	}
	else if (card)
		app->ask_focus = TRUE;
	else if (page)
		app->page_focus = TRUE;
	else if (app->pages->len == 0)
		app_message(app, "Only the conversation is open");
	app_schedule_redraw(app);
}

ACTION(act_close_pane)
{
	App *app = user_data;

	if (page_top(app) != NULL)
		page_close(app, page_top(app)->page);
	else
		act_close_session(actions, NULL, user_data);
}

ACTION(act_close_others)
{
	App *app = user_data;

	while (app->pages->len > 0)
		page_close(app, NULL);
	app->page_focus = FALSE;
}

ACTION(act_terminal)
{
	App *app = user_data;
	const gchar *argv[2] = { g_getenv("SHELL"), NULL };
	g_autoptr(GError) error = NULL;
	gint status = 0;

	if (argv[0] == NULL || *argv[0] == '\0')
		argv[0] = "sh";
	if (!term_suspend(app, argv, &status, &error))
		app_message(app, "%s", error->message);
}

/* ---- another ai-tui beside or instead of this one, in tmux ---- */

typedef struct
{
	gchar *socket;
	gchar *verb[4];
	gchar *id;
	gchar *directory;
} TmuxOpen;

static void
tmux_open_free(gpointer data)
{
	TmuxOpen *job = data;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(job->verb); i++)
		g_free(job->verb[i]);
	g_free(job->socket);
	g_free(job->id);
	g_free(job->directory);
	g_free(job);
}

static void
tmux_open_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	TmuxOpen *job = data;
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autoptr(GPtrArray) args = g_ptr_array_new();
	g_autofree gchar *out = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(job->verb) && job->verb[i] != NULL; i++)
		g_ptr_array_add(args, job->verb[i]);
	g_ptr_array_add(args, "-c");
	g_ptr_array_add(args, job->directory);
	g_ptr_array_add(args, self != NULL ? self : "ai-tui");
	g_ptr_array_add(args, "--no-dashboard");
	g_ptr_array_add(args, "--thread");
	g_ptr_array_add(args, job->id);
	g_ptr_array_add(args, NULL);
	out = work_tmux(job->socket, (const gchar * const *)args->pdata);
	if (out != NULL)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "tmux would not open it");
}

static void
on_tmux_opened(GObject *source, GAsyncResult *result, gpointer user_data)
{
	App *app = user_data;
	g_autoptr(GError) error = NULL;

	app->busy_work--;
	if (!g_task_propagate_boolean(G_TASK(result), &error) && app->running)
		app_message(app, "%s", error->message);
}

static void
tmux_open(App *app, const gchar *verb, const gchar *option, const gchar *id)
{
	TmuxOpen *job = g_new0(TmuxOpen, 1);
	g_autoptr(GTask) task = g_task_new(NULL, NULL, on_tmux_opened, app);

	job->socket = g_strdup(app->tmux_socket);
	job->verb[0] = g_strdup(verb);
	job->verb[1] = g_strdup(option);
	job->id = g_strdup(id);
	job->directory = g_strdup(ai_conversation_get_working_directory(app->s->conversation));
	app->busy_work++;
	g_task_set_task_data(task, job, tmux_open_free);
	g_task_run_in_thread(task, tmux_open_thread);
}

static void on_split_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data);

static void
split_with(App *app, const gchar *option, const gchar *words)
{
	const gchar *id = words != NULL ? find_session_id(app, words) : NULL;

	if (session_find(app, id) != NULL)
	{
		app_message(app, "That session is open here already; pop-out moves one to a window of its own");
		return;
	}
	if (id != NULL)
	{
		tmux_open(app, "split-window", option, id);
		return;
	}
	g_object_set_data_full(G_OBJECT(app->minibuffer), "ai-tui-split", g_strdup(option), g_free);
	{
		GList *list = session_candidates(app, NULL, FALSE, FALSE);

		ai_minibuffer_read(app->minibuffer, "split", "Show beside this one:", NULL, list, TRUE, on_split_chosen, app, NULL);
		free_candidates(list);
	}
}

static void
on_split_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	g_autofree gchar *option = g_strdup(g_object_get_data(G_OBJECT(app->minibuffer), "ai-tui-split"));

	if (value != NULL)
		split_with(app, option, value);
}

ACTION(act_split_right) { split_with(user_data, "-h", argument); }
ACTION(act_split_below) { split_with(user_data, "-v", argument); }

ACTION(act_pop_out)
{
	App *app = user_data;
	g_autofree gchar *id = g_strdup(app->s->id);

	if (app->sessions->len < 2)
	{
		app_message(app, "This is the only session here");
		return;
	}
	/* Given up here first: nobody runs one conversation twice. */
	app->pop_out = g_steal_pointer(&id);
	session_close_by_person(app, app->s);
}

/* ================================================================
 * Help and leaving
 * ================================================================ */

ACTION(act_help)
{
	App *app = user_data;

	completion_close(app->s);
	app->s->completion_dismissed = TRUE;
	show_help(app->s);
	app->s->follow = TRUE;
}

ACTION(act_reload)
{
	App *app = user_data;

	ai_resource_registry_scan(app->s->registry);
	say(app->s, "Rescanned.");
}

ACTION(act_update) { tui_update_command(user_data, argument); }
ACTION(act_expand) { show_expansion(((App *)user_data)->s, argument); }
ACTION(act_todos) { show_todos(((App *)user_data)->s); }

ACTION(act_usage)
{
	App *app = user_data;
	g_autofree gchar *details = ai_context_meter_dup_details(ai_conversation_get_context_meter(app->s->conversation));
	gint64 input = 0, output = 0, cost = -1;
	guint unpriced = 0, turns = ai_thread_get_usage(app->s->thread, &input, &output, NULL, NULL, &cost, &unpriced);

	say(app->s, "%s\nThis conversation: %u turns, %" G_GINT64_FORMAT " in, %" G_GINT64_FORMAT " out.",
		details != NULL ? details : "", turns, input, output);
}

ACTION(act_quit) { app_quit(user_data); }

/*
 * Ctrl+G and what it cancels, nearest first.  The library has closed the
 * prompt and the half-typed sequence already.  A running turn is last: a
 * C-g that closes a page must not also stop an hour's work.
 */
ACTION(act_keyboard_quit)
{
	App *app = user_data;
	Session *s = app->s;

	if (dictation_cancel(app))
		return;
	if (reading_stop(app))
		;
	else if (s->queue_edit >= 0)
		queue_edit_done(s, FALSE);
	else if (app->page_focus)
		page_close(app, page_top(app)->page);
	else if (s->candidates != NULL)
	{
		s->completion_dismissed = TRUE;
		completion_close(s);
	}
	else if (app->ask_focus)
		app->ask_focus = FALSE;
	else if (s->selected >= 0 || app->sel_anchor_row >= 0 || app->search != NULL)
		act_select_none(actions, NULL, user_data);
	else if (app_is_busy(s) || s->decision_pending)
	{
		session_stop(s);
		app_message(app, "Stopping the turn");
		return;
	}
	app_message(app, "Quit");
	app_schedule_redraw(app);
}

/* A link that ai-gui opens as a draft, and that is somebody else's text
 * there: of the selected prompt, the draft, or the last prompt.  The
 * directory is not in it, since it is this machine's. */
ACTION(act_copy_prompt_link)
{
	App *app = user_data;
	AiTranscript *transcript = shown_transcript(app);
	GObject *provider = ai_conversation_get_provider(app->s->conversation);
	g_autoptr(GString) link = g_string_new("ai-glib://new");
	g_autofree gchar *name = ai_provider_factory_dup_name(provider);
	g_autofree gchar *prompt = NULL;
	guint i;

	if (app->s->selected < 0 && app->s->draft.text->len > 0)
		prompt = g_strdup(app->s->draft.text->str);
	/* The prompt of the turn that is selected. */
	for (i = app->s->selected >= 0 ? (guint)app->s->selected + 1 : ai_transcript_get_n_blocks(transcript); prompt == NULL && i > 0; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i - 1);

		if (!AI_IS_VIEW_TURN_BLOCK(block))
			continue;
		prompt = prompt_with_pictures(block);
		if (prompt == NULL)
			prompt = g_strdup(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
	}
	if (prompt == NULL || *prompt == '\0')
	{
		app_message(app, "There is no prompt to link to");
		return;
	}
	{
		const gchar *const parts[][2] = { { "prompt", prompt }, { "provider", name }, { "model", current_model_id(provider) } };

		for (i = 0; i < G_N_ELEMENTS(parts); i++)
		{
			g_autofree gchar *escaped = parts[i][1] != NULL ? g_uri_escape_string(parts[i][1], NULL, FALSE) : NULL;

			if (escaped != NULL && *escaped != '\0')
				g_string_append_printf(link, "%c%s=%s", i == 0 ? '?' : '&', parts[i][0], escaped);
		}
	}
	app_copy(app, link->str, "a link that opens this prompt as a draft in ai-gui");
}

/* ================================================================
 * The table
 * ================================================================ */

static const struct
{
	const gchar  *name;
	AiActionFunc  func;
} HANDLERS[] = {
	{ "keyboard-quit", act_keyboard_quit }, { "help", act_help }, { "commands", act_commands }, { "reload", act_reload },
	{ "update", act_update }, { "quit", act_quit },

	{ "switch-session", act_switch_session }, { "next-waiting", act_next_waiting }, { "new-session", act_new_session },
	{ "new-session-worktree", act_new_worktree }, { "next-session", act_next_session },
	{ "previous-session", act_previous_session }, { "close-session", act_close_session }, { "rename-session", act_rename },
	{ "pin-session", act_pin }, { "snooze-session", act_snooze }, { "settle-session", act_settle },
	{ "archive-session", act_archive }, { "fork-session", act_fork }, { "clear-session", act_clear },
	{ "reset-session", act_reset }, { "export", act_export }, { "save-transcript", act_save }, { "dashboard", act_dashboard },

	{ "switch-project", act_switch_project }, { "open-project", act_open_project }, { "change-directory", act_cwd },
	{ "linked-items", act_links }, { "link-issue", act_link }, { "link-pr", act_link }, { "work-on-issue", act_work },

	{ "search-transcript", act_search }, { "search-next", act_search_next }, { "search-previous", act_search_previous },
	{ "search-sessions", act_search_sessions },

	{ "select-next", act_select_next }, { "select-previous", act_select_previous }, { "select-first", act_select_first },
	{ "select-last", act_select_last }, { "select-none", act_select_none }, { "next-turn", act_next_turn },
	{ "previous-turn", act_previous_turn }, { "goto-turn", act_goto_turn }, { "follow-latest", act_follow },
	{ "scroll-half-down", act_half_down }, { "scroll-half-up", act_half_up }, { "scroll-line-down", act_line_down },
	{ "scroll-line-up", act_line_up }, { "toggle-block", act_toggle_block }, { "block-actions", act_block_actions },
	{ "copy-prompt-link", act_copy_prompt_link }, { "copy-block", act_copy_block }, { "copy-code", act_copy_code }, { "copy-selection", act_copy_selection },
	{ "quote-block", act_quote }, { "read-aloud", act_read_aloud }, { "dictate", act_dictate }, { "expand", act_expand }, { "todos", act_todos },

	{ "send", act_send }, { "queue-message", act_queue }, { "steer", act_steer }, { "stop", act_stop }, { "retry", act_retry },
	{ "edit-from-here", act_edit_from_here }, { "rewind-files", act_rewind_files }, { "side-question", act_side_question },
	{ "edit-queue", act_edit_queue }, { "decide", act_decide },

	{ "approve", act_approve }, { "approve-always", act_approve_always }, { "deny", act_deny },
	{ "answer-question", act_answer }, { "review-plan", act_review_plan },

	{ "focus-composer", act_focus_composer }, { "edit-in-editor", act_editor }, { "clear-draft", act_clear_draft },
	{ "stash-draft", act_stash }, { "pop-stash", act_pop_stash }, { "find-file", act_find_file },
	{ "attach-clipboard", act_attach_clipboard },

	{ "switch-model", act_model }, { "switch-provider", act_provider }, { "switch-effort", act_effort },
	{ "permission-mode", act_mode }, { "cycle-permission-mode", act_cycle_mode }, { "plan-mode", act_plan },
	{ "tools", act_tools }, { "mcp-servers", act_mcp },

	{ "agents", act_agents }, { "message-agent", act_message_agent }, { "kill-agent", act_kill },
	{ "agent-profiles", act_profiles }, { "skills", act_skills }, { "loops", act_loops }, { "goals", act_goals },
	{ "resume-at-reset", act_resume_at_reset },

	{ "context", act_context }, { "compact", act_compact }, { "usage", act_usage },

	{ "split-right", act_split_right }, { "split-below", act_split_below }, { "pop-out", act_pop_out },
	{ "other-pane", act_other_pane }, { "close-pane", act_close_pane }, { "close-other-panes", act_close_others },
	{ "terminal", act_terminal }, { "toggle-sidebar", act_sidebar }, { "toggle-panel", act_panel },
	{ "themes", act_themes }, { "next-theme", act_next_theme }, { "preferences", act_preferences }
};

/* Actions a terminal has no use for, or that are not built, and why. */
static const struct
{
	const gchar *name;
	const gchar *why;
} NOT_HERE[] = {
	{ "attach-window-capture", "a terminal cannot picture another window" }
};

/*
 * The pages.  A key or the palette opens one; the same action typed as a
 * slash command goes into the transcript, as it always did, where there is
 * a form of it in words.
 */
typedef struct
{
	App          *app;
	const gchar  *id;         /* of the page */
	gchar        *argument;   /* what it is opened with, before the action's own */
	AiActionFunc  words;
} PageAction;

static void
page_action_free(gpointer data)
{
	PageAction *page = data;

	g_free(page->argument);
	g_free(page);
}

ACTION(act_page)
{
	PageAction *page = user_data;
	App *app = page->app;
	g_autofree gchar *whole = page->argument == NULL ? g_strdup(argument)
		: argument == NULL || *argument == '\0' ? g_strdup(page->argument) : g_strconcat(page->argument, " ", argument, NULL);

	if (page->words != NULL && (app->dump_loop != NULL || app->from_slash))
		page->words(actions, argument, app);
	else if (app->dump_loop != NULL)
		say(app->s, "/%s needs an interactive session.", page->id);
	else
		page_open(app, page->id, whole);
}

/* The turn of the selected block, or the latest. */
ACTION(act_diff_turn)
{
	App *app = user_data;
	Session *s = app->s;
	g_autofree gchar *which = NULL;
	gint turn = argument != NULL && g_ascii_isdigit(*argument) ? count_of(argument) : -1;

	if (turn < 0 && s->selected >= 0)
		turn = session_turn_number(s, (guint)s->selected);
	which = turn > 0 ? g_strdup_printf("turn %d", turn) : g_strdup("turn");
	page_open(app, "diff", which);
}

static void
on_commit_chosen(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	g_autofree gchar *which = value != NULL && *value != '\0' ? g_strconcat("commit ", value, NULL) : NULL;

	if (which != NULL)
		page_open(user_data, "diff", which);
}

static void
on_commits_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	App *app = s->app;
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;
	GList *list = NULL;
	guint i;

	app->busy_work--;
	if (!g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, NULL, NULL) || out == NULL || *out == '\0')
	{
		if (!s->closing)
			app_message(app, "There are no commits here");
		session_unref(s);
		return;
	}
	lines = g_strsplit(out, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_auto(GStrv) parts = g_strsplit(lines[i], "\t", 3);

		if (g_strv_length(parts) == 3)
			list = add_candidate(list, AI_CANDIDATE_PLAIN, parts[2], parts[1], parts[0]);
	}
	if (!s->closing && s == app->s && app->running)
		ai_minibuffer_read(app->minibuffer, "diff-commits", "Commit:", NULL, list, FALSE, on_commit_chosen, app, NULL);
	free_candidates(list);
	session_unref(s);
}

ACTION(act_diff_commits)
{
	App *app = user_data;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;

	if (argument != NULL && *argument != '\0')
	{
		on_commit_chosen(argument, NULL, app);
		return;
	}
	child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error,
		"git", "-C", ai_conversation_get_working_directory(app->s->conversation), "log", "-100", "--format=%h%x09%cr%x09%s", NULL);
	if (child == NULL)
	{
		app_message(app, "%s", error->message);
		return;
	}
	app->busy_work++;
	g_subprocess_communicate_utf8_async(child, NULL, app->cancel, on_commits_read, session_ref(app->s));
}

/* Without a selection the checkpoints are a page; with one, or a number,
 * the plan for that turn is shown and asked about at once. */
ACTION(act_rewind)
{
	App *app = user_data;

	if (argument == NULL && app->s->selected < 0 && !app->from_slash && app->dump_loop == NULL)
		page_open(app, "checkpoints", NULL);
	else
		act_rewind_files(actions, argument, user_data);
}

/* Actions that are a page seen from one side. */
static const struct
{
	const gchar *action;
	const gchar *page;
	const gchar *argument;
} PAGE_SIDES[] = {
	{ "diff-uncommitted", "diff", "uncommitted" }, { "diff-branch", "diff", "branch" },
	{ "comment-on-diff", "diff", NULL }, { "git-push", "changes", NULL }, { "create-pr", "changes", NULL },
	{ "merge-pr", "pr", NULL }, { "worktree-clean", "worktrees", "clean" }
};

static void
register_page(App *app, const gchar *action, const gchar *id, const gchar *argument)
{
	PageAction *page = g_new0(PageAction, 1);
	guint i;

	page->app = app;
	page->id = id;
	page->argument = g_strdup(argument);
	for (i = 0; i < G_N_ELEMENTS(HANDLERS); i++)
		if (g_str_equal(HANDLERS[i].name, action))
			page->words = HANDLERS[i].func;
	ai_actions_register(app->actions, action, NULL, NULL, act_page, page, page_action_free);
}

/* Why an action cannot be done now, or NULL.  Looks at memory only. */
static gchar *
why_not(AiActions *actions, const gchar *name, gpointer user_data)
{
	App *app = user_data;
	Session *s = app->s;

	if (s == NULL)
		return NULL;
	if (s->watching && needs_claim(name))
		return g_strdup(s->holder != NULL ? "Somebody has this session open elsewhere" : "Take it over first: take-over-session");
	if (g_str_equal(name, "take-over-session") && !s->watching)
		return g_strdup("It is run from here already");
	if (app_is_busy(s) && waits_for_turn(name) && !g_str_equal(name, "context"))
		return g_strdup("A turn is running");
	if ((g_str_equal(name, "split-right") || g_str_equal(name, "split-below") || g_str_equal(name, "pop-out")) &&
	    app->tmux_socket == NULL)
		return g_strdup("Needs tmux");
	if (g_str_equal(name, "dictate") || g_str_equal(name, "read-aloud"))
	{
		g_autofree gchar *url = *name == 'd' ? voice_dup_listener(app) : voice_dup_speaker(app);

		if (url == NULL)
			return g_strdup_printf("Needs voice.%s in config.yaml", *name == 'd' ? "stt_url" : "tts_url");
	}
	if (g_str_equal(name, "stop") && !app_is_busy(s) && !s->decision_pending)
		return g_strdup("Nothing is running");
	if ((g_str_equal(name, "approve") || g_str_equal(name, "approve-always") || g_str_equal(name, "deny")) &&
	    asks_front(app, s) == NULL)
		return g_strdup("Nothing is waiting");
	if (g_str_equal(name, "pop-stash") && ai_thread_get_n_stashes(s->thread) == 0)
		return g_strdup("Nothing is stashed");
	if (g_str_equal(name, "undo-compaction") && !ai_conversation_can_undo_compaction(s->conversation))
		return g_strdup("Nothing was compacted");
	return NULL;
}

static void
actions_init(App *app)
{
	const AiTuiPageClass * const *page;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(HANDLERS); i++)
		ai_actions_register(app->actions, HANDLERS[i].name, NULL, NULL, HANDLERS[i].func, app, NULL);
	ai_actions_register(app->actions, "undo-session", "Take the last pin, snooze, settle or archive back", "Sessions",
		act_undo_session, app, NULL);
	ai_actions_register(app->actions, "undo-compaction", "Bring the compacted history back", "Context",
		act_undo_compaction, app, NULL);
	ai_actions_register(app->actions, "setup", "Answer the first questions again: provider, model, access, keys, theme", "Window",
		act_setup, app, NULL);
	ai_actions_register(app->actions, "take-over-session", "Stop the background process of this session and go on here", "Sessions",
		act_take_over, app, NULL);
	for (page = ai_tui_page_list(); *page != NULL; page++)
	{
		g_auto(GStrv) names = (*page)->action != NULL ? g_strsplit((*page)->action, "|", -1) : NULL;

		for (i = 0; names != NULL && names[i] != NULL; i++)
			register_page(app, names[i], (*page)->id, NULL);
	}
	register_page(app, "goals", "loops", NULL);
	for (i = 0; i < G_N_ELEMENTS(PAGE_SIDES); i++)
		register_page(app, PAGE_SIDES[i].action, PAGE_SIDES[i].page, PAGE_SIDES[i].argument);
	ai_actions_register(app->actions, "diff-turn", NULL, NULL, act_diff_turn, app, NULL);
	ai_actions_register(app->actions, "diff-commits", NULL, NULL, act_diff_commits, app, NULL);
	ai_actions_register(app->actions, "rewind-files", NULL, NULL, act_rewind, app, NULL);
	ai_actions_set_enabled_func(app->actions, why_not, app, NULL);
}

/* --list-keys: every action, its keys in the profile in force, what it
 * does; and those that are not here, with the reason. */
static void
print_keys(App *app)
{
	g_auto(GStrv) names = ai_action_list_names();
	g_auto(GStrv) missing = ai_actions_dup_missing(app->actions);
	const gchar *group = NULL;
	guint i, j;

	g_print("Profile: %s\n", ai_keymap_profile_to_string(ai_keymap_get_profile(app->keymap)));
	for (i = 0; names[i] != NULL; i++)
	{
		g_auto(GStrv) keys = ai_keymap_dup_keys(app->keymap, names[i]);
		g_autofree gchar *all = g_strjoinv(", ", keys);

		if (!ai_actions_has(app->actions, names[i]))
			continue;
		if (g_strcmp0(group, ai_action_get_group(names[i])) != 0)
		{
			group = ai_action_get_group(names[i]);
			g_print("\n%s\n", group);
		}
		g_print("  %-24s %-28s %s\n", names[i], all, ai_action_get_description(names[i]));
	}
	if (missing[0] != NULL)
		g_print("\nNot in ai-tui\n");
	for (i = 0; missing[i] != NULL; i++)
	{
		const gchar *why = "not built yet";

		for (j = 0; j < G_N_ELEMENTS(NOT_HERE); j++)
			if (g_str_equal(NOT_HERE[j].name, missing[i]))
				why = NOT_HERE[j].why;
		g_print("  %-24s %s\n", missing[i], why);
	}
}

/* A built-in the input pipeline or a loop resolved: the same function. */
static void
handle_builtin(Session *s, const gchar *name, const gchar *arguments)
{
	App *app = s->app;
	Session *shown = app->s;
	g_autofree gchar *line = g_strdup_printf("/%s%s%s", name, arguments != NULL && *arguments != '\0' ? " " : "",
		arguments != NULL ? arguments : "");

	/* An action works on the session on screen; this one's is @s. */
	app->s = s;
	app->from_slash = TRUE;
	if (!ai_actions_run_slash(app->actions, line))
		say(s, "/%s is not implemented here.", name);
	app->from_slash = FALSE;
	if (app->s == s)
		app->s = shown;
	app_schedule_redraw(app);
}
