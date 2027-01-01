/*
 * test-provider-health.c - AiProviderHealth against programs and servers
 *                          that are well, ill, wrong, slow and absent
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "test-sandbox.h"

#include "ai-glib.h"
#include "core/ai-probe-private.h"
#include "test-server.h"

#define SECRET "sk-proj-DO-NOT-SHOW-THIS"

static AiProviderHealth *
check_client(gpointer provider, guint timeout_ms)
{
	g_autoptr(GError) error = NULL;
	AiProviderHealth *health;
	TestWait wait = { NULL, NULL, 0 };

	ai_provider_health_check_async(G_OBJECT(provider), timeout_ms, NULL,
	                               test_wait_done, &wait);
	health = ai_provider_health_check_finish(test_wait_for(&wait), &error);
	g_assert_no_error(error);
	g_assert_nonnull(health);
	test_wait_clear(&wait);

	/* True of every answer there is. */
	g_assert_nonnull(ai_provider_health_get_message(health));
	g_assert_nonnull(ai_provider_health_get_name(health));
	g_assert_cmpint(ai_provider_health_get_checked_at(health), >, 0);
	g_assert_null(strstr(ai_provider_health_get_message(health), SECRET));
	if (ai_provider_health_get_account(health) != NULL)
		g_assert_null(strstr(ai_provider_health_get_account(health), "sk-"));

	return health;
}

static AiProviderHealth *
check(const gchar *name)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) provider = ai_provider_factory_new_from_string(name, config, &error);

	g_assert_no_error(error);

	return check_client(provider, 3000);
}

/* ---- versions --------------------------------------------------------- */

static void
test_versions(void)
{
	static const struct { const gchar *text; const gchar *version; } found[] = {
		{ "2.1.358 (Claude Code)", "2.1.358" }, { "codex-cli 0.163.0\n", "0.163.0" },
		{ "opencode v2.4.4", "2.4.4" }, { "grok 1.0.122 (6601fc1d2a9d) [stable]", "1.0.122" },
		{ "2026.08.25-abc", "2026.08.25" }, { "fx 0.0.14", "0.0.14" }, { "0.73.1", "0.73.1" },
		{ "no version", NULL }, { "7", NULL }, { "", NULL }, { "a1.2", NULL }, { "1.", NULL }
	};
	static const struct { const gchar *a; const gchar *b; gint order; } orders[] = {
		{ "1.2.3", "1.2.3", 0 }, { "1.2", "1.2.0", 0 }, { "1.9", "1.10", -1 },
		{ "2.0", "1.99.99", 1 }, { "0.163.0", "0.171.0", -1 }, { "x", "y", 0 },
		{ "1.x", "1.y", 0 }, { "99999999999999999999.1", "1", 1 }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(found); i++)
	{
		g_autofree gchar *version = ai_probe_find_version(found[i].text);

		g_assert_cmpstr(version, ==, found[i].version);
	}
	for (i = 0; i < G_N_ELEMENTS(orders); i++)
	{
		g_assert_cmpint(ai_probe_compare_versions(orders[i].a, orders[i].b), ==, orders[i].order);
		g_assert_cmpint(ai_probe_compare_versions(orders[i].b, orders[i].a), ==, -orders[i].order);
	}
}

/* ---- each program's answers ------------------------------------------- */

typedef struct
{
	const gchar   *provider;
	const gchar   *program;
	const gchar   *version;
	const gchar   *status;       /* shell, for anything but --version */
	AiHealthState  state;
	AiTriState     signed_in;
	const gchar   *account;
	const gchar   *fix;
} Case;

static const Case CASES[] = {
	{ "claude-code", "claude", "2.1.358 (Claude Code)",
	  "echo '{\"loggedIn\":true,\"authMethod\":\"claude.ai\",\"email\":\"a@example.org\"}'",
	  AI_HEALTH_OK, AI_TRI_TRUE, "a@example.org", NULL },
	{ "claude-code", "claude", "2.1.358 (Claude Code)",
	  "echo '{\"loggedIn\":false,\"authMethod\":\"none\"}'; exit 1",
	  AI_HEALTH_ERROR, AI_TRI_FALSE, NULL, "claude auth login" },
	{ "codex", "codex", "codex-cli 0.163.0", "echo 'Logged in using ChatGPT' >&2",
	  AI_HEALTH_OK, AI_TRI_TRUE, "ChatGPT", NULL },
	{ "codex", "codex", "codex-cli 0.163.0",
	  "echo 'Logged in using an API key - " SECRET "'",
	  AI_HEALTH_OK, AI_TRI_TRUE, "an API key", NULL },
	{ "codex", "codex", "codex-cli 0.163.0", "echo 'Not logged in' >&2; exit 1",
	  AI_HEALTH_ERROR, AI_TRI_FALSE, NULL, "codex login" },
	{ "grok-build", "grok", "grok 1.0.122 (x)",
	  "echo 'You are logged in with grok.com.'", AI_HEALTH_OK, AI_TRI_TRUE, "grok.com", NULL },
	{ "grok-build", "grok", "grok 1.0.122 (x)", "echo 'You are not authenticated.'",
	  AI_HEALTH_ERROR, AI_TRI_FALSE, NULL, "grok login" },
	{ "cursor", "cursor-agent", "2026.08.25-abc", "echo ' Logged in as b@example.org '",
	  AI_HEALTH_OK, AI_TRI_TRUE, "b@example.org", NULL },
	{ "cursor", "cursor-agent", "2026.08.25-abc", "echo 'Not logged in'; exit 1",
	  AI_HEALTH_ERROR, AI_TRI_FALSE, NULL, "cursor-agent login" },
	{ "pi", "pi", "0.73.1", "{ echo 'provider  model'; echo 'openai  x'; } >&2",
	  AI_HEALTH_OK, AI_TRI_TRUE, NULL, NULL },
	{ "pi", "pi", "0.73.1", "echo 'No models available. Use /login'",
	  AI_HEALTH_ERROR, AI_TRI_FALSE, NULL, "pi" },
	{ "kiro", "kiro-cli", "kiro-cli 2.32.0",
	  "echo '{\"accountType\":\"Social\",\"email\":\"c@example.org\"}'; echo; echo 'Profile: x'",
	  AI_HEALTH_OK, AI_TRI_TRUE, "c@example.org", NULL },
	{ "kiro", "kiro-cli", "kiro-cli 2.32.0", "echo '{\"account\":null}'; exit 1",
	  AI_HEALTH_ERROR, AI_TRI_FALSE, NULL, "kiro-cli login" },
	{ "kiro", "kiro-cli", "kiro-cli 1.9.0", "echo '{}'",
	  AI_HEALTH_ERROR, AI_TRI_TRUE, NULL, "kiro-cli update" },
	{ "fx", "fx", "fx 0.0.14", "echo '{\"auth\":\"vercel oidc\"}'",
	  AI_HEALTH_OK, AI_TRI_TRUE, "vercel oidc", NULL },
	{ "fx", "fx", "fx 0.0.14", "echo '{\"auth\":\"missing\"}'",
	  AI_HEALTH_ERROR, AI_TRI_FALSE, NULL, "fx login" },
	/* These have no command that says, and are not pressed for one. */
	{ "opencode", "opencode", "opencode v2.4.4", "echo STARTED > \"$S/acted\"",
	  AI_HEALTH_UNKNOWN, AI_TRI_UNSET, NULL, "opencode auth login" },
	{ "copilot", "copilot", "1.0.129", "echo STARTED > \"$S/acted\"",
	  AI_HEALTH_UNKNOWN, AI_TRI_UNSET, NULL, "copilot login" },
	{ "muse-code", "muse", "1.5.5", "echo STARTED > \"$S/acted\"",
	  AI_HEALTH_UNKNOWN, AI_TRI_UNSET, NULL, "muse" },
	{ "antigravity", "agy", "1.6.2", "echo STARTED > \"$S/acted\"",
	  AI_HEALTH_UNKNOWN, AI_TRI_UNSET, NULL, "agy" },
	/* Words nobody has seen before mean nothing, not "signed out". */
	{ "claude-code", "claude", "2.1.358", "echo 'hello'", AI_HEALTH_UNKNOWN,
	  AI_TRI_UNSET, NULL, "claude auth login" },
	{ "codex", "codex", "0.163.0", "echo '[]'; exit 3", AI_HEALTH_UNKNOWN,
	  AI_TRI_UNSET, NULL, "codex login" },
	{ "kiro", "kiro-cli", "2.32.0", "echo 'null'; exit 1", AI_HEALTH_UNKNOWN,
	  AI_TRI_UNSET, NULL, "kiro-cli login" },
	{ "fx", "fx", "fx 0.0.14", "echo '{\"auth\":7}'", AI_HEALTH_UNKNOWN,
	  AI_TRI_UNSET, NULL, "fx login" }
};

static void
test_programs(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		const Case *c = &CASES[i];
		g_autofree gchar *body = g_strdup_printf(
			"pwd >> \"$S/cwd\"\n[ \"$*\" = --version ] && { echo '%s'; exit 0; }\n%s",
			c->version, c->status);
		g_autofree gchar *path = test_sandbox_program(c->program, body);
		g_autoptr(AiProviderHealth) health = NULL;
		g_autofree gchar *version = ai_probe_find_version(c->version);
		g_autofree gchar *cwd = NULL;

		g_test_message("%s: %s", c->provider, c->status);
		health = check(c->provider);
		g_test_message("%s", ai_provider_health_get_message(health));
		g_assert_true(ai_provider_health_get_is_program(health));
		g_assert_cmpint(ai_provider_health_get_installed(health), ==, AI_TRI_TRUE);
		g_assert_cmpstr(ai_provider_health_get_executable(health), ==, path);
		g_assert_cmpstr(ai_provider_health_get_version(health), ==, version);
		g_assert_cmpint(ai_provider_health_get_signed_in(health), ==, c->signed_in);
		g_assert_cmpstr(ai_provider_health_get_account(health), ==, c->account);
		g_assert_cmpint(ai_provider_health_get_state(health), ==, c->state);
		g_assert_cmpstr(ai_provider_health_get_fix_command(health), ==, c->fix);
		/* No project: no project's hooks, settings or MCP servers. */
		cwd = test_sandbox_read("cwd");
		g_assert_true(g_str_has_prefix(cwd, "/\n"));
		g_assert_null(strstr(cwd, "ai-glib"));
		test_sandbox_forget("cwd");
		g_assert_cmpint(g_unlink(path), ==, 0);
	}
	{
		g_autofree gchar *acted = test_sandbox_read("acted");

		g_assert_null(acted);
	}
}

/* ---- programs that are not what they should be ------------------------ */

static void
test_absent(void)
{
	GList *names = ai_provider_factory_list_names();
	GList *item;

	for (item = names; item != NULL; item = item->next)
	{
		g_autoptr(AiProviderHealth) health = NULL;

		if (g_str_equal(item->data, "ollama"))
			continue;    /* a real one may run on this machine */
		health = check(item->data);
		g_test_message("%s: %s", (const gchar *)item->data,
		               ai_provider_health_get_message(health));
		g_assert_cmpint(ai_provider_health_get_state(health), ==, AI_HEALTH_ERROR);
		g_assert_cmpstr(ai_provider_health_get_provider(health), ==, item->data);
		g_assert_cmpint(ai_provider_health_get_signed_in(health), ==, AI_TRI_UNSET);
	}
	g_list_free_full(names, g_free);

	{
		g_autoptr(AiProviderHealth) codex = check("codex-cli");
		g_autoptr(AiProviderHealth) kiro = check("kiro");

		g_assert_cmpint(ai_provider_health_get_installed(codex), ==, AI_TRI_FALSE);
		g_assert_cmpstr(ai_provider_health_get_fix_command(codex), ==,
		                "npm install -g @openai/codex");
		/* A page to read is not a command to run. */
		g_assert_null(ai_provider_health_get_fix_command(kiro));
		g_assert_nonnull(strstr(ai_provider_health_get_message(kiro), "https://kiro.dev"));
	}
}

static void
test_wrong_program(void)
{
	/* fx is a JSON viewer's name too. */
	g_autofree gchar *viewer = test_sandbox_program("fx", "echo 39.2.0");
	g_autofree gchar *garbage = test_sandbox_program("claude",
		"head -c 300 /dev/urandom; echo");
	g_autofree gchar *silent = test_sandbox_program("grok", "exit 0");
	g_autofree gchar *broken = test_sandbox_program("codex",
		"echo 'error while loading \033[31mlibfoo.so' >&2; exit 127");
	g_autoptr(AiProviderHealth) fx = check("fx");
	g_autoptr(AiProviderHealth) claude = check("claude-code");
	g_autoptr(AiProviderHealth) grok = check("grok-build");
	g_autoptr(AiProviderHealth) codex = check("codex-cli");

	g_assert_cmpint(ai_provider_health_get_installed(fx), ==, AI_TRI_FALSE);
	g_assert_nonnull(strstr(ai_provider_health_get_message(fx), "another program"));
	g_assert_cmpint(ai_provider_health_get_state(claude), !=, AI_HEALTH_OK);
	g_assert_true(g_utf8_validate(ai_provider_health_get_message(claude), -1, NULL));
	g_assert_cmpint(ai_provider_health_get_state(grok), ==, AI_HEALTH_WARNING);
	g_assert_null(ai_provider_health_get_version(grok));
	g_assert_cmpint(ai_provider_health_get_state(codex), ==, AI_HEALTH_ERROR);
	g_assert_nonnull(strstr(ai_provider_health_get_message(codex), "libfoo.so"));
	g_assert_null(strchr(ai_provider_health_get_message(codex), '\033'));
}

/* One hangs with a child holding its output, one never stops printing. */
static void
test_hangs_and_floods(void)
{
	g_autofree gchar *hangs = test_sandbox_program("claude",
		"sleep 300 & echo $! > \"$S/child\"; wait");
	g_autofree gchar *floods = test_sandbox_program("codex", "exec yes 1.2.3");
	g_autofree gchar *status = test_sandbox_program("grok",
		"[ \"$1\" = --version ] && { echo grok 1.0.122; exit 0; }\nsleep 300");
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(AiCodexCliClient) codex = ai_codex_cli_client_new();
	g_autoptr(AiGrokBuildClient) grok = ai_grok_build_client_new();
	g_autoptr(AiProviderHealth) one = NULL;
	g_autoptr(AiProviderHealth) two = NULL;
	g_autoptr(AiProviderHealth) three = NULL;
	g_autofree gchar *child = NULL;
	g_autofree gchar *proc = NULL;
	gint64 start = g_get_monotonic_time();
	gint64 limit;

	one = check_client(claude, 300);
	g_assert_cmpint(ai_provider_health_get_state(one), ==, AI_HEALTH_WARNING);
	g_assert_cmpint(ai_provider_health_get_installed(one), ==, AI_TRI_TRUE);
	g_assert_nonnull(strstr(ai_provider_health_get_message(one), "did not answer"));
	g_assert_cmpint(ai_provider_health_get_signed_in(one), ==, AI_TRI_UNSET);

	two = check_client(codex, 3000);
	g_assert_cmpint(ai_provider_health_get_state(two), !=, AI_HEALTH_OK);

	three = check_client(grok, 300);
	g_assert_cmpstr(ai_provider_health_get_version(three), ==, "1.0.122");
	g_assert_cmpint(ai_provider_health_get_signed_in(three), ==, AI_TRI_UNSET);
	g_assert_cmpint(ai_provider_health_get_state(three), ==, AI_HEALTH_UNKNOWN);
	g_assert_cmpint(g_get_monotonic_time() - start, <, 15 * G_USEC_PER_SEC);

	/* What the hanging one started is gone too. */
	child = test_sandbox_read("child");
	g_strstrip(child);
	proc = g_strconcat("/proc/", child, "/cmdline", NULL);
	limit = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (g_file_test(proc, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < limit)
		g_usleep(20000);
	g_assert_false(g_file_test(proc, G_FILE_TEST_EXISTS));
}

/* --version is asked once for a file, and again when it is another. */
static void
test_version_cached(void)
{
	g_autofree gchar *log = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *first = test_sandbox_program("opencode", "echo opencode v1.0.0");
	g_autofree gchar *second = NULL;
	g_autoptr(AiProviderHealth) one = NULL;
	g_autoptr(AiProviderHealth) two = NULL;
	g_autoptr(AiProviderHealth) three = NULL;

	test_sandbox_forget("opencode.log");
	one = check("opencode");
	two = check("opencode");
	log = test_sandbox_read("opencode.log");
	g_assert_cmpstr(log, ==, "--version\n");
	g_assert_cmpstr(ai_provider_health_get_version(two), ==, "1.0.0");

	second = test_sandbox_program("opencode", "echo opencode v2.0.0 # longer");
	three = check("opencode");
	g_assert_cmpstr(ai_provider_health_get_version(three), ==, "2.0.0");
}

/* ---- the client is asked, not this process ---------------------------- */

static void
test_asks_the_client(void)
{
	g_autofree gchar *on_path = test_sandbox_program("codex", "echo codex-cli 0.1.0");
	g_autofree gchar *elsewhere = test_sandbox_write("other/codex",
		"#!/bin/sh\n[ \"$1\" = --version ] && { echo codex-cli 0.9.0; exit 0; }\n"
		"[ -f \"$CODEX_HOME/auth.json\" ] && echo 'Logged in using ChatGPT' || echo 'Not logged in'\n");
	g_autofree gchar *auth = test_sandbox_write("account/auth.json", "{}");
	g_autofree gchar *account = g_path_get_dirname(auth);
	g_autofree gchar *newest = test_sandbox_write("account/version.json",
		"{\"latest_version\":\"0.10.0\",\"last_checked_at\":\"2001-01-01T00:00:00Z\"}");
	static const gchar * const env[] = { "PATH=/nowhere", "HOME=/nowhere", NULL };
	g_autoptr(AiCodexCliClient) client = ai_codex_cli_client_new();
	g_autoptr(AiProviderHealth) out = NULL;
	g_autoptr(AiProviderHealth) in = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_chmod(elsewhere, 0700), ==, 0);
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), elsewhere);
	g_assert_true(ai_cli_client_set_base_environ(AI_CLI_CLIENT(client), env, &error));

	/* A key in this process's environment is not the client's. */
	g_setenv("CODEX_API_KEY", SECRET, TRUE);
	out = check_client(client, 3000);
	g_unsetenv("CODEX_API_KEY");
	g_assert_cmpstr(ai_provider_health_get_version(out), ==, "0.9.0");
	g_assert_cmpint(ai_provider_health_get_signed_in(out), ==, AI_TRI_FALSE);
	g_assert_false(ai_provider_health_get_has_api_key(out));
	g_assert_cmpint(ai_provider_health_get_update_available(out), ==, AI_TRI_UNSET);

	g_assert_true(ai_cli_client_set_config_dir(AI_CLI_CLIENT(client), account, &error));
	g_assert_no_error(error);
	in = check_client(client, 3000);
	g_assert_cmpint(ai_provider_health_get_signed_in(in), ==, AI_TRI_TRUE);
	/* An old note of something newer is still something newer. */
	g_assert_cmpint(ai_provider_health_get_update_available(in), ==, AI_TRI_TRUE);
	g_assert_cmpstr(ai_provider_health_get_latest_version(in), ==, "0.10.0");
	g_assert_cmpint(ai_provider_health_get_state(in), ==, AI_HEALTH_OK);
	g_assert_cmpstr(ai_provider_health_get_fix_command(in), ==, "codex update");
}

static void
test_up_to_date(void)
{
	g_autofree gchar *program = test_sandbox_program("grok",
		"[ \"$1\" = --version ] && echo grok 1.0.5 || echo 'You are using XAI_API_KEY.'");
	g_autoptr(GDateTime) now = g_date_time_new_now_utc();
	g_autofree gchar *stamp = g_date_time_format_iso8601(now);
	g_autofree gchar *fresh = g_strdup_printf(
		"{\"stable_version\":\"1.0.5\",\"checked_at\":\"%s\"}", stamp);
	static const gchar * const vague[] = {
		"{\"stable_version\":\"1.0.5\",\"checked_at\":\"2001-01-01T00:00:00Z\"}",
		"{\"stable_version\":\"1.0.5\"}", "{\"stable_version\":7}", "[]", "nonsense"
	};
	g_autoptr(AiProviderHealth) health = NULL;
	guint i;

	g_free(test_sandbox_write("home/.grok/version.json", fresh));
	health = check("grok-build");
	g_assert_cmpint(ai_provider_health_get_update_available(health), ==, AI_TRI_FALSE);
	g_assert_cmpstr(ai_provider_health_get_account(health), ==, "XAI_API_KEY");

	/* "Nothing newer" from long ago says nothing about today. */
	for (i = 0; i < G_N_ELEMENTS(vague); i++)
	{
		g_autoptr(AiProviderHealth) old = NULL;

		g_free(test_sandbox_write("home/.grok/version.json", vague[i]));
		old = check("grok-build");
		g_assert_cmpint(ai_provider_health_get_update_available(old), ==, AI_TRI_UNSET);
	}
}

static void
test_api_key(void)
{
	g_autofree gchar *program = test_sandbox_program("copilot", "echo 1.0.0");
	g_autofree gchar *claude = test_sandbox_program("claude",
		"[ \"$1\" = --version ] && echo 2.0.0 || { echo '{\"loggedIn\":false}'; exit 1; }");
	g_autoptr(AiProviderHealth) copilot = NULL;
	g_autoptr(AiProviderHealth) code = NULL;
	g_autoptr(AiProviderHealth) api = NULL;
	g_autoptr(AiProviderHealth) stored = NULL;
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(AiConfig) keyed = ai_config_new_empty();
	g_autoptr(AiClaudeClient) client = NULL;
	g_autoptr(AiOpenAIClient) openai = NULL;

	g_setenv("GH_TOKEN", SECRET, TRUE);
	g_setenv("ANTHROPIC_API_KEY", SECRET, TRUE);
	copilot = check("copilot");
	code = check("claude-code");
	client = ai_claude_client_new_with_config(config);
	api = check_client(client, 3000);
	g_unsetenv("GH_TOKEN");
	g_unsetenv("ANTHROPIC_API_KEY");

	g_assert_cmpstr(ai_provider_health_get_api_key_source(copilot), ==, "GH_TOKEN");
	g_assert_cmpint(ai_provider_health_get_state(copilot), ==, AI_HEALTH_OK);
	g_assert_cmpint(ai_provider_health_get_state(code), ==, AI_HEALTH_OK);
	g_assert_cmpstr(ai_provider_health_get_api_key_source(api), ==, "ANTHROPIC_API_KEY");
	g_assert_cmpint(ai_provider_health_get_state(api), ==, AI_HEALTH_OK);
	g_assert_cmpstr(ai_provider_health_get_endpoint(api), ==, "https://api.anthropic.com");
	g_assert_cmpint(ai_provider_health_get_reachable(api), ==, AI_TRI_UNSET);

	ai_config_set_api_key(keyed, AI_PROVIDER_OPENAI, SECRET);
	openai = ai_openai_client_new_with_config(keyed);
	stored = check_client(openai, 3000);
	g_assert_cmpstr(ai_provider_health_get_api_key_source(stored), ==, "config");
}

/* ---- servers ----------------------------------------------------------- */

static void
test_servers(void)
{
	TServer *server = tserver_new();
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autofree gchar *secret_url = NULL;
	g_autofree gchar *dead_url = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *header = NULL;
	g_autoptr(AiOllamaClient) ollama = NULL;
	g_autoptr(AiOllamaClient) dead = NULL;
	g_autoptr(AiOpenAICompatibleClient) compatible = NULL;
	g_autoptr(AiProviderHealth) up = NULL;
	g_autoptr(AiProviderHealth) down = NULL;
	g_autoptr(AiProviderHealth) other = NULL;
	guint hits;

	/* Slow, and with a key that must not be sent or shown. */
	tserver_set_response(server, 200, "{\"version\":\"0.13.1\"}");
	tserver_set_delay(server, 200);
	secret_url = g_strdup_printf("%s/", server->base_url);
	ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, secret_url);
	ai_config_set_api_key(config, AI_PROVIDER_OLLAMA, SECRET);
	ollama = ai_ollama_client_new_with_config(config);
	up = check_client(ollama, 3000);
	g_assert_cmpint(ai_provider_health_get_state(up), ==, AI_HEALTH_OK);
	g_assert_cmpint(ai_provider_health_get_reachable(up), ==, AI_TRI_TRUE);
	g_assert_cmpstr(ai_provider_health_get_version(up), ==, "0.13.1");
	path = tserver_dup_last_path(server);
	g_assert_cmpstr(path, ==, "/api/version");
	header = tserver_dup_header(server, "Authorization");
	g_assert_null(header);
	tserver_set_delay(server, 0);

	/* An OpenAI-compatible one is connected to and asked nothing. */
	hits = tserver_hits(server);
	ai_config_set_base_url(config, AI_PROVIDER_OPENAI_COMPATIBLE, server->base_url);
	compatible = ai_openai_compatible_client_new_with_config(config);
	other = check_client(compatible, 3000);
	g_assert_cmpint(ai_provider_health_get_reachable(other), ==, AI_TRI_TRUE);
	g_assert_cmpuint(tserver_hits(server), ==, hits);

	dead_url = g_strdup(server->base_url);
	tserver_free(server);
	ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, dead_url);
	dead = ai_ollama_client_new_with_config(config);
	down = check_client(dead, 3000);
	g_assert_cmpint(ai_provider_health_get_state(down), ==, AI_HEALTH_ERROR);
	g_assert_cmpint(ai_provider_health_get_reachable(down), ==, AI_TRI_FALSE);
	g_assert_cmpstr(ai_provider_health_get_fix_command(down), ==, "ollama serve");
}

static void
test_endpoint_hides_userinfo(void)
{
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiOpenAICompatibleClient) client = NULL;
	g_autoptr(AiProviderHealth) health = NULL;

	ai_config_set_base_url(config, AI_PROVIDER_OPENAI_COMPATIBLE,
	                       "https://user:" SECRET "@example.invalid:8443/v1?token=" SECRET);
	client = ai_openai_compatible_client_new_with_config(config);
	health = check_client(client, 3000);
	g_assert_cmpstr(ai_provider_health_get_endpoint(health), ==, "https://example.invalid:8443");
	/* Not local, so not tried. */
	g_assert_cmpint(ai_provider_health_get_reachable(health), ==, AI_TRI_UNSET);
}

static void
test_tmux(void)
{
	g_autofree gchar *claude = test_sandbox_program("claude",
		"[ \"$1\" = --version ] && echo 2.0.0 || echo '{\"loggedIn\":true}'");
	g_autoptr(AiProviderHealth) without = check("claude-tmux");
	g_autoptr(AiProviderHealth) with = NULL;
	g_autofree gchar *tmux = NULL;

	g_assert_cmpint(ai_provider_health_get_state(without), ==, AI_HEALTH_ERROR);
	g_assert_nonnull(strstr(ai_provider_health_get_message(without), "tmux"));
	tmux = test_sandbox_program("tmux", "exit 0");
	with = check("claude-tmux");
	g_assert_cmpint(ai_provider_health_get_state(with), ==, AI_HEALTH_OK);
	g_assert_cmpint(g_unlink(tmux), ==, 0);
}

/* npx is there; that says nothing about the package behind it. */
static void
test_registry_preset(void)
{
	GList *presets = ai_acp_registry_parse(
		"{\"agents\":[{\"id\":\"boxed\",\"name\":\"Boxed\",\"distribution\":"
		"{\"npx\":{\"package\":\"boxed@1\"}}}]}", -1, NULL);
	g_autofree gchar *npx = test_sandbox_program("npx", "echo RAN > \"$S/npx.ran\"");
	g_autofree gchar *ran = NULL;
	g_autoptr(AiProviderHealth) health = NULL;

	g_assert_true(ai_acp_presets_register(presets->data, NULL));
	health = check("boxed");
	g_assert_cmpint(ai_provider_health_get_state(health), ==, AI_HEALTH_UNKNOWN);
	g_assert_cmpint(ai_provider_health_get_installed(health), ==, AI_TRI_UNSET);
	g_assert_cmpstr(ai_provider_health_get_fix_command(health), ==, "npm install -g boxed@1");
	ran = test_sandbox_read("npx.ran");
	g_assert_null(ran);
	g_assert_true(ai_acp_presets_unregister("boxed"));
	g_list_free_full(presets, (GDestroyNotify)ai_acp_preset_unref);
}

/* ---- the monitor ------------------------------------------------------ */

static void
on_checked(AiProviderHealthMonitor *monitor, const gchar *name, gpointer user_data)
{
	GHashTable *seen = user_data;
	g_autoptr(AiProviderHealth) health = ai_provider_health_monitor_get(monitor, name);

	g_assert_nonnull(health);
	g_assert_true(g_hash_table_add(seen, g_strdup(name)));
}

/* Everything slow at once, and the loop goes on beating. */
static void
test_monitor_all(void)
{
	static const gchar * const programs[] = {
		"claude", "codex", "grok", "opencode", "pi", "agy", "cursor-agent"
	};
	TServer *server = tserver_new();
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiProviderHealthMonitor) monitor = NULL;
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GError) error = NULL;
	TestWait wait = { NULL, NULL, 0 };
	GList *names = ai_provider_factory_list_names();
	GList *answers;
	guint i;

	ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, server->base_url);
	for (i = 0; i < G_N_ELEMENTS(programs); i++)
		g_free(test_sandbox_program(programs[i], "sleep 0.3; echo 1.0.0 monitor"));

	monitor = ai_provider_health_monitor_new(config);
	g_signal_connect(monitor, "changed", G_CALLBACK(on_checked), seen);
	g_assert_false(ai_provider_health_monitor_is_checking(monitor));
	ai_provider_health_monitor_check_all_async(monitor, NULL, test_wait_done, &wait);
	g_assert_true(ai_provider_health_monitor_is_checking(monitor));
	answers = ai_provider_health_monitor_check_all_finish(monitor, test_wait_for(&wait), &error);
	g_assert_no_error(error);
	g_assert_cmpuint(wait.beats, >=, 20);
	g_assert_false(ai_provider_health_monitor_is_checking(monitor));
	g_assert_cmpuint(g_list_length(answers), ==, g_list_length(names));
	g_assert_cmpuint(g_hash_table_size(seen), ==, g_list_length(names));
	g_assert_cmpstr(ai_provider_health_get_provider(answers->data), ==, names->data);
	g_list_free_full(answers, (GDestroyNotify)ai_provider_health_unref);
	g_list_free_full(names, g_free);
	test_wait_clear(&wait);
	tserver_free(server);
}

static void
test_monitor_one(void)
{
	g_autofree gchar *mine = test_sandbox_write("mine/codex",
		"#!/bin/sh\necho codex-cli 7.0.0\n");
	g_autoptr(AiConfig) config = ai_config_new_empty();
	g_autoptr(AiProviderHealthMonitor) monitor = ai_provider_health_monitor_new(config);
	g_autoptr(AiCodexCliClient) client = ai_codex_cli_client_new();
	g_autoptr(AiProviderHealth) health = NULL;
	g_autoptr(GError) error = NULL;
	TestWait wait = { NULL, NULL, 0 };

	g_assert_cmpint(g_chmod(mine, 0700), ==, 0);
	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), mine);
	g_assert_null(ai_provider_health_monitor_get(monitor, "codex-cli"));
	ai_provider_health_monitor_set_provider(monitor, "codex-cli", G_OBJECT(client));
	ai_provider_health_monitor_check_async(monitor, "codex-cli", NULL, test_wait_done, &wait);
	health = ai_provider_health_monitor_check_finish(monitor, test_wait_for(&wait), &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_provider_health_get_version(health), ==, "7.0.0");
	test_wait_clear(&wait);

	ai_provider_health_monitor_check_async(monitor, "nobody", NULL, test_wait_done, &wait);
	g_assert_null(ai_provider_health_monitor_check_finish(monitor, test_wait_for(&wait), &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR);
	test_wait_clear(&wait);
}

static void
test_cancel(void)
{
	g_autofree gchar *program = test_sandbox_program("claude", "sleep 300");
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	TestWait wait = { NULL, NULL, 0 };
	gint64 start = g_get_monotonic_time();

	ai_provider_health_check_async(G_OBJECT(client), 60000, cancellable,
	                               test_wait_done, &wait);
	while (g_get_monotonic_time() - start < 200000)
		g_main_context_iteration(NULL, FALSE);
	g_cancellable_cancel(cancellable);
	g_assert_null(ai_provider_health_check_finish(test_wait_for(&wait), &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_cmpint(g_get_monotonic_time() - start, <, 10 * G_USEC_PER_SEC);
	test_wait_clear(&wait);
}

int
main(int argc, char *argv[])
{
	int status;

	test_sandbox_enter();
	g_test_init(&argc, &argv, NULL);
	/* First: the sandbox's PATH is still empty. */
	g_test_add_func("/health/absent", test_absent);
	g_test_add_func("/health/versions", test_versions);
	g_test_add_func("/health/programs", test_programs);
	g_test_add_func("/health/wrong-program", test_wrong_program);
	g_test_add_func("/health/hangs-and-floods", test_hangs_and_floods);
	g_test_add_func("/health/version-cached", test_version_cached);
	g_test_add_func("/health/asks-the-client", test_asks_the_client);
	g_test_add_func("/health/up-to-date", test_up_to_date);
	g_test_add_func("/health/api-key", test_api_key);
	g_test_add_func("/health/servers", test_servers);
	g_test_add_func("/health/endpoint-hides-userinfo", test_endpoint_hides_userinfo);
	g_test_add_func("/health/tmux", test_tmux);
	g_test_add_func("/health/registry-preset", test_registry_preset);
	g_test_add_func("/health/monitor/all", test_monitor_all);
	g_test_add_func("/health/monitor/one", test_monitor_one);
	g_test_add_func("/health/cancel", test_cancel);
	status = g_test_run();
	test_sandbox_leave();

	return status;
}
