/*
 * test-vcs-forge.c - What is sent to git, gh, glab and tea, to the letter
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * gh, glab and tea are one script that writes down its arguments and its
 * stdin and answers from a file named after the last argument. Nothing
 * here reaches a network, and no real forge was ever asked.
 */

#include "test-vcs-util.h"

static const gchar stub[] =
	"#!/bin/sh\n"
	"n=$(ls \"$HOME/calls\" | wc -l)\n"
	"call=\"$HOME/calls/$(printf %03d \"$n\")\"\n"
	"{ printf '%s' \"${0##*/}\"; for a in \"$@\"; do printf ' %s' \"$a\"; last=\"$a\"; done; echo; } > \"$call\"\n"
	"case \" $* \" in *' --input - '*|*' @- '*) cat >> \"$call\" ;; esac\n"
	"[ \"$1\" = login ] && last=login\n"
	"name=$(printf '%s' \"$last\" | tr '/?&=%' '_____')\n"
	"if [ -f \"$HOME/answers/$name.fail\" ]; then cat \"$HOME/answers/$name.fail\" >&2; exit 1; fi\n"
	"if [ -f \"$HOME/answers/$name\" ]; then cat \"$HOME/answers/$name\"; else echo '{\"id\":1}'; fi\n";

static void
set_up(VcsFixture *f, gconstpointer data)
{
	static gboolean once = FALSE;
	g_autofree gchar *bin = NULL;
	g_autofree gchar *calls = NULL;
	static const gchar *const names[] = { "gh", "glab", "tea" };
	gsize i;

	vcs_set_up(f, data);
	bin = g_build_filename(f->root, "bin", NULL);
	calls = g_build_filename(f->root, "calls", NULL);
	g_mkdir_with_parents(calls, 0755);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		vcs_write_script(bin, names[i], stub);
	if (!once)
	{
		g_autofree gchar *path = g_strconcat(bin, ":", g_getenv("PATH"), NULL);

		g_setenv("PATH", path, TRUE);
		once = TRUE;
	}
	vcs_seed(f->repo);
}

static void
answer(VcsFixture *f, const gchar *name, const gchar *text)
{
	g_autofree gchar *dir = g_build_filename(f->root, "answers", NULL);

	vcs_write(dir, name, text);
}

static gchar *
call(VcsFixture *f, guint number)
{
	g_autofree gchar *dir = g_build_filename(f->root, "calls", NULL);
	g_autofree gchar *name = g_strdup_printf("%03u", number);
	gchar *text = vcs_read(dir, name);

	return text != NULL ? g_strchomp(text) : NULL;
}

static guint
n_calls(VcsFixture *f)
{
	g_autofree gchar *dir = g_build_filename(f->root, "calls", NULL);
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	guint n = 0;

	while (g_dir_read_name(d) != NULL)
		n++;
	return n;
}

#define SHA "1234567890123456789012345678901234567890"
#define NEWER "ffffffffffffffffffffffffffffffffffffffff"
#define PR_AT(sha) \
	"{\"number\":7,\"title\":\"T\",\"state\":\"open\",\"head\":{\"ref\":\"topic\",\"sha\":\"" sha "\"}," \
	"\"base\":{\"ref\":\"main\"}}"
#define GITHUB_PR \
	"{\"number\":7,\"title\":\"T\",\"body\":null,\"state\":\"open\",\"html_url\":\"https://github.com/o/r/pull/7\"," \
	"\"draft\":true,\"merged_at\":null,\"user\":{\"login\":\"me\"},\"head\":{\"ref\":\"topic\",\"sha\":\"" SHA "\"}," \
	"\"base\":{\"ref\":\"main\"}}"
#define GITLAB_MR \
	"{\"iid\":7,\"title\":\"T\",\"description\":\"D\",\"state\":\"opened\",\"web_url\":\"u\",\"sha\":\"" SHA "\"," \
	"\"author\":{\"username\":\"me\"},\"source_branch\":\"topic\",\"target_branch\":\"main\"}"

static void
test_status_and_commit(VcsFixture *f, gconstpointer data)
{
	static const gchar *const paths[] = { "*.txt", "gone.txt", NULL };
	static const gchar *const bad[] = { "../x", NULL };
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(AiForgeStatus) status = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *hooks = g_build_filename(f->repo, ".git", "hooks", NULL);
	g_autofree gchar *first = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *files = NULL;
	g_autofree gchar *staged = NULL;
	g_autofree gchar *all = NULL;

	(void)data;
	vcs_write(f->repo, "gone.txt", "x\n");
	vcs_git(f->repo, "add", "-A");
	vcs_git(f->repo, "commit", "-qm", "more");
	vcs_write(f->repo, "one.txt", "staged\n");
	vcs_git(f->repo, "add", "one.txt");
	vcs_remove(f->repo, "gone.txt");
	vcs_write(f->repo, "*.txt", "a star\n");
	vcs_write(f->repo, "new.txt", "n\n");
	g_mkdir_with_parents(hooks, 0755);
	vcs_write_script(hooks, "pre-commit", "#!/bin/sh\nexit 0\n");
	vcs_write(hooks, "commit-msg", "not executable\n");
	status = ai_forge_get_status(forge, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_forge_status_get_branch(status), ==, "main");
	g_assert_cmpuint(ai_forge_status_get_n_staged(status), ==, 1);
	g_assert_cmpuint(ai_forge_status_get_n_unstaged(status), ==, 1);
	g_assert_cmpuint(ai_forge_status_get_n_untracked(status), ==, 2);
	g_assert_cmpuint(g_strv_length((gchar **)ai_forge_status_get_commit_hooks(status)), ==, 1);
	g_assert_cmpstr(ai_forge_status_get_commit_hooks(status)[0], ==, "pre-commit");
	g_assert_null(ai_forge_status_get_push_target(status));
	/* Hooks that the configuration names run as well. */
	vcs_git(f->repo, "config", "hook.mine.command", "true");
	vcs_git(f->repo, "config", "hook.mine.event", "commit-msg");
	vcs_git(f->repo, "config", "--add", "hook.mine.event", "reference-transaction");
	g_clear_object(&status);
	status = ai_forge_get_status(forge, NULL, &error);
	g_assert_cmpuint(g_strv_length((gchar **)ai_forge_status_get_commit_hooks(status)), ==, 3);
	g_assert_cmpstr(ai_forge_status_get_push_hooks(status)[0], ==, "reference-transaction");

	g_assert_null(ai_forge_commit(forge, " \n", NULL, FALSE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_null(ai_forge_commit(forge, "m", bad, FALSE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME);
	g_clear_error(&error);

	/* Only the two that were named: a star is a name, and what else is
	 * staged stays staged. */
	first = ai_forge_commit(forge, "subject\n\n# a heading, not a comment\n", paths, FALSE, NULL, &error);
	g_assert_no_error(error);
	head = vcs_git_out(f->repo, "rev-parse", "HEAD");
	g_assert_cmpstr(first, ==, head);
	message = vcs_git_out(f->repo, "log", "-1", "--format=%B");
	g_assert_cmpstr(g_strstrip(message), ==, "subject\n\n# a heading, not a comment");
	files = vcs_git_out(f->repo, "show", "--name-status", "--format=", "HEAD");
	g_assert_cmpstr(files, ==, "A\t*.txt\nD\tgone.txt");
	staged = vcs_git_out(f->repo, "diff", "--cached", "--name-only");
	g_assert_cmpstr(staged, ==, "one.txt");

	/* A hook that refuses: no commit, and everything still there. */
	vcs_write_script(hooks, "pre-commit", "#!/bin/sh\necho tests failed >&2\nexit 1\n");
	g_assert_null(ai_forge_commit(forge, "m", NULL, TRUE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_assert_nonnull(strstr(error->message, "tests failed"));
	g_clear_error(&error);
	vcs_assert_file(f->repo, "new.txt", "n\n");
	vcs_remove(hooks, "pre-commit");
	all = ai_forge_commit(forge, "rest", NULL, TRUE, NULL, &error);
	g_assert_no_error(error);
	g_free(files);
	files = vcs_git_out(f->repo, "status", "--porcelain");
	g_assert_cmpstr(files, ==, "");
}

static void
test_push(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(AiForgeStatus) status = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *bare = g_build_filename(f->root, "bare", NULL);
	g_autofree gchar *other = g_build_filename(f->root, "other", NULL);
	g_autofree gchar *refs = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *forced = NULL;
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *now = NULL;

	(void)data;
	g_assert_null(ai_forge_push(forge, NULL, AI_FORGE_PUSH_NONE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_mkdir_with_parents(bare, 0755);
	vcs_git(bare, "init", "-q", "--bare");
	vcs_git(f->repo, "remote", "add", "origin", bare);
	vcs_git(f->repo, "tag", "v1");
	vcs_git(f->repo, "config", "push.default", "matching");
	vcs_git(f->repo, "config", "push.followTags", "true");
	vcs_git(f->repo, "branch", "secret");
	vcs_git(f->repo, "checkout", "-qb", "topic");
	said = ai_forge_push(forge, NULL, AI_FORGE_PUSH_SET_UPSTREAM, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(said, ==, "origin refs/heads/topic");
	/* That one ref and nothing else, whatever the configuration says. */
	refs = vcs_git_out(bare, "for-each-ref", "--format=%(refname)");
	g_assert_cmpstr(refs, ==, "refs/heads/topic");
	status = ai_forge_get_status(forge, NULL, NULL);
	g_assert_cmpstr(ai_forge_status_get_upstream(status), ==, "origin/topic");
	g_assert_cmpstr(ai_forge_status_get_push_target(status), ==, "origin topic");

	/* Rewritten here: a plain push refuses, a lease replaces. */
	vcs_git(f->repo, "commit", "-q", "--amend", "-m", "rewritten");
	g_assert_null(ai_forge_push(forge, NULL, AI_FORGE_PUSH_NONE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_clear_error(&error);
	again = ai_forge_push(forge, "topic", AI_FORGE_PUSH_FORCE_WITH_LEASE, NULL, &error);
	g_assert_no_error(error);

	/* Somebody else pushed: their commit survives the lease. */
	vcs_git(f->root, "clone", "-q", "-b", "topic", bare, other);
	vcs_write(other, "theirs.txt", "t\n");
	vcs_git(other, "add", "-A");
	vcs_git(other, "commit", "-qm", "theirs");
	vcs_git(other, "push", "-q");
	theirs = vcs_git_out(other, "rev-parse", "HEAD");
	vcs_git(f->repo, "commit", "-q", "--amend", "-m", "again");
	forced = ai_forge_push(forge, NULL, AI_FORGE_PUSH_FORCE_WITH_LEASE, NULL, &error);
	g_assert_null(forced);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_clear_error(&error);
	now = vcs_git_out(bare, "rev-parse", "topic");
	g_assert_cmpstr(now, ==, theirs);

	g_assert_null(ai_forge_push(forge, "main", AI_FORGE_PUSH_FORCE_WITH_LEASE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	g_assert_null(ai_forge_push(forge, "secret", AI_FORGE_PUSH_FORCE_WITH_LEASE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_null(ai_forge_push(forge, "--all", AI_FORGE_PUSH_NONE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

static AiReview *
make_review(void)
{
	g_autoptr(AiDiff) diff = ai_diff_new_from_texts("a.c", "1\n2\n3\n", "1\nTWO\n3\n", 3, FALSE);
	g_autoptr(AiDiff) later = NULL;
	AiReview *review = ai_review_new("x");
	AiDiffFile *file = ai_diff_get_file(diff, 0);

	ai_review_set_summary(review, "Overall");
	ai_review_add(review, file, AI_DIFF_SIDE_NEW, 2, 3, "both", NULL);
	ai_review_add(review, file, AI_DIFF_SIDE_OLD, 1, 0, "old one", NULL);
	return review;
}

static void
test_github(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(AiForgeRequest) made = NULL;
	g_autoptr(AiReview) review = make_review();
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(GError) error = NULL;
	g_autolist(AiForgeRequest) list = NULL;
	g_autolist(AiForgeCheck) checks = NULL;
	g_autolist(AiForgeNote) notes = NULL;
	g_autofree gchar *c0 = NULL;
	g_autofree gchar *c1 = NULL;
	g_autofree gchar *reviewed = NULL;
	g_autofree gchar *merged = NULL;
	guint at;

	(void)data;
	vcs_git(f->repo, "remote", "add", "origin", "git@github.com:o/r.git");
	vcs_git(f->repo, "checkout", "-qb", "topic");
	answer(f, "repos_o_r", "{\"default_branch\":\"main\"}");
	answer(f, "repos_o_r_pulls", GITHUB_PR);
	made = ai_forge_create_request(forge, "It's \"T\"", "line\nline", NULL, NULL, TRUE, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_forge_request_get_number(made), ==, 7);
	g_assert_true(ai_forge_request_get_is_draft(made));
	g_assert_cmpstr(ai_forge_request_get_body(made), ==, "");
	c0 = call(f, 0);
	g_assert_cmpstr(c0, ==, "gh api --hostname github.com --method GET repos/o/r");
	c1 = call(f, 1);
	g_assert_cmpstr(c1, ==, "gh api --hostname github.com --method POST --input - repos/o/r/pulls\n"
		"{\"title\":\"It's \\\"T\\\"\",\"body\":\"line\\nline\",\"head\":\"topic\",\"base\":\"main\",\"draft\":true}");

	answer(f, "repos_o_r_pulls_state_open_per_page_100", "[" GITHUB_PR ",null,7,{}]");
	list = ai_forge_list_requests(forge, NULL, NULL, &error);
	g_assert_cmpuint(g_list_length(list), ==, 1);

	answer(f, "repos_o_r_pulls_7", GITHUB_PR);
	answer(f, "repos_o_r_commits_" SHA "_check-runs_per_page_100",
	       "{\"check_runs\":[{\"name\":\"build\",\"conclusion\":\"success\"},{\"name\":\"lint\",\"conclusion\":null},"
	       "{\"name\":\"new\",\"conclusion\":\"something_new\"}]}");
	answer(f, "repos_o_r_commits_" SHA "_status", "{\"statuses\":[{\"context\":\"ci\",\"state\":\"failure\"}]}");
	checks = ai_forge_list_checks(forge, 7, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_length(checks), ==, 4);
	g_assert_cmpint(ai_forge_check_get_state(checks->data), ==, AI_FORGE_CHECK_PASSED);
	g_assert_cmpint(ai_forge_check_get_state(checks->next->data), ==, AI_FORGE_CHECK_PENDING);
	g_assert_cmpint(ai_forge_check_get_state(checks->next->next->data), ==, AI_FORGE_CHECK_PENDING);
	g_assert_cmpint(ai_forge_check_get_state(checks->next->next->next->data), ==, AI_FORGE_CHECK_FAILED);

	answer(f, "repos_o_r_issues_7_comments_per_page_100", "[{\"body\":\"hi\",\"user\":{\"login\":\"a\"}},{\"body\":null}]");
	answer(f, "repos_o_r_pulls_7_comments_per_page_100", "[{\"body\":\"on a line\",\"path\":\"a.c\",\"line\":3,\"user\":null}]");
	notes = ai_forge_list_comments(forge, 7, NULL, &error);
	g_assert_cmpuint(g_list_length(notes), ==, 2);
	g_assert_cmpstr(ai_forge_note_get_path(notes->next->data), ==, "a.c");
	g_assert_cmpuint(ai_forge_note_get_line(notes->next->data), ==, 3);

	at = n_calls(f);
	g_assert_true(ai_forge_review_request(forge, made, AI_FORGE_REVIEW_REQUEST_CHANGES, review, NULL, &error));
	g_assert_no_error(error);
	reviewed = call(f, at + 1);
	g_assert_cmpstr(reviewed, ==, "gh api --hostname github.com --method POST --input - repos/o/r/pulls/7/reviews\n"
		"{\"event\":\"REQUEST_CHANGES\",\"commit_id\":\"" SHA "\",\"body\":\"Overall\",\"comments\":["
		"{\"path\":\"a.c\",\"body\":\"both\",\"line\":3,\"side\":\"RIGHT\",\"start_line\":2,\"start_side\":\"RIGHT\"},"
		"{\"path\":\"a.c\",\"body\":\"old one\",\"line\":1,\"side\":\"LEFT\"}]}");

	/* Merging names the commit that was looked at, or does not happen. */
	at = n_calls(f);
	g_assert_false(ai_forge_merge(forge, 7, AI_FORGE_MERGE_SQUASH, "HEAD", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_cmpuint(n_calls(f), ==, at);
	g_assert_false(ai_forge_merge(forge, 7, AI_FORGE_MERGE_SQUASH, NEWER, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
	g_clear_error(&error);
	g_assert_cmpuint(n_calls(f), ==, at + 2);
	g_assert_true(ai_forge_merge(forge, 7, AI_FORGE_MERGE_SQUASH, SHA, NULL, &error));
	merged = call(f, at + 3);
	g_assert_cmpstr(merged, ==, "gh api --hostname github.com --method PUT --input - repos/o/r/pulls/7/merge\n"
		"{\"merge_method\":\"squash\",\"sha\":\"" SHA "\"}");

	answer(f, "repos_o_r_pulls_7", "diff --git a/x b/x\n--- a/x\n+++ b/x\n@@ -1 +1 @@\n-a\n+b\n");
	diff = ai_forge_get_request_diff(forge, 7, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_diff_get_n_files(diff), ==, 1);
}

/* What was pushed after the person looked is not reviewed, nor merged. */
static void
test_moved(VcsFixture *f, gconstpointer data)
{
	static const struct { const gchar *compare; const gchar *says; } cases[] = {
		{ "{\"ahead_by\":1,\"behind_by\":0}", "The branch has 1 new commit since you looked" },
		{ "{\"ahead_by\":2,\"behind_by\":0}", "The branch has 2 new commits since you looked" },
		{ "{\"ahead_by\":2,\"behind_by\":1}", "The branch was rewritten since you looked" },
		{ "{\"ahead_by\":\"2\"}", "The branch is not at the commit you looked at any more" },
		{ "[]", "The branch is not at the commit you looked at any more" },
	};
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(AiForgeRequest) shown = NULL;
	g_autoptr(AiForgeRequest) headless = NULL;
	g_autoptr(AiReview) review = make_review();
	g_autoptr(AiReview) lines = make_review();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *bin = g_build_filename(f->root, "bin", NULL);
	g_autofree gchar *racing = NULL;
	g_autofree gchar *posted = NULL;
	guint at;
	gsize i;

	(void)data;
	vcs_git(f->repo, "remote", "add", "origin", "https://github.com/o/r");
	answer(f, "repos_o_r_pulls_7", GITHUB_PR);
	shown = ai_forge_get_request(forge, 7, NULL, &error);
	g_assert_no_error(error);

	/* GitHub wants words for these, and only the lines have some. */
	ai_review_set_summary(lines, " \n");
	at = n_calls(f);
	g_assert_true(ai_forge_review_request(forge, shown, AI_FORGE_REVIEW_COMMENT, lines, NULL, &error));
	posted = call(f, at + 1);
	g_assert_nonnull(strstr(posted, "\"body\":\"See the comments on the lines.\",\"comments\":[{"));
	g_clear_pointer(&posted, g_free);
	at = n_calls(f);
	g_assert_true(ai_forge_review_request(forge, shown, AI_FORGE_REVIEW_APPROVE, NULL, NULL, &error));
	posted = call(f, at + 1);
	g_assert_true(g_str_has_suffix(posted, "{\"event\":\"APPROVE\",\"commit_id\":\"" SHA "\",\"comments\":[]}"));
	at = n_calls(f);
	g_assert_false(ai_forge_review_request(forge, shown, AI_FORGE_REVIEW_REQUEST_CHANGES, NULL, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_cmpuint(n_calls(f), ==, at);

	answer(f, "repos_o_r_pulls_7", PR_AT(NEWER));
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		answer(f, "repos_o_r_compare_" SHA "..." NEWER "_per_page_1", cases[i].compare);
		at = n_calls(f);
		g_assert_false(ai_forge_review_request(forge, shown, AI_FORGE_REVIEW_APPROVE, review, NULL, &error));
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
		g_assert_true(g_str_has_prefix(error->message, cases[i].says));
		g_clear_error(&error);
		g_assert_false(ai_forge_merge(forge, 7, AI_FORGE_MERGE_COMMIT, ai_forge_request_get_head_commit(shown), NULL, &error));
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
		g_assert_true(g_str_has_prefix(error->message, cases[i].says));
		g_clear_error(&error);
		/* Asked twice each time, and nothing sent. */
		g_assert_cmpuint(n_calls(f), ==, at + 4);
		g_assert_null(ai_forge_diff_request(forge, shown, NULL, &error));
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
		g_clear_error(&error);
	}

	/* Pushed between the question and the merge: GitHub refuses, and the
	 * reason given is the one it had. */
	answer(f, "repos_o_r_pulls_7", GITHUB_PR);
	answer(f, "newer", PR_AT(NEWER));
	answer(f, "repos_o_r_compare_" SHA "..." NEWER "_per_page_1", cases[1].compare);
	racing = g_strdup_printf("#!/bin/sh\ncase \"$*\" in *pulls/7/merge*) "
	                         "cp \"$HOME/answers/newer\" \"$HOME/answers/repos_o_r_pulls_7\"; "
	                         "echo 'HTTP 409 ghp_SECRET' >&2; exit 1 ;; esac\n%s", stub + strlen("#!/bin/sh\n"));
	vcs_write_script(bin, "gh", racing);
	g_assert_false(ai_forge_merge(forge, 7, AI_FORGE_MERGE_COMMIT, SHA, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
	g_assert_cmpstr(error->message, ==, "The branch has 2 new commits since you looked; look at it again first");
	g_clear_error(&error);

	/* A request that came without its commit. */
	answer(f, "repos_o_r_pulls_7", "{\"number\":7}");
	headless = ai_forge_get_request(forge, 7, NULL, &error);
	at = n_calls(f);
	g_assert_false(ai_forge_review_request(forge, headless, AI_FORGE_REVIEW_APPROVE, NULL, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_false(ai_forge_review(forge, 7, AI_FORGE_REVIEW_APPROVE, NULL, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_assert_cmpuint(n_calls(f), ==, at);
}

static void
test_gitlab(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiForge) forge = g_object_new(AI_TYPE_FORGE, "directory", f->repo, "kind", AI_FORGE_GITLAB, NULL);
	g_autoptr(AiForge) guess = ai_forge_new(f->repo);
	g_autoptr(AiForgeRequest) made = NULL;
	g_autoptr(AiReview) review = make_review();
	g_autoptr(GError) error = NULL;
	g_autolist(AiForgeCheck) checks = NULL;
	g_autofree gchar *c0 = NULL;
	g_autofree gchar *note = NULL;
	g_autofree gchar *approve = NULL;
	g_autofree gchar *merged = NULL;
	guint at;

	(void)data;
	vcs_git(f->repo, "remote", "add", "origin", "https://me:hunter2@git.example.invalid:8443/group/sub/r.git");
	g_assert_null(ai_forge_get_request(guess, 7, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
	g_assert_null(strstr(error->message, "hunter2"));
	g_clear_error(&error);
	answer(f, "projects_group_2Fsub_2Fr_merge_requests", GITLAB_MR);
	made = ai_forge_create_request(forge, "T", NULL, "topic", "main", TRUE, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_forge_request_get_state(made), ==, "open");
	g_assert_cmpstr(ai_forge_request_get_head_commit(made), ==, SHA);
	c0 = call(f, 0);
	g_assert_cmpstr(c0, ==, "glab api --hostname git.example.invalid:8443 --method POST --header Content-Type: application/json "
		"--input - projects/group%2Fsub%2Fr/merge_requests\n"
		"{\"title\":\"Draft: T\",\"source_branch\":\"topic\",\"target_branch\":\"main\"}");

	answer(f, "projects_group_2Fsub_2Fr_merge_requests_7_pipelines_per_page_1", "[{\"id\":42}]");
	answer(f, "projects_group_2Fsub_2Fr_pipelines_42_jobs_per_page_100", "[{\"name\":\"t\",\"status\":\"failed\"}]");
	checks = ai_forge_list_checks(forge, 7, NULL, &error);
	g_assert_cmpuint(g_list_length(checks), ==, 1);

	at = n_calls(f);
	answer(f, "projects_group_2Fsub_2Fr_merge_requests_7", GITLAB_MR);
	g_assert_false(ai_forge_review_request(forge, made, AI_FORGE_REVIEW_REQUEST_CHANGES, review, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	g_assert_cmpuint(n_calls(f), ==, at);
	g_assert_true(ai_forge_review_request(forge, made, AI_FORGE_REVIEW_APPROVE, review, NULL, &error));
	note = call(f, at + 1);
	g_assert_nonnull(strstr(note, "merge_requests/7/notes\n{\"body\":\"Overall\\n\\n**a.c:2**\\n\\nboth\\n\\n**a.c:1** (before the change)"));
	approve = call(f, at + 2);
	g_assert_true(g_str_has_suffix(approve, "projects/group%2Fsub%2Fr/merge_requests/7/approve\n{\"sha\":\"" SHA "\"}"));

	g_assert_true(ai_forge_merge(forge, 7, AI_FORGE_MERGE_SQUASH, SHA, NULL, &error));
	merged = call(f, at + 4);
	g_assert_true(g_str_has_suffix(merged, "merge_requests/7/merge\n{\"sha\":\"" SHA "\",\"squash\":true}"));

	/* Pushed after the last look and before the approval: GitLab's own
	 * check, and its words are not passed on. */
	answer(f, "projects_group_2Fsub_2Fr_merge_requests_7_approve.fail", "409 SHA does not match HEAD glpat-SECRET");
	g_assert_false(ai_forge_review_request(forge, made, AI_FORGE_REVIEW_APPROVE, review, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_assert_true(g_str_has_prefix(error->message, "The comments were posted, the approval was not: "));
	g_assert_null(strstr(error->message, "SECRET"));
	g_clear_error(&error);

	/* Pushed since the request was shown: not even the note. */
	answer(f, "projects_group_2Fsub_2Fr_merge_requests_7", "{\"iid\":7,\"state\":\"opened\",\"sha\":\"" NEWER "\"}");
	answer(f, "projects_group_2Fsub_2Fr_repository_compare_from_" SHA "_to_" NEWER, "{\"commits\":[{},{},{}]}");
	at = n_calls(f);
	g_assert_false(ai_forge_review_request(forge, made, AI_FORGE_REVIEW_APPROVE, review, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
	g_assert_cmpstr(error->message, ==, "The branch has 3 new commits since you looked; look at it again first");
	g_assert_cmpuint(n_calls(f), ==, at + 2);
}

static void
test_gitea(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(AiForgeRequest) shown = NULL;
	g_autoptr(AiReview) review = make_review();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *login = NULL;
	g_autofree gchar *posted = NULL;
	g_autofree gchar *merged = NULL;
	guint at;

	(void)data;
	vcs_git(f->repo, "remote", "add", "origin", "ssh://git@codeberg.org:22/o/r.git");
	g_assert_false(ai_forge_comment(forge, 7, "x", NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	answer(f, "login", "[{\"name\":\"elsewhere\",\"url\":\"https://x.invalid\"},{\"name\":\"berg\",\"url\":\"https://codeberg.org\"}]");
	answer(f, "repos_o_r_pulls_7", PR_AT(SHA));
	shown = ai_forge_get_request(forge, 7, NULL, &error);
	g_assert_no_error(error);
	login = call(f, 1);
	g_assert_cmpstr(login, ==, "tea login list --output json");
	at = n_calls(f);
	g_assert_true(ai_forge_review_request(forge, shown, AI_FORGE_REVIEW_APPROVE, review, NULL, &error));
	g_assert_no_error(error);
	posted = call(f, at + 2);
	g_assert_cmpstr(posted, ==, "tea api --login berg --method POST --data @- repos/o/r/pulls/7/reviews\n"
		"{\"event\":\"APPROVED\",\"commit_id\":\"" SHA "\",\"body\":\"Overall\",\"comments\":["
		"{\"path\":\"a.c\",\"body\":\"both\",\"new_position\":3},{\"path\":\"a.c\",\"body\":\"old one\",\"old_position\":1}]}");
	answer(f, "repos_o_r_pulls_7_merge", "");
	at = n_calls(f);
	g_assert_true(ai_forge_merge(forge, 7, AI_FORGE_MERGE_COMMIT, SHA, NULL, &error));
	merged = call(f, at + 2);
	g_assert_nonnull(strstr(merged, "pulls/7/merge\n{\"Do\":\"merge\",\"head_commit_id\":\"" SHA "\"}"));
	answer(f, "repos_o_r_pulls_7_merge", "{\"message\":\"head out of date\"}");
	g_assert_false(ai_forge_merge(forge, 7, AI_FORGE_MERGE_COMMIT, SHA, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_clear_error(&error);
	/* This API records the commit and refuses none, so it is asked first. */
	answer(f, "repos_o_r_pulls_7", PR_AT(NEWER));
	answer(f, "repos_o_r_compare_" SHA "..." NEWER, "{\"total_commits\":1}");
	at = n_calls(f);
	g_assert_false(ai_forge_review_request(forge, shown, AI_FORGE_REVIEW_APPROVE, NULL, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
	g_assert_cmpstr(error->message, ==, "The branch has 1 new commit since you looked; look at it again first");
	g_clear_error(&error);
	g_assert_cmpuint(n_calls(f), ==, at + 3);

	/* tea says 0 for a refusal and prints why. */
	answer(f, "repos_o_r_issues_7_comments", "{\"message\":\"token abc is bad\"}");
	g_assert_false(ai_forge_comment(forge, 7, "x", NULL, &error));
	g_assert_nonnull(error);
	g_assert_null(strstr(error->message, "abc"));
	g_clear_error(&error);
	/* Nor is that an empty diff, which would read as "nothing changed". */
	answer(f, "repos_o_r_pulls_7.diff", "{\"message\":\"not found\"}");
	g_assert_null(ai_forge_get_request_diff(forge, 7, NULL, &error));
	g_assert_nonnull(error);
}

/* What a connector prints may hold a token, so only its kind is told. */
static void
test_failures(VcsFixture *f, gconstpointer data)
{
	static const struct { const gchar *text; GIOErrorEnum code; } cases[] = {
		{ "HTTP 401: Bad credentials ghp_SECRET", G_IO_ERROR_PERMISSION_DENIED },
		{ "HTTP 404: Not Found ghp_SECRET", G_IO_ERROR_NOT_FOUND },
		{ "dial tcp: no such host ghp_SECRET", G_IO_ERROR_HOST_UNREACHABLE },
		{ "HTTP 422 ghp_SECRET", G_IO_ERROR_INVALID_ARGUMENT },
		{ "ghp_SECRET", G_IO_ERROR_FAILED },
	};
	static const gchar *const answers[] = { "", "null", "7", "[", "[]", "{}", "{\"number\":\"7\"}", "{\"number\":-1}" };
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	gsize i;

	(void)data;
	vcs_git(f->repo, "remote", "add", "origin", "https://github.com/o/r");
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GError) error = NULL;

		answer(f, "repos_o_r_pulls_7.fail", cases[i].text);
		g_assert_null(ai_forge_get_request(forge, 7, NULL, &error));
		g_assert_error(error, G_IO_ERROR, (gint)cases[i].code);
		g_assert_null(strstr(error->message, "SECRET"));
	}
	{
		g_autofree gchar *dir = g_build_filename(f->root, "answers", NULL);

		vcs_remove(dir, "repos_o_r_pulls_7.fail");
	}
	for (i = 0; i < G_N_ELEMENTS(answers); i++)
	{
		g_autoptr(GError) error = NULL;

		answer(f, "repos_o_r_pulls_7", answers[i]);
		g_assert_null(ai_forge_get_request(forge, 7, NULL, &error));
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
	}
}

static void
test_async(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(AiReview) review = make_review();
	g_autoptr(AiForgeRequest) shown = NULL;
	g_autoptr(AiForgeStatus) status = NULL;
	g_autoptr(AiDiff) diff = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autolist(AiForgeRequest) list = NULL;
	g_autofree gchar *oid = NULL;
	g_autofree gchar *bin = g_build_filename(f->root, "bin", NULL);
	g_autofree gchar *slow = g_strdup_printf("#!/bin/sh\nsleep 0.3\n%s", stub + strlen("#!/bin/sh\n"));
	g_autofree gchar *posted = NULL;
	VcsWait wait = { 0 };

	(void)data;
	vcs_git(f->repo, "remote", "add", "origin", "https://github.com/o/r");
	vcs_write_script(bin, "gh", slow);
	answer(f, "repos_o_r_pulls_7", GITHUB_PR);
	shown = ai_forge_get_request(forge, 7, NULL, &error);
	g_assert_no_error(error);
	ai_forge_review_request_async(forge, shown, AI_FORGE_REVIEW_COMMENT, review, NULL, vcs_wait_done, &wait);
	/* Copied when it was sent: writing on does not change it. */
	ai_review_clear(review);
	result = vcs_wait_run(&wait);
	g_assert_cmpuint(wait.beats, >, 20);
	g_assert_true(ai_forge_review_request_finish(forge, result, &error));
	posted = call(f, 2);
	g_assert_nonnull(strstr(posted, "old one"));
	g_clear_object(&result);
	/* The stub answers both requests with the same text, which is no patch. */
	ai_forge_diff_request_async(forge, shown, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_cmpuint(wait.beats, >, 20);
	diff = ai_forge_diff_request_finish(forge, result, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_diff_get_n_files(diff), ==, 0);
	g_clear_object(&result);
	/* A number says nothing about the commit, so nothing is posted. */
	ai_forge_review_async(forge, 7, AI_FORGE_REVIEW_APPROVE, NULL, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_false(ai_forge_review_finish(forge, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_clear_object(&result);
	answer(f, "repos_o_r_pulls_state_all_per_page_100", "[]");
	ai_forge_list_requests_async(forge, "all", NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	list = ai_forge_list_requests_finish(forge, result, &error);
	g_assert_no_error(error);
	g_assert_null(list);
	g_clear_object(&result);
	ai_forge_get_status_async(forge, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	status = ai_forge_get_status_finish(forge, result, &error);
	g_assert_nonnull(status);
	g_clear_object(&result);
	vcs_write(f->repo, "x", "x\n");
	ai_forge_commit_async(forge, "m", NULL, TRUE, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	oid = ai_forge_commit_finish(forge, result, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(strlen(oid), ==, 40);
}

static gchar *
bare_remote(VcsFixture *f, const gchar *name)
{
	gchar *path = g_build_filename(f->root, name, NULL);

	vcs_git(f->root, "init", "-q", "--bare", path);
	vcs_git(f->repo, "remote", "add", name, path);
	return path;
}

/* A fork is where git itself would push, and the request says whose it is. */
static void
test_fork(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(AiForgeStatus) status = NULL;
	g_autoptr(AiForgeRequest) made = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *origin = bare_remote(f, "origin");
	g_autofree gchar *mine = bare_remote(f, "mine");
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *refs = NULL;
	g_autofree gchar *sent = NULL;

	(void)data;
	vcs_git(f->repo, "config", "remote.pushDefault", "mine");
	vcs_git(f->repo, "push", "-q", "-u", "origin", "main");
	vcs_git(f->repo, "switch", "-qc", "topic", "--track", "origin/main");
	status = ai_forge_get_status(forge, NULL, NULL);
	g_assert_cmpstr(ai_forge_status_get_push_target(status), ==, "mine topic");
	first = ai_forge_push(forge, NULL, AI_FORGE_PUSH_NONE, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(first, ==, "mine refs/heads/topic");
	/* A branch that is named has its own remote, not the current one's. */
	vcs_git(f->repo, "branch", "other");
	vcs_git(f->repo, "config", "branch.topic.pushRemote", "origin");
	second = ai_forge_push(forge, "other", AI_FORGE_PUSH_NONE, NULL, &error);
	g_assert_cmpstr(second, ==, "mine refs/heads/other");
	refs = vcs_git_out(origin, "for-each-ref", "--format=%(refname)");
	g_assert_cmpstr(refs, ==, "refs/heads/main");

	vcs_git(f->repo, "config", "--unset", "branch.topic.pushRemote");
	vcs_git(f->repo, "remote", "set-url", "origin", "https://github.com/o/r.git");
	vcs_git(f->repo, "remote", "set-url", "mine", "https://github.com/me/r.git");
	answer(f, "repos_o_r_pulls", GITHUB_PR);
	made = ai_forge_create_request(forge, "T", NULL, NULL, "main", FALSE, NULL, &error);
	g_assert_no_error(error);
	sent = call(f, 0);
	g_assert_nonnull(strstr(sent, " repos/o/r/pulls\n"));
	g_assert_nonnull(strstr(sent, "\"head\":\"me:topic\""));
}

/* One branch means one branch, also of one repository. */
static void
test_push_submodule(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *origin = bare_remote(f, "origin");
	g_autofree gchar *library = g_build_filename(f->root, "library.git", NULL);
	g_autofree gchar *sub = g_build_filename(f->repo, "sub", NULL);
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	(void)data;
	vcs_git(f->root, "clone", "-q", "--bare", f->repo, library);
	vcs_git(f->repo, "submodule", "-q", "add", library, "sub");
	vcs_git(f->repo, "commit", "-qm", "sub");
	vcs_git(f->repo, "push", "-q", "origin", "main");
	vcs_git(f->repo, "config", "push.recurseSubmodules", "on-demand");
	vcs_git(sub, "commit", "-q", "--allow-empty", "-m", "not for anybody yet");
	vcs_git(f->repo, "commit", "-qam", "newer sub");
	before = vcs_git_out(library, "rev-parse", "main");
	g_assert_null(ai_forge_push(forge, NULL, AI_FORGE_PUSH_NONE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	after = vcs_git_out(library, "rev-parse", "main");
	g_assert_cmpstr(before, ==, after);
}

/* A lease is no protection once something has fetched in the background. */
static void
test_force_unseen(VcsFixture *f, gconstpointer data)
{
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *origin = bare_remote(f, "origin");
	g_autofree gchar *other = g_build_filename(f->root, "other", NULL);
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *now = NULL;

	(void)data;
	vcs_git(f->repo, "switch", "-qc", "topic");
	vcs_git(f->repo, "push", "-q", "origin", "topic");
	vcs_git(f->root, "clone", "-q", "-b", "topic", origin, other);
	vcs_git(other, "commit", "-q", "--allow-empty", "-m", "theirs");
	vcs_git(other, "push", "-q");
	theirs = vcs_git_out(other, "rev-parse", "HEAD");
	vcs_git(f->repo, "fetch", "-q");
	vcs_git(f->repo, "commit", "-q", "--amend", "-m", "mine");
	g_assert_null(ai_forge_push(forge, NULL, AI_FORGE_PUSH_FORCE_WITH_LEASE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_clear_error(&error);
	now = vcs_git_out(origin, "rev-parse", "topic");
	g_assert_cmpstr(now, ==, theirs);

	/* Nobody here knows what the remote's main branch is called. */
	vcs_git(f->repo, "switch", "-qc", "develop");
	vcs_git(f->repo, "push", "-q", "origin", "develop");
	vcs_git(origin, "symbolic-ref", "HEAD", "refs/heads/develop");
	g_free(vcs_run(f->repo, NULL, (const gchar *const[]){ "rm", "-f", ".git/refs/remotes/origin/HEAD", NULL }));
	vcs_git(f->repo, "commit", "-q", "--amend", "-m", "rewritten");
	g_assert_null(ai_forge_push(forge, NULL, AI_FORGE_PUSH_FORCE_WITH_LEASE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
}

/* What was staged is somebody's choice, and a conflict somebody's to end. */
static void
test_commit_refused(VcsFixture *f, gconstpointer data)
{
	static const gchar *const paths[] = { "one.txt", "new.txt", NULL };
	g_autoptr(AiForge) forge = ai_forge_new(f->repo);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *hook = g_build_filename(f->repo, ".git", "hooks", "pre-commit", NULL);
	g_autofree gchar *staged = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *after = NULL;
	gint code;

	(void)data;
	vcs_write(f->repo, "one.txt", "chosen\n");
	vcs_git(f->repo, "add", "one.txt");
	vcs_write(f->repo, "one.txt", "chosen\nnot chosen\n");
	vcs_write(f->repo, "new.txt", "n\n");
	vcs_write_script(f->repo, ".git/hooks/pre-commit", "#!/bin/sh\nexit 1\n");
	g_assert_null(ai_forge_commit(forge, "m", paths, FALSE, NULL, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	staged = vcs_git_out(f->repo, "show", ":one.txt");
	g_assert_cmpstr(staged, ==, "chosen");
	status = vcs_git_out(f->repo, "status", "--porcelain");
	g_assert_cmpstr(status, ==, "MM one.txt\n?? new.txt");

	g_remove(hook);
	vcs_git(f->repo, "reset", "-q", "--hard");
	vcs_git(f->repo, "switch", "-qc", "topic");
	vcs_write(f->repo, "one.txt", "theirs\n");
	vcs_git(f->repo, "commit", "-qam", "theirs");
	vcs_git(f->repo, "switch", "-q", "main");
	vcs_write(f->repo, "one.txt", "ours\n");
	vcs_git(f->repo, "commit", "-qam", "ours");
	g_free(vcs_run(f->repo, &code, (const gchar *const[]){ "git", "merge", "-q", "topic", NULL }));
	head = vcs_git_out(f->repo, "rev-parse", "HEAD");
	g_assert_null(ai_forge_commit(forge, "m", NULL, TRUE, NULL, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
	after = vcs_git_out(f->repo, "rev-parse", "HEAD");
	g_assert_cmpstr(head, ==, after);
}

#define ADD(path, func) g_test_add("/vcs/forge/" path, VcsFixture, NULL, set_up, func, vcs_tear_down)

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	ADD("status-and-commit", test_status_and_commit);
	ADD("push", test_push);
	ADD("github", test_github);
	ADD("moved", test_moved);
	ADD("gitlab", test_gitlab);
	ADD("gitea", test_gitea);
	ADD("failures", test_failures);
	ADD("async", test_async);
	ADD("fork", test_fork);
	ADD("push-submodule", test_push_submodule);
	ADD("force-unseen", test_force_unseen);
	ADD("commit-refused", test_commit_refused);
	return g_test_run();
}
