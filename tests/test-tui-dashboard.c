/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "ai-glib.h"
#include <stdlib.h>
#include "tui-sandbox.h"
#include <glib/gstdio.h>
#include <stdarg.h>
#include <unistd.h>

static gchar *binary;
static gchar *socket_name;
static gchar *sandbox;

static gchar *
tmux(const gchar *first, ...)
{
	g_autoptr(GPtrArray) args = g_ptr_array_new();
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;
	gchar *output = NULL;
	const gchar *word;
	va_list ap;
	g_ptr_array_add(args, "tmux"); g_ptr_array_add(args, "-L"); g_ptr_array_add(args, socket_name);
	g_ptr_array_add(args, "-f"); g_ptr_array_add(args, "/dev/null");
	va_start(ap, first);
	for (word = first; word != NULL; word = va_arg(ap, const gchar *)) g_ptr_array_add(args, (gpointer)word);
	va_end(ap);
	g_ptr_array_add(args, NULL);
	child = g_subprocess_newv((const gchar * const *)args->pdata,
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &output, NULL, &error));
	g_assert_no_error(error);
	return output;
}

static void
write_file(const gchar *name, const gchar *data)
{
	g_autofree gchar *path = g_build_filename(sandbox, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);
	g_mkdir_with_parents(parent, 0700);
	g_assert_true(g_file_set_contents(path, data, -1, NULL));
}

static void
start_at(const gchar *name, const gchar *option, const gchar *cwd)
{
	g_autofree gchar *home = g_strconcat("HOME=", sandbox, NULL);
	g_autofree gchar *state = g_strconcat("XDG_STATE_HOME=", sandbox, "/state", NULL);
	g_autofree gchar *config = g_strconcat("XDG_CONFIG_HOME=", sandbox, "/config", NULL);
	g_autofree gchar *grok = g_strconcat("GROK_PATH=", sandbox, "/grok", NULL);
	g_autofree gchar *path = g_strconcat("PATH=", sandbox, ":", g_getenv("PATH"), NULL);
	g_autofree gchar *output = tmux("new-session", "-d", "-s", name, "-x", "140", "-y", "35", "-c", cwd,
		"env", home, state, config, grok, path, "HERDR_ENV=0", "TERM=xterm-256color", "LC_ALL=C.UTF-8",
		binary, "-p", "grok-build", "--no-animation", option, NULL);
}

static void
start(const gchar *name, const gchar *option)
{
	start_at(name, option, sandbox);
}

/* Opt-in verbatim evidence from the running binary, suitable for PR demos. */
static void
demonstrate(const gchar *session, const gchar *caption)
{
	g_autofree gchar *capture = NULL;
	g_autofree gchar *title = NULL;
	if (g_getenv("AI_TUI_DEMONSTRATE") == NULL) return;
	capture = tmux("capture-pane", "-p", "-t", session, NULL);
	title = tmux("display-message", "-p", "-t", session, "window=#{window_name} pane=#{pane_title}", NULL);
	g_test_message("DEMONSTRATION: %s\n%s%s", caption, title, capture);
}

static gboolean
wait_text(const gchar *session, const gchar *needle)
{
	gint64 deadline = g_get_monotonic_time() + 8 * G_USEC_PER_SEC;
	do
	{
		g_autofree gchar *capture = tmux("capture-pane", "-p", "-t", session, NULL);
		if (strstr(capture, needle) != NULL) return TRUE;
		g_usleep(50000);
	} while (g_get_monotonic_time() < deadline);
	{
		g_autofree gchar *capture = tmux("capture-pane", "-p", "-t", session, NULL);
		g_test_message("Missing %s in:\n%s", needle, capture);
	}
	return FALSE;
}

static void
send(const gchar *session, const gchar *text)
{
	g_autofree gchar *out = tmux("send-keys", "-t", session, "-l", text, NULL);
}

static void
key(const gchar *session, const gchar *name)
{
	g_autofree gchar *out = tmux("send-keys", "-t", session, name, NULL);
}

static void
setup(void)
{
	g_autofree gchar *stub = NULL;
	g_autofree gchar *browser = NULL;
	sandbox = g_dir_make_tmp("ai-dashboard-pty-XXXXXX", NULL);
	socket_name = g_strdup_printf("ai-dashboard-%d-%u", (int)getpid(), g_random_int());
	write_file("grok", "#!/bin/sh\ncat > input\nif test -f delay; then sleep 2; fi\ncat reply\n");
	write_file("reply", "{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"Dashboard test complete\"}}}\n{\"type\":\"result\",\"text\":\"Dashboard test complete\",\"sessionId\":\"test-session\"}\n");
	write_file("xdg-open", "#!/bin/sh\nprintf '%s' \"$1\" > opened\n");
	stub = g_build_filename(sandbox, "grok", NULL);
	browser = g_build_filename(sandbox, "xdg-open", NULL);
	g_chmod(stub, 0700); g_chmod(browser, 0700);
}

static void
remove_tree(const gchar *path)
{
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;
	if (dir != NULL) while ((name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);
		if (g_file_test(child, G_FILE_TEST_IS_DIR)) remove_tree(child); else g_unlink(child);
	}
	g_rmdir(path);
}

static void
teardown(void)
{
	g_autofree gchar *out = tmux("kill-server", NULL);
	remove_tree(sandbox);
	g_clear_pointer(&sandbox, g_free); g_clear_pointer(&socket_name, g_free);
}

static void
test_toggle(void)
{
	g_autofree gchar *name = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *opened = NULL;
	setup(); start("toggle", "--no-dashboard");
	g_assert_true(wait_text("toggle", "COMPOSE"));
	send("toggle", "unsent draft");
	key("toggle", "C-\\");
	g_assert_true(wait_text("toggle", "PROJECT DASHBOARD"));
	key("toggle", "C-\\");
	g_assert_true(wait_text("toggle", "unsent draft"));
	demonstrate("toggle", "Ctrl+\\ returns with unsent draft preserved");
	key("toggle", "C-u");
	send("toggle", "/issue link https://example.invalid/owner/repo/issues/42/"); key("toggle", "Enter");
	g_assert_true(wait_text("toggle", "#42"));
	send("toggle", "/pr link https://example.invalid/owner/repo/pulls/81"); key("toggle", "Enter");
	g_assert_true(wait_text("toggle", "#81"));
	demonstrate("toggle", "Linked issue and PR visible in the side panel; Ctrl+] opens the issue URL");
	key("toggle", "C-]");
	path = g_build_filename(sandbox, "opened", NULL);
	{
		gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
		/* The opener creates the file before it writes the address. */
		while ((!g_file_get_contents(path, &opened, NULL, NULL) || *opened == '\0') && g_get_monotonic_time() < deadline)
		{
			g_clear_pointer(&opened, g_free);
			g_usleep(20000);
		}
	}
	g_assert_cmpstr(opened, ==, "https://example.invalid/owner/repo/issues/42");
	write_file("delay", "yes");
	send("toggle", "run tests"); key("toggle", "Enter");
	key("toggle", "C-\\");
	g_assert_true(wait_text("toggle", "WORK"));
	demonstrate("toggle", "Dashboard stays usable while provider work runs");
	g_assert_true(wait_text("toggle", "DONE"));
	{
		gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
		do {
			g_clear_pointer(&name, g_free);
			name = tmux("display-message", "-p", "-t", "toggle", "#{window_name}", NULL);
			if (g_str_has_prefix(name, "DONE:")) break;
			g_usleep(50000);
		} while (g_get_monotonic_time() < deadline);
	}
	g_assert_true(g_str_has_prefix(name, "DONE:"));
	demonstrate("toggle", "Completed turn: dashboard DONE and aggregate window prefix");
	key("toggle", "C-\\");
	g_assert_true(wait_text("toggle", "Dashboard test complete"));
	teardown();
}

static void
test_startup(void)
{
	setup();
	write_file("config/ai-glib/config.yaml", "apps:\n  ai-tui:\n    open-dashboard-on-load: true\n");
	start("configured", NULL);
	g_assert_true(wait_text("configured", "PROJECT DASHBOARD"));
	demonstrate("configured", "Bare launch obeys open-dashboard-on-load config");
	key("configured", "n");
	{
		g_autofree gchar *project = g_path_get_basename(sandbox);
		g_assert_true(wait_text(project, "COMPOSE"));
		g_assert_true(wait_text("configured", "PROJECT DASHBOARD"));
	}
	start("override", "--no-dashboard");
	g_assert_true(wait_text("override", "COMPOSE"));
	start("prompt", "explicit prompt");
	g_assert_true(wait_text("prompt", "Dashboard test complete"));
	start("explicit", "--dashboard");
	g_assert_true(wait_text("explicit", "PROJECT DASHBOARD"));
	demonstrate("explicit", "Dashboard aggregates independently launched conversations");
	teardown();
}

static void
test_assignment(void)
{
	g_autofree gchar *gh = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *received = NULL;
	setup();
	write_file("gh", "#!/bin/sh\nsleep 1\nprintf '%s' '{\"title\":\"Fix assigned parser\",\"state\":\"OPEN\",\"body\":\"Preserve UTF-8 and reject truncated input\"}'\n");
	gh = g_build_filename(sandbox, "gh", NULL); g_chmod(gh, 0700);
	start("assignment", "--no-dashboard");
	g_assert_true(wait_text("assignment", "COMPOSE"));
	send("assignment", "/work https://github.com/example/project/issues/12"); key("assignment", "Enter");
	g_assert_true(wait_text("assignment", "Loading assignment"));
	send("assignment", "keep my next draft");
	g_assert_true(wait_text("assignment", "Dashboard test complete"));
	g_assert_true(wait_text("assignment", "keep my next draft"));
	g_assert_true(wait_text("assignment", "#12 OPEN"));
	input = g_build_filename(sandbox, "input", NULL);
	g_assert_true(g_file_get_contents(input, &received, NULL, NULL));
	g_assert_nonnull(strstr(received, "Preserve UTF-8 and reject truncated input"));
	g_assert_null(strstr(received, "keep my next draft"));
	/* Reset replaces the conversation but keeps the workspace associations. */
	key("assignment", "C-u");
	send("assignment", "/reset"); key("assignment", "Enter");
	g_assert_true(wait_text("assignment", "MAKE SOMETHING WORTH SHIPPING."));
	send("assignment", "Review the linked work after reset"); key("assignment", "Enter");
	g_assert_true(wait_text("assignment", "Dashboard test complete"));
	g_clear_pointer(&received, g_free);
	g_assert_true(g_file_get_contents(input, &received, NULL, NULL));
	g_assert_nonnull(strstr(received, "Review the linked work after reset"));
	g_assert_nonnull(strstr(received, "https://github.com/example/project/issues/12"));
	g_assert_nonnull(strstr(received, "Preserve UTF-8 and reject truncated input"));

	demonstrate("assignment", "Issue assignment reaches provider; metadata and next draft retained");
	if (g_getenv("AI_TUI_DEMONSTRATE") != NULL) g_test_message("PROVIDER STDIN:\n%s", received);
	teardown();
}

static void
test_window_aggregation(void)
{
	g_autofree gchar *out = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *name = NULL;
	gint64 deadline;
	setup(); start("one", "--no-dashboard"); start("two", "--no-dashboard");
	g_assert_true(wait_text("one", "COMPOSE")); g_assert_true(wait_text("two", "COMPOSE"));
	first = tmux("display-message", "-p", "-t", "one", "#{pane_id}", NULL); g_strchomp(first);
	second = tmux("display-message", "-p", "-t", "two", "#{pane_id}", NULL); g_strchomp(second);
	out = tmux("join-pane", "-s", second, "-t", first, NULL); g_clear_pointer(&out, g_free);
	write_file("reply", "{\"type\":\"error\",\"message\":\"Deliberate provider failure\"}\n");
	send(first, "fail"); key(first, "Enter");
	g_assert_true(wait_text(first, "Deliberate provider failure"));
	deadline = g_get_monotonic_time() + 6 * G_USEC_PER_SEC;
	do {
		g_clear_pointer(&name, g_free);
		name = tmux("display-message", "-p", "-t", second, "#{window_name}", NULL);
		if (g_str_has_prefix(name, "ERROR:")) break;
		g_usleep(50000);
	} while (g_get_monotonic_time() < deadline);
	g_assert_true(g_str_has_prefix(name, "ERROR:"));
	demonstrate(first, "Two panes: ERROR takes precedence over another idle reporter");
	/* Another reporter cannot erase the error with its idle state. */
	g_usleep(3200000);
	g_clear_pointer(&name, g_free);
	name = tmux("display-message", "-p", "-t", second, "#{window_name}", NULL);
	g_assert_true(g_str_has_prefix(name, "ERROR:"));
	out = tmux("rename-window", "-t", second, "my manual name", NULL); g_clear_pointer(&out, g_free);
	g_usleep(3200000);
	g_clear_pointer(&name, g_free);
	name = tmux("display-message", "-p", "-t", second, "#{window_name}", NULL);
	g_assert_cmpstr(g_strchomp(name), ==, "my manual name");
	demonstrate(second, "User window rename survives reporter heartbeats");
	teardown();
}

static void
test_resume(void)
{
	g_autofree gchar *registry = NULL;
	g_autolist(AiWorkSession) rows = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *option = NULL;
	g_autofree gchar *out = NULL;
	gint64 deadline;
	setup(); start("original", "--no-dashboard");
	g_assert_true(wait_text("original", "COMPOSE"));
	/* Resuming tests the record, not racing tmux's last-session shutdown. */
	out = tmux("set-option", "-g", "exit-empty", "off", NULL);
	send("original", "/issue link https://example.invalid/team/repo/issues/18"); key("original", "Enter");
	g_assert_true(wait_text("original", "#18"));
	send("original", "finish"); key("original", "Enter");
	g_assert_true(wait_text("original", "Dashboard test complete"));
	key("original", "C-\\"); g_assert_true(wait_text("original", "PROJECT DASHBOARD"));
	key("original", "q");
	registry = g_build_filename(sandbox, "state", "ai-glib", "sessions", NULL);
	deadline = g_get_monotonic_time() + 6 * G_USEC_PER_SEC;
	do {
		g_clear_list(&rows, g_object_unref); rows = ai_work_session_list(registry, NULL);
		if (rows != NULL && g_list_length(rows) == 1 && g_str_equal(ai_work_session_get_field(g_list_nth_data(rows, 0), "status"), "DISCONNECTED")) break;
		g_usleep(50000);
	} while (g_get_monotonic_time() < deadline);
	g_assert_nonnull(rows); g_assert_cmpuint(g_list_length(rows), ==, 1);
	g_assert_cmpstr(ai_work_session_get_field(g_list_nth_data(rows, 0), "status"), ==, "DISCONNECTED");
	id = g_strdup(ai_work_session_get_id(g_list_nth_data(rows, 0)));
	option = g_strconcat("--workspace-session=", id, NULL);
	start("resumed", option);
	g_assert_true(wait_text("resumed", "#18"));
	g_assert_true(wait_text("resumed", "COMPOSE"));
	g_clear_list(&rows, g_object_unref); rows = ai_work_session_list(registry, NULL);
	g_assert_cmpuint(g_list_length(rows), ==, 1);
	g_assert_cmpstr(ai_work_session_get_id(g_list_nth_data(rows, 0)), ==, id);
	demonstrate("resumed", "Native recovery preserves the stable session and linked issue");
	teardown();
}

static void
test_title_optout(void)
{
	g_autofree gchar *out = NULL;
	g_autofree gchar *name = NULL;
	setup(); start("optout", "--no-tmux-titles");
	g_assert_true(wait_text("optout", "COMPOSE"));
	out = tmux("rename-window", "-t", "optout", "preserve this", NULL);
	send("optout", "test"); key("optout", "Enter");
	g_assert_true(wait_text("optout", "Dashboard test complete"));
	name = tmux("display-message", "-p", "-t", "optout", "#{window_name}", NULL);
	g_assert_cmpstr(g_strchomp(name), ==, "preserve this");
	key("optout", "C-\\"); g_assert_true(wait_text("optout", "DONE"));
	teardown();
}

static void
test_worktree_launch(void)
{
	g_autofree gchar *repo = NULL;
	g_autofree gchar *registry = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autolist(AiWorkSession) rows = NULL;
	gint64 deadline;
	guint i;
	gboolean found = FALSE;
	setup();
	repo = g_build_filename(sandbox, "repo", NULL);
	child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
		NULL, "git", "init", "--template=", "-q", repo, NULL);
	g_assert_nonnull(child); g_assert_true(g_subprocess_wait_check(child, NULL, NULL)); g_clear_object(&child);
	child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
		NULL, "git", "-C", repo, "-c", "user.name=Test", "-c", "user.email=test@example.invalid",
		"-c", "core.hooksPath=/dev/null", "-c", "commit.gpgsign=false", "commit", "--allow-empty", "-qm", "seed", NULL);
	g_assert_nonnull(child); g_assert_true(g_subprocess_wait_check(child, NULL, NULL)); g_clear_object(&child);
	child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
		NULL, "git", "-C", repo, "config", "core.hooksPath", "/dev/null", NULL);
	g_assert_nonnull(child); g_assert_true(g_subprocess_wait_check(child, NULL, NULL));
	start_at("project", "--no-dashboard", repo);
	g_assert_true(wait_text("project", "COMPOSE"));
	key("project", "C-\\"); g_assert_true(wait_text("project", "PROJECT DASHBOARD")); key("project", "w");
	registry = g_build_filename(sandbox, "state", "ai-glib", "sessions", NULL);
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	do {
		g_clear_list(&rows, g_object_unref); rows = ai_work_session_list(registry, NULL);
		if (rows != NULL && g_list_length(rows) == 2) break;
		g_usleep(50000);
	} while (g_get_monotonic_time() < deadline);
	g_assert_nonnull(rows); g_assert_cmpuint(g_list_length(rows), ==, 2);
	g_assert_cmpstr(ai_work_session_get_field(g_list_nth_data(rows, 0), "project"), ==,
		ai_work_session_get_field(g_list_nth_data(rows, 1), "project"));
	for (i = 0; i < g_list_length(rows); i++)
	{
		AiWorkSession *row = g_list_nth_data(rows, i);
		if (g_str_has_prefix(ai_work_session_get_field(row, "branch"), "ai/"))
		{
			g_assert_true(g_file_test(ai_work_session_get_field(row, "directory"), G_FILE_TEST_IS_DIR));
			found = TRUE;
		}
	}
	g_assert_true(found);
	g_assert_true(wait_text("project:0", "ai/"));
	demonstrate("project:0", "Created Git worktree registers under the same project");
	teardown();
}

/* A committed repository at @path, with hooks and signing out of the way. */
static void
make_repo(const gchar *path)
{
	g_autoptr(GSubprocess) child = NULL;
	g_mkdir_with_parents(path, 0700);
	child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
		NULL, "git", "init", "--template=", "-q", path, NULL);
	g_assert_nonnull(child); g_assert_true(g_subprocess_wait_check(child, NULL, NULL)); g_clear_object(&child);
	child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
		NULL, "git", "-C", path, "-c", "user.name=Test", "-c", "user.email=test@example.invalid",
		"-c", "core.hooksPath=/dev/null", "-c", "commit.gpgsign=false", "commit", "--allow-empty", "-qm", "seed", NULL);
	g_assert_nonnull(child); g_assert_true(g_subprocess_wait_check(child, NULL, NULL));
}

/* Polls until tmux has a session called exactly @name, or gives up. */
static gboolean
wait_session(const gchar *name)
{
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	do
	{
		g_autofree gchar *found = tmux("list-sessions", "-F", "#{session_name}", NULL);
		g_auto(GStrv) names = g_strsplit(found, "\n", -1);
		if (g_strv_contains((const gchar * const *)names, name)) return TRUE;
		g_usleep(50000);
	} while (g_get_monotonic_time() < deadline);
	return FALSE;
}

static guint
window_count(const gchar *session)
{
	g_autofree gchar *target = g_strconcat("=", session, ":", NULL);
	g_autofree gchar *windows = tmux("list-windows", "-t", target, "-F", "#{window_id}", NULL);
	g_auto(GStrv) lines = g_strsplit(g_strchomp(windows), "\n", -1);
	return g_strv_length(lines);
}

static gchar *
project_option(const gchar *session)
{
	g_autofree gchar *target = g_strconcat("=", session, ":", NULL);
	gchar *value = tmux("show-options", "-t", target, "-qv", "@ai_project", NULL);
	return g_strchomp(value);
}

/* One tmux session per project, one window per worker: a launch from the
 * dashboard lands in its project's session, a second launch reuses it,
 * and another repository with the same name gets a session of its own
 * rather than a window in the wrong one. */
static void
test_project_sessions(void)
{
	g_autofree gchar *repo = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *expected = NULL;
	g_autofree gchar *expected_other = NULL;
	g_autofree gchar *value = NULL;
	g_autofree gchar *real = NULL;
	gint64 deadline;
	setup();
	repo = g_build_filename(sandbox, "work", "alpha", NULL);
	other = g_build_filename(sandbox, "other", "alpha", NULL);
	make_repo(repo); make_repo(other);
	real = g_canonicalize_filename(repo, NULL);
	expected = g_build_filename(real, ".git", NULL);
	g_clear_pointer(&real, g_free);
	real = g_canonicalize_filename(other, NULL);
	expected_other = g_build_filename(real, ".git", NULL);
	/* A registered session, not a dashboard-only one: 'n' from an
	 * unregistered dashboard opens its own prompt instead. */
	start_at("dash", "--no-dashboard", repo);
	g_assert_true(wait_text("dash", "COMPOSE"));
	key("dash", "C-\\"); g_assert_true(wait_text("dash", "PROJECT DASHBOARD"));
	key("dash", "n");
	g_assert_true(wait_session("alpha"));
	value = project_option("alpha");
	g_assert_cmpstr(value, ==, expected);
	g_assert_true(wait_text("alpha", "COMPOSE"));
	g_assert_cmpuint(window_count("alpha"), ==, 1);
	g_assert_cmpuint(window_count("dash"), ==, 1);
	/* The second worker is a second window in the same session. */
	key("dash", "n");
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (window_count("alpha") < 2 && g_get_monotonic_time() < deadline) g_usleep(50000);
	g_assert_cmpuint(window_count("alpha"), ==, 2);
	/* The dashboard groups rows under the project, root included. */
	g_assert_true(wait_text("dash", "alpha - 3 sessions"));
	demonstrate("dash", "Workers grouped under their project heading");
	/* Same name, different repository: its own session, never a window
	 * in somebody else's. */
	start_at("dash2", "--no-dashboard", other);
	g_assert_true(wait_text("dash2", "COMPOSE"));
	key("dash2", "C-\\"); g_assert_true(wait_text("dash2", "PROJECT DASHBOARD"));
	key("dash2", "p"); g_assert_true(wait_text("dash2", "Open project:"));
	send("dash2", other); key("dash2", "M-Enter");
	g_assert_true(wait_session("alpha-2"));
	g_clear_pointer(&value, g_free);
	value = project_option("alpha-2");
	g_assert_cmpstr(value, ==, expected_other);
	g_assert_cmpuint(window_count("alpha"), ==, 2);
	/* Exactly the sessions asked for: never a runaway of alpha-N. */
	{
		g_autofree gchar *all = tmux("list-sessions", "-F", "#{session_name}", NULL);
		g_auto(GStrv) names = g_strsplit(g_strchomp(all), "\n", -1);
		g_assert_cmpuint(g_strv_length(names), ==, 4);
	}
	teardown();
}

static void
test_project_path_and_rename(void)
{
	g_autofree gchar *repo = NULL;
	g_autofree gchar *out = NULL;
	gint64 deadline;
	setup();
	repo = g_build_filename(sandbox, "path with spaces", "alpha", NULL);
	make_repo(repo);
	start("picker", "--dashboard");
	g_assert_true(wait_text("picker", "PROJECT DASHBOARD"));
	key("picker", "p");
	g_assert_true(wait_text("picker", "Open project:"));
	demonstrate("picker", "Project path entry on the startup dashboard");
	send("picker", repo); key("picker", "M-Enter");
	g_assert_true(wait_text("alpha", "COMPOSE"));
	g_assert_true(wait_text("alpha", "Grok Build"));
	/* /cwd across projects opens its own session, leaving this one intact. */
	{
		g_autofree gchar *other = g_build_filename(sandbox, "beta", NULL);
		g_autofree gchar *command = g_strdup_printf("/cwd %s", other);
		g_autofree gchar *identity = NULL;
		make_repo(other);
		send("alpha", command); key("alpha", "Enter");
		g_assert_true(wait_text("beta", "COMPOSE"));
		identity = project_option("alpha");
		g_assert_true(g_str_has_prefix(identity, repo));
		demonstrate("beta", "Cross-project cwd opens a separate project conversation");
	}
	out = tmux("rename-session", "-t", "=alpha:", "renamed", NULL);
	key("picker", "p"); g_assert_true(wait_text("picker", "Open project:")); send("picker", repo); key("picker", "M-Enter");
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (window_count("renamed") < 2 && g_get_monotonic_time() < deadline) g_usleep(50000);
	g_assert_cmpuint(window_count("renamed"), ==, 2);
	demonstrate("picker", "Renamed project session reused; two windows in one project session");
	g_clear_pointer(&out, g_free);
	out = tmux("list-sessions", "-F", "#{session_name}", NULL);
	g_assert_null(strstr(out, "alpha"));
	teardown();
}

static void
test_queue_editor(void)
{
	g_autofree gchar *input = NULL;
	g_autofree gchar *path = NULL;
	setup(); write_file("delay", "yes");
	start("queue", "--no-dashboard");
	g_assert_true(wait_text("queue", "COMPOSE"));
	send("queue", "first"); key("queue", "Enter");
	g_assert_true(wait_text("queue", "waiting for turn"));
	send("queue", "queued original"); key("queue", "Enter");
	g_assert_true(wait_text("queue", "QUEUED 1"));
	send("queue", "remove this queued message"); key("queue", "Enter");
	g_assert_true(wait_text("queue", "QUEUED 2"));
	send("queue", "unsent draft"); key("queue", "M-q");
	g_assert_true(wait_text("queue", "QUEUED MESSAGES"));
	g_assert_true(wait_text("queue", "queued original"));
	demonstrate("queue", "Full pending-message list while the active turn finishes");
	/* Finish the active turn while the queue is held. */
	g_usleep(2500000);
	path = g_build_filename(sandbox, "input", NULL);
	g_assert_true(g_file_get_contents(path, &input, NULL, NULL));
	g_assert_nonnull(strstr(input, "first"));
	g_assert_null(strstr(input, "queued original"));
	key("queue", "Down"); key("queue", "d");
	key("queue", "Enter");
	g_assert_true(wait_text("queue", "EDIT QUEUED MESSAGE"));
	demonstrate("queue", "Selected queued message in the normal composer");
	key("queue", "C-u"); send("queue", "edited followup"); key("queue", "Enter");
	g_assert_true(wait_text("queue", "QUEUED MESSAGES"));
	g_assert_true(wait_text("queue", "edited followup"));
	key("queue", "Escape");
	g_assert_true(wait_text("queue", "unsent draft"));
	demonstrate("queue", "Original composer draft restored after queue edit");
	g_usleep(2500000);
	g_clear_pointer(&input, g_free);
	g_assert_true(g_file_get_contents(path, &input, NULL, NULL));
	g_assert_nonnull(strstr(input, "edited followup"));
	g_assert_null(strstr(input, "queued original"));
	g_assert_null(strstr(input, "unsent draft"));
	g_assert_null(strstr(input, "remove this queued message"));
	teardown();
}

static void
test_title_repair(void)
{
	g_autofree gchar *out = NULL;
	g_autofree gchar *name = NULL;
	gint64 deadline;
	setup();
	/* Seed the inherited base with the failure the user sees. */
	out = tmux("new-session", "-d", "-s", "seed", "sleep", "60", NULL);
	g_clear_pointer(&out, g_free);
	out = tmux("set-option", "-gw", "@ai_base", "WORK: DONE: WORK: project", NULL);
	start("repair", "--no-dashboard");
	g_assert_true(wait_text("repair", "COMPOSE"));
	send("repair", "complete"); key("repair", "Enter");
	g_assert_true(wait_text("repair", "Dashboard test complete"));
	deadline = g_get_monotonic_time() + 8 * G_USEC_PER_SEC;
	do {
		g_clear_pointer(&name, g_free);
		name = tmux("display-message", "-p", "-t", "repair", "#{window_name}", NULL);
		if (g_strcmp0(g_strchomp(name), "DONE: project") == 0) break;
		g_usleep(50000);
	} while (g_get_monotonic_time() < deadline);
	g_assert_cmpstr(name, ==, "DONE: project");
	demonstrate("repair", "One status prefix after repairing WORK: DONE: WORK: project");
	teardown();
}

static void
test_skipped(void)
{
	g_test_skip("tmux or ai-tui unavailable");
}

int
main(int argc, char **argv)
{
	g_autofree gchar *test_dir = NULL;
	g_autofree gchar *out_dir = NULL;
	g_autofree gchar *tmux_path = NULL;
	/* Never check for, let alone install, a real update from a test. */
	g_setenv("AI_GLIB_NO_UPDATE_CHECK", "1", TRUE);
	g_setenv("AI_GLIB_SOURCE_DIR", "/nonexistent/ai-glib-test-checkout", TRUE);
	tui_sandbox_enter();
	g_test_init(&argc, &argv, NULL);
	test_dir = g_path_get_dirname(argv[0]); out_dir = g_path_get_dirname(test_dir);
	{ g_autofree gchar *relative = g_build_filename(out_dir, "bin", "ai-tui", NULL);
	binary = g_canonicalize_filename(relative, NULL); }
	tmux_path = g_find_program_in_path("tmux");
	if (tmux_path == NULL || !g_file_test(binary, G_FILE_TEST_IS_EXECUTABLE))
	{
		g_test_add_func("/dashboard/unavailable", test_skipped); g_free(binary); return g_test_run();
	}
	g_test_add_func("/dashboard/toggle-links-running", test_toggle);
	g_test_add_func("/dashboard/startup", test_startup);
	g_test_add_func("/dashboard/project-path-rename", test_project_path_and_rename);
	g_test_add_func("/dashboard/queue-editor", test_queue_editor);
	g_test_add_func("/dashboard/title-repair", test_title_repair);
	g_test_add_func("/dashboard/assignment", test_assignment);
	g_test_add_func("/dashboard/window-aggregation", test_window_aggregation);
	g_test_add_func("/dashboard/resume", test_resume);
	g_test_add_func("/dashboard/title-optout", test_title_optout);
	g_test_add_func("/dashboard/worktree-launch", test_worktree_launch);
	g_test_add_func("/dashboard/project-sessions", test_project_sessions);
	{
		gint result = g_test_run(); g_free(binary); return result;
	}
}
