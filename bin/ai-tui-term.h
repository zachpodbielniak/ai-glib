/*
 * ai-tui-term.h - The terminal: its modes, its colours, putting text on it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A part of ai-tui.c.  ncurses is used for output only: keys are read by
 * tui/ai-tui-core-input.c from the terminal's own bytes.
 */

#pragma once

#include "ai-tui-app.h"
#include "ai-tui-theme.h"

/* ================================================================
 * Modes
 * ================================================================ */

/*
 * Everything switched on here is switched off by term_modes(FALSE), which
 * every way out of the program goes through: a shell left with mouse
 * reports on is unusable.
 *
 *   2004  bracketed paste     1004  focus reports
 *   1002  button and drag     1006  coordinates as numbers
 *   > 1 u, > 4 ; 1 m          kitty's and xterm's ways of telling
 *                             Shift+Enter from Enter
 */
static void
term_modes(gboolean on)
{
	const gchar *term = g_getenv("TERM");
	/* The Linux console reads "CSI u" as "restore the cursor". */
	gboolean plain = term == NULL || g_str_has_prefix(term, "linux") || g_str_equal(term, "dumb");

	fputs(on ? "\033[?2004h\033[?1004h\033[?1002h\033[?1006h" : "\033[?1006l\033[?1002l\033[?1004l\033[?2004l", stdout);
	if (!plain)
		fputs(on ? "\033[>1u\033[>4;1m" : "\033[>4m\033[<u", stdout);
	fflush(stdout);
}

/*
 * Ctrl+C, Ctrl+\, Ctrl+Z, Ctrl+S and Ctrl+Q are keys here.  In the doom
 * and emacs profiles C-c begins a sequence and C-s searches; in none and
 * vim C-c is this program's own interrupt, which stops a turn first and
 * quits last.  A "kill -INT" still arrives as a signal.
 */
static void
term_keys_raw(void)
{
	struct termios keys;

	if (tcgetattr(STDIN_FILENO, &keys) != 0)
		return;
	keys.c_cc[VQUIT] = _POSIX_VDISABLE;
	keys.c_cc[VINTR] = _POSIX_VDISABLE;
	keys.c_cc[VSUSP] = _POSIX_VDISABLE;
#ifdef VDSUSP
	keys.c_cc[VDSUSP] = _POSIX_VDISABLE;
#endif
#ifdef VLNEXT
	/* Ctrl+V attaches a picture; the line discipline would eat it. */
	keys.c_cc[VLNEXT] = _POSIX_VDISABLE;
#endif
#ifdef VDISCARD
	keys.c_cc[VDISCARD] = _POSIX_VDISABLE;
#endif
	keys.c_iflag &= ~(tcflag_t)(IXON | IXOFF);
	tcsetattr(STDIN_FILENO, TCSANOW, &keys);
}

/*
 * A warning on stderr would be written across the screen, and scroll it
 * away from what ncurses believes is there.  While the screen is up stderr
 * is a file; what it caught is printed when the terminal is back.
 */
static gint term_stderr = -1;
static gint term_caught = -1;

static void
term_catch_stderr(void)
{
	gchar path[] = "/tmp/ai-tui-stderr-XXXXXX";

	if (!isatty(STDERR_FILENO))
		return;
	term_caught = g_mkstemp(path);
	if (term_caught < 0)
		return;
	g_unlink(path);
	fflush(stderr);
	term_stderr = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
	dup2(term_caught, STDERR_FILENO);
}

static void
term_release_stderr(void)
{
	gchar bytes[4096];
	gssize n;
	gsize total = 0;

	if (term_stderr < 0)
		return;
	fflush(stderr);
	dup2(term_stderr, STDERR_FILENO);
	close(term_stderr);
	term_stderr = -1;
	lseek(term_caught, 0, SEEK_SET);
	while (total < 65536 && (n = read(term_caught, bytes, sizeof bytes)) > 0)
	{
		if (write(STDERR_FILENO, bytes, (gsize)n) < 0)
			break;
		total += (gsize)n;
	}
	close(term_caught);
	term_caught = -1;
}

static void
term_leave(App *app)
{
	app->suspended = TRUE;
	def_prog_mode();
	term_modes(FALSE);
	curs_set(1);
	endwin();
	term_release_stderr();
}

static void
term_sync_size(void)
{
	struct winsize size;

	/* GLib owns SIGWINCH, so ncurses' own resize flag is never set. */
	if (ioctl(STDIN_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row > 0 && size.ws_col > 0)
		resizeterm((gint)size.ws_row, (gint)size.ws_col);
}

static void
term_return(App *app)
{
	term_catch_stderr();
	reset_prog_mode();
	term_keys_raw();
	term_modes(TRUE);
	term_sync_size();
	/* Nothing ncurses believes about the screen is true any more. */
	clearok(curscr, TRUE);
	app->suspended = FALSE;
	app->images_shown = FALSE;
	app_schedule_redraw(app);
}

/*
 * Runs @argv with the terminal handed over, and takes it back.  The
 * child's exit status is in @status.  Turns go on meanwhile: what they
 * say waits in their pipes until the main loop turns again.
 */
static gboolean
term_suspend_with(App *app, const gchar * const *argv, const gchar * const *environ_, gint *status, GError **error)
{
	gboolean ok;

	term_leave(app);
	ok = g_spawn_sync(ai_conversation_get_working_directory(app->s->conversation), (gchar **)argv, (gchar **)environ_,
		G_SPAWN_SEARCH_PATH | G_SPAWN_CHILD_INHERITS_STDIN, NULL, NULL, NULL, NULL, status, error);
	term_return(app);
	return ok;
}

static gboolean
term_suspend(App *app, const gchar * const *argv, gint *status, GError **error)
{
	return term_suspend_with(app, argv, NULL, status, error);
}

/* Ctrl+Z: to the shell, with the terminal as it was found. */
static void
term_stop(App *app)
{
	term_leave(app);
	raise(SIGSTOP);
	term_return(app);
}

/* ================================================================
 * Colour
 * ================================================================ */

static short
pair_for_tag(AiStyleTag tag)
{
	return (short)(tag + 1);
}

/*
 * What a role looks like when the theme names no colours of its own:
 * `terminal`, and any terminal that cannot do 256, draw from the sixteen
 * the user has configured. Muted has no entry among those, so it falls
 * back to the ordinary foreground -- except for a link, which has to
 * stand out from the prose around it.
 */
static short
native_colour_for_role(AiThemeRole role, AiStyleTag tag, short fg)
{
	switch (role)
	{
		case AI_THEME_ROLE_TEXT:     return fg;
		case AI_THEME_ROLE_MUTED:    return tag == AI_STYLE_LINK ? COLOR_CYAN : fg;
		case AI_THEME_ROLE_ACCENT:   return COLOR_MAGENTA;
		case AI_THEME_ROLE_CYAN:
		case AI_THEME_ROLE_FUNCTION: return COLOR_CYAN;
		case AI_THEME_ROLE_GREEN:    return COLOR_GREEN;
		case AI_THEME_ROLE_YELLOW:
		case AI_THEME_ROLE_NUMBER:   return COLOR_YELLOW;
		case AI_THEME_ROLE_RED:      return COLOR_RED;
		case AI_THEME_ROLE_DEFAULT:
		default:                     return fg;
	}
}

/* One pair a tag, twice: on the page and on a panel.  A tag the library
 * grows is in both loops by itself, so none is ever black on black. */
static void
init_colours(App *app)
{
	const AiTheme *theme = app->theme;
	short bg = -1, surface = -1, fg = -1, accent;
	gboolean native;
	gint i;

	theme_colour = !theme_off && has_colors() && !ai_theme_is_monochrome(theme);
	theme_has_surface = FALSE;
	if (!theme_colour)
		return;
	if (start_color() == ERR)
	{
		theme_colour = FALSE;
		return;
	}
	if (use_default_colors() == ERR)
	{
		bg = surface = COLOR_BLACK;
		fg = COLOR_WHITE;
	}
	native = ai_theme_is_native(theme) || COLORS < 256;
	if (!native)
	{
		bg = theme_nearest(theme->background);
		surface = theme_nearest(theme->surface);
		fg = theme_nearest(theme->text);
	}
	if (COLORS < 8 || COLOR_PAIRS <= PAIR_PANEL_ACCENT)
	{
		theme_colour = FALSE;
		return;
	}
	theme_has_surface = COLOR_PAIRS > N_PAIRS;
	for (i = 0; i < AI_STYLE_N_TAGS; i++)
	{
		/* Which palette entry a tag uses is decided once, in
		 * src/core/ai-theme.h, so the window agrees with this. */
		AiThemeRole role = ai_theme_role_for_tag((AiStyleTag)i);
		short colour = native ? native_colour_for_role(role, (AiStyleTag)i, fg)
			: theme_nearest(ai_theme_colour(theme, role));

		if (init_pair(pair_for_tag((AiStyleTag)i), colour, bg) == ERR ||
		    (theme_has_surface && init_pair((short)PAIR_ON_SURFACE(i), colour, surface) == ERR))
		{
			theme_colour = FALSE;
			return;
		}
	}
	accent = native ? COLOR_CYAN : theme_nearest(theme->accent);
	if (init_pair(PAIR_SURFACE, fg, surface) == ERR ||
	    init_pair(PAIR_PANEL_ACCENT, accent, surface) == ERR ||
	    init_pair(PAIR_ACCENT, accent, bg) == ERR ||
	    init_pair(PAIR_SELECTION, native ? COLOR_BLACK : theme_nearest(theme->background), accent) == ERR)
		theme_colour = FALSE;
}

static attr_t
attr_for_tag_on(AiStyleTag tag, gboolean surface)
{
	attr_t attr = !theme_colour ? 0 : surface && theme_has_surface ? COLOR_PAIR(PAIR_ON_SURFACE(tag))
		: COLOR_PAIR(pair_for_tag(tag));
	AiThemeEmphasis emphasis = ai_theme_emphasis_for_tag(tag);

	if (emphasis & AI_THEME_EMPHASIS_BOLD)
		attr |= A_BOLD;
	if (emphasis & AI_THEME_EMPHASIS_UNDERLINE)
		attr |= A_UNDERLINE;
#ifdef A_ITALIC
	if (tag == AI_STYLE_EMPHASIS)
		attr |= A_ITALIC;
#endif
	/* Dim only where there is no colour: a palette already says "muted"
	 * with its muted entry. */
	if ((emphasis & AI_THEME_EMPHASIS_FAINT) && !theme_colour)
		attr |= A_DIM;
	return attr;
}

static attr_t
attr_for_tag(AiStyleTag tag)
{
	return attr_for_tag_on(tag, FALSE);
}

/* ================================================================
 * Putting text on it
 * ================================================================ */

/*
 * How a line of rendered text is drawn.  @selected is the row under a
 * cursor; [@from, @to) are columns somebody dragged over; @needle is what
 * is being searched for.
 */
typedef struct
{
	gboolean     surface;
	gboolean     selected;
	gint         from;
	gint         to;
	const AiTuiScreenRow *row;
	const gchar *needle;
} Look;

static void
fill_rect(gint y, gint x, gint h, gint w, attr_t attr)
{
	gint i;

	attrset(attr);
	for (i = 0; i < h; i++)
		if (y + i >= 0 && y + i < LINES && x < COLS && w > 0)
			mvhline(y + i, x, ' ', MIN(w, COLS - x));
}

/* Clipped, single-line chrome: an untrusted name cannot move the cursor. */
static void
chrome_text(gint y, gint x, gint width, const gchar *text, attr_t attr)
{
	g_autofree gchar *fitted = NULL;

	if (y < 0 || y >= LINES || x < 0 || x >= COLS || width <= 0)
		return;
	fitted = ai_tui_fit(text, MIN(width, COLS - x));
	attrset(attr);
	mvaddstr(y, x, fitted);
}

/* Bytes [@start, @start + @len) of @rendered at (@y, @x), at most @width
 * columns.  Returns the columns used. */
static gint
draw_rendered(gint y, gint x, gint width, AiRenderedText *rendered, guint start, guint len, const Look *look)
{
	const gchar *text = ai_rendered_text_get_text(rendered);
	guint offset = start, end = start + len;
	guint hit_start = 0, hit_end = 0;
	gboolean more = look->needle != NULL && look->row != NULL;
	gint column = 0;

	if (y < 0 || y >= LINES)
		return 0;
	while (offset < end)
	{
		const gchar *p = text + offset;
		const gchar *next = g_utf8_next_char(p);
		gunichar ch = g_utf8_get_char(p);
		gint w = ch == '\t' ? 4 : ai_tui_char_columns(ch);
		gchar cell[8];
		attr_t attr;

		if (column + w > width || x + column + w > COLS)
			break;
		if (more && offset >= hit_end)
		{
			guint hit_len = 0;

			more = ai_tui_row_find(look->row, look->needle, offset, &hit_start, &hit_len);
			hit_end = more ? hit_start + hit_len : 0;
		}
		attr = attr_for_tag_on(ai_rendered_text_get_tag_at(rendered, offset), look->surface);
		if (look->selected)
			attr = theme_attr(PAIR_SELECTION) | (attr & (A_BOLD | A_UNDERLINE));
		if ((column >= look->from && column < look->to) || (more && offset >= hit_start && offset < hit_end))
			attr = theme_attr(PAIR_SELECTION) | A_BOLD;
		attrset(attr);
		if (ch == '\t')
			mvaddstr(y, x + column, "    ");
		/* A control in somebody's output is data, never a movement. */
		else if (g_unichar_iscntrl(ch))
			mvaddch(y, x + column, ' ');
		/* Nor one that turns the line around it: seen, not obeyed. */
		else if (ai_tui_char_is_unsafe(ch))
			mvaddstr(y, x + column, "�");
		else
		{
			memcpy(cell, p, (gsize)(next - p));
			cell[next - p] = '\0';
			/* A combining mark goes with the character before it. */
			if (w == 0)
				addstr(cell);
			else
				mvaddstr(y, x + column, cell);
		}
		column += w;
		offset += (guint)(next - p);
	}
	return column;
}

/* A whole line of its own. */
static gint
draw_text_line(gint y, gint x, gint width, AiRenderedText *rendered, guint line, const Look *look)
{
	guint start, len;

	if (!ai_tui_line_range(rendered, line, &start, &len))
		return 0;
	return draw_rendered(y, x, width, rendered, start, len, look);
}

/* Explicit UTF-8 borders: terminfo's ACS turns into q and x under a
 * multiplexer. */
static void
draw_frame(const Rect *r, attr_t attr)
{
	gboolean unicode = g_get_charset(NULL);
	const gchar *vertical = unicode ? "│" : "|";
	const gchar *horizontal = unicode ? "─" : "-";
	gint i;

	attrset(attr);
	for (i = 1; i < r->w - 1; i++)
	{
		mvaddstr(r->y, r->x + i, horizontal);
		mvaddstr(r->y + r->h - 1, r->x + i, horizontal);
	}
	for (i = 1; i < r->h - 1; i++)
	{
		mvaddstr(r->y + i, r->x, vertical);
		mvaddstr(r->y + i, r->x + r->w - 1, vertical);
	}
	mvaddstr(r->y, r->x, unicode ? "╭" : "+");
	mvaddstr(r->y, r->x + r->w - 1, unicode ? "╮" : "+");
	mvaddstr(r->y + r->h - 1, r->x, unicode ? "╰" : "+");
	mvaddstr(r->y + r->h - 1, r->x + r->w - 1, unicode ? "╯" : "+");
}

/* ================================================================
 * The clipboard
 * ================================================================ */

static void
clipboard_write_done(GObject *source, GAsyncResult *result, gpointer data)
{
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, NULL, NULL, NULL);
}

/* A missing helper is silent: OSC 52 still reaches tmux and SSH. */
static void
clipboard_write(const gchar *text, gboolean primary)
{
	gboolean wayland = g_getenv("WAYLAND_DISPLAY") != NULL;
	g_autofree gchar *exe = NULL;
	g_autoptr(GSubprocess) process = NULL;
	const GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
		G_SUBPROCESS_FLAGS_STDERR_SILENCE;

	if (!wayland && g_getenv("DISPLAY") == NULL)
		return;
	exe = g_find_program_in_path(wayland ? "wl-copy" : "xclip");
	if (exe == NULL)
		return;
	process = wayland ? g_subprocess_new(flags, NULL, exe, primary ? "--primary" : NULL, NULL)
		: g_subprocess_new(flags, NULL, exe, "-selection", primary ? "primary" : "clipboard", NULL);
	if (process != NULL)
		g_subprocess_communicate_utf8_async(process, text, NULL, clipboard_write_done, NULL);
}

/* To the draft's kill buffer, the terminal's clipboard and the desktop's. */
static void
app_copy(App *app, const gchar *text, const gchar *what)
{
	g_autofree gchar *osc = NULL;
	glong n;

	if (text == NULL || *text == '\0')
	{
		app_message(app, "Nothing to copy");
		return;
	}
	g_free(app->s->draft.killed);
	app->s->draft.killed = g_strdup(text);
	osc = ai_tui_osc52(text, FALSE);
	fputs(osc, stdout);
	fflush(stdout);
	clipboard_write(text, FALSE);
	clipboard_write(text, TRUE);
	n = g_utf8_strlen(text, -1);
	app_message(app, "Copied %s (%ld character%s)", what, n, n == 1 ? "" : "s");
}
