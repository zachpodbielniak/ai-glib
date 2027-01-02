/*
 * test-vcs-project-file.c - A file anybody may push, and what it cannot do
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "test-vcs-util.h"

#define FULL \
	"version: 1\n" \
	"scripts:\n" \
	"  setup: { run: [sh, setup.sh, \"two words\", \"true\"], run-on-worktree-create: true }\n" \
	"  dev: { run: \"npm run dev -- --port '30 00'\", directory: dir, stop-on-settle: true }\n" \
	"  clean: { run: [rm, -rf, \"$HOME\"], run-on-settle: true }\n" \
	"worktree: { base: origin/main, submodules: true, sparse: [src, docs] }\n" \
	"repositories: { ignore: [vendor/x] }\n" \
	"defaults: { provider: claude-code, model: opus, permission-mode: supervised }\n" \
	"preview: { url: \"http://localhost:3000/app\" }\n"

static AiProjectFile *
load(const gchar *directory)
{
	g_autoptr(GError) error = NULL;
	AiProjectFile *file = ai_project_file_load(directory, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(file);
	return file;
}

static void
test_parse(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(AiProjectFile) file = ai_project_file_new_from_data(FULL, -1, "/nowhere", &error);
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autoptr(AiWorktreeOptions) chosen = ai_worktree_options_new();
	g_auto(GStrv) sparse = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *chosen_base = NULL;
	g_autofree gchar *line = NULL;
	AiProjectScript *script;
	gboolean submodules;

	g_assert_no_error(error);
	g_assert_cmpuint(ai_project_file_get_n_scripts(file), ==, 3);
	script = ai_project_file_find_script(file, "setup");
	g_assert_cmpuint(g_strv_length((gchar **)ai_project_script_get_argv(script)), ==, 4);
	g_assert_cmpstr(ai_project_script_get_argv(script)[3], ==, "true");
	g_assert_true(ai_project_script_get_run_on_worktree_create(script));
	g_assert_false(ai_project_script_get_is_approved(script));
	line = ai_project_script_dup_command_line(script);
	g_assert_cmpstr(line, ==, "sh setup.sh 'two words' true");
	script = ai_project_file_find_script(file, "dev");
	g_assert_cmpstr(ai_project_script_get_argv(script)[5], ==, "30 00");
	g_assert_cmpstr(ai_project_script_get_directory(script), ==, "dir");
	g_assert_true(ai_project_script_get_stop_on_settle(script));
	/* No shell: this is a file whose name starts with a dollar sign. */
	script = ai_project_file_find_script(file, "clean");
	g_assert_cmpstr(ai_project_script_get_argv(script)[2], ==, "$HOME");

	ai_project_file_apply_worktree_defaults(file, options);
	g_object_get(options, "base", &base, "sparse", &sparse, "submodules", &submodules, NULL);
	g_assert_cmpstr(base, ==, "origin/main");
	g_assert_cmpstr(sparse[1], ==, "docs");
	g_assert_true(submodules);
	g_object_set(chosen, "base", "mine", NULL);
	ai_project_file_apply_worktree_defaults(file, chosen);
	g_object_get(chosen, "base", &chosen_base, NULL);
	g_assert_cmpstr(chosen_base, ==, "mine");
	g_assert_cmpstr(ai_project_file_get_ignored_repositories(file)[0], ==, "vendor/x");
	g_assert_cmpstr(ai_project_file_get_provider(file), ==, "claude-code");
	g_assert_cmpstr(ai_project_file_get_preview_url(file), ==, "http://localhost:3000/app");

	/* Stricter, never looser. */
	g_assert_cmpstr(ai_project_file_limit_permission_mode(file, "full-access"), ==, "supervised");
	g_assert_cmpstr(ai_project_file_limit_permission_mode(file, "supervised"), ==, "supervised");
	g_assert_cmpstr(ai_project_file_limit_permission_mode(file, "plan"), ==, "plan");
	g_assert_cmpstr(ai_project_file_limit_permission_mode(file, "something-new"), ==, "something-new");
}

static void
test_refused(void)
{
	static const struct { const gchar *text; const gchar *says; } cases[] = {
		{ "", "" },
		{ "version: 2\n", "'version' must be 1" },
		{ "scripts: {}\n", "'version' must be 1" },
		{ "[1]\n", "must be a mapping" },
		{ "version: 1\nscript: {}\n", "unknown key 'script'" },
		{ "version: 1\nscripts: { setup: { run: [] } }\n", "is empty" },
		{ "version: 1\nscripts: { setup: { cmd: x } }\n", "unknown key 'cmd'" },
		{ "version: 1\nscripts: { setup: { run: \"a 'b\" } }\n", "'run' in script 'setup'" },
		{ "version: 1\nscripts: { \"a b\": { run: x } }\n", "a script's name" },
		{ "version: 1\nscripts: { s: { run: x, directory: ../out } }\n", "inside the repository" },
		{ "version: 1\nscripts: { s: { run: x, directory: /etc } }\n", "inside the repository" },
		{ "version: 1\nscripts: { s: { run: x, run-on-settle: yes } }\n", "must be true or false" },
		{ "version: 1\nscripts: { s: { run: x, run-on-settle: \"true\" } }\n", "must be true or false" },
		{ "version: 1\nscripts: { s: { run: { a: b } } }\n", "must be a list" },
		{ "version: 1\ndefaults: { permission-mode: yolo }\n", "no permission mode 'yolo'" },
		{ "version: 1\npreview: { url: \"https://example.com\" }\n", "of this machine" },
		{ "version: 1\npreview: { url: \"http://localhost.example.com\" }\n", "of this machine" },
		{ "version: 1\npreview: { url: \"http://x@localhost\" }\n", "of this machine" },
		{ "version: 1\npreview: { url: \"file:///etc/passwd\" }\n", "of this machine" },
		{ "version: 1\nrepositories: { ignore: [../x] }\n", "inside the project" },
		{ "version: 1\nworktree: { base: [x] }\n", "one line of text" },
		{ "version: 1\n---\nversion: 1\n", "expected one document" },
		{ "version: [\n", "not valid YAML" },
		{ "version: 1\n\xff\n", "not UTF-8" },
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(AiProjectFile) file = ai_project_file_new_from_data(cases[i].text, -1, "/nowhere", &error);

		g_assert_null(file);
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
		if (strstr(error->message, cases[i].says) == NULL)
			g_error("case %u: '%s' does not say '%s'", (guint)i, error->message, cases[i].says);
	}
}

static gchar *
run_script(AiProjectFile *file, const gchar *name, GError **error)
{
	g_autoptr(GSubprocess) child = ai_project_file_spawn(file, ai_project_file_find_script(file, name),
	                                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL, error);
	gchar *out = NULL;

	if (child == NULL)
		return NULL;
	g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out, NULL, NULL));
	return out;
}

/* Once for each exact command, and again after anything about it changes. */
static void
test_approval(VcsFixture *f, gconstpointer data)
{
	static const gchar yaml[] =
		"version: 1\nscripts:\n  setup: { run: [sh, ./setup.sh, a b], directory: dir }\n  other: { run: [echo, hi] }\n";
	g_autoptr(AiProjectFile) file = NULL;
	g_autoptr(AiProjectFile) again = NULL;
	g_autoptr(AiProjectFile) linked_file = NULL;
	g_autoptr(AiProjectFile) changed = NULL;
	g_autoptr(AiProjectFile) automatic = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *linked = g_build_filename(f->root, "linked", NULL);
	g_autofree gchar *out = NULL;

	(void)data;
	vcs_seed(f->repo);
	g_assert_null(ai_project_file_load(f->repo, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);
	vcs_write(f->repo, ".ai-glib.yaml", yaml);
	vcs_write(f->repo, "dir/setup.sh", "echo \"$1\" in $(basename \"$PWD\") of \"$AI_GLIB_WORKTREE\"\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "project file");

	file = load(f->repo);
	g_assert_null(run_script(file, "setup", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	g_assert_true(ai_project_file_approve(file, ai_project_file_find_script(file, "setup"), NULL, &error));
	out = run_script(file, "setup", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(out, "a b in dir of "));
	g_assert_true(g_str_has_suffix(g_strchomp(out), f->repo));
	/* One approval is for one script. */
	g_assert_null(run_script(file, "other", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);

	/* Every worktree of the repository has it. */
	vcs_git(f->repo, "worktree", "add", "-q", "-b", "side", linked);
	linked_file = load(linked);
	g_assert_true(ai_project_script_get_is_approved(ai_project_file_find_script(linked_file, "setup")));
	again = load(f->repo);
	g_assert_true(ai_project_script_get_is_approved(ai_project_file_find_script(again, "setup")));

	/* The script's own contents are part of what was approved, also when
	 * they change after the file was loaded. */
	vcs_write(f->repo, "dir/setup.sh", "echo something else\n");
	g_assert_null(run_script(again, "setup", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	changed = load(f->repo);
	g_assert_false(ai_project_script_get_is_approved(ai_project_file_find_script(changed, "setup")));
	/* Approving records what was shown, not what is there by now. */
	g_assert_true(ai_project_file_approve(changed, ai_project_file_find_script(changed, "setup"), NULL, NULL));
	vcs_write(f->repo, "dir/setup.sh", "echo swapped\n");
	g_assert_null(run_script(changed, "setup", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);

	/* Running by itself is not what was approved either. */
	g_assert_true(ai_project_file_approve(changed, ai_project_file_find_script(changed, "other"), NULL, NULL));
	vcs_write(f->repo, ".ai-glib.yaml",
	          "version: 1\nscripts:\n  other: { run: [echo, hi], run-on-worktree-create: true }\n");
	automatic = load(f->repo);
	g_assert_false(ai_project_script_get_is_approved(ai_project_file_find_script(automatic, "other")));
}

/* The directory was inside when it was approved, and is a link now. */
static void
test_escape(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiProjectFile) file = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(f->repo, "sub", NULL);
	g_autofree gchar *outside = g_build_filename(f->root, "outside", NULL);

	(void)data;
	vcs_seed(f->repo);
	g_mkdir_with_parents(outside, 0755);
	vcs_write(f->repo, ".ai-glib.yaml", "version: 1\nscripts: { s: { run: [pwd], directory: sub } }\n");
	g_assert_cmpint(symlink(outside, dir), ==, 0);
	file = load(f->repo);
	g_assert_true(ai_project_file_approve(file, ai_project_file_get_script(file, 0), NULL, NULL));
	g_assert_null(run_script(file, "s", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME);
}

static void
test_async(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiProjectFile) file = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	AiProjectScript *script;
	VcsWait wait = { 0 };

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, ".ai-glib.yaml", "version: 1\nscripts: { s: { run: [\"true\"] } }\n");
	ai_project_file_load_async(f->repo, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	file = ai_project_file_load_finish(result, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	script = ai_project_file_get_script(file, 0);
	ai_project_file_approve_async(file, script, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_true(ai_project_file_approve_finish(file, result, &error));
	g_assert_true(ai_project_script_get_is_approved(script));
	g_clear_object(&result);
	ai_project_file_spawn_async(file, script, G_SUBPROCESS_FLAGS_NONE, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	child = ai_project_file_spawn_finish(file, result, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_wait_check(child, NULL, NULL));
}

/* The file that runs is at the end of a link, or larger than any limit. */
static void
test_approval_contents(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiProjectFile) file = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *link = g_build_filename(f->repo, "setup.sh", NULL);
	g_autofree gchar *large = g_build_filename(f->repo, "large.sh", NULL);
	g_autofree gchar *first = NULL;
	g_autofree gchar *shown = NULL;
	gint fd;

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, "scripts/real.sh", "echo approved\n");
	g_assert_cmpint(symlink("scripts/real.sh", link), ==, 0);
	vcs_write(f->repo, "large.sh", "echo approved; exit\n");
	g_assert_cmpint(truncate(large, 17 * 1024 * 1024), ==, 0);
	vcs_write(f->repo, ".ai-glib.yaml", "version: 1\nscripts:\n  linked: { run: [sh, ./setup.sh] }\n"
	          "  large: { run: [sh, large.sh] }\n  odd: { run: [\"echo\", \"a\\u2028b\"] }\n");
	file = load(f->repo);
	g_assert_true(ai_project_file_approve(file, ai_project_file_find_script(file, "linked"), NULL, NULL));
	g_assert_true(ai_project_file_approve(file, ai_project_file_find_script(file, "large"), NULL, NULL));
	first = run_script(file, "linked", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(first, ==, "approved\n");

	vcs_write(f->repo, "scripts/real.sh", "echo something else\n");
	g_assert_null(run_script(file, "linked", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	fd = open(large, O_WRONLY);
	g_assert_cmpint(pwrite(fd, "echo different", 14, 0), ==, 14);
	close(fd);
	g_assert_null(run_script(file, "large", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);

	shown = ai_project_script_dup_command_line(ai_project_file_find_script(file, "odd"));
	g_assert_null(strstr(shown, "\xe2\x80\xa8"));
}

#define ADD(path, func) g_test_add("/vcs/project-file/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/vcs/project-file/parse", test_parse);
	g_test_add_func("/vcs/project-file/refused", test_refused);
	ADD("approval", test_approval);
	ADD("escape", test_escape);
	ADD("async", test_async);
	ADD("approval-contents", test_approval_contents);
	return g_test_run();
}
