/*
 * ai-tui-keys.h - Who a key, a click or a paste belongs to
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * In order: an open prompt; a half-typed sequence; Ctrl+C where it
 * interrupts; the dashboard; the page; the card that asks; the menu over
 * the draft; the keymap; the draft.  Each says whether the key was its
 * own, and nobody further down sees one that was.
 */

#pragma once

#include "ai-tui-app.h"

/* How long after a key burst an ESC is the Escape key. */
#define ESCAPE_SETTLE_MS (30)

/* Two presses that belong together, and not one now and one a minute ago. */
#define INTERRUPT_WINDOW_MS (1500)

#define DOUBLE_CLICK_US (400 * G_TIME_SPAN_MILLISECOND)

/* ================================================================
 * Leaving, and Ctrl+C
 * ================================================================ */

static void
app_quit(App *app)
{
	app->running = FALSE;
	/* Under --dump the loop is the caller's, which quits it when the turn
	 * is accounted for. */
	if (app->dump_loop == NULL && app->loop != NULL)
		g_main_loop_quit(app->loop);
}

static gboolean
on_interrupt_expired(gpointer user_data)
{
	App *app = user_data;

	app->interrupt_id = 0;
	g_clear_pointer(&app->dropped, g_free);
	app_schedule_redraw(app);
	return G_SOURCE_REMOVE;
}

static void
interrupt_disarm(App *app)
{
	if (app->interrupt_id != 0)
		g_source_remove(app->interrupt_id);
	app->interrupt_id = 0;
}

static void
interrupt_arm(App *app)
{
	interrupt_disarm(app);
	app->interrupt_id = g_timeout_add(INTERRUPT_WINDOW_MS, on_interrupt_expired, app);
}

/*
 * Ctrl+C in the none and vim profiles: whatever there is to interrupt, the
 * nearest first.  Every step short of the last can be taken back, which is
 * the point: the key somebody reaches for to stop a runaway answer is not
 * also the one that ends the session.
 */
static void
handle_interrupt(App *app)
{
	Session *s = app->s;
	guint queued = ai_prompt_queue_get_length(s->queue);

	app_schedule_redraw(app);
	if (ai_minibuffer_get_state(app->minibuffer) == AI_MINIBUFFER_PROMPT)
		ai_minibuffer_cancel(app->minibuffer);
	else if (dictation_cancel(app) || reading_stop(app))
		;
	else if (s->queue_edit >= 0)
		queue_edit_done(s, FALSE);
	else if (app->page_focus && page_top(app) != NULL)
		page_close(app, page_top(app)->page);
	else if (s->decision_pending && !app_is_busy(s))
		g_cancellable_cancel(s->decision_cancel);
	else if (s->attaching && s->attach_cancel != NULL)
		g_cancellable_cancel(s->attach_cancel);
	else if (app_is_busy(s))
	{
		/* A question that is open goes with the turn that asked it. */
		session_stop(s);
		interrupt_disarm(app);
	}
	else if (s->candidates != NULL)
	{
		completion_close(s);
		interrupt_disarm(app);
	}
	else if (s->draft.text->len > 0 || s->attachments != NULL)
	{
		g_free(app->dropped);
		app->dropped = g_strdup(s->draft.text->str);
		ai_tui_composer_key(&s->draft, "C-u");
		g_clear_list(&s->attachments, g_object_unref);
		composer_changed(s);
		interrupt_arm(app);
	}
	else if (queued > 0)
	{
		ai_prompt_queue_clear(s->queue);
		session_queue_changed(s);
		app_message(app, "Dropped %u queued prompt%s", queued, queued == 1 ? "" : "s");
		interrupt_arm(app);
	}
	else if (app->interrupt_id != 0)
	{
		interrupt_disarm(app);
		/* ^C ^C is leaving, not throwing away what was being written. */
		if (app->dropped != NULL && ai_tui_composer_is_blank(&s->draft))
			ai_tui_composer_set(&s->draft, app->dropped);
		app_quit(app);
	}
	else
		interrupt_arm(app);
}

/* "kill -INT": one interrupt, whatever Ctrl+C is in this profile. */
static gboolean
on_sigint(gpointer user_data)
{
	handle_interrupt(user_data);
	return ((App *)user_data)->running ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

/* Termination goes through the ordinary way out: the terminal is given
 * back, threads are written, herdr and the registry hear of it. */
static gboolean
on_shutdown(gpointer data)
{
	App *app = data;

	app->running = FALSE;
	if (app->s != NULL)
		session_stop(app->s);
	if (app->loop != NULL)
		g_main_loop_quit(app->loop);
	return G_SOURCE_CONTINUE;
}

/* ================================================================
 * The draft in an editor
 * ================================================================ */

/*
 * $VISUAL before $EDITOR: VISUAL is the full-screen one, which this needs.
 * Read as a command line, since both often have arguments.
 */
static gchar **
resolve_editor(GError **error)
{
	const gchar *spec = g_getenv("VISUAL");
	gchar **argv = NULL;

	if (spec == NULL || spec[0] == '\0')
		spec = g_getenv("EDITOR");
	if (spec == NULL || spec[0] == '\0')
		spec = "vi";
	return g_shell_parse_argv(spec, NULL, &argv, error) ? argv : NULL;
}

static void
edit_in_editor(App *app)
{
	Session *s = app->s;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) editor = resolve_editor(&error);
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autofree gchar *path = NULL;
	g_autofree gchar *edited = NULL;
	gsize length = 0;
	gint fd, status = 0;
	guint i;

	if (editor == NULL)
	{
		say(s, "Cannot read $VISUAL/$EDITOR: %s", error->message);
		return;
	}
	/* .md: an editor's prose mode beats C indentation for something that
	 * goes to a model. */
	fd = g_file_open_tmp("ai-tui-prompt-XXXXXX.md", &path, &error);
	if (fd < 0)
	{
		say(s, "Cannot make a temporary file: %s", error->message);
		return;
	}
	close(fd);
	if (!g_file_set_contents(path, s->draft.text->str, (gssize)s->draft.text->len, &error))
	{
		say(s, "Cannot write %s: %s", path, error->message);
		g_unlink(path);
		return;
	}
	for (i = 0; editor[i] != NULL; i++)
		g_ptr_array_add(argv, editor[i]);
	g_ptr_array_add(argv, path);
	g_ptr_array_add(argv, NULL);
	if (!term_suspend(app, (const gchar * const *)argv->pdata, &status, &error))
		say(s, "Cannot run %s: %s", editor[0], error->message);
	/* Leaving an editor with an error is how somebody says they changed
	 * their mind; what is in the file may be half of a thought. */
	else if (!g_spawn_check_wait_status(status, NULL))
		say(s, "%s exited without saving; the prompt is unchanged.", editor[0]);
	else if (!g_file_get_contents(path, &edited, &length, &error))
		say(s, "Cannot read %s back: %s", path, error->message);
	else if (!g_utf8_validate(edited, (gssize)length, NULL))
		say(s, "Editor returned invalid UTF-8; draft preserved.");
	else
	{
		/* One newline at the end is the editor's, not the person's. */
		if (length > 0 && edited[length - 1] == '\n')
			edited[--length] = '\0';
		ai_tui_composer_set(&s->draft, edited);
		composer_changed(s);
	}
	g_unlink(path);
	s->completion_dismissed = FALSE;
	app_schedule_redraw(app);
}

/* ================================================================
 * The draft's keys
 * ================================================================ */

/* Something was typed: the menu follows the line, a card waits. */
static void
draft_edited(Session *s)
{
	Ask *ask = asks_front(s->app, s);

	s->completion_dismissed = FALSE;
	completion_refresh(s);
	if (ask != NULL)
		ai_tui_ask_disturb(ask->ask, g_get_monotonic_time());
	composer_changed(s);
}

static void
take_suggestion(Session *s)
{
	ai_tui_composer_set(&s->draft, s->draft.suggestion);
	g_clear_pointer(&s->draft.suggestion, g_free);
	composer_changed(s);
}

/* Escape, with nothing more particular to cancel. */
static void
draft_escape(App *app)
{
	Session *s = app->s;
	gboolean menu = s->candidates != NULL;

	s->completion_dismissed = TRUE;
	completion_close(s);
	if (menu || dictation_cancel(app) || reading_stop(app))
		return;
	if (s->queue_edit >= 0)
		queue_edit_done(s, FALSE);
	else if (s->selected >= 0 || app->search != NULL || app->sel_anchor_row >= 0)
	{
		s->selected = -1;
		app->sel_anchor_row = -1;
		g_clear_pointer(&app->search, g_free);
	}
	else if (ai_keymap_is_modal(app->keymap))
	{
		app->normal = TRUE;
		app_message(app, "-- NORMAL --");
	}
	else if (s->draft.text->len == 0)
	{
		/* It also stops a self-paced /loop that is waiting. */
		g_autofree gchar *notice = ai_loop_schedule_stop_waiting(ai_loop_runner_get_schedule(s->loops));

		if (notice != NULL)
		{
			say(s, "%s", notice);
			loop_save(s);
		}
	}
}

/* Keys for the selected block, in profiles without a normal state; only
 * ones that type nothing, so that a letter goes on being a letter. */
static gboolean
selection_key(App *app, const gchar *key)
{
	static const struct { const gchar *key; const gchar *action; } KEYS[] = {
		{ "Up", "select-previous" }, { "Down", "select-next" }, { "RET", "block-actions" }, { "TAB", "toggle-block" },
		{ "Home", "select-first" }, { "End", "select-last" }
	};
	guint i;

	if (app->s->selected < 0 || app->s->draft.text->len > 0)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(KEYS); i++)
		if (g_str_equal(KEYS[i].key, key))
		{
			app->by_arrow = TRUE;
			ai_actions_run(app->actions, KEYS[i].action);
			app->by_arrow = FALSE;
			return TRUE;
		}
	return FALSE;
}

static void
draft_key(App *app, const AiTuiEvent *event)
{
	Session *s = app->s;
	const gchar *key = event->name;

	if (g_str_equal(key, "RET") || g_str_equal(key, "C-RET"))
	{
		/* A complete command goes at the first Enter; a part of a name or
		 * of a path is completed by it. */
		if (s->candidates != NULL && !completion_is_exact_command(s))
		{
			completion_accept(s);
			composer_changed(s);
			return;
		}
		completion_close(s);
		session_submit(s, g_str_equal(key, "C-RET"));
	}
	else if (g_str_equal(key, "TAB"))
	{
		if (s->draft.text->len == 0 && s->draft.suggestion != NULL && *s->draft.suggestion != '\0')
			take_suggestion(s);
		else
		{
			gboolean had = s->candidates != NULL;

			completion_advance(s);
			/* Nothing to complete during a turn: the other way to send. */
			if (!had && s->candidates == NULL && app_is_busy(s) && s->draft.text->len > 0)
				session_submit(s, TRUE);
			else
				composer_changed(s);
		}
	}
	else if (g_str_equal(key, "ESC"))
		draft_escape(app);
	else if ((g_str_equal(key, "Up") && completion_select(s, -1)) || (g_str_equal(key, "Down") && completion_select(s, 1)) ||
	         (g_str_equal(key, "Page_Up") && completion_select(s, -MENU_MAX_ROWS)) ||
	         (g_str_equal(key, "Page_Down") && completion_select(s, MENU_MAX_ROWS)))
		;
	else if (g_str_equal(key, "Page_Up"))
		scroll_transcript(app, -MAX(1, app->transcript.h / 2));
	else if (g_str_equal(key, "Page_Down"))
		scroll_transcript(app, MAX(1, app->transcript.h / 2));
	else if (g_str_equal(key, "Right") && s->draft.text->len == 0 && s->draft.suggestion != NULL && *s->draft.suggestion != '\0')
		take_suggestion(s);
	else if (g_str_equal(key, "C-d") && s->draft.text->len == 0)
	{
		if (s->attachments == NULL && !s->attaching && ai_prompt_queue_get_length(s->queue) == 0)
			app_quit(app);
	}
	else if (event->ch != 0)
	{
		gchar utf8[8] = { 0 };

		g_unichar_to_utf8(event->ch, utf8);
		s->selected = -1;
		ai_tui_composer_insert(&s->draft, utf8);
		draft_edited(s);
	}
	else if (ai_tui_composer_key(&s->draft, key))
	{
		/* What is yanked is text, and opens no menu over itself. */
		if (g_str_equal(key, "C-y"))
		{
			s->completion_dismissed = TRUE;
			completion_close(s);
			composer_changed(s);
		}
		else
			draft_edited(s);
	}
}

/* ================================================================
 * A key
 * ================================================================ */

static void
app_key(App *app, const AiTuiEvent *event)
{
	Session *s = app->s;
	const gchar *key = event->name;
	gint64 now = g_get_monotonic_time();
	gboolean modal = ai_keymap_is_modal(app->keymap);
	gboolean pending = ai_keymap_get_pending(app->keymap) != NULL;
	Ask *ask;

	app_schedule_redraw(app);
	if (g_str_equal(key, "C-z"))
	{
		term_stop(app);
		return;
	}
	if (app->tiny)
	{
		/* Nothing is edited or sent that cannot be seen. */
		if (g_str_equal(key, "C-c") || g_str_equal(key, "C-g"))
			handle_interrupt(app);
		else if (g_str_equal(key, "C-d") && s->draft.text->len == 0)
			app_quit(app);
		return;
	}
	if (ai_minibuffer_get_state(app->minibuffer) == AI_MINIBUFFER_PROMPT)
	{
		if (g_str_equal(key, "C-y") && s->draft.killed != NULL)
			ai_minibuffer_insert(app->minibuffer, s->draft.killed);
		else if (g_str_equal(key, "C-c") && ctrl_c_interrupts(app))
			ai_minibuffer_cancel(app->minibuffer);
		else
			ai_actions_handle_key(app->actions, key, TRUE);
		return;
	}
	if (pending)
	{
		ai_actions_handle_key(app->actions, key, !(app->normal || app->page_focus || app->ask_focus) || !modal);
		return;
	}
	if (g_str_equal(key, "C-c") && ctrl_c_interrupts(app))
	{
		handle_interrupt(app);
		return;
	}
	/* The next linked issue or pull request, in the browser. */
	if (g_str_equal(key, "C-]"))
	{
		g_auto(GStrv) links = ai_work_session_dup_links(s->work);

		if (links[0] != NULL)
			work_open_url(app, links[s->work_link++ % g_strv_length(links)]);
		else
			app_message(app, "Nothing is linked here");
		return;
	}
	if (app->dashboard)
	{
		if (!work_key(app, key))
			ai_actions_handle_key(app->actions, key, !modal);
		return;
	}
	if (app->page_focus && page_top(app) != NULL)
	{
		/* The way to every command is open from a page too, and the leader
		 * key where there is one: paging has other keys. */
		const gchar *action = ai_keymap_lookup(app->keymap, modal ? AI_KEYMAP_STATE_NORMAL : AI_KEYMAP_STATE_GLOBAL, key);
		gboolean ours = g_strcmp0(action, "execute-command") == 0 || g_strcmp0(action, "command-line") == 0 ||
			(modal && g_str_equal(key, "SPC"));

		if (ours || !page_key(app, key))
			ai_actions_handle_key(app->actions, key, !modal);
		return;
	}
	ask = asks_front(app, s);
	if (app->ask_focus && ask != NULL)
	{
		AiTuiAskResult result;

		if (g_str_equal(key, "ESC"))
		{
			app->ask_focus = FALSE;
			return;
		}
		if (g_str_equal(key, "Page_Down") || g_str_equal(key, "Page_Up") || g_str_equal(key, "C-d") || g_str_equal(key, "C-u"))
		{
			gint step = (gint)MAX(1, app->ask_page - 1);

			ask->scrolled = TRUE;
			ask->scroll = (guint)MAX(0, (gint)ask->scroll + (key[strlen(key) - 1] == 'n' || g_str_equal(key, "C-d") ? step : -step));
			return;
		}
		if (g_str_equal(key, "o") && ai_tui_ask_get_interaction(ask->ask) != NULL &&
		    ai_interaction_get_url(ai_tui_ask_get_interaction(ask->ask)) != NULL)
		{
			work_open_url(app, ai_interaction_get_url(ai_tui_ask_get_interaction(ask->ask)));
			return;
		}
		ask->scrolled = ask->scrolled && !g_str_equal(key, "Up") && !g_str_equal(key, "Down");
		result = ai_tui_ask_key(ask->ask, key, now);
		if (result != AI_TUI_ASK_PASS)
		{
			ask_result(app, ask, result);
			return;
		}
		/* With nothing to choose, the arrows read the card. */
		if (g_str_equal(key, "Up") || g_str_equal(key, "Down") || g_str_equal(key, "j") || g_str_equal(key, "k"))
		{
			ask->scrolled = TRUE;
			ask->scroll = (guint)MAX(0, (gint)ask->scroll + (g_str_equal(key, "Down") || g_str_equal(key, "j") ? 1 : -1));
			return;
		}
		if (!ai_actions_handle_key(app->actions, key, !modal) && event->ch != 0)
			app_message(app, "The card has the keyboard; ESC goes back to the draft");
		return;
	}
	if (modal && app->normal)
	{
		if (!ai_actions_handle_key(app->actions, key, FALSE))
		{
			if (g_str_equal(key, "Down"))
				ai_actions_run(app->actions, "select-next");
			else if (g_str_equal(key, "Up"))
				ai_actions_run(app->actions, "select-previous");
			else if (g_str_equal(key, "Page_Down"))
				ai_actions_run(app->actions, "scroll-half-down");
			else if (g_str_equal(key, "Page_Up"))
				ai_actions_run(app->actions, "scroll-half-up");
		}
		return;
	}
	/* The open menu keeps the keys that work it. */
	if (s->candidates != NULL && (g_str_equal(key, "TAB") || g_str_equal(key, "RET") || g_str_equal(key, "ESC") ||
	    g_str_equal(key, "Up") || g_str_equal(key, "Down")))
	{
		draft_key(app, event);
		return;
	}
	if (selection_key(app, key))
		return;
	/* A word being typed during a question is the draft's, and keeps the
	 * question waiting. */
	if (ask != NULL && event->ch != 0)
		ai_tui_ask_disturb(ask->ask, now);
	if (!ai_actions_handle_key(app->actions, key, TRUE))
		draft_key(app, event);
}

static void
app_paste(App *app, const gchar *text)
{
	app_schedule_redraw(app);
	if (ai_minibuffer_get_state(app->minibuffer) == AI_MINIBUFFER_PROMPT)
	{
		g_autofree gchar *line = ai_tui_clean_line(text);

		ai_minibuffer_insert(app->minibuffer, g_strstrip(line));
		return;
	}
	/* Pasted text is never an answer, a command or a key. */
	if (app->tiny || app->dashboard || app->page_focus || app->ask_focus)
	{
		if (app->ask_focus)
			app_message(app, "Not pasted: the card has the keyboard");
		return;
	}
	app->normal = FALSE;
	session_paste(app->s, text);
}

/* ================================================================
 * The mouse
 * ================================================================ */

/* The run of text at column @col of @row that leads somewhere: a link's
 * address, or a path.  Which runs those are is the view layer's answer. */
static gchar *
target_at(const AiTuiScreenRow *row, gint col, gboolean *is_link)
{
	const gchar *text, *p;
	guint offset, from, to;
	AiStyleTag tag;
	const gchar *address;
	gint at = 0;

	if (row == NULL || row->kind != AI_TUI_ROW_TEXT)
		return NULL;
	text = ai_rendered_text_get_text(row->rendered);
	p = text + row->start;
	while (p < text + row->start + row->len && at + ai_tui_char_columns(g_utf8_get_char(p)) <= col)
	{
		at += ai_tui_char_columns(g_utf8_get_char(p));
		p = g_utf8_next_char(p);
	}
	offset = (guint)(p - text);
	if (offset >= row->start + row->len)
		return NULL;
	address = ai_rendered_text_get_link_at(row->rendered, offset);
	if (address != NULL)
	{
		*is_link = TRUE;
		return ai_tui_clean_line(address);
	}
	tag = ai_rendered_text_get_tag_at(row->rendered, offset);
	if (tag != AI_STYLE_TOOL_TARGET && tag != AI_STYLE_MENTION)
		return NULL;
	for (from = offset; from > row->start && ai_rendered_text_get_tag_at(row->rendered, from - 1) == tag; from--)
		;
	for (to = offset; to < row->start + row->len && ai_rendered_text_get_tag_at(row->rendered, to) == tag; to++)
		;
	*is_link = FALSE;
	{
		g_autofree gchar *run = g_strndup(text + from, to - from);

		return ai_tui_clean_line(g_strstrip(run)[0] == '@' ? run + 1 : run);
	}
}

/*
 * A tool's summary has the last part of a path only, and the call has all
 * of it: "PATH:LINE", where it says which lines it read.  The last call that
 * was about a file of this name is the one.
 */
static gchar *
call_path(AiViewBlock *block, const gchar *target)
{
	static const gchar * const KEYS[] = { "file_path", "path", "filePath", "target_file" };
	guint i, k;

	for (i = AI_IS_VIEW_TOOL_BLOCK(block) ? ai_view_tool_block_get_n_calls(AI_VIEW_TOOL_BLOCK(block)) : 0; i > 0; i--)
	{
		AiToolCall *call = ai_view_tool_block_get_call(AI_VIEW_TOOL_BLOCK(block), i - 1);
		AiToolUse *use = ai_tool_call_get_tool_use(call);
		gint line;

		if (use == NULL || g_strcmp0(ai_tool_call_get_target(call), target) != 0)
			continue;
		line = ai_tool_use_get_input_int(use, "offset", 0);
		for (k = 0; k < G_N_ELEMENTS(KEYS); k++)
		{
			const gchar *path = ai_tool_use_get_input_string(use, KEYS[k]);

			if (path == NULL || *path == '\0')
				continue;
			return line > 0 ? g_strdup_printf("%s:%d", path, line) : g_strdup(path);
		}
	}
	return NULL;
}

/* A path opens on the files page at its line, where "e" goes on to the
 * editor; one outside the session's directory opens in the editor, and an
 * address in the browser.  On a second click, after the first has said what
 * it is. */
static void
open_target(App *app, const gchar *target, gboolean is_link)
{
	g_autoptr(GError) error = NULL;

	if (is_link && (g_str_has_prefix(target, "http://") || g_str_has_prefix(target, "https://")))
	{
		work_open_url(app, target);
		app_message(app, "Opening %s", target);
		return;
	}
	{
		g_autofree gchar *path = resolve_command_path(app->s, g_str_has_prefix(target, "file://") ? target + 7 : target);
		g_auto(GStrv) editor = resolve_editor(&error);
		g_autoptr(GPtrArray) argv = g_ptr_array_new();
		const gchar *directory = ai_conversation_get_working_directory(app->s->conversation);
		gsize length = strlen(directory);
		guint64 line = 0;
		gint status = 0;
		guint i;

		/* "file.c:12", and "file.c:12:5" as compilers write it */
		for (i = 0; i < 2 && !g_file_test(path, G_FILE_TEST_EXISTS); i++)
		{
			gchar *colon = strrchr(path, ':');

			if (colon == NULL || !g_ascii_isdigit(colon[1]))
				break;
			line = g_ascii_strtoull(colon + 1, NULL, 10);
			*colon = '\0';
		}
		while (length > 1 && directory[length - 1] == '/')
			length--;
		if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		{
			app_message(app, "%s is not a file here", target);
			return;
		}
		if (strncmp(path, directory, length) == 0 && path[length] == '/')
		{
			g_autofree gchar *argument = g_strdup_printf("at=%" G_GUINT64_FORMAT " %s", line, path + length + 1);

			if (page_open(app, "files", argument))
				return;
		}
		for (i = 0; editor != NULL && editor[i] != NULL; i++)
			g_ptr_array_add(argv, editor[i]);
		g_ptr_array_add(argv, path);
		g_ptr_array_add(argv, NULL);
		if (editor == NULL || !term_suspend(app, (const gchar * const *)argv->pdata, &status, &error))
			app_message(app, "%s", error->message);
	}
}

/* The transcript cell under the pointer.  A drag that leaves the pane is
 * held at its edge, so the region can grow to the last row in view. */
static gboolean
mouse_to_cell(App *app, const AiTuiEvent *event, gint *row, gint *col)
{
	const Rect *r = &app->transcript;
	gint y = event->y, x = event->x;

	if (r->h <= 0 || app->preview_id != NULL)
		return FALSE;
	if (!rect_has(r, y, x))
	{
		if (!app->selecting)
			return FALSE;
		y = CLAMP(y, r->y, r->y + r->h - 1);
		x = CLAMP(x, r->x, r->x + r->w - 1);
	}
	*row = CLAMP(app->s->scroll + y - r->y, 0, MAX(0, (gint)app->s->row_count - 1));
	*col = MAX(0, x - r->x - 2);
	return TRUE;
}

static void
click_transcript(App *app, gint row_index, gint col, gboolean twice)
{
	Session *s = app->s;
	const AiTuiScreenRow *row = ai_tui_rows_get(s->rows, (guint)row_index);
	gboolean is_link = FALSE;
	g_autofree gchar *target = target_at(row, col, &is_link);
	AiViewBlock *block;
	gint before = s->selected;

	app->page_focus = FALSE;
	app->ask_focus = FALSE;
	if (row == NULL)
		return;
	block = row->block;
	s->selected = (gint)row->block_index;
	if (target != NULL && *target != '\0')
	{
		gchar *whole = is_link ? NULL : call_path(block, target);

		if (whole != NULL)
		{
			g_free(target);
			target = whole;
		}
		if (twice)
			open_target(app, target, is_link);
		else
		{
			g_autofree gchar *shown = ai_tui_clean_line(target);

			app_message(app, "%s  (click again to open)", shown);
		}
		return;
	}
	/* The first click selects; on what folds, the next one unfolds. */
	if ((AI_IS_VIEW_TOOL_BLOCK(block) || AI_IS_VIEW_THINKING_BLOCK(block) || AI_IS_VIEW_PLAN_BLOCK(block)) &&
	    (twice || before == s->selected))
		ai_view_block_set_expanded(block, !ai_view_block_get_expanded(block));
	else if (twice)
		ai_actions_run(app->actions, "block-actions");
}

/* The wheel turns what is under the pointer. */
static void
mouse_wheel(App *app, const AiTuiEvent *event, gint step)
{
	if (event->y >= app->mini_top && ai_minibuffer_get_state(app->minibuffer) == AI_MINIBUFFER_PROMPT)
		ai_minibuffer_handle_key(app->minibuffer, step > 0 ? "C-j" : "C-k");
	else if (app->dashboard)
		work_key(app, step > 0 ? "Down" : "Up");
	else if (rect_has(&app->page, event->y, event->x) && page_top(app) != NULL)
		page_scroll(page_top(app), step * 3);
	else if (rect_has(&app->sidebar, event->y, event->x))
	{
		app->sidebar_scrolled = TRUE;
		app->sidebar_scroll = (guint)MAX(0, (gint)app->sidebar_scroll + step * 3);
	}
	else if (rect_has(&app->ask, event->y, event->x) && asks_front(app, app->s) != NULL)
	{
		Ask *ask = asks_front(app, app->s);

		ask->scrolled = TRUE;
		ask->scroll = (guint)MAX(0, (gint)ask->scroll + step * 2);
	}
	else if (event->y >= 2)
		scroll_transcript(app, step * 3);
}

/* TRUE when a button went down on something that is not the transcript. */
static gboolean
mouse_press(App *app, const AiTuiEvent *event, gboolean twice)
{
	gint y = event->y, x = event->x;
	guint i;

	if (y >= app->mini_top && ai_minibuffer_get_state(app->minibuffer) != AI_MINIBUFFER_HIDDEN)
	{
		for (i = 0; i + 1 < app->mini_rows->len; i += 2)
			if (g_array_index(app->mini_rows, gint, i) == y)
			{
				ai_minibuffer_choose(app->minibuffer, (guint)g_array_index(app->mini_rows, gint, i + 1));
				return TRUE;
			}
		return TRUE;
	}
	if (ai_minibuffer_get_state(app->minibuffer) == AI_MINIBUFFER_PROMPT)
		ai_minibuffer_cancel(app->minibuffer);
	ai_actions_reset(app->actions);
	if (app->dashboard)
		return TRUE;
	if (rect_has(&app->page, y, x))
	{
		PageView *view = page_top(app);

		app->page_focus = TRUE;
		app->ask_focus = FALSE;
		if (view->klass->click != NULL && y > app->page.y && y < app->page.y + app->page.h - 1)
			view->klass->click(view->page, view->scroll + (guint)(y - app->page.y - 1), (guint)MAX(0, x - app->page.x - 2), twice);
		return TRUE;
	}
	if (rect_has(&app->sidebar, y, x))
	{
		guint line = app->sidebar_scroll + (guint)(y - app->sidebar.y);
		gint item = app->item_lines != NULL && line < app->item_lines->len ? g_array_index(app->item_lines, gint, line) : -1;

		app->sidebar_scrolled = FALSE;
		if (item >= 0 && app->items != NULL && item < (gint)app->items->len)
		{
			g_autofree gchar *id = g_strdup(((AiTuiListItem *)g_ptr_array_index(app->items, item))->id);

			session_open(app, id);
		}
		return TRUE;
	}
	if (rect_has(&app->panel, y, x))
	{
		if (y >= app->link_first_row && y < app->link_last_row)
		{
			g_auto(GStrv) links = ai_work_session_dup_links(app->s->work);

			if ((guint)(y - app->link_first_row) < g_strv_length(links))
				work_open_url(app, links[y - app->link_first_row]);
		}
		return TRUE;
	}
	if (rect_has(&app->map, y, x))
	{
		app->s->scroll = (gint)((gint64)(y - app->map.y) * app->s->row_count / app->map.h) - app->transcript.h / 2;
		app->s->follow = FALSE;
		return TRUE;
	}
	if (rect_has(&app->ask, y, x))
	{
		/* It takes the keyboard; an answer is never a click. */
		app->ask_focus = TRUE;
		app->page_focus = FALSE;
		return TRUE;
	}
	if (rect_has(&app->composer, y, x))
	{
		app->page_focus = app->ask_focus = app->normal = FALSE;
		if (y == app->composer.y + app->composer.h - 1 && x < app->composer.x + 24)
			ai_actions_run(app->actions, "permission-mode");
		return TRUE;
	}
	return FALSE;
}

static void
app_mouse(App *app, const AiTuiEvent *event)
{
	gint row = 0, col = 0;
	gint64 now = g_get_monotonic_time();
	gboolean twice;

	app_schedule_redraw(app);
	if (app->tiny)
		return;
	if (event->button == 4 || event->button == 5)
	{
		mouse_wheel(app, event, event->button == 4 ? -1 : 1);
		return;
	}
	if (event->button == 2 && event->pressed && !event->moved && app->s->draft.killed != NULL)
	{
		app_paste(app, app->s->draft.killed);
		return;
	}
	if (event->button > 1)
		return;
	if (event->pressed && !event->moved)
	{
		twice = now - app->click_at < DOUBLE_CLICK_US && event->y == app->click_y && ABS(event->x - app->click_x) <= 1;
		app->click_at = twice ? 0 : now;
		app->click_y = event->y;
		app->click_x = event->x;
		app->click_twice = twice;
		app->selecting = FALSE;
		app->sel_anchor_row = -1;
		if (mouse_press(app, event, twice) || !mouse_to_cell(app, event, &row, &col))
			return;
		app->selecting = TRUE;
		app->sel_anchor_row = app->sel_row = row;
		app->sel_anchor_col = app->sel_col = col;
		return;
	}
	if (!app->selecting || !mouse_to_cell(app, event, &row, &col))
		return;
	app->sel_row = row;
	app->sel_col = col;
	if (event->moved)
		return;
	app->selecting = FALSE;
	if (selection_empty(app))
	{
		/* Pressed and let go in one place: a click. */
		app->sel_anchor_row = -1;
		click_transcript(app, row, col, app->click_twice);
	}
	else
	{
		g_autofree gchar *text = selection_text(app);

		app_copy(app, text, "the selection");
	}
}

/* ================================================================
 * Reading the terminal
 * ================================================================ */

static void
app_focus(App *app, gboolean focused)
{
	app->focused = focused;
	if (app->notifier != NULL)
		g_object_set(app->notifier, "focused-key", focused ? app->s->id : NULL, NULL);
	if (focused)
	{
		session_seen(app->s);
		app_list_changed(app);
	}
}

static void
drain_input(App *app, gboolean settled)
{
	AiTuiEvent event;

	while (app->running && ai_tui_input_next(app->input, settled, &event))
	{
		switch (event.kind)
		{
			case AI_TUI_EVENT_KEY:   app_key(app, &event); break;
			case AI_TUI_EVENT_PASTE: app_paste(app, event.text); break;
			case AI_TUI_EVENT_MOUSE: app_mouse(app, &event); break;
			case AI_TUI_EVENT_FOCUS: app_focus(app, event.pressed); break;
			case AI_TUI_EVENT_REPLY: graphics_reply(app, event.text); break;
			default: break;
		}
		ai_tui_event_clear(&event);
	}
}

/* No more bytes came: an ESC that was waiting is the Escape key. */
static gboolean
on_key_settle(gpointer user_data)
{
	App *app = user_data;

	app->settle_id = 0;
	if (app->running)
		drain_input(app, TRUE);
	return G_SOURCE_REMOVE;
}

static gboolean
on_key(gint fd, GIOCondition condition, gpointer user_data)
{
	App *app = user_data;
	gchar bytes[65536];
	gssize n;

	/* The exit may turn the loop while providers stop. */
	if (!app->running)
		return G_SOURCE_REMOVE;
	n = (condition & G_IO_IN) ? read(fd, bytes, sizeof bytes) : 0;
	if (n < 0 && (errno == EINTR || errno == EAGAIN))
		return G_SOURCE_CONTINUE;
	if (n <= 0)
	{
		app_quit(app);
		return G_SOURCE_REMOVE;
	}
	ai_tui_input_feed(app->input, bytes, (gsize)n);
	drain_input(app, FALSE);
	if (app->settle_id != 0)
		g_source_remove(app->settle_id);
	app->settle_id = ai_tui_input_is_partial(app->input) ? g_timeout_add(ESCAPE_SETTLE_MS, on_key_settle, app) : 0;
	return app->running ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static gboolean
on_resize(gpointer user_data)
{
	App *app = user_data;

	if (!app->running)
		return G_SOURCE_REMOVE;
	if (app->suspended)
		return G_SOURCE_CONTINUE;
	term_sync_size();
	clearok(curscr, TRUE);
	app->sel_anchor_row = -1;
	app->images_shown = FALSE;
	app_schedule_redraw(app);
	return G_SOURCE_CONTINUE;
}
