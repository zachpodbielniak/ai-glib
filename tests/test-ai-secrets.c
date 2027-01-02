/*
 * test-ai-secrets.c - Finding credentials, and keeping them out of a conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every credential here is made up, and written in two halves, so that
 * neither this library nor a forge takes this file for a leak.
 */

#include <string.h>
#include <sys/stat.h>
#include <utime.h>

#include <glib/gstdio.h>

#include <ai-glib.h>

static gchar *sandbox;

typedef struct
{
	const gchar *before;
	const gchar *first;      /* the secret is first + second */
	const gchar *second;
	const gchar *after;
	const gchar *name;
} Sample;

static const Sample SAMPLES[] = {
	{ "use ", "gh" "p_", "aB3dE5fG7hJ9kL1mN3pQ5rS7tU9vW1xY3zA5", " please", "github-token" },
	{ "TOKEN=", "gh" "p_", "aB3dE5fG7hJ9kL1mN3pQ5rS7tU9vW1xY3zA5", "\n", "github-token" },
	{ "\"", "glp" "at-", "x7Yk2Lm9QpRs4TuVw6Xz", "\"", "gitlab-token" },
	{ "key: ", "sk-" "ant-", "api03-Zx9Kq2Lm7Wp4Rt6Yh8Nb3Vc5Df1Gs0Aj", "", "anthropic-key" },
	{ "", "AK" "IA", "Q7RZ2KX9LM4PV8TD", ".", "aws-key-id" },
	{ "(", "AI" "za", "SyB3kQ9xLm2Zt7Wv5Rn8Pc4Hd6Fg1Ja0UeX", ")", "google-key" },
	{ "", "xo" "xb-", "2718281828-aZ3kQ9xLm2Zt7Wv5Rn8", "", "slack-token" },
	{ "jwt ", "ey" "JhbGciOiJIUzI1NiJ9.", "eyJzdWIiOiIxMjM0NTY3ODkwIn0.dBjftJeZ4CVPmB92K27uhbUJU1p1rwW1gFWFOEjXk", " x", "web-token" },
	{ "password = \"", "Tr0ub4dor", "&3xyz", "\"", "password" },
	{ "DB_PASSWORD=", "h7Kq9", "zLm2W", "\nX=1", "password" },
	{ "client_secret: '", "q8Zx2Lk9", "Vb4Nm7Ty3Wr6", "',", "secret" },
	{ "  \"apiKey\": \"", "9f8e7d6c5b4a", "39281706f5e4d3c2", "\",", "key" },
	{ "postgres://app:", "s3cr3", "tP4ss", "@db.internal:5432/x", "url-password" },
	{ "Authorization: Bearer ", "mF_9.B5f-", "4.1JqM7kLp2Xz8Rt", "\n", "authorization" }
};

static gchar *
sample_secret(const Sample *sample)
{
	return g_strconcat(sample->first, sample->second, NULL);
}

static void
test_found(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(SAMPLES); i++)
	{
		const Sample *sample = &SAMPLES[i];
		g_autofree gchar *secret = sample_secret(sample);
		g_autofree gchar *text = g_strconcat(sample->before, secret, sample->after, NULL);
		g_autofree gchar *clean = ai_secret_redact(text);
		g_autofree gchar *expected = g_strdup_printf("%s[redacted %s]%s", sample->before, sample->name, sample->after);
		g_autolist(AiSecretMatch) found = ai_secret_scan(text);
		guint start = 0;
		guint len = 0;

		if (g_list_length(found) != 1)
			g_error("sample %u: %u found", i, g_list_length(found));
		ai_secret_match_get_range(found->data, &start, &len);
		g_assert_cmpstr(ai_secret_match_get_name(found->data), ==, sample->name);
		g_assert_cmpuint(start, ==, strlen(sample->before));
		g_assert_cmpuint(len, ==, strlen(secret));
		g_assert_cmpstr(clean, ==, expected);
		g_assert_null(strstr(clean, secret));
	}
}

static void
test_private_key(void)
{
	g_autofree gchar *body = g_strnfill(200, 'Q');
	g_autofree gchar *text = g_strdup_printf("here:\n-----BEGIN OPENSSH PRIV" "ATE KEY-----\n%s\n-----END OPENSSH PRIV" "ATE KEY-----\nok", body);
	g_autofree gchar *clean = ai_secret_redact(text);
	g_autofree gchar *cut = g_strndup(text, 150);
	g_autofree gchar *clean_cut = ai_secret_redact(cut);

	g_assert_cmpstr(clean, ==, "here:\n[redacted private-key]\nok");
	g_assert_cmpstr(clean_cut, ==, "here:\n[redacted private-key]");
}

/* What is long, random and harmless, and what only talks about secrets. */
static void
test_passed(void)
{
	static const gchar * const CASES[] = {
		"commit 231344e0f1b2c3d4e5f60718293a4b5c6d7e8f90",
		"231344e fix: x (13e91a2b4c5d6e7f8091a2b3c4d5e6f708192a3b)",
		"id 550e8400-e29b-41d4-a716-446655440000, session_token: 550e8400-e29b-41d4-a716-446655440000",
		"sha256:9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08",
		"token_hash = \"9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08\"",
		"max_tokens=4096 token_count: 1234567890123456", "token = os.environ[\"GITHUB_TOKEN\"]",
		"api_key = get_api_key_from_env(1)", "API_KEY=$MY_API_KEY_2024_VALUE", "API_KEY=${API_KEY_1234567890}",
		"password: changeme123", "password=your-password-here-1", "export TOKEN=<token-goes-here-123>",
		"if (password == candidate1234)", "const gchar *api_key = NULL;", "the password is long", "password: string",
		"https://user:pass@example.com/", "https://host:8080/a@b", "git@github.com:me/x.git", "http://[::1]:80/@x",
		"ghp_xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", "sk-ant-...", "sk-learn-based-classifier-for-long-names-in-text",
		"Bearer tokens are described below in some detail", "Basic understanding-of-the-subject-matter",
		"-----BEGIN PRIVATE KEY-----\n...\n-----END PRIVATE KEY-----", "-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----",
		"secret_name: my-app-secret-prod-2", "token: see https://example.org/docs/tokens-2024-guide",
		"private_key_path = /home/me/.ssh/id_ed25519_key2", "x = a ? token : secret1234567890123", "", "=", ":", "://", "-----BEGIN ",
		"secret: aws.parent.s3SecretKey2Value", "redis://default:AUTH_STRING@10.0.0.1:6379",
		"Key: value", "secret: |\n  more", NULL
	};
	guint i;

	for (i = 0; CASES[i] != NULL; i++)
	{
		g_autolist(AiSecretMatch) found = ai_secret_scan(CASES[i]);

		if (found != NULL)
			g_error("a %s in: %s", ai_secret_match_get_name(found->data), CASES[i]);
	}
	g_assert_null(ai_secret_scan(NULL));
}

/* Random bytes as base64, the way a picture is pasted, and as hashes. */
static void
test_random_data(void)
{
	g_autoptr(GRand) rand = g_rand_new_with_seed(0x7e57);
	g_autoptr(GString) text = g_string_new("![x](data:image/png;base64,");
	guint8 bytes[3000];
	guint round;
	guint i;
	gint64 began;
	g_autolist(AiSecretMatch) found = NULL;

	for (round = 0; round < 700; round++)
	{
		g_autofree gchar *encoded = NULL;

		for (i = 0; i < sizeof(bytes); i++)
			bytes[i] = (guint8)g_rand_int_range(rand, 0, 256);
		encoded = g_base64_encode(bytes, sizeof(bytes));
		g_string_append(text, encoded);
	}
	g_string_append(text, ")\n");
	for (i = 0; i < 5000; i++)
		g_string_append_printf(text, "%08x%08x%08x%08x%08x M src/file%u.c\n", g_rand_int(rand), g_rand_int(rand),
		                       g_rand_int(rand), g_rand_int(rand), g_rand_int(rand), i);
	began = g_get_monotonic_time();
	found = ai_secret_scan(text->str);
	g_test_message("%.3f s for %u KiB", (gdouble)(g_get_monotonic_time() - began) / G_USEC_PER_SEC, (guint)(text->len / 1024));
	g_assert_cmpint(g_get_monotonic_time() - began, <, 20 * G_USEC_PER_SEC);
	g_assert_null(found);
}

/* ================================================================
 * The vault
 * ================================================================ */

static guint
files_in(const gchar *folder)
{
	g_autoptr(GDir) dir = g_dir_open(folder, 0, NULL);
	guint n = 0;

	while (dir != NULL && g_dir_read_name(dir) != NULL)
		n++;
	return n;
}

static void
test_vault(void)
{
	g_autoptr(AiSecretVault) vault = ai_secret_vault_new(NULL);
	const gchar *folder = ai_secret_vault_get_directory(vault);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *read_back = NULL;
	struct stat info;

	g_assert_true(g_str_has_prefix(folder, sandbox));
	path = ai_secret_vault_store(vault, "swordfish", "My Key!", 60, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(path, "/my-key-"));
	g_assert_cmpint(stat(path, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);
	g_assert_cmpint(ABS(info.st_mtime - time(NULL) - 60), <, 30);
	g_assert_cmpint(stat(folder, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0700);
	g_assert_true(g_file_get_contents(path, &read_back, NULL, NULL));
	g_assert_cmpstr(read_back, ==, "swordfish");
	other = ai_secret_vault_store(vault, "two", NULL, 0, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(path, !=, other);

	g_assert_false(ai_secret_vault_forget(vault, "/etc/passwd", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	g_assert_true(ai_secret_vault_forget(vault, path, &error));
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	g_assert_true(ai_secret_vault_forget(vault, path, &error));

	/* One a dead process left, past its time; and one still in it. */
	{
		g_autofree gchar *stale = g_build_filename(folder, "key-0123456789abcdef", NULL);
		g_autofree gchar *fresh = g_build_filename(folder, "key-fedcba9876543210", NULL);
		g_autofree gchar *foreign = g_build_filename(folder, "notes.txt", NULL);
		struct utimbuf later;

		g_assert_true(g_file_set_contents(stale, "old", -1, NULL));
		g_assert_true(g_file_set_contents(fresh, "new", -1, NULL));
		/* No vault made this: a directory may be given that has files. */
		g_assert_true(g_file_set_contents(foreign, "mine", -1, NULL));
		later.actime = later.modtime = time(NULL) + 600;
		g_assert_cmpint(utime(fresh, &later), ==, 0);
		g_assert_cmpuint(ai_secret_vault_sweep(vault), ==, 1);
		g_assert_false(g_file_test(stale, G_FILE_TEST_EXISTS));
		/* Its own go with it, another process's do not. */
		g_clear_object(&vault);
		g_assert_false(g_file_test(other, G_FILE_TEST_EXISTS));
		g_assert_true(g_file_test(fresh, G_FILE_TEST_EXISTS));
		g_assert_true(g_file_test(foreign, G_FILE_TEST_EXISTS));
		g_unlink(foreign);
		g_unlink(fresh);
	}
}

static void
test_vault_refuses(void)
{
	g_autofree gchar *open_folder = g_build_filename(sandbox, "open", NULL);
	g_autofree gchar *link = g_build_filename(sandbox, "link", NULL);
	g_autofree gchar *large = g_strnfill(200 * 1024, 'x');
	g_autofree gchar *runtime = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	g_autoptr(AiSecretVault) vault = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir(open_folder, 0755), ==, 0);
	g_assert_cmpint(g_chmod(open_folder, 0755), ==, 0);
	vault = ai_secret_vault_new(open_folder);
	g_assert_null(ai_secret_vault_store(vault, "swordfish", NULL, 0, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_PERMISSION_DENIED);
	g_assert_null(strstr(error->message, "swordfish"));
	g_clear_error(&error);
	g_clear_object(&vault);
	g_assert_cmpint(symlink(runtime, link), ==, 0);
	vault = ai_secret_vault_new(link);
	g_assert_null(ai_secret_vault_store(vault, "swordfish", NULL, 0, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_clear_object(&vault);

	vault = ai_secret_vault_new(NULL);
	g_assert_null(ai_secret_vault_store(vault, large, NULL, 0, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	g_assert_null(ai_secret_vault_store(vault, "", NULL, 0, &error));
	g_clear_error(&error);
	g_clear_object(&vault);

	/* Nowhere that is not a disk: nowhere. */
	g_unsetenv("XDG_RUNTIME_DIR");
	vault = ai_secret_vault_new(NULL);
	g_assert_null(ai_secret_vault_get_directory(vault));
	g_assert_null(ai_secret_vault_store(vault, "swordfish", NULL, 0, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED);
	g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
}

typedef struct
{
	GMainLoop *loop;
	gchar     *text;
	GError    *error;
} Wait;

static void
on_protected(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Wait *wait = user_data;

	wait->text = ai_secret_vault_protect_finish(AI_SECRET_VAULT(source), result, &wait->error);
	g_main_loop_quit(wait->loop);
}

static gboolean
on_late(gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/* The message keeps its words, loses its secrets, and says where they are;
 * and when their time is up they are gone without anybody asking. */
static void
test_protect(void)
{
	g_autoptr(AiSecretVault) vault = ai_secret_vault_new(NULL);
	const gchar *folder = ai_secret_vault_get_directory(vault);
	g_autofree gchar *secret = sample_secret(&SAMPLES[0]);
	g_autofree gchar *text = g_strdup_printf("Deploy with %s and password=\"h7Kq9zLm2W\".", secret);
	g_autofree gchar *path = NULL;
	g_autofree gchar *content = NULL;
	Wait wait = { NULL, NULL, NULL };
	gboolean late = FALSE;
	guint limit;
	const gchar *at;

	wait.loop = g_main_loop_new(NULL, FALSE);
	ai_secret_vault_protect_async(vault, text, 1, NULL, on_protected, &wait);
	g_main_loop_run(wait.loop);
	g_assert_no_error(wait.error);
	g_assert_null(strstr(wait.text, secret));
	g_assert_null(strstr(wait.text, "h7Kq9"));
	g_assert_true(g_str_has_prefix(wait.text, "Deploy with [github-token: read it from the file "));
	g_assert_true(g_str_has_suffix(wait.text, "\"."));
	at = strstr(wait.text, folder);
	path = g_strndup(at, strcspn(at, " "));
	g_assert_true(g_file_get_contents(path, &content, NULL, NULL));
	g_assert_cmpstr(content, ==, secret);
	g_assert_cmpuint(files_in(folder), ==, 2);

	limit = g_timeout_add_seconds(30, on_late, &late);
	while (files_in(folder) > 0 && !late)
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(late);
	g_source_remove(limit);
	g_free(wait.text);
	g_main_loop_unref(wait.loop);
}

static void
remove_tree(const gchar *path)
{
	g_autoptr(GDir) dir = g_file_test(path, G_FILE_TEST_IS_SYMLINK) ? NULL : g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		remove_tree(child);
	}
	g_remove(path);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *runtime = NULL;
	gint status;

	g_test_init(&argc, &argv, NULL);
	sandbox = g_dir_make_tmp("ai-secrets-XXXXXX", NULL);
	g_assert_nonnull(sandbox);
	runtime = g_build_filename(sandbox, "run", NULL);
	g_assert_cmpint(g_mkdir(runtime, 0700), ==, 0);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
	g_test_add_func("/ai-glib/secrets/found", test_found);
	g_test_add_func("/ai-glib/secrets/private-key", test_private_key);
	g_test_add_func("/ai-glib/secrets/passed", test_passed);
	g_test_add_func("/ai-glib/secrets/random-data", test_random_data);
	g_test_add_func("/ai-glib/secrets/vault", test_vault);
	g_test_add_func("/ai-glib/secrets/vault-refuses", test_vault_refuses);
	g_test_add_func("/ai-glib/secrets/protect", test_protect);
	status = g_test_run();
	remove_tree(sandbox);
	g_free(sandbox);
	return status;
}
