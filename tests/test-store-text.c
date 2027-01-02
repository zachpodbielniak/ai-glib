/*
 * test-store-text.c - Titles, branch names, commit messages
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The models here are AiMockProvider and nothing else.
 */

#include <string.h>

#include <glib/gstdio.h>

#include "ai-glib.h"

static void
check_local(AiTextKind kind, const gchar *input, const gchar *expected)
{
	g_autofree gchar *text = ai_text_generator_local(kind, input);

	g_assert_cmpstr(text, ==, expected);
}

static void
test_local(void)
{
	check_local(AI_TEXT_TITLE, "\n## Fix the parser\nIt drops commas",
	            "Fix the parser");
	check_local(AI_TEXT_TITLE, "   \n ", NULL);
	check_local(AI_TEXT_BRANCH, "Fix the parser's trailing comma, please",
	            "fix-the-parsers-trailing-comma-please");
	check_local(AI_TEXT_BRANCH, "D\xc3\xa9j\xc3\xa0 vu: a/b ~^:?*[\\ ..lock",
	            "deja-vu-a-b-lock");
	check_local(AI_TEXT_BRANCH, "???", NULL);
	check_local(AI_TEXT_COMMIT,
		"diff --git a/src/a.c b/src/a.c\n+x\ndiff --git a/src/a.c b/src/a.c\n",
		"chore: update a.c");
	check_local(AI_TEXT_COMMIT,
		"diff --git a/docs/a.org b/docs/a.org\ndiff --git a/README.md b/README.md\n",
		"docs: update a.org and 1 other file");
	check_local(AI_TEXT_COMMIT, "diff --git a/tests/t.c b/tests/t.c\n",
	            "test: update t.c");
	check_local(AI_TEXT_COMMIT, "", "chore: update files");
	check_local(AI_TEXT_PULL_REQUEST,
		"feat: one\nfix: two\n\ndiff --git a/x b/x\n+secret\n",
		"feat: one\n\nfix: two");
	check_local(AI_TEXT_NEXT_PROMPT, "anything", NULL);
}

static void
check_clean(AiTextKind kind, const gchar *output, const gchar *expected)
{
	g_autofree gchar *text = ai_text_generator_clean(kind, output);

	g_assert_cmpstr(text, ==, expected);
}

static void
test_clean(void)
{
	check_clean(AI_TEXT_TITLE, "\"Parser fix.\"", "Parser fix");
	check_clean(AI_TEXT_TITLE, "Title: **Parser fix**", "Parser fix");
	check_clean(AI_TEXT_TITLE, "<think>hm\nhm</think>\nParser fix", "Parser fix");
	check_clean(AI_TEXT_TITLE, "```\nParser fix\n```", "Parser fix");
	check_clean(AI_TEXT_TITLE, "", NULL);
	/* An essay is not a title. */
	check_clean(AI_TEXT_TITLE, "I would suggest a title that captures the essence "
		"of what this conversation appears to be about", NULL);

	check_clean(AI_TEXT_BRANCH, "`fix/Trailing_Comma`", "fix/trailing-comma");
	check_clean(AI_TEXT_BRANCH, "fix/../../etc;rm", "fix/etc-rm");
	check_clean(AI_TEXT_BRANCH, "Sure, here is a branch", NULL);

	check_clean(AI_TEXT_COMMIT, "fix(parser): keep the comma\n\n\nIt was lost.\n\n"
		"Co-Authored-By: Somebody <a@example.org>\n"
		"\xf0\x9f\xa4\x96 Generated with a tool\n",
		"fix(parser): keep the comma\n\nIt was lost.");
	check_clean(AI_TEXT_COMMIT, "feat!: drop it", "feat!: drop it");
	check_clean(AI_TEXT_COMMIT, "Fixed the parser", NULL);
	check_clean(AI_TEXT_COMMIT, "fix(parser):no space", NULL);

	check_clean(AI_TEXT_PULL_REQUEST, "Title: Keep commas\n\n## What\n- it",
	            "Keep commas\n\n## What\n- it");
	check_clean(AI_TEXT_PULL_REQUEST, "Only a title", NULL);
	check_clean(AI_TEXT_NEXT_PROMPT, "NONE", NULL);
	check_clean(AI_TEXT_NEXT_PROMPT, "Now add a test", "Now add a test");
}

static void
test_redact(void)
{
	/* Put together here, so that the file itself holds nothing that looks
	 * like one. */
	static const gchar *const secrets[] = {
		"sk-" "ant-" "abcdefghijklmnop0123", "ghp_" "abcdefghijklmnopqrstuvwxyz0123",
		"glpat-" "abcdefghijklmnopqrst", "AKIA" "ABCDEFGHIJKLMNOP",
		"xai-" "abcdefghijklmnopqrstuvwx", "xoxb-" "1234567890-abcdef"
	};
	static const gchar *const kept[] = {
		"the token count is 7", "risk-assessment-of-the-whole-thing",
		"password = x", "https://example.org/a:b/c@d"
	};
	g_autofree gchar *key = ai_text_generator_redact(
		"+-----BEGIN " "RSA PRIVATE KEY-----\n+MIIabc\n+def\n"
		"+-----END " "RSA PRIVATE KEY-----\n+after");
	g_autofree gchar *cut = ai_text_generator_redact(
		"x -----BEGIN " "PRIVATE KEY-----\nMIIabc");
	g_autofree gchar *assigned = ai_text_generator_redact(
		"DB_PASSWORD=hunter2hunter2\n\"api_key\": \"abcd efgh\",\n"
		"postgres://user:hunter2@host/db\nAuthorization: Bearer abcdefghijklmnop");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(secrets); i++)
	{
		g_autofree gchar *text = g_strdup_printf("before %s after", secrets[i]);
		g_autofree gchar *safe = ai_text_generator_redact(text);

		g_assert_cmpstr(safe, ==, "before [redacted] after");
	}

	for (i = 0; i < G_N_ELEMENTS(kept); i++)
	{
		g_autofree gchar *safe = ai_text_generator_redact(kept[i]);

		g_assert_cmpstr(safe, ==, kept[i]);
	}

	g_assert_cmpstr(key, ==, "+[redacted]\n+after");
	g_assert_cmpstr(cut, ==, "x [redacted]");
	g_assert_null(strstr(assigned, "hunter2"));
	g_assert_null(strstr(assigned, "abcd"));
	g_assert_nonnull(strstr(assigned, "DB_PASSWORD="));
	g_assert_nonnull(strstr(assigned, "@host/db"));
}

typedef struct
{
	gchar    *text;
	gboolean  from_model;
	gboolean  done;
	GError   *error;
} Answer;

static void
on_text(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Answer *answer = user_data;

	answer->text = ai_text_generator_generate_finish(AI_TEXT_GENERATOR(source),
		result, &answer->from_model, &answer->error);
	answer->done = TRUE;
}

static void
wait_for(Answer *answer)
{
	while (!answer->done)
		g_main_context_iteration(NULL, TRUE);
}

static void
answer_clear(Answer *answer)
{
	g_clear_pointer(&answer->text, g_free);
	g_clear_error(&answer->error);
	memset(answer, 0, sizeof *answer);
}

static void
test_model(void)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiTextGenerator) self = ai_text_generator_new(AI_PROVIDER(mock));
	g_autoptr(AiTextGenerator) nobody = ai_text_generator_new(NULL);
	g_autoptr(GString) diff = g_string_new("diff --git a/a.c b/a.c\n");
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autofree gchar *sent = NULL;
	Answer one = { 0 };
	Answer two = { 0 };
	guint i;

	for (i = 0; i < 20000; i++)
		g_string_append_printf(diff, "+line %u\n", i);
	g_string_append(diff, "+SECRET_TOKEN=abcdefghijkl\n");

	/* Two at once, answered in turn; the second with nonsense. */
	ai_mock_provider_push_text(mock, "fix: keep the comma");
	ai_mock_provider_push_text(mock, "I cannot do that.");
	ai_text_generator_generate_async(self, AI_TEXT_COMMIT, diff->str, NULL,
	                                 on_text, &one);
	ai_text_generator_generate_async(self, AI_TEXT_COMMIT, diff->str, NULL,
	                                 on_text, &two);
	wait_for(&one);
	g_assert_cmpstr(one.text, ==, "fix: keep the comma");
	g_assert_true(one.from_model);
	wait_for(&two);
	g_assert_cmpstr(two.text, ==, "chore: update a.c");
	g_assert_false(two.from_model);
	g_assert_no_error(two.error);

	/* Bounded, both ends there, and the secret in neither. */
	sent = ai_message_get_text(ai_mock_provider_get_last_messages(mock)->data);
	g_assert_cmpuint(strlen(sent), <, 40 * 1024);
	g_assert_nonnull(strstr(sent, "+line 0\n"));
	g_assert_nonnull(strstr(sent, "+line 19999\n"));
	g_assert_null(strstr(sent, "abcdefghijkl"));
	answer_clear(&one);
	answer_clear(&two);

	/* A failure is our own answer, not an error. */
	ai_mock_provider_push_error(mock, "no credit");
	ai_text_generator_generate_async(self, AI_TEXT_TITLE, "Fix it", NULL,
	                                 on_text, &one);
	wait_for(&one);
	g_assert_cmpstr(one.text, ==, "Fix it");
	g_assert_no_error(one.error);
	answer_clear(&one);

	/* So is a slow one, when its time is up and not when it answers. */
	g_object_set(self, "timeout", 1, NULL);
	ai_mock_provider_set_delay_ms(mock, 3000);
	ai_mock_provider_push_text(mock, "Late");
	ai_text_generator_generate_async(self, AI_TEXT_TITLE, "Fix it", NULL,
	                                 on_text, &one);
	wait_for(&one);
	g_assert_cmpstr(one.text, ==, "Fix it");
	g_assert_false(one.from_model);
	answer_clear(&one);

	/* Nobody waits for it any more. */
	ai_text_generator_generate_async(self, AI_TEXT_TITLE, "Fix it", cancellable,
	                                 on_text, &one);
	g_cancellable_cancel(cancellable);
	wait_for(&one);
	g_assert_error(one.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	answer_clear(&one);

	ai_text_generator_generate_async(nobody, AI_TEXT_TITLE, "Fix it", NULL,
	                                 on_text, &one);
	wait_for(&one);
	g_assert_cmpstr(one.text, ==, "Fix it");
	g_assert_false(one.from_model);
	answer_clear(&one);
	ai_text_generator_generate_async(nobody, AI_TEXT_NEXT_PROMPT, "Fix it", NULL,
	                                 on_text, &one);
	wait_for(&one);
	g_assert_null(one.text);
	g_assert_no_error(one.error);
}

static gboolean
on_beat(gpointer user_data)
{
	(*(guint *)user_data)++;
	return G_SOURCE_CONTINUE;
}

/* Four megabytes to go through for secrets, and the loop turns. */
static void
test_heartbeat(void)
{
	g_autoptr(AiTextGenerator) self = ai_text_generator_new(NULL);
	g_autofree gchar *large = g_strnfill(8 * 1024 * 1024, 'a');
	Answer one = { 0 };
	gint64 start;
	gint64 held;
	guint beats = 0;
	guint id;
	gsize i;

	for (i = 60; i < 8 * 1024 * 1024; i += 61)
		large[i] = i % 7 == 0 ? '\n' : ' ';

	id = g_timeout_add(1, on_beat, &beats);
	start = g_get_monotonic_time();
	ai_text_generator_generate_async(self, AI_TEXT_COMMIT, large, NULL, on_text,
	                                 &one);
	held = g_get_monotonic_time() - start;
	wait_for(&one);
	g_source_remove(id);
	g_test_message("the call took %.1f ms, %u beats", held / 1000.0, beats);
	g_assert_cmpuint(beats, >, 0);
	answer_clear(&one);
}

static void
test_config(void)
{
	g_autofree gchar *directory = g_dir_make_tmp("ai-text-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(directory, "config.yaml", NULL);
	static const struct
	{
		const gchar *text;
		const gchar *provider;   /* NULL for nobody, "!" for an error */
	} cases[] = {
		{ "default_provider: claude\n", NULL },
		{ "text-generation:\n  provider: none\n", NULL },
		{ "text-generation:\n  provider: ollama\n  model: m\n  timeout: 5\n", "ollama" },
		{ "text-generation:\n  provider: claude-code\n", "claude-code" },
		{ "text-generation:\n  provider: cursor\n", "!" },
		{ "text-generation:\n  provider: nobody\n", "!" },
		{ "text-generation:\n  model: m\n", "!" },
		{ "text-generation: yes\n", "!" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(AiTextGenerator) self = NULL;
		g_autoptr(GError) error = NULL;
		AiProvider *provider;

		g_assert_true(g_file_set_contents(path, cases[i].text, -1, NULL));
		self = ai_text_generator_new_from_config(path, &error);

		if (g_strcmp0(cases[i].provider, "!") == 0)
		{
			g_assert_null(self);
			g_assert_nonnull(error);
			continue;
		}

		g_assert_no_error(error);
		provider = ai_text_generator_get_provider(self);

		if (cases[i].provider == NULL)
		{
			g_assert_null(provider);
			continue;
		}

		g_assert_cmpstr(ai_provider_type_to_string(
			ai_provider_get_provider_type(provider)), ==, cases[i].provider);

		if (AI_IS_CLI_CLIENT(provider))
			g_assert_true(ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(provider)));
		else
			g_assert_cmpstr(ai_client_get_model(AI_CLIENT(provider)), ==, "m");
	}

	g_unlink(path);
	g_rmdir(directory);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *home = g_dir_make_tmp("ai-text-home-XXXXXX", NULL);
	gint status;

	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("OLLAMA_HOST", "http://127.0.0.1:1", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/store/text/local", test_local);
	g_test_add_func("/store/text/clean", test_clean);
	g_test_add_func("/store/text/redact", test_redact);
	g_test_add_func("/store/text/model", test_model);
	g_test_add_func("/store/text/heartbeat", test_heartbeat);
	g_test_add_func("/store/text/config", test_config);
	status = g_test_run();
	g_rmdir(home);
	return status;
}
