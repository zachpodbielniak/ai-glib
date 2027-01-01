/*
 * test-ai-cli.c - Tests for the `ai` command-line front-end
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * These spawn the real `ai` binary. Everything the library-level tests
 * cover is reachable from C directly; what only these can check is that
 * the CLI actually wires a provider up -- that `-p grok-build` selects the
 * right client, that --set reaches its properties, that --dry-run prints
 * the command that would really be spawned, and that a full run prints
 * the model's answer.
 *
 * Two things keep them hermetic: --dry-run spawns nothing, and the runs
 * that do spawn point GROK_PATH at a stub script. No network, no real
 * grok, no API key.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <unistd.h>

/* Path to the binary under test, resolved in main(). */
static gchar *ai_bin = NULL;

/* ----------------------------------------------------------------
 * Harness
 * ---------------------------------------------------------------- */

typedef struct
{
	gchar *stdout_data;
	gchar *stderr_data;
	gint   exit_status;
} Run;

static void
run_clear(Run *run)
{
	g_clear_pointer(&run->stdout_data, g_free);
	g_clear_pointer(&run->stderr_data, g_free);
}

/*
 * Run `ai` with @args (NULL-terminated, without argv[0]).
 *
 * @grok_path, when given, becomes the child's GROK_PATH so the client
 * resolves the stub instead of a real grok. The variable is explicitly
 * cleared otherwise: a developer machine may well have one exported, and
 * a test that passes only there is worse than no test.
 */
static void
run_ai(const gchar * const *args, const gchar *grok_path, Run *out)
{
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	gsize i;

	g_ptr_array_add(argv, ai_bin);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer) args[i]);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_unsetenv(launcher, "AI_PROVIDER");
	g_subprocess_launcher_unsetenv(launcher, "AI_GLIB_DEFAULT_PROVIDER");

	if (grok_path != NULL)
		g_subprocess_launcher_setenv(launcher, "GROK_PATH", grok_path, TRUE);
	else
		g_subprocess_launcher_unsetenv(launcher, "GROK_PATH");

	proc = g_subprocess_launcher_spawnv(launcher,
	                                    (const gchar * const *) argv->pdata,
	                                    &error);
	g_assert_no_error(error);

	g_subprocess_communicate_utf8(proc, NULL, NULL,
	                              &out->stdout_data, &out->stderr_data,
	                              &error);
	g_assert_no_error(error);

	out->exit_status = g_subprocess_get_exit_status(proc);
}

/*
 * A stub `grok` that swallows its stdin and prints @payload. Returns the
 * directory holding it; free with stub_dir_free().
 */
static gchar *
stub_dir_new(const gchar *payload, gchar **out_stub_path)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *payload_path = NULL;
	gchar *dir;
	gchar *stub;

	dir = g_dir_make_tmp("ai-glib-aicli-XXXXXX", &error);
	g_assert_no_error(error);

	payload_path = g_build_filename(dir, "payload", NULL);
	g_file_set_contents(payload_path, payload, -1, &error);
	g_assert_no_error(error);

	stub = g_build_filename(dir, "grok", NULL);
	script = g_strdup_printf("#!/bin/sh\ncat > /dev/null\ncat '%s'\n",
	                         payload_path);
	g_file_set_contents(stub, script, -1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(stub, 0700), ==, 0);

	*out_stub_path = stub;
	return dir;
}

static void
stub_dir_free(gchar *dir, gchar *stub)
{
	g_autofree gchar *payload_path = g_build_filename(dir, "payload", NULL);

	g_remove(payload_path);
	g_remove(stub);
	g_rmdir(dir);
	g_free(stub);
	g_free(dir);
}

/* The argv --dry-run prints, minus the resolved executable in front. */
static void
assert_dry_run_contains(const gchar *output, const gchar *needle)
{
	g_assert_nonnull(output);
	if (strstr(output, needle) == NULL)
		g_error("expected '%s' in dry-run output:\n%s", needle, output);
}

static void
assert_dry_run_lacks(const gchar *output, const gchar *needle)
{
	g_assert_nonnull(output);
	if (strstr(output, needle) != NULL)
		g_error("did not expect '%s' in dry-run output:\n%s", needle, output);
}

/* ----------------------------------------------------------------
 * Provider selection
 * ---------------------------------------------------------------- */

/* grok-build must be listed, and listed as a CLI provider. */
static void
test_cli_list_providers(void)
{
	const gchar *args[] = { "--list-providers", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	g_assert_nonnull(strstr(run.stdout_data, "grok-build"));
	g_assert_nonnull(strstr(run.stdout_data, "grok-build     CLI"));
	g_assert_nonnull(strstr(run.stdout_data, "antigravity"));
	g_assert_nonnull(strstr(run.stdout_data, "antigravity    CLI"));
	g_assert_nonnull(strstr(run.stdout_data, "cursor"));
	g_assert_nonnull(strstr(run.stdout_data, "cursor         CLI"));
	/* And the HTTP one is still distinct. */
	g_assert_nonnull(strstr(run.stdout_data, "grok           HTTP"));
	g_assert_nonnull(strstr(run.stdout_data, "pi             CLI"));
	g_assert_nonnull(strstr(run.stdout_data, "copilot        CLI   (GitHub Copilot, an ACP preset)"));
	g_assert_nonnull(strstr(run.stdout_data, "fx             CLI"));

	run_clear(&run);
}

/* Every name the list shows can be chosen, a preset's included, and takes
 * its model and effort where its command line has a place for them. */
static void
test_cli_presets(void)
{
	static const struct
	{
		const gchar *args[10];
		const gchar *has;
		const gchar *says;      /* on stderr, or NULL */
	} cases[] = {
		{ { "-p", "pi", "-m", "a/b", "--effort", "max", "--dry-run", "hi", NULL },
		  "--mode json --model a/b --thinking xhigh", NULL },
		{ { "-p", "copilot", "--effort", "high", "-m", "x", "--dry-run", "hi", NULL },
		  "--acp --stdio --effort high", "takes no model" },
		{ { "-p", "fx", "-m", "x", "--dry-run", "hi", NULL }, "acp --model x", NULL },
		{ { "-p", "Kiro", "--dry-run", "hi", NULL }, "acp", NULL },
		{ { "-p", "muse-code", "--dry-run", "hi", NULL }, "", NULL }
	};
	const gchar *wrong[] = { "-p", "copilott", "--dry-run", "hi", NULL };
	const gchar *launch[] = { "-p", "copilot", "--launch-cmd", "hi", NULL };
	Run run = { NULL, NULL, 0 };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		run_ai((const gchar **)cases[i].args, NULL, &run);
		g_test_message("%s%s", run.stdout_data, run.stderr_data);
		g_assert_cmpint(run.exit_status, ==, 0);
		g_assert_nonnull(strstr(run.stdout_data, cases[i].has));
		if (cases[i].says != NULL)
			g_assert_nonnull(strstr(run.stderr_data, cases[i].says));
		run_clear(&run);
	}
	run_ai(wrong, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 2);
	g_assert_nonnull(strstr(run.stderr_data, "unknown provider 'copilott'"));
	run_clear(&run);
	/* A preset has no native program this knows how to start. */
	run_ai(launch, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 2);
	run_clear(&run);
}

/* The --provider help text has to name it or nobody will find it. */
static void
test_cli_help_mentions_provider(void)
{
	const gchar *args[] = { "--help", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	g_assert_nonnull(strstr(run.stdout_data, "grok-build"));
	g_assert_nonnull(strstr(run.stdout_data, "antigravity"));
	g_assert_nonnull(strstr(run.stdout_data, "cursor"));
	g_assert_nonnull(strstr(run.stdout_data, "--set"));

	run_clear(&run);
}

/* Both spellings select the CLI provider, not the HTTP one. */
static void
test_cli_provider_aliases(void)
{
	const gchar *hyphen[] = { "-p", "grok-build", "--dry-run", "hi", NULL };
	const gchar *underscore[] = { "-p", "grok_build", "--dry-run", "hi", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(hyphen, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--prompt-file /dev/stdin");
	run_clear(&run);

	run_ai(underscore, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--prompt-file /dev/stdin");
	run_clear(&run);
}

/* ----------------------------------------------------------------
 * --dry-run
 * ---------------------------------------------------------------- */

static void
test_cli_dry_run_basic(void)
{
	const gchar *args[] = { "-p", "grok-build", "--dry-run", "hello", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--prompt-file /dev/stdin");
	assert_dry_run_contains(run.stdout_data, "--output-format json");
	assert_dry_run_contains(run.stdout_data, "--model grok-4.7");
	assert_dry_run_contains(run.stdout_data, "--verbatim");
	assert_dry_run_contains(run.stdout_data, "--reasoning-effort medium");
	/* The prompt is piped, never an argument. */
	assert_dry_run_lacks(run.stdout_data, "hello");

	run_clear(&run);
}

static void
test_cli_dry_run_model_system_effort(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "-m", "grok-4.5", "-s", "Be terse.",
		"--effort", "high", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--model grok-4.5");
	assert_dry_run_contains(run.stdout_data,
	                        "--system-prompt-override \"Be terse.\"");
	assert_dry_run_contains(run.stdout_data, "--reasoning-effort high");

	run_clear(&run);
}

/* --effort max is folded onto xhigh rather than rejected by grok. */
static void
test_cli_dry_run_effort_max(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--effort", "max", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--reasoning-effort xhigh");

	run_clear(&run);
}

static void
test_cli_dry_run_skip_permissions(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--skip-permissions", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data,
	                        "--permission-mode bypassPermissions");

	run_clear(&run);
}

static void
test_cli_dry_run_streaming(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--stream", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data,
	                        "--output-format streaming-messages-json");
	assert_dry_run_contains(run.stdout_data, "--include-partial-messages");

	run_clear(&run);
}

/* ----------------------------------------------------------------
 * --set
 * ---------------------------------------------------------------- */

/* The knobs that have no dedicated flag are still reachable. */
static void
test_cli_set_properties(void)
{
	const gchar *args[] = {
		"-p", "grok-build",
		"--set", "sandbox=workspace",
		"--set", "max-turns=20",
		"--set", "permission-mode=acceptEdits",
		"--set", "agent=reviewer",
		"--set", "rules=Never touch vendor/.",
		"--set", "allowed-tools=read_file,list_dir",
		"--set", "disallowed-tools=run_terminal_command",
		"--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--sandbox workspace");
	assert_dry_run_contains(run.stdout_data, "--max-turns 20");
	assert_dry_run_contains(run.stdout_data, "--permission-mode acceptEdits");
	assert_dry_run_contains(run.stdout_data, "--agent reviewer");
	assert_dry_run_contains(run.stdout_data, "--rules");
	assert_dry_run_contains(run.stdout_data, "--allow read_file");
	assert_dry_run_contains(run.stdout_data, "--allow list_dir");
	assert_dry_run_contains(run.stdout_data, "--deny run_terminal_command");

	run_clear(&run);
}

/* A bare --set NAME is a boolean switch. */
static void
test_cli_set_bare_boolean(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--set", "disable-web-search",
		"--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--disable-web-search");

	run_clear(&run);
}

/* Turning a default-on boolean off must work too. */
static void
test_cli_set_boolean_false(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--set", "verbatim=false", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_lacks(run.stdout_data, "--verbatim");

	run_clear(&run);
}

/* Inherited AiCliClient properties are reachable by the same route. */
static void
test_cli_set_inherited_property(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--set", "session-id=sess-99", "--dry-run",
		"hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--resume=sess-99");

	run_clear(&run);
}

/* An unknown property fails loudly and says what the provider does take. */
static void
test_cli_set_unknown_property(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--set", "nope=1", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 2);
	g_assert_nonnull(strstr(run.stderr_data, "no property 'nope'"));
	/* The list is the useful part of the error. */
	g_assert_nonnull(strstr(run.stderr_data, "sandbox"));
	g_assert_nonnull(strstr(run.stderr_data, "max-turns"));

	run_clear(&run);
}

/* A read-only property is refused rather than silently ignored. */
static void
test_cli_set_read_only_property(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--set", "total-cost=1.5", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 2);
	g_assert_nonnull(strstr(run.stderr_data, "read-only"));

	run_clear(&run);
}

/*
 * A value that does not parse is an error, not a silent 0 -- otherwise the
 * run happens without the bound the user asked for.
 */
static void
test_cli_set_bad_value(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--set", "max-turns=abc", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 2);
	g_assert_nonnull(strstr(run.stderr_data, "cannot read 'abc'"));

	run_clear(&run);
}

/* --set wins over the dedicated flag for the same knob. */
static void
test_cli_set_overrides_flag(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "-m", "grok-4.6", "--set", "model=grok-4.5",
		"--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--model grok-4.5");
	assert_dry_run_lacks(run.stdout_data, "--model grok-4.6");

	run_clear(&run);
}

/* ----------------------------------------------------------------
 * Other CLI providers
 * ---------------------------------------------------------------- */

/*
 * --dry-run goes through the AiCliClient vtable rather than a branch per
 * provider, so every CLI provider gets it. opencode had none before that
 * change and fell through to the one-line summary.
 */
static void
test_cli_dry_run_opencode(void)
{
	const gchar *args[] = { "-p", "opencode", "--dry-run", "hi", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "run");
	assert_dry_run_contains(run.stdout_data, "--format json");
	assert_dry_run_contains(run.stdout_data, "--model");
	/* The summary line means the vtable branch did not fire. */
	assert_dry_run_lacks(run.stdout_data, "no CLI subprocess");

	run_clear(&run);
}

static void
test_cli_dry_run_claude_code(void)
{
	const gchar *args[] = { "-p", "claude-code", "--dry-run", "hi", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--print");
	/* stream-json: every message of the turn, not only "result" (#23). */
	assert_dry_run_contains(run.stdout_data,
	                        "--output-format stream-json --verbose");

	run_clear(&run);
}

static void
test_cli_dry_run_antigravity(void)
{
	const gchar *hyphen[] = { "-p", "antigravity", "--dry-run", "hello", NULL };
	const gchar *alias[] = { "-p", "agy", "--dry-run", "hello", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(hyphen, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--input-format stream-json");
	assert_dry_run_contains(run.stdout_data, "--output-format stream-json");
	assert_dry_run_contains(run.stdout_data, "--disable-slash-commands");
	assert_dry_run_lacks(run.stdout_data, "hello");
	/* --print would consume the next argv word; we never emit it.
	 * Cannot strstr for "--print" itself: it is a prefix of
	 * --print-timeout, which we do emit. */
	assert_dry_run_lacks(run.stdout_data, "--print ");
	assert_dry_run_lacks(run.stdout_data, "no CLI subprocess");

	run_clear(&run);

	run_ai(alias, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--input-format stream-json");
	run_clear(&run);
}

static void
test_cli_skip_permissions_antigravity(void)
{
	const gchar *off[] = { "-p", "antigravity", "--dry-run", "hi", NULL };
	const gchar *on[] = {
		"-p", "antigravity", "--skip-permissions", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(off, NULL, &run);
	assert_dry_run_lacks(run.stdout_data, "--dangerously-skip-permissions");
	run_clear(&run);

	run_ai(on, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--dangerously-skip-permissions");
	run_clear(&run);
}

static void
test_cli_dry_run_cursor(void)
{
	const gchar *hyphen[] = { "-p", "cursor", "--dry-run", "hello", NULL };
	const gchar *alias[] = { "-p", "cursor-agent", "--dry-run", "hello", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(hyphen, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--print");
	assert_dry_run_contains(run.stdout_data, "--output-format json");
	assert_dry_run_contains(run.stdout_data, "--model auto");
	assert_dry_run_lacks(run.stdout_data, "hello");
	assert_dry_run_lacks(run.stdout_data, "no CLI subprocess");

	run_clear(&run);

	run_ai(alias, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--print");
	run_clear(&run);
}

static void
test_cli_skip_permissions_cursor(void)
{
	const gchar *off[] = { "-p", "cursor", "--dry-run", "hi", NULL };
	const gchar *on[] = {
		"-p", "cursor", "--skip-permissions", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(off, NULL, &run);
	assert_dry_run_lacks(run.stdout_data, "--force");
	run_clear(&run);

	run_ai(on, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--force");
	assert_dry_run_lacks(run.stdout_data, "--yolo");
	run_clear(&run);
}

static void
test_cli_set_cursor_properties(void)
{
	const gchar *args[] = {
		"-p", "cursor",
		"--set", "mode=plan",
		"--set", "sandbox=disabled",
		"--set", "trust",
		"--set", "auto-review",
		"--set", "approve-mcps",
		"--set", "workspace=/tmp/ws",
		"--set", "model-params=context=1m,effort=high",
		"--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--mode plan");
	assert_dry_run_contains(run.stdout_data, "--sandbox disabled");
	assert_dry_run_contains(run.stdout_data, "--trust");
	assert_dry_run_contains(run.stdout_data, "--auto-review");
	assert_dry_run_contains(run.stdout_data, "--approve-mcps");
	assert_dry_run_contains(run.stdout_data, "--workspace /tmp/ws");
	assert_dry_run_contains(run.stdout_data, "--model auto[context=1m,effort=high]");

	run_clear(&run);
}

/*
 * --skip-permissions reaches opencode as --auto. The flag was accepted
 * and silently ignored for this provider before: `ai` only applied it to
 * the claude providers.
 */
static void
test_cli_skip_permissions_opencode(void)
{
	const gchar *off[] = { "-p", "opencode", "--dry-run", "hi", NULL };
	const gchar *on[] = {
		"-p", "opencode", "--skip-permissions", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(off, NULL, &run);
	assert_dry_run_lacks(run.stdout_data, "--auto");
	run_clear(&run);

	run_ai(on, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--auto");
	run_clear(&run);
}

/* The opencode knobs with no dedicated flag are reachable through --set. */
static void
test_cli_set_opencode_properties(void)
{
	const gchar *args[] = {
		"-p", "opencode",
		"--set", "agent=build",
		"--set", "title=nightly",
		"--set", "port=4096",
		"--set", "thinking",
		"--set", "pure",
		"--set", "log-level=WARN",
		"--set", "files=a.txt,b.txt",
		"--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--agent build");
	assert_dry_run_contains(run.stdout_data, "--title nightly");
	assert_dry_run_contains(run.stdout_data, "--port 4096");
	assert_dry_run_contains(run.stdout_data, "--thinking");
	assert_dry_run_contains(run.stdout_data, "--pure");
	assert_dry_run_contains(run.stdout_data, "--log-level WARN");
	assert_dry_run_contains(run.stdout_data, "--file a.txt");
	assert_dry_run_contains(run.stdout_data, "--file b.txt");

	run_clear(&run);
}

/* Same for the claude-code knobs. */
static void
test_cli_set_claude_code_properties(void)
{
	const gchar *args[] = {
		"-p", "claude-code",
		"--set", "agent=reviewer",
		"--set", "max-budget-usd=1.25",
		"--set", "tools=Bash,Read",
		"--set", "bare",
		"--set", "strict-mcp-config",
		"--set", "fallback-model=haiku",
		"--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--agent reviewer");
	assert_dry_run_contains(run.stdout_data, "--max-budget-usd 1.25");
	assert_dry_run_contains(run.stdout_data, "--tools Bash Read");
	assert_dry_run_contains(run.stdout_data, "--bare");
	assert_dry_run_contains(run.stdout_data, "--strict-mcp-config");
	assert_dry_run_contains(run.stdout_data, "--fallback-model haiku");

	run_clear(&run);
}

/*
 * -c/--continue is one flag across every CLI provider, each spelling it
 * its own way. It is applied by property lookup rather than a branch per
 * provider, so a provider that gains the property gains the flag.
 */
static void
test_cli_continue_flag(void)
{
	struct { const gchar *provider; const gchar *expect; } cases[] = {
		{ "grok-build",  "--continue" },
		{ "claude-code", "--continue" },
		{ "opencode",    "--continue" },
		{ "antigravity", "--continue" },
		{ "agy",         "--continue" },
		{ "cursor",      "--continue" },
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		const gchar *off[] = {
			"-p", cases[i].provider, "--dry-run", "hi", NULL
		};
		const gchar *on[] = {
			"-p", cases[i].provider, "-c", "--dry-run", "hi", NULL
		};
		Run run = { NULL, NULL, 0 };

		run_ai(off, NULL, &run);
		assert_dry_run_lacks(run.stdout_data, cases[i].expect);
		run_clear(&run);

		run_ai(on, NULL, &run);
		g_assert_cmpint(run.exit_status, ==, 0);
		assert_dry_run_contains(run.stdout_data, cases[i].expect);
		run_clear(&run);
	}
}

/* The long spelling works too. */
static void
test_cli_continue_long_flag(void)
{
	const gchar *args[] = {
		"-p", "grok-build", "--continue", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	assert_dry_run_contains(run.stdout_data, "--continue");

	run_clear(&run);
}

/*
 * An HTTP provider has no sessions to continue. Saying so beats accepting
 * the flag and ignoring it, which is what --skip-permissions used to do
 * for opencode.
 */
static void
test_cli_continue_http_provider(void)
{
	const gchar *args[] = { "-p", "claude", "-c", "--dry-run", "hi", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_nonnull(strstr(run.stderr_data, "no sessions to continue"));

	run_clear(&run);
}

/* --continue is documented where a user will look for it. */
static void
test_cli_continue_in_help(void)
{
	const gchar *args[] = { "--help", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	g_assert_nonnull(strstr(run.stdout_data, "--continue"));

	run_clear(&run);
}

/* The property list in the error is the provider's own, not a fixed one. */
static void
test_cli_set_unknown_property_lists_provider(void)
{
	const gchar *args[] = {
		"-p", "opencode", "--set", "sandbox=workspace", "--dry-run", "hi", NULL
	};
	Run run = { NULL, NULL, 0 };

	run_ai(args, NULL, &run);

	/* sandbox is a grok-build knob; opencode has no such property. */
	g_assert_cmpint(run.exit_status, ==, 2);
	g_assert_nonnull(strstr(run.stderr_data, "AiOpenCodeClient"));
	g_assert_nonnull(strstr(run.stderr_data, "thinking"));

	run_clear(&run);
}

/* ----------------------------------------------------------------
 * Real runs, against a stub grok
 * ---------------------------------------------------------------- */

static void
test_cli_run_prints_answer(void)
{
	const gchar *args[] = { "-p", "grok-build", "What is 2+2?", NULL };
	g_autofree gchar *stub = NULL;
	gchar *dir;
	Run run = { NULL, NULL, 0 };

	dir = stub_dir_new("{\"text\":\"4\",\"stopReason\":\"end_turn\","
	                   "\"sessionId\":\"s\"}", &stub);

	run_ai(args, stub, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	g_assert_cmpstr(g_strstrip(run.stdout_data), ==, "4");

	run_clear(&run);
	stub_dir_free(dir, g_steal_pointer(&stub));
}

/* The zero-exit error payload must fail the CLI, not print nothing. */
static void
test_cli_run_reports_error(void)
{
	const gchar *args[] = { "-p", "grok-build", "hi", NULL };
	g_autofree gchar *stub = NULL;
	gchar *dir;
	Run run = { NULL, NULL, 0 };

	dir = stub_dir_new("{\"type\":\"error\",\"message\":\"not logged in\"}",
	                   &stub);

	run_ai(args, stub, &run);

	g_assert_cmpint(run.exit_status, !=, 0);
	g_assert_nonnull(strstr(run.stderr_data, "not logged in"));

	run_clear(&run);
	stub_dir_free(dir, g_steal_pointer(&stub));
}

/* --stream prints the deltas as they arrive. */
static void
test_cli_run_streaming(void)
{
	const gchar *args[] = { "-p", "grok-build", "--stream", "hi", NULL };
	g_autofree gchar *stub = NULL;
	gchar *dir;
	Run run = { NULL, NULL, 0 };

	dir = stub_dir_new(
		"{\"type\":\"system\",\"subtype\":\"init\"}\n"
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"HEL\"}}}\n"
		"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\","
		"\"delta\":{\"type\":\"text_delta\",\"text\":\"LO\"}}}\n"
		"{\"type\":\"result\",\"result\":\"HELLO\",\"session_id\":\"s\"}\n",
		&stub);

	run_ai(args, stub, &run);

	g_assert_cmpint(run.exit_status, ==, 0);
	g_assert_nonnull(strstr(run.stdout_data, "HELLO"));

	run_clear(&run);
	stub_dir_free(dir, g_steal_pointer(&stub));
}

/* A streamed turn that fails must fail the CLI, as the sync path does. */
static void
test_cli_run_streaming_reports_error(void)
{
	const gchar *args[] = { "-p", "grok-build", "--stream", "hi", NULL };
	g_autofree gchar *stub = NULL;
	gchar *dir;
	Run run = { NULL, NULL, 0 };

	dir = stub_dir_new("{\"type\":\"error\",\"message\":\"not logged in\"}",
	                   &stub);

	run_ai(args, stub, &run);

	g_assert_nonnull(strstr(run.stderr_data, "not logged in"));
	g_assert_cmpint(run.exit_status, ==, 1);

	run_clear(&run);
	stub_dir_free(dir, g_steal_pointer(&stub));
}

/* A prompt on stdin reaches the provider just as a positional one does. */
static void
test_cli_run_prompt_from_stdin(void)
{
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *stub = NULL;
	gchar *dir;

	dir = stub_dir_new("{\"text\":\"piped\"}", &stub);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_setenv(launcher, "GROK_PATH", stub, TRUE);

	proc = g_subprocess_launcher_spawn(launcher, &error, ai_bin,
	                                   "-p", "grok-build", NULL);
	g_assert_no_error(error);

	g_subprocess_communicate_utf8(proc, "hello from stdin\n", NULL,
	                              &out, NULL, &error);
	g_assert_no_error(error);

	g_assert_cmpint(g_subprocess_get_exit_status(proc), ==, 0);
	g_assert_cmpstr(g_strstrip(out), ==, "piped");

	stub_dir_free(dir, g_steal_pointer(&stub));
}

/* A missing binary is reported, not retried into a hang. */
static void
test_cli_run_missing_binary(void)
{
	const gchar *args[] = { "-p", "grok-build", "hi", NULL };
	Run run = { NULL, NULL, 0 };

	run_ai(args, "/nonexistent/grok", &run);

	g_assert_cmpint(run.exit_status, !=, 0);
	g_assert_nonnull(strstr(run.stderr_data, "not found"));

	run_clear(&run);
}

/* ----------------------------------------------------------------
 * Entry point
 * ---------------------------------------------------------------- */

/*
 * Find the `ai` binary next to this test: tests land in
 * build/<type>/tests/ and binaries in build/<type>/bin/, so it is one
 * directory over regardless of which build type is running or what the
 * working directory happens to be.
 */
static gchar *
find_ai_binary(const gchar *argv0)
{
	g_autofree gchar *self = NULL;
	g_autofree gchar *dir = NULL;
	gchar *candidate;

	self = g_file_read_link("/proc/self/exe", NULL);
	if (self == NULL)
		self = g_strdup(argv0);

	dir = g_path_get_dirname(self);
	candidate = g_build_filename(dir, "..", "bin", "ai", NULL);

	if (g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE))
		return candidate;

	g_free(candidate);
	return NULL;
}

/* ----------------------------------------------------------------
 * The harness layer
 * ---------------------------------------------------------------- */

/*
 * Run `ai` inside a sandbox: @dir becomes both the working directory and
 * HOME, so the harness layer sees only what the test wrote. Without it
 * these would read the developer's own ~/.claude and pass or fail
 * depending on whose machine ran them.
 */
static void
run_ai_in(const gchar *dir, const gchar * const *args, Run *out)
{
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autofree gchar *config = g_build_filename(dir, ".config", NULL);
	gsize i;

	g_ptr_array_add(argv, ai_bin);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer) args[i]);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_set_cwd(launcher, dir);
	g_subprocess_launcher_setenv(launcher, "HOME", dir, TRUE);
	g_subprocess_launcher_setenv(launcher, "XDG_CONFIG_HOME", config, TRUE);
	g_subprocess_launcher_unsetenv(launcher, "ANTHROPIC_API_KEY");
	g_subprocess_launcher_unsetenv(launcher, "CLAUDE_API_KEY");

	proc = g_subprocess_launcher_spawnv(launcher,
	                                    (const gchar * const *) argv->pdata,
	                                    &error);
	g_assert_no_error(error);

	g_subprocess_communicate_utf8(proc, NULL, NULL,
	                              &out->stdout_data, &out->stderr_data,
	                              &error);
	g_assert_no_error(error);

	out->exit_status = g_subprocess_get_exit_status(proc);
}

static gchar *
harness_sandbox_new(void)
{
	g_autoptr(GError) error = NULL;
	gchar            *dir = g_dir_make_tmp("ai-glib-cli-box-XXXXXX", &error);

	g_assert_no_error(error);

	return dir;
}

static void
harness_sandbox_free(gchar *dir)
{
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", dir);

	g_assert_cmpint(system(cmd), ==, 0);
	g_free(dir);
}

static void
harness_write(const gchar *dir, const gchar *relative, const gchar *contents)
{
	g_autofree gchar *path = g_build_filename(dir, relative, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
	g_file_set_contents(path, contents, -1, &error);
	g_assert_no_error(error);
}

static void
test_cli_unknown_command_is_refused(void)
{
	gchar *box = harness_sandbox_new();
	const gchar *args[] = { "-p", "claude", "/definitely-not-a-command",
	                        NULL };
	Run run = { 0 };

	run_ai_in(box, args, &run);

	/* A one-shot run has no session for a built-in to act on, and an
	 * unknown name is not a prompt somebody meant to type. */
	g_assert_cmpint(run.exit_status, ==, 2);
	g_assert_nonnull(strstr(run.stderr_data, "unknown command"));

	run_clear(&run);
	harness_sandbox_free(box);
}

static void
test_cli_builtin_says_to_use_the_tui(void)
{
	gchar *box = harness_sandbox_new();
	const gchar *args[] = { "-p", "claude", "/clear", NULL };
	Run run = { 0 };

	run_ai_in(box, args, &run);

	g_assert_cmpint(run.exit_status, ==, 2);
	g_assert_nonnull(strstr(run.stderr_data, "ai-tui"));

	run_clear(&run);
	harness_sandbox_free(box);
}

static void
test_cli_no_expand_sends_a_slash_verbatim(void)
{
	gchar *box = harness_sandbox_new();
	const gchar *args[] = { "--no-expand", "-p", "claude",
	                        "/definitely-not-a-command", NULL };
	Run run = { 0 };

	run_ai_in(box, args, &run);

	/*
	 * With --no-expand the line is a prompt. It fails for want of an API
	 * key, which is a different failure -- and the point is that it never
	 * reached the command resolver.
	 */
	g_assert_null(strstr(run.stderr_data, "unknown command"));

	run_clear(&run);
	harness_sandbox_free(box);
}

static void
test_cli_dry_run_skips_expansion(void)
{
	gchar *box = harness_sandbox_new();
	g_autofree gchar *stub = NULL;
	g_autofree gchar *stub_dir = NULL;
	const gchar *args[] = { "-p", "grok-build", "--dry-run",
	                        "explain @notes.txt", NULL };
	Run run = { 0 };

	harness_write(box, "notes.txt", "SHOULD_NOT_BE_INLINED\n");

	stub_dir = stub_dir_new("{\"type\":\"result\",\"text\":\"x\"}\n", &stub);

	run_ai_in(box, args, &run);

	/* --dry-run is about the command line, not about reading the
	 * filesystem; expanding first would put a file into the argv dump. */
	g_assert_null(strstr(run.stdout_data, "SHOULD_NOT_BE_INLINED"));

	run_clear(&run);
	stub_dir_free(g_steal_pointer(&stub_dir), g_steal_pointer(&stub));
	harness_sandbox_free(box);
}

static void
test_codex_sandbox_cli(void)
{
    const gchar *args[] = { "-p", "codex-cli", "--sandbox", "workspace-write",
        "--set", "additional-directories=/tmp/build", "--continue", "--dry-run", "private prompt", NULL };
    Run run = { 0 };
    run_ai(args, NULL, &run);
    g_assert_cmpint(run.exit_status, ==, 0);
    g_assert_nonnull(strstr(run.stdout_data, "--sandbox workspace-write"));
    g_assert_nonnull(strstr(run.stdout_data, "--model gpt-6-astra"));
    g_assert_nonnull(strstr(run.stdout_data, "--add-dir /tmp/build"));
    g_assert_nonnull(strstr(run.stdout_data, "resume --last -"));
    g_assert_null(strstr(run.stdout_data, "private prompt"));
    run_clear(&run);
}

static void
test_sandbox_option(void)
{
    const gchar *providers[] = { "claude-code", "grok-build", "cursor", "antigravity", "openai", "opencode" };
    const gchar *modes[] = { "enabled", "workspace", "enabled", "disabled", "read-only", "enabled" };
    guint i;
    for (i = 0; i < G_N_ELEMENTS(providers); i++)
    {
        const gchar *args[] = { "-p", providers[i], "--sandbox", modes[i], "--dry-run", "hi", NULL };
        Run run = { 0 };
        run_ai(args, NULL, &run);
        if (i < 4)
        {
            g_assert_cmpint(run.exit_status, ==, 0);
            if (i == 0) g_assert_nonnull(strstr(run.stdout_data, "allowUnsandboxedCommands"));
            if (i == 1) g_assert_nonnull(strstr(run.stdout_data, "--sandbox workspace"));
            if (i == 2) g_assert_nonnull(strstr(run.stdout_data, "--sandbox enabled"));
            if (i == 3) g_assert_null(strstr(run.stdout_data, "--sandbox"));
        }
        else
        {
            g_assert_cmpint(run.exit_status, !=, 0);
            g_assert_nonnull(strstr(run.stderr_data, "does not support --sandbox"));
        }
        run_clear(&run);
    }
}

/* Keep stdin open while querying: reporting must not wait for a chat prompt.
 * The sibling fixture rejects model methods and verifies native argv. */
static void
test_cli_reports(void)
{
	g_autofree gchar *bin_dir = g_path_get_dirname(ai_bin);
	g_autofree gchar *stub = g_build_filename(bin_dir, "..", "tests", "test-cli-report", NULL);
	const gchar *modes[] = { "--usage", "--history", NULL };
	guint i, format;
	alarm(30);
	for (i = 0; modes[i] != NULL; i++)
	{
		for (format = 0; format < 2; format++)
		{
			g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
				G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
			g_autoptr(GSubprocess) process = NULL;
			g_autoptr(GError) error = NULL;
			g_autoptr(GDataInputStream) stream = NULL;
			g_autoptr(GString) output = g_string_new(NULL);
			gchar *line;
			const gchar *args[] = { ai_bin, "-p", "grok-build", modes[i], format ? "--json" : NULL, NULL };
			g_subprocess_launcher_setenv(launcher, "GROK_PATH", stub, TRUE);
			g_subprocess_launcher_setenv(launcher, "REPORT_TEST_METHOD", "_x.ai/billing", TRUE);
			g_subprocess_launcher_setenv(launcher, "REPORT_TEST_RESULT",
				"{\"config\":{\"creditUsagePercent\":38,\"history\":[{\"billingCycle\":{\"year\":2026,\"month\":8},\"totalUsed\":{\"val\":250}}]}}", TRUE);
			process = g_subprocess_launcher_spawnv(launcher, args, &error);
			g_assert_no_error(error);
			stream = g_data_input_stream_new(g_subprocess_get_stdout_pipe(process));
			/* The harness-wide alarm makes a prompt-read regression fail promptly. */
			while ((line = g_data_input_stream_read_line(stream, NULL, NULL, &error)) != NULL)
			{
				g_string_append(output, line); g_string_append_c(output, '\n'); g_free(line);
			}
			g_assert_no_error(error);
			g_assert_true(g_subprocess_wait_check(process, NULL, &error)); g_assert_no_error(error);
			if (format)
			{
				g_autoptr(JsonParser) parser = json_parser_new();
				JsonObject *obj;
				g_assert_true(json_parser_load_from_data(parser, output->str, -1, &error));
				g_assert_no_error(error); obj = json_node_get_object(json_parser_get_root(parser));
				g_assert_cmpint(json_object_get_int_member(obj, "schema_version"), ==, 1);
				g_assert_cmpstr(json_object_get_string_member(obj, "kind"), ==, modes[i] + 2);
				g_assert_cmpuint(json_array_get_length(json_object_get_array_member(obj, "entries")), ==, 1);
			}
			else g_assert_nonnull(strstr(output->str, i ? "cost_usd: 2.5" : "used_percent: 38"));
		}
	}
	alarm(0);
}

/* Unsupported providers return a machine-readable error, never fake zeros. */
static void
test_cli_report_errors(void)
{
	const gchar *unsupported[] = { "-p", "cursor", "--history", "--json", NULL };
	const gchar *conflict[] = { "-p", "grok-build", "--usage", "prompt", NULL };
	Run run = { 0 };
	g_autoptr(JsonParser) parser = json_parser_new();
	run_ai(unsupported, NULL, &run);
	g_assert_cmpint(run.exit_status, ==, 1);
	g_assert_true(json_parser_load_from_data(parser, run.stdout_data, -1, NULL));
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(json_parser_get_root(parser)), "availability"), ==, "unsupported");
	run_clear(&run);
	run_ai(conflict, NULL, &run);
	g_assert_cmpint(run.exit_status, !=, 0);
	g_assert_nonnull(strstr(run.stderr_data, "no prompt"));
	run_clear(&run);
}

/* Media mode validation must run before any provider invocation. */
static void
test_cli_video_validation(void)
{
	const gchar *cases[][8] = {
		{ "--video-gen", "--image-gen", "prompt", NULL },
		{ "--video-gen", "--dry-run", "prompt", NULL },
		{ "--video-gen", "--stream", "prompt", NULL },
		{ "--duration", "6", "prompt", NULL },
		{ "--video-gen", "--duration", "0", "prompt", NULL },
		{ "--video-gen", "--video-poll-interval", "0", "prompt", NULL },
		{ "--video-gen", "--video-timeout", "-1", "prompt", NULL },
		{ "--video-gen", "--video-op", "typo", "prompt", NULL },
		{ "--video-gen", "--quality", "high", "prompt", NULL },
		{ "--video-gen", "-p", "claude", "prompt", NULL }
	};
	guint i;
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		Run run = { NULL, NULL, 0 };
		run_ai(cases[i], NULL, &run);
		g_assert_cmpint(run.exit_status, ==, 2);
		g_assert_nonnull(strstr(run.stderr_data, "video"));
		run_clear(&run);
	}
}

/* Drive the real binary from structured tool results through the library to
 * saved artifacts for every requested Grok Build media tool. */
static void
test_cli_media_artifacts(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("ai-cli-media-XXXXXX", &error);
	g_autofree gchar *source = NULL;
	g_autofree gchar *output = NULL;
	guint i;
	const gchar *tools[] = { "image_gen", "image_edit", "image_to_video", "reference_to_video" };
	g_assert_no_error(error);
	source = g_build_filename(dir, "source.png", NULL);
	output = g_build_filename(dir, "output.media", NULL);
	g_assert_true(g_file_set_contents(source, "media-artifact", -1, &error));
	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(tools); i++)
	{
		g_autofree gchar *payload = NULL;
		g_autofree gchar *stub = NULL;
		g_autofree gchar *stub_dir = NULL;
		g_autofree gchar *saved = NULL;
		gsize size;
		Run run = { NULL, NULL, 0 };
		const gchar *args[16];
		guint arg = 0;

		payload = g_strdup_printf(
			"{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"m\",\"name\":\"%s\",\"input\":{}}]}}\n"
			"{\"type\":\"user\",\"message\":{\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"m\",\"content\":{\"absolute_path\":\"%s\"}}]}}\n"
			"{\"type\":\"result\",\"is_error\":false,\"result\":\"done\"}\n", tools[i], source);
		stub_dir = stub_dir_new(payload, &stub);
		args[arg++] = i < 2 ? "--image-gen" : "--video-gen";
		args[arg++] = "-p";
		args[arg++] = "grok-build";
		args[arg++] = "-m";
		args[arg++] = "grok-build-media";
		args[arg++] = "-o";
		args[arg++] = output;
		if (i > 0)
		{
			args[arg++] = "--ref";
			args[arg++] = source;
		}
		if (i == 3)
		{
			args[arg++] = "--video-op";
			args[arg++] = "reference-to-video";
		}
		args[arg++] = "create media";
		args[arg] = NULL;
		run_ai(args, stub, &run);
		g_test_message("%s: %s", tools[i], run.stderr_data);
		g_assert_cmpint(run.exit_status, ==, 0);
		g_assert_nonnull(strstr(run.stdout_data, output));
		g_assert_true(g_file_get_contents(output, &saved, &size, &error));
		g_assert_no_error(error);
		g_assert_cmpmem(saved, size, "media-artifact", 14);
		run_clear(&run);
		stub_dir_free((gchar *)g_steal_pointer(&stub_dir), (gchar *)g_steal_pointer(&stub));
		g_assert_cmpint(g_remove(output), ==, 0);
	}
	g_assert_cmpint(g_remove(source), ==, 0);
	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

int
main(
	int   argc,
	char *argv[]
){
	int status;

	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-glib/ai-cli/reports/output", test_cli_reports);
	g_test_add_func("/ai-glib/ai-cli/reports/errors", test_cli_report_errors);

	ai_bin = find_ai_binary(argv[0]);
	if (ai_bin == NULL)
	{
		g_printerr("SKIP: the `ai` binary was not found next to this test "
		           "(run `make` first)\n");
		return 0;
	}

	g_test_add_func("/ai-glib/ai-cli/presets", test_cli_presets);
	g_test_add_func("/ai-glib/ai-cli/list-providers",
	                test_cli_list_providers);
	g_test_add_func("/ai-glib/ai-cli/media/validation", test_cli_video_validation);
	g_test_add_func("/ai-glib/ai-cli/media/artifacts", test_cli_media_artifacts);
	g_test_add_func("/ai-glib/ai-cli/help-mentions-provider",
	                test_cli_help_mentions_provider);
	g_test_add_func("/ai-glib/ai-cli/provider-aliases",
	                test_cli_provider_aliases);

	g_test_add_func("/ai-glib/ai-cli/dry-run/basic",
	                test_cli_dry_run_basic);
	g_test_add_func("/ai-glib/ai-cli/dry-run/model-system-effort",
	                test_cli_dry_run_model_system_effort);
	g_test_add_func("/ai-glib/ai-cli/dry-run/effort-max",
	                test_cli_dry_run_effort_max);
	g_test_add_func("/ai-glib/ai-cli/dry-run/skip-permissions",
	                test_cli_dry_run_skip_permissions);
	g_test_add_func("/ai-glib/ai-cli/dry-run/streaming",
	                test_cli_dry_run_streaming);

	g_test_add_func("/ai-glib/ai-cli/set/properties",
	                test_cli_set_properties);
	g_test_add_func("/ai-glib/ai-cli/set/bare-boolean",
	                test_cli_set_bare_boolean);
	g_test_add_func("/ai-glib/ai-cli/set/boolean-false",
	                test_cli_set_boolean_false);
	g_test_add_func("/ai-glib/ai-cli/set/inherited-property",
	                test_cli_set_inherited_property);
	g_test_add_func("/ai-glib/ai-cli/set/unknown-property",
	                test_cli_set_unknown_property);
	g_test_add_func("/ai-glib/ai-cli/set/read-only-property",
	                test_cli_set_read_only_property);
	g_test_add_func("/ai-glib/ai-cli/set/bad-value",
	                test_cli_set_bad_value);
	g_test_add_func("/ai-glib/ai-cli/set/overrides-flag",
	                test_cli_set_overrides_flag);

	g_test_add_func("/ai-glib/ai-cli/dry-run/opencode",
	                test_cli_dry_run_opencode);
	g_test_add_func("/ai-glib/ai-cli/dry-run/claude-code",
	                test_cli_dry_run_claude_code);
	g_test_add_func("/ai-glib/ai-cli/dry-run/antigravity",
	                test_cli_dry_run_antigravity);
	g_test_add_func("/ai-glib/ai-cli/skip-permissions/antigravity",
	                test_cli_skip_permissions_antigravity);
	g_test_add_func("/ai-glib/ai-cli/dry-run/cursor",
	                test_cli_dry_run_cursor);
	g_test_add_func("/ai-glib/ai-cli/skip-permissions/cursor",
	                test_cli_skip_permissions_cursor);
	g_test_add_func("/ai-glib/ai-cli/codex-sandbox", test_codex_sandbox_cli);
	g_test_add_func("/ai-glib/ai-cli/sandbox-option", test_sandbox_option);
	g_test_add_func("/ai-glib/ai-cli/set/cursor-properties",
	                test_cli_set_cursor_properties);
	g_test_add_func("/ai-glib/ai-cli/skip-permissions/opencode",
	                test_cli_skip_permissions_opencode);
	g_test_add_func("/ai-glib/ai-cli/set/opencode-properties",
	                test_cli_set_opencode_properties);
	g_test_add_func("/ai-glib/ai-cli/set/claude-code-properties",
	                test_cli_set_claude_code_properties);
	g_test_add_func("/ai-glib/ai-cli/continue/flag",
	                test_cli_continue_flag);
	g_test_add_func("/ai-glib/ai-cli/continue/long-flag",
	                test_cli_continue_long_flag);
	g_test_add_func("/ai-glib/ai-cli/continue/http-provider",
	                test_cli_continue_http_provider);
	g_test_add_func("/ai-glib/ai-cli/continue/in-help",
	                test_cli_continue_in_help);
	g_test_add_func("/ai-glib/ai-cli/set/unknown-lists-provider",
	                test_cli_set_unknown_property_lists_provider);

	g_test_add_func("/ai-glib/ai-cli/run/prints-answer",
	                test_cli_run_prints_answer);
	g_test_add_func("/ai-glib/ai-cli/run/reports-error",
	                test_cli_run_reports_error);
	g_test_add_func("/ai-glib/ai-cli/run/streaming",
	                test_cli_run_streaming);
	g_test_add_func("/ai-glib/ai-cli/run/streaming-reports-error",
	                test_cli_run_streaming_reports_error);
	g_test_add_func("/ai-glib/ai-cli/run/prompt-from-stdin",
	                test_cli_run_prompt_from_stdin);
	g_test_add_func("/ai-glib/ai-cli/run/missing-binary",
	                test_cli_run_missing_binary);

	g_test_add_func("/ai-glib/ai-cli/harness/unknown-command",
	                test_cli_unknown_command_is_refused);
	g_test_add_func("/ai-glib/ai-cli/harness/builtin",
	                test_cli_builtin_says_to_use_the_tui);
	g_test_add_func("/ai-glib/ai-cli/harness/no-expand",
	                test_cli_no_expand_sends_a_slash_verbatim);
	g_test_add_func("/ai-glib/ai-cli/harness/dry-run",
	                test_cli_dry_run_skips_expansion);

	status = g_test_run();

	g_free(ai_bin);
	return status;
}
