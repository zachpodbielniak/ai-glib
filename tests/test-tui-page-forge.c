/*
 * test-tui-page-forge.c - Pull requests and issues, against a stand-in forge
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "tui-page-test.h"

#include "test-server.h"

#define SHA "1234567890123456789012345678901234567890"
#define PR(NUMBER, TITLE, STATE) \
	"{\"number\":" NUMBER ",\"title\":\"" TITLE "\",\"body\":\"It is **bold** \\u001b[31m.\",\"state\":\"" STATE "\"," \
	"\"html_url\":\"https://github.com/o/r/pull/" NUMBER "\",\"user\":{\"login\":\"mona\"}," \
	"\"head\":{\"ref\":\"topic\",\"sha\":\"" SHA "\"},\"base\":{\"ref\":\"main\"}}"

static void
set_up_forge(PageFixture *f)
{
	page_forge(f);
	vcs_seed(f->directory);
	vcs_git(f->directory, "remote", "add", "origin", "https://github.com/o/r.git");
	page_forge_answer(f, "repos_o_r_pulls_state_open_per_page_100", "[" PR("7", "Add a thing", "open") "," PR("9", "Other", "open") "]");
	page_forge_answer(f, "repos_o_r_pulls_state_closed_per_page_100", "[]");
	page_forge_answer(f, "repos_o_r_pulls_7", PR("7", "Add a thing", "open"));
	page_forge_answer(f, "repos_o_r_commits_" SHA "_check-runs_per_page_100",
		"{\"check_runs\":[{\"name\":\"build\",\"conclusion\":\"success\",\"status\":\"completed\",\"html_url\":\"https://ci/1\"},"
		"{\"name\":\"lint\",\"conclusion\":\"failure\",\"status\":\"completed\",\"html_url\":\"https://ci/2\"}]}");
	page_forge_answer(f, "repos_o_r_commits_" SHA "_status", "{\"statuses\":[]}");
	page_forge_answer(f, "repos_o_r_issues_7_comments_per_page_100",
		"[{\"user\":{\"login\":\"hubot\"},\"body\":\"Looks *fine* to me\",\"created_at\":\"2026-12-31T00:00:00Z\"}]");
	page_forge_answer(f, "repos_o_r_pulls_7_comments_per_page_100", "[]");
	page_forge_answer(f, "repos_o_r_compare_" SHA "...aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa_per_page_1", "{\"ahead_by\":3,\"behind_by\":0}");
	page_forge_answer(f, "repos_o_r_compare_" SHA "...bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb_per_page_1", "{\"ahead_by\":1,\"behind_by\":0}");
}

static void
test_list_and_one(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *calls = NULL;

	(void)data;
	set_up_forge(f);
	page_open(f, "pr", NULL);
	page_wait(f, "Add a thing");
	g_assert_true(page_has(f, "mona"));
	page_press(f, "a");
	page_wait(f, "no closed pull requests");
	page_press(f, "a a");
	page_wait(f, "Add a thing");
	page_go(f, "#7");
	page_press(f, "RET");
	page_wait(f, "Comments (1)");
	g_assert_true(page_has(f, "Checks: 1 failed, 1 passed"));
	g_assert_true(page_has(f, "It is bold"));
	page_go(f, "hubot");
	page_press(f, "TAB");
	g_assert_true(page_has(f, "Looks fine to me"));

	/* the diff is another page */
	page_press(f, "d");
	g_assert_cmpstr(f->opened, ==, "diff pr 7");

	/* a comment says where it goes, and goes once */
	page_press(f, "c");
	page_answer(f, "thank you");
	page_expect_prompt(f, "Publicly comment on #7?");
	g_assert_cmpstr(ai_minibuffer_get_note(f->minibuffer), ==, "\"thank you\"");
	page_confirm(f, "Publicly comment");
	page_until(f, g_strcmp0(f->message, "The comment is posted") == 0);
	calls = page_forge_calls(f);
	g_assert_nonnull(strstr(calls, "{\"body\":\"thank you\"}"));
	page_wait(f, "Comments (1)");

	/* an address is shown before it is opened */
	page_go(f, "lint");
	page_press(f, "RET");
	page_expect_prompt(f, "Open this address?");
	g_assert_cmpstr(ai_minibuffer_get_note(f->minibuffer), ==, "https://ci/2");
	page_confirm(f, "Open this");
	g_assert_cmpstr(f->suspended, ==, "xdg-open https://ci/2");

	page_press(f, "b");
	page_wait(f, "Other");
}

static void
test_merge_and_review(PageFixture *f, gconstpointer data)
{
	g_autofree gchar *before = NULL;
	g_autofree gchar *calls = NULL;

	(void)data;
	set_up_forge(f);
	page_open(f, "pr", "https://github.com/o/r/pull/7");
	page_wait(f, "Comments (1)");
	page_press(f, "M");
	page_answer(f, "Squash");
	page_expect_prompt(f, "Merge #7 into main, squashed");
	g_assert_nonnull(strstr(ai_minibuffer_get_note(f->minibuffer), "CHECKS HAVE FAILED"));
	ai_minibuffer_handle_key(f->minibuffer, "RET");
	before = page_forge_calls(f);
	g_assert_null(strstr(before, "/merge"));
	page_press(f, "M");
	page_answer(f, "Squash");
	page_confirm(f, "Merge #7");
	page_until(f, g_strcmp0(f->message, "#7 is merged") == 0);
	calls = page_forge_calls(f);
	g_assert_nonnull(strstr(calls, "pulls/7/merge"));
	g_assert_nonnull(strstr(calls, SHA));
	g_assert_nonnull(strstr(calls, "squash"));
	page_wait(f, "Comments (1)");

	page_press(f, "v");
	page_answer(f, "Approve");
	page_expect_prompt(f, "What to say");
	page_answer(f, "good");
	page_confirm(f, "Approve #7, publicly, at commit 1234567890?");
	page_until(f, g_strcmp0(f->message, "The review is posted") == 0);
	{
		g_autofree gchar *after = page_forge_calls(f);

		g_assert_nonnull(strstr(after, "APPROVE"));
	}
	/* somebody pushed after the page was read: nothing is approved */
	page_wait(f, "Comments (1)");
	page_until(f, ((AiTuiBase *)f->page)->n_loading == 0);
	page_forge_answer(f, "repos_o_r_pulls_7",
		"{\"number\":7,\"title\":\"T\",\"state\":\"open\",\"html_url\":\"https://github.com/o/r/pull/7\",\"user\":{\"login\":\"mona\"},"
		"\"head\":{\"ref\":\"topic\",\"sha\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"},\"base\":{\"ref\":\"main\"}}");
	page_press(f, "v");
	page_answer(f, "Approve");
	page_answer(f, "again");
	page_confirm(f, "Approve #7");
	page_expect_prompt(f, "Read the pull request again now?");
	g_assert_true(page_has(f, "3 new commits since you looked"));
	{
		g_autofree gchar *after = page_forge_calls(f);

		g_assert_null(strstr(after, "again\""));
	}
	page_answer(f, "Yes");
	page_wait(f, "aaaaaaaaaaaaaaaa");
	g_assert_false(page_has(f, "since you looked"));
	/* what was written is offered again */
	page_press(f, "v");
	page_answer(f, "Approve");
	page_expect_prompt(f, "What to say");
	g_assert_cmpstr(ai_minibuffer_get_input(f->minibuffer), ==, "again");
	page_answer(f, "");
	ai_minibuffer_cancel(f->minibuffer);
	/* an empty comment review says nothing */
	page_press(f, "v");
	page_answer(f, "Comment");
	page_answer(f, "");
	g_assert_nonnull(strstr(f->message, "nothing to say"));
}

/* A branch that moved while its diff was read: refused, nothing is lost. */
static void
test_review_refused(PageFixture *f, gconstpointer data)
{
	static const gchar patch[] =
		"diff --git a/one.txt b/one.txt\n--- a/one.txt\n+++ b/one.txt\n@@ -1,2 +1,2 @@\n first\n-second\n+second new\n";
	g_autofree gchar *calls = NULL;

	(void)data;
	set_up_forge(f);
	page_forge_answer(f, "Accept: application/vnd.github.diff", patch);
	page_open(f, "pr", "7");
	page_wait(f, "Comments (1)");
	page_forge_answer(f, "repos_o_r_pulls_7", PR("7", "Add a thing", "open"));
	page_open(f, "diff", "pr 7");
	page_wait(f, "second new");
	page_go(f, "second new");
	page_until(f, (page_press(f, "c"), ai_minibuffer_get_state(f->minibuffer) == AI_MINIBUFFER_PROMPT));
	page_answer(f, "why though?");
	page_wait(f, "why though?");
	page_forge_answer(f, "moved", "");
	page_press(f, "S");
	page_answer(f, "Request changes");
	page_answer(f, "see below");
	page_expect_prompt(f, "request changes on #7 at commit 1234567890");
	page_answer(f, "Yes");
	page_expect_prompt(f, "Read the newer changes now?");
	g_assert_true(page_has(f, "since you looked"));
	g_assert_true(page_has(f, "why though?"));
	calls = page_forge_calls(f);
	g_assert_null(strstr(calls, "REQUEST_CHANGES"));
	page_answer(f, "Yes");
	page_wait(f, "At commit bbbbbbbbbb");
	page_wait(f, "why though?");
}

static void
test_watch(PageFixture *f, gconstpointer data)
{
	(void)data;
	set_up_forge(f);
	page_open(f, "pr", "7");
	page_wait(f, "Comments (1)");
	page_press(f, "w");
	page_answer(f, "Tell me");
	g_assert_true(page_has(f, "changes are said below"));
	/* it is not the page's */
	page_open(f, "pr", "7");
	page_wait(f, "changes are said below");
	page_press(f, "w");
	page_answer(f, "Stop watching");
	g_assert_false(page_has(f, "Watched"));
	page_press(f, "l");
	g_assert_cmpstr(f->message, ==, "Linked to this session");
}

static void
test_stalled(PageFixture *f, gconstpointer data)
{
	(void)data;
	set_up_forge(f);
	page_forge_answer(f, "stall", "");
	page_open(f, "pr", NULL);
	g_assert_true(page_has(f, "Loading the pull requests"));
	page_assert_heartbeat(300);
	g_assert_true(page_has(f, "Loading the pull requests"));
	page_shut(f);
	page_open(f, "issues", NULL);
	page_assert_heartbeat(200);
	page_shut(f);
}

static void
test_no_forge(PageFixture *f, gconstpointer data)
{
	(void)data;
	vcs_seed(f->directory);
	page_open(f, "pr", NULL);
	page_wait(f, "Could not load the pull requests");
	page_press(f, "c");
	page_press(f, "M v w d");
}

static void
test_issues(PageFixture *f, gconstpointer data)
{
	g_auto(GStrv) links = NULL;

	(void)data;
	set_up_forge(f);
	page_forge_answer(f, "repos_o_r_issues_state_open_per_page_100",
		"[{\"number\":3,\"title\":\"It breaks\",\"body\":\"When *pressed*\",\"state\":\"open\",\"html_url\":\"https://github.com/o/r/issues/3\","
		"\"labels\":[{\"name\":\"bug\"}],\"assignee\":{\"login\":\"mona\"}},"
		"{\"number\":7,\"title\":\"A request\",\"state\":\"open\",\"html_url\":\"https://github.com/o/r/pull/7\",\"pull_request\":{\"url\":\"x\"}}]");
	page_forge_answer(f, "repos_o_r_issues_3",
		"{\"number\":3,\"title\":\"It breaks\",\"body\":\"When *pressed*\",\"state\":\"open\",\"html_url\":\"https://github.com/o/r/issues/3\"}");
	page_forge_answer(f, "repos_o_r_issues_3_comments_per_page_100",
		"[{\"user\":{\"login\":\"hubot\"},\"body\":\"Same here\",\"created_at\":\"2026-12-31T00:00:00Z\"}]");
	page_open(f, "issues", NULL);
	page_wait(f, "It breaks");
	g_assert_false(page_has(f, "A request"));
	g_assert_true(page_has(f, "Nothing yet"));
	page_go(f, "It breaks");
	page_press(f, "RET");
	page_wait(f, "Same here");
	g_assert_true(page_has(f, "bug"));
	page_go(f, "It breaks");
	page_press(f, "l");
	g_assert_true(page_has(f, "Linked to this session (1)"));
	links = ai_work_session_dup_links(f->work);
	g_assert_cmpstr(links[0], ==, "https://github.com/o/r/issues/3");
	page_go(f, "mona");
	page_press(f, "w");
	page_answer(f, "In this session");
	g_assert_nonnull(strstr(f->composed, "It breaks"));
	g_assert_nonnull(strstr(f->composed, "Same here"));
	page_press(f, "c");
	g_assert_nonnull(strstr(f->message, "Only for an issue of a tracker"));
	page_press(f, "L");
	page_answer(f, "not an address");
	g_assert_true(page_has(f, "session (1)"));
}

static void
test_tracker(PageFixture *f, gconstpointer data)
{
	TServer *server = tserver_new();
	g_autoptr(GPtrArray) trackers = g_ptr_array_new_with_free_func(g_object_unref);

	(void)data;
	vcs_seed(f->directory);
	tserver_set_response(server, 200, "{\"data\":{\"searchIssues\":{\"nodes\":[{\"identifier\":\"ENG-5\",\"title\":\"From the tracker\","
		"\"description\":\"d\",\"url\":\"https://linear.app/x/issue/ENG-5\",\"state\":{\"name\":\"Todo\"}}]}}}");
	g_ptr_array_add(trackers, ai_linear_tracker_new("key", server->base_url));
	ai_tui_share(f->conversation, "issue-trackers", trackers, NULL);
	page_open(f, "issues", "broken");
	page_wait(f, "From the tracker");
	/* the forge has no remote, and says so in its own section */
	g_assert_true(page_has(f, "On the forge"));
	page_shut(f);
	tserver_free(server);
}

int
main(int argc, char *argv[])
{
	page_test_init(&argc, &argv);
	PAGE_TEST("/tui-page/pr/list-and-one", test_list_and_one);
	PAGE_TEST("/tui-page/pr/merge-and-review", test_merge_and_review);
	PAGE_TEST("/tui-page/pr/review-refused", test_review_refused);
	PAGE_TEST("/tui-page/pr/watch", test_watch);
	PAGE_TEST("/tui-page/pr/stalled", test_stalled);
	PAGE_TEST("/tui-page/pr/no-forge", test_no_forge);
	PAGE_TEST("/tui-page/issues/forge", test_issues);
	PAGE_TEST("/tui-page/issues/tracker", test_tracker);
	return g_test_run();
}
