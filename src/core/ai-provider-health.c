/*
 * ai-provider-health.c - Whether a provider can be used, and what to do
 *                        when it cannot
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Everything asked here is asked passively.  A program is run with
 * --version, and with the one status command of it that is known to read
 * and not to act; never a login, a model call or a project's hooks or MCP
 * servers (each runs in "/", where there is no project).  No credential's
 * value is read, kept or put in a message: only whether there is one.
 * What no such command answers is reported as unknown.
 *
 * The question is always asked of the client, not of this process: its
 * executable, its environment and its account directory decide which
 * program and which login are meant.  See docs/provider-health.org.
 */

#include "config.h"

#include <string.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#include "convenience/ai-provider-factory.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-client.h"
#include "core/ai-error.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"
#include "core/ai-probe-private.h"
#include "core/ai-provider.h"
#include "core/ai-provider-health.h"
#include "providers/ai-acp-preset.h"

/* The default for one program's answer. */
#define HEALTH_TIMEOUT_MS (10000)

/* How long a server that should be local has to answer. */
#define HEALTH_CONNECT_SECONDS (3)

/* How many providers are asked at once: each may start a node program. */
#define HEALTH_MAX_RUNNING (4)

/* A CLI's "nothing newer" is believed for a week after it looked. */
#define HEALTH_UPDATE_FRESH_SECONDS (7 * 24 * 60 * 60)

struct _AiProviderHealth
{
	gchar         *provider;
	gchar         *name;
	AiHealthState  state;
	gchar         *message;
	gchar         *fix_command;
	gboolean       is_program;
	AiTriState     installed;
	gchar         *executable;
	gchar         *version;
	const gchar   *minimum_version;
	const gchar   *checked_version;
	gchar         *latest_version;
	AiTriState     update_available;
	const gchar   *update_command;
	AiTriState     signed_in;
	gchar         *account;
	gchar         *login_command;
	gchar         *api_key_source;    /* the variable, or "config" */
	gchar         *endpoint;
	AiTriState     reachable;
	gint64         checked_at;
};

/* Reads a status command's answer into @health. */
typedef void (*StatusParser) (const AiProbeResult *result,
                              AiProviderHealth    *health);

static void parse_claude_status(const AiProbeResult *result, AiProviderHealth *health);
static void parse_codex_status(const AiProbeResult *result, AiProviderHealth *health);
static void parse_grok_status(const AiProbeResult *result, AiProviderHealth *health);
static void parse_cursor_status(const AiProbeResult *result, AiProviderHealth *health);
static void parse_pi_status(const AiProbeResult *result, AiProviderHealth *health);
static void parse_kiro_status(const AiProbeResult *result, AiProviderHealth *health);
static void parse_fx_status(const AiProbeResult *result, AiProviderHealth *health);

typedef struct
{
	const gchar  *provider;
	const gchar  *name;
	const gchar  *version_prefix;   /* what --version starts with, or NULL */
	const gchar  *minimum;          /* oldest that can work, where known */
	const gchar  *checked;          /* newest ai-glib was checked against */
	const gchar  *status_args;      /* space-separated, or NULL */
	StatusParser  parse_status;
	const gchar  *keys;             /* variables, space-separated */
	const gchar  *login;
	const gchar  *install;
	const gchar  *update;
	/* A file in which the CLI notes the newest version it heard of. */
	const gchar  *home_env;
	const gchar  *home_dir;
	const gchar  *update_file;
	const gchar  *update_member;
	const gchar  *update_time;
} HealthSpec;

/*
 * What is known about each program.  Status commands are from each one's
 * --help on 2027-01-01 (claude 2.1.358, codex 0.163.0, grok 1.0.122, pi
 * 0.73.1) or, for the three not on that machine, from its documentation
 * (cursor.com/docs/cli/reference/authentication, kiro.dev/docs/reference/
 * cli-commands, fx.sh/docs/using-fx/cli).
 *
 * Left out on purpose: `opencode auth list` starts a server, and Copilot,
 * Muse Code and Antigravity document no command that says who is signed in.
 *
 * `minimum` is set only where a release is known to be the first that can
 * do what ai-glib needs: kiro-cli got `acp` in 1.25 (kiro.dev/changelog/
 * cli/1-25).
 */
static const HealthSpec HEALTH_SPECS[] = {
	{ "claude-code", "Claude Code", NULL, NULL, "2.1.355",
	  "auth status --json", parse_claude_status, "ANTHROPIC_API_KEY",
	  "claude auth login", "curl -fsSL https://claude.ai/install.sh | bash",
	  "claude update", NULL, NULL, NULL, NULL, NULL },
	{ "claude-tmux", "Claude Code (tmux)", NULL, NULL, "2.1.355",
	  "auth status --json", parse_claude_status, "ANTHROPIC_API_KEY",
	  "claude auth login", "curl -fsSL https://claude.ai/install.sh | bash",
	  "claude update", NULL, NULL, NULL, NULL, NULL },
	{ "codex-cli", "Codex", NULL, NULL, "0.171.0",
	  "login status", parse_codex_status, "CODEX_API_KEY",
	  "codex login", "npm install -g @openai/codex", "codex update",
	  "CODEX_HOME", ".codex", "version.json", "latest_version",
	  "last_checked_at" },
	{ "grok-build", "Grok Build", NULL, NULL, "1.0.116",
	  "models", parse_grok_status, "XAI_API_KEY",
	  "grok login", "curl -fsSL https://x.ai/cli/install.sh | bash",
	  "grok update", "GROK_HOME", ".grok", "version.json", "stable_version",
	  "checked_at" },
	{ "opencode", "OpenCode", NULL, NULL, "1.19.6",
	  NULL, NULL, NULL,
	  "opencode auth login", "curl -fsSL https://opencode.ai/install | bash",
	  "opencode upgrade", NULL, NULL, NULL, NULL, NULL },
	{ "antigravity", "Antigravity", NULL, NULL, "1.6.2",
	  NULL, NULL, NULL, "agy", NULL, NULL, NULL, NULL, NULL, NULL, NULL },
	{ "cursor", "Cursor", NULL, NULL, "2026.08.25",
	  "status", parse_cursor_status, "CURSOR_API_KEY",
	  "cursor-agent login", "curl https://cursor.com/install -fsS | bash",
	  "cursor-agent update", NULL, NULL, NULL, NULL, NULL },
	{ "pi", "Pi", NULL, NULL, "0.73.1",
	  "--list-models --offline --no-extensions", parse_pi_status, NULL,
	  "pi", "curl -fsSL https://pi.dev/install.sh | sh", "pi update",
	  NULL, NULL, NULL, NULL, NULL },
	{ "copilot", "GitHub Copilot", NULL, NULL, NULL,
	  NULL, NULL, "COPILOT_GITHUB_TOKEN GH_TOKEN GITHUB_TOKEN",
	  NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
	{ "kiro", "Kiro", NULL, "1.25.0", NULL,
	  "whoami --format json", parse_kiro_status, "KIRO_API_KEY",
	  NULL, NULL, "kiro-cli update", NULL, NULL, NULL, NULL, NULL },
	{ "muse-code", "Muse Code", NULL, NULL, NULL,
	  NULL, NULL, "META_API_KEY",
	  NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL },
	/* The JSON viewer of the same name prints a bare number. */
	{ "fx", "fx", "fx ", NULL, NULL,
	  "status --json", parse_fx_status, NULL,
	  NULL, NULL, "fx upgrade", NULL, NULL, NULL, NULL, NULL }
};

/* The HTTP providers: what a person is shown, and the variable they set. */
static const struct
{
	AiProviderType  type;
	const gchar    *name;
	const gchar    *keys;
} HTTP_SPECS[] = {
	{ AI_PROVIDER_CLAUDE, "Claude API", "ANTHROPIC_API_KEY CLAUDE_API_KEY" },
	{ AI_PROVIDER_OPENAI, "OpenAI API", "OPENAI_API_KEY" },
	{ AI_PROVIDER_GEMINI, "Gemini API", "GEMINI_API_KEY" },
	{ AI_PROVIDER_GROK, "xAI API", "XAI_API_KEY GROK_API_KEY" },
	{ AI_PROVIDER_OLLAMA, "Ollama", "OLLAMA_API_KEY" },
	{ AI_PROVIDER_OPENAI_COMPATIBLE, "OpenAI-compatible server",
	  "OPENAI_COMPATIBLE_API_KEY" }
};

/**
 * AiProviderHealth:
 *
 * One answer.
 */
G_DEFINE_BOXED_TYPE(AiProviderHealth, ai_provider_health, ai_provider_health_ref,
                    ai_provider_health_unref)

GType
ai_health_state_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
	{
		static const GEnumValue values[] = {
			{ AI_HEALTH_UNKNOWN, "AI_HEALTH_UNKNOWN", "unknown" },
			{ AI_HEALTH_OK, "AI_HEALTH_OK", "ok" },
			{ AI_HEALTH_WARNING, "AI_HEALTH_WARNING", "warning" },
			{ AI_HEALTH_ERROR, "AI_HEALTH_ERROR", "error" },
			{ 0, NULL, NULL }
		};

		g_once_init_leave(&type, g_enum_register_static("AiHealthState", values));
	}

	return type;
}

/**
 * ai_health_state_to_string:
 * @state: an #AiHealthState
 *
 * Returns: (transfer none): `unknown`, `ok`, `warning` or `error`
 *
 * Since: 0.33.0
 */
const gchar *
ai_health_state_to_string(AiHealthState state)
{
	switch (state)
	{
		case AI_HEALTH_OK:      return "ok";
		case AI_HEALTH_WARNING: return "warning";
		case AI_HEALTH_ERROR:   return "error";
		case AI_HEALTH_UNKNOWN:
		default:                return "unknown";
	}
}

static void
health_clear(gpointer data)
{
	AiProviderHealth *self = data;

	g_free(self->provider);
	g_free(self->name);
	g_free(self->message);
	g_free(self->fix_command);
	g_free(self->executable);
	g_free(self->version);
	g_free(self->latest_version);
	g_free(self->account);
	g_free(self->login_command);
	g_free(self->api_key_source);
	g_free(self->endpoint);
}

/**
 * ai_provider_health_ref:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer full): @self
 *
 * Since: 0.33.0
 */
AiProviderHealth *
ai_provider_health_ref(AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return g_atomic_rc_box_acquire(self);
}

/**
 * ai_provider_health_unref:
 * @self: (transfer full): an #AiProviderHealth
 *
 * Since: 0.33.0
 */
void
ai_provider_health_unref(AiProviderHealth *self)
{
	g_return_if_fail(self != NULL);

	g_atomic_rc_box_release_full(self, health_clear);
}

/**
 * ai_provider_health_get_provider:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none): the provider's canonical name, as the factory takes it
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_provider(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->provider;
}

/**
 * ai_provider_health_get_name:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none): the name to show
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_name(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->name;
}

/**
 * ai_provider_health_get_state:
 * @self: an #AiProviderHealth
 *
 * Returns: the one-word answer
 *
 * Since: 0.33.0
 */
AiHealthState
ai_provider_health_get_state(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, AI_HEALTH_UNKNOWN);
	return self->state;
}

/**
 * ai_provider_health_get_message:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none): one or two sentences for a person: what is the
 *   matter, or that nothing is
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_message(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->message;
}

/**
 * ai_provider_health_get_fix_command:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the exact command that fixes
 *   what the message says, for a person to run.  ai-glib never runs it.
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_fix_command(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->fix_command;
}

/**
 * ai_provider_health_get_is_program:
 * @self: an #AiProviderHealth
 *
 * Returns: whether the provider is a program on this machine rather than an
 *   HTTP API
 *
 * Since: 0.33.0
 */
gboolean
ai_provider_health_get_is_program(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, FALSE);
	return self->is_program;
}

/**
 * ai_provider_health_get_installed:
 * @self: an #AiProviderHealth
 *
 * Returns: whether the program was found; %AI_TRI_UNSET for an HTTP API
 *
 * Since: 0.33.0
 */
AiTriState
ai_provider_health_get_installed(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, AI_TRI_UNSET);
	return self->installed;
}

/**
 * ai_provider_health_get_executable:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): where the program is
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_executable(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->executable;
}

/**
 * ai_provider_health_get_version:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the version the program or the
 *   server says it is
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_version(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->version;
}

/**
 * ai_provider_health_get_minimum_version:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the oldest version that can
 *   work, where that is known
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_minimum_version(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->minimum_version;
}

/**
 * ai_provider_health_get_checked_version:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the newest version ai-glib was
 *   checked against.  Another one is no fault.
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_checked_version(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->checked_version;
}

/**
 * ai_provider_health_get_latest_version:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the newest version the program
 *   itself has noted
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_latest_version(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->latest_version;
}

/**
 * ai_provider_health_get_update_available:
 * @self: an #AiProviderHealth
 *
 * Returns: whether the program has noted a newer version of itself.  Nobody
 *   is asked over the network, so this is %AI_TRI_UNSET for
 *   most.
 *
 * Since: 0.33.0
 */
AiTriState
ai_provider_health_get_update_available(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, AI_TRI_UNSET);
	return self->update_available;
}

/**
 * ai_provider_health_get_update_command:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the command that updates it
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_update_command(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->update_command;
}

/**
 * ai_provider_health_get_signed_in:
 * @self: an #AiProviderHealth
 *
 * Returns: whether the program has a login, by its own word;
 *   %AI_TRI_UNSET when it has no way to say
 *
 * Since: 0.33.0
 */
AiTriState
ai_provider_health_get_signed_in(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, AI_TRI_UNSET);
	return self->signed_in;
}

/**
 * ai_provider_health_get_account:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the account or the kind of login, as
 *   the program names it.  This may be an e-mail address: show it to the
 *   user, and to nobody else.
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_account(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->account;
}

/**
 * ai_provider_health_get_login_command:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the command that signs in
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_login_command(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->login_command;
}

/**
 * ai_provider_health_get_api_key_source:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): the variable that holds an API
 *   key, or `config`.  Never the key.
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_api_key_source(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->api_key_source;
}

/**
 * ai_provider_health_get_endpoint:
 * @self: an #AiProviderHealth
 *
 * Returns: (transfer none) (nullable): scheme, host and port of the API
 *
 * Since: 0.33.0
 */
const gchar *
ai_provider_health_get_endpoint(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->endpoint;
}

/**
 * ai_provider_health_get_reachable:
 * @self: an #AiProviderHealth
 *
 * Returns: whether a local server answered; %AI_TRI_UNSET for one
 *   that is not local
 *
 * Since: 0.33.0
 */
AiTriState
ai_provider_health_get_reachable(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, AI_TRI_UNSET);
	return self->reachable;
}

/**
 * ai_provider_health_get_checked_at:
 * @self: an #AiProviderHealth
 *
 * Returns: when this was found out, in seconds since the epoch
 *
 * Since: 0.33.0
 */
gint64
ai_provider_health_get_checked_at(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, 0);
	return self->checked_at;
}

/**
 * ai_provider_health_get_has_api_key:
 * @self: an #AiProviderHealth
 *
 * Returns: whether an API key is set.  It is not known whether it works.
 *
 * Since: 0.33.0
 */
gboolean
ai_provider_health_get_has_api_key(const AiProviderHealth *self)
{
	g_return_val_if_fail(self != NULL, FALSE);
	return self->api_key_source != NULL;
}

/* ── What the status commands say ────────────────────────────────── */

/*
 * A name out of a program's output, fit to show: one line, bounded.  An
 * account is the program's own text and may be anything.
 */
static gchar *
clean_label(const gchar *text)
{
	g_autofree gchar *line = NULL;
	gchar *end;

	if (text == NULL)
		return NULL;
	line = g_strndup(text, strcspn(text, "\r\n"));
	for (end = line; *end != '\0'; end++)
		if (g_ascii_iscntrl(*end))
			*end = ' ';
	g_strstrip(line);
	if (line[0] == '\0')
		return NULL;
	if (g_utf8_strlen(line, -1) > 80)
		return g_utf8_substring(line, 0, 80);

	return (gchar *)g_steal_pointer(&line);
}

/* `claude auth status --json`; exits 1 when signed out. */
static void
parse_claude_status(const AiProbeResult *result, AiProviderHealth *health)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *obj;

	if (!json_parser_load_from_data(parser, result->out, -1, NULL))
		return;
	obj = ai_json_root_object(parser);
	if (ai_json_get_node(obj, "loggedIn") == NULL)
		return;
	health->signed_in = ai_json_get_boolean(obj, "loggedIn", FALSE)
		? AI_TRI_TRUE : AI_TRI_FALSE;
	health->account = clean_label(ai_json_get_string(obj, "email",
		ai_json_get_string(obj, "authMethod", NULL)));
	if (health->signed_in == AI_TRI_FALSE)
		g_clear_pointer(&health->account, g_free);
}

/* @prefix's line in what was printed, past the prefix. */
static const gchar *
after_prefix(const AiProbeResult *result, const gchar *prefix)
{
	const gchar *at = strstr(result->out, prefix);

	if (at == NULL)
		at = strstr(result->err, prefix);

	return at != NULL ? at + strlen(prefix) : NULL;
}

/*
 * "Logged in using ChatGPT" or "Not logged in".  With an API key the line
 * goes on " - sk-...", part of the key: nothing past the dash is kept.
 */
static void
parse_codex_status(const AiProbeResult *result, AiProviderHealth *health)
{
	const gchar *how;

	if (after_prefix(result, "Not logged in") != NULL)
	{
		health->signed_in = AI_TRI_FALSE;
		return;
	}
	how = after_prefix(result, "Logged in using ");
	if (how != NULL)
	{
		const gchar *dash;
		g_autofree gchar *line = g_strndup(how, strcspn(how, "\r\n"));

		dash = strstr(line, " - ");
		if (dash != NULL)
			line[dash - line] = '\0';
		health->signed_in = AI_TRI_TRUE;
		health->account = clean_label(line);
	}
}

/*
 * The first line of `grok models`: "You are not authenticated.", "You are
 * using XAI_API_KEY." or "You are logged in with ...".
 */
static void
parse_grok_status(const AiProbeResult *result, AiProviderHealth *health)
{
	const gchar *how;

	if (after_prefix(result, "You are not ") != NULL)
	{
		health->signed_in = AI_TRI_FALSE;
		return;
	}
	how = after_prefix(result, "You are using ");
	if (how == NULL)
		how = after_prefix(result, "You are logged in with ");
	if (how == NULL)
		return;
	health->signed_in = AI_TRI_TRUE;
	health->account = clean_label(how);
	if (health->account != NULL && g_str_has_suffix(health->account, "."))
		health->account[strlen(health->account) - 1] = '\0';
}

/* `cursor-agent status`: whether it is authenticated, and the account. */
static void
parse_cursor_status(const AiProbeResult *result, AiProviderHealth *health)
{
	g_autofree gchar *text = g_ascii_strdown(result->out, -1);

	if (strstr(text, "not logged in") != NULL ||
	    strstr(text, "not authenticated") != NULL)
		health->signed_in = AI_TRI_FALSE;
	else if (strstr(text, "logged in as ") != NULL)
	{
		health->signed_in = AI_TRI_TRUE;
		health->account = clean_label(result->out +
			(strstr(text, "logged in as ") - text) + strlen("logged in as "));
	}
}

/*
 * Pi lists only the models it has a login or a key for -- on stderr, when
 * stdout is no terminal.
 */
static void
parse_pi_status(const AiProbeResult *result, AiProviderHealth *health)
{
	if (after_prefix(result, "No models available") != NULL)
		health->signed_in = AI_TRI_FALSE;
	else if (result->status == 0 &&
	         (g_str_has_prefix(result->out, "provider ") ||
	          after_prefix(result, "\nprovider ") != NULL ||
	          g_str_has_prefix(result->err, "provider ")))
		health->signed_in = AI_TRI_TRUE;
}

/*
 * `kiro-cli whoami --format json`.  The fields are not documented, so only
 * three things are read: success, an `email`, and an `account` that is null.
 */
static void
parse_kiro_status(const AiProbeResult *result, AiProviderHealth *health)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *line = NULL;
	const gchar *text = result->out;
	JsonObject *obj;

	while (g_ascii_isspace(*text))
		text++;
	/* Plain text may follow the object's line. */
	line = g_strndup(text, strcspn(text, "\n"));
	if (!json_parser_load_from_data(parser, line, -1, NULL))
		return;
	obj = ai_json_root_object(parser);
	if (obj == NULL)
		return;
	if (result->status == 0)
	{
		health->signed_in = AI_TRI_TRUE;
		health->account = clean_label(ai_json_get_string(obj, "email", NULL));
	}
	else if (strstr(line, "\"account\"") != NULL &&
	         ai_json_get_node(obj, "account") == NULL)
		health->signed_in = AI_TRI_FALSE;
}

/* `fx status --json`: `auth` names the credential, "missing" for none. */
static void
parse_fx_status(const AiProbeResult *result, AiProviderHealth *health)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *auth;

	if (!json_parser_load_from_data(parser, result->out, -1, NULL))
		return;
	auth = ai_json_get_string(ai_json_root_object(parser), "auth", NULL);
	if (auth == NULL || auth[0] == '\0')
		return;
	if (g_str_equal(auth, "missing"))
		health->signed_in = AI_TRI_FALSE;
	else
	{
		health->signed_in = AI_TRI_TRUE;
		health->account = clean_label(auth);
	}
}

/* ── The check ───────────────────────────────────────────────────── */

/* Copies of everything the worker needs; it never sees the client. */
typedef struct
{
	AiProviderHealth    *health;
	const HealthSpec    *spec;
	GSubprocessLauncher *launcher;
	GSubprocessLauncher *status_launcher;
	gchar               *explicit_path;
	gchar               *program;
	gchar               *tmux;          /* claude-tmux needs it too */
	gchar               *install;       /* a command, or a sentence */
	gchar               *login_hint;
	gchar               *update_file;
	gboolean             fetched;       /* npx or uvx stands in front of it */
	gchar               *url;           /* an HTTP provider's base URL */
	gboolean             probe_http;
	gboolean             probe_connect;
	guint                timeout_ms;
} HealthJob;

static void
health_job_free(gpointer data)
{
	HealthJob *job = data;

	g_clear_pointer(&job->health, ai_provider_health_unref);
	g_clear_object(&job->launcher);
	g_clear_object(&job->status_launcher);
	g_free(job->explicit_path);
	g_free(job->program);
	g_free(job->tmux);
	g_free(job->install);
	g_free(job->login_hint);
	g_free(job->update_file);
	g_free(job->url);
	g_free(job);
}

static void
say(
	AiProviderHealth *health,
	AiHealthState     state,
	const gchar      *fix,
	gchar            *message
){
	health->state = state;
	g_free(health->message);
	health->message = message;
	g_free(health->fix_command);
	health->fix_command = g_strdup(fix);
}

/* An install hint that is a command rather than a place to read. */
static gboolean
is_command(const gchar *hint)
{
	return hint != NULL && !g_str_has_prefix(hint, "See ") &&
	       !g_str_has_prefix(hint, "Download ");
}

static void
say_not_installed(HealthJob *job, const gchar *why)
{
	gboolean command = is_command(job->install);

	job->health->installed = AI_TRI_FALSE;
	say(job->health, AI_HEALTH_ERROR, command ? job->install : NULL,
	    job->install != NULL && !command
	    ? g_strdup_printf("%s is not installed: %s. %s.",
	                      job->health->name, why, job->install)
	    : g_strdup_printf("%s is not installed: %s.", job->health->name, why));
}

/*
 * Versions already asked for, by file.  A program is asked again when its
 * file is another one: size, inode or time differ.
 */
static GMutex version_lock;
static GHashTable *version_cache;

static gchar *
version_key(const gchar *path)
{
	GStatBuf info;

	if (g_stat(path, &info) != 0)
		return NULL;

	return g_strdup_printf("%s\n%" G_GUINT64_FORMAT "\n%" G_GUINT64_FORMAT
	                       "\n%" G_GINT64_FORMAT ".%ld", path,
	                       (guint64)info.st_ino, (guint64)info.st_size,
	                       (gint64)info.st_mtim.tv_sec,
	                       (glong)info.st_mtim.tv_nsec);
}

static gchar *
cached_version(const gchar *key)
{
	gchar *text = NULL;

	g_mutex_lock(&version_lock);
	if (version_cache != NULL && key != NULL)
		text = g_strdup(g_hash_table_lookup(version_cache, key));
	g_mutex_unlock(&version_lock);

	return text;
}

static void
cache_version(const gchar *key, const gchar *text)
{
	if (key == NULL)
		return;
	g_mutex_lock(&version_lock);
	if (version_cache == NULL)
		version_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                      g_free, g_free);
	/* A program updated for years in one process would pile up here. */
	if (g_hash_table_size(version_cache) >= 256)
		g_hash_table_remove_all(version_cache);
	g_hash_table_replace(version_cache, g_strdup(key), g_strdup(text));
	g_mutex_unlock(&version_lock);
}

/* FALSE when the program is no use, with that said, or on cancellation. */
static gboolean
ask_version(HealthJob *job, GCancellable *cancellable, GError **error)
{
	AiProviderHealth *health = job->health;
	g_auto(AiProbeResult) result = { 0 };
	g_autofree gchar *key = version_key(health->executable);
	g_autofree gchar *text = cached_version(key);
	g_autoptr(GError) local = NULL;
	const gchar *argv[] = { NULL, "--version", NULL };

	if (text == NULL)
	{
		argv[0] = health->executable;
		if (!ai_probe_run(job->launcher, argv, NULL, NULL, NULL,
		                  job->timeout_ms, cancellable, &result, &local))
		{
			if (g_cancellable_set_error_if_cancelled(cancellable, error))
				return FALSE;
			say(health, AI_HEALTH_ERROR, NULL,
			    g_strdup_printf("%s could not be started: %s.", health->name,
			                    local->message));
			return FALSE;
		}
		if (result.timed_out)
		{
			say(health, AI_HEALTH_WARNING, NULL,
			    g_strdup_printf("%s did not answer --version in %u seconds.",
			                    health->name, MAX(1, job->timeout_ms / 1000)));
			return FALSE;
		}
		if (result.status != 0)
		{
			g_autofree gchar *why = clean_label(
				result.err[0] != '\0' ? result.err : result.out);

			say(health, AI_HEALTH_ERROR, NULL,
			    g_strdup_printf("%s does not run: %s.", health->name,
			                    why != NULL ? why : "it printed nothing"));
			return FALSE;
		}
		/* Some print it on stderr. */
		text = g_strdup(result.out[0] != '\0' ? result.out : result.err);
		cache_version(key, text);
	}

	if (job->spec->version_prefix != NULL &&
	    !g_str_has_prefix(text, job->spec->version_prefix))
	{
		g_autofree gchar *why = g_strdup_printf(
			"%s is another program of the same name", health->executable);

		say_not_installed(job, why);
		return FALSE;
	}
	health->version = ai_probe_find_version(text);
	if (health->version == NULL)
	{
		say(health, AI_HEALTH_WARNING, NULL,
		    g_strdup_printf("%s answered --version with something that is not "
		                    "a version, so it may be another program.",
		                    health->executable));
		return FALSE;
	}

	return TRUE;
}

/* The newest version the program has written down, if it does that. */
static void
read_update(HealthJob *job)
{
	AiProviderHealth *health = job->health;
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GDateTime) when = NULL;
	g_autofree gchar *latest = NULL;
	JsonObject *obj;
	GStatBuf info;
	const gchar *at;

	if (job->update_file == NULL || health->version == NULL ||
	    g_stat(job->update_file, &info) != 0 || !S_ISREG(info.st_mode) ||
	    info.st_size > 65536)
		return;
	parser = json_parser_new();
	if (!json_parser_load_from_file(parser, job->update_file, NULL))
		return;
	obj = ai_json_root_object(parser);
	latest = ai_probe_find_version(
		ai_json_get_string(obj, job->spec->update_member, ""));
	if (latest == NULL)
		return;

	if (ai_probe_compare_versions(health->version, latest) < 0)
	{
		health->update_available = AI_TRI_TRUE;
		health->latest_version = g_steal_pointer(&latest);
		return;
	}
	/* "Nothing newer" goes stale; "something newer" does not. */
	at = ai_json_get_string(obj, job->spec->update_time, NULL);
	when = at != NULL ? g_date_time_new_from_iso8601(at, NULL) : NULL;
	if (when != NULL && g_date_time_to_unix(when) + HEALTH_UPDATE_FRESH_SECONDS >
	                    g_get_real_time() / G_USEC_PER_SEC)
	{
		health->update_available = AI_TRI_FALSE;
		health->latest_version = g_steal_pointer(&latest);
	}
}

/* FALSE on cancellation only: an unanswered question is unknown. */
static gboolean
ask_status(HealthJob *job, GCancellable *cancellable, GError **error)
{
	g_auto(AiProbeResult) result = { 0 };
	g_auto(GStrv) args = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	guint i;

	if (job->spec->status_args == NULL)
		return TRUE;
	args = g_strsplit(job->spec->status_args, " ", -1);
	argv = g_ptr_array_new();
	g_ptr_array_add(argv, job->health->executable);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, args[i]);
	g_ptr_array_add(argv, NULL);

	if (!ai_probe_run(job->status_launcher, (const gchar * const *)argv->pdata,
	                  NULL, NULL, NULL, job->timeout_ms, cancellable, &result, NULL))
		return !g_cancellable_set_error_if_cancelled(cancellable, error);
	if (!result.timed_out && !result.truncated)
		job->spec->parse_status(&result, job->health);

	return TRUE;
}

/* What all of it comes to, for a program that runs. */
static void
judge_program(HealthJob *job)
{
	AiProviderHealth *health = job->health;
	const gchar *login = health->login_command;
	g_autofree gchar *what = g_strdup_printf("%s %s", health->name, health->version);

	if (health->minimum_version != NULL &&
	    ai_probe_compare_versions(health->version, health->minimum_version) < 0)
	{
		say(health, AI_HEALTH_ERROR, health->update_command,
		    g_strdup_printf("%s is too old: %s or later is needed.", what,
		                    health->minimum_version));
		return;
	}
	if (health->signed_in == AI_TRI_FALSE && health->api_key_source == NULL)
	{
		say(health, AI_HEALTH_ERROR, login,
		    g_strdup_printf("%s is not signed in.%s%s", what,
		                    job->login_hint != NULL ? " " : "",
		                    job->login_hint != NULL ? job->login_hint : ""));
		return;
	}
	if (health->signed_in != AI_TRI_TRUE && health->api_key_source != NULL)
		say(health, AI_HEALTH_OK, NULL,
		    g_strdup_printf("%s is installed and %s is set.", what,
		                    health->api_key_source));
	else if (health->signed_in != AI_TRI_TRUE)
		say(health, AI_HEALTH_UNKNOWN, login,
		    job->spec->status_args != NULL
		    ? g_strdup_printf("%s is installed. It did not say whether it is "
		                      "signed in.", what)
		    : g_strdup_printf("%s is installed. It has no command that says "
		                      "whether it is signed in.", what));
	else
		say(health, AI_HEALTH_OK, NULL,
		    health->account != NULL
		    ? g_strdup_printf("%s is installed and signed in (%s).", what,
		                      health->account)
		    : g_strdup_printf("%s is installed and signed in.", what));

	if (health->update_available == AI_TRI_TRUE)
	{
		g_autofree gchar *before = g_steal_pointer(&health->message);

		health->message = g_strdup_printf("%s Version %s is available.", before,
		                                  health->latest_version);
		if (health->fix_command == NULL)
			health->fix_command = g_strdup(health->update_command);
	}
}

static gboolean
check_program(HealthJob *job, GCancellable *cancellable, GError **error)
{
	AiProviderHealth *health = job->health;

	if (job->explicit_path == NULL && job->program == NULL)
	{
		say(health, AI_HEALTH_ERROR, NULL,
		    g_strdup_printf("%s has no command: set its `command` property or "
		                    "AI_ACP_COMMAND.", health->name));
		return TRUE;
	}
	health->executable = ai_cli_client_executable_check(job->explicit_path,
		job->program, cancellable, NULL);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return FALSE;
	if (health->executable == NULL)
	{
		g_autofree gchar *why = job->explicit_path != NULL ||
		                        g_path_is_absolute(job->program)
			? g_strdup_printf("there is no program at %s",
			                  job->explicit_path != NULL ? job->explicit_path
			                                             : job->program)
			: g_strdup_printf("`%s` is not on PATH", job->program);

		say_not_installed(job, why);
		return TRUE;
	}
	if (job->fetched)
	{
		/* npx and uvx are there; whether the agent is, they do not say. */
		say(health, AI_HEALTH_UNKNOWN, is_command(job->install) ? job->install : NULL,
		    g_strdup_printf("%s is a package run with `%s`, which does not say "
		                    "whether it is installed.", health->name, job->program));
		return TRUE;
	}
	health->installed = AI_TRI_TRUE;

	if (job->tmux != NULL)
	{
		g_autofree gchar *tmux = g_find_program_in_path(job->tmux);

		if (tmux == NULL)
		{
			say(health, AI_HEALTH_ERROR, NULL,
			    g_strdup_printf("%s needs tmux, and `%s` was not found.",
			                    health->name, job->tmux));
			return TRUE;
		}
	}
	if (job->spec == NULL)
	{
		say(health, AI_HEALTH_UNKNOWN, health->login_command,
		    g_strdup_printf("%s was found. Nothing more is known about it "
		                    "before it is used.", health->name));
		return TRUE;
	}

	if (!ask_version(job, cancellable, error))
		return *error == NULL;
	read_update(job);
	if (!ask_status(job, cancellable, error))
		return FALSE;
	judge_program(job);

	return TRUE;
}

/* Whether anything listens at @url.  Nothing is sent. */
static gboolean
can_connect(const gchar *url, GCancellable *cancellable)
{
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GUri) uri = g_uri_parse(url, SOUP_HTTP_URI_FLAGS, NULL);

	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return FALSE;
	g_socket_client_set_timeout(client, HEALTH_CONNECT_SECONDS);
	g_socket_client_set_enable_proxy(client, FALSE);
	connection = g_socket_client_connect_to_host(client, g_uri_get_host(uri),
		(guint16)MAX(0, g_uri_get_port(uri)), cancellable, NULL);

	return connection != NULL;
}

/* Ollama's `GET /api/version`: {"version":"0.13.1"}.  Loads no model. */
static gboolean
ask_ollama(HealthJob *job, GCancellable *cancellable)
{
	g_autofree gchar *base = g_strdup(job->url);
	g_autofree gchar *url = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(GInputStream) stream = NULL;
	g_autoptr(JsonParser) parser = NULL;
	gchar buffer[4096];
	gsize got = 0;

	while (g_str_has_suffix(base, "/"))
		base[strlen(base) - 1] = '\0';
	url = g_strconcat(base, "/api/version", NULL);
	message = ai_http_message_new("GET", url, AI_HTTP_NO_CREDENTIALS);
	if (message == NULL)
		return FALSE;
	session = ai_http_session_new();
	g_object_set(session, "timeout", HEALTH_CONNECT_SECONDS, NULL);
	stream = soup_session_send(session, message, cancellable, NULL);
	if (stream == NULL)
		return FALSE;
	/* Whatever it answers, something answered. */
	if (!g_input_stream_read_all(stream, buffer, sizeof buffer, &got,
	                             cancellable, NULL))
		return TRUE;
	parser = json_parser_new();
	if (json_parser_load_from_data(parser, buffer, (gssize)got, NULL))
		job->health->version = clean_label(ai_json_get_string(
			ai_json_root_object(parser), "version", NULL));

	return TRUE;
}

static void
check_api(HealthJob *job, GCancellable *cancellable)
{
	AiProviderHealth *health = job->health;

	if (job->url == NULL)
	{
		say(health, AI_HEALTH_ERROR, NULL,
		    g_strdup_printf("No address is set for the %s: set "
		                    "OPENAI_COMPATIBLE_BASE_URL or its base_url.",
		                    health->name));
		return;
	}
	if (job->probe_http || job->probe_connect)
	{
		gboolean there = job->probe_http ? ask_ollama(job, cancellable)
		                                 : can_connect(job->url, cancellable);

		health->reachable = there ? AI_TRI_TRUE : AI_TRI_FALSE;
		if (there)
			say(health, AI_HEALTH_OK, NULL,
			    health->version != NULL
			    ? g_strdup_printf("%s %s answers at %s.", health->name,
			                      health->version, health->endpoint)
			    : g_strdup_printf("%s answers at %s.", health->name,
			                      health->endpoint));
		else
			say(health, AI_HEALTH_ERROR,
			    job->probe_http && ai_url_is_loopback(job->url)
			    ? "ollama serve" : NULL,
			    g_strdup_printf("Nothing answers at %s.", health->endpoint));
		return;
	}
	if (health->api_key_source != NULL)
		say(health, AI_HEALTH_OK, NULL,
		    g_strdup_printf("An API key is set for the %s (%s). It was not tried.",
		                    health->name, health->api_key_source));
	else if (g_str_equal(health->provider, "openai-compatible"))
		say(health, AI_HEALTH_UNKNOWN, NULL,
		    g_strdup_printf("The server at %s was not tried.", health->endpoint));
	else
		say(health, AI_HEALTH_ERROR, health->login_command,
		    g_strdup_printf("The %s has no API key.", health->name));
}

static void
health_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	HealthJob *job = data;
	GError *error = NULL;

	(void)source;

	if (!job->health->is_program)
		check_api(job, cancellable);
	else if (!check_program(job, cancellable, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	job->health->checked_at = g_get_real_time() / G_USEC_PER_SEC;
	g_task_return_pointer(task, g_steal_pointer(&job->health),
	                      (GDestroyNotify)ai_provider_health_unref);
}

/* The first of @keys that is set for the client, by name. */
static gchar *
find_key(AiCliClient *client, const gchar *keys)
{
	g_auto(GStrv) names = g_strsplit(keys != NULL ? keys : "", " ", -1);
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		const gchar *value = names[i][0] != '\0'
			? ai_cli_client_lookup_env(client, names[i]) : NULL;

		if (value != NULL && value[0] != '\0')
			return g_strdup(names[i]);
	}

	return NULL;
}

static GSubprocessLauncher *
probe_launcher(AiCliClient *client)
{
	GSubprocessLauncher *launcher = ai_cli_client_create_launcher(client,
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);

	/* No project here, so no project's settings, hooks or servers. */
	g_subprocess_launcher_set_cwd(launcher, "/");

	return launcher;
}

/* Reads a CLI client, on its own thread. */
static void
prepare_program(HealthJob *job, AiCliClient *client)
{
	AiProviderHealth *health = job->health;
	const HealthSpec *spec = NULL;
	g_autoptr(AiAcpPreset) preset = ai_acp_presets_lookup(health->provider);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(HEALTH_SPECS) && spec == NULL; i++)
		if (g_str_equal(HEALTH_SPECS[i].provider, health->provider))
			spec = &HEALTH_SPECS[i];

	health->is_program = TRUE;
	job->spec = spec;
	(void)ai_cli_client_executable_lookup(client, &job->explicit_path,
	                                      &job->program, NULL);
	job->launcher = probe_launcher(client);
	job->status_launcher = probe_launcher(client);

	if (spec != NULL)
	{
		health->name = g_strdup(spec->name);
		health->minimum_version = spec->minimum;
		health->checked_version = spec->checked;
		health->update_command = spec->update;
		health->login_command = g_strdup(spec->login);
		health->api_key_source = find_key(client, spec->keys);
		job->install = g_strdup(spec->install);
		if (spec->update_file != NULL)
		{
			const gchar *home = ai_cli_client_lookup_env(client, spec->home_env);
			g_autofree gchar *user = ai_cli_client_dup_home_internal(client);

			job->update_file = home != NULL && home[0] != '\0'
				? g_build_filename(home, spec->update_file, NULL)
				: g_build_filename(user, spec->home_dir, spec->update_file, NULL);
		}
		if (g_str_equal(spec->provider, "claude-tmux"))
			g_object_get(client, "tmux-path", &job->tmux, NULL);
		if (g_str_equal(spec->provider, "claude-tmux") &&
		    (job->tmux == NULL || job->tmux[0] == '\0'))
		{
			const gchar *path = g_getenv("TMUX_PATH");

			g_free(job->tmux);
			job->tmux = g_strdup(path != NULL && path[0] != '\0' ? path : "tmux");
		}
	}
	if (preset != NULL)
	{
		if (health->name == NULL)
			health->name = g_strdup(ai_acp_preset_get_name(preset));
		if (health->login_command == NULL)
			health->login_command = g_strdup(ai_acp_preset_get_auth_command(preset));
		if (job->install == NULL)
			job->install = g_strdup(ai_acp_preset_get_install_hint(preset));
		job->login_hint = g_strdup(ai_acp_preset_get_auth_hint(preset));
		job->fetched =
			ai_acp_preset_get_source(preset) == AI_ACP_PRESET_SOURCE_NPX ||
			ai_acp_preset_get_source(preset) == AI_ACP_PRESET_SOURCE_UVX;
	}
	if (health->name == NULL)
		health->name = g_strdup("The ACP agent");
}

/* scheme://host:port and no more: the rest may hold a user or a token. */
static gchar *
endpoint_label(const gchar *url)
{
	g_autoptr(GUri) uri = url != NULL
		? g_uri_parse(url, G_URI_FLAGS_HAS_PASSWORD, NULL) : NULL;

	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return NULL;

	return g_uri_join(G_URI_FLAGS_NONE, g_uri_get_scheme(uri), NULL,
	                  g_uri_get_host(uri), g_uri_get_port(uri), "", NULL, NULL);
}

static void
prepare_api(HealthJob *job, AiClient *client, AiProviderType type)
{
	AiProviderHealth *health = job->health;
	AiConfig *config = ai_client_get_config(client);
	const gchar *key = ai_config_get_api_key(config, type);
	guint i;

	job->url = g_strdup(ai_config_get_base_url(config, type));
	health->endpoint = endpoint_label(job->url);
	for (i = 0; i < G_N_ELEMENTS(HTTP_SPECS); i++)
	{
		g_auto(GStrv) names = NULL;
		guint j;

		if (HTTP_SPECS[i].type != type)
			continue;
		health->name = g_strdup(HTTP_SPECS[i].name);
		names = g_strsplit(HTTP_SPECS[i].keys, " ", -1);
		health->login_command = g_strdup_printf("export %s=...", names[0]);
		if (key == NULL || key[0] == '\0')
			continue;
		/* Name the variable when the key is what the variable holds. */
		for (j = 0; names[j] != NULL && health->api_key_source == NULL; j++)
			if (g_strcmp0(g_getenv(names[j]), key) == 0)
				health->api_key_source = g_strdup(names[j]);
		if (health->api_key_source == NULL)
			health->api_key_source = g_strdup("config");
	}
	if (health->name == NULL)
		health->name = g_strdup(health->provider);
	job->probe_http = type == AI_PROVIDER_OLLAMA && job->url != NULL;
	job->probe_connect = type == AI_PROVIDER_OPENAI_COMPATIBLE &&
	                     job->url != NULL && ai_url_is_loopback(job->url);
}

/**
 * ai_provider_health_check_async:
 * @provider: a provider, as the factory builds one
 * @timeout_ms: how long its program has for each answer; 0 for ten seconds
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the answer
 * @user_data: data for @callback
 *
 * Finds out whether @provider can be used.  The client given decides what
 * is meant: its executable, environment and account directory are the ones
 * that are looked at.
 *
 * A program is looked for, asked for its version (once for each file it is)
 * and, where it has a command that only reads, whether it is signed in.  A
 * local server is connected to.  No model is run, nothing is signed in to,
 * and no API key is sent anywhere.  It all happens on a worker thread.
 *
 * Since: 0.33.0
 */
void
ai_provider_health_check_async(
	GObject             *provider,
	guint                timeout_ms,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	HealthJob *job;

	g_return_if_fail(AI_IS_PROVIDER(provider));

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_provider_health_check_async);

	job = g_new0(HealthJob, 1);
	job->timeout_ms = timeout_ms != 0 ? timeout_ms : HEALTH_TIMEOUT_MS;
	job->health = g_atomic_rc_box_new0(AiProviderHealth);
	job->health->provider = ai_provider_factory_dup_name(provider);
	job->health->installed = AI_TRI_UNSET;
	job->health->update_available = AI_TRI_UNSET;
	job->health->signed_in = AI_TRI_UNSET;
	job->health->reachable = AI_TRI_UNSET;
	g_task_set_task_data(task, job, health_job_free);

	if (AI_IS_CLI_CLIENT(provider))
		prepare_program(job, AI_CLI_CLIENT(provider));
	else if (AI_IS_CLIENT(provider))
		prepare_api(job, AI_CLIENT(provider),
		            ai_provider_get_provider_type(AI_PROVIDER(provider)));
	else
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		                        "%s cannot be checked", G_OBJECT_TYPE_NAME(provider));
		return;
	}
	g_task_run_in_thread(task, health_thread);
}

/**
 * ai_provider_health_check_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * A provider that cannot be used is an answer and not an error.
 *
 * Returns: (transfer full) (nullable): the answer, or %NULL when the check
 *   was cancelled
 *
 * Since: 0.33.0
 */
AiProviderHealth *
ai_provider_health_check_finish(GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── The monitor ─────────────────────────────────────────────────── */

struct _AiProviderHealthMonitor
{
	GObject parent_instance;

	AiConfig   *config;
	guint       timeout_ms;
	GHashTable *providers;    /* name -> GObject set by the caller */
	GHashTable *answers;      /* name -> AiProviderHealth */
	GQueue      waiting;      /* GTask */
	guint       running;
};

/**
 * AiProviderHealthMonitor:
 *
 * Checks the providers and keeps the last answer of each.
 */
G_DEFINE_TYPE(AiProviderHealthMonitor, ai_provider_health_monitor, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_CONFIG,
	PROP_TIMEOUT_MS,
	PROP_CHECKING,
	N_PROPS
};

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static GParamSpec *properties[N_PROPS];
static guint signals[N_SIGNALS];

static void
ai_provider_health_monitor_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiProviderHealthMonitor *self = AI_PROVIDER_HEALTH_MONITOR(object);

	switch (prop_id)
	{
		case PROP_CONFIG:
			g_value_set_object(value, self->config);
			break;
		case PROP_TIMEOUT_MS:
			g_value_set_uint(value, self->timeout_ms);
			break;
		case PROP_CHECKING:
			g_value_set_boolean(value, self->running > 0);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_provider_health_monitor_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiProviderHealthMonitor *self = AI_PROVIDER_HEALTH_MONITOR(object);

	switch (prop_id)
	{
		case PROP_CONFIG:
			self->config = g_value_dup_object(value);
			break;
		case PROP_TIMEOUT_MS:
			self->timeout_ms = g_value_get_uint(value);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_provider_health_monitor_finalize(GObject *object)
{
	AiProviderHealthMonitor *self = AI_PROVIDER_HEALTH_MONITOR(object);

	/* A waiting check holds a reference, so there are none. */
	g_queue_clear(&self->waiting);
	g_clear_object(&self->config);
	g_hash_table_unref(self->providers);
	g_hash_table_unref(self->answers);

	G_OBJECT_CLASS(ai_provider_health_monitor_parent_class)->finalize(object);
}

static void
ai_provider_health_monitor_class_init(AiProviderHealthMonitorClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = ai_provider_health_monitor_get_property;
	object_class->set_property = ai_provider_health_monitor_set_property;
	object_class->finalize = ai_provider_health_monitor_finalize;

	/**
	 * AiProviderHealthMonitor:config:
	 *
	 * What the providers it builds for itself are configured with.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_CONFIG] = g_param_spec_object("config", "Config",
		"Configuration for the providers it builds", AI_TYPE_CONFIG,
		G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	/**
	 * AiProviderHealthMonitor:timeout-ms:
	 *
	 * How long a program has for each answer.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_TIMEOUT_MS] = g_param_spec_uint("timeout-ms", "Timeout",
		"How long a program has for each answer, in milliseconds",
		1, G_MAXUINT, HEALTH_TIMEOUT_MS,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiProviderHealthMonitor:checking:
	 *
	 * Whether a check is running.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_CHECKING] = g_param_spec_boolean("checking", "Checking",
		"Whether a check is running", FALSE,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiProviderHealthMonitor::changed:
	 * @self: the monitor
	 * @name: the provider's name
	 *
	 * A provider was checked; ai_provider_health_monitor_get() has the
	 * answer.  Emitted for each one as it arrives, before the whole of
	 * ai_provider_health_monitor_check_all_async() is done.
	 *
	 * Since: 0.33.0
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
ai_provider_health_monitor_init(AiProviderHealthMonitor *self)
{
	self->timeout_ms = HEALTH_TIMEOUT_MS;
	self->providers = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                        g_free, g_object_unref);
	self->answers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		(GDestroyNotify)ai_provider_health_unref);
	g_queue_init(&self->waiting);
}

/**
 * ai_provider_health_monitor_new:
 * @config: (nullable): configuration, or %NULL for the default
 *
 * Returns: (transfer full): a new #AiProviderHealthMonitor, which checks
 *   nothing until it is asked to
 *
 * Since: 0.33.0
 */
AiProviderHealthMonitor *
ai_provider_health_monitor_new(AiConfig *config)
{
	g_return_val_if_fail(config == NULL || AI_IS_CONFIG(config), NULL);

	return g_object_new(AI_TYPE_PROVIDER_HEALTH_MONITOR, "config", config, NULL);
}

/**
 * ai_provider_health_monitor_set_provider:
 * @self: an #AiProviderHealthMonitor
 * @name: a provider's canonical name
 * @provider: (nullable): the client to check for it, or %NULL to build one
 *
 * Checks this client when @name is checked: one with an account directory
 * or an executable of its own, say.
 *
 * Since: 0.33.0
 */
void
ai_provider_health_monitor_set_provider(
	AiProviderHealthMonitor *self,
	const gchar             *name,
	GObject                 *provider
){
	g_return_if_fail(AI_IS_PROVIDER_HEALTH_MONITOR(self));
	g_return_if_fail(name != NULL);
	g_return_if_fail(provider == NULL || AI_IS_PROVIDER(provider));

	if (provider == NULL)
		g_hash_table_remove(self->providers, name);
	else
		g_hash_table_replace(self->providers, g_strdup(name),
		                     g_object_ref(provider));
}

/**
 * ai_provider_health_monitor_get:
 * @self: an #AiProviderHealthMonitor
 * @name: a provider's canonical name
 *
 * Returns: (transfer full) (nullable): the last answer, or %NULL when @name
 *   was not checked yet
 *
 * Since: 0.33.0
 */
AiProviderHealth *
ai_provider_health_monitor_get(AiProviderHealthMonitor *self, const gchar *name)
{
	AiProviderHealth *health;

	g_return_val_if_fail(AI_IS_PROVIDER_HEALTH_MONITOR(self), NULL);
	g_return_val_if_fail(name != NULL, NULL);

	health = g_hash_table_lookup(self->answers, name);

	return health != NULL ? ai_provider_health_ref(health) : NULL;
}

/**
 * ai_provider_health_monitor_list:
 * @self: an #AiProviderHealthMonitor
 *
 * Returns: (transfer full) (element-type AiProviderHealth): the last answer
 *   for every provider checked so far, in the factory's order
 *
 * Since: 0.33.0
 */
GList *
ai_provider_health_monitor_list(AiProviderHealthMonitor *self)
{
	GList *names;
	GList *answers = NULL;
	GList *item;

	g_return_val_if_fail(AI_IS_PROVIDER_HEALTH_MONITOR(self), NULL);

	names = ai_provider_factory_list_names();
	for (item = names; item != NULL; item = item->next)
	{
		AiProviderHealth *health = g_hash_table_lookup(self->answers, item->data);

		if (health != NULL)
			answers = g_list_prepend(answers, ai_provider_health_ref(health));
	}
	g_list_free_full(names, g_free);

	return g_list_reverse(answers);
}

/**
 * ai_provider_health_monitor_is_checking:
 * @self: an #AiProviderHealthMonitor
 *
 * Returns: whether a check is running
 *
 * Since: 0.33.0
 */
gboolean
ai_provider_health_monitor_is_checking(AiProviderHealthMonitor *self)
{
	g_return_val_if_fail(AI_IS_PROVIDER_HEALTH_MONITOR(self), FALSE);

	return self->running > 0;
}

static void monitor_start_next(AiProviderHealthMonitor *self);

static void
on_monitor_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	AiProviderHealthMonitor *self = g_task_get_source_object(task);
	GError *error = NULL;
	AiProviderHealth *health = ai_provider_health_check_finish(result, &error);

	(void)source;

	self->running--;
	if (health != NULL)
	{
		const gchar *name = g_task_get_task_data(task);

		g_hash_table_replace(self->answers, g_strdup(name),
		                     ai_provider_health_ref(health));
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0, name);
	}
	monitor_start_next(self);
	if (self->running == 0)
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_CHECKING]);

	if (health == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, health, (GDestroyNotify)ai_provider_health_unref);
}

static void
monitor_start_next(AiProviderHealthMonitor *self)
{
	while (self->running < HEALTH_MAX_RUNNING && !g_queue_is_empty(&self->waiting))
	{
		GTask *task = g_queue_pop_head(&self->waiting);
		const gchar *name = g_task_get_task_data(task);
		GObject *set = g_hash_table_lookup(self->providers, name);
		g_autoptr(GObject) provider = NULL;
		GError *error = NULL;

		if (g_task_return_error_if_cancelled(task))
		{
			g_object_unref(task);
			continue;
		}
		provider = set != NULL ? g_object_ref(set)
			: ai_provider_factory_new_from_string(name, self->config, &error);
		if (provider == NULL)
		{
			g_task_return_error(task, error);
			g_object_unref(task);
			continue;
		}
		if (self->running++ == 0)
			g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_CHECKING]);
		ai_provider_health_check_async(provider, self->timeout_ms,
		                               g_task_get_cancellable(task),
		                               on_monitor_checked, task);
	}
}

/**
 * ai_provider_health_monitor_check_async:
 * @self: an #AiProviderHealthMonitor
 * @name: a provider's canonical name
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the answer
 * @user_data: data for @callback
 *
 * Checks one provider; see ai_provider_health_check_async().  At most four
 * are checked at once, and the others wait their turn.
 *
 * Since: 0.33.0
 */
void
ai_provider_health_monitor_check_async(
	AiProviderHealthMonitor *self,
	const gchar             *name,
	GCancellable            *cancellable,
	GAsyncReadyCallback      callback,
	gpointer                 user_data
){
	GTask *task;

	g_return_if_fail(AI_IS_PROVIDER_HEALTH_MONITOR(self));
	g_return_if_fail(name != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_provider_health_monitor_check_async);
	g_task_set_task_data(task, g_strdup(name), g_free);
	g_queue_push_tail(&self->waiting, task);
	monitor_start_next(self);
}

/**
 * ai_provider_health_monitor_check_finish:
 * @self: an #AiProviderHealthMonitor
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the answer, or %NULL when there is
 *   no such provider or the check was cancelled
 *
 * Since: 0.33.0
 */
AiProviderHealth *
ai_provider_health_monitor_check_finish(
	AiProviderHealthMonitor  *self,
	GAsyncResult             *result,
	GError                  **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_one_of_all(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	guint *left = g_task_get_task_data(task);
	g_autoptr(AiProviderHealth) health = NULL;
	g_autoptr(GError) error = NULL;

	health = ai_provider_health_monitor_check_finish(
		AI_PROVIDER_HEALTH_MONITOR(source), result, &error);
	if (error != NULL)
		g_debug("health: %s", error->message);
	if (--*left == 0)
		g_task_return_boolean(task, TRUE);
}

/**
 * ai_provider_health_monitor_check_all_async:
 * @self: an #AiProviderHealthMonitor
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when every provider was checked
 * @user_data: data for @callback
 *
 * Checks every provider the factory knows, presets included.  The generic
 * `acp` is one of them, and says that it needs a command.
 * #AiProviderHealthMonitor::changed brings each answer as it arrives.
 *
 * Since: 0.33.0
 */
void
ai_provider_health_monitor_check_all_async(
	AiProviderHealthMonitor *self,
	GCancellable            *cancellable,
	GAsyncReadyCallback      callback,
	gpointer                 user_data
){
	g_autoptr(GTask) task = NULL;
	GList *names;
	GList *item;
	guint *left;

	g_return_if_fail(AI_IS_PROVIDER_HEALTH_MONITOR(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_provider_health_monitor_check_all_async);
	names = ai_provider_factory_list_names();
	left = g_new(guint, 1);
	*left = g_list_length(names);
	g_task_set_task_data(task, left, g_free);
	for (item = names; item != NULL; item = item->next)
		ai_provider_health_monitor_check_async(self, item->data, cancellable,
		                                       on_one_of_all, g_object_ref(task));
	g_list_free_full(names, g_free);
}

/**
 * ai_provider_health_monitor_check_all_finish:
 * @self: an #AiProviderHealthMonitor
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type AiProviderHealth) (nullable): the
 *   answers, as ai_provider_health_monitor_list(), or %NULL when it was
 *   cancelled
 *
 * Since: 0.33.0
 */
GList *
ai_provider_health_monitor_check_all_finish(
	AiProviderHealthMonitor  *self,
	GAsyncResult             *result,
	GError                  **error
){
	g_return_val_if_fail(AI_IS_PROVIDER_HEALTH_MONITOR(self), NULL);
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return NULL;

	return ai_provider_health_monitor_list(self);
}
