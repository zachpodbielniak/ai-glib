/*
 * ai-acp-preset.c - Known agents that speak the Agent Client Protocol
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A preset is a command line with a name: AiAcpClient runs it unchanged.
 * AI_ACP_PRESETS below is the registration for the built-in ones; the
 * public registry's JSON becomes presets too, and nothing here installs or
 * starts what it names.  See docs/providers/acp-presets.org.
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <sys/utsname.h>
#include <json-glib/json-glib.h>

#include "providers/ai-acp-preset.h"
#include "core/ai-error.h"
#include "core/ai-http-redirect-private.h"
#include "core/ai-json-util.h"

/* Bounds on a registry document, which anybody may have written. */
#define REGISTRY_MAX_BYTES (4 * 1024 * 1024)
#define REGISTRY_MAX_AGENTS (2000)
#define REGISTRY_MAX_WORDS (64)
#define REGISTRY_MAX_TEXT (4096)
#define REGISTRY_TIMEOUT_SECONDS (30)

struct _AiAcpPreset
{
	gchar              *id;
	gchar              *name;
	gchar              *description;
	gchar             **aliases;
	gchar             **argv;
	gchar             **environment;    /* "NAME=value" */
	gchar              *model_flag;
	gchar              *effort_flag;
	gchar              *auth_hint;
	gchar              *auth_command;
	gchar              *docs_url;
	gchar              *install_hint;
	gchar              *quirks;
	gchar              *version;
	gchar              *license;
	AiAcpPresetSource   source;
};

typedef struct
{
	const gchar *id;
	const gchar *name;
	const gchar *aliases;      /* space-separated */
	const gchar *command;      /* split like a shell line */
	const gchar *environment;  /* space-separated NAME=value */
	const gchar *model_flag;
	const gchar *effort_flag;
	const gchar *auth_command;
	const gchar *auth_hint;
	const gchar *docs_url;
	const gchar *install_hint;
	const gchar *quirks;
} AcpPresetEntry;

/*
 * Each row was written from the page in docs_url on 2027-01-01.  None of
 * these programs is on the machine this was written on, so none of the rows
 * has been run against the real one.
 */
static const AcpPresetEntry AI_ACP_PRESETS[] = {
	{
		"copilot", "GitHub Copilot", "github-copilot github-copilot-cli",
		"copilot --acp --stdio", NULL, NULL, "--effort",
		"copilot login",
		"Sign in with `copilot login`, or set COPILOT_GITHUB_TOKEN. "
		"An existing GitHub CLI login is used too.",
		"https://docs.github.com/en/copilot/reference/copilot-cli-reference/acp-server",
		"npm install -g @github/copilot",
		"ACP support is a public preview. The effort is fixed when the "
		"server starts. The model is Copilot's own setting: there is no "
		"documented flag for it in ACP mode."
	},
	{
		"kiro", "Kiro", "kiro-cli",
		"kiro-cli acp", NULL, "--model", "--effort",
		"kiro-cli login",
		"Sign in with `kiro-cli login`, or set KIRO_API_KEY. "
		"A stored login wins over the key.",
		"https://kiro.dev/docs/cli/acp/",
		"See https://kiro.dev/docs/cli/",
		"A model or an effort keeps the server on Kiro's V2 engine: the V3 "
		"one refuses both flags and takes them from Kiro's settings."
	},
	{
		"muse-code", "Muse Code", "muse",
		"muse acp", "MUSE_EXPERIMENTAL_ACP=on", NULL, NULL,
		"muse",
		"Start `muse` once and sign in when it asks, store a key with "
		"`muse auth set`, or set META_API_KEY.",
		"https://dev.meta.ai/docs/muse-code",
		"See https://dev.meta.ai/docs/muse-code",
		"The ACP mode is experimental and is not in Meta's own "
		"documentation: the command and the variable are from Meta's entry "
		"in the ACP registry."
	},
	{
		"fx", "fx", NULL,
		"fx acp", NULL, "--model", "--effort",
		"fx login",
		"Sign in with `fx login`.",
		"https://fx.sh/docs/using-fx/acp",
		"See https://fx.sh/docs",
		"Vercel Labs' agent, experimental. Another program is called fx "
		"too, a JSON viewer: check `fx --version`. One session and one "
		"prompt at a time."
	}
};

/**
 * AiAcpPreset:
 *
 * One agent: its command line, how to install it and how to sign in.
 */
G_DEFINE_BOXED_TYPE(AiAcpPreset, ai_acp_preset, ai_acp_preset_ref,
                    ai_acp_preset_unref)

GType
ai_acp_preset_source_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
	{
		static const GEnumValue values[] = {
			{ AI_ACP_PRESET_SOURCE_BUILTIN, "AI_ACP_PRESET_SOURCE_BUILTIN", "builtin" },
			{ AI_ACP_PRESET_SOURCE_PROGRAM, "AI_ACP_PRESET_SOURCE_PROGRAM", "program" },
			{ AI_ACP_PRESET_SOURCE_BINARY, "AI_ACP_PRESET_SOURCE_BINARY", "binary" },
			{ AI_ACP_PRESET_SOURCE_NPX, "AI_ACP_PRESET_SOURCE_NPX", "npx" },
			{ AI_ACP_PRESET_SOURCE_UVX, "AI_ACP_PRESET_SOURCE_UVX", "uvx" },
			{ 0, NULL, NULL }
		};

		g_once_init_leave(&type,
			g_enum_register_static("AiAcpPresetSource", values));
	}

	return type;
}

static void
preset_clear(gpointer data)
{
	AiAcpPreset *self = data;

	g_free(self->id);
	g_free(self->name);
	g_free(self->description);
	g_strfreev(self->aliases);
	g_strfreev(self->argv);
	g_strfreev(self->environment);
	g_free(self->model_flag);
	g_free(self->effort_flag);
	g_free(self->auth_hint);
	g_free(self->auth_command);
	g_free(self->docs_url);
	g_free(self->install_hint);
	g_free(self->quirks);
	g_free(self->version);
	g_free(self->license);
}

/*
 * An id is a provider name: it is typed on a command line and stored in a
 * session file.
 */
static gboolean
id_is_valid(const gchar *id)
{
	gsize i;

	if (id == NULL || !g_ascii_isalnum(id[0]))
		return FALSE;
	for (i = 0; id[i] != '\0'; i++)
		if (!g_ascii_islower(id[i]) && !g_ascii_isdigit(id[i]) &&
		    id[i] != '-' && id[i] != '_' && id[i] != '.')
			return FALSE;

	return i <= 64;
}

/* One line of text a person may be shown. */
static gboolean
text_is_plain(const gchar *text)
{
	const gchar *at;

	if (text == NULL || strlen(text) > REGISTRY_MAX_TEXT ||
	    !g_utf8_validate(text, -1, NULL))
		return FALSE;
	for (at = text; *at != '\0'; at = g_utf8_next_char(at))
		if (g_unichar_iscntrl(g_utf8_get_char(at)))
			return FALSE;

	return TRUE;
}

static AiAcpPreset *
preset_alloc(const gchar *id, const gchar *name, AiAcpPresetSource source)
{
	AiAcpPreset *self = g_atomic_rc_box_new0(AiAcpPreset);

	self->id = g_strdup(id);
	self->name = g_strdup(name);
	self->source = source;

	return self;
}

/**
 * ai_acp_preset_new:
 * @id: the provider name it gets: lower case letters, digits, `-`, `_` and
 *   `.`, at most 64
 * @name: what a person is shown
 * @argv: (array zero-terminated=1): the agent's command line
 * @error: return location for a #GError
 *
 * Makes a preset for an agent of the caller's own.  It is not known to the
 * provider factory until ai_acp_presets_register() is called with it.
 *
 * Returns: (transfer full) (nullable): the preset, or %NULL on error
 *
 * Since: 0.33.0
 */
AiAcpPreset *
ai_acp_preset_new(
	const gchar         *id,
	const gchar         *name,
	const gchar * const *argv,
	GError             **error
){
	AiAcpPreset *self;

	if (!id_is_valid(id))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' is not a usable agent id", id != NULL ? id : "");
		return NULL;
	}
	if (!text_is_plain(name) || argv == NULL || argv[0] == NULL ||
	    argv[0][0] == '\0')
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "agent '%s' needs a name and a command", id);
		return NULL;
	}

	self = preset_alloc(id, name, AI_ACP_PRESET_SOURCE_PROGRAM);
	self->argv = g_strdupv((gchar **)argv);

	return self;
}

/**
 * ai_acp_preset_ref:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer full): @self
 *
 * Since: 0.33.0
 */
AiAcpPreset *
ai_acp_preset_ref(AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return g_atomic_rc_box_acquire(self);
}

/**
 * ai_acp_preset_unref:
 * @self: (transfer full): an #AiAcpPreset
 *
 * Since: 0.33.0
 */
void
ai_acp_preset_unref(AiAcpPreset *self)
{
	g_return_if_fail(self != NULL);

	g_atomic_rc_box_release_full(self, preset_clear);
}

/**
 * ai_acp_preset_get_id:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none): the provider name
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_id(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->id;
}

/**
 * ai_acp_preset_get_name:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none): the name to show
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_name(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->name;
}

/**
 * ai_acp_preset_get_description:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (nullable): what the registry says it is
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_description(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->description;
}

/**
 * ai_acp_preset_get_argv:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (array zero-terminated=1): the command line,
 *   without a model or an effort; see ai_acp_preset_dup_argv()
 *
 * Since: 0.33.0
 */
const gchar * const *
ai_acp_preset_get_argv(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return (const gchar * const *)self->argv;
}

/**
 * ai_acp_preset_get_environment:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): the
 *   variables the agent needs, as `NAME=value`
 *
 * Since: 0.33.0
 */
const gchar * const *
ai_acp_preset_get_environment(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return (const gchar * const *)self->environment;
}

/**
 * ai_acp_preset_get_auth_hint:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (nullable): how a person signs in, as sentences
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_auth_hint(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->auth_hint;
}

/**
 * ai_acp_preset_get_auth_command:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (nullable): the command a person runs to sign in.
 *   ai-glib never runs it.
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_auth_command(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->auth_command;
}

/**
 * ai_acp_preset_get_docs_url:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (nullable): the page that documents the agent
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_docs_url(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->docs_url;
}

/**
 * ai_acp_preset_get_install_hint:
 * @self: an #AiAcpPreset
 *
 * How a person installs the program.  For a registry archive this is its
 * address and, when the registry gives one, its SHA-256.  ai-glib downloads
 * and installs nothing.
 *
 * Returns: (transfer none) (nullable): a sentence or a command
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_install_hint(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->install_hint;
}

/**
 * ai_acp_preset_get_quirks:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (nullable): what is unusual about it, as
 *   sentences
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_quirks(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->quirks;
}

/**
 * ai_acp_preset_get_version:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (nullable): the version the registry lists
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_version(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->version;
}

/**
 * ai_acp_preset_get_license:
 * @self: an #AiAcpPreset
 *
 * Returns: (transfer none) (nullable): the licence the registry lists.
 *   Many of these agents are proprietary.
 *
 * Since: 0.33.0
 */
const gchar *
ai_acp_preset_get_license(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->license;
}

/**
 * ai_acp_preset_get_source:
 * @self: an #AiAcpPreset
 *
 * Returns: where the preset came from
 *
 * Since: 0.33.0
 */
AiAcpPresetSource
ai_acp_preset_get_source(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, AI_ACP_PRESET_SOURCE_BUILTIN);
	return self->source;
}

/**
 * ai_acp_preset_takes_model:
 * @self: an #AiAcpPreset
 *
 * Returns: whether the command line can name a model
 *
 * Since: 0.33.0
 */
gboolean
ai_acp_preset_takes_model(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, FALSE);
	return self->model_flag != NULL;
}

/**
 * ai_acp_preset_takes_effort:
 * @self: an #AiAcpPreset
 *
 * Returns: whether the command line can name a reasoning effort
 *
 * Since: 0.33.0
 */
gboolean
ai_acp_preset_takes_effort(const AiAcpPreset *self)
{
	g_return_val_if_fail(self != NULL, FALSE);
	return self->effort_flag != NULL;
}

/**
 * ai_acp_preset_dup_argv:
 * @self: an #AiAcpPreset
 * @model: (nullable): a model, or %NULL or `default` for the agent's own
 * @effort: (nullable): a reasoning effort, or %NULL for the agent's own
 *
 * The command line with the model and effort on it, where the agent takes
 * them; one it does not take is left out.
 *
 * Returns: (transfer full) (array zero-terminated=1): the command line
 *
 * Since: 0.33.0
 */
gchar **
ai_acp_preset_dup_argv(
	const AiAcpPreset *self,
	const gchar       *model,
	const gchar       *effort
){
	GPtrArray *argv;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	argv = g_ptr_array_new();
	for (i = 0; self->argv[i] != NULL; i++)
		g_ptr_array_add(argv, g_strdup(self->argv[i]));
	if (self->model_flag != NULL && model != NULL && model[0] != '\0' &&
	    !g_str_equal(model, AI_ACP_MODEL_DEFAULT))
	{
		g_ptr_array_add(argv, g_strdup(self->model_flag));
		g_ptr_array_add(argv, g_strdup(model));
	}
	if (self->effort_flag != NULL && effort != NULL && effort[0] != '\0')
	{
		g_ptr_array_add(argv, g_strdup(self->effort_flag));
		g_ptr_array_add(argv, g_strdup(effort));
	}
	g_ptr_array_add(argv, NULL);

	return (gchar **)g_ptr_array_free(argv, FALSE);
}

/**
 * ai_acp_preset_create_client:
 * @self: an #AiAcpPreset
 * @config: (nullable): configuration, or %NULL for the default
 * @model: (nullable): a model, as for ai_acp_preset_dup_argv()
 * @effort: (nullable): an effort, as for ai_acp_preset_dup_argv()
 *
 * Builds an #AiAcpClient that runs the agent.  ACP has no stable request
 * that chooses a model, so a model or effort is part of the command line:
 * to change one, build another client.  Nothing is started here.
 *
 * Returns: (transfer full): a new #AiAcpClient
 *
 * Since: 0.33.0
 */
AiAcpClient *
ai_acp_preset_create_client(
	AiAcpPreset *self,
	AiConfig    *config,
	const gchar *model,
	const gchar *effort
){
	g_autoptr(AiConfig) owned = NULL;
	g_auto(GStrv) argv = NULL;
	AiAcpClient *client;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	g_return_val_if_fail(config == NULL || AI_IS_CONFIG(config), NULL);

	if (config == NULL)
		config = owned = ai_config_new();

	client = ai_acp_client_new_with_config(config);
	argv = ai_acp_preset_dup_argv(self, model, effort);
	ai_acp_client_set_argv(client, (const gchar * const *)argv);
	for (i = 0; self->environment != NULL && self->environment[i] != NULL; i++)
	{
		const gchar *equals = strchr(self->environment[i], '=');
		g_autofree gchar *name =
			g_strndup(self->environment[i],
			          (gsize)(equals - self->environment[i]));

		ai_cli_client_set_env(AI_CLI_CLIENT(client), name, equals + 1);
	}

	return client;
}

/* ── The known presets ───────────────────────────────────────────── */

static GMutex presets_lock;
static GList *presets_builtin;      /* set once, in table order */
static GList *presets_registered;   /* in the order they were registered */

/* With presets_lock held. */
static void
presets_ensure(void)
{
	guint i;

	if (presets_builtin != NULL)
		return;

	for (i = G_N_ELEMENTS(AI_ACP_PRESETS); i > 0; i--)
	{
		const AcpPresetEntry *entry = &AI_ACP_PRESETS[i - 1];
		AiAcpPreset *preset = preset_alloc(entry->id, entry->name,
		                                   AI_ACP_PRESET_SOURCE_BUILTIN);

		preset->argv = g_strsplit(entry->command, " ", -1);
		if (entry->aliases != NULL)
			preset->aliases = g_strsplit(entry->aliases, " ", -1);
		if (entry->environment != NULL)
			preset->environment = g_strsplit(entry->environment, " ", -1);
		preset->model_flag = g_strdup(entry->model_flag);
		preset->effort_flag = g_strdup(entry->effort_flag);
		preset->auth_command = g_strdup(entry->auth_command);
		preset->auth_hint = g_strdup(entry->auth_hint);
		preset->docs_url = g_strdup(entry->docs_url);
		preset->install_hint = g_strdup(entry->install_hint);
		preset->quirks = g_strdup(entry->quirks);
		presets_builtin = g_list_prepend(presets_builtin, preset);
	}
}

static gboolean
preset_answers_to(const AiAcpPreset *preset, const gchar *name)
{
	guint i;

	if (g_ascii_strcasecmp(preset->id, name) == 0)
		return TRUE;
	for (i = 0; preset->aliases != NULL && preset->aliases[i] != NULL; i++)
		if (g_ascii_strcasecmp(preset->aliases[i], name) == 0)
			return TRUE;

	return FALSE;
}

/* With presets_lock held. */
static GList *
find_preset(GList *presets, const gchar *name)
{
	while (presets != NULL && !preset_answers_to(presets->data, name))
		presets = presets->next;

	return presets;
}

static gpointer
copy_preset(gconstpointer preset, gpointer data)
{
	(void)data;
	return ai_acp_preset_ref((AiAcpPreset *)preset);
}

/**
 * ai_acp_presets_list:
 *
 * Every known preset: the built-in ones, then the registered ones.
 *
 * Returns: (transfer full) (element-type AiAcpPreset): the presets
 *
 * Since: 0.33.0
 */
GList *
ai_acp_presets_list(void)
{
	GList *all;

	g_mutex_lock(&presets_lock);
	presets_ensure();
	all = g_list_concat(
		g_list_copy_deep(presets_builtin, copy_preset, NULL),
		g_list_copy_deep(presets_registered, copy_preset, NULL));
	g_mutex_unlock(&presets_lock);

	return all;
}

/**
 * ai_acp_presets_lookup:
 * @name: (nullable): an id or an alias, in any case
 *
 * Returns: (transfer full) (nullable): the preset, or %NULL when nothing
 *   has that name
 *
 * Since: 0.33.0
 */
AiAcpPreset *
ai_acp_presets_lookup(const gchar *name)
{
	AiAcpPreset *found = NULL;
	GList *item;

	if (name == NULL || name[0] == '\0')
		return NULL;

	g_mutex_lock(&presets_lock);
	presets_ensure();
	item = find_preset(presets_builtin, name);
	if (item == NULL)
		item = find_preset(presets_registered, name);
	if (item != NULL)
		found = ai_acp_preset_ref(item->data);
	g_mutex_unlock(&presets_lock);

	return found;
}

/* Whether @name already means a provider that is not a preset. */
static gboolean
is_provider_name(const gchar *name)
{
	return ai_provider_type_from_string(name) != AI_PROVIDER_CLAUDE ||
	       g_ascii_strcasecmp(name, "claude") == 0 ||
	       g_ascii_strcasecmp(name, "anthropic") == 0 ||
	       g_ascii_strcasecmp(name, "default") == 0;
}

/**
 * ai_acp_presets_register:
 * @preset: an #AiAcpPreset
 * @error: return location for a #GError
 *
 * Makes @preset a provider name in this process, for
 * ai_provider_factory_new_from_string() and everything built on it.  One
 * registered under the same id before is replaced.  A name that already
 * means a provider or a built-in preset is refused: a registry file must
 * not be able to change what `claude` or `copilot` runs.
 *
 * Returns: %TRUE when it was registered
 *
 * Since: 0.33.0
 */
gboolean
ai_acp_presets_register(AiAcpPreset *preset, GError **error)
{
	GList *item;
	gboolean taken;

	g_return_val_if_fail(preset != NULL, FALSE);

	g_mutex_lock(&presets_lock);
	presets_ensure();
	taken = is_provider_name(preset->id) ||
	        find_preset(presets_builtin, preset->id) != NULL;
	if (!taken)
	{
		item = find_preset(presets_registered, preset->id);
		if (item != NULL)
		{
			ai_acp_preset_unref(item->data);
			item->data = ai_acp_preset_ref(preset);
		}
		else
			presets_registered = g_list_append(presets_registered,
			                                   ai_acp_preset_ref(preset));
	}
	g_mutex_unlock(&presets_lock);

	if (taken)
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' is already the name of a provider", preset->id);

	return !taken;
}

/**
 * ai_acp_presets_unregister:
 * @id: the id of a registered preset
 *
 * Forgets a preset ai_acp_presets_register() added.  Built-in ones stay.
 *
 * Returns: %TRUE when there was one
 *
 * Since: 0.33.0
 */
gboolean
ai_acp_presets_unregister(const gchar *id)
{
	GList *item;

	g_return_val_if_fail(id != NULL, FALSE);

	g_mutex_lock(&presets_lock);
	item = find_preset(presets_registered, id);
	if (item != NULL)
	{
		ai_acp_preset_unref(item->data);
		presets_registered = g_list_delete_link(presets_registered, item);
	}
	g_mutex_unlock(&presets_lock);

	return item != NULL;
}

/* ── The public registry ─────────────────────────────────────────── */

/*
 * The registry's key for this machine.  NULL on anything it has no key for.
 * A musl system needs the -musl build and may not fall back to the other.
 */
static gchar *
registry_platform(void)
{
	struct utsname machine;
	const gchar *cpu;
	gboolean musl;

	if (uname(&machine) != 0 || strcmp(machine.sysname, "Linux") != 0)
		return NULL;
	if (strcmp(machine.machine, "x86_64") == 0)
		cpu = "x86_64";
	else if (strcmp(machine.machine, "aarch64") == 0)
		cpu = "aarch64";
	else
		return NULL;
#if defined(__GLIBC__)
	musl = FALSE;
#else
	musl = TRUE;
#endif

	return g_strdup_printf("linux-%s%s", cpu, musl ? "-musl" : "");
}

/* Appends the "args" of @from.  FALSE when one is not a usable word. */
static gboolean
append_words(GPtrArray *argv, JsonObject *from)
{
	JsonArray *args = ai_json_get_array(from, "args");
	guint n = args != NULL ? json_array_get_length(args) : 0;
	guint i;

	if (n > REGISTRY_MAX_WORDS)
		return FALSE;
	for (i = 0; i < n; i++)
	{
		const gchar *word = ai_json_array_get_string(args, i, NULL);

		if (word == NULL || strlen(word) > REGISTRY_MAX_TEXT)
			return FALSE;
		g_ptr_array_add(argv, g_strdup(word));
	}

	return TRUE;
}

/* A variable name that is one: POSIX's letters, digits and underscores. */
static gboolean
env_name_is_valid(const gchar *name)
{
	gsize i;

	if (g_ascii_isdigit(name[0]))
		return FALSE;
	for (i = 0; name[i] != '\0'; i++)
		if (!g_ascii_isalnum(name[i]) && name[i] != '_')
			return FALSE;

	return i > 0;
}

/* The "env" of @from as NAME=value, or NULL with @ok FALSE. */
static gchar **
read_environment(JsonObject *from, gboolean *ok)
{
	JsonObject *env = ai_json_get_object(from, "env");
	GPtrArray *words;
	JsonObjectIter iter;
	const gchar *name;
	JsonNode *value;

	*ok = TRUE;
	if (env == NULL || json_object_get_size(env) == 0)
		return NULL;
	if (json_object_get_size(env) > REGISTRY_MAX_WORDS)
	{
		*ok = FALSE;
		return NULL;
	}

	words = g_ptr_array_new_with_free_func(g_free);
	json_object_iter_init_ordered(&iter, env);
	while (json_object_iter_next_ordered(&iter, &name, &value))
	{
		const gchar *text = ai_json_get_string(env, name, NULL);

		if (text == NULL || !env_name_is_valid(name))
		{
			g_ptr_array_unref(words);
			*ok = FALSE;
			return NULL;
		}
		g_ptr_array_add(words, g_strconcat(name, "=", text, NULL));
	}
	g_ptr_array_add(words, NULL);

	return (gchar **)g_ptr_array_free(words, FALSE);
}

/*
 * An npm or Python package.  npx and uvx fetch what they do not have and run
 * it, which would be an install nobody asked for, so both are told not to:
 * `npx --no` refuses a package that is not installed (npm may still ask its
 * server about the version) and `uvx --offline` uses only what is cached.
 */
static gboolean
read_package(
	AiAcpPreset *preset,
	GPtrArray   *argv,
	JsonObject  *from,
	gboolean     npm
){
	const gchar *package = ai_json_get_string(from, "package", NULL);

	if (!text_is_plain(package) || package[0] == '\0' || package[0] == '-')
		return FALSE;

	g_ptr_array_add(argv, g_strdup(npm ? "npx" : "uvx"));
	g_ptr_array_add(argv, g_strdup(npm ? "--no" : "--offline"));
	if (npm)
		g_ptr_array_add(argv, g_strdup("--"));
	g_ptr_array_add(argv, g_strdup(package));
	preset->source = npm ? AI_ACP_PRESET_SOURCE_NPX : AI_ACP_PRESET_SOURCE_UVX;
	preset->install_hint = g_strdup_printf(npm ? "npm install -g %s"
	                                           : "uv tool install %s", package);

	return TRUE;
}

/*
 * An archive: @cmd is a path inside it ("./muse"), which means nothing
 * before somebody unpacks it.  The program is looked for on PATH under its
 * own name, so a person who installed it has it found.
 */
static gboolean
read_binary(AiAcpPreset *preset, GPtrArray *argv, JsonObject *from)
{
	const gchar *cmd = ai_json_get_string(from, "cmd", NULL);
	const gchar *archive = ai_json_get_string(from, "archive", NULL);
	const gchar *sum = ai_json_get_string(from, "sha256", NULL);
	g_autofree gchar *name = NULL;

	if (!text_is_plain(cmd) || cmd[0] == '\0' || !text_is_plain(archive) ||
	    !g_str_has_prefix(archive, "https://"))
		return FALSE;
	name = g_path_get_basename(cmd);
	if (!g_ascii_isalnum(name[0]))
		return FALSE;

	g_ptr_array_add(argv, g_steal_pointer(&name));
	preset->source = AI_ACP_PRESET_SOURCE_BINARY;
	preset->install_hint = text_is_plain(sum) && strlen(sum) == 64
		? g_strdup_printf("Download %s (SHA-256 %s)", archive, sum)
		: g_strdup_printf("Download %s", archive);

	return TRUE;
}

static gchar *
plain_text(JsonObject *obj, const gchar *member)
{
	const gchar *text = ai_json_get_string(obj, member, NULL);

	return text_is_plain(text) && text[0] != '\0' ? g_strdup(text) : NULL;
}

/* One agent, or NULL when it cannot run here or is not well formed. */
static AiAcpPreset *
registry_agent(JsonObject *agent, const gchar *platform)
{
	JsonObject *distribution = ai_json_get_object(agent, "distribution");
	JsonObject *npx = ai_json_get_object(distribution, "npx");
	JsonObject *uvx = ai_json_get_object(distribution, "uvx");
	JsonObject *binary = platform == NULL ? NULL :
		ai_json_get_object(ai_json_get_object(distribution, "binary"), platform);
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(AiAcpPreset) preset = NULL;
	const gchar *id = ai_json_get_string(agent, "id", NULL);
	g_autofree gchar *name = plain_text(agent, "name");
	JsonObject *from;
	gboolean ok;

	if (!id_is_valid(id) || name == NULL)
		return NULL;

	preset = preset_alloc(id, name, AI_ACP_PRESET_SOURCE_BINARY);
	from = binary != NULL ? binary : npx != NULL ? npx : uvx;
	if (from == NULL)
		return NULL;
	ok = from == binary ? read_binary(preset, argv, from)
	                    : read_package(preset, argv, from, from == npx);
	if (!ok || !append_words(argv, from))
		return NULL;
	preset->environment = read_environment(from, &ok);
	if (!ok)
		return NULL;

	g_ptr_array_add(argv, NULL);
	preset->argv = (gchar **)g_ptr_array_free(g_steal_pointer(&argv), FALSE);
	preset->description = plain_text(agent, "description");
	preset->version = plain_text(agent, "version");
	preset->license = plain_text(agent, "license");
	preset->docs_url = plain_text(agent, "website");
	if (preset->docs_url == NULL)
		preset->docs_url = plain_text(agent, "repository");

	return (AiAcpPreset *)g_steal_pointer(&preset);
}

static void
free_presets(gpointer data)
{
	g_list_free_full(data, (GDestroyNotify)ai_acp_preset_unref);
}

/**
 * ai_acp_registry_parse:
 * @json: a registry document
 * @length: its length in bytes, or -1 when it is NUL-terminated
 * @error: return location for a #GError
 *
 * Reads the public ACP registry's JSON
 * (github.com/agentclientprotocol/registry, FORMAT.md) into presets.  An
 * agent with no build for this machine, or whose entry is malformed, is
 * left out and costs the others nothing.
 *
 * Nothing is downloaded, installed or started, and nothing is registered:
 * a host shows the list, and registers the one a person picked.  The
 * command of a packaged agent refuses to fetch the package, so using one
 * before installing it is an error and not an installation.
 *
 * Returns: (transfer full) (element-type AiAcpPreset) (nullable): the
 *   presets in the registry's order, or %NULL on error (an empty registry
 *   is %NULL with no error set)
 *
 * Since: 0.33.0
 */
GList *
ai_acp_registry_parse(const gchar *json, gssize length, GError **error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *platform = registry_platform();
	g_autoptr(GError) local = NULL;
	JsonArray *agents;
	GList *presets = NULL;
	guint n;
	guint i;

	g_return_val_if_fail(json != NULL, NULL);

	if (length < 0)
		length = (gssize)strlen(json);
	if (length > REGISTRY_MAX_BYTES)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		            "the ACP registry is larger than %d bytes",
		            REGISTRY_MAX_BYTES);
		return NULL;
	}
	if (!json_parser_load_from_data(parser, json, length, &local))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		            "the ACP registry is not JSON: %s", local->message);
		return NULL;
	}
	agents = ai_json_get_array(ai_json_root_object(parser), "agents");
	if (agents == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                    "the ACP registry has no list of agents");
		return NULL;
	}

	n = MIN(json_array_get_length(agents), REGISTRY_MAX_AGENTS);
	for (i = 0; i < n; i++)
	{
		AiAcpPreset *preset =
			registry_agent(ai_json_array_get_object(agents, i), platform);

		if (preset != NULL)
			presets = g_list_prepend(presets, preset);
		else
			g_debug("acp registry: entry %u is not usable here", i);
	}

	return g_list_reverse(presets);
}

/*
 * Reads at most the bound.  Measured as it is read: a length header or a
 * stat() is the other side's word for it.
 */
static gchar *
read_registry(
	GInputStream  *stream,
	gsize         *length,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GString) text = g_string_new(NULL);
	gchar buffer[16384];

	for (;;)
	{
		gssize got = g_input_stream_read(stream, buffer, sizeof buffer,
		                                 cancellable, error);

		if (got < 0)
			return NULL;
		if (got == 0)
			break;
		g_string_append_len(text, buffer, got);
		if (text->len > REGISTRY_MAX_BYTES)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
			            "the ACP registry is larger than %d bytes",
			            REGISTRY_MAX_BYTES);
			return NULL;
		}
	}
	*length = text->len;

	return g_string_free(g_steal_pointer(&text), FALSE);
}

static void
return_registry(GTask *task, GInputStream *stream, GCancellable *cancellable)
{
	g_autofree gchar *text = NULL;
	GError *error = NULL;
	GList *presets = NULL;
	gsize length = 0;

	text = read_registry(stream, &length, cancellable, &error);
	if (text != NULL)
		presets = ai_acp_registry_parse(text, (gssize)length, &error);
	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, presets, free_presets);
}

static void
load_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GFile *file = data;
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(GFileInputStream) stream = NULL;
	GError *error = NULL;

	(void)source;

	/* A fifo or a device would block here, or never end. */
	info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
	                         G_FILE_QUERY_INFO_NONE, cancellable, &error);
	if (info != NULL && g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
		g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE,
		                    "the ACP registry is not a regular file");
	if (error == NULL)
		stream = g_file_read(file, cancellable, &error);
	if (stream == NULL)
		g_task_return_error(task, error);
	else
		return_registry(task, G_INPUT_STREAM(stream), cancellable);
}

/**
 * ai_acp_registry_load_async:
 * @file: the registry document
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it has been read
 * @user_data: data for @callback
 *
 * Reads a registry document from a file, on a worker thread.  See
 * ai_acp_registry_parse().
 *
 * Since: 0.33.0
 */
void
ai_acp_registry_load_async(
	GFile               *file,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(G_IS_FILE(file));

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_acp_registry_load_async);
	g_task_set_task_data(task, g_object_ref(file), g_object_unref);
	g_task_run_in_thread(task, load_thread);
}

/**
 * ai_acp_registry_load_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type AiAcpPreset) (nullable): the
 *   presets; see ai_acp_registry_parse()
 *
 * Since: 0.33.0
 */
GList *
ai_acp_registry_load_finish(GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
fetch_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_autoptr(SoupMessage) message =
		ai_http_message_new("GET", data, AI_HTTP_PUBLIC_URL);
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(GInputStream) stream = NULL;
	GError *error = NULL;

	(void)source;

	if (message == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                        "'%s' is not a URL", (const gchar *)data);
		return;
	}
	session = ai_http_session_new();
	g_object_set(session, "timeout", REGISTRY_TIMEOUT_SECONDS, NULL);
	stream = soup_session_send(session, message, cancellable, &error);
	if (stream == NULL)
		g_task_return_error(task, error);
	else if (soup_message_get_status(message) != SOUP_STATUS_OK)
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                        "the ACP registry answered HTTP %u",
		                        soup_message_get_status(message));
	else
		return_registry(task, stream, cancellable);
}

/**
 * ai_acp_registry_fetch_async:
 * @url: (nullable): where the registry is, or %NULL for
 *   `$AI_ACP_REGISTRY`, else %AI_ACP_REGISTRY_URL
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it has been read
 * @user_data: data for @callback
 *
 * Fetches a registry document over HTTP, on a worker thread.  Call it when
 * a person asks for the list; nothing in ai-glib calls it by itself.  See
 * ai_acp_registry_parse().
 *
 * Since: 0.33.0
 */
void
ai_acp_registry_fetch_async(
	const gchar         *url,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);

	if (url == NULL)
		url = g_getenv("AI_ACP_REGISTRY");
	g_task_set_source_tag(task, ai_acp_registry_fetch_async);
	g_task_set_task_data(task,
		g_strdup(url != NULL ? url : AI_ACP_REGISTRY_URL), g_free);
	g_task_run_in_thread(task, fetch_thread);
}

/**
 * ai_acp_registry_fetch_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type AiAcpPreset) (nullable): the
 *   presets; see ai_acp_registry_parse()
 *
 * Since: 0.33.0
 */
GList *
ai_acp_registry_fetch_finish(GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── The ones a person chose ─────────────────────────────────────── */

/* One writer at a time in this process; between processes the last wins. */
static GMutex kept_lock;

static gchar *
kept_path(void)
{
	return g_build_filename(g_get_user_config_dir(), "ai-glib", "acp-agents.json", NULL);
}

static gchar **
read_words(JsonObject *from, const gchar *member)
{
	JsonArray *array = ai_json_get_array(from, member);
	guint n = array != NULL ? json_array_get_length(array) : 0;
	GPtrArray *words;
	guint i;

	if (n == 0 || n > REGISTRY_MAX_WORDS)
		return NULL;
	words = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < n; i++)
	{
		const gchar *word = ai_json_array_get_string(array, i, NULL);

		if (word == NULL || strlen(word) > REGISTRY_MAX_TEXT)
		{
			g_ptr_array_unref(words);
			return NULL;
		}
		g_ptr_array_add(words, g_strdup(word));
	}
	g_ptr_array_add(words, NULL);

	return (gchar **)g_ptr_array_free(words, FALSE);
}

/* The commands as they were shown and agreed to, word by word. */
static AiAcpPreset *
kept_agent(JsonObject *agent)
{
	g_auto(GStrv) argv = read_words(agent, "command");
	const gchar *source = ai_json_get_string(agent, "source", "");
	AiAcpPreset *preset;
	gboolean ok;

	preset = ai_acp_preset_new(ai_json_get_string(agent, "id", NULL),
	                           ai_json_get_string(agent, "name", NULL),
	                           (const gchar * const *)argv, NULL);
	if (preset == NULL)
		return NULL;
	preset->environment = read_environment(agent, &ok);
	if (!ok)
	{
		ai_acp_preset_unref(preset);
		return NULL;
	}
	preset->source = g_str_equal(source, "npx") ? AI_ACP_PRESET_SOURCE_NPX
		: g_str_equal(source, "uvx") ? AI_ACP_PRESET_SOURCE_UVX
		: g_str_equal(source, "binary") ? AI_ACP_PRESET_SOURCE_BINARY : AI_ACP_PRESET_SOURCE_PROGRAM;
	preset->description = plain_text(agent, "description");
	preset->version = plain_text(agent, "version");
	preset->license = plain_text(agent, "license");
	preset->docs_url = plain_text(agent, "website");
	preset->install_hint = plain_text(agent, "install");

	return preset;
}

/* What the file has; an empty list for none.  A file that cannot be read is
 * an error, so that it is not written over. */
static gboolean
kept_read(GList **out_presets, GError **error)
{
	g_autofree gchar *path = kept_path();
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(GFileInputStream) stream = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) local = NULL;
	g_autofree gchar *text = NULL;
	JsonArray *agents;
	gsize length = 0;
	guint i;

	*out_presets = NULL;
	info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, NULL, &local);
	if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
		return TRUE;
	if (info != NULL && g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
		g_set_error(&local, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE, "%s is not a regular file", path);
	stream = local == NULL ? g_file_read(file, NULL, &local) : NULL;
	text = stream != NULL ? read_registry(G_INPUT_STREAM(stream), &length, NULL, &local) : NULL;
	if (text != NULL && json_parser_load_from_data(parser, text, (gssize)length, &local) &&
	    ai_json_get_array(ai_json_root_object(parser), "agents") == NULL)
		g_set_error(&local, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "there is no list of agents in it");
	if (local != NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "%s: %s", path, local->message);
		return FALSE;
	}
	agents = ai_json_get_array(ai_json_root_object(parser), "agents");
	for (i = 0; i < MIN(json_array_get_length(agents), REGISTRY_MAX_AGENTS); i++)
	{
		AiAcpPreset *preset = kept_agent(ai_json_array_get_object(agents, i));

		if (preset != NULL)
			*out_presets = g_list_append(*out_presets, preset);
		else
			g_debug("%s: entry %u is not usable", path, i);
	}

	return TRUE;
}

static void
add_text(JsonBuilder *builder, const gchar *member, const gchar *text)
{
	if (text == NULL)
		return;
	json_builder_set_member_name(builder, member);
	json_builder_add_string_value(builder, text);
}

static gboolean
kept_write(GList *presets, GError **error)
{
	static const gchar *const sources[] = { "builtin", "program", "binary", "npx", "uvx" };
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *path = kept_path();
	g_autofree gchar *parent = g_path_get_dirname(path);
	g_autofree gchar *text = NULL;
	GList *item;
	guint i;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agents");
	json_builder_begin_array(builder);
	for (item = presets; item != NULL; item = item->next)
	{
		const AiAcpPreset *preset = item->data;

		json_builder_begin_object(builder);
		add_text(builder, "id", preset->id);
		add_text(builder, "name", preset->name);
		json_builder_set_member_name(builder, "command");
		json_builder_begin_array(builder);
		for (i = 0; preset->argv[i] != NULL; i++)
			json_builder_add_string_value(builder, preset->argv[i]);
		json_builder_end_array(builder);
		if (preset->environment != NULL)
		{
			json_builder_set_member_name(builder, "env");
			json_builder_begin_object(builder);
			for (i = 0; preset->environment[i] != NULL; i++)
			{
				const gchar *value = strchr(preset->environment[i], '=');
				g_autofree gchar *name = g_strndup(preset->environment[i], (gsize)(value - preset->environment[i]));

				add_text(builder, name, value + 1);
			}
			json_builder_end_object(builder);
		}
		add_text(builder, "source", sources[MIN((guint)preset->source, G_N_ELEMENTS(sources) - 1)]);
		add_text(builder, "description", preset->description);
		add_text(builder, "version", preset->version);
		add_text(builder, "license", preset->license);
		add_text(builder, "website", preset->docs_url);
		add_text(builder, "install", preset->install_hint);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_pretty(generator, TRUE);
	json_generator_set_root(generator, root);
	text = json_generator_to_data(generator, NULL);
	if (g_mkdir_with_parents(parent, 0700) != 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot create %s", parent);
		return FALSE;
	}

	return g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

/**
 * ai_acp_presets_load_kept:
 * @error: return location for a #GError
 *
 * Registers the agents a person chose with ai_acp_presets_keep(), from
 * `acp-agents.json` beside `config.yaml`. A program that lets people choose
 * agents calls it once at its start, so that a saved conversation of one
 * finds it again. An entry that makes no sense, or has the name of a
 * provider, costs only itself. Blocks.
 *
 * Returns: %FALSE when there is a file and it cannot be read
 *
 * Since: 0.33.0
 */
gboolean
ai_acp_presets_load_kept(GError **error)
{
	GList *presets = NULL;
	GList *item;
	gboolean ok;

	g_mutex_lock(&kept_lock);
	ok = kept_read(&presets, error);
	g_mutex_unlock(&kept_lock);
	for (item = presets; item != NULL; item = item->next)
	{
		g_autoptr(GError) refused = NULL;

		if (!ai_acp_presets_register(item->data, &refused))
			g_debug("acp-agents.json: %s", refused->message);
	}
	free_presets(presets);

	return ok;
}

/* The file without @id, and with @preset when that is not NULL. */
static gboolean
kept_change(const gchar *id, AiAcpPreset *preset, GError **error)
{
	GList *presets = NULL;
	GList *item;
	gboolean ok;

	g_mutex_lock(&kept_lock);
	ok = kept_read(&presets, error);
	item = ok ? find_preset(presets, id) : NULL;
	if (item != NULL)
	{
		ai_acp_preset_unref(item->data);
		presets = g_list_delete_link(presets, item);
	}
	if (ok && preset != NULL)
		presets = g_list_append(presets, ai_acp_preset_ref(preset));
	ok = ok && kept_write(presets, error);
	g_mutex_unlock(&kept_lock);
	free_presets(presets);

	return ok;
}

/**
 * ai_acp_presets_keep:
 * @preset: an agent a person chose, after seeing its command
 * @error: return location for a #GError
 *
 * ai_acp_presets_register(), and for the next start as well: the command is
 * written down word by word as it is, so a registry that says something else
 * later changes nothing. Nothing is installed or started. Blocks.
 *
 * Returns: whether it is registered and written
 *
 * Since: 0.33.0
 */
gboolean
ai_acp_presets_keep(AiAcpPreset *preset, GError **error)
{
	g_return_val_if_fail(preset != NULL, FALSE);

	return ai_acp_presets_register(preset, error) && kept_change(preset->id, preset, error);
}

/**
 * ai_acp_presets_forget:
 * @id: the id of an agent that was kept
 * @error: return location for a #GError
 *
 * Takes back ai_acp_presets_keep(). What was installed stays. Blocks.
 *
 * Returns: whether it is not in the file any more
 *
 * Since: 0.33.0
 */
gboolean
ai_acp_presets_forget(const gchar *id, GError **error)
{
	g_return_val_if_fail(id != NULL, FALSE);

	ai_acp_presets_unregister(id);

	return kept_change(id, NULL, error);
}
