/*
 * tui-page-test.h - A host for one page, without a terminal
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The page gets a real conversation, minibuffer and action table over a
 * directory of its own.  page_text() is what every test looks through, and
 * it checks what must hold for every page at every width: no line wider
 * than it may be, no control character, spans in order and on character
 * borders, a cursor line that exists.
 */

#pragma once

#include "test-vcs-util.h"

#include "ai-tui-page-util.h"

typedef struct
{
	VcsFixture       vcs;
	AiTuiHost        host;
	AiConversation  *conversation;
	AiWorkSession   *work;
	AiMinibuffer    *minibuffer;
	AiKeymap        *keymap;
	AiActions       *actions;
	AiMockProvider  *provider;
	gchar           *directory;
	gchar           *message;
	gchar           *composed;
	gchar           *opened;
	gchar           *suspended;
	GPtrArray       *submitted;
	guint            redraws;
	gpointer         closed;
	gboolean         replaces;    /* open_page() and compose() end the page that calls */
	gpointer         page;
	const AiTuiPageClass *klass;
} PageFixture;

static inline AiConversation *page_get_conversation(gpointer d) { return ((PageFixture *)d)->conversation; }
static inline AiWorkSession *page_get_work(gpointer d) { return ((PageFixture *)d)->work; }
static inline const gchar *page_get_directory(gpointer d) { return ((PageFixture *)d)->directory; }
static inline AiMinibuffer *page_get_minibuffer(gpointer d) { return ((PageFixture *)d)->minibuffer; }
static inline AiActions *page_get_actions(gpointer d) { return ((PageFixture *)d)->actions; }
static inline void page_redraw(gpointer d) { ((PageFixture *)d)->redraws++; }
static inline void page_close(gpointer d, gpointer page) { ((PageFixture *)d)->closed = page; }

static inline void
page_message(gpointer d, const gchar *text)
{
	PageFixture *f = d;

	g_free(f->message);
	f->message = g_strdup(text);
}

static inline void
page_compose(gpointer d, const gchar *text)
{
	PageFixture *f = d;

	g_free(f->composed);
	f->composed = g_strdup(text);
	if (f->replaces && f->page != NULL)
	{
		f->klass->destroy(f->page);
		f->page = NULL;
	}
}

static inline void
page_submit(gpointer d, const gchar *text)
{
	g_ptr_array_add(((PageFixture *)d)->submitted, g_strdup(text));
}

static inline gboolean
page_open_other(gpointer d, const gchar *id, const gchar *argument)
{
	PageFixture *f = d;

	g_free(f->opened);
	f->opened = g_strdup_printf("%s %s", id, argument != NULL ? argument : "");
	if (f->replaces && f->page != NULL)
	{
		f->klass->destroy(f->page);
		f->page = NULL;
	}
	return TRUE;
}

static inline gboolean
page_suspend(gpointer d, const gchar * const *argv, GError **error)
{
	PageFixture *f = d;

	(void)error;
	g_free(f->suspended);
	f->suspended = g_strjoinv(" ", (gchar **)argv);
	return TRUE;
}

static inline void
page_spin(void)
{
	guint i;

	for (i = 0; i < 50 && g_main_context_iteration(NULL, FALSE); i++)
		;
}

/* A session is a directory looked at by git, so it is made on first use. */
static inline void
page_set_up(PageFixture *f, gconstpointer data)
{
	vcs_set_up(&f->vcs, data);
	f->directory = g_strdup(f->vcs.repo);
	f->provider = ai_mock_provider_new();
	f->conversation = ai_conversation_new(G_OBJECT(f->provider));
	ai_conversation_set_working_directory(f->conversation, f->directory);
	f->work = ai_work_session_new(f->directory);
	f->minibuffer = ai_minibuffer_new();
	f->keymap = g_object_new(AI_TYPE_KEYMAP, "frontend", AI_KEYMAP_FRONTEND_TERMINAL, NULL);
	f->actions = ai_actions_new(f->minibuffer, f->keymap);
	f->submitted = g_ptr_array_new_with_free_func(g_free);
	f->host.data = f;
	f->host.get_conversation = page_get_conversation;
	f->host.get_work = page_get_work;
	f->host.get_directory = page_get_directory;
	f->host.get_minibuffer = page_get_minibuffer;
	f->host.get_actions = page_get_actions;
	f->host.message = page_message;
	f->host.redraw = page_redraw;
	f->host.compose = page_compose;
	f->host.submit = page_submit;
	f->host.open_page = page_open_other;
	f->host.close_page = page_close;
	f->host.suspend = page_suspend;
}

static inline void
page_shut(PageFixture *f)
{
	if (f->page != NULL)
		f->klass->destroy(f->page);
	f->page = NULL;
}

static inline void
page_tear_down(PageFixture *f, gconstpointer data)
{
	guint i;

	page_shut(f);
	/* what was cancelled still has to come home */
	for (i = 0; i < 20; i++)
	{
		page_spin();
		g_usleep(2000);
	}
	g_clear_object(&f->actions);
	g_clear_object(&f->keymap);
	g_clear_object(&f->minibuffer);
	g_clear_object(&f->conversation);
	g_clear_object(&f->provider);
	g_clear_object(&f->work);
	page_spin();
	g_ptr_array_unref(f->submitted);
	g_free(f->directory);
	g_free(f->message);
	g_free(f->composed);
	g_free(f->opened);
	g_free(f->suspended);
	vcs_tear_down(&f->vcs, data);
}

static inline gpointer
page_open(PageFixture *f, const gchar *id, const gchar *argument)
{
	page_shut(f);
	f->klass = ai_tui_page_find(id);
	g_assert_nonnull(f->klass);
	f->page = f->klass->create(&f->host, argument);
	g_assert_nonnull(f->page);
	return f->page;
}

/* What is on the page, after checking what every page promises. */
static inline gchar *
page_text_at(PageFixture *f, guint width, guint *cursor)
{
	guint cursor_line = G_MAXUINT;
	AiRenderedText *text = f->klass->render(f->page, width, 40, &cursor_line);
	const gchar *bytes = ai_rendered_text_get_text(text);
	g_auto(GStrv) lines = g_strsplit(bytes, "\n", -1);
	guint length = ai_rendered_text_get_length(text);
	guint at = 0;
	guint i;
	const gchar *p;
	gchar *copy;

	g_assert_true(g_utf8_validate(bytes, -1, NULL));
	for (i = 0; lines[i] != NULL; i++)
		if (ai_style_text_width(lines[i]) > width)
			g_error("%s: %u columns where %u are allowed: %s", f->klass->id, ai_style_text_width(lines[i]), width, lines[i]);
	if (cursor_line != G_MAXUINT)
		g_assert_cmpuint(cursor_line, <, i);
	for (p = bytes; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		g_assert_true(c == '\n' || (c >= 0x20 && (c < 0x7f || c >= 0xa0)));
		g_assert_false(c >= 0x202a && c <= 0x202e);
		g_assert_false(c >= 0x2066 && c <= 0x2069);
	}
	for (i = 0; i < ai_rendered_text_get_n_spans(text); i++)
	{
		guint start, len;

		g_assert_true(ai_rendered_text_get_span(text, i, &start, &len, NULL));
		g_assert_cmpuint(len, >, 0);
		g_assert_cmpuint(start, >=, at);
		g_assert_cmpuint(start + len, <=, length);
		g_assert_true((bytes[start] & 0xc0) != 0x80 && (bytes[start + len] & 0xc0) != 0x80);
		at = start + len;
	}
	if (cursor != NULL)
		*cursor = cursor_line;
	copy = g_strdup(bytes);
	ai_rendered_text_unref(text);
	return copy;
}

/* Every width is tried; the answer is the one at 100. */
static inline gchar *
page_text(PageFixture *f)
{
	static const guint widths[] = { 160, 61, 24, 8 };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(widths); i++)
		g_free(page_text_at(f, widths[i], NULL));
	return page_text_at(f, 100, NULL);
}

static inline gboolean
page_has(PageFixture *f, const gchar *needle)
{
	g_autofree gchar *text = page_text_at(f, 100, NULL);

	return strstr(text, needle) != NULL;
}

static inline void
page_wait(PageFixture *f, const gchar *needle)
{
	gint64 until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (!page_has(f, needle))
	{
		if (g_get_monotonic_time() > until)
		{
			g_autofree gchar *text = page_text_at(f, 100, NULL);

			g_error("%s never said \"%s\". It says:\n%s\n(message: %s)", f->klass->id, needle, text, f->message);
		}
		page_spin();
		g_usleep(1000);
	}
	g_free(page_text(f));
}

#define page_until(f, condition) \
	G_STMT_START { \
		gint64 until_ = g_get_monotonic_time() + 20 * G_USEC_PER_SEC; \
		while (!(condition)) \
		{ \
			if (g_get_monotonic_time() > until_) \
				g_error("%s:%d: never: %s (message: %s)\n%s", __FILE__, __LINE__, #condition, (f)->message, \
				        page_text_at((f), 100, NULL)); \
			page_spin(); \
			g_usleep(1000); \
		} \
	} G_STMT_END

static inline void
page_press(PageFixture *f, const gchar *keys)
{
	g_auto(GStrv) each = g_strsplit(keys, " ", -1);
	guint i;

	for (i = 0; each[i] != NULL; i++)
		if (!f->klass->key(f->page, each[i]))
			g_error("%s does not take %s", f->klass->id, each[i]);
}

/* The line the cursor is on. */
static inline gchar *
page_line(PageFixture *f)
{
	guint cursor = G_MAXUINT;
	g_autofree gchar *text = page_text_at(f, 100, &cursor);
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);

	return cursor != G_MAXUINT ? g_strdup(lines[cursor]) : g_strdup("");
}

/* Moves down to the first line with a text. */
static inline void
page_go(PageFixture *f, const gchar *needle)
{
	g_autofree gchar *last = NULL;
	guint i;

	f->klass->key(f->page, "<");
	for (i = 0; i < 2000; i++)
	{
		g_autofree gchar *line = page_line(f);

		if (strstr(line, needle) != NULL)
			return;
		page_press(f, "j");
	}
	last = page_text_at(f, 100, NULL);
	g_error("%s has no line with \"%s\" for the cursor:\n%s", f->klass->id, needle, last);
}

/* Types into the prompt that is open and presses RET. */
static inline void
page_answer(PageFixture *f, const gchar *text)
{
	const gchar *old;

	g_assert_cmpint(ai_minibuffer_get_state(f->minibuffer), ==, AI_MINIBUFFER_PROMPT);
	old = ai_minibuffer_get_input(f->minibuffer);
	if (old != NULL && *old != '\0')
		ai_minibuffer_handle_key(f->minibuffer, "C-u");
	if (*text != '\0')
		ai_minibuffer_insert(f->minibuffer, text);
	ai_minibuffer_handle_key(f->minibuffer, "RET");
}

static inline void
page_expect_prompt(PageFixture *f, const gchar *needle)
{
	const gchar *prompt;

	page_until(f, ai_minibuffer_get_state(f->minibuffer) == AI_MINIBUFFER_PROMPT);
	prompt = ai_minibuffer_get_prompt(f->minibuffer);
	if (strstr(prompt, needle) == NULL)
		g_error("%s asks \"%s\", not \"%s\"", f->klass->id, prompt, needle);
}

/* A stray Enter must not do it; only going to "Yes" does. */
static inline void
page_confirm(PageFixture *f, const gchar *needle)
{
	page_expect_prompt(f, needle);
	page_answer(f, "Yes");
}

static inline gboolean
page_beat(gpointer data)
{
	(*(guint *)data)++;
	return G_SOURCE_CONTINUE;
}

/* The loop keeps turning for @ms while something the page needs stalls. */
static inline void
page_assert_heartbeat(guint ms)
{
	guint beats = 0;
	guint source = g_timeout_add(5, page_beat, &beats);
	gint64 until = g_get_monotonic_time() + ms * 1000;
	gint64 last = g_get_monotonic_time();
	gint64 worst = 0;

	while (g_get_monotonic_time() < until)
	{
		g_main_context_iteration(NULL, TRUE);
		worst = MAX(worst, g_get_monotonic_time() - last);
		last = g_get_monotonic_time();
	}
	g_source_remove(source);
	g_assert_cmpuint(beats, >=, ms / 50);
	g_assert_cmpint(worst, <, 500 * 1000);
}

/* ---- a forge that is a script ------------------------------------------- */

/* gh, glab and tea write down what they were asked and answer from a file
 * named after the last argument; "stall" makes them hang. */
static const gchar page_forge_stub[] G_GNUC_UNUSED =
	"#!/bin/sh\n"
	"n=$(ls \"$HOME/calls\" | wc -l)\n"
	"call=\"$HOME/calls/$(printf %03d \"$n\")\"\n"
	"{ printf '%s' \"${0##*/}\"; for a in \"$@\"; do printf ' %s' \"$a\"; last=\"$a\"; done; echo; } > \"$call\"\n"
	"case \" $* \" in *' --input - '*|*' @- '*) cat >> \"$call\" ;; esac\n"
	"[ -f \"$HOME/answers/stall\" ] && exec sleep 30\n"
	"case \" $* \" in *vnd.github.diff*) cat \"$HOME/answers/Accept: application/vnd.github.diff\"; exit ;; esac\n"
	"[ \"$1\" = login ] && last=login\n"
	"name=$(printf '%s' \"$last\" | tr '/?&=%' '_____')\n"
	"if [ -f \"$HOME/answers/$name.fail\" ]; then cat \"$HOME/answers/$name.fail\" >&2; exit 1; fi\n"
	"if [ -f \"$HOME/answers/moved\" ] && [ \"$name\" = repos_o_r_pulls_7 ]; then\n"
	"  sed 's/1234567890123456789012345678901234567890/bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb/' \"$HOME/answers/$name\"; exit; fi\n"
	"if [ -f \"$HOME/answers/$name\" ]; then cat \"$HOME/answers/$name\"; else echo '{\"id\":1}'; fi\n";

static inline void
page_forge(PageFixture *f)
{
	static const gchar *const names[] = { "gh", "glab", "tea" };
	g_autofree gchar *bin = g_build_filename(f->vcs.root, "bin", NULL);
	g_autofree gchar *calls = g_build_filename(f->vcs.root, "calls", NULL);
	const gchar *path = g_getenv("PATH");
	gsize i;

	g_mkdir_with_parents(calls, 0755);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		vcs_write_script(bin, names[i], page_forge_stub);
	if (!g_str_has_prefix(path, bin))
	{
		g_autofree gchar *longer = g_strconcat(bin, ":", path, NULL);

		g_setenv("PATH", longer, TRUE);
	}
}

static inline void
page_forge_answer(PageFixture *f, const gchar *name, const gchar *text)
{
	g_autofree gchar *dir = g_build_filename(f->vcs.root, "answers", NULL);

	vcs_write(dir, name, text);
}

/* Every call so far, one under another. */
static inline gchar *
page_forge_calls(PageFixture *f)
{
	g_autofree gchar *dir = g_build_filename(f->vcs.root, "calls", NULL);
	GString *all = g_string_new(NULL);
	guint i;

	for (i = 0; ; i++)
	{
		g_autofree gchar *name = g_strdup_printf("%03u", i);
		g_autofree gchar *text = vcs_read(dir, name);

		if (text == NULL)
			break;
		g_string_append_printf(all, "%s\n", text);
	}
	return g_string_free(all, FALSE);
}

static inline void
page_test_init(int *argc, char ***argv)
{
	g_setenv("EDITOR", "vi", TRUE);
	g_unsetenv("VISUAL");
	g_setenv("GIT_ALLOW_PROTOCOL", "file", TRUE);
	g_test_init(argc, argv, NULL);
}

#define PAGE_TEST(path, func) \
	g_test_add(path, PageFixture, NULL, page_set_up, func, page_tear_down)
