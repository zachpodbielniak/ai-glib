/*
 * test-config-edit.c - Saving a setting leaves the rest of the file alone
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Bytes are compared, not values: what is being tested is what a parser
 * would not notice.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/ai-config.h"
#include "core/ai-error.h"
#include "providers/ai-acp-preset.h"

static gchar *directory;
static gchar *path;

static void
put(const gchar *text)
{
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gchar *
got(void)
{
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

static gboolean
save(AiConfig *config, const gchar *app, const gchar *setting, GError **error)
{
	const gchar *settings[2] = { NULL, NULL };

	settings[0] = setting;
	return ai_config_save_settings(config, app, settings, error);
}

/* One value: the exact text before and after. */
static void
test_exact(void)
{
	static const struct
	{
		const gchar *app;
		const gchar *setting;
		const gchar *before;
		const gchar *after;
	} cases[] = {
		/* the value goes, and nothing around it */
		{ NULL, "default_model=new",
		  "# mine\n\ndefault_model:   old   # why\n\n\ntimeout: 7 # s\n",
		  "# mine\n\ndefault_model:   new   # why\n\n\ntimeout: 7 # s\n" },
		/* quotes stay as they were typed, where they can */
		{ NULL, "default_model=new", "default_model: 'old'\n", "default_model: 'new'\n" },
		{ NULL, "default_model=it's", "default_model: 'old'\n", "default_model: 'it''s'\n" },
		{ NULL, "default_model=new", "default_model: \"old\"\n", "default_model: \"new\"\n" },
		{ NULL, "default_model=a: #b", "default_model: old\n", "default_model: \"a: #b\"\n" },
		{ NULL, "default_model=qwen2.5:7b", "default_model: old\n", "default_model: \"qwen2.5:7b\"\n" },
		/* words another reader would take for something else get quotes */
		{ NULL, "default_model=null", "default_model: old\n", "default_model: \"null\"\n" },
		{ NULL, "default_model=true", "default_model: old\n", "default_model: \"true\"\n" },
		{ NULL, "default_model=1.5", "default_model: old\n", "default_model: \"1.5\"\n" },
		{ NULL, "default_model=", "default_model: old\n", "default_model: \"\"\n" },
		{ NULL, "default_model=\xc3\xa9\tx\"\\", "default_model: old\n", "default_model: \"\xc3\xa9\\tx\\\"\\\\\"\n" },
		{ NULL, "updates.check=true", "updates: {check: false}\n", "updates: {check: true}\n" },
		/* characters before it, so that bytes and characters differ */
		{ NULL, "default_model=new",
		  "# \xe2\x80\x94 na\xc3\xafve \xf0\x9f\x8d\x8e\nextra: \xc3\xa9\ndefault_model: old # \xe2\x80\x94\n",
		  "# \xe2\x80\x94 na\xc3\xafve \xf0\x9f\x8d\x8e\nextra: \xc3\xa9\ndefault_model: new # \xe2\x80\x94\n" },
		/* a byte order mark */
		{ NULL, "default_model=new", "\xef\xbb\xbf" "default_model: old\n", "\xef\xbb\xbf" "default_model: new\n" },
		{ NULL, "default_model=new", "\xef\xbb\xbf# \xc3\xa9\n", "\xef\xbb\xbf# \xc3\xa9\ndefault_model: new\n" },
		/* CRLF: new lines end as the others do */
		{ NULL, "default_model=new", "a: 1\r\ndefault_model: old\r\nb: 2\r\n", "a: 1\r\ndefault_model: new\r\nb: 2\r\n" },
		{ "ai", "default_model=new", "# c\r\na: 1\r\n", "# c\r\na: 1\r\napps:\r\n  ai:\r\n    default_model: new\r\n" },
		/* tabs in comments, and between a value and its comment */
		{ NULL, "ui.keymap=vim",
		  "#\tkeys\tfor me\nui:\t# all of them\n  keymap: doom\t#\tleader\n  #\todd\n",
		  "#\tkeys\tfor me\nui:\t# all of them\n  keymap: vim\t#\tleader\n  #\todd\n" },
		/* no newline at the end */
		{ NULL, "default_model=new", "default_model: old", "default_model: new" },
		{ NULL, "updates.check=true", "timeout: 7", "timeout: 7\nupdates:\n  check: true\n" },
		{ NULL, "ui.theme=nord", "ui:\n  keymap: doom", "ui:\n  keymap: doom\n  theme: nord\n" },
		{ NULL, "ui.theme=nord", "ui:\n  keymap: doom # mine", "ui:\n  keymap: doom # mine\n  theme: nord\n" },
		/* a new key goes into its section, indented as the others there */
		{ NULL, "ui.theme=nord",
		  "ui:\n    keymap: doom # mine\n    # theme: one day\n\n# below\nupdates:\n    check: false\n",
		  "ui:\n    keymap: doom # mine\n    theme: nord\n    # theme: one day\n\n# below\nupdates:\n    check: false\n" },
		/* ... and a new section to the end, past the comments there */
		{ NULL, "updates.check=true",
		  "default_model: m\n# providers:\n#   openai:\n",
		  "default_model: m\n# providers:\n#   openai:\nupdates:\n  check: true\n" },
		{ NULL, "default_model=new", "timeout: 7\n...\n", "timeout: 7\ndefault_model: new\n...\n" },
		{ NULL, "default_model=new", "%YAML 1.1\n---\ntimeout: 7\n", "%YAML 1.1\n---\ntimeout: 7\ndefault_model: new\n" },
		/* keys that are not ours, in the order they were */
		{ "ai-tui", "ui.keymap=emacs",
		  "zeta: [1, 2]\napps:\n  other: {x: 1}   # theirs\n  ai-tui:\n    default_provider: grok\nalpha: ~\n",
		  "zeta: [1, 2]\napps:\n  other: {x: 1}   # theirs\n  ai-tui:\n    default_provider: grok\n    ui:\n      keymap: emacs\nalpha: ~\n" },
		/* flow style stays flow */
		{ "ai", "default_model=new",
		  "apps: {ai: {default_provider: grok}, other: {a: 1}} # one line\n",
		  "apps: {ai: {default_provider: grok, default_model: new}, other: {a: 1}} # one line\n" },
		{ "ai", "ui.keymap=vim", "apps: {other: {a: 1}}\n", "apps: {other: {a: 1}, ai: {ui: {keymap: vim}}}\n" },
		{ "ai", "ui.keymap=vim", "apps: {\n  other: {a: 1}, # first\n}\n", "apps: {\n  other: {a: 1}, ai: {ui: {keymap: vim}}, # first\n}\n" },
		{ NULL, "default_model=new", "{timeout: 7}\n", "{timeout: 7, default_model: new}\n" },
		/* an empty one becomes lines */
		{ NULL, "default_model=new", "{}\n", "default_model: new\n" },
		{ NULL, "default_model=new", "# top\n{} # nothing\n", "# top\ndefault_model: new # nothing\n" },
		{ NULL, "ui.keymap=vim", "ui: {}   # keys\ntimeout: 7\n", "ui:    # keys\n  keymap: vim\ntimeout: 7\n" },
		{ NULL, "ui.keymap=vim", "ui: {}\ntimeout: 7\n", "ui:\n  keymap: vim\ntimeout: 7\n" },
		/* a section whose keys are all commented out */
		{ NULL, "ui.keymap=vim", "ui:\n  # keymap: doom\ntimeout: 7\n", "ui:\n  keymap: vim\n  # keymap: doom\ntimeout: 7\n" },
		{ NULL, "ui.keymap=vim", "ui: # mine\n", "ui: # mine\n  keymap: vim\n" },
		/* a key with no value */
		{ NULL, "default_model=new", "default_model:\ntimeout: 7\n", "default_model: new\ntimeout: 7\n" },
		{ NULL, "default_model=new", "default_model: # native\n", "default_model: new # native\n" },
		{ NULL, "default_model=new", "default_model: ~\n", "default_model: new\n" },
		/* values over several lines */
		{ NULL, "default_model=new", "default_model: |\n  old\n\ntimeout: 7\n", "default_model: new\ntimeout: 7\n" },
		{ NULL, "default_model=new", "default_model: \"old\n  one\" # two\ntimeout: 7\n", "default_model: \"new\" # two\ntimeout: 7\n" },
		/* quoted and explicit keys */
		{ NULL, "default_model=new", "\"default_model\" : old\n", "\"default_model\" : new\n" },
		{ NULL, "default_model=new", "? default_model\n: old\n", "? default_model\n: new\n" },
		/* anchors elsewhere are nothing to us */
		{ NULL, "default_model=new",
		  "a: &a {x: 1}\nb: *a\ndefault_model: old\nc: &c [*a]\n",
		  "a: &a {x: 1}\nb: *a\ndefault_model: new\nc: &c [*a]\n" },
		{ NULL, "default_model=new", "default_model: &unused old\n", "default_model: new\n" },
		{ NULL, "default_model=new", "m: &m old\ndefault_model: *m\n", "m: &m old\ndefault_model: new\n" },
		/* an application that is an alias gets its own */
		{ "ai-tui", "default_model=new",
		  "base: &b # shared\n  default_provider: grok\n  default_model: 'm: 1'\napps:\n  ai: *b\n  ai-tui: *b # too\n",
		  "base: &b # shared\n  default_provider: grok\n  default_model: 'm: 1'\napps:\n  ai: *b\n  ai-tui: {default_provider: grok, default_model: \"new\"} # too\n" },
		/* nothing but comments, and nothing */
		{ NULL, "default_model=new", "# a template\n# default_model: x\n", "# a template\n# default_model: x\ndefault_model: new\n" },
		{ NULL, "default_model=new", "# a template", "# a template\ndefault_model: new\n" },
		{ NULL, "default_model=new", "", "default_model: new\n" },
		{ NULL, "default_model=new", "---\n# later\n", "---\n# later\ndefault_model: new\n" },
		/* nobody is written as a word text-generation: knows */
		{ NULL, "text-generation.provider=", "text-generation: {provider: ollama}\n", "text-generation: {provider: none}\n" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(AiConfig) config = ai_config_new_empty();
		g_autoptr(GError) error = NULL;
		g_autofree gchar *after = NULL;
		gboolean saved;

		g_test_message("%u: %s in\n%s", i, cases[i].setting, cases[i].before);
		put(cases[i].before);
		saved = save(config, cases[i].app, cases[i].setting, &error);
		g_assert_no_error(error);
		g_assert_true(saved);
		after = got();
		g_assert_cmpstr(after, ==, cases[i].after);
	}
}

/* Said already, however it is spelt: the file is not written at all. */
static void
test_unchanged(void)
{
	static const struct
	{
		const gchar *app;
		const gchar *setting;
		const gchar *text;
	} cases[] = {
		{ NULL, "default_provider=grok", "default_provider: 'grok'" },
		{ NULL, "updates.check=false", "updates: {check: false}\n" },
		{ NULL, "default_model=x", "m: &m x\ndefault_model: *m\n" },
		{ NULL, "default_model=x", "default_model: &m x\nalso: *m\n" },
		{ "ai", "default_model=x", "b: &b {default_model: x}\napps: {ai: {default_model: x}}\n" },
		{ NULL, "worktrees.cleanup=off", "worktrees: {cleanup: []}\n" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(AiConfig) config = ai_config_new_empty();
		g_autoptr(GError) error = NULL;
		g_autofree gchar *after = NULL;
		GStatBuf before_st;
		GStatBuf after_st;

		put(cases[i].text);
		g_assert_cmpint(g_chmod(path, 0640), ==, 0);
		g_assert_cmpint(g_stat(path, &before_st), ==, 0);
		g_assert_true(save(config, cases[i].app, cases[i].setting, &error));
		g_assert_no_error(error);
		after = got();
		g_assert_cmpstr(after, ==, cases[i].text);
		g_assert_cmpint(g_stat(path, &after_st), ==, 0);
		g_assert_cmpuint(before_st.st_ino, ==, after_st.st_ino);
		g_assert_cmpuint(after_st.st_mode & 0777, ==, 0640);
	}
}

/* What cannot be done alone is refused, with the reason, and not done. */
static void
test_refused(void)
{
	static const struct
	{
		const gchar *app;
		const gchar *setting;
		const gchar *text;
		const gchar *reason;
	} cases[] = {
		{ NULL, "default_model=new", "default_model: &m old\nother: *m\n", "*m" },
		{ "ai", "default_model=new", "apps: &all\n  ai: {default_model: old}\ncopy: *all\n", "*all" },
		{ "ai", "default_model=new", "apps:\n  ai: &ai {default_model: old}\n  ai-tui: *ai\n", "*ai" },
		{ NULL, "default_model=new", "timeout: 7\ntimeout: 8\n", "'timeout' is there twice, again on line 2" },
		{ NULL, "default_model=new", "ui:\n  keymap: nano\n", "ui.keymap is one of none, doom, emacs, vim, not 'nano'" },
		{ NULL, "default_model=new", "apps:\n  ai-gui:\n    ui: {permission-mode: yolo}\n", "apps.ai-gui.ui.permission-mode" },
		{ NULL, "default_model=new", "a: [1\nb: 2\n", "line " },
		{ NULL, "default_model=new", "- a\n", "a list" },
		{ NULL, "default_model=new", "{}\n---\n{}\n", "more than one document" },
		{ NULL, "default_model=new", "a: &a [*a]\n", "contains itself" },
		{ NULL, "default_model=new", "a: \xff\n", "UTF-8" },
		{ NULL, "ui.keymap=vim", "x: !thing {keymap: doom}\nui: *nobody\n", "undefined alias" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(AiConfig) config = ai_config_new_empty();
		g_autoptr(GError) error = NULL;
		g_autofree gchar *after = NULL;

		put(cases[i].text);
		g_assert_false(save(config, cases[i].app, cases[i].setting, &error));
		g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
		g_test_message("%s", error->message);
		g_assert_nonnull(strstr(error->message, cases[i].reason));
		after = got();
		g_assert_cmpstr(after, ==, cases[i].text);
		/* and the object is as it was */
		g_assert_null(ai_config_get_default_model(config));
		g_assert_cmpstr(ai_config_get_keymap(config, NULL), ==, "none");
	}
}

/* A list with an item to a line keeps the lines of those that stay. */
static void
test_lists(void)
{
	static const gchar *const two[] = { "C-c t = next-theme", "C-c q = quit", NULL };
	static const gchar *const three[] = { "C-c t = next-theme", "C-c # = usage", "C-c q = quit", NULL };
	static const gchar *const one[] = { "C-c q = quit", NULL };
	static const gchar *const none[] = { NULL };
	static const gchar *const argv[] = { "notify-send", "-a", "my agent", NULL };
	static const gchar *const words[] = { "merged", "idle", NULL };
	static const struct
	{
		const gchar        *name;
		const gchar *const *items;
		const gchar        *before;
		const gchar        *after;
	} cases[] = {
		{ "ui.bindings", three,
		  "ui:\n  bindings:\n    # themes\n    - C-c t = next-theme   # often\n\n    # leave\n    - 'C-c q = quit' # never\n  keymap: doom\n",
		  "ui:\n  bindings:\n    # themes\n    - C-c t = next-theme   # often\n\n    # leave\n    - \"C-c # = usage\"\n    - 'C-c q = quit' # never\n  keymap: doom\n" },
		{ "ui.bindings", one,
		  "ui:\n  bindings:\n  - C-c t = next-theme\n  # leave\n  - C-c q = quit # never\n  keymap: doom\n",
		  "ui:\n  bindings:\n  # leave\n  - C-c q = quit # never\n  keymap: doom\n" },
		{ "ui.bindings", two,
		  "ui:\n  bindings:\n  - C-c t = next-theme",
		  "ui:\n  bindings:\n  - C-c t = next-theme\n  - \"C-c q = quit\"\n" },
		{ "ui.bindings", none,
		  "ui:\n  bindings: # mine\n    - C-c t = next-theme\n  keymap: doom\n",
		  "ui:\n  bindings: [] # mine\n  keymap: doom\n" },
		{ "ui.bindings", two,
		  "ui:\n  bindings: [] # mine\n  keymap: doom\n",
		  "ui:\n  bindings:  # mine\n    - \"C-c t = next-theme\"\n    - \"C-c q = quit\"\n  keymap: doom\n" },
		{ "ui.bindings", one,
		  "ui: {bindings: [\"C-c t = next-theme\"], keymap: doom}\n",
		  "ui: {bindings: [\"C-c q = quit\"], keymap: doom}\n" },
		{ "ui.bindings", one, "ui: {keymap: doom}\n", "ui: {keymap: doom, bindings: [\"C-c q = quit\"]}\n" },
		{ "notifications.command", argv,
		  "timeout: 7\r\n",
		  "timeout: 7\r\nnotifications:\r\n  command:\r\n    - notify-send\r\n    - \"-a\"\r\n    - \"my agent\"\r\n" },
		{ "worktrees.cleanup", words, "worktrees:\n  cleanup: off\n", "worktrees:\n  cleanup: [merged, idle]\n" },
		{ "worktrees.cleanup", NULL, "worktrees:\n  cleanup:\n    - idle\n", "worktrees:\n  cleanup: []\n" },
		{ "worktrees.cleanup", none, "timeout: 7\n", "timeout: 7\nworktrees:\n  cleanup: []\n" }
	};
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	static const gchar *const bad_argv[] = { "", NULL };
	static const gchar *const bad_words[] = { "merged", "all", NULL };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *after = NULL;
		g_autofree gchar *again = NULL;

		g_test_message("%u:\n%s", i, cases[i].before);
		put(cases[i].before);
		ai_config_save_setting_list(config, NULL, cases[i].name, cases[i].items, &error);
		g_assert_no_error(error);
		after = got();
		g_assert_cmpstr(after, ==, cases[i].after);
		g_assert_true(ai_config_save_setting_list(config, NULL, cases[i].name, cases[i].items, NULL));
		again = got();
		g_assert_cmpstr(again, ==, after);
	}
	g_assert_false(ai_config_save_setting_list(config, NULL, "notifications.command", bad_argv, &error));
	g_clear_error(&error);
	g_assert_false(ai_config_save_setting_list(config, NULL, "worktrees.cleanup", bad_words, &error));
	g_assert_nonnull(strstr(error->message, "'all'"));
	g_clear_error(&error);
	g_assert_false(ai_config_save_setting_list(config, NULL, "ui.keymap", one, &error));
	g_clear_error(&error);
	g_assert_false(ai_config_save_setting_list(config, "ai", "worktrees.cleanup", words, &error));
	g_assert_nonnull(strstr(error->message, "every application"));
}

/* The comments of a text, in order, as one string. */
static gchar *
comments_of(const gchar *text)
{
	g_auto(GStrv) lines = g_strsplit_set(text, "\r\n", -1);
	GString *all = g_string_new(NULL);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *hash = strstr(lines[i], "#:");

		if (hash != NULL)
			g_string_append_printf(all, "%s\n", hash);
	}
	return g_string_free(all, FALSE);
}

/*
 * Every setting into every shape of file, in every scope, with either line
 * end, with and without the last one: it is there afterwards, the comments
 * are, the same save again changes nothing, and what was there still reads.
 */
static void
test_every_shape(void)
{
	static const gchar *const shapes[] = {
		"",
		"#: only this\n",
		"---\n#: start\nkept: \"yes\"   #: k\n",
		"#: top\nkept: 'yes' #: k\nui:\n  #: in ui\n  keymap: doom #: m\n\n#: end\n",
		"kept: yes\nui: {keymap: doom} #: flow\napps: {ai: {ui: {theme: nord}}} #: apps\n",
		"kept: yes\nui: #: nothing\napps:\n#: low\n        ai:\n            default_model: |\n                x\n            #: deep\n        other: 1\n",
		"kept: yes\nupdates:\n  check: true\n  #: a\nworktrees: {}\nnotifications:\n  failed: false   #: f\ntext-generation:\n  provider: ollama\n",
		"kept: yes\nlast: >+\n  folded\n\n\n"
	};
	static const gchar *const settings[] = {
		"default_provider=copilot", "default_model=a \"model\": #1", "ui.keymap=emacs", "ui.theme=my theme", "ui.while-busy=steer",
		"ui.permission-mode=plan", "updates.check=false", "updates.interval=900", "notifications.failed=true",
		"notifications.show-content=true", "text-generation.provider=pi", "worktrees.location=~/trees",
		"worktrees.branch-prefix=me/", "worktrees.idle-days=3", "context.compact-at=0.75",
		"context.compact-idle=true", "checkpoints.keep=50", "text-generation.suggest-prompts=true"
	};
	static const gchar *const scopes[] = { NULL, "ai", "ai-gui" };
	guint shape;
	guint setting;
	guint scope;
	guint variant;

	for (shape = 0; shape < G_N_ELEMENTS(shapes); shape++)
	for (setting = 0; setting < G_N_ELEMENTS(settings); setting++)
	for (scope = 0; scope < G_N_ELEMENTS(scopes); scope++)
	for (variant = 0; variant < 4; variant++)
	{
		g_autoptr(AiConfig) config = ai_config_new_empty();
		g_autoptr(AiConfig) fresh = ai_config_new_empty();
		g_autoptr(GError) error = NULL;
		g_autoptr(GString) text = g_string_new(shapes[shape]);
		g_autofree gchar *comments = NULL;
		g_autofree gchar *kept = NULL;
		g_autofree gchar *after = NULL;
		g_autofree gchar *again = NULL;

		if (scope > 0 && !g_str_has_prefix(settings[setting], "ui.") &&
		    !g_str_has_prefix(settings[setting], "default_"))
			continue;
		if ((variant & 1) != 0 && text->len > 0)
			g_string_truncate(text, text->len - 1);
		if ((variant & 2) != 0)
			g_string_replace(text, "\n", "\r\n", 0);
		put(text->str);
		save(config, scopes[scope], settings[setting], &error);
		if (error != NULL)
		{
			/* One shape is refused: a line after text that keeps its last
			 * newlines, where the file has not got one. */
			after = got();
			g_assert_cmpstr(after, ==, text->str);
			g_assert_cmpuint(shape, ==, G_N_ELEMENTS(shapes) - 1);
			continue;
		}
		after = got();
		comments = comments_of(text->str);
		kept = comments_of(after);
		if (!g_str_equal(comments, kept) ||
		    (strstr(text->str, "kept:") != NULL && strstr(after, "kept:") == NULL))
			g_error("%s in\n%s\ngave\n%s", settings[setting], text->str, after);
		/* no line end of the other kind crept in */
		if ((variant & 2) != 0 && strchr(text->str, '\n') != NULL)
		{
			const gchar *p;

			for (p = after; (p = strchr(p, '\n')) != NULL; p++)
				g_assert_true(p > after && p[-1] == '\r');
		}
		g_assert_true(ai_config_load_from_file(fresh, path, &error));
		g_assert_no_error(error);
		g_assert_true(save(fresh, scopes[scope], settings[setting], &error));
		g_assert_no_error(error);
		again = got();
		g_assert_cmpstr(again, ==, after);
	}
}

/* Several at once are all written or none is. */
static void
test_together(void)
{
	static const gchar *const good[] = { "default_provider=pi", "default_model=", "ui.keymap=vim", "ui.permission-mode=auto", NULL };
	static const gchar *const bad[] = { "default_provider=grok", "ui.keymap=nano", NULL };
	static const gchar *const unknown[] = { "ui.colour=red", NULL };
	static const gchar *const bare[] = { "ui.keymap", NULL };
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *name = NULL;

	put("# mine\n");
	g_assert_true(ai_config_save_settings(config, "ai-tui", good, &error));
	g_assert_no_error(error);
	first = got();
	g_assert_cmpstr(first, ==, "# mine\napps:\n  ai-tui:\n    default_provider: pi\n    default_model: \"\"\n"
	                           "    ui:\n      keymap: vim\n      permission-mode: auto\n");
	g_assert_cmpstr(ai_config_get_permission_mode(config, "ai-tui"), ==, "auto");
	g_assert_null(ai_config_get_permission_mode(config, "ai-gui"));
	g_assert_false(ai_config_save_settings(config, "ai-tui", bad, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	g_clear_error(&error);
	g_assert_false(ai_config_save_settings(config, NULL, unknown, &error));
	g_assert_nonnull(strstr(error->message, "ui.colour"));
	g_clear_error(&error);
	g_assert_false(ai_config_save_settings(config, NULL, bare, &error));
	g_clear_error(&error);
	second = got();
	g_assert_cmpstr(second, ==, first);
	name = ai_config_dup_app_provider_name(config, "ai-tui");
	g_assert_cmpstr(name, ==, "pi");
}

/* A link, as GNU Stow makes, is still one afterwards. */
static void
test_symlink(void)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dotfiles = g_build_filename(directory, "..", "dotfiles", NULL);
	g_autofree gchar *real = g_build_filename(dotfiles, "config.yaml", NULL);
	g_autofree gchar *middle = g_build_filename(directory, "..", "middle.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *created = NULL;
	GStatBuf st;

	g_assert_cmpint(g_mkdir_with_parents(dotfiles, 0755), ==, 0);
	g_assert_true(g_file_set_contents(real, "# kept in git\ndefault_model: old\n", -1, NULL));
	g_unlink(path);
	/* relative, and through another one */
	g_assert_cmpint(symlink("dotfiles/config.yaml", middle), ==, 0);
	g_assert_cmpint(symlink("../middle.yaml", path), ==, 0);
	g_assert_true(save(config, NULL, "default_model=new", &error));
	g_assert_no_error(error);
	link = g_file_read_link(path, NULL);
	g_assert_cmpstr(link, ==, "../middle.yaml");
	g_assert_true(g_file_get_contents(real, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "# kept in git\ndefault_model: new\n");
	g_assert_cmpint(g_lstat(real, &st), ==, 0);
	g_assert_true(S_ISREG(st.st_mode));
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
	/* leading nowhere yet: the file is made there */
	g_unlink(real);
	g_assert_true(save(config, NULL, "default_model=new", &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(real, &created, NULL, NULL));
	g_assert_cmpstr(created, ==, "default_model: new\n");
	/* to itself */
	g_unlink(path);
	g_assert_cmpint(symlink("config.yaml", path), ==, 0);
	g_assert_false(save(config, NULL, "default_model=new", &error));
	g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_LOOP);
	g_unlink(path);
	g_unlink(middle);
	g_unlink(real);
	g_rmdir(dotfiles);
}

/* Nothing that is not a file is read, waited for or written over. */
static void
test_not_a_file(void)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	GStatBuf st;

	g_unlink(path);
	g_assert_cmpint(mkfifo(path, 0600), ==, 0);
	g_assert_false(save(config, NULL, "default_model=new", &error));
	g_assert_nonnull(strstr(error->message, "not a regular file"));
	g_clear_error(&error);
	g_assert_cmpint(g_lstat(path, &st), ==, 0);
	g_assert_true(S_ISFIFO(st.st_mode));
	g_unlink(path);
	g_assert_cmpint(g_mkdir(path, 0700), ==, 0);
	g_assert_false(save(config, NULL, "default_model=new", &error));
	g_assert_nonnull(error);
	g_rmdir(path);
}

static gpointer
saver(gpointer data)
{
	static const gchar *const apps[] = { "ai", "ai-tui", "ai-gui", "ai-call" };
	guint self = GPOINTER_TO_UINT(data);
	g_autoptr(AiConfig) config = ai_config_new_empty();
	guint i;

	for (i = 0; i < 25; i++)
	{
		g_autofree gchar *model = g_strdup_printf("default_model=m-%u-%u", self, i);
		g_autoptr(GError) error = NULL;

		g_assert_true(save(config, apps[self], model, &error));
		g_assert_no_error(error);
	}
	return NULL;
}

/* Two that save at once both get their key in. */
static void
test_at_once(void)
{
	GThread *threads[4];
	g_autoptr(AiConfig) config = ai_config_new_empty();
	GDir *dir;
	guint i;

	put("# mine\n");
	for (i = 0; i < 4; i++)
		threads[i] = g_thread_new("saver", saver, GUINT_TO_POINTER(i));
	for (i = 0; i < 4; i++)
		g_thread_join(threads[i]);
	g_assert_true(ai_config_load_from_file(config, path, NULL));
	g_assert_cmpstr(ai_config_get_app_model(config, "ai"), ==, "m-0-24");
	g_assert_cmpstr(ai_config_get_app_model(config, "ai-tui"), ==, "m-1-24");
	g_assert_cmpstr(ai_config_get_app_model(config, "ai-gui"), ==, "m-2-24");
	g_assert_cmpstr(ai_config_get_app_model(config, "ai-call"), ==, "m-3-24");
	/* and no temporary file is left */
	dir = g_dir_open(directory, 0, NULL);
	g_assert_cmpstr(g_dir_read_name(dir), ==, "config.yaml");
	g_assert_null(g_dir_read_name(dir));
	g_dir_close(dir);
}

/* A preset as the default: a name that stays one, and a type that is ACP. */
static void
test_preset(void)
{
	static const gchar *const argv[] = { "my-agent", "--acp", NULL };
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiConfig) fresh = ai_config_new_empty();
	g_autoptr(AiAcpPreset) mine = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *library = NULL;
	g_autofree gchar *app = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *text = NULL;

	put("");
	g_assert_true(ai_config_save_default_provider(config, NULL, "Copilot", "gpt-x", &error));
	g_assert_no_error(error);
	g_assert_true(ai_config_save_default_provider(config, "ai-gui", "pi", NULL, &error));
	g_assert_no_error(error);
	text = got();
	g_assert_cmpstr(text, ==, "default_provider: copilot\ndefault_model: gpt-x\n"
	                          "apps:\n  ai-gui:\n    default_provider: pi\n    default_model: \"\"\n");
	g_assert_true(ai_config_load_from_file(fresh, path, &error));
	g_assert_no_error(error);
	library = ai_config_dup_default_provider_name(fresh);
	g_assert_cmpstr(library, ==, "copilot");
	g_assert_cmpint(ai_config_get_default_provider(fresh), ==, AI_PROVIDER_ACP);
	app = ai_config_dup_app_provider_name(fresh, "ai-gui");
	g_assert_cmpstr(app, ==, "pi");
	g_assert_cmpint(ai_config_get_app_provider(fresh, "ai-gui"), ==, AI_PROVIDER_PI);
	other = ai_config_dup_app_provider_name(fresh, "ai");
	g_assert_cmpstr(other, ==, "claude");

	/* One this program registered is known to nobody at the next start. */
	mine = ai_acp_preset_new("my-agent", "Mine", argv, &error);
	g_assert_true(ai_acp_presets_register(mine, &error));
	g_assert_no_error(error);
	g_assert_false(ai_config_save_default_provider(config, NULL, "my-agent", NULL, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	g_clear_error(&error);
	g_assert_true(ai_acp_presets_unregister("my-agent"));
	g_assert_false(ai_config_save_default_provider(config, NULL, "nobody", NULL, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
}

/* The new keys: defaults, a file, what is refused, and setting in memory. */
static void
test_settings(void)
{
	static const gchar *const bad[] = {
		"ui: {permission-mode: Plan}\n", "ui: {theme: ../x}\n", "ui: {theme: [a]}\n",
		"notifications: {finished: 1}\n", "notifications: {command: notify-send hi}\n",
		"notifications: {command: [\"\"]}\n", "notifications: {command: [[a]]}\n", "notifications: []\n",
		"text-generation: {provider: gpt5}\n", "text-generation: {timeout: 0}\n",
		"worktrees: {location: trees}\n", "worktrees: {branch-prefix: \"-x\"}\n",
		"worktrees: {branch-prefix: \"a..b/\"}\n", "worktrees: {cleanup: merged}\n",
		"worktrees: {cleanup: [merged, old]}\n", "worktrees: {idle-days: -1}\n",
		"checkpoints: {keep: many}\n", "checkpoints: {keep-days: 40000}\n", "checkpoints: 3\n",
		"context: {compact-at: 80}\n", "context: {compact-at: nan}\n", "context: {compact-at: 0.8x}\n",
		"context: {compact-at: -0.1}\n", "context: {compact-idle: 1}\n", "text-generation: {suggest-prompts: yes please}\n"
	};
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *location = NULL;
	g_autofree gchar *expected = g_build_filename(g_get_home_dir(), "trees", NULL);
	g_autofree gchar *theme = NULL;
	g_auto(GStrv) command = NULL;
	g_auto(GStrv) cleanup = NULL;
	g_auto(GStrv) off = NULL;
	guint i;

	g_assert_null(ai_config_get_permission_mode(config, "ai-tui"));
	g_assert_null(ai_config_get_theme(config, NULL));
	g_assert_true(ai_config_get_notify(config, "needs-you"));
	g_assert_false(ai_config_get_notify(config, "show-content"));
	g_assert_false(ai_config_get_notify(config, "birthday"));
	g_assert_false(ai_config_get_notify_show_content(config));
	g_assert_null(ai_config_get_text_generation_provider(config));
	g_assert_null(ai_config_get_text_generation_model(config));
	none = ai_config_dup_worktree_location(config);
	g_assert_null(none);
	g_assert_cmpstr(ai_config_get_worktree_branch_prefix(config), ==, "ai/");
	g_assert_cmpuint(ai_config_get_worktree_idle_days(config), ==, 14);
	g_assert_cmpuint(ai_config_get_checkpoints_keep(config), ==, 200);
	g_assert_cmpuint(ai_config_get_checkpoints_keep_days(config), ==, 30);
	g_assert_cmpfloat(ai_config_get_compact_at(config), ==, 0.0);
	g_assert_false(ai_config_get_compact_idle(config));
	g_assert_false(ai_config_get_suggest_prompts(config));
	off = ai_config_dup_worktree_cleanup(config);
	g_assert_cmpuint(g_strv_length(off), ==, 0);

	put("ui: {permission-mode: supervised, theme: nord}\n"
	    "apps:\n  ai-tui:\n    ui: {permission-mode: plan}\n"
	    "notifications:\n  finished: false\n  show-content: true\n  command: [notify-send, -a, 'my agent']\n"
	    "text-generation: {provider: AGY, model: null}\n"
	    "checkpoints: {keep: 0, keep-days: 7}\ncontext: {compact-at: 0.8, compact-idle: true}\n"
	    "worktrees: {location: ~/trees, branch-prefix: '', cleanup: [merged, settled], idle-days: 2}\n"
	    "updates:\n");
	g_assert_true(ai_config_load_from_file(config, path, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(ai_config_get_permission_mode(config, "ai-tui"), ==, "plan");
	g_assert_cmpstr(ai_config_get_permission_mode(config, "ai-gui"), ==, "supervised");
	g_assert_cmpstr(ai_config_get_theme(config, "ai-tui"), ==, "nord");
	g_assert_false(ai_config_get_notify(config, "finished"));
	g_assert_true(ai_config_get_notify_show_content(config));
	command = ai_config_dup_notify_command(config);
	g_assert_cmpuint(g_strv_length(command), ==, 3);
	g_assert_cmpstr(command[2], ==, "my agent");
	g_assert_cmpstr(ai_config_get_text_generation_provider(config), ==, "antigravity");
	g_assert_null(ai_config_get_text_generation_model(config));
	g_assert_false(ai_config_get_suggest_prompts(config));
	g_assert_cmpuint(ai_config_get_checkpoints_keep(config), ==, 0);
	g_assert_cmpuint(ai_config_get_checkpoints_keep_days(config), ==, 7);
	g_assert_cmpfloat_with_epsilon(ai_config_get_compact_at(config), 0.8, 1e-9);
	g_assert_true(ai_config_get_compact_idle(config));
	location = ai_config_dup_worktree_location(config);
	g_assert_cmpstr(location, ==, expected);
	g_assert_cmpstr(ai_config_get_worktree_branch_prefix(config), ==, "");
	cleanup = ai_config_dup_worktree_cleanup(config);
	g_assert_cmpuint(g_strv_length(cleanup), ==, 2);

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_test_message("%s", bad[i]);
		put(bad[i]);
		g_assert_false(ai_config_load_from_file(config, path, &error));
		g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
		g_clear_error(&error);
	}
	g_assert_cmpstr(ai_config_get_theme(config, NULL), ==, "nord");

	/* in memory, and the file is not ours to touch */
	g_assert_true(ai_config_set_setting(config, "ai-gui", "ui.theme", "terminal", &error));
	g_assert_cmpstr(ai_config_get_theme(config, "ai-gui"), ==, "terminal");
	g_assert_cmpstr(ai_config_get_theme(config, "ai-tui"), ==, "nord");
	g_assert_false(ai_config_set_setting(config, "ai-gui", "worktrees.idle-days", "3", &error));
	g_clear_error(&error);
	g_assert_false(ai_config_set_setting(config, NULL, "worktrees.idle-days", "many", &error));
	g_clear_error(&error);
	g_assert_true(ai_config_set_setting(config, NULL, "ui.theme", "", &error));
	g_assert_null(ai_config_get_theme(config, NULL));
	g_object_set(config, "theme", "gruvbox", "permission-mode", "sometimes", NULL);
	g_object_get(config, "theme", &theme, NULL);
	g_assert_cmpstr(theme, ==, "gruvbox");
	g_assert_cmpstr(ai_config_get_permission_mode(config, NULL), ==, "supervised");
}

/* A mistake drops the whole file: that is said, once, and is not fatal. */
static void
test_ignored_file(void)
{
	g_autoptr(AiConfig) first = NULL;
	g_autoptr(AiConfig) second = NULL;

	put("default_model: x\nui: {keymap: nano}\n");
	g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, "*config.yaml*ui.keymap*nano*");
	first = ai_config_new();
	second = ai_config_new();
	g_test_assert_expected_messages();
	g_assert_null(ai_config_get_default_model(first));
	g_assert_null(ai_config_get_default_model(second));
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *sandbox = g_dir_make_tmp("ai-config-edit-XXXXXX", NULL);
	gint status;

	/* Before GLib caches them: never the developer's own. */
	g_assert_nonnull(sandbox);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_CONFIG_HOME", sandbox, TRUE);
	g_unsetenv("AI_GLIB_DEFAULT_PROVIDER");
	g_unsetenv("AI_GLIB_DEFAULT_MODEL");
	g_test_init(&argc, &argv, NULL);
	directory = g_build_filename(sandbox, "ai-glib", NULL);
	path = g_build_filename(directory, "config.yaml", NULL);
	g_assert_cmpint(g_mkdir(directory, 0700), ==, 0);

	g_test_add_func("/config-edit/exact", test_exact);
	g_test_add_func("/config-edit/unchanged", test_unchanged);
	g_test_add_func("/config-edit/refused", test_refused);
	g_test_add_func("/config-edit/lists", test_lists);
	g_test_add_func("/config-edit/every-shape", test_every_shape);
	g_test_add_func("/config-edit/together", test_together);
	g_test_add_func("/config-edit/symlink", test_symlink);
	g_test_add_func("/config-edit/not-a-file", test_not_a_file);
	g_test_add_func("/config-edit/at-once", test_at_once);
	g_test_add_func("/config-edit/preset", test_preset);
	g_test_add_func("/config-edit/settings", test_settings);
	g_test_add_func("/config-edit/ignored-file", test_ignored_file);
	status = g_test_run();
	g_unlink(path);
	g_rmdir(directory);
	g_rmdir(sandbox);
	g_free(path);
	g_free(directory);
	return status;
}
