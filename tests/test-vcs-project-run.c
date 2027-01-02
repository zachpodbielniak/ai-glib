/*
 * test-vcs-project-run.c - A project's scripts run by themselves, once allowed
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "test-vcs-util.h"

#define PROJECT \
	"version: 1\n" \
	"scripts:\n" \
	"  setup: { run: [sh, setup.sh], run-on-worktree-create: true }\n" \
	"  broken: { run: [sh, -c, \"echo cannot do it >&2; exit 3\"], run-on-worktree-create: true }\n" \
	"  bye: { run: [sh, -c, \"echo bye > bye.txt\"], run-on-settle: true }\n" \
	"  test: { run: [sh, -c, \"touch never\"] }\n"

static void
commit_project(const gchar *repo, const gchar *yaml)
{
	vcs_write(repo, ".ai-glib.yaml", yaml);
	vcs_write(repo, "setup.sh", "echo ready > ready.txt; echo prepared \"$AI_GLIB_WORKTREE\"\n");
	vcs_git(repo, "add", "-A");
	vcs_git(repo, "commit", "-qm", "project file");
}

static void
approve(const gchar *directory, const gchar *name)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(AiProjectFile) file = ai_project_file_load(directory, NULL, &error);

	g_assert_no_error(error);
	g_assert_true(ai_project_file_approve(file, ai_project_file_find_script(file, name), NULL, &error));
	g_assert_no_error(error);
}

static AiProjectRun *
run_named(GList *runs, const gchar *name)
{
	GList *l;

	for (l = runs; l != NULL; l = l->next)
		if (g_str_equal(ai_project_script_get_name(ai_project_run_get_script(l->data)), name))
			return l->data;
	g_error("no run of %s", name);
	return NULL;
}

/* The worktree is made and usable; each script is done, waiting or failed,
 * and the person is told of the last two. */
static void
test_worktree(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *inside = g_build_filename(f->repo, "dir", NULL);
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(inside);
	g_autoptr(AiProjectWorktree) first = NULL;
	g_autoptr(AiProjectWorktree) second = NULL;
	g_autoptr(AiProjectRun) again = NULL;
	g_autoptr(AiWorktreeOptions) bare = ai_worktree_options_new();
	g_autoptr(AiProjectWorktree) third = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;
	g_autofree gchar *told = NULL;
	VcsWait wait = { 0 };
	const gchar *path;
	AiProjectRun *run;

	(void)data;
	vcs_seed(f->repo);
	commit_project(f->repo, PROJECT);

	/* Nobody was asked yet: nothing runs, and that is said. */
	first = ai_project_worktree_create(worktrees, NULL, NULL, &error);
	g_assert_no_error(error);
	path = ai_worktree_get_path(ai_project_worktree_get_worktree(first));
	g_assert_true(g_str_has_prefix(ai_project_worktree_get_directory(first), path));
	g_assert_true(g_str_has_suffix(ai_project_worktree_get_directory(first), "/dir"));
	g_assert_cmpuint(g_list_length(ai_project_worktree_get_runs(first)), ==, 2);
	g_assert_cmpuint(ai_project_worktree_get_n_waiting(first), ==, 2);
	g_assert_false(vcs_exists(path, "ready.txt"));
	notice = ai_project_worktree_dup_notice(first);
	g_assert_nonnull(strstr(notice, "'setup' waits for your approval and did not run: sh setup.sh"));

	/* The person says yes to one that waited: it is prepared after all. */
	run = run_named(ai_project_worktree_get_runs(first), "setup");
	g_assert_true(ai_project_file_approve(ai_project_run_get_file(run), ai_project_run_get_script(run), NULL, &error));
	ai_project_run_script_async(ai_project_run_get_file(run), ai_project_run_get_script(run), 0, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	again = ai_project_run_script_finish(result, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_project_run_get_state(again), ==, AI_PROJECT_RUN_DONE);
	g_assert_cmpint(ai_project_run_get_exit_status(again), ==, 0);
	g_assert_true(g_str_has_prefix(ai_project_run_get_output(again), "prepared /"));
	vcs_assert_file(path, "ready.txt", "ready\n");
	g_clear_object(&result);

	/* From now on it runs by itself, in the new worktree and not here. */
	approve(f->repo, "broken");
	ai_project_worktree_create_async(worktrees, NULL, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	second = ai_project_worktree_create_finish(result, &error);
	g_assert_no_error(error);
	path = ai_worktree_get_path(ai_project_worktree_get_worktree(second));
	vcs_assert_file(path, "ready.txt", "ready\n");
	g_assert_false(vcs_exists(f->repo, "ready.txt"));
	g_assert_cmpuint(ai_project_worktree_get_n_waiting(second), ==, 0);
	run = run_named(ai_project_worktree_get_runs(second), "broken");
	g_assert_cmpint(ai_project_run_get_state(run), ==, AI_PROJECT_RUN_FAILED);
	g_assert_cmpint(ai_project_run_get_exit_status(run), ==, 3);
	told = ai_project_worktree_dup_notice(second);
	g_assert_cmpstr(told, ==, "The script 'broken' failed with status 3: cannot do it");
	g_assert_false(vcs_exists(path, "never"));
	g_assert_false(vcs_exists(path, "bye.txt"));

	g_object_set(bare, "run-scripts", FALSE, NULL);
	third = ai_project_worktree_create(worktrees, bare, NULL, &error);
	g_assert_no_error(error);
	g_assert_null(ai_project_worktree_get_runs(third));
	g_assert_false(vcs_exists(ai_worktree_get_path(ai_project_worktree_get_worktree(third)), "ready.txt"));
}

static void
test_settle(VcsFixture *f, gconstpointer data)
{
	g_autolist(AiProjectRun) waiting = NULL;
	g_autolist(AiProjectRun) done = NULL;
	g_autolist(AiProjectRun) none = NULL;
	g_autolist(AiProjectRun) bad = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;

	(void)data;
	vcs_seed(f->repo);
	none = ai_project_run_event(f->repo, AI_PROJECT_EVENT_SETTLED, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_null(none);
	commit_project(f->repo, PROJECT);
	waiting = ai_project_run_event(f->repo, AI_PROJECT_EVENT_SETTLED, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(waiting), ==, 1);
	g_assert_cmpint(ai_project_run_get_state(waiting->data), ==, AI_PROJECT_RUN_WAITING);
	g_assert_false(vcs_exists(f->repo, "bye.txt"));
	approve(f->repo, "bye");
	done = ai_project_run_event(f->repo, AI_PROJECT_EVENT_SETTLED, 0, NULL, &error);
	g_assert_no_error(error);
	notice = ai_project_runs_dup_notice(done);
	g_assert_null(notice);
	vcs_assert_file(f->repo, "bye.txt", "bye\n");

	vcs_write(f->repo, ".ai-glib.yaml", "version: 1\nscript: {}\n");
	bad = ai_project_run_event(f->repo, AI_PROJECT_EVENT_SETTLED, 0, NULL, &error);
	g_assert_null(bad);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, ".ai-glib.yaml: "));
}

static gboolean
cancel_it(gpointer data)
{
	g_cancellable_cancel(data);
	return G_SOURCE_REMOVE;
}

/* What does not end is ended, with what it started; the end of a long
 * output is kept; and a daemon left behind is not waited for. */
static void
test_bounds(VcsFixture *f, gconstpointer data)
{
	static const gchar yaml[] =
		"version: 1\n"
		"scripts:\n"
		"  forever: { run: [sh, -c, \"echo started; sleep 300 & echo $! > child; wait\"], run-on-settle: true }\n"
		"  chatty: { run: [sh, -c, \"yes abcdefgh | head -c 200000; echo the end\"] }\n"
		"  daemon: { run: [sh, -c, \"sleep 300 & echo $! > daemon; echo left it\"] }\n";
	g_autoptr(AiProjectFile) file = NULL;
	g_autoptr(AiProjectRun) forever = NULL;
	g_autoptr(AiProjectRun) chatty = NULL;
	g_autoptr(AiProjectRun) daemon = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GAsyncResult) result = NULL;
	g_autolist(AiProjectRun) cancelled = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *child = NULL;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *left = NULL;
	gint64 started;
	guint i;
	VcsWait wait = { 0 };

	(void)data;
	vcs_seed(f->repo);
	vcs_write(f->repo, ".ai-glib.yaml", yaml);
	approve(f->repo, "forever");
	approve(f->repo, "chatty");
	approve(f->repo, "daemon");
	file = ai_project_file_load(f->repo, NULL, &error);
	g_assert_no_error(error);

	forever = ai_project_run_script(file, ai_project_file_find_script(file, "forever"), 1, NULL);
	g_assert_cmpint(ai_project_run_get_state(forever), ==, AI_PROJECT_RUN_TIMED_OUT);
	g_assert_cmpstr(ai_project_run_get_output(forever), ==, "started\n");
	summary = ai_project_run_dup_summary(forever);
	g_assert_cmpstr(summary, ==, "The script 'forever' was stopped after 1 seconds; the last it said: started");
	child = vcs_read(f->repo, "child");
	for (i = 0; i < 500 && kill((pid_t)atoi(child), 0) == 0; i++)
		g_usleep(10000);
	g_assert_cmpint(kill((pid_t)atoi(child), 0), !=, 0);

	chatty = ai_project_run_script(file, ai_project_file_find_script(file, "chatty"), 20, NULL);
	g_assert_cmpint(ai_project_run_get_state(chatty), ==, AI_PROJECT_RUN_DONE);
	g_assert_true(ai_project_run_get_is_truncated(chatty));
	g_assert_cmpuint(strlen(ai_project_run_get_output(chatty)), <=, 64 * 1024);
	g_assert_true(g_str_has_suffix(ai_project_run_get_output(chatty), "the end\n"));

	started = g_get_monotonic_time();
	daemon = ai_project_run_script(file, ai_project_file_find_script(file, "daemon"), 60, NULL);
	g_assert_cmpint(ai_project_run_get_state(daemon), ==, AI_PROJECT_RUN_DONE);
	g_assert_cmpint(g_get_monotonic_time() - started, <, 20 * G_USEC_PER_SEC);
	left = vcs_read(f->repo, "daemon");
	kill((pid_t)atoi(left), SIGKILL);

	/* A cancel, and a loop that goes on meanwhile. */
	g_timeout_add(300, cancel_it, cancellable);
	ai_project_run_event_async(f->repo, AI_PROJECT_EVENT_SETTLED, 60, cancellable, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	cancelled = ai_project_run_event_finish(result, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_project_run_get_state(cancelled->data), ==, AI_PROJECT_RUN_CANCELLED);
	g_assert_cmpuint(wait.beats, >, 20);
}

/* One call for all repositories of a folder: one branch name, where the
 * configuration puts worktrees, and each one's own scripts. */
static void
test_several(VcsFixture *f, gconstpointer data)
{
	g_autofree gchar *project = g_build_filename(f->root, "several", NULL);
	g_autofree gchar *api = g_build_filename(project, "api", NULL);
	g_autofree gchar *web = g_build_filename(project, "apps", "web", NULL);
	g_autofree gchar *where = g_build_filename(f->root, "trees", NULL);
	g_autoptr(AiWorktrees) worktrees = NULL;
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autoptr(AiProjectWorktree) made = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *branches = NULL;
	GList *all;

	(void)data;
	g_mkdir_with_parents(api, 0755);
	g_mkdir_with_parents(web, 0755);
	vcs_git(api, "init", "-q");
	vcs_git(web, "init", "-q");
	vcs_seed(api);
	vcs_seed(web);
	commit_project(web, "version: 1\nscripts: { setup: { run: [sh, setup.sh], run-on-worktree-create: true } }\n");
	approve(web, "setup");

	worktrees = g_object_new(AI_TYPE_WORKTREES, "directory", project, "root", where, "branch-prefix", "me/", NULL);
	g_object_set(options, "all-repositories", TRUE, "session", "s", NULL);
	made = ai_project_worktree_create(worktrees, options, NULL, &error);
	g_assert_no_error(error);
	all = ai_project_worktree_get_worktrees(made);
	g_assert_cmpuint(g_list_length(all), ==, 2);
	g_assert_true(g_str_has_prefix(ai_project_worktree_get_directory(made), where));
	g_assert_true(g_str_has_prefix(ai_worktree_get_path(all->data), ai_project_worktree_get_directory(made)));
	g_assert_true(g_str_has_prefix(ai_worktree_get_branch(all->data), "me/"));
	g_assert_cmpstr(ai_worktree_get_branch(all->data), ==, ai_worktree_get_branch(all->next->data));
	g_assert_cmpuint(g_list_length(ai_project_worktree_get_runs(made)), ==, 1);
	vcs_assert_file(ai_worktree_get_path(all->next->data), "ready.txt", "ready\n");

	/* One that cannot be made leaves none, and no folder. */
	g_object_set(options, "branch", "taken", NULL);
	vcs_git(web, "branch", "taken");
	g_assert_null(ai_project_worktree_create(worktrees, options, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS);
	branches = vcs_git_out(api, "branch", "--list", "taken");
	g_assert_cmpstr(branches, ==, "");
	{
		g_autoptr(GDir) dir = g_dir_open(where, 0, NULL);
		guint n = 0;

		while (g_dir_read_name(dir) != NULL)
			n++;
		g_assert_cmpuint(n, ==, 1);
	}
}

/* An agent's worktree is prepared too, and says what it lacks. */
static void
test_agent(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiWorktreeIsolation) isolation = NULL;
	g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
	g_autoptr(AiAgent) one = NULL;
	g_autoptr(AiAgent) two = NULL;
	g_autoptr(GHashTable) env = NULL;
	g_autoptr(GHashTable) other_env = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cwd = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *notice = NULL;
	g_autofree gchar *ready = NULL;

	(void)data;
	vcs_seed(f->repo);
	commit_project(f->repo, "version: 1\nscripts: { setup: { run: [sh, setup.sh], run-on-worktree-create: true } }\n");
	isolation = ai_worktree_isolation_new(f->repo, "s1");
	one = ai_agent_new("one", AI_PROVIDER(provider));
	two = ai_agent_new("two", AI_PROVIDER(provider));
	g_assert_true(ai_agent_isolation_prepare(AI_AGENT_ISOLATION(isolation), one, &cwd, &env, &error));
	g_assert_no_error(error);
	notice = ai_worktree_isolation_dup_setup_notice(isolation, "one");
	g_assert_nonnull(strstr(notice, "waits for your approval"));
	g_assert_false(vcs_exists(cwd, "ready.txt"));
	approve(f->repo, "setup");
	g_assert_true(ai_agent_isolation_prepare(AI_AGENT_ISOLATION(isolation), two, &other, &other_env, &error));
	g_assert_no_error(error);
	vcs_assert_file(other, "ready.txt", "ready\n");
	ready = ai_worktree_isolation_dup_setup_notice(isolation, "two");
	g_assert_null(ready);
}

#define ADD(path, func) g_test_add("/vcs/project-run/" path, VcsFixture, NULL, vcs_set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	ADD("worktree", test_worktree);
	ADD("settle", test_settle);
	ADD("bounds", test_bounds);
	ADD("several", test_several);
	ADD("agent", test_agent);
	return g_test_run();
}
