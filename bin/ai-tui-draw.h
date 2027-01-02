/*
 * ai-tui-draw.h - Where everything is, and drawing it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 *   header      session, project, branch          provider, model, effort
 *   list | conversation                     map | page or details
 *        | card that asks                       |
 *        | status: what it does       mode, context, quota, keys
 *        | draft                                |
 *   keys
 *   minibuffer, over the bottom rows, while it has something
 *
 * The list, the page and the details appear when there is room; the
 * conversation never goes below what one can read.
 */

#pragma once

#include "ai-tui-app.h"

/* Rows the draft may take before it scrolls: one long enough to fill the
 * screen is a document, which is what an editor is for. */
#define DRAFT_MAX_ROWS (10)

#define SPINNER_INTERVAL_MS (110)

/* Short, bounded accents; a quiet session must not repaint for ever. */
#define INTRO_DURATION_US (900 * G_TIME_SPAN_MILLISECOND)
#define FEEDBACK_DURATION_US (1600 * G_TIME_SPAN_MILLISECOND)

/*
 * Handing the turn back: the frame breathes for a moment and then stays in
 * another colour with another title until something is typed.
 */
#define AWAIT_PULSE_STEP_US (420 * G_TIME_SPAN_MILLISECOND)
#define AWAIT_PULSE_CYCLES (3)
#define AWAIT_PULSE_DURATION_US (2 * AWAIT_PULSE_CYCLES * AWAIT_PULSE_STEP_US)

/* Braille cells animate in place: every one is a single column. */
static const gchar *SPINNER_FRAMES[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };

static const Look PLAIN = { FALSE, FALSE, 0, 0, NULL, NULL };
static const Look ON_SURFACE = { TRUE, FALSE, 0, 0, NULL, NULL };

/* ================================================================
 * The clock
 * ================================================================ */

/* Is it the person's move?  Derived, so there is no third state to keep:
 * a turn starting clears awaiting_since, and a letter typed means they
 * have begun to answer. */
static gboolean
session_awaits_person(Session *s)
{
	return s->awaiting_since != 0 && s->draft.text->len == 0 && asks_front(s->app, s) == NULL &&
		ai_prompt_queue_get_length(s->queue) == 0 && !app_is_busy(s);
}

static gboolean
awaiting_pulse_active(Session *s, gint64 now)
{
	return !opt_no_animation && session_awaits_person(s) && now < s->awaiting_since + AWAIT_PULSE_DURATION_US;
}

static gboolean
needs_clock(App *app, gint64 now)
{
	return app_is_busy(app->s) || app->s->decision_pending || app->update_pending > 0 || now < app->feedback_until ||
		awaiting_pulse_active(app->s, now) || (!opt_no_animation && now < app->intro_started + INTRO_DURATION_US);
}

static gboolean
on_spinner_tick(gpointer user_data)
{
	App *app = user_data;

	if (!opt_no_animation)
		app->spinner_frame = (app->spinner_frame + 1) % G_N_ELEMENTS(SPINNER_FRAMES);
	app_schedule_redraw(app);
	if (!needs_clock(app, g_get_monotonic_time()))
	{
		app->spinner_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/* Runs only while something on screen moves. */
static void
sync_spinner(App *app)
{
	if (app->spinner_id == 0 && app->running && needs_clock(app, g_get_monotonic_time()))
		/* Without motion the elapsed time still counts, once a second. */
		app->spinner_id = g_timeout_add(opt_no_animation ? 1000 : SPINNER_INTERVAL_MS, on_spinner_tick, app);
}

static void
ui_feedback(App *app, const gchar *text, AiStyleTag style)
{
	if (!app->running)
		return;
	g_free(app->feedback);
	app->feedback = g_strdup(text);
	app->feedback_style = style;
	app->feedback_until = g_get_monotonic_time() + FEEDBACK_DURATION_US;
	app_schedule_redraw(app);
}

static void
app_message(App *app, const gchar *format, ...)
{
	g_autofree gchar *text = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	/* Without a screen it is a line of the output. */
	if (app->dump_loop != NULL)
		say(app->s, "%s", text);
	else if (app->running)
		ai_minibuffer_message(app->minibuffer, text);
}

/*
 * Names of keys in a line of hints, for the person who has this profile:
 * "Enter", "Ctrl+X" for somebody with the usual shortcuts, as they are
 * (RET, C-x) for the others.
 */
static gchar *
key_words(App *app, const gchar *text)
{
	static const gchar * const NAMES[][2] = {
		{ "RET", "Enter" }, { "TAB", "Tab" }, { "S-TAB", "Shift+Tab" }, { "ESC", "Esc" }, { "SPC", "Space" }
	};
	GString *out;
	const gchar *p = text;

	if (ai_keymap_get_profile(app->keymap) != AI_KEYMAP_PROFILE_NONE)
		return g_strdup(text);
	out = g_string_new(NULL);
	while (*p != '\0')
	{
		gsize n = strcspn(p, " /"), before = out->len;
		g_autofree gchar *word = g_strndup(p, n);
		guint i;

		for (i = 0; i < G_N_ELEMENTS(NAMES); i++)
			if (g_str_equal(word, NAMES[i][0]))
				g_string_append(out, NAMES[i][1]);
		if (out->len == before && n >= 3 && word[1] == '-' && strchr("CMS", word[0]) != NULL)
		{
			g_autofree gchar *shown = ai_keymap_dup_shown(app->keymap, word);

			g_string_append(out, shown);
		}
		if (out->len == before)
			g_string_append(out, word);
		p += n;
		if (*p != '\0')
			g_string_append_c(out, *p++);
	}
	return g_string_free(out, FALSE);
}

/* The key of @action as this person writes it, NULL when it has none. */
static gchar *
key_of(App *app, const gchar *action)
{
	g_autofree gchar *where = ai_keymap_where_is(app->keymap, action);

	return where != NULL ? ai_keymap_dup_shown(app->keymap, where) : NULL;
}

/* How to run @action: its key, or by name: "M-x undo-session". */
static gchar *
how_to(App *app, const gchar *action)
{
	gchar *key = key_of(app, action);
	g_autofree gchar *by_name = NULL;

	if (key != NULL)
		return key;
	by_name = key_of(app, "execute-command");
	return g_strdup_printf("%s %s", by_name != NULL ? by_name : "M-x", action);
}

/* How the card in front is answered, from where the keyboard is. */
static gchar *
ask_dup_hints(App *app, Ask *ask)
{
	g_autofree gchar *yes = NULL;
	g_autofree gchar *no = NULL;
	g_autofree gchar *to = NULL;

	if (app->ask_focus)
	{
		yes = ai_tui_ask_dup_hints(ask->ask);
		return key_words(app, yes);
	}
	yes = how_to(app, "approve");
	no = how_to(app, "deny");
	to = how_to(app, "other-pane");
	return g_strdup_printf("%s allow  %s deny  %s or a click answers here", yes, no, to);
}

/* The same over several lines when the border is too short for it: what an
 * answer means (how much "always" covers) is never cut.  NULL: it fits. */
static gchar **
ask_dup_choices(App *app, Ask *ask, gint width)
{
	g_autofree gchar *hints = ask_dup_hints(app, ask);
	g_auto(GStrv) each = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(GString) line = NULL;
	guint i;

	if ((gint)ai_style_text_width(hints) + 2 <= width || width < 4)
		return NULL;
	lines = g_ptr_array_new();
	line = g_string_new(NULL);
	each = g_strsplit(hints, "  ", -1);
	for (i = 0; each[i] != NULL; i++)
	{
		if (line->len > 0 && (gint)(ai_style_text_width(line->str) + ai_style_text_width(each[i])) + 2 > width)
		{
			g_ptr_array_add(lines, g_strdup(line->str));
			g_string_truncate(line, 0);
		}
		if (line->len == 0 && (gint)ai_style_text_width(each[i]) > width)
		{
			/* One choice wider than the card: broken, not cut. */
			g_autoptr(AiRenderedText) text = ai_rendered_text_new();
			g_autoptr(AiRenderedText) wrapped = NULL;
			g_auto(GStrv) parts = NULL;
			guint j;

			ai_rendered_text_append(text, each[i], AI_STYLE_DEFAULT);
			wrapped = ai_rendered_text_wrap(text, (guint)width);
			parts = g_strsplit(ai_rendered_text_get_text(wrapped), "\n", -1);
			for (j = 0; parts[j] != NULL; j++)
				if (*parts[j] != '\0')
					g_ptr_array_add(lines, g_strdup(parts[j]));
			continue;
		}
		g_string_append_printf(line, "%s%s", line->len > 0 ? "  " : "", each[i]);
	}
	if (line->len > 0)
		g_ptr_array_add(lines, g_strdup(line->str));
	g_ptr_array_add(lines, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&lines), FALSE);
}

/* ================================================================
 * Where everything is
 * ================================================================ */

static Rect
rect(gint y, gint x, gint h, gint w)
{
	Rect r = { y, x, h, w };

	return r;
}

static gboolean
rect_has(const Rect *r, gint y, gint x)
{
	return r->h > 0 && y >= r->y && y < r->y + r->h && x >= r->x && x < r->x + r->w;
}

static void
app_layout(App *app)
{
	Session *s = app->s;
	gint left = 0, right = COLS, body = LINES - 3, bottom, width, draft_rows, card_rows = 0;
	PageView *page = page_top(app);
	Ask *ask = asks_front(app, s);

	app->sidebar = app->panel = app->page = app->ask = app->map = rect(0, 0, 0, 0);
	app->tiny = LINES < 9 || COLS < 32;
	if (app->tiny)
	{
		app->transcript = app->composer = app->status = rect(0, 0, 0, 0);
		return;
	}

	/* A page takes the details' place, and the list's when it must. */
	if (page != NULL && COLS >= 100)
	{
		width = CLAMP(COLS * 45 / 100, 48, 110);
		if (app->show_sidebar && COLS - width >= SIDEBAR_WIDTH + 64)
			left = SIDEBAR_WIDTH;
		app->page = rect(2, COLS - width, body, width);
		right = COLS - width;
	}
	else
	{
		gboolean panel = app->show_panel && COLS >= PANEL_FROM && LINES >= 20 && page == NULL;

		if (app->show_sidebar && COLS >= SIDEBAR_FROM && COLS - (panel ? PANEL_WIDTH : 0) >= SIDEBAR_WIDTH + 62)
			left = SIDEBAR_WIDTH;
		if (panel)
		{
			app->panel = rect(2, COLS - PANEL_WIDTH, body, PANEL_WIDTH);
			right = COLS - PANEL_WIDTH;
		}
	}
	if (left > 0)
		app->sidebar = rect(2, 0, body, left);
	width = right - left;

	{
		guint line = 0, column = 0;
		g_autoptr(AiRenderedText) text = ai_tui_composer_layout(&s->draft, width - 6, &line, &column);

		draft_rows = CLAMP((gint)ai_tui_count_lines(text), 1, DRAFT_MAX_ROWS);
		if (s->draft.text->len > 0 && line >= (guint)draft_rows)
			draft_rows = MIN((gint)line + 1, DRAFT_MAX_ROWS);
	}
	draft_rows = MIN(draft_rows, MAX(1, LINES - 8));
	bottom = LINES - 1 - (draft_rows + 2);
	app->composer = rect(bottom, left + 1, draft_rows + 2, width - 2);
	app->status = rect(bottom - 1, left, 1, width);

	if (page != NULL && app->page.h == 0)
	{
		/* No room beside: the page is over the conversation. */
		app->page = rect(2, left, bottom - 3, width);
		app->transcript = rect(2, left + 1, 0, width - 2);
		return;
	}
	if (ask != NULL)
	{
		guint line = 0;
		g_autoptr(AiRenderedText) text = ai_tui_ask_render(ask->ask, (guint)(width - 6), &line);

		g_auto(GStrv) choices = ask_dup_choices(app, ask, width - 6);
		gint n_choices = choices != NULL ? (gint)g_strv_length(choices) : 0;

		/* All of it when it fits, and never the whole screen. */
		card_rows = CLAMP((gint)ai_tui_count_lines(text) + 2 + n_choices, 3 + n_choices, MAX(3, (bottom - 3) * 7 / 10));
		app->ask = rect(bottom - 1 - card_rows, left + 1, card_rows, width - 2);
	}
	app->transcript = rect(2, left + 1, MAX(0, bottom - 3 - card_rows), width - 2);
	/* The map is worth its column once there is something to find. */
	if (app->transcript.h >= 8 && width >= 60 && (gint)s->row_count > app->transcript.h)
	{
		app->transcript.w -= 2;
		app->map = rect(2, left + 1 + app->transcript.w + 1, app->transcript.h, 1);
	}
}

/* ================================================================
 * The header, the status line, the keys
 * ================================================================ */

static void
draw_header(App *app)
{
	Session *s = app->s;
	GObject *provider = ai_conversation_get_provider(s->conversation);
	const gchar *model = current_model_id(provider);
	const gchar *effort = AI_IS_CLI_CLIENT(provider) ? ai_cli_client_get_effort_level(AI_CLI_CLIENT(provider)) : NULL;
	const gchar *branch = work_field(s->work, "branch");
	g_autofree gchar *who = g_strdup_printf("%s / %s%s%s", ai_provider_get_name(AI_PROVIDER(provider)),
		model != NULL ? model : "default", effort != NULL && *effort != '\0' ? " / " : "", effort != NULL ? effort : "");
	g_autofree gchar *label = ai_project_label_for_path(*work_field(s->work, "project") != '\0'
		? work_field(s->work, "project") : ai_conversation_get_working_directory(s->conversation));
	g_autofree gchar *where = NULL;
	gint who_width = MIN((gint)ai_style_text_width(who), COLS / 2);

	chrome_text(0, 1, 4, " ai ", theme_attr(PAIR_SELECTION) | A_BOLD);
	chrome_text(0, 6, COLS - who_width - 9, session_title(s), attr_for_tag(AI_STYLE_STRONG));
	chrome_text(0, COLS - who_width - 1, who_width, who, theme_attr(PAIR_ACCENT) | A_BOLD);
	where = g_strdup_printf("%s%s%s  %s", label, *branch != '\0' ? " on " : "", branch,
		ai_conversation_get_working_directory(s->conversation));
	chrome_text(1, 2, COLS - 4, where, attr_for_tag(AI_STYLE_DIM));
}

/* "12s", "1m04s": the same width as it grows. */
static gchar *
format_elapsed(gint64 microseconds)
{
	gint64 seconds = microseconds / G_USEC_PER_SEC;

	if (seconds < 60)
		return g_strdup_printf("%" G_GINT64_FORMAT "s", seconds);
	return g_strdup_printf("%" G_GINT64_FORMAT "m%02" G_GINT64_FORMAT "s", seconds / 60, seconds % 60);
}

static gboolean
ctrl_c_interrupts(App *app)
{
	AiKeymapProfile profile = ai_keymap_get_profile(app->keymap);

	return profile == AI_KEYMAP_PROFILE_NONE || profile == AI_KEYMAP_PROFILE_VIM;
}

/* How a turn is stopped, in words that are true in this profile. */
static const gchar *
stop_key(App *app)
{
	return ctrl_c_interrupts(app) ? "^C to stop" : "C-g to stop";
}

static const gchar *
mode_text(Session *s)
{
	AiPermissionMode mode = ai_conversation_get_access_mode(s->conversation);

	return mode == AI_PERMISSION_MODE_DEFAULT ? "provider's default" : ai_permission_mode_get_label(mode);
}

static void
draw_status(App *app)
{
	Session *s = app->s;
	const Rect *r = &app->status;
	g_autoptr(GString) left = g_string_new(" ");
	g_autoptr(GString) right = g_string_new(NULL);
	g_autofree gchar *badge = tui_update_badge(app);
	g_autofree gchar *voice = voice_dup_words(app);
	gint64 now = g_get_monotonic_time();
	guint elsewhere = asks_count(app, NULL) - asks_count(app, s);
	AiContextMeter *meter = ai_conversation_get_context_meter(s->conversation);
	AiStyleTag tone = AI_STYLE_DEFAULT;
	gint right_width;

	fill_rect(r->y, r->x, 1, r->w, theme_attr(PAIR_SURFACE));
	if (voice != NULL)
	{
		g_string_append(left, voice);
		tone = app->voice->dictation != NULL ? AI_STYLE_ERROR : AI_STYLE_DEFAULT;
	}
	else if (s->watching)
	{
		g_autofree gchar *words = watch_dup_words(s);

		g_string_append(left, words);
		tone = s->watch_question != NULL ? AI_STYLE_TODO_ACTIVE : AI_STYLE_DIM;
	}
	else if (app_is_busy(s))
	{
		const gchar *activity = s->capturing && s->held_line != NULL ? "Saving the files" : ai_conversation_get_activity(s->conversation);
		g_autofree gchar *elapsed = format_elapsed(ai_conversation_get_activity_elapsed(s->conversation));
		guint queued = ai_prompt_queue_get_length(s->queue);

		/* What is cut is what it does, never how it is stopped. */
		g_autofree gchar *rest = queued > 0 ? g_strdup_printf("... (%s, %s)  %u queued", elapsed, stop_key(app), queued)
			: g_strdup_printf("... (%s, %s)", elapsed, stop_key(app));
		g_autofree gchar *doing = ai_tui_fit(activity != NULL ? activity : "Working", MAX(4, r->w - (gint)strlen(rest) - 14));

		g_string_append_printf(left, "%s %s%s", opt_no_animation || !g_get_charset(NULL) ? "*"
			: SPINNER_FRAMES[app->spinner_frame], doing, g_str_has_suffix(doing, "…") ? rest + 3 : rest);
	}
	else if (app->interrupt_id != 0)
		g_string_append(left, "^C again to quit");
	else if (app->feedback != NULL && now < app->feedback_until)
	{
		g_string_append(left, app->feedback);
		tone = app->feedback_style;
	}
	else if (s->limit != NULL && ai_limit_recovery_get_state(s->limit) == AI_LIMIT_RECOVERY_WAITING)
	{
		g_autofree gchar *text = ai_limit_recovery_dup_text(s->limit, g_get_real_time());

		g_string_append(left, text != NULL ? text : "waiting for the usage limit");
	}
	else if (ai_prompt_queue_get_length(s->queue) > 0)
		g_string_append(left, "queued prompts, Enter to send");
	else
		g_string_append(left, session_awaits_person(s) ? "your turn, type to reply" : "ready");
	if (!s->follow)
		g_string_append(left, "  [scrolled]");
	if (elsewhere > 0)
	{
		g_autofree gchar *key = how_to(app, "next-waiting");

		g_string_append_printf(left, "  %u waiting elsewhere (%s)", elsewhere, key);
		tone = AI_STYLE_TODO_ACTIVE;
	}
	if (badge != NULL)
		g_string_append_printf(left, "  %s", badge);

	if (ai_keymap_get_profile(app->keymap) != AI_KEYMAP_PROFILE_NONE)
		g_string_append_printf(right, "%s%s", ai_keymap_profile_to_string(ai_keymap_get_profile(app->keymap)),
			ai_keymap_is_modal(app->keymap) ? (app->normal || app->page_focus ? " NORMAL" : " INSERT") : "");
	if (app->usage.data != NULL)
	{
		gdouble lowest = ai_quota_lowest(&app->usage);
		g_autofree gchar *percent = lowest >= 0 ? ai_quota_format_percent(lowest) : NULL;

		if (percent != NULL)
			g_string_append_printf(right, "%s%s left", right->len > 0 ? "  " : "", percent);
	}
	if (meter != NULL)
	{
		g_autofree gchar *text = ai_context_meter_dup_short_text(meter);

		if (text != NULL && *text != '\0')
			g_string_append_printf(right, "%s%s", right->len > 0 ? "  " : "", text);
	}
	right_width = MIN((gint)ai_style_text_width(right->str), r->w / 2);
	if (r->w < 60)
		right_width = 0;
	chrome_text(r->y, r->x, r->w - right_width - 2, left->str, attr_for_tag_on(tone, TRUE));
	if (right_width > 0)
		chrome_text(r->y, r->x + r->w - right_width - 1, right_width, right->str,
			attr_for_tag_on(meter != NULL && ai_context_meter_get_level(meter) == AI_CONTEXT_FULL ? AI_STYLE_ERROR
				: meter != NULL && ai_context_meter_get_level(meter) == AI_CONTEXT_NEAR ? AI_STYLE_STATUS : AI_STYLE_DIM, TRUE));
}

/* "key what  " while it fits. */
static void
add_key(App *app, GString *out, const gchar *action, const gchar *what, gint room)
{
	g_autofree gchar *where = key_of(app, action);
	g_autofree gchar *text = where != NULL ? g_strdup_printf("%s%s %s", out->len > 0 ? "  " : "", where, what) : NULL;

	if (text != NULL && (gint)(out->len + strlen(text)) <= room)
		g_string_append(out, text);
}

/* The last line: the keys that matter where the keyboard is. */
static void
draw_keys(App *app)
{
	Session *s = app->s;
	g_autoptr(GString) out = g_string_new(NULL);
	g_autofree gchar *words = NULL;
	gint room = COLS - 3;

	if (app->page_focus && page_top(app) != NULL)
		words = key_words(app, page_top(app)->klass->hints != NULL ? page_top(app)->klass->hints : "q close");
	else if (app->ask_focus)
		words = key_words(app, "Page Up/Down read all of it  ESC back to the draft");
	else if (s->candidates != NULL)
		words = key_words(app, "TAB / arrows choose  RET accept  ESC dismiss");
	else if (s->selected >= 0 && !app->normal)
		words = key_words(app, "Up/Down block  RET actions  TAB expand  ESC done");
	else if (app->normal)
	{
		words = key_words(app, "j/k block  RET actions  y copy  > quote  e edit  i write");
		g_string_append(out, words);
		add_key(app, out, "help", "help", room);
		g_clear_pointer(&words, g_free);
	}
	else
	{
		if (app_is_busy(s))
		{
			g_autofree gchar *both = g_strdup_printf("RET %s  TAB %s", busy_action(s, FALSE), busy_action(s, TRUE));

			words = key_words(app, both);
		}
		else
			words = key_words(app, "RET send");
		g_string_append(out, words);
		g_clear_pointer(&words, g_free);
		add_key(app, out, "execute-command", "commands", room);
		add_key(app, out, "switch-session", "sessions", room);
		add_key(app, out, "switch-model", "model", room);
		add_key(app, out, "find-file", "attach", room);
		add_key(app, out, "edit-in-editor", "editor", room);
		add_key(app, out, "search-transcript", "search", room);
		add_key(app, out, "dashboard", "dashboard", room);
		add_key(app, out, "help", "help", room);
	}
	chrome_text(LINES - 1, 1, COLS - 2, words != NULL ? words : out->str, attr_for_tag(AI_STYLE_DIM));
}

/* ================================================================
 * The conversation
 * ================================================================ */

static gboolean
selection_empty(const App *app)
{
	return app->sel_anchor_row < 0 || (app->sel_anchor_row == app->sel_row && app->sel_anchor_col == app->sel_col);
}

/* The columns of row @index that were dragged over: [from, to). */
static void
selection_columns(const App *app, gint index, gint *from, gint *to)
{
	gint r0 = app->sel_anchor_row, c0 = app->sel_anchor_col, r1 = app->sel_row, c1 = app->sel_col;

	*from = *to = 0;
	if (selection_empty(app))
		return;
	if (r1 < r0 || (r1 == r0 && c1 < c0))
	{
		gint r = r0, c = c0;

		r0 = r1;
		c0 = c1;
		r1 = r;
		c1 = c;
	}
	if (index < r0 || index > r1)
		return;
	*from = index == r0 ? c0 : 0;
	/* The cell under the pointer is part of it. */
	*to = index == r1 ? c1 + 1 : G_MAXINT;
}

static gchar *
selection_text(App *app)
{
	g_autoptr(GString) out = NULL;
	gint i, first, last;

	if (app->s == NULL || selection_empty(app))
		return NULL;
	first = MIN(app->sel_anchor_row, app->sel_row);
	last = MIN(MAX(app->sel_anchor_row, app->sel_row), (gint)ai_tui_rows_get_n(app->s->rows) - 1);
	out = g_string_new(NULL);
	for (i = first; i <= last; i++)
	{
		const AiTuiScreenRow *row = ai_tui_rows_get(app->s->rows, (guint)i);
		g_autofree gchar *text = row != NULL ? ai_tui_row_dup_text(row) : g_strdup("");
		g_autofree gchar *part = NULL;
		gint from, to;

		selection_columns(app, i, &from, &to);
		part = ai_tui_slice(text, from, to);
		if (i > first)
			g_string_append_c(out, '\n');
		g_string_append(out, part);
	}
	return out->len > 0 ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
}

static void
draw_welcome(App *app)
{
	const Rect *r = &app->transcript;
	static const struct { const gchar *action; const gchar *what; } TIPS[] = {
		{ "execute-command", "every command, by name" }, { "switch-session", "go to another session" },
		{ "switch-model", "choose the model" }, { "find-file", "attach files" }, { "themes", "choose a theme" },
		{ "help", "all commands and keys" }
	};
	gboolean unicode = g_get_charset(NULL);
	gboolean logo = r->w >= 52 && r->h >= 14;
	gint y = r->y + MAX(0, (r->h - (gint)G_N_ELEMENTS(TIPS) - 4 - (logo ? 3 : 0)) / 2), x = r->x + 2;
	guint i;

	if (logo)
	{
		chrome_text(y, x, 12, unicode ? "▄▀█ █" : " /\\  |", theme_attr(PAIR_ACCENT) | A_BOLD);
		chrome_text(y + 1, x, 12, unicode ? "█▀█ █" : "/--\\ |", attr_for_tag(AI_STYLE_TOOL_TARGET) | A_BOLD);
		chrome_text(y, x + 10, r->w - 14, "AI / GLIB", theme_attr(PAIR_ACCENT) | A_BOLD);
		chrome_text(y + 1, x + 10, r->w - 14, "Your terminal. Your models. One conversation.", attr_for_tag(AI_STYLE_DIM));
		y += 3;
	}
	chrome_text(y++, x, r->w - 4, "MAKE SOMETHING WORTH SHIPPING.", theme_attr(PAIR_ACCENT) | A_BOLD);
	y++;
	chrome_text(y++, x, r->w - 4, "Ask a question or give a task. @path brings a file, / a command.", attr_for_tag(AI_STYLE_DEFAULT));
	for (i = 0; i < G_N_ELEMENTS(TIPS) && y < r->y + r->h; i++)
	{
		g_autofree gchar *key = key_of(app, TIPS[i].action);
		g_auto(GStrv) slash = ai_action_dup_slash_names(TIPS[i].action);
		g_autofree gchar *name = key != NULL ? g_strdup(key) : slash[0] != NULL ? g_strconcat("/", slash[0], NULL) : NULL;

		if (name == NULL)
			continue;
		chrome_text(y, x, 12, name, attr_for_tag(AI_STYLE_TOOL_NAME));
		chrome_text(y++, x + 12, r->w - 16, TIPS[i].what, attr_for_tag(AI_STYLE_DIM));
	}
}

static void
draw_row(App *app, gint y, const AiTuiScreenRow *row, gint index, gboolean selected)
{
	const Rect *r = &app->transcript;
	AiViewBlockKind kind = ai_view_block_get_kind(row->block);
	Look look = PLAIN;
	gint x = r->x + 2, width = r->w - 2;

	selection_columns(app, index, &look.from, &look.to);
	look.row = row;
	look.needle = app->search != NULL && *app->search != '\0' ? app->search : NULL;
	switch (row->kind)
	{
		case AI_TUI_ROW_HEADING:
		{
			g_autofree gchar *name = g_strdup_printf(" %s ", row->text);

			chrome_text(y, x, width, name, theme_attr(kind == AI_VIEW_BLOCK_TURN ? PAIR_SELECTION : PAIR_SURFACE) | A_BOLD);
			if (row->right != NULL && *row->right != '\0')
				chrome_text(y, x + (gint)strlen(name) + 1, width - (gint)strlen(name) - 1, row->right, attr_for_tag(AI_STYLE_DIM));
			break;
		}
		case AI_TUI_ROW_TEXT:
			draw_rendered(y, x, width, row->rendered, row->start, row->len, &look);
			break;
		case AI_TUI_ROW_IMAGE:
			if (row->image_row == 0)
				chrome_text(y, x, width, row->right, attr_for_tag(AI_STYLE_DIM));
			graphics_place(app, y, x, width, row);
			break;
		case AI_TUI_ROW_SPACE:
		default:
			return;
	}
	/* Whose words these are, and which block a key would act on. */
	if (selected)
		chrome_text(y, r->x, 1, g_get_charset(NULL) ? "▌" : "#", theme_attr(PAIR_ACCENT) | A_BOLD);
	else if (kind == AI_VIEW_BLOCK_TURN)
		chrome_text(y, r->x, 1, g_get_charset(NULL) ? "│" : "|", attr_for_tag(AI_STYLE_TOOL_TARGET));
}

/* One column: where the prompts are, and what of it is on screen. */
static void
draw_map(App *app, AiTuiRows *rows, gint first)
{
	const Rect *r = &app->map;
	guint n = ai_tui_rows_get_n(rows), i;
	gboolean unicode = g_get_charset(NULL);
	gint y;

	if (r->h <= 0 || n == 0)
		return;
	for (y = 0; y < r->h; y++)
	{
		guint from = (guint)((guint64)y * n / (guint)r->h), to = (guint)((guint64)(y + 1) * n / (guint)r->h);
		gboolean seen = (gint)to > first && (gint)from < first + app->transcript.h;
		gboolean prompt = FALSE;

		for (i = from; i < MAX(to, from + 1) && i < n && !prompt; i++)
		{
			const AiTuiScreenRow *row = ai_tui_rows_get(rows, i);

			prompt = row->kind == AI_TUI_ROW_HEADING && ai_view_block_get_kind(row->block) == AI_VIEW_BLOCK_TURN;
		}
		chrome_text(r->y + y, r->x, 1, prompt ? (unicode ? "◆" : "o") : seen ? (unicode ? "┃" : "#") : (unicode ? "│" : ":"),
			prompt ? attr_for_tag(AI_STYLE_TOOL_TARGET) : seen ? theme_attr(PAIR_ACCENT) : attr_for_tag(AI_STYLE_DIM));
	}
}

static void
draw_transcript(App *app)
{
	Session *s = app->s;
	const Rect *r = &app->transcript;
	AiTuiRows *rows = s->rows;
	gint n, first, i;
	gboolean preview = app->preview_id != NULL;

	if (r->h <= 0)
		return;
	ai_tui_rows_set_image_rows(s->rows, graphics_rows(app));
	ai_tui_rows_update(s->rows, (guint)MAX(10, r->w - 3), g_get_real_time());
	s->row_count = ai_tui_rows_get_n(s->rows);
	if (preview)
	{
		Session *other = session_find(app, app->preview_id);

		rows = other != NULL ? other->rows : app->preview_rows;
		if (rows == NULL)
		{
			chrome_text(r->y, r->x + 2, r->w - 4, "Reading...", attr_for_tag(AI_STYLE_DIM));
			return;
		}
		ai_tui_rows_update(rows, (guint)MAX(10, r->w - 3), g_get_real_time());
	}
	n = (gint)ai_tui_rows_get_n(rows);
	if (preview)
		first = MAX(0, n - r->h);
	else
	{
		if (s->follow)
			s->scroll = MAX(0, n - r->h);
		s->scroll = CLAMP(s->scroll, 0, MAX(0, n - r->h));
		first = s->scroll;
	}
	if (n == 0)
	{
		if (preview)
			chrome_text(r->y, r->x + 2, r->w - 4, "Nothing has been said yet.", attr_for_tag(AI_STYLE_DIM));
		else
			draw_welcome(app);
		return;
	}
	for (i = 0; i < r->h && first + i < n; i++)
	{
		const AiTuiScreenRow *row = ai_tui_rows_get(rows, (guint)(first + i));

		draw_row(app, r->y + i, row, preview ? -1 : first + i, !preview && s->selected == (gint)row->block_index);
	}
	draw_map(app, rows, first);
	if (preview)
		chrome_text(r->y, r->x + MAX(0, r->w - 12), 11, "  preview  ", theme_attr(PAIR_SELECTION));
}

/* ---- the menu of commands and files, over its bottom ---- */

static void
draw_completion(App *app)
{
	Session *s = app->s;
	const Rect *r = &app->transcript;
	guint n;
	gint rows, first, name_width = 0, origin_width = 0, i, y;
	g_autofree gchar *count = NULL;

	if (s->candidates == NULL || r->h < 2)
		return;
	n = ai_completion_result_get_n_items(s->candidates);
	rows = MIN((gint)n, MIN(MENU_MAX_ROWS, r->h - 1));
	if (rows < 1)
		return;
	/* Scrolled only as far as brings the selection into view: working the
	 * top out from the selection would make every step move the menu. */
	first = CLAMP((gint)s->candidate_first, (gint)s->candidate - rows + 1, (gint)s->candidate);
	first = CLAMP(first, 0, MAX(0, (gint)n - rows));
	s->candidate_first = (guint)first;
	for (i = 0; i < rows; i++)
	{
		const gchar *display = NULL, *origin = NULL;

		if (!ai_completion_result_get_item_fields(s->candidates, (guint)(first + i), NULL, &display, NULL, &origin, NULL))
			continue;
		name_width = MAX(name_width, (gint)ai_style_text_width(display));
		origin_width = MAX(origin_width, origin != NULL ? (gint)ai_style_text_width(origin) : 0);
	}
	name_width = CLAMP(name_width + 3, 12, MAX(12, r->w / 2));

	y = r->y + r->h - rows - 1;
	attrset(theme_attr(PAIR_ACCENT));
	for (i = 0; i < r->w; i++)
		mvaddstr(y, r->x + i, g_get_charset(NULL) ? "─" : "-");
	count = g_strdup_printf(" %u/%u ", s->candidate + 1, n);
	if (r->w > 24)
		chrome_text(y, r->x + 2, 10, s->draft.text->str[0] == '/' ? " COMMANDS " : " FILES ", theme_attr(PAIR_ACCENT));
	chrome_text(y, r->x + MAX(0, r->w - (gint)strlen(count) - 2), (gint)strlen(count), count, theme_attr(PAIR_ACCENT));
	for (i = 0; i < rows; i++)
	{
		const gchar *display = NULL, *description = NULL, *origin = NULL;
		gboolean selected = (guint)(first + i) == s->candidate;
		attr_t attr = theme_attr(selected ? PAIR_SELECTION : PAIR_SURFACE);
		gint at = ++y, room = r->w - name_width - origin_width - 4;

		if (!ai_completion_result_get_item_fields(s->candidates, (guint)(first + i), NULL, &display, &description, &origin, NULL))
			break;
		fill_rect(at, r->x, 1, r->w, attr);
		if (selected)
			chrome_text(at, r->x, 1, g_get_charset(NULL) ? "›" : ">", attr);
		chrome_text(at, r->x + 2, name_width - 3, display, attr | A_BOLD);
		if (description != NULL && room > 8)
			chrome_text(at, r->x + name_width, room, description, attr);
		if (origin != NULL && r->w > name_width + origin_width + 4)
			chrome_text(at, r->x + r->w - (gint)ai_style_text_width(origin) - 2, origin_width, origin, attr);
	}
}

/* ================================================================
 * The card, the draft
 * ================================================================ */

static void
draw_ask(App *app)
{
	const Rect *r = &app->ask;
	Ask *ask = asks_front(app, app->s);
	g_autoptr(AiRenderedText) text = NULL;
	g_autofree gchar *title = NULL;
	guint cursor = G_MAXUINT, n, rows, i;
	g_auto(GStrv) choices = NULL;
	guint n_choices;
	guint waiting = asks_count(app, app->s);
	attr_t frame = app->ask_focus ? attr_for_tag(AI_STYLE_TODO_ACTIVE) : attr_for_tag(AI_STYLE_DIM);
	gint64 now = g_get_monotonic_time();

	if (r->h <= 0 || ask == NULL)
		return;
	text = ai_tui_ask_render(ask->ask, (guint)(r->w - 4), &cursor);
	n = ai_tui_count_lines(text);
	choices = ask_dup_choices(app, ask, r->w - 4);
	n_choices = choices != NULL ? g_strv_length(choices) : 0;
	rows = (guint)MAX(1, r->h - 2 - (gint)n_choices);
	if (!ask->scrolled && cursor != G_MAXUINT)
	{
		if (cursor < ask->scroll)
			ask->scroll = cursor;
		else if (cursor >= ask->scroll + rows)
			ask->scroll = cursor - rows + 1;
	}
	ask->scroll = MIN(ask->scroll, n > rows ? n - rows : 0);
	app->ask_page = rows;
	draw_frame(r, frame);
	title = waiting > 1 ? g_strdup_printf(" NEEDS YOU, 1 of %u ", waiting) : g_strdup(" NEEDS YOU ");
	chrome_text(r->y, r->x + 2, r->w - 4, title, frame | A_BOLD);
	if (n > rows)
	{
		g_autofree gchar *place = g_strdup_printf(" %u-%u of %u lines, Page Down ", ask->scroll + 1, MIN(n, ask->scroll + rows), n);

		if ((gint)strlen(place) < r->w - 20)
			chrome_text(r->y, r->x + r->w - (gint)strlen(place) - 2, (gint)strlen(place), place, attr_for_tag(AI_STYLE_TODO_ACTIVE));
	}
	for (i = 0; i < rows && ask->scroll + i < n; i++)
		draw_text_line(r->y + 1 + (gint)i, r->x + 2, r->w - 4, text, ask->scroll + i, &PLAIN);
	for (i = 0; i < n_choices; i++)
		chrome_text(r->y + r->h - 1 - (gint)n_choices + (gint)i, r->x + 2, r->w - 4, choices[i], attr_for_tag(AI_STYLE_TOOL_NAME));
	if (n_choices == 0)
	{
		g_autofree gchar *hints = ask_dup_hints(app, ask);
		g_autofree gchar *line = g_strdup_printf(" %s ", hints);

		chrome_text(r->y + r->h - 1, r->x + 2, r->w - 4, line, app->ask_focus ? attr_for_tag(AI_STYLE_TOOL_NAME) : attr_for_tag(AI_STYLE_DIM));
	}
	/* From here on a key may be an answer. */
	ai_tui_ask_seen(ask->ask, now);
}

/* A small runner on the border, never on what is read. */
static void
draw_sweep(App *app, gint y, gint start, gint length)
{
	gint64 now = g_get_monotonic_time();
	gint travel = length - 5, position, i;
	gboolean intro = now < app->intro_started + INTRO_DURATION_US;

	if (opt_no_animation || travel < 1 || asks_front(app, app->s) != NULL || (!intro && !app_is_busy(app->s)))
		return;
	if (intro)
		position = (gint)((now - app->intro_started) * travel / INTRO_DURATION_US);
	else
	{
		position = (gint)((now / (SPINNER_INTERVAL_MS * G_TIME_SPAN_MILLISECOND)) % (2 * travel));
		if (position > travel)
			position = 2 * travel - position;
	}
	for (i = 0; i < 5; i++)
	{
		attrset(i == 2 ? theme_attr(PAIR_ACCENT) | A_BOLD : attr_for_tag(AI_STYLE_TOOL_TARGET));
		mvaddstr(y, start + position + i, g_get_charset(NULL) ? "━" : "=");
	}
}

static void
draw_composer(App *app, gint *cursor_y, gint *cursor_x)
{
	Session *s = app->s;
	const Rect *r = &app->composer;
	gboolean busy = app_is_busy(s), awaiting = session_awaits_person(s);
	gint64 now = g_get_monotonic_time();
	guint queued = ai_prompt_queue_get_length(s->queue), line = 0, column = 0, n, i;
	gint rows = r->h - 2;
	attr_t border = theme_attr(PAIR_ACCENT);
	g_autofree gchar *title = NULL;
	g_autoptr(AiRenderedText) text = ai_tui_composer_layout(&s->draft, r->w - 4, &line, &column);

	if (app->page_focus || app->ask_focus || app->normal)
		border = attr_for_tag(AI_STYLE_DIM);
	else if (!busy && app->feedback != NULL && now < app->feedback_until)
		border = attr_for_tag(app->feedback_style);
	else if (awaiting)
		/* Green and not the accent, which the frame wears otherwise; bold
		 * carries it where there is no colour. */
		border = attr_for_tag(AI_STYLE_TOOL_OK) | (theme_colour ? 0 : A_BOLD);
	/* The breath is weight, not geometry or colour: nothing moves under a
	 * cursor somebody is about to type at. */
	if (awaiting_pulse_active(s, now) && ((now - s->awaiting_since) / AWAIT_PULSE_STEP_US) % 2 == 0)
		border |= A_BOLD;
	draw_frame(r, border);

	if (s->queue_edit >= 0)
		title = g_strdup(" EDIT QUEUED MESSAGE ");
	else if (s->watching)
		title = g_strdup(" READ-ONLY / following ");
	else if (busy && queued > 0)
		title = g_strdup_printf(" QUEUED %u / waiting for turn ", queued);
	else if (busy)
		title = g_strdup(" DRAFT / waiting for turn ");
	else if (queued > 0)
		title = g_strdup_printf(" QUEUED %u ", queued);
	else
		title = g_strdup(awaiting ? " YOUR TURN " : " COMPOSE ");
	chrome_text(r->y, r->x + 2, r->w - 4, title, border | A_BOLD);
	draw_sweep(app, r->y, r->x + 2 + (gint)strlen(title), r->w - 4 - (gint)strlen(title));
	if (s->attachments != NULL || s->attaching)
	{
		g_autoptr(GString) what = g_string_new(" ");
		GList *l;

		for (l = s->attachments; l != NULL; l = l->next)
			g_string_append_printf(what, "%s%s", l != s->attachments ? ", " : "", ai_attachment_get_name(l->data));
		g_string_append(what, s->attaching ? " (reading) " : " ");
		{
			g_autofree gchar *fitted = ai_tui_fit(what->str, r->w - (gint)strlen(title) - 6);
			gint w = (gint)ai_style_text_width(fitted);

			chrome_text(r->y, r->x + r->w - w - 2, w, fitted, attr_for_tag(AI_STYLE_TOOL_TARGET));
		}
	}

	/* What runs without asking is always in view. */
	{
		AiPermissionMode mode = ai_conversation_get_access_mode(s->conversation);
		g_autofree gchar *key = key_of(app, "cycle-permission-mode");
		g_autofree gchar *access = g_strdup_printf(" %s%s%s ", mode_text(s), r->w >= 54 && key != NULL ? "  " : "",
			r->w >= 54 && key != NULL ? key : "");

		chrome_text(r->y + r->h - 1, r->x + 2, r->w - 4, access, attr_for_tag(mode == AI_PERMISSION_MODE_FULL_ACCESS ||
			mode == AI_PERMISSION_MODE_AUTO ? AI_STYLE_TOOL_PENDING : AI_STYLE_TOOL_OK) | A_BOLD);
	}
	n = MAX(ai_tui_count_lines(text), line + 1);
	s->composer_first = CLAMP(s->composer_first, line >= (guint)rows ? line - (guint)rows + 1 : 0, line);
	if ((gint)n > rows)
	{
		g_autofree gchar *place = g_strdup_printf(" %u/%u ", line + 1, n);

		chrome_text(r->y + r->h - 1, r->x + r->w - (gint)strlen(place) - 2, (gint)strlen(place), place, border);
	}
	for (i = 0; i < (guint)rows; i++)
		draw_text_line(r->y + 1 + (gint)i, r->x + 2, r->w - 4, text, s->composer_first + i, &PLAIN);
	if (s->draft.text->len == 0)
	{
		/* A suggested prompt is taken with Tab or Right; until then it is
		 * only looked at. */
		gboolean offered = s->draft.suggestion != NULL && *s->draft.suggestion != '\0' && !busy;
		g_autofree gchar *hint = offered ? g_strdup_printf("%s  (TAB)", s->draft.suggestion) : g_strdup(awaiting
			? "Your turn: type a reply, or / commands  @ files" : "Ask, build, investigate...  / commands  @ files");

		chrome_text(r->y + 1, r->x + 2, r->w - 4, hint, attr_for_tag(AI_STYLE_DIM));
	}
	*cursor_y = r->y + 1 + (gint)(line - s->composer_first);
	*cursor_x = MIN(r->x + 2 + (gint)column, r->x + r->w - 1);
}

/* ================================================================
 * Beside the conversation
 * ================================================================ */

static void
draw_sidebar(App *app)
{
	const Rect *r = &app->sidebar;
	g_autoptr(AiRenderedText) text = NULL;
	guint n, i;
	gint current = -1;

	if (r->h <= 0)
		return;
	if (app->items == NULL)
		app->items = app_list_items(app, FALSE);
	if (app->item_lines != NULL)
		g_array_unref(app->item_lines);
	app->item_lines = g_array_new(FALSE, FALSE, sizeof(gint));
	text = ai_tui_list_render(app->items, app->s->id, (guint)(r->w - 3), g_get_real_time(),
		opt_no_animation || !g_get_charset(NULL) ? NULL : SPINNER_FRAMES[app->spinner_frame], app->item_lines);
	n = app->item_lines->len;
	for (i = 0; i < n; i++)
	{
		gint item = g_array_index(app->item_lines, gint, i);

		if (item >= 0 && g_strcmp0(((AiTuiListItem *)g_ptr_array_index(app->items, item))->id, app->s->id) == 0 && current < 0)
			current = (gint)i;
	}
	/* The one that is open is kept in view until the wheel says otherwise. */
	if (!app->sidebar_scrolled && current >= 0)
	{
		if (current < (gint)app->sidebar_scroll + 1)
			app->sidebar_scroll = (guint)MAX(0, current - 1);
		else if (current + 1 >= (gint)app->sidebar_scroll + r->h)
			app->sidebar_scroll = (guint)(current + 2 - r->h);
	}
	app->sidebar_scroll = MIN(app->sidebar_scroll, n > (guint)r->h ? n - (guint)r->h : 0);
	for (i = 0; i < (guint)r->h; i++)
	{
		guint line = app->sidebar_scroll + i;
		gint item = line < n ? g_array_index(app->item_lines, gint, line) : -1;
		gboolean is_current = item >= 0 && g_strcmp0(((AiTuiListItem *)g_ptr_array_index(app->items, item))->id, app->s->id) == 0;
		Look look = PLAIN;

		look.surface = is_current;
		if (is_current)
			fill_rect(r->y + (gint)i, r->x, 1, r->w - 1, theme_attr(PAIR_SURFACE));
		if (is_current)
			chrome_text(r->y + (gint)i, r->x, 1, g_get_charset(NULL) ? "▌" : "#", theme_attr(PAIR_PANEL_ACCENT));
		if (line < n)
			draw_text_line(r->y + (gint)i, r->x + 1, r->w - 3, text, line, &look);
		chrome_text(r->y + (gint)i, r->x + r->w - 1, 1, g_get_charset(NULL) ? "│" : "|", attr_for_tag(AI_STYLE_DIM));
	}
}

static void
draw_page(App *app)
{
	const Rect *r = &app->page;
	PageView *view = page_top(app);
	g_autofree gchar *name = NULL;
	g_autofree gchar *title = NULL;
	attr_t frame = app->page_focus ? theme_attr(PAIR_ACCENT) : attr_for_tag(AI_STYLE_DIM);
	gint i, rows = r->h - 2;
	guint n;

	if (view == NULL || r->h < 3)
		return;
	page_layout(app, view, (guint)(r->w - 4), (guint)rows);
	fill_rect(r->y, r->x, r->h, r->w, attr_for_tag(AI_STYLE_DEFAULT));
	draw_frame(r, frame);
	name = view->klass->dup_title != NULL ? view->klass->dup_title(view->page) : NULL;
	title = app->pages->len > 1 ? g_strdup_printf(" %s  (+%u) ", name != NULL ? name : view->klass->title, app->pages->len - 1)
		: g_strdup_printf(" %s ", name != NULL ? name : view->klass->title);
	chrome_text(r->y, r->x + 2, r->w - 4, title, frame | A_BOLD);
	n = ai_tui_count_lines(view->rendered);
	for (i = 0; i < rows; i++)
	{
		Look look = PLAIN;

		look.selected = FALSE;
		if (view->cursor != G_MAXUINT && view->scroll + (guint)i == view->cursor && app->page_focus)
			chrome_text(r->y + 1 + i, r->x + 1, 1, g_get_charset(NULL) ? "▌" : ">", theme_attr(PAIR_ACCENT));
		draw_text_line(r->y + 1 + i, r->x + 2, r->w - 4, view->rendered, view->scroll + (guint)i, &look);
	}
	if (n > (guint)rows)
	{
		g_autofree gchar *place = g_strdup_printf(" %u%% ", MIN(100, (view->scroll + (guint)rows) * 100 / n));

		chrome_text(r->y + r->h - 1, r->x + r->w - (gint)strlen(place) - 2, (gint)strlen(place), place, frame);
	}
	if (app->page_focus && view->klass->hints != NULL)
	{
		g_autofree gchar *words = key_words(app, view->klass->hints);
		g_autofree gchar *hints = g_strdup_printf(" %s ", words);

		chrome_text(r->y + r->h - 1, r->x + 2, r->w - 10, hints, attr_for_tag(AI_STYLE_DIM));
	}
}

/* The details: a projection of live state, not a second model of it.  What
 * is missing is named rather than shown as an invented zero. */
static void
draw_panel(App *app)
{
	Session *s = app->s;
	const Rect *r = &app->panel;
	GObject *provider = ai_conversation_get_provider(s->conversation);
	AiToolExecutor *exec = ai_conversation_get_executor(s->conversation);
	AiBrigade *brigade = ai_conversation_get_brigade(s->conversation);
	g_autoptr(GList) agents = brigade != NULL ? ai_brigade_list(brigade) : NULL;
	AiLoopSchedule *schedule = ai_loop_runner_get_schedule(s->loops);
	guint loops = ai_loop_schedule_count_live(schedule, AI_LOOP_KIND_LOOP);
	guint goals = ai_loop_schedule_count_live(schedule, AI_LOOP_KIND_GOAL);
	g_auto(GStrv) links = ai_work_session_dup_links(s->work);
	attr_t heading = theme_attr(PAIR_PANEL_ACCENT) | A_BOLD, plain = theme_attr(PAIR_SURFACE), dim = attr_for_tag_on(AI_STYLE_DIM, TRUE);
	gint x = r->x + 2, y = r->y + 1, w = r->w - 4;
	guint n = ai_tool_executor_get_n_todos(exec), i, shown = 0;
	gint64 now = g_get_real_time();
	GList *l;

	if (r->h <= 0)
		return;
	fill_rect(r->y, r->x, r->h, r->w, plain);
	y = panel_text(y, x, w, "SESSION", heading, FALSE);
	y = panel_text(y, x, w, ai_provider_get_name(AI_PROVIDER(provider)), plain, FALSE);
	y = panel_text(y, x, w, current_model_id(provider) != NULL ? current_model_id(provider) : "Provider default model", plain | A_BOLD, FALSE);
	y = panel_project(y, x, w, work_field(s->work, "project"), work_field(s->work, "branch"), plain);
	{
		g_autofree gchar *text = ai_context_meter_dup_text(ai_conversation_get_context_meter(s->conversation));

		if (text != NULL && *text != '\0')
			y = panel_text(y, x, w, text, plain, FALSE);
	}
	ai_quota_refresh(&app->usage, provider, app->running && !app->dashboard);
	y = panel_usage(y + 1, x, w, &app->usage, heading, plain);

	app->link_first_row = app->link_last_row = -1;
	if (links[0] != NULL || app->work_notice != NULL)
	{
		y = panel_text(y + 1, x, w, "LINKED WORK / ^] open", heading, FALSE);
		app->link_first_row = y;
		/* One clickable row per link; /links shows full URLs. */
		for (i = 0; links[i] != NULL && y < LINES - 5; i++)
		{
			const gchar *title = ai_work_session_get_link_title(s->work, links[i]);
			const gchar *state = ai_work_session_get_link_state(s->work, links[i]);
			g_autofree gchar *url = g_strdup(links[i]);
			g_autofree gchar *label = NULL;
			const gchar *number;

			if (g_str_has_suffix(url, "/"))
				url[strlen(url) - 1] = '\0';
			number = strrchr(url, '/');
			label = g_strdup_printf("%s #%s %s %s", strstr(links[i], "/issues/") != NULL ? "ISSUE" : "PR",
				number != NULL ? number + 1 : "?", state != NULL ? state : "unfetched", title != NULL ? title : links[i]);
			chrome_text(y++, x, w, label, heading | A_UNDERLINE);
		}
		app->link_last_row = y;
		if (app->work_notice != NULL)
			y = panel_text(y, x, w, app->work_notice, attr_for_tag_on(AI_STYLE_ERROR, TRUE), FALSE);
	}
	{
		AiTranscript *transcript = ai_conversation_get_transcript(s->conversation);
		gint at;

		for (at = (gint)ai_transcript_get_n_blocks(transcript) - 1; at >= 0; at--)
		{
			AiViewBlock *block = ai_transcript_get_block(transcript, (guint)at);

			if (AI_IS_VIEW_STATUS_BLOCK(block) &&
			    ai_view_status_block_get_status_kind(AI_VIEW_STATUS_BLOCK(block)) == AI_VIEW_STATUS_USAGE)
			{
				y = panel_text(y + 1, x, w, "LATEST TURN", heading, FALSE);
				y = panel_text(y, x, w, ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(block)), plain, FALSE);
				break;
			}
		}
	}
	/* Words from the library, the same ones ai-gui and `ai loop list` print. */
	if (loops + goals > 0)
	{
		g_autofree gchar *title = g_strdup_printf("LOOPS %u / GOALS %u", loops, goals);

		y = panel_text(y + 1, x, w, title, heading, FALSE);
		for (i = 0; i < ai_loop_schedule_get_n_tasks(schedule) && shown < 3 && y < LINES - 6; i++)
		{
			g_autofree gchar *excerpt = NULL;
			g_autofree gchar *status = NULL;

			if (ai_loop_state_is_final(ai_loop_schedule_get_state(schedule, i)))
				continue;
			excerpt = ai_loop_schedule_dup_excerpt(schedule, i);
			status = ai_loop_schedule_dup_status(schedule, i, now);
			y = panel_text(y, x, w, excerpt, plain, TRUE);
			y = panel_text(y, x + 2, w - 2, status, dim, FALSE);
			shown++;
		}
		if (loops + goals > shown)
		{
			g_autofree gchar *more = g_strdup_printf("+%u more /loop list /goal list", loops + goals - shown);

			y = panel_text(y, x, w, more, plain, FALSE);
		}
	}
	if (n > 0)
	{
		g_autofree gchar *title = g_strdup_printf("TODOS / %u", n);

		y = panel_text(y + 1, x, w, title, heading, FALSE);
		for (i = 0; i < n && y < LINES - 5; i++)
		{
			const gchar *label = NULL;
			AiTodoState state;
			g_autofree gchar *line = NULL;

			ai_tool_executor_get_todo_fields(exec, i, &label, &state);
			line = g_strdup_printf("%s %s", state == AI_TODO_COMPLETED ? "[x]" : state == AI_TODO_IN_PROGRESS ? "[>]" : "[ ]", label);
			y = panel_text(y, x, w, line, state == AI_TODO_COMPLETED ? dim : plain, FALSE);
		}
	}
	if (agents != NULL)
	{
		g_autofree gchar *title = g_strdup_printf("AGENTS / %u", g_list_length(agents));

		y = panel_text(y + 1, x, w, title, heading, FALSE);
		for (l = agents; l != NULL && y < LINES - 3; l = l->next)
		{
			g_autofree gchar *line = g_strdup_printf("%s: %s", ai_agent_get_id(l->data),
				ai_agent_state_to_string(ai_agent_get_state(l->data)));

			y = panel_text(y, x, w, line, plain, TRUE);
		}
	}
	if (y < LINES - 6)
	{
		gboolean local = ai_conversation_get_local_tools(s->conversation);
		g_autofree gchar *tools = local ? g_strdup_printf("%u local tools", g_list_length(ai_tool_executor_get_tools(exec)))
			: g_strdup(AI_IS_CLI_CLIENT(provider) ? "Managed by provider CLI" : "Local tools disabled");

		y = panel_text(y + 1, x, w, "TOOLS", heading, FALSE);
		y = panel_text(y, x, w, tools, plain, FALSE);
		y = panel_text(y, x, w, mode_text(s), plain, FALSE);
	}
	if (y < LINES - 5)
	{
		y = panel_text(y + 1, x, w, "THEME", heading, FALSE);
		panel_text(y, x, w, app->theme->name, plain, FALSE);
	}
}

/* ================================================================
 * The minibuffer
 * ================================================================ */

static void
draw_minibuffer(App *app, gint *cursor_y, gint *cursor_x)
{
	gint line = -1, column = 0;
	guint i;
	g_autoptr(GPtrArray) lines = ai_tui_mini_layout(app->minibuffer, (guint)COLS, (guint)MAX(1, MIN(LINES - 1, LINES * 2 / 3)),
		app->mini_secret, &line, &column);

	g_array_set_size(app->mini_rows, 0);
	app->mini_top = LINES - (gint)lines->len;
	for (i = 0; i < lines->len; i++)
	{
		AiTuiMiniLine *each = g_ptr_array_index(lines, i);
		gint y = app->mini_top + (gint)i;
		Look look = ON_SURFACE;

		fill_rect(y, 0, 1, COLS, theme_attr(each->selected ? PAIR_SELECTION : PAIR_SURFACE));
		look.selected = each->selected;
		draw_text_line(y, 0, COLS, each->text, 0, &look);
		if (each->kind == AI_TUI_MINI_MATCH)
		{
			g_array_append_val(app->mini_rows, y);
			g_array_append_val(app->mini_rows, each->match);
		}
	}
	if (line >= 0)
	{
		*cursor_y = app->mini_top + line;
		*cursor_x = MIN(column, COLS - 1);
	}
}

/* ================================================================
 * A frame
 * ================================================================ */

static void
app_redraw(App *app)
{
	gint cursor_y = -1, cursor_x = 0;

	if (app->suspended)
		return;
	graphics_begin(app);
	app_layout(app);
	bkgdset(' ' | attr_for_tag(AI_STYLE_DEFAULT));
	erase();
	if (app->tiny)
	{
		chrome_text(0, 0, COLS, asks_count(app, NULL) > 0 ? "A question is waiting" : "ai-tui: resize to 32x9", A_BOLD);
		if (LINES > 1)
			chrome_text(1, 0, COLS, "Draft preserved. ^C ^C quit", A_NORMAL);
	}
	else if (app->dashboard)
		work_draw(app);
	else
	{
		draw_header(app);
		draw_transcript(app);
		/* The map's column depends on how long it turned out to be. */
		if ((app->map.h > 0) != (app->transcript.h >= 8 && app->status.w >= 60 && (gint)app->s->row_count > app->transcript.h))
			app_schedule_redraw(app);
		draw_completion(app);
		draw_sidebar(app);
		draw_panel(app);
		draw_page(app);
		draw_ask(app);
		draw_status(app);
		draw_composer(app, &cursor_y, &cursor_x);
		draw_keys(app);
		if (app->page_focus || app->ask_focus || app->normal)
			cursor_y = -1;
	}
	if (!app->tiny)
		draw_minibuffer(app, &cursor_y, &cursor_x);
	curs_set(cursor_y >= 0 ? 1 : 0);
	if (cursor_y >= 0)
		move(cursor_y, cursor_x);
	/* A frame at once, where the terminal can: 2026 is "hold what I write
	 * until I say so", and nothing to one that does not know it. */
	fputs("\033[?2026h", stdout);
	fflush(stdout);
	refresh();
	graphics_end(app);
	fputs("\033[?2026l", stdout);
	fflush(stdout);
	sync_spinner(app);
}

static gboolean
on_redraw_idle(gpointer user_data)
{
	App *app = user_data;

	app->redraw_id = 0;
	if (app->running)
		app_redraw(app);
	return G_SOURCE_REMOVE;
}

/*
 * One redraw for each turn of the loop: a streamed reply changes its block
 * with every token, and drawing each would spend the turn in refresh().
 */
static void
app_schedule_redraw(App *app)
{
	if (app->redraw_id == 0 && app->running)
		app->redraw_id = g_idle_add(on_redraw_idle, app);
}
