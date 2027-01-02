/*
 * tui-page-viewer.c - Looks at one page of ai-tui without ai-tui
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Draws a page and the minibuffer with plain escape sequences, so that a
 * page can be worked on, or looked at at any width, on its own:
 *
 *   tui-page-viewer --list
 *   tui-page-viewer changes
 *   tui-page-viewer --directory ~/src/project diff uncommitted
 *   tui-page-viewer --print --width 60 usage
 *
 * The conversation behind it is a mock: nothing here asks a model. What a
 * page sends to the conversation is printed on the last line instead.
 */

#include <ai-glib.h>

#include <glib-unix.h>
#include <locale.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "ai-tui-page.h"

typedef struct
{
	AiTuiHost        host;
	AiConversation  *conversation;
	AiWorkSession   *work;
	AiMinibuffer    *minibuffer;
	AiActions       *actions;
	gchar           *directory;
	const AiTuiPageClass *klass;
	gpointer         page;
	guint            width;
	guint            height;
	guint            top;
	guint            lines;
	GSource         *draw;
	GMainLoop       *loop;
	struct termios   saved;
	gboolean         raw;
} Viewer;

/* A colour for each role; what ai-tui does from its theme. */
static const gchar *
tag_code(AiStyleTag tag)
{
	switch (tag)
	{
		case AI_STYLE_HEADING:        return "1;36";
		case AI_STYLE_SUBHEADING:     return "36";
		case AI_STYLE_STRONG:         return "1";
		case AI_STYLE_DIM:
		case AI_STYLE_GRID:
		case AI_STYLE_RULE:
		case AI_STYLE_THINKING:
		case AI_STYLE_SYNTAX_COMMENT: return "2";
		case AI_STYLE_ERROR:
		case AI_STYLE_TOOL_FAILED:    return "1;31";
		case AI_STYLE_REMOVED:        return "31";
		case AI_STYLE_REMOVED_WORD:   return "1;4;31";
		case AI_STYLE_ADDED_WORD:     return "1;4;32";
		case AI_STYLE_ADDED:
		case AI_STYLE_TOOL_OK:
		case AI_STYLE_TODO_DONE:
		case AI_STYLE_SYNTAX_STRING:  return "32";
		case AI_STYLE_STATUS:
		case AI_STYLE_TOOL_PENDING:
		case AI_STYLE_TODO_ACTIVE:
		case AI_STYLE_SYNTAX_NUMBER:  return "33";
		case AI_STYLE_MARKER:         return "1;34";
		case AI_STYLE_LINK:           return "4;34";
		case AI_STYLE_COMMAND:
		case AI_STYLE_MENTION:
		case AI_STYLE_SYNTAX_KEYWORD: return "35";
		case AI_STYLE_USER_PROMPT:    return "1;33";
		default:                      return NULL;
	}
}

static void
put_range(GString *out, AiRenderedText *text, guint start, guint end)
{
	const gchar *bytes = ai_rendered_text_get_text(text);
	guint at = start;

	while (at < end)
	{
		AiStyleTag tag = ai_rendered_text_get_tag_at(text, at);
		const gchar *code = tag_code(tag);
		guint to = at;

		while (to < end && ai_rendered_text_get_tag_at(text, to) == tag)
			to = (guint)(g_utf8_next_char(bytes + to) - bytes);
		if (code != NULL)
			g_string_append_printf(out, "\033[%sm", code);
		g_string_append_len(out, bytes + at, to - at);
		if (code != NULL)
			g_string_append(out, "\033[0m");
		at = to;
	}
}

/* The prompt with its candidates, or the message, or the page's keys. */
static guint
put_bottom(Viewer *self, GString *out, gboolean measure)
{
	AiMinibufferState state = ai_minibuffer_get_state(self->minibuffer);
	guint rows = 1;
	guint i, n, first;

	if (state != AI_MINIBUFFER_PROMPT)
	{
		const gchar *message = ai_minibuffer_get_message(self->minibuffer);

		if (!measure)
			g_string_append_printf(out, "\r\n\033[7m %s \033[0m", state == AI_MINIBUFFER_MESSAGE && message != NULL ? message : self->klass->hints);
		return rows;
	}
	n = MIN(ai_minibuffer_get_n_matches(self->minibuffer), 10);
	rows += n + (ai_minibuffer_get_note(self->minibuffer) != NULL);
	if (measure)
		return rows;
	if (ai_minibuffer_get_note(self->minibuffer) != NULL)
		g_string_append_printf(out, "\r\n\033[33m%s\033[0m", ai_minibuffer_get_note(self->minibuffer));
	first = ai_minibuffer_get_first_visible(self->minibuffer, 10);
	for (i = first; i < first + n; i++)
	{
		const AiCandidate *candidate = ai_minibuffer_get_match(self->minibuffer, i);

		if (candidate == NULL)
			break;
		g_string_append_printf(out, "\r\n%s %s\033[0m  \033[2m%s\033[0m",
		                       (gint)i == ai_minibuffer_get_selected(self->minibuffer) ? "\033[7m" : "",
		                       ai_candidate_get_label(candidate),
		                       ai_candidate_get_detail(candidate) != NULL ? ai_candidate_get_detail(candidate) : "");
	}
	g_string_append_printf(out, "\r\n\033[1m%s\033[0m %s", ai_minibuffer_get_prompt(self->minibuffer),
	                       ai_minibuffer_get_input(self->minibuffer));
	return rows;
}

static void
draw(Viewer *self, gboolean all)
{
	guint cursor = G_MAXUINT;
	g_autoptr(AiRenderedText) text = self->klass->render(self->page, self->width, self->height, &cursor);
	const gchar *bytes = ai_rendered_text_get_text(text);
	g_autofree gchar *title = self->klass->dup_title != NULL ? self->klass->dup_title(self->page) : g_strdup(self->klass->title);
	GString *out = g_string_new(all ? NULL : "\033[H\033[J");
	guint rows = self->height > put_bottom(self, out, TRUE) + 2 ? self->height - put_bottom(self, out, TRUE) - 1 : 1;
	guint line = 0;
	guint start = 0;

	g_string_append_printf(out, "\033[1;7m %s \033[0m", title);
	if (cursor != G_MAXUINT && !all)
	{
		if (cursor < self->top)
			self->top = cursor;
		if (cursor >= self->top + rows)
			self->top = cursor - rows + 1;
	}
	while (TRUE)
	{
		const gchar *newline = strchr(bytes + start, '\n');
		guint end = newline != NULL ? (guint)(newline - bytes) : ai_rendered_text_get_length(text);

		if (all || (line >= self->top && line < self->top + rows))
		{
			g_string_append(out, all ? "\n" : "\r\n");
			put_range(out, text, start, end);
		}
		line++;
		if (newline == NULL)
			break;
		start = end + 1;
	}
	self->lines = line;
	if (!all)
		put_bottom(self, out, FALSE);
	else
		g_string_append_c(out, '\n');
	g_print("%s", out->str);
	g_string_free(out, TRUE);
}

static gboolean
on_draw(gpointer data)
{
	Viewer *self = data;

	g_clear_pointer(&self->draw, g_source_unref);
	if (self->page != NULL && self->raw)
		draw(self, FALSE);
	/* --print: a page reads what is open only once it is drawn */
	else if (self->page != NULL)
		ai_rendered_text_unref(self->klass->render(self->page, self->width, self->height, NULL));
	return G_SOURCE_REMOVE;
}

static void
redraw(gpointer data)
{
	Viewer *self = data;

	if (self->draw != NULL)
		return;
	self->draw = g_idle_source_new();
	g_source_set_callback(self->draw, on_draw, self, NULL);
	g_source_attach(self->draw, NULL);
}

static void
set_raw(Viewer *self, gboolean raw)
{
	struct termios mode;

	if (raw == self->raw)
		return;
	self->raw = raw;
	if (raw)
	{
		tcgetattr(STDIN_FILENO, &self->saved);
		mode = self->saved;
		cfmakeraw(&mode);
		tcsetattr(STDIN_FILENO, TCSANOW, &mode);
		g_print("\033[?1049h\033[?25l");
	}
	else
	{
		tcsetattr(STDIN_FILENO, TCSANOW, &self->saved);
		g_print("\033[?25h\033[?1049l");
	}
}

/* ---- the host --------------------------------------------------------------- */

static AiConversation *get_conversation(gpointer data) { return ((Viewer *)data)->conversation; }
static AiWorkSession *get_work(gpointer data) { return ((Viewer *)data)->work; }
static const gchar *get_directory(gpointer data) { return ((Viewer *)data)->directory; }
static AiMinibuffer *get_minibuffer(gpointer data) { return ((Viewer *)data)->minibuffer; }
static AiActions *get_actions(gpointer data) { return ((Viewer *)data)->actions; }

static void
message(gpointer data, const gchar *text)
{
	ai_minibuffer_message(((Viewer *)data)->minibuffer, text);
}

static void
compose(gpointer data, const gchar *text)
{
	g_autofree gchar *said = g_strdup_printf("(to the composer) %s", text);

	g_strdelimit(said, "\n", ' ');
	message(data, said);
}

static void
submit(gpointer data, const gchar *text)
{
	g_autofree gchar *said = g_strdup_printf("(would be sent) %s", text);

	g_strdelimit(said, "\n", ' ');
	message(data, said);
}

static gboolean
open_page(gpointer data, const gchar *id, const gchar *argument)
{
	Viewer *self = data;
	const AiTuiPageClass *klass = ai_tui_page_find(id);
	gpointer page;

	if (klass == NULL)
		return FALSE;
	page = klass->create(&self->host, argument);
	if (page == NULL)
		return FALSE;
	if (self->page != NULL)
		self->klass->destroy(self->page);
	self->klass = klass;
	self->page = page;
	self->top = 0;
	redraw(self);
	return TRUE;
}

static void
close_page(gpointer data, gpointer page)
{
	(void)page;
	g_main_loop_quit(((Viewer *)data)->loop);
}

static gboolean
suspend(gpointer data, const gchar * const *argv, GError **error)
{
	Viewer *self = data;
	gboolean was = self->raw;
	gboolean ok;

	set_raw(self, FALSE);
	ok = g_spawn_sync(NULL, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_CHILD_INHERITS_STDIN, NULL, NULL,
	                  NULL, NULL, NULL, error);
	set_raw(self, was);
	redraw(self);
	return ok;
}

/* ---- keys ---------------------------------------------------------------------- */

static void
take_key(Viewer *self, const gchar *name)
{
	if (ai_minibuffer_get_state(self->minibuffer) == AI_MINIBUFFER_PROMPT)
	{
		ai_minibuffer_handle_key(self->minibuffer, name);
		redraw(self);
		return;
	}
	if (self->klass->key(self->page, name))
	{
		redraw(self);
		return;
	}
	if (strcmp(name, "q") == 0 || strcmp(name, "ESC") == 0 || strcmp(name, "C-c") == 0)
		g_main_loop_quit(self->loop);
	else if (strcmp(name, "Page_Down") == 0 || strcmp(name, "C-d") == 0)
		self->top = MIN(self->top + self->height / 2, self->lines > 0 ? self->lines - 1 : 0);
	else if (strcmp(name, "Page_Up") == 0 || strcmp(name, "C-u") == 0)
		self->top = self->top > self->height / 2 ? self->top - self->height / 2 : 0;
	redraw(self);
}

static gboolean
on_input(gint fd, GIOCondition condition, gpointer data)
{
	static const struct { const gchar *bytes; const gchar *name; } sequences[] = {
		{ "\033[A", "Up" }, { "\033[B", "Down" }, { "\033[C", "Right" }, { "\033[D", "Left" }, { "\033[H", "Home" },
		{ "\033[F", "End" }, { "\033[5~", "Page_Up" }, { "\033[6~", "Page_Down" }, { "\033[Z", "S-TAB" }
	};
	Viewer *self = data;
	gchar buffer[256];
	gssize n = read(fd, buffer, sizeof buffer - 1);
	gssize i = 0;

	(void)condition;
	if (n <= 0)
	{
		g_main_loop_quit(self->loop);
		return G_SOURCE_REMOVE;
	}
	buffer[n] = '\0';
	while (i < n)
	{
		gboolean alt = buffer[i] == '\033' && i + 1 < n;
		g_autofree gchar *name = NULL;
		gunichar c;
		gsize s;

		for (s = 0; s < G_N_ELEMENTS(sequences); s++)
			if (g_str_has_prefix(buffer + i, sequences[s].bytes))
				break;
		if (s < G_N_ELEMENTS(sequences))
		{
			take_key(self, sequences[s].name);
			i += (gssize)strlen(sequences[s].bytes);
			continue;
		}
		if (alt)
			i++;
		c = g_utf8_get_char_validated(buffer + i, n - i);
		if (c == (gunichar)-1 || c == (gunichar)-2)
		{
			i++;
			continue;
		}
		i = g_utf8_next_char(buffer + i) - buffer;
		name = ai_key_name_from_terminal(c, alt);
		if (name != NULL)
			take_key(self, name);
	}
	return G_SOURCE_CONTINUE;
}

static void
on_minibuffer(AiMinibuffer *minibuffer, gpointer data)
{
	(void)minibuffer;
	redraw(data);
}

static gboolean
on_settled(gpointer data)
{
	g_main_loop_quit(((Viewer *)data)->loop);
	return G_SOURCE_REMOVE;
}

int
main(int argc, char *argv[])
{
	static gboolean list, once;
	static gint width, wait_ms = 1500;
	static gchar *directory, *press;
	static gchar **rest;
	static const GOptionEntry entries[] = {
		{ "list", 'l', 0, G_OPTION_ARG_NONE, &list, "List the pages", NULL },
		{ "print", 'p', 0, G_OPTION_ARG_NONE, &once, "Print the page once it has loaded and stop", NULL },
		{ "width", 'w', 0, G_OPTION_ARG_INT, &width, "Columns to draw for", "N" },
		{ "wait", 0, 0, G_OPTION_ARG_INT, &wait_ms, "How long --print lets it load", "MS" },
		{ "press", 'k', 0, G_OPTION_ARG_STRING, &press, "Keys to press first, such as \"j j RET\"", "KEYS" },
		{ "directory", 'd', 0, G_OPTION_ARG_FILENAME, &directory, "The session's directory", "DIR" },
		{ G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_STRING_ARRAY, &rest, NULL, "PAGE [ARGUMENT...]" },
		{ NULL, 0, 0, 0, NULL, NULL, NULL }
	};
	g_autoptr(GOptionContext) context = g_option_context_new(NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMockProvider) provider = NULL;
	g_autoptr(AiKeymap) keymap = NULL;
	g_autofree gchar *argument = NULL;
	struct winsize size = { 0 };
	Viewer self = { 0 };
	guint i;

	setlocale(LC_ALL, "");
	g_option_context_add_main_entries(context, entries, NULL);
	g_option_context_set_summary(context, "Looks at one page of ai-tui on its own. No model is ever asked.");
	if (!g_option_context_parse(context, &argc, &argv, &error))
	{
		g_printerr("%s\n", error->message);
		return 1;
	}
	if (list || rest == NULL || rest[0] == NULL)
	{
		const AiTuiPageClass * const *pages = ai_tui_page_list();

		for (i = 0; pages[i] != NULL; i++)
			g_print("%-14s %s\n", pages[i]->id, pages[i]->title);
		return 0;
	}
	if (directory == NULL)
		directory = g_get_current_dir();
	self.directory = g_canonicalize_filename(directory, NULL);
	provider = ai_mock_provider_new();
	self.conversation = ai_conversation_new(G_OBJECT(provider));
	ai_conversation_set_working_directory(self.conversation, self.directory);
	self.work = ai_work_session_new(self.directory);
	self.minibuffer = ai_minibuffer_new();
	keymap = g_object_new(AI_TYPE_KEYMAP, "frontend", AI_KEYMAP_FRONTEND_TERMINAL, NULL);
	self.actions = ai_actions_new(self.minibuffer, keymap);
	self.loop = g_main_loop_new(NULL, FALSE);
	self.host.data = &self;
	self.host.get_conversation = get_conversation;
	self.host.get_work = get_work;
	self.host.get_directory = get_directory;
	self.host.get_minibuffer = get_minibuffer;
	self.host.get_actions = get_actions;
	self.host.message = message;
	self.host.redraw = redraw;
	self.host.compose = compose;
	self.host.submit = submit;
	self.host.open_page = open_page;
	self.host.close_page = close_page;
	self.host.suspend = suspend;
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) != 0 || size.ws_col == 0)
	{
		size.ws_col = 100;
		size.ws_row = 40;
	}
	self.width = width > 0 ? (guint)width : size.ws_col;
	self.height = size.ws_row;
	argument = rest[1] != NULL ? g_strjoinv(" ", rest + 1) : NULL;
	if (!open_page(&self, rest[0], argument))
	{
		g_printerr("There is no page \"%s\"; --list names them\n", rest[0]);
		return 1;
	}
	g_signal_connect(self.minibuffer, "changed", G_CALLBACK(on_minibuffer), &self);
	if (once)
	{
		g_auto(GStrv) keys = g_strsplit(press != NULL ? press : "", " ", -1);

		g_timeout_add((guint)wait_ms, on_settled, &self);
		g_main_loop_run(self.loop);
		for (i = 0; keys[i] != NULL; i++)
			if (*keys[i] != '\0')
				take_key(&self, keys[i]);
		if (keys[0] != NULL)
		{
			g_timeout_add(300, on_settled, &self);
			g_main_loop_run(self.loop);
		}
		draw(&self, TRUE);
	}
	else
	{
		set_raw(&self, TRUE);
		g_unix_fd_add(STDIN_FILENO, G_IO_IN | G_IO_HUP, on_input, &self);
		redraw(&self);
		g_main_loop_run(self.loop);
		set_raw(&self, FALSE);
	}
	self.klass->destroy(self.page);
	while (g_main_context_iteration(NULL, FALSE))
		;
	return 0;
}
